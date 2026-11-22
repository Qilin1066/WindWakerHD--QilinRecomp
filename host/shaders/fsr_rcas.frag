#version 450
// FSR 1's sharpening (RCAS), after EASU: AMD FidelityFX Super Resolution 1.0,
// from AMD's own headers (MIT licence: THIRD-PARTY-NOTICES.md). Reads the
// upscaled picture texel for texel, and draws it into the window.
#extension GL_GOOGLE_include_directive : require
#include "post.glsl"

layout(location = 0) in vec2 uv;
layout(location = 0) out vec4 colour;

#define A_GPU 1
#define A_GLSL 1
#include "ffx_a.h"
#define FSR_RCAS_F 1
AF4 FsrRcasLoadF(ASU2 p) { return texelFetch(frame, clamp(p, ASU2(0), ASU2(post.in_size) - 1), 0); }
void FsrRcasInputF(inout AF1 r, inout AF1 g, inout AF1 b) {}
#include "ffx_fsr1.h"

void main() {
    // FsrRcasCon: the sharpness in stops, as a linear amount.
    const AF1 amount = exp2(-post.sharpness);
    AU4 con = AU4(floatBitsToUint(amount), packHalf2x16(vec2(amount)), 0u, 0u);
    AF3 c;
    FsrRcasF(c.r, c.g, c.b, AU2(gl_FragCoord.xy - post.offset), con);
    colour = vec4(c, 1.0);
}
