#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <set>
#include <mutex>
#include <memory>
#include <sstream>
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
#include <sys/statvfs.h>

#include <curl/curl.h>
#include <nlohmann/json.hpp>

#include "ui.hpp"
#include "launcher_html.hpp"

namespace fs = std::filesystem;
using json = nlohmann::json;

namespace {

constexpr const char* kVersion = "5.23.35";
constexpr const char* kApiBase = "https://api.github.com";
constexpr size_t kChunkSize = 512 * 1024;
constexpr size_t kRingCapacity = 64;
constexpr int kSocketBufferSize = 8 * 1024 * 1024;
constexpr int kMaxPartRetries = 5;

// What the last checkpoint was, so an interrupt can say where a rerun lands.
volatile sig_atomic_t g_resume_percent = -1;
volatile sig_atomic_t g_resume_part = 0;
volatile sig_atomic_t g_resume_parts = 0;

void on_interrupt(int) {
    char message[192];
    int length = 0;
    if (g_resume_percent >= 0) {
        length = std::snprintf(message, sizeof message,
                               "\n  interrupted at part %d of %d - rerun the same command to "
                               "resume from about %d%% of the download (a resume can only start "
                               "at a file header, so one large file restarts from where it began). "
                               "To make the next stop cost nearly nothing, rerun with --spool or "
                               "keep the part on disk in the window (one part of disk space)\n",
                               static_cast<int>(g_resume_part), static_cast<int>(g_resume_parts),
                               static_cast<int>(g_resume_percent));
    } else {
        length = std::snprintf(message, sizeof message,
                               "\n  interrupted - rerun the same command to resume from the last "
                               "checkpoint\n");
    }
    if (length > 0) {
        // snprintf reports what it would have written, so a long message used to be
        // written past the buffer as terminal garbage.
        const size_t usable = std::min<size_t>(static_cast<size_t>(length), sizeof message - 1);
        const ssize_t ignored = write(STDERR_FILENO, message, usable);
        (void)ignored;
    }
    _exit(130);
}

[[noreturn]] void fail(const std::string& message) {
    std::cerr << "\nError: " << message << std::endl;
    std::exit(1);
}

bool g_repair_mode = false;

std::string shell_quote(const std::string& value) {
    std::string quoted = "'";
    for (char c : value) {
        if (c == '\'') quoted += "'\\''";
        else quoted += c;
    }
    quoted += "'";
    return quoted;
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

std::string github_token() {
    for (const char* name : {"GH_TOKEN", "GITHUB_TOKEN"}) {
        const char* value = std::getenv(name);
        if (value != nullptr && *value != '\0') return value;
    }
    return "";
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

    // Drops whatever is queued. Only called between attempts, when the writer has
    // already drained everything the failed transfer handed over.
    void clear() {
        tail_.store(head_.load(std::memory_order_acquire), std::memory_order_release);
    }

private:
    std::unique_ptr<Chunk[]> slots_ {new Chunk[kRingCapacity]};
    alignas(64) std::atomic<size_t> head_ {0};
    alignas(64) std::atomic<size_t> tail_ {0};
};

constexpr const char* kStateFileName = ".stream-install.state";
constexpr uint64_t kCheckpointSlack = 2 * 1024 * 1024;
constexpr uint64_t kTarBlock = 512;


// A tar member header identifies itself: ustar magic plus a checksum over the
// block with the checksum field read as spaces. That is what makes member
// offsets in the manifest unnecessary for resuming.
bool is_tar_header(const char* block) {
    if (std::memcmp(block + 257, "ustar", 5) != 0) return false;

    uint64_t stored = 0;
    bool digits = false;
    for (int i = 148; i < 156; ++i) {
        const char c = block[i];
        if (c == '\0' || c == ' ') break;
        if (c < '0' || c > '7') return false;
        digits = true;
        stored = stored * 8 + static_cast<uint64_t>(c - '0');
    }
    if (!digits) return false;

    uint64_t sum = 0;
    for (int i = 0; i < 512; ++i) {
        sum += (i >= 148 && i < 156) ? ' ' : static_cast<unsigned char>(block[i]);
    }
    return sum == stored;
}

// Watches the bytes on their way to tar and remembers where the last member
// started. Checkpoints are written from that, so a resume always lands on a
// real member boundary and never has to guess or scan.
class TarScanner {
public:
    void set_part(int part) {
        std::lock_guard<std::mutex> lock(mutex_);
        part_hint_ = part;
    }

    // Survives reset(): the newest header anywhere in the archive, with its part.
    int header_part() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return best_part_;
    }

    uint64_t header_offset() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return best_offset_;
    }

    void reset(uint64_t offset_in_part) {
        std::lock_guard<std::mutex> lock(mutex_);
        position_ = offset_in_part - offset_in_part % kTarBlock;
        block_start_ = position_;
        filled_ = 0;
        have_ = false;
        last_header_ = 0;
    }

    void feed(const char* data, size_t size) {
        std::lock_guard<std::mutex> lock(mutex_);
        while (size > 0) {
            const size_t take = std::min(size, kTarBlock - filled_);
            std::memcpy(block_.data() + filled_, data, take);
            filled_ += take;
            data += take;
            size -= take;
            position_ += take;
            if (filled_ == kTarBlock) {
                if (is_tar_header(block_.data())) {
                    last_header_ = block_start_;
                    have_ = true;
                    best_part_ = part_hint_;
                    best_offset_ = block_start_;
                }
                block_start_ += kTarBlock;
                filled_ = 0;
            }
        }
    }

    bool have() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return have_;
    }

    uint64_t last_header() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return last_header_;
    }

private:
    mutable std::mutex mutex_;
    std::array<char, kTarBlock> block_ {};
    size_t filled_ = 0;
    uint64_t position_ = 0;
    uint64_t block_start_ = 0;
    uint64_t last_header_ = 0;
    bool have_ = false;
    int part_hint_ = 0;
    int best_part_ = -1;
    uint64_t best_offset_ = 0;
};

struct StreamContext {
    RingBuffer* ring;
    std::atomic<uint64_t>* downloaded;
    std::atomic<bool>* abort;
    TarScanner* scanner;
};

// Moves bytes into the ring without touching the progress counter; parallel range
// workers already counted them as they arrived.
bool push_ring(StreamContext& ctx, const char* data, size_t size) {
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
        if (ctx.scanner != nullptr) ctx.scanner->feed(data + done - piece, piece);
    }
    return true;
}

bool push_bytes(StreamContext& ctx, const char* data, size_t size) {
    if (!push_ring(ctx, data, size)) return false;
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

void base_curl_options(CURL* curl) {
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_FAILONERROR, 1L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    // curl_easy_setopt is variadic: a std::string passed here crosses "..." as an
    // object, not a char*, so libcurl read one garbage byte as the user agent.
    static const std::string user_agent = std::string("stream-game-installer/") + kVersion;
    curl_easy_setopt(curl, CURLOPT_USERAGENT, user_agent.c_str());
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 30L);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 1024L);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, 60L);
    curl_easy_setopt(curl, CURLOPT_PROTOCOLS_STR, "http,https");
    curl_easy_setopt(curl, CURLOPT_REDIR_PROTOCOLS_STR, "http,https");
    curl_easy_setopt(curl, CURLOPT_OPENSOCKETFUNCTION, open_socket);
    curl_easy_setopt(curl, CURLOPT_BUFFERSIZE, static_cast<long>(kChunkSize));
    curl_easy_setopt(curl, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_2_0);
    curl_easy_setopt(curl, CURLOPT_PIPEWAIT, 1L);
}

// A token must never leave https; everything else keeps plain http so local and
// LAN mirrors work.
void apply_protocols(CURL* curl, bool authenticated) {
    curl_easy_setopt(curl, CURLOPT_PROTOCOLS_STR, authenticated ? "https" : "http,https");
    curl_easy_setopt(curl, CURLOPT_REDIR_PROTOCOLS_STR, authenticated ? "https" : "http,https");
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
    if (parts.empty() && !manifest.value("patch", false)) {
        fail("manifest lists no archive parts");
    }
    return parts;
}

// Splits https://github.com/<owner>/<repo>/releases/(tag|download)/<tag>[/...]
bool parse_github_release_url(const std::string& url, std::string& repo, std::string& tag) {
    const std::string prefix = "https://github.com/";
    if (url.rfind(prefix, 0) != 0) return false;

    const std::string rest = url.substr(prefix.size());
    const size_t releases = rest.find("/releases/");
    if (releases == std::string::npos) return false;
    repo = rest.substr(0, releases);

    const size_t owner_slash = repo.find('/');
    if (owner_slash == std::string::npos || owner_slash == 0 || owner_slash + 1 >= repo.size()) {
        return false;
    }

    std::string tail = rest.substr(releases + std::strlen("/releases/"));
    const char* labels[] = {"tag/", "download/"};
    for (const char* label : labels) {
        const std::string marker = label;
        if (tail.rfind(marker, 0) != 0) continue;
        tail = tail.substr(marker.size());
        const size_t end = tail.find('/');
        tag = (end == std::string::npos) ? tail : tail.substr(0, end);
        return !tag.empty();
    }
    return false;
}

struct PartSource {
    std::string url;
    uint64_t size = 0;  // 0 when the manifest does not say
    bool api_asset = false;
};

struct GitHubAsset {
    std::string api_url;
    uint64_t size = 0;
};

struct Request {
    std::string url;
    curl_slist* headers = nullptr;
    bool authenticated = false;

    ~Request() {
        if (headers != nullptr) curl_slist_free_all(headers);
    }
};

Request github_request(const std::string& url, const std::string& token, bool asset) {
    Request request;
    request.url = url;
    request.authenticated = !token.empty();
    if (request.authenticated) {
        const std::string auth = "Authorization: Bearer " + token;
        request.headers = curl_slist_append(request.headers, auth.c_str());
        request.headers = curl_slist_append(request.headers,
                                            asset ? "Accept: application/octet-stream"
                                                  : "Accept: application/vnd.github+json");
        request.headers = curl_slist_append(request.headers, "X-GitHub-Api-Version: 2022-11-28");
    }
    return request;
}

long fetch_text(CURL* curl, const Request& request, std::string& out) {
    out.clear();
    curl_easy_setopt(curl, CURLOPT_URL, request.url.c_str());
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, request.headers);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_to_string);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &out);
    apply_protocols(curl, request.headers != nullptr);

    const CURLcode result = curl_easy_perform(curl);
    long status = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
    return result == CURLE_OK ? status : -static_cast<long>(result);
}

// Returns the release's assets by name, or an empty map with the status in `status`.
std::map<std::string, GitHubAsset> fetch_release_assets(CURL* curl, const std::string& repo,
                                                       const std::string& tag,
                                                       const std::string& token, long& status) {
    std::map<std::string, GitHubAsset> assets;
    const std::string url = std::string(kApiBase) + "/repos/" + repo + "/releases/tags/" + tag;

    std::string body;
    status = fetch_text(curl, github_request(url, token, false), body);
    if (status != 200) return assets;

    json release;
    try {
        release = json::parse(body);
    } catch (const json::exception&) {
        status = -1;
        return assets;
    }

    const auto listed = release.find("assets");
    if (listed == release.end() || !listed->is_array()) {
        status = -1;
        return assets;
    }

    for (const auto& asset : *listed) {
        const std::string name = asset.value("name", std::string());
        const uint64_t id = asset.value("id", uint64_t {0});
        if (name.empty() || id == 0) continue;
        assets[name] = GitHubAsset {
            std::string(kApiBase) + "/repos/" + repo + "/releases/assets/" +
                std::to_string(id),
            asset.value("size", uint64_t {0}),
        };
    }
    return assets;
}

struct ResumePoint {
    bool valid = false;
    int part = 0;
    uint64_t offset = 0;   // bytes of this part already on disk (spool) or a header
    uint64_t header = 0;   // last tar header, where the extractor can rejoin
    bool header_valid = false;  // a header was actually seen in this part
    bool spool = false;    // offset counts spooled bytes, not just a header
};

fs::path state_file(const fs::path& target) { return target / kStateFileName; }

ResumePoint load_resume(const fs::path& target, const std::string& game_title) {
    ResumePoint point;
    std::ifstream in(state_file(target));
    if (!in) return point;

    std::string header;
    std::getline(in, header);
    if (header != "stream-install 2") return point;

    std::map<std::string, std::string> fields;
    std::string line;
    while (std::getline(in, line)) {
        const size_t space = line.find(' ');
        if (space == std::string::npos) continue;
        fields[line.substr(0, space)] = line.substr(space + 1);
    }

    if (fields["game"] != game_title) return point;
    try {
        point.part = std::stoi(fields["part"]);
        point.offset = std::stoull(fields["offset"]);
        if (fields.count("header") != 0) {
            point.header = std::stoull(fields["header"]);
            point.header_valid = true;
        }
        point.spool = fields.count("spool") != 0 && fields["spool"] == "1";
        point.valid = point.part >= 0;
    } catch (const std::exception&) {
        point.valid = false;
    }
    if (!point.spool) point.header = point.offset;
    return point;
}

void save_resume(const fs::path& target, const std::string& game_title, int part,
                 uint64_t offset, uint64_t header = 0, bool spool = false) {
    const fs::path path = state_file(target);
    // Two threads checkpoint (the timer and the part boundary), so each needs its own
    // scratch file: sharing one produced a state file with fields written twice.
    static std::atomic<unsigned> writer {0};
    const fs::path tmp = path.string() + ".tmp" + std::to_string(writer.fetch_add(1) % 64);
    {
        std::ofstream out(tmp, std::ios::trunc);
        if (!out) return;
        out << "stream-install 2\n"
            << "game " << game_title << "\n"
            << "part " << part << "\n"
            << "offset " << offset << "\n"
            << "header " << (spool ? header : offset) << "\n"
            << "spool " << (spool ? 1 : 0) << "\n";
    }
    std::error_code ec;
    fs::rename(tmp, path, ec);
    if (ec) fs::remove(tmp, ec);
}

void clear_resume(const fs::path& target) {
    std::error_code ec;
    fs::remove(state_file(target), ec);
}


// tar defers symlink creation and leaves a zero-byte mode-0000 placeholder when it
// is killed, and a resumed run starts past that member, so the placeholder would
// survive. The manifest records links for exactly this: put them back by hand.
// Same identity the packer computes: two base versions packed in the same second
// share a created_utc, so selection has to compare this instead.
std::string structure_id(const json& structure) {
    uint64_t hash = 1469598103934665603ULL;
    for (const auto& item : structure) {
        const std::string text = item.value("relative_path", std::string()) + ":" +
                                 std::to_string(item.value("size_bytes", uint64_t {0})) + ":" +
                                 std::to_string(item.value("mtime", uint64_t {0}));
        for (unsigned char c : text) {
            hash ^= c;
            hash *= 1099511628211ULL;
        }
    }
    char buffer[17];
    std::snprintf(buffer, sizeof buffer, "%016llx", static_cast<unsigned long long>(hash));
    return buffer;
}

std::string utc_now() {
    const std::time_t now = std::time(nullptr);
    std::tm utc {};
    gmtime_r(&now, &utc);
    char buffer[32];
    std::strftime(buffer, sizeof buffer, "%Y-%m-%dT%H:%M:%SZ", &utc);
    return buffer;
}

// A patch pack carries the files a previous version no longer has. Extraction can
// only add and overwrite, so deletions have to be applied explicitly or an update
// silently leaves the old files behind.
bool apply_removals(const json& manifest, const fs::path& target, size_t& removed,
                    std::string& error) {
    const auto listed = manifest.find("removed");
    if (listed == manifest.end() || !listed->is_array()) return true;

    for (const auto& entry : *listed) {
        if (!entry.is_string()) continue;
        const std::string relative = entry.get<std::string>();
        if (relative.empty() || relative.front() == '/' ||
            relative.find("..") != std::string::npos) {
            continue;
        }

        const fs::path path = target / relative;
        std::error_code ec;
        fs::remove_all(path, ec);
        if (ec) {
            error = "cannot remove " + relative + ": " + ec.message();
            return false;
        }
        ++removed;

        for (fs::path parent = path.parent_path(); parent != target && !parent.empty();
             parent = parent.parent_path()) {
            std::error_code prune;
            if (!fs::is_empty(parent, prune) || prune) break;
            fs::remove(parent, prune);
            if (prune) break;
        }
    }
    return true;
}

// The single top-level folder every path in a manifest shares, or "" when the
// paths sit at the root or disagree. This is where the game actually lands.
std::string pack_prefix(const json& manifest) {
    if (!manifest.contains("structure") || !manifest["structure"].is_array()) return "";
    std::string prefix;
    for (const auto& entry : manifest["structure"]) {
        if (!entry.is_object()) return "";
        const std::string path = entry.value("relative_path", std::string());
        const size_t slash = path.find('/');
        if (slash == std::string::npos || slash == 0) return "";
        const std::string head = path.substr(0, slash);
        if (prefix.empty()) {
            prefix = head;
        } else if (prefix != head) {
            return "";
        }
    }
    return prefix;
}

void write_install_record(const fs::path& target, const std::string& title,
                          const std::string& created, uint64_t archive_bytes,
                          const json& manifest) {
    json applied = json::array();
    {
        std::ifstream in(target / ".stream-install.json");
        if (in) {
            json previous;
            try { in >> previous; } catch (const json::exception&) { previous = json::object(); }
            if (previous.contains("applied") && previous["applied"].is_array()) {
                applied = previous["applied"];
            }
        }
    }
    const std::string version = manifest.value("target_version", std::string());
    bool known = false;
    for (const auto& entry : applied) {
        if (entry.is_string() && entry.get<std::string>() == version) known = true;
    }
    if (!version.empty() && !known) applied.push_back(version);

    std::string root_prefix;
    {
        std::ifstream in(target / ".stream-install.json");
        if (in) {
            json previous;
            try { in >> previous; } catch (const json::exception&) { previous = json::object(); }
            root_prefix = previous.value("root_prefix", std::string());
        }
    }
    if (root_prefix.empty()) root_prefix = pack_prefix(manifest);

    const json record = {
        {"game_title", title},
        {"root_prefix", root_prefix},
        {"target_version", version},
        {"applied", applied},
        {"created_utc", created},
        {"base_id", manifest.contains("structure") ? structure_id(manifest["structure"])
                                                   : std::string("")},
        {"archive_bytes", archive_bytes},
        {"installed_at", utc_now()},
    };
    std::ofstream out(target / ".stream-install.json");
    if (out) out << record.dump(2) << std::endl;
}

bool restore_symlinks(const json& manifest, const fs::path& target, std::string& error) {
    const auto listed = manifest.find("symlinks");
    if (listed == manifest.end() || !listed->is_array()) return true;

    size_t repaired = 0;
    for (const auto& link : *listed) {
        const std::string relative = link.value("relative_path", std::string());
        const std::string wanted = link.value("target", std::string());
        if (relative.empty()) continue;

        const fs::path path = target / relative;
        std::error_code ec;
        const fs::file_status status = fs::symlink_status(path, ec);
        if (fs::is_symlink(status) && fs::read_symlink(path, ec) == wanted) continue;

        fs::remove_all(path, ec);
        fs::create_directories(path.parent_path(), ec);
        fs::create_symlink(wanted, path, ec);
        if (ec) {
            ec.clear();
            fs::create_directory_symlink(wanted, path, ec);
        }
        if (ec) {
            error = "cannot restore symlink " + relative + ": " + ec.message();
            return false;
        }
        ++repaired;
    }
    if (repaired > 0) {
        std::cout << "  restored " << repaired << " symlink" << (repaired == 1 ? "" : "s")
                  << std::endl;
    }
    return true;
}

}  // namespace


// Resolves a manifest's `next` and replaces this process with it, so a chain walks
// itself with no state carried between steps.

std::string resolve_source(const std::string& name, const std::string& base_url,
                           const std::map<std::string, GitHubAsset>& api_assets,
                           const std::string& manifest_url) {
    if (is_url(name)) return name;

    const auto asset = api_assets.find(name);
    if (asset != api_assets.end()) return asset->second.api_url;
    if (!base_url.empty()) return base_url + name;

    if (is_url(manifest_url)) {
        const size_t slash = manifest_url.find_last_of('/');
        if (slash != std::string::npos) return manifest_url.substr(0, slash + 1) + name;
        return name;
    }
    return (fs::path(manifest_url).parent_path() / name).string();
}

struct ChainStep {
    std::string version;
    uint64_t bytes = 0;
    bool applied = false;
};

// Walks `next` before anything is downloaded, so the user can be told what the
// release will do instead of discovering it update by update.
std::vector<ChainStep> preview_chain(CURL* curl, const json& first, const std::string& base_url,
                                     const std::map<std::string, GitHubAsset>& api_assets,
                                     const std::string& manifest_url, const std::string& token,
                                     const json& record) {
    std::vector<ChainStep> steps;
    std::set<std::string> already;
    if (record.contains("applied") && record["applied"].is_array()) {
        for (const auto& done : record["applied"]) {
            if (done.is_string()) already.insert(done.get<std::string>());
        }
    }
    const std::string installed = record.value("target_version", std::string());
    if (!installed.empty()) already.insert(installed);

    json current = first;
    std::string origin = manifest_url;
    for (int hop = 0; hop < 12; ++hop) {
        const std::string next = current.value("next", std::string());
        if (next.empty()) break;

        const std::string location = resolve_source(next, base_url, api_assets, origin);
        if (!is_url(location)) {
            std::ifstream in(location);
            if (!in) break;
            json following;
            try { in >> following; } catch (const json::exception&) { break; }
            current = following;
            origin = location;
        } else {
            std::string text;
            const long status = fetch_text(curl, github_request(location, token, false), text);
            if (status != 200) break;
            json following;
            try { following = json::parse(text); } catch (const json::exception&) { break; }
            current = following;
            origin = location;
        }

        ChainStep step;
        step.version = current.value("target_version", fs::path(next).stem().string());
        step.bytes = current.value("archive_bytes", uint64_t {0});
        step.applied = already.find(step.version) != already.end();
        steps.push_back(std::move(step));
    }
    return steps;
}


uint64_t remote_size(CURL* curl, const std::string& url, const std::string& token, bool api_asset) {
    const Request request = github_request(url, token, api_asset);
    curl_easy_setopt(curl, CURLOPT_URL, request.url.c_str());
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, request.headers);
    curl_easy_setopt(curl, CURLOPT_NOBODY, 1L);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, nullptr);
    apply_protocols(curl, request.headers != nullptr);

    const CURLcode result = curl_easy_perform(curl);
    curl_easy_setopt(curl, CURLOPT_NOBODY, 0L);
    if (result != CURLE_OK) return 0;

    curl_off_t length = 0;
    curl_easy_getinfo(curl, CURLINFO_CONTENT_LENGTH_DOWNLOAD_T, &length);
    return length > 0 ? static_cast<uint64_t>(length) : 0;
}

// Parallel range download for one part. Chunks are claimed from a shared cursor so
// the faster connection takes more of them, and a small ordered window feeds tar in
// file order -- tar cannot see bytes out of order, so the window is what bounds how
// far one connection may run ahead.
constexpr uint64_t kRangeChunk = 8 * 1024 * 1024;
constexpr size_t kRangeWindow = 12;

enum class RangeResult { Ok, Unsupported, Failed };

struct RangeSlot {
    std::vector<char> data;
    size_t filled = 0;
    bool ready = false;
};

struct RangeSink {
    std::vector<char>* data;
    size_t expected;
    size_t filled = 0;
    std::atomic<uint64_t>* counter;
    std::atomic<bool>* abort;
};

size_t write_to_slot(void* contents, size_t size, size_t nmemb, void* userp) {
    auto* sink = static_cast<RangeSink*>(userp);
    const size_t total = size * nmemb;
    if (sink->filled + total > sink->expected) return 0;
    std::memcpy(sink->data->data() + sink->filled, contents, total);
    sink->filled += total;
    sink->counter->fetch_add(total, std::memory_order_relaxed);
    return sink->abort->load(std::memory_order_acquire) ? 0 : total;
}

std::string build_range(uint64_t start, uint64_t end) {
    return std::to_string(start) + "-" + std::to_string(end);
}

RangeResult stream_part_parallel(const std::string& url, const std::string& token, bool api_asset,
                                 uint64_t size, StreamContext& ctx, int connections,
                                 std::string& error) {
    if (size <= kRangeChunk * 2) return RangeResult::Unsupported;

    const uint64_t chunks = (size + kRangeChunk - 1) / kRangeChunk;
    // The window has to absorb the gap between a fast and a slow connection;
    // too small and the fast one stalls on every chunk the slow one owes.
    const size_t window = std::min<size_t>(kRangeWindow, std::max<size_t>(4, connections * 2));

    std::mutex mutex;
    std::condition_variable wake;
    std::vector<RangeSlot> slots(window);
    for (auto& slot : slots) slot.data.resize(kRangeChunk);

    uint64_t next_claim = 0;
    uint64_t emit = 0;
    bool stop = false;
    bool unsupported = false;
    std::string failure;

    std::thread merger([&] {
        std::unique_lock<std::mutex> lock(mutex);
        while (emit < chunks) {
            wake.wait(lock, [&] { return stop || slots[emit % window].ready; });
            if (stop) return;
            RangeSlot& slot = slots[emit % window];
            const size_t bytes = slot.filled;
            lock.unlock();
            const bool pushed = push_ring(ctx, slot.data.data(), bytes);
            lock.lock();
            if (!pushed) {
                stop = true;
                failure = "extraction stopped early, aborting download";
                wake.notify_all();
                return;
            }
            slot.ready = false;
            slot.filled = 0;
            ++emit;
            wake.notify_all();
        }
    });

    auto worker = [&] {
        CURL* handle = curl_easy_init();
        if (handle == nullptr) {
            std::lock_guard<std::mutex> lock(mutex);
            stop = true;
            failure = "curl initialisation failed";
            wake.notify_all();
            return;
        }
        base_curl_options(handle);
        // GitHub's asset CDN refuses HTTP/2 streams that carry a Range header.
        curl_easy_setopt(handle, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_1_1);
        Request request = github_request(url, token, api_asset);

        while (true) {
            uint64_t index = 0;
            {
                std::unique_lock<std::mutex> lock(mutex);
                wake.wait(lock, [&] {
                    return stop || (next_claim < chunks && next_claim < emit + window);
                });
                if (stop || next_claim >= chunks) break;
                index = next_claim++;
            }

            const uint64_t start = index * kRangeChunk;
            const uint64_t end = std::min(size, start + kRangeChunk) - 1;
            const size_t expected = static_cast<size_t>(end - start + 1);
            const std::string range = build_range(start, end);
            bool done = false;

            for (int attempt = 1; attempt <= 3 && !done; ++attempt) {
                RangeSink sink {&slots[index % window].data, expected, 0, ctx.downloaded, ctx.abort};
                curl_easy_setopt(handle, CURLOPT_URL, request.url.c_str());
                curl_easy_setopt(handle, CURLOPT_HTTPHEADER, request.headers);
                curl_easy_setopt(handle, CURLOPT_RANGE, range.c_str());
                curl_easy_setopt(handle, CURLOPT_WRITEFUNCTION, write_to_slot);
                curl_easy_setopt(handle, CURLOPT_WRITEDATA, &sink);
                apply_protocols(handle, request.headers != nullptr);

                const CURLcode result = curl_easy_perform(handle);
                long status = 0;
                curl_easy_getinfo(handle, CURLINFO_RESPONSE_CODE, &status);

                if (result == CURLE_OK && sink.filled == expected) {
                    done = true;
                    break;
                }
                if (status == 200) {
                    std::lock_guard<std::mutex> lock(mutex);
                    stop = true;
                    unsupported = true;
                    wake.notify_all();
                    curl_easy_cleanup(handle);
                    return;
                }
                if (ctx.abort->load(std::memory_order_acquire)) {
                    std::lock_guard<std::mutex> lock(mutex);
                    stop = true;
                    failure = "extraction stopped early, aborting download";
                    wake.notify_all();
                    curl_easy_cleanup(handle);
                    return;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(500 * attempt));
            }

            if (!done) {
                std::lock_guard<std::mutex> lock(mutex);
                stop = true;
                failure = url + " range " + range + " failed";
                wake.notify_all();
                curl_easy_cleanup(handle);
                return;
            }

            {
                std::lock_guard<std::mutex> lock(mutex);
                slots[index % window].filled = expected;
                slots[index % window].ready = true;
            }
            wake.notify_all();
        }
        curl_easy_cleanup(handle);
    };

    std::vector<std::thread> workers;
    for (int i = 0; i < connections; ++i) workers.emplace_back(worker);
    for (auto& thread : workers) thread.join();
    {
        std::lock_guard<std::mutex> lock(mutex);
        if (emit < chunks && !unsupported) stop = true;
        wake.notify_all();
    }
    merger.join();

    if (unsupported) return RangeResult::Unsupported;
    if (!failure.empty()) {
        error = failure;
        return RangeResult::Failed;
    }
    return RangeResult::Ok;
}

// `--status [DIR]`: what is installed, what is applied, and whether a transfer is
// in flight or was interrupted — the console answer to "where did it get to?".
// Where the game's files actually are: count how many of the pack's top-level names
// exist at the install root and inside each folder under it, and take the best match.
// This finds a game that was installed before the record knew its own layout.
fs::path detect_game_root(const fs::path& target, const json& manifest) {
    std::set<std::string> tops;
    if (manifest.contains("structure") && manifest["structure"].is_array()) {
        for (const auto& entry : manifest["structure"]) {
            if (!entry.is_object()) continue;
            const std::string path = entry.value("relative_path", std::string());
            const size_t slash = path.find('/');
            tops.insert(slash == std::string::npos || slash == 0 ? path : path.substr(0, slash));
        }
    }
    if (tops.empty()) return target;

    auto score = [&](const fs::path& candidate) {
        int hits = 0;
        std::error_code ec;
        for (const auto& name : tops) {
            if (fs::exists(candidate / name, ec) && !ec) ++hits;
        }
        return hits;
    };

    const int at_root = score(target);
    int best = at_root;
    fs::path best_path = target;
    std::error_code ec;
    for (const auto& entry : fs::directory_iterator(target, fs::directory_options::skip_permission_denied, ec)) {
        if (ec) break;
        std::error_code type_error;
        if (!entry.is_directory(type_error) || type_error) continue;
        const int hits = score(entry.path());
        if (hits > best) {
            best = hits;
            best_path = entry.path();
        }
    }
    const int needed = std::max(2, static_cast<int>(tops.size()) / 2);
    if (best_path != target && best >= needed) return best_path;
    return target;
}

// What the pack says should be on disk, against what is there. Steam verifies before
// it downloads; this is the same idea, at the granularity of whole files.
struct VerifyCounts {
    uint64_t total = 0;
    uint64_t present = 0;
    uint64_t missing_bytes = 0;
};

VerifyCounts verify_tree(const fs::path& root, const json& manifest) {
    VerifyCounts counts;
    if (!manifest.contains("structure") || !manifest["structure"].is_array()) return counts;
    for (const auto& entry : manifest["structure"]) {
        if (!entry.is_object()) continue;
        const std::string relative = entry.value("relative_path", std::string());
        if (relative.empty()) continue;
        const uint64_t size = entry.value("size_bytes", uint64_t {0});
        ++counts.total;
        std::error_code error;
        const fs::path path = root / relative;
        if (fs::is_regular_file(path, error) && !error) {
            const uint64_t have = fs::file_size(path, error);
            if (!error && (size == 0 || have == size)) {
                ++counts.present;
                continue;
            }
        }
        counts.missing_bytes += size;
    }
    return counts;
}

// A pack made from one level too high carries its own "<name>/" tree. Applied to a
// game that already lives at the root, that leaves a second copy of the game beside
// the real one, so detect it against the install record and move the files up.
std::string unnest_payload(const fs::path& target, const json& manifest, const json& record) {
    if (!manifest.contains("structure") || !manifest["structure"].is_array()) return "";
    const json& structure = manifest["structure"];
    if (structure.empty()) return "";

    std::string prefix;
    for (const auto& entry : structure) {
        if (!entry.is_object()) return "";
        const std::string path = entry.value("relative_path", std::string());
        const size_t slash = path.find('/');
        if (slash == std::string::npos || slash == 0) return "";
        const std::string head = path.substr(0, slash);
        if (prefix.empty()) {
            prefix = head;
        } else if (prefix != head) {
            return "";
        }
    }
    if (prefix.empty()) return "";

    // Only when the existing install does not already sit inside that folder.
    if (!record.contains("structure") || !record["structure"].is_array() ||
        record["structure"].empty()) {
        return "";
    }
    for (const auto& entry : record["structure"]) {
        if (!entry.is_object()) continue;
        const std::string path = entry.value("relative_path", std::string());
        if (path.rfind(prefix + "/", 0) == 0 || path == prefix) return "";
    }

    std::error_code error;
    const fs::path nested = target / prefix;
    if (!fs::is_directory(nested, error) || error) return "";

    uint64_t moved = 0;
    for (const auto& entry : fs::recursive_directory_iterator(
             nested, fs::directory_options::skip_permission_denied, error)) {
        if (error) break;
        const fs::path relative = fs::relative(entry.path(), nested, error);
        if (error) break;
        const fs::path destination = target / relative;
        std::error_code local;
        if (entry.is_directory(local)) {
            fs::create_directories(destination, local);
            continue;
        }
        fs::create_directories(destination.parent_path(), local);
        fs::rename(entry.path(), destination, local);
        if (!local) ++moved;
    }
    std::error_code cleanup;
    fs::remove_all(nested, cleanup);
    if (moved == 0) return "";
    std::cout << "  the payload carried its own \"" << prefix << "/\" folder - moved " << moved
              << " entries up into " << target.string() << std::endl;
    return prefix;
}

// ---- repair: fetch only the parts that hold missing or wrong-sized files ----

struct RepairPlan {
    std::string path;        // relative path inside the game folder
    uint64_t offset = 0;     // byte offset of its tar header in the archive
    uint64_t size = 0;
    int part = 0;
    bool indexed = false;   // the manifest recorded its place
};

// Every member is a 512-byte header plus its size rounded up to 512 bytes, so the
// archive's layout follows from the manifest's own order. Whether that order really
// matches is proved by probing a few headers over HTTP before anything is fetched.
std::vector<RepairPlan> plan_repairs(const fs::path& root, const json& manifest,
                                     const std::vector<uint64_t>& part_sizes) {
    std::vector<RepairPlan> plan;
    if (!manifest.contains("structure") || !manifest["structure"].is_array()) return plan;

    uint64_t offset = 0;
    for (const auto& entry : manifest["structure"]) {
        if (!entry.is_object()) continue;
        const std::string relative = entry.value("relative_path", std::string());
        const uint64_t size = entry.value("size_bytes", uint64_t {0});
        if (!relative.empty()) {
            std::error_code error;
            const fs::path path = root / relative;
            bool ok = false;
            if (fs::is_regular_file(path, error) && !error) {
                const uint64_t have = fs::file_size(path, error);
                ok = !error && (size == 0 || have == size);
            }
            if (!ok) {
                RepairPlan item;
                item.path = relative;
                item.size = size;
                // A pack from this version records the real place of every member;
                // older ones only allow the arithmetic guess, which the probe checks.
                if (entry.contains("offset") && entry.contains("part")) {
                    item.offset = entry.value("offset", uint64_t {0});
                    item.part = entry.value("part", 0);
                    item.indexed = true;
                } else {
                    item.offset = offset;
                    uint64_t boundary = 0;
                    for (size_t i = 0; i < part_sizes.size(); ++i) {
                        boundary += part_sizes[i];
                        if (offset < boundary) {
                            item.part = static_cast<int>(i);
                            break;
                        }
                    }
                }
                plan.push_back(item);
            }
        }
        offset += 512 + ((size + 511) / 512) * 512;
    }
    return plan;
}

size_t append_body(void* data, size_t size, size_t nmemb, void* userp) {
    auto* out = static_cast<std::string*>(userp);
    out->append(static_cast<const char*>(data), size * nmemb);
    return size * nmemb;
}

size_t write_to_file(void* data, size_t size, size_t nmemb, void* userp) {
    return std::fwrite(data, size, nmemb, static_cast<FILE*>(userp)) * size;
}

// fetch `length` bytes at `offset` into out
bool fetch_range(CURL* curl, const Request& request, uint64_t offset, size_t length,
                 std::string& out) {
    out.clear();
    const std::string range = std::to_string(offset) + "-" + std::to_string(offset + length - 1);
    curl_easy_setopt(curl, CURLOPT_URL, request.url.c_str());
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, request.headers);
    curl_easy_setopt(curl, CURLOPT_RANGE, range.c_str());
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, append_body);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &out);
    apply_protocols(curl, request.headers != nullptr);
    const CURLcode result = curl_easy_perform(curl);
    long status = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
    // A range must come back as 206; a plain 200 means the whole part was sent and the
    // offset means nothing.
    return result == CURLE_OK && status == 206;
}

// Fetch one whole part to a file, so the members inside it can be extracted locally.
bool download_part(CURL* curl, const Request& request, const fs::path& destination);

// Append a byte range of one part to an open file.
bool download_range_into(CURL* curl, const Request& request, uint64_t offset, uint64_t length,
                         FILE* out) {
    const std::string range = std::to_string(offset) + "-" + std::to_string(offset + length - 1);
    curl_easy_setopt(curl, CURLOPT_URL, request.url.c_str());
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, request.headers);
    curl_easy_setopt(curl, CURLOPT_RANGE, range.c_str());
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_to_file);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, out);
    apply_protocols(curl, request.headers != nullptr);
    const CURLcode result = curl_easy_perform(curl);
    long status = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
    return result == CURLE_OK && status == 206;
}

// Fetch a byte range of one part straight into a file.
bool download_range(CURL* curl, const Request& request, uint64_t offset, uint64_t length,
                    const fs::path& destination) {
    FILE* file = std::fopen(destination.c_str(), "wb");
    if (file == nullptr) return false;
    const std::string range = std::to_string(offset) + "-" + std::to_string(offset + length - 1);
    curl_easy_setopt(curl, CURLOPT_URL, request.url.c_str());
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, request.headers);
    curl_easy_setopt(curl, CURLOPT_RANGE, range.c_str());
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_to_file);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, file);
    apply_protocols(curl, request.headers != nullptr);
    const CURLcode result = curl_easy_perform(curl);
    std::fclose(file);
    return result == CURLE_OK;
}

// Packs made before the offset index give no way to jump to a member, so walk the
// archive's own headers instead: each one states its size, which makes the next
// header's position exact even with directory entries in between.
bool locate_member(CURL* curl, const std::vector<PartSource>& sources,
                   const std::vector<uint64_t>& part_sizes, const std::string& token,
                   const std::string& wanted, uint64_t& offset_out, int& part_out) {
    std::vector<uint64_t> starts(part_sizes.size(), 0);
    for (size_t i = 1; i < part_sizes.size(); ++i) starts[i] = starts[i - 1] + part_sizes[i - 1];

    uint64_t position = 0;
    int scanned = 0;
    for (size_t index = 0; index < sources.size(); ++index) {
        const uint64_t part_end = starts[index] + part_sizes[index];
        while (position + 512 <= part_end) {
            const Request request = github_request(sources[index].url,
                                                   sources[index].api_asset ? token : "",
                                                   sources[index].api_asset);
            std::string block;
            if (!fetch_range(curl, request, position - starts[index], 512, block) ||
                block.size() < 512) {
                return false;
            }
            if (!is_tar_header(block.data())) {
                position += 512;
                continue;
            }
            std::string name(block.data(), strnlen(block.data(), 100));
            const char type = block[156];
            uint64_t member_size = 0;
            for (int i = 124; i < 136; ++i) {
                const char c = block[i];
                if (c == '\0' || c == ' ') break;
                if (c < '0' || c > '7') { member_size = 0; break; }
                member_size = member_size * 8 + static_cast<uint64_t>(c - '0');
            }
            while (name.rfind("./", 0) == 0) name = name.substr(2);
            if ((type == '0' || type == '\0') && name == wanted) {
                offset_out = position;
                part_out = static_cast<int>(index);
                return true;
            }
            if (++scanned % 2000 == 0) {
                std::cout << "  scanned " << scanned << " members..." << std::endl;
            }
            position += 512 + ((member_size + 511) / 512) * 512;
        }
    }
    return false;
}

// Fetch only the parts holding damaged files and extract those members. Returns true
// when the repair ran, false when the layout could not be proved and the caller
// should fall back to a normal install.
bool repair_install(CURL* curl, const fs::path& target_path, const json& manifest,
                    const std::vector<PartSource>& sources,
                    const std::vector<uint64_t>& part_sizes, const std::string& token) {
    const fs::path root = detect_game_root(target_path, manifest);
    std::vector<RepairPlan> plan = plan_repairs(root, manifest, part_sizes);
    if (plan.empty()) {
        std::cout << "  every file the release lists is already there" << std::endl;
        return true;
    }

    std::vector<uint64_t> starts(part_sizes.size(), 0);
    for (size_t i = 1; i < part_sizes.size(); ++i) starts[i] = starts[i - 1] + part_sizes[i - 1];

    bool any_indexed = false;
    for (const auto& item : plan) {
        if (item.indexed) any_indexed = true;
    }
    if (!any_indexed) {
        // Nothing recorded where these live, so skip the arithmetic probe and walk the
        // archive's headers instead.
        for (auto& item : plan) {
            uint64_t found_offset = 0;
            int found_part = 0;
            std::cout << "  looking for " << item.path << " in the pack" << std::endl;
            if (!locate_member(curl, sources, part_sizes, token, item.path, found_offset,
                               found_part)) {
                std::cout << "  could not find that member in the archive" << std::endl;
                return false;
            }
            item.offset = found_offset;
            item.part = found_part;
        }
    }

    // Prove the layout on one file before trusting offsets: fetch its header block and
    // check it is this very member.
    const RepairPlan& probe = plan.front();
    if (probe.part >= static_cast<int>(sources.size())) return false;
    const PartSource& probe_source = sources[static_cast<size_t>(probe.part)];
    const Request probe_request =
        github_request(probe_source.url, probe_source.api_asset ? token : "", probe_source.api_asset);
    std::string block;
    if (any_indexed) {
        if (!fetch_range(curl, probe_request,
                         probe.offset - starts[static_cast<size_t>(probe.part)], kTarBlock, block) ||
            block.size() < kTarBlock) {
            std::cout << "  cannot read the archive far enough to repair it" << std::endl;
            return false;
        }
    }
    std::string stored(block.data(), block.size() < 100 ? block.size() : 100);
    while (!stored.empty() && stored.back() == '\0') stored.pop_back();
    while (!stored.empty() && stored.front() == '.') stored.erase(stored.begin());
    while (!stored.empty() && stored.front() == '/') stored.erase(stored.begin());
    if (any_indexed && (!is_tar_header(block.data()) || stored != probe.path)) {
        std::cout << "  the archive layout does not match the manifest; falling back to a normal "
                  << "install" << std::endl;
        return false;
    }

    // One member is a header plus its data, and the part it lives in serves ranges, so
    // a repair fetches exactly those bytes - not the part, and never the pack.
    uint64_t fetched = 0;
    uint64_t repaired = 0;
    for (const auto& item : plan) {
        if (item.part >= static_cast<int>(sources.size())) continue;
        const PartSource& source = sources[static_cast<size_t>(item.part)];
        const std::vector<uint64_t>& starts_ref = starts;
        (void)starts_ref;
        const uint64_t length = 512 + ((item.size + 511) / 512) * 512;
        const fs::path temporary = target_path / ".stream-install.member";
        std::cout << "  " << item.path << "  " << ui::bytes(static_cast<double>(item.size))
                  << "  from part " << (item.part + 1) << "  at byte "
                  << (item.offset - starts[static_cast<size_t>(item.part)]) << std::endl;

        // A member can straddle a part boundary, so the slice is read part by part
        // until the header plus the data are complete.
        std::error_code truncate_error;
        fs::remove(temporary, truncate_error);
        uint64_t remaining = length;
        uint64_t position = item.offset;
        for (int index = item.part; index < static_cast<int>(sources.size()) && remaining > 0;
             ++index) {
            const PartSource& piece = sources[static_cast<size_t>(index)];
            const uint64_t part_start = starts[static_cast<size_t>(index)];
            const uint64_t part_end = part_start + part_sizes[static_cast<size_t>(index)];
            if (position >= part_end) continue;
            const uint64_t wanted = std::min(remaining, part_end - position);
            const Request request =
                github_request(piece.url, piece.api_asset ? token : "", piece.api_asset);
            FILE* out = std::fopen(temporary.c_str(), "ab");
            if (out == nullptr) break;
            const bool ok = download_range_into(curl, request, position - part_start, wanted, out);
            std::fclose(out);
            if (!ok) break;
            fetched += wanted;
            remaining -= wanted;
            position += wanted;
        }
        std::error_code size_error;
        const uint64_t got = fs::file_size(temporary, size_error);
        if (remaining > 0 || size_error || got < length) {
            std::error_code ignored;
            fs::remove(temporary, ignored);
            std::cout << "  could not fetch that range" << std::endl;
            return false;
        }
        {
            // tar wants an end-of-archive marker, or it reports the slice as truncated
            // even after writing the file.
            std::ofstream pad(temporary, std::ios::binary | std::ios::app);
            if (pad) {
                const char zeros[1024] = {};
                pad.write(zeros, sizeof zeros);
            }
        }

        std::vector<char*> arguments;
        arguments.push_back(const_cast<char*>("tar"));
        arguments.push_back(const_cast<char*>("-xf"));
        arguments.push_back(const_cast<char*>(temporary.c_str()));
        arguments.push_back(const_cast<char*>("-C"));
        arguments.push_back(const_cast<char*>(root.c_str()));
        arguments.push_back(const_cast<char*>("--no-same-owner"));
        arguments.push_back(const_cast<char*>("--no-same-permissions"));
        arguments.push_back(const_cast<char*>("--overwrite"));
        const std::string member = "./" + item.path;
        arguments.push_back(const_cast<char*>(member.c_str()));
        arguments.push_back(nullptr);

        const pid_t pid = fork();
        if (pid == 0) {
            execvp("tar", arguments.data());
            _exit(127);
        }
        int status = 0;
        waitpid(pid, &status, 0);
        std::error_code ignored;
        fs::remove(temporary, ignored);
        std::error_code created;
        const uint64_t restored = fs::file_size(root / item.path, created);
        if (!created && (item.size == 0 || restored == item.size)) {
            ++repaired;
        } else {
            std::cout << "  tar could not restore " << item.path << std::endl;
        }
        (void)status;
    }

    std::cout << "  repaired " << repaired << " of " << plan.size() << " file(s), fetching "
              << ui::bytes(static_cast<double>(fetched)) << std::endl;
    return true;
}

bool download_part(CURL* curl, const Request& request, const fs::path& destination) {
    FILE* file = std::fopen(destination.c_str(), "wb");
    if (file == nullptr) return false;
    curl_easy_setopt(curl, CURLOPT_URL, request.url.c_str());
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, request.headers);
    curl_easy_setopt(curl, CURLOPT_RANGE, nullptr);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_to_file);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, file);
    apply_protocols(curl, request.headers != nullptr);
    const CURLcode result = curl_easy_perform(curl);
    std::fclose(file);
    return result == CURLE_OK;
}

int print_install_status(const fs::path& target) {
    const ui::Style style = ui::detect();
    std::cout << "\n  " << target.string() << "\n";

    if (!fs::is_directory(target)) {
        std::cout << "  no such folder\n\n";
        return 1;
    }

    json record = json::object();
    {
        std::ifstream in(target / ".stream-install.json");
        if (in) {
            try { in >> record; } catch (const json::exception&) { record = json::object(); }
        }
    }

    if (!record.empty()) {
        std::cout << "  game      " << record.value("game_title", std::string("unknown")) << "\n";
        std::cout << "  version   " << record.value("target_version", std::string("unknown")) << "\n";
        std::string applied;
        if (record.contains("applied") && record["applied"].is_array()) {
            for (const auto& entry : record["applied"]) {
                if (!entry.is_string()) continue;
                if (!applied.empty()) applied += ", ";
                applied += entry.get<std::string>();
            }
        }
        std::cout << "  applied   " << (applied.empty() ? "nothing recorded" : applied) << "\n";
    } else {
        std::cout << "  no install record in this folder\n";
    }

    uint64_t bytes = 0;
    uint64_t files = 0;
    std::error_code ec;
    for (const auto& entry : fs::recursive_directory_iterator(
             target, fs::directory_options::skip_permission_denied, ec)) {
        const std::string name = entry.path().filename().string();
        if (name.rfind(".stream-install", 0) == 0) continue;
        std::error_code size_error;
        if (entry.is_regular_file(size_error) && !size_error) {
            bytes += entry.file_size(size_error);
            ++files;
        }
    }
    std::cout << "  on disk   " << ui::bytes(static_cast<double>(bytes)) << " in " << files << " files\n";

    uint64_t downloaded = 0;
    uint64_t total = 0;
    bool running = false;
    {
        std::ifstream progress(target / ".stream-install.progress");
        std::string line;
        while (std::getline(progress, line)) {
            if (line.rfind("downloaded ", 0) == 0) {
                downloaded = std::strtoull(line.c_str() + 11, nullptr, 10);
                running = true;
            } else if (line.rfind("total ", 0) == 0) {
                total = std::strtoull(line.c_str() + 6, nullptr, 10);
            }
        }
    }

    if (running) {
        std::cout << "  transfer  in progress — " << ui::bytes(static_cast<double>(downloaded));
        if (total > 0) {
            std::cout << " of " << ui::bytes(static_cast<double>(total)) << "  ("
                      << (downloaded * 100 / total) << "%)";
        }
        std::cout << "\n";
        std::cout << "  watch it  stream_install --ui   (or the CLI's own progress line)\n";
    } else {
        int part = -1;
        uint64_t offset = 0;
        {
            std::ifstream state(target / ".stream-install.state");
            std::string line;
            while (std::getline(state, line)) {
                if (line.rfind("part ", 0) == 0) part = std::atoi(line.c_str() + 5);
                else if (line.rfind("offset ", 0) == 0) offset = std::strtoull(line.c_str() + 7, nullptr, 10);
            }
        }
        if (part >= 0) {
            std::cout << "  transfer  interrupted at part " << (part + 1) << ", "
                      << ui::bytes(static_cast<double>(offset)) << " into it\n";
            std::cout << "  resume    rerun the same install command; it continues from there\n";
        } else if (!record.empty()) {
            std::cout << "  transfer  not running\n";
        }
    }
    std::cout << std::endl;
    return 0;
}

// ------------------------- Launcher UI -------------------------
//
// A local page served from the installer itself: no Electron, no Node, no Python.
// The browser is the renderer; this process only answers a handful of JSON
// endpoints and owns the installer child.

constexpr int kDefaultUiPort = 8477;
constexpr int kDefaultPartSizeMb = 2000;

struct PackState {
    pid_t child = -1;
    std::string kind;
    std::string output;
    std::string error;
    int exit_code = 0;
    bool finished = false;
};

// One transfer per install folder. Keyed by the folder so the page can start a
// second game while the first is still streaming, and pause or stop only the one
// it means.
struct InstallJob {
    pid_t child = -1;
    pid_t observer = -1;
    std::string tag;
    std::string dir;
    uint64_t total = 0;
    double rate = 0;
    uint64_t last_bytes = 0;
    std::chrono::steady_clock::time_point last_sample = std::chrono::steady_clock::now();
    std::string error;
    bool done = false;
    bool paused = false;
};

struct UiState {
    std::map<std::string, InstallJob> jobs;
    std::string last_dir;
    PackState pack;
};

uint64_t directory_bytes(const fs::path& root) {
    std::error_code ec;
    uint64_t total = 0;
    for (const auto& entry : fs::recursive_directory_iterator(
             root, fs::directory_options::skip_permission_denied, ec)) {
        const std::string name = entry.path().filename().string();
        if (name.rfind(".stream-install", 0) == 0) continue;
        std::error_code size_error;
        if (entry.is_regular_file(size_error) && !size_error) total += entry.file_size(size_error);
    }
    return total;
}

uint64_t free_bytes(const fs::path& path) {
    fs::path probe = path;
    std::error_code ec;
    while (!probe.empty() && !fs::exists(probe, ec)) probe = probe.parent_path();

    struct statvfs info {};
    if (statvfs(probe.empty() ? "/" : probe.c_str(), &info) != 0) return 0;
    return static_cast<uint64_t>(info.f_bavail) * info.f_frsize;
}

std::string http_get(CURL* curl, const std::string& url, const std::string& token) {
    std::string body;
    const Request request = github_request(url, token, false);
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, request.headers);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_to_string);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &body);
    apply_protocols(curl, request.headers != nullptr);
    curl_easy_perform(curl);
    return body;
}

json list_games(CURL* curl, const std::string& repo, const std::string& token) {
    json games = json::array();
    const std::string body = http_get(
        curl, std::string(kApiBase) + "/repos/" + repo + "/releases?per_page=100", token);
    if (body.empty()) return games;

    json releases = json::array();
    try { releases = json::parse(body); } catch (const json::exception&) { return games; }
    if (!releases.is_array()) return games;

    for (const auto& release : releases) {
        const std::string tag = release.value("tag_name", std::string());
        if (tag.empty()) continue;

        bool has_manifest = false;
        uint64_t size = 0;
        int parts = 0;
        for (const auto& asset : release.value("assets", json::array())) {
            const std::string name = asset.value("name", std::string());
            size += asset.value("size", uint64_t {0});
            if (name == "game_installer.json") has_manifest = true;
            if (name.rfind("game_data.tar.", 0) == 0 || name.rfind("update", 0) == 0) ++parts;
        }
        games.push_back({
            {"installable", has_manifest},
            {"tag", tag},
            {"name", release.value("name", tag)},
            {"size", size},
            {"parts", parts},
            {"updated", release.value("published_at", std::string())},
            {"manifest",
             "https://github.com/" + repo + "/releases/download/" + tag + "/game_installer.json"},
        });
    }
    return games;
}


std::string url_decode(const std::string& raw) {
    std::string out;
    for (size_t i = 0; i < raw.size(); ++i) {
        if (raw[i] == '%' && i + 2 < raw.size()) {
            out += static_cast<char>(std::stoi(raw.substr(i + 1, 2), nullptr, 16));
            i += 2;
        } else if (raw[i] == '+') {
            out += ' ';
        } else {
            out += raw[i];
        }
    }
    return out;
}

std::string query_value(const std::string& path, const std::string& key) {
    const size_t mark = path.find(key + "=");
    if (mark == std::string::npos) return "";
    const size_t start = mark + key.size() + 1;
    const size_t end = path.find('&', start);
    return url_decode(path.substr(start, end == std::string::npos ? std::string::npos : end - start));
}

// The page browses folders through here: no zenity/kdialog needed, and it behaves
// the same on Windows.
json list_folders(const std::string& requested) {
    std::error_code ec;
    fs::path target = requested.empty() ? fs::path(std::getenv("HOME") ? std::getenv("HOME") : "/")
                                        : fs::path(expand_tilde(requested));
    target = fs::absolute(target).lexically_normal();
    if (!fs::is_directory(target, ec)) {
        return {{"error", "not a folder: " + target.string()}};
    }

    std::vector<std::string> dirs;
    for (const auto& entry : fs::directory_iterator(target, fs::directory_options::skip_permission_denied, ec)) {
        std::error_code dir_error;
        if (entry.is_directory(dir_error) && !dir_error) {
            const std::string name = entry.path().filename().string();
            if (!name.empty() && name[0] != '.') dirs.push_back(name);
        }
    }
    std::sort(dirs.begin(), dirs.end());

    const fs::path parent = target.has_parent_path() ? target.parent_path() : target;
    return {{"path", target.string()}, {"parent", parent.string()}, {"dirs", dirs},
            {"free", free_bytes(target)}};
}

// Native picker first: zenity/kdialog where present, otherwise the GTK chooser
// through python3, which is the dialog GNOME (and Nautilus) actually uses. An
// empty result means "no native picker", and the page falls back to its own
// folder browser.
// The GNOME (Files/Nautilus) folder dialog is the XDG portal, not GTK directly.
// This drives it through the installed python-gobject, then falls back to zenity,
// kdialog or a plain GTK chooser. `available` tells the page whether a picker
// really ran, so cancelling one does not open a second.
const char* kPortalPickerScript = R"PY(
import os, sys, urllib.parse
import gi
gi.require_version("Gio", "2.0")
from gi.repository import Gio, GLib

bus = Gio.bus_get_sync(Gio.BusType.SESSION, None)
token = "sgipick%d" % os.getpid()
sender = bus.get_unique_name()[1:].replace(".", "_")
request_path = "/org/freedesktop/portal/desktop/request/%s/%s" % (sender, token)
result = {"path": ""}
loop = GLib.MainLoop()

def on_response(conn, sender_name, path, iface, signal, params):
    response, results = params.unpack()
    uris = results.get("uris", []) if response == 0 else []
    if uris:
        result["path"] = urllib.parse.unquote(urllib.parse.urlparse(uris[0]).path)
    loop.quit()

bus.signal_subscribe("org.freedesktop.portal.Desktop", "org.freedesktop.portal.Request",
                     "Response", request_path, None, 0, on_response)
proxy = Gio.DBusProxy.new_sync(bus, Gio.DBusProxyFlags.NONE, None,
                               "org.freedesktop.portal.Desktop",
                               "/org/freedesktop/portal/desktop",
                               "org.freedesktop.portal.FileChooser", None)
options = {"directory": GLib.Variant("b", True), "handle_token": GLib.Variant("s", token)}
try:
    proxy.call_sync("OpenFile", GLib.Variant("(ssa{sv})", ("", "Choose a folder", options)),
                    Gio.DBusCallFlags.NONE, -1, None)
except Exception:
    sys.exit(1)
GLib.timeout_add_seconds(900, loop.quit)
loop.run()
print(result["path"])
)PY";

bool command_exists(const std::string& name) {
    return std::system(("command -v " + name + " >/dev/null 2>&1").c_str()) == 0;
}

// Some pickers answer "cancelled" with exit 1 (zenity, kdialog), others fail on a
// missing session with the same code. `cancelled_is_one` tells them apart: false
// means only a clean exit counts as having opened a dialog, so a broken XDG portal
// falls through to the next picker instead of being read as a cancel.
std::string run_for_path(const std::string& command, bool& ran, bool cancelled_is_one = true) {
    FILE* pipe = popen(command.c_str(), "r");
    if (pipe == nullptr) return "";
    char buffer[4096];
    std::string out;
    size_t got = 0;
    while ((got = fread(buffer, 1, sizeof buffer, pipe)) > 0) out.append(buffer, got);
    const int status = pclose(pipe);
    ran = cancelled_is_one ? (status == 0 || status == 1) : (status == 0);
    while (!out.empty() && (out.back() == '\n' || out.back() == '\r')) out.pop_back();
    return status == 0 ? out : std::string();
}

json pick_folder(const std::string& home) {
    bool ran = false;

    if (command_exists("python3")) {
        std::error_code ec;
        const fs::path script = fs::temp_directory_path(ec) / (".sgi-portal-" +
                                                              std::to_string(getpid()) + ".py");
        if (!ec) {
            {
                std::ofstream out(script);
                if (out) out << kPortalPickerScript;
            }
            const std::string path =
                run_for_path("python3 " + shell_quote(script.string()) + " 2>/dev/null", ran, false);
            fs::remove(script, ec);
            if (ran) return {{"available", true}, {"path", path}};
        }
    }
    if (command_exists("zenity")) {
        const std::string path = run_for_path("zenity --file-selection --directory 2>/dev/null", ran);
        if (ran) return {{"available", true}, {"path", path}};
    }
    if (command_exists("kdialog")) {
        const std::string path =
            run_for_path("kdialog --getexistingdirectory \"" + home + "\" 2>/dev/null", ran);
        if (ran) return {{"available", true}, {"path", path}};
    }
    if (command_exists("python3")) {
        const char* gtk_script =
            "import gi, os\n"
            "gi.require_version('Gtk', '3.0')\n"
            "from gi.repository import Gtk\n"
            "d = Gtk.FileChooserDialog(title='Choose a folder', action=Gtk.FileChooserAction.SELECT_FOLDER)\n"
            "d.add_buttons('Cancel', Gtk.ResponseType.CANCEL, 'Select', Gtk.ResponseType.OK)\n"
            "d.set_current_folder(os.path.expanduser('~'))\n"
            "r = d.run()\n"
            "print(d.get_filename() or '')\n"
            "d.destroy()\n";
        const std::string path =
            run_for_path("python3 -c " + shell_quote(gtk_script) + " 2>/dev/null", ran, false);
        if (ran) return {{"available", true}, {"path", path}};
    }

    return {{"available", false}, {"path", ""}};
}

// The page used to forget every transfer the moment the launcher restarted, which
// left a running install invisible or shown at a frozen percentage. A running
// stream_install is found by its command line instead.
void discover_jobs(UiState& state) {
    std::error_code error;
    for (const auto& entry : fs::directory_iterator("/proc", error)) {
        if (error) return;
        const std::string name = entry.path().filename().string();
        if (name.empty() || name.find_first_not_of("0123456789") != std::string::npos) continue;
        const pid_t pid = static_cast<pid_t>(std::atoi(name.c_str()));
        if (pid == getpid()) continue;

        std::ifstream command(entry.path() / "cmdline", std::ios::binary);
        if (!command) continue;
        std::string raw((std::istreambuf_iterator<char>(command)), std::istreambuf_iterator<char>());
        std::vector<std::string> arguments;
        std::string current;
        for (char c : raw) {
            if (c == '\0') {
                if (!current.empty()) arguments.push_back(current);
                current.clear();
            } else {
                current += c;
            }
        }
        if (!current.empty()) arguments.push_back(current);
        if (arguments.size() < 3) continue;
        if (arguments[0].size() < 14 ||
            arguments[0].compare(arguments[0].size() - 14, 14, "stream_install") != 0) {
            continue;
        }
        bool skip = false;
        for (const auto& argument : arguments) {
            if (argument == "--ui" || argument == "--check" || argument == "--status") skip = true;
        }
        if (skip) continue;
        const std::string dir = arguments.back();
        if (dir.empty() || dir.front() == '-' || state.jobs.count(dir) != 0) continue;
        if (!fs::exists(fs::path("/proc") / std::to_string(pid) / "fd", error)) continue;

        InstallJob job;
        job.observer = pid;
        job.dir = dir;
        job.tag = fs::path(dir).filename().string();
        state.jobs[dir] = job;
    }
}

// The packer installs beside the launcher, so prefer that copy and let PATH answer
// for a source tree.
std::string sibling_binary(const std::string& name) {
    std::error_code error;
    const fs::path self = fs::read_symlink("/proc/self/exe", error);
    if (!error) {
        const fs::path candidate = self.parent_path() / name;
        std::error_code missing;
        if (fs::exists(candidate, missing) && !missing) return candidate.string();
    }
    return name;
}

void serve_client(int fd, const std::string& method, const std::string& path,
                  const std::string& body, CURL* curl, const std::string& repo,
                  const std::string& token, UiState& state) {
    auto respond = [&](int code, const std::string& type, const std::string& payload) {
        const std::string status = code == 200 ? "200 OK" : (code == 400 ? "400 Bad Request" : "500 Error");
        std::string head = "HTTP/1.1 " + status + "\r\nContent-Type: " + type +
                           "\r\nContent-Length: " + std::to_string(payload.size()) +
                           "\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n";
        const ssize_t ignored = write(fd, head.data(), head.size());
        (void)ignored;
        size_t sent = 0;
        while (sent < payload.size()) {
            const ssize_t n = write(fd, payload.data() + sent, payload.size() - sent);
            if (n <= 0) break;
            sent += static_cast<size_t>(n);
        }
    };
    auto respond_json = [&](const json& value) { respond(200, "application/json", value.dump()); };

    const std::string asked_dir = query_value(path, "dir");
    const std::string watch_dir = asked_dir.empty() ? state.last_dir : asked_dir;

    // A job is running while its child has not been reaped; reaping here keeps the
    // page's view honest without a background thread.
    auto reap_job = [](InstallJob& job) {
        if (job.child <= 0) {
            // A transfer this launcher did not start: it is running for as long as
            // its process exists.
            if (job.observer > 0) {
                std::error_code gone;
                if (fs::exists(fs::path("/proc") / std::to_string(job.observer), gone)) return true;
                job.observer = -1;
                job.done = true;
                return false;
            }
            return false;
        }
        int status = 0;
        const pid_t waited = waitpid(job.child, &status, WNOHANG);
        if (waited == 0) return true;
        job.child = -1;
        if (WIFSIGNALED(status)) {
            job.error = "stopped";
            std::cout << "  [launcher] stopped the transfer into " << job.dir << std::endl;
        } else if (WIFEXITED(status) && WEXITSTATUS(status) == 130) {
            // The installer turns Ctrl-C into an interrupted exit; say so rather than
            // calling it a failure.
            job.error = "interrupted";
            std::cout << "  [launcher] the transfer into " << job.dir << " was interrupted"
                      << std::endl;
        } else if (WIFEXITED(status) && WEXITSTATUS(status) == 143) {
            job.error = "stopped";
            std::cout << "  [launcher] stopped the transfer into " << job.dir << std::endl;
        } else if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
            job.error = "the installer exited with an error";
            std::cout << "  [launcher] the installer for " << job.dir << " exited with an error"
                      << std::endl;
        } else {
            job.done = true;
            std::cout << "  [launcher] install finished into " << job.dir << std::endl;
        }
        return false;
    };
    auto job_snapshot = [&](InstallJob& job, bool detailed) {
        const bool running = reap_job(job);
        uint64_t bytes = 0;
        uint64_t published_total = 0;
        int resume_percent = -1;
        int resume_part = 0;
        int resume_parts = 0;
        {
            std::ifstream progress(fs::path(job.dir) / ".stream-install.progress");
            std::string line;
            while (std::getline(progress, line)) {
                if (line.rfind("downloaded ", 0) == 0) {
                    bytes = std::strtoull(line.c_str() + 11, nullptr, 10);
                } else if (line.rfind("total ", 0) == 0) {
                    published_total = std::strtoull(line.c_str() + 6, nullptr, 10);
                } else if (line.rfind("resume ", 0) == 0) {
                    // resume <percent> <part> <parts>: where a rerun would pick up.
                    std::istringstream fields(line.substr(7));
                    fields >> resume_percent >> resume_part >> resume_parts;
                }
            }
        }
        if (detailed && bytes == 0 && !job.dir.empty()) bytes = directory_bytes(job.dir);
        if (published_total > 0) job.total = published_total;
        int part = 0;
        int parts = 0;
        {
            std::ifstream in(fs::path(job.dir) / ".stream-install.state");
            std::string line;
            while (std::getline(in, line)) {
                if (line.rfind("part ", 0) == 0) part = std::atoi(line.c_str() + 5);
                if (line.rfind("parts ", 0) == 0) parts = std::atoi(line.c_str() + 6);
            }
        }
        const auto now = std::chrono::steady_clock::now();
        const double elapsed = std::chrono::duration<double>(now - job.last_sample).count();
        if (running && elapsed > 0.5) {
            const long long delta = static_cast<long long>(bytes) - static_cast<long long>(job.last_bytes);
            const double instant = static_cast<double>(delta) / elapsed;
            // 5 GB/s is not a download, it is a measurement artefact (a resumed tree,
            // a directory being rewritten). Ignore it rather than print nonsense.
            if (delta >= 0 && instant < 5e9) {
                job.rate = job.rate <= 0 ? instant : job.rate * 0.6 + instant * 0.4;
                job.last_bytes = bytes;
                job.last_sample = now;
            }
        }
        bool paused = job.paused;
        if (running && job.observer > 0) {
            std::ifstream stat(fs::path("/proc") / std::to_string(job.observer) / "stat");
            std::string line;
            std::getline(stat, line);
            const size_t close = line.rfind(')');
            if (close != std::string::npos && close + 2 < line.size() && line[close + 2] == 'T') {
                paused = true;
            }
        }
        json out = {{"dir", job.dir},
                    {"tag", job.tag},
                    {"paused", paused},
                    {"running", running},
                    {"bytes", bytes},
                    {"total", job.total},
                    {"rate", job.rate},
                    {"part", part + 1},
                    {"parts", parts},
                    {"resume_percent", resume_percent},
                    {"resume_part", resume_part},
                    {"resume_parts", resume_parts},
                    {"done", job.done},
                    {"error", job.error}};
        return out;
    };

    if (method == "GET" && (path == "/" || path == "/index.html")) {
        respond(200, "text/html; charset=utf-8", kLauncherHtml);
        return;
    }
    if (path == "/api/games") {
        respond_json({{"repo", repo}, {"games", list_games(curl, repo, token)}});
        return;
    }
    if (path.rfind("/api/caps", 0) == 0) {
        respond_json({{"connections", true}, {"pause", true}, {"port", 0}});
        return;
    }
    if (path.rfind("/api/home", 0) == 0) {
        const char* home = std::getenv("HOME");
        respond_json({{"home", home != nullptr ? home : ""}});
        return;
    }
    if (path.rfind("/api/space", 0) == 0) {
        std::string target;
        const size_t mark = path.find("path=");
        if (mark != std::string::npos) {
            std::string raw = path.substr(mark + 5);
            for (size_t i = 0; i < raw.size(); ++i) {
                if (raw[i] == '%' && i + 2 < raw.size()) {
                    target += static_cast<char>(std::stoi(raw.substr(i + 1, 2), nullptr, 16));
                    i += 2;
                } else if (raw[i] == '+') {
                    target += ' ';
                } else {
                    target += raw[i];
                }
            }
        }
        respond_json({{"free", target.empty() ? 0 : free_bytes(expand_tilde(target))}});
        return;
    }
    if (path.rfind("/api/ls", 0) == 0) {
        respond_json(list_folders(query_value(path, "path")));
        return;
    }
    if (path == "/api/pick-folder" && method == "POST") {
        const char* home = std::getenv("HOME");
        respond_json(pick_folder(home != nullptr ? home : "/"));
        return;
    }
    if (path.rfind("/api/install", 0) == 0 && method == "POST") {
        json request;
        try { request = json::parse(body); } catch (const json::exception&) {
            respond_json({{"ok", false}, {"error", "bad request"}});
            return;
        }
        const std::string manifest = request.value("manifest", std::string());
        const std::string dir = request.value("dir", std::string());
        const int connections = std::max(1, std::min(8, request.value("connections", 1)));
        const bool force = request.value("force", false);
        if (manifest.empty() || dir.empty()) {
            respond_json({{"ok", false}, {"error", "pick a release and a folder first"}});
            return;
        }
        {
            auto existing = state.jobs.find(dir);
            if (existing != state.jobs.end() && reap_job(existing->second)) {
                respond_json({{"ok", false},
                              {"error", "a transfer into that folder is still running"}});
                return;
            }
        }

        std::string text;
        const long status = fetch_text(curl, github_request(manifest, token, false), text);
        uint64_t total = 0;
        if (status == 200) {
            try {
                json m = json::parse(text);
                total = m.value("total_uncompressed_bytes", uint64_t {0});
            } catch (const json::exception&) { }
        }

        const pid_t pid = fork();
        if (pid == 0) {
            // An ignored SIGINT survives exec, so the child has to take it back or
            // Ctrl-C in this terminal would leave the transfer running with no way
            // to stop it from the keyboard.
            signal(SIGINT, SIG_DFL);
            signal(SIGQUIT, SIG_DFL);
            // The child keeps the launcher's stdout and stderr, so the installer's
            // own progress line is what the terminal that started the window shows.
            std::string arg_connections = std::to_string(connections);
            if (force) {
                execl("/proc/self/exe", "stream_install", "--connections", arg_connections.c_str(),
                      "--force", manifest.c_str(), dir.c_str(), static_cast<char*>(nullptr));
            } else {
                execl("/proc/self/exe", "stream_install", "--connections", arg_connections.c_str(),
                      manifest.c_str(), dir.c_str(), static_cast<char*>(nullptr));
            }
            _exit(127);
        }
        if (pid < 0) {
            respond_json({{"ok", false}, {"error", "cannot start the installer"}});
            return;
        }

        std::cout << "\n  [launcher] installing " << request.value("tag", std::string()) << " into "
                  << dir << "\n  [launcher] the installer's own progress follows below"
                  << std::endl;
        InstallJob& job = state.jobs[dir];
        job.child = pid;
        job.observer = -1;
        job.dir = dir;
        job.tag = request.value("tag", std::string());
        job.total = total;
        job.rate = 0;
        // Seed with what is already on disk: on a resumed install the first delta
        // would otherwise be the whole existing tree divided by one second.
        job.last_bytes = directory_bytes(dir);
        job.last_sample = std::chrono::steady_clock::now();
        job.error.clear();
        job.done = false;
        job.paused = false;
        state.last_dir = dir;
        respond_json({{"ok", true}});
        return;
    }
    if (path == "/api/repair" && method == "POST") {
        json request;
        try { request = json::parse(body); } catch (const json::exception&) {
            respond_json({{"ok", false}, {"error", "bad request"}});
            return;
        }
        const std::string manifest = request.value("manifest", std::string());
        const std::string dir = request.value("dir", std::string());
        if (manifest.empty() || dir.empty()) {
            respond_json({{"ok", false}, {"error", "pick a release and a folder first"}});
            return;
        }
        const pid_t pid = fork();
        if (pid == 0) {
            signal(SIGINT, SIG_DFL);
            signal(SIGQUIT, SIG_DFL);
            execl("/proc/self/exe", "stream_install", "--repair", manifest.c_str(), dir.c_str(),
                  static_cast<char*>(nullptr));
            _exit(127);
        }
        if (pid < 0) {
            respond_json({{"ok", false}, {"error", "cannot start the repair"}});
            return;
        }
        std::cout << "\n  [launcher] verifying " << dir << " and repairing what is missing"
                  << std::endl;
        InstallJob& job = state.jobs[dir];
        job.child = pid;
        job.observer = -1;
        job.dir = dir;
        job.tag = request.value("tag", std::string());
        job.total = 0;
        job.rate = 0;
        job.last_bytes = 0;
        job.last_sample = std::chrono::steady_clock::now();
        job.error.clear();
        job.done = false;
        job.paused = false;
        state.last_dir = dir;
        respond_json({{"ok", true}});
        return;
    }
    if (path.rfind("/api/jobs", 0) == 0) {
        discover_jobs(state);
        json list = json::array();
        for (auto& entry : state.jobs) list.push_back(job_snapshot(entry.second, false));
        respond_json({{"jobs", list}});
        return;
    }
    if ((path.rfind("/api/pause", 0) == 0 || path.rfind("/api/resume", 0) == 0) && method == "POST") {
        const bool pause = path.rfind("/api/pause", 0) == 0;
        discover_jobs(state);
        auto entry = state.jobs.find(asked_dir.empty() ? state.last_dir : asked_dir);
        bool paused = false;
        if (entry != state.jobs.end()) {
            const pid_t target =
                entry->second.child > 0 ? entry->second.child : entry->second.observer;
            if (target > 0) {
                kill(target, pause ? SIGSTOP : SIGCONT);
                entry->second.paused = pause;
                paused = pause;
            }
        }
        respond_json({{"ok", true}, {"paused", paused}});
        return;
    }
    if (path.rfind("/api/stop", 0) == 0 && method == "POST") {
        discover_jobs(state);
        auto entry = state.jobs.find(asked_dir.empty() ? state.last_dir : asked_dir);
        if (entry != state.jobs.end()) {
            const pid_t target =
                entry->second.child > 0 ? entry->second.child : entry->second.observer;
            if (target > 0) {
                std::cout << "  [launcher] stopping the installer for " << entry->second.dir
                          << std::endl;
                kill(target, SIGTERM);
            }
        }
        respond_json({{"ok", true}});
        return;
    }
    if (path.rfind("/api/log", 0) == 0) {
        size_t want = 40;
        const std::string tail = query_value(path, "tail");
        if (!tail.empty()) want = std::min<size_t>(400, std::strtoul(tail.c_str(), nullptr, 10));

        json lines = json::array();
        if (!watch_dir.empty()) {
            std::ifstream in(fs::path(watch_dir) / ".stream-install.log");
            std::string all((std::istreambuf_iterator<char>(in)),
                            std::istreambuf_iterator<char>());
            for (char& c : all) {
                if (c == '\r') c = '\n';
            }
            std::vector<std::string> parts;
            std::string current;
            for (char c : all) {
                if (c == '\n') {
                    if (!current.empty()) parts.push_back(current);
                    current.clear();
                } else {
                    current += c;
                }
            }
            if (!current.empty()) parts.push_back(current);
            const size_t start = parts.size() > want ? parts.size() - want : 0;
            for (size_t i = start; i < parts.size(); ++i) lines.push_back(parts[i]);
        }
        respond_json({{"lines", lines}});
        return;
    }
    if (path == "/api/pack" && method == "POST") {
        json request;
        try { request = json::parse(body); } catch (const json::exception&) {
            respond_json({{"ok", false}, {"error", "bad request"}});
            return;
        }
        const std::string kind = request.value("kind", std::string("game"));
        const std::string source = request.value("source", std::string());
        const std::string output = request.value("output", std::string());
        const std::string version = request.value("version", std::string());
        const std::string removed = request.value("removed", std::string());
        const std::string link = request.value("link", std::string());
        int part_mb = request.value("part_mb", kDefaultPartSizeMb);
        if (part_mb <= 0) part_mb = kDefaultPartSizeMb;

        if (source.empty()) {
            respond_json({{"ok", false}, {"error", "choose the folder to pack"}});
            return;
        }
        if (kind != "batch" && output.empty()) {
            respond_json({{"ok", false}, {"error", "choose where the parts should go"}});
            return;
        }
        std::error_code missing;
        if (!fs::is_directory(fs::path(source), missing) || missing) {
            respond_json({{"ok", false}, {"error", source + " is not a folder"}});
            return;
        }
        if (!removed.empty() && !fs::exists(fs::path(removed))) {
            respond_json({{"ok", false}, {"error", removed + " does not exist"}});
            return;
        }
        if (state.pack.child > 0 && !state.pack.finished) {
            int status = 0;
            if (waitpid(state.pack.child, &status, WNOHANG) == 0) {
                respond_json({{"ok", false}, {"error", "a pack is still running"}});
                return;
            }
            state.pack.child = -1;
        }

        std::vector<std::string> arguments;
        if (kind == "update") {
            arguments.push_back("--payload");
            if (!version.empty()) {
                arguments.push_back("--target-version");
                arguments.push_back(version);
            }
            if (!removed.empty()) {
                arguments.push_back("--removed");
                arguments.push_back(removed);
            }
            if (!link.empty()) {
                arguments.push_back("--link");
                arguments.push_back(link);
            }
            arguments.push_back(source);
            arguments.push_back(output);
            arguments.push_back(std::to_string(part_mb));
        } else if (kind == "batch") {
            arguments.push_back("--batch");
            arguments.push_back(source);
            if (!link.empty()) {
                arguments.push_back("--link");
                arguments.push_back(link);
            }
        } else {
            arguments.push_back(source);
            arguments.push_back(output);
            arguments.push_back(std::to_string(part_mb));
        }

        const std::string tool = sibling_binary("pack_game");
        const pid_t pid = fork();
        if (pid == 0) {
            signal(SIGINT, SIG_DFL);
            signal(SIGQUIT, SIG_DFL);
            // Same rule as the installer child: the packer keeps this terminal, so its
            // own header and bar are what the person sees while it works.
            std::vector<char*> argv;
            argv.push_back(const_cast<char*>("pack_game"));
            for (const auto& argument : arguments) argv.push_back(const_cast<char*>(argument.c_str()));
            argv.push_back(nullptr);
            execvp(tool.c_str(), argv.data());
            execv(tool.c_str(), argv.data());
            _exit(127);
        }
        if (pid < 0) {
            respond_json({{"ok", false}, {"error", "cannot start the packer"}});
            return;
        }

        std::string shown = "pack_game";
        for (const auto& argument : arguments) shown += " " + shell_quote(argument);
        std::cout << "\n  [launcher] " << shown << std::endl;

        state.pack.child = pid;
        state.pack.kind = kind;
        state.pack.output = kind == "batch" ? source + "/packed" : output;
        state.pack.error.clear();
        state.pack.exit_code = 0;
        state.pack.finished = false;
        respond_json({{"ok", true}});
        return;
    }
    if (path.rfind("/api/pack/status", 0) == 0) {
        bool running = false;
        if (state.pack.child > 0) {
            int status = 0;
            const pid_t waited = waitpid(state.pack.child, &status, WNOHANG);
            if (waited == 0) {
                running = true;
            } else {
                state.pack.child = -1;
                state.pack.finished = true;
                state.pack.exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
                if (state.pack.exit_code != 0) {
                    state.pack.error = "the packer exited with an error";
                    std::cout << "  [launcher] the packer exited with an error" << std::endl;
                } else {
                    std::cout << "  [launcher] pack finished into " << state.pack.output << std::endl;
                }
            }
        }
        respond_json({{"running", running},
                      {"finished", state.pack.finished},
                      {"exit", state.pack.exit_code},
                      {"kind", state.pack.kind},
                      {"output", state.pack.output},
                      {"error", state.pack.error}});
        return;
    }
    if (path.rfind("/api/pack/stop", 0) == 0 && method == "POST") {
        if (state.pack.child > 0) {
            std::cout << "  [launcher] stopping the packer" << std::endl;
            kill(state.pack.child, SIGTERM);
        }
        respond_json({{"ok", true}});
        return;
    }
    if (path.rfind("/api/status", 0) == 0) {
        auto entry = state.jobs.find(watch_dir);
        if (entry == state.jobs.end()) {
            InstallJob unknown;
            unknown.dir = watch_dir;
            respond_json(job_snapshot(unknown, true));
            return;
        }
        respond_json(job_snapshot(entry->second, true));
        return;
    }

    respond(400, "text/plain", "not found");
}

int run_gtk_window(const std::string& repo);
int run_webview_window(const std::string& title, const std::string& url);

// Runs the launcher page in a WebKitGTK window: the server is started as a child of
// this process on a free port, and the view loads exactly what a browser would.
int run_page_window(const std::string& repo) {
    for (int port = kDefaultUiPort; port < kDefaultUiPort + 12; ++port) {
        const pid_t child = fork();
        if (child == 0) {
            signal(SIGINT, SIG_DFL);
            signal(SIGQUIT, SIG_DFL);
            const std::string text = std::to_string(port);
            execl("/proc/self/exe", "stream_install", "--ui", "--repo", repo.c_str(),
                  "--port", text.c_str(), static_cast<char*>(nullptr));
            _exit(127);
        }
        if (child < 0) return -1;

        int listener = -1;
        for (int attempt = 0; attempt < 60 && listener < 0; ++attempt) {
            struct timespec pause_time {0, 50000000};
            nanosleep(&pause_time, nullptr);
            listener = socket(AF_INET, SOCK_STREAM, 0);
            sockaddr_in address {};
            address.sin_family = AF_INET;
            address.sin_port = htons(static_cast<uint16_t>(port));
            address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            if (connect(listener, reinterpret_cast<sockaddr*>(&address), sizeof address) != 0) {
                close(listener);
                listener = -1;
            }
        }
        if (listener < 0) {
            kill(child, SIGTERM);
            continue;
        }
        close(listener);
        const std::string url = "http://127.0.0.1:" + std::to_string(port) + "/";
        const int result = run_webview_window("Stream Game Installer", url);
        kill(child, SIGTERM);
        return result;
    }
    return -1;
}

// One Ctrl-C asks the running transfers to stop; a second one quits the launcher.
volatile sig_atomic_t g_launcher_interrupts = 0;
void on_launcher_interrupt(int) { g_launcher_interrupts = g_launcher_interrupts + 1; }

int run_launcher_ui(const std::string& repo, int port) {
    const std::string token = github_token();
    if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK) fail("curl initialisation failed");
    CURL* curl = curl_easy_init();
    if (curl == nullptr) fail("curl initialisation failed");
    base_curl_options(curl);

    int listener = -1;
    int chosen = port;
    // Whatever is first in the list may already be taken by an older run or another
    // app; walk forward rather than making the user find a flag.
    for (int attempt = 0; attempt < 12 && listener < 0; ++attempt) {
        chosen = port + attempt;
        listener = socket(AF_INET, SOCK_STREAM, 0);
        if (listener < 0) fail("cannot create a socket");
        int reuse = 1;
        setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof reuse);

        sockaddr_in address {};
        address.sin_family = AF_INET;
        address.sin_port = htons(static_cast<uint16_t>(chosen));
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (bind(listener, reinterpret_cast<sockaddr*>(&address), sizeof address) != 0) {
            close(listener);
            listener = -1;
        }
    }
    if (listener < 0) fail("no free port near " + std::to_string(port) + "; pass --port N");
    listen(listener, 16);
    port = chosen;

    // Ctrl-C belongs to whatever transfer is streaming: the launcher keeps serving
    // the page, so cancelling one leaves you free to start another. A second one
    // quits.
    {
        struct sigaction action {};
        action.sa_handler = on_launcher_interrupt;
        sigemptyset(&action.sa_mask);
        // No SA_RESTART: accept() has to come back so the loop can see the flag.
        action.sa_flags = 0;
        sigaction(SIGINT, &action, nullptr);
    }

    const std::string url = "http://127.0.0.1:" + std::to_string(port) + "/";
    std::cout << "  Stream Game Installer launcher\n  " << url
              << "\n  Ctrl-C stops the running transfers, Ctrl-C again quits\n"
              << std::endl;

    std::thread opener([url] {
        std::this_thread::sleep_for(std::chrono::milliseconds(400));
        const std::string command = "xdg-open " + shell_quote(url) + " >/dev/null 2>&1";
        const int ignored = std::system(command.c_str());
        (void)ignored;
    });
    opener.detach();

    UiState state;
    while (true) {
        if (g_launcher_interrupts > 0) {
            const int seen = g_launcher_interrupts;
            g_launcher_interrupts = 0;
            if (seen == 1) {
                bool stopped = false;
                for (auto& entry : state.jobs) {
                    if (entry.second.child > 0) {
                        kill(entry.second.child, SIGTERM);
                        stopped = true;
                    }
                }
                std::cout << "  [launcher] " << (stopped ? "stopped the running transfers" : "nothing to stop")
                          << "; Ctrl-C again or close the window to quit" << std::endl;
                continue;
            }
            std::cout << "  [launcher] closing" << std::endl;
            break;
        }
        const int client = accept(listener, nullptr, nullptr);
        if (client < 0) continue;

        std::string request;
        char buffer[8192];
        ssize_t got = 0;
        while ((got = read(client, buffer, sizeof buffer)) > 0) {
            request.append(buffer, static_cast<size_t>(got));
            if (request.find("\r\n\r\n") != std::string::npos) break;
            if (request.size() > 1 << 20) break;
        }

        const size_t first_space = request.find(' ');
        const size_t second_space = request.find(' ', first_space + 1);
        const std::string method = first_space == std::string::npos ? "" : request.substr(0, first_space);
        const std::string path =
            second_space == std::string::npos ? "/" : request.substr(first_space + 1,
                                                                    second_space - first_space - 1);

        std::string body;
        const size_t header_end = request.find("\r\n\r\n");
        if (header_end != std::string::npos) {
            const size_t length_mark = request.find("Content-Length:");
            if (length_mark != std::string::npos) {
                const size_t length = std::strtoul(request.c_str() + length_mark + 15, nullptr, 10);
                body = request.substr(header_end + 4);
                while (body.size() < length) {
                    const ssize_t more = read(client, buffer, sizeof buffer);
                    if (more <= 0) break;
                    body.append(buffer, static_cast<size_t>(more));
                }
            }
        }

        serve_client(client, method, path, body, curl, repo, token, state);
        close(client);
    }
    return 0;
}

[[noreturn]] void follow_next(const json& manifest, const std::string& base_url,
                              const std::map<std::string, GitHubAsset>& api_assets,
                              const std::string& manifest_url, const fs::path& target_path) {
    const std::string next = manifest.value("next", std::string());
    if (next.empty()) fail("follow_next called without a next");

    const std::string following = resolve_source(next, base_url, api_assets, manifest_url);

    if (following == manifest_url) fail("manifest points at itself as the next update");

    // Say plainly what just finished and what happens next: a chain of four updates
    // otherwise looks like one long download that never ends.
    const std::string title = manifest.value("game_title", std::string("the game"));
    const std::string version = manifest.value("target_version", std::string());
    if (manifest.value("patch", false)) {
        std::cout << "\n  " << title;
        if (!version.empty()) std::cout << " " << version;
        std::cout << " is patched - on to the next update: " << next << std::endl;
    } else {
        std::cout << "\n  " << title << " is installed - now applying the updates that came "
                  << "with this release, starting with " << next << std::endl;
    }

    const std::string self = "/proc/self/exe";
    execl(self.c_str(), self.c_str(), following.c_str(), target_path.c_str(),
          static_cast<char*>(nullptr));
    fail("cannot hand over to the next update at " + following);
}

int main(int argc, char* argv[]) {
    std::signal(SIGPIPE, SIG_IGN);
    std::signal(SIGINT, on_interrupt);

    const ui::Style style = ui::detect();

    std::vector<std::string> args;
    bool check_only = false;
    bool force_reinstall = false;
    bool ui_mode = false;
    bool gui_mode = false;
    bool webview_mode = false;
    bool ask_install = false;
    bool status_mode = false;
    int ui_port = kDefaultUiPort;
    std::string ui_repo = "Methusan105/Games-and-Programs";
    int connections = 1;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--check") {
            check_only = true;
            continue;
        }
        if (arg == "--force") {
            force_reinstall = true;
            continue;
        }
        if (arg == "--status") {
            status_mode = true;
            continue;
        }
        if (arg == "--ui") {
            ui_mode = true;
            continue;
        }
        if (arg == "--gui") {
            gui_mode = true;
            continue;
        }
        if (arg == "--webview") {
            webview_mode = true;
            continue;
        }
        if (arg == "--repair") {
            g_repair_mode = true;
            continue;
        }
        if (arg == "--ask") {
            // The menu asks in the terminal, so an empty command line has to mean
            // "prompt me", not "open the window".
            ask_install = true;
            continue;
        }
        if (arg == "--port") {
            if (i + 1 >= argc) fail("--port needs a number");
            ui_port = std::atoi(argv[++i]);
            continue;
        }
        if (arg == "--repo") {
            if (i + 1 >= argc) fail("--repo needs owner/name");
            ui_repo = argv[++i];
            continue;
        }
        if (arg == "--connections") {
            if (i + 1 >= argc) fail("--connections needs a number");
            connections = std::atoi(argv[++i]);
            continue;
        }
        args.emplace_back(arg);
    }

    for (const std::string& arg : args) {
        if (arg == "--version") {
            std::cout << "stream_install " << kVersion << std::endl;
            return 0;
        }
        if (arg == "--help" || arg == "-h") {
            std::cout << "Usage: stream_install [--ui [--port N] [--repo OWNER/NAME]]\n"
                      << "       stream_install [--check] [--connections N] [SOURCE] [INSTALL_DIR]\n\n"
                      << "With no arguments the launcher window opens in your browser.\n"
                      << "--ask            prompt for a release and a folder in this terminal\n"
                      << "--repair         check every file against the release and fetch only the\n"
                      << "                 parts holding the missing or wrong-sized ones\n"
                      << "--status [DIR]   report what is installed there, what is applied, and\n"
                      << "                 whether a transfer is running or was interrupted\n"
                      << "--ui             serve the launcher on 127.0.0.1\n"
                      << "--gui            the GTK window (default when a display is present)\n"
                      << "--repo OWNER/NAME  repository whose releases are listed\n"
                      << "--connections N  parallel range connections per part (default 1). Only\n"
                      << "                 helps when one connection is being throttled.\n"
                      << "--check  report whether the release is newer than what is installed, then\n"
                      << "         exit without downloading; prints UP-TO-DATE or UPDATE-AVAILABLE.\n"
                      << "SOURCE is a GitHub release URL, a manifest URL, or a local game_installer.json.\n"
                      << "An interrupted run leaves .stream-install.state in the target; rerunning the\n"
                      << "same command resumes at the last member boundary instead of starting over.\n\n"
                      << "Private repositories need a token in GH_TOKEN or GITHUB_TOKEN; the token is\n"
                      << "only ever sent to api.github.com.\n";
            return 0;
        }
    }

    if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK) fail("curl initialisation failed");

    CURL* curl = curl_easy_init();
    if (curl == nullptr) fail("curl initialisation failed");
    base_curl_options(curl);

    if (status_mode) {
        return print_install_status(fs::absolute(expand_tilde(args.empty() ? "." : args.front())));
    }

    // With no arguments: a window if one can be drawn, the browser otherwise.
    if (args.empty() && !ask_install && !ui_mode) {
        if (run_page_window(ui_repo) == 0) return 0;
    }
    if (webview_mode) {
        if (run_page_window(ui_repo) != 0) {
            std::cerr << "  this build has no WebKit window; use --ui" << std::endl;
            return 1;
        }
        return 0;
    }
    if (gui_mode) {
        if (run_gtk_window(ui_repo) != 0) {
            std::cerr << "  this build has no GTK window; use --ui for the browser" << std::endl;
            return 1;
        }
        return 0;
    }
    if (ui_mode || (args.empty() && !ask_install)) {
        return run_launcher_ui(ui_repo, ui_port);
    }

    std::string input_source = args.empty() ? "" : args.front();
    std::string install_dir = args.size() >= 2 ? args[1] : "";

    if (input_source.empty()) {
        std::cout << "Enter GitHub Release URL, manifest URL, or local JSON path: " << std::flush;
        std::getline(std::cin, input_source);
    }
    if (input_source.empty()) fail("no source given");

    const std::string token = github_token();

    std::string base_url;
    fs::path base_dir;
    std::string manifest_url;
    bool manifest_is_api_asset = false;
    std::map<std::string, GitHubAsset> api_assets;
    std::string github_repo;
    std::string github_tag;

    if (is_url(input_source)) {
        const bool is_release_url = parse_github_release_url(input_source, github_repo, github_tag);

        if (is_release_url && !token.empty()) {
            long status = 0;
            api_assets = fetch_release_assets(curl, github_repo, github_tag, token, status);
            if (status != 200) {
                std::cerr << "Warning: GitHub API lookup for " << github_repo << " " << github_tag
                          << " returned " << status
                          << "; falling back to public download URLs." << std::endl;
                api_assets.clear();
            }
        }

        if (!api_assets.empty()) {
            const auto manifest_asset = api_assets.find("game_installer.json");
            if (manifest_asset == api_assets.end()) {
                fail("release " + github_repo + " " + github_tag +
                     " has no game_installer.json asset");
            }
            manifest_url = manifest_asset->second.api_url;
            manifest_is_api_asset = true;
        } else {
            std::string source = input_source;
            const size_t tag_pos = source.find("/releases/tag/");
            if (tag_pos != std::string::npos) {
                source.replace(tag_pos, std::strlen("/releases/tag/"), "/releases/download/");
                if (source.back() != '/') source += '/';
                source += "game_installer.json";
            }
            manifest_url = source;

            const size_t last_slash = source.find_last_of('/');
            if (last_slash == std::string::npos) fail("cannot derive a base URL from " + source);
            base_url = source.substr(0, last_slash + 1);
        }
    } else {
        const fs::path manifest_path = fs::absolute(expand_tilde(input_source));
        base_dir = manifest_path.parent_path();
        manifest_url = manifest_path.string();
    }

    std::string manifest_text;
    if (is_url(manifest_url)) {
        std::cout << "Fetching manifest from: " << manifest_url << std::endl;
        const long status =
            fetch_text(curl, github_request(manifest_url, manifest_is_api_asset ? token : "",
                                            manifest_is_api_asset),
                       manifest_text);
        if (status != 200) {
            std::string reason = "failed to fetch " + manifest_url + " (status " +
                                 std::to_string(status) + ")";
            if (status == 404 && manifest_url.rfind("https://github.com/", 0) == 0) {
                reason += token.empty()
                              ? "; private repositories need GH_TOKEN or GITHUB_TOKEN set"
                              : "; the token may lack access to this repository";
            }
            fail(reason);
        }
    } else {
        std::ifstream in(manifest_url);
        if (!in) fail("cannot read " + manifest_url);
        manifest_text.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    }

    json manifest;
    try {
        manifest = json::parse(manifest_text);
    } catch (const json::exception& error) {
        fail(std::string("manifest is not valid JSON: ") + error.what());
    }

    std::string game_title = manifest.value("game_title", "Installed_Game");
    uint64_t expected_bytes =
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

    // Update check: compare the release's manifest against what this directory
    // recorded when it was installed, and stop before touching anything.
    if (check_only) {
        const std::string remote = manifest.value("created_utc", std::string());
        std::ifstream record_in(target_path / ".stream-install.json");
        json record = json::object();
        if (record_in) {
            try { record_in >> record; } catch (const json::exception&) { record = json::object(); }
        }
        const std::string installed = record.value("created_utc", std::string());

        if (!record_in && installed.empty()) {
            std::cout << "  no install record in " << target_path.string()
                      << "; cannot tell which version is installed" << std::endl;
            return 3;
        }
        const std::string installed_version = record.value("target_version", std::string());
        const std::string released_version = manifest.value("target_version", std::string());

        // A named version is the authority when both sides have one; two packs made
        // in the same second share a timestamp, which is not the same as being equal.
        if (!installed_version.empty() && !released_version.empty()) {
            if (installed_version == released_version) {
                std::cout << "  UP-TO-DATE " << installed_version << std::endl;
                return 0;
            }
            std::cout << "  UPDATE-AVAILABLE installed " << installed_version << " -> released "
                      << released_version << std::endl;
            const std::string base = manifest.value("update_base", std::string());
            if (manifest.value("patch", false) && !base.empty() && base != "unknown") {
                std::cout << "  this release is a patch pack for base " << base << std::endl;
            }
            return 1;
        }

        if (installed == remote && !remote.empty()) {
            std::cout << "  UP-TO-DATE " << remote << std::endl;
            return 0;
        }

        std::cout << "  UPDATE-AVAILABLE installed " << (installed.empty() ? "unknown" : installed)
                  << " -> released " << (remote.empty() ? "unknown" : remote) << std::endl;
        if (manifest.value("patch", false)) {
            std::cout << "  this release is a patch pack for base "
                      << manifest.value("update_base", std::string("unknown")) << std::endl;
        }
        return 1;
    }

    // A release can carry one patch per base version. If what is installed matches
    // one of them, take that patch instead of the full pack.
    const auto offered = manifest.find("updates");
    if (!check_only && offered != manifest.end() && offered->is_array() && !offered->empty()) {
        json record = json::object();
        std::ifstream record_in(target_path / ".stream-install.json");
        if (record_in) {
            try { record_in >> record; } catch (const json::exception&) { record = json::object(); }
        }
        const std::string installed = record.value("created_utc", std::string());
        const std::string installed_id = record.value("base_id", std::string());

        for (const auto& entry : *offered) {
            const std::string entry_id = entry.value("base_id", std::string());
            const bool matches = !installed_id.empty() && !entry_id.empty()
                                     ? entry_id == installed_id
                                     : entry.value("base", std::string()) == installed;
            if (installed.empty() || !matches) continue;

            const std::string relative = entry.value("manifest", std::string());
            std::string location;
            bool api_asset = false;
            if (!api_assets.empty()) {
                const auto asset = api_assets.find(relative);
                if (asset == api_assets.end()) continue;
                location = asset->second.api_url;
                api_asset = true;
            } else if (!base_url.empty()) {
                location = base_url + relative;
            } else if (is_url(manifest_url)) {
                const size_t slash = manifest_url.find_last_of('/');
                if (slash == std::string::npos) continue;
                location = manifest_url.substr(0, slash + 1) + relative;
            } else {
                location = (fs::path(manifest_url).parent_path() / relative).string();
            }

            json patch;
            bool loaded = false;
            if (is_url(location)) {
                std::string text;
                const long status = fetch_text(curl, github_request(location, api_asset ? token : "",
                                                                    api_asset),
                                               text);
                if (status == 200) {
                    try { patch = json::parse(text); loaded = true; } catch (const json::exception&) {}
                }
            } else {
                std::ifstream in(location);
                if (in) {
                    try { in >> patch; loaded = true; } catch (const json::exception&) {}
                }
            }

            if (!loaded) {
                std::cerr << "  could not fetch the patch for the installed base; using the full pack"
                          << std::endl;
                break;
            }

            std::cout << "  using patch " << relative << " for installed base " << installed
                      << std::endl;
            manifest = patch;
            game_title = manifest.value("game_title", game_title);
            expected_bytes = manifest.value(
                "archive_bytes", manifest.value("total_uncompressed_bytes", expected_bytes));
            break;
        }
    }

    ResumePoint resume = load_resume(target_path, game_title);

    // A resumed run has already transferred everything before its checkpoint. Seed
    // the progress counter with that, or the bar restarts at 0% and a resume looks
    // exactly like a fresh install.
    uint64_t resume_seed = 0;
    if (resume.valid) {
        const std::vector<std::string> all = manifest_parts(manifest);
        std::vector<uint64_t> sizes;
        bool sizes_known = true;
        for (const auto& entry : manifest["archive_parts"]) {
            const uint64_t size = entry.is_object() ? entry.value("size_bytes", uint64_t {0}) : 0;
            sizes.push_back(size);
            if (size == 0) sizes_known = false;
        }
        if (sizes_known) {
            for (int i = 0; i < resume.part && i < static_cast<int>(sizes.size()); ++i) {
                resume_seed += sizes[static_cast<size_t>(i)];
            }
            resume_seed += resume.offset;
        } else {
            std::error_code ec;
            for (const auto& entry :
                 fs::recursive_directory_iterator(target_path,
                                                  fs::directory_options::skip_permission_denied,
                                                  ec)) {
                const std::string name = entry.path().filename().string();
                if (name.rfind(".stream-install", 0) == 0) continue;
                std::error_code size_error;
                if (entry.is_regular_file(size_error) && !size_error) {
                    resume_seed += entry.file_size(size_error);
                }
            }
        }

        std::cout << "Resuming: part " << (resume.part + 1) << " of " << all.size() << " at byte "
                  << resume.offset;
        if (resume_seed > 0) {
            std::cout << "  (" << ui::bytes(static_cast<double>(resume_seed))
                      << " already transferred)";
        }
        std::cout << std::endl;
    }

    const std::vector<std::string> parts = manifest_parts(manifest);
    std::vector<PartSource> sources;
    sources.reserve(parts.size());

    for (const std::string& part : parts) {
        PartSource source;
        if (!api_assets.empty()) {
            const auto asset = api_assets.find(part);
            if (asset == api_assets.end()) {
                fail("release " + github_repo + " " + github_tag + " has no asset named " + part);
            }
            source.url = asset->second.api_url;
            source.api_asset = true;
        } else if (!base_url.empty()) {
            source.url = is_url(part) ? part : base_url + part;
        } else if (is_url(part)) {
            source.url = part;
        } else {
            source.url = (base_dir / part).string();
        }
        sources.push_back(std::move(source));
    }

    const std::string target_version = manifest.value("target_version", std::string());
    if (!check_only) {
        json record = json::object();
        std::ifstream record_in(target_path / ".stream-install.json");
        if (record_in) {
            try { record_in >> record; } catch (const json::exception&) { record = json::object(); }
        }
        const std::string installed_version = record.value("target_version", std::string());

        // Nothing to fetch when the pack's own file list is already there with the
        // right sizes - a base pack has no version to compare, so trust the files.
        if (!force_reinstall && !manifest.value("patch", false) &&
            manifest.contains("structure") && !manifest["structure"].empty()) {
            const fs::path where = detect_game_root(target_path, manifest);
            const VerifyCounts counts = verify_tree(where, manifest);
            if (counts.total > 0 && counts.present == counts.total) {
                std::cout << "  verified " << counts.total << " files already on disk - nothing to "
                          << "download" << std::endl;
                write_install_record(target_path, game_title,
                                     manifest.value("created_utc", std::string()),
                                     manifest.value("archive_bytes", uint64_t {0}), manifest);
                clear_resume(target_path);
                if (!manifest.value("next", std::string()).empty()) {
                    follow_next(manifest, base_url, api_assets, manifest_url, target_path);
                }
                std::cout << "  " << game_title << " is ready to play" << std::endl;
                return 0;
            }
            // A handful of wrong files is not a reason to stream the pack: fetch those
            // members instead, when the pack carries their offsets.
            if (counts.present > 0 && counts.present < counts.total &&
                (counts.total - counts.present) <= 100) {
                bool indexed = true;
                for (const auto& entry : manifest["structure"]) {
                    if (!entry.is_object() || !entry.contains("offset") || !entry.contains("part")) {
                        indexed = false;
                        break;
                    }
                }
                if (indexed) {
                    const std::vector<uint64_t> sizes_for_repair = [&] {
                        std::vector<uint64_t> out;
                        for (const auto& entry : manifest["archive_parts"]) {
                            out.push_back(entry.is_object()
                                              ? entry.value("size_bytes", uint64_t {0})
                                              : 0);
                        }
                        return out;
                    }();
                    if (repair_install(curl, target_path, manifest, sources, sizes_for_repair, token)) {
                        write_install_record(target_path, game_title,
                                             manifest.value("created_utc", std::string()),
                                             manifest.value("archive_bytes", uint64_t {0}),
                                             manifest);
                        clear_resume(target_path);
                        if (!manifest.value("next", std::string()).empty()) {
                            follow_next(manifest, base_url, api_assets, manifest_url, target_path);
                        }
                        std::cout << "  " << game_title << " is ready to play" << std::endl;
                        return 0;
                    }
                }
            }

            if (counts.present > 0) {
                std::cout << "  checked the folder: " << counts.present << " of " << counts.total
                          << " files already there";
                if (counts.missing_bytes > 0) {
                    std::cout << ", " << ui::bytes(static_cast<double>(counts.missing_bytes))
                              << " missing";
                }
                std::cout << std::endl;

                // A split-tar pack streams whole, so a near-complete folder cannot fetch
                // just the gaps. Treat it as installed rather than dragging 158 GB again,
                // and say which files are short.
                const uint64_t near_complete =
                    counts.total >= 20 && counts.present * 100 >= counts.total * 99;
                if (near_complete && !manifest.value("next", std::string()).empty()) {
                    std::cout << "  " << (counts.total - counts.present)
                              << " file(s) short of the base pack; carrying on to the updates "
                              << "instead of streaming it again" << std::endl;
                    write_install_record(target_path, game_title,
                                         manifest.value("created_utc", std::string()),
                                         manifest.value("archive_bytes", uint64_t {0}), manifest);
                    clear_resume(target_path);
                    follow_next(manifest, base_url, api_assets, manifest_url, target_path);
                }
            }
        }

        // An installed game pointed at a base pack should never re-download the base:
        // the base's next is where the machine actually needs to go.
        if (!installed_version.empty() && !force_reinstall && !manifest.value("patch", false) &&
            !manifest.value("next", std::string()).empty()) {
            std::cout << "  " << installed_version << " is already installed; skipping the base pack"
                      << std::endl;
            follow_next(manifest, base_url, api_assets, manifest_url, target_path);
        }

        // Any step this folder has already applied is skipped, so pointing a v479
        // install at the base cannot walk it backwards through the chain.
        bool step_applied = (!target_version.empty() && installed_version == target_version);
        if (!step_applied && record.contains("applied") && record["applied"].is_array()) {
            for (const auto& done : record["applied"]) {
                if (done.is_string() && done.get<std::string>() == target_version) step_applied = true;
            }
        }

        if (!manifest.value("next", std::string()).empty()) {
            const auto chain =
                preview_chain(curl, manifest, base_url, api_assets, manifest_url, token, record);
            if (!chain.empty()) {
                std::cout << "\n  this release carries updates:\n";
                uint64_t pending = 0;
                for (const auto& step : chain) {
                    std::cout << "    " << step.version;
                    if (step.bytes > 0) std::cout << "  " << ui::bytes(static_cast<double>(step.bytes));
                    if (step.applied) {
                        std::cout << "  (already applied)";
                    } else {
                        pending += step.bytes;
                    }
                    std::cout << "\n";
                }
                if (pending > 0) {
                    std::cout << "  they will be applied automatically after the base  ("
                              << ui::bytes(static_cast<double>(pending)) << " more)\n";
                } else {
                    std::cout << "  all of them are already applied\n";
                }
            }
        }

        if (step_applied && !target_version.empty()) {
            if (!manifest.value("next", std::string()).empty()) {
                std::cout << "  already at " << target_version << "; looking for the next update"
                          << std::endl;
                follow_next(manifest, base_url, api_assets, manifest_url, target_path);
            }
            std::cout << "  already at " << target_version << "; nothing to do" << std::endl;
            return 0;
        }
    }

    const std::string applies_to = manifest.value("applies_to", std::string());
    if (!applies_to.empty()) {
        std::cout << "  this update expects: " << applies_to << std::endl;
    }

    ui::header(style, game_title,
               ui::bytes(static_cast<double>(expected_bytes)) + "  " + ui::dot(style) + "  " +
                   std::to_string(sources.size()) + " part" + (sources.size() == 1 ? "" : "s") +
                   "  " + ui::dot(style) + "  " + target_path.string());

    // Where the game actually lives. A base packed from one level too high lands in
    // its own folder, and the updates packed from inside it carry no prefix, so they
    // have to be applied inside that folder or they pile up beside the game.
    fs::path extract_into = target_path;
    if (manifest.value("patch", false)) {
        json existing = json::object();
        std::ifstream record_in(target_path / ".stream-install.json");
        if (record_in) {
            try { record_in >> existing; } catch (const json::exception&) { existing = json::object(); }
        }
        std::string root = existing.value("root_prefix", std::string());
        if (root.empty()) {
            // No record of the layout: compare the pack's paths with the folders that
            // are really there.
            const fs::path detected = detect_game_root(target_path, manifest);
            if (detected != target_path) {
                const fs::path relative = fs::relative(detected, target_path);
                if (!relative.empty()) root = relative.string();
            }
        }
        if (!root.empty() && fs::is_directory(target_path / root)) {
            // Follow the game rather than the payload's shape: if the update's top
            // level names are not in the install root but are inside the folder the
            // game lives in, that folder is where they belong.
            std::set<std::string> tops;
            if (manifest.contains("structure") && manifest["structure"].is_array()) {
                for (const auto& entry : manifest["structure"]) {
                    if (!entry.is_object()) continue;
                    const std::string path = entry.value("relative_path", std::string());
                    const size_t slash = path.find('/');
                    if (slash != std::string::npos && slash > 0) tops.insert(path.substr(0, slash));
                }
            }
            bool at_root = false, in_game = !tops.empty();
            for (const auto& name : tops) {
                if (fs::exists(target_path / name)) at_root = true;
                if (!fs::exists(target_path / root / name)) in_game = false;
            }
            if (!at_root && in_game) {
                extract_into = target_path / root;
                std::cout << "  this game lives in \"" << root << "/\" - applying the update there"
                          << std::endl;
            }
        }
    }

    int pipefd[2];
    if (pipe2(pipefd, O_CLOEXEC) == -1) fail(std::string("pipe2 failed: ") + std::strerror(errno));
    fcntl(pipefd[1], F_SETPIPE_SZ, 1048576);

    const pid_t pid = fork();
    if (pid == -1) fail(std::string("fork failed: ") + std::strerror(errno));
    if (pid == 0) {
        close(pipefd[1]);
        dup2(pipefd[0], STDIN_FILENO);
        close(pipefd[0]);
        // --overwrite, never --skip-old-files: a run killed before its first
        // checkpoint leaves no state file, and skipping the half-written files
        // then keeps them truncated while reporting success. Rerunning an
        // install is meant to repair it.
        execlp("tar", "tar", "-xf", "-", "-b", "512", "--no-same-owner",
               "--no-same-permissions", "--overwrite", "-C", extract_into.c_str(),
               static_cast<char*>(nullptr));
        std::perror("cannot run tar");
        _exit(127);
    }

    close(pipefd[0]);
    const int pipe_write_fd = pipefd[1];

    // A patch that only deletes files has no archive to stream; hand tar the
    // end-of-archive marker so it exits cleanly instead of failing on EOF.
    if (sources.empty()) {
        const std::vector<char> end_of_archive(1024, '\0');
        if (write(pipe_write_fd, end_of_archive.data(), end_of_archive.size()) !=
            static_cast<ssize_t>(end_of_archive.size())) {
            fail("cannot hand tar an empty archive");
        }
    }

    // Manifests from before 5.23 carried part names only, and their sizes are what
    // decide where a resumed transfer sits. Ask the server rather than trusting the
    // extracted tree, which drifts from the archive as updates pile up.
    std::vector<uint64_t> part_sizes;
    bool part_sizes_known = !sources.empty();
    for (const auto& entry : manifest["archive_parts"]) {
        const uint64_t size = entry.is_object() ? entry.value("size_bytes", uint64_t {0}) : 0;
        part_sizes.push_back(size);
        if (size == 0) part_sizes_known = false;
    }
    if (!part_sizes_known && part_sizes.size() == sources.size() &&
        (resume.valid || expected_bytes == 0)) {
        // Only a resume or a manifest without a byte total needs this: a fresh
        // install would otherwise spend 82 HEAD requests on numbers it will not use.
        part_sizes_known = true;
        for (size_t i = 0; i < sources.size(); ++i) {
            if (part_sizes[i] > 0) continue;
            const uint64_t size = remote_size(curl, sources[i].url,
                                              sources[i].api_asset ? token : "",
                                              sources[i].api_asset);
            if (size == 0) {
                part_sizes_known = false;
                break;
            }
            part_sizes[i] = size;
        }
    }
    if (g_repair_mode && !check_only) {
        const json spare = json::object();
        (void)spare;
        if (repair_install(curl, target_path, manifest, sources, part_sizes, token)) {
            write_install_record(target_path, game_title,
                                 manifest.value("created_utc", std::string()),
                                 manifest.value("archive_bytes", uint64_t {0}), manifest);
            std::cout << "  " << game_title << " is ready to play" << std::endl;
            return 0;
        }
    }

    if (part_sizes_known) {
        if (resume.valid && resume.part > 0) {
            uint64_t exact = resume.offset;
            for (int i = 0; i < resume.part && i < static_cast<int>(part_sizes.size()); ++i) {
                exact += part_sizes[static_cast<size_t>(i)];
            }
            resume_seed = exact;
        }
        uint64_t sum = 0;
        for (uint64_t size : part_sizes) sum += size;
        if (sum > 0 && (expected_bytes == 0 || resume.valid)) expected_bytes = sum;
    }

    auto ring = std::make_unique<RingBuffer>();
    std::atomic<uint64_t> delivered {0};
    std::atomic<int> current_part {0};
    std::atomic<uint64_t> part_base {0};
    std::atomic<uint64_t> downloaded {resume_seed};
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
                delivered.fetch_add(chunk.size, std::memory_order_relaxed);
            }
            if (download_complete.load(std::memory_order_acquire)) {
                if (!drained) return;
                continue;
            }
            if (!drained) std::this_thread::sleep_for(std::chrono::microseconds(50));
        }
    });

    ui::Progress progress(style, game_title);
    const fs::path progress_file = target_path / ".stream-install.progress";
    std::atomic<bool> tracking {true};
    std::thread progress_tracker([&] {
        const auto tick = std::chrono::milliseconds(200);
        auto previous_time = std::chrono::steady_clock::now();
        uint64_t previous_bytes = downloaded.load(std::memory_order_relaxed);
        double smoothed = 0.0;
        auto last_print = previous_time;

        while (tracking.load(std::memory_order_acquire) &&
               !download_complete.load(std::memory_order_acquire)) {
            std::this_thread::sleep_for(tick);

            const auto now = std::chrono::steady_clock::now();
            const uint64_t current = downloaded.load(std::memory_order_relaxed);
            const double seconds = std::chrono::duration<double>(now - previous_time).count();
            if (seconds > 0.0) {
                const double instant = static_cast<double>(current - previous_bytes) / seconds;
                smoothed = (smoothed <= 0.0) ? instant : smoothed * 0.7 + instant * 0.3;
            }
            previous_bytes = current;
            previous_time = now;

            // Publish the counters for the launcher before any tty-only gating: the
            // child's stderr is not a terminal, and reading this file costs one open
            // where walking a 60 GB tree on every poll cost 1.5 s.
            {
                std::ofstream out(progress_file, std::ios::trunc);
                if (out) {
                    out << "downloaded " << current << "\n"
                        << "total " << expected_bytes << "\n";
                    if (g_resume_percent >= 0) {
                        out << "resume " << static_cast<int>(g_resume_percent) << " "
                            << static_cast<int>(g_resume_part) << " "
                            << static_cast<int>(g_resume_parts) << "\n";
                    }
                }
            }

            if (expected_bytes == 0 || current == 0) continue;
            if (!style.live &&
                std::chrono::duration<double>(now - last_print).count() < 10.0) {
                continue;
            }
            last_print = now;

            // Rounding a part short of the end used to sit at 100% with an ETA of 0s
            // while downloads continued; hold it at 99 until the last byte is in.
            double fraction =
                std::min(1.0, static_cast<double>(current) / static_cast<double>(expected_bytes));
            if (fraction >= 1.0 && current < expected_bytes) fraction = 0.99;
            const double remaining = expected_bytes > current
                                         ? static_cast<double>(expected_bytes - current)
                                         : 0.0;
            const std::string eta =
                (smoothed > 0.0 && remaining > 0.0) ? ui::duration(remaining / smoothed) : "--";

            progress.render(fraction,
                            ui::bytes(static_cast<double>(current)) + " / " +
                                ui::bytes(static_cast<double>(expected_bytes)),
                            ui::rate(smoothed) + "  " + ui::dot(style) + "  ETA " + eta);
        }

        progress.finish_line();
    });

    TarScanner scanner;
    StreamContext ctx {ring.get(), &downloaded, &abort, &scanner};
    bool range_supported = connections > 1;
    std::string error;

    // Checkpoint what tar has certainly consumed, not what has been downloaded:
    // bytes still in the ring or the pipe are not on disk yet, so the recorded
    // offset is deliberately behind and the resumed stream re-syncs forward.
    std::mutex checkpoint_mutex;
    std::condition_variable checkpoint_wake;
    std::atomic<bool> checkpointing {true};
    std::thread checkpointer([&] {
        std::unique_lock<std::mutex> lock(checkpoint_mutex);
        while (checkpointing.load(std::memory_order_acquire)) {
            checkpoint_wake.wait_for(lock, std::chrono::seconds(2));
            if (!checkpointing.load(std::memory_order_acquire)) break;
            const int best_part = scanner.header_part();
            if (best_part >= 0) {
                const int part = current_part.load(std::memory_order_relaxed);
                const bool here = scanner.have() && best_part == part;
                save_resume(target_path, game_title, best_part, scanner.header_offset(),
                            scanner.header_offset(), false);
                if (expected_bytes > 0) {
                    // Byte accounting, not part sizes: older manifests list the parts
                    // by name only, which used to make every percentage 0.
                    uint64_t base = 0;
                    if (part_sizes_known) {
                        for (int i = 0; i < best_part && i < static_cast<int>(part_sizes.size()); ++i) {
                            base += part_sizes[static_cast<size_t>(i)];
                        }
                    } else if (here) {
                        base = part_base.load(std::memory_order_relaxed);
                    }
                    const uint64_t reached = base + scanner.header_offset();
                    const int percent = static_cast<int>(
                        std::min<uint64_t>(100, reached * 100 / expected_bytes));
                    g_resume_percent = percent;
                    g_resume_part = best_part + 1;
                    g_resume_parts = static_cast<int>(sources.size());
                }
            }
        }
    });

    for (size_t index = 0; index < sources.size(); ++index) {
        if (abort.load(std::memory_order_acquire)) break;

        const PartSource& source = sources[index];
        if (resume.valid && static_cast<int>(index) < resume.part) continue;

        current_part.store(static_cast<int>(index), std::memory_order_relaxed);
        delivered.store(0, std::memory_order_relaxed);

        uint64_t start_offset = 0;
        if (resume.valid && static_cast<int>(index) == resume.part) {
            start_offset = resume.offset;
            std::cout << "  part " << (index + 1) << " of " << sources.size()
                      << ": resuming at member boundary " << start_offset << std::endl;
        }

        scanner.set_part(static_cast<int>(index));
        scanner.reset(start_offset);
        if (resume.valid && static_cast<int>(index) == resume.part) resume.valid = false;
        // The counter already includes the byte this part resumes at, so take it off
        // or the checkpoint would count that offset twice.
        part_base.store(downloaded.load(std::memory_order_relaxed) - start_offset,
                        std::memory_order_relaxed);

        if (!is_url(source.url)) {
            const fs::path local_path = source.url;
            if (!stream_local_file(local_path, ctx)) {
                error = abort.load(std::memory_order_acquire)
                            ? "extraction stopped early, aborting read"
                            : "cannot read " + local_path.string();
            }
            if (!error.empty() || abort.load(std::memory_order_acquire)) break;
            continue;
        }

        bool completed = false;

        if (connections > 1 && range_supported) {
            const uint64_t part_size = remote_size(curl, source.url,
                                                   source.api_asset ? token : "", source.api_asset);
            if (part_size > 0) {
                std::string range_error;
                const RangeResult result =
                    stream_part_parallel(source.url, source.api_asset ? token : "",
                                         source.api_asset, part_size, ctx, connections, range_error);
                if (result == RangeResult::Ok) {
                    completed = true;
                } else if (result == RangeResult::Unsupported) {
                    range_supported = false;
                    std::cerr << "\n  this server ignores range requests; continuing on one connection"
                              << std::endl;
                } else {
                    error = range_error;
                }
            }
        }

        // Where this part resumes from, and how much of it has arrived since, so a
        // dropped connection continues mid-part instead of restarting it.
        const uint64_t part_start_offset = start_offset;
        uint64_t part_received = 0;

        for (int attempt = 1; !completed && attempt <= kMaxPartRetries; ++attempt) {
            const uint64_t before = downloaded.load(std::memory_order_relaxed);

            const Request request =
                github_request(source.url, source.api_asset ? token : "", source.api_asset);
            const std::string range = std::to_string(start_offset) + "-";
            curl_easy_setopt(curl, CURLOPT_URL, request.url.c_str());
            curl_easy_setopt(curl, CURLOPT_HTTPHEADER, request.headers);
            curl_easy_setopt(curl, CURLOPT_RANGE, start_offset > 0 ? range.c_str() : nullptr);
            curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_to_ring);
            curl_easy_setopt(curl, CURLOPT_WRITEDATA, &ctx);
            apply_protocols(curl, request.headers != nullptr);

            const CURLcode result = curl_easy_perform(curl);
            long status = 0;
            curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);

            if (result == CURLE_OK) {
                completed = true;
                break;
            }
            if (abort.load(std::memory_order_acquire)) {
                error = "extraction stopped early, aborting download";
                break;
            }
            if (downloaded.load(std::memory_order_relaxed) != before) {
                // A dropped connection is not a reason to bin the run. Take the bytes
                // that arrived, re-request the asset (which hands back a fresh signed
                // redirect) and continue the range from the byte after them.
                part_received += downloaded.load(std::memory_order_relaxed) - before;
                start_offset = part_start_offset + part_received;
                if (attempt == kMaxPartRetries) {
                    error = source.url + " failed mid-stream (" + curl_easy_strerror(result) +
                            "); rerun the same command to resume from the last checkpoint";
                    break;
                }
                const int backoff_ms = std::min(8000, 500 * (1 << (attempt - 1)));
                std::cerr << "\n  connection dropped (" << curl_easy_strerror(result)
                          << "); re-requesting part " << (index + 1) << " from byte "
                          << start_offset << ", attempt " << (attempt + 1) << "/"
                          << kMaxPartRetries << std::endl;
                std::this_thread::sleep_for(std::chrono::milliseconds(backoff_ms));
                continue;
            }
            if (start_offset > 0 && status == 200) {
                error = source.url + " ignored the range request; rerun the same command to resume";
                break;
            }
            if (attempt == kMaxPartRetries) {
                error = source.url + " failed after " + std::to_string(kMaxPartRetries) +
                        " attempts (" + curl_easy_strerror(result) + ", status " +
                        std::to_string(status) + ")";
                break;
            }
            const int backoff_ms = std::min(8000, 500 * (1 << (attempt - 1)));
            std::cerr << "\nRetrying in " << backoff_ms << " ms (attempt " << attempt << "/"
                      << kMaxPartRetries << "): " << curl_easy_strerror(result) << std::endl;
            std::this_thread::sleep_for(std::chrono::milliseconds(backoff_ms));
        }
        if (!completed && error.empty()) error = source.url + " was not downloaded";
        if (completed) {
            // No checkpoint here: only the scanner knows a point tar can rejoin, and
            // the next part may well begin in the middle of a file.
        }
        if (!error.empty() || abort.load(std::memory_order_acquire)) break;
    }

    download_complete.store(true, std::memory_order_release);
    pipe_writer.join();

    checkpointing.store(false, std::memory_order_release);
    checkpoint_wake.notify_all();
    checkpointer.join();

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

    if (!restore_symlinks(manifest, target_path, error)) fail(error);

    size_t removed_count = 0;
    if (!apply_removals(manifest, target_path, removed_count, error)) fail(error);
    if (removed_count > 0) {
        std::cout << "  removed " << removed_count << " file"
                  << (removed_count == 1 ? "" : "s") << " the update dropped" << std::endl;
    }

    {
        json existing = json::object();
        std::ifstream record_in(target_path / ".stream-install.json");
        if (record_in) {
            try { record_in >> existing; } catch (const json::exception&) { existing = json::object(); }
        }
        unnest_payload(target_path, manifest, existing);
    }

    write_install_record(target_path, game_title, manifest.value("created_utc", std::string()),
                         manifest.value("archive_bytes", uint64_t {0}), manifest);
    clear_resume(target_path);

    if (!manifest.value("next", std::string()).empty()) {
        follow_next(manifest, base_url, api_assets, manifest_url, target_path);
    }

    const double elapsed =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - start_time).count();
    const uint64_t member_count = manifest.contains("structure") && manifest["structure"].is_array()
                                      ? manifest["structure"].size()
                                      : 0;
    const uint64_t transferred =
        expected_bytes > resume_seed ? expected_bytes - resume_seed : 0;
    const std::string rate = elapsed > 0.0
                                 ? ui::rate(static_cast<double>(transferred) / elapsed)
                                 : std::string("--");

    ui::summary(style,
                (target_version.empty() ? std::string() : ("now " + target_version + "  " +
                                                           ui::dot(style) + "  ")) +
                    "Installed " + std::to_string(member_count) + " files  " + ui::dot(style) +
                    "  " + ui::bytes(static_cast<double>(expected_bytes)) + "  in  " +
                    ui::duration(elapsed) + "  (" + rate + ")",
                target_path.string());

    // The last manifest in a chain has nothing to follow, so this is where the run
    // really ends.
    if (manifest.value("patch", false)) {
        std::cout << "  all updates applied - " << game_title << " is up to date and ready to play"
                  << std::endl;
    } else {
        std::cout << "  " << game_title << " is ready to play" << std::endl;
    }
    std::cout << std::endl;
    return 0;
}
