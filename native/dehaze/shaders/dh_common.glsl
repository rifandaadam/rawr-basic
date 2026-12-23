#ifndef RAWR_DH_COMMON_GLSL
#define RAWR_DH_COMMON_GLSL
// Shared declarations for the dehaze passes (native/dehaze).
// Bindings follow the local_contrast convention: 0..3 storage images,
// 4..5 sampled images, 6/7 storage buffers (partial/global).
layout(push_constant) uniform DhPush {
    uvec4 full;   // fullW, fullH, baseW, baseH
    vec4 params;  // radius (fraction), edges (lambda), strength, t0
    uvec4 pass;   // x: minFilterRadius / blurRadius, y: baseFactor, z: dirX, w: dirY
    vec4 haze;    // airlight colour (rgb), unused
} pc;

const vec3 kDhLuma = vec3(0.2126, 0.7152, 0.0722);
float dhLuma(vec3 rgb) { return dot(rgb, kDhLuma); }

// WGIF weight floor e (L = 1 in scene-linear), same as local_contrast.
const float kDhWgifE = 1e-6;
#endif
