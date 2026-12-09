#pragma once
// Terminal presentation for human-facing output, in the project palette:
// baby-blue labels, neon-gold digits, navy box frames, rounded corners.
//
// Pretty output (boxes, layout) is used only when the stream is a TTY; color
// additionally honours NO_COLOR (https://no-color.org). FORCE_COLOR=1 forces
// both, e.g. for screenshots or CI logs. Piped output keeps the plain,
// grep-friendly formats, and --json output is never styled.

#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>
#include <vector>

namespace net::term {

struct Mode {
    bool pretty = false;  // boxes and aligned layout
    bool color = false;   // 24-bit ANSI color
};
Mode detect(std::FILE* stream);

class Painter {
public:
    explicit Painter(bool color = false) : color_(color) {}
    std::string num(std::string_view s) const;     // neon gold, bold: every number
    std::string label(std::string_view s) const;   // baby blue
    std::string muted(std::string_view s) const;   // slate: units, separators
    std::string accent(std::string_view s) const;  // bright baby blue: titles, addresses
    std::string frame(std::string_view s) const;   // navy blue: box lines
    bool color() const noexcept { return color_; }

private:
    std::string wrap(std::string_view s, std::string_view sgr) const;
    bool color_;
};

std::string group(std::uint64_t v);             // 1234567       -> "1,234,567"
std::string fixed(double v, int decimals);      // 1234.56, 1    -> "1,234.6"
std::string mb(double bytes);                   // 1.5e6         -> "1.5 MB"
std::size_t visible_width(std::string_view s);  // skips ANSI escapes, counts UTF-8 code points
std::string pad_right(std::string_view s, std::size_t width);

// Rounded box; every line is padded to the same visible width.
//   ╭─ title ─────────╮
//   │ line            │
//   ╰─────────────────╯
std::string box(const Painter& p, std::string_view title, const std::vector<std::string>& lines);

}  // namespace net::term
