#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include <curl/curl.h>
#include <nlohmann/json.hpp>

namespace fs = std::filesystem;
using json = nlohmann::json;

namespace {

constexpr const char* kVersion = "5.1.0";
constexpr size_t kChunkSize = 512 * 1024;
constexpr size_t kRingCapacity = 256;
constexpr int kSocketBufferSize = 32 * 1024 * 1024;
constexpr int kMaxPartRetries = 5;

[[noreturn]] void fail(const std::string& message) {
    std::cerr << "\nError: " << message << std::endl;
    std::exit(1);
}

std::string expand_tilde(const std::string& path) {
    if (path.empty() || path.front() != '~') return path;
    if (path.size() > 1 && path[1] != '/') return path;
    const char* home = std::getenv("HOME");
    if (home == nullptr) return path;
    return std::string(home) + path.substr(1);
}

bool is_url(const std::string& source) {
    return source.rfind("http://", 0) == 0 || source.rfind("https://", 0) == 0;
}

struct Chunk {
    size_t size;
    char data[kChunkSize];
};

class RingBuffer {
public:
    bool push(const char* data, size_t size) {
        const size_t current_head = head_.load(std::memory_order_relaxed);
        const size_t next_head = (current_head + 1) % kRingCapacity;
        if (next_head == tail_.load(std::memory_order_acquire)) return false;
        slots_[current_head].size = size;
        std::memcpy(slots_[current_head].data, data, size);
        head_.store(next_head, std::memory_order_release);
        return true;
    }

    bool pop(Chunk& chunk) {
        const size_t current_tail = tail_.load(std::memory_order_relaxed);
        if (current_tail == head_.load(std::memory_order_acquire)) return false;
        const Chunk& source = slots_[current_tail];
        chunk.size = source.size;
        std::memcpy(chunk.data, source.data, source.size);
        tail_.store((current_tail + 1) % kRingCapacity, std::memory_order_release);
        return true;
    }

private:
    std::unique_ptr<Chunk[]> slots_ {new Chunk[kRingCapacity]};
    alignas(64) std::atomic<size_t> head_ {0};
    alignas(64) std::atomic<size_t> tail_ {0};
};

struct StreamContext {
    RingBuffer* ring;
    std::atomic<uint64_t>* downloaded;
    std::atomic<bool>* abort;
};

bool push_bytes(StreamContext& ctx, const char* data, size_t size) {
    size_t done = 0;
    while (done < size) {
        if (ctx.abort->load(std::memory_order_acquire)) return false;
        const size_t piece = std::min(size - done, kChunkSize);
        int spins = 0;
        while (!ctx.ring->push(data + done, piece)) {
            if (ctx.abort->load(std::memory_order_acquire)) return false;
            if (++spins < 1000) {
                std::this_thread::yield();
            } else {
                std::this_thread::sleep_for(std::chrono::microseconds(50));
            }
        }
        done += piece;
    }
    ctx.downloaded->fetch_add(size, std::memory_order_relaxed);
    return true;
}

curl_socket_t open_socket(void*, curlsocktype, struct curl_sockaddr* address) {
    const curl_socket_t sockfd = socket(address->family, address->socktype, address->protocol);
    if (sockfd == CURL_SOCKET_BAD) return CURL_SOCKET_BAD;
    int buffer_size = kSocketBufferSize;
    setsockopt(sockfd, SOL_SOCKET, SO_RCVBUF, &buffer_size, sizeof buffer_size);
    int one = 1;
    setsockopt(sockfd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    return sockfd;
}

size_t write_to_ring(void* contents, size_t size, size_t nmemb, void* userp) {
    auto* ctx = static_cast<StreamContext*>(userp);
    const size_t total = size * nmemb;
    if (!push_bytes(*ctx, static_cast<const char*>(contents), total)) return 0;
    return total;
}

size_t write_to_string(void* contents, size_t size, size_t nmemb, void* userp) {
    static_cast<std::string*>(userp)->append(static_cast<char*>(contents), size * nmemb);
    return size * nmemb;
}

void apply_curl_options(CURL* curl) {
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_FAILONERROR, 1L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "stream-game-installer/"  + std::string(kVersion));
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 30L);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 1024L);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, 60L);
    curl_easy_setopt(curl, CURLOPT_PROTOCOLS_STR, "http,https");
    curl_easy_setopt(curl, CURLOPT_REDIR_PROTOCOLS_STR, "http,https");
}

bool stream_local_file(const fs::path& path, StreamContext& ctx) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;

    auto buffer = std::make_unique<char[]>(kChunkSize);
    while (in) {
        in.read(buffer.get(), static_cast<std::streamsize>(kChunkSize));
        const std::streamsize got = in.gcount();
        if (got <= 0) break;
        if (!push_bytes(ctx, buffer.get(), static_cast<size_t>(got))) return false;
    }
    return true;
}

std::vector<std::string> manifest_parts(const json& manifest) {
    const auto it = manifest.find("archive_parts");
    if (it == manifest.end() || !it->is_array()) {
        fail("manifest has no archive_parts array");
    }

    std::vector<std::string> parts;
    for (const auto& entry : *it) {
        std::string name;
        if (entry.is_string()) name = entry.get<std::string>();
        else if (entry.is_object()) name = entry.value("name", std::string());
        if (!name.empty()) parts.push_back(std::move(name));
    }
    if (parts.empty()) fail("manifest lists no archive parts");
    return parts;
}

}  // namespace

int main(int argc, char* argv[]) {
    std::signal(SIGPIPE, SIG_IGN);

    const std::string first_arg = (argc >= 2) ? argv[1] : "";
    if (first_arg == "--version") {
        std::cout << "stream_install " << kVersion << std::endl;
        return 0;
    }
    if (first_arg == "--help" || first_arg == "-h") {
        std::cout << "Usage: stream_install [SOURCE] [INSTALL_DIR]\n"
                  << "SOURCE is a GitHub release URL, a manifest URL, or a local game_installer.json.\n";
        return 0;
    }

    if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK) fail("curl initialisation failed");

    CURL* curl = curl_easy_init();
    if (curl == nullptr) fail("curl initialisation failed");
    apply_curl_options(curl);

    std::string input_source = first_arg;
    std::string install_dir = (argc >= 3) ? argv[2] : "";

    if (input_source.empty()) {
        std::cout << "Enter GitHub Release URL, manifest URL, or local JSON path: " << std::flush;
        std::getline(std::cin, input_source);
    }
    if (input_source.empty()) fail("no source given");

    std::string base_url;
    fs::path base_dir;
    std::string manifest_text;

    if (is_url(input_source)) {
        std::string source = input_source;
        const size_t tag_pos = source.find("/releases/tag/");
        if (tag_pos != std::string::npos) {
            source.replace(tag_pos, std::strlen("/releases/tag/"), "/releases/download/");
            if (source.back() != '/') source += '/';
            source += "game_installer.json";
        }

        const size_t last_slash = source.find_last_of('/');
        if (last_slash == std::string::npos) fail("cannot derive a base URL from " + source);
        base_url = source.substr(0, last_slash + 1);

        std::cout << "Fetching manifest from: " << source << std::endl;
        curl_easy_setopt(curl, CURLOPT_URL, source.c_str());
        curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_to_string);
        curl_easy_setopt(curl, CURLOPT_WRITEDATA, &manifest_text);

        if (curl_easy_perform(curl) != CURLE_OK) fail("failed to fetch " + source);
    } else {
        const fs::path manifest_path = fs::absolute(expand_tilde(input_source));
        std::ifstream in(manifest_path);
        if (!in) fail("cannot read " + manifest_path.string());
        manifest_text.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        base_dir = manifest_path.parent_path();
    }

    json manifest;
    try {
        manifest = json::parse(manifest_text);
    } catch (const json::exception& error) {
        fail(std::string("manifest is not valid JSON: ") + error.what());
    }

    const std::string game_title = manifest.value("game_title", "Installed_Game");
    const uint64_t expected_bytes =
        manifest.value("archive_bytes", manifest.value("total_uncompressed_bytes", uint64_t {0}));

    if (install_dir.empty()) {
        const char* home = std::getenv("HOME");
        const std::string default_dir =
            (home != nullptr ? std::string(home) : std::string(".")) + "/Games/" + game_title;
        std::cout << "\nWhere do you want to install the game?\n"
                  << "Enter installation directory [default: " << default_dir << "]: " << std::flush;
        std::getline(std::cin, install_dir);
        if (install_dir.empty()) install_dir = default_dir;
    }

    const fs::path target_path = fs::absolute(expand_tilde(install_dir)).lexically_normal();
    fs::create_directories(target_path);

    std::cout << "\nStreaming '" << game_title << "' into: " << target_path.string() << std::endl;

    int pipefd[2];
    if (pipe2(pipefd, O_CLOEXEC) == -1) fail(std::string("pipe2 failed: ") + std::strerror(errno));
    fcntl(pipefd[1], F_SETPIPE_SZ, 1048576);

    const pid_t pid = fork();
    if (pid == -1) fail(std::string("fork failed: ") + std::strerror(errno));
    if (pid == 0) {
        close(pipefd[1]);
        dup2(pipefd[0], STDIN_FILENO);
        close(pipefd[0]);
        execlp("tar", "tar", "-xf", "-", "-b", "512", "--no-same-owner",
               "--no-same-permissions", "--skip-old-files", "-C", target_path.c_str(),
               static_cast<char*>(nullptr));
        std::perror("cannot run tar");
        _exit(127);
    }

    close(pipefd[0]);
    const int pipe_write_fd = pipefd[1];

    auto ring = std::make_unique<RingBuffer>();
    std::atomic<uint64_t> downloaded {0};
    std::atomic<bool> download_complete {false};
    std::atomic<bool> abort {false};
    std::atomic<bool> pipe_failed {false};

    const auto start_time = std::chrono::steady_clock::now();

    std::thread pipe_writer([&] {
        Chunk chunk;
        while (true) {
            bool drained = false;
            while (ring->pop(chunk)) {
                drained = true;
                size_t written = 0;
                while (written < chunk.size) {
                    const ssize_t n = write(pipe_write_fd, chunk.data + written,
                                            chunk.size - written);
                    if (n > 0) {
                        written += static_cast<size_t>(n);
                        continue;
                    }
                    if (n < 0 && errno == EINTR) continue;
                    pipe_failed.store(true, std::memory_order_release);
                    abort.store(true, std::memory_order_release);
                    return;
                }
            }
            if (download_complete.load(std::memory_order_acquire)) {
                if (!drained) return;
                continue;
            }
            if (!drained) std::this_thread::sleep_for(std::chrono::microseconds(50));
        }
    });

    std::atomic<bool> tracking {true};
    std::thread progress_tracker([&] {
        while (tracking.load(std::memory_order_acquire)) {
            const uint64_t current = downloaded.load(std::memory_order_relaxed);
            if (expected_bytes > 0 && current > 0) {
                const double percent = std::min(
                    100.0, static_cast<double>(current) * 100.0 / static_cast<double>(expected_bytes));
                const double current_gb = static_cast<double>(current) / (1024.0 * 1024.0 * 1024.0);
                const double total_gb =
                    static_cast<double>(expected_bytes) / (1024.0 * 1024.0 * 1024.0);
                const double elapsed =
                    std::chrono::duration<double>(std::chrono::steady_clock::now() - start_time)
                        .count();
                const double speed =
                    elapsed > 0.1 ? (static_cast<double>(current) / (1024.0 * 1024.0)) / elapsed : 0.0;
                const double remaining =
                    expected_bytes > current ? static_cast<double>(expected_bytes - current) : 0.0;
                const int eta = speed > 0.0 ? static_cast<int>((remaining / (1024.0 * 1024.0)) / speed) : 0;

                std::fprintf(stderr, "\r[Streaming %5.1f%%] %.2f GB / %.2f GB | %6.1f MB/s | ETA %02dm%02ds  ",
                             percent, current_gb, total_gb, speed, eta / 60, eta % 60);
                std::fflush(stderr);
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
        }
    });

    StreamContext ctx {ring.get(), &downloaded, &abort};
    const std::vector<std::string> parts = manifest_parts(manifest);
    std::string error;

    for (const std::string& part : parts) {
        if (abort.load(std::memory_order_acquire)) break;

        std::string part_src = part;
        if (!is_url(part_src)) {
            part_src = base_url.empty() ? (base_dir / part).string() : base_url + part;
        }

        if (is_url(part_src)) {
            bool completed = false;
            for (int attempt = 1; attempt <= kMaxPartRetries; ++attempt) {
                const uint64_t before = downloaded.load(std::memory_order_relaxed);
                curl_easy_setopt(curl, CURLOPT_URL, part_src.c_str());
                curl_easy_setopt(curl, CURLOPT_OPENSOCKETFUNCTION, open_socket);
                curl_easy_setopt(curl, CURLOPT_BUFFERSIZE, static_cast<long>(kChunkSize));
                curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_to_ring);
                curl_easy_setopt(curl, CURLOPT_WRITEDATA, &ctx);

                const CURLcode result = curl_easy_perform(curl);
                if (result == CURLE_OK) {
                    completed = true;
                    break;
                }
                if (abort.load(std::memory_order_acquire)) {
                    error = "extraction stopped early, aborting download";
                    break;
                }
                if (downloaded.load(std::memory_order_relaxed) != before) {
                    error = "part " + part + " failed mid-stream (" +
                            curl_easy_strerror(result) + "), the stream cannot be resumed";
                    break;
                }
                if (attempt == kMaxPartRetries) {
                    error = "part " + part + " failed after " +
                            std::to_string(kMaxPartRetries) + " attempts (" +
                            curl_easy_strerror(result) + ")";
                    break;
                }
                const int backoff_ms = std::min(8000, 500 * (1 << (attempt - 1)));
                std::cerr << "\nRetrying " << part << " in " << backoff_ms << " ms (attempt "
                          << attempt << "/" << kMaxPartRetries << "): "
                          << curl_easy_strerror(result) << std::endl;
                std::this_thread::sleep_for(std::chrono::milliseconds(backoff_ms));
            }
            if (!completed && error.empty()) error = "part " + part + " was not downloaded";
        } else {
            const fs::path local_path = part_src;
            if (!stream_local_file(local_path, ctx)) {
                error = abort.load(std::memory_order_acquire)
                            ? "extraction stopped early, aborting read"
                            : "cannot read " + local_path.string();
            }
        }

        if (!error.empty() || abort.load(std::memory_order_acquire)) break;
    }

    download_complete.store(true, std::memory_order_release);
    pipe_writer.join();

    tracking.store(false, std::memory_order_release);
    progress_tracker.join();
    if (expected_bytes > 0) std::fprintf(stderr, "\n");

    close(pipe_write_fd);

    int status = 0;
    waitpid(pid, &status, 0);
    curl_easy_cleanup(curl);
    curl_global_cleanup();

    if (!error.empty()) fail(error);
    if (pipe_failed.load(std::memory_order_acquire)) fail("cannot write the archive stream to tar");
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        fail("tar exited with status " + std::to_string(WIFEXITED(status) ? WEXITSTATUS(status) : -1) +
             ", the extraction is incomplete");
    }

    std::cout << "\n[SUCCESS] Installed '" << game_title << "' into " << target_path.string()
              << std::endl;
    return 0;
}
