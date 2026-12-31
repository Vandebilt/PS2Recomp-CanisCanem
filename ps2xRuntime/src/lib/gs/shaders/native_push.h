// What every draw of gs_native.h tells its program. Shared by both stages.
layout(push_constant, std430) uniform Push
{
    vec2 scale, offset;       // from the GS's coordinates to those of the picture
    vec2 texScale, texOffset; // from S/Q and T/Q, or U and V, to those of the texture
    vec4 region;              // the part of the texture that may be seen (REGION_CLAMP)
    vec4 fog;                 // its colour, and what one step of depth is worth
    vec4 blend;               // the source counts blend.x * k + blend.y, what was there blend.z * k + blend.w
    float fix;                // k, when it does not come from the source's alpha: then it is negative
    float reference;          // of the alpha test
    uint flags;
    uint unused;
} push;

const uint kModulate = 0u, kDecal = 1u, kHighlight = 2u, kHighlight2 = 3u; // bits 0 and 1: how the texture meets the colour
const uint kTextureAlpha = 1u << 2;
const uint kFog = 1u << 3;
const uint kFlat = 1u << 4;
const uint kRegion = 1u << 5;
const uint kFailing = 1u << 6; // draws what the alpha test turns down, not what it lets through
// bits 8 to 10: the alpha test, as in TEST
// bits 11 and 12: which channel of the picture goes through the palette, when there is one
