#include "ee_fibers.h"
#include "runtime/ee_scheduler.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <memory>
#include <new>
#include <unordered_map>
#include <utility>
#include <vector>

#if defined(PLATFORM_VITA)
#include <psp2/kernel/threadmgr.h>
#endif

#if defined(__aarch64__) || defined(__arm__)
#define PS2X_HAS_EE_FIBERS 1
#else
#define PS2X_HAS_EE_FIBERS 0
#endif
#if defined(PS2X_EE_STACK_CODE) && !PS2X_HAS_EE_FIBERS
#error "PS2X_EE_STACK_CODE needs ee_fibers for this processor"
#endif

#if PS2X_HAS_EE_FIBERS
extern "C" void ps2xFiberSwap(void **saveSp, void *loadSp);
extern "C" void ps2xFiberStart();
extern "C" void ps2xFiberMain(void *fiber);

#if defined(__APPLE__)
#define PS2X_ASM_NAME(name) "_" #name
#define PS2X_ASM_FUNCTION(name) ".globl _" #name "\n.p2align 2\n_" #name ":\n"
#else
#define PS2X_ASM_NAME(name) #name
#define PS2X_ASM_FUNCTION(name) ".globl " #name "\n.p2align 2\n.type " #name ", %function\n" #name ":\n"
#endif

#if defined(__aarch64__)
// x19 of a new fiber is its Fiber*.
asm(".text\n"
    PS2X_ASM_FUNCTION(ps2xFiberSwap)
    "sub sp, sp, #160\n"
    "stp x19, x20, [sp, #0]\n"
    "stp x21, x22, [sp, #16]\n"
    "stp x23, x24, [sp, #32]\n"
    "stp x25, x26, [sp, #48]\n"
    "stp x27, x28, [sp, #64]\n"
    "stp x29, x30, [sp, #80]\n"
    "stp d8, d9, [sp, #96]\n"
    "stp d10, d11, [sp, #112]\n"
    "stp d12, d13, [sp, #128]\n"
    "stp d14, d15, [sp, #144]\n"
    "mov x9, sp\n"
    "str x9, [x0]\n"
    "mov sp, x1\n"
    "ldp x19, x20, [sp, #0]\n"
    "ldp x21, x22, [sp, #16]\n"
    "ldp x23, x24, [sp, #32]\n"
    "ldp x25, x26, [sp, #48]\n"
    "ldp x27, x28, [sp, #64]\n"
    "ldp x29, x30, [sp, #80]\n"
    "ldp d8, d9, [sp, #96]\n"
    "ldp d10, d11, [sp, #112]\n"
    "ldp d12, d13, [sp, #128]\n"
    "ldp d14, d15, [sp, #144]\n"
    "add sp, sp, #160\n"
    "ret\n"
    PS2X_ASM_FUNCTION(ps2xFiberStart)
    "mov x0, x19\n"
    "bl " PS2X_ASM_NAME(ps2xFiberMain) "\n"
    "brk #1\n");
#else
// r4 of a new fiber is its Fiber*.
asm(".text\n.syntax unified\n.arm\n"
    PS2X_ASM_FUNCTION(ps2xFiberSwap)
    ".fnstart\n"
    "push {r4-r12, lr}\n"
    "vpush {d8-d15}\n"
    "str sp, [r0]\n"
    "mov sp, r1\n"
    "vpop {d8-d15}\n"
    "pop {r4-r12, pc}\n"
    ".cantunwind\n"
    ".fnend\n"
    PS2X_ASM_FUNCTION(ps2xFiberStart)
    ".fnstart\n"
    "mov r0, r4\n"
    "blx " PS2X_ASM_NAME(ps2xFiberMain) "\n"
    "udf #0\n"
    ".cantunwind\n"
    ".fnend\n"
#if defined(__thumb__)
    ".thumb\n"
#endif
);
#endif
#endif

namespace ee_fibers
{
    int tailDepth = 0;
    int atomicDepth = 0;
    bool sleepReturns = false, sleepBlocked = false;
    uint32_t checkpoints = 0, checkpointsDue = 0, checkpointsAtomic = 0;

    namespace
    {
        constexpr uint64_t kPaint = 0xA5C3F00DA5C3F00Dull;

        struct Fiber
        {
            void *sp = nullptr;       // while it is not running
            void *callerSp = nullptr; // of whoever resumed it, while it runs
            uint64_t *stack = nullptr;
            std::unique_ptr<uint64_t[]> owned; // what `stack` points to, unless it is a part of the host thread's stack
            size_t words = 0u;

            PS2Runtime::RecompiledFunction function = nullptr;
            uint8_t *rdram = nullptr;
            R5900Context *ctx = nullptr;
            PS2Runtime *runtime = nullptr;

            bool busy = false;   // there are guest frames on the stack
            bool doomed = false; // they have to unwind
            std::exception_ptr error;
        };

        std::vector<std::unique_ptr<Fiber>> g_all;
        std::vector<Fiber *> g_free;
        std::unordered_map<const R5900Context *, Fiber *> g_parked;
        Fiber *g_current = nullptr;

        struct Statistics
        {
            uint64_t starts = 0u, parks = 0u, unwinds = 0u, discards = 0u;
        } g_stats;

#if defined(PLATFORM_VITA)
        constexpr long kDefaultStackKb = 256; // kVitaStacks of them have to fit in kExecutorStackBytes
#else
        constexpr long kDefaultStackKb = 512;
#endif

        size_t stackBytes()
        {
            static const size_t bytes = []
            {
                const char *v = std::getenv("PS2X_EE_FIBER_STACK_KB");
                const long kb = v ? std::strtol(v, nullptr, 10) : kDefaultStackKb;
                return static_cast<size_t>(kb < 64 ? 64 : (kb > 16384 ? 16384 : kb)) * 1024u;
            }();
            return bytes;
        }

        bool diag()
        {
            static const bool on = []
            {
                const char *v = std::getenv("PS2X_EE_FIBER_DIAG");
                return v && *v == '1';
            }();
            return on;
        }

        // PS2X_EE_FIBER_DIAG=1, every 5 s: how guests leave their stack, and the deepest any stack has been.
        void report()
        {
            using Clock = std::chrono::steady_clock;
            static Clock::time_point last = Clock::now();
            const Clock::time_point now = Clock::now();
            const double seconds = std::chrono::duration<double>(now - last).count();
            if (seconds < 5.0)
                return;
            size_t deepest = 0u;
            for (const auto &fiber : g_all)
            {
                size_t clean = 0u;
                while (clean < fiber->words && fiber->stack[clean] == kPaint)
                    ++clean;
                deepest = std::max(deepest, (fiber->words - clean) * sizeof(uint64_t));
            }
            std::fprintf(stderr, "[ee-fiber] checkpoints/s=%u due=%u atomic=%u\n", unsigned(checkpoints / seconds),
                         unsigned(checkpointsDue / seconds), unsigned(checkpointsAtomic / seconds));
            checkpoints = checkpointsDue = checkpointsAtomic = 0;
            std::fprintf(stderr, "[ee-fiber] %.1fs starts=%llu parks=%llu unwinds=%llu discards=%llu | stacks=%u parked=%u deepest=%u KB of %u\n",
                         seconds, static_cast<unsigned long long>(g_stats.starts), static_cast<unsigned long long>(g_stats.parks),
                         static_cast<unsigned long long>(g_stats.unwinds), static_cast<unsigned long long>(g_stats.discards),
                         static_cast<unsigned>(g_all.size()), static_cast<unsigned>(g_parked.size()),
                         static_cast<unsigned>(deepest / 1024u), static_cast<unsigned>(stackBytes() / 1024u));
            g_stats = {};
            last = now;
        }

#if PS2X_HAS_EE_FIBERS
        void resume(Fiber &fiber)
        {
            Fiber *const previous = g_current;
            const int previousDepth = tailDepth;
            g_current = &fiber;
            ps2xFiberSwap(&fiber.callerSp, fiber.sp);
            g_current = previous;
            tailDepth = previousDepth;
            if (fiber.stack[0] != kPaint || fiber.stack[1] != kPaint)
            {
                std::fprintf(stderr, "[ee-fiber] host stack overflow (%u KB; PS2X_EE_FIBER_STACK_KB), ctx pc=0x%08X\n",
                             static_cast<unsigned>(stackBytes() / 1024u), fiber.ctx ? fiber.ctx->pc : 0u);
                std::fflush(stderr);
                std::abort();
            }
        }

#if defined(PLATFORM_VITA)
        // The Vita kernel kills a thread that makes a system call with its stack pointer outside of the stack the kernel
        // gave it (stop reason 0x10006 in the dump; Vita3K lets it pass). So the fibers' stacks are parts of the
        // executor thread's own stack, which is created that large (kExecutorStackBytes): they are taken from its low
        // end, and the thread itself keeps kHostPart at the top.
        uint64_t *hostThreadStackPart(size_t bytes)
        {
            constexpr size_t kGuard = 4096u, kHostPart = 512u * 1024u;
            static uintptr_t next = 0u, end = 0u;
            if (next == 0u)
            {
                SceKernelThreadInfo info{};
                info.size = sizeof(info);
                const int result = sceKernelGetThreadInfo(sceKernelGetThreadId(), &info);
                next = reinterpret_cast<uintptr_t>(info.stack) + kGuard;
                end = reinterpret_cast<uintptr_t>(info.stack) + static_cast<uintptr_t>(info.stackSize) - kHostPart;
                std::fprintf(stderr, "[ee-fiber] executor stack %p, %d KB (0x%X): room for %u guest stacks\n", info.stack, info.stackSize / 1024,
                             static_cast<unsigned>(result), static_cast<unsigned>(end > next ? (end - next) / bytes : 0u));
            }
            if (end < next || end - next < bytes)
            {
                std::fprintf(stderr, "[ee-fiber] no room for guest stack number %u\n", static_cast<unsigned>(g_all.size() + 1u));
                std::fflush(stderr);
                std::abort();
            }
            auto *const stack = reinterpret_cast<uint64_t *>(next);
            next += bytes;
            return stack;
        }
#endif

        Fiber &acquire()
        {
            if (!g_free.empty())
            {
                Fiber *fiber = g_free.back();
                g_free.pop_back();
                return *fiber;
            }
            auto owned = std::make_unique<Fiber>();
            Fiber &fiber = *owned;
            fiber.words = stackBytes() / sizeof(uint64_t);
#if defined(PLATFORM_VITA)
            fiber.stack = hostThreadStackPart(fiber.words * sizeof(uint64_t));
#else
            fiber.owned.reset(new uint64_t[fiber.words]);
            fiber.stack = fiber.owned.get();
#endif
            // The whole stack is painted only for the diagnostic: that touches every page.
            const size_t painted = diag() ? fiber.words : 2u;
            for (size_t i = 0u; i < painted; ++i)
                fiber.stack[i] = kPaint;

            const uintptr_t top = reinterpret_cast<uintptr_t>(fiber.stack + fiber.words) & ~uintptr_t{15};
#if defined(__aarch64__)
            auto *frame = reinterpret_cast<uint64_t *>(top - 160u);
            std::memset(frame, 0, 160u);
            frame[0] = reinterpret_cast<uintptr_t>(&fiber);           // x19
            frame[11] = reinterpret_cast<uintptr_t>(&ps2xFiberStart); // x30
#else
            auto *frame = reinterpret_cast<uint32_t *>(top - 104u);
            std::memset(frame, 0, 104u);
            frame[16] = reinterpret_cast<uintptr_t>(&fiber);          // r4, above d8-d15
            frame[25] = reinterpret_cast<uintptr_t>(&ps2xFiberStart); // pc
#endif
            fiber.sp = frame;
            g_all.push_back(std::move(owned));
            return fiber;
        }
#endif
    }

    bool enabled()
    {
#if PS2X_HAS_EE_FIBERS
        static const bool on = []
        {
            const char *v = std::getenv("PS2X_EE_FIBERS");
            const bool value = kStackCode || (v && *v && *v != '0');
            if (value)
                std::fprintf(stderr, "[ee-fiber] guest contexts run on their own host stacks (%u KB each)\n", static_cast<unsigned>(stackBytes() / 1024u));
            return value;
        }();
        return on;
#else
        return false;
#endif
    }

    bool onFiber() { return g_current != nullptr; }
    bool canPark(const R5900Context *ctx) { return g_current != nullptr && g_current->ctx == ctx && atomicDepth == 0; }
    bool isCurrent(const R5900Context *ctx) { return g_current != nullptr && g_current->ctx == ctx; }
    bool parked(const R5900Context *ctx) { return !g_parked.empty() && g_parked.contains(ctx); }
    void noteUnwind() { ++g_stats.unwinds; }

#if PS2X_HAS_EE_FIBERS
    bool park()
    {
        Fiber *const self = g_current;
        if (self->doomed)
            return false;
        const int depth = tailDepth;
        ++g_stats.parks;
        ps2xFiberSwap(&self->sp, self->callerSp);
        tailDepth = depth;
        return !self->doomed;
    }

    bool run(PS2Runtime::RecompiledFunction function, uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (diag())
            report();
        Fiber *fiber = nullptr;
        if (const auto it = g_parked.find(ctx); it != g_parked.end())
        {
            fiber = it->second;
            g_parked.erase(it);
        }
        else
        {
            fiber = &acquire();
            fiber->function = function;
            fiber->rdram = rdram;
            fiber->ctx = ctx;
            fiber->runtime = runtime;
            fiber->busy = true;
            fiber->doomed = false;
            ++g_stats.starts;
        }
        resume(*fiber);
        if (fiber->busy)
        {
            g_parked.emplace(ctx, fiber);
            return true;
        }
        g_free.push_back(fiber);
        if (fiber->error)
            std::rethrow_exception(std::exchange(fiber->error, nullptr));
        return false;
    }

    void discard(const R5900Context *ctx)
    {
        if (g_current && g_current->ctx == ctx)
        {
            g_current->doomed = true;
            return;
        }
        const auto it = g_parked.find(ctx);
        if (it == g_parked.end())
            return;
        Fiber *fiber = it->second;
        g_parked.erase(it);
        ++g_stats.discards;
        fiber->doomed = true;
        // park() gives false at once from now on, so this comes back with the stack empty.
        resume(*fiber);
        fiber->error = nullptr;
        g_free.push_back(fiber);
    }
#else
    bool park() { return false; }
    bool run(PS2Runtime::RecompiledFunction function, uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        function(rdram, ctx, runtime);
        return false;
    }
    void discard(const R5900Context *) {}
#endif
}

#if PS2X_HAS_EE_FIBERS
extern "C" void ps2xFiberMain(void *argument)
{
    auto &fiber = *static_cast<ee_fibers::Fiber *>(argument);
    for (;;)
    {
        ee_fibers::tailDepth = 0;
        try
        {
            fiber.function(fiber.rdram, fiber.ctx, fiber.runtime);
        }
        catch (const EeDispatcherTransfer &)
        {
            ee_fibers::noteUnwind();
        }
        catch (...)
        {
            fiber.error = std::current_exception();
        }
        fiber.ctx = nullptr;
        fiber.busy = false;
        ps2xFiberSwap(&fiber.sp, fiber.callerSp); // until the next guest function
    }
}
#endif
