#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

#include <sys/wait.h>

#include <nlohmann/json.hpp>

#include "ui.hpp"

namespace fs = std::filesystem;
using json = nlohmann::json;

namespace {

constexpr const char* kVersion = "5.4.0";
constexpr const char* kPartPrefix = "game_data.tar.";
constexpr int kDefaultPartSizeMb = 2000;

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

int run_command(const std::string& command) {
    int status = std::system(command.c_str());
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
        entries.push_back({
            {"relative_path", relative_to(entry.path(), game_path)},
            {"size_bytes", size},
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
        if (name.rfind(kPartPrefix, 0) == 0) fs::remove(entry.path());
    }
}

json collect_parts(const fs::path& out_path, uint64_t& archive_bytes) {
    std::vector<std::pair<std::string, uint64_t>> parts;
    for (const auto& entry : fs::directory_iterator(out_path)) {
        const std::string name = entry.path().filename().string();
        if (name.rfind(kPartPrefix, 0) != 0) continue;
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
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--version") {
            std::cout << "pack_game " << kVersion << std::endl;
            return 0;
        }
        if (arg == "--help" || arg == "-h") {
            std::cout << "Usage: pack_game [GAME_DIR] [OUTPUT_DIR] [PART_SIZE_MB]\n"
                      << "Packs GAME_DIR into split tar parts plus game_installer.json.\n";
            return 0;
        }
    }

    try {
        std::string game_dir = (argc >= 2) ? argv[1] : "";
        std::string output_dir = (argc >= 3) ? argv[2] : "";
        int part_size_mb = (argc >= 4) ? std::atoi(argv[3]) : kDefaultPartSizeMb;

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
        const json structure = build_structure(game_path, total_bytes, symlinks);

        const ui::Style style = ui::detect();
        ui::header(style, "pack_game",
                   game_title + "  " + ui::dot(style) + "  " +
                       ui::bytes(static_cast<double>(total_bytes)) + "  " + ui::dot(style) + "  " +
                       std::to_string(structure.size()) + " files");

        remove_stale_parts(out_path);

        const fs::path prefix = out_path / kPartPrefix;
        const std::string command =
            "tar -cf - -b 512 --numeric-owner -C " + shell_quote(game_path.string()) +
            " . | split -d -a 4 -b " + part_size + " - " + shell_quote(prefix.string());

        Spinner spinner(style, "archiving in " + part_size + " parts");
        spinner.start();
        const int archiving = run_command(command);
        spinner.stop();
        if (archiving != 0) fail("tar/split failed, no usable archive was produced");

        uint64_t archive_bytes = 0;
        const json archive_parts = collect_parts(out_path, archive_bytes);
        if (archive_parts.empty()) fail("no archive parts were produced");

        const json manifest = {
            {"format", 2},
            {"game_title", game_title},
            {"created_utc", utc_timestamp()},
            {"total_uncompressed_bytes", total_bytes},
            {"archive_bytes", archive_bytes},
            {"archive_parts", archive_parts},
            {"structure", structure},
            {"symlinks", symlinks},
        };

        const fs::path manifest_path = out_path / "game_installer.json";
        std::ofstream manifest_out(manifest_path);
        if (!manifest_out) fail("cannot write " + manifest_path.string());
        manifest_out << manifest.dump(2) << std::endl;
        manifest_out.close();

        ui::summary(style,
                    "Packed into " + std::to_string(archive_parts.size()) + " parts  " +
                        ui::dot(style) + "  " + ui::bytes(static_cast<double>(archive_bytes)),
                    manifest_path.string());
        return 0;
    } catch (const std::exception& error) {
        fail(error.what());
    }
}
