#include "graphics/framebuffer.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstring>
#include <fstream>
#include <vector>

namespace artlet::gfx {

namespace {

// Minimal 5x7 ASCII bitmap glyphs for self-contained diagnostic / mock rendering.
struct Glyph5x7 {
    char ch;
    uint8_t rows[7];
};

constexpr Glyph5x7 kFont5x7[] = {
    {' ', {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}},
    {'0', {0x0E, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0E}},
    {'1', {0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E}},
    {'2', {0x0E, 0x11, 0x01, 0x02, 0x04, 0x08, 0x1F}},
    {'3', {0x1F, 0x02, 0x04, 0x02, 0x01, 0x11, 0x0E}},
    {'4', {0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02}},
    {'5', {0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E}},
    {'6', {0x06, 0x08, 0x10, 0x1E, 0x11, 0x11, 0x0E}},
    {'7', {0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08}},
    {'8', {0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E}},
    {'9', {0x0E, 0x11, 0x11, 0x0F, 0x01, 0x02, 0x0C}},
    {':', {0x00, 0x04, 0x04, 0x00, 0x04, 0x04, 0x00}},
    {'+', {0x00, 0x04, 0x04, 0x1F, 0x04, 0x04, 0x00}},
    {'-', {0x00, 0x00, 0x00, 0x1F, 0x00, 0x00, 0x00}},
    {'.', {0x00, 0x00, 0x00, 0x00, 0x00, 0x0C, 0x0C}},
    {'A', {0x0E, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11}},
    {'B', {0x1E, 0x11, 0x11, 0x1E, 0x11, 0x11, 0x1E}},
    {'C', {0x0E, 0x11, 0x10, 0x10, 0x10, 0x11, 0x0E}},
    {'D', {0x1C, 0x12, 0x11, 0x11, 0x11, 0x12, 0x1C}},
    {'E', {0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x1F}},
    {'F', {0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x10}},
    {'G', {0x0E, 0x11, 0x10, 0x17, 0x11, 0x11, 0x0F}},
    {'H', {0x11, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11}},
    {'I', {0x0E, 0x04, 0x04, 0x04, 0x04, 0x04, 0x0E}},
    {'J', {0x07, 0x02, 0x02, 0x02, 0x02, 0x12, 0x0C}},
    {'K', {0x11, 0x12, 0x14, 0x18, 0x14, 0x12, 0x11}},
    {'L', {0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x1F}},
    {'M', {0x11, 0x1B, 0x15, 0x15, 0x11, 0x11, 0x11}},
    {'N', {0x11, 0x19, 0x15, 0x13, 0x11, 0x11, 0x11}},
    {'O', {0x0E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E}},
    {'P', {0x1E, 0x11, 0x11, 0x1E, 0x10, 0x10, 0x10}},
    {'Q', {0x0E, 0x11, 0x11, 0x11, 0x15, 0x12, 0x0D}},
    {'R', {0x1E, 0x11, 0x11, 0x1E, 0x14, 0x12, 0x11}},
    {'S', {0x0F, 0x10, 0x10, 0x0E, 0x01, 0x01, 0x1E}},
    {'T', {0x1F, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04}},
    {'U', {0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E}},
    {'V', {0x11, 0x11, 0x11, 0x11, 0x11, 0x0A, 0x04}},
    {'W', {0x11, 0x11, 0x11, 0x15, 0x15, 0x1B, 0x11}},
    {'X', {0x11, 0x11, 0x0A, 0x04, 0x0A, 0x11, 0x11}},
    {'Y', {0x11, 0x11, 0x0A, 0x04, 0x04, 0x04, 0x04}},
    {'Z', {0x1F, 0x01, 0x02, 0x04, 0x08, 0x10, 0x1F}},
};

const Glyph5x7* find_glyph(char c) {
    char up = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    for (const auto& g : kFont5x7) {
        if (g.ch == up) return &g;
    }
    return &kFont5x7[0];
}

void push_be32(std::vector<uint8_t>& out, uint32_t v) {
    out.push_back(static_cast<uint8_t>((v >> 24) & 0xFF));
    out.push_back(static_cast<uint8_t>((v >> 16) & 0xFF));
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
    out.push_back(static_cast<uint8_t>(v & 0xFF));
}

uint32_t crc32_ieee(const uint8_t* data, size_t len) {
    static const std::array<uint32_t, 256> table = []() {
        std::array<uint32_t, 256> t{};
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k) {
                c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            }
            t[i] = c;
        }
        return t;
    }();
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; ++i) {
        c = table[(c ^ data[i]) & 0xFFu] ^ (c >> 8);
    }
    return c ^ 0xFFFFFFFFu;
}

void write_png_chunk(std::vector<uint8_t>& out, const char type[4], const uint8_t* data, size_t len) {
    push_be32(out, static_cast<uint32_t>(len));
    size_t type_offset = out.size();
    out.insert(out.end(), type, type + 4);
    if (len > 0) {
        out.insert(out.end(), data, data + len);
    }
    uint32_t crc = crc32_ieee(out.data() + type_offset, 4 + len);
    push_be32(out, crc);
}

}  // namespace

bool FrameBuffer::allocate(uint32_t width, uint32_t height, std::string* error) {
    if (width == 0 || height == 0) {
        if (error) *error = "invalid framebuffer dimensions";
        return false;
    }
    const uint32_t stride = width * 4u;
    const size_t total = static_cast<size_t>(stride) * static_cast<size_t>(height);
    auto shm = pal::SharedMemory::create("artlet-fb", total, error);
    if (!shm.valid()) {
        return false;
    }
    desc_.width = width;
    desc_.height = height;
    desc_.stride = stride;
    desc_.format = ARTLET_PIXEL_FORMAT_RGBA8888;
    desc_.usage = 0;
    shm_ = std::move(shm);
    return true;
}

void FrameBuffer::clear(RgbaColor color) {
    if (!valid()) return;
    fill_rect(0, 0, static_cast<int32_t>(desc_.width), static_cast<int32_t>(desc_.height), color);
}

void FrameBuffer::fill_rect(int32_t x, int32_t y, int32_t w, int32_t h, RgbaColor color) {
    if (!valid() || w <= 0 || h <= 0) return;
    int32_t x0 = std::max<int32_t>(0, x);
    int32_t y0 = std::max<int32_t>(0, y);
    int32_t x1 = std::min<int32_t>(static_cast<int32_t>(desc_.width), x + w);
    int32_t y1 = std::min<int32_t>(static_cast<int32_t>(desc_.height), y + h);
    if (x0 >= x1 || y0 >= y1) return;

    uint8_t* base = shm_.data();
    for (int32_t py = y0; py < y1; ++py) {
        uint8_t* row = base + static_cast<size_t>(py) * desc_.stride + static_cast<size_t>(x0) * 4u;
        for (int32_t px = x0; px < x1; ++px) {
            row[0] = color.r;
            row[1] = color.g;
            row[2] = color.b;
            row[3] = color.a;
            row += 4;
        }
    }
}

void FrameBuffer::draw_rect_border(int32_t x, int32_t y, int32_t w, int32_t h, int32_t thickness, RgbaColor color) {
    fill_rect(x, y, w, thickness, color);
    fill_rect(x, y + h - thickness, w, thickness, color);
    fill_rect(x, y, thickness, h, color);
    fill_rect(x + w - thickness, y, thickness, h, color);
}

void FrameBuffer::draw_text(int32_t x, int32_t y, int32_t scale, const std::string& text, RgbaColor color) {
    if (!valid() || scale <= 0) return;
    int32_t cursor_x = x;
    for (char c : text) {
        const Glyph5x7* g = find_glyph(c);
        for (int row = 0; row < 7; ++row) {
            for (int col = 0; col < 5; ++col) {
                if ((g->rows[row] & (1u << (4 - col))) != 0) {
                    fill_rect(cursor_x + col * scale, y + row * scale, scale, scale, color);
                }
            }
        }
        cursor_x += 6 * scale;
    }
}

bool encode_png_rgba(uint32_t width,
                     uint32_t height,
                     uint32_t stride_bytes,
                     const uint8_t* rgba_pixels,
                     std::vector<uint8_t>* out_png,
                     std::string* error) {
    if (!out_png || !rgba_pixels || width == 0 || height == 0 || stride_bytes < width * 4u) {
        if (error) *error = "invalid image parameters for PNG encode";
        return false;
    }

    const size_t row_bytes = static_cast<size_t>(width) * 4u;
    const size_t raw_size = static_cast<size_t>(height) * (1u + row_bytes);

    std::vector<uint8_t> raw;
    raw.reserve(raw_size);
    for (uint32_t y = 0; y < height; ++y) {
        raw.push_back(0u);  // Filter type 0 (None)
        const uint8_t* row = rgba_pixels + static_cast<size_t>(y) * stride_bytes;
        raw.insert(raw.end(), row, row + row_bytes);
    }

    // Wrap raw scanlines in a valid zlib stream using stored (uncompressed) DEFLATE blocks.
    std::vector<uint8_t> zlib_data;
    zlib_data.reserve(raw.size() + (raw.size() / 65535u + 1u) * 5u + 6u);
    zlib_data.push_back(0x78u);  // CMF: DEFLATE, 32K window
    zlib_data.push_back(0x01u);  // FLG: no preset dict, FCHECK valid (0x7801 % 31 == 0)

    size_t offset = 0;
    while (offset < raw.size()) {
        const size_t block_len = std::min<size_t>(65535u, raw.size() - offset);
        const bool is_final = (offset + block_len) >= raw.size();
        zlib_data.push_back(is_final ? 0x01u : 0x00u);
        uint16_t len16 = static_cast<uint16_t>(block_len);
        uint16_t nlen16 = static_cast<uint16_t>(~len16);
        zlib_data.push_back(static_cast<uint8_t>(len16 & 0xFFu));
        zlib_data.push_back(static_cast<uint8_t>((len16 >> 8) & 0xFFu));
        zlib_data.push_back(static_cast<uint8_t>(nlen16 & 0xFFu));
        zlib_data.push_back(static_cast<uint8_t>((nlen16 >> 8) & 0xFFu));
        zlib_data.insert(zlib_data.end(), raw.begin() + static_cast<std::ptrdiff_t>(offset),
                         raw.begin() + static_cast<std::ptrdiff_t>(offset + block_len));
        offset += block_len;
    }

    // Adler-32 checksum over uncompressed bytes.
    uint32_t s1 = 1u;
    uint32_t s2 = 0u;
    constexpr uint32_t kModAdler = 65521u;
    for (uint8_t b : raw) {
        s1 = (s1 + b) % kModAdler;
        s2 = (s2 + s1) % kModAdler;
    }
    push_be32(zlib_data, (s2 << 16) | s1);

    out_png->clear();
    out_png->reserve(zlib_data.size() + 64u);
    static constexpr uint8_t kPngSig[8] = {137, 80, 78, 71, 13, 10, 26, 10};
    out_png->insert(out_png->end(), kPngSig, kPngSig + 8);

    std::vector<uint8_t> ihdr;
    ihdr.reserve(13);
    push_be32(ihdr, width);
    push_be32(ihdr, height);
    ihdr.push_back(8u);  // Bit depth
    ihdr.push_back(6u);  // Color type: RGBA
    ihdr.push_back(0u);  // Compression
    ihdr.push_back(0u);  // Filter
    ihdr.push_back(0u);  // Interlace
    write_png_chunk(*out_png, "IHDR", ihdr.data(), ihdr.size());
    write_png_chunk(*out_png, "IDAT", zlib_data.data(), zlib_data.size());
    write_png_chunk(*out_png, "IEND", nullptr, 0);
    return true;
}

bool write_png_rgba(const std::filesystem::path& path,
                    uint32_t width,
                    uint32_t height,
                    uint32_t stride_bytes,
                    const uint8_t* rgba_pixels,
                    std::string* error) {
    std::vector<uint8_t> png;
    if (!encode_png_rgba(width, height, stride_bytes, rgba_pixels, &png, error)) {
        return false;
    }

    std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
    if (!ofs) {
        if (error) *error = "failed to open PNG output file: " + path.string();
        return false;
    }
    ofs.write(reinterpret_cast<const char*>(png.data()), static_cast<std::streamsize>(png.size()));
    if (!ofs.good()) {
        if (error) *error = "failed while writing PNG output file: " + path.string();
        return false;
    }
    return true;
}

}  // namespace artlet::gfx
