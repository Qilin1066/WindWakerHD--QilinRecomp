/* GX2 as a game starts it: initialised, its scan buffers set, two colour
 * buffers made and cleared (one through a display list), copied to the
 * television's and the GamePad's pictures, and swapped. The swaps' colours
 * are in the log, which the test reads. */
#include "cafe.h"

const char qilin_test_name[] = "gx2";

typedef struct {
    uint32_t dim, width, height, depth, mipLevels, format, aa, use, imageSize;
    void *image;
    uint32_t mipmapSize;
    void *mipmaps;
    uint32_t tileMode, swizzle, alignment, pitch, mipLevelOffset[13];
} GX2Surface;
typedef struct {
    GX2Surface surface;
    uint32_t viewMip, viewFirstSlice, viewNumSlices;
    void *aaBuffer;
    uint32_t aaSize, regs[5];
} GX2ColorBuffer;

void GX2Init(uint32_t *attributes);
void GX2CalcTVSize(uint32_t mode, uint32_t format, uint32_t buffering, uint32_t *size, uint32_t *scale);
void GX2SetTVBuffer(void *buffer, uint32_t size, uint32_t mode, uint32_t format, uint32_t buffering);
void GX2CalcDRCSize(uint32_t mode, uint32_t format, uint32_t buffering, uint32_t *size, uint32_t *scale);
void GX2SetDRCBuffer(void *buffer, uint32_t size, uint32_t mode, uint32_t format, uint32_t buffering);
void GX2SetTVEnable(BOOL on);
void GX2SetDRCEnable(BOOL on);
void GX2CalcSurfaceSizeAndAlignment(GX2Surface *surface);
void GX2InitColorBufferRegs(GX2ColorBuffer *buffer);
void GX2ClearColor(GX2ColorBuffer *buffer, float r, float g, float b, float a);
void GX2CopyColorBufferToScanBuffer(const GX2ColorBuffer *buffer, uint32_t target);
void GX2SwapScanBuffers(void);
void GX2DrawDone(void);
void GX2SetSwapInterval(uint32_t interval);
void GX2BeginDisplayListEx(void *list, uint32_t bytes, BOOL profiling);
uint32_t GX2EndDisplayList(void *list);
void GX2CallDisplayList(const void *list, uint32_t bytes);

static GX2ColorBuffer tv_cb, drc_cb;
static uint32_t list[256] __attribute__((aligned(32)));

static void make(GX2ColorBuffer *cb, uint32_t w, uint32_t h) {
    memset(cb, 0, sizeof *cb);
    cb->surface.dim = 1;
    cb->surface.width = w;
    cb->surface.height = h;
    cb->surface.depth = 1;
    cb->surface.mipLevels = 1;
    cb->surface.format = 0x1A;
    cb->surface.use = 2;
    cb->viewNumSlices = 1;
    GX2CalcSurfaceSizeAndAlignment(&cb->surface);
    CHECK(cb->surface.imageSize >= w * h * 4);
    CHECK(cb->surface.pitch >= w);
    CHECK(cb->surface.alignment >= 256);
    cb->surface.image = MEMAllocFromDefaultHeapEx(cb->surface.imageSize, (int32_t)cb->surface.alignment);
    CHECK(cb->surface.image != 0);
    GX2InitColorBufferRegs(cb);
}

void qilin_test(void) {
    uint32_t attributes[] = {0};
    GX2Init(attributes);
    uint32_t size = 0, scale = 0;
    GX2CalcTVSize(5, 0x1A, 2, &size, &scale);
    CHECK_EQ(size, 1920 * 1080 * 4 * 2);
    GX2SetTVBuffer(MEMAllocFromDefaultHeapEx(size, 0x1000), size, 5, 0x1A, 2);
    GX2CalcDRCSize(1, 0x1A, 2, &size, &scale);
    CHECK_EQ(size, 854 * 480 * 4 * 2);
    GX2SetDRCBuffer(MEMAllocFromDefaultHeapEx(size, 0x1000), size, 1, 0x1A, 2);
    GX2SetTVEnable(1);
    GX2SetDRCEnable(1);
    GX2SetSwapInterval(1);

    make(&tv_cb, 1920, 1080);
    make(&drc_cb, 854, 480);

    /* Swap 1: red on the television, blue on the GamePad (cleared in a display list). */
    GX2BeginDisplayListEx(list, sizeof list, 0);
    GX2ClearColor(&drc_cb, 0.0f, 0.0f, 1.0f, 1.0f);
    const uint32_t used = GX2EndDisplayList(list);
    CHECK(used > 0 && used <= sizeof list);
    GX2ClearColor(&tv_cb, 1.0f, 0.0f, 0.0f, 1.0f);
    GX2CallDisplayList(list, used);
    GX2CopyColorBufferToScanBuffer(&tv_cb, 1);
    GX2CopyColorBufferToScanBuffer(&drc_cb, 4);
    GX2SwapScanBuffers();
    /* Swap 2: half grey on the television; the GamePad's picture as it was. */
    GX2ClearColor(&tv_cb, 0.5f, 0.5f, 0.5f, 1.0f);
    GX2CopyColorBufferToScanBuffer(&tv_cb, 1);
    GX2SwapScanBuffers();
    GX2DrawDone();
}
