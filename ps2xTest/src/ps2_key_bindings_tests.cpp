#include "MiniTest.h"
#include "runtime/ps2_key_bindings.h"

#include <set>
#include <string>

using namespace ps2_host;

namespace
{
    // The keys that are held, as the window would say.
    struct Held
    {
        std::set<int> codes;
        bool operator()(int code) const { return codes.count(code) != 0u; }
    };
}

void register_ps2_key_bindings_tests()
{
    MiniTest::Case("PS2KeyBindings", [](TestCase &tc)
    {
        tc.Run("every action has its row, and no key does two things", [](TestCase &t)
        {
            std::set<int> seen;
            const KeyBindings usual;
            for (size_t i = 0u; i < kPadActions; ++i)
            {
                t.IsTrue(static_cast<size_t>(kPadActionRows[i].action) == i, "the rows go in the order of the actions");
                t.IsTrue(usual.of(kPadActionRows[i].action)[0] != key_code::kNone, std::string("something should do this: ") + kPadActionRows[i].label);
                for (const int code : kPadActionRows[i].usual)
                    t.IsTrue(code == key_code::kNone || (key_code::canBeUsed(code) && seen.insert(code).second), std::string("a key twice, or one of the host: ") + kPadActionRows[i].label);
            }
        });

        tc.Run("either of the two keys of an action does it", [](TestCase &t)
        {
            const KeyBindings keys;
            t.IsTrue(keys.held(PadAction::Square, Held{{key_code::kMouse}}) && keys.held(PadAction::Square, Held{{'F'}}), "the click and the F hit");
            t.IsFalse(keys.held(PadAction::Square, Held{{'E', key_code::kNone}}), "and nothing else");
        });

        tc.Run("a key goes from one action to the other", [](TestCase &t)
        {
            KeyBindings keys;
            t.IsTrue(keys.assign(PadAction::Circle, 0u, 'E'), "the E can be used");
            t.IsTrue(keys.held(PadAction::Circle, Held{{'E'}}) && !keys.held(PadAction::Triangle, Held{{'E'}}), "it is of the last one that asked for it");
            t.IsFalse(keys.held(PadAction::Circle, Held{{'Q'}}), "and takes the place of the one before");
            t.IsFalse(keys.assign(PadAction::Circle, 0u, key_code::kFirstFunctionKey + 9), "F10 opens the settings");
            t.IsTrue(keys.of(PadAction::Circle)[0] == 'E', "what cannot be used changes nothing");
        });

        tc.Run("Enter and Backspace serve in the menus of the game while nobody else wants them", [](TestCase &t)
        {
            KeyBindings keys;
            t.IsTrue(keys.held(PadAction::Cross, Held{{key_code::kEnter}}) && keys.held(PadAction::Triangle, Held{{key_code::kBackspace}}), "accept and back");
            keys.assign(PadAction::R1, 1u, key_code::kEnter);
            t.IsTrue(!keys.held(PadAction::Cross, Held{{key_code::kEnter}}) && keys.held(PadAction::R1, Held{{key_code::kEnter}}), "until they are given something to do");
        });

        tc.Run("the file keeps them, and what it says wrongly stays as usual", [](TestCase &t)
        {
            KeyBindings keys;
            keys.assign(PadAction::Cross, 1u, key_code::kWheelUp);
            keys.assign(PadAction::Start, 1u, key_code::kNone);
            t.IsTrue(KeyBindings::read("volume = 40\n" + keys.write()) == keys, "what is written is read back");
            const KeyBindings odd = KeyBindings::read("key_cross = 65 what\r\nkey_circle = 299 0\nkey_r1=71  0\r\nkey_nothing = 1 2\nkey_l3");
            t.IsTrue(odd.of(PadAction::Cross) == KeyBindings{}.of(PadAction::Cross) && odd.of(PadAction::Circle) == KeyBindings{}.of(PadAction::Circle), "not a number, and a key of the host");
            t.IsTrue(odd.of(PadAction::R1)[0] == 71, "the good line counts");
        });

        tc.Run("the page waits for a key and gives it to the chosen place", [](TestCase &t)
        {
            KeyBindings keys;
            KeysPage page;
            page.open();
            KeysPageInput down, right, accept, nothing;
            down.move = right.change = 1;
            accept.accept = true;
            accept.pressed = key_code::kEnter;
            for (int i = 0; i < static_cast<int>(PadAction::R1); ++i)
                page.step(down, keys);
            page.step(right, keys);
            t.IsFalse(page.step(accept, keys), "asking for it changes nothing yet");
            t.IsTrue(page.isWaiting() && !page.step(nothing, keys) && page.isWaiting(), "it waits");
            KeysPageInput press;
            press.pressed = 'G';
            press.back = true;
            t.IsTrue(page.step(press, keys) && !page.isWaiting() && page.isOpen(), "any key will do, also those that move the menu");
            t.IsTrue(keys.of(PadAction::R1)[1] == 'G' && keys.of(PadAction::R1)[0] == 'R', "in the second place");

            KeysPageInput clear;
            clear.clear = true;
            t.IsTrue(page.step(clear, keys) && keys.of(PadAction::R1)[1] == key_code::kNone, "and it can be taken away");
        });

        tc.Run("the page gives back the usual keys, and closes", [](TestCase &t)
        {
            KeyBindings keys;
            keys.assign(PadAction::Cross, 0u, 'J');
            KeysPage page;
            page.open();
            KeysPageInput up, accept;
            up.move = -1;
            accept.accept = true;
            page.step(up, keys);
            t.Equals(page.selected(), KeysPage::kReturn, "it goes round");
            page.step(up, keys);
            t.IsTrue(page.step(accept, keys) && keys == KeyBindings{}, "the usual ones");
            page.step(up, keys);
            KeysPageInput point;
            point.pointAt = KeysPage::kReturn;
            point.accept = true;
            t.IsTrue(!page.step(point, keys) && !page.isOpen(), "a click on the last row closes it");
        });

        tc.Run("every key that can be used has something to call it, or a letter", [](TestCase &t)
        {
            t.IsTrue(keyName(key_code::kMouse + 1) == "Right click" && keyName(' ') == "Space" && keyName(325) == "Num 5", "names");
            t.IsTrue(keyName('G').empty(), "a letter is asked of the keyboard, which knows its layout");
        });
    });
}
