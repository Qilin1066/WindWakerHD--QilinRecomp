#include "texture.hpp"

#include <algorithm>
#include <bit>
#include <cstring>

namespace windwaker::texture {

namespace {

constexpr uint32_t kPipes = 2, kBanks = 4, kGroupBytes = 256;

uint32_t align_up(uint32_t v, uint32_t a) { return (v + a - 1) / a * a; }

// An element's index within its 8x8 micro tile (thin, not depth): the bits
// of x and y interleaved as the element size has them.
uint32_t pixel_index(uint32_t x, uint32_t y, uint32_t bits) {
    const uint32_t x0 = x & 1, x1 = (x >> 1) & 1, x2 = (x >> 2) & 1, y0 = y & 1, y1 = (y >> 1) & 1, y2 = (y >> 2) & 1;
    switch (bits) {
    case 8: return x0 | x1 << 1 | x2 << 2 | y1 << 3 | y0 << 4 | y2 << 5;
    case 16: return x0 | x1 << 1 | x2 << 2 | y0 << 3 | y1 << 4 | y2 << 5;
    case 64: return x0 | y0 << 1 | x1 << 2 | x2 << 3 | y1 << 4 | y2 << 5;
    case 128: return y0 | x0 << 1 | x1 << 2 | x2 << 3 | y1 << 4 | y2 << 5;
    default: return x0 | x1 << 1 | y0 << 2 | x2 << 3 | y1 << 4 | y2 << 5;  // 32
    }
}

// 1D tiling: micro tiles in rows of the pitch, slice after slice.
uint32_t address_1d(uint32_t x, uint32_t y, uint32_t slice, uint32_t bytes, uint32_t pitch, uint32_t height) {
    const uint32_t tile_bytes = 64 * bytes;
    const uint32_t slice_bytes = pitch * height * bytes;
    const uint32_t tile = (y / 8) * (pitch / 8) + x / 8;
    return slice * slice_bytes + tile * tile_bytes + pixel_index(x, y, bytes * 8) * bytes;
}

// 2D tiling (thin, one sample): the micro tile's bank and pipe from its
// coordinates, rotated by slice and swizzled, then the address split
// around the 256-byte group: [high offset][bank][pipe][low 8 bits].
uint32_t address_2d(uint32_t x, uint32_t y, uint32_t slice, uint32_t bytes, uint32_t pitch, uint32_t height, uint32_t pipe_swizzle,
                    uint32_t bank_swizzle) {
    const uint32_t element = pixel_index(x, y, bytes * 8) * bytes;
    uint32_t pipe = ((y >> 3) ^ (x >> 3)) & 1;
    const uint32_t bank0 = ((y / (16 * kPipes)) ^ (x >> 3)) & 1, bank1 = ((y / (8 * kPipes)) ^ (x >> 4)) & 1;
    uint32_t bank = bank0 | bank1 << 1;
    const uint32_t rotation = kPipes * ((kBanks >> 1) - 1);
    const uint32_t swizzle = pipe_swizzle + kPipes * bank_swizzle;
    uint32_t bank_pipe = (pipe + kPipes * bank) ^ (swizzle + slice * rotation);
    bank_pipe %= kPipes * kBanks;
    pipe = bank_pipe % kPipes;
    bank = bank_pipe / kPipes;
    const uint32_t slice_bytes = pitch * height * bytes;
    const uint32_t macro_pitch = 8 * kBanks, macro_height = 8 * kPipes;
    const uint32_t macro_bytes = macro_pitch * macro_height * bytes;
    const uint32_t macro = (y / macro_height) * (pitch / macro_pitch) + x / macro_pitch;
    const uint32_t total = element + ((macro * macro_bytes + slice * slice_bytes) >> 3);  // over banks x pipes
    const uint32_t high = (total & ~(kGroupBytes - 1)) << 3, low = total & (kGroupBytes - 1);
    return high | bank << 9 | pipe << 8 | low;
}

void expand(uint32_t v, uint32_t bits, uint8_t& out) {
    const uint32_t max = (1u << bits) - 1;
    out = static_cast<uint8_t>((v & max) * 255 / max);
}

}  // namespace

std::optional<Format> native_format(uint32_t f);

void decode_bc1(const uint8_t* b, uint8_t out[16][4], bool four_colour) {
    const uint32_t c0 = uint32_t(b[0]) | uint32_t(b[1]) << 8, c1 = uint32_t(b[2]) | uint32_t(b[3]) << 8;
    uint8_t pal[4][4];
    auto rgb = [](uint32_t c, uint8_t* o) {  // 5:6:5, red in the high bits
        o[0] = static_cast<uint8_t>(((c >> 11) & 31) * 255 / 31);
        o[1] = static_cast<uint8_t>(((c >> 5) & 63) * 255 / 63);
        o[2] = static_cast<uint8_t>((c & 31) * 255 / 31);
        o[3] = 255;
    };
    rgb(c0, pal[0]), rgb(c1, pal[1]);
    for (int i = 0; i < 3; ++i) {
        if (c0 > c1 || four_colour) {
            pal[2][i] = static_cast<uint8_t>((2 * pal[0][i] + pal[1][i]) / 3);
            pal[3][i] = static_cast<uint8_t>((pal[0][i] + 2 * pal[1][i]) / 3);
        } else {
            pal[2][i] = static_cast<uint8_t>((pal[0][i] + pal[1][i]) / 2);
            pal[3][i] = 0;
        }
    }
    pal[2][3] = 255;
    pal[3][3] = (c0 > c1 || four_colour) ? 255 : 0;
    const uint32_t bits = uint32_t(b[4]) | uint32_t(b[5]) << 8 | uint32_t(b[6]) << 16 | uint32_t(b[7]) << 24;
    for (int i = 0; i < 16; ++i) std::memcpy(out[i], pal[(bits >> (2 * i)) & 3], 4);
}

void decode_bc4(const uint8_t* b, uint8_t out[16], bool is_signed) {
    int a0 = b[0], a1 = b[1];
    if (is_signed) a0 = int8_t(b[0]), a1 = int8_t(b[1]);
    int pal[8] = {a0, a1};
    if (a0 > a1) {
        for (int i = 1; i < 7; ++i) pal[i + 1] = ((7 - i) * a0 + i * a1) / 7;
    } else {
        for (int i = 1; i < 5; ++i) pal[i + 1] = ((5 - i) * a0 + i * a1) / 5;
        pal[6] = is_signed ? -127 : 0, pal[7] = is_signed ? 127 : 255;
    }
    uint64_t bits = 0;
    for (int i = 0; i < 6; ++i) bits |= uint64_t(b[2 + i]) << (8 * i);
    for (int i = 0; i < 16; ++i) out[i] = static_cast<uint8_t>(pal[(bits >> (3 * i)) & 7]);
}

std::optional<Format> format_of(uint32_t f, bool bc) {
    if (!bc && (f & 0x3F) >= 0x31 && (f & 0x3F) <= 0x35) {
        const bool srgb = (f & 0xF00) == 0x400, snorm = (f & 0xF00) == 0x200;
        switch (f & 0x3F) {
        case 0x31: return Format{srgb ? VK_FORMAT_R8G8B8A8_SRGB : VK_FORMAT_R8G8B8A8_UNORM, 8, 4, false, true, true};
        case 0x32: case 0x33: return Format{srgb ? VK_FORMAT_R8G8B8A8_SRGB : VK_FORMAT_R8G8B8A8_UNORM, 16, 4, false, true, true};
        case 0x34: return Format{snorm ? VK_FORMAT_R8_SNORM : VK_FORMAT_R8_UNORM, 8, 4, false, true, true};
        default: return Format{snorm ? VK_FORMAT_R8G8_SNORM : VK_FORMAT_R8G8_UNORM, 16, 4, false, true, true};
        }
    }
    return native_format(f);
}

std::optional<Format> native_format(uint32_t f) {
    const uint32_t kind = f & 0xF00, fmt = f & 0x3F;
    const bool srgb = kind == 0x400, snorm = kind == 0x200, uint_ = kind == 0x100, sint = kind == 0x300, flt = kind == 0x800;
    auto pick = [&](VkFormat unorm, VkFormat s, VkFormat u, VkFormat i, VkFormat fl, VkFormat sr) {
        return srgb ? sr : snorm ? s : uint_ ? u : sint ? i : flt ? fl : unorm;
    };
    Format r;
    switch (fmt) {
    case 0x01: r = {pick(VK_FORMAT_R8_UNORM, VK_FORMAT_R8_SNORM, VK_FORMAT_R8_UINT, VK_FORMAT_R8_SINT, VK_FORMAT_UNDEFINED, VK_FORMAT_R8_SRGB), 1}; break;
    case 0x02: r = {VK_FORMAT_R8G8B8A8_UNORM, 1, 1, true}; break;  // R4G4
    case 0x05: r = {pick(VK_FORMAT_R16_UNORM, VK_FORMAT_R16_SNORM, VK_FORMAT_R16_UINT, VK_FORMAT_R16_SINT, VK_FORMAT_R16_SFLOAT, VK_FORMAT_UNDEFINED), 2}; break;
    case 0x06: r = {VK_FORMAT_R16_SFLOAT, 2}; break;
    case 0x07: r = {pick(VK_FORMAT_R8G8_UNORM, VK_FORMAT_R8G8_SNORM, VK_FORMAT_R8G8_UINT, VK_FORMAT_R8G8_SINT, VK_FORMAT_UNDEFINED, VK_FORMAT_R8G8_SRGB), 2}; break;
    case 0x08: case 0x0A: case 0x0B: case 0x0C: r = {VK_FORMAT_R8G8B8A8_UNORM, 2, 1, true}; break;  // 16-bit packed colour
    case 0x0D: r = {pick(VK_FORMAT_R32_UINT, VK_FORMAT_UNDEFINED, VK_FORMAT_R32_UINT, VK_FORMAT_R32_SINT, VK_FORMAT_R32_SFLOAT, VK_FORMAT_UNDEFINED), 4}; break;
    case 0x0E: r = {VK_FORMAT_R32_SFLOAT, 4}; break;
    case 0x0F: r = {pick(VK_FORMAT_R16G16_UNORM, VK_FORMAT_R16G16_SNORM, VK_FORMAT_R16G16_UINT, VK_FORMAT_R16G16_SINT, VK_FORMAT_R16G16_SFLOAT, VK_FORMAT_UNDEFINED), 4}; break;
    case 0x10: r = {VK_FORMAT_R16G16_SFLOAT, 4}; break;
    case 0x16: r = {VK_FORMAT_B10G11R11_UFLOAT_PACK32, 4}; break;
    case 0x19: r = {pick(VK_FORMAT_A2B10G10R10_UNORM_PACK32, VK_FORMAT_A2B10G10R10_SNORM_PACK32, VK_FORMAT_A2B10G10R10_UINT_PACK32,
                         VK_FORMAT_A2B10G10R10_SINT_PACK32, VK_FORMAT_UNDEFINED, VK_FORMAT_UNDEFINED), 4}; break;
    case 0x1A: r = {pick(VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_SNORM, VK_FORMAT_R8G8B8A8_UINT, VK_FORMAT_R8G8B8A8_SINT, VK_FORMAT_UNDEFINED, VK_FORMAT_R8G8B8A8_SRGB), 4}; break;
    case 0x1D: r = {pick(VK_FORMAT_R32G32_UINT, VK_FORMAT_UNDEFINED, VK_FORMAT_R32G32_UINT, VK_FORMAT_R32G32_SINT, VK_FORMAT_R32G32_SFLOAT, VK_FORMAT_UNDEFINED), 8}; break;
    case 0x1E: r = {VK_FORMAT_R32G32_SFLOAT, 8}; break;
    case 0x1F: r = {pick(VK_FORMAT_R16G16B16A16_UNORM, VK_FORMAT_R16G16B16A16_SNORM, VK_FORMAT_R16G16B16A16_UINT, VK_FORMAT_R16G16B16A16_SINT, VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_UNDEFINED), 8}; break;
    case 0x20: r = {VK_FORMAT_R16G16B16A16_SFLOAT, 8}; break;
    case 0x22: r = {pick(VK_FORMAT_R32G32B32A32_UINT, VK_FORMAT_UNDEFINED, VK_FORMAT_R32G32B32A32_UINT, VK_FORMAT_R32G32B32A32_SINT, VK_FORMAT_R32G32B32A32_SFLOAT, VK_FORMAT_UNDEFINED), 16}; break;
    case 0x23: r = {VK_FORMAT_R32G32B32A32_SFLOAT, 16}; break;
    case 0x31: r = {srgb ? VK_FORMAT_BC1_RGBA_SRGB_BLOCK : VK_FORMAT_BC1_RGBA_UNORM_BLOCK, 8, 4, false, true}; break;
    case 0x32: r = {srgb ? VK_FORMAT_BC2_SRGB_BLOCK : VK_FORMAT_BC2_UNORM_BLOCK, 16, 4, false, true}; break;
    case 0x33: r = {srgb ? VK_FORMAT_BC3_SRGB_BLOCK : VK_FORMAT_BC3_UNORM_BLOCK, 16, 4, false, true}; break;
    case 0x34: r = {snorm ? VK_FORMAT_BC4_SNORM_BLOCK : VK_FORMAT_BC4_UNORM_BLOCK, 8, 4, false, true}; break;
    case 0x35: r = {snorm ? VK_FORMAT_BC5_SNORM_BLOCK : VK_FORMAT_BC5_UNORM_BLOCK, 16, 4, false, true}; break;
    default: return std::nullopt;
    }
    if (r.vk == VK_FORMAT_UNDEFINED) return std::nullopt;
    return r;
}

namespace {

// Where a level's elements are: its size and tiling, as
// GX2CalcSurfaceSizeAndAlignment lays it out (levels after the first padded
// to powers of two, and 1D-tiled when smaller than a macro tile; the first
// level keeps its 2D tiling however small, padded to a macro tile, as all
// 435 2D-tiled textures in the game's layout files are).
struct Layout {
    uint32_t tw, th, ts;      // the level's texels
    uint32_t tew, teh;        // its elements
    uint32_t pitch, rows, slices;
    uint32_t base, bytes;
    uint64_t span;
    bool linear, two_d;
    uint32_t pipe_swizzle, bank_swizzle;
    uint32_t at(uint32_t x, uint32_t y, uint32_t z) const {
        return linear  ? (z * rows + y) * pitch * bytes + x * bytes
               : two_d ? address_2d(x, y, z, bytes, pitch, rows, pipe_swizzle, bank_swizzle)
                       : address_1d(x, y, z, bytes, pitch, rows);
    }
};
std::optional<Layout> layout_of(const Surface& s, uint32_t level, const Format& f, std::string& error) {
    Layout l{};
    uint32_t w = std::max<uint32_t>(s.width >> level, 1), h = std::max<uint32_t>(s.height >> level, 1);
    uint32_t slices = s.dim == 2 ? std::max<uint32_t>(s.depth >> level, 1) : (s.dim == 1 ? 1 : std::max<uint32_t>(s.depth, 1));
    l.tw = w, l.th = h, l.ts = slices;
    if (level > 0) w = std::bit_ceil(w), h = std::bit_ceil(h), slices = s.dim == 2 ? std::bit_ceil(slices) : slices;
    const uint32_t ew = (w + f.block - 1) / f.block, eh = (h + f.block - 1) / f.block;
    l.linear = s.tile == 1 || s.tile == 16;
    if (!l.linear && s.tile != 2 && s.tile != 4) {
        error = "tile mode " + std::to_string(s.tile);
        return std::nullopt;
    }
    // A macro tile's width: 32 elements, more for elements under 4 bytes
    // (a micro tile's row of a 256-byte group).
    const uint32_t macro_w = 32 * std::max<uint32_t>(1, 4 / f.bytes);
    l.two_d = s.tile == 4 && (level == 0 || (ew >= macro_w && eh >= 16));
    if (l.linear) {
        l.pitch = align_up(ew, std::max<uint32_t>(64, 256 / f.bytes)), l.rows = eh;
    } else if (l.two_d) {
        l.pitch = align_up(ew, macro_w), l.rows = align_up(eh, 16);
    } else {
        l.pitch = align_up(ew, std::max<uint32_t>(8, 256 / (8 * f.bytes))), l.rows = align_up(eh, 8);
    }
    // The surface's own pitch (the game's, from GX2CalcSurfaceSizeAndAlignment),
    // but never less than a macro tile's for a 2D-tiled first level: a small
    // texture from the game's files is 2D-tiled with tile mode 4, where
    // GX2CalcSurfaceSizeAndAlignment (which the game calls before putting
    // the file's tile mode back) gave a 1D pitch.
    if (level == 0 && s.pitch) l.pitch = l.two_d ? std::max(s.pitch, l.pitch) : s.pitch;
    l.slices = slices, l.bytes = f.bytes;
    l.base = level == 0 ? s.image : level == 1 ? s.mipmaps : s.mipmaps + (level - 1 < 13 ? s.mip_offsets[level - 1] : 0);
    l.span = uint64_t(l.pitch) * l.rows * f.bytes * slices;
    if (l.span > 0x10000000u) {
        error = "a level of over 256 MB";
        return std::nullopt;
    }
    l.tew = (l.tw + f.block - 1) / f.block, l.teh = (l.th + f.block - 1) / f.block;
    l.pipe_swizzle = (s.swizzle >> 8) & 1, l.bank_swizzle = (s.swizzle >> 9) & 3;
    return l;
}

}  // namespace

std::optional<Level> read_level(const Surface& s, uint32_t level, const Format& f,
                                const uint8_t* (*memory)(uint32_t address, uint32_t size), std::string& error) {
    const auto lay = layout_of(s, level, f, error);
    if (!lay) return std::nullopt;
    const Layout& l = *lay;
    const uint32_t tw = l.tw, th = l.th, ts = l.ts, tew = l.tew, teh = l.teh;
    const uint64_t span = l.span;
    const uint8_t* src = memory(l.base, static_cast<uint32_t>(span));
    if (!src) {
        error = "a level outside memory (" + std::to_string(span) + " bytes)";
        return std::nullopt;
    }
    // The elements, linear, then converted if the format needs it.
    std::vector<uint8_t> out(size_t(tew) * teh * ts * f.bytes);
    for (uint32_t z = 0; z < ts; ++z)
        for (uint32_t y = 0; y < teh; ++y)
            for (uint32_t x = 0; x < tew; ++x) {
                const uint32_t at = l.at(x, y, z);
                if (at + f.bytes > span) {
                    error = "an element outside its level";
                    return std::nullopt;
                }
                std::memcpy(&out[((size_t(z) * teh + y) * tew + x) * f.bytes], src + at, f.bytes);
            }
    if (f.decode) {
        // BC blocks to texels: RGBA8 (BC1-3), R8 (BC4), RG8 (BC5).
        const uint32_t fmt = s.format & 0x3F, channels = fmt <= 0x33 ? 4 : fmt == 0x34 ? 1 : 2;
        const bool is_signed = (s.format & 0xF00) == 0x200;
        std::vector<uint8_t> texels(size_t(tw) * th * ts * channels);
        for (uint32_t z = 0; z < ts; ++z)
            for (uint32_t by = 0; by < teh; ++by)
                for (uint32_t bx = 0; bx < tew; ++bx) {
                    const uint8_t* b = &out[((size_t(z) * teh + by) * tew + bx) * f.bytes];
                    uint8_t rgba[16][4], r[16], g[16];
                    if (fmt == 0x31) {
                        decode_bc1(b, rgba);
                    } else if (fmt == 0x32) {
                        decode_bc1(b + 8, rgba, true);
                        for (int i = 0; i < 16; ++i) rgba[i][3] = static_cast<uint8_t>(((b[i / 2] >> (4 * (i & 1))) & 15) * 17);
                    } else if (fmt == 0x33) {
                        decode_bc1(b + 8, rgba, true);
                        decode_bc4(b, r, false);
                        for (int i = 0; i < 16; ++i) rgba[i][3] = r[i];
                    } else {
                        decode_bc4(b, r, is_signed);
                        if (fmt == 0x35) decode_bc4(b + 8, g, is_signed);
                    }
                    for (uint32_t i = 0; i < 16; ++i) {
                        const uint32_t x = bx * 4 + (i & 3), y = by * 4 + (i >> 2);
                        if (x >= tw || y >= th) continue;
                        uint8_t* o = &texels[((size_t(z) * th + y) * tw + x) * channels];
                        if (channels == 4) std::memcpy(o, rgba[i], 4);
                        else if (channels == 1) o[0] = r[i];
                        else o[0] = r[i], o[1] = g[i];
                    }
                }
        return Level{tw, th, ts, std::move(texels), static_cast<uint32_t>(span)};
    }
    if (f.convert) {
        const uint32_t fmt = s.format & 0x3F;
        std::vector<uint8_t> rgba(size_t(tw) * th * ts * 4);
        for (size_t i = 0; i < size_t(tw) * th * ts; ++i) {
            uint8_t* o = &rgba[i * 4];
            if (fmt == 0x02) {  // R4G4: R in the low bits
                const uint32_t v = out[i];
                expand(v, 4, o[0]), expand(v >> 4, 4, o[1]), o[2] = 0, o[3] = 255;
                continue;
            }
            const uint32_t v = uint32_t(out[i * 2]) | uint32_t(out[i * 2 + 1]) << 8;  // little-endian, as the GPU reads it
            switch (fmt) {
            case 0x08: expand(v, 5, o[0]), expand(v >> 5, 6, o[1]), expand(v >> 11, 5, o[2]), o[3] = 255; break;      // R5G6B5
            case 0x0A: expand(v, 5, o[0]), expand(v >> 5, 5, o[1]), expand(v >> 10, 5, o[2]), expand(v >> 15, 1, o[3]); break;  // R5G5B5A1
            case 0x0B: expand(v, 4, o[0]), expand(v >> 4, 4, o[1]), expand(v >> 8, 4, o[2]), expand(v >> 12, 4, o[3]); break;  // R4G4B4A4
            default: expand(v >> 11, 5, o[0]), expand(v >> 6, 5, o[1]), expand(v >> 1, 5, o[2]), expand(v, 1, o[3]); break;   // A1B5G5R5
            }
        }
        out = std::move(rgba);
    }
    return Level{tw, th, ts, std::move(out), static_cast<uint32_t>(span)};
}

bool copy_level(const Surface& src, uint32_t src_level, uint32_t src_slice, const Surface& dst, uint32_t dst_level,
                uint32_t dst_slice, const Format& f, uint8_t* (*memory)(uint32_t address, uint32_t size), std::string& error) {
    const auto a = layout_of(src, src_level, f, error);
    if (!a) return false;
    const auto b = layout_of(dst, dst_level, f, error);
    if (!b) return false;
    if (src_slice >= a->slices || dst_slice >= b->slices) {
        error = "a slice outside its surface";
        return false;
    }
    const uint8_t* from = memory(a->base, static_cast<uint32_t>(a->span));
    uint8_t* to = memory(b->base, static_cast<uint32_t>(b->span));
    if (!from || !to) {
        error = "a level outside memory";
        return false;
    }
    // Copied by way of a buffer: the two may overlap.
    const auto inside = [&](const Layout& l, uint32_t x, uint32_t y, uint32_t z) { return l.at(x, y, z) + uint64_t(f.bytes) <= l.span; };
    const uint32_t w = std::min(a->tew, b->tew), h = std::min(a->teh, b->teh);
    std::vector<uint8_t> elements(size_t(w) * h * f.bytes);
    for (uint32_t y = 0; y < h; ++y)
        for (uint32_t x = 0; x < w; ++x) {
            if (!inside(*a, x, y, src_slice) || !inside(*b, x, y, dst_slice)) {
                error = "an element outside its level";
                return false;
            }
            std::memcpy(&elements[(size_t(y) * w + x) * f.bytes], from + a->at(x, y, src_slice), f.bytes);
        }
    for (uint32_t y = 0; y < h; ++y)
        for (uint32_t x = 0; x < w; ++x) std::memcpy(to + b->at(x, y, dst_slice), &elements[(size_t(y) * w + x) * f.bytes], f.bytes);
    return true;
}

}  // namespace windwaker::texture
