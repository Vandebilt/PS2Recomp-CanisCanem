#pragma once

#include <atomic>
#include <cstdint>

// Bully (SLUS-21269) opens without subtitles, since its texts are in the language of its voices. When they are in another one
// (PS2X_LANGUAGES) it opens with them. What the player chooses in the options, or a saved game brings, comes later and is respected.
namespace ps2_host
{
    inline std::atomic<bool> textsTranslated{false};

    inline uint8_t subtitlesAtFirst() { return textsTranslated.load(std::memory_order_relaxed) ? 1u : 0u; }
}
