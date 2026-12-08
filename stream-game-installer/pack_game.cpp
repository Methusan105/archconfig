#include <algorithm>
#include <atomic>
#include <array>
#include <map>
#include <set>
#include <chrono>
#include <cctype>
#include <cstdint>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

#include <sys/wait.h>
#include <unistd.h>

#include <nlohmann/json.hpp>

#include "ui.hpp"

namespace fs = std::filesystem;
using json = nlohmann::json;

namespace {

constexpr const char* kVersion = "5.23.28";
constexpr const char* kPartPrefix = "game_data.tar.";
constexpr int kDefaultPartSizeMb = 2000;

// The launcher menu keeps SIGINT blocked so a cancelled pack does not take the
// menu with it; installing a handler here overrides that, and the parts already
// written stay on disk for a rerun.
void on_interrupt(int) {
    const char message[] =
        "\n  interrupted - the parts written so far are kept; rerun to finish\n";
    const ssize_t ignored = write(STDERR_FILENO, message, sizeof message - 1);
    (void)ignored;
    _exit(130);
}

[[noreturn]] void fail(const std::string& message) {
    std::cerr << "Error: " << message << std::endl;
    std::exit(1);
}

std::string expand_tilde(const std::string& path) {
    if (path.empty() || path.front() != '~') return path;
    if (path.size() > 1 && path[1] != '/') return path;
    const char* home = std::getenv("HOME");
    if (home == nullptr) return path;
    return std::string(home) + path.substr(1);
}

std::string shell_quote(const std::string& value) {
    std::string quoted = "'";
    for (char c : value) {
        if (c == '\'') quoted += "'\\''";
        else quoted += c;
    }
    quoted += "'";
    return quoted;
}


// exec directly rather than through a shell: the arguments are paths, and quoting
// them into a "bash -c" line breaks as soon as one contains a quote.
int run_self(const std::vector<std::string>& arguments) {
    std::vector<char*> argv;
    argv.push_back(const_cast<char*>("/proc/self/exe"));
    for (const auto& argument : arguments) argv.push_back(const_cast<char*>(argument.c_str()));
    argv.push_back(nullptr);

    const pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        execv("/proc/self/exe", argv.data());
        _exit(127);
    }
    int status = 0;
    if (waitpid(pid, &status, 0) < 0) return -1;
    if (!WIFEXITED(status)) return -1;
    return WEXITSTATUS(status);
}

int run_command(const std::string& command) {
    const std::string with_pipefail = "set -o pipefail; " + command;
    int status = std::system(("bash -c " + shell_quote(with_pipefail)).c_str());
    if (status == -1 || !WIFEXITED(status)) return -1;
    return WEXITSTATUS(status);
}

std::string utc_timestamp() {
    std::time_t now = std::time(nullptr);
    std::tm utc {};
    gmtime_r(&now, &utc);
    char buffer[32];
    std::strftime(buffer, sizeof buffer, "%Y-%m-%dT%H:%M:%SZ", &utc);
    return buffer;
}

class Spinner {
public:
    Spinner(const ui::Style& style, std::string label)
        : style_(style), label_(std::move(label)) {}

    void start() {
        if (!style_.escapes) return;
        running_.store(true, std::memory_order_release);
        thread_ = std::thread([this] {
            const char* unicode_frames[] = {"\xe2\xa0\x8b", "\xe2\xa0\x99", "\xe2\xa0\xb9",
                                            "\xe2\xa0\xb8", "\xe2\xa0\xbc", "\xe2\xa0\xb4",
                                            "\xe2\xa0\xa6", "\xe2\xa0\xa7", "\xe2\xa0\x87",
                                            "\xe2\xa0\x8f"};
            const char* ascii_frames[] = {"|", "/", "-", "\\"};
            size_t frame = 0;
            while (running_.load(std::memory_order_acquire)) {
                const char* glyph = style_.unicode ? unicode_frames[frame % 10] : ascii_frames[frame % 4];
                std::fprintf(stderr, "\r\033[2K  %s %s  ", ui::accent(style_, glyph).c_str(),
                             label_.c_str());
                std::fflush(stderr);
                ++frame;
                std::this_thread::sleep_for(std::chrono::milliseconds(120));
            }
            std::fprintf(stderr, "\r\033[2K");
            std::fflush(stderr);
        });
    }

    void stop() {
        running_.store(false, std::memory_order_release);
        if (thread_.joinable()) thread_.join();
    }

private:
    ui::Style style_;
    std::string label_;
    std::atomic<bool> running_ {false};
    std::thread thread_;
};

std::string prompt(const std::string& question) {
    std::cout << question << std::flush;
    std::string answer;
    std::getline(std::cin, answer);
    return answer;
}

// fs::relative() weakly canonicalises, so it resolves symlinks: a link at save/link
// came out as bin/hl3, and anything reached through a linked directory got the
// wrong name. lexically_relative() is purely textual, which is what we want here.
std::string relative_to(const fs::path& path, const fs::path& base) {
    return path.lexically_relative(base).generic_string();
}

// fs::file_time_type's epoch is not the Unix epoch, so casting its duration
// directly produced values like 18446744069068553803 -- identical for every file,
// which silently disabled mtime comparison in deltas.
uint64_t mtime_seconds(fs::file_time_type when) {
    const auto system = std::chrono::time_point_cast<std::chrono::system_clock::duration>(
        when - fs::file_time_type::clock::now() + std::chrono::system_clock::now());
    return static_cast<uint64_t>(std::chrono::system_clock::to_time_t(system));
}

// Identity for a tree that survives two bases being packed in the same second.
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

json build_structure(const fs::path& game_path, uint64_t& total_bytes, json& symlinks) {
    std::vector<json> entries;
    for (const auto& entry : fs::recursive_directory_iterator(
             game_path, fs::directory_options::skip_permission_denied)) {
        std::error_code ec;
        if (entry.is_symlink(ec)) {
            // directory_entry::is_regular_file follows symlinks, so a link to a file
            // used to be recorded as that file (with the target's size) while tar
            // stored a link. Record the link itself instead.
            const fs::path target = fs::read_symlink(entry.path(), ec);
            if (ec) continue;
            symlinks.push_back({
                {"relative_path", relative_to(entry.path(), game_path)},
                {"target", target.string()},
            });
            continue;
        }
        if (!entry.is_regular_file(ec)) continue;
        const uint64_t size = entry.file_size(ec);
        if (ec) continue;
        const auto modified = fs::last_write_time(entry.path(), ec);
        const uint64_t mtime = ec ? 0 : mtime_seconds(modified);
        entries.push_back({
            {"relative_path", relative_to(entry.path(), game_path)},
            {"size_bytes", size},
            {"mtime", mtime},
        });
        total_bytes += size;
    }

    std::sort(entries.begin(), entries.end(), [](const json& a, const json& b) {
        return a["relative_path"].get<std::string>() < b["relative_path"].get<std::string>();
    });

    json structure = json::array();
    for (auto& entry : entries) structure.push_back(std::move(entry));
    return structure;
}

void remove_stale_parts(const fs::path& out_path) {
    for (const auto& entry : fs::directory_iterator(out_path)) {
        const std::string name = entry.path().filename().string();
        const bool ours = name.rfind(kPartPrefix, 0) == 0 || name.rfind("p", 0) == 0;
        if (ours && name.find(".tar.") != std::string::npos) fs::remove(entry.path());
    }
}


// Reads a manifest over HTTP when the base lives in a release rather than on disk.
bool fetch_remote_manifest(const std::string& url, std::string& body) {
    const std::string command = "curl -fsSL --max-time 60 " + shell_quote(url) + " 2>/dev/null";
    FILE* pipe = popen(command.c_str(), "r");
    if (pipe == nullptr) return false;

    char buffer[4096];
    size_t got = 0;
    body.clear();
    while ((got = fread(buffer, 1, sizeof buffer, pipe)) > 0) body.append(buffer, got);
    return pclose(pipe) == 0 && !body.empty();
}

std::string compact_key(const std::string& stamp) {
    std::string key;
    for (char c : stamp) {
        if (std::isalnum(static_cast<unsigned char>(c))) key += c;
    }
    return key.empty() ? std::string("unknown") : key;
}

struct PreviousEntry {
    uint64_t size = 0;
    bool has_mtime = false;
    uint64_t mtime = 0;
};

std::map<std::string, PreviousEntry> load_previous(
    const fs::path& path, json& raw, std::map<std::string, std::string>& previous_links) {
    std::ifstream in(path);
    if (!in) fail("cannot read update base manifest " + path.string());
    try {
        in >> raw;
    } catch (const json::exception& error) {
        fail(std::string("update base manifest is not valid JSON: ") + error.what());
    }

    std::map<std::string, PreviousEntry> entries;
    const auto listed = raw.find("structure");
    if (listed != raw.end() && listed->is_array()) {
        for (const auto& item : *listed) {
            PreviousEntry entry;
            entry.size = item.value("size_bytes", uint64_t {0});
            if (item.contains("mtime")) {
                entry.has_mtime = true;
                entry.mtime = item.value("mtime", uint64_t {0});
            }
            const std::string relative = item.value("relative_path", std::string());
            if (!relative.empty()) entries[relative] = entry;
        }
    }

    const auto links = raw.find("symlinks");
    if (links != raw.end() && links->is_array()) {
        for (const auto& link : *links) {
            const std::string relative = link.value("relative_path", std::string());
            if (relative.empty()) continue;
            entries[relative] = PreviousEntry {};
            previous_links[relative] = link.value("target", std::string());
        }
    }
    return entries;
}

// Walks the finished parts header by header and records each member's byte offset, so
// an installer can later refetch a single damaged file instead of a whole part.
std::map<std::string, std::pair<uint64_t, int>> index_members(const fs::path& out_path,
                                                             const std::string& part_prefix) {
    std::map<std::string, std::pair<uint64_t, int>> found;
    std::vector<fs::path> files;
    for (const auto& entry : fs::directory_iterator(out_path)) {
        const std::string name = entry.path().filename().string();
        if (name.rfind(part_prefix, 0) == 0) files.push_back(entry.path());
    }
    std::sort(files.begin(), files.end());

    uint64_t absolute = 0;
    for (size_t index = 0; index < files.size(); ++index) {
        std::ifstream in(files[index], std::ios::binary);
        if (!in) continue;
        std::error_code size_error;
        const uint64_t size = fs::file_size(files[index], size_error);
        if (size_error) continue;

        uint64_t pos = 0;
        while (pos + 512 <= size) {
            std::array<char, 512> block {};
            in.seekg(static_cast<std::streamoff>(pos));
            in.read(block.data(), block.size());
            if (in.gcount() != static_cast<std::streamsize>(block.size())) break;

            bool header = std::memcmp(block.data() + 257, "ustar", 5) == 0;
            uint64_t stored = 0;
            bool digits = false;
            if (header) {
                bool bad = false;
                for (int i = 148; i < 156; ++i) {
                    const char c = block[i];
                    if (c == '\0' || c == ' ') break;
                    if (c < '0' || c > '7') { bad = true; break; }
                    digits = true;
                    stored = stored * 8 + static_cast<uint64_t>(c - '0');
                }
                if (bad || !digits) header = false;
            }
            if (header) {
                uint64_t sum = 0;
                for (int i = 0; i < 512; ++i) {
                    sum += (i >= 148 && i < 156) ? ' ' : static_cast<unsigned char>(block[i]);
                }
                if (sum != stored) header = false;
            }
            if (!header) {
                pos += 512;
                continue;
            }

            std::string name(block.data(), strnlen(block.data(), 100));
            const char type = block[156];
            uint64_t member_size = 0;
            bool size_ok = false;
            for (int i = 124; i < 136; ++i) {
                const char c = block[i];
                if (c == '\0' || c == ' ') break;
                if (c < '0' || c > '7') { size_ok = false; break; }
                size_ok = true;
                member_size = member_size * 8 + static_cast<uint64_t>(c - '0');
            }
            if (!size_ok) member_size = 0;

            while (name.rfind("./", 0) == 0) name = name.substr(2);
            if (!name.empty() && (type == '0' || type == '\0') &&
                found.find(name) == found.end()) {
                found[name] = {absolute + pos, static_cast<int>(index)};
            }
            pos += 512 + ((member_size + 511) / 512) * 512;
        }
        absolute += size;
    }
    return found;
}

json collect_parts(const fs::path& out_path, const std::string& prefix, uint64_t& archive_bytes) {
    std::vector<std::pair<std::string, uint64_t>> parts;
    for (const auto& entry : fs::directory_iterator(out_path)) {
        const std::string name = entry.path().filename().string();
        if (name.rfind(prefix, 0) != 0) continue;
        std::error_code ec;
        const uint64_t size = entry.file_size(ec);
        if (ec) continue;
        parts.emplace_back(name, size);
        archive_bytes += size;
    }
    std::sort(parts.begin(), parts.end());

    json archive_parts = json::array();
    for (const auto& [name, size] : parts) {
        archive_parts.push_back({{"name", name}, {"size_bytes", size}});
    }
    return archive_parts;
}

}  // namespace

int main(int argc, char* argv[]) {
    std::signal(SIGPIPE, SIG_IGN);
    std::signal(SIGINT, on_interrupt);

    std::vector<std::string> update_bases;
    std::vector<std::string> positional;
    bool payload_mode = false;
    std::string removed_list;
    std::string requires_text;
    std::string target_version;
    std::string next_source;
    std::vector<std::string> link_manifests;
    std::string link_only_manifest;
    std::string batch_parent;
    int batch_part_size = 2000;

    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--update-from") {
            if (i + 1 >= argc) fail("--update-from needs a previous game_installer.json");
            update_bases.emplace_back(argv[++i]);
            continue;
        }
        if (arg.rfind("--update-from=", 0) == 0) {
            update_bases.push_back(arg.substr(std::strlen("--update-from=")));
            continue;
        }
        if (arg == "--payload") {
            payload_mode = true;
            continue;
        }
        if (arg == "--removed") {
            if (i + 1 >= argc) fail("--removed needs a file listing paths to delete");
            removed_list = argv[++i];
            continue;
        }
        if (arg == "--next") {
            if (i + 1 >= argc) fail("--next needs the source of the following update");
            next_source = argv[++i];
            continue;
        }
        if (arg == "--batch") {
            if (i + 1 >= argc) fail("--batch needs a folder holding one subfolder per update");
            batch_parent = argv[++i];
            continue;
        }
        if (arg == "--link-only") {
            if (i + 1 >= argc) fail("--link-only needs the manifest to register");
            link_only_manifest = argv[++i];
            continue;
        }
        if (arg == "--link") {
            if (i + 1 >= argc) fail("--link needs the manifest this update follows");
            link_manifests.push_back(argv[++i]);
            continue;
        }
        if (arg == "--target-version") {
            if (i + 1 >= argc) fail("--target-version needs the version this update brings");
            target_version = argv[++i];
            continue;
        }
        if (arg == "--requires") {
            if (i + 1 >= argc) fail("--requires needs a description of the base version");
            requires_text = argv[++i];
            continue;
        }
        if (arg == "--version") {
            std::cout << "pack_game " << kVersion << std::endl;
            return 0;
        }
        if (arg == "--help" || arg == "-h") {
            std::cout << "Usage: pack_game [--update-from PREV.json] [GAME_DIR] [OUTPUT_DIR] [PART_SIZE_MB]\n"
                      << "Packs GAME_DIR into split tar parts plus game_installer.json.\n\n"
                      << "--update-from  diff against a previous manifest and pack only files that\n"
                      << "               changed or appeared, plus a list of files to delete. Repeat\n"
                      << "               it once per base version and the run emits one patch each;\n"
                      << "               the main manifest indexes them so the installer can pick\n"
                      << "               the patch matching what a machine already has.\n"
                      << "--payload      pack GAME_DIR as a standalone update: everything in it is\n"
                      << "               shipped as the patch, no base manifest needed.\n"
                      << "--removed F    with --payload, delete every path listed in F on install.\n"
                      << "--requires T   note which build the update expects, shown on install.\n"
                      << "--target-version V  the version this pack brings the game to, recorded\n"
                      << "                    on install so later updates know what is there.\n"
                      << "--next S       source of the update to apply after this one; the\n"
                      << "                    installer follows it, so one command can walk a chain.\n"
                      << "--link P       write this update into P's \"next\" field, so packing an\n"
                      << "                    update registers it in the manifest it follows.\n"
                      << "--link-only M  skip packing: just register manifest M in the --link\n"
                      << "                    target, for updates that are already packed.\n"
                      << "--batch DIR    pack every subfolder of DIR as one update, in version\n"
                      << "                    order, chaining them automatically. A removed.txt\n"
                      << "                    inside a subfolder lists paths to delete.\n";
            return 0;
        }
        positional.push_back(arg);
    }

    try {
        if (!batch_parent.empty()) {
            const fs::path parent = fs::absolute(expand_tilde(batch_parent)).lexically_normal();
            if (!fs::is_directory(parent)) fail(parent.string() + " is not a directory");

            std::vector<fs::path> updates;
            for (const auto& entry : fs::directory_iterator(parent)) {
                if (!entry.is_directory()) continue;
                const std::string name = entry.path().filename().string();
                if (name == "packed" || name.rfind(".", 0) == 0) continue;

                // Only version-named folders count, so the base game tree or the folder
                // holding the packed base manifest cannot be swept up as an update.
                std::string digits = name;
                if (!digits.empty() && (digits[0] == 'v' || digits[0] == 'V')) digits.erase(0, 1);
                bool version_like = !digits.empty();
                for (char c : digits) {
                    if (std::isdigit(static_cast<unsigned char>(c)) == 0 && c != '.') {
                        version_like = false;
                        break;
                    }
                }
                if (!version_like) continue;
                updates.push_back(entry.path());
            }
            if (updates.empty()) fail("no update folders inside " + parent.string());

            auto version_key = [](const std::string& text) {
                std::vector<std::string> pieces;
                std::string current;
                bool digits = false;
                for (char c : text) {
                    const bool is_digit = std::isdigit(static_cast<unsigned char>(c)) != 0;
                    if (!current.empty() && is_digit != digits) {
                        pieces.push_back(current);
                        current.clear();
                    }
                    current += c;
                    digits = is_digit;
                }
                if (!current.empty()) pieces.push_back(current);
                return pieces;
            };
            std::sort(updates.begin(), updates.end(), [&](const fs::path& a, const fs::path& b) {
                const auto left = version_key(a.filename().string());
                const auto right = version_key(b.filename().string());
                for (size_t i = 0; i < std::min(left.size(), right.size()); ++i) {
                    if (left[i] == right[i]) continue;
                    const bool both_digits =
                        std::isdigit(static_cast<unsigned char>(left[i][0])) != 0 &&
                        std::isdigit(static_cast<unsigned char>(right[i][0])) != 0;
                    if (both_digits) return std::stoull(left[i]) < std::stoull(right[i]);
                    return left[i] < right[i];
                }
                return left.size() < right.size();
            });

            std::string previous = link_manifests.empty() ? std::string() : link_manifests.front();
            std::cout << "\nPacking " << updates.size() << " update(s) in order:\n";
            for (const fs::path& folder : updates) {
                std::cout << "  " << folder.filename().string() << "\n";
            }
            std::cout << std::endl;

            for (const fs::path& folder : updates) {
                const std::string version = folder.filename().string();
                const fs::path output = parent / "packed" / version;
                fs::create_directories(output);

                std::string safe;
                for (char c : version) {
                    if (std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '.' || c == '-' ||
                        c == '_') {
                        safe += c;
                    }
                }
                const fs::path manifest_name = output / ("update" + safe + ".json");

                std::vector<std::string> arguments = {"--payload", "--target-version", version};
                const fs::path removals = folder / "removed.txt";
                if (fs::exists(removals)) {
                    arguments.push_back("--removed");
                    arguments.push_back(removals.string());
                }
                if (!previous.empty()) {
                    arguments.push_back("--link");
                    arguments.push_back(previous);
                }
                arguments.push_back(folder.string());
                arguments.push_back(output.string());
                arguments.push_back(std::to_string(batch_part_size));

                if (run_self(arguments) != 0) fail("packing " + version + " failed");
                previous = manifest_name.string();
            }

            std::cout << "\nPacked " << updates.size() << " update(s) into "
                      << (parent / "packed").string() << "\n";
            std::cout << "The chain runs base -> " << updates.front().filename().string() << " -> ... -> "
                      << updates.back().filename().string() << "\n";
            return 0;
        }

        if (!link_only_manifest.empty()) {
            const fs::path update = fs::absolute(expand_tilde(link_only_manifest));
            json update_manifest;
            {
                std::ifstream in(update);
                if (!in) fail("cannot read " + update.string());
                try { in >> update_manifest; } catch (const json::exception& error) {
                    fail("not valid JSON: " + std::string(error.what()));
                }
            }
            if (link_manifests.empty()) fail("--link-only needs at least one --link target");

            // "game_installer.json" is the name of a full pack's manifest; pointing a
            // chain at it would link a manifest to itself. Name update manifests after
            // the version they carry instead.
            std::string reference = update.filename().string();
            const std::string version = update_manifest.value("target_version", std::string());
            if (reference == "game_installer.json" && !version.empty()) {
                std::string safe;
                for (char c : version) {
                    if (std::isalnum(static_cast<unsigned char>(c)) || c == '.' || c == '-' || c == '_') {
                        safe += c;
                    } else if (!safe.empty() && safe.back() != '_') {
                        safe += '_';
                    }
                }
                while (!safe.empty() && safe.back() == '_') safe.pop_back();
                reference = "update" + safe + ".json";

                const fs::path renamed = update.parent_path() / reference;
                std::error_code ec;
                fs::rename(update, renamed, ec);
                if (ec) {
                    fail("rename " + update.string() + " to " + reference +
                         " first, so the chain does not point at the base manifest");
                }
                std::cout << "  renamed " << update.filename().string() << " -> " << reference << "\n";
            }
            for (const std::string& previous_path : link_manifests) {
                const fs::path previous_file = fs::absolute(expand_tilde(previous_path));
                json previous;
                {
                    std::ifstream in(previous_file);
                    if (!in) fail("cannot read " + previous_file.string());
                    try { in >> previous; } catch (const json::exception& error) {
                        fail("not valid JSON: " + std::string(error.what()));
                    }
                }
                previous["next"] = reference;
                std::ofstream out(previous_file);
                if (!out) fail("cannot write " + previous_file.string());
                out << previous.dump(2) << std::endl;
                std::cout << "  linked " << previous_file.filename().string() << " -> "
                          << reference << "\n";
            }
            return 0;
        }

        std::string game_dir = positional.size() >= 1 ? positional[0] : "";
        std::string output_dir = positional.size() >= 2 ? positional[1] : "";
        int part_size_mb = positional.size() >= 3 ? std::atoi(positional[2].c_str())
                                                  : kDefaultPartSizeMb;

        if (game_dir.empty()) game_dir = prompt("Enter path to game folder: ");
        if (game_dir.empty()) fail("no game folder given");

        if (part_size_mb <= 0) part_size_mb = kDefaultPartSizeMb;

        const fs::path game_path = fs::canonical(expand_tilde(game_dir));
        if (!fs::is_directory(game_path)) fail(game_path.string() + " is not a directory");

        if (output_dir.empty()) {
            const std::string answer =
                prompt("Enter output directory [default: ./packed_output]: ");
            output_dir = answer.empty() ? "./packed_output" : answer;
        }

        const fs::path out_path = fs::absolute(expand_tilde(output_dir)).lexically_normal();
        fs::create_directories(out_path);

        const std::string game_title = game_path.filename().string();
        const std::string part_size = std::to_string(part_size_mb) + "m";

        uint64_t total_bytes = 0;
        json symlinks = json::array();
        json structure = build_structure(game_path, total_bytes, symlinks);

        const ui::Style style = ui::detect();
        ui::header(style, "pack_game",
                   game_title + "  " + ui::dot(style) + "  " +
                       ui::bytes(static_cast<double>(total_bytes)) + "  " + ui::dot(style) + "  " +
                       std::to_string(structure.size()) + " files");

        remove_stale_parts(out_path);

        struct PatchPlan {
            std::string key;
            std::string base;
            std::string base_id;
            std::vector<std::string> changed;
            json removed = json::array();
        };
        std::vector<PatchPlan> patches;

        // One patch per base version: a machine on any of them takes a single
        // download to reach this tree, instead of walking a vendor's patch chain.
        for (const std::string& base_path : update_bases) {
            json previous;
            std::map<std::string, std::string> previous_links;
            const auto before = load_previous(fs::absolute(expand_tilde(base_path)), previous,
                                              previous_links);

            PatchPlan plan;
            plan.base = previous.value("created_utc", std::string("unknown"));
            plan.base_id = previous.contains("structure") ? structure_id(previous["structure"])
                                                         : std::string("unknown");
            plan.key = "p" + compact_key(plan.base) + "-" + plan.base_id.substr(0, 8);

            std::set<std::string> current;
            for (const auto& item : structure) {
                const std::string relative = item["relative_path"];
                current.insert(relative);
                const auto found = before.find(relative);
                if (found == before.end()) {
                    plan.changed.push_back(relative);
                    continue;
                }
                if (found->second.size != item["size_bytes"].get<uint64_t>()) {
                    plan.changed.push_back(relative);
                    continue;
                }
                if (found->second.has_mtime &&
                    found->second.mtime != item["mtime"].get<uint64_t>()) {
                    plan.changed.push_back(relative);
                }
            }
            for (const auto& link : symlinks) {
                const std::string relative = link["relative_path"];
                current.insert(relative);
                const auto found = previous_links.find(relative);
                if (found == previous_links.end() ||
                    found->second != link["target"].get<std::string>()) {
                    plan.changed.push_back(relative);
                }
            }
            for (const auto& [relative, entry] : before) {
                (void)entry;
                if (current.find(relative) == current.end()) plan.removed.push_back(relative);
            }

            std::cout << "  base " << plan.base << ": " << plan.changed.size()
                      << " changed or new, " << plan.removed.size() << " removed\n";
            patches.push_back(std::move(plan));
        }

        const std::string created = utc_timestamp();

        // Update packs carry their version in the filenames: update<ver>.001, .002, ...
        std::string safe_version;
        for (char c : target_version) {
            if (std::isalnum(static_cast<unsigned char>(c)) || c == '.' || c == '-' || c == '_') {
                safe_version += c;
            } else if (!safe_version.empty() && safe_version.back() != '_') {
                safe_version += '_';
            }
        }
        while (!safe_version.empty() && safe_version.back() == '_') safe_version.pop_back();
        if (safe_version.empty()) safe_version = "update";

        const std::string part_prefix =
            payload_mode ? ("update" + safe_version + ".") : std::string(kPartPrefix);
        const std::string split_options =
            payload_mode ? "-d -a 3 --numeric-suffixes=1" : "-d -a 4";

        const fs::path prefix = out_path / part_prefix;
        std::string command = "tar -cf - -b 512 --numeric-owner -C " +
                              shell_quote(game_path.string()) + " . | split " + split_options +
                              " -b " + part_size + " - " + shell_quote(prefix.string());

        Spinner spinner(style, "archiving in " + part_size + " parts");
        spinner.start();
        const int archiving = run_command(command);
        spinner.stop();
        if (archiving != 0) fail("tar/split failed, no usable archive was produced");

        uint64_t archive_bytes = 0;
        const json archive_parts = collect_parts(out_path, part_prefix, archive_bytes);
        if (archive_parts.empty()) fail("no archive parts were produced");

        // Record where every member sits, so a repair can fetch one file.
        {
            const auto members = index_members(out_path, part_prefix);
            if (!members.empty()) {
                json indexed = json::array();
                for (const auto& entry : structure) {
                    json item = entry;
                    const std::string relative = entry.value("relative_path", std::string());
                    const auto found = members.find(relative);
                    if (found != members.end()) {
                        item["offset"] = found->second.first;
                        item["part"] = found->second.second;
                    }
                    indexed.push_back(item);
                }
                structure = indexed;
            }
        }

        json updates_index = json::array();
        for (const PatchPlan& plan : patches) {
            const std::string part_prefix = plan.key + ".tar.";
            uint64_t patch_bytes = 0;
            json patch_parts = json::array();

            if (!plan.changed.empty()) {
                const fs::path file_list = out_path / (plan.key + ".filelist");
                std::ofstream list(file_list, std::ios::binary | std::ios::trunc);
                if (!list) fail("cannot write the file list for " + plan.key);
                for (const std::string& relative : plan.changed) {
                    list.write(relative.data(), static_cast<std::streamsize>(relative.size()));
                    list.put('\0');
                }
                list.close();

                const std::string patch_command =
                    "tar -cf - -b 512 --numeric-owner -C " + shell_quote(game_path.string()) +
                    " --null -T " + shell_quote(file_list.string()) + " | split -d -a 4 -b " +
                    part_size + " - " + shell_quote((out_path / part_prefix).string());
                if (run_command(patch_command) != 0) {
                    fail("packing the patch for base " + plan.base + " failed");
                }
                fs::remove(file_list);
                patch_parts = collect_parts(out_path, part_prefix, patch_bytes);
            }

            const json patch_manifest = {
                {"format", 4},
                {"patch", true},
                {"update_base", plan.base},
                {"game_title", game_title},
                {"created_utc", created},
                {"archive_bytes", patch_bytes},
                {"total_uncompressed_bytes", total_bytes},
                {"archive_parts", patch_parts},
                {"removed", plan.removed},
                {"symlinks", symlinks},
                {"structure", structure},
            };

            const fs::path patch_path = out_path / (plan.key + ".json");
            std::ofstream patch_out(patch_path);
            if (!patch_out) fail("cannot write " + patch_path.string());
            patch_out << patch_manifest.dump(2) << std::endl;

            updates_index.push_back({{"base", plan.base},
                                     {"base_id", plan.base_id},
                                     {"manifest", plan.key + ".json"}});
            std::cout << "    " << plan.key << ".json: " << patch_parts.size() << " part(s), "
                      << patch_bytes << " bytes\n";
        }

        json removed_by_payload = json::array();
        if (!removed_list.empty()) {
            std::ifstream list(expand_tilde(removed_list));
            if (!list) fail("cannot read " + removed_list);
            std::string line;
            while (std::getline(list, line)) {
                while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
                if (line.empty() || line[0] == '#') continue;
                removed_by_payload.push_back(line);
            }
        }

        const json manifest = {
            {"format", 4},
            {"patch", payload_mode},
            {"updates", updates_index},
            {"removed", removed_by_payload},
            {"applies_to", requires_text},
            {"target_version", target_version},
            {"next", next_source},
            {"game_title", game_title},
            {"created_utc", created},
            {"archive_bytes", archive_bytes},
            {"total_uncompressed_bytes", total_bytes},
            {"archive_parts", archive_parts},
            {"symlinks", symlinks},
            {"structure", structure},
        };

        const fs::path manifest_path =
            out_path / (payload_mode ? ("update" + safe_version + ".json")
                                     : std::string("game_installer.json"));
        std::ofstream manifest_out(manifest_path);
        if (!manifest_out) fail("cannot write " + manifest_path.string());
        manifest_out << manifest.dump(2) << std::endl;
        manifest_out.close();

        // Only give a standalone update release a base manifest name; when it is being
        // linked into a chain, that name belongs to the base and must not be shadowed.
        if (payload_mode && link_manifests.empty() &&
            !fs::exists(out_path / "game_installer.json")) {
            std::ofstream alias(out_path / "game_installer.json");
            if (alias) alias << manifest.dump(2) << std::endl;
        }

        for (const std::string& previous_path : link_manifests) {
            const bool remote = previous_path.rfind("http://", 0) == 0 ||
                                previous_path.rfind("https://", 0) == 0;

            json previous;
            fs::path previous_file;
            if (remote) {
                std::string body;
                if (!fetch_remote_manifest(previous_path, body)) {
                    fail("cannot fetch the base manifest at " + previous_path);
                }
                try {
                    previous = json::parse(body);
                } catch (const json::exception& error) {
                    fail("base manifest is not valid JSON: " + std::string(error.what()));
                }
            } else {
                previous_file = fs::absolute(expand_tilde(previous_path));
                std::ifstream in(previous_file);
                if (!in) fail("cannot read " + previous_file.string() + " to link the update into");
                try {
                    in >> previous;
                } catch (const json::exception& error) {
                    fail("previous manifest is not valid JSON: " + std::string(error.what()));
                }
            }
            if (!previous.value("next", std::string()).empty()) {
                std::cerr << "  note: " << previous_file.string() << " already pointed at "
                          << previous.value("next", std::string()) << "; replacing it" << std::endl;
            }
            previous["next"] = manifest_path.filename().string();

            if (remote) {
                // Cannot write back to a release: emit the updated base manifest here to upload.
                const fs::path emitted = out_path / "game_installer.json";
                std::ofstream out(emitted);
                if (!out) fail("cannot write " + emitted.string());
                out << previous.dump(2) << std::endl;
                std::cout << "  updated base manifest written to " << emitted.string()
                          << " (upload it over the old one)" << std::endl;
                continue;
            }

            std::ofstream out(previous_file);
            if (!out) fail("cannot write " + previous_file.string());
            out << previous.dump(2) << std::endl;
            std::cout << "  linked " << previous_file.filename().string() << " -> "
                      << manifest_path.filename().string() << "\n";
        }

        ui::summary(style,
                    "Packed into " + std::to_string(archive_parts.size()) + " parts  " +
                        ui::dot(style) + "  " + ui::bytes(static_cast<double>(archive_bytes)),
                    manifest_path.string());
        return 0;
    } catch (const std::exception& error) {
        fail(error.what());
    }
}
