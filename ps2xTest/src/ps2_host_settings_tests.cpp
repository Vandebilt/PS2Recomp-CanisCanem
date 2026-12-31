#include "MiniTest.h"
#include "runtime/ps2_host_settings.h"
#include "runtime/ps2_host_vibration.h"
#include "ps2_button_textures.h"
#include "ps2_draw_distance.h"
#include "ps2_key_pictures.h"
#include "ps2_monitor_pace.h"
#include "ps2_screen_awake.h"
#include "ps2_picture_pacer.h"

#include <array>
#include <cstring>
#include <set>
#include <string>
#include <vector>

using namespace ps2_host;

namespace
{
    int rowOf(int Settings::*field)
    {
        for (size_t i = 0u; i < kSettingRows.size(); ++i)
        {
            if (kSettingRows[i].field == field)
                return static_cast<int>(i);
        }
        return -1;
    }

    // Moves the menu to a row as a person would, with the pointer.
    void select(SettingsMenu &menu, Settings &settings, int row)
    {
        MenuInput input;
        input.pointAt = row;
        menu.step(input, settings);
    }

    MenuInput pressed(bool MenuInput::*button)
    {
        MenuInput input;
        input.*button = true;
        return input;
    }

    MenuInput moved(int MenuInput::*axis, int by)
    {
        MenuInput input;
        input.*axis = by;
        return input;
    }

    // A monitor that takes pictures from the pacer, or always the newest one, and a game that finishes each a little before or after its time.
    struct Watching
    {
        double refreshes = 120.0, pictures = 120.0; // a second
        double phase = 0.0;                         // of the pictures against the refreshes, in seconds
        double uneven = 0.003;                      // each is up to so much before or after its time
        bool newest = false;
        PicturePacer pacer;
        uint32_t seed = 1u;
        std::vector<double> ready;
        size_t shown = 0u;
        int on = 0; // refreshes that the last one has had
        double now = 0.0, delay = 0.0;
        uint32_t uneven_ones = 0u, unseen = 0u, seen = 0u;

        void watch(double seconds, double stopAt = -1.0, double stop = 0.0)
        {
            const int each = refreshesForEach(refreshes, pictures);
            uneven_ones = unseen = seen = 0u;
            delay = 0.0;
            for (const double end = now + seconds; now < end; now += 1.0 / refreshes)
            {
                while (ready.empty() || ready.back() < now + 0.1)
                {
                    seed = seed * 1664525u + 1013904223u;
                    if (stopAt >= 0.0 && !ready.empty() && ready.back() > stopAt)
                        phase += std::exchange(stop, 0.0);
                    ready.push_back(0.02 + static_cast<double>(ready.size()) / pictures + phase + uneven * (static_cast<double>(seed >> 8u) / 8388608.0 - 1.0));
                }
                int waiting = 0;
                while (ready[shown + static_cast<size_t>(waiting)] <= now)
                    ++waiting;
                const int which = newest ? waiting - 1 : pacer.next(waiting, each);
                ++on;
                if (which < 0)
                    continue;
                if (on != std::max(each, 1))
                    ++uneven_ones;
                on = 0;
                unseen += static_cast<uint32_t>(which);
                shown += static_cast<size_t>(which) + 1u;
                delay += now - ready[shown - 1u];
                ++seen;
            }
            delay = seen != 0u ? delay * 1000.0 / seen : 0.0;
        }
    };
}

void register_ps2_host_settings_tests()
{
    MiniTest::Case("PS2HostSettings", [](TestCase &tc)
    {
        tc.Run("things and people appear farther away, and as on the console when that is chosen", [](TestCase &t)
        {
            std::vector<uint8_t> ram(0x02000000u);
            const auto put = [&ram](uint32_t address, auto value) { std::memcpy(ram.data() + address, &value, sizeof(value)); };
            const auto at = [&ram](uint32_t address) { float value; std::memcpy(&value, ram.data() + address, sizeof(value)); return value; };
            constexpr uint32_t kThings = 0x686DBCu, kPeople = 0x01401000u, kStreet = kPeople + 0x7838u;
            BullyDistances distances;
            distances.apply(ram.data(), 1.5f, 1.5f);
            t.IsTrue(at(kThings) == 0.0f, "nothing before the game has begun");
            put(0x5E4E5Cu, kPeople);
            put(kThings, 1.0f);
            const std::array<float, 7> street = {55.0f, 25.0f, 45.0f, 30.0f, 5.0f, 20.0f, 50.0f}; // the last one is for the rooms
            for (uint32_t i = 0u; i < street.size(); ++i)
                put(kStreet + 4u * i, street[i]);
            for (int picture = 0; picture < 3; ++picture)
                distances.apply(ram.data(), 1.5f, 1.5f);
            t.IsTrue(at(kThings) == 1.5f && at(kStreet) == 82.5f && at(kStreet + 4u) == 37.5f && at(kStreet + 8u) == 67.5f && at(kStreet + 12u) == 45.0f, "half as far again, once");
            t.IsTrue(at(kStreet + 16u) == 5.0f && at(kStreet + 20u) == 20.0f && at(kStreet + 24u) == 50.0f, "those out of sight and in the rooms stay");
            put(kStreet, 40.0f); // the game changes its mind
            distances.apply(ram.data(), 2.0f, 1.5f);
            t.IsTrue(at(kStreet) == 60.0f && at(kStreet + 4u) == 37.5f && at(kThings) == 2.0f, "it follows what the game wants");
            distances.apply(ram.data(), 1.0f, 1.0f);
            t.IsTrue(at(kStreet) == 40.0f && at(kStreet + 4u) == 25.0f && at(kThings) == 1.0f, "and leaves it as it was");
        });

        tc.Run("the screen stays on while the game is in use, and only then", [](TestCase &t)
        {
            static std::vector<unsigned long> said;
            said.clear();
            ScreenAwake awake([](unsigned long what) { said.push_back(what); return 0ul; });
            awake.keep(false);
            t.IsTrue(said.empty(), "a window that nobody sees asks for nothing");
            for (int turn = 0; turn < 3; ++turn)
                awake.keep(true);
            t.IsTrue(said == std::vector<unsigned long>{0x80000003ul}, "in front it asks for the screen and the computer, once");
            awake.keep(false);
            awake.keep(false);
            t.IsTrue(said == std::vector<unsigned long>({0x80000003ul, 0x80000000ul}), "and behind other windows it lets go of them");
        });

        tc.Run("things appear as far away as the computer has time for", [](TestCase &t)
        {
            constexpr double kLasts = 1000.0 / 144.0;
            AutoDistance automatic;
            const auto during = [&automatic](double seconds, double load)
            {
                double farther = 0.0;
                for (double at = 0.0; at < seconds; at += kLasts / 1000.0)
                    farther = automatic.step(load * kLasts, kLasts);
                return farther;
            };
            t.IsTrue(during(0.1, 0.5) == 1.0, "as on the console until it is known that there is time to spare");
            const double soon = during(2.0, 0.5);
            t.IsTrue(soon > 1.1 && soon < 1.3, "then farther, little by little");
            t.IsTrue(during(10.0, 0.5) == AutoDistance::kFarthest, "up to half as far again");
            t.IsTrue(during(20.0, 0.85) == AutoDistance::kFarthest, "with no time to spare, nor wanting, it stays");
            t.IsTrue(during(1.5, 1.0) == 1.0, "and when there is not enough it comes back at once");
            t.IsTrue(during(5.0, 1.0) == 1.0, "but no nearer than on the console");
            during(10.0, 0.5);
            automatic.step(800.0, kLasts); // a place that has to be read from the disc
            t.IsTrue(during(2.0, 0.5) > 1.4, "one slow picture does not count for much");
        });

        tc.Run("every setting survives the trip to the file and back", [](TestCase &t)
        {
            Settings changed;
            for (const SettingRow &row : kSettingRows)
            {
                t.IsTrue(settingAllows(row, changed.*row.field), std::string("the usual value of ") + row.key + " should be allowed");
                if (!changeSetting(row, changed, -1))
                    changeSetting(row, changed, 1);
                t.IsTrue(changed.*row.field != Settings{}.*row.field, std::string(row.key) + " should have another value");
            }
            t.IsTrue(readSettings(writeSettings(changed)) == changed, "what is read should be what was written");
            t.IsTrue(readSettings("") == Settings{}, "an empty file leaves the usual values");
        });

        tc.Run("a damaged settings file changes only what it says well", [](TestCase &t)
        {
            const Settings read = readSettings("samples = 5\nfullscreen=0\r\n  volume =  40 \nbrightness = 900\npictures = 30fps\nmouse_speed\n = 3\nwhatever = 1\nfar_blur = 1");
            Settings expected;
            expected.fullscreen = 0;
            expected.volume = 40;
            expected.farBlur = 1;
            t.IsTrue(read == expected, "values out of range, broken numbers and unknown names should be left out");
        });

        tc.Run("a file from before there were several kinds of antialiasing keeps its choice", [](TestCase &t)
        {
            t.Equals(readSettings("smooth_edges = 0").antialias, static_cast<int>(kNoAntialias), "it was off");
            t.Equals(readSettings("antialias = 3\nsmooth_edges = 7").antialias, static_cast<int>(kMorphological), "what makes no sense is left out");
        });

        tc.Run("left and right stop at the ends and accept goes round", [](TestCase &t)
        {
            SettingsMenu menu;
            Settings settings;
            settings.native = 0;
            menu.step(pressed(&MenuInput::toggle), settings);
            select(menu, settings, rowOf(&Settings::samples));
            settings.samples = 8;
            t.IsTrue(menu.step(moved(&MenuInput::change, 1), settings) && settings.samples == 16, "one to the right");
            t.IsTrue(!menu.step(moved(&MenuInput::change, 1), settings) && settings.samples == 16, "there is nothing further");
            t.IsTrue(menu.step(pressed(&MenuInput::accept), settings) && settings.samples == 0, "accept starts again");

            select(menu, settings, rowOf(&Settings::volume));
            t.IsTrue(!menu.step(moved(&MenuInput::change, 1), settings) && settings.volume == 100, "the volume is at its top");
            t.IsTrue(menu.step(moved(&MenuInput::change, -1), settings) && settings.volume == 90, "and goes down in steps");
            settings.volume = 0;
            t.Equals(settingText(kSettingRows[static_cast<size_t>(rowOf(&Settings::volume))], settings), std::string("Silence"), "no volume has a name");
        });

        tc.Run("moving goes through every row that applies and round", [](TestCase &t)
        {
            SettingsMenu menu;
            Settings settings;
            menu.step(pressed(&MenuInput::toggle), settings);
            const int window = rowOf(&Settings::windowHeight);
            for (const int fullscreen : {1, 0})
            {
                settings.fullscreen = fullscreen;
                select(menu, settings, 0);
                std::set<int> seen;
                do
                {
                    seen.insert(menu.selected());
                    menu.step(moved(&MenuInput::move, 1), settings);
                } while (menu.selected() != 0 && seen.size() < 50u);
                t.Equals(seen.size(), static_cast<size_t>(SettingsMenu::kRows - fullscreen - 2), "rows on the way down, without the two that only count as the console");
                t.Equals(seen.count(window), static_cast<size_t>(1 - fullscreen), "the size of the window only counts when there is one");
                menu.step(moved(&MenuInput::move, -1), settings);
                t.Equals(menu.selected(), static_cast<int>(SettingsMenu::kClose), "up from the first is the last");
            }
        });

        tc.Run("the menu opens, brings back the recommended values and closes", [](TestCase &t)
        {
            SettingsMenu menu;
            Settings settings, usual;
            settings.samples = 1;
            settings.language = usual.language = 3;
            settings.pictures = usual.pictures = 144;
            settings.volume = usual.volume = 20;
            settings.mouseSpeed = usual.mouseSpeed = 150;
            settings.mouseInvertY = usual.mouseInvertY = 1;
            t.IsTrue(!menu.step(moved(&MenuInput::change, 1), settings) && settings.samples == 1, "closed it changes nothing");
            menu.step(pressed(&MenuInput::toggle), settings);
            t.IsTrue(menu.isOpen(), "it opens");
            select(menu, settings, SettingsMenu::kRecommended);
            t.IsTrue(menu.step(pressed(&MenuInput::accept), settings) && settings == usual, "the recommended values are the usual ones, but for what is a matter of taste: language, pictures per second, volume and mouse");
            t.IsTrue(!menu.step(pressed(&MenuInput::accept), settings), "asking again changes nothing");
            select(menu, settings, SettingsMenu::kReturn);
            menu.step(pressed(&MenuInput::accept), settings);
            t.IsTrue(!menu.isOpen(), "the last row closes it");
            menu.step(pressed(&MenuInput::toggle), settings);
            menu.step(pressed(&MenuInput::back), settings);
            t.IsTrue(!menu.isOpen(), "and so does going back");
        });

        tc.Run("whoever wants to close the game is not asked again", [](TestCase &t)
        {
            SettingsMenu menu;
            Settings settings;
            menu.step(pressed(&MenuInput::toggle), settings);
            select(menu, settings, SettingsMenu::kClose);
            t.IsFalse(menu.closes(), "to be on its row is not to choose it");
            t.IsFalse(menu.step(pressed(&MenuInput::accept), settings), "no setting changes");
            t.IsTrue(menu.closes(), "choosing it is enough");
            SettingsMenu other;
            other.close();
            t.IsTrue(other.closes() && !other.isOpen(), "and from the pause of the game, or with its key, no menu opens");
        });

        tc.Run("the row of the keys asks for their page once", [](TestCase &t)
        {
            SettingsMenu menu;
            Settings settings;
            menu.step(pressed(&MenuInput::toggle), settings);
            select(menu, settings, SettingsMenu::kKeys);
            t.IsFalse(menu.takeKeys(), "to stand on it is not enough");
            t.IsFalse(menu.step(pressed(&MenuInput::accept), settings), "no setting changes");
            t.IsTrue(menu.takeKeys() && !menu.takeKeys() && menu.isOpen(), "it is asked for once, and the menu waits behind");
        });

        tc.Run("every choice can be told from the others, and some explain themselves", [](TestCase &t)
        {
            for (const SettingRow &row : kSettingRows)
            {
                Settings settings;
                std::set<std::string> texts;
                for (size_t i = 0u; i < row.choiceCount(); ++i)
                {
                    settings.*row.field = row.choices[i].value;
                    texts.insert(settingText(row, settings));
                    t.IsTrue(settingHelp(row, settings) != nullptr, std::string("a help for ") + row.key);
                }
                t.Equals(texts.size(), row.choiceCount(), std::string("texts of ") + row.key);
            }
            Settings settings;
            const SettingRow &row = kSettingRows[static_cast<size_t>(rowOf(&Settings::samples))];
            settings.samples = 8;
            t.IsTrue(std::string(settingHelp(row, settings)) == row.help, "a choice without a help has that of its row");
            settings.samples = 16;
            t.IsTrue(std::string(settingHelp(row, settings)) != row.help, "and the others their own");
        });

        tc.Run("what the native drawing does by itself is not for the menu to choose", [](TestCase &t)
        {
            Settings settings;
            const auto applies = [&settings](int Settings::*field) { return settingApplies(kSettingRows[static_cast<size_t>(rowOf(field))], settings); };
            t.IsTrue(settings.native == 1 && !applies(&Settings::samples) && !applies(&Settings::farBlur), "the size is that of the window");
            t.IsTrue(applies(&Settings::cleanMenus), "but the letters may be as the game has them");
            settings.native = 0;
            t.IsTrue(applies(&Settings::samples) && applies(&Settings::cleanMenus) && applies(&Settings::farBlur), "as the console, all of it");
            settings.antialias = kNoAntialias;
            t.Equals(nativeSamplesFor(settings), 1, "edges as they come");
            settings.antialias = kFxaa;
            t.Equals(nativeSamplesFor(settings), 4, "smooth");
        });

        tc.Run("the monitor changes only when the pictures do not fall evenly on its refreshes", [](TestCase &t)
        {
            const std::vector<int> rates = {59, 60, 120, 144, 165, 180};
            t.Equals(monitorRateFor(120, 180, rates), 120, "of 180, one picture would last twice as long as the next");
            t.IsTrue(monitorRateFor(60, 180, rates) == 0 && monitorRateFor(90, 180, rates) == 0 && monitorRateFor(120, 120, rates) == 0, "even as it is");
            t.Equals(monitorRateFor(60, 144, rates), 180, "the fastest of those that fit");
            t.IsTrue(monitorRateFor(120, 144, {60, 144}) == 0 && monitorRateFor(30, 144, rates) == 0 && monitorRateFor(0, 180, rates) == 0, "nothing better, or nothing to match");
            t.Equals(monitorRateFor(60, 59, rates), 0, "59 is 59.94");
        });

        tc.Run("only the full screen that asks for it changes the monitor", [](TestCase &t)
        {
            Settings settings = readSettings("fullscreen = 1\npictures = 144"); // as the files were when there was a single kind
            t.Equals(settings.fullscreen, static_cast<int>(kBorderless), "the usual one is a window as big as the screen");
            t.Equals(picturesForMonitor(settings), 0, "which leaves the monitor alone, and the screen does not blink");
            settings.fullscreen = kInWindow;
            t.Equals(picturesForMonitor(settings), 0, "and so does a small one");
            settings.fullscreen = kInStep;
            t.Equals(picturesForMonitor(settings), 144, "the other goes with the pictures");
        });

        tc.Run("a borderless window is not taken for the full screen of the driver", [](TestCase &t)
        {
            t.Equals(rowsOfWindow(kBorderless, 1440), 1441, "it has a row more than the screen, below it");
            t.Equals(rowsOfWindow(kInStep, 1440), 1440, "the other is exactly the screen");
        });

        tc.Run("F11 goes to a window and back to the same full screen", [](TestCase &t)
        {
            for (const int whole : {static_cast<int>(kBorderless), static_cast<int>(kInStep)})
            {
                t.Equals(displayAfterF11(whole, whole), static_cast<int>(kInWindow), "to a window");
                t.Equals(displayAfterF11(kInWindow, whole), whole, "and back");
            }
        });

        tc.Run("every picture stays on the monitor for as long as the others, though they are not finished on time", [](TestCase &t)
        {
            t.IsTrue(refreshesForEach(120.0, 120.0) == 1 && refreshesForEach(180.0, 90.0) == 2 && refreshesForEach(180.0, 60.0) == 3 && refreshesForEach(59.0, 60.0) == 1, "when they go into each other");
            t.IsTrue(refreshesForEach(144.0, 60.0) == 0 && refreshesForEach(180.0, 120.0) == 0 && refreshesForEach(60.0, 120.0) == 0 && refreshesForEach(0.0, 60.0) == 0, "and when they do not");
            for (const auto &[refreshes, pictures] : {std::pair{120.0, 120.0}, {180.0, 90.0}, {180.0, 60.0}, {119.998, 120.0}, {120.002, 120.0}})
            {
                for (const double phase : {0.0, 0.0028, 0.0055})
                {
                    Watching screen;
                    screen.refreshes = refreshes;
                    screen.pictures = pictures;
                    screen.phase = phase;
                    screen.watch(2.0);
                    screen.watch(60.0);
                    t.IsTrue(screen.uneven_ones <= 1u && screen.unseen <= 1u, "none is missed or seen twice in a minute");
                    t.IsTrue(screen.delay < 1000.0 / pictures + 5.0, "and none waits for much more than one");
                }
            }
            Watching newest;
            newest.phase = 0.0028;
            newest.newest = true;
            newest.watch(60.0);
            t.IsTrue(newest.unseen > 500u, "taking always the newest one loses one of each ten");
        });

        tc.Run("the line of pictures is short again after a stop", [](TestCase &t)
        {
            Watching screen;
            screen.phase = 0.0028;
            screen.uneven = 0.001;
            screen.watch(5.0);
            screen.watch(1.0);
            const double before = screen.delay;
            screen.watch(3.0, screen.now + 0.5, 0.2);
            screen.watch(20.0);
            screen.watch(1.0);
            t.IsTrue(screen.delay < before + 1.0, "no more delay than before");

            PicturePacer pacer;
            t.Equals(pacer.next(6, 1), 5, "a game that catches up at once: the newest one");
            t.Equals(pacer.next(0, 1), -1, "nothing new: the last one goes on");
            t.Equals(pacer.next(2, 0), 1, "with no number of refreshes for each, the newest");
        });

        tc.Run("a key is drawn where the button of the console was", [](TestCase &t)
        {
            std::string written;
            KeyPainter painter(64, [&written](const std::string &text, int height)
                               {
                                   written = text;
                                   return Cover{height / 2, height, std::vector<uint8_t>(static_cast<size_t>(height / 2 * height), 255u)};
                               });
            painter.key(0.0f, 0.0f, 1.0f, 1.0f, "E");
            const ps2gs::TexturePicture picture = painter.within(32.0f, 64.0f, 8.0f, 40.0f, 24.0f, 56.0f); // a button of 16 x 16 in a texture of 32 x 64
            t.IsTrue(picture.width == 128u && picture.height == 256u && picture.texels.size() == 128u * 256u, "the texture, as much larger as the key is");
            const auto at = [&picture](uint32_t x, uint32_t y) { return picture.texels[static_cast<size_t>(y) * picture.width + x]; };
            t.Equals(written, std::string("E"), "with its name");
            t.IsTrue(at(5u, 5u) == 0u && at(64u, 150u) == 0u && at(33u, 161u) == 0u, "nothing around it, nor in its round corners");
            t.IsTrue((at(64u, 162u) >> 24u) == 128u && (at(64u, 162u) & 0xFFu) < 40u, "a dark edge");
            t.IsTrue((at(44u, 175u) & 0xFFu) > 230u && (at(64u, 190u) & 0xFFu) < 40u, "a light face and dark letters");
            t.IsTrue(KeyPainter::letters("Ñ") == 1u && KeyPainter::letters("Espacio") == 7u, "letters, not bytes");

            std::set<uint64_t> held;
            for (const ButtonTexture &texture : kButtonTextures)
            {
                held.insert(texture.holds);
                t.IsTrue(texture.left < texture.right && texture.right <= texture.columns && texture.top < texture.bottom && texture.bottom <= texture.rows, "within its texture");
                t.IsTrue(texture.button == kLeftStick || texture.button == kRightStick || (texture.button >= static_cast<int>(PadAction::Cross) && texture.button < static_cast<int>(PadAction::count)), "a button that there is");
            }
            t.IsTrue(!held.empty() && held.size() == kButtonTextures.size(), "each only once");
        });

        tc.Run("supersampling asks for more samples than are shown", [](TestCase &t)
        {
            Settings settings;
            settings.samples = 4;
            t.Equals(samplesFor(settings, 8), 4, "without it, those of the setting");
            settings.antialias = kSupersampling;
            t.Equals(samplesFor(settings, 8), 16, "with it, four for each point of 1280 x 896");
            t.IsTrue(averagedPixels(settings, 4.0f) == 2.0f, "that are averaged two by two");
            settings.samples = 1;
            t.IsTrue(samplesFor(settings, 8) == 4 && averagedPixels(settings, 2.0f) == 2.0f, "also at the size of the console");
            settings.samples = 16;
            t.IsTrue(samplesFor(settings, 8) == 16 && averagedPixels(settings, 4.0f) == 1.0f, "there are no more than sixteen");
            settings.samples = 0;
            t.IsTrue(samplesFor(settings, 4) == 4 && averagedPixels(settings, 2.0f) == 1.0f, "the automatic size decides by itself");
        });

        // Seconds until the size changes, with the card at `busy` of its time; 0 when it does not in `most`.
        static const auto play = [](AutoSamples &size, double pictures, double waiting, double busy, int most)
        {
            for (int second = 1; second <= most; ++second)
            {
                if (size.step(1.0, pictures, 60.0, waiting, busy))
                    return second;
            }
            return 0;
        };

        tc.Run("the samples that are asked for are the most: the card that cannot keep up gets half, and half again", [](TestCase &t)
        {
            AutoSamples size(16);
            t.Equals(size.samples(), 16, "those that are asked for first");
            t.Equals(play(size, 40.0, 0.4, 1.0, 20), 3, "three slow seconds");
            t.Equals(size.samples(), 8, "are half");
            t.Equals(play(size, 40.0, 0.4, 1.0, 20), 3, "and three more");
            t.Equals(size.samples(), 4, "half again");
            t.Equals(play(size, 40.0, 0.4, 1.0, 100), 0, "never less");
            t.Equals(AutoSamples().samples(), AutoSamples::kBig, "on its own it begins with the big one");
        });

        tc.Run("the sharpness only goes down for what the graphics card is to blame for", [](TestCase &t)
        {
            AutoSamples size;
            t.Equals(play(size, 60.0, 0.3, 0.9, 100), 0, "waiting for the card is fine while the pictures arrive");
            t.Equals(play(size, 40.0, 0.02, 0.9, 100), 0, "slow for another reason: less would not help");
            for (int i = 0; i < 20; ++i)
                t.IsTrue(play(size, 50.0, 0.3, 1.0, 1) == 0 && play(size, 60.0, 0.1, 0.9, 10) == 0, "a bad moment now and then is not enough");
            int seconds = 0;
            while (size.samples() == AutoSamples::kBig && seconds < 100)
                size.step(1.0, seconds++ % 3 == 0 ? 57.0 : 60.0, 60.0, 0.2, 0.95);
            t.IsTrue(seconds < 20, "one of every three seconds is");
        });

        tc.Run("the sharpness goes up only when the card has shown that it can", [](TestCase &t)
        {
            constexpr int kWatch = static_cast<int>(AutoSamples::kWatch);
            AutoSamples busy(8, 4), idle(8, 4), sometimes(8, 4), loading(8, 4), silent(8, 4);
            t.Equals(busy.samples(), 4, "the one that kept up the last time");
            t.Equals(play(busy, 60.0, 0.0, 0.5, 5000), 0, "twice as much would not fit");
            t.Equals(play(idle, 60.0, 0.0, 0.3, 5000), kWatch, "it would, for as long as it was watched");
            t.Equals(idle.samples(), 8, "so it goes up");
            t.Equals(play(sometimes, 60.0, 0.0, 0.3, 300) + play(sometimes, 60.0, 0.0, 0.5, 5), 0, "one place that needs more");
            t.Equals(play(sometimes, 60.0, 0.0, 0.3, 5000), 2 * kWatch - 305, "is remembered until the next round");
            t.Equals(play(loading, 5.0, 0.0, 0.02, 5000), 0, "a screen that loads says nothing");
            t.Equals(play(silent, 60.0, 0.0, 0.0, 5000), 0, "nor does a card that does not tell");
            t.Equals(AutoSamples(16, 8).samples(), 8, "between both");
            t.Equals(AutoSamples(4, 8).samples(), 4, "never more than what is asked for");
            t.Equals(AutoSamples(8, 0).samples(), 8, "nothing was known");
        });

        tc.Run("the file keeps the samples that the card kept up with, out of the menu", [](TestCase &t)
        {
            Settings settings;
            t.IsTrue(writeSettings(settings).find("samples_kept") == std::string::npos, "nothing to keep yet");
            settings.samplesKept = 4;
            t.IsTrue(readSettings(writeSettings(settings)) == settings, "what is read should be what was written");
            t.Equals(readSettings("samples_kept = 5").samplesKept, 0, "what makes no sense is left out");
        });

        tc.Run("what a game sends to the motors goes to the one that it said for each byte", [](TestCase &t)
        {
            ps2_host::ActuatorMap map;
            const uint8_t sent[6] = {1u, 200u, 7u, 7u, 7u, 7u}, none[6] = {}, crossed[6] = {1u, 0u, 0xFFu, 0xFFu, 0xFFu, 0xFFu};
            t.Equals(map.motors(sent), 0x100u | 200u, "the small one first and then the big one, unless it says otherwise");
            t.Equals(map.motors(none), 0u, "still");
            map.align(crossed);
            t.Equals(map.motors(sent), 1u, "200 has no first bit, so the small one stays still, and the big one gets 1");
        });

        tc.Run("the sign of the vibration comes up when it goes on, and not with a jolt", [](TestCase &t)
        {
            ps2_host::VibrationSign sign;
            const uint32_t full = 0x100u | 255u;
            t.Equals(sign.update(0u, 1.0), 0.0f, "nothing to say");
            t.Equals(sign.update(full, 2.0), 0.0f, "it may be a jolt");
            t.Equals(sign.update(0u, 2.05), 0.0f, "and it was");
            t.Equals(sign.update(0u, 3.0), 0.0f, "so nothing");
            t.Equals(sign.update(full, 4.0), 0.0f, "another");
            t.Equals(sign.update(full, 4.15), 1.0f, "that goes on: here it is");
            t.Equals(sign.update(0u, 4.25), 1.0f, "a gap does not take it away");
            t.Equals(sign.update(full, 4.28), 1.0f, "nor bring it up again");
            t.Equals(sign.update(0u, 4.5), 0.0f, "its end does");
            t.Equals(sign.update(100u, 5.0), 0.0f, "and the next one begins from nothing");
            t.IsTrue(sign.update(100u, 5.2) > 0.3f && sign.update(100u, 5.2) < 0.5f, "as strong as it is");
        });
    });
}
