#include "MiniTest.h"
#include "runtime/ps2_host_settings.h"

#include <set>
#include <string>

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
}

void register_ps2_host_settings_tests()
{
    MiniTest::Case("PS2HostSettings", [](TestCase &tc)
    {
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
                t.Equals(seen.size(), static_cast<size_t>(SettingsMenu::kRows - fullscreen), "rows on the way down");
                t.Equals(seen.count(window), static_cast<size_t>(1 - fullscreen), "the size of the window only counts when there is one");
                menu.step(moved(&MenuInput::move, -1), settings);
                t.Equals(menu.selected(), static_cast<int>(SettingsMenu::kReturn), "up from the first is the last");
            }
        });

        tc.Run("the menu opens, brings back the recommended values and closes", [](TestCase &t)
        {
            SettingsMenu menu;
            Settings settings, usual;
            settings.samples = 1;
            settings.language = usual.language = 3;
            t.IsTrue(!menu.step(moved(&MenuInput::change, 1), settings) && settings.samples == 1, "closed it changes nothing");
            menu.step(pressed(&MenuInput::toggle), settings);
            t.IsTrue(menu.isOpen(), "it opens");
            select(menu, settings, SettingsMenu::kRecommended);
            t.IsTrue(menu.step(pressed(&MenuInput::accept), settings) && settings == usual, "the recommended values are the usual ones, in the language that was chosen");
            t.IsTrue(!menu.step(pressed(&MenuInput::accept), settings), "asking again changes nothing");
            select(menu, settings, SettingsMenu::kReturn);
            menu.step(pressed(&MenuInput::accept), settings);
            t.IsTrue(!menu.isOpen(), "the last row closes it");
            menu.step(pressed(&MenuInput::toggle), settings);
            menu.step(pressed(&MenuInput::back), settings);
            t.IsTrue(!menu.isOpen(), "and so does going back");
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
    });
}
