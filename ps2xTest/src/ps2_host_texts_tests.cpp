#include "MiniTest.h"
#include "runtime/ps2_host_settings.h"
#include "runtime/ps2_host_texts.h"
#include "runtime/ps2_key_bindings.h"

#include <set>
#include <string>

using namespace ps2_host;

namespace
{
    // The places of the text that a number goes into, which every translation needs in the same order.
    std::string formatOf(std::string_view text)
    {
        std::string places;
        for (size_t i = 0u; i + 1u < text.size(); ++i)
        {
            if (text[i] != '%')
                continue;
            places += text[i + 1u];
            i += text[i + 1u] == '%' ? 1u : 0u;
        }
        return places;
    }

    size_t letters(std::string_view text)
    {
        size_t count = 0u;
        for (const char c : text)
            count += (static_cast<unsigned char>(c) & 0xC0u) != 0x80u;
        return count;
    }
}

void register_ps2_host_texts_tests()
{
    MiniTest::Case("PS2HostTexts", [](TestCase &tc)
    {
        tc.Run("every text is in every language, once and with letters that the font has", [](TestCase &t)
        {
            std::set<std::string> seen;
            for (const Phrase &phrase : kPhrases)
            {
                for (const char *text : phrase)
                {
                    t.IsTrue(text != nullptr && text[0] != '\0', std::string("a text is missing: ") + phrase[0]);
                    if (text == nullptr)
                        continue;
                    t.Equals(formatOf(text), formatOf(phrase[0]), std::string("its numbers: ") + text);
                    const std::string_view bytes = text;
                    for (size_t i = 0u; i < bytes.size(); ++i)
                    {
                        // Western Europe takes two bytes that begin with C2 or C3; the arrows are E2 86 9x.
                        const unsigned char c = static_cast<unsigned char>(bytes[i]);
                        t.IsTrue(c < 0xC4u || (c == 0xE2u && bytes.substr(i + 1u, 1u) == "\x86"), std::string("a letter without a picture: ") + text);
                    }
                }
                t.IsTrue(seen.insert(phrase[0]).second, std::string("twice: ") + phrase[0]);
            }
        });

        tc.Run("what the menu, the keys and the help say is translated", [](TestCase &t)
        {
            const auto known = [&t](const std::string &text)
            {
                const bool number = text.find_first_not_of("0123456789 x%") == std::string::npos;
                t.IsTrue(number || phraseOf(text) != nullptr, "not translated: " + text);
            };
            for (const SettingRow &row : kSettingRows)
            {
                known(row.label);
                known(row.help);
                for (size_t i = 0u; i < row.choiceCount(); ++i)
                {
                    if (row.field != &Settings::language || i == 0u) // each language has its name in that language
                        known(row.choices[i].text);
                    if (row.choices[i].help != nullptr)
                        known(row.choices[i].help);
                }
            }
            for (const PadActionRow &row : kPadActionRows)
                known(row.label);
            for (int code = 1; code < 1100; ++code)
            {
                const std::string name = keyName(code);
                if (key_code::canBeUsed(code) && name.size() > 5u) // the arrows and "Num 5" are the same everywhere
                    known(name);
            }
        });

        tc.Run("the texts of the rows fit in their place", [](TestCase &t)
        {
            // The window makes a text smaller when it is too long, but it should not have to do much of that.
            const auto fits = [&t](const char *text, size_t most)
            {
                for (size_t i = 0u; i < kLanguages; ++i)
                    t.IsTrue(letters(translated(text, static_cast<Language>(i))) <= most, std::string("too long: ") + translated(text, static_cast<Language>(i)));
            };
            for (const SettingRow &row : kSettingRows)
            {
                fits(row.label, 34u);
                fits(row.help, 88u);
            }
            for (const PadActionRow &row : kPadActionRows)
                fits(row.label, 44u);
        });

        tc.Run("the language is that of Windows until another is chosen", [](TestCase &t)
        {
            t.IsTrue(languageOfWindows(0x080Au) == Language::Spanish && languageOfWindows(0x0C0Au) == Language::Spanish, "of Mexico and of Spain");
            t.IsTrue(languageOfWindows(0x0409u) == Language::English && languageOfWindows(0x0411u) == Language::English, "one that is not there reads English");
            t.IsTrue(languageOfWindows(0x0416u) == Language::Portuguese && languageOfWindows(0x040Cu) == Language::French, "and the rest their own");
            t.IsTrue(languageOf(0, Language::German) == Language::German && languageOf(3, Language::German) == Language::French, "what is chosen comes first");
            t.IsTrue(languageOf(99, Language::Italian) == Language::Italian, "nothing else is a language");
            t.IsTrue(std::string(translated("Yes", Language::Spanish)) == "Sí" && std::string(translated("1280 x 896", Language::Spanish)) == "1280 x 896", "texts");
        });
    });
}
