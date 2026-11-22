#version 450
// FSR 1's upscaling (EASU): AMD FidelityFX Super Resolution 1.0, from AMD's
// own headers (MIT licence: THIRD-PARTY-NOTICES.md), which
// tools/build_shaders.py fetches at a pinned commit. Drawn at the output's
// size, from the picture at its own.
#extension GL_GOOGLE_include_directive : require
#include "post.glsl"

layout(location = 0) in vec2 uv;
layout(location = 0) out vec4 colour;

#define A_GPU 1
#define A_GLSL 1
#include "ffx_a.h"
#define FSR_EASU_F 1
AF4 FsrEasuRF(AF2 p) { return textureGather(frame, p, 0); }
AF4 FsrEasuGF(AF2 p) { return textureGather(frame, p, 1); }
AF4 FsrEasuBF(AF2 p) { return textureGather(frame, p, 2); }
#include "ffx_fsr1.h"

void main() {
    // The constants FsrEasuCon gives, for the whole picture upscaled to the output.
    const AF2 vp = post.in_size, in_size = post.in_size, out_size = post.out_size;
    AU4 con0 = AU4(floatBitsToUint(vp.x / out_size.x), floatBitsToUint(vp.y / out_size.y),
                   floatBitsToUint(0.5 * vp.x / out_size.x - 0.5), floatBitsToUint(0.5 * vp.y / out_size.y - 0.5));
    AU4 con1 = AU4(floatBitsToUint(1.0 / in_size.x), floatBitsToUint(1.0 / in_size.y), floatBitsToUint(1.0 / in_size.x),
                   floatBitsToUint(-1.0 / in_size.y));
    AU4 con2 = AU4(floatBitsToUint(-1.0 / in_size.x), floatBitsToUint(2.0 / in_size.y), floatBitsToUint(1.0 / in_size.x),
                   floatBitsToUint(2.0 / in_size.y));
    AU4 con3 = AU4(floatBitsToUint(0.0), floatBitsToUint(4.0 / in_size.y), 0u, 0u);
    AF3 c;
    FsrEasuF(c, AU2(gl_FragCoord.xy - post.offset), con0, con1, con2, con3);
    colour = vec4(c, 1.0);
}
