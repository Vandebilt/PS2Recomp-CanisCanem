#pragma once

#include <cstdint>
#include <functional>

class PS2Memory;

namespace ps2gs
{
    // What the GS sends back to the console (TRXDIR 1) comes in through VIF1, whose DMA then goes towards memory. This is how `memory` asks
    // for so many bytes of it; `read` says how many there were. Without one there are none.
    void setLocalToHost(const PS2Memory &memory, std::function<uint32_t(uint8_t *destination, uint32_t bytes)> read);
}
