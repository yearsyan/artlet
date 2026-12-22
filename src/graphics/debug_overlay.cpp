#include "graphics/debug_overlay.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace artlet::gfx {
namespace {

struct Color {
    uint8_t r = 255;
    uint8_t g = 255;
    uint8_t b = 255;
    uint8_t a = 255;
};

constexpr Color kCardBg{11, 15, 24, 214};
constexpr Color kCardBorder{71, 85, 105, 200};
constexpr Color kDivider{51, 65, 85, 190};
constexpr Color kPlotBg{6, 10, 18, 224};
constexpr Color kPlotBorder{51, 65, 85, 180};
constexpr Color kPlotRefLine{148, 163, 184, 115};
constexpr Color kTextPrimary{241, 245, 249, 255};
constexpr Color kTextLabel{125, 211, 252, 255};
constexpr Color kTextMuted{148, 163, 184, 255};
constexpr Color kGreen{74, 222, 128, 255};
constexpr Color kGreenFill{74, 222, 128, 110};
constexpr Color kAmber{251, 191, 36, 255};
constexpr Color kAmberFill{251, 191, 36, 120};
constexpr Color kRed{248, 113, 113, 255};
constexpr Color kRedFill{248, 113, 113, 125};
constexpr Color kIdleBar{71, 85, 105, 120};
constexpr Color kBadgeBg{30, 41, 59, 230};

// Crisp 5x8 ASCII bitmap font for codes 32..126.
// Each byte encodes 5 horizontal pixels in bits 4..0 (MSB left), top-to-bottom rows 0..7.
// Row 7 is reserved for lowercase descenders (g, j, p, q, y) and comma/semicolon tails.
constexpr std::array<std::array<uint8_t, 8>, 95> kFont5x8 = {{
    {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00},  // ' ' (32)
    {0x04, 0x04, 0x04, 0x04, 0x04, 0x00, 0x04, 0x00},  // '!'
    {0x0A, 0x0A, 0x0A, 0x00, 0x00, 0x00, 0x00, 0x00},  // '"'
    {0x0A, 0x0A, 0x1F, 0x0A, 0x1F, 0x0A, 0x0A, 0x00},  // '#'
    {0x04, 0x0F, 0x14, 0x0E, 0x05, 0x1E, 0x04, 0x00},  // '$'
    {0x18, 0x19, 0x02, 0x04, 0x08, 0x13, 0x03, 0x00},  // '%'
    {0x0C, 0x12, 0x14, 0x08, 0x15, 0x12, 0x0D, 0x00},  // '&'
    {0x04, 0x04, 0x08, 0x00, 0x00, 0x00, 0x00, 0x00},  // '''
    {0x02, 0x04, 0x08, 0x08, 0x08, 0x04, 0x02, 0x00},  // '('
    {0x08, 0x04, 0x02, 0x02, 0x02, 0x04, 0x08, 0x00},  // ')'
    {0x00, 0x04, 0x15, 0x0E, 0x15, 0x04, 0x00, 0x00},  // '*'
    {0x00, 0x04, 0x04, 0x1F, 0x04, 0x04, 0x00, 0x00},  // '+'
    {0x00, 0x00, 0x00, 0x00, 0x00, 0x04, 0x04, 0x08},  // ','
    {0x00, 0x00, 0x00, 0x1F, 0x00, 0x00, 0x00, 0x00},  // '-'
    {0x00, 0x00, 0x00, 0x00, 0x00, 0x0C, 0x0C, 0x00},  // '.'
    {0x01, 0x01, 0x02, 0x04, 0x08, 0x10, 0x10, 0x00},  // '/'
    {0x0E, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0E, 0x00},  // '0'
    {0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E, 0x00},  // '1'
    {0x0E, 0x11, 0x01, 0x02, 0x04, 0x08, 0x1F, 0x00},  // '2'
    {0x1F, 0x02, 0x04, 0x02, 0x01, 0x11, 0x0E, 0x00},  // '3'
    {0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02, 0x00},  // '4'
    {0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E, 0x00},  // '5'
    {0x06, 0x08, 0x10, 0x1E, 0x11, 0x11, 0x0E, 0x00},  // '6'
    {0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08, 0x00},  // '7'
    {0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E, 0x00},  // '8'
    {0x0E, 0x11, 0x11, 0x0F, 0x01, 0x02, 0x0C, 0x00},  // '9'
    {0x00, 0x00, 0x0C, 0x0C, 0x00, 0x0C, 0x0C, 0x00},  // ':'
    {0x00, 0x00, 0x04, 0x04, 0x00, 0x04, 0x04, 0x08},  // ';'
    {0x02, 0x04, 0x08, 0x10, 0x08, 0x04, 0x02, 0x00},  // '<'
    {0x00, 0x00, 0x1F, 0x00, 0x1F, 0x00, 0x00, 0x00},  // '='
    {0x08, 0x04, 0x02, 0x01, 0x02, 0x04, 0x08, 0x00},  // '>'
    {0x0E, 0x11, 0x01, 0x02, 0x04, 0x00, 0x04, 0x00},  // '?'
    {0x0E, 0x11, 0x17, 0x15, 0x17, 0x10, 0x0E, 0x00},  // '@'
    {0x0E, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11, 0x00},  // 'A'
    {0x1E, 0x11, 0x11, 0x1E, 0x11, 0x11, 0x1E, 0x00},  // 'B'
    {0x0E, 0x11, 0x10, 0x10, 0x10, 0x11, 0x0E, 0x00},  // 'C'
    {0x1C, 0x12, 0x11, 0x11, 0x11, 0x12, 0x1C, 0x00},  // 'D'
    {0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x1F, 0x00},  // 'E'
    {0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x10, 0x00},  // 'F'
    {0x0E, 0x11, 0x10, 0x17, 0x11, 0x11, 0x0F, 0x00},  // 'G'
    {0x11, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11, 0x00},  // 'H'
    {0x0E, 0x04, 0x04, 0x04, 0x04, 0x04, 0x0E, 0x00},  // 'I'
    {0x07, 0x02, 0x02, 0x02, 0x02, 0x12, 0x0C, 0x00},  // 'J'
    {0x11, 0x12, 0x14, 0x18, 0x14, 0x12, 0x11, 0x00},  // 'K'
    {0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x1F, 0x00},  // 'L'
    {0x11, 0x1B, 0x15, 0x15, 0x11, 0x11, 0x11, 0x00},  // 'M'
    {0x11, 0x19, 0x15, 0x13, 0x11, 0x11, 0x11, 0x00},  // 'N'
    {0x0E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E, 0x00},  // 'O'
    {0x1E, 0x11, 0x11, 0x1E, 0x10, 0x10, 0x10, 0x00},  // 'P'
    {0x0E, 0x11, 0x11, 0x11, 0x15, 0x12, 0x0D, 0x00},  // 'Q'
    {0x1E, 0x11, 0x11, 0x1E, 0x14, 0x12, 0x11, 0x00},  // 'R'
    {0x0F, 0x10, 0x10, 0x0E, 0x01, 0x01, 0x1E, 0x00},  // 'S'
    {0x1F, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x00},  // 'T'
    {0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E, 0x00},  // 'U'
    {0x11, 0x11, 0x11, 0x11, 0x11, 0x0A, 0x04, 0x00},  // 'V'
    {0x11, 0x11, 0x11, 0x15, 0x15, 0x1B, 0x11, 0x00},  // 'W'
    {0x11, 0x11, 0x0A, 0x04, 0x0A, 0x11, 0x11, 0x00},  // 'X'
    {0x11, 0x11, 0x0A, 0x04, 0x04, 0x04, 0x04, 0x00},  // 'Y'
    {0x1F, 0x01, 0x02, 0x04, 0x08, 0x10, 0x1F, 0x00},  // 'Z'
    {0x0E, 0x08, 0x08, 0x08, 0x08, 0x08, 0x0E, 0x00},  // '['
    {0x10, 0x10, 0x08, 0x04, 0x02, 0x01, 0x01, 0x00},  // '\'
    {0x0E, 0x02, 0x02, 0x02, 0x02, 0x02, 0x0E, 0x00},  // ']'
    {0x04, 0x0A, 0x11, 0x00, 0x00, 0x00, 0x00, 0x00},  // '^'
    {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x1F, 0x00},  // '_'
    {0x08, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00},  // '`'
    {0x00, 0x00, 0x0E, 0x01, 0x0F, 0x11, 0x0F, 0x00},  // 'a'
    {0x10, 0x10, 0x1E, 0x11, 0x11, 0x11, 0x1E, 0x00},  // 'b'
    {0x00, 0x00, 0x0E, 0x10, 0x10, 0x10, 0x0E, 0x00},  // 'c'
    {0x01, 0x01, 0x0F, 0x11, 0x11, 0x11, 0x0F, 0x00},  // 'd'
    {0x00, 0x00, 0x0E, 0x11, 0x1F, 0x10, 0x0E, 0x00},  // 'e'
    {0x06, 0x08, 0x1C, 0x08, 0x08, 0x08, 0x08, 0x00},  // 'f'
    {0x00, 0x00, 0x0F, 0x11, 0x11, 0x0F, 0x01, 0x0E},  // 'g'
    {0x10, 0x10, 0x1E, 0x11, 0x11, 0x11, 0x11, 0x00},  // 'h'
    {0x04, 0x00, 0x0C, 0x04, 0x04, 0x04, 0x0E, 0x00},  // 'i'
    {0x02, 0x00, 0x06, 0x02, 0x02, 0x02, 0x12, 0x0C},  // 'j'
    {0x10, 0x10, 0x12, 0x14, 0x18, 0x14, 0x12, 0x00},  // 'k'
    {0x0C, 0x04, 0x04, 0x04, 0x04, 0x04, 0x0E, 0x00},  // 'l'
    {0x00, 0x00, 0x1A, 0x15, 0x15, 0x15, 0x15, 0x00},  // 'm'
    {0x00, 0x00, 0x1E, 0x11, 0x11, 0x11, 0x11, 0x00},  // 'n'
    {0x00, 0x00, 0x0E, 0x11, 0x11, 0x11, 0x0E, 0x00},  // 'o'
    {0x00, 0x00, 0x1E, 0x11, 0x11, 0x1E, 0x10, 0x10},  // 'p'
    {0x00, 0x00, 0x0F, 0x11, 0x11, 0x0F, 0x01, 0x01},  // 'q'
    {0x00, 0x00, 0x16, 0x19, 0x10, 0x10, 0x10, 0x00},  // 'r'
    {0x00, 0x00, 0x0F, 0x10, 0x0E, 0x01, 0x1E, 0x00},  // 's'
    {0x08, 0x08, 0x1C, 0x08, 0x08, 0x09, 0x06, 0x00},  // 't'
    {0x00, 0x00, 0x11, 0x11, 0x11, 0x11, 0x0F, 0x00},  // 'u'
    {0x00, 0x00, 0x11, 0x11, 0x11, 0x0A, 0x04, 0x00},  // 'v'
    {0x00, 0x00, 0x11, 0x11, 0x15, 0x15, 0x0A, 0x00},  // 'w'
    {0x00, 0x00, 0x11, 0x0A, 0x04, 0x0A, 0x11, 0x00},  // 'x'
    {0x00, 0x00, 0x11, 0x11, 0x11, 0x0F, 0x01, 0x0E},  // 'y'
    {0x00, 0x00, 0x1F, 0x02, 0x04, 0x08, 0x1F, 0x00},  // 'z'
    {0x02, 0x04, 0x04, 0x08, 0x04, 0x04, 0x02, 0x00},  // '{'
    {0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x00},  // '|'
    {0x08, 0x04, 0x04, 0x02, 0x04, 0x04, 0x08, 0x00},  // '}'
    {0x00, 0x08, 0x15, 0x02, 0x00, 0x00, 0x00, 0x00},  // '~' (126)
}};

class Canvas {
public:
    Canvas(std::vector<uint8_t>& buf, uint32_t w, uint32_t h, uint32_t scale)
        : buf_(buf), w_(w), h_(h), scale_(std::max<uint32_t>(1u, scale)) {
        buf_.assign(static_cast<size_t>(w_) * static_cast<size_t>(h_) * 4u, 0);
    }

    void blend_px(int32_t x, int32_t y, Color src) {
        if (x < 0 || y < 0 || static_cast<uint32_t>(x) >= w_ || static_cast<uint32_t>(y) >= h_) {
            return;
        }
        uint8_t* dst = &buf_[(static_cast<size_t>(y) * w_ + static_cast<size_t>(x)) * 4u];
        const uint32_t sa = src.a;
        const uint32_t sr = (static_cast<uint32_t>(src.r) * sa + 127u) / 255u;
        const uint32_t sg = (static_cast<uint32_t>(src.g) * sa + 127u) / 255u;
        const uint32_t sb = (static_cast<uint32_t>(src.b) * sa + 127u) / 255u;
        if (sa == 255u) {
            dst[0] = static_cast<uint8_t>(sr);
            dst[1] = static_cast<uint8_t>(sg);
            dst[2] = static_cast<uint8_t>(sb);
            dst[3] = 255u;
            return;
        }
        const uint32_t inv = 255u - sa;
        dst[0] = static_cast<uint8_t>(std::min<uint32_t>(255u, sr + (dst[0] * inv + 127u) / 255u));
        dst[1] = static_cast<uint8_t>(std::min<uint32_t>(255u, sg + (dst[1] * inv + 127u) / 255u));
        dst[2] = static_cast<uint8_t>(std::min<uint32_t>(255u, sb + (dst[2] * inv + 127u) / 255u));
        dst[3] = static_cast<uint8_t>(std::min<uint32_t>(255u, sa + (dst[3] * inv + 127u) / 255u));
    }

    void fill_rect(int32_t x, int32_t y, int32_t rw, int32_t rh, Color c) {
        if (rw <= 0 || rh <= 0) return;
        const int32_t x0 = std::max<int32_t>(0, x);
        const int32_t y0 = std::max<int32_t>(0, y);
        const int32_t x1 = std::min<int32_t>(static_cast<int32_t>(w_), x + rw);
        const int32_t y1 = std::min<int32_t>(static_cast<int32_t>(h_), y + rh);
        for (int32_t py = y0; py < y1; ++py) {
            for (int32_t px = x0; px < x1; ++px) {
                blend_px(px, py, c);
            }
        }
    }

    // Fills a card with subtly chamfered corners and a crisp 1-unit border.
    void draw_card(Color bg, Color border) {
        const int32_t s = static_cast<int32_t>(scale_);
        const int32_t cut = 2 * s;
        const int32_t bw = static_cast<int32_t>(w_);
        const int32_t bh = static_cast<int32_t>(h_);
        for (int32_t y = 0; y < bh; ++y) {
            int32_t inset = 0;
            if (y < cut) inset = cut - y;
            else if (y >= bh - cut) inset = y - (bh - 1 - cut);
            for (int32_t x = inset; x < bw - inset; ++x) {
                const bool on_border = (y < s) || (y >= bh - s) ||
                                       (x < inset + s) || (x >= bw - inset - s);
                blend_px(x, y, on_border ? border : bg);
            }
        }
    }

    void draw_rect_border(int32_t x, int32_t y, int32_t rw, int32_t rh, Color c) {
        const int32_t s = static_cast<int32_t>(scale_);
        fill_rect(x, y, rw, s, c);
        fill_rect(x, y + rh - s, rw, s, c);
        fill_rect(x, y + s, s, rh - 2 * s, c);
        fill_rect(x + rw - s, y + s, s, rh - 2 * s, c);
    }

    void draw_char(int32_t x, int32_t y, char ch, Color c) {
        const unsigned char uc = static_cast<unsigned char>(ch);
        if (uc < 32 || uc > 126) return;
        const auto& glyph = kFont5x8[uc - 32];
        const int32_t s = static_cast<int32_t>(scale_);
        for (int32_t row = 0; row < 8; ++row) {
            const uint8_t bits = glyph[static_cast<size_t>(row)];
            if (bits == 0) continue;
            for (int32_t col = 0; col < 5; ++col) {
                if (bits & (1u << (4 - col))) {
                    fill_rect(x + col * s, y + row * s, s, s, c);
                }
            }
        }
    }

    int32_t draw_text(int32_t x, int32_t y, std::string_view text, Color c, int32_t max_chars = 999) {
        const int32_t step = 6 * static_cast<int32_t>(scale_);
        int32_t cx = x;
        int32_t drawn = 0;
        for (char ch : text) {
            if (drawn >= max_chars) break;
            draw_char(cx, y, ch, c);
            cx += step;
            ++drawn;
        }
        return cx;
    }

    void draw_line(int32_t x0, int32_t y0, int32_t x1, int32_t y1, Color c, int32_t thickness) {
        const int32_t dx = std::abs(x1 - x0);
        const int32_t dy = std::abs(y1 - y0);
        const int32_t sx = (x0 < x1) ? 1 : -1;
        const int32_t sy = (y0 < y1) ? 1 : -1;
        int32_t err = dx - dy;
        while (true) {
            fill_rect(x0, y0, thickness, thickness, c);
            if (x0 == x1 && y0 == y1) break;
            const int32_t e2 = 2 * err;
            if (e2 > -dy) {
                err -= dy;
                x0 += sx;
            }
            if (e2 < dx) {
                err += dx;
                y0 += sy;
            }
        }
    }

private:
    std::vector<uint8_t>& buf_;
    uint32_t w_;
    uint32_t h_;
    uint32_t scale_;
};

std::string to_lower_ascii(std::string_view s) {
    std::string out(s.size(), '\0');
    for (size_t i = 0; i < s.size(); ++i) {
        out[i] = static_cast<char>(std::tolower(static_cast<unsigned char>(s[i])));
    }
    return out;
}

std::string shorten_activity(const std::string& activity, const std::string& pkg, size_t max_len) {
    if (activity.empty()) return "(none)";
    std::string s = activity;
    if (!pkg.empty() && s.rfind(pkg, 0) == 0 && s.size() > pkg.size() && s[pkg.size()] == '.') {
        s = s.substr(pkg.size());
    }
    if (s.size() <= max_len) return s;
    const size_t last_dot = s.rfind('.');
    if (last_dot != std::string::npos && s.size() - last_dot <= max_len) {
        return s.substr(last_dot);
    }
    if (max_len <= 3) return s.substr(0, max_len);
    return "..." + s.substr(s.size() - (max_len - 3));
}

std::string truncate_tail(const std::string& s, size_t max_len) {
    if (s.size() <= max_len) return s;
    if (max_len <= 3) return s.substr(0, max_len);
    return s.substr(0, max_len - 3) + "...";
}

std::string compact_gl_renderer(const std::string& raw) {
    if (raw.empty()) return "Software";
    std::string s = raw;
    // Shorten verbose ANGLE strings like:
    // "ANGLE (Apple, ANGLE Metal Renderer: Apple M4 Pro, Unspecified Version)"
    constexpr std::string_view kMetalPrefix = "ANGLE Metal Renderer: ";
    const size_t mp = s.find(kMetalPrefix);
    if (mp != std::string::npos) {
        std::string chip = s.substr(mp + kMetalPrefix.size());
        const size_t comma = chip.find(',');
        if (comma != std::string::npos) chip.resize(comma);
        const size_t rparen = chip.find(')');
        if (rparen != std::string::npos) chip.resize(rparen);
        return "ANGLE Metal: " + chip;
    }
    constexpr std::string_view kUnspec = ", Unspecified Version";
    const size_t up = s.find(kUnspec);
    if (up != std::string::npos) {
        s.erase(up, kUnspec.size());
    }
    return s;
}

const char* vsync_source_label(VsyncSourceKind kind) {
    switch (kind) {
        case VsyncSourceKind::HostDisplay: return "HostDisplay";
        case VsyncSourceKind::Controlled: return "Controlled";
        case VsyncSourceKind::Software: return "Software";
    }
    return "Unknown";
}

Color fps_color(double fps, double target_hz, bool idle) {
    if (idle) return kTextMuted;
    const double ref = std::max(15.0, target_hz);
    if (fps >= ref * 0.85) return kGreen;
    if (fps >= ref * 0.50) return kAmber;
    return kRed;
}

Color bucket_stroke_color(float fps, float worst_dt_ms, double target_hz) {
    const double ref = std::max(15.0, target_hz);
    const double target_ms = 1000.0 / ref;
    if (fps >= ref * 0.85 && worst_dt_ms <= target_ms * 1.65) return kGreen;
    if (fps >= ref * 0.50 && worst_dt_ms <= target_ms * 2.5) return kAmber;
    return kRed;
}

Color bucket_fill_color(float fps, float worst_dt_ms, double target_hz) {
    const double ref = std::max(15.0, target_hz);
    const double target_ms = 1000.0 / ref;
    if (fps >= ref * 0.85 && worst_dt_ms <= target_ms * 1.65) return kGreenFill;
    if (fps >= ref * 0.50 && worst_dt_ms <= target_ms * 2.5) return kAmberFill;
    return kRedFill;
}

}  // namespace

bool parse_debug_overlay_mode(std::string_view text, DebugOverlayMode* out) {
    if (!out) return false;
    const std::string low = to_lower_ascii(text);
    if (low == "off" || low == "0" || low == "false" || low == "no" || low == "none") {
        *out = DebugOverlayMode::Off;
        return true;
    }
    if (low == "compact" || low == "basic" || low == "mini" || low == "short" ||
        low == "1" || low == "true" || low == "yes" || low == "on") {
        *out = DebugOverlayMode::Compact;
        return true;
    }
    if (low == "full" || low == "detail" || low == "detailed" || low == "verbose") {
        *out = DebugOverlayMode::Full;
        return true;
    }
    return false;
}

const char* debug_overlay_mode_name(DebugOverlayMode mode) {
    switch (mode) {
        case DebugOverlayMode::Off: return "off";
        case DebugOverlayMode::Compact: return "compact";
        case DebugOverlayMode::Full: return "full";
    }
    return "off";
}

void DebugOverlay::record_android_frame(int64_t now_ns,
                                        uint64_t /*frame_id*/,
                                        uint64_t superseded_frames) {
    total_superseded_frames_ += superseded_frames;
    double dt_ms = 0.0;
    if (last_frame_ts_ns_ > 0 && now_ns > last_frame_ts_ns_) {
        const double raw_ms = static_cast<double>(now_ns - last_frame_ts_ns_) / 1'000'000.0;
        if (raw_ms <= 500.0) {
            dt_ms = raw_ms;
        }
    }
    last_frame_ts_ns_ = now_ns;

    frame_ring_[frame_ring_head_] = FramePoint{now_ns, dt_ms};
    frame_ring_head_ = (frame_ring_head_ + 1) % kFrameRingSize;
    if (frame_ring_count_ < kFrameRingSize) ++frame_ring_count_;

    if (current_bucket_start_ns_ == 0) {
        current_bucket_start_ns_ = now_ns;
    } else if (now_ns - current_bucket_start_ns_ >= kBucketDurationNs) {
        advance_buckets(now_ns, 360.0);
    }

    ++bucket_frame_count_;
    if (dt_ms > 0.0) {
        bucket_dt_sum_ms_ += dt_ms;
        ++bucket_dt_samples_;
        if (dt_ms > bucket_worst_dt_ms_) {
            bucket_worst_dt_ms_ = dt_ms;
        }
    }
}

void DebugOverlay::record_input_event(int64_t now_ns) {
    if (pending_input_ns_ == 0 && now_ns > 0) {
        pending_input_ns_ = now_ns;
    }
}

void DebugOverlay::record_frame_presented(int64_t present_done_ns) {
    if (pending_input_ns_ > 0 && present_done_ns >= pending_input_ns_) {
        const double ms = static_cast<double>(present_done_ns - pending_input_ns_) / 1'000'000.0;
        if (ms <= 2000.0) {
            last_input_to_present_ms_ = ms;
            last_input_sample_ts_ns_ = present_done_ns;
        }
        pending_input_ns_ = 0;
    }
}

void DebugOverlay::advance_buckets(int64_t now_ns, double max_plausible_fps) {
    if (current_bucket_start_ns_ == 0) {
        current_bucket_start_ns_ = now_ns;
        return;
    }
    const int64_t elapsed = now_ns - current_bucket_start_ns_;
    if (elapsed < kBucketDurationNs) return;

    int64_t steps = elapsed / kBucketDurationNs;
    const int64_t clamped_steps = std::min<int64_t>(steps, static_cast<int64_t>(kSparklineBuckets));
    if (steps > clamped_steps) {
        current_bucket_start_ns_ = now_ns - clamped_steps * kBucketDurationNs;
    }

    for (int64_t i = 0; i < clamped_steps; ++i) {
        SparkBucket b{};
        if (i == 0 && bucket_frame_count_ > 0) {
            b.active = true;
            if (bucket_dt_samples_ > 0 && bucket_dt_sum_ms_ > 0.0) {
                const double avg_dt = bucket_dt_sum_ms_ / static_cast<double>(bucket_dt_samples_);
                b.fps = static_cast<float>(std::clamp(1000.0 / avg_dt, 0.0, max_plausible_fps));
                b.worst_dt_ms = static_cast<float>(bucket_worst_dt_ms_);
            } else {
                const double bucket_s = static_cast<double>(kBucketDurationNs) / 1'000'000'000.0;
                b.fps = static_cast<float>(
                    std::clamp(static_cast<double>(bucket_frame_count_) / bucket_s, 0.0, max_plausible_fps));
                b.worst_dt_ms = b.fps > 0.1f ? (1000.0f / b.fps) : 0.0f;
            }
        }
        spark_[spark_head_] = b;
        spark_head_ = (spark_head_ + 1) % kSparklineBuckets;
        if (spark_count_ < kSparklineBuckets) ++spark_count_;

        bucket_frame_count_ = 0;
        bucket_dt_sum_ms_ = 0.0;
        bucket_dt_samples_ = 0;
        bucket_worst_dt_ms_ = 0.0;
        current_bucket_start_ns_ += kBucketDurationNs;
    }
}

bool DebugOverlay::update(int64_t now_ns,
                          DebugOverlayMode mode,
                          bool visible,
                          const DebugOverlayInput& in,
                          uint32_t ui_scale) {
    const double max_plausible_fps =
        std::clamp(std::max(in.display_refresh_hz, in.effective_refresh_hz) * 1.25, 60.0, 360.0);
    advance_buckets(now_ns, max_plausible_fps);

    const bool should_show = visible && (mode != DebugOverlayMode::Off);
    if (!should_show) {
        const bool was_visible = visible_;
        visible_ = false;
        if (was_visible) {
            ++revision_;
            return true;
        }
        return false;
    }

    visible_ = true;
    render_bitmap(now_ns, mode, in, std::clamp(ui_scale, 1u, 3u));
    ++revision_;
    return true;
}

DebugOverlayBitmap DebugOverlay::bitmap() const {
    if (!visible_ || pixels_.empty() || width_ == 0 || height_ == 0) {
        return {};
    }
    return DebugOverlayBitmap{width_, height_, revision_, pixels_.data()};
}

void DebugOverlay::render_bitmap(int64_t now_ns,
                                 DebugOverlayMode mode,
                                 const DebugOverlayInput& in,
                                 uint32_t ui_scale) {
    // Compute rolling 1-second FPS & frame-time statistics from recent Android frames.
    constexpr int64_t kWindowNs = 1'000'000'000LL;
    constexpr int64_t kIdleCutoffNs = 600'000'000LL;

    std::vector<double> dts;
    dts.reserve(frame_ring_count_);
    size_t window_frames = 0;
    int64_t earliest_ts = 0;
    int64_t latest_ts = 0;
    for (size_t i = 0; i < frame_ring_count_; ++i) {
        const size_t idx =
            (frame_ring_head_ + kFrameRingSize - frame_ring_count_ + i) % kFrameRingSize;
        const FramePoint& pt = frame_ring_[idx];
        if (pt.ts_ns > 0 && now_ns - pt.ts_ns <= kWindowNs) {
            if (window_frames == 0) earliest_ts = pt.ts_ns;
            latest_ts = pt.ts_ns;
            ++window_frames;
            if (pt.dt_ms > 0.0) {
                dts.push_back(pt.dt_ms);
            }
        }
    }

    const bool idle = (last_frame_ts_ns_ == 0) || (now_ns - last_frame_ts_ns_ > kIdleCutoffNs);
    double fps = 0.0;
    if (!idle && window_frames > 0) {
        if (window_frames >= 2 && latest_ts > earliest_ts) {
            const double span_s = static_cast<double>(latest_ts - earliest_ts) / 1'000'000'000.0;
            fps = static_cast<double>(window_frames - 1) / std::max(span_s, 0.05);
        } else if (!dts.empty()) {
            fps = 1000.0 / std::max(dts.back(), 1.0);
        } else {
            fps = static_cast<double>(window_frames);
        }
        const double ceiling = std::max(in.display_refresh_hz, in.effective_refresh_hz) * 1.15;
        fps = std::clamp(fps, 0.0, std::max(60.0, ceiling));
    }

    double avg_ms = 0.0;
    double p95_ms = 0.0;
    if (!dts.empty()) {
        double sum = 0.0;
        for (double v : dts) sum += v;
        avg_ms = sum / static_cast<double>(dts.size());
        std::sort(dts.begin(), dts.end());
        const size_t p95_idx = std::min(dts.size() - 1, (dts.size() * 95) / 100);
        p95_ms = dts[p95_idx];
    }

    const double target_hz =
        (in.effective_refresh_hz >= 15.0) ? in.effective_refresh_hz : 60.0;
    const uint64_t total_drops =
        total_superseded_frames_ + in.hw_dropped_frames + in.sync_dropped_frames;

    // Layout geometry in logical units (multiplied by ui_scale for crisp Retina rendering).
    const bool full = (mode == DebugOverlayMode::Full);
    const int32_t s = static_cast<int32_t>(ui_scale);
    const int32_t cols = full ? 48 : 46;
    const int32_t pad_x = 8;
    const int32_t pad_y = 6;
    const int32_t line_h = 11;
    const int32_t spark_h = full ? 32 : 20;
    const int32_t spark_gap_top = 2;
    const int32_t spark_gap_bot = 4;
    const int32_t divider_h = 7;

    const int32_t content_w = cols * 6;
    const int32_t logical_w = content_w + pad_x * 2;
    int32_t logical_h = pad_y * 2 + 5 * line_h + spark_gap_top + spark_h + spark_gap_bot;
    if (full) {
        logical_h += divider_h + 5 * line_h;
    }

    width_ = static_cast<uint32_t>(logical_w * s);
    height_ = static_cast<uint32_t>(logical_h * s);
    Canvas canvas(pixels_, width_, height_, ui_scale);
    canvas.draw_card(kCardBg, kCardBorder);

    const int32_t x0 = pad_x * s;
    const int32_t right_x = (pad_x + content_w) * s;
    int32_t y = pad_y * s;

    auto draw_label = [&](int32_t x, int32_t ly, const char* tag) -> int32_t {
        return canvas.draw_text(x, ly, tag, kTextLabel) + 4 * s;
    };

    // --- Line 1: FPS / Refresh Hz / Frame time / Drops + Hotkey hint ---
    {
        // Status indicator dot
        const Color dot_col = fps_color(fps, target_hz, idle);
        canvas.fill_rect(x0, y + 2 * s, 4 * s, 4 * s, dot_col);
        int32_t cx = x0 + 7 * s;
        cx = canvas.draw_text(cx, y, "FPS ", kTextLabel);

        char buf[96];
        if (idle) {
            std::snprintf(buf, sizeof(buf), "0.0 idle");
            cx = canvas.draw_text(cx, y, buf, kTextMuted);
        } else {
            std::snprintf(buf, sizeof(buf), "%.1f", fps);
            cx = canvas.draw_text(cx, y, buf, dot_col);
        }
        std::snprintf(buf, sizeof(buf), "/%.0fHz", target_hz);
        cx = canvas.draw_text(cx, y, buf, kTextMuted);

        if (!idle && avg_ms > 0.0) {
            std::snprintf(buf, sizeof(buf), " %.1fms", avg_ms);
            cx = canvas.draw_text(cx, y, buf, kTextPrimary);
        }
        std::snprintf(buf, sizeof(buf), " drop %llu", static_cast<unsigned long long>(total_drops));
        canvas.draw_text(cx, y, buf, total_drops > 0 ? kAmber : kTextMuted);

        const char* hint = full ? "[F3]" : "[F3]";
        const int32_t hint_w = static_cast<int32_t>(std::strlen(hint)) * 6 * s;
        canvas.draw_text(right_x - hint_w, y, hint, kTextMuted);
    }
    y += (line_h + spark_gap_top) * s;

    // --- Mini FPS Sparkline Curve (64 x 200ms buckets = ~12.8s) ---
    {
        const int32_t plot_x = x0;
        const int32_t plot_y = y;
        const int32_t plot_w = content_w * s;
        const int32_t plot_h = spark_h * s;
        canvas.fill_rect(plot_x, plot_y, plot_w, plot_h, kPlotBg);
        canvas.draw_rect_border(plot_x, plot_y, plot_w, plot_h, kPlotBorder);

        const int32_t inner_x = plot_x + 2 * s;
        const int32_t inner_y = plot_y + 2 * s;
        const int32_t label_cols = full ? 6 : 4;  // room on right for "120" / "60"
        const int32_t inner_w = std::max(16 * s, plot_w - (4 + label_cols * 6) * s);
        const int32_t inner_h = std::max(8 * s, plot_h - 4 * s);

        const double chart_max_fps = std::max(60.0, target_hz * 1.12);
        const int32_t ref_y = inner_y + inner_h - 1 * s -
            static_cast<int32_t>(std::lround(
                std::clamp(target_hz / chart_max_fps, 0.0, 1.0) * static_cast<double>(inner_h - s)));
        // Dashed target-Hz reference line
        for (int32_t dx = 0; dx < inner_w; dx += 4 * s) {
            canvas.fill_rect(inner_x + dx, ref_y, std::min(2 * s, inner_w - dx), s, kPlotRefLine);
        }

        // Compose chronological array of kSparklineBuckets samples (including live in-progress bucket).
        std::array<SparkBucket, kSparklineBuckets> pts{};
        const size_t pad = (spark_count_ < kSparklineBuckets) ? (kSparklineBuckets - spark_count_) : 0;
        for (size_t i = 0; i < spark_count_; ++i) {
            const size_t src =
                (spark_head_ + kSparklineBuckets - spark_count_ + i) % kSparklineBuckets;
            pts[pad + i] = spark_[src];
        }
        // Reflect current live bucket on the rightmost slot if active.
        if (bucket_frame_count_ > 0) {
            for (size_t i = 0; i + 1 < kSparklineBuckets; ++i) {
                pts[i] = pts[i + 1];
            }
            SparkBucket live{};
            live.active = true;
            if (bucket_dt_samples_ > 0 && bucket_dt_sum_ms_ > 0.0) {
                const double adt = bucket_dt_sum_ms_ / static_cast<double>(bucket_dt_samples_);
                live.fps = static_cast<float>(std::clamp(1000.0 / adt, 0.0, chart_max_fps));
                live.worst_dt_ms = static_cast<float>(bucket_worst_dt_ms_);
            } else {
                live.fps = static_cast<float>(std::clamp(fps, 0.0, chart_max_fps));
                live.worst_dt_ms = avg_ms > 0.0 ? static_cast<float>(avg_ms) : 0.0f;
            }
            pts[kSparklineBuckets - 1] = live;
        }

        int32_t prev_px = -1;
        int32_t prev_py = -1;
        bool prev_active = false;
        for (size_t i = 0; i < kSparklineBuckets; ++i) {
            const int32_t bx0 = inner_x + static_cast<int32_t>((i * static_cast<size_t>(inner_w)) / kSparklineBuckets);
            const int32_t bx1 = inner_x + static_cast<int32_t>(((i + 1) * static_cast<size_t>(inner_w)) / kSparklineBuckets);
            const int32_t bw = std::max(s, bx1 - bx0);
            const SparkBucket& b = pts[i];
            if (!b.active || b.fps <= 0.05f) {
                canvas.fill_rect(bx0, inner_y + inner_h - s, std::max(s, bw - s), s, kIdleBar);
                prev_active = false;
                continue;
            }
            const double norm = std::clamp(static_cast<double>(b.fps) / chart_max_fps, 0.0, 1.0);
            const int32_t bar_h = std::max(s, static_cast<int32_t>(std::lround(norm * static_cast<double>(inner_h))));
            const int32_t top_y = inner_y + inner_h - bar_h;
            const Color fill_col = bucket_fill_color(b.fps, b.worst_dt_ms, target_hz);
            const Color stroke_col = bucket_stroke_color(b.fps, b.worst_dt_ms, target_hz);
            canvas.fill_rect(bx0, top_y, bw, bar_h, fill_col);

            const int32_t cx_pt = bx0 + bw / 2;
            if (prev_active && prev_px >= 0) {
                canvas.draw_line(prev_px, prev_py, cx_pt, top_y, stroke_col, s);
            } else {
                canvas.fill_rect(bx0, top_y, bw, s, stroke_col);
            }
            prev_px = cx_pt;
            prev_py = top_y;
            prev_active = true;
        }

        // Right-edge scale labels inside plot box
        char scale_buf[16];
        std::snprintf(scale_buf, sizeof(scale_buf), "%.0f", target_hz);
        const int32_t lbl_x = inner_x + inner_w + 2 * s;
        canvas.draw_text(lbl_x, std::clamp(ref_y - 3 * s, inner_y, inner_y + inner_h - 8 * s),
                         scale_buf, kTextMuted);
        if (full) {
            canvas.draw_text(lbl_x, inner_y + inner_h - 7 * s, "0fps", kTextMuted);
        }
    }
    y += (spark_h + spark_gap_bot) * s;

    // --- Line 2: Resolution / DP / DPI / Density ---
    {
        const uint32_t eff_dpi = in.dpi > 0 ? in.dpi : 420u;
        const double density = static_cast<double>(eff_dpi) / 160.0;
        const uint32_t dp_w = static_cast<uint32_t>(std::lround(static_cast<double>(in.android_w) / density));
        const uint32_t dp_h = static_cast<uint32_t>(std::lround(static_cast<double>(in.android_h) / density));
        char buf[96];
        std::snprintf(buf, sizeof(buf), "%ux%u (%ux%udp) %udpi %.2fx",
                      in.android_w, in.android_h, dp_w, dp_h, eff_dpi, density);
        int32_t cx = draw_label(x0, y, "DSP");
        canvas.draw_text(cx, y, buf, kTextPrimary, cols - 4);
    }
    y += line_h * s;

    // --- Line 3: Render Path + Host Window Physical Pixels ---
    {
        char buf[96];
        const char* path = in.present_path.empty() ? "SDL" : in.present_path.c_str();
        std::snprintf(buf, sizeof(buf), "%s  win %ux%upx",
                      path, in.window_pixel_w, in.window_pixel_h);
        int32_t cx = draw_label(x0, y, "GFX");
        canvas.draw_text(cx, y, buf, kTextPrimary, cols - 4);
    }
    y += line_h * s;

    // --- Line 4: Memory Footprint / Limit, CPU%, Thread Count ---
    {
        const uint64_t mem_mb = in.mem_footprint_bytes / (1024ULL * 1024ULL);
        const uint64_t lim_mb = in.mem_limit_bytes / (1024ULL * 1024ULL);
        Color mem_col = kTextPrimary;
        if (lim_mb > 0) {
            const double ratio = static_cast<double>(mem_mb) / static_cast<double>(lim_mb);
            if (ratio >= 0.90) mem_col = kRed;
            else if (ratio >= 0.75) mem_col = kAmber;
        }
        int32_t cx = draw_label(x0, y, "SYS");
        char buf[96];
        if (lim_mb > 0) {
            std::snprintf(buf, sizeof(buf), "MEM %llu/%lluM",
                          static_cast<unsigned long long>(mem_mb),
                          static_cast<unsigned long long>(lim_mb));
        } else {
            std::snprintf(buf, sizeof(buf), "MEM %lluM", static_cast<unsigned long long>(mem_mb));
        }
        cx = canvas.draw_text(cx, y, buf, mem_col);
        std::snprintf(buf, sizeof(buf), "  CPU %.0f%%  THR %u",
                      std::max(0.0, in.cpu_percent), in.thread_count);
        canvas.draw_text(cx, y, buf, kTextPrimary);
    }
    y += line_h * s;

    // --- Line 5: Top Activity + Non-default status badges ---
    {
        std::string badges;
        if (!in.network_online) {
            badges += " NET:off";
        } else if (in.network_latency_ms > 0) {
            badges += " NET:" + std::to_string(in.network_latency_ms) + "ms";
        }
        if (in.controlled_clock) badges += " CLK:ctrl";
        if (in.max_fps_cap > 0) badges += " CAP:" + std::to_string(in.max_fps_cap);
        if (!in.freeform_mode) badges += " FIXED";

        int32_t cx = draw_label(x0, y, "ACT");
        const size_t avail_cols = static_cast<size_t>(std::max<int32_t>(8, cols - 4));
        const size_t badge_cols = badges.size();
        const size_t act_cols =
            (badge_cols + 1 < avail_cols) ? (avail_cols - badge_cols) : avail_cols;
        const std::string act_str = shorten_activity(in.activity_name, in.package_name, act_cols);
        canvas.draw_text(cx, y, act_str, kTextPrimary, static_cast<int32_t>(act_cols));

        if (!badges.empty() && badge_cols < avail_cols) {
            const int32_t bx = right_x - static_cast<int32_t>(badges.size()) * 6 * s;
            canvas.fill_rect(bx - 2 * s, y - s, static_cast<int32_t>(badges.size()) * 6 * s + 3 * s,
                             9 * s, kBadgeBg);
            canvas.draw_text(bx, y, badges, kAmber);
        }
    }
    y += line_h * s;

    if (!full) return;

    // --- Detailed / Full Mode Extra Section ---
    canvas.fill_rect(x0, y + 3 * s, content_w * s, s, kDivider);
    y += divider_h * s;

    // Line 6: Frame Timing + Input-to-Present Latency
    {
        int32_t cx = draw_label(x0, y, "TIM");
        char buf[96];
        const bool fresh_input =
            (last_input_to_present_ms_ >= 0.0) &&
            (now_ns - last_input_sample_ts_ns_ <= 10'000'000'000LL);
        if (fresh_input) {
            std::snprintf(buf, sizeof(buf), "avg %.1fms  p95 %.1fms  in->scr %.1fms",
                          avg_ms, p95_ms, last_input_to_present_ms_);
        } else {
            std::snprintf(buf, sizeof(buf), "avg %.1fms  p95 %.1fms  in->scr --",
                          avg_ms, p95_ms);
        }
        canvas.draw_text(cx, y, buf, kTextPrimary, cols - 4);
    }
    y += line_h * s;

    // Line 7: VSync source, display Hz, SDL vsync, cap
    {
        int32_t cx = draw_label(x0, y, "VSN");
        char buf[96];
        char cap_buf[24];
        if (in.max_fps_cap > 0) {
            std::snprintf(cap_buf, sizeof(cap_buf), "%u", in.max_fps_cap);
        } else {
            std::snprintf(cap_buf, sizeof(cap_buf), "off");
        }
        std::snprintf(buf, sizeof(buf), "%s %.0fHz  sdlVsync %d  cap %s",
                      vsync_source_label(in.vsync_source),
                      in.display_refresh_hz,
                      in.sdl_vsync_actual,
                      cap_buf);
        canvas.draw_text(cx, y, buf, kTextPrimary, cols - 4);
    }
    y += line_h * s;

    // Line 8: GPU Renderer + Live Surfaces & EGL Contexts
    {
        int32_t cx = draw_label(x0, y, "GPU");
        char tail[64];
        std::snprintf(tail, sizeof(tail), " srf %llu+%llu egl %llu",
                      static_cast<unsigned long long>(in.live_gpu_surfaces),
                      static_cast<unsigned long long>(in.live_child_surfaces),
                      static_cast<unsigned long long>(in.live_egl_contexts));
        const size_t tail_len = std::strlen(tail);
        const size_t max_gpu = static_cast<size_t>(std::max<int32_t>(8, cols - 4 - static_cast<int32_t>(tail_len)));
        const std::string gpu_name = truncate_tail(compact_gl_renderer(in.gl_renderer), max_gpu);
        cx = canvas.draw_text(cx, y, gpu_name, kTextPrimary, static_cast<int32_t>(max_gpu));
        canvas.draw_text(cx, y, tail, kTextMuted);
    }
    y += line_h * s;

    // Line 9: Package, Window Mode, Guest Backend
    {
        int32_t cx = draw_label(x0, y, "APP");
        char tail[64];
        const char* wmode = in.freeform_mode ? "freeform" : "fixed";
        const char* guest = in.guest_backend.empty() ? "native" : in.guest_backend.c_str();
        std::snprintf(tail, sizeof(tail), " %s %s", wmode, guest);
        const size_t max_pkg =
            static_cast<size_t>(std::max<int32_t>(8, cols - 4 - static_cast<int32_t>(std::strlen(tail))));
        const std::string pkg = truncate_tail(in.package_name.empty() ? "(app)" : in.package_name, max_pkg);
        cx = canvas.draw_text(cx, y, pkg, kTextPrimary, static_cast<int32_t>(max_pkg));
        canvas.draw_text(cx, y, tail, kTextMuted);
    }
    y += line_h * s;

    // Line 10: Network, Clock, Hotkey Reminder
    {
        int32_t cx = draw_label(x0, y, "ENV");
        char buf[96];
        if (!in.network_online) {
            std::snprintf(buf, sizeof(buf), "NET offline  CLK %s",
                          in.controlled_clock ? "ctrl" : "rt");
        } else {
            std::snprintf(buf, sizeof(buf), "NET online %dms  CLK %s",
                          in.network_latency_ms,
                          in.controlled_clock ? "ctrl" : "rt");
        }
        canvas.draw_text(cx, y, buf, kTextPrimary, cols - 15);
        const char* hint = "[S+F3:mode]";
        const int32_t hint_w = static_cast<int32_t>(std::strlen(hint)) * 6 * s;
        canvas.draw_text(right_x - hint_w, y, hint, kTextMuted);
    }
}

}  // namespace artlet::gfx
