#include "renderer.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <tuple>

#include "qilin/rt/system.hpp"

namespace windwaker {

using namespace qilin;
using host::check;
using host::die;

namespace {

// ---------------------------------------------------------------- GX2's structures (wut's layouts)

// GX2Surface (0x74 bytes); GX2ColorBuffer and GX2DepthBuffer start with one,
// then the view: its mip level (0x74), first slice (0x78), slices (0x7C).
// Read from a command's copy of the structure (gx2.hpp).
struct Surface {
    uint32_t dim, width, height, depth, levels, format, aa, use, image, tile, pitch;
    uint32_t view_mip = 0, view_slice = 0, view_slices = 1;
};
Surface read_surface(const gx2::Command& k, int which) {
    auto w = [&](uint32_t o) { return k.word(which, o); };
    Surface s{};
    s.dim = w(0x00), s.width = w(0x04), s.height = w(0x08);
    s.depth = std::max<uint32_t>(w(0x0C), 1), s.levels = std::max<uint32_t>(w(0x10), 1);
    s.format = w(0x14), s.aa = w(0x18), s.use = w(0x1C);
    s.image = w(0x24), s.tile = w(0x30), s.pitch = w(0x3C);
    return s;
}
Surface read_buffer(const gx2::Command& k, int which) {  // a colour or depth buffer: the surface and its view
    Surface s = read_surface(k, which);
    s.view_mip = k.word(which, 0x74), s.view_slice = k.word(which, 0x78);
    s.view_slices = std::max<uint32_t>(k.word(which, 0x7C), 1);
    return s;
}

// GX2SurfaceFormat to Vulkan, for the formats drawn into. Depth formats
// are chosen at start (the 24-bit ones aren't on every GPU).
enum class Kind : uint8_t { Float, Uint, Sint, Depth, DepthStencil };
struct Format {
    VkFormat vk;
    Kind kind;
};

}  // namespace

// ---------------------------------------------------------------- the renderer's state

struct Renderer::Impl {
    host::Gpu& gpu;
    VkFormat d24s8 = VK_FORMAT_UNDEFINED;  // the GPU's best match for D24S8 and its relatives

    // The game's colour and depth buffers as images, by the memory they
    // stand for and their shape. Kept in GENERAL layout between uses.
    struct Target {
        VkImage image = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        Format format{};
        uint32_t width = 0, height = 0, levels = 1, layers = 1;
        VkImageAspectFlags aspect = VK_IMAGE_ASPECT_COLOR_BIT;
    };
    using Key = std::tuple<uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t>;  // image, format, w, h, layers, levels
    std::map<Key, Target> targets;

    // The two pictures: three of each in turn, so the window can show one
    // while the next is made. RGBA8, UNORM or sRGB as the game's buffer is,
    // with a UNORM view for the window (it shows the bits, as the console's
    // display does).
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

    // Each slot's command buffer, and its fence (signalled when the GPU has
    // finished that frame).
    struct Slot {
        VkCommandPool pool = VK_NULL_HANDLE;
        VkCommandBuffer cmd = VK_NULL_HANDLE;
        VkFence done = VK_NULL_HANDLE;
    };
    std::array<Slot, kSlots> slots{};

    mutable std::mutex published_mutex;
    Pictures published;

    std::set<std::string> noted;  // things not carried out yet, logged once each

    explicit Impl(host::Gpu& g) : gpu(g) {}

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

    // A full barrier: everything before, then everything after (between the
    // transfer steps of this first renderer; drawing will need finer ones).
    static void barrier(VkCommandBuffer cmd) {
        VkMemoryBarrier2 mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
        mb.srcStageMask = mb.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        mb.srcAccessMask = mb.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
        VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        di.memoryBarrierCount = 1;
        di.pMemoryBarriers = &mb;
        vkCmdPipelineBarrier2(cmd, &di);
    }
    static void layout(VkCommandBuffer cmd, VkImage image, VkImageAspectFlags aspect, VkImageLayout from, VkImageLayout to) {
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

    // The image a colour (or depth) buffer stands for, made on first use.
    Target& target(VkCommandBuffer cmd, const Surface& s, bool depth) {
        if (s.dim != 1 && s.dim != 5 && s.dim != 6)  // 2D, 2D array, 2D multisampled
            rt::fatal(nullptr, "renderer: a %s buffer of dimension %u, which isn't handled yet", depth ? "depth" : "colour", s.dim);
        if (s.aa) note("multisampled buffers are drawn with one sample");
        if (s.width == 0 || s.height == 0 || s.width > 8192 || s.height > 8192 || s.levels > 14 || s.depth > 2048)
            rt::fatal(nullptr, "renderer: a %s buffer that isn't one: %ux%u, %u levels, depth %u, GX2 format %03X, image %08X",
                      depth ? "depth" : "colour", s.width, s.height, s.levels, s.depth, s.format, s.image);
        const uint32_t layers = s.dim == 5 ? s.depth : 1;
        const Key key{s.image, s.format, s.width, s.height, layers, s.levels};
        if (const auto it = targets.find(key); it != targets.end()) return it->second;
        Target t;
        t.format = format(s.format, depth);
        t.width = s.width, t.height = s.height, t.levels = s.levels, t.layers = layers;
        t.aspect = t.format.kind == Kind::DepthStencil ? VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT
                   : t.format.kind == Kind::Depth      ? VK_IMAGE_ASPECT_DEPTH_BIT
                                                       : VK_IMAGE_ASPECT_COLOR_BIT;
        VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        ici.imageType = VK_IMAGE_TYPE_2D;
        ici.format = t.format.vk;
        ici.extent = {s.width, s.height, 1};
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
        layout(cmd, t.image, t.aspect, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
        rt::log("renderer: %s buffer at %08X: %ux%u, GX2 format %03X, %u levels, %u layers", depth ? "depth" : "colour", s.image,
                s.width, s.height, s.format, s.levels, layers);
        return targets.emplace(key, t).first->second;
    }

    VkImageSubresourceRange view_range(const Target& t, const Surface& s) const {
        if (s.view_mip >= t.levels || s.view_slice + s.view_slices > t.layers)
            rt::fatal(nullptr, "renderer: a buffer's view (level %u, slices %u+%u) is outside its surface (%u levels, %u layers)",
                      s.view_mip, s.view_slice, s.view_slices, t.levels, t.layers);
        return {t.aspect, s.view_mip, 1, s.view_slice, s.view_slices};
    }

    // ------------------------------------------------------------ the commands carried out so far

    void clear_colour(VkCommandBuffer cmd, const gx2::Command& k, int which, const double* rgba) {
        const Surface s = read_buffer(k, which);
        Target& t = target(cmd, s, false);
        VkClearColorValue v{};
        for (int i = 0; i < 4; ++i) {
            v.float32[i] = static_cast<float>(rgba[i]);
            if (t.format.kind == Kind::Uint) v.uint32[i] = static_cast<uint32_t>(std::max(rgba[i], 0.0));
            if (t.format.kind == Kind::Sint) v.int32[i] = static_cast<int32_t>(rgba[i]);
        }
        const VkImageSubresourceRange r = view_range(t, s);
        barrier(cmd);
        vkCmdClearColorImage(cmd, t.image, VK_IMAGE_LAYOUT_GENERAL, &v, 1, &r);
    }
    // flags: GX2_CLEAR_FLAGS_DEPTH 1, _STENCIL 2.
    void clear_depth(VkCommandBuffer cmd, const gx2::Command& k, int which, double depth, uint32_t stencil, uint32_t flags) {
        const Surface s = read_buffer(k, which);
        Target& t = target(cmd, s, true);
        VkImageSubresourceRange r = view_range(t, s);
        r.aspectMask = 0;
        if (flags & 1) r.aspectMask |= VK_IMAGE_ASPECT_DEPTH_BIT;
        if ((flags & 2) && t.format.kind == Kind::DepthStencil) r.aspectMask |= VK_IMAGE_ASPECT_STENCIL_BIT;
        if (!r.aspectMask) return;
        const VkClearDepthStencilValue v{static_cast<float>(std::clamp(depth, 0.0, 1.0)), stencil & 0xFF};
        barrier(cmd);
        vkCmdClearDepthStencilImage(cmd, t.image, VK_IMAGE_LAYOUT_GENERAL, &v, 1, &r);
    }

    // GX2CopySurface(src, srcMip, srcSlice, dst, dstMip, dstSlice): between
    // the renderer's images; into or out of a surface that isn't one (a
    // texture in memory) is for later.
    Target* find(const Surface& s) {
        const uint32_t layers = s.dim == 5 ? s.depth : 1;
        const auto it = targets.find(Key{s.image, s.format, s.width, s.height, layers, s.levels});
        return it == targets.end() ? nullptr : &it->second;
    }
    void copy_surface(VkCommandBuffer cmd, const gx2::Command& k) {
        if (!k.has(0) || !k.has(1)) rt::fatal(nullptr, "renderer: GX2CopySurface with a null surface");
        const Surface src = read_surface(k, 0), dst = read_surface(k, 1);
        Target* a = find(src);
        Target* b = find(dst);
        if (!a || !b) {
            note("GX2CopySurface to or from a surface that isn't a colour or depth buffer: not carried out yet");
            return;
        }
        const uint32_t sm = k.r[1], ss = k.r[2], dm = k.r[4], ds = k.r[5];
        if (sm >= a->levels || dm >= b->levels || ss >= a->layers || ds >= b->layers)
            rt::fatal(nullptr, "renderer: GX2CopySurface outside its surfaces (level %u slice %u to level %u slice %u)", sm, ss, dm, ds);
        VkImageBlit2 region{VK_STRUCTURE_TYPE_IMAGE_BLIT_2};
        region.srcSubresource = {a->aspect, sm, ss, 1};
        region.dstSubresource = {b->aspect, dm, ds, 1};
        region.srcOffsets[1] = {int32_t(std::max(a->width >> sm, 1u)), int32_t(std::max(a->height >> sm, 1u)), 1};
        region.dstOffsets[1] = {int32_t(std::max(b->width >> dm, 1u)), int32_t(std::max(b->height >> dm, 1u)), 1};
        VkBlitImageInfo2 bi{VK_STRUCTURE_TYPE_BLIT_IMAGE_INFO_2};
        bi.srcImage = a->image, bi.srcImageLayout = VK_IMAGE_LAYOUT_GENERAL;
        bi.dstImage = b->image, bi.dstImageLayout = VK_IMAGE_LAYOUT_GENERAL;
        bi.regionCount = 1, bi.pRegions = &region;
        bi.filter = VK_FILTER_NEAREST;
        if (a->aspect != b->aspect) rt::fatal(nullptr, "renderer: GX2CopySurface between a colour and a depth surface");
        barrier(cmd);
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
            vkCmdBlitImage2(cmd, &bi);
        } else {
            rt::fatal(nullptr, "renderer: GX2CopySurface between depth surfaces of different shapes or formats");
        }
    }

    // The picture (television or GamePad) for this slot, of this size and
    // format; made or remade as needed, and ready to be copied into.
    Picture& picture(VkCommandBuffer cmd, std::array<Picture, kSlots>& ring, uint32_t slot, uint32_t w, uint32_t h, VkFormat f) {
        Picture& p = ring[slot];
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
        if (p.layout != VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL) {
            layout(cmd, p.image, VK_IMAGE_ASPECT_COLOR_BIT, p.layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            p.layout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        }
        return p;
    }

    // GX2CopyColorBufferToScanBuffer(buffer, target): scaled to the
    // picture's size (the console's copy scales too). target: TV 1, DRC 4.
    void copy_to_scan(VkCommandBuffer cmd, const gx2::Command& k, const gx2::Frame& f, uint32_t slot, bool& tv_new, bool& drc_new) {
        if (!k.has(0)) rt::fatal(nullptr, "renderer: GX2CopyColorBufferToScanBuffer with no colour buffer");
        const Surface s = read_buffer(k, 0);
        Target& t = target(cmd, s, false);
        const VkFormat pf = t.format.vk == VK_FORMAT_R8G8B8A8_SRGB ? VK_FORMAT_R8G8B8A8_SRGB : VK_FORMAT_R8G8B8A8_UNORM;
        if (k.r[1] & ~5u) rt::fatal(nullptr, "renderer: GX2CopyColorBufferToScanBuffer to target %u, which isn't known", k.r[1]);
        for (const bool to_tv : {true, false}) {
            if (!(k.r[1] & (to_tv ? 1u : 4u))) continue;
            Picture& p = to_tv ? picture(cmd, tv, slot, f.tv_width, f.tv_height, pf) : picture(cmd, drc, slot, 854, 480, pf);
            (to_tv ? tv_new : drc_new) = true;
            VkImageBlit2 region{VK_STRUCTURE_TYPE_IMAGE_BLIT_2};
            region.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, s.view_mip, s.view_slice, 1};
            region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            region.srcOffsets[1] = {int32_t(std::max(t.width >> s.view_mip, 1u)), int32_t(std::max(t.height >> s.view_mip, 1u)), 1};
            region.dstOffsets[1] = {int32_t(p.width), int32_t(p.height), 1};
            VkBlitImageInfo2 bi{VK_STRUCTURE_TYPE_BLIT_IMAGE_INFO_2};
            bi.srcImage = t.image, bi.srcImageLayout = VK_IMAGE_LAYOUT_GENERAL;
            bi.dstImage = p.image, bi.dstImageLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            bi.regionCount = 1, bi.pRegions = &region;
            bi.filter = VK_FILTER_LINEAR;
            barrier(cmd);
            vkCmdBlitImage2(cmd, &bi);
        }
    }

    void render(const gx2::Frame& f) {
        const uint32_t slot = static_cast<uint32_t>(f.number % kSlots);
        Slot& sl = slots[slot];
        check(vkWaitForFences(gpu.device, 1, &sl.done, VK_TRUE, UINT64_MAX), "vkWaitForFences");
        check(vkResetFences(gpu.device, 1, &sl.done), "vkResetFences");
        check(vkResetCommandPool(gpu.device, sl.pool, 0), "vkResetCommandPool");
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        check(vkBeginCommandBuffer(sl.cmd, &bi), "vkBeginCommandBuffer");
        bool tv_new = false, drc_new = false;
        for (const gx2::Command& k : f.commands) {
            const std::string_view name = k.name;
            if (name == "GX2ClearColor") {
                if (k.has(0)) clear_colour(sl.cmd, k, 0, k.f);
            } else if (name == "GX2ClearBuffersEx") {
                // (colour, depth, r, g, b, a, depth value, stencil, flags)
                if (k.has(0)) clear_colour(sl.cmd, k, 0, k.f);
                if (k.has(1)) clear_depth(sl.cmd, k, 1, k.f[4], k.r[2], k.r[3]);
            } else if (name == "GX2ClearDepthStencilEx") {
                if (k.has(0)) clear_depth(sl.cmd, k, 0, k.f[0], k.r[1], k.r[2]);
            } else if (name == "GX2CopyColorBufferToScanBuffer") {
                copy_to_scan(sl.cmd, k, f, slot, tv_new, drc_new);
            } else if (name == "GX2CopySurface") {
                copy_surface(sl.cmd, k);
            } else if (name == "GX2DrawEx" || name == "GX2DrawIndexedEx") {
                note("draws: not carried out yet");
            }
        }
        // The pictures made this frame, ready for the window; a picture not
        // copied to this frame stays as it was.
        for (auto* ring : {&tv, &drc}) {
            Picture& p = (*ring)[slot];
            if ((ring == &tv ? tv_new : drc_new) && p.layout != VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL) {
                layout(sl.cmd, p.image, VK_IMAGE_ASPECT_COLOR_BIT, p.layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
                p.layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            }
        }
        check(vkEndCommandBuffer(sl.cmd), "vkEndCommandBuffer");
        VkCommandBufferSubmitInfo cbi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
        cbi.commandBuffer = sl.cmd;
        VkSubmitInfo2 si{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
        si.commandBufferInfoCount = 1;
        si.pCommandBufferInfos = &cbi;
        {
            const std::lock_guard q(host::queue_mutex());
            check(vkQueueSubmit2(gpu.queue, 1, &si, sl.done), "vkQueueSubmit2");
        }
        const std::lock_guard g(published_mutex);
        if (tv_new) {
            const Picture& p = tv[slot];
            published.tv = {p.image, p.view, p.width, p.height, 16.0f / 9.0f, p.height};
        }
        if (drc_new) {
            const Picture& p = drc[slot];
            published.drc = {p.image, p.view, p.width, p.height, 854.0f / 480.0f, 480};
        }
        published.frame = f.number;
    }
};

Renderer::Renderer(host::Gpu& gpu) : impl_(std::make_unique<Impl>(gpu)) {
    Impl& d = *impl_;
    for (const VkFormat f : {VK_FORMAT_D24_UNORM_S8_UINT, VK_FORMAT_D32_SFLOAT_S8_UINT}) {
        VkFormatProperties fp;
        vkGetPhysicalDeviceFormatProperties(gpu.physical, f, &fp);
        if (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) {
            d.d24s8 = f;
            break;
        }
    }
    if (d.d24s8 == VK_FORMAT_UNDEFINED) die("the GPU has neither D24S8 nor D32S8 depth buffers");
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
    }
}

Renderer::~Renderer() {
    Impl& d = *impl_;
    {
        const std::lock_guard q(host::queue_mutex());
        vkDeviceWaitIdle(d.gpu.device);
    }
    for (auto& [key, t] : d.targets) {
        vkDestroyImage(d.gpu.device, t.image, nullptr);
        vkFreeMemory(d.gpu.device, t.memory, nullptr);
    }
    for (auto* ring : {&d.tv, &d.drc})
        for (Impl::Picture& p : *ring)
            if (p.image) {
                vkDestroyImageView(d.gpu.device, p.view, nullptr);
                vkDestroyImage(d.gpu.device, p.image, nullptr);
                vkFreeMemory(d.gpu.device, p.memory, nullptr);
            }
    for (Impl::Slot& s : d.slots) {
        vkDestroyFence(d.gpu.device, s.done, nullptr);
        vkDestroyCommandPool(d.gpu.device, s.pool, nullptr);
    }
}

void Renderer::render(const gx2::Frame& frame) { impl_->render(frame); }

Renderer::Pictures Renderer::latest() const {
    const std::lock_guard g(impl_->published_mutex);
    return impl_->published;
}

}  // namespace windwaker
