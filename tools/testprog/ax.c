/* AX as a game uses it: voices playing PCM and ADPCM, at a pitch, looping
 * or not, and the frame callback every 3 ms. */
#include "cafe.h"

const char qilin_test_name[] = "ax";

typedef struct {
    uint16_t dataType, loopingEnabled;
    uint32_t loopOffset, endOffset, currentOffset;
    const void *data;
} AXVoiceOffsets;
typedef struct { uint16_t volume; int16_t delta; } AXVoiceVeData;
typedef struct { uint16_t volume; int16_t delta; } AXBus;
typedef struct { AXBus bus[4]; } AXMix;
typedef struct {
    int16_t coefficients[16];
    uint16_t gain, predScale;
    int16_t prevSample[2];
} AXVoiceAdpcm;
typedef struct AXVoice AXVoice;

void AXInit(void);
uint32_t AXGetInputSamplesPerSec(void);
int32_t AXRegisterAppFrameCallback(void (*fn)(void));
AXVoice *AXAcquireVoiceEx(uint32_t priority, void (*callback)(void *, uint32_t, uint32_t), void *context);
void AXFreeVoice(AXVoice *voice);
void AXSetVoiceOffsets(AXVoice *voice, AXVoiceOffsets *offsets);
void AXGetVoiceOffsets(AXVoice *voice, AXVoiceOffsets *offsets);
void AXSetVoiceState(AXVoice *voice, uint32_t state);
int32_t AXSetVoiceSrcRatio(AXVoice *voice, float ratio);
void AXSetVoiceVe(AXVoice *voice, AXVoiceVeData *ve);
int32_t AXSetVoiceDeviceMix(AXVoice *voice, uint32_t device, uint32_t id, AXMix *mix);
void AXSetVoiceAdpcm(AXVoice *voice, AXVoiceAdpcm *adpcm);
uint32_t AXGetVoiceCurrentOffsetEx(AXVoice *voice, const void *samples);
uint32_t AXGetVoiceLoopCount(AXVoice *voice);
void AXUserBegin(void);
void AXUserEnd(void);

static volatile uint32_t frames;
static void on_frame(void) { ++frames; }

static int16_t pcm[4800]; /* 0.15 s at 32 kHz, AX's input rate */
static uint8_t adpcm[8 * 100]; /* 100 frames of 14 samples */

static uint32_t state_of(AXVoice *v) { return ((volatile uint32_t *)v)[1]; }

void qilin_test(void) {
    for (int i = 0; i < 4800; ++i) pcm[i] = (int16_t)((i % 100) * 300 - 15000);
    for (int i = 0; i < 100; ++i) adpcm[8 * i] = 0x00; /* predictor 0, scale 0: silence */

    AXInit();
    CHECK_EQ(AXGetInputSamplesPerSec(), 32000); /* AX's input rate, whichever renderer */
    CHECK_EQ(AXRegisterAppFrameCallback(on_frame), 0);

    AXVoice *a = AXAcquireVoiceEx(10, 0, 0), *b = AXAcquireVoiceEx(10, 0, 0);
    CHECK(a && b && a != b);
    AXMix mix[6] = {{{{0x8000, 0}}}, {{{0x8000, 0}}}};
    AXVoiceVeData ve = {0x8000, 0};

    /* A: 0.1 s of PCM at twice the pitch, no loop: done in about 50 ms. */
    AXUserBegin();
    AXVoiceOffsets o = {10, 0, 0, 4799, 0, pcm};
    AXSetVoiceOffsets(a, &o);
    CHECK_EQ(AXSetVoiceSrcRatio(a, 2.0f), 0);
    AXSetVoiceVe(a, &ve);
    CHECK_EQ(AXSetVoiceDeviceMix(a, 0, 0, mix), 0);
    AXSetVoiceState(a, 1);
    /* B: ADPCM, looping from the second frame. */
    AXVoiceAdpcm ad = {{0}, 0, 0, {0, 0}};
    AXVoiceOffsets lo = {0, 1, 16 + 2, 100 * 16 - 1, 2, adpcm};
    AXSetVoiceOffsets(b, &lo);
    AXSetVoiceAdpcm(b, &ad);
    AXSetVoiceDeviceMix(b, 0, 0, mix);
    AXSetVoiceState(b, 1);
    AXUserEnd();
    CHECK_EQ(state_of(a), 1);

    /* The frames are counted against the time that passed, not the time asked
     * for: a loaded machine (CI's) oversleeps. */
    const uint32_t before = frames;
    const OSTime start = OSGetTime();
    OSSleepTicks(OS_TIMER_HZ / 5); /* 200 ms */
    const uint32_t counted = frames - before;
    const uint32_t expected = (uint32_t)(OSGetTime() - start) / (OS_TIMER_HZ / 1000) / 3; /* one every 3 ms */
    CHECK(counted * 2 >= expected && counted <= expected * 2 + 4);
    CHECK_EQ(state_of(a), 0);           /* ended, not looping */
    AXVoiceOffsets now;
    AXGetVoiceOffsets(a, &now);
    CHECK(now.currentOffset >= 4799);
    CHECK_EQ(state_of(b), 1);           /* still going round */
    CHECK(AXGetVoiceLoopCount(b) >= 1); /* 1,400 samples a lap at 32 kHz: about 4 in 200 ms */
    const uint32_t at = AXGetVoiceCurrentOffsetEx(b, adpcm);
    CHECK(at >= 18 && at < 1600 && at % 16 >= 2);

    AXFreeVoice(a);
    AXFreeVoice(b);
}
