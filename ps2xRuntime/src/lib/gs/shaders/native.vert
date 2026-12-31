#version 450
#extension GL_GOOGLE_include_directive : require
#include "native_push.h"

layout(location = 0) in uvec2 inPosition; // 12.4 fixed point
layout(location = 1) in uint inDepthFog;  // the depth, and the fog in the top byte
layout(location = 2) in vec4 inColour;
layout(location = 3) in vec3 inTexture;   // S, T and Q

layout(location = 0) centroid out vec4 outColour;
layout(location = 1) flat out vec4 outFlatColour;
layout(location = 2) centroid out vec3 outTexture;
layout(location = 3) centroid out float outFog;

invariant gl_Position;

void main()
{
    gl_Position = vec4(vec2(inPosition) * push.scale + push.offset, float(inDepthFog & 0xFFFFFFu) * push.fog.w, 1.0);
    outColour = inColour;
    outFlatColour = inColour;
    outTexture = inTexture;
    outFog = float(inDepthFog >> 24) / 255.0;
}
