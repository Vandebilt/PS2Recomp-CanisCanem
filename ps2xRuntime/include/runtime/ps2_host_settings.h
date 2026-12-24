#ifndef PS2_HOST_SETTINGS_H
#define PS2_HOST_SETTINGS_H

#include <algorithm>
#include <array>
#include <charconv>
#include <cstddef>
#include <string>
#include <string_view>
#include <utility>

// What the person playing can change while the game runs, and how the menu for it behaves. Nothing here knows of the host's
// libraries, so that it can be tested: ps2_host_screen.h draws the menu and applies the values.
namespace ps2_host
{
    struct Settings
    {
        int language = 0;        // see languageOf in ps2_host_texts.h
        int samples = 0;         // per pixel of the console, which gives the size of the picture; 0: see AutoSamples
        int fullscreen = 1;
        int windowHeight = 1080; // of the window (16:9) when it is not the whole screen
        int antialias = 1;       // see Antialias
        int cleanMenus = 1;      // rebuild the outlines of what the game draws at the console's resolution
        int farBlur = 0;
        int motionBlur = 0;      // from 0, none, to 3, the longest trails
        int pictures = 60;       // per second, at most
        int brightness = 100;    // percent, as the rest
        int volume = 100;
        int mouseSpeed = 100;
        int mouseInvertY = 0;
        int showRates = 1;
        int samplesKept = 0; // those that the graphics card kept up with the last time (see AutoSamples); 0: not known. Not in the menu

        friend bool operator==(const Settings &, const Settings &) = default;
    };

    enum Antialias : int
    {
        kNoAntialias,
        kFxaa,          // the short form of FXAA: a blur along the edges
        kFxaaQuality,   // the long one, that follows every edge to its ends
        kMorphological, // the shapes of the edges, as MLAA and SMAA
        kSupersampling  // more samples than are shown, averaged
    };

    struct SettingChoice
    {
        int value = 0;
        const char *text = nullptr;
        const char *help = nullptr; // in the place of the help of its row
    };

    struct SettingRow
    {
        int Settings::*field;
        const char *key;   // in the file
        const char *label; // in the menu, with `help` below it; in English, see ps2_host_texts.h
        const char *help;
        std::array<SettingChoice, 8> choices; // those with a text; with none, a percentage from `low` to `high`
        int low = 0, high = 0, step = 1;

        constexpr size_t choiceCount() const
        {
            size_t count = 0u;
            while (count < choices.size() && choices[count].text != nullptr)
                ++count;
            return count;
        }
    };

    inline constexpr std::array<SettingChoice, 8> kNoOrYes = {{{0, "No"}, {1, "Yes"}}};
    inline constexpr std::array<SettingRow, 14> kSettingRows = {{
        {&Settings::language, "language", "Language", "That of this menu, the keys and the help. The game keeps its own.",
         {{{0, "As in Windows"}, {1, "English"}, {2, "Español"}, {3, "Français"}, {4, "Deutsch"}, {5, "Italiano"}, {6, "Português"}}}},
        {&Settings::samples, "samples", "Internal resolution", "The sharpness, at most: it goes down by itself while the graphics card cannot keep up.",
         {{{0, "Automatic", "2560 x 1792, or 1280 x 896 while the graphics card cannot keep up."},
           {1, "640 x 448 (PS2)", "The resolution of the console."},
           {4, "1280 x 896"},
           {8, "2560 x 1792"},
           {16, "2560 x 1792 maximum", "Twice the work for the graphics card: few can keep up with it."}}}},
        {&Settings::fullscreen, "fullscreen", "Display", "The whole screen, or a window (F11).", {{{0, "Window"}, {1, "Full screen"}}}},
        {&Settings::windowHeight, "window_height", "Window size", "Only when the game is in a window.",
         {{{720, "1280 x 720"}, {900, "1600 x 900"}, {1080, "1920 x 1080"}, {1440, "2560 x 1440"}}}},
        {&Settings::antialias, "antialias", "Antialiasing", "Smooths the steps of leaves, fences and roofs (F5: next).",
         {{{kNoAntialias, "None", "The edges as they come, with their steps (F5: next)."},
           {kFxaa, "Fast FXAA", "Blurs a little along the edges (F5: next)."},
           {kFxaaQuality, "Quality FXAA", "Follows each edge to its end: long lines come out cleaner (F5: next)."},
           {kMorphological, "Morphological (as SMAA)", "Redraws the shape of the edges and leaves the textures alone (F5: next)."},
           {kSupersampling, "Supersampling (SSAA)", "Averages more points: the steadiest and softest, and the most work (F5: next)."}}}},
        {&Settings::cleanMenus, "clean_menus", "Sharp texts and menus", "Redraws the outlines of the letters, which the game draws at 640 x 448.", kNoOrYes},
        {&Settings::farBlur, "far_blur", "Distance blur", "The game's own, which at this resolution is seen double (F6).", kNoOrYes},
        {&Settings::motionBlur, "motion_blur", "Motion blur", "What moves leaves a trail, as in films (F7).", {{{0, "No"}, {1, "Soft"}, {2, "Medium"}, {3, "Strong"}}}},
        {&Settings::pictures, "pictures", "Pictures per second", "The more, the smoother; 30 is as on the console (F3).",
         {{{30, "30"}, {60, "60"}}}},
        {&Settings::brightness, "brightness", "Brightness", "Makes the picture lighter or darker.", {}, 50, 150, 5},
        {&Settings::volume, "volume", "Volume", "F9 turns the sound off and on again.", {}, 0, 100, 10},
        {&Settings::mouseSpeed, "mouse_speed", "Mouse speed", "How far the mouse turns the camera (keys + and -).", {}, 20, 400, 10},
        {&Settings::mouseInvertY, "mouse_invert_y", "Invert the mouse up and down", "Moving the mouse up lowers the view.", kNoOrYes},
        {&Settings::showRates, "show_rates", "Frame counter", "The real pictures per second, at the top left (F2).", kNoOrYes},
    }};

    inline bool settingAllows(const SettingRow &row, int value)
    {
        const size_t count = row.choiceCount();
        if (count == 0u)
            return value >= row.low && value <= row.high;
        return std::any_of(row.choices.begin(), row.choices.begin() + static_cast<std::ptrdiff_t>(count), [value](const SettingChoice &choice) { return choice.value == value; });
    }

    // Whether the row does something with the rest as it is.
    inline bool settingApplies(const SettingRow &row, const Settings &settings)
    {
        return row.field != &Settings::windowHeight || settings.fullscreen == 0;
    }

    inline const char *settingHelp(const SettingRow &row, const Settings &settings)
    {
        for (const SettingChoice &choice : row.choices)
        {
            if (choice.text != nullptr && choice.value == settings.*row.field && choice.help != nullptr)
                return choice.help;
        }
        return row.help;
    }

    inline std::string settingText(const SettingRow &row, const Settings &settings)
    {
        const int value = settings.*row.field;
        for (size_t i = 0u; i < row.choiceCount(); ++i)
        {
            if (row.choices[i].value == value)
                return row.choices[i].text;
        }
        if (row.field == &Settings::volume && value == 0)
            return "Silence";
        return std::to_string(value) + " %";
    }

    // The next value in a direction (-1 or 1). At the ends it stays, or goes round to the other end with `around`.
    inline bool changeSetting(const SettingRow &row, Settings &settings, int direction, bool around = false)
    {
        int &value = settings.*row.field;
        const int before = value;
        const int count = static_cast<int>(row.choiceCount());
        if (count != 0)
        {
            int at = 0;
            while (at < count - 1 && row.choices[static_cast<size_t>(at)].value != value)
                ++at;
            at += direction;
            at = around ? (at + count) % count : std::clamp(at, 0, count - 1);
            value = row.choices[static_cast<size_t>(at)].value;
        }
        else
        {
            value += direction * row.step;
            if (around && value > row.high)
                value = row.low;
            else if (around && value < row.low)
                value = row.high;
            value = std::clamp(value, row.low, row.high);
        }
        return value != before;
    }

    // The file has a line "key = value" for each.
    inline std::string writeSettings(const Settings &settings)
    {
        std::string text;
        for (const SettingRow &row : kSettingRows)
            text += std::string(row.key) + " = " + std::to_string(settings.*row.field) + "\n";
        if (settings.samplesKept != 0)
            text += "samples_kept = " + std::to_string(settings.samplesKept) + "\n";
        return text;
    }

    // `settings` with what the file says. What it does not say, or says wrongly, stays as it was.
    inline Settings readSettings(std::string_view text, Settings settings = {})
    {
        constexpr std::string_view kBlank = " \t\r";
        while (!text.empty())
        {
            const size_t end = std::min(text.find('\n'), text.size());
            const std::string_view line = text.substr(0u, end);
            text.remove_prefix(std::min(end + 1u, text.size()));
            const size_t equals = line.find('=');
            if (equals == std::string_view::npos)
                continue;
            const auto trimmed = [kBlank](std::string_view part)
            {
                const size_t first = part.find_first_not_of(kBlank);
                return first == std::string_view::npos ? std::string_view{} : part.substr(first, part.find_last_not_of(kBlank) - first + 1u);
            };
            const std::string_view key = trimmed(line.substr(0u, equals)), number = trimmed(line.substr(equals + 1u));
            int value = 0;
            const auto [rest, error] = std::from_chars(number.data(), number.data() + number.size(), value);
            if (error != std::errc{} || rest != number.data() + number.size())
                continue;
            if (key == "smooth_edges" && (value == 0 || value == 1)) // from before there were several kinds
                settings.antialias = value;
            if (key == "samples_kept" && (value == 4 || value == 8 || value == 16))
                settings.samplesKept = value;
            for (const SettingRow &row : kSettingRows)
            {
                if (key == row.key && settingAllows(row, value))
                    settings.*row.field = value;
            }
        }
        return settings;
    }

    // The samples per pixel of the console that the renderer works with. `automatic`: those of AutoSamples.
    inline int samplesFor(const Settings &settings, int automatic)
    {
        if (settings.samples == 0)
            return automatic;
        if (settings.antialias != kSupersampling)
            return settings.samples;
        return settings.samples == 1 ? 4 : 16;
    }

    // How many pixels of a picture with `scale` times the console's each way go into one of those that the settings show.
    inline float averagedPixels(const Settings &settings, float scale)
    {
        const float shown = settings.samples == 1 ? 1.0f : settings.samples == 4 ? 2.0f : 4.0f;
        return std::max(scale / shown, 1.0f);
    }

    // The size of the picture that keeps up. The largest that is wanted is tried first, or the one that kept up the last time; when the
    // graphics card holds the game back it goes down by half, to four samples at the least. It goes up again only when the card has
    // shown for a good while that twice the work would fit: to try would cost a few seconds of a slower game each time.
    class AutoSamples
    {
    public:
        static constexpr int kBig = 8, kSmall = 4;
        static constexpr double kWatch = 600.0; // seconds of play before it goes up
        static constexpr double kRoom = 0.75;   // of the time between two pictures, what the card may need for the larger ones

        explicit AutoSamples(int most = kBig, int first = 0) : m_most(most), m_now(first >= kSmall && first < most ? first : most) {}

        int samples() const { return m_now; }

        // Over the last `seconds`: the pictures per second, of the `wanted`, and the parts of the time that the game spent waiting for
        // the card and that the card spent on the pictures (0 when it does not say). True when samples() has changed.
        bool step(double seconds, double pictures, double wanted, double waiting, double busy)
        {
            // One picture lost in a second is seen; a bad moment, as a place that is new, is not enough.
            const bool slow = waiting > 0.05 && pictures < wanted - 1.0;
            m_slow = slow ? m_slow + seconds : std::max(m_slow - seconds / 8.0, 0.0);
            if (m_slow >= 2.5 && m_now > kSmall)
                return change(m_now / 2);
            if (m_now >= m_most || busy <= 0.0 || pictures < wanted / 2.0) // a screen that loads says nothing about the others
                return false;
            m_watched += seconds;
            m_load = std::max(m_load, busy / pictures * wanted);
            if (m_watched < kWatch)
                return false;
            if (2.0 * m_load <= kRoom)
                return change(m_now * 2);
            m_watched = m_load = 0.0;
            return false;
        }

    private:
        bool change(int samples)
        {
            m_now = samples;
            m_slow = m_watched = m_load = 0.0;
            return true;
        }

        int m_most, m_now;
        double m_slow = 0.0, m_watched = 0.0, m_load = 0.0;
    };

    // What the keys, the mouse and the pad ask of the menu in one frame of the host.
    struct MenuInput
    {
        bool toggle = false; // open or close it
        bool back = false;
        bool accept = false;
        int move = 0;     // rows down
        int change = 0;   // values to the right
        int pointAt = -1; // the row under the pointer, when it has moved
    };

    class SettingsMenu
    {
    public:
        static constexpr int kKeys = static_cast<int>(kSettingRows.size()); // the rows below the settings: the page of the keys...
        static constexpr int kRecommended = kKeys + 1;
        static constexpr int kReturn = kRecommended + 1;
        static constexpr int kRows = kReturn + 1;

        bool isOpen() const { return m_open; }
        int selected() const { return m_selected; }
        // Whether the page of the keys was asked for, once.
        bool takeKeys() { return std::exchange(m_keys, false); }

        // True when it has changed `settings`.
        bool step(const MenuInput &input, Settings &settings)
        {
            if (input.toggle)
            {
                m_open = !m_open;
                return false;
            }
            if (!m_open)
                return false;
            if (input.back)
            {
                m_open = false;
                return false;
            }
            if (input.pointAt >= 0 && input.pointAt < kRows && applies(input.pointAt, settings))
                m_selected = input.pointAt;
            if (input.move != 0)
            {
                const int way = input.move < 0 ? kRows - 1 : 1;
                do
                    m_selected = (m_selected + way) % kRows;
                while (!applies(m_selected, settings));
            }
            if (m_selected < kKeys)
            {
                const SettingRow &row = kSettingRows[static_cast<size_t>(m_selected)];
                if (input.change != 0)
                    return changeSetting(row, settings, input.change);
                return input.accept && changeSetting(row, settings, 1, true);
            }
            if (!input.accept)
                return false;
            if (m_selected == kKeys)
            {
                m_keys = true;
                return false;
            }
            if (m_selected == kReturn)
            {
                m_open = false;
                return false;
            }
            const Settings before = settings;
            settings = Settings{};
            settings.language = before.language; // nobody recommends one
            return !(settings == before);
        }

    private:
        static bool applies(int row, const Settings &settings)
        {
            return row >= kKeys || settingApplies(kSettingRows[static_cast<size_t>(row)], settings);
        }

        bool m_open = false, m_keys = false;
        int m_selected = 0;
    };
}

#endif // PS2_HOST_SETTINGS_H
