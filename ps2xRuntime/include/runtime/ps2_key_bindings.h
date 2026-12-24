#ifndef PS2_KEY_BINDINGS_H
#define PS2_KEY_BINDINGS_H

#include <algorithm>
#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

// Which key or mouse button does what of the pad, and how the page of the menu to change it behaves. The keys have the numbers
// of raylib (GLFW), but nothing here needs the library, so that it can be tested.
namespace ps2_host
{
    enum class PadAction : uint8_t
    {
        Forward, Backward, Leftward, Rightward, Slowly,
        Cross, Square, Triangle, Circle, L1, R1, L2, R2, L3, R3, Start, Select,
        Up, Down, Left, Right,
        count
    };
    inline constexpr size_t kPadActions = static_cast<size_t>(PadAction::count);

    namespace key_code
    {
        inline constexpr int kNone = 0;
        inline constexpr int kMouse = 1000; // and the number of the button: left, right, middle, side, extra
        inline constexpr int kWheelUp = 1010, kWheelDown = 1011;
        inline constexpr int kEscape = 256, kEnter = 257, kTab = 258, kBackspace = 259, kDelete = 261, kRight = 262, kLeft = 263, kDown = 264, kUp = 265;
        inline constexpr int kFirstFunctionKey = 290, kLastFunctionKey = 314;
        inline constexpr int kLeftShift = 340, kLeftControl = 341, kKeypadEnter = 335;

        // The function keys belong to the host: settings, help, whole screen...
        inline constexpr bool canBeUsed(int code)
        {
            return (code >= 32 && code <= 348 && !(code >= kFirstFunctionKey && code <= kLastFunctionKey)) || (code >= kMouse && code < kMouse + 7) ||
                   code == kWheelUp || code == kWheelDown;
        }
    }

    struct PadActionRow
    {
        PadAction action;
        const char *key;   // in the file
        const char *label; // in the menu; in English, see ps2_host_texts.h
        std::array<int, 2> usual;
    };

    inline constexpr std::array<PadActionRow, kPadActions> kPadActionRows = {{
        {PadAction::Forward, "key_forward", "Walk forward", {'W', 0}},
        {PadAction::Backward, "key_backward", "Walk backward", {'S', 0}},
        {PadAction::Leftward, "key_leftward", "Walk left", {'A', 0}},
        {PadAction::Rightward, "key_rightward", "Walk right", {'D', 0}},
        {PadAction::Slowly, "key_slowly", "Walk slowly", {key_code::kLeftControl, 0}},
        {PadAction::Cross, "key_cross", "X: run, greet, accept", {' ', key_code::kLeftShift}},
        {PadAction::Square, "key_square", "Square: hit, brake", {key_code::kMouse, 'F'}},
        {PadAction::Triangle, "key_triangle", "Triangle: use, grab, back", {'E', 0}},
        {PadAction::Circle, "key_circle", "Circle: jump, taunt", {'Q', 0}},
        {PadAction::L1, "key_l1", "L1: target", {key_code::kMouse + 1, 0}},
        {PadAction::R1, "key_r1", "R1: shoot, throw", {'R', 0}},
        {PadAction::L2, "key_l2", "L2: previous weapon", {'Z', key_code::kWheelUp}},
        {PadAction::R2, "key_r2", "R2: next weapon", {'X', key_code::kWheelDown}},
        {PadAction::L3, "key_l3", "L3: look back", {'V', key_code::kMouse + 2}},
        {PadAction::R3, "key_r3", "R3: crouch", {'C', 0}},
        {PadAction::Start, "key_start", "Start: pause", {key_code::kEscape, 'P'}},
        {PadAction::Select, "key_select", "Select: tasks; settings in the pause", {key_code::kTab, 0}},
        {PadAction::Up, "key_up", "D-pad up", {key_code::kUp, 0}},
        {PadAction::Down, "key_down", "D-pad down", {key_code::kDown, 0}},
        {PadAction::Left, "key_left", "D-pad left", {key_code::kLeft, 0}},
        {PadAction::Right, "key_right", "D-pad right", {key_code::kRight, 0}},
    }};

    class KeyBindings
    {
    public:
        KeyBindings()
        {
            for (size_t i = 0u; i < kPadActions; ++i)
                m_codes[i] = kPadActionRows[i].usual;
        }

        const std::array<int, 2> &of(PadAction action) const { return m_codes[static_cast<size_t>(action)]; }

        bool uses(int code) const
        {
            return code != key_code::kNone && std::any_of(m_codes.begin(), m_codes.end(), [code](const std::array<int, 2> &pair) { return pair[0] == code || pair[1] == code; });
        }

        // Gives a key to an action, in the first or the second place, and takes it from whatever had it. False when it cannot be used.
        bool assign(PadAction action, size_t place, int code)
        {
            if (place > 1u || (code != key_code::kNone && !key_code::canBeUsed(code)))
                return false;
            if (code != key_code::kNone)
            {
                for (std::array<int, 2> &pair : m_codes)
                {
                    for (int &other : pair)
                    {
                        if (other == code)
                            other = key_code::kNone;
                    }
                }
            }
            m_codes[static_cast<size_t>(action)][place] = code;
            return true;
        }

        // `down`: whether a key, a button or the wheel is held. Enter accepts and Backspace goes back as in any menu, unless they do
        // something else.
        template <class Down>
        bool held(PadAction action, Down &&down) const
        {
            const std::array<int, 2> &pair = of(action);
            if ((pair[0] != key_code::kNone && down(pair[0])) || (pair[1] != key_code::kNone && down(pair[1])))
                return true;
            const auto spare = [&](int code) { return !uses(code) && down(code); };
            if (action == PadAction::Cross)
                return spare(key_code::kEnter) || spare(key_code::kKeypadEnter);
            return action == PadAction::Triangle && spare(key_code::kBackspace);
        }

        friend bool operator==(const KeyBindings &, const KeyBindings &) = default;

        // The file of the settings has a line "key_cross = 32 340" for each.
        std::string write() const
        {
            std::string text;
            for (const PadActionRow &row : kPadActionRows)
                text += std::string(row.key) + " = " + std::to_string(of(row.action)[0]) + " " + std::to_string(of(row.action)[1]) + "\n";
            return text;
        }

        // What the file does not say, or says wrongly, stays as usual.
        static KeyBindings read(std::string_view text)
        {
            KeyBindings bindings;
            while (!text.empty())
            {
                const size_t end = std::min(text.find('\n'), text.size());
                const std::string_view line = text.substr(0u, end);
                text.remove_prefix(std::min(end + 1u, text.size()));
                const size_t equals = line.find('=');
                if (equals == std::string_view::npos)
                    continue;
                const std::string_view name = line.substr(0u, line.find_first_of(" \t="));
                for (const PadActionRow &row : kPadActionRows)
                {
                    if (name != row.key)
                        continue;
                    std::array<int, 2> codes{};
                    const char *at = line.data() + equals + 1u, *const last = line.data() + line.size();
                    bool good = true;
                    for (int &code : codes)
                    {
                        while (at != last && (*at == ' ' || *at == '\t'))
                            ++at;
                        const auto [rest, error] = std::from_chars(at, last, code);
                        good = good && error == std::errc{} && (code == key_code::kNone || key_code::canBeUsed(code));
                        at = rest;
                    }
                    if (good)
                        bindings.m_codes[static_cast<size_t>(row.action)] = codes;
                }
            }
            return bindings;
        }

    private:
        std::array<std::array<int, 2>, kPadActions> m_codes{};
    };

    // What to call a key that has no letter of its own, in English; an empty text for the rest.
    inline std::string keyName(int code)
    {
        struct Name
        {
            int code;
            const char *text;
        };
        static constexpr Name kNames[] = {
            {0, "-"}, {' ', "Space"}, {256, "Escape"}, {257, "Enter"}, {258, "Tab"}, {259, "Backspace"}, {260, "Insert"}, {261, "Delete"},
            {262, "→"}, {263, "←"}, {264, "↓"}, {265, "↑"}, {266, "Page Up"}, {267, "Page Down"}, {268, "Home"}, {269, "End"}, {280, "Caps Lock"},
            {281, "Scroll Lock"}, {282, "Num Lock"}, {283, "Print Screen"}, {284, "Pause"}, {330, "Num ."}, {331, "Num /"}, {332, "Num *"}, {333, "Num -"},
            {334, "Num +"}, {335, "Num Enter"}, {340, "Left Shift"}, {341, "Left Ctrl"}, {342, "Left Alt"}, {343, "Left Windows"}, {344, "Right Shift"},
            {345, "Right Ctrl"}, {346, "Right Alt"}, {347, "Right Windows"}, {348, "Menu"}, {1000, "Left click"}, {1001, "Right click"},
            {1002, "Middle click"}, {1003, "Side button 1"}, {1004, "Side button 2"}, {1005, "Mouse button 6"}, {1006, "Mouse button 7"},
            {1010, "Wheel up"}, {1011, "Wheel down"}};
        for (const Name &name : kNames)
        {
            if (name.code == code)
                return name.text;
        }
        if (code >= 320 && code <= 329)
            return "Num " + std::to_string(code - 320);
        return {};
    }

    // What the keys and the mouse ask of the page in one frame of the host.
    struct KeysPageInput
    {
        int move = 0, change = 0; // rows down, places to the right
        bool accept = false, back = false, clear = false;
        int pointAt = -1, pointPlace = -1; // the row and the place under the pointer, when it has moved
        int pressed = key_code::kNone;     // any key, button or turn of the wheel
    };

    class KeysPage
    {
    public:
        static constexpr int kUsual = static_cast<int>(kPadActions); // the rows below the actions
        static constexpr int kReturn = kUsual + 1;
        static constexpr int kRows = kReturn + 1;

        bool isOpen() const { return m_open; }
        bool isWaiting() const { return m_waiting; }
        int selected() const { return m_selected; }
        int place() const { return m_place; }

        void open()
        {
            m_open = true;
            m_waiting = false;
            m_selected = m_place = 0;
        }
        void close() { m_open = m_waiting = false; }

        // True when it has changed `bindings`.
        bool step(const KeysPageInput &input, KeyBindings &bindings)
        {
            if (!m_open)
                return false;
            const KeyBindings before = bindings;
            if (m_waiting)
            {
                // Escape is a key like any other (it pauses the game); a function key gives up.
                if (input.pressed == key_code::kNone)
                    return false;
                m_waiting = false;
                bindings.assign(kPadActionRows[static_cast<size_t>(m_selected)].action, static_cast<size_t>(m_place), input.pressed);
                return !(before == bindings);
            }
            if (input.back)
            {
                close();
                return false;
            }
            if (input.pointAt >= 0 && input.pointAt < kRows)
            {
                m_selected = input.pointAt;
                if (input.pointPlace >= 0 && m_selected < kUsual)
                    m_place = std::min(input.pointPlace, 1);
            }
            if (input.move != 0)
                m_selected = (m_selected + (input.move < 0 ? kRows - 1 : 1)) % kRows;
            if (input.change != 0 && m_selected < kUsual)
                m_place = input.change > 0 ? 1 : 0;
            if (m_selected < kUsual)
            {
                if (input.clear)
                    bindings.assign(kPadActionRows[static_cast<size_t>(m_selected)].action, static_cast<size_t>(m_place), key_code::kNone);
                else
                    m_waiting = input.accept;
            }
            else if (input.accept && m_selected == kUsual)
                bindings = KeyBindings{};
            else if (input.accept)
                close();
            return !(before == bindings);
        }

    private:
        bool m_open = false, m_waiting = false;
        int m_selected = 0, m_place = 0;
    };
}

#endif // PS2_KEY_BINDINGS_H
