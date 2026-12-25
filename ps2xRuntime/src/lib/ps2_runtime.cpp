#include "ps2_runtime.h"
#include "runtime/gs/gs_pcsx2.h"
#include "runtime/gs/gs_host_present.h" // the host's private consumer.
#include "runtime/gs/gs_hw_backend.h"
#include "ps2_log.h"
#include "runtime/ps2_perf.h"
#include "ps2_stubs.h"
#include "ps2_syscalls.h"
#include "game_overrides.h"
#include "ps2_runtime_macros.h"
#include "runtime/gs/gs_frontend.h"
#include "runtime/ee_scheduler.h"
#include "ThreadNaming.h"
#include "Kernel/Stubs/Audio.h"
#include "Kernel/ee_fibers.h"
#include "Kernel/Stubs/GS.h"
#include "Kernel/Stubs/MPEG.h"
#include "ps2_host_backend.h"
#include "ps2_iop_host.h"
#include "guest_heap.h"
#include "ps2x/iop/iop_subsystem.h"
#if defined(PS2X_P3FES_FRAME_TRACE)
#include "game_overrides/p3fes_frame_trace.h"
#endif

#include <utility>
#include <functional>
#include <system_error>
#if defined(PLATFORM_VITA)
#include <pthread.h>
#endif
#include <unordered_set>
#include <iostream>
#include <stdexcept>
#include <fstream>
#include <algorithm>
#include <array>
#include <cstring>
#include <limits>
#include <chrono>
#include <atomic>
#include <thread>
#include <unordered_map>
#include <sstream>
#include <string>
#include <vector>
#include <cstdio>
#include "audio/stretch.hpp"
#include <cstdlib>

#if defined(__APPLE__) && !defined(PLATFORM_VITA)
#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>
#endif

static bool branchRingEnabled() noexcept;

namespace
{
    std::string formatDispatchHistory();

    constexpr size_t kDmaOriginLogCapacity = 32u;
    constexpr uint32_t kGifChcrAddress = 0x1000A000u;
    constexpr uint32_t kVif1ChcrAddress = 0x10009000u;

    struct DmaOriginKey
    {
        uint32_t pc = 0u;
        uint32_t ra = 0u;
    };

    std::array<DmaOriginKey, kDmaOriginLogCapacity> g_dmaOriginKeys{};
    size_t g_dmaOriginKeyCount = 0u;

    bool dmaOriginDiagEnabled()
    {
        static const bool enabled = []
        {
            const char *value = std::getenv("PS2X_DMA_ORIGIN_DIAG");
            return value && value[0] == '1' && value[1] == '\0';
        }();
        return enabled;
    }

    bool isDmaStartRegister(uint32_t physicalAddress)
    {
        return physicalAddress == kGifChcrAddress || physicalAddress == kVif1ChcrAddress;
    }

    bool couldAliasDmaStartRegister(uint32_t address)
    {
        // CHCR is normally addressed through the physical segment or its KSEG0/KSEG1 aliases.
        // Masking first avoids a TLB translation for the overwhelmingly common unrelated stores.
        const uint32_t physicalCandidate = address & 0x1FFFFFFFu;
        return (physicalCandidate >= kGifChcrAddress - 12u &&
                physicalCandidate <= kGifChcrAddress + 4u) ||
               (physicalCandidate >= kVif1ChcrAddress - 12u &&
                physicalCandidate <= kVif1ChcrAddress + 4u);
    }

    void logDmaStartOrigin(const char *source, uint32_t physicalAddress, uint32_t value,
                           uint32_t writeSize, const R5900Context *ctx)
    {
        if (!dmaOriginDiagEnabled() || !isDmaStartRegister(physicalAddress) || (value & 0x100u) == 0u)
            return;

        const uint32_t pc = ctx ? ctx->pc : 0u;
        const uint32_t ra = ctx ? GPR_U32(ctx, 31) : 0u;
        for (size_t i = 0; i < g_dmaOriginKeyCount; ++i)
        {
            if (g_dmaOriginKeys[i].pc == pc && g_dmaOriginKeys[i].ra == ra)
                return;
        }
        if (g_dmaOriginKeyCount >= g_dmaOriginKeys.size())
            return;

        g_dmaOriginKeys[g_dmaOriginKeyCount++] = {pc, ra};
        std::fprintf(stderr,
                     "[dma-origin] via=%s channel=%s pc=%08X ra=%08X addr=%08X value=%08X size=%u "
                     "a0=%08X a1=%08X a2=%08X a3=%08X dispatch=%s\n",
                     source, physicalAddress == kGifChcrAddress ? "GIF" : "VIF1", pc, ra,
                     physicalAddress, value, writeSize,
                     ctx ? GPR_U32(ctx, 4) : 0u, ctx ? GPR_U32(ctx, 5) : 0u,
                     ctx ? GPR_U32(ctx, 6) : 0u, ctx ? GPR_U32(ctx, 7) : 0u,
                     formatDispatchHistory().c_str());
    }
}

#if 1 // SPU2 output: also on the Vita (through the SDL device of the raylib shim), started on request
#if defined(PLATFORM_VITA)
// The Vita raylib shim has one SDL device and no per-stream objects; these three are all the SPU2
// code needs beyond it (kept here so the shim's header, which the runner's PCH includes, is unchanged).
extern "C" void ps2x_vita_pause_game_audio(int paused);
static bool IsAudioStreamValid(AudioStream) { return IsAudioDeviceReady(); }
static void StopAudioStream(AudioStream) { SetAudioStreamCallback(AudioStream{}, nullptr); }
static void UnloadAudioStream(AudioStream) {}
#endif
namespace
{
    // Output of the SPU2 emulated by the IOP. raylib asks for samples from its audio thread; the IOP produces them
    // on the EE thread (IopSubsystem::drainAudio uses a mutex). PS2X_AUDIO=0 disables the output.
    std::atomic<ps2x::iop::IopSubsystem *> g_spu2AudioSource{nullptr};
    AudioStream g_spu2Stream{};
    bool g_spu2StreamActive = false;
    // The SPU2's output goes through ps2-native-recomp's SoundPipe (audio/stretch.hpp): the EE thread pushes what the
    // SPU2 made at every vblank, and the device thread plays it, time-stretched without changing the pitch when the
    // game runs below full speed instead of running dry and clicking. PS2X_AUDIO_STRETCH=0 plays it unstretched.
    ps2sound::PipeConfig makePipeConfig()
    {
        ps2sound::PipeConfig config;
        if (const char *v = std::getenv("PS2X_AUDIO_STRETCH"); v && v[0] == '0')
            config.stretch = false;
        return config;
    }
    ps2sound::SoundPipe g_soundPipe{makePipeConfig()};

    double steadySeconds()
    {
        return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
    }

    void spu2AudioCallback(void *buffer, unsigned int frames)
    {
        int16_t *out = static_cast<int16_t *>(buffer);
        g_soundPipe.render(out, frames, steadySeconds());
        const size_t produced = frames;
        // PS2X_AUDIO_DUMP=<file> saves the emulated samples (s16le, stereo, 48 kHz) without the filler silence, to
        // check the audio even when emulation runs slower than real time.
        static std::FILE *pcm = []() -> std::FILE *
        {
            const char *path = std::getenv("PS2X_AUDIO_DUMP");
            return path ? std::fopen(path, "wb") : nullptr;
        }();
        if (pcm && produced != 0u)
        {
            std::fwrite(out, sizeof(int16_t) * 2u, produced, pcm);
            std::fflush(pcm);
        }
    }

    // P3FES: with no audio device (headless test runs) but PS2X_AUDIO_DUMP set, a thread drains every emulated
    // sample into the file so the audio can still be checked.
    void startHeadlessPcmDump(ps2x::iop::IopSubsystem *source)
    {
        const char *path = std::getenv("PS2X_AUDIO_DUMP");
        if (!path || !*path || source == nullptr)
            return;
        std::thread([source, file = std::string(path)]()
                    {
                        std::FILE *pcm = std::fopen(file.c_str(), "wb");
                        if (!pcm)
                            return;
                        std::vector<int16_t> buffer(4096u * 2u);
                        for (;;)
                        {
                            const size_t frames = source->drainAudio(buffer.data(), 4096u, SIZE_MAX);
                            if (frames != 0u)
                            {
                                std::fwrite(buffer.data(), sizeof(int16_t) * 2u, frames, pcm);
                                std::fflush(pcm);
                            }
                            else
                                std::this_thread::sleep_for(std::chrono::milliseconds(20));
                        } })
            .detach();
        std::cerr << "[SPU2] no audio device: dumping emulated output to " << path << std::endl;
    }

    void startSpu2Audio(ps2x::iop::IopSubsystem *source)
    {
        if (!IsAudioDeviceReady())
        {
            startHeadlessPcmDump(source);
            return;
        }
        const char *setting = std::getenv("PS2X_AUDIO");
        if (g_spu2StreamActive || source == nullptr || !IsAudioDeviceReady() || (setting && setting[0] == '0'))
            return;
        SetAudioStreamBufferSizeDefault(1024);
        g_spu2Stream = LoadAudioStream(48000u, 16u, 2u);
        SetAudioStreamBufferSizeDefault(0); // other streams keep the default size
        if (!IsAudioStreamValid(g_spu2Stream))
            return;
        g_spu2AudioSource.store(source, std::memory_order_release);
        SetAudioStreamCallback(g_spu2Stream, spu2AudioCallback);
        PlayAudioStream(g_spu2Stream);
        g_spu2StreamActive = true;
        std::cerr << "[SPU2] 48 kHz audio output on (PS2X_AUDIO=0 turns it off)" << std::endl;
    }

    void stopSpu2Audio()
    {
        if (!g_spu2StreamActive)
            return;
        StopAudioStream(g_spu2Stream);
        UnloadAudioStream(g_spu2Stream); // raylib waits for the running callback to finish
        g_spu2AudioSource.store(nullptr, std::memory_order_release);
        g_spu2StreamActive = false;
    }
}
#endif

void ps2PadLatchHostInput(); // ps2_pad.cpp

#if 1
// Called by the EE scheduler at every vblank (EE thread): hands the SPU2's new samples to the sound pipe and marks a
// video frame, which is how the pipe measures how fast the game runs.
void ps2AudioOnVBlank()
{
    if (!g_spu2StreamActive)
        return;
    ps2x::iop::IopSubsystem *source = g_spu2AudioSource.load(std::memory_order_acquire);
    if (!source)
        return;
    const double now = steadySeconds();
    static std::vector<int16_t> buffer(8192u * 2u);
    for (;;)
    {
        const size_t frames = source->drainAudio(buffer.data(), 8192u, SIZE_MAX);
        if (frames == 0u)
            break;
        g_soundPipe.push(buffer.data(), frames, now);
        if (frames < 8192u)
            break;
    }
    g_soundPipe.frame(now);
}
#else
void ps2AudioOnVBlank() {}
#endif
static std::string g_hostWindowTitle; // for the speed readout in the title bar
#if defined(__APPLE__) && !defined(PLATFORM_VITA)
static GLFWwindow *g_hwGsGlfwContext = nullptr;
#endif
#include "ps2_host_vu1.h"

namespace ps2_stubs
{
    void resetSifState();
}

#define ELF_MAGIC 0x464C457F // "\x7FELF" in little endian
#define ET_EXEC 2            // Executable file
#define EM_MIPS 8            // MIPS architecture
#define PT_LOAD 1            // Loadable segment

static constexpr int FB_WIDTH = 640;
static constexpr int FB_HEIGHT = 512;
static constexpr int DEFAULT_DISPLAY_HEIGHT = 448;
static constexpr uint32_t DEFAULT_FB_SIZE = FB_WIDTH * FB_HEIGHT * 4;
static constexpr uint32_t DEFAULT_FB_ADDR = (PS2_RAM_SIZE - DEFAULT_FB_SIZE - 0x10000u);
#if defined(PLATFORM_VITA)
static constexpr int HOST_WINDOW_WIDTH = 960;
static constexpr int HOST_WINDOW_HEIGHT = 544;
#else
static constexpr int HOST_WINDOW_WIDTH = FB_WIDTH;
static constexpr int HOST_WINDOW_HEIGHT = DEFAULT_DISPLAY_HEIGHT;
#endif
struct ElfHeader
{
    uint32_t magic;
    uint8_t elf_class;
    uint8_t endianness;
    uint8_t version;
    uint8_t os_abi;
    uint8_t abi_version;
    uint8_t padding[7];
    uint16_t type;
    uint16_t machine;
    uint32_t version2;
    uint32_t entry;
    uint32_t phoff;
    uint32_t shoff;
    uint32_t flags;
    uint16_t ehsize;
    uint16_t phentsize;
    uint16_t phnum;
    uint16_t shentsize;
    uint16_t shnum;
    uint16_t shstrndx;
};

struct ProgramHeader
{
    uint32_t type;
    uint32_t offset;
    uint32_t vaddr;
    uint32_t paddr;
    uint32_t filesz;
    uint32_t memsz;
    uint32_t flags;
    uint32_t align;
};

namespace
{
    constexpr uint32_t kGuestHeapDefaultBase = 0x00100000u;
    constexpr uint32_t kGuestHeapDefaultAlignment = 16u;
    constexpr uint32_t kGuestHeapSafetyPad = 0x1000u;
    constexpr uint32_t kGuestHeapHardLimit = 0x01F00000u;

    constexpr uint32_t COP0_CAUSE_EXCCODE_MASK = 0x0000007Cu;
    constexpr uint32_t COP0_CAUSE_BD = 0x80000000u;
    constexpr uint32_t COP0_STATUS_EXL = 0x00000002u;
    constexpr uint32_t COP0_STATUS_BEV = 0x00400000u;
    constexpr uint32_t EXCEPTION_VECTOR_GENERAL = 0x80000080u;
    constexpr uint32_t EXCEPTION_VECTOR_TLB_REFILL = 0x80000000u;
    constexpr uint32_t EXCEPTION_VECTOR_BOOT = 0xBFC00200u;

    struct DispatchHistory
    {
        std::array<uint32_t, 64> pcs{};
        uint32_t next = 0u;
        bool wrapped = false;
    };

    thread_local DispatchHistory g_dispatchHistory;
    // counts dispatched jumps (not calls), to tell an implicit return from a tail jump that goes back to the called
    // function's entry (SotC fork, c4c20e8).
    // Only the EE thread dispatches guest code, so a plain (non thread local) counter does the same job; the Vita's
    // emulated TLS made every dispatched call pay a call into __emutls_get_address for it. Wraparound after 2^32
    // jumps inside one callee is irrelevant (equality test only).
    std::atomic<uint32_t> g_guestJumpSerial{0u};
    inline uint32_t guestJumpSerial() noexcept { return g_guestJumpSerial.load(std::memory_order_relaxed); }
    inline void bumpGuestJumpSerial() noexcept
    {
        g_guestJumpSerial.store(g_guestJumpSerial.load(std::memory_order_relaxed) + 1u, std::memory_order_relaxed);
    }

    bool computeFileCrc32(const std::string &path, uint32_t &crcOut)
    {
        std::ifstream file(path, std::ios::binary);
        if (!file.is_open())
        {
            return false;
        }

        static const std::array<uint32_t, 256> table = []
        {
            std::array<uint32_t, 256> values{};
            for (uint32_t i = 0; i < values.size(); ++i)
            {
                uint32_t value = i;
                for (uint32_t bit = 0; bit < 8; ++bit)
                {
                    value = (value & 1u) ? (0xEDB88320u ^ (value >> 1u)) : (value >> 1u);
                }
                values[i] = value;
            }
            return values;
        }();

        uint32_t crc = 0xFFFFFFFFu;
        std::array<uint8_t, 16 * 1024> buffer{};
        while (file.good())
        {
            file.read(reinterpret_cast<char *>(buffer.data()), static_cast<std::streamsize>(buffer.size()));
            const std::streamsize count = file.gcount();
            for (std::streamsize i = 0; i < count; ++i)
            {
                crc = table[(crc ^ buffer[static_cast<size_t>(i)]) & 0xFFu] ^ (crc >> 8u);
            }
        }
        if (file.bad())
        {
            return false;
        }
        crcOut = ~crc;
        return true;
    }

    void pushDispatchPc(uint32_t pc)
    {
        DispatchHistory &h = g_dispatchHistory;
        h.pcs[h.next] = pc;
        h.next = (h.next + 1u) % static_cast<uint32_t>(h.pcs.size());
        if (h.next == 0u)
        {
            h.wrapped = true;
        }
    }

    std::string formatDispatchHistory()
    {
        const DispatchHistory &h = g_dispatchHistory;
        const uint32_t count = h.wrapped ? static_cast<uint32_t>(h.pcs.size()) : h.next;
        if (count == 0u)
        {
            return "(empty)";
        }

        std::ostringstream oss;
        bool first = true;
        for (uint32_t i = 0u; i < count; ++i)
        {
            const uint32_t idx = (h.next + h.pcs.size() - count + i) % static_cast<uint32_t>(h.pcs.size());
            if (!first)
            {
                oss << " -> ";
            }
            first = false;
            oss << "0x" << std::hex << h.pcs[idx];
        }
        return oss.str();
    }

    uint32_t selectExceptionVector(const R5900Context *ctx, bool tlbRefill)
    {
        if (ctx->cop0_status & COP0_STATUS_BEV)
        {
            return EXCEPTION_VECTOR_BOOT;
        }
        return tlbRefill ? EXCEPTION_VECTOR_TLB_REFILL : EXCEPTION_VECTOR_GENERAL;
    }

    void seedVu0IdleSuccess(R5900Context *ctx)
    {
        if (!ctx)
        {
            return;
        }

        ctx->vu0_clip_flags = 0;
        ctx->vu0_clip_flags2 = 0;
        ctx->vu0_mac_flags = 0;
        ctx->vu0_status = 0;
        ctx->vu0_q = 1.0f;
        ctx->vu0_r = _mm_castsi128_ps(_mm_set1_epi32(0x3F800000));
        ctx->vu0_vpu_stat = 0;
        ctx->vu0_vpu_stat2 = 0;
    }

    void copyVu0ContextToState(const R5900Context *ctx, VU1State &state)
    {
        std::memset(&state, 0, sizeof(state));

        for (uint32_t i = 0; i < 32u; ++i)
        {
            _mm_storeu_ps(state.vf[i], ctx->vu0_vf[i]);
        }
        for (uint32_t i = 0; i < 16u; ++i)
        {
            state.vi[i] = static_cast<int16_t>(ctx->vi[i]);
        }

        _mm_storeu_ps(state.acc, ctx->vu0_acc);
        state.q = ctx->vu0_q;
        state.p = ctx->vu0_p;
        state.i = ctx->vu0_i;
        alignas(16) uint32_t rWords[4]{};
        _mm_storeu_si128(reinterpret_cast<__m128i *>(rWords), _mm_castps_si128(ctx->vu0_r));
        state.r = 0x3F800000u | (rWords[0] & 0x007FFFFFu);
        state.pc = ctx->vu0_pc;
        state.mac = ctx->vu0_mac_flags;
        state.clip = ctx->vu0_clip_flags;
        state.status = ctx->vu0_status;
        state.itop = ctx->vu0_itop;
        state.dBitEnabled = (ctx->vu0_fbrst & (1u << 2)) != 0u;
        state.tBitEnabled = (ctx->vu0_fbrst & (1u << 3)) != 0u;

        state.vf[0][0] = 0.0f;
        state.vf[0][1] = 0.0f;
        state.vf[0][2] = 0.0f;
        state.vf[0][3] = 1.0f;
        state.vi[0] = 0;
    }

    void copyVu0StateToContext(const VU1State &state, R5900Context *ctx)
    {
        for (uint32_t i = 0; i < 32u; ++i)
        {
            ctx->vu0_vf[i] = _mm_loadu_ps(state.vf[i]);
        }
        for (uint32_t i = 0; i < 16u; ++i)
        {
            ctx->vi[i] = static_cast<uint16_t>(state.vi[i]);
        }

        ctx->vu0_acc = _mm_loadu_ps(state.acc);
        ctx->vu0_q = state.q;
        ctx->vu0_p = state.p;
        ctx->vu0_i = state.i;
        ctx->vu0_r = _mm_castsi128_ps(_mm_set1_epi32(static_cast<int32_t>(state.r)));
        ctx->vu0_mac_flags = state.mac;
        ctx->vu0_clip_flags = state.clip;
        ctx->vu0_clip_flags2 = state.clip;
        ctx->vu0_status = static_cast<uint16_t>(state.status);
        ctx->vu0_itop = state.itop;
        ctx->vu0_pc = state.pc;
        ctx->vu0_tpc = state.pc;
        ctx->vu0_vpu_stat = (ctx->vu0_vpu_stat & 0xFF00u) | (state.stoppedByD ? (1u << 1) : 0u) | (state.stoppedByT ? (1u << 2) : 0u);
        ctx->vu0_vpu_stat2 = 0;

        ctx->vu0_vf[0] = _mm_set_ps(1.0f, 0.0f, 0.0f, 0.0f);
        ctx->vi[0] = 0;
    }

    void raiseCop0Exception(R5900Context *ctx, uint32_t exceptionCode, bool tlbRefill = false)
    {
        if (ctx->in_delay_slot)
        {
            ctx->cop0_epc = ctx->branch_pc;
            ctx->cop0_cause = (ctx->cop0_cause & ~COP0_CAUSE_EXCCODE_MASK) |
                              ((exceptionCode << 2) & COP0_CAUSE_EXCCODE_MASK) |
                              COP0_CAUSE_BD;
        }
        else
        {
            ctx->cop0_epc = ctx->pc;
            ctx->cop0_cause = (ctx->cop0_cause & ~(COP0_CAUSE_EXCCODE_MASK | COP0_CAUSE_BD)) |
                              ((exceptionCode << 2) & COP0_CAUSE_EXCCODE_MASK);
        }

        ctx->cop0_status |= COP0_STATUS_EXL;
        ctx->pc = selectExceptionVector(ctx, tlbRefill);
        ctx->in_delay_slot = false;
    }

    std::filesystem::path normalizeAbsolutePath(const std::filesystem::path &path)
    {
        if (path.empty())
        {
            return {};
        }

#if defined(PLATFORM_VITA)
        const std::string generic = path.generic_string();
        const std::size_t colon = generic.find(':');
        if (colon != std::string::npos && colon != 0u)
        {
            const std::size_t slash = generic.find_first_of("/\\");
            if (slash == std::string::npos || colon < slash)
            {
                return path.lexically_normal();
            }
        }
#endif

        std::error_code ec;
        const std::filesystem::path absolute = std::filesystem::absolute(path, ec);
        if (ec)
        {
            return path.lexically_normal();
        }
        return absolute.lexically_normal();
    }

    PS2Runtime::IoPaths &runtimeIoPaths()
    {
        static PS2Runtime::IoPaths paths = []()
        {
            PS2Runtime::IoPaths defaults;
            std::error_code ec;
            const std::filesystem::path cwd = std::filesystem::current_path(ec);
            defaults.elfDirectory = ec ? std::filesystem::path(".") : cwd.lexically_normal();
            defaults.hostRoot = defaults.elfDirectory;
            defaults.cdRoot = defaults.elfDirectory;
            defaults.mcRoot = defaults.elfDirectory / "mc0";
            return defaults;
        }();

        return paths;
    }

    std::string readGuestPrintableString(const uint8_t *rdram, uint32_t addr, size_t maxLen)
    {
        std::string out;
        if (!rdram || maxLen == 0)
        {
            return out;
        }

        out.reserve(std::min<size_t>(maxLen, 64));
        for (size_t i = 0; i < maxLen; ++i)
        {
            const char ch = static_cast<char>(rdram[(addr + static_cast<uint32_t>(i)) & PS2_RAM_MASK]);
            if (ch == '\0')
            {
                break;
            }
            if (ch >= 0x20 && ch < 0x7F)
            {
                out.push_back(ch);
            }
            else
            {
                out.push_back('.');
            }
        }
        return out;
    }
}

PS2Runtime::PS2Runtime()
    : m_hostPresentation(std::make_unique<GSHostPresentation>())
{
    m_iopHost = std::make_unique<PS2IopHostAdapter>(*this);
    m_iopSubsystem = std::make_unique<ps2x::iop::IopSubsystem>(*m_iopHost);
    // PS2X_IOP_THREAD=1: the IOP runs on its own thread (ps2_iop_host.cpp); otherwise this stays inert.
    m_iopHost->configureIopThread([this](uint64_t eeCycles)
                                  { m_iopSubsystem->runEeCycles(eeCycles); });

    m_eeScheduler = std::make_unique<EeScheduler>(*this);

    // VU1 without write queues (a third faster); PS2X_VU1_WRITE_QUEUES=1 restores the queued model.
    {
        const char *queues = std::getenv("PS2X_VU1_WRITE_QUEUES");
        m_vu1.setDirectRegisterWrites(!(queues && std::strcmp(queues, "1") == 0));
    }
    // PS2X_VU1_INTERPRET_ONLY=1 always uses the interpreter even when compiled microcode is linked in.
    {
        const char *noCompiled = std::getenv("PS2X_VU1_INTERPRET_ONLY");
        m_vu1.setCompiledProgramsEnabled(!(noCompiled && std::strcmp(noCompiled, "1") == 0));
    }

    // Assign rather than memset: R5900Context's constructor zeroes itself and
    // then applies the COP0 reset values, which a memset here would discard.
    m_cpuContext = R5900Context{};

    // R0 is always zero in MIPS
    m_cpuContext.r[0] = _mm_set1_epi32(0);
    m_cpuContext.vu0_vf[0] = _mm_set_ps(1.0f, 0.0f, 0.0f, 0.0f);
    m_cpuContext.vu0_q = 1.0f;
    m_cpuContext.vu0_r = _mm_castsi128_ps(_mm_set1_epi32(0x3F800000));

    // Stack pointer (SP) and global pointer (GP) will be set by the loaded ELF

    m_loadedModules.clear();
    m_guestHeapBase = kGuestHeapDefaultBase;
    m_guestHeapEnd = kGuestHeapDefaultBase;
    m_guestHeapLimit = std::min(kGuestHeapHardLimit, PS2_RAM_SIZE);
    m_guestHeapSuggestedBase = kGuestHeapDefaultBase;
    m_guestHeapConfigured = false;
    m_asyncCallbackStackFloor = std::min(kGuestHeapHardLimit, PS2_RAM_SIZE);
    m_asyncCallbackStackTop = PS2_RAM_SIZE;
}

void PS2Runtime::setDebugUiCallbacks(DebugUiCallback initCallback,
                                     DebugUiCallback drawCallback,
                                     DebugUiCallback shutdownCallback,
                                     void *userData)
{
    if (m_debugUiInitialized && m_debugUiShutdownCallback)
    {
        m_debugUiShutdownCallback(*this, m_debugUiUserData);
        m_debugUiInitialized = false;
    }

    m_debugUiInitCallback = initCallback;
    m_debugUiDrawCallback = drawCallback;
    m_debugUiShutdownCallback = shutdownCallback;
    m_debugUiUserData = userData;
}

PS2Runtime::~PS2Runtime()
{
    try
    {
        requestStop();
        m_memory.syncVu1Worker(); // the VU1 thread uses the GS, which is destroyed before the memory
#if 1
        stopSpu2Audio(); // before destroying the IOP that produces the samples
#endif
        m_iopHost->stopIopThread();
        m_iopSubsystem.reset();
        m_iopHost.reset();
#if defined(PLATFORM_VITA)
        m_audioBackend.stopAll();
        m_audioBackend.setAudioReady(false);
#else
        if (IsAudioDeviceReady())
        {
            CloseAudioDevice();
            m_audioBackend.setAudioReady(false);
        }
#endif
        if (m_debugUiInitialized && m_debugUiShutdownCallback)
        {
            m_debugUiShutdownCallback(*this, m_debugUiUserData);
            m_debugUiInitialized = false;
        }

        shutdownHostGraphics(); // the host lives until the GS backend is destroyed.

        m_loadedModules.clear();
    }
    catch (const std::exception &e)
    {
        std::cerr << "[~PS2Runtime] cleanup exception: " << e.what() << std::endl;
    }
    catch (...)
    {
        std::cerr << "[~PS2Runtime] cleanup exception: unknown" << std::endl;
    }
}

ps2x::iop::ModuleLoadResult PS2Runtime::loadIopModule(std::string_view path, const void *arguments, uint32_t argumentSize)
{
    auto scope = m_iopHost->enterCall(nullptr, m_memory.getRDRAM());
    auto sync = m_iopHost->syncIop(PS2IopHostAdapter::IopSyncKind::Module);
    return m_iopSubsystem->loadModule(path, arguments, argumentSize);
}

ps2x::iop::ModuleLoadResult PS2Runtime::loadIopModuleBuffer(uint32_t guestAddress, const void *arguments, uint32_t argumentSize)
{
    auto scope = m_iopHost->enterCall(nullptr, m_memory.getRDRAM());
    auto sync = m_iopHost->syncIop(PS2IopHostAdapter::IopSyncKind::Module);
    return m_iopSubsystem->loadModuleBuffer(guestAddress, arguments, argumentSize);
}

bool PS2Runtime::stopIopModule(int32_t moduleId, int32_t *result)
{
    auto scope = m_iopHost->enterCall(nullptr, m_memory.getRDRAM());
    auto sync = m_iopHost->syncIop(PS2IopHostAdapter::IopSyncKind::Module);
    return m_iopSubsystem->stopModule(moduleId, result);
}

ps2x::iop::RpcAbi PS2Runtime::selectIopRpcAbi(const ps2x::iop::RpcAbiRequest &request) const
{
    auto sync = m_iopHost->syncIop(PS2IopHostAdapter::IopSyncKind::Query);
    return m_iopSubsystem->selectRpcAbi(request);
}

bool PS2Runtime::canBindIopRpc(uint32_t sid) const noexcept
{
    auto sync = m_iopHost->syncIop(PS2IopHostAdapter::IopSyncKind::Query);
    return m_iopSubsystem->canBindRpc(sid);
}

ps2x::iop::RpcResult PS2Runtime::handleIopRpc(uint8_t *rdram, R5900Context *ctx, ps2x::iop::RpcRequest request)
{
    auto scope = m_iopHost->enterCall(ctx, rdram);
    request.callToken = scope.token();
    ps2_perf::Scope perf(ps2_perf::Bucket::Iop);
    auto sync = m_iopHost->syncIop(PS2IopHostAdapter::IopSyncKind::Rpc);
    return m_iopSubsystem->handleRpc(request);
}

void PS2Runtime::notifyIopSifTransfer(uint8_t *rdram, const ps2x::iop::SifTransfer &transfer)
{
    auto scope = m_iopHost->enterCall(nullptr, rdram);
    ps2_perf::Scope perf(ps2_perf::Bucket::Iop);
    auto sync = m_iopHost->syncIop(PS2IopHostAdapter::IopSyncKind::Sif);
    m_iopSubsystem->onSifTransfer(transfer);
}

extern std::atomic<uint32_t> g_ps2EeSampleCurrent;
namespace ps2_ee_sample
{
    extern std::atomic<uint32_t> &g_current;
    bool enabled() noexcept;
}

void PS2Runtime::advanceIopEeCycles(uint64_t eeCycles) noexcept
{
    ps2_perf::Scope perf(ps2_perf::Bucket::Iop);
    if (m_iopHost->iopThreaded())
    {
        // Only counted here; the IOP thread (or the next IopSync on this thread) runs the cycles.
        m_iopHost->postIopCycles(eeCycles);
        return;
    }
    if (ps2_ee_sample::enabled())
    {
        // Reported as pc=FFFFFFF0: time inside the IOP, not the guest function that hit the checkpoint.
        const uint32_t previous = ps2_ee_sample::g_current.exchange(0xFFFFFFF0u, std::memory_order_relaxed);
        m_iopSubsystem->runEeCycles(eeCycles);
        ps2_ee_sample::g_current.store(previous, std::memory_order_relaxed);
        return;
    }
    m_iopSubsystem->runEeCycles(eeCycles);
}

void PS2Runtime::resetIop()
{
    auto sync = m_iopHost->syncIop(PS2IopHostAdapter::IopSyncKind::Reset);
    m_iopSubsystem->reset();
}

ps2x::iop::DebugSnapshot PS2Runtime::iopDebugSnapshot() const
{
    auto sync = m_iopHost->syncIop(PS2IopHostAdapter::IopSyncKind::Query);
    return m_iopSubsystem->debugSnapshot();
}

uint32_t PS2Runtime::allocateIopMemory(uint32_t size, uint32_t alignment)
{
    auto sync = m_iopHost->syncIop(PS2IopHostAdapter::IopSyncKind::Memory);
    return m_iopSubsystem ? m_iopSubsystem->allocateMemory(size, alignment) : 0u;
}

bool PS2Runtime::freeIopMemory(uint32_t address)
{
    auto sync = m_iopHost->syncIop(PS2IopHostAdapter::IopSyncKind::Memory);
    return m_iopSubsystem && m_iopSubsystem->freeMemory(address);
}

bool PS2Runtime::readIopMemory(uint32_t address, void *destination, size_t size) const
{
    auto sync = m_iopHost->syncIop(PS2IopHostAdapter::IopSyncKind::Memory);
    return m_iopSubsystem && m_iopSubsystem->readMemory(address, destination, size);
}

bool PS2Runtime::writeIopMemory(uint32_t address, const void *source, size_t size)
{
    auto sync = m_iopHost->syncIop(PS2IopHostAdapter::IopSyncKind::Memory);
    return m_iopSubsystem && m_iopSubsystem->writeMemory(address, source, size);
}

bool PS2Runtime::zeroIopMemory(uint32_t address, size_t size)
{
    auto sync = m_iopHost->syncIop(PS2IopHostAdapter::IopSyncKind::Memory);
    return m_iopSubsystem && m_iopSubsystem->zeroMemory(address, size);
}

bool PS2Runtime::isIopMemoryRange(uint32_t address, size_t size) const
{
    return m_iopSubsystem && m_iopSubsystem->isMemoryRange(address, size);
}

// Diagnostic from god-of-war-recomp PR #12 (927c7b93), adapted to PR #18's StepContext.
// PS2X_VU1_BUDGET_DIAG=1 reports budget cut-offs; it does not raise the limit.
static void reportVu1Budget(const VU1Interpreter &vu1, const char *kind, uint32_t startPC)
{
    static const bool enabled = [] {
        const char *value = std::getenv("PS2X_VU1_BUDGET_DIAG");
        return value && *value && *value != '0';
    }();
    if (!enabled || !vu1.lastRunHitBudget()) return;
    static std::atomic<uint64_t> hits{0u};
    const uint64_t count = hits.fetch_add(1u, std::memory_order_relaxed) + 1u;
    if (count <= 32u || (count % 1024u) == 0u)
        std::fprintf(stderr, "[vu1-budget] %s start=0x%04X pc=0x%04X cycles=%llu hits=%llu\n",
                     kind, startPC, vu1.state().pc, static_cast<unsigned long long>(vu1.state().cycles),
                     static_cast<unsigned long long>(count));
}

bool PS2Runtime::syncCoreSubsystems()
{
    uint8_t *const rdram = m_memory.getRDRAM();
    uint8_t *const gsVram = m_memory.getGSVRAM();
    if (!rdram || !gsVram)
    {
        return false;
    }

    if (m_boundRdram == rdram && m_boundGSVram == gsVram)
    {
        return true;
    }

    m_gs.init(gsVram, static_cast<uint32_t>(PS2_GS_VRAM_SIZE), &m_memory.gs());
    if (ps2_pcsx2gs::Requested())
        ps2_pcsx2gs::Install(m_gs);
    // each stream keeps its GIF cursor, even when another PATH interrupts it.
    m_gifArbiter.reset();
    m_gifArbiter.setProcessPathPacketFn([this](GifPathId path, const uint8_t *data, uint32_t size)
                                    {
                                        // from the VU1 thread, to its GS thread when enabled.
                                        if (!m_memory.enqueueGsFront(path, data, size))
                                            m_gs.processGIFPacket(data, size, path);
                                    });
    m_memory.setGsFrontProcess([this](GifPathId path, const uint8_t *data, uint32_t size)
                               { m_gs.processGIFPacket(data, size, path); });
    m_memory.setGifArbiter(&m_gifArbiter);
    // with VIF1/VU1 on their thread, wake the EE when each submission ends (the DMAC does nothing else).
    m_memory.setVu1WorkerNotify([this]
                                  {
                                      if (m_eeScheduler)
                                          m_eeScheduler->postEvent(EeEvent{EeEventType::Dmac});
                                  });
    m_memory.setVu1MscalCallback([this](uint32_t startPC, uint32_t top, uint32_t itop)
                                 {
                                     // the EE scheduler is not queried from the VU1 thread.
                                     R5900Context *cpuContext = m_eeScheduler && !m_memory.onVu1WorkerThread()
                                                                    ? m_eeScheduler->currentContext()
                                                                    : nullptr;
                                     if (!cpuContext)
                                     {
                                         cpuContext = &m_cpuContext;
                                     }
                                     if (ps2_host_vu1::enabled())
                                     {
                                         ps2_host_vu1::mscal(startPC, top, itop, cpuContext->vu0_fbrst,
                                                             m_memory.getVU1CodeGeneration(), &cpuContext->vu0_vpu_stat);
                                         return;
                                     }
                                     m_vu1.state().dBitEnabled =
                                         (cpuContext->vu0_fbrst & (1u << 10)) != 0u;
                                     m_vu1.state().tBitEnabled =
                                         (cpuContext->vu0_fbrst & (1u << 11)) != 0u;
                                     m_vu1.execute(m_memory.getVU1Code(), PS2_VU1_CODE_SIZE,
                                                   m_memory.getVU1Data(), PS2_VU1_DATA_SIZE,
                                                   m_gs, &m_memory, startPC, top, itop, 65536);
                                     reportVu1Budget(m_vu1, "MSCAL", startPC);
                                     cpuContext->vu0_vpu_stat =
                                         (cpuContext->vu0_vpu_stat & ~0x0600u) |
                                         (m_vu1.state().stoppedByD ? 0x0200u : 0u) |
                                         (m_vu1.state().stoppedByT ? 0x0400u : 0u); });
    m_memory.setVu1MscntCallback([this](uint32_t top, uint32_t itop)
                                 {
                                     // the EE scheduler is not queried from the VU1 thread.
                                     R5900Context *cpuContext = m_eeScheduler && !m_memory.onVu1WorkerThread()
                                                                    ? m_eeScheduler->currentContext()
                                                                    : nullptr;
                                     if (!cpuContext)
                                     {
                                         cpuContext = &m_cpuContext;
                                     }
                                     if (ps2_host_vu1::enabled())
                                     {
                                         ps2_host_vu1::mscnt(top, itop, cpuContext->vu0_fbrst,
                                                             m_memory.getVU1CodeGeneration(), &cpuContext->vu0_vpu_stat);
                                         return;
                                     }
                                     m_vu1.state().dBitEnabled =
                                         (cpuContext->vu0_fbrst & (1u << 10)) != 0u;
                                     m_vu1.state().tBitEnabled =
                                         (cpuContext->vu0_fbrst & (1u << 11)) != 0u;
                                     m_vu1.resume(m_memory.getVU1Code(), PS2_VU1_CODE_SIZE,
                                                  m_memory.getVU1Data(), PS2_VU1_DATA_SIZE,
                                                  m_gs, &m_memory, top, itop, 65536);
                                     reportVu1Budget(m_vu1, "MSCNT", 0xFFFFu);
                                     cpuContext->vu0_vpu_stat =
                                         (cpuContext->vu0_vpu_stat & ~0x0600u) |
                                         (m_vu1.state().stoppedByD ? 0x0200u : 0u) |
                                         (m_vu1.state().stoppedByT ? 0x0400u : 0u); });
    resetIop();
    m_vu0.reset();
    m_vu1.reset();

    m_boundRdram = rdram;
    m_boundGSVram = gsVram;
    return true;
}

bool PS2Runtime::initialize(const char *title)
{
    try
    {
        if (!m_memory.initialize())
        {
            std::cerr << "Failed to initialize PS2 memory" << std::endl;
            return false;
        }

#if defined(PLATFORM_VITA)
        InitWindow(HOST_WINDOW_WIDTH, HOST_WINDOW_HEIGHT, title); // raylib vita does not support audio
#else
        SetConfigFlags(FLAG_WINDOW_RESIZABLE);
        g_hostWindowTitle = title ? title : "";
        InitWindow(HOST_WINDOW_WIDTH, HOST_WINDOW_HEIGHT, title);
#endif
        m_hostWindowOwned = IsWindowReady();
        if (!m_hostWindowOwned)
        {
            std::cerr << "Failed to create the runtime host window" << std::endl;
            return false;
        }
#if defined(__APPLE__) && !defined(PLATFORM_VITA)
        // Reused from Celosia: the hardware GS runs on its worker thread, so
        // give it a hidden OpenGL 3.3 core context sharing objects with the
        // raylib/GLFW window. CPU GS remains the fallback if sharing fails.
        if (const char *hardwareGs = std::getenv("PS2X_GS_HW");
            hardwareGs && *hardwareGs && *hardwareGs != '0')
        {
            glfwSetErrorCallback([](int code, const char *text)
                                 { std::cerr << "[gs:hw] GLFW error " << code << ": " << (text ? text : "") << std::endl; });
            glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 3);
            glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 3);
            glfwWindowHint(GLFW_OPENGL_PROFILE, GLFW_OPENGL_CORE_PROFILE);
            glfwWindowHint(GLFW_OPENGL_FORWARD_COMPAT, GLFW_TRUE);
            glfwWindowHint(GLFW_VISIBLE, GLFW_FALSE);
            GLFWwindow *mainWindow = glfwGetCurrentContext();
            if (mainWindow)
                g_hwGsGlfwContext = glfwCreateWindow(16, 16, "p3fes-gs", nullptr, mainWindow);
            glfwWindowHint(GLFW_VISIBLE, GLFW_TRUE);
            if (mainWindow)
                glfwMakeContextCurrent(mainWindow);
            if (g_hwGsGlfwContext)
                GSHwBackend::setContextProvider([] { glfwMakeContextCurrent(g_hwGsGlfwContext); });
            else
                std::cerr << "[gs:hw] could not create the shared GS OpenGL context; using CPU GS" << std::endl;
        }
#endif
#if defined(PLATFORM_VITA)
        // Celosia's hardware GS uses the one global vitaGL/GXM context. The
        // backend itself serializes GS/host access with ps2xVitaGlMutex(); the
        // provider only records that the context is ready before GS creation.
        const char *hardwareGs = std::getenv("PS2X_GS_HW");
        const bool useHardwareGs = hardwareGs && *hardwareGs && *hardwareGs != '0';
        if (useHardwareGs)
        {
            GSHwBackend::setContextProvider([] {});
            const char *direct = std::getenv("PS2X_GS_HW_DIRECT");
            if (direct && *direct && *direct != '0')
                GSHwBackend::setPresentHook([this](uint32_t texture, uint32_t width, uint32_t height)
                                            { m_hostPresentation->presentDirectTexture(texture, width, height); });
        }
#endif
        // the GPU backend can only share if the host already exists.
        m_hostPresentation->captureHostContext();
        if (!syncCoreSubsystems())
        {
            std::cerr << "Failed to bind runtime core subsystems" << std::endl;
            shutdownHostGraphics();
            return false;
        }
        m_hostPresentation->restoreHostContext();
#if !defined(PLATFORM_VITA)
        InitAudioDevice();
        m_audioBackend.setAudioReady(IsAudioDeviceReady());
        startSpu2Audio(m_iopSubsystem.get());
#else
        // Vita: the emulated SPU2 (sound effects, voices) is played only on request, PS2X_AUDIO=1.
        // It needs the game's sound driver modules, so they must not be listed in PS2X_IOP_SKIP_IRX.
        if (const char *setting = std::getenv("PS2X_AUDIO"); setting && setting[0] == '1')
        {
            InitAudioDevice();
            startSpu2Audio(m_iopSubsystem.get());
            std::fprintf(stderr, "[SPU2] Vita output %s\n", IsAudioDeviceReady() ? "on" : "failed: no audio device");
        }
#endif
        SetTargetFPS(60);
        // Escape is mapped to the pad's Circle button; don't let raylib treat it
        // as "close window".
        SetExitKey(KEY_NULL);
        if (m_debugUiInitCallback)
        {
            m_debugUiInitCallback(*this, m_debugUiUserData);
            m_debugUiInitialized = true;
        }

        return true;
    }
    catch (const std::exception &e)
    {
        std::cerr << "Failed to initialize PS2 runtime: " << e.what() << std::endl;
    }
    catch (...)
    {
        std::cerr << "Failed to initialize PS2 runtime: unknown exception" << std::endl;
    }

    shutdownHostGraphics(); // also cover errors after capturing WGL.
    return false;
}

void PS2Runtime::shutdownHostGraphics()
{
    if (!m_hostWindowOwned)
        return;
    m_hostPresentation->shutdown(m_gs);
#if defined(__APPLE__) && !defined(PLATFORM_VITA)
    GSHwBackend::setContextProvider({});
    if (g_hwGsGlfwContext)
    {
        glfwDestroyWindow(g_hwGsGlfwContext);
        g_hwGsGlfwContext = nullptr;
    }
#elif defined(PLATFORM_VITA)
    GSHwBackend::setPresentHook(nullptr);
#endif
    if (IsWindowReady())
        CloseWindow();
    m_hostWindowOwned = false;
}

bool PS2Runtime::loadELF(const std::string &elfPath)
{
    configureIoPathsFromElf(elfPath);

    std::ifstream file(elfPath, std::ios::binary);
    if (!file)
    {
        std::cerr << "Failed to open ELF file: " << elfPath << std::endl;
        return false;
    }

    file.seekg(0, std::ios::end);
    const std::streamoff fileSize = file.tellg();
    if (fileSize < static_cast<std::streamoff>(sizeof(ElfHeader)))
    {
        std::cerr << "ELF file is too small: " << elfPath << std::endl;
        return false;
    }
    file.seekg(0, std::ios::beg);

    ElfHeader header{};
    if (!file.read(reinterpret_cast<char *>(&header), sizeof(header)))
    {
        std::cerr << "Failed to read ELF header from: " << elfPath << std::endl;
        return false;
    }

    if (header.magic != ELF_MAGIC)
    {
        std::cerr << "Invalid ELF magic number" << std::endl;
        return false;
    }

    if (header.elf_class != 1u || header.endianness != 1u)
    {
        std::cerr << "Unsupported ELF format (expected 32-bit little-endian)." << std::endl;
        return false;
    }

    if (header.machine != EM_MIPS || header.type != ET_EXEC)
    {
        std::cerr << "Not a MIPS executable ELF file" << std::endl;
        return false;
    }

    if (header.phnum != 0u && header.phentsize < sizeof(ProgramHeader))
    {
        std::cerr << "Unsupported ELF program-header entry size: " << header.phentsize << std::endl;
        return false;
    }

    const uint64_t programHeaderTableEnd =
        static_cast<uint64_t>(header.phoff) +
        static_cast<uint64_t>(header.phnum) * static_cast<uint64_t>(header.phentsize);
    if (programHeaderTableEnd > static_cast<uint64_t>(fileSize))
    {
        std::cerr << "ELF program-header table is out of range." << std::endl;
        return false;
    }

    m_cpuContext.pc = header.entry;
    m_debugPc.store(m_cpuContext.pc, std::memory_order_relaxed);

    uint32_t maxLoadedRdramEnd = kGuestHeapDefaultBase;
    uint32_t moduleBase = std::numeric_limits<uint32_t>::max();
    uint32_t moduleEnd = 0u;
    bool loadedAnySegment = false;

    for (uint16_t i = 0; i < header.phnum; i++)
    {
        const uint64_t phOffset =
            static_cast<uint64_t>(header.phoff) +
            static_cast<uint64_t>(i) * static_cast<uint64_t>(header.phentsize);
        if (phOffset + sizeof(ProgramHeader) > static_cast<uint64_t>(fileSize))
        {
            std::cerr << "ELF program header " << i << " is out of range." << std::endl;
            return false;
        }

        ProgramHeader ph{};
        file.seekg(static_cast<std::streamoff>(phOffset), std::ios::beg);
        if (!file.read(reinterpret_cast<char *>(&ph), sizeof(ph)))
        {
            std::cerr << "Failed to read ELF program header " << i << std::endl;
            return false;
        }

        if (ph.type != PT_LOAD || ph.memsz == 0u)
        {
            continue;
        }

        if (ph.filesz > ph.memsz)
        {
            std::cerr << "ELF segment " << i << " has filesz > memsz." << std::endl;
            return false;
        }

        const uint64_t segmentFileEnd = static_cast<uint64_t>(ph.offset) + static_cast<uint64_t>(ph.filesz);
        if (segmentFileEnd > static_cast<uint64_t>(fileSize))
        {
            std::cerr << "ELF segment " << i << " exceeds file bounds." << std::endl;
            return false;
        }

        const bool scratch =
            ph.vaddr >= PS2_SCRATCHPAD_BASE &&
            ph.vaddr < (PS2_SCRATCHPAD_BASE + PS2_SCRATCHPAD_SIZE);

        uint32_t physAddr = 0u;
        try
        {
            physAddr = m_memory.translateAddress(ph.vaddr);
        }
        catch (const std::exception &e)
        {
            std::cerr << "Failed to translate ELF segment " << i
                      << " virtual address 0x" << std::hex << ph.vaddr
                      << std::dec << ": " << e.what() << std::endl;
            return false;
        }
        const uint64_t regionSize = scratch ? static_cast<uint64_t>(PS2_SCRATCHPAD_SIZE)
                                            : static_cast<uint64_t>(PS2_RAM_SIZE);
        const uint64_t segmentMemEnd = static_cast<uint64_t>(physAddr) + static_cast<uint64_t>(ph.memsz);
        if (segmentMemEnd > regionSize)
        {
            std::cerr << "ELF segment " << i << " exceeds "
                      << (scratch ? "scratchpad" : "RDRAM")
                      << " bounds (vaddr=0x" << std::hex << ph.vaddr
                      << " memsz=0x" << ph.memsz << std::dec << ")." << std::endl;
            return false;
        }

        uint8_t *destBase = scratch ? m_memory.getScratchpad() : m_memory.getRDRAM();
        if (!destBase)
        {
            std::cerr << "ELF segment " << i << " has no destination memory backing." << std::endl;
            return false;
        }

        uint8_t *dest = destBase + physAddr;
        if (ph.filesz > 0u)
        {
            file.seekg(static_cast<std::streamoff>(ph.offset), std::ios::beg);
            if (!file.read(reinterpret_cast<char *>(dest), ph.filesz))
            {
                std::cerr << "Failed to read ELF segment " << i << " payload." << std::endl;
                return false;
            }
        }

        if (ph.memsz > ph.filesz)
        {
            std::memset(dest + ph.filesz, 0, ph.memsz - ph.filesz);
        }

        RUNTIME_LOG("Loading segment: 0x" << std::hex << ph.vaddr
                                          << " - 0x" << (static_cast<uint64_t>(ph.vaddr) + static_cast<uint64_t>(ph.memsz))
                                          << " (filesz: 0x" << ph.filesz
                                          << ", memsz: 0x" << ph.memsz << ")"
                                          << std::dec << std::endl);

        if (!scratch)
        {
            maxLoadedRdramEnd = std::max(maxLoadedRdramEnd, static_cast<uint32_t>(segmentMemEnd));
        }

        if (ph.flags & 0x1u) // PF_X
        {
            const uint64_t execEnd = static_cast<uint64_t>(ph.vaddr) + static_cast<uint64_t>(ph.filesz);
            if (execEnd <= std::numeric_limits<uint32_t>::max())
            {
                m_memory.registerCodeRegion(ph.vaddr, static_cast<uint32_t>(execEnd));
            }
        }

        loadedAnySegment = true;
        moduleBase = std::min(moduleBase, ph.vaddr);
        const uint64_t segmentVirtualEnd = static_cast<uint64_t>(ph.vaddr) + static_cast<uint64_t>(ph.memsz);
        const uint32_t clampedVirtualEnd =
            (segmentVirtualEnd > std::numeric_limits<uint32_t>::max())
                ? std::numeric_limits<uint32_t>::max()
                : static_cast<uint32_t>(segmentVirtualEnd);
        moduleEnd = std::max(moduleEnd, clampedVirtualEnd);
    }

    if (!loadedAnySegment)
    {
        std::cerr << "ELF contains no loadable PT_LOAD segments." << std::endl;
        return false;
    }

    if (maxLoadedRdramEnd > PS2_RAM_SIZE)
    {
        maxLoadedRdramEnd = PS2_RAM_SIZE;
    }

    const uint32_t paddedEnd = (maxLoadedRdramEnd > (PS2_RAM_SIZE - kGuestHeapSafetyPad))
                                   ? PS2_RAM_SIZE
                                   : (maxLoadedRdramEnd + kGuestHeapSafetyPad);
    const uint32_t suggestedHeapBase = alignGuestHeapValue(paddedEnd, kGuestHeapDefaultAlignment);
    {
        std::lock_guard<std::mutex> lock(m_guestHeapMutex);
        if (!m_guestHeapConfigured)
        {
            const uint32_t hardLimit = std::min(kGuestHeapHardLimit, PS2_RAM_SIZE);
            m_guestHeapSuggestedBase = std::min(suggestedHeapBase, hardLimit);
            m_guestHeapBase = m_guestHeapSuggestedBase;
            m_guestHeapEnd = m_guestHeapSuggestedBase;
            m_guestHeapLimit = hardLimit;
        }
    }
    {
        std::lock_guard<std::mutex> lock(m_asyncCallbackStackMutex);
        const uint32_t hardLimit = std::min(kGuestHeapHardLimit, PS2_RAM_SIZE);
        m_asyncCallbackStackFloor = std::min(std::max(hardLimit, suggestedHeapBase), PS2_RAM_SIZE);
        m_asyncCallbackStackTop = PS2_RAM_SIZE;

#if defined(PLATFORM_VITA)
        // SetupThread(stack=-1) places Persona 3's main EE stack at the top of
        // guest RAM. Vita cannot rely on the desktop launcher exporting
        // PS2X_CALLBACK_STACK_TOP, so keep interrupt/RPC callback frames in the
        // same known-safe low-memory window used by the Mac launch config.
        // The ELF starts at 0x00100008, leaving 0x00090000-0x00100000 clear.
        m_asyncCallbackStackFloor = 0x00090000u;
        m_asyncCallbackStackTop = 0x00100000u;
#endif

        // Experiment: by default callback/interrupt invocation stacks are carved
        // from the top of RAM, which is also where SetupThread(stack=-1) puts the
        // main thread's stack, so handler frames can overwrite live main-thread
        // frames. PS2X_CALLBACK_STACK_TOP (and optional _FLOOR) move them elsewhere.
        if (const char *topEnv = std::getenv("PS2X_CALLBACK_STACK_TOP"); topEnv && *topEnv)
        {
            const uint32_t top = static_cast<uint32_t>(std::strtoul(topEnv, nullptr, 0)) & ~0xFu;
            uint32_t floor = top > 0x70000u ? top - 0x70000u : 0u;
            if (const char *floorEnv = std::getenv("PS2X_CALLBACK_STACK_FLOOR"); floorEnv && *floorEnv)
            {
                floor = static_cast<uint32_t>(std::strtoul(floorEnv, nullptr, 0));
            }
            if (top != 0u && top <= PS2_RAM_SIZE && floor < top)
            {
                m_asyncCallbackStackTop = top;
                m_asyncCallbackStackFloor = floor;
                std::fprintf(stderr, "[callback-stacks] region moved to 0x%08X-0x%08X\n", floor, top);
                std::fflush(stderr);
            }
        }
    }

    LoadedModule module;
    module.name = elfPath.substr(elfPath.find_last_of("/\\") + 1);
    module.baseAddress = (moduleBase == std::numeric_limits<uint32_t>::max()) ? 0x00100000u : moduleBase;
    module.size = (moduleEnd > module.baseAddress) ? static_cast<size_t>(moduleEnd - module.baseAddress) : 0u;
    module.active = true;

    m_loadedModules.push_back(module);

    uint32_t elfCrc32 = 0u;
    const bool elfCrc32Valid = computeFileCrc32(elfPath, elfCrc32);
    if (!elfCrc32Valid)
    {
        std::cerr << "[ps2xIOP] failed to compute ELF CRC32 for '" << elfPath << "'" << std::endl;
    }
    // Persona 3 FES (SLUS-21621) with only its data changed, e.g. a fan translation: the recompiled code is the
    // original's whatever the file holds, so when the code range 0x100008..0x5A1D4C (every recompiled function,
    // no strings) matches the original byte for byte, identify the ELF as the original so the game's overrides
    // and ROM0 profile still apply. The data tool (web/lib/elf.js) uses the same range and rejects code patches.
    {
        constexpr uint32_t kP3fesElfCrc = 0x9B2AF129u;
        constexpr uint32_t kP3fesCodeBegin = 0x00100008u;
        constexpr uint32_t kP3fesCodeEnd = 0x005A1D4Cu;
        constexpr uint32_t kP3fesCodeCrc = 0x14056C10u;
        if (elfCrc32Valid && elfCrc32 != kP3fesElfCrc && m_cpuContext.pc >= kP3fesCodeBegin &&
            m_cpuContext.pc < kP3fesCodeEnd && kP3fesCodeEnd <= PS2_RAM_SIZE)
        {
            uint32_t table[256];
            for (uint32_t i = 0; i < 256u; ++i)
            {
                uint32_t v = i;
                for (uint32_t bit = 0; bit < 8u; ++bit)
                    v = (v & 1u) ? (0xEDB88320u ^ (v >> 1u)) : (v >> 1u);
                table[i] = v;
            }
            const uint8_t *ram = m_memory.getRDRAM();
            uint32_t crc = 0xFFFFFFFFu;
            for (uint32_t a = kP3fesCodeBegin; a < kP3fesCodeEnd; ++a)
                crc = table[(crc ^ ram[a]) & 0xFFu] ^ (crc >> 8u);
            crc ^= 0xFFFFFFFFu;
            if (crc == kP3fesCodeCrc)
            {
                std::fprintf(stderr,
                             "[elf] CRC32 0x%08X: modified SLUS-21621 with original code, data changes are used; "
                             "identified as 0x%08X\n",
                             elfCrc32, kP3fesElfCrc);
                std::fflush(stderr);
                elfCrc32 = kP3fesElfCrc;
            }
        }
    }
    ps2x::iop::GameIdentity identity;
    identity.elfName = module.name;
    identity.entryPoint = m_cpuContext.pc;
    identity.crc32 = elfCrc32;
    std::string romError;
    if (!m_romDevice.configure(identity, &romError))
    {
        std::cerr << "[ROM0] failed to configure profile: " << romError << std::endl;
        return false;
    }

    {
        auto sync = m_iopHost->syncIop(PS2IopHostAdapter::IopSyncKind::Reset);
        m_iopSubsystem->reset();
    }

    ps2_game_overrides::applyMatching(*this,
                                      elfPath,
                                      m_cpuContext.pc,
                                      elfCrc32,
                                      elfCrc32Valid);

    RUNTIME_LOG("ELF file loaded successfully. Entry point: 0x" << std::hex << m_cpuContext.pc << std::dec);
    return true;
}

const PS2Runtime::IoPaths &PS2Runtime::getIoPaths()
{
    return runtimeIoPaths();
}

void PS2Runtime::setIoPaths(const IoPaths &paths)
{
    IoPaths normalized = paths;
    normalized.elfPath = normalizeAbsolutePath(normalized.elfPath);
    normalized.elfDirectory = normalizeAbsolutePath(normalized.elfDirectory);
    normalized.hostRoot = normalizeAbsolutePath(normalized.hostRoot);
    normalized.cdRoot = normalizeAbsolutePath(normalized.cdRoot);
    normalized.mcRoot = normalizeAbsolutePath(normalized.mcRoot);
    normalized.cdImage = normalizeAbsolutePath(normalized.cdImage);

    if (normalized.elfDirectory.empty() && !normalized.elfPath.empty())
    {
        normalized.elfDirectory = normalized.elfPath.parent_path();
    }

    if (normalized.hostRoot.empty())
    {
        normalized.hostRoot = normalized.elfDirectory;
    }
    if (normalized.cdRoot.empty())
    {
        normalized.cdRoot = normalized.elfDirectory;
    }
    if (normalized.mcRoot.empty())
    {
        normalized.mcRoot = normalized.elfDirectory / "mc0";
    }

    runtimeIoPaths() = normalized;
}

void PS2Runtime::configureIoPathsFromElf(const std::string &elfPath)
{
    IoPaths paths = runtimeIoPaths();
    paths.elfPath = normalizeAbsolutePath(std::filesystem::path(elfPath));
    if (!paths.elfPath.empty())
    {
        paths.elfDirectory = paths.elfPath.parent_path();
    }

    if (!paths.elfDirectory.empty())
    {
        paths.hostRoot = paths.elfDirectory;
        paths.cdRoot = paths.elfDirectory;
        paths.mcRoot = paths.elfDirectory / "mc0";
    }

    setIoPaths(paths);
}

namespace
{
    PS2RecompiledFunctionTable g_functionTable;
}

void ps2SetRecompiledFunctionTable(const PS2RecompiledFunctionTable &table)
{
    g_functionTable = table;
}

namespace
{
    bool generatedFunctionTableSlot(uint32_t address, uint32_t &slot)
    {
        if ((address & 3u) != 0u || g_functionTable.slotCount == 0u)
        {
            return false;
        }

        if (address < g_functionTable.base || address >= g_functionTable.end)
        {
            return false;
        }

        const uint32_t offset = address - g_functionTable.base;
        slot = offset >> 2;
        return slot < g_functionTable.slotCount;
    }
}

#if defined(PLATFORM_VITA)
#include <psp2/kernel/threadmgr.h>
extern "C" { int ps2x_vita_game_thread = 0; }
#endif
#if defined(PLATFORM_VITA) && defined(PS2X_VITA_LIBPERF)
#include "../../platform/vita/vita_pmu.h"
#endif

// PS2X_EE_SAMPLE=1: a statistical profile of the EE thread that needs no
// debugger or kernel plugin (a retail PS Vita exposes no thread PCs to user
// code). The dispatcher publishes the guest function it is running, tagged
// when the function is a native replacement (override or HLE stub); a sampler
// thread reads that word 1000 times a second and prints a histogram every
// five seconds. Direct calls publish their target only in a build compiled
// with PS2X_EE_SAMPLE_BUILD (see PS2_CALL_DIRECT); in a normal build their
// time is charged to the last function that went through the dispatcher.
// Forcing every call through the dispatcher instead is not an option on the
// console: it dropped the game to one vblank per second.
std::atomic<uint32_t> g_ps2EeSampleCurrent{0u};
extern std::atomic<uint64_t> g_ps2FrameSeq; // EeScheduler.cpp (PS2X_FRAME_HIST=1)
namespace ps2_ee_sample
{
    std::atomic<uint32_t> &g_current = g_ps2EeSampleCurrent;
    std::unordered_set<uint32_t> g_nativeTargets; // filled during startup registration

    bool enabled() noexcept
    {
        static const bool on = []
        {
            const char *value = std::getenv("PS2X_EE_SAMPLE");
            return value != nullptr && value[0] == '1';
        }();
        return on;
    }

    void samplerLoop()
    {
        std::unordered_map<uint32_t, uint32_t> counts;
        uint32_t total = 0u;
        auto next = std::chrono::steady_clock::now();
        // PS2X_EE_SAMPLE_FRAMES=<ms> (with PS2X_FRAME_HIST=1): also one [ee-frame] line per game frame whose samples
        // reach <ms> (the sampler ticks every ms), with its busiest functions; "wait" samples are the scheduler's pacing /
        // event waits, so busy = samples - wait. Same seq as the [fdip] lines (PS2X_FRAME_LIST).
        static const uint32_t frameListMs = [] { const char *v = std::getenv("PS2X_EE_SAMPLE_FRAMES"); return v ? static_cast<uint32_t>(std::atol(v)) : 0u; }();
        std::unordered_map<uint32_t, uint32_t> frameCounts;
        uint64_t frameSeq = g_ps2FrameSeq.load(std::memory_order_relaxed);
        uint32_t frameSamples = 0u, frameWait = 0u;
        for (;;)
        {
            next += std::chrono::milliseconds(1);
            std::this_thread::sleep_until(next);
            if (frameListMs != 0u)
            {
                const uint64_t seq = g_ps2FrameSeq.load(std::memory_order_relaxed);
                if (seq != frameSeq)
                {
                    if (frameSamples >= frameListMs)
                    {
                        std::vector<std::pair<uint32_t, uint32_t>> fs(frameCounts.begin(), frameCounts.end());
                        std::sort(fs.begin(), fs.end(), [](const auto &a, const auto &b) { return a.second > b.second; });
                        char line[512];
                        int n = std::snprintf(line, sizeof(line), "[ee-frame] seq=%llu samples=%u wait=%u busy=%u top:", static_cast<unsigned long long>(frameSeq),
                                              frameSamples, frameWait, frameSamples - frameWait);
                        for (size_t i = 0; i < fs.size() && i < 8 && n > 0 && n < static_cast<int>(sizeof(line)) - 40; ++i)
                            n += std::snprintf(line + n, sizeof(line) - n, " %08X%s=%u", fs[i].first & ~3u, (fs[i].first & 1u) != 0u ? "n" : "", fs[i].second);
                        std::fprintf(stderr, "%s\n", line);
                    }
                    frameCounts.clear();
                    frameSamples = frameWait = 0u;
                    frameSeq = seq;
                }
                const uint32_t cur = g_current.load(std::memory_order_relaxed);
                ++frameSamples;
                if (cur >= 0xFFFFFF00u) ++frameWait; else ++frameCounts[cur];
            }
            ++counts[g_current.load(std::memory_order_relaxed)];
            if (++total < 5000u)
                continue;
            std::vector<std::pair<uint32_t, uint32_t>> sorted(counts.begin(), counts.end());
            std::sort(sorted.begin(), sorted.end(), [](const auto &a, const auto &b) { return a.second > b.second; });
            uint32_t native = 0u;
            for (const auto &[word, n] : sorted)
                if ((word & 1u) != 0u)
                    native += n;
            std::fprintf(stderr, "[ee-sample] total=%u native=%u functions=%u\n", total, native, static_cast<unsigned>(sorted.size()));
            // PS2X_EE_SAMPLE_TOP=n: how many functions each window lists (default 40).
            static const size_t top = [] {
                const char *value = std::getenv("PS2X_EE_SAMPLE_TOP");
                const long parsed = value ? std::atol(value) : 40;
                return static_cast<size_t>(parsed > 0 && parsed <= 4000 ? parsed : 40);
            }();
            for (size_t i = 0; i < sorted.size() && i < top; ++i)
                std::fprintf(stderr, "[ee-sample] pc=%08X n=%u%s\n", sorted[i].first & ~3u, sorted[i].second,
                             (sorted[i].first & 1u) != 0u ? " native" : "");
            counts.clear();
            total = 0u;
        }
    }

    void startOnce()
    {
        static const bool started = []
        {
            std::thread(samplerLoop).detach();
            return true;
        }();
        (void)started;
    }

    struct Scope
    {
        uint32_t previous;
        explicit Scope(uint32_t targetPc) noexcept
            : previous(g_current.exchange(targetPc | (g_nativeTargets.contains(targetPc) ? 1u : 0u),
                                          std::memory_order_relaxed))
        {
        }
        ~Scope() { g_current.store(previous, std::memory_order_relaxed); }
    };
}

bool PS2Runtime::replaceFunction(uint32_t address, RecompiledFunction func)
{
    uint32_t slot = 0u;
    ps2_ee_sample::g_nativeTargets.insert(address);
    if (!generatedFunctionTableSlot(address, slot))
    {
        std::cerr << "[function-table] cannot replace guest PC 0x" << std::hex << address
                  << ": outside generated dense table [0x" << g_functionTable.base
                  << ", 0x" << g_functionTable.end << ")"
                  << std::dec << std::endl;
        return false;
    }

    if (ee_fibers::kStackCode && g_functionTable.table[slot] == nullptr)
        std::fprintf(stderr, "[function-table] 0x%08X is not the start of a function: a hook there only runs if something jumps to it\n", address);
    g_functionTable.table[slot] = func;
    return true;
}

bool PS2Runtime::registerFunction(uint32_t address, RecompiledFunction func)
{
    return replaceFunction(address, func);
}

bool PS2Runtime::hasFunction(uint32_t address) const
{
    uint32_t slot = 0u;
    return generatedFunctionTableSlot(address, slot) && g_functionTable.table[slot] != nullptr;
}

const char *describeGuestBranchKind(PS2Runtime::GuestBranchKind kind)
{
    switch (kind)
    {
    case PS2Runtime::GuestBranchKind::DirectJump:
        return "DirectJump";
    case PS2Runtime::GuestBranchKind::DirectCall:
        return "DirectCall";
    case PS2Runtime::GuestBranchKind::IndirectJump:
        return "IndirectJump";
    case PS2Runtime::GuestBranchKind::IndirectCall:
        return "IndirectCall";
    case PS2Runtime::GuestBranchKind::Return:
        return "Return";
    default:
        return "Unknown";
    }
}

PS2Runtime::RecompiledFunction PS2Runtime::lookupFunction(uint32_t address)
{
    if (branchRingEnabled())
        pushDispatchPc(address);

    uint32_t slot = 0u;
    if (generatedFunctionTableSlot(address, slot))
    {
        RecompiledFunction fn = g_functionTable.table[slot];
        if (fn != nullptr)
        {
            return fn;
        }
    }

    std::cerr << "Error: No exact recompiled function for guest PC 0x" << std::hex << address
              << " tableBase=0x" << g_functionTable.base
              << " tableEnd=0x" << g_functionTable.end
              << " codeRegion=" << (m_memory.isCodeAddress(address) ? "yes" : "no")
              << " trace=" << formatDispatchHistory()
              << std::dec << std::endl;

    static RecompiledFunction missingFunction = [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t badPc = ctx->pc;
        runtime->reportMissingFunction(rdram,
                                       ctx,
                                       badPc,
                                       0u,
                                       PS2Runtime::GuestBranchKind::IndirectJump,
                                       "dispatch");
    };

    return missingFunction;
}

void PS2Runtime::setMissingFunctionPolicy(MissingFunctionPolicy policy)
{
    m_missingFunctionPolicy.store(static_cast<uint32_t>(policy), std::memory_order_release);
}

PS2Runtime::MissingFunctionPolicy PS2Runtime::missingFunctionPolicy() const
{
    return static_cast<MissingFunctionPolicy>(m_missingFunctionPolicy.load(std::memory_order_acquire));
}

void PS2Runtime::resetMissingFunctionReportOnce()
{
    m_missingFunctionReported.store(false, std::memory_order_release);
}

void PS2Runtime::reportMissingFunction(uint8_t *rdram,
                                       R5900Context *ctx,
                                       uint32_t targetPc,
                                       uint32_t sourcePc,
                                       GuestBranchKind kind,
                                       const char *debugName)
{
    const MissingFunctionPolicy policy = missingFunctionPolicy();
    bool firstReport = !m_missingFunctionReported.exchange(true, std::memory_order_acq_rel);
    // Debug aid: PS2X_REPORT_ALL_BRANCHES=1 logs every bad branch (capped),
    // not just the first one, so an early benign report can't hide later ones.
    {
        static const bool s_reportAll = []()
        {
            const char *env = std::getenv("PS2X_REPORT_ALL_BRANCHES");
            return env && *env && *env != '0';
        }();
        static std::atomic<uint32_t> s_reportCount{0u};
        if (s_reportAll && s_reportCount.fetch_add(1u, std::memory_order_relaxed) < 500u)
        {
            firstReport = true;
        }
    }

    const uint32_t pc = ctx->pc;
    const uint32_t ra = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[31], 0));
    const uint32_t sp = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[29], 0));
    const uint32_t gp = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[28], 0));
    const uint32_t a0 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[4], 0));
    const uint32_t a1 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[5], 0));
    const uint32_t a2 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[6], 0));
    const uint32_t a3 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[7], 0));
    const uint32_t s0 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[16], 0));
    const uint32_t s1 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[17], 0));
    const uint32_t v0 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[2], 0));
    const uint32_t v1 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[3], 0));

    auto readGuestU32At = [rdram](uint32_t addr, uint32_t &out) -> bool
    {
        // TODO this !rdram exist only because of test fix those test later
        if (!rdram || addr > PS2_RAM_SIZE - sizeof(uint32_t))
        {
            out = 0u;
            return false;
        }

        std::memcpy(&out, rdram + addr, sizeof(uint32_t));
        return true;
    };

    auto readGuestU32Offset = [&readGuestU32At](uint32_t base, uint32_t offset, uint32_t &out) -> bool
    {
        if (base > PS2_RAM_SIZE - sizeof(uint32_t) || offset > PS2_RAM_SIZE - sizeof(uint32_t) - base)
        {
            out = 0u;
            return false;
        }

        return readGuestU32At(base + offset, out);
    };

    uint32_t a0Word0 = 0u;
    uint32_t a0Word4 = 0u;
    uint32_t a0Word8 = 0u;
    uint32_t a0WordC = 0u;
    const bool a0Readable =
        readGuestU32Offset(a0, 0x00u, a0Word0) &&
        readGuestU32Offset(a0, 0x04u, a0Word4) &&
        readGuestU32Offset(a0, 0x08u, a0Word8) &&
        readGuestU32Offset(a0, 0x0cu, a0WordC);

    uint32_t s0Word0 = 0u;
    uint32_t s0Word4 = 0u;
    uint32_t s0Word8 = 0u;
    uint32_t s0WordC = 0u;
    const bool s0Readable =
        readGuestU32Offset(s0, 0x00u, s0Word0) &&
        readGuestU32Offset(s0, 0x04u, s0Word4) &&
        readGuestU32Offset(s0, 0x08u, s0Word8) &&
        readGuestU32Offset(s0, 0x0cu, s0WordC);

    uint32_t recordWord0 = 0u;
    uint32_t recordWord4 = 0u;
    uint32_t recordWord8 = 0u;
    uint32_t recordWordC = 0u;
    const bool recordReadable =
        s0Readable && s0Word4 != 0u &&
        readGuestU32Offset(s0Word4, 0x00u, recordWord0) &&
        readGuestU32Offset(s0Word4, 0x04u, recordWord4) &&
        readGuestU32Offset(s0Word4, 0x08u, recordWord8) &&
        readGuestU32Offset(s0Word4, 0x0cu, recordWordC);

    uint32_t vtableSlot0 = 0u;
    uint32_t vtableSlot4 = 0u;
    uint32_t vtableSlot8 = 0u;
    uint32_t vtableSlotC = 0u;
    const bool vtableReadable =
        a0Readable && a0Word0 != 0u &&
        readGuestU32Offset(a0Word0, 0x00u, vtableSlot0) &&
        readGuestU32Offset(a0Word0, 0x04u, vtableSlot4) &&
        readGuestU32Offset(a0Word0, 0x08u, vtableSlot8) &&
        readGuestU32Offset(a0Word0, 0x0cu, vtableSlotC);

    if (firstReport)
    {
        std::ostringstream oss;
        oss << "[guest-branch:missing-target] kind=" << describeGuestBranchKind(kind)
            << " op=" << (debugName ? debugName : "<unknown>")
            << " source=0x" << std::hex << sourcePc
            << " target=0x" << targetPc
            << " pc=0x" << pc
            << " ra=0x" << ra
            << " sp=0x" << sp
            << " gp=0x" << gp
            << " a0=0x" << a0
            << " a1=0x" << a1
            << " a2=0x" << a2
            << " a3=0x" << a3
            << " s0=0x" << s0
            << " s1=0x" << s1
            << " v0=0x" << v0
            << " v1=0x" << v1
            << " a0Readable=" << (a0Readable ? "yes" : "no")
            << " a0[0]=0x" << a0Word0
            << " a0[4]=0x" << a0Word4
            << " a0[8]=0x" << a0Word8
            << " a0[c]=0x" << a0WordC
            << " s0Readable=" << (s0Readable ? "yes" : "no")
            << " s0[0]=0x" << s0Word0
            << " s0[4]=0x" << s0Word4
            << " s0[8]=0x" << s0Word8
            << " s0[c]=0x" << s0WordC
            << " recordReadable=" << (recordReadable ? "yes" : "no")
            << " record[0]=0x" << recordWord0
            << " record[4]=0x" << recordWord4
            << " record[8]=0x" << recordWord8
            << " record[c]=0x" << recordWordC
            << " vtableReadable=" << (vtableReadable ? "yes" : "no")
            << " vtbl[0]=0x" << vtableSlot0
            << " vtbl[4]=0x" << vtableSlot4
            << " vtbl[8]=0x" << vtableSlot8
            << " vtbl[c]=0x" << vtableSlotC
            << " codeRegion=" << (m_memory.isCodeAddress(targetPc) ? "yes" : "no")
            << " policy=" << static_cast<uint32_t>(policy)
            << " trace=" << formatDispatchHistory()
            << std::dec;

        static std::mutex s_missingFunctionLogMutex;
        {
            std::lock_guard<std::mutex> lock(s_missingFunctionLogMutex);
            std::cerr << oss.str() << std::endl;
        }
    }

    if (firstReport && policy == MissingFunctionPolicy::BreakOnce)
    {
#if defined(_MSC_VER)
        __debugbreak();
#endif // TODO others breakpoints
    }

    if (ctx)
    {
        ctx->pc = targetPc;
    }

    if (policy == MissingFunctionPolicy::Stop)
    {
        requestStop();
    }
}

// Optional branch history for diagnosing guest control-flow failures. Recording
// performs an atomic RMW for every transfer, so keep it off during normal play.
// This scalar is the entire cached setting: no other data is published with it.
// Relaxed loads therefore suffice and avoid an acquire barrier on every branch.
static constinit std::atomic<uint32_t> g_branchRingSetting{2u}; // 2 = not read yet

[[gnu::cold, gnu::noinline]] static uint32_t initializeBranchRingSetting() noexcept
{
    const char *value = std::getenv("PS2X_BRANCH_RING");
    const uint32_t enabled = value != nullptr && value[0] == '1' ? 1u : 0u;
    uint32_t expected = 2u;
    if (g_branchRingSetting.compare_exchange_strong(expected, enabled,
                                                  std::memory_order_relaxed,
                                                  std::memory_order_relaxed))
        return enabled;
    return expected; // Another first caller already cached the setting.
}

static bool branchRingEnabled() noexcept
{
    uint32_t setting = g_branchRingSetting.load(std::memory_order_relaxed);
    if (setting == 2u)
        setting = initializeBranchRingSetting();
    return setting != 0u;
}

struct BranchRecord { uint32_t src, dst, ra, kind; };
BranchRecord g_branchRing[256]; std::atomic<uint32_t> g_branchRingPos{0};
void dumpBranchRing(const char *why)
{
    if (!branchRingEnabled())
        return;
    uint32_t pos = g_branchRingPos.load();
    std::fprintf(stderr, "[branch-trace] %s, last branches (oldest first):\n", why);
    for (uint32_t i = 0; i < 256; ++i) {
        const BranchRecord &r = g_branchRing[(pos + i) & 255u];
        if (r.src == 0 && r.dst == 0) continue;
        std::fprintf(stderr, "  src=%08x dst=%08x ra=%08x kind=%u\n", r.src, r.dst, r.ra, r.kind);
    }
}
// The disabled trace path must not bring streams, maps, formatting buffers or
// their initialization guards into the inter-function dispatch hot path.
static constinit std::atomic<uint32_t> g_callTraceSetting{2u};

// PS2X_EE_TRACE_CALLS=addr[,addr...] or @file (hex address, optional label).
[[gnu::cold, gnu::noinline]] static void traceGuestBranch(uint8_t *rdram,
                                                        R5900Context *ctx,
                                                        uint32_t targetPc,
                                                        uint32_t sourcePc)
{
    static const std::unordered_map<uint32_t, std::string> traced = []()
    {
        std::unordered_map<uint32_t, std::string> out;
        const char *env = std::getenv("PS2X_EE_TRACE_CALLS");
        if (!env)
            return out;
        std::string all(env);
        if (!all.empty() && all[0] == '@')
        {
            std::ifstream in(all.substr(1));
            std::string line;
            while (std::getline(in, line))
            {
                if (line.empty())
                    continue;
                const uint32_t a = static_cast<uint32_t>(std::strtoul(line.c_str(), nullptr, 16));
                const size_t sp = line.find(' ');
                out[a] = sp == std::string::npos ? std::string() : line.substr(sp + 1);
            }
            return out;
        }
        size_t pos = 0;
        while (pos < all.size())
        {
            const size_t comma = all.find(',', pos);
            out[static_cast<uint32_t>(std::strtoul(all.substr(pos, comma - pos).c_str(), nullptr, 16))] = {};
            if (comma == std::string::npos)
                break;
            pos = comma + 1;
        }
        return out;
    }();
    // Initialization of traced publishes its own map through the local-static
    // guard. This scalar only skips future calls when that map is empty.
    if (g_callTraceSetting.load(std::memory_order_relaxed) == 2u)
        g_callTraceSetting.store(traced.empty() ? 0u : 1u, std::memory_order_relaxed);
    if (!traced.empty())
    {
        const auto hit = traced.find(targetPc);
        if (hit != traced.end())
        {
            static std::unordered_map<uint32_t, uint64_t> counts;
            const uint64_t n = ++counts[targetPc];
            auto str = [&](uint32_t a) -> std::string
            {
                std::string out;
                if ((a & 0x1FFFFFFFu) >= 0x100000u && (a & 0x1FFFFFFFu) < PS2_RAM_SIZE)
                    for (uint32_t i = 0; i < 48; ++i)
                    {
                        const char c = static_cast<char>(rdram[(a & 0x1FFFFFFFu) + i]);
                        if (c == 0)
                            break;
                        out.push_back((c >= 32 && c < 127) ? c : '.');
                    }
                return out;
            };
            if (n <= 4u)
            {
                if (std::getenv("PS2X_EE_TRACE_64"))
                    std::fprintf(stderr, "[ee-call64] %08X a0=%016llX a1=%016llX ra=%08X\n", targetPc,
                                 static_cast<unsigned long long>(GPR_U64(ctx, 4)), static_cast<unsigned long long>(GPR_U64(ctx, 5)),
                                 getRegU32(ctx, 31));
                std::fprintf(stderr, "[ee-call] %08X %s from %08X a0=%08X a1=%08X a2=%08X a3=%08X \"%s\" \"%s\"\n",
                             targetPc, hit->second.c_str(), sourcePc, getRegU32(ctx, 4), getRegU32(ctx, 5), getRegU32(ctx, 6), getRegU32(ctx, 7),
                             str(getRegU32(ctx, 4)).c_str(), str(getRegU32(ctx, 5)).c_str());
            }
            else if ((n & (n - 1u)) == 0u)
            {
                std::fprintf(stderr, "[ee-count] %08X %s n=%llu\n", targetPc, hit->second.c_str(),
                             static_cast<unsigned long long>(n));
            }
        }
    }
}

// PS2X_DCALL_DIAG=1: every 5 s, how many guest transfers went through the dispatcher per game frame
// (PS2X_PERF_DIAG=frames + PS2X_PERF_FRAME_PC count the frames): direct calls (jal) taken there although the EE budget
// was not exhausted (the table entry is a hook or wrapper rather than the generated symbol), direct calls taken there
// because the budget ran out, indirect calls (jalr) and jumps, plus the top targets of the first and third group and
// the targets whose callee came back without setting the PC (the dispatcher then supplies the return address: the
// hooks a direct-call fast path in PS2_CALL_DIRECT would have to keep working).
static std::unordered_map<uint32_t, uint64_t> g_pcFixTargets;
[[gnu::cold, gnu::noinline]] static void pcFixDiag(uint32_t targetPc) { ++g_pcFixTargets[targetPc]; }

[[gnu::cold, gnu::noinline]] static void directCallDiag(uint32_t targetPc, PS2Runtime::GuestBranchKind kind, bool budgetLeft)
{
    static std::unordered_map<uint32_t, uint64_t> hooked, indirect;
    static uint64_t budgetCalls = 0, hookedCalls = 0, indirectCalls = 0, jumps = 0;
    static auto last = std::chrono::steady_clock::now();
    static uint64_t lastFlips = 0;
    if (kind == PS2Runtime::GuestBranchKind::DirectCall)
    {
        if (budgetLeft)
        {
            ++hooked[targetPc];
            ++hookedCalls;
        }
        else
            ++budgetCalls;
    }
    else if (kind == PS2Runtime::GuestBranchKind::IndirectCall)
    {
        ++indirect[targetPc];
        ++indirectCalls;
    }
    else
        ++jumps;
    const auto now = std::chrono::steady_clock::now();
    if (std::chrono::duration<double>(now - last).count() < 5.0)
        return;
    const uint64_t flips = ps2_perf::guestFlips.load(std::memory_order_relaxed);
    const double frames = static_cast<double>(flips - lastFlips);
    const double inv = frames > 0 ? 1.0 / frames : 0.0;
    auto top = [&](std::unordered_map<uint32_t, uint64_t> &m, const char *label)
    {
        std::vector<std::pair<uint64_t, uint32_t>> v;
        for (const auto &e : m)
            v.push_back({e.second, e.first});
        std::sort(v.begin(), v.end(), [](const auto &l, const auto &r) { return l.first > r.first; });
        std::fprintf(stderr, "[dcall-%s]", label);
        for (size_t i = 0; i < v.size() && i < 15; ++i)
            std::fprintf(stderr, " %08X=%.1f", v[i].second, v[i].first * inv);
        std::fprintf(stderr, "\n");
        m.clear();
    };
    std::fprintf(stderr, "[dcall] frames=%.0f hooked/frame=%.1f budget/frame=%.1f indirect/frame=%.1f jumps/frame=%.1f top:",
                 frames, hookedCalls * inv, budgetCalls * inv, indirectCalls * inv, jumps * inv);
    {
        std::vector<std::pair<uint64_t, uint32_t>> v;
        for (const auto &e : hooked)
            v.push_back({e.second, e.first});
        std::sort(v.begin(), v.end(), [](const auto &l, const auto &r) { return l.first > r.first; });
        for (size_t i = 0; i < v.size() && i < 15; ++i)
            std::fprintf(stderr, " %08X=%.1f", v[i].second, v[i].first * inv);
        std::fprintf(stderr, "\n");
    }
    top(indirect, "indirect");
    top(g_pcFixTargets, "pcfix");
    hooked.clear();
    hookedCalls = budgetCalls = indirectCalls = jumps = 0;
    lastFlips = flips;
    last = now;
}

// Everything in dispatchGuestBranch that is only wanted by diagnostics is folded into one word that is computed once:
// the branch ring, call tracing, the EE sampler, the direct-call counters and the frame-trace build. The common path
// then reads one global instead of five settings, three function-local-static guards and a TLS slot.
static constinit std::atomic<uint32_t> g_dispatchDiagMask{2u}; // 2 = not computed yet
static constinit std::atomic<uint32_t> g_perfFramePc{0u};      // PS2X_PERF_FRAME_PC when frame counting is on

// PS2X_DISPATCH_AB=ab|legacy|lean (Vita with libperf, needs PS2X_PERF_DIAG=frames + PS2X_PERF_FRAME_PC): measures what the
// dispatcher's old per-call overhead cost inside ONE run. "legacy" adds, to every dispatched transfer, the operations the
// lean path no longer does (a thread-local counter, the function-local-static guards of the perf/sampler settings, the
// branch-ring and call-trace setting reads); "ab" alternates lean and legacy every PS2X_DISPATCH_AB_FRAMES (60) game
// frames and prints the game thread's instructions per game frame for each, so the comparison does not depend on two
// runs reaching the same scene state.
static constinit std::atomic<uint32_t> g_dispatchLegacy{0u};
#if defined(PLATFORM_VITA) && defined(PS2X_VITA_LIBPERF)
extern "C" int ps2x_vita_pmu_read_fast(uint32_t *instr, uint32_t *cycles);
#endif

[[gnu::noinline]] static void legacyDispatchOverhead(uint32_t targetPc)
{
    static thread_local volatile uint64_t s_legacySerial = 0u; // the old g_guestJumpSerial: an emulated-TLS call on the Vita
    s_legacySerial = s_legacySerial + 1u;
    // The old guestEntry(): countFrames() and the framePc static (two guard checks); not called itself, it would count
    // the frame twice.
    static const uint32_t s_framePcGuard = [] { return static_cast<uint32_t>(g_perfFramePc.load(std::memory_order_relaxed) + 1u); }();
    volatile bool sink = ps2_perf::countFrames() ^ (targetPc == s_framePcGuard) ^ ps2_ee_sample::enabled() ^
                         branchRingEnabled() ^ branchRingEnabled();
    (void)sink;
}

[[gnu::cold, gnu::noinline]] static void dispatchAbFrame()
{
    static const char *mode = std::getenv("PS2X_DISPATCH_AB");
    static const uint32_t segFrames = []
    {
        const char *v = std::getenv("PS2X_DISPATCH_AB_FRAMES");
        const long n = v ? std::strtol(v, nullptr, 10) : 60;
        return static_cast<uint32_t>(n > 0 ? n : 60);
    }();
    struct Acc { uint64_t instr = 0, frames = 0; };
    static Acc acc[2];
    static uint32_t inSeg = 0, state = 0, lastInstr = 0;
    static bool started = false;
    static const auto t0 = std::chrono::steady_clock::now();
    if (!started)
    {
        started = true;
        state = (mode && mode[0] == 'l' && mode[1] == 'e' && mode[2] == 'g') ? 1u : 0u;
        g_dispatchLegacy.store(state, std::memory_order_relaxed);
    }
    if (++inSeg < segFrames)
        return;
    inSeg = 0;
#if defined(PLATFORM_VITA) && defined(PS2X_VITA_LIBPERF)
    uint32_t instr = 0, cycles = 0;
    if (ps2x_vita_pmu_read_fast(&instr, &cycles))
    {
        static bool havePrev = false;
        if (havePrev)
        {
            const uint32_t delta = instr - lastInstr;
            acc[state].instr += delta;
            acc[state].frames += segFrames;
            std::fprintf(stderr, "[dispatch-ab] t=%.1f seg=%s %.3f Minstr/frame | lean %.3f (%llu frames) legacy %.3f (%llu frames)\n",
                         std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count(),
                         state ? "legacy" : "lean", delta / 1e6 / segFrames,
                         acc[0].frames ? acc[0].instr / 1e6 / acc[0].frames : 0.0, static_cast<unsigned long long>(acc[0].frames),
                         acc[1].frames ? acc[1].instr / 1e6 / acc[1].frames : 0.0, static_cast<unsigned long long>(acc[1].frames));
        }
        havePrev = true;
        lastInstr = instr;
    }
#endif
    if (mode && mode[0] == 'a')
    {
        state ^= 1u;
        g_dispatchLegacy.store(state, std::memory_order_relaxed);
    }
}

[[gnu::cold, gnu::noinline]] static uint32_t initializeDispatchDiagMask() noexcept
{
    uint32_t mask = 0u;
    if (branchRingEnabled())
        mask |= 1u;
    if (std::getenv("PS2X_EE_TRACE_CALLS") != nullptr)
        mask |= 2u; // traceGuestBranch resolves g_callTraceSetting itself on its first call
    else
        g_callTraceSetting.store(0u, std::memory_order_relaxed);
    if (ps2_ee_sample::enabled())
        mask |= 4u;
    if (std::getenv("PS2X_DCALL_DIAG") != nullptr)
        mask |= 8u;
    if (std::getenv("PS2X_DISPATCH_AB") != nullptr)
        mask |= 32u;
#if defined(PS2X_P3FES_FRAME_TRACE)
    mask |= 16u;
#endif
    if (ps2_perf::countFrames())
    {
        const char *value = std::getenv("PS2X_PERF_FRAME_PC");
        g_perfFramePc.store(value ? static_cast<uint32_t>(std::strtoul(value, nullptr, 0)) : 0u, std::memory_order_relaxed);
    }
    g_dispatchDiagMask.store(mask, std::memory_order_relaxed);
    return mask;
}

bool PS2Runtime::dispatchGuestBranch(uint8_t *rdram,
                                     R5900Context *ctx,
                                     uint32_t targetPc,
                                     uint32_t sourcePc,
                                     uint32_t fallthroughPc,
                                     GuestBranchKind kind,
                                     const char *debugName)
{
    uint32_t diagMask = g_dispatchDiagMask.load(std::memory_order_relaxed);
    if (__builtin_expect(diagMask == 2u, 0))
        diagMask = initializeDispatchDiagMask();

    ctx->pc = targetPc;
    const bool isCall = (kind == GuestBranchKind::DirectCall || kind == GuestBranchKind::IndirectCall);

    if (__builtin_expect(diagMask != 0u, 0))
    {
        if ((diagMask & 1u) != 0u)
        {
            const uint32_t k = g_branchRingPos.fetch_add(1) & 255u;
            g_branchRing[k] = {sourcePc, targetPc, ctx ? (uint32_t)_mm_cvtsi128_si32(ctx->r[31]) : 0u, (uint32_t)kind};
        }
        if ((diagMask & 8u) != 0u)
            directCallDiag(targetPc, kind, m_eeBudget > 8);
        if ((diagMask & 32u) != 0u)
        {
            if (targetPc == g_perfFramePc.load(std::memory_order_relaxed))
                dispatchAbFrame();
            if (g_dispatchLegacy.load(std::memory_order_relaxed) != 0u)
                legacyDispatchOverhead(targetPc);
        }
        if (g_callTraceSetting.load(std::memory_order_relaxed) != 0u)
            traceGuestBranch(rdram, ctx, targetPc, sourcePc);
    }

    // Every inter-function transfer is also a deterministic EE safe point.
    // Backward edges inside generated functions use eeCheckpointDue(), while
    // this charge bounds straight-line call chains that have no local loop.
    if (m_eeScheduler && eeCheckpointDue(EeScheduler::kGuestDispatchCycles))
    {
        return false;
    }

    if (!isCall)
    {
        bumpGuestJumpSerial();
        if (!hasFunction(targetPc))
        {
            reportMissingFunction(rdram, ctx, targetPc, sourcePc, kind, debugName);
            ctx->pc = targetPc;
            return false;
        }

        // A jump out of a generated function (jr through a function pointer, an unresolved jump table) is a guest
        // tail call. Run the target here, on top of the jumping function's host frame, and let the caller return
        // afterwards: when the target reaches the guest return address, every host caller above finds the PC it
        // expects and goes on. Returning to the scheduler instead emptied the host stack, and each caller then had to
        // be re-entered through its resume switch (RenderWare's pipeline callbacks did this ~20 times a frame, five
        // levels each). Only guest code on the EE thread gets here, so a plain counter bounds jump chains that never
        // return (state machines); past the bound, and when a checkpoint is due (above), the old path is taken.
        static const bool tailCalls = []
        {
            const char *v = std::getenv("PS2X_TAIL_CALLS");
            return !v || v[0] != '0';
        }();
        ctx->pc = targetPc;
        if (tailCalls && ee_fibers::tailDepth < 32)
        {
            struct DepthGuard
            {
                DepthGuard() { ++ee_fibers::tailDepth; }
                ~DepthGuard() { --ee_fibers::tailDepth; }
            } guard;
            RecompiledFunction tailFn = lookupFunction(targetPc);
            tailFn(rdram, ctx, this);
        }
        return false;
    }

    // One table read serves both the existence test and the call (hasFunction + lookupFunction read it twice).
    RecompiledFunction targetFn = nullptr;
    {
        uint32_t slot = 0u;
        if (generatedFunctionTableSlot(targetPc, slot))
            targetFn = g_functionTable.table[slot];
    }
    if (targetFn == nullptr)
    {
        reportMissingFunction(rdram, ctx, targetPc, sourcePc, kind, debugName);

        const MissingFunctionPolicy policy = missingFunctionPolicy();

        if (policy == MissingFunctionPolicy::SkipCallDebug && isCall)
        {
            ctx->pc = fallthroughPc;
            return true;
        }

        if (policy == MissingFunctionPolicy::ContinueToTarget)
        {
            ctx->pc = targetPc;
            // if you need the app to keep open to open debug pannel change this to false
            return false;
        }

        return false;
    }

    if (__builtin_expect((diagMask & 1u) != 0u, 0))
        pushDispatchPc(targetPc); // what lookupFunction did
    const uint32_t entryPc = ctx->pc;
    const uint64_t checkpointSerial = m_eeCheckpointSerial;
    const uint32_t jumpSerial = guestJumpSerial();
    // Entries to the PS2X_PERF_FRAME_PC function (also those that do not return to the dispatcher). Every call to it
    // is dispatched: the function is wrapped (perfFrameTrampoline), so the table never holds its generated symbol.
    if (__builtin_expect(targetPc == g_perfFramePc.load(std::memory_order_relaxed), 0) && targetPc != 0u)
        ps2_perf::guestEntry(targetPc);
    if (__builtin_expect(diagMask == 0u, 1))
    {
        targetFn(rdram, ctx, this);
    }
    else
    {
#if defined(PS2X_P3FES_FRAME_TRACE)
        {
            p3fes_frame_trace::GuestScope frameTraceScope(targetPc, sourcePc);
            targetFn(rdram, ctx, this);
        }
#else
        if ((diagMask & 4u) != 0u)
        {
            ps2_ee_sample::Scope sampleScope(targetPc);
            targetFn(rdram, ctx, this);
        }
        else
        {
            targetFn(rdram, ctx, this);
        }
#endif
    }

    if (isStopRequested() || ctx->pc == 0u)
    {
        return false;
    }

    if (ctx->pc == entryPc && m_eeCheckpointSerial == checkpointSerial && jumpSerial == guestJumpSerial())
    {
        if (__builtin_expect((diagMask & 8u) != 0u, 0))
            pcFixDiag(targetPc);
        ctx->pc = fallthroughPc;
    }

    return ctx->pc == fallthroughPc;
}

void PS2Runtime::SignalException(R5900Context *ctx, PS2Exception exception)
{
    if (exception == EXCEPTION_INTEGER_OVERFLOW)
    {
        HandleIntegerOverflow(ctx);
        return;
    }

    raiseCop0Exception(ctx, static_cast<uint32_t>(exception),
                       exception == EXCEPTION_TLB_REFILL);
}

void PS2Runtime::executeVU0Microprogram(uint8_t *rdram, R5900Context *ctx, uint32_t address)
{
    (void)rdram;

    uint8_t *const vu0Code = m_memory.getVU0Code();
    uint8_t *const vu0Data = m_memory.getVU0Data();
    const uint32_t startPC = address & ~0x7u;

    if (!vu0Code || !vu0Data || startPC + 8u > PS2_VU0_CODE_SIZE)
    {
        seedVu0IdleSuccess(ctx);
        return;
    }

    m_vu0.reset();
    copyVu0ContextToState(ctx, m_vu0.state());
    m_vu0.execute(vu0Code, PS2_VU0_CODE_SIZE,
                  vu0Data, PS2_VU0_DATA_SIZE,
                  m_gs, &m_memory,
                  startPC, 0u, ctx->vu0_itop, 4096);
    copyVu0StateToContext(m_vu0.state(), ctx);
}

void PS2Runtime::vu0StartMicroProgram(uint8_t *rdram, R5900Context *ctx, uint32_t address)
{
    // VCALLMS and VCALLMSR both route here.
    executeVU0Microprogram(rdram, ctx, address);
}

static bool parkGuest(uint64_t &checkpointSerial) noexcept;

void PS2Runtime::handleSyscall(uint8_t *rdram, R5900Context *ctx)
{
    handleSyscall(rdram, ctx, 0);
}

void PS2Runtime::handleSyscall(uint8_t *rdram, R5900Context *ctx, uint32_t encodedSyscallId)
{
    if (ctx->in_delay_slot)
    {
        throw std::runtime_error("Attempted to execute a syscall inside a branch delay slot! "
                                 "This breaks the atomic basic block model and is structurally unsupported by the emulator.");
    }

    const uint32_t syscallId = (encodedSyscallId != 0u)
                                   ? encodedSyscallId
                                   : getRegU32(ctx, 3); // $v1 / $3 is the EE kernel syscall number

    if (ee_fibers::kStackCode ? ee_fibers::isCurrent(ctx) : ee_fibers::canPark(ctx))
    {
        // A syscall that blocks or yields throws out of the kernel code only as far as here: the generated code that
        // made it waits on its own stack and goes on after the syscall.
        const uint32_t resumePc = ctx->pc;
        bool transferred = false;
        try
        {
            constexpr uint32_t kSleepThread = 0x32u;
            ee_fibers::sleepReturns = syscallId == kSleepThread;
            const bool handled = ps2_syscalls::dispatchNumericSyscall(syscallId, rdram, ctx, this);
            ee_fibers::sleepReturns = false;
            transferred = std::exchange(ee_fibers::sleepBlocked, false);
            if (handled && !transferred)
                return;
        }
        catch (const EeDispatcherTransfer &)
        {
            ee_fibers::sleepReturns = false;
            transferred = true;
        }
        if (transferred)
        {
            // The thread may be gone (ExitThread) or have been sent elsewhere: then the old way, from ctx->pc.
            if (!parkGuest(m_eeCheckpointSerial) || ctx->pc != resumePc)
                throw EeDispatcherTransfer{};
            return;
        }
    }
    else if (ps2_syscalls::dispatchNumericSyscall(syscallId, rdram, ctx, this))
    {
        return;
    }

    // God help you
    ps2_syscalls::TODO(rdram, ctx, this, encodedSyscallId);
}

void PS2Runtime::handleBreak(uint8_t *rdram, R5900Context *ctx)
{
    raiseCop0Exception(ctx, EXCEPTION_BREAKPOINT);
}

void PS2Runtime::drainCompletedDmacHandlers(uint8_t *rdram)
{
    for (uint32_t cause : m_memory.consumeCompletedDmacCauses())
    {
        ps2_syscalls::dispatchDmacHandlersForCause(rdram, this, cause);
    }
    // INTC causes raised by memory-mapped devices (currently the IPU, cause 8).
    for (uint32_t cause : m_memory.consumePendingIntcCauses())
    {
        if (m_eeScheduler)
            m_eeScheduler->dispatchIrq(false, cause);
    }
}

void PS2Runtime::handleTrap(uint8_t *rdram, R5900Context *ctx)
{
    raiseCop0Exception(ctx, EXCEPTION_TRAP);
}

void PS2Runtime::handleTLBR(uint8_t *rdram, R5900Context *ctx)
{
    uint32_t vpn = 0;
    uint32_t pfn = 0;
    uint32_t mask = 0;
    bool valid = false;

    const uint32_t index = ctx->cop0_index & 0x3Fu;
    if (!m_memory.tlbRead(index, vpn, pfn, mask, valid))
    {
        raiseCop0Exception(ctx, EXCEPTION_RESERVED_INSTRUCTION);
        return;
    }

    // Preserve low ASID bits in EntryHi.
    ctx->cop0_entryhi = (ctx->cop0_entryhi & 0x00000FFFu) | (vpn & 0xFFFFF000u);
    ctx->cop0_entrylo0 = (ctx->cop0_entrylo0 & ~0x03FFFFC2u) |
                         ((pfn & 0x000FFFFFu) << 6) |
                         (valid ? 0x2u : 0u);
    ctx->cop0_pagemask = mask & 0x01FFE000u;
}

void PS2Runtime::handleTLBWI(uint8_t *rdram, R5900Context *ctx)
{
    const uint32_t index = ctx->cop0_index & 0x3Fu;
    const uint32_t vpn = ctx->cop0_entryhi & 0xFFFFF000u;
    const uint32_t pfn = (ctx->cop0_entrylo0 >> 6) & 0x000FFFFFu;
    const uint32_t mask = ctx->cop0_pagemask & 0x01FFE000u;
    const bool valid = (ctx->cop0_entrylo0 & 0x2u) != 0u;

    if (!m_memory.tlbWrite(index, vpn, pfn, mask, valid))
    {
        raiseCop0Exception(ctx, EXCEPTION_RESERVED_INSTRUCTION);
    }
}

void PS2Runtime::handleTLBWR(uint8_t *rdram, R5900Context *ctx)
{
    const uint32_t entryCount = static_cast<uint32_t>(m_memory.tlbEntryCount());
    if (entryCount == 0)
    {
        raiseCop0Exception(ctx, EXCEPTION_RESERVED_INSTRUCTION);
        return;
    }

    const uint32_t wired = std::min(ctx->cop0_wired, entryCount - 1);
    uint32_t random = ctx->cop0_random % entryCount;
    if (random < wired)
    {
        random = wired;
    }

    const uint32_t vpn = ctx->cop0_entryhi & 0xFFFFF000u;
    const uint32_t pfn = (ctx->cop0_entrylo0 >> 6) & 0x000FFFFFu;
    const uint32_t mask = ctx->cop0_pagemask & 0x01FFE000u;
    const bool valid = (ctx->cop0_entrylo0 & 0x2u) != 0u;

    if (!m_memory.tlbWrite(random, vpn, pfn, mask, valid))
    {
        raiseCop0Exception(ctx, EXCEPTION_RESERVED_INSTRUCTION);
        return;
    }

    // Keep COP0 bookkeeping in sync with the selected slot.
    ctx->cop0_index = (ctx->cop0_index & ~0x3Fu) | (random & 0x3Fu);
    ctx->cop0_random = (random <= wired) ? (entryCount - 1) : (random - 1);
}

void PS2Runtime::handleTLBP(uint8_t *rdram, R5900Context *ctx)
{
    const int32_t index = m_memory.tlbProbe(ctx->cop0_entryhi & 0xFFFFF000u);
    if (index >= 0)
    {
        ctx->cop0_index = (ctx->cop0_index & ~0x8000003Fu) |
                          (static_cast<uint32_t>(index) & 0x3Fu);
    }
    else
    {
        // MIPS sets probe failure bit (P) in Index[31].
        ctx->cop0_index |= 0x80000000u;
    }
}

void PS2Runtime::clearLLBit(R5900Context *ctx)
{
    // LL/SC reservation is tracked separately from COP0 Status.
    ctx->llbit = 0;
    ctx->lladdr = 0;
}

uint32_t PS2Runtime::alignGuestHeapValue(uint32_t value, uint32_t alignment)
{
    if (alignment == 0)
    {
        return value;
    }

    const uint32_t mask = alignment - 1u;
    if (value > (std::numeric_limits<uint32_t>::max() - mask))
    {
        return std::numeric_limits<uint32_t>::max();
    }
    return (value + mask) & ~mask;
}

bool PS2Runtime::isGuestHeapAlignmentValid(uint32_t alignment)
{
    return alignment != 0u && (alignment & (alignment - 1u)) == 0u;
}

uint32_t PS2Runtime::normalizeGuestHeapAlignment(uint32_t alignment)
{
    if (!isGuestHeapAlignmentValid(alignment))
    {
        return kGuestHeapDefaultAlignment;
    }
    return std::max(alignment, kGuestHeapDefaultAlignment);
}

uint32_t PS2Runtime::clampGuestHeapBase(uint32_t guestBase) const
{
    uint32_t normalized = guestBase;
    if (normalized >= PS2_RAM_SIZE)
    {
        normalized &= PS2_RAM_MASK;
    }
    const uint32_t hardLimit = std::min(kGuestHeapHardLimit, PS2_RAM_SIZE);
    return std::min(normalized, hardLimit);
}

uint32_t PS2Runtime::clampGuestHeapLimit(uint32_t guestLimit) const
{
    const uint32_t hardLimit = std::min(kGuestHeapHardLimit, PS2_RAM_SIZE);
    if (guestLimit == 0u || guestLimit > hardLimit)
    {
        return hardLimit;
    }
    return guestLimit;
}

void PS2Runtime::resetGuestHeapLocked(uint32_t guestBase, uint32_t guestLimit)
{
    // With setPrivateGuestHeap the runtime's internal heap lives in a fixed range (God of War: 0x000A0000-0x000FF000,
    // free memory below the ELF) so it does not overwrite the game's own heap.
    if (m_privateGuestHeapLimit > m_privateGuestHeapBase)
    {
        guestBase = m_privateGuestHeapBase;
        guestLimit = m_privateGuestHeapLimit;
    }
    uint32_t base = alignGuestHeapValue(clampGuestHeapBase(guestBase), kGuestHeapDefaultAlignment);
    uint32_t limit = clampGuestHeapLimit(guestLimit);
    if (base == 0u)
    {
        const uint32_t fallbackBase = (m_guestHeapSuggestedBase != 0u) ? m_guestHeapSuggestedBase : kGuestHeapDefaultBase;
        base = alignGuestHeapValue(clampGuestHeapBase(fallbackBase), kGuestHeapDefaultAlignment);
    }

    if (limit <= base)
    {
        base = alignGuestHeapValue(clampGuestHeapBase(m_guestHeapSuggestedBase), kGuestHeapDefaultAlignment);
        limit = clampGuestHeapLimit(0u);
    }

    if (limit <= base)
    {
        base = 0u;
        limit = 0u;
    }

    if (!m_guestHeap)
    {
        m_guestHeap = std::make_unique<ps2x::GuestHeap>();
    }
    m_guestHeap->reset(base, limit); // one free block [base, limit), none when limit <= base

    m_guestHeapBase = base;
    m_guestHeapEnd = base;
    m_guestHeapLimit = limit;
    m_guestHeapConfigured = true;
}

void PS2Runtime::ensureGuestHeapInitializedLocked()
{
    if (m_guestHeapConfigured)
    {
        return;
    }

    const uint32_t suggested = (m_guestHeapSuggestedBase == 0u) ? kGuestHeapDefaultBase : m_guestHeapSuggestedBase;
    resetGuestHeapLocked(suggested, clampGuestHeapLimit(0u));
}

// Block bookkeeping lives in ps2x::GuestHeap (guest_heap.h): address-ordered first fit, O(log n) per operation.
uint32_t PS2Runtime::allocateGuestBlockLocked(uint32_t size, uint32_t alignment)
{
    if (!m_guestHeap)
    {
        return 0u;
    }
    const uint32_t addr = m_guestHeap->allocate(size, alignment);
    if (addr != 0u)
    {
        m_guestHeapEnd = std::max(m_guestHeapEnd, m_guestHeap->highWater());
    }
    return addr;
}

void PS2Runtime::freeGuestBlockLocked(uint32_t guestAddr)
{
    if (m_guestHeap)
    {
        m_guestHeap->free(guestAddr & PS2_RAM_MASK); // unknown / already freed addresses are ignored
    }
}

void PS2Runtime::configureGuestHeap(uint32_t guestBase, uint32_t guestLimit)
{
    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    uint32_t normalizedBase = alignGuestHeapValue(clampGuestHeapBase(guestBase), kGuestHeapDefaultAlignment);
    if (normalizedBase == 0u)
    {
        normalizedBase = (m_guestHeapSuggestedBase != 0u) ? m_guestHeapSuggestedBase : kGuestHeapDefaultBase;
    }
    m_guestHeapSuggestedBase = normalizedBase;
    resetGuestHeapLocked(normalizedBase, guestLimit);
}

uint32_t PS2Runtime::guestMalloc(uint32_t size, uint32_t alignment)
{
    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    ensureGuestHeapInitializedLocked();
    return allocateGuestBlockLocked(size, alignment);
}

uint32_t PS2Runtime::guestCalloc(uint32_t count, uint32_t size, uint32_t alignment)
{
    if (count == 0u || size == 0u)
    {
        return 0u;
    }
    if (count > (std::numeric_limits<uint32_t>::max() / size))
    {
        return 0u;
    }

    const uint32_t totalSize = count * size;
    const uint32_t guestAddr = guestMalloc(totalSize, alignment);
    if (guestAddr != 0u)
    {
        uint8_t *rdram = m_memory.getRDRAM();
        if (rdram)
        {
            uint32_t physAddr = guestAddr & PS2_RAM_MASK;
            if (physAddr + totalSize <= PS2_RAM_SIZE)
                std::memset(rdram + physAddr, 0, totalSize);
        }
    }

    return guestAddr;
}

uint32_t PS2Runtime::guestRealloc(uint32_t guestAddr, uint32_t newSize, uint32_t alignment)
{
    if (guestAddr == 0u)
    {
        return guestMalloc(newSize, alignment);
    }
    if (newSize == 0u)
    {
        guestFree(guestAddr);
        return 0u;
    }

    if (newSize > (std::numeric_limits<uint32_t>::max() - (kGuestHeapDefaultAlignment - 1u)))
    {
        return 0u;
    }

    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    ensureGuestHeapInitializedLocked();

    // Shrinks/grows in place when possible (grow only into an adjacent free block), otherwise moves.
    const ps2x::GuestHeap::ReallocResult res = m_guestHeap->reallocate(guestAddr & PS2_RAM_MASK, newSize, alignment);
    if (res.addr == 0u)
    {
        return 0u; // unknown address or no room: the old block stays valid
    }
    m_guestHeapEnd = std::max(m_guestHeapEnd, m_guestHeap->highWater());
    if (res.addr != res.oldAddr)
    {
        uint8_t *rdram = m_memory.getRDRAM();
        if (rdram)
        {
            const uint32_t copyBytes = res.copyBytes;
            uint32_t dstPhys = res.addr & PS2_RAM_MASK;
            uint32_t srcPhys = res.oldAddr & PS2_RAM_MASK;
            if (dstPhys + copyBytes <= PS2_RAM_SIZE && srcPhys + copyBytes <= PS2_RAM_SIZE)
                std::memmove(rdram + dstPhys, rdram + srcPhys, copyBytes);
        }
    }
    return res.addr;
}

void PS2Runtime::guestFree(uint32_t guestAddr)
{
    if (guestAddr == 0u)
    {
        return;
    }

    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    ensureGuestHeapInitializedLocked();
    freeGuestBlockLocked(guestAddr);
}

uint32_t PS2Runtime::guestHeapBase() const
{
    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    return m_guestHeapConfigured ? m_guestHeapBase : m_guestHeapSuggestedBase;
}

uint32_t PS2Runtime::guestHeapEnd() const
{
    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    return m_guestHeapConfigured ? m_guestHeapEnd : m_guestHeapSuggestedBase;
}

uint32_t PS2Runtime::guestHeapLimit() const
{
    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    return m_guestHeapConfigured ? m_guestHeapLimit : m_guestHeapSuggestedBase;
}

void PS2Runtime::setPrivateGuestHeap(uint32_t base, uint32_t limit)
{
    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    m_privateGuestHeapBase = base;
    m_privateGuestHeapLimit = limit;
    // If the heap already exists and has no blocks in use it moves now; otherwise at the next SetupHeap.
    const bool inUse = m_guestHeap && m_guestHeap->anyUsed();
    if (m_guestHeapConfigured && !inUse)
    {
        resetGuestHeapLocked(base, limit);
    }
}

void PS2Runtime::limitAsyncCallbackStackTop(uint32_t top)
{
    std::lock_guard<std::mutex> lock(m_asyncCallbackStackMutex);
    top &= ~(kGuestHeapDefaultAlignment - 1u);
    if (top > m_asyncCallbackStackFloor && top < m_asyncCallbackStackTop)
    {
        m_asyncCallbackStackTop = top;
    }
    std::cerr << "[stack] pilas de interrupciones por debajo de 0x" << std::hex << m_asyncCallbackStackTop
              << " (suelo 0x" << m_asyncCallbackStackFloor << ")" << std::dec << std::endl;
}

uint32_t PS2Runtime::reserveAsyncCallbackStack(uint32_t size, uint32_t alignment)
{
    if (size == 0u)
    {
        return 0u;
    }

    const uint32_t normalizedAlignment = normalizeGuestHeapAlignment(alignment);
    const uint32_t allocSize = alignGuestHeapValue(size, kGuestHeapDefaultAlignment);
    if (allocSize == 0u)
    {
        return 0u;
    }

    std::lock_guard<std::mutex> lock(m_asyncCallbackStackMutex);
    uint32_t top = m_asyncCallbackStackTop;
    if (top > PS2_RAM_SIZE)
    {
        top = PS2_RAM_SIZE;
    }
    top &= ~(kGuestHeapDefaultAlignment - 1u);

    if (top <= allocSize)
    {
        return 0u;
    }

    uint32_t base = top - allocSize;
    base &= ~(normalizedAlignment - 1u);
    if (base < m_asyncCallbackStackFloor || base >= top)
    {
        return 0u;
    }

    m_asyncCallbackStackTop = base;
    return top - 0x10u;
}

uint8_t PS2Runtime::Load8(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr)
{
    try
    {
        return m_memory.read8(vaddr);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_LOAD);
        return 0;
    }
}

uint16_t PS2Runtime::Load16(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr)
{
    try
    {
        return m_memory.read16(vaddr);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_LOAD);
        return 0;
    }
}

uint32_t PS2Runtime::Load32(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr)
{
    try
    {
        return m_memory.read32(vaddr);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_LOAD);
        return 0;
    }
}

uint64_t PS2Runtime::Load64(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr)
{
    try
    {
        return m_memory.read64(vaddr);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_LOAD);
        return 0;
    }
}

__m128i PS2Runtime::Load128(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr)
{
    try
    {
        return m_memory.read128(vaddr);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_LOAD);
        return _mm_setzero_si128();
    }
}

void PS2Runtime::Store8(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr, uint8_t value)
{
    ps2TraceGuestWrite(rdram, vaddr, 1u, value, 0u, "WRITE8", ctx);
    try
    {
        m_memory.write8(vaddr, value);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_STORE);
    }
}

void PS2Runtime::Store16(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr, uint16_t value)
{
    ps2TraceGuestWrite(rdram, vaddr, 2u, value, 0u, "WRITE16", ctx);
    try
    {
        m_memory.write16(vaddr, value);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_STORE);
    }
}

void PS2Runtime::Store32(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr, uint32_t value)
{
    ps2TraceGuestWrite(rdram, vaddr, 4u, value, 0u, "WRITE32", ctx);
    try
    {
        if (dmaOriginDiagEnabled() && couldAliasDmaStartRegister(vaddr))
        {
            const uint32_t physicalAddress = m_memory.translateAddress(vaddr);
            logDmaStartOrigin("Store32", physicalAddress, value, 4u, ctx);
        }
        m_memory.write32(vaddr, value);
        drainCompletedDmacHandlers(rdram);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_STORE);
    }
}

void PS2Runtime::Store64(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr, uint64_t value)
{
    ps2TraceGuestWrite(rdram, vaddr, 8u, value, 0u, "WRITE64", ctx);
    try
    {
        if (dmaOriginDiagEnabled() && couldAliasDmaStartRegister(vaddr))
        {
            const uint32_t physicalAddress = m_memory.translateAddress(vaddr);
            logDmaStartOrigin("Store64", physicalAddress, static_cast<uint32_t>(value), 8u, ctx);
            logDmaStartOrigin("Store64", physicalAddress + 4u, static_cast<uint32_t>(value >> 32u), 8u, ctx);
        }
        m_memory.write64(vaddr, value);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_STORE);
    }
}

void PS2Runtime::Store128(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr, __m128i value)
{
    alignas(16) uint64_t _parts[2];
    _mm_storeu_si128(reinterpret_cast<__m128i *>(_parts), value);
    ps2TraceGuestWrite(rdram, vaddr, 16u, _parts[0], _parts[1], "WRITE128", ctx);
    try
    {
        if (dmaOriginDiagEnabled() && couldAliasDmaStartRegister(vaddr))
        {
            const uint32_t physicalAddress = m_memory.translateAddress(vaddr);
            const auto *bytes = reinterpret_cast<const uint8_t *>(_parts);
            for (uint32_t lane = 0u; lane < 4u; ++lane)
            {
                uint32_t laneValue = 0u;
                std::memcpy(&laneValue, bytes + lane * sizeof(laneValue), sizeof(laneValue));
                logDmaStartOrigin("Store128", physicalAddress + lane * sizeof(laneValue), laneValue, 16u, ctx);
            }
        }
        m_memory.write128(vaddr, value);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_STORE);
    }
}

void PS2Runtime::kickGifDmaChainFromMMIO(uint8_t *rdram,
                                         R5900Context *ctx,
                                         uint32_t dPcrValue,
                                         uint32_t dStatValue,
                                         uint32_t tadr,
                                         uint32_t chcr)
{
    constexpr uint32_t D_PCR = 0x1000E020u;
    constexpr uint32_t D_STAT = 0x1000E010u;
    constexpr uint32_t GIF_TADR = 0x1000A030u;
    constexpr uint32_t GIF_CHCR = 0x1000A000u;

    logDmaStartOrigin("kickGifDmaChainFromMMIO", GIF_CHCR, chcr, 4u, ctx);
    ps2TraceGuestWrite(rdram, D_PCR, 4u, dPcrValue, 0u, "WRITE32", ctx);
    m_memory.writeIORegister(D_PCR, dPcrValue);
    ps2TraceGuestWrite(rdram, D_STAT, 4u, dStatValue, 0u, "WRITE32", ctx);
    m_memory.writeIORegister(D_STAT, dStatValue);
    ps2TraceGuestWrite(rdram, GIF_TADR, 4u, tadr, 0u, "WRITE32", ctx);
    m_memory.writeIORegister(GIF_TADR, tadr);
    ps2TraceGuestWrite(rdram, GIF_CHCR, 4u, chcr, 0u, "WRITE32", ctx);
    if (m_memory.tryProcessNativeGifImageUploadChain(m_gs, tadr, chcr))
    {
        drainCompletedDmacHandlers(rdram);
        return;
    }
    if (m_memory.tryProcessNativeGifPackedChain(m_gs, tadr, chcr))
    {
        drainCompletedDmacHandlers(rdram);
        return;
    }
    m_memory.writeIORegister(GIF_CHCR, chcr);
    m_memory.processPendingTransfers();
    drainCompletedDmacHandlers(rdram);
}

void PS2Runtime::requestStop()
{
    m_stopRequested.store(true, std::memory_order_relaxed);
    if (m_eeScheduler)
    {
        m_eeScheduler->requestStop();
    }
}

bool PS2Runtime::isStopRequested() const
{
    return m_stopRequested.load(std::memory_order_relaxed);
}

// Lazy update from EE cycles, like PCSX2's COP0.cpp. Consecutive reads within a block advance by at least one;
// do not use the wall clock.
uint32_t PS2Runtime::readCop0Count(R5900Context *context) noexcept
{
    const uint64_t cycle = m_eeScheduler->currentEeCycle();
    m_cop0Count += static_cast<uint32_t>(std::max<uint64_t>(1u, cycle - m_cop0CountCycle));
    m_cop0CountCycle = cycle;
    if (context) context->cop0_count = m_cop0Count;
    return m_cop0Count;
}

void PS2Runtime::writeCop0Count(R5900Context *context, uint32_t value) noexcept
{
    m_cop0Count = value;
    m_cop0CountCycle = m_eeScheduler->currentEeCycle();
    if (context) context->cop0_count = value;
}

EeScheduler &PS2Runtime::eeScheduler()
{
    return *m_eeScheduler;
}

const EeScheduler &PS2Runtime::eeScheduler() const
{
    return *m_eeScheduler;
}

void PS2Runtime::postEeEvent(EeEvent event)
{
    m_eeScheduler->postEvent(event);
}

namespace
{
    // PS2X_PERF_FRAME_PC counts entries to one guest function in the
    // dispatcher. Direct calls bypass the dispatcher for functions the table
    // still maps to their generated symbol, so that one function is wrapped:
    // the table then differs from the symbol and its calls stay dispatched.
    PS2Runtime::RecompiledFunction g_perfFrameOriginal = nullptr;
    void perfFrameTrampoline(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (ee_fibers::kStackCode) // every call goes through the table and none through the dispatcher
            ps2_perf::guestEntry(g_perfFramePc.load(std::memory_order_relaxed));
        g_perfFrameOriginal(rdram, ctx, runtime);
    }
}

// Leaves the guest's host stack where it is and goes to the scheduler. Other guest contexts run meanwhile: what the
// callers on this stack compare against (dispatchGuestBranch) is put back. False: this stack has to unwind.
static bool parkGuest(uint64_t &checkpointSerial) noexcept
{
    const uint64_t savedCheckpointSerial = checkpointSerial;
    const uint32_t savedJumpSerial = g_guestJumpSerial.load(std::memory_order_relaxed);
    const uint32_t savedSample = g_ps2EeSampleCurrent.load(std::memory_order_relaxed);
    const bool goOn = ee_fibers::park();
    checkpointSerial = savedCheckpointSerial;
    g_guestJumpSerial.store(savedJumpSerial, std::memory_order_relaxed);
    g_ps2EeSampleCurrent.store(savedSample, std::memory_order_relaxed);
    return goOn;
}

bool PS2Runtime::eeCheckpointSlow(uint32_t cycles) noexcept
{
#if defined(PLATFORM_VITA) && defined(PS2X_VITA_LIBPERF)
    ps2x_vita_pmu_tick();
#endif
    static const bool perfFrameWrapped = [this]
    {
        const char *value = std::getenv("PS2X_PERF_FRAME_PC");
        const uint32_t framePc = value ? static_cast<uint32_t>(std::strtoul(value, nullptr, 0)) : 0u;
        if (framePc != 0u && hasFunction(framePc))
        {
            g_perfFrameOriginal = lookupFunction(framePc);
            registerFunction(framePc, perfFrameTrampoline);
            return true;
        }
        return false;
    }();
    (void)perfFrameWrapped;

    // Diagnostics that must see every call or branch need a scheduler visit
    // per checkpoint; so does an explicit PS2X_EE_QUANTUM=0.
    static const int32_t configuredQuantum = []
    {
        const char *value = std::getenv("PS2X_EE_QUANTUM");
        const long parsed = value ? std::strtol(value, nullptr, 10) : 1024;
        return static_cast<int32_t>(parsed < 0 ? 0 : (parsed > 65536 ? 65536 : parsed));
    }();
    // Code for guests with their own stack never goes through dispatchGuestBranch, which settles this otherwise: left
    // unsettled, every loop iteration of the guest visited the scheduler (dorm lounge: 549,000 visits a second).
    if (g_callTraceSetting.load(std::memory_order_relaxed) == 2u && std::getenv("PS2X_EE_TRACE_CALLS") == nullptr)
        g_callTraceSetting.store(0u, std::memory_order_relaxed);
    m_eeQuantum = (branchRingEnabled() || g_callTraceSetting.load(std::memory_order_relaxed) != 0u)
                      ? 0
                      : configuredQuantum;
    if (ps2_ee_sample::enabled())
        ps2_ee_sample::startOnce();

    const uint32_t charged = static_cast<uint32_t>(m_eeBudgetStart - m_eeBudget) + cycles;
    m_eeBudgetStart = m_eeQuantum;
    m_eeBudget = m_eeQuantum;
    const bool due = m_eeScheduler->checkpointDue(charged);
    ++ee_fibers::checkpoints;
    ee_fibers::checkpointsDue += due;
    if (due && ee_fibers::onFiber())
    {
        if (ee_fibers::atomicDepth != 0)
        {
            ++ee_fibers::checkpointsAtomic;
            m_eeBudgetStart = m_eeBudget = 0; // visit the scheduler at the first checkpoint outside
            return false;
        }
        if (parkGuest(m_eeCheckpointSerial))
            return false; // the scheduler has been visited: the caller just goes on
    }
    if (due) ++m_eeCheckpointSerial;
    return due;
}

void PS2Runtime::eeCheckpointStack(uint32_t cycles)
{
    // On a guest's own stack the visit has been made by the time this returns, unless the stack has to unwind.
    if (eeCheckpointSlow(cycles) && ee_fibers::onFiber())
        throw EeDispatcherTransfer{};
}

void PS2Runtime::eeWaitTransferred(R5900Context *ctx, uint32_t resumePc)
{
    if (!ee_fibers::isCurrent(ctx))
    {
        // A temporary context that a native hook made: the scheduler does not know it.
        std::fprintf(stderr, "[ee-fiber] a guest call from native code waits at 0x%08X\n", resumePc);
        throw EeDispatcherTransfer{};
    }
    // The thread may be gone or have been sent elsewhere.
    if (!parkGuest(m_eeCheckpointSerial) || ctx->pc != resumePc)
        throw EeDispatcherTransfer{};
}

void PS2Runtime::eeGuestCall(uint8_t *rdram, R5900Context *ctx, uint32_t targetPc, uint32_t returnPc)
{
    ctx->pc = targetPc;
    // Bounds call chains without loops; the callee charges its own entry.
    if (__builtin_expect(m_eeBudget <= 0, 0))
        eeCheckpointStack(0u);
    uint32_t slot = 0u;
    RecompiledFunction function = generatedFunctionTableSlot(targetPc, slot) ? g_functionTable.table[slot] : nullptr;
    if (__builtin_expect(function == nullptr, 0))
    {
        reportMissingFunction(rdram, ctx, targetPc, returnPc - 8u, GuestBranchKind::IndirectCall, "JALR");
        if (missingFunctionPolicy() == MissingFunctionPolicy::SkipCallDebug)
            return;
        ctx->pc = targetPc;
        throw EeDispatcherTransfer{};
    }
    const uint32_t sample = g_ps2EeSampleCurrent.load(std::memory_order_relaxed);
    if (ps2_ee_sample::enabled())
        g_ps2EeSampleCurrent.store(targetPc, std::memory_order_relaxed);
    function(rdram, ctx, this);
    if (ps2_ee_sample::enabled())
        g_ps2EeSampleCurrent.store(sample, std::memory_order_relaxed);
}

void PS2Runtime::eeGuestJump(uint8_t *rdram, R5900Context *ctx, uint32_t targetPc)
{
    ctx->pc = targetPc;
    if (__builtin_expect(m_eeBudget <= 0, 0))
        eeCheckpointStack(0u);
    uint32_t slot = 0u;
    RecompiledFunction function = generatedFunctionTableSlot(targetPc, slot) ? g_functionTable.table[slot] : nullptr;
    if (__builtin_expect(function == nullptr, 0))
    {
        reportMissingFunction(rdram, ctx, targetPc, 0u, GuestBranchKind::IndirectJump, "JR");
        ctx->pc = targetPc;
        throw EeDispatcherTransfer{};
    }
    // Jumps nest on the host stack and nothing below goes on until the last one returns, so a chain without end would
    // eat it. None is known; the stack's guard words would tell too, but later and less clearly.
    if (++ee_fibers::tailDepth > 1024)
    {
        std::fprintf(stderr, "[ee-fiber] 1024 nested guest jumps, the last to 0x%08X\n", targetPc);
        std::fflush(stderr);
        std::abort();
    }
    struct Guard
    {
        ~Guard() { --ee_fibers::tailDepth; }
    } guard;
    function(rdram, ctx, this);
}

[[noreturn]] void PS2Runtime::eeWaitVSyncTicks(uint32_t ticks, uint32_t resumePc)
{
    const uint64_t currentTick = m_eeScheduler->currentVSyncTick();
    const uint64_t waitTicks = std::max<uint64_t>(1u, ticks);
    m_eeScheduler->waitVSync(currentTick + waitTicks - 1u,
                             0,
                             [resumePc](R5900Context &context)
                             {
                                 context.pc = resumePc;
                             });
}

void PS2Runtime::addEeExitHandler(int threadId, uint32_t function, uint32_t argument)
{
    std::lock_guard lock(m_eeKernelStateMutex);
    m_eeExitHandlers[threadId].push_back({function, argument});
}

std::vector<PS2Runtime::EeExitHandlerRegistration> PS2Runtime::takeEeExitHandlers(int threadId)
{
    std::lock_guard lock(m_eeKernelStateMutex);
    auto it = m_eeExitHandlers.find(threadId);
    if (it == m_eeExitHandlers.end())
    {
        return {};
    }
    auto handlers = std::move(it->second);
    m_eeExitHandlers.erase(it);
    return handlers;
}

void PS2Runtime::removeEeExitHandlers(int threadId)
{
    std::lock_guard lock(m_eeKernelStateMutex);
    m_eeExitHandlers.erase(threadId);
}

bool PS2Runtime::findEeSyscallOverride(uint32_t syscallNumber, uint32_t &handler) const
{
    std::lock_guard lock(m_eeKernelStateMutex);
    const auto it = m_eeSyscallOverrides.find(syscallNumber);
    if (it == m_eeSyscallOverrides.end())
    {
        return false;
    }
    handler = it->second;
    return true;
}

void PS2Runtime::setEeSyscallOverride(uint8_t *rdram, uint32_t syscallNumber, uint32_t handler)
{
    constexpr uint32_t kTableBase = 0x80011F80u & 0x1FFFFFFFu;
    constexpr uint32_t kMirrorLimit = 0x00080000u;
    const int64_t offset = static_cast<int64_t>(static_cast<int32_t>(syscallNumber)) * 4;
    const int64_t address = static_cast<int64_t>(kTableBase) + offset;

    std::lock_guard lock(m_eeKernelStateMutex);
    if (handler == 0u)
    {
        m_eeSyscallOverrides.erase(syscallNumber);
    }
    else
    {
        m_eeSyscallOverrides[syscallNumber] = handler;
    }
    if (!rdram || address < 0 || address + 4 > kMirrorLimit)
    {
        return;
    }
    const uint32_t guestAddress = static_cast<uint32_t>(address);
    std::memcpy(rdram + guestAddress, &handler, sizeof(handler));
    if (handler == 0u)
    {
        m_eeSyscallMirrorAddresses.erase(guestAddress);
    }
    else
    {
        m_eeSyscallMirrorAddresses.insert(guestAddress);
    }
}

void PS2Runtime::initializeEeKernelState(uint8_t *rdram)
{
    if (!rdram)
    {
        return;
    }
    constexpr uint32_t kTableGuestBase = 0x80011F80u;
    constexpr uint32_t kTableBase = kTableGuestBase & 0x1FFFFFFFu;
    constexpr uint32_t kMirrorLimit = 0x00080000u;
    constexpr uint32_t kProbeBase = 0x000002F0u;

    std::lock_guard lock(m_eeKernelStateMutex);
    for (const uint32_t address : m_eeSyscallMirrorAddresses)
    {
        const uint32_t zero = 0u;
        std::memcpy(rdram + address, &zero, sizeof(zero));
    }
    m_eeSyscallMirrorAddresses.clear();
    const uint32_t high = kTableGuestBase >> 16;
    const uint32_t low = kTableGuestBase & 0xFFFFu;
    std::memcpy(rdram + kProbeBase, &high, sizeof(high));
    std::memcpy(rdram + kProbeBase + 8u, &low, sizeof(low));
    m_eeSyscallMirrorAddresses.insert(kProbeBase);
    m_eeSyscallMirrorAddresses.insert(kProbeBase + 8u);

    for (const auto &[syscallNumber, handler] : m_eeSyscallOverrides)
    {
        const int64_t offset = static_cast<int64_t>(static_cast<int32_t>(syscallNumber)) * 4;
        const int64_t address = static_cast<int64_t>(kTableBase) + offset;
        if (address < 0 || address + 4 > kMirrorLimit)
        {
            continue;
        }
        const uint32_t guestAddress = static_cast<uint32_t>(address);
        std::memcpy(rdram + guestAddress, &handler, sizeof(handler));
        m_eeSyscallMirrorAddresses.insert(guestAddress);
    }
}

void PS2Runtime::HandleIntegerOverflow(R5900Context *ctx)
{
    raiseCop0Exception(ctx, EXCEPTION_INTEGER_OVERFLOW);
}

namespace
{
#if defined(PLATFORM_VITA) && defined(PS2X_EE_STACK_CODE)
    // std::thread with a stack of ee_fibers::kExecutorStackBytes: the guest stacks live in it.
    class ExecutorThread
    {
    public:
        explicit ExecutorThread(std::function<void()> body) : m_body(std::move(body))
        {
            pthread_attr_t attributes;
            pthread_attr_init(&attributes);
            pthread_attr_setstacksize(&attributes, ee_fibers::kExecutorStackBytes);
            const int result = pthread_create(&m_thread, &attributes, [](void *self) -> void * {
                static_cast<ExecutorThread *>(self)->m_body();
                return nullptr;
            }, this);
            pthread_attr_destroy(&attributes);
            m_joinable = result == 0;
            if (!m_joinable)
                throw std::system_error(result, std::generic_category(), "game thread");
        }
        ~ExecutorThread()
        {
            if (m_joinable)
                std::terminate();
        }
        [[nodiscard]] bool joinable() const { return m_joinable; }
        void join()
        {
            pthread_join(m_thread, nullptr);
            m_joinable = false;
        }

    private:
        std::function<void()> m_body;
        pthread_t m_thread{};
        bool m_joinable = false;
    };
#else
    using ExecutorThread = std::thread;
#endif
}

void PS2Runtime::run()
{
#if defined(PS2X_P3FES_FRAME_TRACE)
    p3fes_frame_trace::setRuntime(this);
#endif
    m_stopRequested.store(false, std::memory_order_relaxed);
    ps2_stubs::resetSifState();
    resetIop();
    ps2_stubs::resetAudioStubState();
    ps2_stubs::resetMpegStubState();
    initializeEeKernelState(m_memory.getRDRAM());
    m_cpuContext.r[4] = _mm_setzero_si128();
    m_cpuContext.r[5] = _mm_setzero_si128();
    m_cpuContext.r[29] = _mm_set_epi64x(0, static_cast<int64_t>(PS2_RAM_SIZE - 0x10u));
    m_debugPc.store(m_cpuContext.pc, std::memory_order_relaxed);
    m_debugRa.store(static_cast<uint32_t>(_mm_extract_epi32(m_cpuContext.r[31], 0)), std::memory_order_relaxed);
    m_debugSp.store(static_cast<uint32_t>(_mm_extract_epi32(m_cpuContext.r[29], 0)), std::memory_order_relaxed);
    m_debugGp.store(static_cast<uint32_t>(_mm_extract_epi32(m_cpuContext.r[28], 0)), std::memory_order_relaxed);

    RUNTIME_LOG("Starting execution at address 0x" << std::hex << m_cpuContext.pc << std::dec);

    std::atomic<bool> gameThreadFinished{false};

    ExecutorThread gameThread([&]()
                           {
        ThreadNaming::SetCurrentThreadName("GameThread");
#if defined(PLATFORM_VITA)
        ps2x_vita_game_thread = sceKernelGetThreadId();
        // The game thread ran at the lowest user priority (191) with no CPU
        // affinity: on the console it migrated between cores about a thousand
        // times a second, refilling the small caches each time, and anything
        // else could preempt it. Give it a core of its own and a normal
        // priority (PS2X_VITA_GAME_CORE=0..2, -1 keeps the old behaviour).
        {
            const char *value = std::getenv("PS2X_VITA_GAME_CORE");
            const int core = value ? std::atoi(value) : 1;
            if (core >= 0 && core <= 2)
            {
                sceKernelChangeThreadCpuAffinityMask(ps2x_vita_game_thread, 0x10000 << core);
                sceKernelChangeThreadPriority(ps2x_vita_game_thread, 128);
            }
        }
#if defined(PS2X_VITA_LIBPERF)
        ps2x_vita_pmu_init_game_thread(); // PS2X_VITA_PMU=1: PMU counters of this thread
#endif
#endif
        try
        {
            m_eeScheduler->reset(m_memory.getRDRAM(), m_cpuContext);
            m_eeScheduler->run();
            uint32_t pc = m_debugPc.load(std::memory_order_relaxed);
            RUNTIME_LOG("Game thread returned. PC=0x" << std::hex << pc
                      << " RA=0x" << static_cast<uint32_t>(_mm_extract_epi32(m_cpuContext.r[31], 0)) << std::dec << std::endl);
        }
        catch (const std::exception &e)
        {
            std::cerr << "Error during program execution: " << e.what() << std::endl;
            // These atomics hold the most recent scheduler-dispatch snapshot,
            // not necessarily the exact throwing instruction's live context.
            std::fprintf(stderr,
                         "[runtime-exception] last scheduler snapshot PC=%08X RA=%08X SP=%08X GP=%08X\n",
                         m_debugPc.load(std::memory_order_relaxed),
                         m_debugRa.load(std::memory_order_relaxed),
                         m_debugSp.load(std::memory_order_relaxed),
                         m_debugGp.load(std::memory_order_relaxed));
            std::fflush(stderr);
        }
        catch (...)
        {
            std::cerr << "Error during program execution: unknown exception" << std::endl;
        }
        gameThreadFinished.store(true, std::memory_order_release); });

    uint64_t tick = 0;
    while (!isStopRequested() && !gameThreadFinished.load(std::memory_order_acquire))
    {
        PS2_IF_AGRESSIVE_LOGS({
            tick++;
            if ((tick % 120) == 0)
            {
                uint64_t curDma = m_memory.dmaStartCount();
                uint64_t curGif = m_memory.gifCopyCount();
                uint64_t curGs = m_memory.gsWriteCount();
                uint64_t curVif = m_memory.vifWriteCount();
                const GSRegisters &gs = m_memory.gs();
                const uint32_t dbgPc = m_debugPc.load(std::memory_order_relaxed);
                const uint32_t dbgRa = m_debugRa.load(std::memory_order_relaxed);
                const uint32_t dbgSp = m_debugSp.load(std::memory_order_relaxed);
                const uint32_t dbgGp = m_debugGp.load(std::memory_order_relaxed);
                const auto eeSnapshot = m_eeScheduler->snapshot();

                RUNTIME_LOG("[run:tick] tick=" << tick
                                               << " pc=0x" << std::hex << dbgPc
                                               << " ra=0x" << dbgRa
                                               << " sp=0x" << dbgSp
                                               << " gp=0x" << dbgGp
                                               << " dispfb1=0x" << gs.dispfb1
                                               << " display1=0x" << gs.display1
                                               << std::dec
                                               << " activeThreads=" << eeSnapshot.threads.size()
                                               << " dma=" << curDma
                                               << " gif=" << curGif
                                               << " gsw=" << curGs
                                               << " vif=" << curVif
                                               << std::endl);

                // state of each EE thread (every 600 ticks, ~10 s).
                if ((tick % 600) == 0)
                {
                    for (const auto &thread : eeSnapshot.threads)
                    {
                        RUNTIME_LOG("[run:thread] id=" << thread.id
                                                       << " status=" << static_cast<int>(thread.status)
                                                       << " wait=" << static_cast<int>(thread.waitReason)
                                                       << " waitId=" << thread.waitId
                                                       << " prio=" << thread.currentPriority
                                                       << " pc=0x" << std::hex << thread.pc
                                                       << " ra=0x" << thread.ra
                                                       << " sp=0x" << thread.sp
                                                       << " entry=0x" << thread.entry << std::dec
                                                       << (thread.id == eeSnapshot.runningThreadId ? " (corriendo)" : "")
                                                       << std::endl);
                    }
                }
            }
        });
        // the real helper ends the batch before the next Acquire.
        m_hostPresentation->renderFrame(m_gs, m_eeScheduler->currentVSyncTick(), [this]
        {
            if (m_debugUiInitialized && m_debugUiDrawCallback)
                m_debugUiDrawCallback(*this, m_debugUiUserData);
        });
        if (ps2_perf::countFrames()) ps2_perf::hostFrames.fetch_add(1, std::memory_order_relaxed);
        ps2_perf::report();
        ps2PadLatchHostInput();
        // Speed readout in the window title (and run_log.txt every 5 s): emulated vertical blanks per real second and
        // the share of a PS2's 59.94. PS2X_SHOW_SPEED=0 turns it off.
        {
            static const bool showSpeed = [] { const char *v = std::getenv("PS2X_SHOW_SPEED"); return !(v && v[0] == '0'); }();
            static std::string baseTitle;
            static auto windowStart = std::chrono::steady_clock::now();
            static uint64_t windowTick = m_eeScheduler->currentVSyncTick();
            static int logCountdown = 0;
            const auto now = std::chrono::steady_clock::now();
            const double secs = std::chrono::duration<double>(now - windowStart).count();
            if (showSpeed && secs >= 1.0)
            {
                const uint64_t tick = m_eeScheduler->currentVSyncTick();
                const double vps = static_cast<double>(tick - windowTick) / secs;
                // Game updates per second: Persona 3 FES's kwlnUpdate counts its frames at 0x7CE10C (gp - 0x4BE4);
                // PS2X_FRAME_COUNTER_ADDR overrides it (0 = off).
                static const uint32_t frameCounterAddr = []
                {
                    const char *v = std::getenv("PS2X_FRAME_COUNTER_ADDR");
                    return v ? static_cast<uint32_t>(std::strtoul(v, nullptr, 0)) : 0x7CE10Cu;
                }();
                static uint32_t lastFrames = 0u;
                double fps = -1.0;
                if (frameCounterAddr != 0u && frameCounterAddr + 4u <= PS2_RAM_SIZE && m_memory.getRDRAM())
                {
                    uint32_t frames = 0u;
                    std::memcpy(&frames, m_memory.getRDRAM() + frameCounterAddr, sizeof(frames));
                    fps = static_cast<double>(frames - lastFrames) / secs;
                    lastFrames = frames;
                }
                windowStart = now;
                windowTick = tick;
                if (baseTitle.empty())
                    baseTitle = g_hostWindowTitle;
                char title[256];
                if (fps >= 0.0 && fps < 1000.0)
                    std::snprintf(title, sizeof(title), "%s | %.0f FPS | %.1f VPS (%.0f%%)", baseTitle.c_str(), fps, vps,
                                  vps * 100.0 / 59.94);
                else
                    std::snprintf(title, sizeof(title), "%s | %.1f VPS (%.0f%%)", baseTitle.c_str(), vps, vps * 100.0 / 59.94);
                SetWindowTitle(title);
                if (++logCountdown >= 5)
                {
                    logCountdown = 0;
#if 1
                    const ps2sound::PipeStats audio = g_soundPipe.stats();
                    static uint64_t lastDry = 0u, lastStretched = 0u, lastDropped = 0u;
                    std::fprintf(stderr, "[speed] %.1f vblanks/s (%.0f%% of a PS2), %.1f game frames/s; audio: %llu ran dry, "
                                         "%.2f s stretched, %llu frames dropped, %.0f ms queued\n",
                                 vps, vps * 100.0 / 59.94, fps, (unsigned long long)(audio.dry - lastDry),
                                 (audio.stretched - lastStretched) / 48000.0, (unsigned long long)(audio.dropped - lastDropped),
                                 g_soundPipe.queued_ms());
                    lastDry = audio.dry;
                    lastStretched = audio.stretched;
                    lastDropped = audio.dropped;
#else
                    std::fprintf(stderr, "[speed] %.1f vblanks/s (%.0f%% of a PS2), %.1f game frames/s\n", vps,
                                 vps * 100.0 / 59.94, fps);
#endif
                }
            }
        }

        if (WindowShouldClose())
        {
            RUNTIME_LOG("[run] window close requested, breaking out of loop");
            requestStop();
            break;
        }
    }

    requestStop();
    if (gameThread.joinable())
    {
        gameThread.join();
    }

    if (m_debugUiInitialized && m_debugUiShutdownCallback)
    {
        m_debugUiShutdownCallback(*this, m_debugUiUserData);
        m_debugUiInitialized = false;
    }
    shutdownHostGraphics();

    RUNTIME_LOG("[run] exiting loop");
}

std::string PS2Runtime::dispatchHistoryString() const
{
    return formatDispatchHistory();
}
