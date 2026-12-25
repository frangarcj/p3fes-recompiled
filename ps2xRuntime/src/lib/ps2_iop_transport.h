#pragma once

#include "ps2_runtime.h"
#include "ps2x/iop/iop_subsystem.h"
#include "ps2_iop_host.h"
#include "runtime/ps2_perf.h"

#include <cstdio>
#include <cstdlib>
#if defined(PLATFORM_VITA)
#include <psp2/kernel/processmgr.h>
#endif

#include <utility>

class PS2IopTransport
{
public:
    [[nodiscard]] static ps2x::iop::RpcAbi selectRpcAbi(
        const PS2Runtime *runtime,
        const ps2x::iop::RpcAbiRequest &request)
    {
        return runtime
                   ? runtime->selectIopRpcAbi(request)
                   : ps2x::iop::RpcAbi::RuntimeDefault;
    }

    [[nodiscard]] static ps2x::iop::RpcResult handleRpc(
        PS2Runtime *runtime,
        uint8_t *rdram,
        R5900Context *context,
        ps2x::iop::RpcRequest request)
    {
        return runtime
                   ? runtime->handleIopRpc(rdram, context, std::move(request))
                   : ps2x::iop::RpcResult{};
    }

    [[nodiscard]] static bool canBindRpc(const PS2Runtime *runtime, uint32_t sid)
    {
        return !runtime || runtime->canBindIopRpc(sid);
    }

    static void notifyTransfer(
        PS2Runtime *runtime,
        uint8_t *rdram,
        const ps2x::iop::SifTransfer &transfer)
    {
        if (runtime)
        {
            runtime->notifyIopSifTransfer(rdram, transfer);
        }
    }

    // False when an active HLE service answers a DMA to this IOP range from the EE's own copy of the data (the DTX
    // control blocks): then the copy into IOP RAM, and the read that feeds it, can be skipped.
    [[nodiscard]] static bool sifCopyNeeded(const PS2Runtime *runtime, uint32_t destination, uint32_t size)
    {
        return !runtime || !runtime->m_iopSubsystem || !runtime->m_iopSubsystem->consumesSifTransfer(destination, size);
    }

    // sceSifSetDma, EE to IOP, one transfer (payload == nullptr: the copy is skipped, see sifCopyNeeded): the copy into IOP RAM and the AfterCopy notification under ONE IOP sync and
    // one call scope (they used to take two, plus a third for BeforeCopy). Same order and the same IOP time as before:
    // the sync catches the IOP up to the EE first, then the memory is written, then the services answer. With no
    // runtime the transfer fails. PS2X_SIF_SPLIT=1 goes back to separate syncs for the write and the notification.
    [[nodiscard]] static bool setDmaCopy(
        PS2Runtime *runtime,
        uint8_t *rdram,
        uint32_t source,
        uint32_t destination,
        const void *payload,
        uint32_t size)
    {
        if (!runtime)
        {
            return false;
        }
        static const bool split = std::getenv("PS2X_SIF_SPLIT") != nullptr;
        const ps2x::iop::SifTransfer transfer{ps2x::iop::SifTransferKind::SetDma,
                                              ps2x::iop::SifTransferPhase::AfterCopy,
                                              source,
                                              destination,
                                              size};
        if (split)
        {
            if (payload != nullptr && !runtime->writeIopMemory(destination, payload, size))
            {
                return false;
            }
            runtime->notifyIopSifTransfer(rdram, transfer);
            return true;
        }
        // PS2X_SIF_PROF=1: wall us of the phases of this call, printed with the sceSifSetDma line every 1000 calls.
        static const bool prof = std::getenv("PS2X_SIF_PROF") != nullptr;
        if (prof)
        {
            #if defined(PLATFORM_VITA)
            const auto now = [] { return static_cast<uint64_t>(sceKernelGetProcessTimeWide()); };
#else
            const auto now = [] { return ps2_perf::nowNanos() / 1000u; };
#endif
            static uint64_t acc[4] = {};
            static uint32_t calls = 0u;
            uint64_t t0 = now();
            auto scope = runtime->m_iopHost->enterCall(nullptr, rdram);
            const uint64_t t1 = now();
            auto sync = runtime->m_iopHost->syncIop(PS2IopHostAdapter::IopSyncKind::Sif);
            const uint64_t t2 = now();
            bool ok = runtime->m_iopSubsystem &&
                      (payload == nullptr || runtime->m_iopSubsystem->writeMemory(destination, payload, size));
            const uint64_t t3 = now();
            if (ok)
                runtime->m_iopSubsystem->onSifTransfer(transfer);
            const uint64_t t4 = now();
            acc[0] += t1 - t0;
            acc[1] += t2 - t1;
            acc[2] += t3 - t2;
            acc[3] += t4 - t3;
            if (++calls % 1000u == 0u)
            {
                std::fprintf(stderr, "[sifprof2] us per call: call-scope %.2f sync(lock+IOP catch-up) %.2f iop-write %.2f services %.2f\n",
                             acc[0] / 1000.0, acc[1] / 1000.0, acc[2] / 1000.0, acc[3] / 1000.0);
                acc[0] = acc[1] = acc[2] = acc[3] = 0u;
            }
            return ok;
        }
        auto scope = runtime->m_iopHost->enterCall(nullptr, rdram);
        ps2_perf::Scope perf(ps2_perf::Bucket::Iop);
        auto sync = runtime->m_iopHost->syncIop(PS2IopHostAdapter::IopSyncKind::Sif);
        if (!runtime->m_iopSubsystem ||
            (payload != nullptr && !runtime->m_iopSubsystem->writeMemory(destination, payload, size)))
        {
            return false;
        }
        runtime->m_iopSubsystem->onSifTransfer(transfer);
        return true;
    }

    static void reset(PS2Runtime *runtime)
    {
        if (runtime)
        {
            runtime->resetIop();
        }
    }
};
