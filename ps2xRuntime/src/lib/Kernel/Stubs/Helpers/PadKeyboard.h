#pragma once

namespace ps2_stubs
{
    // One axis of an analog stick driven by two keys: -1 for the negative key, +1 for the positive one, 0 when
    // neither or both are held. A real stick walks when it is pushed gently, which keys cannot do, so holding the
    // walk modifier limits the deflection to half of the way.
    inline float padKeyboardAxis(bool negative, bool positive, bool walk)
    {
        constexpr float kWalkDeflection = 0.5f;
        float axis = 0.0f;
        if (positive)
            axis += 1.0f;
        if (negative)
            axis -= 1.0f;
        return walk ? axis * kWalkDeflection : axis;
    }
}
