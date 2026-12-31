#pragma once

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <initializer_list>

// Bully (SLUS-21269): two more rows in the menu of its pause, to save and to close the game. The game has its rows one after another, each
// with its class, whether it can be chosen and the number of the screen that it opens; whenever the menu opens it fills a list from
// there, without the rows that the player has not got yet. What a row says is looked up among its texts with a number of its screen.
// Here it gets rows of its own, in a part of the memory that nobody uses. The one that saves opens the screen of the game for that,
// the one of the notebooks; during a mission, whose progress it does not save, and for the one that closes the game, the
// screen does nothing and the window is told.
namespace ps2_host
{
    enum class PauseWish : int
    {
        None,
        Exit,
        SaveInMission
    };

    inline std::atomic<const char *> pauseExitName{"QUIT"}; // in the language of the texts of the game
    inline std::atomic<bool> pauseRowsOurs{false};          // whether the menu has them
    inline std::atomic<int32_t> pauseRowsThere{9};
    inline std::atomic<PauseWish> pauseWish{PauseWish::None};

    inline constexpr uint32_t kPauseRowsAt = 0xC1000u, kPauseNameAt = kPauseRowsAt + 0x180u, kPauseSpare = kPauseRowsAt + 0x1E0u;
    // Where the game looks for each screen by its number. Ours are where nobody else is, one for each wish.
    inline constexpr uint32_t kPauseScreens = 0x7461E0u, kPauseSave = 8u;
    inline constexpr uint32_t pausePointer(PauseWish wish) { return kPauseRowsAt + 0x1F0u + static_cast<uint32_t>(wish) * 4u; }
    inline constexpr uint32_t pauseNumber(PauseWish wish) { return (pausePointer(wish) - kPauseScreens) >> 2; }

    inline uint32_t pauseWord(const uint8_t *ram, uint32_t at)
    {
        uint32_t value;
        std::memcpy(&value, ram + (at & 0x1FFFFFFu), sizeof(value));
        return value;
    }

    inline void setPauseWord(uint8_t *ram, uint32_t at, uint32_t value) { std::memcpy(ram + (at & 0x1FFFFFFu), &value, sizeof(value)); }

    // The list of the game: the one that is chosen at +0xC, its place from +0x10 on, and from +0x68 where each row is, with room for ten.
    inline constexpr uint32_t kPauseList = 0x746370u;

    // Where the rows are, before the list is filled with them. `usual`: those of the game.
    inline uint32_t pauseRows(uint8_t *ram, uint32_t usual, bool photos, bool yearbook)
    {
        constexpr uint32_t kRow = 12u, kLoad = 0u, kPhotos = 6u, kYearbook = 14u, kMission = 0x729FB0u + 1212u;
        constexpr uint32_t kNothing = 0x4B3FE0u, kClassAt = kPauseRowsAt + 0x120u; // a function that only returns, and a class that has no other
        uint32_t rows = 0u;
        const auto add = [&](uint32_t screen, uint32_t allowed)
        {
            setPauseWord(ram, kPauseRowsAt + rows * kRow, pauseWord(ram, usual));
            setPauseWord(ram, kPauseRowsAt + rows * kRow + 4u, allowed);
            setPauseWord(ram, kPauseRowsAt + rows++ * kRow + 8u, screen);
        };
        for (uint32_t i = 0u; i < 9u; ++i)
        {
            const uint32_t row = usual + i * kRow, screen = pauseWord(ram, row + 8u);
            if ((screen == kPhotos && !photos) || (screen == kYearbook && !yearbook))
                continue;
            if (screen == kLoad)
                add(pauseWord(ram, kMission) == 0xFFFFFFFFu ? kPauseSave : pauseNumber(PauseWish::SaveInMission), 1u);
            add(screen, pauseWord(ram, row + 4u));
        }
        add(pauseNumber(PauseWish::Exit), 1u);
        // Of its height, the list only uses four fifths before it hides the last rows; each one takes 29 lines.
        const float height = std::max(300.0f, (static_cast<float>(rows) * 29.0f + 10.0f) / 0.8f);
        std::memcpy(ram + kPauseList + 0x1Cu, &height, sizeof(height));

        for (uint32_t i = 0u; i < 16u; ++i)
            setPauseWord(ram, kClassAt + i * 4u, kNothing);
        const uint32_t save = pauseWord(ram, kPauseScreens + kPauseSave * 4u);
        for (const PauseWish wish : {PauseWish::Exit, PauseWish::SaveInMission})
        {
            const uint32_t screen = kPauseRowsAt + 0x100u + static_cast<uint32_t>(wish) * 12u - 12u;
            setPauseWord(ram, pausePointer(wish), screen);
            setPauseWord(ram, screen, kClassAt);
            setPauseWord(ram, screen + 4u, wish == PauseWish::Exit ? pauseNumber(wish) : pauseWord(ram, save + 4u)); // what it says
            setPauseWord(ram, screen + 8u, 0u);
        }
        char name[32] = {static_cast<char>(0xFF), static_cast<char>(0xFF)}; // before every text the game keeps how wide it is, once it knows
        std::strncpy(name + 2, pauseExitName.load(std::memory_order_relaxed), sizeof(name) - 3u);
        std::memcpy(ram + kPauseNameAt, name, sizeof(name));
        pauseRowsThere.store(static_cast<int32_t>(rows), std::memory_order_relaxed);
        pauseRowsOurs.store(true, std::memory_order_relaxed);
        return kPauseRowsAt;
    }

    inline int32_t pauseRowCount() { return pauseRowsThere.load(std::memory_order_relaxed); }

    // The same, when one is chosen.
    inline uint32_t pauseRowsNow(uint32_t usual) { return pauseRowsOurs.load(std::memory_order_relaxed) ? kPauseRowsAt : usual; }

    // What comes after the ten rows that the list has room for is of another list, so the rest are not written there, and they are read
    // from where they really are.
    inline uint32_t pauseRowPlace(uint32_t place) { return place < kPauseList || place >= kPauseList + 16u * 4u || place < kPauseList + 10u * 4u ? place : kPauseSpare - 0x68u; }
    inline uint32_t pauseRowAt(uint32_t list, uint32_t row, uint32_t found) { return list == kPauseList && pauseRowsOurs.load(std::memory_order_relaxed) ? kPauseRowsAt + row * 12u : found; }

    // Whether the row that has just been chosen opens a screen.
    inline uint32_t pauseRowOpens(const uint8_t *ram)
    {
        const uint32_t screen = pauseWord(ram, kPauseRowsAt + pauseWord(ram, kPauseList + 0xCu) * 12u + 8u);
        for (const PauseWish wish : {PauseWish::Exit, PauseWish::SaveInMission})
        {
            if (!pauseRowsOurs.load(std::memory_order_relaxed) || screen != pauseNumber(wish))
                continue;
            pauseWish.store(wish, std::memory_order_relaxed);
            return 0u;
        }
        return 1u;
    }

    // What a row says. `text`: its number; `found`: what the game has found for it.
    inline uint32_t pauseRowName(uint32_t text, uint32_t found) { return text == pauseNumber(PauseWish::Exit) ? kPauseNameAt : found; }
}
