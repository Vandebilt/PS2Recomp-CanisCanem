#pragma once

// How a guest thread leaves a kernel call that switches threads.
//
// A switch normally leaves the syscall by throwing EeDispatcherTransfer, which unwinds the whole host call stack of the
// thread. That costs several microseconds, and a game whose threads yield to each other in a loop (Bully's cutscenes and
// loading screens) switches hundreds of thousands of times per second.
//
// The guest syscall stubs are `addiu $v1, $zero, n; syscall; jr $ra; nop`: once the kernel call has returned, the stub
// only returns to its caller. For those the switch waits until the stub has returned to PS2Runtime::dispatchGuestBranch,
// which then unwinds the calling frames with plain returns, the way a checkpoint does. The scheduler resumes the thread
// at $ra, where the exception path ends up as well.
namespace ee_switch
{
    // Set by PS2Runtime::handleSyscall while it runs a syscall whose stub only returns afterwards.
    inline thread_local bool t_mayDefer = false;

    // Set by EeScheduler::transferIfRequested when it let such a syscall return instead of throwing. It is consumed by the
    // dispatchGuestBranch that called the stub, or cleared by the scheduler loop when the stub was entered from there.
    inline thread_local bool t_deferred = false;

    struct MayDeferScope
    {
        explicit MayDeferScope(bool allowed) noexcept { t_mayDefer = allowed; }
        ~MayDeferScope() { t_mayDefer = false; }
        MayDeferScope(const MayDeferScope &) = delete;
        MayDeferScope &operator=(const MayDeferScope &) = delete;
    };
}
