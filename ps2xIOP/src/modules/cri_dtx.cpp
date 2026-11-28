#include "module_factories.h"
#include "rpc_reply.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <sstream>
#include <unordered_map>
#include <vector>

// HLE replacement for the RPC server of CRI_ADXI.IRX ("CRI ADX Driver Ver.9.44"), sid 0x90000200 ("DTX").
//
// Everything below was reverse engineered from the EE side of the game (libadxe in ps2xRuntime/src/runner, names from
// p3fes/p3fes_map.csv) and checked against a trace of the physical IRX answering (PS2X_IOP_RPC_TRACE=90000200,
// PS2X_IOP_TRACE_DMA, PS2X_IOP_DTX_TRACE). On the PS2 the ADX decoder runs on the EE; the IRX is only the renderer
// that plays the decoded PCM through the SPU2. The wire protocol has two layers:
//
//  1. Plain SIF RPCs (EE -> IOP) on sid 0x90000200. DTX_CallUrpc (0x559C10) sends function 0x400 + n ("urpc n") and
//     reads the first reply word as the result. dtx_create_rmt (0x559588) / dtx_destroy_rmt (0x5595F8) use functions 2
//     and 3 to open and close a DTX channel.
//  2. A DTX channel is a pair of 0x880-byte buffers, one in EE RAM (DTX_Create a1) and one in IOP RAM (a2, allocated by
//     the EE with sceSifAllocIopHeap). The last 0x40 bytes are a header whose word +0x3C (buffer offset 0x87C) is a
//     counter. Every EE tick (DTX_ExecServer 0x559938, once per frame per channel) the EE builds a command block, DMAs
//     it to the IOP buffer, and polls its own buffer until the counter there exceeds the one it sent; then the next
//     tick sends again (stop and wait). The IOP side therefore has to answer every block, even an empty one, with the
//     counter incremented by one, or that channel stalls for good.
//
// Block layout (both directions): word 0 = entry count, entries of 16 bytes from offset 0x10, counter at 0x87C.
//
// Channel 0 is "SJX" (sjx_sndcbf 0x564400 / sjx_rcvcbf 0x564360) and moves stream-joint (SJ) chunks. An SJ is a ring
// buffer in IOP RAM; the EE DMAs decoded 16-bit mono PCM (one SJ per output channel) straight into that RAM and
// announces it with an entry {u8 0, u8 id=1, u16 0, u32 sjx handle, u32 chunk address (IOP RAM), u32 length}. The
// IOP gives the space back, once it has played it, with an entry {u8 0, u8 id=0, u16 0, u32 EE slot address, u32 chunk
// address, u32 length}; the EE-side SJ only accepts new PCM as that free space comes back, so the pace of the returns
// is the audio clock of the whole game (the opening movie's sync depends on it). Channel 1 is the "RNA" (ADX renderer)
// command channel (0x55FC00): entries {u16 command, u16 0, u32 rna handle, u32 a, u32 b}, 4 = sample rate,
// 8 = play switch, 9 = pan ...
//
// Playback: the PCM of an RNA's two SJs is read from IOP RAM, interleaved and handed to the SPU2's HLE PCM stream
// (Spu2::streamPush), which resamples it to 48 kHz and mixes it into the host output; its consumption counter paces
// the returns. Volume, pan and the play switch are not modelled yet (data plays as soon as it arrives).

namespace ps2x::iop::detail
{
    namespace
    {
        constexpr uint32_t kDtxSid = 0x90000200u;

        constexpr uint32_t kFnCreateChannel = 2u;  // send {index, ee buffer, iop buffer, size}, reply {channel handle}
        constexpr uint32_t kFnDestroyChannel = 3u; // send {channel handle}
        constexpr uint32_t kUrpcBase = 0x400u;
        constexpr uint32_t kUrpcCount = 0x40u; // the EE dispatch table of the IOP -> EE direction has the same size

        // Urpc numbers (function - 0x400), with the EE function that issues them.
        constexpr uint32_t kUrpcSjxCreate = 0x00u;     // SJX_Create 0x564738: {local SJ, remote SJ handle, id, EE slot}
        constexpr uint32_t kUrpcSjxDestroy = 0x01u;    // SJX_Destroy 0x564830: {sjx handle}
        constexpr uint32_t kUrpcRnaCreate = 0x08u;     // 0x560758: {channels, 0, remote SJ handles...} -> rna handle
        constexpr uint32_t kUrpcRnaDestroy = 0x09u;    // 0x560af8 / 0x560758: {rna handle}
        constexpr uint32_t kUrpcRnaQueryMode = 0x0Cu;  // 0x560298: {sample rate} -> output mode (0 on the real IRX)
        constexpr uint32_t kUrpcSjCreateRingBuf = 0x20u; // SJRBF_CreateRmt 0x563F38 -> handle
        constexpr uint32_t kUrpcSjCreateMemory = 0x21u;  // SJMEM_CreateRmt 0x563F90 -> handle
        constexpr uint32_t kUrpcSjCreateUniform = 0x22u; // SJUNI_CreateRmt 0x563FE0: {count, iop address, size} -> handle
        constexpr uint32_t kUrpcSjReset = 0x25u;         // SJRMT_Reset 0x5640D8: {sj handle}

        constexpr uint32_t kRnaCmdSampleRate = 4u; // RNA command entry {4, rna handle, sample rate, 0}
        constexpr uint32_t kRnaCmdVolume = 5u;     // {5, rna handle, 0, gain * 256} (ADXRNA_SetOutVol; 0xB5 = 0.707 = BGM default)
        constexpr uint32_t kRnaCmdPan = 9u;        // {9, rna handle, channel, pan -15..15} (ADXRNA_SetOutPan)
        constexpr uint32_t kDefaultSampleRate = 48000u;
        constexpr uint32_t kReturnGranularity = 0x40u; // bytes; the physical IRX returned 0x400-byte pieces
        constexpr uint32_t kMaxRnaChannels = 2u;

        constexpr uint32_t kMaxBlockBytes = 0x1000u; // the EE's DTX blocks are 0x880; anything larger is not answered
        constexpr uint32_t kBlockHeaderBytes = 0x40u;
        constexpr uint32_t kBlockEntryOffset = 0x10u;
        constexpr uint32_t kBlockEntryBytes = 0x10u;
        constexpr uint32_t kMaxChannels = 16u; // the EE keeps 16 DTX slots (0x7A1160, 0x44 bytes each)

        // The EE only treats handles as opaque non-zero tokens (0 is the failure value). They look like IOP heap
        // addresses, as those of the physical module do (0x3E090, 0x44450 ...).
        constexpr uint32_t kFirstHandle = 0x00044000u;
        constexpr uint32_t kHandleStep = 0x10u;

        // Spu2::StreamCount, mirrored here so this file does not depend on the emulator headers.
        constexpr uint32_t kPcmStreams = 4u;

        struct Channel
        {
            uint32_t handle = 0u;
            uint32_t index = 0u; // DTX_Create a0: 0 = SJX (stream joints), 1 = RNA (renderer commands)
            uint32_t eeBuffer = 0u;
            uint32_t iopBuffer = 0u;
            uint32_t size = 0u;
        };

        struct Chunk
        {
            uint32_t address = 0u; // IOP RAM
            uint32_t length = 0u;
        };

        // One stream joint as seen through SJX.
        struct SjxLink
        {
            uint32_t slotAddress = 0u; // EE-side SJX slot, echoed back in the "space returned" entries
            uint32_t id = 0u;          // the id the EE passes to GetChunk, 1 for the EE -> IOP direction
            uint32_t sjuni = 0u;       // remote stream joint this link feeds (SJUNI_CreateRmt handle)
            std::deque<Chunk> unplayed; // announced by the EE, not yet handed to the SPU2
            std::deque<Chunk> playing;  // handed to the SPU2, space not yet returned
            std::deque<Chunk> reclaim;  // space of a renderer that was destroyed or reset, still owed to the EE
            uint64_t pushedBytes = 0u;
            uint64_t returnedBytes = 0u;
        };

        // One ADX renderer: up to two remote stream joints (left, right) played through one PCM stream.
        struct Rna
        {
            uint32_t channels = 0u;
            std::array<uint32_t, kMaxRnaChannels> sjuni{};
            uint32_t sampleRate = kDefaultSampleRate;
            int stream = -1; // SPU2 PCM stream, -1 when none was free
            // Per input channel pan, -15 (left) .. +15 (right). Until the EE sets one: a mono renderer plays centred,
            // a stereo one has channel 0 hard left and channel 1 hard right (what the EE then sends anyway).
            std::array<int32_t, kMaxRnaChannels> pan{};
            bool panSet = false;
            float volume = 1.0f; // linear, from cmd 5 (1.0 until the EE sets one)
            uint64_t pushedFrames = 0u; // input frames handed to the SPU2 stream since it was last reset (diagnostics)
        };

        // PS2X_DTX_PAN=0 plays every renderer at unity on both sides (the behaviour before the pan law was added).
        bool panLawEnabled()
        {
            static const bool on = []
            {
                const char *value = std::getenv("PS2X_DTX_PAN");
                return value == nullptr || value[0] != '0';
            }();
            return on;
        }

        // Measured against the physical CRI_ADXI.IRX (taps of both on the Mac, same scene, sample-aligned): it writes no
        // SPU2 volume register for pan or volume, it scales the PCM in software before the SPU2 gets it. A BGM stream
        // that the EE sets to volume 0xB5 comes out at exactly 0.707 of the unattenuated one (correlation 1.00), and its
        // fade-out ramp (0xB1 down to 0 in 31 steps) fades the same way; a stream that never gets a volume command (the
        // movie, voices) is at 1.0. Pan: the EE only ever sends -15 for channel 0 and +15 for channel 1 (hard left /
        // hard right, i.e. plain routing); a constant-power law matches both ends. A mono stream with no pan command
        // plays at unity on both sides (a mono battle voice measured 0.85..0.96 of the old unity output, not 0.707).
        void panGains(int32_t pan, float &left, float &right)
        {
            const float angle = (static_cast<float>(std::clamp(pan, -15, 15)) + 15.0f) / 30.0f * 1.57079632679f;
            left = std::cos(angle);
            right = std::sin(angle);
        }

        // PS2X_DTX_PROF=1 (measurement): game-thread instructions (Vita PMU, needs PS2X_VITA_PMU) of the phases of one
        // answered block, one "[dtx-prof]" line every 5 s.
#if defined(__vita__)
        extern "C" __attribute__((weak)) int ps2x_vita_pmu_read_fast(uint32_t *instr, uint32_t *cycles);
        inline uint32_t profStamp()
        {
            uint32_t i = 0u, c = 0u;
            return ps2x_vita_pmu_read_fast && ps2x_vita_pmu_read_fast(&i, &c) ? i : 0u;
        }
#else
        inline uint32_t profStamp() { return 0u; }
#endif
        struct DtxProf
        {
            int64_t depthMin = INT64_MAX, depthMax = INT64_MIN;
            uint64_t blocks = 0u, entries = 0u, nonEmpty = 0u, total = 0u, parse = 0u, play = 0u, ret = 0u, tail = 0u, push = 0u, pushes = 0u;
            std::chrono::steady_clock::time_point last = std::chrono::steady_clock::now();
            void report()
            {
                const auto now = std::chrono::steady_clock::now();
                const double sec = std::chrono::duration<double>(now - last).count();
                if (sec < 5.0)
                    return;
                const double b = blocks ? static_cast<double>(blocks) : 1.0;
                std::fprintf(stderr,
                             "[dtx-prof] %.0f blocks/s (%.0f with entries/s, %.2f entries/block) instr/block: total %.0f parse %.0f play %.0f (of which %llu pushes/s, %.0f instr/push) returnSpace %.0f tail %.0f\n",
                             blocks / sec, nonEmpty / sec, entries / b, total / b, parse / b, play / b,
                             static_cast<unsigned long long>(pushes / sec), pushes ? static_cast<double>(push) / pushes : 0.0, ret / b, tail / b);
                std::fprintf(stderr, "[dtx-prof] stream input frames queued before a refill: min %lld max %lld\n",
                             static_cast<long long>(depthMin == INT64_MAX ? 0 : depthMin), static_cast<long long>(depthMax == INT64_MIN ? 0 : depthMax));
                depthMin = INT64_MAX;
                depthMax = INT64_MIN;
                blocks = entries = nonEmpty = total = parse = play = ret = tail = push = pushes = 0u;
                last = now;
            }
        };
        DtxProf g_dtxProf;
        // read on first use: static initialisation runs before runtime.cfg reaches the environment
        bool dtxProfOn()
        {
            static const bool on = std::getenv("PS2X_DTX_PROF") != nullptr;
            return on;
        }

        class CriDtxService;
        std::atomic<CriDtxService *> g_instance{nullptr}; // the one service, for ps2x_cri_dtx_answer_empty

        class CriDtxService final : public IopService
        {
        public:
            explicit CriDtxService(IopHost &host)
                : m_host(host)
            {
                g_instance.store(this, std::memory_order_release);
            }

            ~CriDtxService() override
            {
                CriDtxService *self = this;
                g_instance.compare_exchange_strong(self, nullptr, std::memory_order_acq_rel);
            }

            // Smallest buffered playing time, in milliseconds, over the renderers that are playing (an SPU2 stream and PCM
            // already pushed to it); -1 when none is. The EE-side tick gate (p3fes_native_frame_cuts.cpp) only skips an ADXT
            // server tick while every playing stream has this much audio queued, so a skipped tick cannot starve it.
            [[nodiscard]] int32_t minQueuedMilliseconds() const
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                if (m_sink == nullptr)
                    return -1;
                int64_t best = -1;
                for (const auto &entry : m_rna)
                {
                    const Rna &rna = entry.second;
                    if (rna.stream < 0 || rna.pushedFrames == 0u)
                        continue;
                    const int64_t consumed = static_cast<int64_t>(m_sink->consumed(static_cast<uint32_t>(rna.stream)));
                    const int64_t queued = std::max<int64_t>(0, static_cast<int64_t>(rna.pushedFrames) - consumed);
                    const int64_t ms = queued * 1000 / std::max<uint32_t>(rna.sampleRate, 1u);
                    best = best < 0 ? ms : std::min(best, ms);
                }
                return static_cast<int32_t>(std::min<int64_t>(best, 100000));
            }

            // True when a block the EE sends on the channel whose EE buffer is `eeBuffer`, carrying no entries, would be
            // answered with no entries and no other effect than the counters: the RNA command channel always is
            // (it only parses commands), the SJX channel is unless it owes the EE space (reclaim, or played PCM not yet
            // returned) or still holds announced chunks the next block would hand to the SPU2. Mirrors onSifTransfer
            // and returnSpaceLocked; any doubt answers false. The EE-side gate for empty DTX exchanges
            // (p3fes_native_frame_cuts.cpp) asks it.
            [[nodiscard]] bool emptyBlockAnswerIsEmpty(uint32_t eeBuffer) const
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                const Channel *channel = nullptr;
                for (const auto &entry : m_channels)
                {
                    if (entry.second.eeBuffer == eeBuffer)
                    {
                        channel = &entry.second;
                        break;
                    }
                }
                if (channel == nullptr)
                    return false;
                if (channel->index == 1u)
                    return true;
                if (channel->index != 0u)
                    return false;
                for (const auto &entry : m_sjx)
                {
                    const SjxLink &link = entry.second;
                    if (link.id != 1u)
                        continue;
                    if (!link.reclaim.empty() || !link.unplayed.empty())
                        return false;
                    if (link.playing.empty())
                        continue;
                    const Rna *rna = const_cast<CriDtxService *>(this)->rnaForSjuniLocked(link.sjuni);
                    if (rna == nullptr || rna->stream < 0 || m_sink == nullptr)
                        return false;
                    const uint64_t playedBytes = m_sink->consumed(static_cast<uint32_t>(rna->stream)) * sizeof(int16_t);
                    if (playedBytes <= link.returnedBytes)
                        continue;
                    const Chunk &front = link.playing.front();
                    uint32_t piece = static_cast<uint32_t>(std::min<uint64_t>(playedBytes - link.returnedBytes, front.length));
                    if (piece < front.length)
                        piece &= ~(kReturnGranularity - 1u);
                    if (piece != 0u)
                        return false;
                }
                return true;
            }

            [[nodiscard]] std::string_view name() const override
            {
                return "cri_dtx";
            }

            [[nodiscard]] std::span<const uint32_t> sids() const override
            {
                return kSids;
            }

            [[nodiscard]] std::span<const std::string_view> moduleAliases() const override
            {
                return kModuleAliases;
            }

            void attachPcmSink(PcmSink *sink) override
            {
                m_sink = sink;
            }

            void reset() override
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                if (m_sink != nullptr)
                    for (uint32_t stream = 0u; stream < kPcmStreams; ++stream)
                        m_sink->reset(stream);
                m_channels.clear();
                m_sjx.clear();
                m_rna.clear();
                m_sjuniToLink.clear();
                m_nextHandle = kFirstHandle;
                m_rpcCount = 0u;
                m_blockCount = 0u;
                m_chunksReturned = 0u;
                m_framesQueued = 0u;
                m_unknownLogs = 0u;
            }

            [[nodiscard]] RpcResult handleRpc(const RpcRequest &request) override
            {
                RpcResult result;
                if (request.sid != kDtxSid)
                    return result;
                result.handled = true;
                result.resultAddress = request.receive.address;

                std::array<uint32_t, 16> send{};
                const size_t sendWords = std::min<size_t>(request.send.size / sizeof(uint32_t), send.size());
                if (sendWords != 0u && request.send.address != 0u)
                    (void)m_host.readGuest(request.send.address, send.data(), sendWords * sizeof(uint32_t));

                std::array<uint32_t, 16> reply{};
                {
                    std::lock_guard<std::mutex> lock(m_mutex);
                    ++m_rpcCount;
                    dispatchLocked(request, send, sendWords, reply);
                }
                if (request.receive.address != 0u && request.receive.size != 0u)
                    (void)writeRpcWords(m_host, request.receive, reply);
                return result;
            }

            // The EE has just DMAed a block to the IOP side of a DTX channel: answer it by DMAing one back.
            void onSifTransfer(const SifTransfer &transfer) override
            {
                if (transfer.kind != SifTransferKind::SetDma || transfer.phase != SifTransferPhase::AfterCopy)
                    return;

                const bool prof = dtxProfOn();
                const uint32_t p0 = prof ? profStamp() : 0u;
                std::lock_guard<std::mutex> lock(m_mutex);
                const Channel *channel = nullptr;
                for (const auto &entry : m_channels)
                {
                    if (entry.second.iopBuffer == transfer.destinationAddress && entry.second.size == transfer.size)
                    {
                        channel = &entry.second;
                        break;
                    }
                }
                if (channel == nullptr)
                    return;

                // Only the words the EE's block carries are read (count, entries, counter), into uninitialised stack
                // arrays: the whole 2 KB block used to be copied twice and zero-filled twice per exchange, ~600
                // exchanges a second while a stream plays, on memory that is cold in the cache.
                const uint32_t blockBytes = channel->size;
                if (blockBytes > kMaxBlockBytes || (blockBytes % sizeof(uint32_t)) != 0u ||
                    blockBytes < kBlockHeaderBytes + kBlockEntryOffset + kBlockEntryBytes)
                    return;
                const uint32_t blockWords = blockBytes / sizeof(uint32_t);
                uint32_t block[kMaxBlockBytes / sizeof(uint32_t)];
                if (!m_host.readGuest(transfer.sourceAddress, &block[0], sizeof(uint32_t)))
                    return;
                const uint32_t maxEntries = (blockBytes - kBlockHeaderBytes - kBlockEntryOffset) / kBlockEntryBytes;
                const uint32_t entryCount = std::min<uint32_t>(block[0], maxEntries);
                const uint32_t entryBytes = entryCount * kBlockEntryBytes;
                if (!m_host.readGuest(transfer.sourceAddress + sizeof(uint32_t), &block[1],
                                      kBlockEntryOffset - sizeof(uint32_t) + entryBytes))
                    return;
                uint32_t counterIn = 0u;
                if (!m_host.readGuest(transfer.sourceAddress + blockBytes - sizeof(uint32_t), &counterIn, sizeof(counterIn)))
                    return;
                ++m_blockCount;

                const uint32_t p1 = prof ? profStamp() : 0u;
                for (uint32_t i = 0u; i < entryCount; ++i)
                    parseEntryLocked(&block[(kBlockEntryOffset + i * kBlockEntryBytes) / sizeof(uint32_t)]);
                const uint32_t p2 = prof ? profStamp() : 0u;

                uint32_t answer[kMaxBlockBytes / sizeof(uint32_t)];
                std::memset(answer, 0, blockBytes);
                uint32_t answered = 0u;
                // Only the SJX channel has a receive callback that understands "space returned" entries.
                uint32_t p3 = 0u, p4 = 0u;
                if (channel->index == 0u)
                {
                    playPendingLocked();
                    p3 = prof ? profStamp() : 0u;
                    answered = returnSpaceLocked(answer, maxEntries);
                    p4 = prof ? profStamp() : 0u;
                }
                answer[0] = answered;
                // The EE waits until the counter in its buffer is greater than the one it sent (observed: sent N,
                // physical IRX answers N + 1).
                answer[blockWords - 1u] = counterIn + 1u;
                (void)m_host.writeGuest(channel->eeBuffer, answer, blockBytes);
                if (prof)
                {
                    const uint32_t p5 = profStamp();
                    ++g_dtxProf.blocks;
                    g_dtxProf.entries += entryCount;
                    g_dtxProf.nonEmpty += (entryCount != 0u || answered != 0u) ? 1u : 0u;
                    g_dtxProf.total += p5 - p0;
                    g_dtxProf.parse += (p2 - p1);
                    if (channel->index == 0u)
                    {
                        g_dtxProf.play += p3 - p2;
                        g_dtxProf.ret += p4 - p3;
                        g_dtxProf.tail += p5 - p4;
                    }
                    else
                        g_dtxProf.tail += p5 - p2;
                    g_dtxProf.report();
                }
            }

            // True for the control blocks of a DTX channel this service has created: it answers them from the EE's
            // copy of the block, nothing reads the IOP RAM copy, so the SIF DMA does not need to write it.
            [[nodiscard]] bool consumesSifTransfer(uint32_t destination, uint32_t size) const override
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                for (const auto &entry : m_channels)
                {
                    if (entry.second.iopBuffer == destination && entry.second.size == size)
                        return size <= kMaxBlockBytes && (size % sizeof(uint32_t)) == 0u &&
                               size >= kBlockHeaderBytes + kBlockEntryOffset + kBlockEntryBytes;
                }
                return false;
            }

            void appendDebugMetrics(std::vector<DebugMetric> &metrics) const override
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                metrics.push_back({"rpcs", m_rpcCount, false});
                metrics.push_back({"channels", m_channels.size(), false});
                metrics.push_back({"blocks", m_blockCount, false});
                metrics.push_back({"pcm_frames_queued", m_framesQueued, false});
                metrics.push_back({"chunks_returned", m_chunksReturned, false});
            }

        private:
            uint32_t allocateHandleLocked()
            {
                const uint32_t handle = m_nextHandle;
                m_nextHandle += kHandleStep;
                return handle;
            }

            SjxLink *linkForSjuniLocked(uint32_t sjuni)
            {
                const auto mapped = m_sjuniToLink.find(sjuni);
                if (mapped == m_sjuniToLink.end())
                    return nullptr;
                const auto link = m_sjx.find(mapped->second);
                return link == m_sjx.end() ? nullptr : &link->second;
            }

            Rna *rnaForSjuniLocked(uint32_t sjuni, uint32_t *channelIndex = nullptr)
            {
                for (auto &entry : m_rna)
                {
                    for (uint32_t c = 0u; c < entry.second.channels; ++c)
                    {
                        if (entry.second.sjuni[c] == sjuni)
                        {
                            if (channelIndex != nullptr)
                                *channelIndex = c;
                            return &entry.second;
                        }
                    }
                }
                return nullptr;
            }

            // One entry of a block the EE sent.
            void parseEntryLocked(const uint32_t *entry)
            {
                const auto link = m_sjx.find(entry[1]);
                if (link != m_sjx.end())
                {
                    // SJX entry: a chunk of PCM the EE has just DMAed into IOP RAM (id 1 = data).
                    if (link->second.id == 1u && ((entry[0] >> 8) & 0xFFu) == 1u && entry[3] != 0u)
                        link->second.unplayed.push_back({entry[2], entry[3]});
                    return;
                }
                const auto rna = m_rna.find(entry[1]);
                if (rna != m_rna.end())
                {
                    if ((entry[0] & 0xFFFFu) == kRnaCmdSampleRate && entry[2] >= 4000u && entry[2] <= 192000u)
                        rna->second.sampleRate = entry[2];
                    if ((entry[0] & 0xFFFFu) == kRnaCmdVolume)
                        rna->second.volume = std::min(static_cast<float>(entry[3]), 512.0f) / 256.0f;
                    if ((entry[0] & 0xFFFFu) == kRnaCmdPan && entry[2] < kMaxRnaChannels)
                    {
                        rna->second.pan[entry[2]] = static_cast<int32_t>(entry[3]);
                        rna->second.panSet = true;
                    }
                    static const bool logCommands = std::getenv("PS2X_DTX_LOG") != nullptr;
                    if (logCommands)
                        std::fprintf(stderr, "[CRI_DTX] rna=%08x cmd=%u args=%08x,%08x\n", entry[1], entry[0] & 0xFFFFu,
                                     entry[2], entry[3]);
                }
            }


            // Round to nearest even like std::lrintf, for |v| < 2^22: adding 1.5 * 2^23 leaves the rounded integer in the
            // low mantissa bits (what lrintf costs as a libm call per sample on the Vita is why this exists).
            static inline int32_t roundNearestEven(float v)
            {
                const float t = v + 12582912.0f;
                int32_t bits;
                std::memcpy(&bits, &t, sizeof(bits));
                return bits - 0x4B400000;
            }

            static inline int16_t toS16(float v)
            {
                const int32_t r = roundNearestEven(v);
                return static_cast<int16_t>(r < -32768 ? -32768 : (r > 32767 ? 32767 : r));
            }

            // stereo[2f], stereo[2f+1] = clamp(round(sum_c pcm[c][f] * gain[c])) for left and right. Same arithmetic as
            // the loop it replaces (accumulate in channel order from 0.0f, round to nearest even, clamp), without the
            // per-sample inner loop and libm call. PS2X_DTX_MIXCHECK=1 recomputes with lrintf and counts differences.
            void mixPanned(const std::vector<int16_t> *pcm, uint32_t channels, const float *gl, const float *gr,
                           uint32_t frames, int16_t *stereo)
            {
                const int16_t *p0 = pcm[0].data();
                const int16_t *p1 = channels > 1u ? pcm[1].data() : nullptr;
                if (channels == 1u)
                {
                    for (uint32_t f = 0u; f < frames; ++f)
                    {
                        const float s = static_cast<float>(p0[f]);
                        float l = 0.0f, r = 0.0f;
                        l += s * gl[0];
                        r += s * gr[0];
                        stereo[f * 2u] = toS16(l);
                        stereo[f * 2u + 1u] = toS16(r);
                    }
                }
                else
                {
                    for (uint32_t f = 0u; f < frames; ++f)
                    {
                        const float a = static_cast<float>(p0[f]);
                        const float b = static_cast<float>(p1[f]);
                        float l = 0.0f, r = 0.0f;
                        l += a * gl[0];
                        r += a * gr[0];
                        l += b * gl[1];
                        r += b * gr[1];
                        stereo[f * 2u] = toS16(l);
                        stereo[f * 2u + 1u] = toS16(r);
                    }
                }
                static const bool check = std::getenv("PS2X_DTX_MIXCHECK") != nullptr;
                if (check)
                {
                    uint32_t bad = 0u;
                    for (uint32_t f = 0u; f < frames; ++f)
                    {
                        float l = 0.0f, r = 0.0f;
                        for (uint32_t c = 0u; c < channels; ++c)
                        {
                            l += static_cast<float>(pcm[c][f]) * gl[c];
                            r += static_cast<float>(pcm[c][f]) * gr[c];
                        }
                        const int16_t el = static_cast<int16_t>(std::clamp(std::lrintf(l), -32768L, 32767L));
                        const int16_t er = static_cast<int16_t>(std::clamp(std::lrintf(r), -32768L, 32767L));
                        bad += (el != stereo[f * 2u]) + (er != stereo[f * 2u + 1u]);
                    }
                    static uint64_t samples = 0u, mismatches = 0u;
                    samples += static_cast<uint64_t>(frames) * 2u;
                    mismatches += bad;
                    static uint32_t calls = 0u;
                    if ((++calls % 600u) == 0u)
                        std::fprintf(stderr, "[dtx-mixcheck] samples=%llu mismatches=%llu\n", static_cast<unsigned long long>(samples),
                                     static_cast<unsigned long long>(mismatches));
                }
            }

            // Moves PCM the EE has announced into the SPU2 stream of its renderer, left and right together.
            void playPendingLocked()
            {
                if (m_sink == nullptr)
                    return;
                for (auto &entry : m_rna)
                {
                    Rna &rna = entry.second;
                    if (rna.stream < 0 || rna.channels == 0u)
                        continue;
                    std::array<SjxLink *, kMaxRnaChannels> links{};
                    bool complete = true;
                    for (uint32_t c = 0u; c < rna.channels; ++c)
                    {
                        links[c] = linkForSjuniLocked(rna.sjuni[c]);
                        complete = complete && links[c] != nullptr;
                    }
                    if (!complete)
                        continue;
                    for (;;)
                    {
                        uint32_t bytes = UINT32_MAX;
                        for (uint32_t c = 0u; c < rna.channels; ++c)
                            bytes = std::min<uint32_t>(bytes, links[c]->unplayed.empty() ? 0u : links[c]->unplayed.front().length);
                        bytes &= ~1u; // whole 16-bit samples
                        if (bytes == 0u)
                            break;
                        const uint32_t frames = bytes / sizeof(int16_t);
                        // Scratch buffers are members: a chunk is a few hundred frames every tick, and three fresh vectors
                        // (zero-filled) per push were a visible part of the block's cost.
                        std::vector<int16_t> *channelPcm = m_scratchPcm;
                        bool readable = true;
                        for (uint32_t c = 0u; c < rna.channels; ++c)
                        {
                            channelPcm[c].resize(frames);
                            readable = readable && m_host.readIopMemory(links[c]->unplayed.front().address,
                                                                        channelPcm[c].data(), bytes);
                        }
                        std::vector<int16_t> &stereo = m_scratchStereo;
                        stereo.assign(static_cast<size_t>(frames) * 2u, 0);
                        if (readable)
                        {
                            if (panLawEnabled())
                            {
                                float gl[kMaxRnaChannels] = {}, gr[kMaxRnaChannels] = {};
                                for (uint32_t c = 0u; c < rna.channels; ++c)
                                {
                                    if (rna.channels == 1u && !rna.panSet)
                                    {
                                        gl[c] = gr[c] = rna.volume;
                                        continue;
                                    }
                                    const int32_t pan = rna.panSet ? rna.pan[c] : (c == 0u ? -15 : 15);
                                    panGains(pan, gl[c], gr[c]);
                                    gl[c] *= rna.volume;
                                    gr[c] *= rna.volume;
                                }
                                mixPanned(channelPcm, rna.channels, gl, gr, frames, stereo.data());
                            }
                            else
                            {
                                for (uint32_t f = 0u; f < frames; ++f)
                                {
                                    stereo[f * 2u] = channelPcm[0][f];
                                    stereo[f * 2u + 1u] = rna.channels > 1u ? channelPcm[1][f] : channelPcm[0][f];
                                }
                            }
                        }
                        // Unreadable memory plays as silence of the same length so the pacing is unchanged.
                        if (dtxProfOn() && rna.pushedFrames != 0u)
                        {
                            // margin before the refill: input frames still queued for the SPU2 (0 = it ran dry)
                            const int64_t depth = static_cast<int64_t>(rna.pushedFrames) - static_cast<int64_t>(m_sink->consumed(static_cast<uint32_t>(rna.stream)));
                            g_dtxProf.depthMin = std::min(g_dtxProf.depthMin, depth);
                            g_dtxProf.depthMax = std::max(g_dtxProf.depthMax, depth);
                        }
                        const uint32_t q0 = dtxProfOn() ? profStamp() : 0u;
                        m_sink->push(static_cast<uint32_t>(rna.stream), rna.sampleRate, stereo.data(), frames);
                        if (dtxProfOn())
                        {
                            g_dtxProf.push += profStamp() - q0;
                            ++g_dtxProf.pushes;
                        }
                        m_framesQueued += frames;
                        rna.pushedFrames += frames;
                        for (uint32_t c = 0u; c < rna.channels; ++c)
                        {
                            Chunk &front = links[c]->unplayed.front();
                            links[c]->playing.push_back({front.address, bytes});
                            links[c]->pushedBytes += bytes;
                            front.address += bytes;
                            front.length -= bytes;
                            if (front.length == 0u)
                                links[c]->unplayed.pop_front();
                        }
                    }
                }
            }

            // Writes the "space returned" entries for everything the SPU2 has played since the last block.
            uint32_t returnSpaceLocked(uint32_t *answer, uint32_t maxEntries)
            {
                uint32_t answered = 0u;
                const auto emit = [&](const SjxLink &link, uint32_t address, uint32_t length)
                {
                    const uint32_t out = (kBlockEntryOffset + answered * kBlockEntryBytes) / sizeof(uint32_t);
                    answer[out + 0u] = 0u; // status 0, id 0 = space returned
                    answer[out + 1u] = link.slotAddress;
                    answer[out + 2u] = address;
                    answer[out + 3u] = length;
                    ++answered;
                    ++m_chunksReturned;
                };
                for (auto &entry : m_sjx)
                {
                    SjxLink &link = entry.second;
                    if (link.id != 1u)
                        continue;
                    // Space that was in flight when its renderer went away comes back first (the physical IRX returned
                    // it on the first block after the next renderer started).
                    while (!link.reclaim.empty() && answered < maxEntries)
                    {
                        emit(link, link.reclaim.front().address, link.reclaim.front().length);
                        link.reclaim.pop_front();
                    }
                    const Rna *rna = rnaForSjuniLocked(link.sjuni);
                    if (rna == nullptr || rna->stream < 0 || m_sink == nullptr)
                    {
                        // Nothing plays this joint (no renderer, or no free PCM stream): give the space back at once
                        // so the EE does not stall on it.
                        while (!link.unplayed.empty() && answered < maxEntries)
                        {
                            emit(link, link.unplayed.front().address, link.unplayed.front().length);
                            link.unplayed.pop_front();
                        }
                        continue;
                    }
                    const uint64_t playedBytes = m_sink->consumed(static_cast<uint32_t>(rna->stream)) * sizeof(int16_t);
                    while (!link.playing.empty() && answered < maxEntries && playedBytes > link.returnedBytes)
                    {
                        Chunk &front = link.playing.front();
                        uint32_t piece = static_cast<uint32_t>(std::min<uint64_t>(playedBytes - link.returnedBytes, front.length));
                        if (piece < front.length)
                            piece &= ~(kReturnGranularity - 1u);
                        if (piece == 0u)
                            break;
                        emit(link, front.address, piece);
                        link.returnedBytes += piece;
                        front.address += piece;
                        front.length -= piece;
                        if (front.length == 0u)
                            link.playing.pop_front();
                    }
                }
                return answered;
            }

            // PS2X_DTX_RECLAIM=0 restores the old behaviour (in-flight space of a destroyed renderer is dropped).
            static bool reclaimEnabled()
            {
                static const bool enabled = []
                {
                    const char *value = std::getenv("PS2X_DTX_RECLAIM");
                    return value == nullptr || value[0] != '0';
                }();
                return enabled;
            }

            void resetRnaLocked(Rna &rna, bool returnPending)
            {
                rna.pushedFrames = 0u;
                if (rna.stream >= 0 && m_sink != nullptr)
                    m_sink->reset(static_cast<uint32_t>(rna.stream));
                for (uint32_t c = 0u; c < rna.channels; ++c)
                {
                    if (SjxLink *link = linkForSjuniLocked(rna.sjuni[c]))
                    {
                        // The EE-side joint only regains space the IOP gives back: whatever it had sent and the
                        // renderer never finished with must be returned, or every restart leaks ring space until the
                        // joint has none left and a longer stream never gets going.
                        if (returnPending)
                        {
                            link->reclaim.insert(link->reclaim.end(), link->playing.begin(), link->playing.end());
                            link->reclaim.insert(link->reclaim.end(), link->unplayed.begin(), link->unplayed.end());
                        }
                        link->unplayed.clear();
                        link->playing.clear();
                        link->pushedBytes = 0u;
                        link->returnedBytes = 0u;
                    }
                }
            }

            void dispatchLocked(const RpcRequest &request,
                                const std::array<uint32_t, 16> &send,
                                size_t sendWords,
                                std::array<uint32_t, 16> &reply)
            {
                if (request.function == kFnCreateChannel)
                {
                    // {index, ee buffer, iop buffer, size}. The reply is the IOP-side object, 0 means failure.
                    if (sendWords < 4u || send[0] >= kMaxChannels || send[3] < kBlockHeaderBytes * 2u)
                    {
                        logUnknownLocked(request, "bad channel create");
                        return;
                    }
                    Channel channel;
                    channel.handle = allocateHandleLocked();
                    channel.index = send[0];
                    channel.eeBuffer = send[1];
                    channel.iopBuffer = send[2];
                    channel.size = send[3] & ~3u;
                    m_channels[channel.handle] = channel;
                    reply[0] = channel.handle;
                    return;
                }
                if (request.function == kFnDestroyChannel)
                {
                    if (sendWords >= 1u)
                        m_channels.erase(send[0]);
                    return;
                }
                if (request.function < kUrpcBase || request.function >= kUrpcBase + kUrpcCount)
                {
                    logUnknownLocked(request, "unknown function");
                    return;
                }

                switch (request.function - kUrpcBase)
                {
                case kUrpcSjxCreate:
                    // The EE slot address (send[3]) and id (send[2]) are what the "space returned" entries need.
                    reply[0] = allocateHandleLocked();
                    if (sendWords >= 4u)
                    {
                        SjxLink link;
                        link.slotAddress = send[3];
                        link.id = send[2];
                        link.sjuni = send[1];
                        m_sjx[reply[0]] = std::move(link);
                        m_sjuniToLink[send[1]] = reply[0];
                    }
                    break;
                case kUrpcSjxDestroy:
                    if (sendWords >= 1u)
                    {
                        const auto link = m_sjx.find(send[0]);
                        if (link != m_sjx.end())
                        {
                            m_sjuniToLink.erase(link->second.sjuni);
                            m_sjx.erase(link);
                        }
                    }
                    break;
                case kUrpcRnaCreate:
                {
                    // {channel count, 0, remote SJ handle per channel...}: this renderer plays those joints.
                    reply[0] = allocateHandleLocked();
                    Rna rna;
                    rna.channels = sendWords >= 1u ? std::min<uint32_t>(send[0], kMaxRnaChannels) : 0u;
                    for (uint32_t c = 0u; c < rna.channels && 2u + c < sendWords; ++c)
                        rna.sjuni[c] = send[2u + c];
                    std::array<bool, kPcmStreams> used{};
                    for (const auto &other : m_rna)
                        if (other.second.stream >= 0)
                            used[static_cast<size_t>(other.second.stream)] = true;
                    for (uint32_t stream = 0u; stream < kPcmStreams; ++stream)
                    {
                        if (!used[stream])
                        {
                            rna.stream = static_cast<int>(stream);
                            break;
                        }
                    }
                    m_rna[reply[0]] = rna;
                    break;
                }
                case kUrpcRnaDestroy:
                    if (sendWords >= 1u)
                    {
                        const auto rna = m_rna.find(send[0]);
                        if (rna != m_rna.end())
                        {
                            resetRnaLocked(rna->second, reclaimEnabled());
                            m_rna.erase(rna);
                        }
                    }
                    break;
                case kUrpcSjReset:
                    // The EE emptied a joint (ADXRNA stop): whatever was queued for its renderer is stale.
                    if (sendWords >= 1u)
                        if (Rna *rna = rnaForSjuniLocked(send[0]))
                            resetRnaLocked(*rna, false); // never seen on the wire; the EE resets its own side
                    break;
                case kUrpcSjCreateRingBuf:
                case kUrpcSjCreateMemory:
                case kUrpcSjCreateUniform:
                    reply[0] = allocateHandleLocked();
                    break;
                case kUrpcRnaQueryMode:
                    reply[0] = 0u; // the physical IRX answered 0 (SPU2 core 0, "SPU CORE Number = 0" in its banner)
                    break;
                default:
                    // The remaining urpcs are one-way setters/destructors (3, 0xA, 0xB, 0xD-0x11, 0x23, 0x27-0x29)
                    // or queries the boot never makes; a zero reply is a valid "nothing/false" for every one.
                    break;
                }
            }

            void logUnknownLocked(const RpcRequest &request, const char *what)
            {
                if (m_unknownLogs >= 16u)
                    return;
                ++m_unknownLogs;
                std::ostringstream message;
                message << "[CRI_DTX:HLE] " << what << " fn=0x" << std::hex << request.function << " sendSize=0x"
                        << request.send.size << " recvSize=0x" << request.receive.size;
                m_host.log(LogLevel::Warning, message.str());
            }

            inline static constexpr std::array<uint32_t, 1> kSids{kDtxSid};
            inline static constexpr std::array<std::string_view, 1> kModuleAliases{"cri_adxi"};

            IopHost &m_host;
            PcmSink *m_sink = nullptr;
            mutable std::mutex m_mutex;
            std::unordered_map<uint32_t, Channel> m_channels;
            std::unordered_map<uint32_t, SjxLink> m_sjx;
            std::unordered_map<uint32_t, uint32_t> m_sjuniToLink; // remote SJ handle -> sjx handle
            std::unordered_map<uint32_t, Rna> m_rna;
            uint32_t m_nextHandle = kFirstHandle;
            uint64_t m_rpcCount = 0u;
            uint64_t m_blockCount = 0u;
            uint64_t m_chunksReturned = 0u;
            uint64_t m_framesQueued = 0u;
            uint32_t m_unknownLogs = 0u;
            std::vector<int16_t> m_scratchPcm[kMaxRnaChannels];
            std::vector<int16_t> m_scratchStereo;
        };
    }

    // See CriDtxService::emptyBlockAnswerIsEmpty. 0 when there is no service or any doubt.
    extern "C" int ps2x_cri_dtx_answer_empty(uint32_t eeBuffer)
    {
        CriDtxService *service = g_instance.load(std::memory_order_acquire);
        return service != nullptr && service->emptyBlockAnswerIsEmpty(eeBuffer) ? 1 : 0;
    }

    // See CriDtxService::minQueuedMilliseconds. -1 when no renderer is playing or there is no service.
    extern "C" int ps2x_cri_dtx_min_queued_ms(void)
    {
        CriDtxService *service = g_instance.load(std::memory_order_acquire);
        return service != nullptr ? service->minQueuedMilliseconds() : -1;
    }

    std::unique_ptr<IopService> createCriDtxService(IopHost &host)
    {
        return std::make_unique<CriDtxService>(host);
    }
}
