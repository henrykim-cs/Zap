#include "net/term.hpp"

#include <unistd.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>

namespace net::term {

namespace {
// 24-bit SGR sequences. The gold is the bright stop sampled from the neon
// reference (pale core #fef8c3 -> gold #d2a350 -> amber halo #8e5920),
// lifted slightly so it glows on a dark terminal.
constexpr std::string_view kGold = "\x1b[1;38;2;244;205;114m";
constexpr std::string_view kBlue = "\x1b[38;2;159;214;251m";
constexpr std::string_view kMuted = "\x1b[38;2;122;146;184m";
constexpr std::string_view kAccent = "\x1b[1;38;2;205;236;255m";
constexpr std::string_view kFrame = "\x1b[38;2;74;111;165m";
constexpr std::string_view kReset = "\x1b[0m";

bool truthy_env(const char* name) {
    const char* v = std::getenv(name);
    return v && *v && std::strcmp(v, "0") != 0;
}
}  // namespace

Mode detect(std::FILE* stream) {
    const bool forced = truthy_env("FORCE_COLOR");
    const char* term = std::getenv("TERM");
    const bool dumb = term && std::strcmp(term, "dumb") == 0;
    const bool tty = ::isatty(::fileno(stream)) == 1 && !dumb;
    const char* no_color = std::getenv("NO_COLOR");  // any non-empty value disables color
    Mode m;
    m.pretty = tty || forced;
    m.color = forced || (tty && !(no_color && *no_color));
    return m;
}

std::string Painter::wrap(std::string_view s, std::string_view sgr) const {
    if (!color_) return std::string(s);
    std::string out;
    out.reserve(sgr.size() + s.size() + kReset.size());
    out.append(sgr).append(s).append(kReset);
    return out;
}
std::string Painter::num(std::string_view s) const { return wrap(s, kGold); }
std::string Painter::label(std::string_view s) const { return wrap(s, kBlue); }
std::string Painter::muted(std::string_view s) const { return wrap(s, kMuted); }
std::string Painter::accent(std::string_view s) const { return wrap(s, kAccent); }
std::string Painter::frame(std::string_view s) const { return wrap(s, kFrame); }

std::string group(std::uint64_t v) {
    const std::string digits = std::to_string(v);
    std::string out;
    out.reserve(digits.size() + digits.size() / 3);
    const std::size_t n = digits.size();
    for (std::size_t i = 0; i < n; ++i) {
        out += digits[i];
        const std::size_t left = n - 1 - i;
        if (left > 0 && left % 3 == 0) out += ',';
    }
    return out;
}

std::string fixed(double v, int decimals) {
    if (!std::isfinite(v)) return "-";
    const bool neg = v < 0;
    char buf[64];
    std::snprintf(buf, sizeof buf, "%.*f", decimals, neg ? -v : v);
    const std::string s(buf);
    const std::size_t dot = s.find('.');
    const std::string whole = s.substr(0, dot);
    const std::string frac = dot == std::string::npos ? "" : s.substr(dot);
    return (neg ? "-" : "") + group(std::stoull(whole)) + frac;
}

std::string mb(double bytes) { return fixed(bytes / 1e6, 1) + " MB"; }

std::size_t visible_width(std::string_view s) {
    std::size_t w = 0;
    for (std::size_t i = 0; i < s.size();) {
        const auto c = static_cast<unsigned char>(s[i]);
        if (c == 0x1b && i + 1 < s.size() && s[i + 1] == '[') {
            i += 2;  // CSI: parameters, then a final byte in 0x40..0x7e
            while (i < s.size() && !(s[i] >= 0x40 && s[i] <= 0x7e)) ++i;
            ++i;
            continue;
        }
        if ((c & 0xC0) != 0x80) ++w;  // count UTF-8 lead bytes only
        ++i;
    }
    return w;
}

std::string pad_right(std::string_view s, std::size_t width) {
    std::string out(s);
    const std::size_t w = visible_width(s);
    if (w < width) out.append(width - w, ' ');
    return out;
}

std::string box(const Painter& p, std::string_view title, const std::vector<std::string>& lines) {
    auto repeat = [](std::string_view unit, std::size_t n) {
        std::string r;
        r.reserve(unit.size() * n);
        for (std::size_t i = 0; i < n; ++i) r.append(unit);
        return r;
    };
    std::size_t inner = 0;  // columns between the two vertical bars
    for (const auto& l : lines) inner = std::max(inner, visible_width(l));
    inner += 2;  // one space of padding on each side
    const std::size_t tw = visible_width(title);
    inner = std::max(inner, tw + 4);

    std::string out;
    out += p.frame("╭─ ") + p.accent(title) + p.frame(" " + repeat("─", inner - tw - 3) + "╮") + "\n";
    for (const auto& l : lines) out += p.frame("│") + " " + pad_right(l, inner - 2) + " " + p.frame("│") + "\n";
    out += p.frame("╰" + repeat("─", inner) + "╯") + "\n";
    return out;
}

}  // namespace net::term
