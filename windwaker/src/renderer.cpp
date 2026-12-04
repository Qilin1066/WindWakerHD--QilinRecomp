#include "renderer.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <cstring>
#include <deque>
#include <fstream>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include "interpolate.hpp"
#include "pipelines.hpp"
#include "qilin/path.hpp"
#include "qilin/rt/system.hpp"
#include "shader_abi.hpp"
#include "shader_blob.hpp"
#include "texture.hpp"

namespace windwaker {

using namespace qilin;
using host::check;
using host::die;
namespace abi = shader_abi;

namespace {

// ---------------------------------------------------------------- GX2's structures (wut's layouts)

// GX2Surface (0x74 bytes); GX2ColorBuffer and GX2DepthBuffer start with one,
// then the view: its mip level (0x74), first slice (0x78), slices (0x7C);
// GX2Texture: first mip (0x74), mips (0x78), first slice (0x7C), slices (0x80).
// Read from a command's copy of the structure (gx2.hpp).
struct Surface {
    uint32_t dim, width, height, depth, levels, format, aa, use, image, tile, pitch;
    uint32_t view_mip = 0, view_slice = 0, view_slices = 1;
};
using Words = std::vector<uint32_t>;
Surface surface_of(const uint32_t* w) {
    Surface s{};
    s.dim = w[0x00 / 4], s.width = w[0x04 / 4], s.height = w[0x08 / 4];
    s.depth = std::max<uint32_t>(w[0x0C / 4], 1), s.levels = std::max<uint32_t>(w[0x10 / 4], 1);
    s.format = w[0x14 / 4], s.aa = w[0x18 / 4], s.use = w[0x1C / 4];
    s.image = w[0x24 / 4], s.tile = w[0x30 / 4], s.pitch = w[0x3C / 4];
    return s;
}
Surface buffer_of(const uint32_t* w) {  // a colour or depth buffer: the surface and its view
    Surface s = surface_of(w);
    s.view_mip = w[0x74 / 4], s.view_slice = w[0x78 / 4], s.view_slices = std::max<uint32_t>(w[0x7C / 4], 1);
    return s;
}
Words copy_of(const gx2::Command& k, int which, uint32_t bytes) {
    if (!k.has(which)) return {};
    const uint32_t* from = k.data + k.structs[which];
    return Words(from, from + bytes / 4);
}
// The same into words kept from before (their memory reused: no allocation
// a command once the state has had one of each).
void copy_into(Words& to, const gx2::Command& k, int which, uint32_t bytes) {
    if (!k.has(which)) {
        to.clear();
        return;
    }
    const uint32_t* from = k.data + k.structs[which];
    to.assign(from, from + bytes / 4);
}

enum class Kind : uint8_t { Float, Uint, Sint, Depth, DepthStencil };
struct Format {
    VkFormat vk;
    Kind kind;
};

uint32_t f2u(double v) { return std::bit_cast<uint32_t>(static_cast<float>(v)); }
float u2f(uint32_t v) { return std::bit_cast<float>(v); }

// ---------------------------------------------------------------- Latte's registers (AMD's R6xx register reference)

// The fixed-function state, held as the registers GX2 writes: the
// GX2Set*Reg calls give them raw, the others are encoded here the same way.
struct Registers {
    uint32_t db_depth_control = 0x36;  // depth test and write, LEQUAL (open: GX2's own defaults)
    uint32_t db_stencilrefmask = 0x00FFFF00, db_stencilrefmask_bf = 0x00FFFF00;  // ref 0, masks 0xFF
    uint32_t cb_color_control = 0x00CC0000;   // copy, no blending
    std::array<uint32_t, 8> cb_blend_control{};
    uint32_t cb_target_mask = 0xFFFFFFFF;     // 4 bits a target, RGBA
    std::array<uint32_t, 4> blend_constant{};  // floats' bits
    uint32_t sx_alpha_test_control = 0, sx_alpha_ref = 0;
    uint32_t pa_su_sc_mode_cntl = 0;          // no culling, CCW front
    std::array<uint32_t, 5> poly_offset{};    // front scale, offset, back scale, offset, clamp (floats' bits)
    std::array<float, 6> viewport{0, 0, 1, 1, 0, 1};
    std::array<uint32_t, 4> scissor{0, 0, 8192, 8192};
    bool rasteriser = true;
    bool z_clip = true;  // off: depth clamped instead of clipped (GX2SetRasterizerClipControl)
    float point_size = 1.0f, line_width = 1.0f;  // pixels (GX2SetPointSize, GX2SetLineWidth)
    bool alpha_to_mask = false;  // alpha to coverage (GX2SetAlphaToMask): one sample, so a threshold at half
};

// Primitive modes drawn through an index list (draw()).
enum class Remap : uint8_t { none, quads, line_loop, lines_adjacency, line_strip_adjacency, triangles_adjacency, triangle_strip_adjacency };
uint32_t remapped_count(Remap r, uint32_t count) {
    switch (r) {
    case Remap::none: return count;
    case Remap::quads: return count / 4 * 6;
    case Remap::line_loop: return count > 1 ? count + 1 : count;
    case Remap::lines_adjacency: return count / 4 * 2;
    case Remap::line_strip_adjacency: return count > 2 ? count - 2 : 0;
    case Remap::triangles_adjacency: return count / 6 * 3;
    case Remap::triangle_strip_adjacency: return (count + 1) / 2;
    }
    return count;
}

struct Stage {
    std::array<uint32_t, 1024> consts{};  // the constant file: 256 vec4s, values
    uint64_t consts_frame = ~0ull;        // the frame they were last uploaded in, and where
    VkDeviceAddress consts_at = 0;
    int32_t consts_region = -1;  // its upload's, with interpolation (interpolate.hpp)
    bool consts_dirty = true;
    std::array<std::pair<uint32_t, uint32_t>, 16> blocks{};  // uniform blocks: address, size
    std::array<Words, 18> textures;
    std::array<Words, 18> samplers;
    std::array<std::array<float, 4>, 18> borders{};  // each sampler's border colour (GX2Set*SamplerBorderColor), RGBA
    uint64_t units_version = 0;  // which textures, samplers and border colours these are, renderer-wide (0: none set)
    // The descriptor set the last draw made of them, while nothing it was made of has changed.
    struct {
        uint64_t version = ~0ull, frame = ~0ull, targets = 0, textures = 0;
        float scale = 0;
        VkDescriptorSet set = VK_NULL_HANDLE;
        uint32_t cubes = 0, volumes = 0, scaled = 0;
    } last_set;
    Words shader;
};

// Everything a context state saves: the registers, render targets,
// shaders, constants, textures and samplers, vertex buffers.
struct State {
    Registers reg;
    std::array<Words, 8> colour;
    Words depth;
    Words fetch;
    Words fetch_streams;  // its GX2AttribStreams as recorded with GX2SetFetchShader (eight words each), or none
    Stage vs, ps;
    struct Attrib {
        uint32_t address = 0, size = 0, stride = 0;
    };
    std::array<Attrib, 16> attribs{};
};

}  // namespace

// ---------------------------------------------------------------- the renderer's state

struct Renderer::Impl {
    host::Gpu& gpu;
    VkFormat d24s8 = VK_FORMAT_UNDEFINED;  // the GPU's best match for D24S8 and its relatives
    std::optional<shader_blob::Reader> shaders;

    // The game's colour and depth buffers as images, by the memory they
    // stand for and their shape. Kept in GENERAL layout between uses.
    // The images are the game's size times the internal scale (ew, eh);
    // width and height stay the game's, which is how they're found.
    struct Target {
        VkImage image = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        Format format{};
        uint32_t address = 0, width = 0, height = 0, levels = 1, layers = 1;
        uint32_t ew = 0, eh = 0;  // the images' extent
        float factor = 1.0f;      // ew / width: the internal scale, or the shadows' or lights' own
        VkImageAspectFlags aspect = VK_IMAGE_ASPECT_COLOR_BIT;
        std::map<std::tuple<uint32_t, uint32_t, uint32_t, uint32_t, uint32_t>, VkImageView> views;
    };
    using Key = std::tuple<uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t>;  // image, format, w, h, layers, levels
    std::map<Key, Target> targets;

    // The two pictures: three of each in turn, so the window can show one
    // while the next is made. RGBA8, UNORM or sRGB as the game's buffer is,
    // with a UNORM view for the window.
    struct Picture {
        VkImage image = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        VkImageView view = VK_NULL_HANDLE;
        VkFormat format = VK_FORMAT_UNDEFINED;
        uint32_t width = 0, height = 0;
        VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
    };
    static constexpr uint32_t kSlots = 3;
    std::array<Picture, kSlots> tv{}, drc{};

    // GPU memory the CPU writes each frame (records, constants, the game's
    // buffers), with device addresses: 32 MB blocks, reused with the slot.
    struct Block {
        VkBuffer buffer = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        uint8_t* mapped = nullptr;
        VkDeviceAddress address = 0;
        VkDeviceSize used = 0, size = 0;
    };
    static constexpr VkDeviceSize kBlockBytes = 32u << 20;
    struct Slot {
        VkCommandPool pool = VK_NULL_HANDLE;
        VkCommandBuffer cmd = VK_NULL_HANDLE;
        std::vector<VkCommandBuffer> copies;  // with interpolation: each picture's copy out of the scan buffers
        size_t copies_used = 0;
        VkFence done = VK_NULL_HANDLE;
        VkDescriptorPool descriptors = VK_NULL_HANDLE;
        std::vector<Block> blocks;
        size_t block = 0;
    };
    std::array<Slot, kSlots> slots{};
    Slot* slot = nullptr;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    uint64_t frame = 0;

    // The enhancements (Renderer::Options): the ones in use this frame, and
    // the ones the window last asked for, taken up as a frame starts.
    Renderer::Options options, wanted;
    std::mutex options_mutex;
    float scale = 1.0f;
    uint32_t scaled(uint32_t v) const { return std::max<uint32_t>(1, static_cast<uint32_t>(std::lround(double(v) * scale))); }
    float draw_scale = 1.0f;  // the scale of the targets the current draw goes to
    uint64_t draw_ps = 0;     // the current draw's pixel shader (its key)
    uint32_t scaled_floor(uint32_t v) const { return static_cast<uint32_t>(std::min(double(v) * draw_scale, 65535.0)); }  // a scissor's edges

    // Pipelines and what they're made of.
    VkDescriptorSetLayout set_layout = VK_NULL_HANDLE;
    VkPipelineLayout layout_ = VK_NULL_HANDLE;
    VkPipelineCache cache = VK_NULL_HANDLE;
    std::filesystem::path cache_file;
    // The shaders' SPIR-V by shader_abi::key, each read once from the shader
    // file: the recorded pipelines' by the pipeline store's worker, ahead
    // (pipelines.hpp), the rest by the draws that first need them.
    std::unique_ptr<ShaderStore> modules;
    std::mutex shaders_mutex;  // the shader file's reader, shared by the drawing thread and the pipeline store's worker
    struct Module {
        uint64_t key;
        const std::vector<uint32_t>* words;
        abi::Interface interface;
        uint32_t outputs;  // a pixel shader's: the colour targets it writes (bit n: location n)
    };
    // The locations of a module's Output variables.
    static uint32_t output_locations(const std::vector<uint32_t>& w) {
        std::set<uint32_t> outputs;
        for (size_t i = 5; i < w.size(); i += std::max<uint32_t>(w[i] >> 16, 1))
            if ((w[i] & 0xFFFF) == 59 && w[i + 3] == 3) outputs.insert(w[i + 2]);  // OpVariable, Output
        uint32_t mask = 0;
        for (size_t i = 5; i < w.size(); i += std::max<uint32_t>(w[i] >> 16, 1))
            if ((w[i] & 0xFFFF) == 71 && (w[i] >> 16) == 4 && w[i + 2] == 30 && outputs.contains(w[i + 1]) && w[i + 3] < 32)
                mask |= 1u << w[i + 3];
        return mask;
    }
    std::map<std::pair<uint64_t, uint32_t>, Module> module_of;  // by (the structure's hash, its program)
    // Every pipeline made, recorded for the next run and made ahead by its
    // worker then (pipelines.hpp); its key is everything make_pipeline() needs.
    std::unique_ptr<PipelineStore> store;
    std::atomic<bool> logic_op_missed{false}, blend_shared{false};  // make_pipeline()'s notes, said on the drawing thread
    // The streams of the fetch shaders the game wrote as microcode, by their program's
    // address and a hash of the program (a buffer can be written again with another).
    std::map<std::pair<uint32_t, uint64_t>, Words> microcode_streams;
    VkSampler sampler = VK_NULL_HANDLE, compare_sampler = VK_NULL_HANDLE;
    VkImage dummy = VK_NULL_HANDLE, dummy_depth = VK_NULL_HANDLE;
    VkDeviceMemory dummy_memory = VK_NULL_HANDLE, dummy_depth_memory = VK_NULL_HANDLE;
    VkImageView dummy_view = VK_NULL_HANDLE, dummy_depth_view = VK_NULL_HANDLE;
    bool dummies_ready = false;

    // The game's textures, made linear and uploaded the first time they're
    // used, by their surface's description; dropped when the game
    // invalidates their memory (GX2Invalidate), and destroyed once the GPU
    // is done with the frames that used them.
    // The textures' memory: pieces of blocks of 64 MB (or one texture's, if
    // larger), as a driver's allocation can take half a millisecond (NVIDIA's)
    // and a scene brings dozens of textures in one frame.
    struct Piece {
        uint32_t block = ~0u;
        VkDeviceSize offset = 0, size = 0;
    };
    struct PoolBlock {
        VkDeviceMemory memory = VK_NULL_HANDLE;
        uint32_t type = 0;
        VkDeviceSize size = 0;
        std::map<VkDeviceSize, VkDeviceSize> free;  // offset -> size, merged with its neighbours
    };
    std::vector<PoolBlock> pool;
    static constexpr VkDeviceSize kPoolBlock = VkDeviceSize(64) << 20;

    struct Texture {
        VkImage image = VK_NULL_HANDLE;
        Piece memory;
        VkFormat format = VK_FORMAT_UNDEFINED;
        uint32_t levels = 1, layers = 1, start = 0, end = 0;  // the guest memory it came from
        std::vector<std::pair<uint32_t, uint32_t>> spans;   // each level's memory: address, bytes
        uint64_t hash = 0;                                   // of that memory, when read
        bool stale = false;                                  // invalidated since: hash again before use
        bool changed = false;                                // a page under it written since it was read (or hashed)
        std::map<std::tuple<uint32_t, uint32_t, uint32_t, uint32_t>, VkImageView> views;  // by first level, levels, slice, component select
    };
    std::map<std::vector<uint32_t>, Texture> textures_;
    std::map<std::array<uint32_t, 10>, VkSampler> samplers_;
    struct Retired {
        std::vector<std::pair<std::vector<uint32_t>, Texture>> keyed;
        std::vector<Target> targets;
    };
    std::array<Retired, kSlots> retired{};

    // The game's GPU state, and its context states by address.
    std::map<uint32_t, State> contexts;
    State loose;  // the state while no context state is current
    State* st = &loose;

    // This frame's uploads of the game's buffers, by address and size.
    std::map<std::pair<uint32_t, uint32_t>, VkDeviceAddress> uploaded, uploaded_words;
    std::map<std::array<uint64_t, 64>, VkDescriptorSet> sets_this_frame;  // descriptor sets by content
    VkDeviceAddress zeros = 0;  // 256 zero bytes

    // What the frame being drawn reads of the game's memory, kept when it was
    // handed over (capture()), so the game needn't wait for the drawing.
    // Flat, for speed (the game waits for it): the keys gathered, sorted
    // and made unique, then each copied once, end to end.
    struct Kept {
        std::vector<uint64_t> keys;  // address << 32 | size, sorted
        std::vector<size_t> at;      // where each is in `bytes`
        std::vector<uint8_t> bytes;
        bool in_use = false;
        void want(uint32_t address, uint32_t size) {
            if (size) keys.push_back(uint64_t(address) << 32 | size);
        }
        void copy() {
            std::sort(keys.begin(), keys.end());
            keys.erase(std::unique(keys.begin(), keys.end()), keys.end());
            size_t total = 0;
            at.resize(keys.size());
            for (size_t i = 0; i < keys.size(); ++i) at[i] = total, total += uint32_t(keys[i]);
            bytes.resize(total);
            for (size_t i = 0; i < keys.size(); ++i) {
                const uint32_t address = uint32_t(keys[i] >> 32), size = uint32_t(keys[i]);
                if (rt::mapped(address, size)) std::memcpy(bytes.data() + at[i], rt::guest_ptr(address), size);
                else at[i] = SIZE_MAX;  // not memory: left to fail where it's read
            }
        }
        const uint8_t* find(uint32_t address, uint32_t size) const {
            if (!in_use) return nullptr;
            const uint64_t key = uint64_t(address) << 32 | size;
            const auto it = std::lower_bound(keys.begin(), keys.end(), key);
            if (it == keys.end() || *it != key) return nullptr;
            const size_t a = at[size_t(it - keys.begin())];
            return a == SIZE_MAX ? nullptr : bytes.data() + a;
        }
    } kept;
    // The game's memory at `address`: as kept for this frame, or as it is.
    const uint8_t* memory_of(uint32_t address, uint32_t size, const char* what) {
        if (frame_memory)
            if (const uint8_t* p = frame_memory->find(address, size)) return p;
        if (const uint8_t* p = kept.find(address, size)) return p;
        if (!rt::mapped(address, size)) rt::fatal(nullptr, "renderer: a %s of %u bytes at %08X, which isn't memory", what, size, address);
        return rt::guest_ptr(address);
    }

    // The rendering under way: its attachments, and the pipeline bound.
    struct Pass {
        bool active = false;
        std::vector<VkImageView> colour;
        VkImageView depth = VK_NULL_HANDLE;
        bool stencil = false;
        uint32_t width = 0, height = 0;
    } pass;
    VkPipeline bound = VK_NULL_HANDLE;

    mutable std::mutex published_mutex;
    Pictures published;
    Pictures shown;  // the last Renderer::due gave

    std::set<std::string> noted;  // things not carried out yet, logged once each
    bool logging = false;         // the dumped frame: each draw described in draw_log
    std::string dump_wanted;      // dump_next's folder (UTF-8; opened through qilin::native_path), until the next frame takes it (under options_mutex)
    std::string dump_dir;         // where the last dump_next went
    // Where a dump goes: dump_next's folder, or QILIN_DUMP_DIR, or here.
    std::string dump_folder() const {
        if (!dump_dir.empty()) return dump_dir;
        const char* e = std::getenv("QILIN_DUMP_DIR");
        return e && *e ? e : ".";
    }
    std::string draw_log;
    uint64_t draws = 0, skipped = 0, texture_loads = 0;
    // A slow frame's account (logged in render): what it made, and how long that took.
    struct Made {
        unsigned pipelines = 0, shaders = 0, textures = 0;
        double pipeline_ms = 0, shader_ms = 0, texture_ms = 0;
    } account;
    static double ms_since(std::chrono::steady_clock::time_point t) {
        return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count();
    }
    // QILIN_DUMP_PIXEL=x,y[;x,y...] (with the frame dump): which draws reach those pixels of
    // their targets (in the console's pixels). Each draw is drawn once more first for each
    // pixel, scissored to it, inside an occlusion query (so a blended draw blends twice there).
    static constexpr uint32_t kProbes = 32768;
    VkQueryPool probe_pool = VK_NULL_HANDLE;
    std::vector<std::pair<uint64_t, size_t>> probe_draws;  // the draw and pixel each query is for
    bool probing = false;
    static const std::vector<std::array<uint32_t, 2>>& probe_pixels() {
        static const auto at = [] {
            std::vector<std::array<uint32_t, 2>> v;
            const char* e = std::getenv("QILIN_DUMP_PIXEL");
            unsigned x, y;
            int used = 0;
            while (e && std::sscanf(e, "%u,%u%n", &x, &y, &used) == 2) {
                v.push_back({x, y});
                e += used;
                if (*e != ';') break;
                ++e;
            }
            return v;
        }();
        return at;
    }

    explicit Impl(host::Gpu& g) : gpu(g) {}

    // The pipelines made, for the next run: written by the store's worker
    // (never this thread), at most every 30 seconds while new ones are being
    // made, as the game ends with exit() and nothing after it runs.
    std::chrono::steady_clock::time_point saved_at = std::chrono::steady_clock::now();
    // The driver's cache as it is now (on the store's worker: the cache needs
    // no lock against vkCreateGraphicsPipelines).
    std::vector<uint8_t> cache_data() const {
        for (int tries = 0; tries < 4; ++tries) {
            size_t size = 0;
            if (vkGetPipelineCacheData(gpu.device, cache, &size, nullptr) != VK_SUCCESS || !size) return {};
            std::vector<uint8_t> data(size);
            const VkResult r = vkGetPipelineCacheData(gpu.device, cache, &size, data.data());
            if (r == VK_SUCCESS) return data.resize(size), data;
            if (r != VK_INCOMPLETE) return {};  // (VK_INCOMPLETE: the cache grew in between, and is asked for again)
        }
        return {};
    }

    void note(const std::string& what) {
        if (noted.insert(what).second) rt::log("renderer: %s", what.c_str());
    }

    Format format(uint32_t f, bool depth) const {
        if (depth) {
            switch (f) {
            case 0x005: return {VK_FORMAT_D16_UNORM, Kind::Depth};
            case 0x011: case 0x811: return {d24s8, Kind::DepthStencil};  // UNORM_R24_X8, FLOAT_D24_S8
            case 0x80E: return {VK_FORMAT_D32_SFLOAT, Kind::Depth};
            case 0x81C: return {VK_FORMAT_D32_SFLOAT_S8_UINT, Kind::DepthStencil};  // FLOAT_X8_X24
            default: break;
            }
        } else {
            switch (f) {
            case 0x001: return {VK_FORMAT_R8_UNORM, Kind::Float};
            case 0x007: return {VK_FORMAT_R8G8_UNORM, Kind::Float};
            case 0x01A: return {VK_FORMAT_R8G8B8A8_UNORM, Kind::Float};
            case 0x41A: return {VK_FORMAT_R8G8B8A8_SRGB, Kind::Float};
            case 0x019: return {VK_FORMAT_A2B10G10R10_UNORM_PACK32, Kind::Float};
            case 0x005: return {VK_FORMAT_R16_UNORM, Kind::Float};
            case 0x00F: return {VK_FORMAT_R16G16_UNORM, Kind::Float};
            case 0x01F: return {VK_FORMAT_R16G16B16A16_UNORM, Kind::Float};
            case 0x806: return {VK_FORMAT_R16_SFLOAT, Kind::Float};
            case 0x810: return {VK_FORMAT_R16G16_SFLOAT, Kind::Float};
            case 0x820: return {VK_FORMAT_R16G16B16A16_SFLOAT, Kind::Float};
            case 0x80E: return {VK_FORMAT_R32_SFLOAT, Kind::Float};
            case 0x81E: return {VK_FORMAT_R32G32_SFLOAT, Kind::Float};
            case 0x823: return {VK_FORMAT_R32G32B32A32_SFLOAT, Kind::Float};
            case 0x816: return {VK_FORMAT_B10G11R11_UFLOAT_PACK32, Kind::Float};
            case 0x10D: return {VK_FORMAT_R32_UINT, Kind::Uint};
            case 0x11A: return {VK_FORMAT_R8G8B8A8_UINT, Kind::Uint};
            default: break;
            }
        }
        rt::fatal(nullptr, "renderer: a %s buffer of GX2 format %03X, which isn't handled yet", depth ? "depth" : "colour", f);
    }

    // ------------------------------------------------------------ synchronisation

    // A full barrier: everything before, then everything after (between
    // rendering passes and the transfer steps; finer ones can come later).
    void barrier() {
        VkMemoryBarrier2 mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
        mb.srcStageMask = mb.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        mb.srcAccessMask = mb.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
        VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        di.memoryBarrierCount = 1;
        di.pMemoryBarriers = &mb;
        vkCmdPipelineBarrier2(cmd, &di);
    }
    void layout(VkImage image, VkImageAspectFlags aspect, VkImageLayout from, VkImageLayout to) {
        VkImageMemoryBarrier2 b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
        b.srcStageMask = b.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        b.srcAccessMask = b.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
        b.oldLayout = from, b.newLayout = to;
        b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = image;
        b.subresourceRange = {aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS};
        VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        di.imageMemoryBarrierCount = 1;
        di.pImageMemoryBarriers = &b;
        vkCmdPipelineBarrier2(cmd, &di);
    }
    void end_pass() {
        if (!pass.active) return;
        vkCmdEndRendering(cmd);
        pass.active = false;
        bound = VK_NULL_HANDLE;
        barrier();
    }

    // ------------------------------------------------------------ memory

    VkDeviceMemory bind_memory(VkImage image) {
        VkMemoryRequirements req;
        vkGetImageMemoryRequirements(gpu.device, image, &req);
        VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        mai.allocationSize = req.size;
        mai.memoryTypeIndex = gpu.memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        VkDeviceMemory memory;
        check(vkAllocateMemory(gpu.device, &mai, nullptr, &memory), "vkAllocateMemory");
        check(vkBindImageMemory(gpu.device, image, memory, 0), "vkBindImageMemory");
        return memory;
    }
    Piece texture_memory(VkImage image) {
        VkMemoryRequirements req;
        vkGetImageMemoryRequirements(gpu.device, image, &req);
        const uint32_t type = gpu.memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        const VkDeviceSize align = std::max<VkDeviceSize>(req.alignment, 1);
        auto take = [&](uint32_t b) -> std::optional<Piece> {
            PoolBlock& k = pool[b];
            for (auto it = k.free.begin(); it != k.free.end(); ++it) {
                const VkDeviceSize start = (it->first + align - 1) / align * align, end = it->first + it->second;
                if (start + req.size > end) continue;
                const VkDeviceSize from = it->first;
                k.free.erase(it);
                if (start > from) k.free.emplace(from, start - from);
                if (start + req.size < end) k.free.emplace(start + req.size, end - start - req.size);
                return Piece{b, start, req.size};
            }
            return std::nullopt;
        };
        std::optional<Piece> got;
        for (uint32_t b = 0; b < pool.size() && !got; ++b)
            if (pool[b].memory && pool[b].type == type) got = take(b);
        if (!got) {
            PoolBlock k;
            k.type = type;
            k.size = std::max(kPoolBlock, req.size);
            VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
            mai.allocationSize = k.size;
            mai.memoryTypeIndex = type;
            check(vkAllocateMemory(gpu.device, &mai, nullptr, &k.memory), "vkAllocateMemory (textures)");
            k.free.emplace(0, k.size);
            pool.push_back(std::move(k));
            got = take(static_cast<uint32_t>(pool.size() - 1));
        }
        check(vkBindImageMemory(gpu.device, image, pool[got->block].memory, got->offset), "vkBindImageMemory");
        return *got;
    }
    void release(const Piece& p) {
        if (p.block >= pool.size()) return;
        auto& free = pool[p.block].free;
        auto it = free.emplace(p.offset, p.size).first;
        if (auto next = std::next(it); next != free.end() && it->first + it->second == next->first) {
            it->second += next->second;
            free.erase(next);
        }
        if (it != free.begin()) {
            if (auto prev = std::prev(it); prev->first + prev->second == it->first) {
                prev->second += it->second;
                free.erase(it);
            }
        }
    }

    Block make_block(VkDeviceSize bytes = kBlockBytes) {
        Block b;
        b.size = bytes;
        VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bci.size = bytes;
        bci.usage = VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                    VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        check(vkCreateBuffer(gpu.device, &bci, nullptr, &b.buffer), "vkCreateBuffer");
        VkMemoryRequirements req;
        vkGetBufferMemoryRequirements(gpu.device, b.buffer, &req);
        VkMemoryAllocateFlagsInfo flags{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO};
        flags.flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT;
        VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &flags};
        mai.allocationSize = req.size;
        mai.memoryTypeIndex = gpu.memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        check(vkAllocateMemory(gpu.device, &mai, nullptr, &b.memory), "vkAllocateMemory");
        check(vkBindBufferMemory(gpu.device, b.buffer, b.memory, 0), "vkBindBufferMemory");
        void* p;
        check(vkMapMemory(gpu.device, b.memory, 0, VK_WHOLE_SIZE, 0, &p), "vkMapMemory");
        b.mapped = static_cast<uint8_t*>(p);
        VkBufferDeviceAddressInfo ai{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO};
        ai.buffer = b.buffer;
        b.address = vkGetBufferDeviceAddress(gpu.device, &ai);
        return b;
    }
    struct Upload {
        uint8_t* p;
        VkDeviceAddress address;
        VkBuffer buffer;
        VkDeviceSize offset;
    };
    Upload upload(VkDeviceSize bytes, VkDeviceSize align = 16) {
        for (;;) {
            if (slot->block == slot->blocks.size()) slot->blocks.push_back(make_block(std::max(kBlockBytes, (bytes + 0xFFFF) & ~VkDeviceSize(0xFFFF))));
            Block& b = slot->blocks[slot->block];
            const VkDeviceSize at = (b.used + align - 1) & ~(align - 1);
            if (at + bytes <= b.size) {
                b.used = at + bytes;
                return {b.mapped + at, b.address + at, b.buffer, at};
            }
            ++slot->block;
        }
    }
    // The game's memory, as it is (vertex data: the shaders decode it), with
    // the padding shader_abi asks for.
    VkDeviceAddress guest_bytes(uint32_t address, uint32_t size) {
        const auto key = std::pair{address, size};
        if (auto it = uploaded.find(key); it != uploaded.end()) return it->second;
        const uint8_t* from = memory_of(address, size, "buffer");
        const Upload u = upload(size + abi::kBufferPadding);
        std::memcpy(u.p, from, size);
        std::memset(u.p + size, 0, abi::kBufferPadding);
        return uploaded[key] = u.address;
    }
    // A uniform block, in whole vec4s. The game keeps its uniform blocks in
    // the GPU's byte order (little-endian: it swaps them as it writes
    // them), so they're copied as they are.
    VkDeviceAddress guest_words(uint32_t address, uint32_t size) {
        const auto key = std::pair{address, size};
        if (auto it = uploaded_words.find(key); it != uploaded_words.end()) return it->second;
        const uint8_t* from = memory_of(address, size, "uniform block");
        const uint32_t padded = std::max<uint32_t>((size + 15) & ~15u, 16);
        const Upload u = upload(padded);
        std::memset(u.p, 0, padded);
        std::memcpy(u.p, from, size);
        if (interpolating) word_regions[key] = iframe().add(from, size, u.p);
        return uploaded_words[key] = u.address;
    }

    // ------------------------------------------------------------ render targets

    // The image a colour (or depth) buffer stands for, made on first use.
    Target& target(const Surface& s, bool depth) {
        if (s.dim != 1 && s.dim != 5 && s.dim != 6)  // 2D, 2D array, 2D multisampled
            rt::fatal(nullptr, "renderer: a %s buffer of dimension %u, which isn't handled yet", depth ? "depth" : "colour", s.dim);
        if (s.aa) note("multisampled buffers are drawn with one sample");
        if (s.width == 0 || s.height == 0 || s.width > 8192 || s.height > 8192 || s.levels > 14 || s.depth > 2048)
            rt::fatal(nullptr, "renderer: a %s buffer that isn't one: %ux%u, %u levels, depth %u, GX2 format %03X, image %08X",
                      depth ? "depth" : "colour", s.width, s.height, s.levels, s.depth, s.format, s.image);
        const uint32_t layers = s.dim == 5 ? s.depth : 1;
        const Key key{s.image, s.format, s.width, s.height, layers, s.levels};
        if (const auto it = targets.find(key); it != targets.end()) return it->second;
        // The same buffer described with another count of levels (the game
        // draws into level 0 of a surface it later reads with its mipmaps):
        // one image, with the most levels. One with as many or more is that
        // image; one with fewer is copied into the new one and goes.
        auto older = targets.end();
        for (auto it = targets.begin(); it != targets.end(); ++it) {
            const auto& [a, f, w, h, l, lv] = it->first;
            if (a != s.image || f != s.format || w != s.width || h != s.height || l != layers) continue;
            if (lv >= s.levels) return it->second;
            older = it;
            break;
        }
        Target t;
        t.format = format(s.format, depth);
        t.address = s.image, t.width = s.width, t.height = s.height, t.levels = s.levels, t.layers = layers;
        t.factor = factor_for(s, depth);
        t.ew = std::max<uint32_t>(1, static_cast<uint32_t>(std::lround(double(s.width) * t.factor)));
        t.eh = std::max<uint32_t>(1, static_cast<uint32_t>(std::lround(double(s.height) * t.factor)));
        t.aspect = t.format.kind == Kind::DepthStencil ? VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT
                   : t.format.kind == Kind::Depth      ? VK_IMAGE_ASPECT_DEPTH_BIT
                                                       : VK_IMAGE_ASPECT_COLOR_BIT;
        VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        ici.imageType = VK_IMAGE_TYPE_2D;
        ici.format = t.format.vk;
        ici.extent = {t.ew, t.eh, 1};
        ici.mipLevels = s.levels;
        ici.arrayLayers = layers;
        ici.samples = VK_SAMPLE_COUNT_1_BIT;
        ici.tiling = VK_IMAGE_TILING_OPTIMAL;
        ici.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                    (depth ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT);
        ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        if (vkCreateImage(gpu.device, &ici, nullptr, &t.image) != VK_SUCCESS)
            rt::fatal(nullptr, "renderer: can't make a %ux%u image of GX2 format %03X (Vulkan %d)", s.width, s.height, s.format,
                      int(t.format.vk));
        t.memory = bind_memory(t.image);
        end_pass();
        layout(t.image, t.aspect, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
        rt::log("renderer: %s buffer at %08X: %ux%u (%ux%u drawn), GX2 format %03X, %u levels, %u layers", depth ? "depth" : "colour",
                s.image, s.width, s.height, t.ew, t.eh, s.format, s.levels, layers);
        ++targets_version;
        Target& made = targets.emplace(key, t).first->second;
        if (older != targets.end()) {
            Target& o = older->second;
            end_pass();
            std::vector<VkImageCopy> regions;
            for (uint32_t lv = 0; lv < o.levels; ++lv) {
                VkImageCopy r{};
                r.srcSubresource = r.dstSubresource = {o.aspect, lv, 0, o.layers};
                r.extent = {std::max<uint32_t>(o.ew >> lv, 1), std::max<uint32_t>(o.eh >> lv, 1), 1};
                regions.push_back(r);
            }
            if (o.ew == made.ew && o.eh == made.eh)
                vkCmdCopyImage(cmd, o.image, VK_IMAGE_LAYOUT_GENERAL, made.image, VK_IMAGE_LAYOUT_GENERAL, uint32_t(regions.size()), regions.data());
            barrier();
            retired[frame % kSlots].targets.push_back(std::move(o));
            targets.erase(older);
            ++targets_version;
        }
        return made;
    }
    // A target's scale. The shadow maps (1024x1024, 16-bit depth) at the
    // shadows' own; the light and ambient-occlusion buffers at the internal
    // scale times the lights' (their sizes and formats from the CC0 graphic
    // pack's rules: docs/prior-art.md); everything else at the internal scale.
    float factor_for(const Surface& s, bool depth) const {
        if (depth && s.format == 0x005 && s.width == 1024 && s.height == 1024) return options.shadow;
        const uint32_t f = s.format;
        const bool light = (s.width == 1024 && s.height == 544 && f == 0x001) ||
                           (s.width == 960 && (s.height == 544 || s.height == 540) &&
                            (f == 0x816 || f == 0x806 || f == 0x019 || f == 0x01A || f == 0x001 || f == 0x80E)) ||
                           (s.width == 512 && s.height == 512 && (f == 0x019 || f == 0x01A));
        return light ? scale * options.light : scale;  // (their depth buffers too: 0x80E is also GX2's 32-bit depth)
    }
    void destroy_target(Target& t) {
        for (auto& [k, v] : t.views) vkDestroyImageView(gpu.device, v, nullptr);
        if (t.image) vkDestroyImage(gpu.device, t.image, nullptr);
        if (t.memory) vkFreeMemory(gpu.device, t.memory, nullptr);
        t = Target{};
    }
    // A view of a target: 2D to render to, a 2D array to sample (the shaders' type).
    VkImageView view(Target& t, uint32_t level, uint32_t levels, uint32_t layer, uint32_t layers, VkImageAspectFlags aspect,
                     bool array = false) {
        const auto key = std::tuple{level, levels, layer, layers, uint32_t(aspect) | (array ? 0x100u : 0u)};
        if (auto it = t.views.find(key); it != t.views.end()) return it->second;
        VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vci.image = t.image;
        vci.viewType = array ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D;
        vci.format = t.format.vk;
        vci.subresourceRange = {aspect, level, levels, layer, layers};
        VkImageView v;
        check(vkCreateImageView(gpu.device, &vci, nullptr, &v), "vkCreateImageView");
        return t.views[key] = v;
    }
    VkImageSubresourceRange view_range(const Target& t, const Surface& s) const {
        if (s.view_mip >= t.levels || s.view_slice + s.view_slices > t.layers)
            rt::fatal(nullptr, "renderer: a buffer's view (level %u, slices %u+%u) is outside its surface (%u levels, %u layers)",
                      s.view_mip, s.view_slice, s.view_slices, t.levels, t.layers);
        return {t.aspect, s.view_mip, 1, s.view_slice, s.view_slices};
    }
    Target* find(const Surface& s) {
        const uint32_t layers = s.dim == 5 ? s.depth : 1;
        if (const auto it = targets.find(Key{s.image, s.format, s.width, s.height, layers, s.levels}); it != targets.end()) return &it->second;
        for (auto& [k, t] : targets) {  // the same buffer with more levels (target())
            const auto& [a, f, w, h, l, lv] = k;
            if (a == s.image && f == s.format && w == s.width && h == s.height && l == layers && lv >= s.levels) return &t;
        }
        return nullptr;
    }

    // ------------------------------------------------------------ clears and copies

    void clear_colour(const Words& cb, const double* rgba) {
        const Surface s = buffer_of(cb.data());
        Target& t = target(s, false);
        VkClearColorValue v{};
        for (int i = 0; i < 4; ++i) {
            v.float32[i] = static_cast<float>(rgba[i]);
            if (t.format.kind == Kind::Uint) v.uint32[i] = static_cast<uint32_t>(std::max(rgba[i], 0.0));
            if (t.format.kind == Kind::Sint) v.int32[i] = static_cast<int32_t>(rgba[i]);
        }
        const VkImageSubresourceRange r = view_range(t, s);
        end_pass();
        vkCmdClearColorImage(cmd, t.image, VK_IMAGE_LAYOUT_GENERAL, &v, 1, &r);
        barrier();
    }
    // flags: GX2_CLEAR_FLAGS_DEPTH 1, _STENCIL 2.
    void clear_depth(const Words& db, double depth, uint32_t stencil, uint32_t flags) {
        const Surface s = buffer_of(db.data());
        Target& t = target(s, true);
        VkImageSubresourceRange r = view_range(t, s);
        r.aspectMask = 0;
        if (flags & 1) r.aspectMask |= VK_IMAGE_ASPECT_DEPTH_BIT;
        if ((flags & 2) && t.format.kind == Kind::DepthStencil) r.aspectMask |= VK_IMAGE_ASPECT_STENCIL_BIT;
        if (!r.aspectMask) return;
        const VkClearDepthStencilValue v{static_cast<float>(std::clamp(depth, 0.0, 1.0)), stencil & 0xFF};
        end_pass();
        vkCmdClearDepthStencilImage(cmd, t.image, VK_IMAGE_LAYOUT_GENERAL, &v, 1, &r);
        barrier();
    }

    // GX2CopySurface(src, srcMip, srcSlice, dst, dstMip, dstSlice): between
    // the renderer's images; into or out of a surface that isn't one (a
    // texture in memory) is for later.
    void copy_surface(const gx2::Command& k) {
        if (!k.has(0) || !k.has(1)) rt::fatal(nullptr, "renderer: GX2CopySurface with a null surface");
        const Surface src = surface_of(&k.data[k.structs[0]]), dst = surface_of(&k.data[k.structs[1]]);
        Target* a = find(src);
        Target* b = find(dst);
        // Into a texture's surface (the game keeps a copy of what it drew): the
        // surface becomes one of the renderer's images, which the texture then
        // reads, as it reads a render target.
        if (a && !b && (dst.dim == 1 || dst.dim == 5)) {
            const bool depth = a->aspect != VK_IMAGE_ASPECT_COLOR_BIT;
            if (texture::format_of(dst.format) || depth) {
                b = &target(dst, depth);
                a = find(src);  // target() may have moved nothing, but look again to be sure
            }
        }
        if (!a && !b) {  // memory to memory (the game retiles small textures this way): on the CPU
            const texture::Surface ts = texture_surface(&k.data[k.structs[0]]), td = texture_surface(&k.data[k.structs[1]]);
            const auto fs = texture::format_of(ts.format), fd = texture::format_of(td.format);
            if (!fs || !fd || fs->bytes != fd->bytes || fs->block != fd->block)
                rt::fatal(nullptr, "renderer: GX2CopySurface in memory from GX2 format %03X to %03X, which isn't handled yet", ts.format,
                          td.format);
            std::string error;
            const auto writable = [](uint32_t address, uint32_t size) -> uint8_t* {
                return rt::mapped(address, size) ? rt::guest_ptr(address) : nullptr;
            };
            if (!texture::copy_level(ts, k.r[1], k.r[2], td, k.r[4], k.r[5], *fs, writable, error))
                rt::fatal(nullptr, "renderer: GX2CopySurface in memory (GX2 format %03X, %ux%u, tile modes %u to %u): %s", ts.format,
                          ts.width, ts.height, ts.tile, td.tile, error.c_str());
            // The textures over the destination look at their memory again.
            invalidate(2, k.r[4] == 0 ? td.image : td.mipmaps, 1);
            return;
        }
        if (!a || !b) {
            char what[256];
            std::snprintf(what, sizeof what,
                          "GX2CopySurface not carried out yet: from %s (dimension %u, format %03X, %ux%u, tile mode %u) into %s "
                          "(dimension %u, format %03X, %ux%u, tile mode %u)",
                          a ? "a target" : "memory", src.dim, src.format, src.width, src.height, src.tile, b ? "a target" : "memory",
                          dst.dim, dst.format, dst.width, dst.height, dst.tile);
            note(what);
            return;
        }
        const uint32_t sm = k.r[1], ss = k.r[2], dm = k.r[4], ds = k.r[5];
        if (sm >= a->levels || dm >= b->levels || ss >= a->layers || ds >= b->layers)
            rt::fatal(nullptr, "renderer: GX2CopySurface outside its surfaces (level %u slice %u to level %u slice %u)", sm, ss, dm, ds);
        if (a->aspect != b->aspect) rt::fatal(nullptr, "renderer: GX2CopySurface between a colour and a depth surface");
        VkImageBlit2 region{VK_STRUCTURE_TYPE_IMAGE_BLIT_2};
        region.srcSubresource = {a->aspect, sm, ss, 1};
        region.dstSubresource = {b->aspect, dm, ds, 1};
        region.srcOffsets[1] = {int32_t(std::max(a->ew >> sm, 1u)), int32_t(std::max(a->eh >> sm, 1u)), 1};
        region.dstOffsets[1] = {int32_t(std::max(b->ew >> dm, 1u)), int32_t(std::max(b->eh >> dm, 1u)), 1};
        end_pass();
        if (a->format.vk == b->format.vk && region.srcOffsets[1].x == region.dstOffsets[1].x &&
            region.srcOffsets[1].y == region.dstOffsets[1].y) {
            VkImageCopy2 c{VK_STRUCTURE_TYPE_IMAGE_COPY_2};
            c.srcSubresource = region.srcSubresource, c.dstSubresource = region.dstSubresource;
            c.extent = {uint32_t(region.srcOffsets[1].x), uint32_t(region.srcOffsets[1].y), 1};
            VkCopyImageInfo2 ci{VK_STRUCTURE_TYPE_COPY_IMAGE_INFO_2};
            ci.srcImage = a->image, ci.srcImageLayout = VK_IMAGE_LAYOUT_GENERAL;
            ci.dstImage = b->image, ci.dstImageLayout = VK_IMAGE_LAYOUT_GENERAL;
            ci.regionCount = 1, ci.pRegions = &c;
            vkCmdCopyImage2(cmd, &ci);
        } else if (a->aspect == VK_IMAGE_ASPECT_COLOR_BIT) {
            VkBlitImageInfo2 bi{VK_STRUCTURE_TYPE_BLIT_IMAGE_INFO_2};
            bi.srcImage = a->image, bi.srcImageLayout = VK_IMAGE_LAYOUT_GENERAL;
            bi.dstImage = b->image, bi.dstImageLayout = VK_IMAGE_LAYOUT_GENERAL;
            bi.regionCount = 1, bi.pRegions = &region;
            bi.filter = VK_FILTER_LINEAR;
            vkCmdBlitImage2(cmd, &bi);
        } else {
            rt::fatal(nullptr, "renderer: GX2CopySurface between depth surfaces of different shapes or formats");
        }
        barrier();
    }

    // The picture (television or GamePad) for this slot, of this size and
    // format; made or remade as needed, and ready to be copied into.
    Picture& picture(std::array<Picture, kSlots>& ring, uint32_t index, uint32_t w, uint32_t h, VkFormat f) {
        Picture& p = ring[index];
        make_picture(p, w, h, f);
        if (p.layout != VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL) {
            layout(p.image, VK_IMAGE_ASPECT_COLOR_BIT, p.layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            p.layout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        }
        return p;
    }
    // A picture's image of this size and format (made again if it was another).
    void make_picture(Picture& p, uint32_t w, uint32_t h, VkFormat f) {
        if (p.image && (p.width != w || p.height != h || p.format != f)) {
            vkDestroyImageView(gpu.device, p.view, nullptr);
            vkDestroyImage(gpu.device, p.image, nullptr);
            vkFreeMemory(gpu.device, p.memory, nullptr);
            p = {};
        }
        if (!p.image) {
            VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
            ici.flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
            ici.imageType = VK_IMAGE_TYPE_2D;
            ici.format = f;
            ici.extent = {w, h, 1};
            ici.mipLevels = ici.arrayLayers = 1;
            ici.samples = VK_SAMPLE_COUNT_1_BIT;
            ici.tiling = VK_IMAGE_TILING_OPTIMAL;
            ici.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
            check(vkCreateImage(gpu.device, &ici, nullptr, &p.image), "vkCreateImage");
            p.memory = bind_memory(p.image);
            VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
            vci.image = p.image;
            vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
            vci.format = VK_FORMAT_R8G8B8A8_UNORM;
            vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            check(vkCreateImageView(gpu.device, &vci, nullptr, &p.view), "vkCreateImageView");
            p.width = w, p.height = h, p.format = f;
        }
    }

    // GX2CopyColorBufferToScanBuffer(buffer, target): scaled to the
    // picture's size (the console's copy scales too). target: TV 1, DRC 4.
    void copy_to_scan(const gx2::Command& k, const gx2::Frame& f, uint32_t index) {  // (tv_new, drc_new set)
        if (!k.has(0)) rt::fatal(nullptr, "renderer: GX2CopyColorBufferToScanBuffer with no colour buffer");
        const Surface s = buffer_of(&k.data[k.structs[0]]);
        Target& t = target(s, false);
        const VkFormat pf = t.format.vk == VK_FORMAT_R8G8B8A8_SRGB ? VK_FORMAT_R8G8B8A8_SRGB : VK_FORMAT_R8G8B8A8_UNORM;
        if (k.r[1] & ~5u) rt::fatal(nullptr, "renderer: GX2CopyColorBufferToScanBuffer to target %u, which isn't known", k.r[1]);
        end_pass();
        for (const bool to_tv : {true, false}) {
            if (!(k.r[1] & (to_tv ? 1u : 4u))) continue;
            // At the internal resolution: the window scales it (or FSR does).
            Picture& p = to_tv ? picture(tv, index, scaled(f.tv_width), scaled(f.tv_height), pf) : picture(drc, index, scaled(854), scaled(480), pf);
            (to_tv ? tv_new : drc_new) = true;
            VkImageBlit2 region{VK_STRUCTURE_TYPE_IMAGE_BLIT_2};
            region.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, s.view_mip, s.view_slice, 1};
            region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            region.srcOffsets[1] = {int32_t(std::max(t.ew >> s.view_mip, 1u)), int32_t(std::max(t.eh >> s.view_mip, 1u)), 1};
            region.dstOffsets[1] = {int32_t(p.width), int32_t(p.height), 1};
            VkBlitImageInfo2 bi{VK_STRUCTURE_TYPE_BLIT_IMAGE_INFO_2};
            bi.srcImage = t.image, bi.srcImageLayout = VK_IMAGE_LAYOUT_GENERAL;
            bi.dstImage = p.image, bi.dstImageLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            bi.regionCount = 1, bi.pRegions = &region;
            bi.filter = VK_FILTER_LINEAR;
            vkCmdBlitImage2(cmd, &bi);
        }
        barrier();
    }

    // ------------------------------------------------------------ state

    void set_context(uint32_t address, bool fresh) {
        if (!address) {
            loose = *st;
            st = &loose;
            return;
        }
        auto [it, made] = contexts.try_emplace(address);
        if (fresh) it->second = State{};
        else if (made) note("GX2SetContextState on a state never set up: GX2's defaults");
        st = &it->second;
    }

    // Apply one state-setting command to the current state; false if it isn't one.
    bool apply(const gx2::Command& k, std::string_view name) {
        Registers& r = st->reg;
        auto stage_of = [&]() -> Stage& { return name.starts_with("GX2SetVertex") ? st->vs : st->ps; };
        if (name == "GX2SetupContextStateEx") {
            set_context(k.r[0], true);
        } else if (name == "GX2SetContextState") {
            set_context(k.r[0], false);
        } else if (name == "GX2SetColorBuffer") {
            if (k.r[1] >= 8) rt::fatal(nullptr, "renderer: GX2SetColorBuffer to target %u", k.r[1]);
            copy_into(st->colour[k.r[1]], k, 0, 0x9C);
        } else if (name == "GX2SetDepthBuffer") {
            copy_into(st->depth, k, 0, 0xAC);
        } else if (name == "GX2SetFetchShader") {
            copy_into(st->fetch, k, 0, 0x20);
            if (k.has(1)) st->fetch_streams.assign(k.data + k.structs[1], k.data + k.data_size);
            else st->fetch_streams.clear();
        } else if (name == "GX2SetVertexShader") {
            copy_into(st->vs.shader, k, 0, 0x134);
        } else if (name == "GX2SetPixelShader") {
            copy_into(st->ps.shader, k, 0, 0xE8);
        } else if (name == "GX2SetGeometryShader") {
            if (k.r[0]) rt::fatal(nullptr, "renderer: the game sets a geometry shader (its files have none)");
        } else if (name == "GX2SetVertexUniformReg" || name == "GX2SetPixelUniformReg") {
            // (offset in words, count, values): the values copied at the call.
            Stage& sg = stage_of();
            const uint32_t at = k.r[0], count = k.data_size;
            if (at + count > sg.consts.size()) rt::fatal(nullptr, "renderer: %s past the constant file (%u + %u)", k.name, at, count);
            std::copy_n(k.data, count, sg.consts.begin() + at);
            sg.consts_dirty = true;
        } else if (name == "GX2SetVertexUniformBlock" || name == "GX2SetPixelUniformBlock") {
            // (location, size, data)
            if (k.r[0] >= 16) rt::fatal(nullptr, "renderer: %s at location %u", k.name, k.r[0]);
            stage_of().blocks[k.r[0]] = {k.r[2], k.r[1]};
        } else if (name == "GX2SetVertexTexture" || name == "GX2SetPixelTexture") {
            if (k.r[1] >= 18) rt::fatal(nullptr, "renderer: %s on unit %u", k.name, k.r[1]);
            copy_into(stage_of().textures[k.r[1]], k, 0, 0x9C);
            stage_of().units_version = ++units_versions;
        } else if (name == "GX2SetVertexSampler" || name == "GX2SetPixelSampler") {
            if (k.r[1] >= 18) rt::fatal(nullptr, "renderer: %s on unit %u", k.name, k.r[1]);
            copy_into(stage_of().samplers[k.r[1]], k, 0, 0x0C);
            stage_of().units_version = ++units_versions;
        } else if (name == "GX2SetVertexSamplerBorderColor" || name == "GX2SetPixelSamplerBorderColor") {
            // (unit, red, green, blue, alpha)
            if (k.r[0] >= 18) rt::fatal(nullptr, "renderer: %s on unit %u", k.name, k.r[0]);
            for (int i = 0; i < 4; ++i) stage_of().borders[k.r[0]][size_t(i)] = static_cast<float>(k.f[i]);
            stage_of().units_version = ++units_versions;
        } else if (name == "GX2SetPointSize") {
            // (width, height): Vulkan's points are square, so the larger.
            const float size = static_cast<float>(std::max(k.f[0], k.f[1]));
            const float most = gpu.large_points ? gpu.max_point_size : 1.0f;
            if (size > most) note("points larger than the GPU draws (largePoints, pointSizeRange): drawn at its largest");
            r.point_size = std::clamp(size, 0.0f, most);
        } else if (name == "GX2SetLineWidth") {
            const float width = static_cast<float>(k.f[0]);
            const float most = gpu.wide_lines ? gpu.max_line_width : 1.0f;
            if (width > most) note("lines wider than the GPU draws (wideLines, lineWidthRange): drawn at its widest");
            r.line_width = std::clamp(width, 1.0f, most);
        } else if (name == "GX2SetAttribBuffer") {
            // (index, size, stride, buffer)
            if (k.r[0] >= 16) rt::fatal(nullptr, "renderer: GX2SetAttribBuffer %u", k.r[0]);
            st->attribs[k.r[0]] = {k.r[3], k.r[1], k.r[2]};
        } else if (name == "GX2SetDepthStencilControl") {
            // (depth test, write, compare, stencil test, back-face stencil,
            //  front func, zpass, zfail, | fail, back func, zpass, zfail, fail): DB_DEPTH_CONTROL
            const uint32_t* s = k.stack;
            r.db_depth_control = (k.r[3] & 1) | (k.r[0] & 1) << 1 | (k.r[1] & 1) << 2 | (k.r[2] & 7) << 4 | (k.r[4] & 1) << 7 |
                                 (k.r[5] & 7) << 8 | (s[0] & 7) << 11 | (k.r[6] & 7) << 14 | (k.r[7] & 7) << 17 | (s[1] & 7) << 20 |
                                 (s[4] & 7) << 23 | (s[2] & 7) << 26 | (s[3] & 7) << 29;
        } else if (name == "GX2SetDepthStencilControlReg") {
            r.db_depth_control = k.word(0, 0);
        } else if (name == "GX2SetStencilMask") {
            // (front mask, write mask, ref, back mask, write mask, ref): DB_STENCILREFMASK(_BF)
            r.db_stencilrefmask = (k.r[2] & 0xFF) | (k.r[0] & 0xFF) << 8 | (k.r[1] & 0xFF) << 16;
            r.db_stencilrefmask_bf = (k.r[5] & 0xFF) | (k.r[3] & 0xFF) << 8 | (k.r[4] & 0xFF) << 16;
        } else if (name == "GX2SetColorControl") {
            // (logic op, blend enable mask, multiwrite, colour write enable): CB_COLOR_CONTROL
            r.cb_color_control = (k.r[0] & 0xFF) << 16 | (k.r[1] & 0xFF) << 8 | (k.r[2] & 1) << 1 | (k.r[3] ? 0u : 1u) << 4;
        } else if (name == "GX2SetColorControlReg") {
            r.cb_color_control = k.word(0, 0);
        } else if (name == "GX2SetBlendControl") {
            // (target, colour src, dst, combine, separate alpha, alpha src, dst, combine): CB_BLEND_CONTROL
            if (k.r[0] >= 8) rt::fatal(nullptr, "renderer: GX2SetBlendControl for target %u", k.r[0]);
            r.cb_blend_control[k.r[0]] = (k.r[1] & 31) | (k.r[3] & 7) << 5 | (k.r[2] & 31) << 8 | (k.r[5] & 31) << 16 |
                                         (k.r[7] & 7) << 21 | (k.r[6] & 31) << 24 | (k.r[4] & 1) << 29;
        } else if (name == "GX2SetBlendControlReg") {
            const uint32_t t = k.word(0, 0);
            if (t >= 8) rt::fatal(nullptr, "renderer: GX2SetBlendControlReg for target %u", t);
            r.cb_blend_control[t] = k.word(0, 4);
        } else if (name == "GX2SetBlendConstantColor") {
            for (int i = 0; i < 4; ++i) r.blend_constant[size_t(i)] = f2u(k.f[i]);
        } else if (name == "GX2SetBlendConstantColorReg") {
            for (uint32_t i = 0; i < 4; ++i) r.blend_constant[i] = k.word(0, 4 * i);
        } else if (name == "GX2SetTargetChannelMasks") {
            r.cb_target_mask = 0;
            for (uint32_t i = 0; i < 8; ++i) r.cb_target_mask |= (k.r[i] & 15) << (4 * i);
        } else if (name == "GX2SetAlphaTest") {
            r.sx_alpha_test_control = (k.r[1] & 7) | (k.r[0] & 1) << 3;
            r.sx_alpha_ref = f2u(k.f[0]);
        } else if (name == "GX2SetAlphaTestReg") {
            r.sx_alpha_test_control = k.word(0, 0), r.sx_alpha_ref = k.word(0, 4);
        } else if (name == "GX2SetPolygonControl") {
            // (front face, cull front, cull back, poly mode, front mode, back mode,
            //  offset front, offset back, | offset para): PA_SU_SC_MODE_CNTL
            r.pa_su_sc_mode_cntl = (k.r[1] & 1) | (k.r[2] & 1) << 1 | (k.r[0] & 1) << 2 | (k.r[3] & 3) << 3 | (k.r[4] & 7) << 5 |
                                   (k.r[5] & 7) << 8 | (k.r[6] & 1) << 11 | (k.r[7] & 1) << 12 | (k.stack[0] & 1) << 13;
        } else if (name == "GX2SetPolygonControlReg") {
            r.pa_su_sc_mode_cntl = k.word(0, 0);
        } else if (name == "GX2SetPolygonOffsetReg") {
            for (uint32_t i = 0; i < 5; ++i) r.poly_offset[i] = k.word(0, 4 * i);
        } else if (name == "GX2SetViewport") {
            for (int i = 0; i < 6; ++i) r.viewport[size_t(i)] = static_cast<float>(k.f[i]);
        } else if (name == "GX2SetScissor") {
            for (int i = 0; i < 4; ++i) r.scissor[size_t(i)] = k.r[i];
        } else if (name == "GX2SetRasterizerClipControl") {
            r.rasteriser = k.r[0] != 0;
            r.z_clip = k.r[1] != 0;
            if (!r.z_clip && !gpu.depth_clamp) note("GX2SetRasterizerClipControl without z clipping, which the GPU can't (depthClamp): clipped as usual");
        } else if (name == "GX2SetAlphaToMask") {
            r.alpha_to_mask = k.r[0] != 0;
        } else if (name == "GX2Invalidate") {
            invalidate(k.r[0], k.r[1], k.r[2]);
        } else if (name == "GX2SetShaderModeEx" || name == "GX2SetClearDepthStencil" ||
                   name == "GX2ExpandDepthBuffer" || name == "GX2ExpandAAColorBuffer") {
            // Nothing to carry out: the hardware's own bookkeeping.
        } else if (name.starts_with("GX2SetGeometry")) {
            // The geometry stage's resources: nothing reads them, as the game
            // has no geometry shader (setting one stops, above).
        } else {
            return false;
        }
        return true;
    }

    // ------------------------------------------------------------ shaders

    // A shader's module, by the key the build stored it under: found from
    // the structure the game passed and its program in memory.
    Module shader(const Words& copy, bool pixel) {
        if (copy.empty()) rt::fatal(nullptr, "renderer: a draw with no %s shader", pixel ? "pixel" : "vertex");
        const uint32_t size_at = pixel ? 0xA4 : 0xD0;
        const uint32_t size = copy[size_at / 4], program = copy[size_at / 4 + 1];
        uint64_t h = 0xCBF29CE484222325ull;
        for (uint32_t w : copy) h = (h ^ w) * 0x100000001B3ull;
        const auto ck = std::pair{h, program};
        if (auto it = module_of.find(ck); it != module_of.end()) return it->second;
        if (!size || !rt::mapped(program, size))
            rt::fatal(nullptr, "renderer: a %s shader whose program (%u bytes at %08X) isn't memory", pixel ? "pixel" : "vertex", size, program);
        const abi::Interface f = abi::interface_of(pixel, [&](size_t at) { return at / 4 < copy.size() ? copy[at / 4] : 0u; });
        const uint64_t key = abi::key(rt::guest_ptr(program), size, f);
        // (Read ahead by the pipeline store's worker if an earlier run drew with it.)
        std::string error;
        bool here = false;
        const auto t0 = std::chrono::steady_clock::now();
        const std::vector<uint32_t>* words = modules->get(key, error, &here);
        if (here) account.shader_ms += ms_since(t0), ++account.shaders;
        if (!words)
            rt::fatal(nullptr, "renderer: the game uses a %s shader the build didn't translate (%016llx)%s%s", pixel ? "pixel" : "vertex",
                      static_cast<unsigned long long>(key), error.empty() ? "" : ": ", error.c_str());
        return module_of[ck] = Module{key, words, f, pixel ? output_locations(*words) : 0};
    }

    // The pair's modules with their parameters linked: the pixel shader's
    // inputs at locations 0 up in its own order, the vertex shader's outputs
    // at the location of the input with the same semantic (or past them, if
    // nothing reads it). The translation puts both at semantic % 32, which
    // is past some GPUs' limits.
    static std::vector<uint32_t> relocate(const std::vector<uint32_t>& words, bool pixel, const std::array<uint32_t, 32>& to) {
        std::vector<uint32_t> w = words;
        std::set<uint32_t> inputs;  // a pixel shader's Input variables (its outputs keep their locations)
        if (pixel)
            for (size_t i = 5; i < w.size(); i += w[i] >> 16)
                if ((w[i] & 0xFFFF) == 59 && w[i + 3] == 1) inputs.insert(w[i + 2]);  // OpVariable, Input
        for (size_t i = 5; i < w.size(); i += std::max<uint32_t>(w[i] >> 16, 1)) {
            if ((w[i] & 0xFFFF) != 71 || (w[i] >> 16) != 4 || w[i + 2] != 30) continue;  // OpDecorate _ Location n
            if (pixel && !inputs.contains(w[i + 1])) continue;
            w[i + 3] = to[w[i + 3] & 31];
        }
        return w;
    }
    VkShaderModule make_module(const std::vector<uint32_t>& words) {
        VkShaderModuleCreateInfo ci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        ci.codeSize = words.size() * 4;
        ci.pCode = words.data();
        VkShaderModule m;
        check(vkCreateShaderModule(gpu.device, &ci, nullptr, &m), "vkCreateShaderModule");
        return m;
    }

    // ------------------------------------------------------------ pipelines

    // A ROP3 code as a Vulkan logic operation: the codes made of the source
    // (0xCC) and the destination (0xAA) alone. Nothing for one with the pattern.
    static std::optional<VkLogicOp> logic_op(uint32_t rop3) {
        switch (rop3) {
        case 0x00: return VK_LOGIC_OP_CLEAR;
        case 0x88: return VK_LOGIC_OP_AND;
        case 0x44: return VK_LOGIC_OP_AND_REVERSE;
        case 0xCC: return VK_LOGIC_OP_COPY;
        case 0x22: return VK_LOGIC_OP_AND_INVERTED;
        case 0xAA: return VK_LOGIC_OP_NO_OP;
        case 0x66: return VK_LOGIC_OP_XOR;
        case 0xEE: return VK_LOGIC_OP_OR;
        case 0x11: return VK_LOGIC_OP_NOR;
        case 0x99: return VK_LOGIC_OP_EQUIVALENT;
        case 0x55: return VK_LOGIC_OP_INVERT;
        case 0xDD: return VK_LOGIC_OP_OR_REVERSE;
        case 0x33: return VK_LOGIC_OP_COPY_INVERTED;
        case 0xBB: return VK_LOGIC_OP_OR_INVERTED;
        case 0x77: return VK_LOGIC_OP_NAND;
        case 0xFF: return VK_LOGIC_OP_SET;
        default: return std::nullopt;
        }
    }
    // Latte's blend factors (BLEND_*) and functions (COMB_*) as Vulkan's.
    static VkBlendFactor factor(uint32_t f) {
        static constexpr VkBlendFactor t[] = {
            VK_BLEND_FACTOR_ZERO, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_SRC_COLOR, VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR,
            VK_BLEND_FACTOR_SRC_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, VK_BLEND_FACTOR_DST_ALPHA,
            VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA, VK_BLEND_FACTOR_DST_COLOR, VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR,
            VK_BLEND_FACTOR_SRC_ALPHA_SATURATE, VK_BLEND_FACTOR_ZERO, VK_BLEND_FACTOR_ZERO, VK_BLEND_FACTOR_CONSTANT_COLOR,
            VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR, VK_BLEND_FACTOR_SRC1_COLOR, VK_BLEND_FACTOR_ONE_MINUS_SRC1_COLOR,
            VK_BLEND_FACTOR_SRC1_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA, VK_BLEND_FACTOR_CONSTANT_ALPHA,
            VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA};
        if (f >= std::size(t) || f == 11 || f == 12) rt::fatal(nullptr, "renderer: blend factor %u, which isn't one", f);
        return t[f];
    }
    static VkBlendOp blend_op(uint32_t f) {
        switch (f) {
        case 0: return VK_BLEND_OP_ADD;
        case 1: return VK_BLEND_OP_SUBTRACT;
        case 2: return VK_BLEND_OP_MIN;
        case 3: return VK_BLEND_OP_MAX;
        case 4: return VK_BLEND_OP_REVERSE_SUBTRACT;
        default: rt::fatal(nullptr, "renderer: blend function %u, which isn't one", f);
        }
    }

    // A pipeline's key (PipelineStore::Key): everything make_pipeline() makes
    // it from, so that the store's worker can make it again at the next start.
    // A change to the layout or the meaning: a new kPipelineKeyVersion.
    static constexpr uint32_t kPipelineKeyVersion = 1;
    enum KeyWord : size_t {
        kKeyVs = 0,             // the vertex shader's key (shader_abi::key), two words
        kKeyPs = 2,             // the pixel shader's, two words
        kKeyTopology = 4,       // the topology's class: 0 points, 1 lines, 2 triangles
        kKeyDepth = 5,          // the depth target's format (VK_FORMAT_UNDEFINED: none)
        kKeyStencil = 6,        // it has stencil
        kKeyLogic = 7,          // CB_COLOR_CONTROL's ROP3 code
        kKeyDepthClamp = 8,     // depth clamped
        kKeyAlphaToMask = 9,    // alpha to coverage
        kKeyPsInputs = 10,      // the pixel shader's inputs (shader_abi::Interface::inputs)
        kKeyPsSemantics = 11,   // and their semantics, four a word, eight words
        kKeyColour = 19,        // then each colour target's format, blending (bit 31: on) and write mask
    };
    PipelineStore::Key pipeline_key;  // (a draw's, reused: no allocation a draw)
    VkPipeline pipeline(const Module& vsm, const Module& psm, uint32_t topology_class, const std::vector<VkFormat>& colour,
                        const std::vector<uint32_t>& targets_used, VkFormat depth, bool stencil) {
        const Registers& r = st->reg;
        const bool writes_off = ((r.cb_color_control >> 4) & 7) == 1;  // SPECIAL_OP "disable": no colour writes
        PipelineStore::Key& key = pipeline_key;
        key.clear();
        auto put64 = [&](uint64_t v) { key.push_back(uint32_t(v)), key.push_back(uint32_t(v >> 32)); };
        put64(vsm.key), put64(psm.key);
        key.push_back(topology_class), key.push_back(uint32_t(depth)), key.push_back(stencil);
        key.push_back((r.cb_color_control >> 16) & 0xFF);  // the logic operation
        key.push_back(!r.z_clip && gpu.depth_clamp);
        key.push_back(r.alpha_to_mask);
        key.push_back(psm.interface.inputs);
        for (uint32_t i = 0; i < 32; i += 4)
            key.push_back(uint32_t(psm.interface.semantics[i]) | uint32_t(psm.interface.semantics[i + 1]) << 8 |
                          uint32_t(psm.interface.semantics[i + 2]) << 16 | uint32_t(psm.interface.semantics[i + 3]) << 24);
        for (size_t i = 0; i < colour.size(); ++i) {
            const uint32_t t = targets_used[i];
            const bool blend = (r.cb_color_control >> (8 + t)) & 1;
            key.push_back(uint32_t(colour[i]));
            key.push_back(blend ? r.cb_blend_control[t] | 1u << 31 : 0);
            key.push_back(writes_off ? 0 : (r.cb_target_mask >> (4 * t)) & 15);
        }
        return store->get(key);
    }

    // The pipeline for a key (pipeline()): on the drawing thread for a draw,
    // or on the store's worker (`ahead`) for a key an earlier run recorded.
    // VK_NULL_HANDLE: the driver couldn't make it (said, its shaders saved).
    VkPipeline make_pipeline(const PipelineStore::Key& key, bool ahead) {
        if (key.size() < kKeyColour || (key.size() - kKeyColour) % 3) rt::fatal(nullptr, "renderer: a pipeline key of %zu words", key.size());
        const uint64_t vs_key = key[kKeyVs] | uint64_t(key[kKeyVs + 1]) << 32, ps_key = key[kKeyPs] | uint64_t(key[kKeyPs + 1]) << 32;
        // The two shaders: read already, by the draw (shader()) or by the
        // worker ahead (a recorded key's shaders are expected: ShaderStore).
        std::string error;
        const std::vector<uint32_t>* vs_module = modules->get(vs_key, error);
        const std::vector<uint32_t>* ps_module = modules->get(ps_key, error);
        if (!vs_module || !ps_module) {
            if (!ahead) rt::fatal(nullptr, "renderer: a pipeline's shaders not read");
            return VK_NULL_HANDLE;  // (not in this build's shaders: a draw needing it stops in shader())
        }
        const uint32_t topology_class = key[kKeyTopology];
        const VkFormat depth = static_cast<VkFormat>(key[kKeyDepth]);
        const bool stencil = key[kKeyStencil] != 0;
        const size_t colours = (key.size() - kKeyColour) / 3;
        std::vector<VkFormat> colour(colours);
        for (size_t i = 0; i < colours; ++i) colour[i] = static_cast<VkFormat>(key[kKeyColour + 3 * i]);
        const uint32_t ps_inputs = std::min<uint32_t>(key[kKeyPsInputs], 32);
        std::array<uint8_t, 32> ps_semantics{};
        for (uint32_t i = 0; i < 32; ++i) ps_semantics[i] = static_cast<uint8_t>(key[kKeyPsSemantics + i / 4] >> (8 * (i % 4)));

        // Linked locations (relocate()).
        std::array<uint32_t, 32> ps_to{}, vs_to{};
        for (uint32_t i = 0; i < 32; ++i) ps_to[i] = vs_to[i] = 31;
        for (uint32_t i = 0; i < ps_inputs; ++i) {
            ps_to[ps_semantics[i] & 31u] = i;
        }
        uint32_t spare = ps_inputs;
        std::array<bool, 32> written{};  // the vertex shader's output locations
        {
            const std::vector<uint32_t>& w = *vs_module;
            for (size_t i = 5; i < w.size(); i += std::max<uint32_t>(w[i] >> 16, 1))
                if ((w[i] & 0xFFFF) == 71 && (w[i] >> 16) == 4 && w[i + 2] == 30) written[w[i + 3] & 31] = true;
        }
        for (uint32_t loc = 0; loc < 32; ++loc) {
            if (!written[loc]) continue;
            bool read = false;
            for (uint32_t i = 0; i < ps_inputs; ++i)
                if ((ps_semantics[i] & 31u) == loc) vs_to[loc] = i, read = true;
            if (!read) {
                if (spare >= 28) rt::fatal(nullptr, "renderer: a vertex shader with more parameters than the GPU's locations");
                vs_to[loc] = spare++;
            }
        }
        const std::vector<uint32_t> vs_words = relocate(*vs_module, false, vs_to), ps_words = relocate(*ps_module, true, ps_to);
        const VkShaderModule vs = make_module(vs_words), ps = make_module(ps_words);
        const VkPipelineShaderStageCreateInfo stages[2] = {
            {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_VERTEX_BIT, vs, "main", nullptr},
            {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_FRAGMENT_BIT, ps, "main", nullptr}};
        VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
        VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
        ia.topology = topology_class == 0 ? VK_PRIMITIVE_TOPOLOGY_POINT_LIST
                      : topology_class == 1 ? VK_PRIMITIVE_TOPOLOGY_LINE_LIST
                                            : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
        vp.viewportCount = vp.scissorCount = 1;
        VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
        rs.polygonMode = VK_POLYGON_MODE_FILL;
        rs.lineWidth = 1.0f;
        rs.depthClampEnable = key[kKeyDepthClamp] != 0;
        VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
        ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
        ms.alphaToCoverageEnable = key[kKeyAlphaToMask] != 0;  // with one sample, a threshold at half
        VkPipelineDepthStencilStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
        std::vector<VkPipelineColorBlendAttachmentState> att(colour.size());
        for (size_t i = 0; i < colour.size(); ++i) {
            const uint32_t b = key[kKeyColour + 3 * i + 1] & 0x7FFFFFFF;
            VkPipelineColorBlendAttachmentState& a = att[i];
            a.blendEnable = key[kKeyColour + 3 * i + 1] >> 31;
            if (a.blendEnable) {
                a.srcColorBlendFactor = factor(b & 31), a.colorBlendOp = blend_op((b >> 5) & 7), a.dstColorBlendFactor = factor((b >> 8) & 31);
                if ((b >> 29) & 1) {
                    a.srcAlphaBlendFactor = factor((b >> 16) & 31), a.alphaBlendOp = blend_op((b >> 21) & 7),
                    a.dstAlphaBlendFactor = factor((b >> 24) & 31);
                } else {
                    a.srcAlphaBlendFactor = a.srcColorBlendFactor, a.alphaBlendOp = a.colorBlendOp, a.dstAlphaBlendFactor = a.dstColorBlendFactor;
                }
            }
            a.colorWriteMask = key[kKeyColour + 3 * i + 2];
        }
        // The logic operation: CB_COLOR_CONTROL's ROP3 code (source 0xCC,
        // destination 0xAA), which Vulkan has for every code without the pattern.
        const uint32_t rop3 = key[kKeyLogic];
        const std::optional<VkLogicOp> logic = logic_op(rop3);
        if (!logic) rt::fatal(nullptr, "renderer: the logic operation %02X (ROP3 with a pattern), which Vulkan hasn't", rop3);
        const bool use_logic = *logic != VK_LOGIC_OP_COPY;
        if (use_logic && !gpu.logic_op) logic_op_missed = true;  // (said by the drawing thread: note_pipelines())
        if (!gpu.independent_blend)
            for (size_t i = 1; i < att.size(); ++i)
                if (std::memcmp(&att[i], &att[0], sizeof att[0]) != 0) {
                    blend_shared = true;
                    att[i] = att[0];
                }
        VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
        if (use_logic && gpu.logic_op) cb.logicOpEnable = VK_TRUE, cb.logicOp = *logic;  // blending is off where it applies
        cb.attachmentCount = static_cast<uint32_t>(att.size());
        cb.pAttachments = att.data();
        static constexpr VkDynamicState dyn[] = {
            VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_CULL_MODE, VK_DYNAMIC_STATE_FRONT_FACE,
            VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY, VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE, VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE,
            VK_DYNAMIC_STATE_DEPTH_COMPARE_OP, VK_DYNAMIC_STATE_DEPTH_BOUNDS_TEST_ENABLE, VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE,
            VK_DYNAMIC_STATE_STENCIL_OP, VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK, VK_DYNAMIC_STATE_STENCIL_WRITE_MASK,
            VK_DYNAMIC_STATE_STENCIL_REFERENCE, VK_DYNAMIC_STATE_BLEND_CONSTANTS, VK_DYNAMIC_STATE_DEPTH_BIAS,
            VK_DYNAMIC_STATE_DEPTH_BIAS_ENABLE, VK_DYNAMIC_STATE_RASTERIZER_DISCARD_ENABLE, VK_DYNAMIC_STATE_PRIMITIVE_RESTART_ENABLE,
            VK_DYNAMIC_STATE_LINE_WIDTH};
        VkPipelineDynamicStateCreateInfo dy{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
        dy.dynamicStateCount = static_cast<uint32_t>(std::size(dyn));
        dy.pDynamicStates = dyn;
        VkPipelineRenderingCreateInfo ri{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
        ri.colorAttachmentCount = static_cast<uint32_t>(colour.size());
        ri.pColorAttachmentFormats = colour.data();
        ri.depthAttachmentFormat = depth;
        ri.stencilAttachmentFormat = stencil ? depth : VK_FORMAT_UNDEFINED;
        VkGraphicsPipelineCreateInfo gp{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &ri};
        gp.stageCount = 2;
        gp.pStages = stages;
        gp.pVertexInputState = &vi;
        gp.pInputAssemblyState = &ia;
        gp.pViewportState = &vp;
        gp.pRasterizationState = &rs;
        gp.pMultisampleState = &ms;
        gp.pDepthStencilState = &ds;
        gp.pColorBlendState = &cb;
        gp.pDynamicState = &dy;
        gp.layout = layout_;
        VkPipeline p = VK_NULL_HANDLE;
        const auto t0 = std::chrono::steady_clock::now();
        const VkResult made_it = vkCreateGraphicsPipelines(gpu.device, cache, 1, &gp, nullptr, &p);
        if (!ahead) account.pipeline_ms += ms_since(t0), ++account.pipelines;
        vkDestroyShaderModule(gpu.device, vs, nullptr);
        vkDestroyShaderModule(gpu.device, ps, nullptr);
        if (made_it != VK_SUCCESS) {
            // The driver couldn't compile this pair (NVIDIA's compiler has
            // refused one the validator and lavapipe accept): said loudly,
            // with the two modules written beside the pipeline cache for a
            // look, and the draws that need it skipped rather than the game
            // stopped.
            p = VK_NULL_HANDLE;
            const std::filesystem::path dir = cache_file.parent_path();
            char stem_text[64];
            std::snprintf(stem_text, sizeof stem_text, "failed_%016llx_%016llx", static_cast<unsigned long long>(vs_key), static_cast<unsigned long long>(ps_key));
            const std::string stem = stem_text;
            auto write = [&](const std::vector<uint32_t>& w, const char* ext) {
                std::ofstream f(dir / (stem + ext), std::ios::binary);
                f.write(reinterpret_cast<const char*>(w.data()), static_cast<std::streamsize>(w.size() * 4));
            };
            write(vs_words, ".vs.spv");
            write(ps_words, ".ps.spv");
            rt::log("renderer: the GPU's driver couldn't make the pipeline for vertex shader %016llx and pixel shader %016llx "
                    "(VkResult %d): its draws are skipped; the shaders are in %s (send them with a bug report)",
                    static_cast<unsigned long long>(vs_key), static_cast<unsigned long long>(ps_key), static_cast<int>(made_it),
                    qilin::utf8_path(dir / (stem + ".*.spv")).c_str());
        }
        return p;
    }
    // make_pipeline()'s notes, from either thread, said here (on the drawing thread, once a frame).
    void note_pipelines() {
        if (logic_op_missed.load(std::memory_order_relaxed) && logic_op_missed.exchange(false))
            note("a logic operation other than copy, which the GPU hasn't: drawn as copy");
        if (blend_shared.load(std::memory_order_relaxed) && blend_shared.exchange(false))
            note("the GPU blends every colour target alike: the first target's blending used for all");
    }

    // ------------------------------------------------------------ draws

    // The stage's record (shader_abi.hpp): constants, uniform blocks, flags,
    // and a vertex shader's attributes.
    // What a stage's texture units hold, for its record.
    struct Units {
        uint32_t cubes = 0, volumes = 0, targets = 0;
    };
    // `roles` (with interpolation): the regions it read, the constant file's then each block's.
    VkDeviceAddress record(Stage& sg, bool pixel, const Units& units, int32_t* roles) {
        if (sg.consts_frame != frame || sg.consts_dirty) {
            const Upload u = upload(sizeof sg.consts);
            std::memcpy(u.p, sg.consts.data(), sizeof sg.consts);
            sg.consts_at = u.address, sg.consts_frame = frame, sg.consts_dirty = false;
            sg.consts_region = interpolating ? iframe().add(sg.consts.data(), sizeof sg.consts, u.p) : -1;
        }
        roles[0] = sg.consts_region;
        uint32_t inputs = 0;
        abi::Interface f;
        if (!pixel) {
            const Words& vs = st->vs.shader;
            f = abi::interface_of(false, [&](size_t at) { return at / 4 < vs.size() ? vs[at / 4] : 0u; });
            inputs = f.inputs;
        }
        const uint32_t n = abi::record_words(inputs);
        const Upload u = upload(4 * n);
        auto* w = reinterpret_cast<uint32_t*>(u.p);
        std::memset(w, 0, 4 * n);
        w[abi::kConstFile] = uint32_t(sg.consts_at), w[abi::kConstFile + 1] = uint32_t(sg.consts_at >> 32);
        w[abi::kCubes] = units.cubes;
        w[abi::kVolumes] = units.volumes;
        w[abi::kScale] = std::bit_cast<uint32_t>(draw_scale);
        w[abi::kScaledUnits] = units.targets;
        for (uint32_t b = 0; b < 16; ++b) {
            const auto [address, size] = sg.blocks[b];
            const VkDeviceAddress at = address && size ? guest_words(address, size) : zeros;
            if (interpolating && address && size)
                if (const auto it = word_regions.find({address, size}); it != word_regions.end()) roles[1 + b] = it->second;
            w[abi::kBanks + 2 * b] = uint32_t(at), w[abi::kBanks + 2 * b + 1] = uint32_t(at >> 32);
            w[abi::kBankSizes + b] = address && size ? std::max<uint32_t>((size + 15) / 16, 1) : 1;
        }
        if (logging) {  // the constant file's first four registers (the uniform-register mode's)
            char line[512];  // room for every %g at its longest
            const auto c = [&](uint32_t i) { return double(std::bit_cast<float>(sg.consts[i])); };
            std::snprintf(line, sizeof line, "    %s C0 %g %g %g %g | C1 %g %g %g %g | C2 %g %g %g %g | C3 %g %g %g %g\n", pixel ? "ps" : "vs", c(0), c(1),
                          c(2), c(3), c(4), c(5), c(6), c(7), c(8), c(9), c(10), c(11), c(12), c(13), c(14), c(15));
            draw_log += line;
        }
        if (logging)
            for (uint32_t b = 0; b < 16; ++b)
                if (sg.blocks[b].first) {
                    char line[160];
                    const uint32_t at = sg.blocks[b].first;
                    std::snprintf(line, sizeof line, "    %s bank %u: %08X size %u | %08X %08X %08X %08X\n", pixel ? "ps" : "vs", b, at, sg.blocks[b].second,
                                  rt::peek32(at), rt::peek32(at + 4), rt::peek32(at + 8), rt::peek32(at + 12));
                    draw_log += line;
                }
        const Registers& r = st->reg;
        if (pixel) {
            // The bloom's composite, scaled by the settings' bloom: a "screen"
            // blend onto the picture (source times one minus the destination,
            // plus the destination: blend control 0x..09 0x..01, add), as
            // this game puts its bloom on (seen in a frame dump of the title).
            const uint32_t b0 = r.cb_blend_control[0];
            const bool screen = ((r.cb_color_control >> 8) & 1) && (b0 & 31) == 9 && ((b0 >> 5) & 7) == 0 && ((b0 >> 8) & 31) == 1;
            w[abi::kColourScale] = std::bit_cast<uint32_t>(screen ? options.bloom : 1.0f);
            // The ambient occlusion is off (the owner's call, 2026-11-24): it
            // left a dark rim on the ground round Link. The game's SSAO pass
            // (this pixel shader) ends with 1 - clamp((sum - 0.5) * C1.y), so
            // with C1.y 0, in its own copy of the constants, it writes 1 (nothing
            // occluded) into the red of F4308800; the sun's shadow, in the green,
            // is the next draw's.
            constexpr uint64_t kOcclusionPs = 0xc65414e63de7f95cull;
            if (draw_ps == kOcclusionPs) {
                const Upload c = upload(sizeof sg.consts);
                std::array<uint32_t, 1024> off = sg.consts;
                off[5] = 0;  // C1.y: 0.0f
                std::memcpy(c.p, off.data(), sizeof off);
                w[abi::kConstFile] = uint32_t(c.address), w[abi::kConstFile + 1] = uint32_t(c.address >> 32);
                roles[0] = interpolating ? iframe().add(off.data(), sizeof off, c.p) : -1;
            }
            w[abi::kFlags] = (r.sx_alpha_test_control & 7) | ((r.sx_alpha_test_control >> 3) & 1 ? abi::kFlagAlphaTest : 0);
            w[abi::kAlphaRef] = r.sx_alpha_ref;
            return u.address;
        }
        w[abi::kFlags] = 0;  // clip-space z from -w to w (the game doesn't import GX2's half-z setting)
        w[abi::kPointSize] = std::bit_cast<uint32_t>(std::min(r.point_size * draw_scale, gpu.large_points ? gpu.max_point_size : 1.0f));
        // Each input register's attribute: the fetch shader's stream with its semantic.
        if (st->fetch.empty()) rt::fatal(nullptr, "renderer: a draw with no fetch shader");
        // The streams GX2InitFetchShaderEx was given, as recorded with the draw's
        // GX2SetFetchShader; else the game wrote the fetch shader's microcode itself.
        const Words* streams = &st->fetch_streams;
        if (streams->empty()) {
            const uint32_t program = st->fetch[0xC / 4], size = st->fetch[0x8 / 4];
            if (!size || !rt::mapped(program, size)) rt::fatal(nullptr, "renderer: a fetch shader whose program (%u bytes at %08X) isn't memory", size, program);
            const uint8_t* p = rt::guest_ptr(program);
            uint64_t h = 0xCBF29CE484222325ull;
            for (uint32_t i = 0; i < size; ++i) h = (h ^ p[i]) * 0x100000001B3ull;
            auto it = microcode_streams.find({program, h});
            if (it == microcode_streams.end()) it = microcode_streams.emplace(std::pair{program, h}, fetch_microcode(st->fetch)).first;
            streams = &it->second;
        }
        auto be = [&](size_t at) { return (*streams)[at / 4]; };
        for (uint32_t i = 0; i < inputs; ++i) {
            uint32_t* e = w + abi::kAttribs + abi::kAttribWords * i;
            // No stream: not a type, so zeros, read from the zero buffer (the shader reads its address regardless).
            e[0] = uint32_t(zeros), e[1] = uint32_t(zeros >> 32), e[5] = 0x3F;
            // GX2AttribStream: location, buffer, offset, format, type, divisor, mask, endian swap.
            for (size_t s = 0; s + 0x20 <= streams->size() * 4; s += 0x20) {
                if (be(s) != f.semantics[i]) continue;
                const uint32_t buffer = be(s + 4);
                if (buffer >= 16) rt::fatal(nullptr, "renderer: an attribute stream from buffer %u", buffer);
                const State::Attrib& a = st->attribs[buffer];
                if (!a.address || !a.size) rt::fatal(nullptr, "renderer: a draw reading attribute buffer %u, which isn't set", buffer);
                const VkDeviceAddress at = guest_bytes(a.address, a.size);
                e[0] = uint32_t(at), e[1] = uint32_t(at >> 32), e[2] = a.size, e[3] = a.stride, e[4] = be(s + 8);
                e[5] = be(s + 0xC), e[6] = be(s + 0x18), e[7] = be(s + 0x1C);
                e[8] = be(s + 0x10) == 1 ? std::max<uint32_t>(be(s + 0x14), 1) : 0;
                if (logging) {
                    char line[512];  // room for every %.0f at its longest (a float to 3.4e38)
                    const uint32_t first = a.address + e[4];
                    std::snprintf(line, sizeof line, "    R%u sem %u: buf %u %08X size %u stride %u off %u fmt %03X mask %08X endian %u div %u | %08X %08X %08X %08X\n",
                                  i + 1, f.semantics[i], buffer, a.address, a.size, a.stride, e[4], e[5], e[6], e[7], e[8], rt::peek32(first),
                                  rt::peek32(first + 4), rt::peek32(first + 8), rt::peek32(first + 12));
                    draw_log += line;
                    if (e[5] == 0x811 && a.stride >= 12) {  // three floats: their range over the buffer, and any not finite
                        float lo[3] = {1e30f, 1e30f, 1e30f}, hi[3] = {-1e30f, -1e30f, -1e30f};
                        uint32_t bad = 0, nv = 0;
                        for (uint32_t off = e[4]; off + 12 <= a.size; off += a.stride, ++nv)
                            for (int k = 0; k < 3; ++k) {
                                const float v = std::bit_cast<float>(rt::peek32(a.address + off + 4 * k));
                                if (!std::isfinite(v)) { ++bad; continue; }
                                lo[k] = std::min(lo[k], v), hi[k] = std::max(hi[k], v);
                            }
                        std::snprintf(line, sizeof line, "      %u vertices: x %.0f..%.0f y %.0f..%.0f z %.0f..%.0f, %u not finite\n", nv, lo[0], hi[0],
                                      lo[1], hi[1], lo[2], hi[2], bad);
                        draw_log += line;
                        if (nv <= 40 && e[4] == 0)  // every vertex of a small mesh
                            for (uint32_t off = 0; off + 12 <= a.size; off += a.stride) {
                                std::snprintf(line, sizeof line, "        %.1f %.1f %.1f\n", std::bit_cast<float>(rt::peek32(a.address + off)),
                                              std::bit_cast<float>(rt::peek32(a.address + off + 4)), std::bit_cast<float>(rt::peek32(a.address + off + 8)));
                                draw_log += line;
                            }
                    }
                }
                break;
            }
        }
        return u.address;
    }

    // A fetch shader the game made itself (Latte microcode, not through
    // GX2InitFetchShaderEx): its VTX clauses' semantic fetches, as
    // GX2AttribStreams (eight words each, as GX2SetFetchShader's are recorded).
    // From AMD's R700 instruction set (chapter 10): CF words of 8 bytes, VTX
    // clauses of 16-byte fetches, RETURN at the end; vertex buffers are
    // fetch resources 160 up; an instanced stream's index comes from R0.y
    // or R0.z (GX2's two divisors) or R0.w (the instance itself).
    Words fetch_microcode(const Words& fs) {
        const uint32_t size = fs[0x8 / 4], program = fs[0xC / 4];
        if (!size || !rt::mapped(program, size)) rt::fatal(nullptr, "renderer: a fetch shader whose program (%u bytes at %08X) isn't memory", size, program);
        const uint8_t* p = rt::guest_ptr(program);
        auto le = [&](uint32_t at) {
            if (at + 4 > size) rt::fatal(nullptr, "renderer: a fetch shader read past its end (%u of %u)", at, size);
            return uint32_t(p[at]) | uint32_t(p[at + 1]) << 8 | uint32_t(p[at + 2]) << 16 | uint32_t(p[at + 3]) << 24;
        };
        // Latte's FMT_* to GX2AttribType.
        auto type_of = [](uint32_t fmt) -> int {
            switch (fmt) {
            case 0x01: return 0x00; case 0x02: return 0x01; case 0x05: return 0x02; case 0x06: return 0x03;
            case 0x07: return 0x04; case 0x0D: return 0x05; case 0x0E: return 0x06; case 0x0F: return 0x07;
            case 0x10: return 0x08; case 0x16: return 0x09; case 0x1A: return 0x0A; case 0x19: return 0x0B;
            case 0x1D: return 0x0C; case 0x1E: return 0x0D; case 0x1F: return 0x0E; case 0x20: return 0x0F;
            case 0x2F: return 0x10; case 0x30: return 0x11; case 0x22: return 0x12; case 0x23: return 0x13;
            default: return -1;
            }
        };
        Words out;
        auto put = [&](uint32_t v) { out.push_back(v); };
        for (uint32_t cf = 0;; cf += 8) {
            const uint32_t w0 = le(cf), w1 = le(cf + 4);
            const uint32_t inst = (w1 >> 23) & 0x7F;
            if (inst == 20) break;  // RETURN
            if (inst == 0) continue;  // NOP
            if (inst != 2 && inst != 3) rt::fatal(nullptr, "renderer: a fetch shader with CF instruction %u", inst);
            const uint32_t addr = (w0 & 0x3FFFFF) * 8, count = (((w1 >> 10) & 7) | ((w1 >> 19) & 1) << 3) + 1;
            for (uint32_t i = 0; i < count; ++i) {
                const uint32_t at = addr + 16 * i, v0 = le(at), v1 = le(at + 4), v2 = le(at + 8);
                if ((v0 & 31) != 1) rt::fatal(nullptr, "renderer: a fetch shader's fetch %u isn't by semantic (VTX instruction %u)", i, v0 & 31);
                const uint32_t buffer = (v0 >> 8) & 0xFF, src_sel = (v0 >> 24) & 3, fetch_type = (v0 >> 5) & 3;
                if (buffer < 160 || buffer >= 176) rt::fatal(nullptr, "renderer: a fetch shader reading resource %u", buffer);
                const int type = type_of((v1 >> 22) & 63);
                if (type < 0) rt::fatal(nullptr, "renderer: a fetch shader with data format %u", (v1 >> 22) & 63);
                const uint32_t num = (v1 >> 28) & 3;
                const uint32_t format = uint32_t(type) | (num == 1 ? 0x100u : 0) | ((v1 >> 30) & 1 ? 0x200u : 0) | (num == 2 ? 0x800u : 0);
                uint32_t mask = 0;
                for (uint32_t c = 0; c < 4; ++c) {
                    const uint32_t sel = (v1 >> (9 + 3 * c)) & 7;
                    mask |= (sel == 7 ? 4 : sel) << (24 - 8 * c);
                }
                uint32_t divisor = 0;
                if (fetch_type == 1 || src_sel != 0) divisor = src_sel == 1 ? std::max<uint32_t>(fs[0x18 / 4], 1) : src_sel == 2 ? std::max<uint32_t>(fs[0x1C / 4], 1) : 1;
                put(v1 & 0xFF);         // location: the semantic
                put(buffer - 160);
                put(v2 & 0xFFFF);       // offset
                put(format);
                put(divisor ? 1 : 0);   // per vertex or per instance
                put(divisor);
                put(mask);
                put((v2 >> 16) & 3);    // endian swap
            }
        }
        if (out.empty()) rt::fatal(nullptr, "renderer: a fetch shader with no fetches");
        return out;
    }

    // ------------------------------------------------------------ textures

    static uint64_t hash_spans(const std::vector<std::pair<uint32_t, uint32_t>>& spans) {
        uint64_t h = 0x9E3779B97F4A7C15ull;
        for (const auto& [at, n] : spans) {
            if (!rt::mapped(at, n)) return 0;
            const uint8_t* p = rt::guest_ptr(at);
            size_t i = 0;
            for (; i + 8 <= n; i += 8) {
                uint64_t v;
                std::memcpy(&v, p + i, 8);
                h = (h ^ v) * 0x100000001B3ull;
                h ^= h >> 29;
            }
            for (; i < n; ++i) h = (h ^ p[i]) * 0x100000001B3ull;
        }
        return h;
    }
    static const uint8_t* guest_range(uint32_t address, uint32_t size) {
        return rt::mapped(address, size) ? rt::guest_ptr(address) : nullptr;
    }
    // A GX2Texture's view: its surface uploaded (once), its first level and
    // slice, its component select. Cubes, arrays and volumes are seen as 2D
    // (their first slice) until the shaders know their samplers' types.
    static texture::Surface texture_surface(const uint32_t* t) {  // a GX2Surface's words
        texture::Surface s;
        s.dim = t[0x00 / 4], s.width = std::max<uint32_t>(t[0x04 / 4], 1), s.height = std::max<uint32_t>(t[0x08 / 4], 1);
        s.depth = std::max<uint32_t>(t[0x0C / 4], 1), s.levels = std::clamp<uint32_t>(t[0x10 / 4], 1, 14), s.format = t[0x14 / 4];
        s.image = t[0x24 / 4], s.mipmaps = t[0x2C / 4], s.tile = t[0x30 / 4], s.swizzle = t[0x34 / 4], s.pitch = t[0x3C / 4];
        for (uint32_t i = 0; i < 13; ++i) s.mip_offsets[i] = t[0x40 / 4 + i];
        return s;
    }
    VkImageView texture_view(const Words& t, VkFormat* format = nullptr) {
        const texture::Surface s = texture_surface(t.data());
        if (s.dim == 2) note("volume textures: sampled at the nearest slice (no blending between slices)");
        const std::vector<uint32_t> key(t.begin(), t.begin() + 0x74 / 4);  // the surface as described
        auto it = textures_.find(key);
        if (it != textures_.end() && it->second.stale) {
            if (rewatch) {
                rewatch = false;
                note_writes();
            }
            // Invalidated: read again only if its memory changed. With the
            // host tracking writes, a texture nothing was written under is
            // the same without hashing it (the game invalidates whole ranges
            // of memory every frame, and hashing every texture each time was
            // a third of the renderer's time).
            if (watching_writes && !it->second.changed) {
                it->second.stale = false;
            } else if (hash_spans(it->second.spans) == it->second.hash) {
                it->second.stale = false;
                it->second.changed = false;
            } else {
                retired[frame % kSlots].keyed.emplace_back(it->first, std::move(it->second));
                textures_.erase(it);
                ++textures_version;
                it = textures_.end();
            }
        }
        if (it == textures_.end()) {
            // QILIN_DECODE_BC=1: decode BC textures on the CPU even where the GPU has them (for testing that path).
            static const bool force_decode = [] {
                const char* e = std::getenv("QILIN_DECODE_BC");
                return e && *e == '1';
            }();
            const auto f = texture::format_of(s.format, gpu.bc_textures && !force_decode);
            if (!f) rt::fatal(nullptr, "renderer: a texture of GX2 format %03X, which isn't handled yet", s.format);
            if (f->decode) note("BC textures decoded on the CPU (the GPU has no textureCompressionBC)");
            const auto t0 = std::chrono::steady_clock::now();
            Texture x;
            x.format = f->vk;
            x.levels = s.levels;
            x.layers = s.dim == 1 ? 1 : s.depth;
            VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
            ici.imageType = VK_IMAGE_TYPE_2D;
            ici.format = f->vk;
            ici.extent = {s.width, s.height, 1};
            ici.mipLevels = x.levels;
            ici.arrayLayers = x.layers;
            ici.samples = VK_SAMPLE_COUNT_1_BIT;
            ici.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
            if (vkCreateImage(gpu.device, &ici, nullptr, &x.image) != VK_SUCCESS)
                rt::fatal(nullptr, "renderer: can't make a %ux%u texture of GX2 format %03X", s.width, s.height, s.format);
            x.memory = texture_memory(x.image);
            end_pass();
            layout(x.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            x.start = s.image, x.end = s.image;
            for (uint32_t l = 0; l < x.levels; ++l) {
                std::string error;
                // A volume's levels shrink in depth too; arrays and cubes keep their slices (as layers here).
                auto level = texture::read_level(s, l, *f, guest_range, error);
                if (!level)
                    rt::fatal(nullptr, "renderer: a %ux%u texture (GX2 format %03X, tile mode %u) at %08X, level %u: %s", s.width, s.height,
                              s.format, s.tile, s.image, l, error.c_str());
                const Upload u = upload(level->bytes.size(), 16);
                std::memcpy(u.p, level->bytes.data(), level->bytes.size());
                VkBufferImageCopy region{};
                region.bufferOffset = u.offset;
                region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, l, 0, std::min(level->slices, x.layers)};
                region.imageExtent = {level->width, level->height, 1};
                vkCmdCopyBufferToImage(cmd, u.buffer, x.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
                const uint32_t from = l == 0 ? s.image : l == 1 ? s.mipmaps : s.mipmaps + s.mip_offsets[l - 1];
                x.start = std::min(x.start, from), x.end = std::max<uint32_t>(x.end, from + level->span);
                x.spans.push_back({from, level->span});
            }
            layout(x.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL);
            barrier();
            x.hash = hash_spans(x.spans);
            it = textures_.emplace(key, std::move(x)).first;
            ++textures_version;
            ++texture_loads;
            account.texture_ms += ms_since(t0), ++account.textures;
        }
        Texture& x = it->second;
        if (format) *format = x.format;
        const uint32_t first = std::min(t[0x74 / 4], x.levels - 1);
        const uint32_t mips = std::clamp<uint32_t>(t[0x78 / 4], 1, x.levels - first);
        const uint32_t slice = std::min(t[0x7C / 4], x.layers - 1), select = t[0x84 / 4];
        const uint32_t slices = std::clamp<uint32_t>(t[0x80 / 4], 1, x.layers - slice);
        const auto vk = std::tuple{first, mips, slice | slices << 16, select};
        if (auto v = x.views.find(vk); v != x.views.end()) return v->second;
        auto swz = [](uint32_t c) {
            switch (c & 7) {
            case 0: return VK_COMPONENT_SWIZZLE_R;
            case 1: return VK_COMPONENT_SWIZZLE_G;
            case 2: return VK_COMPONENT_SWIZZLE_B;
            case 3: return VK_COMPONENT_SWIZZLE_A;
            case 4: return VK_COMPONENT_SWIZZLE_ZERO;
            default: return VK_COMPONENT_SWIZZLE_ONE;
            }
        };
        VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vci.image = x.image;
        vci.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
        vci.format = x.format;
        vci.components = {swz(select >> 24), swz(select >> 16), swz(select >> 8), swz(select)};
        vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, first, mips, slice, slices};
        VkImageView v;
        check(vkCreateImageView(gpu.device, &vci, nullptr, &v), "vkCreateImageView");
        return x.views[vk] = v;
    }
    // The pages written since the frame before (rt::take_written_pages):
    // each texture over one is marked changed, until it's hashed again.
    std::vector<uint32_t> written_pages;
    bool watching_writes = false;
    void note_writes() {
        // Only the textures' own memory (the query's time goes by the range
        // asked about): their spans, page-aligned, sorted and merged where
        // they're close.
        written_ranges.clear();
        for (const auto& [key, x] : textures_)
            for (const auto& [at, n] : x.spans)
                if (n) written_ranges.push_back({at & ~4095u, uint32_t(std::min<uint64_t>((uint64_t(at) + n + 4095) & ~uint64_t{4095}, 0xFFFFF000u))});
        std::sort(written_ranges.begin(), written_ranges.end());
        size_t merged = 0;
        for (const auto& r : written_ranges) {
            if (merged && r.first <= written_ranges[merged - 1].second + 0x10000) written_ranges[merged - 1].second = std::max(written_ranges[merged - 1].second, r.second);
            else written_ranges[merged++] = r;
        }
        written_ranges.resize(merged);
        written_pages.clear();
        watching_writes = true;
        for (const auto& [lo, hi] : written_ranges) {
            if (!rt::take_written_pages(range_pages, lo, hi)) {
                watching_writes = false;
                return;
            }
            written_pages.insert(written_pages.end(), range_pages.begin(), range_pages.end());
        }
        if (written_pages.empty()) return;
        std::sort(written_pages.begin(), written_pages.end());
        for (auto& [key, x] : textures_) {
            if (x.changed) continue;
            for (const auto& [at, n] : x.spans) {
                const auto w = std::lower_bound(written_pages.begin(), written_pages.end(), at & ~4095u);
                if (w != written_pages.end() && uint64_t(*w) < uint64_t(at) + n) {
                    x.changed = true;
                    break;
                }
            }
        }
    }
    std::vector<std::pair<uint32_t, uint32_t>> written_ranges;
    std::vector<uint32_t> range_pages;

    // GX2Invalidate(mode, address, size): textures over memory the CPU wrote are read again.
    void invalidate(uint32_t mode, uint32_t address, uint32_t size) {
        if (!(mode & 2)) return;  // GX2_INVALIDATE_MODE_TEXTURE
        const uint64_t end = uint64_t(address) + size;
        for (auto it = textures_.begin(); it != textures_.end();) {
            if (it->second.start < end && it->second.end > address) it->second.stale = true;
            ++it;
        }
    }
    void destroy(Texture& x) {
        for (auto& [k, v] : x.views) vkDestroyImageView(gpu.device, v, nullptr);
        vkDestroyImage(gpu.device, x.image, nullptr);
        release(x.memory);
    }

    // A GX2Sampler (SQ_TEX_SAMPLER_WORD0-2, gx2.cpp has the fields) as Vulkan's,
    // with its unit's border colour (used when its border is "from the register")
    // and the format sampled through it (a custom border colour needs it).
    // `compressed`: the texture is one of the game's BC ones, which the
    // settings' texture LOD bias applies to.
    VkSampler sampler_of(const Words& w, bool compare, const std::array<float, 4>& colour, VkFormat format, bool compressed = false) {
        if (w.empty()) return compare ? compare_sampler : sampler;
        const uint32_t border = (w[0] >> 22) & 3;
        const bool custom = border == 3 && gpu.custom_border;
        const float lod_bias = compressed ? options.lod_bias : 0.0f;
        std::array<uint32_t, 10> key{w[0], w[1], compare ? w[2] | 0x80000000u : w[2] & 0x7FFFFFFFu, 0, 0, 0, 0, 0, options.anisotropy,
                                     std::bit_cast<uint32_t>(lod_bias)};
        if (custom) {
            for (int i = 0; i < 4; ++i) key[size_t(3 + i)] = std::bit_cast<uint32_t>(colour[size_t(i)]);
            key[7] = uint32_t(format);
        }
        if (auto it = samplers_.find(key); it != samplers_.end()) return it->second;
        const uint32_t w0 = w[0], w1 = w[1];
        auto address = [&](uint32_t m) {
            switch (m & 7) {
            case 0: return VK_SAMPLER_ADDRESS_MODE_REPEAT;
            case 1: return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
            case 2: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
            case 3: return gpu.mirror_clamp ? VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE : VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
            default: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;  // the half-border and border modes
            }
        };
        VkSamplerCreateInfo sci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
        sci.addressModeU = address(w0), sci.addressModeV = address(w0 >> 3), sci.addressModeW = address(w0 >> 6);
        sci.magFilter = ((w0 >> 9) & 7) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
        sci.minFilter = ((w0 >> 12) & 7) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
        const uint32_t mip = (w0 >> 17) & 3;
        sci.mipmapMode = mip == 2 ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
        sci.minLod = float(w1 & 0x3FF) / 64.0f;
        sci.maxLod = mip == 0 ? sci.minLod + 0.25f : float((w1 >> 10) & 0x3FF) / 64.0f;
        sci.mipLodBias = std::clamp(float(int32_t(w1) >> 20) / 64.0f + lod_bias, -gpu.properties.limits.maxSamplerLodBias,
                                    gpu.properties.limits.maxSamplerLodBias);
        // The game's own, or more where the settings ask (anisotropy's least).
        uint32_t aniso = (w0 >> 19) & 7;
        for (uint32_t want = options.anisotropy, log2 = 0; want > 1; want >>= 1) aniso = std::max(aniso, ++log2);
        if (aniso && gpu.max_anisotropy > 1.0f) {
            sci.anisotropyEnable = VK_TRUE;
            sci.maxAnisotropy = std::min(float(1u << aniso), gpu.max_anisotropy);
        }
        sci.borderColor = border == 1 ? VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK
                          : border == 2 ? VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE
                                        : VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
        VkSamplerCustomBorderColorCreateInfoEXT cbi{VK_STRUCTURE_TYPE_SAMPLER_CUSTOM_BORDER_COLOR_CREATE_INFO_EXT};
        if (custom) {
            for (int i = 0; i < 4; ++i) cbi.customBorderColor.float32[i] = colour[size_t(i)];
            cbi.format = format;
            sci.borderColor = VK_BORDER_COLOR_FLOAT_CUSTOM_EXT;
            sci.pNext = &cbi;
        } else if (border == 3) {
            // The nearest of Vulkan's three: by alpha, then by brightness.
            const float lum = (colour[0] + colour[1] + colour[2]) / 3.0f;
            sci.borderColor = colour[3] < 0.5f ? VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK
                              : lum < 0.5f     ? VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK
                                               : VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE;
            note("a sampler's border colour from its register, which the GPU can't (VK_EXT_custom_border_color): the nearest of Vulkan's three");
        }
        if (compare) {
            sci.compareEnable = VK_TRUE;
            sci.compareOp = static_cast<VkCompareOp>((w0 >> 26) & 7);
        }
        VkSampler v;
        check(vkCreateSampler(gpu.device, &sci, nullptr, &v), "vkCreateSampler");
        return samplers_[key] = v;
    }

    // One stage's textures and samplers, written to a new descriptor set.
    // Counters for the texture set cache (Stage::last_set): the stages'
    // units set, the render targets made or dropped, the textures read or dropped.
    uint64_t units_versions = 0, targets_version = 0, textures_version = 0;

    VkDescriptorSet textures(Stage& sg, Units& units) {
        // The same units as the stage's last draw, nothing they're made of changed: its set.
        auto& c = sg.last_set;
        if (!logging && c.version == sg.units_version && c.frame == frame && c.targets == targets_version && c.textures == textures_version &&
            c.scale == draw_scale) {
            units = {c.cubes, c.volumes, c.scaled};
            return c.set;
        }
        const VkDescriptorSet set = make_textures(sg, units);
        c = {sg.units_version, frame, targets_version, textures_version, draw_scale, set, units.cubes, units.volumes, units.targets};
        return set;
    }
    VkDescriptorSet make_textures(Stage& sg, Units& units) {
        units = {};
        uint32_t& cubes = units.cubes;
        uint32_t& volumes = units.volumes;
        std::array<VkDescriptorImageInfo, 32> info{};
        std::array<VkWriteDescriptorSet, 32> writes{};
        for (uint32_t i = 0; i < 16; ++i) {
            VkImageView colour = dummy_view, depth = dummy_depth_view;
            VkFormat colour_format = VK_FORMAT_R8G8B8A8_UNORM, depth_format = VK_FORMAT_D32_SFLOAT;
            const Words& t = sg.textures[i];
            if (!t.empty()) {
                // A texture over one of the game's colour or depth buffers is that image.
                const Surface s = surface_of(t.data());
                const uint32_t first = t[0x74 / 4], mips = std::max<uint32_t>(t[0x78 / 4], 1);
                const uint32_t slice = t[0x7C / 4], slices = std::max<uint32_t>(t[0x80 / 4], 1);
                if (s.dim == 3) cubes |= 1u << i;
                if (s.dim == 2) volumes |= 1u << i;
                bool found = false;
                for (auto& [key, target] : targets) {
                    if (target.address != s.image || target.width != s.width || target.height != s.height) continue;
                    if (first + mips > target.levels || slice >= target.layers) continue;
                    const VkImageAspectFlags aspect = target.aspect & ~VkImageAspectFlags(VK_IMAGE_ASPECT_STENCIL_BIT);
                    const VkImageView v = view(target, first, mips, slice, std::min(slices, target.layers - slice), aspect, true);
                    if (std::fabs(target.factor - draw_scale) < 1e-4f) units.targets |= 1u << i;  // drawn at this draw's scale
                    if (target.aspect == VK_IMAGE_ASPECT_COLOR_BIT) colour = v, colour_format = target.format.vk;
                    else colour = depth = v, colour_format = depth_format = target.format.vk;
                    found = true;
                    break;
                }
                if (!found) colour = texture_view(t, &colour_format);
                if (logging) {
                    char line[160];
                    std::snprintf(line, sizeof line, "    tex%u %08X %ux%u fmt %03X tile %u%s\n", i, s.image, s.width, s.height, s.format, t[0x30 / 4],
                                  found ? " (a render target)" : "");
                    draw_log += line;
                }
            }
            const uint32_t fmt = t.empty() ? 0 : t[0x14 / 4] & 0x3F;
            const bool compressed = fmt >= 0x31 && fmt <= 0x35;  // BC1-5
            info[i] = {sampler_of(sg.samplers[i], false, sg.borders[i], colour_format, compressed), colour, VK_IMAGE_LAYOUT_GENERAL};
            info[16 + i] = {sampler_of(sg.samplers[i], true, sg.borders[i], depth_format), depth, VK_IMAGE_LAYOUT_GENERAL};
        }
        // The same textures and samplers as an earlier draw this frame: its set.
        std::array<uint64_t, 64> key{};
        for (uint32_t i = 0; i < 32; ++i)
            key[2 * i] = reinterpret_cast<uint64_t>(info[i].sampler), key[2 * i + 1] = reinterpret_cast<uint64_t>(info[i].imageView);
        if (auto it = sets_this_frame.find(key); it != sets_this_frame.end()) return it->second;
        VkDescriptorSet set;
        VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        ai.descriptorPool = slot->descriptors;
        ai.descriptorSetCount = 1;
        ai.pSetLayouts = &set_layout;
        if (vkAllocateDescriptorSets(gpu.device, &ai, &set) != VK_SUCCESS) rt::fatal(nullptr, "renderer: out of descriptor sets this frame");
        sets_this_frame.emplace(key, set);
        for (uint32_t i = 0; i < 32; ++i) {
            VkWriteDescriptorSet& w = writes[i];
            w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
            w.dstSet = set;
            w.dstBinding = i < 16 ? abi::kBindingTexture + i : abi::kBindingDepthTexture + (i - 16);
            w.descriptorCount = 1;
            w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            w.pImageInfo = &info[i];
        }
        vkUpdateDescriptorSets(gpu.device, 32, writes.data(), 0, nullptr);
        return set;
    }

    static VkCompareOp compare(uint32_t f) { return static_cast<VkCompareOp>(f & 7); }  // Latte's order is Vulkan's
    static VkStencilOp stencil_op(uint32_t f) {
        static constexpr VkStencilOp t[8] = {VK_STENCIL_OP_KEEP, VK_STENCIL_OP_ZERO, VK_STENCIL_OP_REPLACE, VK_STENCIL_OP_INCREMENT_AND_CLAMP,
                                             VK_STENCIL_OP_DECREMENT_AND_CLAMP, VK_STENCIL_OP_INVERT, VK_STENCIL_OP_INCREMENT_AND_WRAP,
                                             VK_STENCIL_OP_DECREMENT_AND_WRAP};
        return t[f & 7];
    }

    // GX2DrawEx(mode, count, base vertex, instances) and
    // GX2DrawIndexedEx(mode, count, index type, indices, base vertex, instances).
    // QILIN_RENDER_TIMES=1: where the renderer's time goes, a frame's
    // average by phase, logged every 300 frames.
    const bool timing = [] {
        const char* e = std::getenv("QILIN_RENDER_TIMES");
        return e && *e && *e != '0';
    }();
    enum Phase { kSetUp, kTextures, kRecords, kBegin, kState, kDraw, kOther, kLoop, kSubmit, kPhases };
    double phase_ms[kPhases] = {};
    uint64_t phase_frames = 0;
    std::chrono::steady_clock::time_point mark{};
    void lap(Phase p) {
        if (!timing) return;
        const auto now = std::chrono::steady_clock::now();
        phase_ms[p] += std::chrono::duration<double, std::milli>(now - mark).count();
        mark = now;
    }

    // The dynamic state the command buffer has, so each draw sets only what
    // changes (have_dynamic false: nothing set yet in this command buffer).
    struct DynamicState {
        VkViewport viewport{};
        VkRect2D scissor{};
        VkCullModeFlags cull = 0;
        VkFrontFace front = VK_FRONT_FACE_COUNTER_CLOCKWISE;
        VkPrimitiveTopology topology = VK_PRIMITIVE_TOPOLOGY_POINT_LIST;
        VkBool32 discard = VK_FALSE;
        float line_width = 1.0f;
        bool depth_test = false, depth_write = false, stencil_test = false, bias_enable = false;
        VkCompareOp depth_compare = VK_COMPARE_OP_NEVER;
        std::array<uint32_t, 4> stencil_front{}, stencil_back{};  // fail, pass, depth fail, compare
        std::array<uint32_t, 6> masks{};  // compare front, back; write front, back; reference front, back
        std::array<float, 4> blend{};
        std::array<float, 3> bias{};
    };
    DynamicState dynamic;
    bool have_dynamic = false;
    // A draw's attachments, kept from draw to draw (their memory reused).
    std::vector<VkFormat> scratch_formats;
    std::vector<uint32_t> scratch_used;
    std::vector<VkImageView> scratch_views;
    void set_dynamic(const DynamicState& w) {
        DynamicState& h = dynamic;
        const bool all = !have_dynamic;
        auto same_viewport = [](const VkViewport& a, const VkViewport& b) {
            return a.x == b.x && a.y == b.y && a.width == b.width && a.height == b.height && a.minDepth == b.minDepth && a.maxDepth == b.maxDepth;
        };
        if (all || !same_viewport(h.viewport, w.viewport)) vkCmdSetViewport(cmd, 0, 1, &w.viewport);
        if (all || h.scissor.offset.x != w.scissor.offset.x || h.scissor.offset.y != w.scissor.offset.y || h.scissor.extent.width != w.scissor.extent.width ||
            h.scissor.extent.height != w.scissor.extent.height)
            vkCmdSetScissor(cmd, 0, 1, &w.scissor);
        if (all || h.cull != w.cull) vkCmdSetCullMode(cmd, w.cull);
        if (all || h.front != w.front) vkCmdSetFrontFace(cmd, w.front);
        if (all || h.topology != w.topology) vkCmdSetPrimitiveTopology(cmd, w.topology);
        if (all) vkCmdSetPrimitiveRestartEnable(cmd, VK_FALSE), vkCmdSetDepthBoundsTestEnable(cmd, VK_FALSE);
        if (all || h.discard != w.discard) vkCmdSetRasterizerDiscardEnable(cmd, w.discard);
        if (all || h.line_width != w.line_width) vkCmdSetLineWidth(cmd, w.line_width);
        if (all || h.depth_test != w.depth_test) vkCmdSetDepthTestEnable(cmd, w.depth_test);
        if (all || h.depth_write != w.depth_write) vkCmdSetDepthWriteEnable(cmd, w.depth_write);
        if (all || h.depth_compare != w.depth_compare) vkCmdSetDepthCompareOp(cmd, w.depth_compare);
        if (all || h.stencil_test != w.stencil_test) vkCmdSetStencilTestEnable(cmd, w.stencil_test);
        auto op = [](uint32_t v) { return static_cast<VkStencilOp>(v); };
        auto cmp = [](uint32_t v) { return static_cast<VkCompareOp>(v); };
        if (all || h.stencil_front != w.stencil_front)
            vkCmdSetStencilOp(cmd, VK_STENCIL_FACE_FRONT_BIT, op(w.stencil_front[0]), op(w.stencil_front[1]), op(w.stencil_front[2]), cmp(w.stencil_front[3]));
        if (all || h.stencil_back != w.stencil_back)
            vkCmdSetStencilOp(cmd, VK_STENCIL_FACE_BACK_BIT, op(w.stencil_back[0]), op(w.stencil_back[1]), op(w.stencil_back[2]), cmp(w.stencil_back[3]));
        if (all || h.masks[0] != w.masks[0]) vkCmdSetStencilCompareMask(cmd, VK_STENCIL_FACE_FRONT_BIT, w.masks[0]);
        if (all || h.masks[1] != w.masks[1]) vkCmdSetStencilCompareMask(cmd, VK_STENCIL_FACE_BACK_BIT, w.masks[1]);
        if (all || h.masks[2] != w.masks[2]) vkCmdSetStencilWriteMask(cmd, VK_STENCIL_FACE_FRONT_BIT, w.masks[2]);
        if (all || h.masks[3] != w.masks[3]) vkCmdSetStencilWriteMask(cmd, VK_STENCIL_FACE_BACK_BIT, w.masks[3]);
        if (all || h.masks[4] != w.masks[4]) vkCmdSetStencilReference(cmd, VK_STENCIL_FACE_FRONT_BIT, w.masks[4]);
        if (all || h.masks[5] != w.masks[5]) vkCmdSetStencilReference(cmd, VK_STENCIL_FACE_BACK_BIT, w.masks[5]);
        if (all || h.blend != w.blend) vkCmdSetBlendConstants(cmd, w.blend.data());
        if (all || h.bias_enable != w.bias_enable) vkCmdSetDepthBiasEnable(cmd, w.bias_enable);
        if (all || h.bias != w.bias) vkCmdSetDepthBias(cmd, w.bias[0], w.bias[1], w.bias[2]);
        h = w;
        have_dynamic = true;
    }

    void draw(const gx2::Command& k, bool indexed) {
        if (timing) mark = std::chrono::steady_clock::now();
        const Registers& r = st->reg;
        const uint32_t mode = k.r[0], count = k.r[1];
        const uint32_t base = indexed ? k.r[4] : k.r[2], instances = std::max<uint32_t>(indexed ? k.r[5] : k.r[3], 1);
        if (!count) return;
        // The topology (GX2PrimitiveMode). Modes Vulkan hasn't go through an
        // index list: quads as two triangles each, a line loop as a strip back
        // to its start, and the adjacency modes without their adjacent
        // vertices (Vulkan's need a geometry shader; without one they're
        // drawn so). A quad strip draws as a triangle strip of its vertices.
        VkPrimitiveTopology topology;
        uint32_t topology_class = 2;
        Remap remap = Remap::none;
        switch (mode) {
        case 1: topology = VK_PRIMITIVE_TOPOLOGY_POINT_LIST, topology_class = 0; break;
        case 2: topology = VK_PRIMITIVE_TOPOLOGY_LINE_LIST, topology_class = 1; break;
        case 3: topology = VK_PRIMITIVE_TOPOLOGY_LINE_STRIP, topology_class = 1; break;
        case 4: topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST; break;
        case 5: topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN; break;
        case 6: topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP; break;
        case 10: topology = VK_PRIMITIVE_TOPOLOGY_LINE_LIST, topology_class = 1, remap = Remap::lines_adjacency; break;
        case 11: topology = VK_PRIMITIVE_TOPOLOGY_LINE_STRIP, topology_class = 1, remap = Remap::line_strip_adjacency; break;
        case 12: topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, remap = Remap::triangles_adjacency; break;
        case 13: topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP, remap = Remap::triangle_strip_adjacency; break;
        case 18: topology = VK_PRIMITIVE_TOPOLOGY_LINE_STRIP, topology_class = 1, remap = Remap::line_loop; break;
        case 19: topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, remap = Remap::quads; break;
        case 20: topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP; break;
        default:  // 17, rectangles: their fourth corner is made by the GPU, from the other three
            note("a draw of primitive mode " + std::to_string(mode) + ": not carried out yet");
            ++skipped;
            return;
        }
        // QILIN_DUMP_DRAWS=n: in the dumped frame, only its first n draws (to see one draw's own output).
        static const uint64_t dump_draws = [] {
            const char* e = std::getenv("QILIN_DUMP_DRAWS");
            return e && *e ? std::strtoull(e, nullptr, 10) : ~0ull;
        }();
        if (logging && draws >= dump_draws) {
            ++skipped;
            return;
        }
        if (logging && indexed && count <= 64) {  // a small draw's indices, raw (type k.r[2])
            std::string line = "    indices (type " + std::to_string(k.r[2]) + ", base " + std::to_string(base) + "):";
            const uint32_t words = (k.r[2] == 1 || k.r[2] == 9) ? count : (count + 1) / 2;
            for (uint32_t i = 0; i < words; ++i) {
                char word[16];
                std::snprintf(word, sizeof word, " %08X", rt::peek32(k.r[3] + 4 * i));
                line += word;
            }
            draw_log += line + "\n";
        }
        // The attachments: the colour buffers whose channels are written, and the depth buffer.
        std::vector<VkFormat>& formats = scratch_formats;
        std::vector<uint32_t>& used = scratch_used;
        std::vector<VkImageView>& views = scratch_views;
        formats.clear(), used.clear(), views.clear();
        uint32_t width = 8192, height = 8192;
        const Module vs = shader(st->vs.shader, false), ps = shader(st->ps.shader, true);
        // The pass's targets.
        struct Bound {
            Target* t;
            Surface s;
        };
        std::vector<Bound> bound_colour;
        for (uint32_t t = 0; t < 8; ++t) {
            // Only the targets the pixel shader writes: the game leaves others bound from earlier passes.
            if (st->colour[t].empty() || !((r.cb_target_mask >> (4 * t)) & 15) || !((ps.outputs >> t) & 1)) continue;
            const Surface s = buffer_of(st->colour[t].data());
            bound_colour.push_back({&target(s, false), s});
            used.push_back(t);
        }
        std::optional<Bound> bound_depth;
        const bool depth_used = (r.db_depth_control & 7) != 0;  // stencil, depth test or depth write
        if (!st->depth.empty() && depth_used) {
            const Surface s = buffer_of(st->depth.data());
            bound_depth = Bound{&target(s, true), s};
        }
        // The colour targets can differ in size: Latte clips each to its own,
        // drawing the rest in full (the title's boat goes into the 1280x720
        // picture and, as a second output, the 480x270 bloom buffer). Vulkan's
        // render area can't be bigger than an attachment, so a target smaller
        // than the largest is left out (its writes dropped) rather than the
        // whole draw cut to its size, which cut the boat down to its head.
        uint32_t widest = 0, tallest = 0;
        for (const Bound& b : bound_colour) {
            widest = std::max(widest, std::max(b.t->ew >> b.s.view_mip, 1u));
            tallest = std::max(tallest, std::max(b.t->eh >> b.s.view_mip, 1u));
        }
        for (const Bound& b : bound_colour) {
            Target& tg = *b.t;
            const Surface& s = b.s;
            if (std::max(tg.ew >> s.view_mip, 1u) < widest || std::max(tg.eh >> s.view_mip, 1u) < tallest) {
                note("a draw into colour targets of different sizes: the smaller left out (its writes dropped)");
                views.push_back(VK_NULL_HANDLE);
                formats.push_back(tg.format.vk);
                continue;
            }
            views.push_back(view(tg, s.view_mip, 1, s.view_slice, 1, VK_IMAGE_ASPECT_COLOR_BIT));
            formats.push_back(tg.format.vk);
            width = std::min(width, std::max(tg.ew >> s.view_mip, 1u));
            height = std::min(height, std::max(tg.eh >> s.view_mip, 1u));
        }
        VkImageView depth_view = VK_NULL_HANDLE;
        VkFormat depth_format = VK_FORMAT_UNDEFINED;
        bool stencil = false;
        if (bound_depth) {
            Target& tg = *bound_depth->t;
            const Surface& s = bound_depth->s;
            stencil = tg.format.kind == Kind::DepthStencil;
            depth_view = view(tg, s.view_mip, 1, s.view_slice, 1, tg.aspect);
            depth_format = tg.format.vk;
            width = std::min(width, std::max(tg.ew >> s.view_mip, 1u));
            height = std::min(height, std::max(tg.eh >> s.view_mip, 1u));
        }
        if (views.empty() && !depth_view) {
            ++skipped;
            return;  // nothing it could change
        }
        lap(kSetUp);
        // Records, textures (before rendering begins: they can make images).
        // The scale these targets are drawn at (all of a pass's share it, as they share a size).
        draw_scale = !bound_colour.empty() ? bound_colour[0].t->factor : bound_depth ? bound_depth->t->factor : scale;
        Units vs_units, ps_units;
        const VkDescriptorSet sets[2] = {textures(st->vs, vs_units), textures(st->ps, ps_units)};
        lap(kTextures);
        draw_ps = ps.key;
        interp::Draw seen;  // what it read, with interpolation
        const VkDeviceAddress records[2] = {record(st->vs, false, vs_units, &seen.region[interp::role_consts(false)]),
                                            record(st->ps, true, ps_units, &seen.region[interp::role_consts(true)])};
        lap(kRecords);
        // Begin rendering, unless what's under way has these attachments.
        if (!pass.active || pass.colour != views || pass.depth != depth_view || pass.width != width || pass.height != height) {
            end_pass();
            std::vector<VkRenderingAttachmentInfo> ca(views.size());
            for (size_t i = 0; i < views.size(); ++i) {
                ca[i] = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
                ca[i].imageView = views[i];
                ca[i].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
                ca[i].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
                ca[i].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            }
            VkRenderingAttachmentInfo da{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
            da.imageView = depth_view;
            da.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
            da.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
            da.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
            ri.renderArea = {{0, 0}, {width, height}};
            ri.layerCount = 1;
            ri.colorAttachmentCount = static_cast<uint32_t>(ca.size());
            ri.pColorAttachments = ca.data();
            ri.pDepthAttachment = depth_view ? &da : nullptr;
            ri.pStencilAttachment = stencil ? &da : nullptr;
            vkCmdBeginRendering(cmd, &ri);
            pass = {true, views, depth_view, stencil, width, height};
        }
        const VkPipeline p = pipeline(vs, ps, topology_class, formats, used, depth_format, stencil);
        if (!p) {  // the driver couldn't make it (logged once, in pipeline())
            ++skipped;
            return;
        }
        if (p != bound) {
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
            bound = p;
        }
        if (interpolating) {
            // The same draw in the next frame: its shaders, what it draws, where to.
            uint64_t h = 0xCBF29CE484222325ull;
            for (const uint64_t v : {vs.key, ps.key, uint64_t(mode) << 32 | count, uint64_t(instances) << 1 | uint64_t(indexed),
                                     uint64_t(width) << 32 | height, uint64_t(views.size()) << 1 | uint64_t(depth_view != VK_NULL_HANDLE)})
                h = (h ^ v) * 0x100000001B3ull;
            for (const VkImageView v : views) h = (h ^ uint64_t(reinterpret_cast<uintptr_t>(v))) * 0x100000001B3ull;
            seen.key = h;
            // Where it is, roughly: its first transform's translation (a 3x4's rows' w).
            for (const int role : {interp::role_block(false, 0), interp::role_block(false, 1), interp::role_consts(false)}) {
                const int32_t g = seen.region[size_t(role)];
                if (g < 0 || iframe().regions[size_t(g)].size < 48) continue;
                const float* x = iframe().floats(g);
                seen.print[0] = x[3], seen.print[1] = x[7], seen.print[2] = x[11];
                if (x[3] == 0.0f && x[7] == 0.0f && x[11] == 0.0f && iframe().regions[size_t(g)].size >= 64)  // a 4x4's columns
                    seen.print[0] = x[12], seen.print[1] = x[13], seen.print[2] = x[14];
                break;
            }
            iframe().draws.push_back(seen);
        }
        lap(kBegin);
        // Dynamic state. GX2's viewport has y down from the top with clip
        // space's y up: a negative height flips it.
        // Both in the game's pixels: times the internal scale.
        const float ks = draw_scale;
        const VkViewport vp{r.viewport[0] * ks, (r.viewport[1] + r.viewport[3]) * ks, r.viewport[2] * ks, -r.viewport[3] * ks,
                            std::clamp(r.viewport[4], 0.0f, 1.0f), std::clamp(r.viewport[5], 0.0f, 1.0f)};
        const uint32_t sx = std::min(scaled_floor(r.scissor[0]), width), sy = std::min(scaled_floor(r.scissor[1]), height);
        const uint32_t ex = std::min(scaled_floor(r.scissor[0] + r.scissor[2]), width), ey = std::min(scaled_floor(r.scissor[1] + r.scissor[3]), height);
        const VkRect2D sc{{int32_t(sx), int32_t(sy)}, {ex > sx ? ex - sx : 0, ey > sy ? ey - sy : 0}};
        // QILIN_RENDER_DEBUG: "nodepth" (no depth tests), "nocull" (no culling): for finding what hides a draw.
        static const bool no_cull = [] {
            const char* e = std::getenv("QILIN_RENDER_DEBUG");
            return e && std::string_view(e).find("nocull") != std::string_view::npos;
        }();
        static const bool no_depth = [] {
            const char* e = std::getenv("QILIN_RENDER_DEBUG");
            return e && std::string_view(e).find("nodepth") != std::string_view::npos;
        }();
        const uint32_t pm = no_cull ? r.pa_su_sc_mode_cntl & ~3u : r.pa_su_sc_mode_cntl;
        const uint32_t dc = r.db_depth_control;
        const bool back = (dc >> 7) & 1;
        const uint32_t bf = back ? 12 : 0;  // the back face's fields are 12 bits above the front's
        const uint32_t fm = r.db_stencilrefmask, bm = back ? r.db_stencilrefmask_bf : r.db_stencilrefmask;
        // What the draw needs, set only where it differs from what this
        // command buffer has (dynamic state lasts the command buffer, across
        // its rendering and its pipelines): about 26 calls a draw otherwise.
        DynamicState want;
        want.viewport = vp;
        want.scissor = sc;
        want.cull = VkCullModeFlags((pm & 1 ? VK_CULL_MODE_FRONT_BIT : 0) | (pm & 2 ? VK_CULL_MODE_BACK_BIT : 0));
        // FACE: 0 counter-clockwise. The negative-height viewport keeps
        // OpenGL's winding, which is GX2's.
        want.front = (pm >> 2) & 1 ? VK_FRONT_FACE_CLOCKWISE : VK_FRONT_FACE_COUNTER_CLOCKWISE;
        want.topology = topology;
        want.discard = r.rasteriser ? VK_FALSE : VK_TRUE;
        want.line_width = std::clamp(r.line_width * draw_scale, 1.0f, gpu.wide_lines ? gpu.max_line_width : 1.0f);
        want.depth_test = depth_view && ((dc >> 1) & 1) && !no_depth;
        want.depth_write = depth_view && ((dc >> 2) & 1);
        want.depth_compare = compare(dc >> 4);
        want.stencil_test = stencil && (dc & 1);
        auto word = [](auto v) { return static_cast<uint32_t>(v); };
        want.stencil_front = {word(stencil_op(dc >> 11)), word(stencil_op(dc >> 14)), word(stencil_op(dc >> 17)), word(compare(dc >> 8))};
        want.stencil_back = {word(stencil_op(dc >> (11 + bf))), word(stencil_op(dc >> (14 + bf))), word(stencil_op(dc >> (17 + bf))),
                             word(compare(dc >> (8 + bf)))};
        want.masks = {(fm >> 8) & 0xFF, (bm >> 8) & 0xFF, (fm >> 16) & 0xFF, (bm >> 16) & 0xFF, fm & 0xFF, bm & 0xFF};
        want.blend = {u2f(r.blend_constant[0]), u2f(r.blend_constant[1]), u2f(r.blend_constant[2]), u2f(r.blend_constant[3])};
        want.bias_enable = ((pm >> 11) & 3) != 0;
        // POLY_OFFSET_FRONT_SCALE as the slope factor in 1/16ths, OFFSET the constant (open: to be checked by eye).
        // The slope term is the depth's change per pixel, and a target at k times the console's
        // resolution has 1/k of it: the factor is multiplied by k, so the offset is the console's
        // in the scene (a shadow map at 200% kept half its bias, and surfaces at a grazing angle
        // to the light, Link's hair the most, shadowed themselves in patches).
        static const bool no_slope_scale = [] {  // QILIN_RENDER_DEBUG=noslopescale: the factor as the game gave it
            const char* e = std::getenv("QILIN_RENDER_DEBUG");
            return e && std::string_view(e).find("noslopescale") != std::string_view::npos;
        }();
        want.bias = {u2f(r.poly_offset[1]), u2f(r.poly_offset[4]), u2f(r.poly_offset[0]) / 16.0f * (no_slope_scale ? 1.0f : draw_scale)};
        set_dynamic(want);
        vkCmdPushConstants(cmd, layout_, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof records, records);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, layout_, 0, 2, sets, 0, nullptr);
        if (logging) {
            // Each shader's program, once, for qilin disasm.
            for (const auto& [m, copy, pixel] : {std::tuple{&vs, &st->vs.shader, false}, std::tuple{&ps, &st->ps.shader, true}}) {
                const uint32_t at = pixel ? 0xA4 / 4 : 0xD0 / 4;
                char name[64];
                std::snprintf(name, sizeof name, "/%016llx.%s.bin", static_cast<unsigned long long>(m->key), pixel ? "ps" : "vs");
                const std::string path = dump_folder() + name;
                if (!std::ifstream(qilin::native_path(path))) std::ofstream(qilin::native_path(path), std::ios::binary).write(reinterpret_cast<const char*>(rt::guest_ptr((*copy)[at + 1])), (*copy)[at]);
            }
            char line[400];
            std::snprintf(line, sizeof line,
                          "draw %llu: mode %u count %u inst %u%s | targets %zu (%ux%u) depth %s | vs %016llx ps %016llx | dc %08X cull %X blend %08X/%08X mask %08X | vp %.0f,%.0f %.0fx%.0f z %.2f-%.2f\n",
                          static_cast<unsigned long long>(draws), mode, count, instances, indexed ? " indexed" : "", views.size(), width, height,
                          depth_view ? "yes" : "no", static_cast<unsigned long long>(vs.key), static_cast<unsigned long long>(ps.key),
                          r.db_depth_control, r.pa_su_sc_mode_cntl, r.cb_color_control, r.cb_blend_control[0], r.cb_target_mask,
                          double(r.viewport[0]), double(r.viewport[1]), double(r.viewport[2]), double(r.viewport[3]), double(r.viewport[4]),
                          double(r.viewport[5]));
            draw_log += line;
            if (want.bias_enable) {
                std::snprintf(line, sizeof line, "    polygon offset %g %g %g %g %g (scale %g)\n", double(u2f(r.poly_offset[0])),
                              double(u2f(r.poly_offset[1])), double(u2f(r.poly_offset[2])), double(u2f(r.poly_offset[3])),
                              double(u2f(r.poly_offset[4])), double(draw_scale));
                draw_log += line;
            }
            for (uint32_t t = 0; t < 8; ++t)
                if (!st->colour[t].empty() && ((ps.outputs >> t) & 1)) {
                    const Surface c = buffer_of(st->colour[t].data());
                    std::snprintf(line, sizeof line, "    target%u %08X %ux%u fmt %03X\n", t, c.image, c.width, c.height, c.format);
                    draw_log += line;
                }
        }
        lap(kState);
        // The draw.
        auto issue = [&](auto&& call) {
            // Each pixel twice: as the draw is, and with the depth test off (what the
            // depth test turned away is the difference).
            if (probing && probe_draws.size() + 2 * probe_pixels().size() <= kProbes) {
                for (const bool probe_depth : {true, false}) {
                    if (!probe_depth) vkCmdSetDepthTestEnable(cmd, VK_FALSE);
                    for (size_t i = 0; i < probe_pixels().size(); ++i) {
                        const auto& probe_at = probe_pixels()[i];
                        const VkRect2D probe_rect{{int32_t(scaled_floor(probe_at[0])), int32_t(scaled_floor(probe_at[1]))}, {1, 1}};
                        vkCmdSetScissor(cmd, 0, 1, &probe_rect);
                        const uint32_t query = uint32_t(probe_draws.size());
                        vkCmdBeginQuery(cmd, probe_pool, query, 0);
                        call();
                        vkCmdEndQuery(cmd, probe_pool, query);
                        probe_draws.push_back({draws, i + (probe_depth ? 0 : 0x10000)});
                    }
                }
                vkCmdSetDepthTestEnable(cmd, want.depth_test);
                vkCmdSetScissor(cmd, 0, 1, &want.scissor);
            }
            call();
        };
        if (indexed || remap != Remap::none) {
            const uint32_t type = indexed ? k.r[2] : 1;
            if (type != 0 && type != 1 && type != 4 && type != 9) rt::fatal(nullptr, "renderer: index type %u", type);
            const bool wide = type == 1 || type == 9, big = type == 4 || type == 9;
            const uint8_t* list = indexed ? memory_of(k.r[3], count * (wide ? 4 : 2), "list of indices") : nullptr;
            auto index = [&](uint32_t i) -> uint32_t {
                if (!indexed) return i;
                // Big-endian, or the _LE types little-endian.
                if (wide) {
                    const uint8_t* w = list + 4 * size_t(i);
                    return big ? uint32_t(w[0]) << 24 | uint32_t(w[1]) << 16 | uint32_t(w[2]) << 8 | w[3]
                               : uint32_t(w[3]) << 24 | uint32_t(w[2]) << 16 | uint32_t(w[1]) << 8 | w[0];
                }
                const uint8_t* h = list + 2 * size_t(i);
                return big ? uint32_t(h[0]) << 8 | h[1] : uint32_t(h[1]) << 8 | h[0];
            };
            const uint32_t n = remapped_count(remap, count);
            const Upload u = upload(uint64_t(n) * 4, 4);
            auto* out = reinterpret_cast<uint32_t*>(u.p);
            switch (remap) {
            case Remap::none:
                for (uint32_t i = 0; i < count; ++i) out[i] = index(i);
                break;
            case Remap::quads:
                for (uint32_t q = 0; q + 4 <= count; q += 4) {
                    const uint32_t a = index(q), b = index(q + 1), c = index(q + 2), d = index(q + 3);
                    *out++ = a, *out++ = b, *out++ = c, *out++ = a, *out++ = c, *out++ = d;
                }
                break;
            case Remap::line_loop:
                for (uint32_t i = 0; i < count; ++i) *out++ = index(i);
                if (count > 1) *out++ = index(0);
                break;
            case Remap::lines_adjacency:  // 0 1 2 3: the line 1-2
                for (uint32_t q = 0; q + 4 <= count; q += 4) *out++ = index(q + 1), *out++ = index(q + 2);
                break;
            case Remap::line_strip_adjacency:  // the strip from the second vertex to the one before the last
                for (uint32_t i = 1; i + 1 < count; ++i) *out++ = index(i);
                break;
            case Remap::triangles_adjacency:  // 0 1 2 3 4 5: the triangle 0-2-4
                for (uint32_t q = 0; q + 6 <= count; q += 6) *out++ = index(q), *out++ = index(q + 2), *out++ = index(q + 4);
                break;
            case Remap::triangle_strip_adjacency:  // the strip of the even vertices
                for (uint32_t i = 0; i < count; i += 2) *out++ = index(i);
                break;
            }
            vkCmdBindIndexBuffer(cmd, u.buffer, u.offset, VK_INDEX_TYPE_UINT32);
            issue([&] { vkCmdDrawIndexed(cmd, n, instances, 0, int32_t(base), 0); });
        } else {
            issue([&] { vkCmdDraw(cmd, count, instances, base, 0); });
        }
        ++draws;
        lap(kDraw);
    }

    // ------------------------------------------------------------ the frame

    void make_dummies() {
        // A 1x1 grey texture and a 1x1 depth texture of 1.0, for units with nothing (yet) to show.
        auto make = [&](VkFormat f, VkImageAspectFlags aspect, VkImage& image, VkDeviceMemory& memory, VkImageView& v) {
            VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
            ici.imageType = VK_IMAGE_TYPE_2D;
            ici.format = f;
            ici.extent = {1, 1, 1};
            ici.mipLevels = ici.arrayLayers = 1;
            ici.samples = VK_SAMPLE_COUNT_1_BIT;
            ici.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
            check(vkCreateImage(gpu.device, &ici, nullptr, &image), "vkCreateImage");
            memory = bind_memory(image);
            VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
            vci.image = image;
            vci.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
            vci.format = f;
            vci.subresourceRange = {aspect, 0, 1, 0, 1};
            check(vkCreateImageView(gpu.device, &vci, nullptr, &v), "vkCreateImageView");
            layout(image, aspect, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
        };
        make(VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_ASPECT_COLOR_BIT, dummy, dummy_memory, dummy_view);
        make(VK_FORMAT_D32_SFLOAT, VK_IMAGE_ASPECT_DEPTH_BIT, dummy_depth, dummy_depth_memory, dummy_depth_view);
        const VkClearColorValue grey{{0.5f, 0.5f, 0.5f, 1.0f}};
        const VkImageSubresourceRange cr{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}, dr{VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1};
        vkCmdClearColorImage(cmd, dummy, VK_IMAGE_LAYOUT_GENERAL, &grey, 1, &cr);
        const VkClearDepthStencilValue one{1.0f, 0};
        vkCmdClearDepthStencilImage(cmd, dummy_depth, VK_IMAGE_LAYOUT_GENERAL, &one, 1, &dr);
        barrier();
        dummies_ready = true;
    }

    // QILIN_DUMP_FRAME=n (with QILIN_DUMP_DIR, default the working folder):
    // at the end of frame n, every colour buffer and the two pictures as
    // PPM files (converted to 8 bits a channel by a blit), for looking at
    // what the renderer made. Waits for the GPU.
    void dump(uint64_t number) {
        const std::string dir = dump_folder();
        struct Item {
            VkImage image;
            uint32_t w, h;
            VkImageLayout layout;
            std::string name;
            uint32_t level = 0;
        };
        std::vector<Item> items;
        // The textures the frame read, each level: the 8-bit unsigned formats (a blit
        // can't read BC; BC4 and BC5 decoded on the CPU, QILIN_DECODE_BC=1, are R8
        // and RG8, and show in the red, and red and green, channels).
        std::vector<std::pair<std::vector<uint32_t>, Texture*>> all;
        for (auto& [key, x] : textures_) all.push_back({key, &x});
        for (auto& [key, x] : retired[number % kSlots].keyed) all.push_back({key, &x});
        rt::log("renderer: %zu textures, %zu dropped this frame", textures_.size(), retired[number % kSlots].keyed.size());
        for (auto& [key, xp] : all) {
            Texture& x = *xp;
            if (x.format != VK_FORMAT_R8G8B8A8_UNORM && x.format != VK_FORMAT_R8G8B8A8_SRGB && x.format != VK_FORMAT_R8_UNORM &&
                x.format != VK_FORMAT_R8G8_UNORM)
                continue;
            for (uint32_t l = 0; l < x.levels; ++l) {
                char name[96];
                std::snprintf(name, sizeof name, "tex_%08X_%ux%u_l%u", key[0x24 / 4], std::max(key[1] >> l, 1u), std::max(key[2] >> l, 1u), l);
                items.push_back({x.image, std::max(key[1] >> l, 1u), std::max(key[2] >> l, 1u), VK_IMAGE_LAYOUT_GENERAL, name, l});
            }
        }
        for (auto& [key, t] : targets)
            if (t.aspect == VK_IMAGE_ASPECT_COLOR_BIT) {
                char name[96];
                std::snprintf(name, sizeof name, "%08X_%ux%u_%u", t.address, t.width, t.height, uint32_t(t.format.vk));
                items.push_back({t.image, t.ew, t.eh, VK_IMAGE_LAYOUT_GENERAL, name});
            }
        const uint32_t index = uint32_t(number % kSlots);
        if (tv[index].image) items.push_back({tv[index].image, tv[index].width, tv[index].height, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, "tv"});
        if (drc[index].image) items.push_back({drc[index].image, drc[index].width, drc[index].height, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, "gamepad"});
        {
            const std::lock_guard q(host::queue_mutex());
            vkDeviceWaitIdle(gpu.device);
        }
        if (probing && !probe_draws.empty()) {
            std::vector<uint64_t> probe_samples(probe_draws.size());
            vkGetQueryPoolResults(gpu.device, probe_pool, 0, uint32_t(probe_samples.size()), probe_samples.size() * sizeof(uint64_t), probe_samples.data(),
                                  sizeof(uint64_t), VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT);
            std::ofstream probe_out(qilin::native_path(dir + "/frame" + std::to_string(number) + "_pixel.txt"));
            probe_out << "the draws reaching each pixel of their targets (samples passed; \"no depth\": with the depth test off)\n";
            for (size_t i = 0; i < probe_samples.size(); ++i)
                if (probe_samples[i]) {
                    const size_t probe_which = probe_draws[i].second;
                    const auto& probe_at = probe_pixels()[probe_which & 0xFFFF];
                    probe_out << "pixel " << probe_at[0] << "," << probe_at[1] << ": draw " << probe_draws[i].first << ": " << probe_samples[i]
                        << (probe_which & 0x10000 ? " no depth\n" : "\n");
                }
        }
        probing = false;
        for (const Item& it : items) {
            VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
            ici.imageType = VK_IMAGE_TYPE_2D;
            ici.format = VK_FORMAT_R8G8B8A8_UNORM;
            ici.extent = {it.w, it.h, 1};
            ici.mipLevels = ici.arrayLayers = 1;
            ici.samples = VK_SAMPLE_COUNT_1_BIT;
            ici.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
            VkImage tmp;
            check(vkCreateImage(gpu.device, &ici, nullptr, &tmp), "vkCreateImage");
            VkDeviceMemory mem = bind_memory(tmp);
            Block out = make_block(VkDeviceSize(it.w) * it.h * 4);
            VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
            bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
            VkCommandBuffer c = slots[index].cmd;
            check(vkResetCommandPool(gpu.device, slots[index].pool, 0), "vkResetCommandPool");
            check(vkBeginCommandBuffer(c, &bi), "vkBeginCommandBuffer");
            cmd = c;
            layout(tmp, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
            VkImageBlit2 region{VK_STRUCTURE_TYPE_IMAGE_BLIT_2};
            region.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, it.level, 0, 1};
            region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            region.srcOffsets[1] = region.dstOffsets[1] = {int32_t(it.w), int32_t(it.h), 1};
            VkBlitImageInfo2 b{VK_STRUCTURE_TYPE_BLIT_IMAGE_INFO_2};
            b.srcImage = it.image, b.srcImageLayout = it.layout, b.dstImage = tmp, b.dstImageLayout = VK_IMAGE_LAYOUT_GENERAL;
            b.regionCount = 1, b.pRegions = &region, b.filter = VK_FILTER_NEAREST;
            vkCmdBlitImage2(c, &b);
            barrier();
            VkBufferImageCopy copy{};
            copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            copy.imageExtent = {it.w, it.h, 1};
            vkCmdCopyImageToBuffer(c, tmp, VK_IMAGE_LAYOUT_GENERAL, out.buffer, 1, &copy);
            barrier();
            check(vkEndCommandBuffer(c), "vkEndCommandBuffer");
            VkCommandBufferSubmitInfo cbi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
            cbi.commandBuffer = c;
            VkSubmitInfo2 si{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
            si.commandBufferInfoCount = 1;
            si.pCommandBufferInfos = &cbi;
            {
                const std::lock_guard q(host::queue_mutex());
                check(vkQueueSubmit2(gpu.queue, 1, &si, VK_NULL_HANDLE), "vkQueueSubmit2");
                vkQueueWaitIdle(gpu.queue);
            }
            std::ofstream f(qilin::native_path(dir + "/frame" + std::to_string(number) + "_" + it.name + ".ppm"), std::ios::binary);
            f << "P6\n" << it.w << " " << it.h << "\n255\n";
            for (uint32_t i = 0; i < it.w * it.h; ++i) f.write(reinterpret_cast<const char*>(out.mapped + 4 * i), 3);
            vkDestroyBuffer(gpu.device, out.buffer, nullptr);
            vkFreeMemory(gpu.device, out.memory, nullptr);
            vkDestroyImage(gpu.device, tmp, nullptr);
            vkFreeMemory(gpu.device, mem, nullptr);
        }
        // The one-channel float and depth buffers as their raw values too
        // (<name>.r16f / .r32f, level 0): a blit to 8 bits clamps them.
        for (auto& [key, t] : targets) {
            const VkFormat vf = t.format.vk;
            const bool d32 = vf == VK_FORMAT_D32_SFLOAT || vf == VK_FORMAT_D32_SFLOAT_S8_UINT;
            if (vf != VK_FORMAT_R16_SFLOAT && vf != VK_FORMAT_R32_SFLOAT && !d32) continue;
            const uint32_t bytes = vf == VK_FORMAT_R16_SFLOAT ? 2 : 4;
            Block out = make_block(VkDeviceSize(t.ew) * t.eh * bytes);
            VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
            bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
            VkCommandBuffer c = slots[index].cmd;
            check(vkResetCommandPool(gpu.device, slots[index].pool, 0), "vkResetCommandPool");
            check(vkBeginCommandBuffer(c, &bi), "vkBeginCommandBuffer");
            cmd = c;
            VkBufferImageCopy copy{};
            copy.imageSubresource = {VkImageAspectFlags(d32 ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT), 0, 0, 1};
            copy.imageExtent = {t.ew, t.eh, 1};
            vkCmdCopyImageToBuffer(c, t.image, VK_IMAGE_LAYOUT_GENERAL, out.buffer, 1, &copy);
            barrier();
            check(vkEndCommandBuffer(c), "vkEndCommandBuffer");
            VkCommandBufferSubmitInfo cbi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
            cbi.commandBuffer = c;
            VkSubmitInfo2 si{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
            si.commandBufferInfoCount = 1;
            si.pCommandBufferInfos = &cbi;
            {
                const std::lock_guard q(host::queue_mutex());
                check(vkQueueSubmit2(gpu.queue, 1, &si, VK_NULL_HANDLE), "vkQueueSubmit2");
                vkQueueWaitIdle(gpu.queue);
            }
            char name[96];
            std::snprintf(name, sizeof name, "/frame%llu_%08X_%ux%u_%ux%u.%s", static_cast<unsigned long long>(number), t.address, t.width,
                          t.height, t.ew, t.eh, bytes == 2 ? "r16f" : (d32 ? "d32f" : "r32f"));
            std::ofstream(qilin::native_path(dir + name), std::ios::binary).write(reinterpret_cast<const char*>(out.mapped), std::streamsize(VkDeviceSize(t.ew) * t.eh * bytes));
            vkDestroyBuffer(gpu.device, out.buffer, nullptr);
            vkFreeMemory(gpu.device, out.memory, nullptr);
        }
        rt::log("renderer: frame %llu's %zu pictures written to %s", static_cast<unsigned long long>(number), items.size(), dir.c_str());
    }

    // The options the window asked for. A new scale: every render target is
    // made again (at the new size), the old ones going once the frames using
    // them are done.
    void take_options(uint32_t index) {
        Renderer::Options o;
        {
            const std::lock_guard g(options_mutex);
            o = wanted;
        }
        o.scale = std::clamp(o.scale, 0.25f, 4.0f);
        o.shadow = std::clamp(o.shadow, 0.25f, 4.0f);
        o.light = std::clamp(o.light, 1.0f, 2.0f);
        o.lod_bias = std::clamp(o.lod_bias, -4.0f, 4.0f);
        o.bloom = std::clamp(o.bloom, 0.0f, 2.0f);
        if (o == options && frame > 1) return;
        const bool remake = o.scale != options.scale || o.shadow != options.shadow || o.light != options.light;
        options = o;
        scale = o.scale;
        if (remake && !targets.empty()) {
            for (auto& [k, t] : targets) retired[index].targets.push_back(std::move(t));
            targets.clear();
            ++targets_version;
            rt::log("renderer: render targets made again: %.0f%% of the game's resolution", double(scale) * 100.0);
        }
    }

    // Where a frame's time goes, over the log's 300 frames: the whole frame
    // (swap to swap), the renderer's own work on the CPU, and its wait for
    // the GPU to finish the frame three back.
    using Clock = std::chrono::steady_clock;
    Clock::time_point last_swap{};
    double sum_frame = 0, sum_render = 0, sum_wait = 0, max_frame = 0;
    uint32_t timed = 0;

    // What the frame reads of the game's memory, kept (Renderer::capture).
    const gx2::FrameMemory* frame_memory = nullptr;  // the frame's own, kept as it was recorded
    bool capture(const gx2::Frame& f) {
        if (f.memory.kept) {
            frame_memory = &f.memory;
            kept.in_use = false;
            return true;
        }
        frame_memory = nullptr;
        kept.keys.clear();
        bool safe = true;
        for (const gx2::Command& k : f.commands) {
            const std::string_view name = k.name;
            if (name == "GX2SetAttribBuffer") {  // (index, size, stride, buffer)
                kept.want(k.r[3], k.r[1]);
            } else if (name == "GX2SetVertexUniformBlock" || name == "GX2SetPixelUniformBlock" || name == "GX2SetGeometryUniformBlock") {
                kept.want(k.r[2], k.r[1]);  // (location, size, data)
            } else if (name == "GX2DrawIndexedEx") {  // (mode, count, type, indices, ...)
                kept.want(k.r[3], k.r[1] * ((k.r[2] == 1 || k.r[2] == 9) ? 4 : 2));
            } else if (name == "GX2CopySurface" && k.has(0) && k.has(1)) {
                // Neither surface one of the renderer's images: the copy is
                // made in the game's memory, which the game must wait for.
                if (!find(surface_of(&k.data[k.structs[0]])) && !find(surface_of(&k.data[k.structs[1]]))) safe = false;
            }
        }
        kept.copy();
        kept.in_use = true;
        return safe;
    }

    // ------------------------------------------------------------ frame interpolation

    // What each draw read, for blending (interpolate.hpp): this frame's, the
    // one before's and the one before that's, by turns; the frame numbers
    // they hold (0: none, or made without interpolation).
    bool interpolating = false;
    std::array<interp::Frame, 3> iframes;
    std::array<uint64_t, 3> inumber{};
    uint32_t inewest = 0;
    interp::Frame& iframe() { return iframes[inewest]; }
    std::map<std::pair<uint32_t, uint32_t>, int32_t> word_regions;  // this frame's uniform blocks' regions
    interp::Plan plan;
    interp::Stats istats;
    bool wanted_interpolate() {
        const std::lock_guard g(options_mutex);
        return wanted.interpolate;
    }

    // The pictures shown, with interpolation: each copied out of the scan
    // buffers into images of its own (Out), queued with when it's due, and
    // let go once a later one is (Renderer::due).
    struct Out {
        Picture tv, drc;
        uint64_t picture = 0;  // the last picture made in it
    };
    std::deque<Out> outs;  // (a deque: Out& stay put as it grows)
    struct Queued {
        Pictures pics;
        Clock::time_point due;
    };
    std::deque<Queued> queue;  // oldest first; the first the one shown (under published_mutex)
    uint64_t pictures_made = 0, picture_shown = 0;
    uint64_t refreshes = 0, repeats = 0, skipped_pictures = 0;  // Renderer::due's calls, those showing the picture again, pictures never shown
    uint32_t last_drc = ~0u;  // the GamePad picture's latest scan buffer
    bool made_tv = false;
    uint32_t made_index = 0;
    uint64_t made_draws = 0;  // the last frame finished: its draws
    static constexpr size_t kOuts = 24;

    // An image pair to copy the pictures into: one neither queued nor shown.
    // (Free: neither taken and not yet published, nor queued, nor the one on
    // the screen. Not by picture number: the queue goes by when pictures are
    // due, and a frame, made after the pictures leading to it, is due before
    // those that carry on past it.)
    static constexpr uint64_t kTaken = ~0ull >> 1;
    Out* take_out(uint32_t index) {
        std::vector<VkImage> busy;
        {
            const std::lock_guard g(published_mutex);
            for (const Queued& q : queue) busy.push_back(q.pics.tv.image);
            busy.push_back(shown.tv.image);
            busy.push_back(published.tv.image);
        }
        Out* o = nullptr;
        for (Out& x : outs)
            if (x.picture != kTaken && std::find(busy.begin(), busy.end(), x.tv.image) == busy.end()) {
                o = &x;
                break;
            }
        if (!o) {
            if (outs.size() >= kOuts) return nullptr;
            o = &outs.emplace_back();
        }
        o->picture = kTaken;  // (until published)
        const Picture& t = tv[index];
        make_picture(o->tv, t.width, t.height, t.format);
        if (last_drc < kSlots && drc[last_drc].image) {
            const Picture& d = drc[last_drc];
            make_picture(o->drc, d.width, d.height, d.format);
        }
        return o;
    }
    // The commands copying this frame's scan buffers into o's images.
    VkCommandBuffer copy_out(Out& o, uint32_t index) {
        if (slot->copies_used == slot->copies.size()) {
            VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
            ai.commandPool = slot->pool;
            ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
            ai.commandBufferCount = 1;
            VkCommandBuffer c;
            check(vkAllocateCommandBuffers(gpu.device, &ai, &c), "vkAllocateCommandBuffers");
            slot->copies.push_back(c);
        }
        const VkCommandBuffer c = slot->copies[slot->copies_used++];
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        check(vkBeginCommandBuffer(c, &bi), "vkBeginCommandBuffer");
        const VkCommandBuffer frame_cmd = std::exchange(cmd, c);  // layout() records into cmd
        o.drc.layout = VK_IMAGE_LAYOUT_UNDEFINED;  // (no GamePad picture in it unless copied now)
        auto copy = [&](const Picture& from, Picture& to) {
            layout(to.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            VkImageCopy2 r{VK_STRUCTURE_TYPE_IMAGE_COPY_2};
            r.srcSubresource = r.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            r.extent = {to.width, to.height, 1};
            VkCopyImageInfo2 ci{VK_STRUCTURE_TYPE_COPY_IMAGE_INFO_2};
            ci.srcImage = from.image, ci.srcImageLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            ci.dstImage = to.image, ci.dstImageLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            ci.regionCount = 1, ci.pRegions = &r;
            vkCmdCopyImage2(cmd, &ci);
            layout(to.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
            to.layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        };
        copy(tv[index], o.tv);
        if (o.drc.image && last_drc < kSlots && drc[last_drc].layout == VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL) copy(drc[last_drc], o.drc);
        cmd = frame_cmd;
        check(vkEndCommandBuffer(c), "vkEndCommandBuffer");
        return c;
    }
    void submit(VkCommandBuffer frame_cmd, VkCommandBuffer copy) {
        VkCommandBufferSubmitInfo cbi[2]{{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO}, {VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO}};
        cbi[0].commandBuffer = frame_cmd, cbi[1].commandBuffer = copy;
        VkSubmitInfo2 si{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
        si.commandBufferInfoCount = copy ? 2 : 1;
        si.pCommandBufferInfos = cbi;
        const std::lock_guard q(host::queue_mutex());
        check(vkQueueSubmit2(gpu.queue, 1, &si, slot->done), "vkQueueSubmit2");
    }
    void publish(Out& o, const gx2::Frame& f, float between, Clock::time_point due) {
        const std::lock_guard g(published_mutex);
        Pictures p;
        p.tv = {o.tv.image, o.tv.view, o.tv.width, o.tv.height, float(f.tv_width) / float(f.tv_height), f.tv_height};
        if (o.drc.image && o.drc.layout == VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL) p.drc = {o.drc.image, o.drc.view, o.drc.width, o.drc.height, 854.0f / 480.0f, 480};
        p.frame = f.number;
        p.draws = made_draws;
        p.picture = o.picture = ++pictures_made;
        p.between = between;
        published = p;
        // In the order they're due (the frame itself is queued first, due at
        // the end of the pictures leading up to it, which come after it).
        auto at = queue.end();
        while (at != queue.begin() && std::prev(at)->due > due) --at;
        queue.insert(at, {p, due});
    }

    // When the pictures are due. Each of the game's frames arrives (render)
    // about a thirtieth of a second after the last. The pictures made from
    // it and the frame before fill the refreshes from the frame before's
    // ends_at to its own: its arrival (smoothed) plus `lead` (until the first
    // of them can be on the screen) plus one interval. In that span they go
    // from 1 - delay of the way from the frame before to this one, to 2 -
    // delay: with `delay` 1 (Options::interpolate_delay) from the frame
    // before to this one, all between, this frame on the screen an interval
    // after it could be (what interpolating costs); with less, this frame
    // shown that much sooner and the pictures after it carried on as the
    // motion was (extrapolated), until the next frame's take over.
    Clock::time_point arrived{}, last_arrival{}, ends_at{}, prev_ends_at{};
    double delay = 0.25;
    std::vector<double> ready;  // the last frames' arrival to their first picture between done on the GPU (ms)
    // When this frame is due itself: `delay` of the way through its span.
    Clock::time_point real_due() const {
        if (prev_ends_at == Clock::time_point{}) return ends_at - of_ms(interval_ms * (1.0 - delay));
        return prev_ends_at + of_ms(ms_of(ends_at - prev_ends_at) * delay);
    }
    std::vector<double> intervals;
    double interval_ms = 1000.0 / 30.0;
    double record_ms = 12, between_ms = 5, apply_ms = 0.3, last_lead = 0;  // averages (ms): recording a frame, the GPU's drawing a picture between, the blend
    uint32_t every = 1;  // refreshes each picture between is shown for (2: every other refresh), as the GPU's time allows
    Clock::time_point refresh_at{}, anchor{};  // a refresh (under options_mutex), and the one the picture grid counts from
    double refresh_ms = 1000.0 / 60.0;
    uint64_t made_between = 0, dropped_between = 0, cuts = 0;
    static double ms_of(Clock::duration d) { return std::chrono::duration<double, std::milli>(d).count(); }
    static Clock::duration of_ms(double ms) { return std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double, std::milli>(ms)); }
    void arrive(Clock::time_point now) {
        if (last_arrival != Clock::time_point{}) {
            const double d = ms_of(now - last_arrival);
            if (d > 4 && d < 250) {
                intervals.push_back(d);
                if (intervals.size() > 9) intervals.erase(intervals.begin());
                std::vector<double> sorted = intervals;
                std::sort(sorted.begin(), sorted.end());
                interval_ms = sorted[sorted.size() / 2];
            }
        }
        last_arrival = now;
        const Clock::time_point predicted = arrived + of_ms(interval_ms);
        if (arrived == Clock::time_point{} || std::fabs(ms_of(now - predicted)) > interval_ms / 2) arrived = now;  // a late frame, or the first
        else arrived = predicted + (now - predicted) / 10;
        double period;
        {
            const std::lock_guard g(options_mutex);
            period = refresh_ms;
            delay = std::clamp(double(wanted.interpolate_delay), 0.0, 1.0);
        }
        // Until the first picture can be on the screen: how long the last
        // frames took to have their first picture drawn (all but the slowest
        // fifth: one of those is shown a refresh late), then one refresh (the window presents a refresh ahead) and
        // a millisecond. Before there are enough of them, the averages added up.
        double lead = record_ms + between_ms + period + 3.0;
        if (ready.size() >= 5) {
            std::vector<double> sorted = ready;
            std::sort(sorted.begin(), sorted.end());
            lead = sorted[std::min(sorted.size() - 1, sorted.size() * 8 / 10)] + period + 1.0;
        }
        lead = std::clamp(lead, 6.0, 80.0);
        last_lead = lead;
        prev_ends_at = ends_at;
        ends_at = arrived + of_ms(lead + interval_ms);
        if (prev_ends_at != Clock::time_point{} && ends_at <= prev_ends_at) ends_at = prev_ends_at + of_ms(1);
    }

    // The pictures between the frame before and this one, at the refreshes
    // they fill: the values blended (Plan::apply) over this frame's uploads
    // and its commands submitted again, each copied out and queued.
    const uint64_t dump_between = [] {
        const char* e = std::getenv("QILIN_DUMP_BETWEEN");
        return e && *e ? std::strtoull(e, nullptr, 10) : 0ull;
    }();
    // QILIN_DUMP_BETWEEN=n (with QILIN_DUMP_DIR): frames n-1, n and n+1, and
    // the pictures between them, each read back as it's made (frame<f>.ppm,
    // between<f>_<alpha>.ppm: alpha of the way from frame f-1 to f).
    bool dumping_between(uint64_t f) const { return dump_between && f + 1 >= dump_between && f <= dump_between + 1; }
    VkCommandPool dump_pool = VK_NULL_HANDLE;
    VkCommandPool read_back_pool = VK_NULL_HANDLE;  // Renderer::read_back's (the main thread's)
    void save_picture(const Picture& p, const std::string& name) {
        if (!dump_pool) {
            VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
            pci.queueFamilyIndex = gpu.family;
            check(vkCreateCommandPool(gpu.device, &pci, nullptr, &dump_pool), "vkCreateCommandPool");
        }
        {
            const std::lock_guard q(host::queue_mutex());
            vkQueueWaitIdle(gpu.queue);
        }
        check(vkResetCommandPool(gpu.device, dump_pool, 0), "vkResetCommandPool");
        VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        ai.commandPool = dump_pool;
        ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        ai.commandBufferCount = 1;
        VkCommandBuffer c;
        check(vkAllocateCommandBuffers(gpu.device, &ai, &c), "vkAllocateCommandBuffers");
        {
            Block out = make_block(VkDeviceSize(p.width) * p.height * 4);
            VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
            bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
            check(vkBeginCommandBuffer(c, &bi), "vkBeginCommandBuffer");
            VkBufferImageCopy copy{};
            copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            copy.imageExtent = {p.width, p.height, 1};
            vkCmdCopyImageToBuffer(c, p.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, out.buffer, 1, &copy);
            check(vkEndCommandBuffer(c), "vkEndCommandBuffer");
            VkCommandBufferSubmitInfo cbi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
            cbi.commandBuffer = c;
            VkSubmitInfo2 si{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
            si.commandBufferInfoCount = 1;
            si.pCommandBufferInfos = &cbi;
            {
                const std::lock_guard q(host::queue_mutex());
                check(vkQueueSubmit2(gpu.queue, 1, &si, VK_NULL_HANDLE), "vkQueueSubmit2");
                vkQueueWaitIdle(gpu.queue);
            }
            std::ofstream file(qilin::native_path(dump_folder() + "/" + name + ".ppm"), std::ios::binary);
            file << "P6\n" << p.width << " " << p.height << "\n255\n";
            for (uint32_t i = 0; i < p.width * p.height; ++i) file.write(reinterpret_cast<const char*>(out.mapped + 4 * i), 3);
            vkDestroyBuffer(gpu.device, out.buffer, nullptr);
            vkFreeMemory(gpu.device, out.memory, nullptr);
        }
        rt::log("renderer: %s saved in %s", name.c_str(), dump_folder().c_str());
    }
    // The frame itself, recorded but not yet submitted (render_frame): drawn
    // after the pictures between, which are shown before it.
    struct {
        bool waiting = false;
        Out* out = nullptr;
        VkCommandBuffer copy = VK_NULL_HANDLE;
    } real;
    bool slot_busy = false;  // something submitted on the slot's fence since render_frame reset it
    // The GPU done with what was submitted on the slot (the pictures
    // between). Meanwhile (`serving`: in in_between) the next frame's parts
    // are carried out as they come, into its own slot; the time they took
    // is returned (ms).
    bool serving = false;
    double wait_slot() {
        if (!slot_busy) return 0;
        double served = 0;
        if (serving) {
            Slot* const s = slot;
            const uint64_t n = frame;
            // (Slices of about half a millisecond, so the next picture
            // isn't held up long once the GPU is done.)
            constexpr size_t kSlice = 1024;
            for (;;) {
                const VkResult r = vkWaitForFences(gpu.device, 1, &s->done, VK_TRUE, parts_left() ? 0 : 250'000);  // (a quarter of a millisecond)
                if (r == VK_SUCCESS) break;
                if (r != VK_TIMEOUT) check(r, "vkWaitForFences");
                const auto t0 = Clock::now();
                gx2::Frame p;
                const bool more = gx2::next_part(p);
                if (!more && !parts_left()) continue;
                if (more) add_part(p);
                run_parts(kSlice);
                slot = s, cmd = s->cmd, frame = n;
                served += ms_of(Clock::now() - t0);
            }
        } else {
            check(vkWaitForFences(gpu.device, 1, &slot->done, VK_TRUE, UINT64_MAX), "vkWaitForFences");
        }
        check(vkResetFences(gpu.device, 1, &slot->done), "vkResetFences");
        slot_busy = false;
        return served;
    }
    void note_ready() {
        ready.push_back(ms_of(Clock::now() - last_arrival));
        if (ready.size() > 30) ready.erase(ready.begin());
    }
    Clock::time_point real_at{};  // the refresh the frame itself fills (in_between), if one does
    // (blended: the values blended over frame `cur`'s, to be put back.)
    void submit_real(const gx2::Frame& f, bool blended, uint32_t cur = 0) {
        if (!real.waiting) return;
        real.waiting = false;
        wait_slot();
        if (blended) plan.restore(iframes[cur]);
        submit(slot->cmd, real.copy);
        slot_busy = true;
        if (real.out) {
            publish(*real.out, f, 1.0f, real_at != Clock::time_point{} ? real_at : real_due());
            if (dumping_between(f.number)) save_picture(real.out->tv, "frame" + std::to_string(f.number));
        }
    }
    void in_between(const gx2::Frame& f) {
        const uint32_t cur = inewest, prev = (inewest + 2) % 3, before = (inewest + 1) % 3;
        real_at = {};
        if (inumber[prev] != f.number - 1 || prev_ends_at == Clock::time_point{}) return submit_real(f, false);
        const auto t0 = Clock::now();
        istats = plan.build(iframes[cur], iframes[prev], inumber[before] == f.number - 2 ? &iframes[before] : nullptr);
        if (istats.cut) ++cuts;
        // The refreshes to fill.
        Clock::time_point at;
        double period;
        {
            const std::lock_guard g(options_mutex);
            at = refresh_at, period = refresh_ms;
        }
        const Clock::time_point now = Clock::now();
        if (at == Clock::time_point{}) at = now;
        if (anchor == Clock::time_point{}) anchor = at;
        {
            const double k = ms_of(at - anchor) / period;
            if (std::fabs(k - std::round(k)) > 0.25) anchor = at;  // the display's phase moved: count from where it is now
        }
        const double window = ms_of(ends_at - prev_ends_at);
        struct Wanted {
            Clock::time_point due;
            float alpha;
        };
        // The refreshes in this frame's span, every m-th: one picture each,
        // but the one nearest the frame's own moment (within half a step) is
        // the frame itself (`real_at`), and none at all nearly at the frame
        // before (shown there).
        Clock::time_point frame_at{};
        const auto pictures_at = [&](uint32_t m) {
            std::vector<Wanted> w;
            frame_at = {};
            if (window <= period) return w;
            const double step = double(m) * period / window;  // in alpha
            float nearest = 1e9f;
            for (int64_t k = int64_t(std::ceil(ms_of(prev_ends_at - anchor) / period + 0.05));; ++k) {
                const Clock::time_point t = anchor + of_ms(double(k) * period);
                if (t >= ends_at - of_ms(period / 4)) break;
                if (((k % int64_t(m)) + int64_t(m)) % int64_t(m)) continue;
                const float alpha = float(1.0 - delay + ms_of(t - prev_ends_at) / window);
                if (alpha < 0.1f) continue;
                w.push_back({t, alpha});
                if (std::fabs(alpha - 1.0f) < nearest) nearest = std::fabs(alpha - 1.0f), frame_at = t;
            }
            if (nearest <= step / 2) {
                std::erase_if(w, [&](const Wanted& x) { return x.due == frame_at; });
            } else {
                frame_at = {};
            }
            return w;
        };
        // What the GPU can afford: a picture between costs its drawing and the
        // blend, and all of them must fit in the frame's interval beside the
        // frame's own (its recording and drawing; the next frame's parts are
        // carried out while the GPU draws them: wait_slot). Each shown for
        // two refreshes (or more) if one each doesn't fit.
        std::vector<Wanted> wanted_pictures;
        if (!istats.cut && !plan.empty()) {
            // (The frame's own drawing, after them, costs about as much as one.)
            const double cost = between_ms + apply_ms + 0.3, room = interval_ms - record_ms - between_ms - 1.0;
            for (every = 1;; ++every) {
                wanted_pictures = pictures_at(every);
                if (double(wanted_pictures.size()) * cost <= room || every == 4) break;
            }
        }
        const double planned = ms_of(Clock::now() - t0);
        bool first = true;
        const bool dumping = dumping_between(f.number);  // (the read-backs make it late: made regardless, at quarters)
        real_at = istats.cut || plan.empty() ? Clock::time_point{} : frame_at;
        if (dumping && !istats.cut && !plan.empty()) wanted_pictures = {{ends_at, 0.25f}, {ends_at, 0.5f}, {ends_at, 0.75f}, {ends_at, 1.25f}};
        bool made_any = false;
        serving = true;
        for (const Wanted& w : wanted_pictures) {
            if (gx2::frame_waiting() && !dumping) {  // the next frame first
                ++dropped_between;
                break;
            }
            if (Clock::now() > w.due - of_ms(period * 0.5) && !dumping) {  // too late for its refresh
                ++dropped_between;
                continue;
            }
            Out* o = take_out(made_index);
            if (!o) {
                ++dropped_between;
                continue;
            }
            // The GPU done with the last picture (its uploads are written over next).
            if (slot_busy) {
                const auto waited = Clock::now();
                const double served = wait_slot();
                between_ms += 0.1 * (ms_of(Clock::now() - waited) - served - between_ms);
                if (first) note_ready();
                first = false;
            }
            const auto blend = Clock::now();
            plan.apply(iframes[cur], iframes[prev], w.alpha);
            apply_ms += 0.1 * (ms_of(Clock::now() - blend) - apply_ms);
            submit(slot->cmd, copy_out(*o, made_index));
            slot_busy = made_any = true;
            publish(*o, f, w.alpha, w.due);
            if (dumping) {
                char name[64];
                std::snprintf(name, sizeof name, "between%llu_%.2f", static_cast<unsigned long long>(f.number), double(w.alpha));
                save_picture(o->tv, name);
            }
            ++made_between;
        }
        // The frame itself, its own values back; when the first picture was
        // done (if it's still the only one), for the lead.
        if (made_any && first) {
            const auto waited = Clock::now();
            const double served = wait_slot();
            between_ms += 0.1 * (ms_of(Clock::now() - waited) - served - between_ms);
            note_ready();
        }
        submit_real(f, made_any, cur);
        serving = false;
        if (f.number % 300 == 0) {
            rt::log("renderer: interpolation: %llu pictures between frames in the last 300 (%llu not made in time), %llu cuts; each shown for %u "
                    "refresh%s of %.2f ms; the game's frames %.1f ms apart; recording %.1f ms after the frame came (and %.1f before, as it was recorded), the GPU %.1f ms a picture, the first on the screen "
                    "%.1f ms after its frame came (delay %.0f%% of a frame), "
                    "the plan %.2f ms and each blend %.2f; the last frame: %zu of %zu draws matched, %zu vectors and %zu turns blended, %zu values held",
                    static_cast<unsigned long long>(made_between), static_cast<unsigned long long>(dropped_between),
                    static_cast<unsigned long long>(cuts), every, every == 1 ? "" : "es", period, interval_ms, record_ms, parts_ms, between_ms, last_lead, delay * 100.0,
                    planned, apply_ms, istats.matched, istats.draws, istats.vectors, istats.turned, istats.held);
            {
                const std::lock_guard g(published_mutex);
                rt::log("renderer: interpolation: of %llu refreshes, %llu showed the picture before again; %llu pictures made were never shown",
                        static_cast<unsigned long long>(refreshes), static_cast<unsigned long long>(repeats),
                        static_cast<unsigned long long>(skipped_pictures));
                refreshes = repeats = skipped_pictures = 0;
            }
            made_between = dropped_between = cuts = 0;
        }
    }

    void render(const gx2::Frame& f) {
        const Clock::time_point start = Clock::now();
        double since = 0;  // since the last frame came
        if (last_swap != Clock::time_point{}) {
            const double ms = since = std::chrono::duration<double, std::milli>(start - last_swap).count();
            sum_frame += ms, max_frame = std::max(max_frame, ms), ++timed;
        }
        last_swap = start;
        if (options.interpolate || wanted_interpolate()) arrive(start);
        render_frame(f);
        record_ms += 0.1 * (ms_of(Clock::now() - start) - record_ms);
        parts_ms += 0.1 * (part_ms - parts_ms);
        if (interpolating && made_tv) in_between(f);  // (which submits the frame itself, after the pictures before it)
        run_parts(SIZE_MAX);  // (the next frame's, any left by in_between)
        kept.in_use = false;
        frame_memory = nullptr;
        const double took = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
        sum_render += took;
        // A frame that took the renderer long: what it made (the hitches in play).
        if (took > 50.0 || since > 60.0)
            rt::log("renderer: frame %llu came %.0f ms after the last, took %.0f ms: %u pipelines made in %.0f ms, %u shaders read in %.0f ms, %u textures in %.0f ms",
                    static_cast<unsigned long long>(f.number), since, took, account.pipelines, account.pipeline_ms, account.shaders, account.shader_ms, account.textures,
                    account.texture_ms);
        if (f.number % 300 == 1 && timed) {
            rt::log("renderer: frames %.1f ms on average (%.0f fps; the slowest %.1f ms): the renderer %.1f ms of it on the CPU, "
                    "%.1f ms of that waiting for the GPU; the rest is the game's own code",
                    sum_frame / timed, 1000.0 * timed / sum_frame, max_frame, sum_render / timed, sum_wait / timed);
            sum_frame = sum_render = sum_wait = max_frame = 0, timed = 0;
        }
    }

    // A frame carried out as the game records it (part(), from gx2's parts
    // before its swap): begun with its first part, finished by render()
    // with the rest once it's handed over.
    uint64_t live = 0;             // its number (0: none)
    size_t live_done = 0;          // its commands carried out so far
    std::deque<gx2::Frame> parts;  // kept until it's finished (their commands point into their words)
    double part_ms = 0;            // this frame's parts' time (ms)
    double parts_ms = 0;           // and its average
    // The frame being carried out as the current one (slot, cmd, frame),
    // after in_between carried out a part of the next one meanwhile.
    void enter_live() {
        slot = &slots[live % kSlots];
        cmd = slot->cmd;
        frame = live;
    }
    // The game's writes to textures' memory to be looked at again before a
    // stale texture is used (note_writes): once for each part, as the game
    // goes on writing while its frame is recorded. Every write before an
    // invalidation in a part came before the part was taken.
    bool rewatch = false;
    bool tv_new = false, drc_new = false;  // the frame copied a picture to the television's, the GamePad's scan buffer

    // A part, carried out now (but while in_between waits for the GPU, a
    // slice at a time: wait_slot).
    void part(gx2::Frame& p) {
        add_part(p);
        run_parts(SIZE_MAX);
    }
    void add_part(gx2::Frame& p) {
        if (live != p.number) {
            if (live)
                rt::fatal(nullptr, "renderer: frame %llu's commands came before frame %llu's end", static_cast<unsigned long long>(p.number),
                          static_cast<unsigned long long>(live));
            begin_frame(p);
            live = p.number, live_done = 0;
            part_next = part_at = 0;
        }
        parts.push_back(std::move(p));
    }
    // The parts' commands not yet carried out (parts[part_next] from
    // part_at on): up to `most` of them. Whether any are left.
    size_t part_next = 0, part_at = 0;
    bool parts_left() const { return live && part_next < parts.size(); }
    bool run_parts(size_t most) {
        if (!parts_left()) return false;
        const Clock::time_point t0 = Clock::now();
        enter_live();
        // The game's memory as it is (not the frame before's kept copies, there while its pictures are made).
        const gx2::FrameMemory* const was_memory = std::exchange(frame_memory, nullptr);
        const bool was_kept = std::exchange(kept.in_use, false);
        while (most && part_next < parts.size()) {
            const gx2::Frame& q = parts[part_next];
            if (part_at == 0 && part_next > 0) rewatch = true;  // (a part taken since the writes were looked at)
            const size_t to = std::min(q.commands.size(), part_at + std::min(most, q.commands.size()));
            run_commands(q, part_at, to);
            live_done += to - part_at, most -= to - part_at;
            part_at = to;
            if (part_at == q.commands.size()) ++part_next, part_at = 0;
        }
        frame_memory = was_memory, kept.in_use = was_kept;
        part_ms += ms_of(Clock::now() - t0);
        return parts_left();
    }

    void render_frame(const gx2::Frame& f) {
        size_t from = 0;
        if (live == f.number) {
            run_parts(SIZE_MAX);
            enter_live();
            if (f.streamed != live_done)
                rt::fatal(nullptr, "renderer: frame %llu: %zu of its commands carried out before its swap, %zu given", static_cast<unsigned long long>(f.number),
                          live_done, f.streamed);
            from = f.streamed;
            rewatch = true;
        } else {
            if (live)
                rt::fatal(nullptr, "renderer: frame %llu handed over while frame %llu was being carried out", static_cast<unsigned long long>(f.number),
                          static_cast<unsigned long long>(live));
            begin_frame(f);
        }
        run_commands(f, from, f.commands.size());
        live = 0;
        finish_frame(f);
        parts.clear();
        part_next = part_at = 0;
    }

    void begin_frame(const gx2::Frame& f) {
        const uint32_t index = static_cast<uint32_t>(f.number % kSlots);
        account = {};
        part_ms = 0;
        rewatch = false;
        slot = &slots[index];
        frame = f.number;
        const Clock::time_point wait_start = Clock::now();
        check(vkWaitForFences(gpu.device, 1, &slot->done, VK_TRUE, UINT64_MAX), "vkWaitForFences");
        sum_wait += std::chrono::duration<double, std::milli>(Clock::now() - wait_start).count();
        check(vkResetFences(gpu.device, 1, &slot->done), "vkResetFences");
        check(vkResetCommandPool(gpu.device, slot->pool, 0), "vkResetCommandPool");
        check(vkResetDescriptorPool(gpu.device, slot->descriptors, 0), "vkResetDescriptorPool");
        for (auto& [k, x] : retired[index].keyed) destroy(x);
        retired[index].keyed.clear();
        for (Target& t : retired[index].targets) destroy_target(t);
        retired[index].targets.clear();
        take_options(index);
        note_writes();
        for (Block& b : slot->blocks) b.used = 0;
        slot->block = 0;
        uploaded.clear();
        uploaded_words.clear();
        sets_this_frame.clear();
        slot->copies_used = 0;
        cmd = slot->cmd;
        // With interpolation the frame's commands are submitted again for each
        // picture between (in_between), each time with values blended. Not
        // for a frame dump (as the game drew it).
        interpolating = options.interpolate && !std::getenv("QILIN_DUMP_FRAME");
        {
            const std::lock_guard g(options_mutex);
            if (!dump_wanted.empty()) interpolating = false;
        }
        if (interpolating) {
            inewest = (inewest + 1) % 3;
            iframe().clear();
            inumber[inewest] = f.number;
            word_regions.clear();
        } else {
            inumber.fill(0);
        }
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        bi.flags = interpolating ? 0 : VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        check(vkBeginCommandBuffer(cmd, &bi), "vkBeginCommandBuffer");
        have_dynamic = false;
        if (!dummies_ready) make_dummies();
        {
            const Upload z = upload(256);
            std::memset(z.p, 0, 256);
            zeros = z.address;
        }
        draws = skipped = 0;
        static const uint64_t dump_at = [] {
            const char* e = std::getenv("QILIN_DUMP_FRAME");
            return e && *e ? std::strtoull(e, nullptr, 10) : 0ull;
        }();
        logging = dump_at && f.number == dump_at;
        probing = logging && !probe_pixels().empty();
        if (probing) {
            if (!probe_pool) {
                VkQueryPoolCreateInfo qi{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
                qi.queryType = VK_QUERY_TYPE_OCCLUSION;
                qi.queryCount = kProbes;
                check(vkCreateQueryPool(gpu.device, &qi, nullptr, &probe_pool), "vkCreateQueryPool");
            }
            vkCmdResetQueryPool(cmd, probe_pool, 0, kProbes);
            probe_draws.clear();
        }
        {
            const std::lock_guard g(options_mutex);
            if (!dump_wanted.empty()) {
                dump_dir = std::exchange(dump_wanted, {});
                std::error_code ec;
                std::filesystem::create_directories(qilin::native_path(dump_dir), ec);
                logging = true;
            }
        }
        draw_log.clear();
        tv_new = drc_new = false;
    }

    // Commands [from, to), into the frame begun.
    void run_commands(const gx2::Frame& f, size_t from, size_t to) {
        const uint32_t index = static_cast<uint32_t>(f.number % kSlots);
        const auto loop_start = std::chrono::steady_clock::now();
        for (size_t at = from; at < to; ++at) {
            const gx2::Command& k = f.commands[at];
            const std::string_view name = k.name;
            const bool is_draw = name == "GX2DrawEx" || name == "GX2DrawIndexedEx";
            const auto command_start = timing && !is_draw ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
            if (logging && !name.starts_with("GX2Draw")) {
                char line[160];
                std::snprintf(line, sizeof line, "  %s %08X %08X %08X %08X\n", k.name, k.r[0], k.r[1], k.r[2], k.r[3]);
                draw_log += line;
            }
            if (name == "GX2ClearColor") {
                if (k.has(0)) clear_colour(copy_of(k, 0, 0x9C), k.f);
            } else if (name == "GX2ClearBuffersEx") {
                // (colour, depth, r, g, b, a, depth value, stencil, flags)
                if (k.has(0)) clear_colour(copy_of(k, 0, 0x9C), k.f);
                if (k.has(1)) clear_depth(copy_of(k, 1, 0xAC), k.f[4], k.r[2], k.r[3]);
            } else if (name == "GX2ClearDepthStencilEx") {
                if (k.has(0)) clear_depth(copy_of(k, 0, 0xAC), k.f[0], k.r[1], k.r[2]);
            } else if (name == "GX2CopyColorBufferToScanBuffer") {
                if (logging && k.has(0)) {
                    const Surface c = buffer_of(&k.data[k.structs[0]]);
                    draw_log += "scan copy " + std::to_string(k.r[1]) + " from " + std::to_string(c.image) + " " + std::to_string(c.width) + "x" + std::to_string(c.height) + "\n";
                }
                copy_to_scan(k, f, index);
            } else if (name == "GX2CopySurface") {
                copy_surface(k);
            } else if (name == "GX2DrawEx") {
                draw(k, false);
            } else if (name == "GX2DrawIndexedEx") {
                draw(k, true);
            } else if (!apply(k, name)) {
                note(std::string(name) + ": not carried out yet");
            }
            if (timing && !is_draw) phase_ms[kOther] += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - command_start).count();
        }
        if (timing) phase_ms[kLoop] += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - loop_start).count();
    }

    // The frame's end: its command buffer ended and submitted (or, with
    // interpolation, kept for in_between).
    void finish_frame(const gx2::Frame& f) {
        const uint32_t index = static_cast<uint32_t>(f.number % kSlots);
        end_pass();
        const auto submit_start = std::chrono::steady_clock::now();
        // The pictures made this frame, ready for the window; a picture not
        // copied to this frame stays as it was.
        for (auto* ring : {&tv, &drc}) {
            Picture& p = (*ring)[index];
            if ((ring == &tv ? tv_new : drc_new) && p.layout != VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL) {
                layout(p.image, VK_IMAGE_ASPECT_COLOR_BIT, p.layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
                p.layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            }
        }
        check(vkEndCommandBuffer(cmd), "vkEndCommandBuffer");
        if (drc_new) last_drc = index;
        made_tv = tv_new, made_index = index, made_draws = draws;
        slot_busy = false;
        if (interpolating && tv_new) {
            // Submitted after the pictures between it and the frame before
            // (in_between, submit_real), copied out to be shown after them.
            real.waiting = true;
            real.out = take_out(index);
            real.copy = real.out ? copy_out(*real.out, index) : VK_NULL_HANDLE;
        } else {
            submit(cmd, VK_NULL_HANDLE);
            const std::lock_guard g(published_mutex);
            if (tv_new) {
                const Picture& p = tv[index];
                published.tv = {p.image, p.view, p.width, p.height, float(f.tv_width) / float(f.tv_height), f.tv_height};  // lines: the game's own
            }
            if (drc_new) {
                const Picture& p = drc[index];
                published.drc = {p.image, p.view, p.width, p.height, 854.0f / 480.0f, 480};
            }
            published.frame = f.number;
            published.draws = draws;
            published.picture = ++pictures_made;
            published.between = 1.0f;
            queue.clear();
            queue.push_back({published, Clock::time_point{}});
        }
        if (timing) {
            phase_ms[kSubmit] += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - submit_start).count();
            if (++phase_frames == 300) {
                const double n = double(phase_frames);
                rt::log("renderer times (ms a frame): the commands %.2f = draws [set-up and targets %.2f, textures %.2f, shader records %.2f, "
                        "begin rendering and pipeline %.2f, dynamic state %.2f, indices and the draw %.2f] + the other commands %.2f; "
                        "ending and submitting %.2f",
                        phase_ms[kLoop] / n, phase_ms[kSetUp] / n, phase_ms[kTextures] / n, phase_ms[kRecords] / n, phase_ms[kBegin] / n, phase_ms[kState] / n,
                        phase_ms[kDraw] / n, phase_ms[kOther] / n, phase_ms[kSubmit] / n);
                std::fill(std::begin(phase_ms), std::end(phase_ms), 0.0);
                phase_frames = 0;
            }
        }
        note_pipelines();
        if (store->made_since_save() && std::chrono::steady_clock::now() - saved_at > std::chrono::seconds(30)) {
            store->save();  // (on the store's worker)
            saved_at = std::chrono::steady_clock::now();
        }
        if (logging) {
            rt::log("renderer: frame %llu saved in %s", static_cast<unsigned long long>(f.number), dump_folder().c_str());
            std::ofstream(qilin::native_path(dump_folder() + "/frame" + std::to_string(f.number) + "_draws.txt")) << draw_log;
            dump(f.number);
            logging = false;
        }
        {
            VkDeviceSize bytes = 0;
            for (const Block& b : slot->blocks) bytes += b.used;
            if (f.number % 300 == 1)
                rt::log("renderer: frame %llu: %llu draws (%llu not), %zu descriptor sets, %llu KB uploaded, %zu pipelines, %zu shaders, %zu textures (%llu read so far)",
                        static_cast<unsigned long long>(f.number), static_cast<unsigned long long>(draws), static_cast<unsigned long long>(skipped),
                        sets_this_frame.size(), static_cast<unsigned long long>(bytes / 1024), store->size(), modules->size(), textures_.size(),
                        static_cast<unsigned long long>(texture_loads));
        }
    }
};

Renderer::Renderer(host::Gpu& gpu, const std::filesystem::path& shader_file, const std::filesystem::path& cache_file,
                   std::span<const uint8_t> built_in)
    : impl_(std::make_unique<Impl>(gpu)) {
    Impl& d = *impl_;
    d.cache_file = cache_file;
    std::string error;
    if (!built_in.empty()) {
        d.shaders = shader_blob::Reader::open(built_in, "the shaders built into the game", error);
        if (!d.shaders) die("the game's shaders: %s", error.c_str());
        rt::log("renderer: %zu shaders, built into the game", d.shaders->size());
    } else {
        d.shaders = shader_blob::Reader::open(shader_file, error);
        if (!d.shaders) die("the game's shaders: %s (the build makes this file beside the executable)", error.c_str());
        rt::log("renderer: %zu shaders in %s", d.shaders->size(), qilin::utf8_path(shader_file).c_str());
    }
    for (const VkFormat f : {VK_FORMAT_D24_UNORM_S8_UINT, VK_FORMAT_D32_SFLOAT_S8_UINT}) {
        VkFormatProperties fp;
        vkGetPhysicalDeviceFormatProperties(gpu.physical, f, &fp);
        if (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) {
            d.d24s8 = f;
            break;
        }
    }
    if (d.d24s8 == VK_FORMAT_UNDEFINED) die("the GPU has neither D24S8 nor D32S8 depth buffers");
    // The descriptor set layout (both stages' sets alike) and the pipeline layout.
    std::vector<VkDescriptorSetLayoutBinding> bindings;
    for (uint32_t i = 0; i < 16; ++i)
        for (const uint32_t base : {abi::kBindingTexture, abi::kBindingDepthTexture})
            bindings.push_back({base + i, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_ALL_GRAPHICS, nullptr});
    VkDescriptorSetLayoutCreateInfo dl{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    dl.bindingCount = static_cast<uint32_t>(bindings.size());
    dl.pBindings = bindings.data();
    check(vkCreateDescriptorSetLayout(gpu.device, &dl, nullptr, &d.set_layout), "vkCreateDescriptorSetLayout");
    const VkDescriptorSetLayout sets[2] = {d.set_layout, d.set_layout};
    const VkPushConstantRange pc{VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16};
    VkPipelineLayoutCreateInfo pl{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pl.setLayoutCount = 2;
    pl.pSetLayouts = sets;
    pl.pushConstantRangeCount = 1;
    pl.pPushConstantRanges = &pc;
    check(vkCreatePipelineLayout(gpu.device, &pl, nullptr, &d.layout_), "vkCreatePipelineLayout");
    // The driver's cache as an earlier run left it (if this device and driver
    // wrote it and it is whole), and the pipelines that run made, made again
    // by the store's worker while the game starts.
    d.store = std::make_unique<PipelineStore>(cache_file, PipelineStore::device_of(gpu.properties), Impl::kPipelineKeyVersion);
    const std::vector<uint8_t> cached = d.store->load_cache();
    VkPipelineCacheCreateInfo pcc{VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
    pcc.initialDataSize = cached.size();
    pcc.pInitialData = cached.empty() ? nullptr : cached.data();
    if (vkCreatePipelineCache(gpu.device, &pcc, nullptr, &d.cache) != VK_SUCCESS) {
        pcc.initialDataSize = 0, pcc.pInitialData = nullptr;  // unreadable: start afresh
        check(vkCreatePipelineCache(gpu.device, &pcc, nullptr, &d.cache), "vkCreatePipelineCache");
    } else if (!cached.empty()) {
        rt::log("renderer: %zu KB of pipelines from earlier runs", cached.size() / 1024);
    }
    // The shaders, read once each (ShaderStore); those of the recorded
    // pipelines by the store's worker, before it makes them.
    d.modules = std::make_unique<ShaderStore>([&d](uint64_t key, std::string& why) {
        const std::lock_guard reading(d.shaders_mutex);
        return d.shaders->find(key, why);
    });
    PipelineStore::Shaders shaders_of{d.modules.get(), [](const PipelineStore::Key& key, std::vector<uint64_t>& out) {
                                          if (key.size() < Impl::kKeyColour) return;
                                          out.push_back(key[Impl::kKeyVs] | uint64_t(key[Impl::kKeyVs + 1]) << 32);
                                          out.push_back(key[Impl::kKeyPs] | uint64_t(key[Impl::kKeyPs + 1]) << 32);
                                      }};
    d.store->start([&d](const PipelineStore::Key& key, bool ahead) { return d.make_pipeline(key, ahead); }, [&d] { return d.cache_data(); },
                   std::move(shaders_of));
    // Samplers: linear and wrapping until the game's (GX2Sampler) are read; and one comparing depth.
    VkSamplerCreateInfo sci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    sci.magFilter = sci.minFilter = VK_FILTER_LINEAR;
    sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
    sci.maxLod = VK_LOD_CLAMP_NONE;
    check(vkCreateSampler(gpu.device, &sci, nullptr, &d.sampler), "vkCreateSampler");
    sci.compareEnable = VK_TRUE;
    sci.compareOp = VK_COMPARE_OP_LESS_OR_EQUAL;
    sci.addressModeU = sci.addressModeV = sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    check(vkCreateSampler(gpu.device, &sci, nullptr, &d.compare_sampler), "vkCreateSampler");
    for (Impl::Slot& s : d.slots) {
        VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        pci.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
        pci.queueFamilyIndex = gpu.family;
        check(vkCreateCommandPool(gpu.device, &pci, nullptr, &s.pool), "vkCreateCommandPool");
        VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        ai.commandPool = s.pool;
        ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        ai.commandBufferCount = 1;
        check(vkAllocateCommandBuffers(gpu.device, &ai, &s.cmd), "vkAllocateCommandBuffers");
        VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        fci.flags = VK_FENCE_CREATE_SIGNALED_BIT;
        check(vkCreateFence(gpu.device, &fci, nullptr, &s.done), "vkCreateFence");
        constexpr uint32_t kSets = 16384;
        const VkDescriptorPoolSize size{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, kSets * 32};
        VkDescriptorPoolCreateInfo dp{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        dp.maxSets = kSets;
        dp.poolSizeCount = 1;
        dp.pPoolSizes = &size;
        check(vkCreateDescriptorPool(gpu.device, &dp, nullptr, &s.descriptors), "vkCreateDescriptorPool");
    }
}

Renderer::~Renderer() {
    Impl& d = *impl_;
    {
        const std::lock_guard q(host::queue_mutex());
        vkDeviceWaitIdle(d.gpu.device);
    }
    VkDevice dev = d.gpu.device;
    for (auto& [key, t] : d.targets) d.destroy_target(t);
    for (auto& r : d.retired)
        for (Impl::Target& t : r.targets) d.destroy_target(t);
    std::vector<Impl::Picture*> pictures;
    for (auto* ring : {&d.tv, &d.drc})
        for (Impl::Picture& p : *ring) pictures.push_back(&p);
    for (Impl::Out& o : d.outs) pictures.push_back(&o.tv), pictures.push_back(&o.drc);
    for (Impl::Picture* pp : pictures)
        if (Impl::Picture& p = *pp; p.image) {
                vkDestroyImageView(dev, p.view, nullptr);
                vkDestroyImage(dev, p.image, nullptr);
                vkFreeMemory(dev, p.memory, nullptr);
            }
    for (Impl::Slot& s : d.slots) {
        for (Impl::Block& b : s.blocks) {
            vkDestroyBuffer(dev, b.buffer, nullptr);
            vkFreeMemory(dev, b.memory, nullptr);
        }
        vkDestroyDescriptorPool(dev, s.descriptors, nullptr);
        vkDestroyFence(dev, s.done, nullptr);
        vkDestroyCommandPool(dev, s.pool, nullptr);
    }
    for (auto& [k, x] : d.textures_) d.destroy(x);
    for (auto& r : d.retired)
        for (auto& [k, x] : r.keyed) d.destroy(x);
    for (const Impl::PoolBlock& b : d.pool) vkFreeMemory(dev, b.memory, nullptr);
    for (auto& [k, v] : d.samplers_) vkDestroySampler(dev, v, nullptr);
    d.store->stop();  // (the worker stopped, the files written a last time)
    for (VkPipeline p : d.store->all()) vkDestroyPipeline(dev, p, nullptr);
    for (VkImageView v : {d.dummy_view, d.dummy_depth_view})
        if (v) vkDestroyImageView(dev, v, nullptr);
    for (VkImage i : {d.dummy, d.dummy_depth})
        if (i) vkDestroyImage(dev, i, nullptr);
    for (VkDeviceMemory m : {d.dummy_memory, d.dummy_depth_memory})
        if (m) vkFreeMemory(dev, m, nullptr);
    vkDestroySampler(dev, d.sampler, nullptr);
    vkDestroySampler(dev, d.compare_sampler, nullptr);
    if (d.probe_pool) vkDestroyQueryPool(dev, d.probe_pool, nullptr);
    if (d.dump_pool) vkDestroyCommandPool(dev, d.dump_pool, nullptr);
    if (d.read_back_pool) vkDestroyCommandPool(dev, d.read_back_pool, nullptr);
    vkDestroyPipelineCache(dev, d.cache, nullptr);
    vkDestroyPipelineLayout(dev, d.layout_, nullptr);
    vkDestroyDescriptorSetLayout(dev, d.set_layout, nullptr);
}

void Renderer::render(const gx2::Frame& frame) { impl_->render(frame); }

void Renderer::part(gx2::Frame& part) { impl_->part(part); }

bool Renderer::capture(const gx2::Frame& frame) { return impl_->capture(frame); }

void Renderer::set_options(const Options& o) {
    const std::lock_guard g(impl_->options_mutex);
    impl_->wanted = o;
}

void Renderer::dump_next(const std::filesystem::path& folder) {
    const std::lock_guard g(impl_->options_mutex);
    impl_->dump_wanted = qilin::utf8_path(folder);
}

Renderer::Pictures Renderer::latest() const {
    const std::lock_guard g(impl_->published_mutex);
    return impl_->published;
}

// A picture as shown (left in TRANSFER_SRC_OPTIMAL by the renderer and the
// display alike), copied out through a buffer the CPU can read. Its own
// command pool and buffer, so that nothing of the renderer's thread is
// touched; a failure is logged and gives false, never a stop (a capture for a
// report mustn't end the game it reports on).
bool Renderer::read_back(const qilin::host::Display::Drawn& picture, std::vector<uint8_t>& rgba) {
    Impl& d = *impl_;
    rgba.clear();
    if (!picture.image || !picture.width || !picture.height) return false;
    const VkDevice dev = d.gpu.device;
    const VkDeviceSize bytes = VkDeviceSize(picture.width) * picture.height * 4;
    auto failed = [](VkResult r, const char* what) {
        if (r >= 0) return false;
        rt::log("renderer: the picture can't be read back (%s: %d)", what, int(r));
        return true;
    };
    if (!d.read_back_pool) {
        VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        pci.queueFamilyIndex = d.gpu.family;
        if (failed(vkCreateCommandPool(dev, &pci, nullptr, &d.read_back_pool), "vkCreateCommandPool")) return false;
    }
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkCommandBuffer c = VK_NULL_HANDLE;
    bool ok = false;
    [&] {
        VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bci.size = bytes;
        bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        if (failed(vkCreateBuffer(dev, &bci, nullptr, &buffer), "vkCreateBuffer")) return;
        VkMemoryRequirements req;
        vkGetBufferMemoryRequirements(dev, buffer, &req);
        VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        mai.allocationSize = req.size;
        mai.memoryTypeIndex = d.gpu.memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        if (failed(vkAllocateMemory(dev, &mai, nullptr, &memory), "vkAllocateMemory")) return;
        if (failed(vkBindBufferMemory(dev, buffer, memory, 0), "vkBindBufferMemory")) return;
        if (failed(vkResetCommandPool(dev, d.read_back_pool, 0), "vkResetCommandPool")) return;
        VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        ai.commandPool = d.read_back_pool;
        ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        ai.commandBufferCount = 1;
        if (failed(vkAllocateCommandBuffers(dev, &ai, &c), "vkAllocateCommandBuffers")) return;
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        if (failed(vkBeginCommandBuffer(c, &bi), "vkBeginCommandBuffer")) return;
        // After whatever the queue had before (the frame drawn, the present's sampling).
        VkMemoryBarrier2 before{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
        before.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        before.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
        before.dstStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
        before.dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT;
        VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        dep.memoryBarrierCount = 1, dep.pMemoryBarriers = &before;
        vkCmdPipelineBarrier2(c, &dep);
        VkBufferImageCopy copy{};
        copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        copy.imageExtent = {picture.width, picture.height, 1};
        vkCmdCopyImageToBuffer(c, picture.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buffer, 1, &copy);
        VkMemoryBarrier2 after{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
        after.srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
        after.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
        after.dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT;
        after.dstAccessMask = VK_ACCESS_2_HOST_READ_BIT;
        dep.pMemoryBarriers = &after;
        vkCmdPipelineBarrier2(c, &dep);
        if (failed(vkEndCommandBuffer(c), "vkEndCommandBuffer")) return;
        VkCommandBufferSubmitInfo cbi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
        cbi.commandBuffer = c;
        VkSubmitInfo2 si{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
        si.commandBufferInfoCount = 1;
        si.pCommandBufferInfos = &cbi;
        {
            const std::lock_guard q(host::queue_mutex());
            if (failed(vkQueueSubmit2(d.gpu.queue, 1, &si, VK_NULL_HANDLE), "vkQueueSubmit2")) return;
            if (failed(vkQueueWaitIdle(d.gpu.queue), "vkQueueWaitIdle")) return;
        }
        void* mapped = nullptr;
        if (failed(vkMapMemory(dev, memory, 0, VK_WHOLE_SIZE, 0, &mapped), "vkMapMemory")) return;
        const auto* p = static_cast<const uint8_t*>(mapped);
        rgba.assign(p, p + bytes);
        vkUnmapMemory(dev, memory);
        ok = true;
    }();
    if (buffer) vkDestroyBuffer(dev, buffer, nullptr);
    if (memory) vkFreeMemory(dev, memory, nullptr);
    return ok;
}

Renderer::Pictures Renderer::due(std::chrono::steady_clock::time_point when) {
    Impl& d = *impl_;
    const std::lock_guard g(d.published_mutex);
    while (d.queue.size() > 1 && d.queue[1].due <= when) {
        if (d.queue.front().pics.picture != d.picture_shown) ++d.skipped_pictures;
        d.queue.pop_front();
    }
    ++d.refreshes;
    if (d.queue.empty()) return d.published;
    // Nothing due yet: the one shown so far, if there is one.
    if (d.queue.front().due > when && d.picture_shown) return ++d.repeats, d.shown;
    if (d.queue.front().pics.picture == d.picture_shown) ++d.repeats;
    d.picture_shown = d.queue.front().pics.picture;
    return d.shown = d.queue.front().pics;
}

void Renderer::set_refresh(std::chrono::steady_clock::time_point at, double period_ms) {
    const std::lock_guard g(impl_->options_mutex);
    impl_->refresh_at = at;
    if (period_ms > 2 && period_ms < 100) impl_->refresh_ms = period_ms;
}

}  // namespace windwaker
