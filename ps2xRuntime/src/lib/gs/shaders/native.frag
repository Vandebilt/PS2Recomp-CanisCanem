#version 450
#extension GL_GOOGLE_include_directive : require
#include "native_push.h"

layout(constant_id = 0) const bool kTextured = true;
layout(constant_id = 1) const bool kTested = true;

layout(set = 0, binding = 0) uniform sampler2D uTexture;
#ifdef THROUGH_PALETTE
layout(set = 0, binding = 1) uniform sampler2D uPalette; // 256 colours, for one channel of a picture
#endif

// What the alpha test cuts out has its edges inside of the triangles, where more samples do not help unless each has a turn of its own.
#ifdef EACH_SAMPLE
#define AT sample
#else
#define AT centroid
#endif
layout(location = 0) AT in vec4 inColour;
layout(location = 1) flat in vec4 inFlatColour;
layout(location = 2) AT in vec3 inTexture;
layout(location = 3) AT in float inFog;

layout(location = 0, index = 0) out vec4 outColour;
layout(location = 0, index = 1) out vec4 outKept; // how much stays of what was there

const float kOne = 255.0 / 128.0; // the GS takes 128 for one

bool passes(float alpha)
{
    // The GS compares whole numbers, without what is left over.
    switch (push.flags >> 8 & 7u)
    {
    case 0u: return false;
    case 1u: return true;
    case 2u: return alpha < push.reference;
    case 3u: return alpha < push.reference + 1.0;
    case 4u: return alpha >= push.reference && alpha < push.reference + 1.0;
    case 5u: return alpha >= push.reference;
    case 6u: return alpha >= push.reference + 1.0;
    default: return alpha < push.reference || alpha >= push.reference + 1.0;
    }
}

void main()
{
    vec4 colour = (push.flags & kFlat) != 0u ? inFlatColour : inColour;
    if (kTextured)
    {
        vec2 at = inTexture.xy / inTexture.z * push.texScale + push.texOffset;
        if ((push.flags & kRegion) != 0u)
            at = clamp(at, push.region.xy, push.region.zw);
#ifdef THROUGH_PALETTE
        const vec4 texel = texelFetch(uPalette, ivec2(int(texture(uTexture, at)[push.flags >> 11 & 3u] * 255.0 + 0.5), 0), 0);
#else
        const vec4 texel = texture(uTexture, at);
#endif
        const uint how = push.flags & 3u;
        const bool alphaToo = (push.flags & kTextureAlpha) != 0u;
        const float own = colour.a;
        if (how == kDecal)
            colour = vec4(texel.rgb, alphaToo ? texel.a : own);
        else
        {
            colour.rgb *= texel.rgb * kOne;
            if (how == kModulate)
                colour.a = alphaToo ? own * texel.a * kOne : own;
            else
            {
                colour.rgb += own;
                colour.a = alphaToo ? (how == kHighlight ? texel.a + own : texel.a) : own;
            }
        }
        colour = min(colour, vec4(1.0));
    }
    if (kTested && passes(colour.a * 255.0 + 0.01) == ((push.flags & kFailing) != 0u))
        discard;
    if ((push.flags & kFog) != 0u)
        colour.rgb = mix(push.fog.rgb, colour.rgb, inFog);
    const float k = push.fix >= 0.0 ? push.fix : colour.a * kOne;
    // The GS drops what is left over of its products, where the card would round it: with many things one over another it shows. (Nearly half a
    // step less: cards may be a tenth of a step off when they round, and whole numbers have to stay as they are.)
    outColour = vec4(colour.rgb * abs(push.blend.x * k + push.blend.y), colour.a) - 0.375 / 255.0;
    outKept = vec4(abs(push.blend.z * k + push.blend.w));
}
