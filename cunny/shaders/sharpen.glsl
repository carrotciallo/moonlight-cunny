// SPDX-License-Identifier: MIT
// Edge-limited sharpening of the final image, after CuNNy and any scaling.
//
// The five-tap high-pass result is clamped to the local range plus a small
// overshoot. That steepens saturated edges such as white text on a black
// outline, where contrast-adaptive filters fade out, without wide halos.
// The renderer sets `strength` and omits this shader entirely at zero.

//!PARAM strength
//!DESC Sharpening strength
//!TYPE float
//!MINIMUM 0.0
//!MAXIMUM 1.0
0.5

//!HOOK OUTPUT
//!BIND HOOKED
//!DESC Edge-limited sharpening

// Must stay above -0.25, where the normalization becomes singular.
#define MAX_LOBE -0.1875
// Overshoot allowed beyond the local range at full strength.
#define MAX_OVERSHOOT 0.25

vec4 hook()
{
    vec4 color = HOOKED_texOff(0);
    vec3 e = clamp(color.rgb, 0.0, 1.0);
    vec3 b = clamp(HOOKED_texOff(vec2( 0.0, -1.0)).rgb, 0.0, 1.0);
    vec3 d = clamp(HOOKED_texOff(vec2(-1.0,  0.0)).rgb, 0.0, 1.0);
    vec3 f = clamp(HOOKED_texOff(vec2( 1.0,  0.0)).rgb, 0.0, 1.0);
    vec3 h = clamp(HOOKED_texOff(vec2( 0.0,  1.0)).rgb, 0.0, 1.0);

    vec3 lo = min(e, min(min(b, d), min(f, h)));
    vec3 hi = max(e, max(max(b, d), max(f, h)));
    vec3 slack = MAX_OVERSHOOT * strength * (hi - lo);

    float lobe = MAX_LOBE * strength;
    vec3 sharp = (lobe * (b + d + f + h) + e) / (4.0 * lobe + 1.0);
    color.rgb = clamp(sharp, max(lo - slack, 0.0), min(hi + slack, 1.0));
    return color;
}
