#ifndef PS2_KEYBOARD_MOUSE_H
#define PS2_KEYBOARD_MOUSE_H

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <iterator>
#include <utility>

// Keyboard and mouse as a DualShock. The window thread samples the keys and adds up the mouse motion; what the pad says is
// worked out here, without the host's libraries, so that it can be tested.
namespace ps2_host
{
    struct PadStick
    {
        uint8_t x = 128u, y = 128u;
    };

    struct KeyboardMousePad
    {
        uint16_t buttons = 0u; // held, with the bits of the pad report: Select L3 R3 Start, Up Right Down Left, L2 R2 L1 R1, triangle circle cross square
        PadStick left, right;
    };

    // How fast the camera of the game turns with the right stick `offset` steps from its centre (0 to 127), in radians per
    // second, measured in Bully: nothing up to the dead zone, then a line.
    // PS2X_CAMERA_CURVE="dead zone,top rate" changes it for other games.
    inline float kCameraDeadZone = 71.0f, kCameraTopRate = 2.69f;
    inline float cameraRate(int offset)
    {
        const float magnitude = std::min(std::fabs(static_cast<float>(offset)), 127.0f);
        const float rate = magnitude <= kCameraDeadZone ? 0.0f : (magnitude - kCameraDeadZone) / (127.0f - kCameraDeadZone) * kCameraTopRate;
        return offset < 0 ? -rate : rate;
    }

    // Turns mouse motion into the stick that turns the camera by the same angle. What a flick asks beyond the fastest turn is
    // carried over, but only for a moment: a camera that goes on turning after the hand stopped feels loose.
    class MouseAxis
    {
    public:
        void add(double radians) { m_pending += radians; }

        // The stick for a frame of the game that takes `seconds`.
        uint8_t take(double seconds)
        {
            const double limit = static_cast<double>(kCameraTopRate) * kCarrySeconds;
            m_pending = std::clamp(m_pending, -limit, limit);
            int best = 0;
            double error = std::fabs(m_pending);
            const int sign = m_pending < 0.0 ? -1 : 1;
            for (int offset = 1; offset <= 127; ++offset)
            {
                const double left = std::fabs(m_pending - static_cast<double>(cameraRate(sign * offset)) * seconds);
                if (left < error)
                {
                    error = left;
                    best = sign * offset;
                }
            }
            m_pending -= static_cast<double>(cameraRate(best)) * seconds;
            return static_cast<uint8_t>(128 + best);
        }

        // All of it, for whoever turns without a stick.
        double rest() { return std::exchange(m_pending, 0.0); }

    private:
        static constexpr double kCarrySeconds = 0.12;
        double m_pending = 0.0;
    };

    // The movement stick for the four direction keys.
    inline PadStick movementStick(bool left, bool right, bool up, bool down, bool slow)
    {
        const int reach = slow ? 70 : 127;
        const int x = (right ? reach : 0) - (left ? reach : 0), y = (down ? reach : 0) - (up ? reach : 0);
        return {static_cast<uint8_t>(128 + x), static_cast<uint8_t>(128 + y)};
    }

    // From the settings: what the mouse turns the camera by, and whether up is down.
    inline std::atomic<float> mouseSpeed{1.0f};
    inline std::atomic<bool> mouseInvertY{false};
    // While the settings menu is open the keys, the mouse and the pad are not for the game.
    inline std::atomic<bool> menuOpen{false};
    // Whether the last thing pressed was on a pad.
    inline std::atomic<bool> playsWithPad{false};

    class KeyBindings;
    // Window thread, once per host frame: reads the keys and the mouse, and keeps the pointer inside the window while it has the focus.
    void pollKeyboardMouse(const KeyBindings &bindings);
    // What the mouse has moved, in counts of its sensor.
    void moveMouse(float x, float y);
    // The pad for the frame the game is about to work out.
    KeyboardMousePad keyboardMousePad();
}

#endif // PS2_KEYBOARD_MOUSE_H
