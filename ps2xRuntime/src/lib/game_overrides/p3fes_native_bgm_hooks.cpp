#include "p3fes_native_bgm_hooks.h"

#include "p3fes_native_bgm.h"
#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"
#include "runtime/ps2_memory.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <atomic>
#include <unordered_map>
#include <utility>
#include <vector>

extern std::atomic<uint32_t> g_ps2EeSampleCurrent; // ps2_runtime.cpp (PS2X_EE_SAMPLE)

namespace p3fes_native_bgm_hooks
{
    namespace
    {
        constexpr uint32_t kBgmActive = 0x007E4430u;
        constexpr uint32_t kBgmFadeActive = 0x007E4434u;
        constexpr uint32_t kBgmCurrentId = 0x007E4438u;
        constexpr uint32_t kBgmQueued = 0x007E443Cu;
        constexpr uint32_t kBgmPreviousId = 0x007E4560u;
        constexpr uint32_t kBgmTransition = 0x007E4444u;
        constexpr uint32_t kBgmHandle = 0x007E4440u;
        constexpr uint32_t kBgmNameTable = 0x005D4014u;
        constexpr uint32_t kMaxBgmIds = 256u;

        constexpr uint32_t kPlayBgm = 0x001099D0u;
        constexpr uint32_t kStopBgm = 0x00108F70u;
        constexpr uint32_t kStopBgmFade = 0x00108FD0u;
        constexpr uint32_t kGetCurrentBgm = 0x00108E50u;
        constexpr uint32_t kGetBgmStatus = 0x001099A0u;

        // These ADX wrappers are called by the BGM state/fade routines and
        // also by SFX. They are intercepted only for the real BGM handle.
        constexpr uint32_t kAdxStop = 0x0054D100u;
        constexpr uint32_t kAdxSetPause = 0x0054D118u;
        constexpr uint32_t kAdxGetPause = 0x0054D130u;
        constexpr uint32_t kAdxGetStatus = 0x0054D148u;
        constexpr uint32_t kAdxSetOutputVolume = 0x0054D1A8u;

        using GuestFunction = PS2Runtime::RecompiledFunction;

        std::unordered_map<uint32_t, GuestFunction> g_originals;
        uint64_t g_nativeStarts = 0u;
        uint64_t g_guestStartFallbacks = 0u;
        uint64_t g_nativeStops = 0u;
        uint64_t g_nativeFades = 0u;
        uint64_t g_nativeVolumeUpdates = 0u;
        uint64_t g_nativePauseUpdates = 0u;

        // All guest state changes happen on the EE worker. Backend playback
        // runs independently, but ownership changes are made only by hooks.
        bool g_nativeOwned = false;
        // Keep routing ADX calls for the BGM handle away from CRI after native
        // EOF or StopFade. Unsupported guest fallback explicitly clears it.
        bool g_nativeRoute = false;
        bool g_nativePaused = false;
        int16_t g_nativeId = -1;
        bool g_nativeVolumeKnown = false;
        float g_nativeVolume = 1.0f;

        bool readGuestU32(const uint8_t *rdram, uint32_t address, uint32_t &value)
        {
            if (!rdram || address > PS2_RAM_SIZE - sizeof(value))
                return false;
            std::memcpy(&value, rdram + address, sizeof(value));
            return true;
        }

        bool writeGuestU32(uint8_t *rdram, uint32_t address, uint32_t value)
        {
            if (!rdram || address > PS2_RAM_SIZE - sizeof(value))
                return false;
            std::memcpy(rdram + address, &value, sizeof(value));
            return true;
        }

        bool writeGuestS16(uint8_t *rdram, uint32_t address, int16_t value)
        {
            if (!rdram || address > PS2_RAM_SIZE - sizeof(value))
                return false;
            std::memcpy(rdram + address, &value, sizeof(value));
            return true;
        }

        int16_t readGuestS16(const uint8_t *rdram, uint32_t address, int16_t fallback)
        {
            int16_t value = fallback;
            if (!rdram || address > PS2_RAM_SIZE - sizeof(value))
                return fallback;
            std::memcpy(&value, rdram + address, sizeof(value));
            return value;
        }

        std::string readGuestString(const uint8_t *rdram, uint32_t address)
        {
            std::string value;
            if (!rdram || address >= PS2_RAM_SIZE)
                return value;
            for (uint32_t i = 0u; i < 128u && address + i < PS2_RAM_SIZE; ++i)
            {
                const char ch = static_cast<char>(rdram[address + i]);
                if (ch == '\0')
                    break;
                if (static_cast<unsigned char>(ch) < 0x20u || static_cast<unsigned char>(ch) > 0x7Eu)
                    return {};
                value.push_back(ch);
            }
            return value;
        }

        std::string bgmSourceName(const uint8_t *rdram, int16_t id)
        {
            if (id < 0 || static_cast<uint32_t>(id) >= kMaxBgmIds)
                return {};

            const uint32_t row = kBgmNameTable + static_cast<uint32_t>(id) * 12u;
            uint32_t nameAddress = 0u;
            if (!readGuestU32(rdram, row, nameAddress))
                return {};
            return readGuestString(rdram, nameAddress);
        }

        std::string nativePathForName(const std::string &sourceName, bool fromCvm)
        {
            const size_t slash = sourceName.find_last_of("/\\");
            std::string stem = sourceName.substr(slash == std::string::npos ? 0u : slash + 1u);
            if (const size_t dot = stem.find_last_of('.'); dot != std::string::npos)
                stem.resize(dot);

            for (char &ch : stem)
            {
                if (ch >= 'a' && ch <= 'z')
                    ch = static_cast<char>(ch - ('a' - 'A'));
                else if (!((ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '_' || ch == '-'))
                    ch = '_';
            }

            if (stem.empty())
                return {};
            // Preferred source: the ADX inside the game's own BGM.CVM, decoded natively. A prepared WAV is the fallback.
#if defined(PLATFORM_VITA)
            if (fromCvm)
                return "ux0:data/p3fes/BGM.CVM|" + stem + ".ADX";
            return "ux0:data/p3fes/native_bgm/" + stem + ".wav";
#else
            if (fromCvm)
                return "BGM.CVM|" + stem + ".ADX";
            return "native_bgm/" + stem + ".wav";
#endif
        }

        void setNativeGuestState(uint8_t *rdram, int16_t id)
        {
            uint32_t wasActive = 0u;
            readGuestU32(rdram, kBgmActive, wasActive);
            const int16_t previous = wasActive ? readGuestS16(rdram, kBgmCurrentId, -1) : -1;

            writeGuestU32(rdram, kBgmFadeActive, 0u);
            writeGuestU32(rdram, kBgmActive, 1u);
            writeGuestS16(rdram, kBgmQueued, 1);
            writeGuestS16(rdram, kBgmPreviousId, previous);
            writeGuestS16(rdram, kBgmCurrentId, id);
            writeGuestS16(rdram, kBgmTransition, 0);
        }

        void clearNativeGuestState(uint8_t *rdram)
        {
            writeGuestU32(rdram, kBgmActive, 0u);
            writeGuestS16(rdram, kBgmQueued, 0);
            writeGuestS16(rdram, kBgmCurrentId, -1);
        }

        // If a track reaches EOF naturally, release native ownership and keep
        // the guest-facing state consistent with the status callers.
        bool nativeIsPlaying(uint8_t *rdram)
        {
            if (!g_nativeOwned)
                return false;
            if (p3fes_native_bgm::playing())
                return true;

            g_nativeOwned = false;
            g_nativePaused = false;
            g_nativeId = -1;
            clearNativeGuestState(rdram);
            return false;
        }

        GuestFunction originalFor(uint32_t address)
        {
            const auto found = g_originals.find(address);
            return found == g_originals.end() ? nullptr : found->second;
        }

        void callOriginal(uint32_t address, uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (GuestFunction original = originalFor(address))
                original(rdram, ctx, runtime);
        }

        void returnToCaller(R5900Context *ctx)
        {
            ctx->pc = GPR_U32(ctx, 31);
        }

        void playBgmHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (!ctx)
                return;

            const int16_t id = static_cast<int16_t>(GPR_U32(ctx, 4));
            const std::string sourceName = bgmSourceName(rdram, id);
            std::fprintf(stderr, "[native-bgm] request id=%d source=%s ra=%08X\n",
                         static_cast<int>(id), sourceName.empty() ? "<unknown>" : sourceName.c_str(),
                         GPR_U32(ctx, 31));

            uint32_t guestActive = 0u;
            readGuestU32(rdram, kBgmActive, guestActive);
            const int16_t guestId = readGuestS16(rdram, kBgmCurrentId, -1);

            // A guest-owned track stays guest-owned until its own Stop call.
            // This avoids abruptly switching audio backends during transitions.
            if (!g_nativeOwned && guestActive != 0u)
            {
                ++g_guestStartFallbacks;
                callOriginal(kPlayBgm, rdram, ctx, runtime);
                return;
            }

            if (g_nativeOwned && guestActive != 0u && guestId == id && nativeIsPlaying(rdram))
            {
                returnToCaller(ctx);
                return;
            }

            std::string path = nativePathForName(sourceName, true);
            if (!path.empty())
            {
                if (g_nativeVolumeKnown)
                    p3fes_native_bgm::setVolume(g_nativeVolume);
            }
            bool nativeStarted = !path.empty() && p3fes_native_bgm::start(path);
            if (!nativeStarted && !path.empty())
            {
                path = nativePathForName(sourceName, false);
                nativeStarted = p3fes_native_bgm::start(path);
            }
            if (nativeStarted)
            {
                g_nativeOwned = true;
                g_nativeRoute = true;
                g_nativePaused = false;
                g_nativeId = id;
                setNativeGuestState(rdram, id);
                ++g_nativeStarts;
                std::fprintf(stderr, "[native-bgm] started id=%d path=%s volume=%.5f\n",
                             static_cast<int>(id), path.c_str(), g_nativeVolume);
                returnToCaller(ctx);
                return;
            }

            std::fprintf(stderr, "[native-bgm] unavailable id=%d path=%s; using guest audio\n",
                         static_cast<int>(id), path.empty() ? "<invalid>" : path.c_str());
            if (g_nativeRoute)
            {
                // A failed replacement must not leave the old native stream
                // playing underneath the guest fallback.
                p3fes_native_bgm::stop();
                g_nativeOwned = false;
                g_nativeRoute = false;
                g_nativePaused = false;
                g_nativeId = -1;
                clearNativeGuestState(rdram);
            }
            ++g_guestStartFallbacks;
            callOriginal(kPlayBgm, rdram, ctx, runtime);
        }

        void stopBgmHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (!ctx)
                return;
            if (g_nativeRoute)
            {
                if (g_nativeOwned)
                    p3fes_native_bgm::stop();
                g_nativeOwned = false;
                g_nativePaused = false;
                g_nativeId = -1;
                clearNativeGuestState(rdram);
                ++g_nativeStops;
                returnToCaller(ctx);
                return;
            }
            callOriginal(kStopBgm, rdram, ctx, runtime);
        }

        void stopBgmFadeHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (!ctx)
                return;
            if (g_nativeRoute)
            {
                // Current mapping assumes the guest fade value is in 60 Hz
                // update ticks; generated callers use values such as 10, 30,
                // 60 and 90. The guest-side +0xA8 consumer/frequency still
                // needs confirmation. Preserve the visible stop state now
                // while the native stream fades asynchronously.
                const int32_t ticks = static_cast<int16_t>(GPR_U32(ctx, 4));
                const float seconds = std::max(0.0f, static_cast<float>(ticks) / 60.0f);
                if (g_nativeOwned)
                    p3fes_native_bgm::fadeOut(seconds);
                clearNativeGuestState(rdram);
                ++g_nativeFades;
                returnToCaller(ctx);
                return;
            }
            callOriginal(kStopBgmFade, rdram, ctx, runtime);
        }

        void getCurrentBgmHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (!ctx)
                return;
            if (g_nativeRoute)
            {
                const bool playing = nativeIsPlaying(rdram);
                uint32_t active = 0u;
                readGuestU32(rdram, kBgmActive, active);
                SET_GPR_S32(ctx, 2, playing && active ? g_nativeId : -1);
                returnToCaller(ctx);
                return;
            }
            callOriginal(kGetCurrentBgm, rdram, ctx, runtime);
        }

        void getBgmStatusHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (!ctx)
                return;
            if (g_nativeRoute)
            {
                const bool playing = nativeIsPlaying(rdram);
                uint32_t active = 0u;
                readGuestU32(rdram, kBgmActive, active);
                SET_GPR_S32(ctx, 2, playing && active ? g_nativeId : -1);
                returnToCaller(ctx);
                return;
            }
            callOriginal(kGetBgmStatus, rdram, ctx, runtime);
        }

        bool isNativeBgmHandle(const uint8_t *rdram, const R5900Context *ctx)
        {
            uint32_t handle = 0u;
            return g_nativeRoute && ctx && readGuestU32(rdram, kBgmHandle, handle) &&
                   handle != 0u && GPR_U32(ctx, 4) == handle;
        }

        void adxStopHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (!ctx)
                return;
            if (isNativeBgmHandle(rdram, ctx))
            {
                if (g_nativeOwned)
                    p3fes_native_bgm::stop();
                g_nativeOwned = false;
                g_nativePaused = false;
                g_nativeId = -1;
                clearNativeGuestState(rdram);
                ++g_nativeStops;
                returnToCaller(ctx);
                return;
            }
            callOriginal(kAdxStop, rdram, ctx, runtime);
        }

        void adxSetPauseHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (!ctx)
                return;
            if (isNativeBgmHandle(rdram, ctx))
            {
                g_nativePaused = GPR_U32(ctx, 5) != 0u;
                if (g_nativeOwned)
                    p3fes_native_bgm::pause(g_nativePaused);
                ++g_nativePauseUpdates;
                returnToCaller(ctx);
                return;
            }
            callOriginal(kAdxSetPause, rdram, ctx, runtime);
        }

        void adxGetPauseHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (!ctx)
                return;
            if (isNativeBgmHandle(rdram, ctx))
            {
                SET_GPR_S32(ctx, 2, g_nativePaused ? 1 : 0);
                returnToCaller(ctx);
                return;
            }
            callOriginal(kAdxGetPause, rdram, ctx, runtime);
        }

        void adxGetStatusHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (!ctx)
                return;
            if (isNativeBgmHandle(rdram, ctx))
            {
                // ACSSND status 3 is the terminal/stopped state checked by
                // H_Snd_00109180; 1 is the active state.
                SET_GPR_S32(ctx, 2, nativeIsPlaying(rdram) ? 1 : 3);
                returnToCaller(ctx);
                return;
            }
            callOriginal(kAdxGetStatus, rdram, ctx, runtime);
        }

        void adxSetOutputVolumeHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (!ctx)
                return;
            uint32_t bgmHandle = 0u;
            const bool isBgmHandle = readGuestU32(rdram, kBgmHandle, bgmHandle) &&
                                     bgmHandle != 0u && GPR_U32(ctx, 4) == bgmHandle;
            if (isBgmHandle)
            {
                // ACSSND output volume is in hundredths of a decibel (mB).
                const float millibels = static_cast<float>(GPR_S32(ctx, 5));
                const float linear = std::clamp(std::pow(10.0f, millibels / 2000.0f), 0.0f, 1.0f);
                g_nativeVolume = linear;
                g_nativeVolumeKnown = true;
                if (g_nativeRoute)
                {
                    p3fes_native_bgm::setVolume(linear);
                // ACSSND_SetOutVol stores the requested mB in handle+0xBC
                // before submitting its driver command. Preserve that public
                // context state without sending another IOP audio command.
                const uint32_t handle = GPR_U32(ctx, 4);
                if (handle <= PS2_RAM_SIZE - 0xC0u)
                    writeGuestU32(rdram, handle + 0xBCu, GPR_U32(ctx, 5));
                    ++g_nativeVolumeUpdates;
                    returnToCaller(ctx);
                    return;
                }
            }
            callOriginal(kAdxSetOutputVolume, rdram, ctx, runtime);
        }

        // P3FES_ADX_DIAG=1: log-only wrappers on the guest ADX entry points that start a voice / SFX stream, so a run
        // shows which ADX / AFS file the game asks for and when (voice investigation). They call the original
        // unchanged. Nothing is installed without the switch.
        uint32_t g_diagLines = 0u;

        template <uint32_t Address>
        void adxDiagHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (!ctx)
                return;
            if (g_diagLines < 4000u)
            {
                ++g_diagLines;
                char args[256];
                int n = std::snprintf(args, sizeof(args), "a0=%08X a1=%08X a2=%08X a3=%08X", GPR_U32(ctx, 4),
                                      GPR_U32(ctx, 5), GPR_U32(ctx, 6), GPR_U32(ctx, 7));
                std::string strings;
                for (uint32_t r = 4u; r <= 7u; ++r)
                {
                    const uint32_t v = GPR_U32(ctx, r);
                    if (v >= 0x00100000u && v < PS2_RAM_SIZE)
                    {
                        const std::string text = readGuestString(rdram, v);
                        if (text.size() >= 3u)
                            strings += " a" + std::to_string(r - 4u) + "=\"" + text + "\"";
                    }
                }
                (void)n;
                std::fprintf(stderr, "[adx-diag] %08X %s%s ra=%08X\n", Address, args, strings.c_str(), GPR_U32(ctx, 31));
            }
            callOriginal(Address, rdram, ctx, runtime);
        }

        struct DiagSpec
        {
            uint32_t address;
            GuestFunction wrapper;
        };

        constexpr DiagSpec kDiagHooks[] = {
            {0x00534010u, &adxDiagHook<0x00534010u>}, // ACSSND_Start
            {0x00534C98u, &adxDiagHook<0x00534C98u>}, // ACSSVR_CreatSnd
            {0x0053F458u, &adxDiagHook<0x0053F458u>}, // adxt_StartAfsLp
            {0x0053F358u, &adxDiagHook<0x0053F358u>}, // adxt_StartFnameRangeLp
            {0x0053F178u, &adxDiagHook<0x0053F178u>}, // adxt_StartSeamless
            {0x00548520u, &adxDiagHook<0x00548520u>}, // adxt_StartSj
            {0x0053CCC0u, &adxDiagHook<0x0053CCC0u>}, // adxf_OpenAfs
            {0x0053C958u, &adxDiagHook<0x0053C958u>}, // adxf_Open
            {0x0053BC38u, &adxDiagHook<0x0053BC38u>}, // adxf_LoadPtNwEx
            {0x0053BD10u, &adxDiagHook<0x0053BD10u>}, // adxf_LoadPtFromAfsNwEx
        };


        // ---- Native ADX ADPCM decoder (P3FES_NATIVE_ADX_DECODE) ------------------------------------------------------
        // The guest decodes every non-BGM ADX stream (voices, event sounds, memory-played loops) on the EE:
        // ADXPD_ExecHndl (0x54CE90) calls ADX_DecodeMono4 (0x53A410) or, for stereo, ADX_DecodeSte4 (0x53AD00, which
        // dispatches on the byte-pair flag at 0x784948 to AsSte 0x53A9B8 = two planar outputs, or AsMono 0x53A5F0).
        // Both are the standard CRI fixed-coefficient ADPCM: 18-byte blocks (BE16 scale word, 16 bytes = 32 nibbles,
        // high nibble first), s = (c1*s1 + c2*s2) >> 12 + nibble*scale clipped to int16, with the scale word XORed
        // with an LCG key state (kept at ADXPD+0x34: state = (state*mult + add) & 0x7FFF, one step per block that
        // passes the 0x8000 end-marker test) and +1. The memory side effects reproduced exactly:
        //   Mono(a0 src, a1 n blocks, a2 out, a3 hist*, t0 c1, t1 c2, t2 key*, t3 mult, [sp] add) -> n (or the index
        //     of the first end-marker block; history is stored only when all n blocks decode),
        //   Ste (a0 src, a1 n = 2 * block pairs, a2 out0, a3 hist0*, t0 out1, t1 hist1*, t2 c1, t3 c2, [sp] key*,
        //     [sp+8] mult, [sp+16] add) -> n (or 2*pair index on an end marker; a channel-1 marker still leaves the
        //     channel-0 key step done).
        // Anything unusual (non-RAM pointers, overlapping buffers, the AsMono flag, an unexpected nibble table)
        // runs the original guest function.
        enum class AdxDecMode : uint8_t { Off, On, Verify };
        AdxDecMode g_adxDecMode = AdxDecMode::Off;
        bool g_adxDecParsed = false;
        GuestFunction g_adxDecOrigMono = nullptr;
        GuestFunction g_adxDecOrigSte = nullptr;
        bool g_adxDecCharge = true;
        bool g_adxDecTableChecked = false;
        bool g_adxDecTableOk = false;

        constexpr uint32_t kAdxDecMono = 0x0053A410u;
        constexpr uint32_t kAdxDecSte = 0x0053AD00u;
        constexpr uint32_t kAdxDecNibbleTable = 0x007C1A40u;
        constexpr uint32_t kAdxDecAsMonoFlag = 0x00784948u;
        constexpr uint32_t kAdxDecMaxBlocks = 4096u;

        struct AdxDecStats
        {
            uint64_t calls = 0u, blocks = 0u, aborts = 0u, fallbacks = 0u, monoCalls = 0u;
            uint64_t fbFlag = 0u, fbSize = 0u, fbResolve = 0u, unwound = 0u;
            uint64_t verified = 0u, verifyBad = 0u, verifyRegBad = 0u, fuzzed = 0u, fuzzBad = 0u, fuzzMarker = 0u, fuzzMono = 0u;
            uint64_t winCalls = 0u, winBlocks = 0u;
            struct Obj { uint32_t obj = 0u; uint64_t blocks = 0u; };
            Obj objs[16];
            std::chrono::steady_clock::time_point winStart{};
            uint32_t tick = 0u;
        } g_adxDecStats;

        inline uint8_t *adxDecPtr(uint8_t *rdram, uint32_t addr, uint32_t len)
        {
            if ((addr & 0x5E000000u) != 0u)
                return nullptr;
            const uint32_t off = addr & PS2_RAM_MASK;
            if (off + len > PS2_RAM_SIZE || off + len < off)
                return nullptr;
            return rdram + off;
        }

        inline bool adxDecOverlap(uint32_t a, uint32_t alen, uint32_t b, uint32_t blen)
        {
            const uint32_t ao = a & PS2_RAM_MASK, bo = b & PS2_RAM_MASK;
            return ao < bo + blen && bo < ao + alen;
        }

        inline int32_t adxClip16(int32_t v)
        {
            return v > 32767 ? 32767 : (v < -32768 ? -32768 : v);
        }

        // One channel, one block: 32 samples written at out[0], out[stride], ...
        inline void adxDecBlock(const uint8_t *nib, uint32_t scale, int32_t c1, int32_t c2, int32_t &p1, int32_t &p2,
                                int16_t *out)
        {
            for (uint32_t k = 0u; k < 16u; ++k)
            {
                const uint32_t byte = nib[k];
                const int32_t hi = static_cast<int32_t>((byte >> 4) ^ 8u) - 8;
                const int32_t lo = static_cast<int32_t>((byte & 15u) ^ 8u) - 8;
                int32_t v = adxClip16(static_cast<int32_t>(static_cast<uint32_t>(hi) * scale) +
                                      (static_cast<int32_t>(static_cast<uint32_t>(c1) * static_cast<uint32_t>(p1) +
                                                            static_cast<uint32_t>(c2) * static_cast<uint32_t>(p2)) >> 12));
                p2 = p1;
                p1 = v;
                out[2u * k] = static_cast<int16_t>(v);
                v = adxClip16(static_cast<int32_t>(static_cast<uint32_t>(lo) * scale) +
                              (static_cast<int32_t>(static_cast<uint32_t>(c1) * static_cast<uint32_t>(p1) +
                                                    static_cast<uint32_t>(c2) * static_cast<uint32_t>(p2)) >> 12));
                p2 = p1;
                p1 = v;
                out[2u * k + 1u] = static_cast<int16_t>(v);
            }
        }

        inline int32_t adxBe16s(const uint8_t *p)
        {
            return static_cast<int16_t>(static_cast<uint16_t>((p[0] << 8) | p[1]));
        }

        // Returns the guest return value. hist/key are guest-endian (little) int16/uint16 in host memory.
        int32_t adxDecodeMono(const uint8_t *src, int32_t n, int16_t *out, int16_t *hist, int32_t c1, int32_t c2,
                              uint16_t *key, int32_t mult, int32_t add)
        {
            int32_t p1 = hist[0], p2 = hist[1];
            for (int32_t i = 0; i < n; ++i)
            {
                const int32_t hdr = adxBe16s(src);
                if (hdr & 0x8000)
                    return i;
                const uint32_t st = *key;
                *key = static_cast<uint16_t>((st * static_cast<uint32_t>(mult) + static_cast<uint32_t>(add)) & 0x7FFFu);
                const uint32_t scale = ((static_cast<uint32_t>(hdr) ^ st) & 0x1FFFu) + 1u;
                adxDecBlock(src + 2, scale, c1, c2, p1, p2, out);
                src += 18;
                out += 32;
            }
            hist[1] = static_cast<int16_t>(p2);
            hist[0] = static_cast<int16_t>(p1);
            return n;
        }

        int32_t adxDecodeSte(const uint8_t *src, int32_t n, int16_t *out0, int16_t *out1, int16_t *hist0, int16_t *hist1,
                             int32_t c1, int32_t c2, uint16_t *key, int32_t mult, int32_t add)
        {
            int32_t a1 = hist0[0], a2 = hist0[1];
            int32_t b1 = hist1[0], b2 = hist1[1];
            const int32_t pairs = n / 2;
            for (int32_t i = 0; i < pairs; ++i)
            {
                const int32_t hdr0 = adxBe16s(src);
                if (hdr0 & 0x8000)
                    return i * 2;
                uint32_t st = *key;
                const uint32_t st1 = (st * static_cast<uint32_t>(mult) + static_cast<uint32_t>(add)) & 0x7FFFu;
                *key = static_cast<uint16_t>(st1);
                const uint32_t scale0 = ((static_cast<uint32_t>(hdr0) ^ st) & 0x1FFFu) + 1u;
                const int32_t hdr1 = adxBe16s(src + 18);
                if (hdr1 & 0x8000)
                    return i * 2;
                const uint32_t st2 = (st1 * static_cast<uint32_t>(mult) + static_cast<uint32_t>(add)) & 0x7FFFu;
                *key = static_cast<uint16_t>(st2);
                const uint32_t scale1 = ((static_cast<uint32_t>(hdr1) ^ st1) & 0x1FFFu) + 1u;
                adxDecBlock(src + 2, scale0, c1, c2, a1, a2, out0);
                adxDecBlock(src + 20, scale1, c1, c2, b1, b2, out1);
                src += 36;
                out0 += 32;
                out1 += 32;
            }
            hist0[1] = static_cast<int16_t>(a2);
            hist0[0] = static_cast<int16_t>(a1);
            hist1[1] = static_cast<int16_t>(b2);
            hist1[0] = static_cast<int16_t>(b1);
            return n;
        }

        // Decoded call description (guest addresses) so verify can snapshot and compare the written ranges.
        struct AdxDecCall
        {
            bool ste = false;
            uint32_t src = 0u, out0 = 0u, out1 = 0u, hist0 = 0u, hist1 = 0u, keyPtr = 0u;
            int32_t n = 0, c1 = 0, c2 = 0, mult = 0, add = 0;
            uint32_t outBytes = 0u; // per output channel
            uint32_t srcBytes = 0u;
        };

        bool adxDecParse(uint8_t *rdram, R5900Context *ctx, bool ste, AdxDecCall &c)
        {
            const uint32_t sp = GPR_U32(ctx, 29);
            auto stackWord = [&](uint32_t off, uint32_t &v) { return readGuestU32(rdram, (sp + off) & PS2_RAM_MASK, v); };
            c.ste = ste;
            c.src = GPR_U32(ctx, 4);
            c.n = static_cast<int32_t>(GPR_U32(ctx, 5));
            c.out0 = GPR_U32(ctx, 6);
            c.hist0 = GPR_U32(ctx, 7);
            uint32_t w = 0u;
            if (ste)
            {
                c.out1 = GPR_U32(ctx, 8);
                c.hist1 = GPR_U32(ctx, 9);
                c.c1 = static_cast<int16_t>(GPR_U32(ctx, 10));
                c.c2 = static_cast<int16_t>(GPR_U32(ctx, 11));
                if (!stackWord(0u, c.keyPtr))
                    return false;
                if (!stackWord(8u, w))
                    return false;
                c.mult = static_cast<int16_t>(w);
                if (!stackWord(16u, w))
                    return false;
                c.add = static_cast<int16_t>(w);
                uint32_t flag = 0u;
                if (!readGuestU32(rdram, kAdxDecAsMonoFlag, flag) || flag != 0u)
                {
                    ++g_adxDecStats.fbFlag;
                    return false;
                }
            }
            else
            {
                c.c1 = static_cast<int16_t>(GPR_U32(ctx, 8));
                c.c2 = static_cast<int16_t>(GPR_U32(ctx, 9));
                c.keyPtr = GPR_U32(ctx, 10);
                c.mult = static_cast<int16_t>(GPR_U32(ctx, 11));
                if (!stackWord(0u, w))
                    return false;
                c.add = static_cast<int16_t>(w);
            }
            if (c.n <= 0 || static_cast<uint32_t>(c.n) > kAdxDecMaxBlocks)
            {
                ++g_adxDecStats.fbSize;
                return false;
            }
            const uint32_t blocks = static_cast<uint32_t>(ste ? c.n / 2 : c.n);
            c.srcBytes = blocks * (ste ? 36u : 18u);
            c.outBytes = blocks * 64u;
            return true;
        }

        void adxDecCheckTable(uint8_t *rdram)
        {
            g_adxDecTableChecked = true;
            g_adxDecTableOk = true;
            for (uint32_t i = 0u; i < 16u; ++i)
            {
                uint32_t w = 0u;
                const int32_t expect = static_cast<int32_t>(i ^ 8u) - 8;
                if (!readGuestU32(rdram, kAdxDecNibbleTable + i * 4u, w) || static_cast<int32_t>(w) != expect)
                    g_adxDecTableOk = false;
            }
            std::fprintf(stderr, "[adx-decode] nibble table %s\n", g_adxDecTableOk ? "matches the signed-nibble map" : "DIFFERS: native decode disabled");
        }

        // Runs the native decoder on host pointers; null when the call must go to the original.
        struct AdxDecPtrs
        {
            const uint8_t *src; int16_t *out0, *out1, *hist0, *hist1; uint16_t *key;
        };

        bool adxDecResolve(uint8_t *rdram, const AdxDecCall &c, AdxDecPtrs &p)
        {
            p.src = adxDecPtr(rdram, c.src, c.srcBytes);
            p.out0 = reinterpret_cast<int16_t *>(adxDecPtr(rdram, c.out0, c.outBytes));
            p.hist0 = reinterpret_cast<int16_t *>(adxDecPtr(rdram, c.hist0, 4u));
            p.key = reinterpret_cast<uint16_t *>(adxDecPtr(rdram, c.keyPtr, 2u));
            p.out1 = p.hist1 = nullptr;
            if (!p.src || !p.out0 || !p.hist0 || !p.key)
                return false;
            if ((c.out0 | c.hist0 | c.keyPtr) & 1u)
                return false;
            if (c.ste)
            {
                p.out1 = reinterpret_cast<int16_t *>(adxDecPtr(rdram, c.out1, c.outBytes));
                p.hist1 = reinterpret_cast<int16_t *>(adxDecPtr(rdram, c.hist1, 4u));
                if (!p.out1 || !p.hist1 || ((c.out1 | c.hist1) & 1u))
                    return false;
            }
            // No buffer may alias another: the guest interleaves reads and writes, this does not.
            struct R { uint32_t a, len; } r[7];
            uint32_t cnt = 0u;
            r[cnt++] = {c.src, c.srcBytes};
            r[cnt++] = {c.out0, c.outBytes};
            r[cnt++] = {c.hist0, 4u};
            r[cnt++] = {c.keyPtr, 2u};
            if (c.ste)
            {
                r[cnt++] = {c.out1, c.outBytes};
                r[cnt++] = {c.hist1, 4u};
            }
            for (uint32_t i = 0u; i < cnt; ++i)
                for (uint32_t j = i + 1u; j < cnt; ++j)
                    if (adxDecOverlap(r[i].a, r[i].len, r[j].a, r[j].len))
                        return false;
            return true;
        }

        int32_t adxDecRun(const AdxDecCall &c, const AdxDecPtrs &p)
        {
            if (c.ste)
                return adxDecodeSte(p.src, c.n, p.out0, p.out1, p.hist0, p.hist1, c.c1, c.c2, p.key, c.mult, c.add);
            return adxDecodeMono(p.src, c.n, p.out0, p.hist0, c.c1, c.c2, p.key, c.mult, c.add);
        }

        void adxDecWindow(const AdxDecCall &c)
        {
            AdxDecStats &s = g_adxDecStats;
            const uint32_t obj = c.hist0 - 0x28u;
            AdxDecStats::Obj *slot = nullptr;
            for (auto &o : s.objs)
            {
                if (o.obj == obj) { slot = &o; break; }
                if (!slot && o.obj == 0u) slot = &o;
            }
            if (slot)
            {
                slot->obj = obj;
                slot->blocks += static_cast<uint64_t>(c.n);
            }
            ++s.tick;
            const auto now = std::chrono::steady_clock::now();
            if (s.winStart.time_since_epoch().count() == 0)
            {
                s.winStart = now;
                return;
            }
            const double sec = std::chrono::duration<double>(now - s.winStart).count();
            if (sec < 5.0)
                return;
            std::string objs;
            char buf[96];
            for (auto &o : s.objs)
            {
                if (o.obj != 0u && o.blocks != 0u)
                {
                    std::snprintf(buf, sizeof(buf), " obj=%X:%.0f", o.obj, static_cast<double>(o.blocks) / sec);
                    objs += buf;
                }
                o.blocks = 0u;
            }
            std::fprintf(stderr,
                         "[adx-decode] window %.1fs calls=%llu blocks=%llu (%.0f/s; a real-time 44.1 kHz stereo stream needs 2756/s) aborts=%llu fallbacks=%llu (flag=%llu size=%llu resolve=%llu) mono=%llu verify ok=%llu bad=%llu regbad=%llu fuzz ok=%llu bad=%llu marker=%llu mono=%llu | blocks/s per obj:%s\n",
                         sec, static_cast<unsigned long long>(s.winCalls), static_cast<unsigned long long>(s.winBlocks),
                         static_cast<double>(s.winBlocks) / sec, static_cast<unsigned long long>(s.aborts),
                         static_cast<unsigned long long>(s.fallbacks), static_cast<unsigned long long>(s.fbFlag),
                         static_cast<unsigned long long>(s.fbSize), static_cast<unsigned long long>(s.fbResolve),
                         static_cast<unsigned long long>(s.monoCalls),
                         static_cast<unsigned long long>(s.verified), static_cast<unsigned long long>(s.verifyBad),
                         static_cast<unsigned long long>(s.verifyRegBad), static_cast<unsigned long long>(s.fuzzed - s.fuzzBad),
                         static_cast<unsigned long long>(s.fuzzBad), static_cast<unsigned long long>(s.fuzzMarker), static_cast<unsigned long long>(s.fuzzMono), objs.c_str());
            s.winCalls = s.winBlocks = 0u;
            s.winStart = now;
        }

        // Runs the native decoder and the original on the same RAM / registers and compares everything the function
        // writes plus v0 and the callee-saved registers. Leaves the original's results in place. fuzz: counted apart.
        bool adxDecCompare(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, const AdxDecCall &c, const AdxDecPtrs &p,
                           GuestFunction original, bool fuzz)
        {
            AdxDecStats &s = g_adxDecStats;
            // Snapshot every range the function may write.
            std::vector<uint8_t> before0(reinterpret_cast<uint8_t *>(p.out0), reinterpret_cast<uint8_t *>(p.out0) + c.outBytes);
            std::vector<uint8_t> before1;
            if (c.ste)
                before1.assign(reinterpret_cast<uint8_t *>(p.out1), reinterpret_cast<uint8_t *>(p.out1) + c.outBytes);
            uint8_t h0[4], h1[4] = {}, k[2];
            std::memcpy(h0, p.hist0, 4);
            if (c.ste)
                std::memcpy(h1, p.hist1, 4);
            std::memcpy(k, p.key, 2);
            const R5900Context saved = *ctx;
            const R5900Context *savedPtr = &saved;

            const int32_t nativeRet = adxDecRun(c, p);
            std::vector<uint8_t> nat0(reinterpret_cast<uint8_t *>(p.out0), reinterpret_cast<uint8_t *>(p.out0) + c.outBytes);
            std::vector<uint8_t> nat1;
            if (c.ste)
                nat1.assign(reinterpret_cast<uint8_t *>(p.out1), reinterpret_cast<uint8_t *>(p.out1) + c.outBytes);
            uint8_t nh0[4], nh1[4] = {}, nk[2];
            std::memcpy(nh0, p.hist0, 4);
            if (c.ste)
                std::memcpy(nh1, p.hist1, 4);
            std::memcpy(nk, p.key, 2);

            std::memcpy(p.out0, before0.data(), c.outBytes);
            if (c.ste)
                std::memcpy(p.out1, before1.data(), c.outBytes);
            std::memcpy(p.hist0, h0, 4);
            if (c.ste)
                std::memcpy(p.hist1, h1, 4);
            std::memcpy(p.key, k, 2);
            *ctx = saved;
            original(rdram, ctx, runtime);
            // The guest decoder yields at EE checkpoints (back edges); finish it by re-entering at the resume PC.
            for (uint32_t guard = 0u; ctx->pc != GPR_U32(savedPtr, 31) && guard < 256u; ++guard)
            {
                GuestFunction resume = runtime->lookupFunction(ctx->pc);
                if (!resume)
                    break;
                resume(rdram, ctx, runtime);
            }

            if (fuzz)
                ++s.fuzzed;
            else
                ++s.verified;
            bool bad = false;
            if (ctx->pc != GPR_U32(savedPtr, 31) || static_cast<int32_t>(GPR_U32(ctx, 2)) != nativeRet)
                bad = true;
            if (std::memcmp(nat0.data(), p.out0, c.outBytes) != 0 || std::memcmp(nh0, p.hist0, 4) != 0 ||
                std::memcmp(nk, p.key, 2) != 0)
                bad = true;
            if (c.ste && (std::memcmp(nat1.data(), p.out1, c.outBytes) != 0 || std::memcmp(nh1, p.hist1, 4) != 0))
                bad = true;
            bool regBad = false;
            static const int kSaved[] = {16, 17, 18, 19, 20, 21, 22, 23, 28, 29, 30, 31};
            for (int reg : kSaved)
                regBad |= GPR_U32(ctx, reg) != GPR_U32(savedPtr, reg);
            if (regBad)
                ++s.verifyRegBad;
            if (bad)
            {
                ++(fuzz ? s.fuzzBad : s.verifyBad);
                if (s.verifyBad + s.fuzzBad <= 8u)
                    std::fprintf(stderr, "[adx-decode] MISMATCH%s ste=%u n=%d native ret=%d guest ret=%d pc=%08X c1=%d c2=%d mult=%d add=%d\n",
                                 fuzz ? " (fuzz)" : "", c.ste ? 1u : 0u, c.n, nativeRet, static_cast<int>(GPR_U32(ctx, 2)), ctx->pc,
                                 c.c1, c.c2, c.mult, c.add);
            }
            return bad;
        }

        // Verify-only synthetic round: random coefficients / history / key state / LCG constants and an end marker
        // planted in a random block header, run through both decoders, then every byte touched is put back so the game
        // continues with the real call (done by the caller afterwards). This reaches the paths real streams rarely do
        // (end marker abort, encrypted key, clipping).
        void adxDecFuzzRound(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, const AdxDecCall &c0, const AdxDecPtrs &p,
                             GuestFunction original)
        {
            static uint64_t rng = 0x9E3779B97F4A7C15ull;
            auto rnd = [&]() {
                rng ^= rng << 13;
                rng ^= rng >> 7;
                rng ^= rng << 17;
                return rng;
            };
            AdxDecStats &s = g_adxDecStats;
            AdxDecCall c = c0;
            // Real mono calls are rare: half of the rounds of a stereo call run the mono decoder (original and native)
            // over the same buffers with mono arguments.
            const bool asMono = c0.ste && (rnd() & 1u) != 0u && c0.n >= 2;
            if (asMono)
            {
                c.ste = false;
                c.n = c0.n / 2;
                c.srcBytes = static_cast<uint32_t>(c.n) * 18u;
                c.outBytes = static_cast<uint32_t>(c.n) * 64u;
                original = g_adxDecOrigMono;
            }
            const uint32_t sp = GPR_U32(ctx, 29) & PS2_RAM_MASK;
            std::vector<uint8_t> save0(reinterpret_cast<uint8_t *>(p.out0), reinterpret_cast<uint8_t *>(p.out0) + c.outBytes);
            std::vector<uint8_t> save1;
            if (c.ste)
                save1.assign(reinterpret_cast<uint8_t *>(p.out1), reinterpret_cast<uint8_t *>(p.out1) + c.outBytes);
            uint8_t h0[4], h1[4] = {}, k[2], stackSave[24];
            std::memcpy(h0, p.hist0, 4);
            if (c.ste)
                std::memcpy(h1, p.hist1, 4);
            std::memcpy(k, p.key, 2);
            std::memcpy(stackSave, rdram + sp, sizeof(stackSave));
            const R5900Context saved = *ctx;

            const uint32_t blockBytes = c.ste ? 36u : 18u;
            const uint32_t units = static_cast<uint32_t>(c.ste ? c.n / 2 : c.n);
            const uint32_t pick = static_cast<uint32_t>(rnd() % (units + 2u)); // >= units: no end marker
            uint8_t *marker = nullptr;
            uint8_t markerSave = 0u;
            if (pick < units)
            {
                const uint32_t off = pick * blockBytes + ((c.ste && (rnd() & 1u)) ? 18u : 0u);
                marker = const_cast<uint8_t *>(p.src) + off;
                markerSave = *marker;
                *marker = static_cast<uint8_t>(*marker | 0x80u);
            }
            const bool plain = (rnd() & 3u) != 0u; // 3 in 4: unencrypted-looking (mult = add = 0, state 0) like the real streams
            c.c1 = static_cast<int16_t>(rnd());
            c.c2 = static_cast<int16_t>(rnd());
            c.mult = plain ? 0 : static_cast<int16_t>(rnd());
            c.add = plain ? 0 : static_cast<int16_t>(rnd());
            const uint16_t keyInit = plain ? 0u : static_cast<uint16_t>(rnd() & 0x7FFFu);
            std::memcpy(p.key, &keyInit, 2);
            const int16_t big[4] = {static_cast<int16_t>(rnd()), static_cast<int16_t>(rnd()), static_cast<int16_t>(rnd()),
                                    static_cast<int16_t>(rnd())};
            std::memcpy(p.hist0, big, 4);
            if (c.ste)
                std::memcpy(p.hist1, big + 2, 4);
            if (asMono)
                SET_GPR_S32(ctx, 5, c.n);
            if (c.ste)
            {
                SET_GPR_S32(ctx, 10, c.c1);
                SET_GPR_S32(ctx, 11, c.c2);
                const uint32_t mult = static_cast<uint32_t>(c.mult), add = static_cast<uint32_t>(c.add);
                std::memcpy(rdram + sp + 8, &mult, 4);
                std::memcpy(rdram + sp + 16, &add, 4);
            }
            else
            {
                SET_GPR_S32(ctx, 8, c.c1);
                SET_GPR_S32(ctx, 9, c.c2);
                SET_GPR_S32(ctx, 10, c.keyPtr);
                SET_GPR_S32(ctx, 11, c.mult);
                const uint32_t add = static_cast<uint32_t>(c.add);
                std::memcpy(rdram + sp, &add, 4);
            }
            const bool bad = adxDecCompare(rdram, ctx, runtime, c, p, original, true);
            (void)bad;
            if (asMono)
                ++s.fuzzMono;
            if (marker)
            {
                *marker = markerSave;
                ++s.fuzzMarker;
            }
            std::memcpy(p.out0, save0.data(), c.outBytes);
            if (c.ste)
                std::memcpy(p.out1, save1.data(), c.outBytes);
            std::memcpy(p.hist0, h0, 4);
            if (c.ste)
                std::memcpy(p.hist1, h1, 4);
            std::memcpy(p.key, k, 2);
            std::memcpy(rdram + sp, stackSave, sizeof(stackSave));
            *ctx = saved;
        }

        void adxDecVerify(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, const AdxDecCall &c, const AdxDecPtrs &p,
                          GuestFunction original)
        {
            static const bool fuzzOn = [] { const char *v = std::getenv("P3FES_NATIVE_ADX_DECODE_FUZZ"); return !(v && *v == '0'); }();
            if (fuzzOn)
            {
                // two synthetic rounds per real call while the real ones are few, then one in four
                const uint32_t rounds = g_adxDecStats.verified < 400u ? 2u : ((g_adxDecStats.verified & 3u) == 0u ? 1u : 0u);
                for (uint32_t i = 0u; i < rounds; ++i)
                    adxDecFuzzRound(rdram, ctx, runtime, c, p, original);
            }
            adxDecCompare(rdram, ctx, runtime, c, p, original, false);
        }

        // The original charges 32 cycles per loop back edge (16 byte iterations plus the block loop per block pair /
        // block) and 8 for the Ste4 -> AsSte tail jump. The emulated EE clock is what paces the game (a frame that
        // charges more than a field runs at 30 fps, see EeScheduler::checkpointDue), so the same total is charged.
        // eeTryChargeCall refuses charges above the local budget (1024), these are several thousand cycles, so the
        // real accounting path is used. Its "scheduler wanted a visit" answer is dropped: the request is sticky (the
        // pending flags / slice state are re-evaluated at the caller's next checkpoint) and the native path cannot
        // yield mid-decode.
        void adxDecChargeCycles(PS2Runtime *runtime, uint32_t cycles)
        {
            if (cycles != 0u)
                (void)runtime->eeCheckpointDue(cycles);
        }

        template <bool Ste>
        void adxDecodeHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            GuestFunction original = Ste ? g_adxDecOrigSte : g_adxDecOrigMono;
            if (!ctx)
                return;
            AdxDecStats &s = g_adxDecStats;
            if (!g_adxDecTableChecked)
                adxDecCheckTable(rdram);
            AdxDecCall c;
            AdxDecPtrs p{};
            if (!g_adxDecTableOk || !adxDecParse(rdram, ctx, Ste, c) || !adxDecResolve(rdram, c, p))
            {
                if (g_adxDecTableOk && c.srcBytes != 0u)
                    ++s.fbResolve;
                ++s.fallbacks;
                original(rdram, ctx, runtime);
                return;
            }
            ++s.calls;
            ++s.winCalls;
            s.winBlocks += static_cast<uint64_t>(c.n);
            s.blocks += static_cast<uint64_t>(c.n);
            if (!Ste)
                ++s.monoCalls;
            adxDecWindow(c);
            if (g_adxDecMode == AdxDecMode::Verify)
            {
                adxDecVerify(rdram, ctx, runtime, c, p, original);
                return;
            }
            const int32_t ret = adxDecRun(c, p);
            if (ret != c.n)
                ++s.aborts;
            if (g_adxDecCharge)
            {
                // frames processed (an end marker stops early): pairs for stereo, blocks for mono
                const uint32_t units = Ste ? static_cast<uint32_t>(ret) / 2u + (ret != c.n ? 1u : 0u) : static_cast<uint32_t>(ret) + (ret != c.n ? 1u : 0u);
                adxDecChargeCycles(runtime, units * 17u * 32u + (Ste ? 8u : 0u));
            }
            SET_GPR_S32(ctx, 2, ret);
            returnToCaller(ctx);
        }


        // P3FES_ADX_COUNT=1: pass-through call counters on the guest ADX server chain (where the time of a live ADX
        // stream goes), one line per 5 s: calls per second of each function.
        // P3FES_ADX_COUNT=2 additionally times every hooked function (inclusive wall time of the call, in us per second).
        constexpr uint32_t kCountAddrs[] = {0x00549EC8u, 0x0054C9D8u, 0x00542F00u, 0x00541B28u, 0x00561138u,
                                            0x00559D18u, 0x00559938u, 0x00558DD0u, 0x00564510u, 0x0054CE90u,
                                            0x00559140u, 0x00506088u, 0x00503500u, 0x00564360u, 0x00564400u,
                                            0x005420A0u, 0x00560F78u, 0x00542BC8u};
        constexpr size_t kCountN = sizeof(kCountAddrs) / sizeof(kCountAddrs[0]);
        uint64_t g_countCalls[kCountN] = {};
        uint64_t g_countNs[kCountN] = {};
        uint64_t g_countInstr[kCountN] = {};
#if defined(PLATFORM_VITA)
        extern "C" __attribute__((weak)) int ps2x_vita_pmu_read_fast(uint32_t *instr, uint32_t *cycles);
#endif
        GuestFunction g_countOrig[kCountN] = {};
        std::chrono::steady_clock::time_point g_countStart{};
        bool g_countTime = false;

        template <size_t I>
        void adxCountHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            ++g_countCalls[I];
            if (g_countStart.time_since_epoch().count() == 0)
                g_countStart = std::chrono::steady_clock::now();
            if (I == 0u)
            {
                const auto now = std::chrono::steady_clock::now();
                const double sec = std::chrono::duration<double>(now - g_countStart).count();
                if (sec >= 5.0)
                {
                    std::string line = g_countTime ? "[adx-time]" : "[adx-count]";
                    char buf[64];
                    for (size_t k = 0u; k < kCountN; ++k)
                    {
                        if (g_countTime)
                            std::snprintf(buf, sizeof(buf), " %X:%.0f/s,%.0fus/s,%.0fkI/s", kCountAddrs[k],
                                          static_cast<double>(g_countCalls[k]) / sec,
                                          static_cast<double>(g_countNs[k]) / 1000.0 / sec,
                                          static_cast<double>(g_countInstr[k]) / 1000.0 / sec);
                        else
                            std::snprintf(buf, sizeof(buf), " %X:%.0f/s", kCountAddrs[k], static_cast<double>(g_countCalls[k]) / sec);
                        line += buf;
                        g_countCalls[k] = 0u;
                        g_countNs[k] = 0u;
                        g_countInstr[k] = 0u;
                    }
                    std::fprintf(stderr, "%s\n", line.c_str());
                    // the DTX channel table (16 x 0x44 at 0x7A1160): which channels exist and which callbacks they use
                    for (uint32_t i = 0u; i < 16u; ++i)
                    {
                        const uint8_t *o = rdram + 0x007A1160u + 0x44u * i;
                        uint32_t w[17];
                        std::memcpy(w, o, sizeof(w));
                        if ((w[0] & 0xFFu) == 0u)
                            continue;
                        std::fprintf(stderr, "[adx-dtx] ch%u state=%02X.%02X.%02X rcv=%08X snd=%08X cnt=%08X peer=%08X buf=%08X\n", i,
                                     w[0] & 0xFFu, (w[0] >> 8) & 0xFFu, (w[0] >> 16) & 0xFFu, w[8], w[10], w[2], w[5], w[3]);
                    }
                    g_countStart = now;
                }
            }
            if (g_countTime)
            {
                uint32_t i0 = 0u, c0 = 0u, i1 = 0u, c1 = 0u;
                bool pmu = false;
#if defined(PLATFORM_VITA)
                pmu = ps2x_vita_pmu_read_fast && ps2x_vita_pmu_read_fast(&i0, &c0);
#endif
                const auto t0 = std::chrono::steady_clock::now();
                g_countOrig[I](rdram, ctx, runtime);
#if defined(PLATFORM_VITA)
                if (pmu && ps2x_vita_pmu_read_fast(&i1, &c1))
                    g_countInstr[I] += static_cast<uint32_t>(i1 - i0);
#endif
                g_countNs[I] += static_cast<uint64_t>(
                    std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
                return;
            }
            g_countOrig[I](rdram, ctx, runtime);
        }

        template <size_t... Is>
        void installCountHooks(PS2Runtime &runtime, std::index_sequence<Is...>)
        {
            const GuestFunction wrappers[] = {&adxCountHook<Is>...};
            for (size_t i = 0u; i < kCountN; ++i)
            {
                GuestFunction current = runtime.lookupFunction(kCountAddrs[i]);
                if (!current || current == wrappers[i])
                    continue;
                g_countOrig[i] = current;
                runtime.replaceFunction(kCountAddrs[i], wrappers[i]);
            }
        }


        // P3FES_ADX_MARK=1 (measurement, with PS2X_EE_SAMPLE=1): every guest function of the CRI ADX library
        // (0x503000..0x566800: kernel stubs, SIF, libc, CRI ADX) gets a pass-through wrapper that publishes its own address as the EE sampler's current
        // function while it runs and restores the caller's on return. In a normal build direct calls publish nothing,
        // so the sampler charges a whole ADXT tick to the last function the dispatcher entered (0x549F5C in the
        // lobby); with the marks the [ee-sample] histogram is a per-function self-time profile of the library.
        constexpr size_t kMarkMax = 3000u;
        constexpr uint32_t kMarkLo = 0x00503000u, kMarkHi = 0x00566800u;
        uint32_t g_markAddr[kMarkMax] = {};
        GuestFunction g_markOrig[kMarkMax] = {};
        size_t g_markCount = 0u;

        // P3FES_ADX_MARK=2: the same wrappers account instructions instead (Vita PMU of the game thread, needs
        // PS2X_VITA_PMU=1; user-mode instructions only, so the reads cost nothing in the count): exclusive = inclusive
        // minus the inclusive cost of the wrapped functions it called, per call that returned to its caller. One
        // "[adx-prof]" block every 5 s: the 40 busiest functions in thousands of instructions per second.
        bool g_markPmu = false;
        struct MarkAcc
        {
            uint64_t calls = 0u, incomplete = 0u, excl = 0u, incl = 0u, entered = 0u;
        };
        MarkAcc g_markAcc[kMarkMax];
        uint64_t g_markChild[66] = {};
        int g_markDepth = 0;
        uint32_t g_markTick = 0u;
        std::chrono::steady_clock::time_point g_markLast{};

        void markReport()
        {
            const auto now = std::chrono::steady_clock::now();
            if (g_markLast.time_since_epoch().count() == 0)
            {
                g_markLast = now;
                return;
            }
            const double sec = std::chrono::duration<double>(now - g_markLast).count();
            if (sec < 5.0)
                return;
            g_markLast = now;
            std::vector<size_t> order;
            double sum = 0.0;
            for (size_t i = 0u; i < g_markCount; ++i)
            {
                if (g_markAcc[i].calls || g_markAcc[i].incomplete || g_markAcc[i].entered)
                    order.push_back(i);
                sum += static_cast<double>(g_markAcc[i].excl);
            }
            std::sort(order.begin(), order.end(), [](size_t a, size_t b) { return g_markAcc[a].excl != g_markAcc[b].excl ? g_markAcc[a].excl > g_markAcc[b].excl : g_markAcc[a].entered > g_markAcc[b].entered; });
            std::fprintf(stderr, "[adx-prof] window %.1fs: exclusive instructions in wrapped functions %.0f k/s\n", sec, sum / 1000.0 / sec);
            for (size_t k = 0u; k < order.size() && k < 70u; ++k)
            {
                const size_t i = order[k];
                const MarkAcc &a = g_markAcc[i];
                std::fprintf(stderr, "[adx-prof] %08X calls/s=%.0f excl=%.0fk/s incl=%.0fk/s per-call excl=%.0f incomplete/s=%.0f entered/s=%.0f\n", g_markAddr[i],
                             a.calls / sec, a.excl / 1000.0 / sec, a.incl / 1000.0 / sec,
                             static_cast<double>(a.excl) / static_cast<double>(a.calls ? a.calls : 1u), a.incomplete / sec, a.entered / sec);
            }
            for (size_t i = 0u; i < g_markCount; ++i)
                g_markAcc[i] = MarkAcc{};
        }

        template <size_t I>
        void adxMarkHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t previous = g_ps2EeSampleCurrent.load(std::memory_order_relaxed);
            g_ps2EeSampleCurrent.store(g_markAddr[I], std::memory_order_relaxed);
#if defined(PLATFORM_VITA)
            if (g_markPmu && g_markDepth < 64)
            {
                const uint32_t ra = getRegU32(ctx, 31);
                const int depth = g_markDepth;
                g_markDepth = depth + 1;
                g_markChild[depth + 1] = 0u;
                ++g_markAcc[I].entered;
                // Leaves through an exception (a blocked guest thread unwinds the whole host stack): the frame still
                // reports what ran inside it so far, under "incomplete".
                struct Frame
                {
                    size_t index;
                    int depth;
                    uint32_t start;
                    bool done = false;
                    ~Frame()
                    {
                        g_markDepth = depth;
                        if (done)
                            return;
                        uint32_t i1 = 0u, c1 = 0u;
                        ps2x_vita_pmu_read_fast(&i1, &c1);
                        const uint64_t incl = static_cast<uint32_t>(i1 - start);
                        const uint64_t child = g_markChild[depth + 1];
                        MarkAcc &a = g_markAcc[index];
                        ++a.incomplete;
                        a.incl += incl;
                        a.excl += incl > child ? incl - child : 0u;
                        g_markChild[depth] += incl;
                    }
                } frame{I, depth, 0u};
                uint32_t i0 = 0u, c0 = 0u, i1 = 0u, c1 = 0u;
                ps2x_vita_pmu_read_fast(&i0, &c0);
                frame.start = i0;
                g_markOrig[I](rdram, ctx, runtime);
                ps2x_vita_pmu_read_fast(&i1, &c1);
                frame.done = true;
                const uint64_t incl = static_cast<uint32_t>(i1 - i0);
                const uint64_t child = g_markChild[depth + 1];
                MarkAcc &a = g_markAcc[I];
                if (ctx->pc != ra)
                    ++a.incomplete;
                else
                    ++a.calls;
                a.incl += incl;
                a.excl += incl > child ? incl - child : 0u;
                g_markChild[depth] += incl;
                if ((++g_markTick & 255u) == 0u)
                    markReport();
                g_ps2EeSampleCurrent.store(previous, std::memory_order_relaxed);
                return;
            }
#endif
            g_markOrig[I](rdram, ctx, runtime);
            g_ps2EeSampleCurrent.store(previous, std::memory_order_relaxed);
        }

        template <size_t... Is>
        void installMarkHooks(PS2Runtime &runtime, std::index_sequence<Is...>)
        {
            static const GuestFunction wrappers[] = {&adxMarkHook<Is>...};
            for (uint32_t address = kMarkLo; address < kMarkHi && g_markCount < kMarkMax; address += 4u)
            {
                if (address >= 0x00512000u && address < 0x00535000u)
                    continue; // libc / libm / libgcc / memory-card code: not part of the ADX path
                if (!runtime.hasFunction(address))
                    continue;
                GuestFunction current = runtime.lookupFunction(address);
                if (!current)
                    continue;
                g_markAddr[g_markCount] = address;
                g_markOrig[g_markCount] = current;
                if (runtime.replaceFunction(address, wrappers[g_markCount]))
                    ++g_markCount;
            }
            std::fprintf(stderr, "[adx-mark] %u functions wrapped (limit %u, scan reached %s)\n", static_cast<unsigned>(g_markCount), static_cast<unsigned>(kMarkMax), g_markCount >= kMarkMax ? "LIMIT" : "end");
        }

        struct HookSpec
        {
            uint32_t address;
            GuestFunction wrapper;
        };

        constexpr HookSpec kHooks[] = {
            {kPlayBgm, &playBgmHook},
            {kStopBgm, &stopBgmHook},
            {kStopBgmFade, &stopBgmFadeHook},
            {kGetCurrentBgm, &getCurrentBgmHook},
            {kGetBgmStatus, &getBgmStatusHook},
            {kAdxStop, &adxStopHook},
            {kAdxSetPause, &adxSetPauseHook},
            {kAdxGetPause, &adxGetPauseHook},
            {kAdxGetStatus, &adxGetStatusHook},
            {kAdxSetOutputVolume, &adxSetOutputVolumeHook},
        };
    }

    bool install(PS2Runtime &runtime)
    {
        bool allInstalled = true;
        if (const char *diag = std::getenv("P3FES_ADX_DIAG"); diag && *diag && *diag != '0')
        {
            for (const DiagSpec &spec : kDiagHooks)
            {
                GuestFunction current = runtime.lookupFunction(spec.address);
                if (!current || current == spec.wrapper)
                    continue;
                g_originals[spec.address] = current;
                runtime.replaceFunction(spec.address, spec.wrapper);
            }
            std::fprintf(stderr, "[adx-diag] hooks installed (P3FES_ADX_DIAG)\n");
        }
        static bool markDone = false;
        if (const char *mark = std::getenv("P3FES_ADX_MARK"); !markDone && mark && *mark && *mark != '0')
        {
            markDone = true;
            g_markPmu = *mark == '2';
            installMarkHooks(runtime, std::make_index_sequence<kMarkMax>{});
        }
        if (const char *count = std::getenv("P3FES_ADX_COUNT"); count && *count && *count != '0')
        {
            g_countTime = (*count == '2');
            installCountHooks(runtime, std::make_index_sequence<kCountN>{});
        }
        if (!g_adxDecParsed)
        {
            g_adxDecParsed = true;
            const char *opt = std::getenv("P3FES_NATIVE_ADX_DECODE");
            if (opt && std::strcmp(opt, "verify") == 0)
                g_adxDecMode = AdxDecMode::Verify;
            else if (opt && *opt && std::strcmp(opt, "0") != 0)
                g_adxDecMode = AdxDecMode::On;
            if (const char *c = std::getenv("P3FES_NATIVE_ADX_DECODE_CHARGE"); c && *c == '0')
                g_adxDecCharge = false;
            if (g_adxDecMode != AdxDecMode::Off)
            {
                GuestFunction mono = runtime.lookupFunction(kAdxDecMono);
                GuestFunction ste = runtime.lookupFunction(kAdxDecSte);
                if (mono && ste && mono != &adxDecodeHook<false> && ste != &adxDecodeHook<true>)
                {
                    g_adxDecOrigMono = mono;
                    g_adxDecOrigSte = ste;
                    const bool ok = runtime.replaceFunction(kAdxDecMono, &adxDecodeHook<false>) &&
                                    runtime.replaceFunction(kAdxDecSte, &adxDecodeHook<true>);
                    std::fprintf(stderr, "[adx-decode] native ADX decode hooks=%u mode=%s\n", ok ? 1u : 0u,
                                 g_adxDecMode == AdxDecMode::Verify ? "verify" : "on");
                }
            }
        }
        for (const HookSpec &spec : kHooks)
        {
            GuestFunction current = runtime.lookupFunction(spec.address);
            if (!current)
            {
                allInstalled = false;
                continue;
            }

            if (current == spec.wrapper)
            {
                if (g_originals.find(spec.address) == g_originals.end())
                    allInstalled = false;
                continue;
            }

            g_originals[spec.address] = current;
            if (!runtime.replaceFunction(spec.address, spec.wrapper))
                allInstalled = false;
        }
        return allInstalled;
    }

    Counters counters()
    {
        return {
            g_nativeStarts,
            g_guestStartFallbacks,
            g_nativeStops,
            g_nativeFades,
            g_nativeVolumeUpdates,
            g_nativePauseUpdates,
        };
    }

    void resetCounters()
    {
        g_nativeStarts = 0u;
        g_guestStartFallbacks = 0u;
        g_nativeStops = 0u;
        g_nativeFades = 0u;
        g_nativeVolumeUpdates = 0u;
        g_nativePauseUpdates = 0u;
    }

    void logCounters()
    {
        const Counters value = counters();
        std::fprintf(stderr,
                     "[native-bgm] starts=%llu guest-fallbacks=%llu stops=%llu fades=%llu volume=%llu pause=%llu owner=%u id=%d paused=%u\n",
                     static_cast<unsigned long long>(value.nativeStarts),
                     static_cast<unsigned long long>(value.guestStartFallbacks),
                     static_cast<unsigned long long>(value.nativeStops),
                     static_cast<unsigned long long>(value.nativeFades),
                     static_cast<unsigned long long>(value.nativeVolumeUpdates),
                     static_cast<unsigned long long>(value.nativePauseUpdates),
                     g_nativeOwned ? 1u : 0u, static_cast<int>(g_nativeId),
                     g_nativePaused ? 1u : 0u);
    }
}
