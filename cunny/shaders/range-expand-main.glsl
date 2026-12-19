// Range expand at native 1080p (no resize). Since 2026-12-19 the chain
// feeds CuNNy directly at 1920x1080 and CuNNy 2x lands exactly on
// 3840x2160, so prescale-720 is out. This hook carries the 2026-11-06
// range fix that used to be folded into prescale-720: Sunshine VAAPI
// tags JPEG/full but pixel stats show limited-squeezed values, so expand
// 16-235 -> 0-255 here, at MAIN stage, before CuNNy sees the frame.

//!DESC range-expand-main (1080p, no resize)
//!HOOK MAIN
//!BIND HOOKED

vec4 hook()
{
    vec4 c = HOOKED_texOff(0);
    c.rgb = clamp((c.rgb - 16.0 / 255.0) * (255.0 / 219.0), 0.0, 1.0);
    return c;
}
