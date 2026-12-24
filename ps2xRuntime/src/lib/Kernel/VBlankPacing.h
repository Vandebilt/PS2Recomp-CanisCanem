#pragma once

#include <chrono>

namespace ee_pacing
{
    constexpr auto kVBlankPeriod = std::chrono::microseconds(16667);

    // How far behind real time the vblank chain may fall before its host deadlines stop following the missed ones.
    constexpr auto kMaxVBlankLag = 4 * kVBlankPeriod;

    // The host time the next vblank deadlines are chained from.
    //
    // The guest sleeps until a vblank's host deadline when it reaches the vblank's cycle deadline early, which caps a
    // fast host at real time. A host that is slower than real time must never sleep: it reaches every cycle deadline
    // late, so a deadline anchored to `now` (the old rule once a vblank was a period late) sat a whole period ahead
    // of the guest again, and every time the guest then idled for the next vblank it slept out that period on top of
    // the time it had already spent computing the frame (about 7% of the time in Bully's first playable scene).
    //
    // Chaining from the missed deadline keeps the next one in the past while the host is behind, so the guest never
    // sleeps. The lag is bounded because a long debt would otherwise be repaid by running the game faster than real
    // time once the load drops: past the bound the chain restarts that far behind `now`, and the catch-up is a few
    // frames.
    inline std::chrono::steady_clock::time_point vblankHostBase(std::chrono::steady_clock::time_point now,
                                                                std::chrono::steady_clock::time_point scheduledHostDeadline)
    {
        const auto earliest = now - kMaxVBlankLag;
        return scheduledHostDeadline < earliest ? earliest : scheduledHostDeadline;
    }

    // How late a vblank may come. A picture that takes a little longer than the others is not lost for that: the guest does not
    // notice, every picture lasts the same for it, and the next ones, which are shorter, make up for the time. Only a host that
    // falls further behind than this is too slow for the scene.
    constexpr auto kLateAllowed = std::chrono::milliseconds(20);

    // Where the EE clock should be by now for the next vblank (at `vblankCycle`, due at `vblankHost`) to come on time, or nearly so
    // (see kLateAllowed). A guest that is on time keeps its own count, whatever the host's clock says in between (Bully's opening
    // videos stop if it is touched); one that the host cannot run fast enough gets the vblank anyway, and so sees the time its work
    // really took.
    inline uint64_t realTimeCycle(uint64_t cycle, uint64_t vblankCycle, std::chrono::steady_clock::time_point vblankHost,
                                  std::chrono::steady_clock::time_point now)
    {
        return now < vblankHost + kLateAllowed || cycle > vblankCycle ? cycle : vblankCycle;
    }
}
