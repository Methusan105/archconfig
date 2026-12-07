#pragma once

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <sys/ioctl.h>
#include <unistd.h>

namespace ui {

struct Style {
    bool color = false;
    bool unicode = false;
    bool live = false;
    bool escapes = false;
};

inline bool is_utf8_locale() {
    const char* value = std::getenv("LC_ALL");
    if (value == nullptr || *value == '\0') value = std::getenv("LC_CTYPE");
    if (value == nullptr || *value == '\0') value = std::getenv("LANG");
    if (value == nullptr) return false;
    const std::string locale(value);
    return locale.find("UTF-8") != std::string::npos || locale.find("utf-8") != std::string::npos ||
           locale.find("utf8") != std::string::npos;
}

inline Style detect() {
    const char* term = std::getenv("TERM");
    const bool dumb = term != nullptr && std::strcmp(term, "dumb") == 0;
    const bool no_color = std::getenv("NO_COLOR") != nullptr;

    Style style;
    style.live = isatty(STDERR_FILENO) != 0;
    style.escapes = style.live && !dumb;
    style.color = style.escapes && !no_color;
    style.unicode = style.escapes && is_utf8_locale();
    return style;
}

inline int width() {
    struct winsize size {};
    if (ioctl(STDERR_FILENO, TIOCGWINSZ, &size) == 0 && size.ws_col > 0) return size.ws_col;
    return 80;
}

inline std::string paint(const Style& style, const char* code, const std::string& text) {
    if (!style.color) return text;
    return std::string(code) + text + "\033[0m";
}

inline std::string accent(const Style& style, const std::string& text) {
    return paint(style, "\033[1;36m", text);
}
inline std::string dim(const Style& style, const std::string& text) {
    return paint(style, "\033[2m", text);
}
inline std::string ok(const Style& style, const std::string& text) {
    return paint(style, "\033[1;32m", text);
}
inline std::string bad(const Style& style, const std::string& text) {
    return paint(style, "\033[1;31m", text);
}

// Cuts a string to `limit` display columns without splitting a UTF-8 sequence.
inline std::string clip(const std::string& text, size_t limit) {
    if (text.size() <= limit) return text;
    size_t cut = 0;
    size_t visible = 0;
    while (cut < text.size() && visible < limit) {
        const unsigned char byte = static_cast<unsigned char>(text[cut]);
        if ((byte & 0xC0) == 0x80) {
            ++cut;
            continue;
        }
        size_t step = 1;
        if ((byte & 0xE0) == 0xC0) step = 2;
        else if ((byte & 0xF0) == 0xE0) step = 3;
        else if ((byte & 0xF8) == 0xF0) step = 4;
        if (cut + step > text.size()) break;
        cut += step;
        ++visible;
    }
    return text.substr(0, cut);
}

// Display columns, counting UTF-8 sequences as one cell each.
inline size_t cols(const std::string& text) {
    size_t width = 0;
    for (unsigned char c : text) {
        if ((c & 0xC0) != 0x80) ++width;
    }
    return width;
}

inline std::string dot(const Style& style) { return style.unicode ? "\xc2\xb7" : "-"; }
inline std::string arrow(const Style& style) { return style.unicode ? "\xe2\x86\x92" : "->"; }

inline std::string bytes(double value) {
    const char* units[] = {"B", "KiB", "MiB", "GiB", "TiB"};
    int unit = 0;
    while (value >= 1024.0 && unit < 4) {
        value /= 1024.0;
        ++unit;
    }
    char buffer[32];
    if (unit == 0) std::snprintf(buffer, sizeof buffer, "%.0f %s", value, units[unit]);
    else std::snprintf(buffer, sizeof buffer, "%.2f %s", value, units[unit]);
    return buffer;
}

inline std::string rate(double bytes_per_second) {
    return bytes(bytes_per_second) + "/s";
}

inline std::string duration(double seconds) {
    if (seconds < 0) seconds = 0;
    const long total = static_cast<long>(seconds + 0.5);
    char buffer[32];
    if (total >= 3600) {
        std::snprintf(buffer, sizeof buffer, "%ldh%02ldm%02lds", total / 3600,
                      (total % 3600) / 60, total % 60);
    } else if (total >= 60) {
        std::snprintf(buffer, sizeof buffer, "%ldm%02lds", total / 60, total % 60);
    } else {
        std::snprintf(buffer, sizeof buffer, "%lds", total);
    }
    return buffer;
}

// One redrawable line: a bar, a percentage, byte counts, a rate and an ETA, cut to
// the terminal so it never wraps.
class Progress {
public:
    Progress(const Style& style, std::string label)
        : style_(style), label_(std::move(label)) {}

    void render(double fraction, const std::string& left, const std::string& right) {
        if (fraction < 0) fraction = 0;
        if (fraction > 1) fraction = 1;

        const std::string percent = std::to_string(static_cast<int>(fraction * 100.0)) + "%";
        const std::string tail = percent + "  " + left + "  " + right;
        const int columns = width() - 2;
        int bar_width = columns - static_cast<int>(tail.size()) - 3;
        if (bar_width < 6) bar_width = 6;
        if (bar_width > 44) bar_width = 44;

        std::string bar;
        if (style_.unicode) {
            // A 22-cell bar only moves once every 4.5%, so a sub-cell glyph carries
            // the remainder and the bar starts moving from the first byte.
            const double exact = fraction * bar_width;
            const int filled = static_cast<int>(exact);
            static const char* const partial[] = {"",    "\xe2\x96\x8f", "\xe2\x96\x8e",
                                                  "\xe2\x96\x8d", "\xe2\x96\x8c", "\xe2\x96\x8b",
                                                  "\xe2\x96\x8a", "\xe2\x96\x89"};
            int remainder = static_cast<int>((exact - filled) * 8.0 + 0.5);
            if (remainder > 7) remainder = 7;
            for (int i = 0; i < filled; ++i) bar += "\xe2\x96\x88";
            if (filled < bar_width) bar += partial[remainder];
            for (int i = filled + (remainder > 0 ? 1 : 0); i < bar_width; ++i) {
                bar += "\xe2\x96\x91";
            }
        } else {
            const int filled = static_cast<int>(fraction * bar_width);
            for (int i = 0; i < filled; ++i) bar += "#";
            for (int i = filled; i < bar_width; ++i) bar += "-";
        }

        std::string line = "  " + accent(style_, bar) + "  " + tail;
        if (static_cast<int>(line.size()) > columns + 40) line = clip(line, columns + 40);

        if (style_.escapes) std::fprintf(stderr, "\r\033[2K%s", line.c_str());
        else std::fprintf(stderr, "  %s\n", line.c_str());
        std::fflush(stderr);
    }

    void note(const std::string& text) {
        if (style_.escapes) std::fprintf(stderr, "\r\033[2K");
        std::fprintf(stderr, "  %s %s\n", dim(style_, "·").c_str(), text.c_str());
        std::fflush(stderr);
    }

    void finish_line() {
        if (style_.escapes) std::fprintf(stderr, "\r\033[2K");
        std::fflush(stderr);
    }

private:
    Style style_;
    std::string label_;
};

inline void header(const Style& style, const std::string& title, const std::string& details) {
    const std::string pipe = style.unicode ? "│" : "|";
    const std::string glyph = style.unicode ? "─" : "-";
    const std::string top_left = style.unicode ? "╭" : "+";
    const std::string top_right = style.unicode ? "╮" : "+";
    const std::string bottom_left = style.unicode ? "╰" : "+";
    const std::string bottom_right = style.unicode ? "╯" : "+";

    int box = width() - 2;
    if (box > 74) box = 74;
    if (box < 26) box = 26;
    const size_t inner = static_cast<size_t>(box - 2);

    std::string rule;
    for (size_t i = 0; i < inner; ++i) rule += glyph;

    auto body = [&](const std::string& text, const std::string& tint) {
        const std::string shown = clip(text, inner - 1);
        const size_t padding = inner > cols(shown) + 1 ? inner - cols(shown) - 1 : 0;
        std::fprintf(stderr, "  %s %s%s%s ", pipe.c_str(), tint.c_str(), shown.c_str(),
                     style.color ? "\033[0m" : "");
        for (size_t i = 0; i < padding; ++i) std::fputc(' ', stderr);
        std::fprintf(stderr, "%s\n", pipe.c_str());
    };

    std::fprintf(stderr, "  %s%s%s\n", top_left.c_str(), rule.c_str(), top_right.c_str());
    body(title, style.color ? "\033[1m" : "");
    if (!details.empty()) body(details, style.color ? "\033[2m" : "");
    std::fprintf(stderr, "  %s%s%s\n", bottom_left.c_str(), rule.c_str(), bottom_right.c_str());
    std::fflush(stderr);
}

inline void summary(const Style& style, const std::string& headline, const std::string& path) {
    const std::string mark = style.unicode ? "✔" : "*";
    std::fprintf(stderr, "\n  %s %s\n", ok(style, mark).c_str(), headline.c_str());
    std::fprintf(stderr, "  %s %s\n\n", dim(style, arrow(style)).c_str(), path.c_str());
    std::fflush(stderr);
}

}  // namespace ui
