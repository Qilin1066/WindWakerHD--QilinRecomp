/* The GamePad as a program reads it, with nothing pressed (no window). */
#include "cafe.h"

const char qilin_test_name[] = "vpad";

typedef struct { float x, y; } Vec2;
typedef struct { float x, y, z; } Vec3;
typedef struct { uint16_t x, y, touched, validity; } Touch;
typedef struct {
    uint32_t hold, trigger, release;
    Vec2 left, right;
    Vec3 acc;
    float magnitude, variation;
    Vec2 vertical;
    Vec3 gyro, angle;
    uint8_t error, pad0;
    Touch normal, filtered1, filtered2;
    uint8_t pad1[2];
    Vec3 direction[3];
    BOOL headphones;
    Vec3 mag;
    uint8_t slide_volume, battery, mic, slide_volume_ex;
    uint8_t pad2[8];
} VPADStatus;
typedef struct { uint16_t adjust_x, adjust_y; float scale_x, scale_y; } Calibration;

int32_t VPADRead(int chan, VPADStatus *buffers, uint32_t count, int32_t *error);
void VPADGetTPCalibrationParam(int chan, Calibration *out);
void VPADSetTPCalibrationParam(int chan, const Calibration *in);
void VPADGetTPCalibratedPoint(int chan, Touch *calibrated, const Touch *raw);

void qilin_test(void) {
    CHECK_EQ(sizeof(VPADStatus), 0xAC);
    CHECK_EQ(__builtin_offsetof(VPADStatus, normal), 0x52);
    CHECK_EQ(__builtin_offsetof(VPADStatus, direction), 0x6C);
    CHECK_EQ(__builtin_offsetof(VPADStatus, mag), 0x94);
    VPADStatus s;
    int32_t error = 99;
    memset(&s, 0xFF, sizeof s);
    CHECK_EQ(VPADRead(0, &s, 1, &error), 1);
    CHECK_EQ(error, 0);
    CHECK_EQ(s.hold, 0);
    CHECK_EQ(s.trigger, 0);
    CHECK(s.left.x == 0 && s.left.y == 0 && s.right.x == 0 && s.right.y == 0);
    CHECK(s.magnitude == 1.0f && s.acc.y == -1.0f);
    CHECK(s.direction[0].x == 1.0f && s.direction[1].y == 1.0f && s.direction[2].z == 1.0f);
    CHECK_EQ(s.normal.touched, 0);
    CHECK_EQ(s.battery, 6);
    /* Only the GamePad's channel, 0. */
    CHECK_EQ(VPADRead(1, &s, 1, &error), 0);
    CHECK_EQ(error, -2);
    /* The touch screen's calibration: the system's maps 0-4095 onto 854 x 480. */
    Touch raw = {2048, 4095, 1, 0}, cal;
    VPADGetTPCalibratedPoint(0, &cal, &raw);
    CHECK_EQ(cal.x, 427);
    CHECK_EQ(cal.y, 480);
    CHECK_EQ(cal.touched, 1);
    Calibration c = {100, 200, 0.5f, 0.25f}, back;
    VPADSetTPCalibrationParam(0, &c);
    VPADGetTPCalibrationParam(0, &back);
    CHECK(back.adjust_x == 100 && back.adjust_y == 200 && back.scale_x == 0.5f && back.scale_y == 0.25f);
    VPADGetTPCalibratedPoint(0, &cal, &raw);
    CHECK_EQ(cal.x, 974);
    CHECK_EQ(cal.y, 974);
}
