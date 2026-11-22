// What the post-processing passes share (display.cpp): the picture they
// read, and their numbers.
layout(set = 0, binding = 0) uniform sampler2D frame;

layout(push_constant) uniform Post {
    vec2 in_size;    // the picture read, in pixels
    vec2 out_size;   // what's drawn, in pixels
    vec2 offset;     // where the drawing starts in its target (the window's picture rectangle)
    float sharpness; // RCAS: stops of sharpening taken off, 0 (the most) to 2
    float unused;
} post;
