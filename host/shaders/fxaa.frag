#version 450
// FXAA: smooths the picture's edges where its brightness changes sharply,
// along the edge's direction (Timothy Lottes' fast approximate anti-aliasing,
// written here from its published description). Drawn at the picture's size.
#extension GL_GOOGLE_include_directive : require
#include "post.glsl"

layout(location = 0) in vec2 uv;
layout(location = 0) out vec4 colour;

float luma(vec3 c) { return dot(c, vec3(0.299, 0.587, 0.114)); }

// The picture between its pixels, blended here: the set it comes through
// samples it nearest when the window's picture isn't smooth (display.cpp),
// and the blends along the edge below fall between pixels.
vec3 between(vec2 p) {
    const vec2 t = p * post.in_size - 0.5, f = fract(t);
    const ivec2 i = ivec2(floor(t)), last = ivec2(post.in_size) - 1;
    const vec3 a = texelFetch(frame, clamp(i, ivec2(0), last), 0).rgb;
    const vec3 b = texelFetch(frame, clamp(i + ivec2(1, 0), ivec2(0), last), 0).rgb;
    const vec3 c = texelFetch(frame, clamp(i + ivec2(0, 1), ivec2(0), last), 0).rgb;
    const vec3 d = texelFetch(frame, clamp(i + ivec2(1, 1), ivec2(0), last), 0).rgb;
    return mix(mix(a, b, f.x), mix(c, d, f.x), f.y);
}

void main() {
    const vec2 px = 1.0 / post.in_size;
    const vec2 p = (floor(gl_FragCoord.xy - post.offset) + 0.5) * px;
    const vec3 m = texture(frame, p).rgb;
    const float lm = luma(m);
    const float ln = luma(texture(frame, p + vec2(0.0, -px.y)).rgb), ls = luma(texture(frame, p + vec2(0.0, px.y)).rgb);
    const float lw = luma(texture(frame, p + vec2(-px.x, 0.0)).rgb), le = luma(texture(frame, p + vec2(px.x, 0.0)).rgb);
    const float lo = min(lm, min(min(ln, ls), min(lw, le))), hi = max(lm, max(max(ln, ls), max(lw, le)));
    const float range = hi - lo;
    // Too little contrast to be an edge: as it is.
    if (range < max(0.0312, hi * 0.125)) {
        colour = vec4(m, 1.0);
        return;
    }
    const float lnw = luma(texture(frame, p + vec2(-px.x, -px.y)).rgb), lne = luma(texture(frame, p + vec2(px.x, -px.y)).rgb);
    const float lsw = luma(texture(frame, p + vec2(-px.x, px.y)).rgb), lse = luma(texture(frame, p + vec2(px.x, px.y)).rgb);
    // The edge's direction: across the brightness gradient.
    vec2 dir = vec2(-((lnw + lne) - (lsw + lse)), (lnw + lsw) - (lne + lse));
    const float reduce = max((ln + ls + lw + le) * 0.25 * 0.125, 1.0 / 128.0);
    const float scale = 1.0 / (min(abs(dir.x), abs(dir.y)) + reduce);
    dir = clamp(dir * scale, vec2(-8.0), vec2(8.0)) * px;
    // Two blends along it: near, and near plus far; the far one only if it stays in range.
    const vec3 a = 0.5 * (between(p + dir * (1.0 / 3.0 - 0.5)) + between(p + dir * (2.0 / 3.0 - 0.5)));
    const vec3 b = a * 0.5 + 0.25 * (between(p - dir * 0.5) + between(p + dir * 0.5));
    const float lb = luma(b);
    colour = vec4((lb < lo || lb > hi) ? a : b, 1.0);
}
