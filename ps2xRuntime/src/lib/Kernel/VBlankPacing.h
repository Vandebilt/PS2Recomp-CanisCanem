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
}
