#pragma once

#include "runtime/ps2_memory.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <vector>

// PATH3 mask queue helpers shared by PS2Memory::submitGifPacket and the VIF1 MSKPATH3 handling.
//
// While PATH3 is masked its data waits in PS2Memory::m_path3MaskedFifo. The GIF only honours the mask at a packet
// boundary: a PATH3 packet that has started always runs to its EOP, and the mask merely holds back the packet after
// it. The queue is therefore kept per GIF packet instead of per DMA transfer, which lets an engine pace one big DMA
// chain (Bully streams a whole frame of texture uploads that way) by opening one unmask window per packet.
namespace ps2_path3
{
    // Appends the GIF packets found in `data` (GIFtags up to and including the one with EOP set) to `queue`, one
    // entry per packet. A tail without EOP, or one whose payload is cut off by the end of the buffer, becomes a final
    // entry so no byte is ever dropped or reordered.
    inline void queuePackets(std::vector<std::vector<uint8_t>> &queue, const uint8_t *data, uint32_t sizeBytes)
    {
        uint64_t packetStart = 0u;
        uint64_t pos = 0u;
        while (pos + 16u <= sizeBytes)
        {
            uint64_t tagLo = 0u;
            std::memcpy(&tagLo, data + pos, sizeof(tagLo));

            const uint64_t nloop = tagLo & 0x7FFFu;
            const uint32_t flg = static_cast<uint32_t>((tagLo >> 58u) & 0x3u);
            uint64_t nreg = (tagLo >> 60u) & 0xFu;
            if (nreg == 0u)
                nreg = 16u;

            uint64_t payloadQw = nloop; // IMAGE, and FLG=3 which the GS treats exactly like IMAGE
            if (flg == 0u)              // PACKED
                payloadQw = nloop * nreg;
            else if (flg == 1u) // REGLIST: two 64-bit registers per quadword
                payloadQw = (nloop * nreg + 1u) / 2u;

            const uint64_t tagEnd = pos + 16u + payloadQw * 16u;
            if (tagEnd > sizeBytes)
                break; // the payload continues past this buffer: keep the remainder together

            pos = tagEnd;
            if ((tagLo & 0x8000u) != 0u) // EOP: the packet ends here
            {
                queue.emplace_back(data + packetStart, data + pos);
                packetStart = pos;
            }
        }

        if (packetStart < sizeBytes)
            queue.emplace_back(data + packetStart, data + sizeBytes);
    }

    // Hands the oldest `count` queued PATH3 packets to the GIF in order. The caller decides whether PATH3 may run.
    inline void releasePackets(PS2Memory &mem, size_t count, bool drainImmediately)
    {
        auto &queue = mem.m_path3MaskedFifo;
        count = std::min(count, queue.size());
        if (count == 0u)
            return;

        const auto last = queue.begin() + static_cast<std::ptrdiff_t>(count);
        std::vector<std::vector<uint8_t>> released(std::make_move_iterator(queue.begin()), std::make_move_iterator(last));
        queue.erase(queue.begin(), last);

        for (const auto &packet : released)
        {
            if (packet.size() < 16u)
                continue;
            if (mem.m_gifArbiter)
                mem.m_gifArbiter->submit(GifPathId::Path3, packet.data(), static_cast<uint32_t>(packet.size()), false);
            else if (mem.m_gifPacketCallback)
                mem.m_gifPacketCallback(packet.data(), static_cast<uint32_t>(packet.size()));
        }

        if (mem.m_gifArbiter && drainImmediately)
            mem.m_gifArbiter->drain();
    }
}
