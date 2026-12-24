#include "MiniTest.h"
#include "ps2_ee_check.h"
#include "ps2_runtime_macros.h"
#include "runtime/ps2_host_options.h"

#include <cstring>
#include <functional>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

using ee_check::Checker;
using ee_check::Settings;

namespace
{
    constexpr uint32_t kOuter = 0x00101000u, kInner = 0x00102000u, kReturn = 0x00103000u, kCount = 0x00200000u, kOther = 0x00300010u;

    Checker *g_checker = nullptr;

    uint32_t load(const uint8_t *rdram, uint32_t address)
    {
        uint32_t value;
        std::memcpy(&value, rdram + address, 4u);
        return value;
    }
    void store(uint8_t *rdram, uint32_t address, uint32_t value) { std::memcpy(rdram + address, &value, 4u); }

    void back(R5900Context *ctx) { ctx->pc = getRegU32(ctx, 31); }

    void countUp(uint8_t *rdram, R5900Context *ctx, PS2Runtime *)
    {
        store(rdram, kCount, load(rdram, kCount) + 1u);
        SET_GPR_U32(ctx, 2, load(rdram, kCount));
        back(ctx);
    }

    // Wrong only once in a while, as where an animation starts over.
    void countUpButNotAt20(uint8_t *rdram, R5900Context *ctx, PS2Runtime *)
    {
        const uint32_t count = load(rdram, kCount);
        store(rdram, kCount, count == 20u ? 0u : count + 1u);
        SET_GPR_U32(ctx, 2, load(rdram, kCount));
        back(ctx);
    }

    void countUpAndWriteElsewhere(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        countUp(rdram, ctx, runtime);
        store(rdram, kOther, 7u);
    }

    void countUpButOtherRegister(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        countUp(rdram, ctx, runtime);
        ctx->f[20] = 1.0f;
    }

    // Reads a timer, and calls the other one.
    void readTimerAndCall(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static_cast<void>(runtime->Load32(rdram, ctx, 0x10000000u));
        const uint32_t ra = getRegU32(ctx, 31);
        SET_GPR_U32(ctx, 31, kReturn);
        ctx->pc = kInner;
        g_checker->call(rdram, ctx, runtime);
        SET_GPR_U32(ctx, 31, ra);
        back(ctx);
    }

    // One that the recompiler left in two pieces, or that called itself: the scheduler goes on with the second one.
    constexpr uint32_t kSecond = 0x00104000u;
    void firstHalf(uint8_t *rdram, R5900Context *ctx, PS2Runtime *)
    {
        store(rdram, kCount, load(rdram, kCount) + 1u);
        ctx->pc = kSecond;
    }

    bool g_switchThread = false;
    void countUpOrSwitch(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (g_switchThread)
            throw std::runtime_error("another thread");
        countUp(rdram, ctx, runtime);
    }

    void countUpInTime(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        for (int i = 0; i < 10; ++i)
            static_cast<void>(runtime->eeCheckpointDue(100u));
        countUp(rdram, ctx, runtime);
    }

    // As the recompiler writes a loop: at a checkpoint with something to do it goes back to the scheduler.
    void loopWithCheckpoints(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        for (int i = 0; i < 10; ++i)
        {
            store(rdram, kCount, load(rdram, kCount) + 1u);
            ctx->pc = kInner + 4u;
            if (runtime->eeCheckpointDue(100u))
                return;
        }
        back(ctx);
    }

    struct Console
    {
        PS2Runtime runtime;
        R5900Context context{};
        std::vector<std::string> said;
        std::vector<std::unique_ptr<EeFastFunction>> twins;
        std::unique_ptr<Checker> checker;

        explicit Console(Settings settings)
        {
            runtime.memory().initialize();
            settings.say = [this](const char *line) { said.emplace_back(line); };
            checker = std::make_unique<Checker>(settings);
            g_checker = checker.get();
        }
        ~Console() { g_checker = nullptr; }

        void add(uint32_t address, PS2Runtime::RecompiledFunction original, PS2Runtime::RecompiledFunction twin)
        {
            twins.push_back(std::make_unique<EeFastFunction>(EeFastFunction{address, original, twin}));
            checker->add(*twins.back());
        }

        void call(uint32_t address)
        {
            SET_GPR_U32(&context, 31, kReturn);
            context.pc = address;
            checker->call(ram(), &context, &runtime);
        }

        uint8_t *ram() { return runtime.memory().getRDRAM(); }
    };

    Settings everyCall()
    {
        Settings settings;
        settings.share = 1000.0;
        settings.gap = 0;
        return settings;
    }
}

void register_ps2_ee_check_tests()
{
    MiniTest::Case("EE twins against their originals", [](TestCase &tc)
    {
        tc.Run("what is done twice ends as the first time left it", [](TestCase &t)
        {
            for (const bool watched : {true, false})
            {
                constexpr size_t kBytes = 64u * ps2_watched::kPageBytes;
                uint8_t *const memory = ps2_watched::allocate(kBytes, watched);
                ps2_watched::Twice twice(memory, kBytes);
                memory[5000] = 1u; // between one and the next

                twice.begin();
                memory[5000] += 1u;
                memory[9000] = 3u;
                twice.between();
                t.IsTrue(memory[5000] == 1u && memory[9000] == 0u, "the second time starts from the same memory");
                memory[5000] += 1u;
                memory[9000] = 3u;
                t.IsTrue(twice.finish() == -1 && memory[5000] == 2u && memory[9000] == 3u, "two that leave the same are equal");

                twice.begin();
                memory[5000] = 50u;
                twice.between();
                memory[5000] = 50u;
                memory[200000] = 9u; // a page that the first one did not touch
                const int64_t different = twice.finish();
                t.Equals(different, int64_t{200000}, "the place where they differ");
                t.IsTrue(twice.was() == 9u && twice.shouldBe() == 0u && memory[200000] == 0u && memory[5000] == 50u, "the memory ends as the first one left it");

                twice.begin();
                memory[100] = 1u; // and one that the second one leaves out
                twice.between();
                t.IsTrue(twice.finish() == 100 && memory[100] == 1u, "something left out is a difference too");
                ps2_watched::release(memory);
            }
        });

        tc.Run("a twin that is wrong once in a while is found, and the game goes on with the original", [](TestCase &t)
        {
            Console console(everyCall());
            console.add(kInner, countUp, countUpButNotAt20);
            for (int i = 0; i < 40; ++i)
                console.call(kInner);
            t.Equals(console.checker->at(kInner).done, 40u, "every call should be checked when there is time for it");
            t.Equals(console.checker->at(kInner).wrong, 1u, "the call in which it is wrong should be found");
            t.IsTrue(load(console.ram(), kCount) == 40u && getRegU32(&console.context, 2) == 40u && console.context.pc == kReturn, "the originals decide what happens");
            size_t mentions = 0u;
            for (const std::string &line : console.said) // there may be a summary of how it is going among them
                mentions += line.find("102000, call 21:") != std::string::npos;
            t.Equals(mentions, size_t{1u}, "it should say which function and when");
        });

        tc.Run("memory that only the twin writes, and registers, count as well", [](TestCase &t)
        {
            Console console(everyCall());
            console.add(kInner, countUp, countUpAndWriteElsewhere);
            console.add(kOuter, countUp, countUpButOtherRegister);
            console.call(kInner);
            console.call(kOuter);
            t.IsTrue(console.checker->at(kInner).wrong == 1u && console.checker->at(kOuter).wrong == 1u, "both should be found");
            t.IsTrue(load(console.ram(), kOther) == 0u && console.context.f[20] == 0.0f, "nothing of the twins should stay");
        });

        tc.Run("a function that reaches the hardware does not hide the ones it calls", [](TestCase &t)
        {
            Settings settings = everyCall();
            settings.gap = 60000000000ll;
            Console console(settings);
            console.add(kOuter, readTimerAndCall, readTimerAndCall);
            console.add(kInner, countUp, countUpAndWriteElsewhere);
            for (int i = 0; i < 10; ++i)
                console.call(kOuter);
            t.IsTrue(console.checker->at(kOuter).done == 0u && console.checker->at(kOuter).unsafe == 3u, "it cannot be made twice, and is not tried for ever");
            t.IsTrue(console.checker->at(kInner).done == 3u && console.checker->at(kInner).wrong == 3u, "the one it calls should be checked");
            t.Equals(load(console.ram(), kCount), 10u, "every call happens once");
        });

        tc.Run("an original that leaves in the middle for the scheduler to go on is taken to its end", [](TestCase &t)
        {
            Console console(everyCall());
            console.runtime.registerFunction(kSecond, countUp);
            console.add(kInner, firstHalf, [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
                        { countUp(rdram, ctx, runtime); countUp(rdram, ctx, runtime); });
            console.call(kInner);
            t.IsTrue(console.checker->at(kInner).done == 1u && console.checker->at(kInner).wrong == 0u, "it is the same as doing it at once");
            t.IsTrue(load(console.ram(), kCount) == 2u && console.context.pc == kReturn, "and it comes back");
        });

        tc.Run("an inner call that comes back to the same address is not the end of the outer one", [](TestCase &t)
        {
            Console console(everyCall());
            SET_GPR_U32(&console.context, 29, 0x00400000u);
            console.runtime.registerFunction(kReturn, [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *) // what follows the inner call
            {
                store(rdram, kCount, load(rdram, kCount) + 10u);
                SET_GPR_U32(ctx, 29, getRegU32(ctx, 29) + 16u);
                ctx->pc = kReturn;
            });
            console.add(kInner, [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *) // the inner call is a jump: it leaves when that one returns
            {
                store(rdram, kCount, load(rdram, kCount) + 1u);
                SET_GPR_U32(ctx, 29, getRegU32(ctx, 29) - 16u);
                ctx->pc = kReturn;
            }, [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *)
            {
                store(rdram, kCount, load(rdram, kCount) + 11u);
                ctx->pc = kReturn;
            });
            console.call(kInner);
            t.IsTrue(load(console.ram(), kCount) == 11u && getRegU32(&console.context, 29) == 0x00400000u, "the outer call should be taken to its end");
            t.Equals(console.checker->at(kInner).wrong, 0u, "and then both leave the same");
        });

        tc.Run("a thread switch in the middle of a check does not end the checking", [](TestCase &t)
        {
            Console console(everyCall());
            console.add(kInner, countUpOrSwitch, countUp);
            g_switchThread = true;
            bool thrown = false;
            try
            {
                console.call(kInner);
            }
            catch (const std::runtime_error &)
            {
                thrown = true;
            }
            g_switchThread = false;
            console.call(kInner);
            t.IsTrue(thrown && console.checker->at(kInner).unsafe == 1u, "the switch goes through");
            t.Equals(console.checker->at(kInner).done, 1u, "and the next call is checked");
        });

        tc.Run("the clocks stand still during a check and are charged once", [](TestCase &t)
        {
            Console console(everyCall());
            console.add(kInner, countUpInTime, countUpInTime);
            uint32_t before = 0u;
            static_cast<void>(ee_check::putOff(before)); // whatever another test left
            const uint64_t clock = console.runtime.eeScheduler().eeCycle();
            console.call(kInner);
            t.Equals(console.runtime.eeScheduler().eeCycle(), clock, "no time should pass in the middle of it");
            uint32_t cycles = 5u;
            t.IsFalse(ee_check::putOff(cycles), "outside of a check there is something to charge");
            t.Equals(cycles, 5u + ps2_host::eeCharge(100u) * 10u, "what the original used, and only once");
        });

        tc.Run("a function that ends in a kernel call that switches threads has not come back", [](TestCase &t)
        {
            Console console(everyCall());
            uint32_t before = 0u;
            static_cast<void>(ee_check::putOff(before));
            // As the stub of a kernel call that gave the turn to another thread: it leaves at the address it would return to.
            console.runtime.registerFunction(kInner, [](uint8_t *, R5900Context *ctx, PS2Runtime *)
            {
                ee_switch::t_deferred = true;
                back(ctx);
            });
            // As a twin that ends by jumping to it.
            console.runtime.registerFunction(kOuter, [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
            {
                if (!runtime->dispatchGuestBranch(rdram, ctx, kInner, kOuter + 4u, getRegU32(ctx, 31), PS2Runtime::GuestBranchKind::DirectCall, "J"))
                    ee_hold::g_left = true;
            });
            SET_GPR_U32(&console.context, 31, kReturn);
            const bool returned = console.runtime.dispatchGuestBranch(console.ram(), &console.context, kOuter, kReturn - 8u, kReturn, PS2Runtime::GuestBranchKind::DirectCall, "JAL");
            t.IsTrue(console.context.pc == kReturn, "the thread goes on where the first one would have returned");
            t.IsFalse(returned, "but not now: whoever called it has to leave too");
            t.IsFalse(ee_hold::g_left, "and only it");
        });

        tc.Run("a function that always comes back does so when its original does the work", [](TestCase &t)
        {
            Console console(everyCall());
            uint32_t before = 0u;
            static_cast<void>(ee_check::putOff(before));
            console.runtime.requestStop(); // every checkpoint would leave the function in the middle
            SET_GPR_U32(&console.context, 31, kReturn);
            t.IsTrue(console.runtime.eeCheckpointDue(100u), "a checkpoint has something to do");
            eeRunUninterrupted(loopWithCheckpoints, console.ram(), &console.context, &console.runtime);
            t.IsTrue(load(console.ram(), kCount) == 10u && console.context.pc == kReturn, "the whole function should run");
            t.IsTrue(console.runtime.eeCheckpointDue(100u), "and what was waiting still is");
        });
    });
}
