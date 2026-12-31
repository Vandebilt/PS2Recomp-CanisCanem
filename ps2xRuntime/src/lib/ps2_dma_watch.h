#pragma once

#include <atomic>
#include <cstdint>

namespace ps2_dma
{
    // The channels, one bit for each, of whose end the game has asked to be told (AddDmacHandler). For the others there is nothing to do.
    inline std::atomic<uint32_t> handledCauses{0u};
}
