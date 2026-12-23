#ifndef RAWR_LC_COMMON_GLSL
#define RAWR_LC_COMMON_GLSL
// Shared declarations for the guided-filter local contrast passes
// (local_contrast/LocalContrast.h, mirroring hanatos/vkdt contrast module).
// Bindings follow the local_tone convention: 0..3 storage images, 4..5 sampled.
layout(push_constant) uniform LcPush {
    uvec4 full;   // fullW, fullH, baseW, baseH
    vec4 params;  // radius (fraction), edges (epsilon), detail, thrs
    uvec4 pass;   // x: blurRadius / targetCount, y: baseFactor, z: dirX, w: dirY
} pc;

// Rec.709 luma of the scene-linear working image.
const vec3 kLcLuma = vec3(0.2126, 0.7152, 0.0722);
float lcLuma(vec3 rgb) { return dot(rgb, kLcLuma); }

// WGIF weight floor e = (0.001 * L)^2 with L the guide dynamic range. L is
// approximated as 1 (scene-linear luma is normalized around 1 = white, the
// same domain the other local stages work in), so e = 1e-6.
const float kLcWgifE = 1e-6;
#endif
