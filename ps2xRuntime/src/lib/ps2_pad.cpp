#include "runtime/ps2_pad.h"
#include "runtime/ps2_aim.h"
#include "runtime/ps2_key_bindings.h"
#include "runtime/ps2_keyboard_mouse.h"
#include "ps2_host_backend.h"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <utility>
#include "ps2_controller_shake.h"

namespace
{
    constexpr uint8_t kPadAnalogMarker = 0x73;
    constexpr uint8_t kPadStickCenter = 0x80;

    constexpr uint16_t PAD_LEFT = 0x0080u;
    constexpr uint16_t PAD_DOWN = 0x0040u;
    constexpr uint16_t PAD_RIGHT = 0x0020u;
    constexpr uint16_t PAD_UP = 0x0010u;
    constexpr uint16_t PAD_START = 0x0008u;
    constexpr uint16_t PAD_R3 = 0x0004u;
    constexpr uint16_t PAD_L3 = 0x0002u;
    constexpr uint16_t PAD_SELECT = 0x0001u;
    constexpr uint16_t PAD_SQUARE = 0x8000u;
    constexpr uint16_t PAD_CROSS = 0x4000u;
    constexpr uint16_t PAD_CIRCLE = 0x2000u;
    constexpr uint16_t PAD_TRIANGLE = 0x1000u;
    constexpr uint16_t PAD_R1 = 0x0800u;
    constexpr uint16_t PAD_L1 = 0x0400u;
    constexpr uint16_t PAD_R2 = 0x0200u;
    constexpr uint16_t PAD_L2 = 0x0100u;
}

namespace
{
    std::mutex g_keyboardMouseMutex;
    uint16_t g_keyButtons = 0u;
    ps2_host::PadStick g_keyStick;
    ps2_host::MouseAxis g_mouseYaw, g_mousePitch;
    uint16_t g_wheelButtons[2] = {}; // what the wheel presses, up and down
    int g_wheelSteps = 0;            // turns of the wheel still to be told to the game, one press each
    uint16_t g_wheelHeld = 0u;       // the button of the turn being told
    std::chrono::steady_clock::time_point g_lastPad{};
    ps2_host::KeyboardMousePad g_lastState;
    int g_wheelReads = 0;
    // When the game last turned the view with the mouse by itself, to the sides and up and down; and for how long that keeps the mouse from the stick.
    std::chrono::steady_clock::time_point g_aimed[2]{};
    constexpr std::chrono::milliseconds kAimsFor(100);

    // With the mutex held.
    void addMotion(float x, float y)
    {
        constexpr double kRadiansPerCount = 0.0022;
        const double speed = kRadiansPerCount * static_cast<double>(ps2_host::mouseSpeed.load(std::memory_order_relaxed));
        g_mouseYaw.add(static_cast<double>(x) * speed);
        g_mousePitch.add(static_cast<double>(y) * (ps2_host::mouseInvertY.load(std::memory_order_relaxed) ? -speed : speed));
    }
}

void ps2_host::moveMouse(float x, float y)
{
    std::lock_guard<std::mutex> lock(g_keyboardMouseMutex);
    addMotion(x, y);
}

double ps2_host::aimMouse(bool pitch)
{
    std::lock_guard<std::mutex> lock(g_keyboardMouseMutex);
    const auto now = std::chrono::steady_clock::now();
    const bool asks = now - std::exchange(g_aimed[pitch ? 1 : 0], now) < kAimsFor;
    const double moved = (pitch ? g_mousePitch : g_mouseYaw).rest();
    return asks ? moved : 0.0;
}

void ps2_host::pollKeyboardMouse(const KeyBindings &bindings)
{
    static bool s_captured = false, s_panel = false, s_release = false;
    static const bool s_curve = []
    {
        const char *text = std::getenv("PS2X_CAMERA_CURVE");
        float dead = 0.0f, top = 0.0f;
        if (text == nullptr || std::sscanf(text, "%f,%f", &dead, &top) != 2 || dead < 0.0f || dead > 120.0f || top <= 0.0f)
            return false;
        kCameraDeadZone = dead;
        kCameraTopRate = top;
        return true;
    }();
    static_cast<void>(s_curve);

    if (IsKeyPressed(KEY_F1))
        s_panel = !s_panel; // the debug panel needs the pointer
    const bool menu = menuOpen.load(std::memory_order_relaxed);
    const bool capture = IsWindowFocused() && !IsWindowHidden() && !s_panel && !menu;
    const bool changed = capture != s_captured;
    if (changed)
    {
        capture ? DisableCursor() : EnableCursor();
        s_captured = capture;
    }

    struct Button
    {
        PadAction action;
        uint16_t bit;
    };
    static constexpr Button kButtons[] = {
        {PadAction::Cross, PAD_CROSS}, {PadAction::Square, PAD_SQUARE}, {PadAction::Triangle, PAD_TRIANGLE}, {PadAction::Circle, PAD_CIRCLE},
        {PadAction::L1, PAD_L1},       {PadAction::R1, PAD_R1},         {PadAction::L2, PAD_L2},             {PadAction::R2, PAD_R2},
        {PadAction::L3, PAD_L3},       {PadAction::R3, PAD_R3},         {PadAction::Start, PAD_START},       {PadAction::Select, PAD_SELECT},
        {PadAction::Up, PAD_UP},       {PadAction::Down, PAD_DOWN},     {PadAction::Left, PAD_LEFT},         {PadAction::Right, PAD_RIGHT}};
    const auto down = [](int code)
    {
        if (code < key_code::kMouse)
            return IsKeyDown(code);
        return s_captured && code <= key_code::kMouse + MOUSE_BUTTON_BACK && IsMouseButtonDown(code - key_code::kMouse);
    };
    const auto held = [&](PadAction action) { return bindings.held(action, down); };
    uint16_t buttons = 0u, wheelButtons[2] = {};
    for (const Button &button : kButtons)
    {
        if (held(button.action))
            buttons |= button.bit;
        for (const int code : bindings.of(button.action))
        {
            if (code == key_code::kWheelUp || code == key_code::kWheelDown)
                wheelButtons[code == key_code::kWheelUp ? 0 : 1] = button.bit;
        }
    }

    // The game does not see the keys of the settings menu, nor the one that closed it until it is let go.
    s_release = menu || (s_release && (buttons != 0u || IsMouseButtonDown(MOUSE_BUTTON_LEFT)));

    const Vector2 motion = GetMouseDelta();
    const float wheel = GetMouseWheelMove();
    std::lock_guard<std::mutex> lock(g_keyboardMouseMutex);
    if (s_release)
    {
        g_keyButtons = 0u;
        g_keyStick = {};
        g_wheelSteps = 0;
        return;
    }
    if (buttons != 0u || (s_captured && wheel != 0.0f))
        playsWithPad.store(false, std::memory_order_relaxed);
    g_keyButtons = buttons;
    g_keyStick = movementStick(held(PadAction::Leftward), held(PadAction::Rightward), held(PadAction::Forward), held(PadAction::Backward), held(PadAction::Slowly));
    std::copy(std::begin(wheelButtons), std::end(wheelButtons), std::begin(g_wheelButtons));
    if (s_captured && !changed) // the pointer jumps when it is caught
    {
        addMotion(motion.x, motion.y);
        g_wheelSteps = std::clamp(g_wheelSteps + (wheel > 0.0f ? 1 : wheel < 0.0f ? -1 : 0), -3, 3);
    }
}

ps2_host::KeyboardMousePad ps2_host::keyboardMousePad()
{
    std::lock_guard<std::mutex> lock(g_keyboardMouseMutex);
    const auto now = std::chrono::steady_clock::now();
    const double seconds = std::chrono::duration<double>(now - g_lastPad).count();
    g_lastState.buttons = static_cast<uint16_t>(g_keyButtons | g_wheelHeld);
    g_lastState.left = g_keyStick;
    if (seconds < 0.006)
        return g_lastState; // the game asks again within the same frame
    g_lastPad = now;
    const double frame = std::min(seconds, 0.05);
    if (now - std::max(g_aimed[0], g_aimed[1]) < kAimsFor)
        g_lastState.right = {}; // the game turns the view with the mouse by itself
    else
        g_lastState.right = {g_mouseYaw.take(frame), g_mousePitch.take(frame)};
    // A step of the wheel is a short press followed by a release, so that the game counts every one.
    if (g_wheelReads == 0 && g_wheelSteps != 0)
    {
        g_wheelHeld = g_wheelButtons[g_wheelSteps > 0 ? 0 : 1];
        g_wheelSteps += g_wheelSteps > 0 ? -1 : 1;
        g_wheelReads = 4;
    }
    else if (g_wheelReads > 0 && --g_wheelReads < 2)
        g_wheelHeld = 0u;
    g_lastState.buttons = static_cast<uint16_t>(g_keyButtons | g_wheelHeld);
    return g_lastState;
}

bool PSPadBackend::readState(int port, int /*slot*/, uint8_t *data, size_t size)
{
    if (!data || size < 32)
        return false;

    std::memset(data, 0, 32);
    data[0] = 0x01;
    data[1] = kPadAnalogMarker;
    data[2] = 0xFF;
    data[3] = 0xFF;
    data[4] = data[5] = data[6] = data[7] = kPadStickCenter;

    uint16_t btns = 0xFFFFu;
    constexpr int kGamepad = 0;
    // As with the keys, what is pressed for the settings menu is not for the game.
    static bool s_padRelease = false;
    const auto anyButton = []
    {
        for (int button = GAMEPAD_BUTTON_LEFT_FACE_UP; button <= GAMEPAD_BUTTON_RIGHT_THUMB; ++button)
        {
            if (IsGamepadButtonDown(kGamepad, button))
                return true;
        }
        return false;
    };
    s_padRelease = ps2_host::menuOpen.load(std::memory_order_relaxed) || (s_padRelease && anyButton());
    // A hidden window is a test, and the pad is of whoever plays meanwhile.
    const bool useGamepad = IsGamepadAvailable(kGamepad) && !s_padRelease && !IsWindowHidden();
    shakeController(useGamepad);
    auto clearBit = [&btns](uint16_t mask)
    { btns &= ~mask; };

    if (useGamepad)
    {
        if (IsGamepadButtonDown(kGamepad, GAMEPAD_BUTTON_LEFT_FACE_UP))
            clearBit(PAD_UP);
        if (IsGamepadButtonDown(kGamepad, GAMEPAD_BUTTON_LEFT_FACE_DOWN))
            clearBit(PAD_DOWN);
        if (IsGamepadButtonDown(kGamepad, GAMEPAD_BUTTON_LEFT_FACE_LEFT))
            clearBit(PAD_LEFT);
        if (IsGamepadButtonDown(kGamepad, GAMEPAD_BUTTON_LEFT_FACE_RIGHT))
            clearBit(PAD_RIGHT);
        if (IsGamepadButtonDown(kGamepad, GAMEPAD_BUTTON_RIGHT_FACE_DOWN))
            clearBit(PAD_CROSS);
        if (IsGamepadButtonDown(kGamepad, GAMEPAD_BUTTON_RIGHT_FACE_RIGHT))
            clearBit(PAD_CIRCLE);
        if (IsGamepadButtonDown(kGamepad, GAMEPAD_BUTTON_RIGHT_FACE_LEFT))
            clearBit(PAD_SQUARE);
        if (IsGamepadButtonDown(kGamepad, GAMEPAD_BUTTON_RIGHT_FACE_UP))
            clearBit(PAD_TRIANGLE);
        if (IsGamepadButtonDown(kGamepad, GAMEPAD_BUTTON_LEFT_TRIGGER_1))
            clearBit(PAD_L1);
        if (IsGamepadButtonDown(kGamepad, GAMEPAD_BUTTON_RIGHT_TRIGGER_1))
            clearBit(PAD_R1);
        if (IsGamepadButtonDown(kGamepad, GAMEPAD_BUTTON_LEFT_TRIGGER_2))
            clearBit(PAD_L2);
        if (IsGamepadButtonDown(kGamepad, GAMEPAD_BUTTON_RIGHT_TRIGGER_2))
            clearBit(PAD_R2);
        if (IsGamepadButtonDown(kGamepad, GAMEPAD_BUTTON_MIDDLE_RIGHT))
            clearBit(PAD_START);
        if (IsGamepadButtonDown(kGamepad, GAMEPAD_BUTTON_MIDDLE_LEFT))
            clearBit(PAD_SELECT);
        if (IsGamepadButtonDown(kGamepad, GAMEPAD_BUTTON_LEFT_THUMB))
            clearBit(PAD_L3);
        if (IsGamepadButtonDown(kGamepad, GAMEPAD_BUTTON_RIGHT_THUMB))
            clearBit(PAD_R3);

        float lx = GetGamepadAxisMovement(kGamepad, GAMEPAD_AXIS_LEFT_X);
        float ly = GetGamepadAxisMovement(kGamepad, GAMEPAD_AXIS_LEFT_Y);
        float rx = GetGamepadAxisMovement(kGamepad, GAMEPAD_AXIS_RIGHT_X);
        float ry = GetGamepadAxisMovement(kGamepad, GAMEPAD_AXIS_RIGHT_Y);
        if (btns != 0xFFFFu || std::max({std::abs(lx), std::abs(ly), std::abs(rx), std::abs(ry)}) > 0.5f)
            ps2_host::playsWithPad.store(true, std::memory_order_relaxed);
        data[6] = static_cast<uint8_t>(128 + lx * 127);
        data[7] = static_cast<uint8_t>(128 + ly * 127);
        data[4] = static_cast<uint8_t>(128 + rx * 127);
        data[5] = static_cast<uint8_t>(128 + ry * 127);
    }

    // The keyboard and the mouse work next to a pad: whichever pushes a stick further moves it.
    if (port == 0)
    {
        const ps2_host::KeyboardMousePad keys = ps2_host::keyboardMousePad();
        btns = static_cast<uint16_t>(btns & ~keys.buttons);
        const auto further = [](uint8_t &axis, uint8_t other)
        {
            if (std::abs(other - 128) > std::abs(axis - 128))
                axis = other;
        };
        further(data[4], keys.right.x);
        further(data[5], keys.right.y);
        further(data[6], keys.left.x);
        further(data[7], keys.left.y);
    }

    data[2] = static_cast<uint8_t>(btns & 0xFF);
    data[3] = static_cast<uint8_t>(btns >> 8);
    return true;
}
