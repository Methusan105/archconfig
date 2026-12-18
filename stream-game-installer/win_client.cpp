// GameInstaller.exe - the Windows client, C++ and one file to ship.
//
// Same launcher page, same manifest, same parts as the Linux tools; the Windows
// differences live in win_compat.hpp (sockets as descriptors, CreateProcess in
// place of fork, console Ctrl-C in place of signals).
//
//   GameInstaller.exe --ui [--port 8477]        the window
//   GameInstaller.exe --pack <folder> <out> <part-mb>
//   GameInstaller.exe --install <manifest> <folder>
//   GameInstaller.exe --version

#ifndef _WIN32
int main() {
    return 0;  // the Linux build uses stream_install and pack_game instead
}
#else

#include "win_compat.hpp"
#include "launcher_html.hpp"
#include "win_gui.cpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <map>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;
using json = nlohmann::json;

namespace {

constexpr const char* kVersion = "0.1.0";
constexpr const char* kStateFile = ".stream-install.state";
constexpr const char* kProgressFile = ".stream-install.progress";

// ---------------------------------------------------------------- http glue ---
//
// WinHTTP rather than libcurl: it ships with Windows, speaks TLS through schannel,
// follows the redirect to the asset host, and keeps the download a stream - which
// is all this needs, and it keeps the exe free of third-party DLLs.

#include <winhttp.h>

struct HttpClient {
    HINTERNET session = nullptr;
    HttpClient() {
        session = WinHttpOpen(L"GameInstaller/1.0", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                              WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
        if (session != nullptr) {
            DWORD policy = WINHTTP_OPTION_REDIRECT_POLICY_ALWAYS;
            WinHttpSetOption(session, WINHTTP_OPTION_REDIRECT_POLICY, &policy, sizeof policy);
        }
    }
    ~HttpClient() {
        if (session != nullptr) WinHttpCloseHandle(session);
    }
};

std::wstring widen(const std::string& text) {
    if (text.empty()) return L"";
    const int size = MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, nullptr, 0);
    std::wstring wide(static_cast<size_t>(size > 0 ? size - 1 : 0), L'\0');
    if (size > 0) MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, wide.data(), size);
    return wide;
}

using BodySink = std::function<size_t(const char*, size_t)>;

bool http_get(const std::string& url, uint64_t from, const BodySink& sink, int* status_out = nullptr) {
    const bool secure = url.rfind("https://", 0) == 0;
    const size_t host_start = url.find("://");
    if (host_start == std::string::npos) return false;
    const size_t path_start = url.find('/', host_start + 3);
    const std::string host = url.substr(host_start + 3, path_start - host_start - 3);
    const std::string path = path_start == std::string::npos ? "/" : url.substr(path_start);

    HttpClient client;
    if (client.session == nullptr) return false;
    HINTERNET connection = WinHttpConnect(client.session, widen(host).c_str(),
                                          secure ? INTERNET_DEFAULT_HTTPS_PORT : INTERNET_DEFAULT_HTTP_PORT, 0);
    if (connection == nullptr) return false;
    HINTERNET request = WinHttpOpenRequest(connection, L"GET", widen(path).c_str(), nullptr,
                                           WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                           secure ? WINHTTP_FLAG_SECURE : 0);
    if (request == nullptr) {
        WinHttpCloseHandle(connection);
        return false;
    }
    if (from > 0) {
        const std::wstring range = L"Range: bytes=" + std::to_wstring(from) + L"-";
        WinHttpAddRequestHeaders(request, range.c_str(), static_cast<DWORD>(-1),
                                 WINHTTP_ADDREQ_FLAG_ADD);
    }
    bool ok = WinHttpSendRequest(request, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                                 WINHTTP_NO_REQUEST_DATA, 0, 0, 0) != FALSE &&
              WinHttpReceiveResponse(request, nullptr) != FALSE;
    if (ok && status_out != nullptr) {
        DWORD code = 0;
        DWORD size = sizeof code;
        WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                            WINHTTP_HEADER_NAME_BY_INDEX, &code, &size, WINHTTP_NO_HEADER_INDEX);
        *status_out = static_cast<int>(code);
    }
    while (ok) {
        DWORD available = 0;
        if (!WinHttpQueryDataAvailable(request, &available)) {
            ok = false;
            break;
        }
        if (available == 0) break;
        std::string chunk(available, '\0');
        DWORD read = 0;
        if (!WinHttpReadData(request, chunk.data(), available, &read) || read == 0) {
            ok = false;
            break;
        }
        chunk.resize(read);
        if (sink(chunk.data(), chunk.size()) != chunk.size()) {
            ok = false;
            break;
        }
    }
    WinHttpCloseHandle(request);
    WinHttpCloseHandle(connection);
    return ok;
}

std::string fetch_text(const std::string& url) {
    std::string body;
    http_get(url, 0, [&](const char* data, size_t size) {
        body.append(data, size);
        return size;
    });
    return body;
}

struct FeedContext {
    FILE* tar_stdin = nullptr;
    uint64_t received = 0;
    std::chrono::steady_clock::time_point started = std::chrono::steady_clock::now();
    uint64_t total = 0;
};

bool stream_url_into(const std::string& url, uint64_t from, FeedContext& context) {
    return http_get(url, from, [&](const char* data, size_t size) {
        if (context.tar_stdin != nullptr && size > 0) {
            std::fwrite(data, 1, size, context.tar_stdin);
            std::fflush(context.tar_stdin);
        }
        context.received += size;
        return size;
    });
}

// ------------------------------------------------------------------- state ---

struct ResumePoint {
    int part = 0;
    uint64_t offset = 0;
    bool keep_part = false;
};

ResumePoint load_resume(const fs::path& target) {
    ResumePoint point;
    std::ifstream in(target / kStateFile);
    if (!in) return point;
    std::string line;
    while (std::getline(in, line)) {
        const size_t space = line.find(' ');
        if (space == std::string::npos) continue;
        const std::string key = line.substr(0, space);
        const std::string value = line.substr(space + 1);
        if (key == "part") point.part = std::atoi(value.c_str());
        if (key == "offset") point.offset = std::strtoull(value.c_str(), nullptr, 10);
        if (key == "keep") point.keep_part = value == "1";
    }
    return point;
}

void save_resume(const fs::path& target, int part, uint64_t offset, bool keep) {
    std::ofstream out(target / kStateFile, std::ios::trunc);
    out << "stream-install 1\npart " << part << "\noffset " << offset << "\nkeep "
        << (keep ? 1 : 0) << "\n";
}

bool keep_part_enabled(const fs::path& target) {
    std::error_code error;
    return fs::exists(target / ".stream-install.keep", error) && !error;
}

std::string human(uint64_t bytes) {
    static const char* units[] = {"B", "KiB", "MiB", "GiB", "TiB"};
    double value = static_cast<double>(bytes);
    int unit = 0;
    while (value >= 1024.0 && unit < 4) {
        value /= 1024.0;
        ++unit;
    }
    char buffer[64];
    std::snprintf(buffer, sizeof buffer, "%.2f %s", value, units[unit]);
    return buffer;
}

// ------------------------------------------------------------------- tar ---

bool run_tar(const fs::path& folder, FILE** tar_stdout, win::Child& child) {
    SECURITY_ATTRIBUTES security {};
    security.nLength = sizeof security;
    security.bInheritHandle = TRUE;
    HANDLE read_end = INVALID_HANDLE_VALUE;
    HANDLE write_end = INVALID_HANDLE_VALUE;
    if (!CreatePipe(&read_end, &write_end, &security, 1 << 20)) return false;
    SetHandleInformation(read_end, HANDLE_FLAG_INHERIT, 0);

    std::string command = "tar.exe -cf - -b 512 --numeric-owner -C \"" +
                          folder.string() + "\" .";
    STARTUPINFOA startup {};
    startup.cb = sizeof startup;
    startup.dwFlags = STARTF_USESTDHANDLES;
    startup.hStdOutput = write_end;
    startup.hStdError = GetStdHandle(STD_ERROR_HANDLE);
    startup.hStdInput = GetStdHandle(STD_INPUT_HANDLE);

    std::vector<char> buffer(command.begin(), command.end());
    buffer.push_back('\0');
    if (!CreateProcessA(nullptr, buffer.data(), nullptr, nullptr, TRUE, 0, nullptr, nullptr,
                        &startup, &child.info)) {
        CloseHandle(read_end);
        CloseHandle(write_end);
        return false;
    }
    child.started = true;
    CloseHandle(write_end);
    *tar_stdout = _fdopen(_open_osfhandle(reinterpret_cast<intptr_t>(read_end), _O_BINARY), "rb");
    return *tar_stdout != nullptr;
}

std::string expand(const std::string& path) {
    if (path.empty() || path[0] != '~' || (path.size() > 1 && path[1] != '\\' && path[1] != '/')) {
        return path;
    }
    const char* home = std::getenv("USERPROFILE");
    return std::string(home == nullptr ? "." : home) + path.substr(1);
}

// ------------------------------------------------------------------- pack ---

int do_pack(const std::string& folder_argument, const std::string& out_argument,
            int part_mb) {
    const fs::path folder = fs::absolute(expand(folder_argument));
    const fs::path out = fs::absolute(expand(out_argument));
    std::error_code error;
    if (!fs::is_directory(folder, error)) {
        std::cerr << "Error: " << folder.string() << " is not a folder" << std::endl;
        return 1;
    }
    fs::create_directories(out, error);

    win::Child tar;
    FILE* stream = nullptr;
    if (!run_tar(folder, &stream, tar) || stream == nullptr) {
        std::cerr << "Error: cannot run tar.exe" << std::endl;
        return 1;
    }

    const uint64_t part_bytes = static_cast<uint64_t>(std::max(1, part_mb)) << 20;
    std::vector<json> parts;
    uint64_t archive_bytes = 0;
    FILE* part = nullptr;
    uint64_t written = 0;
    int index = 0;

    char buffer[1 << 16];
    size_t got = 0;
    while ((got = std::fread(buffer, 1, sizeof buffer, stream)) > 0) {
        size_t offset = 0;
        while (offset < got) {
            if (part == nullptr) {
                char name[64];
                std::snprintf(name, sizeof name, "game_data.tar.%03d", index);
                const fs::path path = out / name;
                part = std::fopen(path.string().c_str(), "wb");
                if (part == nullptr) {
                    std::cerr << "Error: cannot write " << path.string() << std::endl;
                    return 1;
                }
                parts.push_back({{"name", name}, {"size_bytes", 0}});
                written = 0;
                ++index;
            }
            const size_t room = static_cast<size_t>(part_bytes - written);
            const size_t take = std::min(room, got - offset);
            std::fwrite(buffer + offset, 1, take, part);
            written += take;
            archive_bytes += take;
            offset += take;
            if (written >= part_bytes) {
                std::fclose(part);
                parts.back()["size_bytes"] = written;
                std::cout << "  game_data.tar." << (index - 1) << "  " << human(written)
                          << std::endl;
                part = nullptr;
            }
        }
    }
    if (part != nullptr) {
        std::fclose(part);
        parts.back()["size_bytes"] = written;
        std::cout << "  game_data.tar." << (index - 1) << "  " << human(written) << std::endl;
    }
    std::fclose(stream);
    const int code = win::wait_for(tar);
    if (code != 0 || parts.empty()) {
        std::cerr << "Error: tar.exe exited with " << code << std::endl;
        return 1;
    }

    json manifest = {
        {"format", 4},
        {"patch", false},
        {"target_version", ""},
        {"game_title", folder.filename().string()},
        {"archive_bytes", archive_bytes},
        {"total_uncompressed_bytes", archive_bytes},
        {"archive_parts", parts},
        {"structure", json::array()},
        {"symlinks", json::array()},
        {"removed", json::array()},
    };
    std::ofstream handle(out / "game_installer.json");
    handle << manifest.dump(2) << std::endl;
    std::cout << "\n  packed into " << parts.size() << " part(s), " << human(archive_bytes)
              << "  -> " << (out / "game_installer.json").string() << std::endl;
    return 0;
}

// ---------------------------------------------------------------- install ---

int do_install(const std::string& source, const std::string& target_argument) {
    json manifest;
    std::string text;
    if (source.rfind("http://", 0) == 0 || source.rfind("https://", 0) == 0) {
        text = fetch_text(source);
    } else {
        std::ifstream in(expand(source));
        std::stringstream buffer;
        buffer << in.rdbuf();
        text = buffer.str();
    }
    if (text.empty()) {
        std::cerr << "Error: cannot read the manifest" << std::endl;
        return 1;
    }
    try {
        manifest = json::parse(text);
    } catch (const json::exception& error) {
        std::cerr << "Error: manifest is not valid JSON: " << error.what() << std::endl;
        return 1;
    }

    const fs::path target = fs::absolute(expand(target_argument));
    fs::create_directories(target);
    const std::string title = manifest.value("game_title", std::string("the game"));
    const uint64_t total = manifest.value("archive_bytes", uint64_t {0});
    const bool keep = keep_part_enabled(target);

    std::string base = source;
    const size_t slash = base.find_last_of('/');
    if (slash != std::string::npos) base = base.substr(0, slash + 1);

    std::vector<std::string> urls;
    std::vector<uint64_t> sizes;
    for (const auto& entry : manifest["archive_parts"]) {
        const std::string name = entry.is_object() ? entry.value("name", std::string())
                                                   : entry.get<std::string>();
        urls.push_back(base + name);
        sizes.push_back(entry.is_object() ? entry.value("size_bytes", uint64_t {0}) : 0);
    }
    if (urls.empty()) {
        std::cerr << "Error: the manifest lists no parts" << std::endl;
        return 1;
    }

    ResumePoint resume = load_resume(target);
    if (resume.part >= static_cast<int>(urls.size())) resume = ResumePoint {};

    std::cout << "\n  " << title << "  " << human(total) << "  " << urls.size() << " part(s)"
              << std::endl;
    if (resume.part > 0 || resume.offset > 0) {
        std::cout << "  resuming at part " << (resume.part + 1) << ", byte " << resume.offset
                  << std::endl;
    }

    win::Child tar;
    win::spawn(tar, "tar.exe",
               {"-xf", "-", "-b", "512", "--no-same-owner", "--no-same-permissions",
                "--overwrite", "-C", target.string()},
               true);
    if (!tar.started) {
        std::cerr << "Error: cannot run tar.exe" << std::endl;
        return 1;
    }
    FILE* tar_stdin = _fdopen(win::stdin_fd(tar), "wb");

    FeedContext context;
    context.tar_stdin = tar_stdin;
    context.total = total;
    std::ofstream progress(target / kProgressFile, std::ios::trunc);

    for (size_t index = 0; index < urls.size(); ++index) {
        if (static_cast<int>(index) < resume.part) {
            context.received += sizes[index];
            continue;
        }
        const uint64_t from = static_cast<int>(index) == resume.part ? resume.offset : 0;
        std::cout << "  [" << (index + 1) << "/" << urls.size() << "] fetched" << std::endl;
        if (!stream_url_into(urls[index], from, context)) {
            std::cerr << "\n  that part failed; rerun to resume" << std::endl;
            save_resume(target, static_cast<int>(index), context.received, keep);
            std::fclose(tar_stdin);
            win::terminate(static_cast<int>(tar.info.dwProcessId));
            return 1;
        }
        const double seconds =
            std::chrono::duration<double>(std::chrono::steady_clock::now() - context.started)
                .count();
        const double rate = seconds > 0 ? static_cast<double>(context.received) / seconds : 0;
        std::cout << "\r  " << human(context.received) << " / " << human(total) << "  "
                  << human(static_cast<uint64_t>(rate)) << "/s" << std::flush;
        progress.seekp(0);
        progress << "downloaded " << context.received << "\ntotal " << total << "\n";
        progress.flush();
        save_resume(target, static_cast<int>(index) + 1, 0, keep);
    }

    std::fclose(tar_stdin);
    const int code = win::wait_for(tar);
    if (code != 0) {
        std::cerr << "\nError: tar.exe exited with " << code << std::endl;
        return 1;
    }
    std::error_code ignored;
    fs::remove(target / kStateFile, ignored);
    fs::remove(target / kProgressFile, ignored);
    std::cout << "\n\n  " << title << " is ready to play  ->  " << target.string() << std::endl;
    return 0;
}

// ------------------------------------------------------------------ server ---

struct JobState {
    PROCESS_INFORMATION info {};
    bool running = false;
    std::string dir;
    std::string tag;
};

JobState g_job;
std::mutex g_job_mutex;

std::string query_value(const std::string& path, const std::string& key) {
    const size_t mark = path.find(key + "=");
    if (mark == std::string::npos) return "";
    const size_t start = mark + key.size() + 1;
    const size_t end = path.find('&', start);
    return path.substr(start, end == std::string::npos ? std::string::npos : end - start);
}

void send_all(int fd, const std::string& data) {
    size_t sent = 0;
    while (sent < data.size()) {
        const int wrote = win::fd_write(fd, data.data() + sent, data.size() - sent);
        if (wrote <= 0) break;
        sent += static_cast<size_t>(wrote);
    }
}

void respond(int fd, const std::string& type, const std::string& body) {
    std::ostringstream head;
    head << "HTTP/1.1 200 OK\r\nContent-Type: " << type << "\r\nContent-Length: " << body.size()
         << "\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n";
    send_all(fd, head.str());
    send_all(fd, body);
}

void respond_json(int fd, const json& value) {
    respond(fd, "application/json", value.dump());
}

json list_releases(const std::string& repo) {
    json games = json::array();
    const std::string body = fetch_text("https://api.github.com/repos/" + repo + "/releases?per_page=100");
    if (body.empty()) return games;

    json releases;
    try {
        releases = json::parse(body);
    } catch (const json::exception&) {
        return games;
    }
    if (!releases.is_array()) return games;
    for (const auto& release : releases) {
        bool installable = false;
        uint64_t size = 0;
        int parts = 0;
        for (const auto& asset : release["assets"]) {
            const std::string name = asset.value("name", std::string());
            size += asset.value("size", uint64_t {0});
            if (name == "game_installer.json") installable = true;
            if (name.rfind("game_data.tar.", 0) == 0 || name.rfind("update", 0) == 0) ++parts;
        }
        games.push_back({{"installable", installable},
                         {"tag", release.value("tag_name", std::string())},
                         {"name", release.value("name", std::string())},
                         {"size", size},
                         {"parts", parts},
                         {"updated", release.value("published_at", std::string())},
                         {"manifest", "https://github.com/" + repo + "/releases/download/" +
                                          release.value("tag_name", std::string()) +
                                          "/game_installer.json"}});
    }
    return games;
}

json list_folders(const std::string& path) {
    fs::path target = path.empty() ? fs::path(std::getenv("USERPROFILE")) : fs::path(path);
    std::error_code error;
    if (!fs::is_directory(target, error)) {
        return {{"error", "not a folder: " + target.string()}};
    }
    json dirs = json::array();
    for (const auto& entry : fs::directory_iterator(target, error)) {
        if (error) break;
        std::error_code type_error;
        if (entry.is_directory(type_error) && !type_error) {
            dirs.push_back(entry.path().filename().string());
        }
    }
    uint64_t free_bytes = 0;
    ULARGE_INTEGER available {};
    if (GetDiskFreeSpaceExW(target.wstring().c_str(), &available, nullptr, nullptr)) {
        free_bytes = available.QuadPart;
    }
    return {{"path", fs::absolute(target).string()}, {"dirs", dirs}, {"free", free_bytes}};
}

void serve(int listener, const std::string& repo) {
    while (true) {
        const int client = win::fd_accept(listener, nullptr, nullptr);
        if (client < 0) continue;

        std::string request;
        char buffer[8192];
        int got = 0;
        while ((got = win::fd_read(client, buffer, sizeof buffer)) > 0) {
            request.append(buffer, static_cast<size_t>(got));
            if (request.find("\r\n\r\n") != std::string::npos) break;
            if (request.size() > (1 << 20)) break;
        }
        const size_t first = request.find(' ');
        const size_t second = request.find(' ', first + 1);
        const std::string method = first == std::string::npos ? "" : request.substr(0, first);
        const std::string path = second == std::string::npos
                                     ? "/"
                                     : request.substr(first + 1, second - first - 1);
        std::string body;
        const size_t header_end = request.find("\r\n\r\n");
        if (header_end != std::string::npos) body = request.substr(header_end + 4);

        if (path == "/" || path == "/index.html") {
            respond(client, "text/html; charset=utf-8", kLauncherHtml);
        } else if (path == "/api/ping") {
            respond_json(client, {{"ok", true}, {"version", kVersion}});
        } else if (path == "/api/caps") {
            respond_json(client, {{"connections", false}, {"pause", false}, {"spool", false}});
        } else if (path == "/api/home") {
            respond_json(client, {{"home", std::getenv("USERPROFILE")}});
        } else if (path.rfind("/api/games", 0) == 0) {
            respond_json(client, {{"repo", repo}, {"games", list_releases(repo)}});
        } else if (path.rfind("/api/ls", 0) == 0) {
            respond_json(client, list_folders(query_value(path, "path")));
        } else if (path.rfind("/api/space", 0) == 0) {
            const json listing = list_folders(query_value(path, "path"));
            respond_json(client, {{"free", listing.value("free", uint64_t {0})}});
        } else if (path == "/api/pick-folder") {
            respond_json(client, {{"available", false}, {"path", ""}});
        } else if (path == "/api/jobs") {
            std::lock_guard<std::mutex> lock(g_job_mutex);
            json jobs = json::array();
            if (g_job.running) {
                const DWORD state = WaitForSingleObject(g_job.info.hProcess, 0);
                if (state == WAIT_TIMEOUT) {
                    jobs.push_back({{"dir", g_job.dir},
                                    {"tag", g_job.tag},
                                    {"running", true},
                                    {"paused", false},
                                    {"bytes", 0},
                                    {"total", 0},
                                    {"rate", 0.0},
                                    {"part", 0},
                                    {"parts", 0},
                                    {"resume_percent", -1},
                                    {"done", false},
                                    {"error", ""}});
                } else {
                    g_job.running = false;
                }
            }
            respond_json(client, {{"jobs", jobs}});
        } else if (path.rfind("/api/install", 0) == 0 && method == "POST") {
            json request;
            try {
                request = json::parse(body);
            } catch (const json::exception&) {
                respond_json(client, {{"ok", false}, {"error", "bad request"}});
                return;
            }
            const std::string manifest = request.value("manifest", std::string());
            const std::string dir = request.value("dir", std::string());
            if (manifest.empty() || dir.empty()) {
                respond_json(client, {{"ok", false}, {"error", "pick a release and a folder first"}});
                return;
            }
            const std::string self = win::self_path();
            win::Child child;
            if (!win::spawn(child, self, {"--install", manifest, dir}, false)) {
                respond_json(client, {{"ok", false}, {"error", "cannot start the installer"}});
                return;
            }
            {
                std::lock_guard<std::mutex> lock(g_job_mutex);
                g_job.info = child.info;
                g_job.running = true;
                g_job.dir = dir;
                g_job.tag = request.value("tag", std::string());
            }
            std::cout << "  installing " << g_job.tag << " into " << dir << std::endl;
            respond_json(client, {{"ok", true}});
        } else {
            respond(client, "text/plain", "not found");
        }
        win::fd_close(client);
    }
}

int run_ui(const std::string& repo, int port);

std::string ask(const std::string& prompt) {
    std::cout << prompt << std::flush;
    std::string line;
    std::getline(std::cin, line);
    while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.pop_back();
    return line;
}

int run_menu(const std::string& repo, int port) {
    while (true) {
        std::cout << "\n  Stream Game Installer " << kVersion << "\n"
                  << "  1  Open the launcher window\n"
                  << "  2  Pack a game folder into split parts\n"
                  << "  3  Pack an update - one patch per base version\n"
                  << "  4  Install or update by streaming (terminal)\n"
                  << "  5  Check whether a game has an update\n"
                  << "  6  Pack every update in a folder, in order\n"
                  << "  0  Quit\n"
                  << "\n  Choose [1-6, Enter for the window]: " << std::flush;
        std::string choice;
        if (!std::getline(std::cin, choice)) return 0;
        while (!choice.empty() && (choice.back() == '\r')) choice.pop_back();
        if (choice.empty()) choice = "1";

        if (choice == "0") return 0;
        if (choice == "1") {
            run_ui(repo, port);
        } else if (choice == "2") {
            const std::string folder = ask("  Game folder: ");
            if (folder.empty()) continue;
            const std::string out = ask("  Output folder: ");
            if (out.empty()) continue;
            const std::string size = ask("  Part size in MB [2000]: ");
            do_pack(folder, out, size.empty() ? 2000 : std::atoi(size.c_str()));
        } else if (choice == "4") {
            const std::string source = ask("  Release URL or manifest path: ");
            if (source.empty()) continue;
            const std::string folder = ask("  Install folder: ");
            if (folder.empty()) continue;
            do_install(source, folder);
        } else if (choice == "3" || choice == "5" || choice == "6") {
            std::cout << "  that one lives in the Linux launcher for now; this build does the "
                      << "window, packing a game and installing" << std::endl;
        } else {
            std::cout << "  unknown choice" << std::endl;
        }
    }
}

int run_ui(const std::string& repo, int port) {
    win::net_init();
    int listener = -1;
    for (int attempt = 0; attempt < 12 && listener < 0; ++attempt) {
        const int candidate = win::fd_socket(AF_INET, SOCK_STREAM, 0);
        if (candidate < 0) break;
        if (win::fd_bind_listen(static_cast<SOCKET>(candidate), port + attempt) == 0 &&
            win::fd_listen(candidate, 16) == 0) {
            listener = candidate;
            port += attempt;
            break;
        }
        win::fd_close(candidate);
    }
    if (listener < 0) {
        std::cerr << "Error: no free port near the requested one" << std::endl;
        return 1;
    }
    const std::string url = "http://127.0.0.1:" + std::to_string(port) + "/";
    std::cout << "  Stream Game Installer\n  " << url << "\n  Ctrl-C to stop\n" << std::endl;
    win::set_signal(2, [](int) { std::exit(0); });

    // Edge in app mode is the page in its own window - no tabs, no address bar - which
    // is as close to the browser UI as Windows gets without the WebView2 SDK.
    std::string edge = "msedge.exe";
    char program_files[MAX_PATH] = {};
    if (GetEnvironmentVariableA("ProgramFiles(x86)", program_files, MAX_PATH) > 0) {
        const std::string candidate =
            std::string(program_files) + "\\Microsoft\\Edge\\Application\\msedge.exe";
        if (GetFileAttributesA(candidate.c_str()) != INVALID_FILE_ATTRIBUTES) edge = candidate;
    }
    const std::string app = "\"" + edge + "\" --app=" + url + " --window-size=1180,760";
    if (ShellExecuteA(nullptr, "open", edge.c_str(), ("--app=" + url + " --window-size=1180,760").c_str(),
                      nullptr, SW_SHOWNORMAL) <= reinterpret_cast<HINSTANCE>(32)) {
        ShellExecuteA(nullptr, "open", url.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    }
    (void)app;
    serve(listener, repo);
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    std::vector<std::string> args(argv + 1, argv + argc);
    std::string mode = args.empty() ? "--menu" : args[0];
    std::string repo = "Methusan105/Games-and-Programs";
    int port = 8477;

    for (size_t i = 1; i < args.size(); ++i) {
        if (args[i] == "--port" && i + 1 < args.size()) port = std::atoi(args[++i].c_str());
        if (args[i] == "--repo" && i + 1 < args.size()) repo = args[++i];
    }

    if (mode == "--version") {
        std::cout << "GameInstaller " << kVersion << std::endl;
        return 0;
    }
    if (mode == "--gui") {
        gui::State state;
        state.load = [](gui::State& self) {
            ListView_DeleteAllItems(self.games);
            self.items.clear();
            const json games = list_releases("Methusan105/Games-and-Programs");
            for (const auto& entry : games) {
                if (!entry.value("installable", false)) continue;
                gui::Game game;
                game.title = gui::wide(entry.value("name", std::string()));
                game.tag = gui::wide(entry.value("tag", std::string()));
                game.meta = gui::wide(std::to_string(entry.value("parts", 0)) + " parts  " +
                                      std::to_string(entry.value("size", uint64_t {0}) >> 20) + " MiB");
                game.manifest = gui::wide(entry.value("manifest", std::string()));
                self.items.push_back(game);
                LVITEMW item {};
                item.mask = LVIF_TEXT;
                item.iItem = static_cast<int>(self.items.size()) - 1;
                item.pszText = const_cast<wchar_t*>(L"");
                ListView_InsertItem(self.games, &item);
            }
        };
        state.install = [](gui::State& self, const gui::Game& game, const std::wstring& folder) {
            gui::log_line(self, L"  installing " + game.title + L" into " + folder);
            std::thread([manifest = gui::narrow(game.manifest), dir = gui::narrow(folder)] {
                do_install(manifest, dir);
            }).detach();
        };
        return gui::run(state);
    }
    if (mode == "--menu") return run_menu(repo, port);
    if (mode == "--ui") return run_ui(repo, port);
    if (mode == "--pack") {
        if (args.size() < 4) {
            std::cerr << "usage: GameInstaller.exe --pack <folder> <out> <part-mb>" << std::endl;
            return 2;
        }
        return do_pack(args[1], args[2], std::atoi(args[3].c_str()));
    }
    if (mode == "--install") {
        if (args.size() < 3) {
            std::cerr << "usage: GameInstaller.exe --install <manifest> <folder>" << std::endl;
            return 2;
        }
        return do_install(args[1], args[2]);
    }
    std::cout << "GameInstaller " << kVersion << "\n"
              << "  --gui (default)   the window\n"
              << "  --menu            the console menu\n"
              << "  --ui [--port N] [--repo OWNER/NAME]\n"
              << "  --pack <folder> <out> <part-mb>\n"
              << "  --install <manifest> <folder>\n";
    return 0;
}

#endif  // _WIN32
