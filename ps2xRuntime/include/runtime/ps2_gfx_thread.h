#pragma once

#include <cstdint>
#include <functional>
#include <vector>

class PS2Memory;
struct GSRegisters;

// Graphics worker thread: VIF1 (and with it VU1), the GIF and the GS front end run off the EE thread.
//
// The EE keeps the contract it had when everything ran inside the DMA kick: a transfer looks complete as soon as it is
// kicked. Each kick becomes a job with its own copy of the guest data, and whatever the EE can observe that depends on
// queued jobs (VU1 memory, VIF1 registers, the GS) waits for them first.
//
// Included only by runtime sources, never by ps2_runtime.h: recompiled game code must not depend on it.
namespace ps2gfx
{
    // The graphics work of one DMA kick (or one VIF1 FIFO quadword), in the order it must run.
    struct Job
    {
        std::vector<std::vector<uint8_t>> path3; // GIF channel transfers
        std::vector<std::vector<uint8_t>> vif1;  // VIF1 channel or FIFO streams
        bool vif1Fifo = false;                   // the VIF1 stream was written to the FIFO by the EE

        bool empty() const { return path3.empty() && vif1.empty(); }
    };

    // Starts deferring `memory`'s VIF1 and GIF work to the worker. One memory at a time.
    void start(PS2Memory &memory);
    // Runs what is still queued, stops the worker and returns to processing inside the kick.
    void stop();

    // True while the worker is running for `memory`.
    bool active(const PS2Memory &memory);
    bool onWorker();

    void submit(Job &&job);

    // The game's handlers of a vblank have run. If they have put up another picture, that one is finished, and whoever shows it can have it
    // now instead of when the first graphics of the next one come.
    void vblankOver(PS2Memory &memory);

    // An empty buffer with room for `bytes`, for the data of a job. The buffers of the jobs that have run are used again: a frame
    // takes megabytes, and fresh memory for them costs more than the copy.
    std::vector<uint8_t> takeBuffer(size_t bytes);

    // Blocks until everything submitted so far has run. Does nothing on the worker or when nothing is deferred.
    void waitIdle();
    // The same, but only if `memory` is the one being deferred.
    void waitIdle(const PS2Memory &memory);

    // The nanoseconds that the worker has worked since the program began.
    uint64_t worked();

    // Work queued or running; the host presentation thread must not read live VRAM then.
    bool busy();

    // The PATH3 mask the EE reads in GIF_STAT.M3P.
    bool observedPath3Mask(const PS2Memory &memory);

    // Lets the owner veto deferral for a kick, e.g. while the EE has VU1 debug breaks enabled.
    void setDeferPredicate(std::function<bool()> predicate);
    bool canDefer();

    // The display registers the GS backend must watch for vsync captures while the worker runs: they advance with the
    // job stream, not with the EE's clock.
    const GSRegisters &captureRegisters();
}
