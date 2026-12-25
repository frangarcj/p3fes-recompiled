#pragma once

#include "ps2_runtime.h"

#include <cstddef>
#include <cstdint>

// A host stack for each guest context (PS2X_EE_FIBERS=1).
//
// Without this, a guest thread that blocks or is preempted loses its host stack: EeDispatcherTransfer unwinds it, or
// the generated code returns level by level, and the thread is later re-entered through the resume switch of every
// function. Here the guest runs on a stack of its own and the switch back to EeScheduler::run() leaves it in place.
//
// All fibers belong to the EE executor's host thread, and only one runs at a time. Code that does not know how to
// park still works: its EeDispatcherTransfer unwinds the fiber down to its base and the context is re-entered at
// ctx->pc, as before.
namespace ee_fibers
{
    [[nodiscard]] bool enabled();

    // The recompiled code was generated with PS2RECOMP_EE_STACKS=1 and cannot be re-entered half way: always on, and
    // a guest that leaves its stack through an EeDispatcherTransfer does not come back to where it was.
#if defined(PS2X_EE_STACK_CODE)
    inline constexpr bool kStackCode = true;
#else
    inline constexpr bool kStackCode = false;
#endif

    // Vita: size of the executor thread's stack. The guest stacks are parts of it (see hostThreadStackPart): 24 of 256 KB
    // each, and the thread's own.
    inline constexpr size_t kExecutorStackBytes = 24u * 256u * 1024u + 576u * 1024u;

    // Executor side. Runs `function` on a fiber, or goes on with the parked one of this context. Comes back when the
    // guest parks (true) or its host stack is empty (false). Exceptions other than EeDispatcherTransfer pass through.
    bool run(PS2Runtime::RecompiledFunction function, uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    // True if the context is suspended in the middle of a host call, whatever its pc says.
    [[nodiscard]] bool parked(const R5900Context *ctx);
    // The context is about to disappear or restart: a parked fiber is unwound, a running one will be when it parks.
    void discard(const R5900Context *ctx);

    // Guest side.
    // True on the fiber of this very context (not of a temporary one a native hook made).
    [[nodiscard]] bool canPark(const R5900Context *ctx);
    [[nodiscard]] bool isCurrent(const R5900Context *ctx); // canPark, whatever atomicDepth says
    [[nodiscard]] bool onFiber();
    // Back to the executor. False if the fiber has to unwind instead of going on.
    [[nodiscard]] bool park();
    void noteUnwind();

    // For native code that calls a guest function and relies on nothing else running until it is done: scheduler
    // visits asked for by checkpoints wait until the outermost scope ends. A guest that blocks in it still unwinds.
    extern int atomicDepth;
    // Set by PS2Runtime::handleSyscall around SleepThread: a sleep that blocks then says so in sleepBlocked and returns,
    // instead of throwing EeDispatcherTransfer only to be caught one frame up (~60 times a second in Persona 3 FES).
    extern bool sleepReturns, sleepBlocked;
    // PS2X_EE_FIBER_DIAG: slow checkpoints, those with an event due, those that had to go on because of an Atomic.
    extern uint32_t checkpoints, checkpointsDue, checkpointsAtomic;
    struct Atomic
    {
        Atomic() { ++atomicDepth; }
        ~Atomic() { --atomicDepth; }
        Atomic(const Atomic &) = delete;
        Atomic &operator=(const Atomic &) = delete;
    };

    // Depth of nested guest tail calls (dispatchGuestBranch); each fiber has its own.
    extern int tailDepth;
}
