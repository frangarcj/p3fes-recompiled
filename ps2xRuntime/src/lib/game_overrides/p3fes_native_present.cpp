#include "p3fes_native_present.h"
#include "p3fes_native_movie.h"
#include "p3fes_scene_forward.h"
#include "p3fes_vhs.h"
#include "../gs/gs_draw_control.h"
#include "runtime/ps2_perf.h"
#if defined(PS2X_P3FES_FRAME_TRACE)
#include "p3fes_frame_trace.h"
#endif

#if !defined(__ANDROID__)

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <optional>
#include <string_view>
#include <cstring>
#include <cmath>
#include <functional>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <type_traits>
#include <variant>
#include <vector>
#include <string>

#if defined(PLATFORM_VITA)
#include <psp2/display.h>
#include <psp2/kernel/clib.h>
#include <psp2/kernel/processmgr.h>
#endif

namespace p3fes_native_present
{
using namespace p3fes::native_renderer;

namespace
{
struct MeshDraw
{
    MeshId id = 0;
    Matrix4 model = kIdentityMatrix;
    MeshDrawState state{};

    MeshDraw() = default;
    // Builds the state in place from the caller's, instead of default-constructing it and
    // move-assigning over it (which also destroys the empty vectors it replaces).
    MeshDraw(MeshId meshId, const Matrix4 &meshModel, MeshDrawState &&meshState)
        : id(meshId), model(meshModel), state(std::move(meshState)) {}
};

// A draw of a retained record (drawMeshShared): the immutable state belongs to the producer's static-atomic cache, which
// keeps the other reference; nobody on either side mutates it. A small alternative of its own: the draw of a cached
// atomic writes ~130 bytes instead of a whole MeshDraw with its default-constructed state.
struct SharedMeshDraw
{
    MeshId id = 0;
    Matrix4 model = kIdentityMatrix;
    std::shared_ptr<const MeshDrawState> state;
    // The draw's own material colours (RGBA bytes packed as they lie in guest memory) when they are not the ones the
    // retained state holds: the host copies the state and patches the colours (colorCount <= 8).
    uint32_t colorOverride[8];
    uint8_t colorCount = 0;

    SharedMeshDraw(MeshId meshId, const Matrix4 &meshModel, const std::shared_ptr<const MeshDrawState> &retained, const uint32_t *colors,
                   uint32_t count)
        : id(meshId), model(meshModel), state(retained), colorCount(static_cast<uint8_t>(count))
    {
        for (uint32_t i = 0; i < count; ++i) colorOverride[i] = colors[i];
    }
};

struct TransientMeshDraw
{
    MeshData mesh;
    Matrix4 model = kIdentityMatrix;
    MeshDrawState state{};
};

struct WorldLineDraw
{
    std::vector<Vertex> vertices;
    Matrix4 model = kIdentityMatrix;
    std::string textureName;
    MeshDrawState state{};
};

struct ScreenDraw
{
    std::vector<ScreenVertex> vertices;
    float sourceWidth = 640.0f;
    float sourceHeight = 448.0f;
    std::string textureName;
    ScreenDrawState state{};
    bool lines = false;

    ScreenDraw() = default;
    // built in place in the frame's draw list (one move of the vertices and the name instead of two)
    ScreenDraw(std::vector<ScreenVertex> &&v, float width, float height, std::string &&name, const ScreenDrawState &drawState, bool asLines)
        : vertices(std::move(v)), sourceWidth(width), sourceHeight(height), textureName(std::move(name)), state(drawState), lines(asLines)
    {
    }
};

// ---- Compact 2-D records (P3FES_IM2D_CMD, see p3fes_renderware.cpp) -----------------------------------------------------
// A screen draw recorded as a few words: its vertices live in one array for the whole frame, its texture name and its
// draw state (with the source size) are interned per frame. The array, the state table and the name table are
// recycled from frame to frame, so a steady-state quad allocates nothing.
struct ScreenStateEntry
{
    ScreenDrawState state{};
    float sourceWidth = 640.0f;
    float sourceHeight = 448.0f;
};

// Vertices of a frame's compact screen draws. malloc'd storage that is not initialised on growth (the caller writes
// every vertex it reserves); ScreenVertex is trivially copyable.
struct ScreenVertexArena
{
    ScreenVertex *data = nullptr;
    size_t size = 0, capacity = 0;
    ScreenVertexArena() = default;
    ScreenVertexArena(const ScreenVertexArena &) = delete;
    ScreenVertexArena &operator=(const ScreenVertexArena &) = delete;
    ScreenVertexArena(ScreenVertexArena &&other) noexcept : data(other.data), size(other.size), capacity(other.capacity)
    {
        other.data = nullptr;
        other.size = other.capacity = 0;
    }
    ScreenVertexArena &operator=(ScreenVertexArena &&other) noexcept
    {
        if (this != &other)
        {
            std::free(data);
            data = other.data;
            size = other.size;
            capacity = other.capacity;
            other.data = nullptr;
            other.size = other.capacity = 0;
        }
        return *this;
    }
    ~ScreenVertexArena() { std::free(data); }
    // Room for `count` more vertices; returns where they go. The pointer is valid until the next reserve.
    ScreenVertex *append(size_t count)
    {
        if (__builtin_expect(size + count > capacity, 0))
        {
            size_t grown = capacity ? capacity * 2u : 4096u;
            while (grown < size + count) grown *= 2u;
            ScreenVertex *bigger = static_cast<ScreenVertex *>(std::realloc(data, grown * sizeof(ScreenVertex)));
            if (!bigger)
            {
                std::fprintf(stderr, "[p3fes-native] no memory for the 2-D draws of one frame: %u vertices, %u more wanted\n",
                             static_cast<unsigned>(size), static_cast<unsigned>(count));
                std::abort();
            }
            data = bigger;
            capacity = grown;
        }
        ScreenVertex *out = data + size;
        size += count;
        return out;
    }
};

struct ScreenArena
{
    ScreenVertexArena vertices;
    std::vector<ScreenStateEntry> states;
    std::vector<std::string> names; // names[0] is "" (no texture)
    void reset()
    {
        vertices.size = 0;
        states.clear();
        names.clear();
        names.emplace_back();
    }
};

struct ScreenRec
{
    uint32_t first = 0, count = 0;
    uint32_t texture = 0, state = 0;
    bool lines = false;
};

struct ClearDraw
{
    ClearColor color{};
    bool colorBuffer = false;
    bool depthBuffer = false;
};

struct CameraDraw
{
    Camera camera{};
};

// Brackets the draws of a render-to-texture pass. The host renders every bracketed run before the
// frame's own draws (see renderHostFrame), so a pass can be sampled by any draw of the same frame.
struct TargetDraw
{
    std::string name;
    uint32_t width = 0, height = 0;
    bool begin = false;
};

struct TextureDefinition
{
    TextureData texture;
    uint64_t revision = 0;
    // Host thread only: g_uploadEpoch when this definition's revision was last found uploaded in the renderer, so a
    // later frame referencing the same definition skips the name lookups (see ensureTexture).
    mutable uint64_t readyEpoch = 0;
};

using Draw = std::variant<MeshDraw, TransientMeshDraw, WorldLineDraw, ScreenDraw, ClearDraw, CameraDraw, TargetDraw, SharedMeshDraw, ScreenRec>;

struct Frame
{
    Camera camera{};
    Camera recordedCamera{};
    ClearColor clear{};
    std::vector<Draw> draws;
    ScreenArena screen; // what the ScreenRec draws refer to
    bool hasTargets = false;
    // Definitions this frame references, kept alive until it is consumed. The producer appends each
    // texture at most once per frame (see retainTexture); the host builds a name index when it
    // consumes the frame.
    std::vector<std::shared_ptr<const TextureDefinition>> textures;
    uint64_t sequence = 0;
#if defined(PS2X_P3FES_FRAME_TRACE)
    p3fes_frame_trace::Handle trace;
    std::vector<p3fes_frame_trace::Origin> drawOrigins;
#endif
};

// A screen draw as the host reads it, whichever way it was recorded (ScreenDraw owns its data, ScreenRec points into the
// frame's arena). `screen->x` and `*screen` work on the returned view like on a pointer to the old ScreenDraw.
struct VertexSpan
{
    const ScreenVertex *first = nullptr;
    size_t count = 0;
    const ScreenVertex *begin() const { return first; }
    const ScreenVertex *end() const { return first + count; }
    const ScreenVertex *data() const { return first; }
    size_t size() const { return count; }
    bool empty() const { return count == 0; }
    const ScreenVertex &operator[](size_t i) const { return first[i]; }
    const ScreenVertex &front() const { return first[0]; }
};
const std::string kNoName;
const ScreenDrawState kDefaultScreenState{};
struct ScreenView
{
    VertexSpan vertices;
    float sourceWidth = 640.0f;
    float sourceHeight = 448.0f;
    const std::string &textureName;
    const ScreenDrawState &state;
    bool lines = false;
    bool valid = false;
    const std::vector<ScreenVertex> *vector = nullptr; // the owning vector of a ScreenDraw (handed to the backend as it is)
    ScreenView() : textureName(kNoName), state(kDefaultScreenState) {}
    ScreenView(VertexSpan span, float width, float height, const std::string &name, const ScreenDrawState &drawState, bool asLines,
               const std::vector<ScreenVertex> *owner)
        : vertices(span), sourceWidth(width), sourceHeight(height), textureName(name), state(drawState), lines(asLines), valid(true), vector(owner)
    {
    }
    explicit operator bool() const { return valid; }
    const ScreenView *operator->() const { return this; }
    const ScreenView &operator*() const { return *this; }
};
inline ScreenView screenOf(const Frame &frame, const Draw &draw)
{
    if (const auto *old = std::get_if<ScreenDraw>(&draw))
        return ScreenView({old->vertices.data(), old->vertices.size()}, old->sourceWidth, old->sourceHeight, old->textureName, old->state,
                          old->lines, &old->vertices);
    if (const auto *rec = std::get_if<ScreenRec>(&draw))
    {
        const ScreenStateEntry &entry = frame.screen.states[rec->state];
        return ScreenView({frame.screen.vertices.data + rec->first, rec->count}, entry.sourceWidth, entry.sourceHeight,
                          frame.screen.names[rec->texture], entry.state, rec->lines, nullptr);
    }
    return ScreenView();
}
inline bool isScreenDraw(const Draw &draw)
{
    return std::holds_alternative<ScreenDraw>(draw) || std::holds_alternative<ScreenRec>(draw);
}
// What the backend's draw calls take: the owning vector of a ScreenDraw as it is, a copy in reused storage otherwise.
inline const std::vector<ScreenVertex> &backendVertices(const ScreenView &view)
{
    if (view.vector) return *view.vector;
    static std::vector<ScreenVertex> scratch;
    scratch.assign(view.vertices.begin(), view.vertices.end());
    return scratch;
}

// Threading. The guest game thread is the only producer (beginFrame ... endFrame, defineMesh,
// defineTexture, retireTexture); the presentation thread only swaps in the finished frame. So the
// frame under construction and the texture table are producer-private and are touched without a
// lock. g_mutex guards what both sides read or write: g_pending, g_meshDefinitions (written by the
// producer, copied by the host once per mesh), g_retiredTextures and g_statePool.
std::atomic<bool> g_active{false};
std::atomic<bool> g_hostPresentationPaused{false};
std::atomic<int> g_widescreen{0};
// Bumped by setActive(false) and shutdownHost; the producer drops its private state on the next call.
std::atomic<uint32_t> g_resetEpoch{0};
std::mutex g_mutex;
std::atomic<unsigned> g_submittedFrames{0u}, g_supersededFrames{0u};
std::optional<Frame> g_pending;
// Shared so that neither side copies a mesh (vertex/index arrays) while holding g_mutex: the producer
// builds the shared copy before taking the lock, the host copies the pointer.
std::unordered_map<MeshId, std::shared_ptr<const MeshData>> g_meshDefinitions;
std::unordered_map<std::string, std::weak_ptr<const TextureDefinition>> g_retiredTextures;
std::vector<MeshDrawState> g_statePool;
std::vector<ScreenArena> g_arenaPool; // arenas of consumed frames, for the producer's next frames (guarded by g_mutex)
std::atomic<uint32_t> g_textureDefinitionCount{0};
constexpr size_t kStatePoolLimit = 512;

// Producer-private state.
struct TextureEntry
{
    std::shared_ptr<const TextureDefinition> definition; // null once retired and not redefined
    uint64_t retainedSequence = 0; // frame sequence for which `slot` is valid
    uint32_t slot = 0;             // index into the building frame's `textures`
};
Frame g_building;
bool g_buildingOpen = false;
// Compact screen records. Producer-private: the mode, the spare arenas of superseded frames, the per-frame name table's
// helpers. Arenas the host is done with come back through g_arenaPool (guarded by g_mutex).
int g_screenRecMode = 0; // 0: ScreenDraw per draw (the previous path), 1: compact records, 2: compact records + whole-frame check
std::vector<ScreenArena> g_arenaSpare;
struct ScreenNameInfo
{
    TextureEntry *entry = nullptr; // the entry retainTexture would resolve the name to, valid while generation matches
    uint64_t generation = 0;
};
std::vector<ScreenNameInfo> g_screenNameInfo;  // parallel to g_building.screen.names
std::vector<uint16_t> g_screenNameIndex;       // open-addressed name -> id (0: empty)
// The old-form records of the frame being recorded (verify mode only): what the previous path would have recorded.
struct OldScreenRecord
{
    std::vector<ScreenVertex> vertices;
    float sourceWidth = 0.0f, sourceHeight = 0.0f;
    std::string textureName;
    ScreenDrawState state{};
    bool lines = false;
};
std::vector<OldScreenRecord> g_verifyOld;
constexpr size_t kArenaPoolLimit = 4;
// Render-to-texture bracket being recorded: the display camera to restore at its end, and a flag
// that makes the next setCamera record even when it equals the display camera.
bool g_targetOpen = false;
bool g_forceCameraRecord = false;
Camera g_cameraBeforeTarget{};
uint64_t g_cameraEpoch = 1; // see cameraEpoch()
uint64_t g_screenEpoch = 1; // see screenEpoch()
float g_targetWidth = 0.0f, g_targetHeight = 0.0f;
uint64_t g_sequence = 0;
// retireMesh(): meshes waiting for the host to pass the last frame that may draw them, then (ids only) for the producer
// to drop their definitions, which only it writes. Both under g_mutex.
struct RetiredMesh { MeshId id; uint64_t sequence; };
std::vector<RetiredMesh> g_retiredMeshes;
std::vector<MeshId> g_releasedMeshes;
uint32_t g_producerEpoch = 0;
size_t g_lastFrameDrawCount = 0;
std::unordered_map<std::string, TextureEntry> g_textureDefinitions;
std::vector<std::string> g_retiredEntryNames;
// Direct-mapped front for g_textureDefinitions keyed by the name's bytes (names of up to 15 chars, which
// is every name prepareNativeRasterTexture generates in practice): skips hashing and the bucket walk.
// Entries point at map nodes, which are stable until erased; every erase clears this cache.
struct NameCacheSlot
{
    uint64_t key0 = 0, key1 = 0;
    TextureEntry *entry = nullptr;
};
NameCacheSlot g_nameCache[256];
// Bumped whenever TextureEntry nodes may have been erased (clearNameCache is called before every erase or clear of
// g_textureDefinitions): retained-draw plans that hold entry pointers are valid only for the generation they were made in.
uint64_t g_textureTableGen = 1;
void clearNameCache()
{
    for (NameCacheSlot &slot : g_nameCache) slot = {};
    ++g_textureTableGen;
}
std::vector<MeshDrawState> g_stateStock;
// stockDrawState() bookkeeping: the state handed out is the back of g_stateStock (g_stockLent) or g_lentScratch.
// A producer reset that arrives while the stock's back is lent clears the stock when the loan ends.
MeshDrawState g_lentScratch;
bool g_stockLent = false;
bool g_stockClearPending = false;
// Direct-mapped MeshId -> material count of its definition, so a draw does not walk g_meshDefinitions
// (hash, bucket, node, vector header: four dependent loads) just to learn there is nothing to retain.
// Definitions are never replaced (a new mesh has a new id); dropReleasedMeshes and syncProducer clear the slots.
struct MaterialCountSlot
{
    MeshId id = 0;
    uint32_t count = 0;
    bool valid = false;
};
MaterialCountSlot g_materialCountCache[256];

// Host-thread-only state.
std::unique_ptr<Renderer> g_renderer;
std::unordered_set<MeshId> g_uploaded;
std::unordered_map<std::string, uint64_t> g_uploadedTextures;
uint64_t g_uploadEpoch = 1; // bumped whenever an uploaded texture is removed (invalidates readyEpoch)
std::optional<Frame> g_hostFrame;
// Open-addressed name -> definition index over g_hostFrame->textures (later duplicates win).
std::vector<const TextureDefinition *> g_hostTextureIndex;
std::vector<const TextureDefinition *> g_hostTextureList;
uint32_t g_errors = 0;

// Draws the host thread could not submit, by reason (host thread only). Every drop is logged ("[native-skip]": the
// first 24 in full, then every 512th) and summarised in the 5-second "[native-skip] totals" line, so a missing object
// on the console can be told from a draw that never reached the backend.
enum SkipReason : unsigned { kSkipMeshNoDefinition, kSkipMeshUploadFailed, kSkipTransientTexture, kSkipTransientUpload,
                             kSkipLinesTexture, kSkipScreenTexture, kSkipReasons };
const char *const kSkipNames[kSkipReasons] = {"mesh-no-definition", "mesh-upload-failed", "transient-texture-missing",
                                              "transient-upload-failed", "lines-texture-missing", "screen-texture-missing"};
uint64_t g_skipCounts[kSkipReasons] = {};
uint64_t g_skipReported[kSkipReasons] = {};
uint64_t g_skipLogged = 0;

void noteSkip(SkipReason reason, uint64_t id, const char *detail)
{
    ++g_skipCounts[reason];
    ++g_skipLogged;
    if (g_skipLogged <= 24u || (g_skipLogged & 511u) == 0u)
        std::fprintf(stderr, "[native-skip] #%llu %s id=%llX%s%s (total of this kind %llu)\n", static_cast<unsigned long long>(g_skipLogged),
                     kSkipNames[reason], static_cast<unsigned long long>(id), detail && *detail ? " " : "", detail ? detail : "",
                     static_cast<unsigned long long>(g_skipCounts[reason]));
}

void reportSkips()
{
    static auto last = std::chrono::steady_clock::now();
    const auto now = std::chrono::steady_clock::now();
    if (std::chrono::duration<double>(now - last).count() < 5.0) return;
    last = now;
    bool any = false;
    for (unsigned i = 0; i < kSkipReasons; ++i)
        any = any || g_skipCounts[i] != g_skipReported[i];
    if (!any) return;
    std::fprintf(stderr, "[native-skip] totals (+ since last report)");
    for (unsigned i = 0; i < kSkipReasons; ++i)
    {
        std::fprintf(stderr, " %s=%llu(+%llu)", kSkipNames[i], static_cast<unsigned long long>(g_skipCounts[i]),
                     static_cast<unsigned long long>(g_skipCounts[i] - g_skipReported[i]));
        g_skipReported[i] = g_skipCounts[i];
    }
    std::fprintf(stderr, "\n");
}
bool g_textureUploadLogged = false;
bool g_textureUpdateLogged = false;
uint64_t g_presentedFrames = 0, g_textureUploads = 0, g_textureDeletes = 0;
uint32_t g_lastFrameDraws = 0, g_lastFrameMeshes = 0, g_lastFrameColorClearsAfterMesh = 0;
Camera g_lastFrameCamera{};

// Host-side frustum cull of retained meshes (P3FES_HOST_CULL=1 on, =verify counts only; default off until checked on the
// console). A retained mesh is immutable, so its local box is computed once from the definition; a draw whose 8 box
// corners all lie outside one side (x, y) of the camera's clip volume, or all behind the camera, cannot touch a pixel and
// is not sent to the backend. Skinned meshes (bones move the vertices) and transient meshes are never culled. The
// school entranceway draws ~200 sakura petals per frame, most of them outside the view, at ~68 us of GL work each.
struct CullBox { float lo[3], hi[3]; bool valid; };
std::unordered_map<MeshId, CullBox> g_cullBoxes; // host thread only
Camera g_cullCamera{};
bool g_cullCameraValid = false;
uint64_t g_cullTested = 0, g_cullCulled = 0, g_cullFrames = 0, g_extentHist[8] = {};
int hostCullMode()
{
    static const int mode = [] {
        const char *v = std::getenv("P3FES_HOST_CULL");
        if (!v || !*v || (v[0] == '0' && !v[1])) return 0;
        return std::strcmp(v, "verify") == 0 ? 2 : 1;
    }();
    return mode;
}

bool resourceDiagOn()
{
    static const bool enabled = [] {
        const char *value = std::getenv("P3FES_RESOURCE_DIAG");
        return value && *value == '1';
    }();
    return enabled;
}

// Host-thread timing of renderHostFrame, microseconds summed over the presented frames of one report window
// (P3FES_RESOURCE_DIAG=1; the clock is steady_clock, 1 us on the Vita).
struct HostTiming
{
    uint64_t frames = 0, total = 0;
    uint64_t prepass = 0;      // layer analysis for widescreen placement
    uint64_t preload = 0;      // texture index + texture uploads
    uint64_t targets = 0;      // render-to-texture passes
    uint64_t beginFrame = 0;   // backend beginFrame (acquire, clear)
    uint64_t meshes = 0;       // mesh / transient mesh / world line replays, ensure + draw
    uint64_t screenEnsure = 0, screenPlace = 0, screenDraw = 0; // screen draws: texture check, placement, backend call
    uint64_t other = 0;        // clear, camera
    uint64_t endFrame = 0;     // backend endFrame (swap)
    uint64_t post = 0;         // hand-back, retire, report
    uint64_t postFree = 0;     // of which dropping the frame (draw vectors and names)
    uint64_t meshEnsure = 0, meshPatch = 0, meshBackend = 0; // inside meshes: ensureMesh, colour-override copy, g_renderer->drawMesh
    uint32_t screenDraws = 0, meshDraws = 0, screenVertices = 0;
};
HostTiming g_timing;
inline uint64_t nowUs()
{
#if defined(PLATFORM_VITA)
    return sceKernelGetProcessTimeWide();
#else
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
#endif
}
// Producer-side lock that reports how long it waited for g_mutex to the frame histogram
// (PS2X_FRAME_HIST=1, EeScheduler.cpp); a plain lock_guard otherwise.
extern "C" void ps2xFrameHistAddLock(uint64_t us);
extern "C" int ps2xFrameHistEnabled();
struct ProducerLock
{
    std::unique_lock<std::mutex> lock;
    ProducerLock()
    {
        static const bool timed = ps2xFrameHistEnabled() != 0;
        if (!timed) { lock = std::unique_lock<std::mutex>(g_mutex); return; }
        const uint64_t start = nowUs();
        lock = std::unique_lock<std::mutex>(g_mutex);
        ps2xFrameHistAddLock(nowUs() - start);
    }
};
void clockCostProbe()
{
    static bool done = false;
    if (done) return;
    done = true;
    volatile uint64_t sink = 0;
    const uint64_t a = nowUs();
    for (int i = 0; i < 2000; ++i) sink = sink + nowUs();
    const uint64_t b = nowUs();
    for (int i = 0; i < 2000; ++i) sink = sink + static_cast<uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
    const uint64_t c = nowUs();
    std::fprintf(stderr, "[native-host] clock cost: nowUs=%.3f us, steady_clock=%.3f us\n", (b - a) / 2000.0, (c - b) / 2000.0);
}

void reportResources()
{
    reportSkips();
    if (!resourceDiagOn()) return;
    using Clock = std::chrono::steady_clock;
    static auto last = Clock::now();
    static uint64_t frames = 0, uploads = 0;
    const auto now = Clock::now();
    const double seconds = std::chrono::duration<double>(now - last).count();
    if (seconds < 5.0) return;
    // The lock only covers reading the size: printing under it blocked the game thread for the length of the log
    // write (10-40 ms to ux0:) every five seconds.
    size_t retiredCount = 0;
    {
        std::lock_guard lock(g_mutex);
        retiredCount = g_retiredTextures.size();
    }
    std::fprintf(stderr, "[native-present] fps=%.2f uploads=%llu deletes=%llu textures=%u pending-retire=%u\n",
        (g_presentedFrames - frames) / seconds,
        static_cast<unsigned long long>(g_textureUploads - uploads),
        static_cast<unsigned long long>(g_textureDeletes), static_cast<unsigned>(g_textureDefinitionCount.load(std::memory_order_relaxed)), static_cast<unsigned>(retiredCount));
    std::fprintf(stderr,
        "[native-frame] draws=%u meshes=%u color-clears-after-mesh=%u matrices=%u pos=%.3f,%.3f,%.3f z=%.6f,%.6f,%.6f\n",
        g_lastFrameDraws, g_lastFrameMeshes, g_lastFrameColorClearsAfterMesh,
        g_lastFrameCamera.useMatrices ? 1u : 0u,
        g_lastFrameCamera.position[0], g_lastFrameCamera.position[1], g_lastFrameCamera.position[2],
        g_lastFrameCamera.projection[10], g_lastFrameCamera.projection[11], g_lastFrameCamera.projection[14]);
    if (hostCullMode())
        std::fprintf(stderr, "[native-cull] mode=%s per frame: tested=%.1f culled=%.1f\n", hostCullMode() == 2 ? "verify" : "on",
                     g_cullFrames ? double(g_cullTested) / double(g_cullFrames) : 0.0, g_cullFrames ? double(g_cullCulled) / double(g_cullFrames) : 0.0);
    if (hostCullMode() == 2)
    {
        std::fprintf(stderr, "[native-cull] extent px <1/<2/<4/<8/<16/<64/>=64/n.a. per frame:");
        for (int i = 0; i < 8; ++i)
            std::fprintf(stderr, " %.1f", g_cullFrames ? double(g_extentHist[i]) / double(g_cullFrames) : 0.0);
        std::fprintf(stderr, "\n");
        for (auto &h : g_extentHist) h = 0;
    }
    g_cullTested = g_cullCulled = g_cullFrames = 0;
    frames = g_presentedFrames; uploads = g_textureUploads; last = now;
    const HostTiming &t = g_timing;
    if (t.frames)
    {
        const double n = static_cast<double>(t.frames);
        const double sd = std::max<double>(t.screenDraws, 1.0);
        std::fprintf(stderr,
            "[native-host] frames=%llu total=%.2fms prepass=%.2f preload=%.2f targets=%.2f begin=%.2f meshes=%.2f(%.1f draws) "
            "screen=%.2f(%.1f draws, %.0f verts) other=%.2f end=%.2f post=%.2f(free %.2f) | per screen draw us: ensure=%.1f place=%.1f backend=%.1f\n",
            static_cast<unsigned long long>(t.frames), t.total / n / 1000.0, t.prepass / n / 1000.0, t.preload / n / 1000.0,
            t.targets / n / 1000.0, t.beginFrame / n / 1000.0, t.meshes / n / 1000.0, t.meshDraws / n,
            (t.screenEnsure + t.screenPlace + t.screenDraw) / n / 1000.0, t.screenDraws / n, t.screenVertices / n,
            t.other / n / 1000.0, t.endFrame / n / 1000.0, (t.post + t.postFree) / n / 1000.0, t.postFree / n / 1000.0,
            t.screenEnsure / sd, t.screenPlace / sd, t.screenDraw / sd);
        std::fprintf(stderr, "[native-host] meshes split: ensure=%.2f patch-copy=%.2f backend-drawMesh=%.2f ms/frame\n",
                     t.meshEnsure / n / 1000.0, t.meshPatch / n / 1000.0, t.meshBackend / n / 1000.0);
    }
    if (g_renderer)
    {
        const std::string backend = g_renderer->drainDiagReport();
        if (!backend.empty()) std::fputs(backend.c_str(), stderr);
    }
    g_timing = {};
}

// Producer side, while a frame is being recorded. A resource may be destroyed by the game before
// this frame reaches the graphics thread, so the frame keeps its own reference to every definition
// it uses. A name already retained in this frame costs one hash lookup and no allocation; a
// redefinition of the name since then replaces the retained definition (latest wins).
void retainTexture(const std::string &name)
{
    if (name.empty()) return;
    TextureEntry *cachedEntry = nullptr;
    NameCacheSlot *slot = nullptr;
    uint64_t key[2] = {0, 0};
    if (name.size() <= 15)
    {
        // A string of up to 15 chars owns at least 16 readable bytes (inline buffer, or a heap block
        // whose capacity exceeds 15), so two fixed 8-byte loads are safe; mask off what is past the end.
        const size_t size = name.size();
        std::memcpy(&key[0], name.data(), 8);
        std::memcpy(&key[1], name.data() + 8, 8);
        if (size < 8)
        {
            key[0] &= (1ull << (8 * size)) - 1;
            key[1] = 0;
        }
        else
            key[1] &= size == 8 ? 0ull : (1ull << (8 * (size - 8))) - 1;
        slot = &g_nameCache[((key[0] * 0x9E3779B97F4A7C15ull) ^ (key[1] * 0xC2B2AE3D27D4EB4Full)) >> 56];
        if (slot->entry && slot->key0 == key[0] && slot->key1 == key[1])
            cachedEntry = slot->entry;
    }
    if (!cachedEntry)
    {
        const auto found = g_textureDefinitions.find(name);
        if (found == g_textureDefinitions.end()) return;
        cachedEntry = &found->second;
        if (slot) *slot = {key[0], key[1], cachedEntry};
    }
    if (!cachedEntry->definition) return;
    TextureEntry &entry = *cachedEntry;
    if (entry.retainedSequence == g_building.sequence)
    {
        auto &held = g_building.textures[entry.slot];
        if (held != entry.definition) held = entry.definition;
        return;
    }
    entry.retainedSequence = g_building.sequence;
    entry.slot = static_cast<uint32_t>(g_building.textures.size());
    g_building.textures.push_back(entry.definition);
}

// The entry retainTexture resolves `name` to, or null (no entry for it yet). Same lookups as retainTexture.
TextureEntry *findTextureEntry(const std::string &name)
{
    if (name.empty()) return nullptr;
    if (name.size() <= 15)
    {
        uint64_t key[2] = {0, 0};
        const size_t size = name.size();
        std::memcpy(&key[0], name.data(), 8);
        std::memcpy(&key[1], name.data() + 8, 8);
        if (size < 8)
        {
            key[0] &= (1ull << (8 * size)) - 1;
            key[1] = 0;
        }
        else
            key[1] &= size == 8 ? 0ull : (1ull << (8 * (size - 8))) - 1;
        NameCacheSlot &slot = g_nameCache[((key[0] * 0x9E3779B97F4A7C15ull) ^ (key[1] * 0xC2B2AE3D27D4EB4Full)) >> 56];
        if (slot.entry && slot.key0 == key[0] && slot.key1 == key[1]) return slot.entry;
        const auto found = g_textureDefinitions.find(name);
        if (found == g_textureDefinitions.end()) return nullptr;
        slot = {key[0], key[1], &found->second};
        return &found->second;
    }
    const auto found = g_textureDefinitions.find(name);
    return found == g_textureDefinitions.end() ? nullptr : &found->second;
}

// retainTexture for an entry that is already known (the body that follows the lookup there).
inline void retainEntry(TextureEntry &entry)
{
    if (!entry.definition) return;
    if (entry.retainedSequence == g_building.sequence)
    {
        auto &held = g_building.textures[entry.slot];
        if (held != entry.definition) held = entry.definition;
        return;
    }
    entry.retainedSequence = g_building.sequence;
    entry.slot = static_cast<uint32_t>(g_building.textures.size());
    g_building.textures.push_back(entry.definition);
}

// A draw state kept by the producer (makeRetainedState) with the texture entries its names resolve to, so that
// re-submitting it each frame does not hash the names again.
struct RetainedState : MeshDrawState
{
    explicit RetainedState(const MeshDrawState &state) : MeshDrawState(state) {}
    struct Item
    {
        TextureEntry *entry;
        const std::string *name;
    };
    mutable uint64_t planGen = 0;     // g_textureTableGen the plan was made for (0: none yet)
    mutable bool planUsable = false;  // false: the plain retainPasses path is used
    mutable std::vector<Item> plan;
};

void retainMaterials(const MeshData &mesh, size_t first = 0)
{
    for (size_t i = first; i < mesh.materials.size(); ++i)
        retainTexture(mesh.materials[i].textureName);
}

void retainPasses(const MeshDrawState &state)
{
    for (const auto &name : state.materialTextures) retainTexture(name);
    for (const auto &pass : state.materialDualPasses)
        if (pass.enabled) retainTexture(pass.textureName);
    for (const auto &pass : state.materialEnvPasses)
        if (pass.enabled) retainTexture(pass.textureName);
}

// Drops private state left over from a previous activation (setActive(false) / shutdownHost).
void syncProducer()
{
    const uint32_t epoch = g_resetEpoch.load(std::memory_order_acquire);
    if (epoch == g_producerEpoch) return;
    g_producerEpoch = epoch;
    g_building = {};
    g_buildingOpen = false;
    g_targetOpen = g_forceCameraRecord = false;
    ++g_cameraEpoch;
    ++g_screenEpoch;
    clearNameCache();
    g_textureDefinitions.clear();
    g_retiredEntryNames.clear();
    if (g_stockLent) g_stockClearPending = true; else g_stateStock.clear();
    for (MaterialCountSlot &slot : g_materialCountCache) slot = {};
    g_textureDefinitionCount.store(0, std::memory_order_relaxed);
    // The tables are emptied under the lock but destroyed after it (freeing the meshes takes a while).
    std::unordered_map<MeshId, std::shared_ptr<const MeshData>> oldMeshes;
    std::unordered_map<std::string, std::weak_ptr<const TextureDefinition>> oldRetired;
    std::vector<MeshDrawState> oldPool;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        oldMeshes.swap(g_meshDefinitions);
        oldRetired.swap(g_retiredTextures);
        oldPool.swap(g_statePool);
    }
}

// P3FES_CUT_STATEPOOL=0: only MeshDraw states go back to the producer's pool (the previous behaviour). By default the
// states of transient meshes (particle tanks, dynamic geometry) are recycled too: without it every such draw built
// a fresh state, 5 vector allocations each.
static bool g_cutsEnabled = true; // setCutsEnabled(); producer thread only
bool recycleTransientStates()
{
    static const bool on = [] { const char *v = std::getenv("P3FES_CUT_STATEPOOL"); return !v || *v != '0'; }();
    return on && g_cutsEnabled;
}

// Resets a drawn state for reuse while keeping its vectors' storage.
void resetForReuse(MeshDrawState &state)
{
#define P3FES_KEEP_VECTORS(X) \
    X(materialSamplers) X(materialTextures) X(materialColors) X(materialUvTransforms) \
    X(materialDualPasses) X(materialEnvPasses) X(materialBlends) X(directionalLights) \
    X(localLights) X(skinPalette)
#define X(name) auto name = std::move(state.name);
    P3FES_KEEP_VECTORS(X)
#undef X
    state = MeshDrawState{};
#define X(name) name.clear(); state.name = std::move(name);
    P3FES_KEEP_VECTORS(X)
#undef X
#undef P3FES_KEEP_VECTORS
}

#if defined(PS2X_P3FES_FRAME_TRACE)
void recordDrawOrigin()
{
    if (g_building.trace)
        g_building.drawOrigins.push_back(p3fes_frame_trace::origin());
}

const std::string *firstTexture(const MeshDrawState &state)
{
    for (const auto &name : state.materialTextures)
        if (!name.empty()) return &name;
    for (const auto &pass : state.materialDualPasses)
        if (pass.enabled && !pass.textureName.empty()) return &pass.textureName;
    for (const auto &pass : state.materialEnvPasses)
        if (pass.enabled && !pass.textureName.empty()) return &pass.textureName;
    return nullptr;
}

p3fes_frame_trace::DrawInfo drawInfo(const Frame &frame, const Draw &draw, uint32_t index)
{
    p3fes_frame_trace::DrawInfo info;
    info.index = index;
    if (index < frame.drawOrigins.size()) info.origin = frame.drawOrigins[index];
    const std::string *textureName = nullptr;
    if (const auto *mesh = std::get_if<MeshDraw>(&draw))
    {
        info.kind = "mesh";
        textureName = firstTexture(mesh->state);
    }
    else if (const auto *shared = std::get_if<SharedMeshDraw>(&draw))
    {
        info.kind = "mesh";
        textureName = firstTexture(*shared->state);
    }
    else if (const auto *transient = std::get_if<TransientMeshDraw>(&draw))
    {
        info.kind = "transient-mesh";
        textureName = firstTexture(transient->state);
        if (!textureName)
            for (const auto &material : transient->mesh.materials)
                if (!material.textureName.empty()) { textureName = &material.textureName; break; }
    }
    else if (const auto *lines = std::get_if<WorldLineDraw>(&draw))
    {
        info.kind = "world-lines";
        if (!lines->textureName.empty()) textureName = &lines->textureName;
    }
    else if (const ScreenView screen = screenOf(frame, draw))
    {
        info.kind = screen->lines ? "screen-lines" : "screen-triangles";
        if (!screen->textureName.empty()) textureName = &screen->textureName;
        info.sourceWidth = screen->sourceWidth;
        info.sourceHeight = screen->sourceHeight;
        info.vertices.assign(screen->vertices.begin(), screen->vertices.end());
        info.state = screen->state;
    }
    else if (std::holds_alternative<ClearDraw>(draw)) info.kind = "clear";
    else if (std::holds_alternative<TargetDraw>(draw)) info.kind = "target";
    else info.kind = "camera";

    if (textureName)
    {
        info.texture = *textureName;
        for (auto it = frame.textures.rbegin(); it != frame.textures.rend(); ++it)
            if ((*it)->texture.name == *textureName)
            {
                info.textureWidth = (*it)->texture.width;
                info.textureHeight = (*it)->texture.height;
                info.textureRevision = (*it)->revision;
                break;
            }
    }
    return info;
}
#endif

// After the frame `sequence` was rendered: frees the GPU copies of the meshes no later frame draws.
void collectRetiredMeshes(uint64_t sequence)
{
    constexpr size_t kMaxPerFrame = 64u; // a scene change retires hundreds: spread them
    static std::vector<MeshId> ids;
    ids.clear();
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        size_t kept = 0u;
        for (const RetiredMesh &mesh : g_retiredMeshes)
        {
            if (mesh.sequence <= sequence && ids.size() < kMaxPerFrame)
            {
                ids.push_back(mesh.id);
                g_releasedMeshes.push_back(mesh.id);
            }
            else
                g_retiredMeshes[kept++] = mesh;
        }
        g_retiredMeshes.resize(kept);
    }
    for (const MeshId id : ids)
    {
        if (g_uploaded.erase(id) != 0u && g_renderer)
            g_renderer->removeMesh(id);
        g_cullBoxes.erase(id);
    }
}

void collectRetiredTextures()
{
    std::vector<std::string> released;
    {
        std::lock_guard lock(g_mutex);
        for (auto it = g_retiredTextures.begin(); it != g_retiredTextures.end();)
        {
            if (it->second.expired())
            {
                released.push_back(it->first);
                it = g_retiredTextures.erase(it);
            }
            else ++it;
        }
    }
    for (const auto &name : released)
    {
        if (g_renderer) g_renderer->removeTexture(name);
        g_uploadedTextures.erase(name);
        ++g_uploadEpoch;
        ++g_textureDeletes;
    }
}

// ---- Frame diagnostics -------------------------------------------------------------------------
// P3FES_FRAME_DIAG=<seconds>[,<seconds>...]: that many seconds after the first presented frame,
// log the frame's screen-space draws ("[p3fes-frame]" lines) and save the finished picture as
// frame-<seconds>.p3fb next to the log (ux0:data/p3fes/ on the Vita, where it is copied from the
// displayed framebuffer, so it shows what the hardware produced).
struct FrameDiag
{
    bool dump = false, capture = false;
};
std::vector<double> g_diagTimes;
size_t g_diagNext = 0;
int g_diagLabel = 0;
std::chrono::steady_clock::time_point g_diagStart{};

// On demand: create the (empty) file capture.req next to the log, e.g. over FTP while the game runs.
// It is looked for once a second; the frame is saved as frame-<n>.p3fb (n counts up from 1000) and
// the request file is removed.
bool captureRequested(uint64_t presentedFrames)
{
    if (presentedFrames % 30u != 0u)
        return false;
#if defined(PLATFORM_VITA)
    const char *request = "ux0:data/p3fes/capture.req";
#else
    const char *request = "capture.req";
#endif
    FILE *file = std::fopen(request, "rb");
    if (!file)
        return false;
    std::fclose(file);
    std::remove(request);
    static int label = 1000;
    g_diagLabel = label++;
    return true;
}

FrameDiag frameDiagFor(uint64_t presentedFrames)
{
    if (captureRequested(presentedFrames))
        return {true, true};
    static const bool enabled = [] {
        const char *value = std::getenv("P3FES_FRAME_DIAG");
        if (!value || !*value) return false;
        for (const char *cursor = value; *cursor;)
        {
            char *end = nullptr;
            const double seconds = std::strtod(cursor, &end);
            if (end == cursor) break;
            g_diagTimes.push_back(seconds);
            cursor = *end == ',' ? end + 1 : end;
        }
        return !g_diagTimes.empty();
    }();
    if (!enabled || g_diagNext >= g_diagTimes.size())
        return {};
    const auto now = std::chrono::steady_clock::now();
    if (presentedFrames == 0u || g_diagStart.time_since_epoch().count() == 0)
        g_diagStart = now;
    if (std::chrono::duration<double>(now - g_diagStart).count() < g_diagTimes[g_diagNext])
        return {};
    g_diagLabel = static_cast<int>(g_diagTimes[g_diagNext]);
    ++g_diagNext;
    return {true, true};
}

std::string capturePath()
{
    char path[512];
#if defined(PLATFORM_VITA)
    std::snprintf(path, sizeof(path), "ux0:data/p3fes/frame-%d.p3fb", g_diagLabel);
#else
    // P3FES_CAPTURE_DIR: where desktop runs put their captures (several benches can run at once).
    const char *directory = std::getenv("P3FES_CAPTURE_DIR");
    std::snprintf(path, sizeof(path), "%s%sframe-%d.p3fb", directory ? directory : "", directory ? "/" : "", g_diagLabel);
#endif
    return path;
}

void dumpFrame(const Frame &frame, const std::function<std::string(const ScreenView &, size_t)> &placementOf)
{
    std::fprintf(stderr, "[p3fes-frame] t=%d sequence=%llu draws=%u targets=%d\n", g_diagLabel,
                 static_cast<unsigned long long>(frame.sequence), static_cast<unsigned>(frame.draws.size()), frame.hasTargets ? 1 : 0);
    uint32_t index = 0;
    size_t slot = static_cast<size_t>(-1);
    for (const Draw &draw : frame.draws)
    {
        ++slot;
        if (const ScreenView screen = screenOf(frame, draw))
        {
            float x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f, u0 = 1e9f, v0 = 1e9f, u1 = -1e9f, v1 = -1e9f;
            float z0 = 1e9f, z1 = -1e9f;
            for (const ScreenVertex &v : screen->vertices)
            {
                x0 = std::min(x0, v.x); x1 = std::max(x1, v.x); y0 = std::min(y0, v.y); y1 = std::max(y1, v.y);
                u0 = std::min(u0, v.u); u1 = std::max(u1, v.u); v0 = std::min(v0, v.v); v1 = std::max(v1, v.v);
                z0 = std::min(z0, v.z); z1 = std::max(z1, v.z);
            }
            uint32_t tw = 0, th = 0;
            for (auto it = frame.textures.rbegin(); it != frame.textures.rend(); ++it)
                if ((*it)->texture.name == screen->textureName)
                {
                    tw = (*it)->texture.width;
                    th = (*it)->texture.height;
                    break;
                }
            const ScreenDrawState &s = screen->state;
            const auto &c = screen->vertices.empty() ? std::array<std::uint8_t, 4>{} : screen->vertices[0].color;
            std::fprintf(stderr,
                "[p3fes-frame] %u screen%s n=%u src=%gx%g xy=%.1f,%.1f..%.1f,%.1f z=%.5f..%.5f uv=%.4f,%.4f..%.4f,%.4f "
                "tex=%s %ux%u blend=%u depth=%d/%d/%u atest=%d/%u/%u afail=%u clamp=%d%d linear=%d fog=%d rgba=%u,%u,%u,%u aonly=%d place=%s\n",
                index, screen->lines ? "-lines" : "", static_cast<unsigned>(screen->vertices.size()), screen->sourceWidth, screen->sourceHeight,
                x0, y0, x1, y1, z0, z1, u0, v0, u1, v1, screen->textureName.c_str(), tw, th,
                static_cast<unsigned>(s.blend), s.depthTest ? 1 : 0, s.depthWrite ? 1 : 0,
                static_cast<unsigned>(s.depthFunction), s.alphaTest.enabled ? 1 : 0, s.alphaTest.function,
                s.alphaTest.reference, static_cast<unsigned>(s.alphaFailAction), s.clampU ? 1 : 0, s.clampV ? 1 : 0,
                s.linearFilter ? 1 : 0, s.fog.enabled ? 1 : 0, c[0], c[1], c[2], c[3], s.alphaOnlyWrite ? 1 : 0,
                (placementOf ? placementOf(*screen, slot) : std::string()).c_str());
        }
        else if (const auto *target = std::get_if<TargetDraw>(&draw))
            std::fprintf(stderr, "[p3fes-frame] %u target %s %s %ux%u\n", index, target->begin ? "begin" : "end",
                         target->name.c_str(), target->width, target->height);
        else if (const auto *mesh = std::get_if<MeshDraw>(&draw))
        {
            const std::string *name = nullptr;
            for (const auto &texture : mesh->state.materialTextures)
                if (!texture.empty()) { name = &texture; break; }
            {
                // Per material: colour alpha, blend pair and the alpha range of its texture.
                const MeshDrawState &st = mesh->state;
                std::fprintf(stderr, "[p3fes-frame] %u mesh-materials atest=%d/%u/%u cull=%u ambient=%.2f,%.2f,%.2f dir=%u local=%u pos=%.0f,%.0f,%.0f:", index,
                             st.alphaTest.enabled ? 1 : 0, st.alphaTest.function, st.alphaTest.reference,
                             static_cast<unsigned>(st.cullMode), st.ambientLight[0], st.ambientLight[1], st.ambientLight[2],
                             static_cast<unsigned>(st.directionalLights.size()), static_cast<unsigned>(st.localLights.size()),
                             mesh->model[12], mesh->model[13], mesh->model[14]);
                for (size_t m = 0; m < st.materialTextures.size() && m < 6u; ++m)
                {
                    unsigned lo = 255u, hi = 0u, w = 0u, h = 0u;
                    for (auto it = frame.textures.rbegin(); it != frame.textures.rend(); ++it)
                        if ((*it)->texture.name == st.materialTextures[m])
                        {
                            const auto &rgba = (*it)->texture.rgba;
                            for (size_t i = 3; i < rgba.size(); i += 4)
                            {
                                lo = std::min<unsigned>(lo, rgba[i]);
                                hi = std::max<unsigned>(hi, rgba[i]);
                            }
                            w = (*it)->texture.width;
                            h = (*it)->texture.height;
                            break;
                        }
                    std::fprintf(stderr, " [%s %ux%u a=%u..%u col-a=%u blend=%u/%u]", st.materialTextures[m].c_str(), w, h, lo, hi,
                                 m < st.materialColors.size() ? st.materialColors[m][3] : 999u,
                                 m < st.materialBlends.size() && st.materialBlends[m].enabled ? st.materialBlends[m].src : 0u,
                                 m < st.materialBlends.size() && st.materialBlends[m].enabled ? st.materialBlends[m].dst : 0u);
                }
                std::fprintf(stderr, "\n");
            }
            std::fprintf(stderr, "[p3fes-frame] %u mesh %llX tex=%s mats=%u lit=%d blend=%d depth=%d/%d skin=%u\n", index,
                         static_cast<unsigned long long>(mesh->id), name ? name->c_str() : "-",
                         static_cast<unsigned>(mesh->state.materialTextures.size()), mesh->state.lightingEnabled ? 1 : 0,
                         mesh->state.blendEnabled ? 1 : 0, mesh->state.depthTest ? 1 : 0,
                         mesh->state.depthWrite ? 1 : 0, static_cast<unsigned>(mesh->state.skinPalette.size()));
        }
        else if (const auto *shared = std::get_if<SharedMeshDraw>(&draw))
        {
            const MeshDrawState &st = *shared->state;
            const std::string *name = nullptr;
            for (const auto &texture : st.materialTextures)
                if (!texture.empty()) { name = &texture; break; }
            std::fprintf(stderr, "[p3fes-frame] %u mesh %llX (retained) tex=%s mats=%u lit=%d blend=%d depth=%d/%d colors-override=%u pos=%.0f,%.0f,%.0f\n", index,
                         static_cast<unsigned long long>(shared->id), name ? name->c_str() : "-", static_cast<unsigned>(st.materialTextures.size()),
                         st.lightingEnabled ? 1 : 0, st.blendEnabled ? 1 : 0, st.depthTest ? 1 : 0, st.depthWrite ? 1 : 0,
                         static_cast<unsigned>(shared->colorCount), shared->model[12], shared->model[13], shared->model[14]);
        }
        else if (const auto *transient = std::get_if<TransientMeshDraw>(&draw))
        {
            const std::string *name = nullptr;
            for (const auto &texture : transient->state.materialTextures)
                if (!texture.empty()) { name = &texture; break; }
            if (!name)
                for (const auto &material : transient->mesh.materials)
                    if (!material.textureName.empty()) { name = &material.textureName; break; }
            std::fprintf(stderr, "[p3fes-frame] %u transient n=%u tex=%s blend=%d depth=%d/%d\n", index,
                         static_cast<unsigned>(transient->mesh.vertices.size()), name ? name->c_str() : "-",
                         transient->state.blendEnabled ? 1 : 0, transient->state.depthTest ? 1 : 0,
                         transient->state.depthWrite ? 1 : 0);
        }
        else if (const auto *clear = std::get_if<ClearDraw>(&draw))
            std::fprintf(stderr, "[p3fes-frame] %u clear color=%d depth=%d rgba=%u,%u,%u,%u\n", index,
                         clear->colorBuffer ? 1 : 0, clear->depthBuffer ? 1 : 0, clear->color.r, clear->color.g,
                         clear->color.b, clear->color.a);
        else if (std::holds_alternative<CameraDraw>(draw))
            std::fprintf(stderr, "[p3fes-frame] %u camera\n", index);
        else
            std::fprintf(stderr, "[p3fes-frame] %u world-lines\n", index);
        ++index;
    }
}

bool g_rendererCapture = false;
void requestCapture()
{
    g_rendererCapture = g_renderer->captureNextFrame(capturePath());
}

void finishCapture()
{
#if defined(PLATFORM_VITA)
    if (g_rendererCapture)
        return;
    // Copy what the display is showing: this is the picture the hardware produced, independent of
    // the GL layer.
    sceDisplayWaitVblankStartMulti(2);
    SceDisplayFrameBuf shown{};
    shown.size = sizeof(shown);
    if (sceDisplayGetFrameBuf(&shown, SCE_DISPLAY_SETBUF_NEXTFRAME) < 0 || !shown.base)
    {
        std::fprintf(stderr, "[p3fes-frame] capture: no display framebuffer\n");
        return;
    }
    const std::string path = capturePath();
    FILE *file = std::fopen(path.c_str(), "wb");
    if (!file)
        std::fprintf(stderr, "[p3fes-frame] capture: cannot create %s\n", path.c_str());
    else
    {
        const uint32_t header[2] = {static_cast<uint32_t>(shown.width), static_cast<uint32_t>(shown.height)};
        std::fwrite("P3FB", 1, 4, file);
        std::fwrite(header, sizeof(uint32_t), 2, file);
        // Copy out of display memory first and write once: writing row by row straight from the display
        // buffer stalled the render thread for good when the game thread was reading files (seen in battle).
        std::vector<uint8_t> copy(static_cast<size_t>(shown.width) * shown.height * 4u);
        for (uint32_t y = 0; y < shown.height; ++y)
            std::memcpy(copy.data() + static_cast<size_t>(y) * shown.width * 4u,
                        static_cast<const uint8_t *>(shown.base) + static_cast<size_t>(y) * shown.pitch * 4u,
                        static_cast<size_t>(shown.width) * 4u);
        std::fwrite(copy.data(), 1, copy.size(), file);
        std::fclose(file);
        std::fprintf(stderr, "[p3fes-frame] capture %s %ux%u format=%u\n", path.c_str(), shown.width, shown.height,
                     shown.pixelformat);
    }
#endif
}

bool ensureRenderer()
{
    if (!g_renderer)
        g_renderer = createPlatformRenderer();
    if (!g_renderer)
        return false;
    std::string error;
    if (!g_renderer->open(960, 544, "Persona 3 FES native", error))
    {
        if (g_errors++ < 4u)
            std::fprintf(stderr, "[p3fes-native] host renderer open failed: %s\n", error.c_str());
        return false;
    }
    return true;
}

bool ensureMesh(MeshId id)
{
    if (g_uploaded.find(id) != g_uploaded.end())
        return true;

    std::shared_ptr<const MeshData> meshPtr;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        const auto found = g_meshDefinitions.find(id);
        if (found == g_meshDefinitions.end())
        {
            noteSkip(kSkipMeshNoDefinition, id, "");
            return false;
        }
        meshPtr = found->second;
    }
    const MeshData &mesh = *meshPtr;
    std::string error;
    if (!g_renderer->uploadMesh(id, mesh, error))
    {
        if (g_errors++ < 8u)
            std::fprintf(stderr, "[p3fes-native] host mesh upload failed: %s\n", error.c_str());
        noteSkip(kSkipMeshUploadFailed, id, error.c_str());
        return false;
    }
    g_uploaded.insert(id);
    return true;
}

const CullBox &cullBoxOf(MeshId id)
{
    const auto cached = g_cullBoxes.find(id);
    if (cached != g_cullBoxes.end())
        return cached->second;
    CullBox box{{0, 0, 0}, {0, 0, 0}, false};
    std::shared_ptr<const MeshData> meshPtr;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        const auto found = g_meshDefinitions.find(id);
        if (found != g_meshDefinitions.end())
            meshPtr = found->second;
    }
    if (!meshPtr)
        return g_cullBoxes.emplace(id, box).first->second; // retried never: the definition is gone or not yet there
    const MeshData &mesh = *meshPtr;
    if (!mesh.skinned && !mesh.vertices.empty())
    {
        box.valid = true;
        for (int c = 0; c < 3; ++c) { box.lo[c] = 1e30f; box.hi[c] = -1e30f; }
        for (const Vertex &v : mesh.vertices)
            for (int c = 0; c < 3; ++c)
            {
                const float x = v.position[static_cast<size_t>(c)];
                if (!(x == x) || x > 1e8f || x < -1e8f) { box.valid = false; break; }
                box.lo[c] = std::min(box.lo[c], x);
                box.hi[c] = std::max(box.hi[c], x);
            }
    }
    return g_cullBoxes.emplace(id, box).first->second;
}

// Largest screen extent (in pixels of a 960-wide picture) of the box under the current camera; -1 when a corner is not in front.
float boxScreenExtent(const CullBox &box, const Matrix4 &model)
{
    if (!box.valid || !g_cullCameraValid || !g_cullCamera.useMatrices)
        return -1.0f;
    const Matrix4 &view = g_cullCamera.view, &projection = g_cullCamera.projection;
    float x0 = 1e30f, y0 = 1e30f, x1 = -1e30f, y1 = -1e30f;
    for (int corner = 0; corner < 8; ++corner)
    {
        const float p[3] = {(corner & 1) ? box.hi[0] : box.lo[0], (corner & 2) ? box.hi[1] : box.lo[1], (corner & 4) ? box.hi[2] : box.lo[2]};
        float w[3], v[3], c[4];
        for (int r = 0; r < 3; ++r)
            w[r] = model[static_cast<size_t>(r)] * p[0] + model[static_cast<size_t>(4 + r)] * p[1] + model[static_cast<size_t>(8 + r)] * p[2] + model[static_cast<size_t>(12 + r)];
        for (int r = 0; r < 3; ++r)
            v[r] = view[static_cast<size_t>(r)] * w[0] + view[static_cast<size_t>(4 + r)] * w[1] + view[static_cast<size_t>(8 + r)] * w[2] + view[static_cast<size_t>(12 + r)];
        for (int r = 0; r < 4; ++r)
            c[r] = projection[static_cast<size_t>(r)] * v[0] + projection[static_cast<size_t>(4 + r)] * v[1] + projection[static_cast<size_t>(8 + r)] * v[2] + projection[static_cast<size_t>(12 + r)];
        if (!(c[3] > 1.0e-4f))
            return -1.0f;
        const float x = c[0] / c[3], y = c[1] / c[3];
        x0 = std::min(x0, x); x1 = std::max(x1, x); y0 = std::min(y0, y); y1 = std::max(y1, y);
    }
    return std::max(x1 - x0, (y1 - y0) * 960.0f / 544.0f) * 0.5f * 960.0f;
}

// True when the mesh's box under `model` is certainly outside the current camera's x/y clip planes (or behind it).
bool boxOutsideView(const CullBox &box, const Matrix4 &model)
{
    if (!box.valid || !g_cullCameraValid || !g_cullCamera.useMatrices)
        return false;
    const Matrix4 &view = g_cullCamera.view, &projection = g_cullCamera.projection;
    unsigned outAll = 0x3Fu;
    for (int corner = 0; corner < 8; ++corner)
    {
        const float p[3] = {((corner & 1) ? box.hi[0] : box.lo[0]), (corner & 2) ? box.hi[1] : box.lo[1], (corner & 4) ? box.hi[2] : box.lo[2]};
        float w[3], v[3], c[4];
        for (int r = 0; r < 3; ++r)
            w[r] = model[static_cast<size_t>(r)] * p[0] + model[static_cast<size_t>(4 + r)] * p[1] + model[static_cast<size_t>(8 + r)] * p[2] + model[static_cast<size_t>(12 + r)];
        for (int r = 0; r < 3; ++r)
            v[r] = view[static_cast<size_t>(r)] * w[0] + view[static_cast<size_t>(4 + r)] * w[1] + view[static_cast<size_t>(8 + r)] * w[2] + view[static_cast<size_t>(12 + r)];
        for (int r = 0; r < 4; ++r)
            c[r] = projection[static_cast<size_t>(r)] * v[0] + projection[static_cast<size_t>(4 + r)] * v[1] + projection[static_cast<size_t>(8 + r)] * v[2] + projection[static_cast<size_t>(12 + r)];
        if (!(c[0] == c[0]) || !(c[1] == c[1]) || !(c[3] == c[3]))
            return false;
        const float guard = 0.08f * std::fabs(c[3]) + 1e-3f; // 8 % of w: widescreen/viewport differences never cut a visible draw
        unsigned out = 0u;
        if (c[3] <= 0.0f) out |= 0x20u;       // behind the camera
        if (c[0] < -c[3] - guard) out |= 1u;
        if (c[0] > c[3] + guard) out |= 2u;
        if (c[1] < -c[3] - guard) out |= 4u;
        if (c[1] > c[3] + guard) out |= 8u;
        // a corner behind the camera has no meaningful x/y side: only the "all behind" bit may combine
        if (c[3] <= 0.0f) out &= 0x20u;
        outAll &= out;
        if (!outAll)
            return false;
    }
    return outAll != 0u;
}

const TextureDefinition *findHostTexture(std::string_view name)
{
    if (g_hostTextureIndex.empty()) return nullptr;
    const size_t mask = g_hostTextureIndex.size() - 1;
    for (size_t i = std::hash<std::string_view>{}(name) & mask;; i = (i + 1) & mask)
    {
        const TextureDefinition *entry = g_hostTextureIndex[i];
        if (!entry) return nullptr;
        if (entry->texture.name == name) return entry;
    }
}

// Indexes g_hostFrame->textures by name; when a name appears twice the later (newer) definition wins.
void buildHostTextureIndex()
{
    size_t capacity = 16;
    while (capacity < g_hostFrame->textures.size() * 2) capacity *= 2;
    g_hostTextureIndex.assign(capacity, nullptr);
    g_hostTextureList.clear();
    const size_t mask = capacity - 1;
    for (const auto &definition : g_hostFrame->textures)
    {
        const std::string_view name = definition->texture.name;
        size_t i = std::hash<std::string_view>{}(name) & mask;
        while (g_hostTextureIndex[i] && g_hostTextureIndex[i]->texture.name != name)
            i = (i + 1) & mask;
        if (!g_hostTextureIndex[i]) g_hostTextureList.push_back(definition.get());
        else
            for (auto &listed : g_hostTextureList)
                if (listed == g_hostTextureIndex[i]) listed = definition.get();
        g_hostTextureIndex[i] = definition.get();
    }
}

bool ensureTexture(const std::string &name)
{
    if (name.empty())
        return true;

    const TextureDefinition *definition = nullptr;
    bool updating = false;
    {
        if (!g_hostFrame) return false;
        definition = findHostTexture(name);
        if (!definition)
            return false;
        if (definition->readyEpoch == g_uploadEpoch)
            return true;
        const auto uploaded = g_uploadedTextures.find(name);
        if (uploaded != g_uploadedTextures.end() && uploaded->second == definition->revision)
        {
            definition->readyEpoch = g_uploadEpoch;
            return true;
        }
        updating = uploaded != g_uploadedTextures.end();
    }

    std::string error;
    if (!g_renderer->uploadTexture(definition->texture, error))
    {
        if (g_errors++ < 8u)
            std::fprintf(stderr, "[p3fes-native] host texture upload failed: %s\n", error.c_str());
        return false;
    }
    g_uploadedTextures[name] = definition->revision;
    definition->readyEpoch = g_uploadEpoch;
    ++g_textureUploads;
    if (!g_textureUploadLogged)
    {
        g_textureUploadLogged = true;
        std::fprintf(stderr, "[p3fes-native] host texture upload active: %s %ux%u\n",
                     name.c_str(), definition->texture.width, definition->texture.height);
    }
    if (updating && !g_textureUpdateLogged)
    {
        g_textureUpdateLogged = true;
        std::fprintf(stderr, "[p3fes-native] host texture in-place update active: %s %ux%u\n",
                     name.c_str(), definition->texture.width, definition->texture.height);
    }
    return true;
}
} // namespace

void setActive(bool active)
{
    g_active.store(active, std::memory_order_release);
    ps2x::gs::setPrimitiveRasterSuppressed(active);
    if (!active)
    {
        // The producer drops its private frame/texture state at its next call.
        g_resetEpoch.fetch_add(1u, std::memory_order_acq_rel);
        std::lock_guard<std::mutex> lock(g_mutex);
        g_pending.reset();
    }
}

bool active()
{
    return g_active.load(std::memory_order_acquire);
}

void setHostPresentationPaused(bool paused)
{
    const bool wasPaused = g_hostPresentationPaused.exchange(paused, std::memory_order_acq_rel);
    if (paused != wasPaused)
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        // Drop a frame recorded on the other side of the presentation mode
        // switch. During Sofdec the producer keeps ending frames so its command
        // memory stays bounded, but those frames must never be replayed after
        // the software-display path hands control back to vitaGL.
        g_pending.reset();
    }
}

MeshDrawState acquireDrawState()
{
    if (!active())
        return {};
    syncProducer();
    if (g_stateStock.empty())
        return {};
    MeshDrawState state = std::move(g_stateStock.back());
    g_stateStock.pop_back();
    return state;
}

MeshDrawState &stockDrawState()
{
    if (active())
    {
        syncProducer();
        if (!g_stateStock.empty())
        {
            g_stockLent = true;
            return g_stateStock.back();
        }
    }
    g_stockLent = false;
    return g_lentScratch;
}

// Ends the loan of stockDrawState(): the state was moved from (or is abandoned).
static void finishLentState()
{
    if (g_stockLent)
    {
        g_stateStock.pop_back();
        g_stockLent = false;
    }
    else
        g_lentScratch = MeshDrawState{};
    if (g_stockClearPending)
    {
        g_stockClearPending = false;
        g_stateStock.clear();
    }
}

void dropStockDrawState()
{
    finishLentState();
}

namespace { void dropReleasedMeshes(); }

void beginFrame(const Camera &camera, ClearColor clear)
{
    if (!active())
        return;
    syncProducer();
    if (g_buildingOpen)
        return;
    // Forget textures that were retired and not redefined (their entries only existed so a frame
    // that retained them could still be addressed by name).
    for (const std::string &name : g_retiredEntryNames)
    {
        const auto found = g_textureDefinitions.find(name);
        if (found != g_textureDefinitions.end() && !found->second.definition)
        {
            clearNameCache();
            g_textureDefinitions.erase(found);
        }
    }
    g_retiredEntryNames.clear();
    dropReleasedMeshes();
    // Reuse the drawn states the host handed back: one lock per frame, none per draw.
    if (g_stateStock.size() < 64)
    {
        std::vector<MeshDrawState> taken;
        {
            ProducerLock lock;
            taken.swap(g_statePool);
        }
        for (MeshDrawState &state : taken)
            g_stateStock.push_back(std::move(state));
    }
    g_building = {};
    g_building.draws.reserve(g_lastFrameDrawCount + 16u);
    if (g_screenRecMode != 0)
    {
        // the arena of an earlier frame (the host hands its arenas back through the pool): no allocation in steady state
        if (!g_arenaSpare.empty())
        {
            g_building.screen = std::move(g_arenaSpare.back());
            g_arenaSpare.pop_back();
        }
        else
        {
            ProducerLock lock;
            if (!g_arenaPool.empty())
            {
                g_building.screen = std::move(g_arenaPool.back());
                g_arenaPool.pop_back();
            }
        }
        g_building.screen.reset();
        g_verifyOld.clear();
        g_screenNameInfo.clear();
        g_screenNameInfo.emplace_back();
        g_screenNameIndex.assign(256u, 0u);
    }
    g_building.camera = camera;
    g_building.recordedCamera = camera;
    g_building.clear = clear;
    g_building.sequence = ++g_sequence;
    g_targetOpen = g_forceCameraRecord = false;
    ++g_cameraEpoch;
    ++g_screenEpoch;
#if defined(PS2X_P3FES_FRAME_TRACE)
    g_building.trace = p3fes_frame_trace::beginFrame(g_building.sequence);
#endif
    g_buildingOpen = true;
}

// Camera::operator== is a chain of ~40 float compares; this runs for every draw and the answer is
// almost always "same". Bitwise-identical data is equal (barring NaN, where recording one camera
// draw less changes nothing), so test that with a few block compares and only fall back to the
// member-wise comparison, which also treats -0.0 and 0.0 as equal, when the bits differ.
// P3FES_CUT_CAMERA=0 restores the memcmp calls (newlib's memcmp on the Vita compares byte by byte for the odd 41-byte
// head: ~1000 instructions per call of this function, once per atomic) and the per-draw setCamera call.
static bool cutCameraEnabled()
{
    static const bool on = [] { const char *v = std::getenv("P3FES_CUT_CAMERA"); return !v || *v != '0'; }();
    return on && g_cutsEnabled;
}
// Equal bytes, compared a 32-bit word at a time (no alignment assumed).
static inline bool bytesEqualWords(const void *x, const void *y, size_t bytes)
{
    const unsigned char *a = static_cast<const unsigned char *>(x), *b = static_cast<const unsigned char *>(y);
    size_t i = 0;
    for (; i + 4 <= bytes; i += 4)
    {
        uint32_t wa, wb;
        std::memcpy(&wa, a + i, 4);
        std::memcpy(&wb, b + i, 4);
        if (wa != wb) return false;
    }
    for (; i < bytes; ++i)
        if (a[i] != b[i]) return false;
    return true;
}
bool sameCamera(const Camera &a, const Camera &b)
{
    static_assert(offsetof(Camera, view) == offsetof(Camera, useMatrices) + 4u &&
                      offsetof(Camera, projection) == offsetof(Camera, view) + 64u &&
                      sizeof(Camera) == offsetof(Camera, projection) + 64u,
                  "Camera layout assumed by sameCamera");
    if (cutCameraEnabled())
    {
        if (bytesEqualWords(&a, &b, offsetof(Camera, useMatrices) + 1u) &&
            bytesEqualWords(a.view.data(), b.view.data(), 128u))
            return true;
    }
    else if (std::memcmp(&a, &b, offsetof(Camera, useMatrices) + 1u) == 0 &&
             std::memcmp(a.view.data(), b.view.data(), 128u) == 0)
        return true;
    return a == b;
}

uint64_t cameraEpoch()
{
    return g_cameraEpoch;
}

uint64_t screenEpoch()
{
    return g_screenEpoch;
}

void setCutsEnabled(bool enabled)
{
    g_cutsEnabled = enabled;
}

bool setCameraWouldBeNoop(const Camera &camera)
{
    if (!active())
        return true;
    return !g_buildingOpen || (!g_forceCameraRecord && sameCamera(g_building.recordedCamera, camera));
}

void setCamera(const Camera &camera)
{
    if (!active())
        return;
    syncProducer();
    if (!g_buildingOpen || (!g_forceCameraRecord && sameCamera(g_building.recordedCamera, camera)))
        return;
    g_forceCameraRecord = false;
#if defined(PS2X_P3FES_FRAME_TRACE)
    recordDrawOrigin();
#endif
    g_building.draws.emplace_back(CameraDraw{camera});
    g_building.recordedCamera = camera;
    ++g_cameraEpoch;
}

void clear(ClearColor clear, bool colorBuffer, bool depthBuffer)
{
    if (!active() || (!colorBuffer && !depthBuffer))
        return;
    syncProducer();
    if (g_buildingOpen)
    {
#if defined(PS2X_P3FES_FRAME_TRACE)
        recordDrawOrigin();
#endif
        g_building.draws.emplace_back(ClearDraw{clear, colorBuffer, depthBuffer});
    }
}

bool beginTextureTarget(const std::string &name, uint32_t width, uint32_t height)
{
    if (!active() || name.empty() || !width || !height)
        return false;
    syncProducer();
    if (!g_buildingOpen || g_targetOpen)
        return false;
#if defined(PS2X_P3FES_FRAME_TRACE)
    recordDrawOrigin();
#endif
    g_building.draws.emplace_back(TargetDraw{name, width, height, true});
    g_targetWidth = static_cast<float>(width);
    g_targetHeight = static_cast<float>(height);
    g_building.hasTargets = true;
    g_cameraBeforeTarget = g_building.recordedCamera;
    g_forceCameraRecord = true;
    ++g_cameraEpoch;
    ++g_screenEpoch;
    g_targetOpen = true;
    return true;
}

void endTextureTarget()
{
    if (!active())
        return;
    syncProducer();
    if (!g_buildingOpen || !g_targetOpen)
        return;
#if defined(PS2X_P3FES_FRAME_TRACE)
    recordDrawOrigin();
#endif
    g_building.draws.emplace_back(TargetDraw{{}, 0u, 0u, false});
    // The host skips the bracket when it replays the display pass, so the display camera state is
    // the one recorded before it.
    g_building.recordedCamera = g_cameraBeforeTarget;
    g_forceCameraRecord = false;
    ++g_cameraEpoch;
    ++g_screenEpoch;
    g_targetOpen = false;
}

bool inTextureTarget()
{
    return g_targetOpen;
}

void setWidescreen(int mode)
{
    g_widescreen.store(mode, std::memory_order_relaxed);
}

void defineMesh(MeshId id, const MeshData &mesh)
{
    if (!active())
        return;
    syncProducer();
    // Producer is the only writer, so existence can be checked without the lock; the copy is made outside it.
    if (g_meshDefinitions.find(id) != g_meshDefinitions.end())
        return;
    auto shared = std::make_shared<const MeshData>(mesh);
    ProducerLock lock;
    g_meshDefinitions.try_emplace(id, std::move(shared));
}

void retireMesh(MeshId id)
{
    if (!active())
        return;
    syncProducer();
    if (g_meshDefinitions.find(id) == g_meshDefinitions.end())
        return;
    ProducerLock lock;
    g_retiredMeshes.push_back({id, g_sequence});
}

namespace
{
// Producer side of retireMesh: drops the definitions of the meshes the host has let go.
void dropReleasedMeshes()
{
    std::vector<std::shared_ptr<const MeshData>> dead; // freed after the lock
    {
        ProducerLock lock;
        if (g_releasedMeshes.empty())
            return;
        dead.reserve(g_releasedMeshes.size());
        for (const MeshId id : g_releasedMeshes)
        {
            const auto found = g_meshDefinitions.find(id);
            if (found != g_meshDefinitions.end())
            {
                dead.push_back(std::move(found->second));
                g_meshDefinitions.erase(found);
            }
            MaterialCountSlot &slot = g_materialCountCache[((id * 0x9E3779B97F4A7C15ull) >> 56) & 255u];
            if (slot.valid && slot.id == id)
                slot = {};
        }
        g_releasedMeshes.clear();
    }
}
}

namespace
{
struct FramebufferTexture { uint32_t texWidth, texHeight, srcWidth, srcHeight; uint64_t snapshotFrame; };
std::unordered_map<std::string, FramebufferTexture> g_framebufferTextures; // under g_mutex
std::atomic<bool> g_anyFramebufferTexture{false};
const bool g_fbPerDraw = [] { const char *v = std::getenv("P3FES_FB_TEXTURE_EVERY"); return v && *v == '1'; }();
}

void markFramebufferTexture(const std::string &name, uint32_t texWidth, uint32_t texHeight, uint32_t srcWidth, uint32_t srcHeight)
{
    if (!active() || name.empty())
        return;
    std::lock_guard<std::mutex> lock(g_mutex);
    g_framebufferTextures.try_emplace(name, FramebufferTexture{texWidth, texHeight, srcWidth, srcHeight, ~0ull});
    g_anyFramebufferTexture.store(true, std::memory_order_release);
}

void defineTexture(const TextureData &texture, uint64_t revision)
{
    if (!active() || texture.name.empty())
        return;
    syncProducer();
    const auto found = g_textureDefinitions.find(texture.name);
    if (found != g_textureDefinitions.end() && found->second.definition &&
        found->second.definition->revision == revision)
        return;
    auto definition = std::make_shared<TextureDefinition>(TextureDefinition{texture, revision});
    if (found != g_textureDefinitions.end())
        found->second.definition = std::move(definition);
    else
    {
        g_textureDefinitions[texture.name].definition = std::move(definition);
        g_textureDefinitionCount.store(static_cast<uint32_t>(g_textureDefinitions.size()),
                                       std::memory_order_relaxed);
    }
}

void retireTexture(const std::string &name)
{
    syncProducer();
    const auto found = g_textureDefinitions.find(name);
    if (found == g_textureDefinitions.end() || !found->second.definition) return;
    {
        ProducerLock lock;
        g_retiredTextures[name] = found->second.definition;
    }
    // Keep the entry (without a definition) until the next frame starts: a frame being recorded may
    // already hold a slot for this name, and a redefinition must be able to replace it in place.
    found->second.definition.reset();
    g_retiredEntryNames.push_back(name);
}

void drawMesh(MeshId id, const Matrix4 &model, MeshDrawState state)
{
    if (!active())
        return;
    syncProducer();
    if (g_buildingOpen)
    {
        // Producer-side read of the mesh table: only this thread inserts into it, the host only reads.
        // The host binds state.materialTextures[i] for every material it covers (an empty entry
        // included) and the mesh's own texture name only past the end of that vector, so only those
        // materials need their definition retained.
        MaterialCountSlot &slot = g_materialCountCache[((id * 0x9E3779B97F4A7C15ull) >> 56) & 255u];
        if (!slot.valid || slot.id != id)
        {
            const auto mesh = g_meshDefinitions.find(id);
            slot = mesh != g_meshDefinitions.end()
                ? MaterialCountSlot{id, static_cast<uint32_t>(mesh->second->materials.size()), true}
                : MaterialCountSlot{};
        }
        if (slot.valid && state.materialTextures.size() < slot.count)
        {
            const auto mesh = g_meshDefinitions.find(id);
            if (mesh != g_meshDefinitions.end()) retainMaterials(*mesh->second, state.materialTextures.size());
        }
        retainPasses(state);
#if defined(PS2X_P3FES_FRAME_TRACE)
        recordDrawOrigin();
#endif
        // Build in place: avoids materialising a MeshDraw and moving it into the variant.
        g_building.draws.emplace_back(std::in_place_type<MeshDraw>, id, model, std::move(state));
    }
}

void drawMeshFromStock(MeshId id, const Matrix4 &model)
{
    MeshDrawState &state = g_stockLent ? g_stateStock.back() : g_lentScratch;
    if (active())
    {
        syncProducer();
        if (g_buildingOpen)
        {
            // Same recording as drawMesh.
            MaterialCountSlot &slot = g_materialCountCache[((id * 0x9E3779B97F4A7C15ull) >> 56) & 255u];
            if (!slot.valid || slot.id != id)
            {
                const auto mesh = g_meshDefinitions.find(id);
                slot = mesh != g_meshDefinitions.end()
                    ? MaterialCountSlot{id, static_cast<uint32_t>(mesh->second->materials.size()), true}
                    : MaterialCountSlot{};
            }
            if (slot.valid && state.materialTextures.size() < slot.count)
            {
                const auto mesh = g_meshDefinitions.find(id);
                if (mesh != g_meshDefinitions.end()) retainMaterials(*mesh->second, state.materialTextures.size());
            }
            retainPasses(state);
#if defined(PS2X_P3FES_FRAME_TRACE)
            recordDrawOrigin();
#endif
            g_building.draws.emplace_back(std::in_place_type<MeshDraw>, id, model, std::move(state));
        }
    }
    finishLentState();
}

std::shared_ptr<const MeshDrawState> makeRetainedState(const MeshDrawState &state)
{
    return std::make_shared<const RetainedState>(state);
}

void drawMeshShared(MeshId id, const Matrix4 &model, const std::shared_ptr<const MeshDrawState> &state, const uint32_t *colors, uint32_t colorCount)
{
    if (!active() || !state)
        return;
    syncProducer();
    if (g_buildingOpen)
    {
        // Same recording as drawMesh, with the retained state: its textures are retained for this frame as for any
        // other draw (the frame keeps a reference to the definition each name resolves to now).
        const RetainedState &retained = static_cast<const RetainedState &>(*state); // only makeRetainedState makes these
        if (retained.planGen != g_textureTableGen)
        {
            retained.planGen = g_textureTableGen;
            retained.plan.clear();
            retained.planUsable = false;
            const auto mesh = g_meshDefinitions.find(id);
            if (mesh != g_meshDefinitions.end() && retained.materialTextures.size() >= mesh->second->materials.size())
            {
                retained.planUsable = true;
                for (const auto &name : retained.materialTextures)
                    if (!name.empty()) retained.plan.push_back({findTextureEntry(name), &name});
                for (const auto &pass : retained.materialDualPasses)
                    if (pass.enabled && !pass.textureName.empty()) retained.plan.push_back({findTextureEntry(pass.textureName), &pass.textureName});
                for (const auto &pass : retained.materialEnvPasses)
                    if (pass.enabled && !pass.textureName.empty()) retained.plan.push_back({findTextureEntry(pass.textureName), &pass.textureName});
            }
        }
        if (retained.planUsable)
        {
            for (RetainedState::Item &item : retained.plan)
            {
                if (!item.entry)
                {
                    // no entry when the plan was made: look again (the texture may be defined by now)
                    item.entry = findTextureEntry(*item.name);
                    if (!item.entry) continue;
                }
                retainEntry(*item.entry);
            }
        }
        else
        {
            MaterialCountSlot &slot = g_materialCountCache[((id * 0x9E3779B97F4A7C15ull) >> 56) & 255u];
            if (!slot.valid || slot.id != id)
            {
                const auto mesh = g_meshDefinitions.find(id);
                slot = mesh != g_meshDefinitions.end()
                    ? MaterialCountSlot{id, static_cast<uint32_t>(mesh->second->materials.size()), true}
                    : MaterialCountSlot{};
            }
            if (slot.valid && state->materialTextures.size() < slot.count)
            {
                const auto mesh = g_meshDefinitions.find(id);
                if (mesh != g_meshDefinitions.end()) retainMaterials(*mesh->second, state->materialTextures.size());
            }
            retainPasses(*state);
        }
#if defined(PS2X_P3FES_FRAME_TRACE)
        recordDrawOrigin();
#endif
        g_building.draws.emplace_back(std::in_place_type<SharedMeshDraw>, id, model, state, colors, colorCount);
    }
}

void drawTransientMesh(MeshData mesh, const Matrix4 &model, MeshDrawState state)
{
    if (!active() || mesh.vertices.empty())
        return;
    syncProducer();
    if (g_buildingOpen)
    {
        retainMaterials(mesh);
        retainPasses(state);
#if defined(PS2X_P3FES_FRAME_TRACE)
        recordDrawOrigin();
#endif
        g_building.draws.emplace_back(TransientMeshDraw{std::move(mesh), model, std::move(state)});
    }
}

void drawWorldLines(std::vector<Vertex> vertices, const Matrix4 &model,
                    std::string textureName, MeshDrawState state)
{
    if (!active() || vertices.size() < 2u)
        return;
    syncProducer();
    if (g_buildingOpen)
    {
        retainTexture(textureName);
        retainPasses(state);
#if defined(PS2X_P3FES_FRAME_TRACE)
        recordDrawOrigin();
#endif
        g_building.draws.emplace_back(WorldLineDraw{std::move(vertices), model, std::move(textureName), std::move(state)});
    }
}

// ---- Compact screen records, producer side --------------------------------------------------------------------------------
static_assert(std::is_trivially_copyable<ScreenVertex>::value, "the screen arena copies vertices with memcpy");

static bool sameScreenStateEntry(const ScreenDrawState &a, const ScreenDrawState &b)
{
    return a.blend == b.blend && a.depthTest == b.depthTest && a.depthWrite == b.depthWrite && a.depthFunction == b.depthFunction &&
           a.alphaFailAction == b.alphaFailAction && a.gouraudShading == b.gouraudShading && a.clampU == b.clampU &&
           a.clampV == b.clampV && a.linearFilter == b.linearFilter && a.alphaTest.enabled == b.alphaTest.enabled &&
           a.alphaTest.function == b.alphaTest.function && a.alphaTest.reference == b.alphaTest.reference &&
           a.fog.enabled == b.fog.enabled && a.fog.start == b.fog.start && a.fog.end == b.fog.end && a.fog.color == b.fog.color &&
           a.destinationAlphaTest == b.destinationAlphaTest && a.alphaOnlyWrite == b.alphaOnlyWrite;
}

struct VerifyTotals
{
    uint64_t frames = 0, records = 0, bad = 0, badFrames = 0;
    unsigned logged = 0;
} g_verifyTotals;

// Compares the compact records of the frame under construction with the old-form ones noted next to them, in order.
static void verifyScreenFrame()
{
    VerifyTotals &t = g_verifyTotals;
    size_t next = 0;
    bool frameBad = false;
    const auto fail = [&](size_t slot, const char *what) {
        frameBad = true;
        ++t.bad;
        if (t.logged++ < 12u)
            std::fprintf(stderr, "[p3fes-im2d-frame] MISMATCH frame=%llu slot=%u record=%u: %s\n", static_cast<unsigned long long>(g_building.sequence),
                         static_cast<unsigned>(slot), static_cast<unsigned>(next), what);
    };
    for (size_t slot = 0; slot < g_building.draws.size(); ++slot)
    {
        const ScreenView view = screenOf(g_building, g_building.draws[slot]);
        if (!view)
            continue;
        if (next >= g_verifyOld.size())
        {
            fail(slot, "more compact records than old ones");
            ++next;
            continue;
        }
        const OldScreenRecord &old = g_verifyOld[next];
        ++t.records;
        if (old.vertices.size() != view.vertices.size() ||
            (old.vertices.size() && std::memcmp(old.vertices.data(), view.vertices.data(), old.vertices.size() * sizeof(ScreenVertex)) != 0))
            fail(slot, "vertices");
        else if (old.textureName != view.textureName)
            fail(slot, "texture name");
        else if (!sameScreenStateEntry(old.state, view.state))
            fail(slot, "state");
        else if (old.sourceWidth != view.sourceWidth || old.sourceHeight != view.sourceHeight)
            fail(slot, "source size");
        else if (old.lines != view.lines)
            fail(slot, "lines");
        ++next;
    }
    if (next < g_verifyOld.size())
    {
        frameBad = true;
        t.bad += g_verifyOld.size() - next;
        if (t.logged++ < 12u)
            std::fprintf(stderr, "[p3fes-im2d-frame] MISMATCH frame=%llu: %u old records, %u compact\n",
                         static_cast<unsigned long long>(g_building.sequence), static_cast<unsigned>(g_verifyOld.size()), static_cast<unsigned>(next));
    }
    g_verifyOld.clear();
    ++t.frames;
    if (frameBad)
        ++t.badFrames;
    if (t.frames % 300u == 0u || (frameBad && t.badFrames <= 3u))
        std::fprintf(stderr, "[p3fes-im2d-frame] frames=%llu records=%llu mismatches=%llu bad-frames=%llu\n", static_cast<unsigned long long>(t.frames),
                     static_cast<unsigned long long>(t.records), static_cast<unsigned long long>(t.bad), static_cast<unsigned long long>(t.badFrames));
}

void setScreenRecordMode(int mode)
{
    g_screenRecMode = mode < 0 ? 0 : (mode > 2 ? 2 : mode);
}

int screenRecordMode()
{
    return g_screenRecMode;
}

void noteOldScreenRecord(const std::vector<ScreenVertex> &vertices, float sourceWidth, float sourceHeight, const std::string &textureName,
                         const ScreenDrawState &state, bool lines)
{
    if (g_screenRecMode != 2 || !active())
        return;
    syncProducer();
    if (!g_buildingOpen)
        return;
    // (a draw inside a render-target bracket addresses the target's own pixels, as in the old drawScreenTriangles)
    if (g_targetOpen)
    {
        sourceWidth = g_targetWidth;
        sourceHeight = g_targetHeight;
    }
    g_verifyOld.push_back({vertices, sourceWidth, sourceHeight, textureName, state, lines});
}

// Name -> id in the frame's name table; the first use also retains the texture for the frame (as a draw does).
uint32_t internScreenTexture(const std::string &name)
{
    if (!active())
        return kNoScreenRecord;
    syncProducer();
    if (!g_buildingOpen)
        return kNoScreenRecord;
    if (name.empty())
        return 0u;
    ScreenArena &arena = g_building.screen;
    // FNV-1a
    uint32_t hash = 2166136261u;
    for (const char c : name)
        hash = (hash ^ static_cast<uint8_t>(c)) * 16777619u;
    size_t mask = g_screenNameIndex.size() - 1u;
    size_t i = hash & mask;
    for (; g_screenNameIndex[i]; i = (i + 1u) & mask)
        if (arena.names[g_screenNameIndex[i]] == name)
            return g_screenNameIndex[i];
    if (arena.names.size() >= 0xFFF0u)
        return kNoScreenRecord;
    const uint32_t id = static_cast<uint32_t>(arena.names.size());
    arena.names.push_back(name);
    g_screenNameInfo.push_back({findTextureEntry(name), g_textureTableGen});
    g_screenNameIndex[i] = static_cast<uint16_t>(id);
    if (arena.names.size() * 2u > g_screenNameIndex.size())
    {
        // grow and re-insert
        std::vector<uint16_t> bigger(g_screenNameIndex.size() * 2u, 0u);
        mask = bigger.size() - 1u;
        for (uint32_t n = 1u; n < arena.names.size(); ++n)
        {
            uint32_t h = 2166136261u;
            for (const char c : arena.names[n])
                h = (h ^ static_cast<uint8_t>(c)) * 16777619u;
            size_t k = h & mask;
            while (bigger[k]) k = (k + 1u) & mask;
            bigger[k] = static_cast<uint16_t>(n);
        }
        g_screenNameIndex.swap(bigger);
    }
    return id;
}

uint32_t internScreenState(const ScreenDrawState &state, float sourceWidth, float sourceHeight)
{
    if (!active())
        return kNoScreenRecord;
    syncProducer();
    if (!g_buildingOpen)
        return kNoScreenRecord;
    // Screen-space draws of a render-target pass address the target's own pixels.
    if (g_targetOpen)
    {
        sourceWidth = g_targetWidth;
        sourceHeight = g_targetHeight;
    }
    ScreenArena &arena = g_building.screen;
    for (size_t i = 0; i < arena.states.size(); ++i)
    {
        const ScreenStateEntry &entry = arena.states[i];
        if (entry.sourceWidth == sourceWidth && entry.sourceHeight == sourceHeight && sameScreenStateEntry(entry.state, state))
            return static_cast<uint32_t>(i);
    }
    if (arena.states.size() >= 0xFFF0u)
        return kNoScreenRecord;
    arena.states.push_back({state, sourceWidth, sourceHeight});
    return static_cast<uint32_t>(arena.states.size() - 1u);
}

ScreenVertex *recordScreenDraw(uint32_t texture, uint32_t state, uint32_t vertexCount, bool lines)
{
    if (!active() || vertexCount == 0u)
        return nullptr;
    syncProducer();
    if (!g_buildingOpen)
        return nullptr;
    ScreenArena &arena = g_building.screen;
    if (texture >= arena.names.size() || state >= arena.states.size())
        return nullptr;
    if (texture)
    {
        // what retainTexture(name) does for each draw: the frame keeps the latest definition of the name
        const ScreenNameInfo &info = g_screenNameInfo[texture];
        if (info.entry && info.generation == g_textureTableGen)
            retainEntry(*info.entry);
        else
            retainTexture(arena.names[texture]);
    }
#if defined(PS2X_P3FES_FRAME_TRACE)
    recordDrawOrigin();
#endif
    const uint32_t first = static_cast<uint32_t>(arena.vertices.size);
    ScreenVertex *out = arena.vertices.append(vertexCount);
    g_building.draws.emplace_back(std::in_place_type<ScreenRec>, ScreenRec{first, vertexCount, texture, state, lines});
    return out;
}

// A draw handed over as the old call took it (vector, name, state): the compact record of it, and in verify mode its
// old-form copy as well.
static void recordScreenFromVector(const std::vector<ScreenVertex> &vertices, float sourceWidth, float sourceHeight, const std::string &textureName,
                            const ScreenDrawState &state, bool lines)
{
    if (!g_buildingOpen)
        return;
    const uint32_t texture = internScreenTexture(textureName);
    const uint32_t stateId = internScreenState(state, sourceWidth, sourceHeight);
    if (texture == kNoScreenRecord || stateId == kNoScreenRecord)
        return;
    if (g_screenRecMode == 2)
        noteOldScreenRecord(vertices, sourceWidth, sourceHeight, textureName, state, lines);
    if (ScreenVertex *out = recordScreenDraw(texture, stateId, static_cast<uint32_t>(vertices.size()), lines))
        std::memcpy(out, vertices.data(), vertices.size() * sizeof(ScreenVertex));
}

void drawScreenTriangles(std::vector<ScreenVertex> vertices, float sourceWidth, float sourceHeight,
                         std::string textureName, ScreenDrawState state)
{
    if (!active() || vertices.empty())
        return;
#if defined(PS2X_P3FES_FRAME_TRACE)
    p3fes_frame_trace::NativeScope traceScope(p3fes_frame_trace::Stage::CommandQueue);
#endif
    syncProducer();
    if (g_screenRecMode != 0)
    {
        recordScreenFromVector(vertices, sourceWidth, sourceHeight, textureName, state, false);
        return;
    }
    if (g_buildingOpen)
    {
        retainTexture(textureName);
#if defined(PS2X_P3FES_FRAME_TRACE)
        recordDrawOrigin();
#endif
        // Screen-space draws of a render-target pass address the target's own pixels.
        if (g_targetOpen)
        {
            sourceWidth = g_targetWidth;
            sourceHeight = g_targetHeight;
        }
        g_building.draws.emplace_back(std::in_place_type<ScreenDraw>, std::move(vertices), sourceWidth, sourceHeight,
                                      std::move(textureName), state, false);
    }
}

void drawScreenLines(std::vector<ScreenVertex> vertices, float sourceWidth, float sourceHeight,
                     std::string textureName, ScreenDrawState state)
{
    if (!active() || vertices.empty())
        return;
#if defined(PS2X_P3FES_FRAME_TRACE)
    p3fes_frame_trace::NativeScope traceScope(p3fes_frame_trace::Stage::CommandQueue);
#endif
    syncProducer();
    if (g_screenRecMode != 0)
    {
        recordScreenFromVector(vertices, sourceWidth, sourceHeight, textureName, state, true);
        return;
    }
    if (g_buildingOpen)
    {
        retainTexture(textureName);
#if defined(PS2X_P3FES_FRAME_TRACE)
        recordDrawOrigin();
#endif
        // Screen-space draws of a render-target pass address the target's own pixels.
        if (g_targetOpen)
        {
            sourceWidth = g_targetWidth;
            sourceHeight = g_targetHeight;
        }
        g_building.draws.emplace_back(std::in_place_type<ScreenDraw>, std::move(vertices), sourceWidth, sourceHeight,
                                      std::move(textureName), state, true);
    }
}

void endFrame()
{
    if (!active())
        return;
    syncProducer();
    if (!g_buildingOpen)
        return;
#if defined(PS2X_P3FES_FRAME_TRACE)
    uint32_t meshCount = 0;
    for (const Draw &draw : g_building.draws)
        if (std::holds_alternative<MeshDraw>(draw) || std::holds_alternative<SharedMeshDraw>(draw) ||
            std::holds_alternative<TransientMeshDraw>(draw))
            ++meshCount;
    p3fes_frame_trace::endProducer(g_building.trace,
        static_cast<uint32_t>(g_building.draws.size()), meshCount,
        static_cast<uint32_t>(g_textureDefinitions.size()));
#endif
    if (g_targetOpen)
        endTextureTarget();
    g_lastFrameDrawCount = g_building.draws.size();
    if (g_screenRecMode == 2)
        verifyScreenFrame();
    // Latest complete frame wins. The host may present at 60 Hz while the game
    // submits at 30 Hz, so keeping only one pending frame bounds memory/latency.
    // The superseded frame (if any) is destroyed outside the lock.
    std::optional<Frame> superseded;
    {
        ProducerLock lock;
#if defined(PS2X_P3FES_FRAME_TRACE)
        // Keep the one selected diagnostic frame until the presentation thread
        // consumes it; later frames must not evict the requested capture.
        if (!g_pending || !p3fes_frame_trace::rendering(g_pending->trace))
#endif
        {
            superseded = std::move(g_pending);
            g_pending = std::move(g_building);
        }
    }
    g_submittedFrames.fetch_add(1u, std::memory_order_relaxed);
    if (superseded)
        g_supersededFrames.fetch_add(1u, std::memory_order_relaxed);
    g_building = {};
    g_buildingOpen = false;
    ++g_cameraEpoch;
    ++g_screenEpoch;
    // A frame the host never presented still holds drawn states with their vectors' storage; keep
    // that storage for the producer instead of freeing it and re-allocating on the next frames.
    if (superseded)
    {
        if (g_screenRecMode != 0 && g_arenaSpare.size() < kArenaPoolLimit)
            g_arenaSpare.push_back(std::move(superseded->screen));
        for (Draw &draw : superseded->draws)
            if (auto *mesh = std::get_if<MeshDraw>(&draw))
            {
                if (g_stateStock.size() >= kStatePoolLimit) break;
                resetForReuse(mesh->state);
                g_stateStock.push_back(std::move(mesh->state));
            }
            else if (auto *transient = std::get_if<TransientMeshDraw>(&draw); transient && recycleTransientStates())
            {
                if (g_stateStock.size() >= kStatePoolLimit) break;
                resetForReuse(transient->state);
                g_stateStock.push_back(std::move(transient->state));
            }
    }
}

bool renderHostFrame(void (*overlay)())
{
    if (!active() || g_hostPresentationPaused.load(std::memory_order_acquire))
        return false;
    bool haveNewFrame = false;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (g_pending)
        {
            g_hostFrame = std::move(g_pending);
            g_pending.reset();
            haveNewFrame = true;
        }
    }
    // The display keeps showing the last swapped buffer until another one is
    // submitted. Replaying g_hostFrame here would swap the same picture at the
    // host thread's rate even when the game produced no new frame, needlessly
    // filling Vita's/Vita3K's GXM display queue.
    if (!haveNewFrame || !g_hostFrame || !ensureRenderer())
        return false;

    const Frame &frame = *g_hostFrame;
#if defined(PS2X_P3FES_FRAME_TRACE)
    const bool traceFrame = frame.trace && p3fes_frame_trace::rendering(frame.trace);
    const p3fes_frame_trace::Handle traceHandle = frame.trace;
    if (traceFrame) p3fes_frame_trace::beginRender(traceHandle);
    if (traceFrame) p3fes_frame_trace::setFrameState(traceHandle, frame.camera, frame.clear);
    const uint64_t traceUploadsBefore = g_textureUploads;
    const uint64_t traceDeletesBefore = g_textureDeletes;
#endif
    ps2_perf::Scope profile(ps2_perf::Bucket::Gs);
    const bool timing = resourceDiagOn();
    if (timing) clockCostProbe();
    const uint64_t timingStart = timing ? nowUs() : 0u;
    uint64_t timingMark = timingStart;
    const auto lap = [&](uint64_t &bucket) {
        if (!timing) return;
        const uint64_t now = nowUs();
        bucket += now - timingMark;
        timingMark = now;
    };
    const int widescreen = g_widescreen.load(std::memory_order_relaxed);
    g_renderer->setWidescreen(widescreen);
    // Widescreen with square-pixel 2-D: a HUD element is several draws at one Z (panel, glyphs,
    // icons), so placement is decided per Z layer from the layer's horizontal extent. A layer that
    // reaches only the left (right) edge of the 4:3 source is pinned to that edge of the screen, one
    // that reaches both (fades, vignettes, backdrops) is stretched, the rest stays centred.
    //
    // Menus cannot be placed per layer: a menu puts all of its content in one Z layer, with elements that
    // belong together on both sides of the layer's centre, and a bar or a title that touches an edge says
    // nothing about the list next to it. A layer that touches an edge and is not a compact corner element or a
    // dialogue panel (the "mixed" layers) is therefore placed draw by draw, see classifyMixedDraws: backdrops
    // and strips are stretched, art touching an edge is pinned to it, flat bars touching an edge are extended
    // to it, and everything else stays in one centred block, so that groups keep their layout.
    //
    // One kind of layer is exempt in a menu frame: a HUD element anchored in a screen corner that the menu merely
    // draws over (the date and time of day, which the shop and the save screen keep on show). Such a layer is
    // compact, reaches one side edge and the top or the bottom edge. It is one object (a banner, its text and its
    // icons) and its draws must stay together: placed draw by draw, only the banner overhanging the edge was
    // pinned and the rest fell into the centred block, so the widget came apart. It keeps the layer rules.
    struct ScreenLayer
    {
        float z, x0, x1, width;
        float y0 = 1e9f, y1 = -1e9f, height = 448.0f; // vertical extent and the source's height (corner test)
        bool hasStrip = false; // some texture's draws span most of the width (a dialogue box, a wide panel)
        bool mixed = false;    // placed draw by draw (see above)
        float untexturedArea = 0.0f, untexturedSolidArea = 0.0f, untexturedSolidLargest = 0.0f, untexturedX0 = 1e9f, untexturedX1 = -1e9f; // draws without texture
    };
    // Horizontal extent of the draws of one texture inside one layer.
    struct LayerTexture
    {
        float z, x0, x1;
        const std::string *name;
        float area = 0.0f;       // sum of the draws' boxes clipped to the source area (backdrop detection)
        float opaqueArea = 0.0f; // the same for draws that blend normally (not the fades and effects: additive, mask passes)
        float opaqueLargest = 0.0f; // the largest of those draws (overlapping effect quads add up to a screen too)
    };
    static std::vector<ScreenLayer> layers;
    static std::vector<LayerTexture> layerTextures;
    layers.clear();
    layerTextures.clear();
    // A panel: one texture whose draws run from near the left edge to near the right edge without
    // hanging over either (a portrait covers 60 % of the width too, but overflows the right edge).
    const auto isStrip = [](const LayerTexture &texture, float width) {
        return texture.x0 >= -0.5f && texture.x0 <= 0.15f * width && texture.x1 >= 0.85f * width && texture.x1 <= width + 0.5f;
    };
    // layerTextures are found by (z, name) through a small open-addressed table of indices.
    static std::vector<int32_t> layerTextureTable;
    static std::vector<int32_t> drawLayer, drawLayerTexture; // per frame.draws slot: index into layers / layerTextures (-1: none)
    // Per slot the placement picked by classifyMixedDraws (kMenuNone: the layer rules apply), the box of the draw.
    constexpr uint8_t kMenuNone = 0xFFu, kMenuBleedLeft = 0x20u, kMenuBleedRight = 0x40u, kMenuPlacementMask = 0x0Fu;
    static std::vector<uint8_t> drawMenu;
    static std::vector<std::array<float, 4>> drawBox; // x0, x1, y0, y1 of the draw's vertices
    // Panels of a strip texture: the connected groups of its draws (the pieces of a 9-slice box). A panel that
    // runs across the screen is the dialogue box, any other (the choice box) is an ordinary element.
    struct StripPanel
    {
        float z, x0, x1, y0, y1;
        bool spanning;
    };
    static std::vector<StripPanel> stripPanels;
    static std::vector<int32_t> drawStripPanel; // per slot: index into stripPanels (-1: not a piece of one)
    static std::vector<int32_t> panelRoot, panelSlots;
    layerTextureTable.assign(1024, -1);
    const auto layerTextureSlot = [&](float z, const std::string &name) {
        uint32_t zBits;
        std::memcpy(&zBits, &z, sizeof(zBits));
        return static_cast<size_t>((std::hash<std::string_view>{}(name) ^ (zBits * 2654435761u)) & (layerTextureTable.size() - 1));
    };
    const auto findLayerTextureIndex = [&](float z, const std::string &name) -> int32_t {
        for (size_t i = layerTextureSlot(z, name);; i = (i + 1) & (layerTextureTable.size() - 1))
        {
            const int32_t index = layerTextureTable[i];
            if (index < 0) return -1;
            if (layerTextures[static_cast<size_t>(index)].z == z && *layerTextures[static_cast<size_t>(index)].name == name)
                return index;
        }
    };
    bool anyMixed = false, polygonBackdrop = false, menuFrame = false;
    // The run of mesh draws that follows the menu camera (the polygon backdrop): slots [backdropFrom, backdropTo).
    size_t backdropFrom = 0u, backdropTo = 0u;
    // P3FES_WS_BACKDROP_EDGES=0: the polygon backdrop is drawn over the whole framebuffer (stretched) as before.
    // On the Vita it is off until it has been seen on the console (=1 enables it there).
    static const bool g_menuBackdropEdges = [] {
        const char *v = std::getenv("P3FES_WS_BACKDROP_EDGES");
#if defined(PLATFORM_VITA)
        return v && *v == '1';
#else
        return !v || *v != '0';
#endif
    }();
    if (widescreen == 2)
    {
        drawLayer.assign(frame.draws.size(), -1);
        drawLayerTexture.assign(frame.draws.size(), -1);
        drawBox.assign(frame.draws.size(), {0.0f, 0.0f, 0.0f, 0.0f});
        bool inTarget = false, previousDepthClear = false, depthClearPair = false;
        for (size_t slot = 0; slot < frame.draws.size(); ++slot)
        {
            const Draw &draw = frame.draws[slot];
            if (const auto *target = std::get_if<TargetDraw>(&draw))
                inTarget = target->begin;
            // The menu pass of the game starts with two depth clears in a row, and its backdrop made of polygons
            // is drawn with a camera of its own after them (the world's camera was set before).
            if (const auto *clearDraw = std::get_if<ClearDraw>(&draw))
            {
                const bool depthOnly = clearDraw->depthBuffer && !clearDraw->colorBuffer;
                depthClearPair = depthClearPair || (depthOnly && previousDepthClear && !inTarget);
                previousDepthClear = depthOnly;
                continue;
            }
            previousDepthClear = false;
            if (depthClearPair && !inTarget && std::holds_alternative<CameraDraw>(draw))
            {
                polygonBackdrop = true;
                if (backdropTo == 0u)
                {
                    size_t end = slot + 1u;
                    while (end < frame.draws.size() && (std::holds_alternative<MeshDraw>(frame.draws[end]) ||
                                                        std::holds_alternative<SharedMeshDraw>(frame.draws[end]) ||
                                                        std::holds_alternative<TransientMeshDraw>(frame.draws[end])))
                        ++end;
                    if (end > slot + 1u)
                    {
                        backdropFrom = slot + 1u;
                        backdropTo = end;
                    }
                }
            }
            const ScreenView screen = inTarget ? ScreenView() : screenOf(frame, draw);
            if (!screen || screen->vertices.empty())
                continue;
            const float z = screen->vertices[0].z;
            int32_t layerIndex = -1;
            for (size_t i = 0; i < layers.size(); ++i)
                if (layers[i].z == z)
                {
                    layerIndex = static_cast<int32_t>(i);
                    break;
                }
            if (layerIndex < 0)
            {
                layers.push_back({z, 1e9f, -1e9f, screen->sourceWidth});
                layers.back().height = screen->sourceHeight;
                layerIndex = static_cast<int32_t>(layers.size() - 1);
            }
            ScreenLayer *layer = &layers[static_cast<size_t>(layerIndex)];
            int32_t textureIndex = -1;
            if (!screen->textureName.empty())
            {
                textureIndex = findLayerTextureIndex(z, screen->textureName);
                if (textureIndex < 0)
                {
                    layerTextures.push_back({z, 1e9f, -1e9f, &screen->textureName});
                    textureIndex = static_cast<int32_t>(layerTextures.size() - 1);
                    for (size_t i = layerTextureSlot(z, screen->textureName);; i = (i + 1) & (layerTextureTable.size() - 1))
                        if (layerTextureTable[i] < 0)
                        {
                            layerTextureTable[i] = textureIndex;
                            break;
                        }
                }
            }
            LayerTexture *texture = textureIndex >= 0 ? &layerTextures[static_cast<size_t>(textureIndex)] : nullptr;
            float bx0 = screen->vertices[0].x, bx1 = bx0, by0 = screen->vertices[0].y, by1 = by0;
            for (const ScreenVertex &v : screen->vertices)
            {
                bx0 = std::min(bx0, v.x); bx1 = std::max(bx1, v.x);
                by0 = std::min(by0, v.y); by1 = std::max(by1, v.y);
            }
            layer->x0 = std::min(layer->x0, bx0);
            layer->x1 = std::max(layer->x1, bx1);
            layer->y0 = std::min(layer->y0, by0);
            layer->y1 = std::max(layer->y1, by1);
            if (texture)
            {
                texture->x0 = std::min(texture->x0, bx0);
                texture->x1 = std::max(texture->x1, bx1);
            }
            drawBox[slot] = {bx0, bx1, by0, by1};
            // Coverage of the source area, for the menu backdrop test (boxes, so a tiled backdrop adds up to 100 %).
            const float cw = std::min(bx1, screen->sourceWidth) - std::max(bx0, 0.0f);
            const float ch = std::min(by1, screen->sourceHeight) - std::max(by0, 0.0f);
            if (cw > 0.0f && ch > 0.0f)
            {
                const bool normalBlend = (screen->state.blend == ScreenBlend::Alpha || screen->state.blend == ScreenBlend::Opaque) &&
                                         !screen->state.alphaOnlyWrite;
                if (texture)
                {
                    texture->area += cw * ch;
                    if (normalBlend) { texture->opaqueArea += cw * ch; texture->opaqueLargest = std::max(texture->opaqueLargest, cw * ch); }
                }
                else
                {
                    layer->untexturedArea += cw * ch;
                    if (normalBlend && screen->vertices[0].color[3] >= 0xF0u)
                    {
                        layer->untexturedSolidArea += cw * ch;
                        layer->untexturedSolidLargest = std::max(layer->untexturedSolidLargest, cw * ch);
                    }
                    layer->untexturedX0 = std::min(layer->untexturedX0, bx0);
                    layer->untexturedX1 = std::max(layer->untexturedX1, bx1);
                }
            }
            drawLayer[slot] = layerIndex;
            drawLayerTexture[slot] = textureIndex;
        }
        stripPanels.clear();
        drawStripPanel.assign(frame.draws.size(), -1);
        for (size_t textureIndex = 0; textureIndex < layerTextures.size(); ++textureIndex)
        {
            if (!isStrip(layerTextures[textureIndex], 640.0f))
                continue;
            // the draws of this texture, joined when their boxes touch
            panelSlots.clear();
            for (size_t slot = 0; slot < frame.draws.size(); ++slot)
                if (drawLayerTexture[slot] == static_cast<int32_t>(textureIndex))
                    panelSlots.push_back(static_cast<int32_t>(slot));
            if (panelSlots.size() > 192u)
                continue;
            panelRoot.resize(panelSlots.size());
            for (size_t i = 0; i < panelRoot.size(); ++i)
                panelRoot[i] = static_cast<int32_t>(i);
            const auto find = [&](int32_t i) {
                while (panelRoot[static_cast<size_t>(i)] != i)
                    i = panelRoot[static_cast<size_t>(i)] = panelRoot[static_cast<size_t>(panelRoot[static_cast<size_t>(i)])];
                return i;
            };
            // Pieces of one box lie edge to edge (they touch on one axis and overlap on the other); a box drawn on
            // top of another one, or its shadow offset by a few units, overlaps on both and is another panel.
            constexpr float kTouch = 1.5f;
            for (size_t i = 0; i < panelSlots.size(); ++i)
                for (size_t j = i + 1; j < panelSlots.size(); ++j)
                {
                    const auto &a = drawBox[static_cast<size_t>(panelSlots[i])], &b = drawBox[static_cast<size_t>(panelSlots[j])];
                    const float overlapX = std::min(a[1], b[1]) - std::max(a[0], b[0]);
                    const float overlapY = std::min(a[3], b[3]) - std::max(a[2], b[2]);
                    if (overlapX >= -kTouch && overlapY >= -kTouch && (overlapX <= kTouch || overlapY <= kTouch))
                        panelRoot[static_cast<size_t>(find(static_cast<int32_t>(i)))] = find(static_cast<int32_t>(j));
                }
            static std::vector<int32_t> rootPanel;
            rootPanel.assign(panelSlots.size(), -1);
            for (size_t i = 0; i < panelSlots.size(); ++i)
            {
                const int32_t root = find(static_cast<int32_t>(i));
                const auto &box = drawBox[static_cast<size_t>(panelSlots[i])];
                int32_t &panel = rootPanel[static_cast<size_t>(root)];
                if (panel < 0)
                {
                    stripPanels.push_back({layerTextures[textureIndex].z, box[0], box[1], box[2], box[3], false});
                    panel = static_cast<int32_t>(stripPanels.size() - 1);
                }
                StripPanel &group = stripPanels[static_cast<size_t>(panel)];
                group.x0 = std::min(group.x0, box[0]); group.x1 = std::max(group.x1, box[1]);
                group.y0 = std::min(group.y0, box[2]); group.y1 = std::max(group.y1, box[3]);
                drawStripPanel[static_cast<size_t>(panelSlots[i])] = panel;
            }
            for (size_t i = 0; i < rootPanel.size(); ++i)
                if (rootPanel[i] >= 0)
                {
                    StripPanel &group = stripPanels[static_cast<size_t>(rootPanel[i])];
                    group.spanning = group.x0 >= -0.5f && group.x0 <= 0.15f * 640.0f && group.x1 >= 0.85f * 640.0f && group.x1 <= 640.5f;
                }
        }
        for (const StripPanel &panel : stripPanels)
            if (panel.spanning)
                for (ScreenLayer &layer : layers)
                    if (layer.z == panel.z)
                        layer.hasStrip = true;
        // A menu frame: no world shows behind the content. Either the backdrop is made of polygons (see above) or
        // a textured screen draw (several, tiled) covers the whole screen and blends normally. The fades and
        // masks that cover the screen in the field and in battle are not that.
        menuFrame = polygonBackdrop;
        for (const LayerTexture &texture : layerTextures)
            menuFrame = menuFrame || (texture.opaqueArea >= 0.7f * 640.0f * 448.0f && texture.opaqueLargest >= 0.3f * 640.0f * 448.0f && texture.x0 <= 0.15f * 640.0f && texture.x1 >= 0.85f * 640.0f);
        for (const ScreenLayer &layer : layers) // a flat solid backdrop (the save screen); a fade is not solid until it is complete
            menuFrame = menuFrame || (layer.untexturedSolidArea >= 0.7f * 640.0f * 448.0f && layer.untexturedSolidLargest >= 0.3f * 640.0f * 448.0f && layer.untexturedX0 <= 0.15f * 640.0f && layer.untexturedX1 >= 0.85f * 640.0f);
        // P3FES_WS_MENU_CORNERS=0: every layer of a menu frame is placed draw by draw, as before.
        static const bool menuCorners = [] { const char *v = std::getenv("P3FES_WS_MENU_CORNERS"); return !v || *v != '0'; }();
        for (ScreenLayer &layer : layers)
        {
            const bool left = layer.x0 <= 0.5f, right = layer.x1 >= layer.width - 0.5f;
            // A corner element (see the comment above): compact, one side edge, and the top or the bottom edge.
            const float visible = std::min(layer.x1, layer.width) - std::max(layer.x0, 0.0f);
            const bool corner = menuCorners && left != right && visible <= 0.6f * layer.width &&
                                (layer.y0 <= 0.5f || layer.y1 >= layer.height - 0.5f);
            layer.mixed = (menuFrame && !corner) || (left && right);
            anyMixed = anyMixed || layer.mixed;
        }
        drawMenu.assign(frame.draws.size(), kMenuNone);
    }
    // Mixed layers, draw by draw (after the texture index exists: the flat-edge test reads texels).
    const auto classifyMixedDraws = [&] {
        using Placement = Renderer::ScreenPlacement;
        // Is the column of texels at the quad's left (right) side, where it meets the edge of the source area (or
        // its own end when that lies inside), one flat colour? Then the quad can be extended sideways to the
        // edge of the screen by repeating that column (a bar or a panel flush with the edge); character art and
        // lettering are not flat and are pinned to the edge instead.
        const auto flatEdge = [&](const ScreenView &screen, bool left) {
            const auto &v = screen.vertices;
            if (v.size() != 6u || screen.lines) return false;
            const TextureDefinition *definition = screen.textureName.empty() ? nullptr : findHostTexture(screen.textureName);
            if (!screen.textureName.empty() && (!definition || definition->texture.rgba.size() < 4u)) return false;
            float xl = v[0].x, xr = v[0].x, yt = v[0].y, yb = v[0].y;
            for (const ScreenVertex &p : v)
            {
                xl = std::min(xl, p.x); xr = std::max(xr, p.x);
                yt = std::min(yt, p.y); yb = std::max(yb, p.y);
            }
            if (xr - xl < 1.0f) return false;
            float uL = 0.0f, uR = 0.0f, vTop = 0.0f, vBottom = 0.0f;
            for (const ScreenVertex &p : v)
            {
                if (std::fabs(p.x - xl) > 0.01f && std::fabs(p.x - xr) > 0.01f) return false; // not an axis-aligned quad
                if (std::fabs(p.y - yt) > 0.01f && std::fabs(p.y - yb) > 0.01f) return false;
                if (std::fabs(p.x - xl) <= 0.01f) uL = p.u; else uR = p.u;
                if (std::fabs(p.x - (left ? xl : xr)) <= 0.01f)
                {
                    if (std::fabs(p.y - yt) <= 0.01f) vTop = p.v; else vBottom = p.v;
                }
            }
            if (!definition) return true; // untextured: vertex colour only
            const float edge = left ? std::max(xl, 0.0f) : std::min(xr, screen.sourceWidth);
            const float edgeU = uL + (edge - xl) / (xr - xl) * (uR - uL);
            const TextureData &tex = definition->texture;
            const int w = static_cast<int>(tex.width), h = static_cast<int>(tex.height);
            if (w <= 0 || h <= 0 || tex.rgba.size() < static_cast<size_t>(w) * h * 4u) return false;
            // Repeating the edge column is invisible when the texels next to it, further inside, are the same
            // (a bar's rows may differ from each other: its top and bottom edges are soft).
            const int px = std::clamp(static_cast<int>(edgeU * w + (left ? 0.5f : -0.5f)), 0, w - 1);
            static const bool debugFlat = std::getenv("P3FES_WS_DEBUG") != nullptr;
            const float uSign = uR >= uL ? 1.0f : -1.0f;
            const int inward = (left ? 1 : -1) * (uSign > 0.0f ? 1 : -1);
            // (a quad that maps one column of texels over its whole width is a bar the game itself stretches that way)
            const float texelsPerUnit = std::fabs(uR - uL) * static_cast<float>(w) / (xr - xl);
            const int step = std::max(1, static_cast<int>(std::lround(4.0f * texelsPerUnit)));
            int worst = texelsPerUnit * (xr - xl) <= 1.0f ? -1 : 0;
            for (int s = 0; s < 8 && worst >= 0; ++s)
            {
                const float t = (s + 0.5f) / 8.0f;
                const int py = std::clamp(static_cast<int>((vTop + (vBottom - vTop) * t) * h), 0, h - 1);
                const uint8_t *edgeTexel = &tex.rgba[(static_cast<size_t>(py) * w + px) * 4u];
                const int pxIn = std::clamp(px + inward * step, 0, w - 1);
                const uint8_t *inner = &tex.rgba[(static_cast<size_t>(py) * w + pxIn) * 4u];
                if (edgeTexel[3] < 24 && inner[3] < 24) continue; // two transparent texels are the same whatever their colour
                for (int c = 0; c < 4; ++c)
                    worst = std::max(worst, std::abs(static_cast<int>(edgeTexel[c]) - static_cast<int>(inner[c])));
            }
            const bool flat = worst <= 24;
            if (debugFlat)
                std::fprintf(stderr, "[p3fes-ws] flatEdge %s tex=%s %dx%d edgeU=%.4f px=%d v=%.3f..%.3f xl=%.1f xr=%.1f worst=%d -> %d\n", left ? "left" : "right",
                             screen.textureName.c_str(), w, h, edgeU, px, vTop, vBottom, xl, xr, worst, flat ? 1 : 0);
            return flat;
        };
        // Spinning art made of several pieces (the shop menu's disc: four rotated quads of one texture around one
        // centre). The box of a rotated piece changes with the angle, so the per-draw rules below (a backdrop
        // by extent, a piece touching an edge pinned to it) gave different pieces of the same disc different
        // placements, and the placement changed again as the disc turned: the disc tore along the seams of its
        // pieces, the viewports of the placements cut it with straight edges, and it flickered. The pieces
        // overlapping each other are placed as one: pinned to the edge their joint box touches (both: stretched),
        // centred otherwise. A cluster is the same on every frame of the spin: the box of the pieces
        // always reaches the same edges, as the turn is about the centre.
        static const bool placeSpinningPieces = [] { const char *v = std::getenv("P3FES_WS_SPINNING"); return !v || *v != '0'; }(); // =0: per-draw rules only
        if (menuFrame && placeSpinningPieces)
        {
            constexpr size_t kMaxPieces = 48u;
            constexpr float kJoin = 6.0f;
            static std::vector<int32_t> pieces, pieceRoot;
            pieces.clear();
            for (size_t slot = 0; slot < frame.draws.size() && pieces.size() <= kMaxPieces; ++slot)
            {
                const ScreenView screen = screenOf(frame, frame.draws[slot]);
                if (!screen || screen->lines || screen->vertices.size() != 6u || screen->textureName.empty() || drawLayer[slot] < 0 ||
                    !layers[static_cast<size_t>(drawLayer[slot])].mixed)
                    continue;
                const auto &v = screen->vertices;
                float xl = v[0].x, xr = xl, yt = v[0].y, yb = yt;
                for (const ScreenVertex &p : v)
                {
                    xl = std::min(xl, p.x); xr = std::max(xr, p.x);
                    yt = std::min(yt, p.y); yb = std::max(yb, p.y);
                }
                bool rotated = false;
                for (const ScreenVertex &p : v)
                    rotated = rotated || (std::fabs(p.x - xl) > 0.01f && std::fabs(p.x - xr) > 0.01f) ||
                              (std::fabs(p.y - yt) > 0.01f && std::fabs(p.y - yb) > 0.01f);
                if (rotated)
                    pieces.push_back(static_cast<int32_t>(slot));
            }
            if (pieces.size() >= 2u && pieces.size() <= kMaxPieces)
            {
                pieceRoot.resize(pieces.size());
                for (size_t i = 0; i < pieces.size(); ++i)
                    pieceRoot[i] = static_cast<int32_t>(i);
                const auto root = [&](int32_t i) {
                    while (pieceRoot[static_cast<size_t>(i)] != i)
                        i = pieceRoot[static_cast<size_t>(i)];
                    return i;
                };
                for (size_t i = 0; i < pieces.size(); ++i)
                    for (size_t j = i + 1; j < pieces.size(); ++j)
                    {
                        const size_t sa = static_cast<size_t>(pieces[i]), sb = static_cast<size_t>(pieces[j]);
                        const auto &a = drawBox[sa], &b = drawBox[sb];
                        if (drawLayer[sa] == drawLayer[sb] &&
                            screenOf(frame, frame.draws[sa]).textureName == screenOf(frame, frame.draws[sb]).textureName &&
                            a[0] <= b[1] + kJoin && b[0] <= a[1] + kJoin && a[2] <= b[3] + kJoin && b[2] <= a[3] + kJoin)
                            pieceRoot[static_cast<size_t>(root(static_cast<int32_t>(i)))] = root(static_cast<int32_t>(j));
                    }
                for (size_t i = 0; i < pieces.size(); ++i)
                {
                    const int32_t r = root(static_cast<int32_t>(i));
                    float x0 = 1e9f, x1 = -1e9f;
                    size_t members = 0u;
                    for (size_t j = 0; j < pieces.size(); ++j)
                        if (root(static_cast<int32_t>(j)) == r)
                        {
                            x0 = std::min(x0, drawBox[static_cast<size_t>(pieces[j])][0]);
                            x1 = std::max(x1, drawBox[static_cast<size_t>(pieces[j])][1]);
                            ++members;
                        }
                    if (members < 2u)
                        continue;
                    const float sw = screenOf(frame, frame.draws[static_cast<size_t>(pieces[i])]).sourceWidth;
                    const bool touchLeft = x0 <= 0.5f, touchRight = x1 >= sw - 0.5f;
                    drawMenu[static_cast<size_t>(pieces[i])] = static_cast<uint8_t>(
                        touchLeft && touchRight ? Placement::Stretch : touchLeft ? Placement::Left : touchRight ? Placement::Right : Placement::Centre);
                }
            }
        }
        for (size_t slot = 0; slot < frame.draws.size(); ++slot)
        {
            const ScreenView screen = screenOf(frame, frame.draws[slot]);
            if (!screen || screen->vertices.empty() || drawLayer[slot] < 0)
                continue;
            const ScreenLayer &layer = layers[static_cast<size_t>(drawLayer[slot])];
            if (!layer.mixed || drawMenu[slot] != kMenuNone)
                continue;
            const LayerTexture *texture = drawLayerTexture[slot] >= 0 ? &layerTextures[static_cast<size_t>(drawLayerTexture[slot])] : nullptr;
            const float sw = screen->sourceWidth, sh = screen->sourceHeight;
            const float x0 = drawBox[slot][0], x1 = drawBox[slot][1];
            Placement placement = Placement::Centre;
            uint8_t flags = 0;
            // A backdrop: draws of one texture (or all untextured ones of the layer) that cover the screen
            // between them, edge to edge. Flat, gradient or abstract: stretching it is the right thing.
            const float coverage = texture ? texture->area : layer.untexturedArea;
            const float gx0 = texture ? texture->x0 : layer.untexturedX0, gx1 = texture ? texture->x1 : layer.untexturedX1;
            // The group test says the layer HAS a backdrop, not that every big flat draw of it is part of it: the message
            // box of the memory-card screens ("Checking memory card...", "Load this file?", "Save successful.": flat, 84..624
            // of 640, drawn on top of the slot list and the "LOAD DATA" label) is one of the group's flat draws, and stretched
            // it moved its left edge from 193 px to 126 px and covered the label. In a menu frame a flat draw is part of the
            // backdrop only if it reaches a side edge itself (as the textured backdrop pieces do). P3FES_WS_PANEL_STRETCH=1: as before.
            static const bool panelStretch = [] { const char *v = std::getenv("P3FES_WS_PANEL_STRETCH"); return v && *v == '1'; }();
            const bool insideMargins = menuFrame && !texture && !panelStretch && x0 > 0.02f * sw && x1 < 0.98f * sw;
            if (coverage >= 0.7f * sw * sh && gx0 <= 0.15f * sw && gx1 >= 0.85f * sw && !insideMargins &&
                (!menuFrame || (x1 - x0) * (drawBox[slot][3] - drawBox[slot][2]) >= 0.1f * sw * sh)) // in a menu not the small pieces drawn at the same Z
                placement = Placement::Stretch;
            else if (x0 <= 0.02f * sw && x1 >= 0.98f * sw) // a strip across the whole screen, edge to edge (its end caps may sit a few units in)
                placement = Placement::Stretch;
            else if (!menuFrame)
            {
                // HUD: placed by cluster below, except the sprites that follow the 3-D world (light and glow
                // quads: a small texture magnified several times, or a render target), whose positions were
                // projected with the widened camera: they move with the stretched picture.
                bool worldSprite = screen->textureName.compare(0, 3, "rt.") == 0;
                // The dark patches of the Dark Hour are pairs: an alpha-only draw leaves the shape in the destination alpha
                // and a render target drawn on the same box is blended with it. The mask goes where the picture goes;
                // placed apart, the part of the box without a mask showed as a hard-edged rectangle.
                if (!worldSprite && screen->state.alphaOnlyWrite && slot + 1u < frame.draws.size() && drawLayer[slot + 1u] >= 0)
                {
                    const ScreenView next = screenOf(frame, frame.draws[slot + 1u]);
                    const auto &a = drawBox[slot], &b = drawBox[slot + 1u];
                    worldSprite = next && next->textureName.compare(0, 3, "rt.") == 0 && std::fabs(a[0] - b[0]) < 0.5f &&
                                  std::fabs(a[1] - b[1]) < 0.5f && std::fabs(a[2] - b[2]) < 0.5f && std::fabs(a[3] - b[3]) < 0.5f;
                }
                if (!worldSprite && !screen->textureName.empty())
                    if (const TextureDefinition *definition = findHostTexture(screen->textureName))
                        if (definition->texture.width >= 2u && definition->texture.height >= 2u)
                            worldSprite = (x1 - x0) >= 4.0f * static_cast<float>(definition->texture.width) &&
                                          (drawBox[slot][3] - drawBox[slot][2]) >= 4.0f * static_cast<float>(definition->texture.height);
                if (worldSprite)
                    drawMenu[slot] = static_cast<uint8_t>(Placement::Stretch);
                continue;
            }
            else if (x1 > 0.5f && x0 < sw - 0.5f)
            {
                if (x0 <= 0.5f) // touches or overhangs the left edge
                {
                    if (flatEdge(*screen, true)) flags = kMenuBleedLeft; // stays centred (clipped to the source area)
                    else placement = Placement::Left;
                }
                else if (x1 >= sw - 0.5f)
                {
                    if (flatEdge(*screen, false)) flags = kMenuBleedRight;
                    else placement = Placement::Right;
                }
            }
            drawMenu[slot] = static_cast<uint8_t>(static_cast<uint8_t>(placement) | flags);
        }
        if (menuFrame)
            return;
        // HUD (the world shows behind): a layer that reaches both edges is several elements, not one. What is
        // left after the backdrops and strips is grouped into clusters (draws whose boxes overlap or touch: a
        // gauge and its icon, the command ring and its labels), and each cluster goes to the side it is on:
        // left, right, or centred when it is in the middle or as wide as the screen.
        for (size_t layerIndex = 0; layerIndex < layers.size(); ++layerIndex)
        {
            if (!layers[layerIndex].mixed)
                continue;
            panelSlots.clear();
            for (size_t slot = 0; slot < frame.draws.size(); ++slot)
                if (drawLayer[slot] == static_cast<int32_t>(layerIndex) && drawMenu[slot] == kMenuNone)
                    panelSlots.push_back(static_cast<int32_t>(slot));
            if (panelSlots.empty() || panelSlots.size() > 512u)
                continue;
            panelRoot.resize(panelSlots.size());
            for (size_t i = 0; i < panelRoot.size(); ++i)
                panelRoot[i] = static_cast<int32_t>(i);
            const auto find = [&](int32_t i) {
                while (panelRoot[static_cast<size_t>(i)] != i)
                    i = panelRoot[static_cast<size_t>(i)] = panelRoot[static_cast<size_t>(panelRoot[static_cast<size_t>(i)])];
                return i;
            };
            constexpr float kJoin = 6.0f;
            for (size_t i = 0; i < panelSlots.size(); ++i)
                for (size_t j = i + 1; j < panelSlots.size(); ++j)
                {
                    const auto &a = drawBox[static_cast<size_t>(panelSlots[i])], &b = drawBox[static_cast<size_t>(panelSlots[j])];
                    if (a[0] <= b[1] + kJoin && b[0] <= a[1] + kJoin && a[2] <= b[3] + kJoin && b[2] <= a[3] + kJoin)
                        panelRoot[static_cast<size_t>(find(static_cast<int32_t>(i)))] = find(static_cast<int32_t>(j));
                }
            static std::vector<std::array<float, 2>> clusterX; // x0, x1 per root
            clusterX.assign(panelSlots.size(), {1e9f, -1e9f});
            for (size_t i = 0; i < panelSlots.size(); ++i)
            {
                auto &extent = clusterX[static_cast<size_t>(find(static_cast<int32_t>(i)))];
                extent[0] = std::min(extent[0], drawBox[static_cast<size_t>(panelSlots[i])][0]);
                extent[1] = std::max(extent[1], drawBox[static_cast<size_t>(panelSlots[i])][1]);
            }
            for (size_t i = 0; i < panelSlots.size(); ++i)
            {
                const auto &extent = clusterX[static_cast<size_t>(find(static_cast<int32_t>(i)))];
                const float sw = layers[layerIndex].width;
                const float visible = std::min(extent[1], sw) - std::max(extent[0], 0.0f);
                const float centre = 0.5f * (extent[0] + extent[1]);
                Placement placement = Placement::Centre;
                if (visible < 0.6f * sw)
                {
                    if (centre < 0.4f * sw) placement = Placement::Left;
                    else if (centre > 0.6f * sw) placement = Placement::Right;
                }
                drawMenu[static_cast<size_t>(panelSlots[i])] = static_cast<uint8_t>(placement);
            }
        }
    };
    // The placement of one screen draw and, for menu draws, which side to extend.
    struct ScreenPlace
    {
        Renderer::ScreenPlacement placement = Renderer::ScreenPlacement::Centre;
        bool bleedLeft = false, bleedRight = false;
    };
    const auto choosePlacement = [&](const ScreenView &screen, size_t slot) {
        using Placement = Renderer::ScreenPlacement;
        ScreenPlace result;
        if (slot < drawMenu.size() && drawMenu[slot] != kMenuNone)
        {
            result.placement = static_cast<Placement>(drawMenu[slot] & kMenuPlacementMask);
            result.bleedLeft = (drawMenu[slot] & kMenuBleedLeft) != 0;
            result.bleedRight = (drawMenu[slot] & kMenuBleedRight) != 0;
            return result;
        }
        Placement placement = Placement::Centre;
        if (!screen.vertices.empty() && slot < drawLayer.size() && drawLayer[slot] >= 0)
        {
            const ScreenLayer &layer = layers[static_cast<size_t>(drawLayer[slot])];
            const bool left = layer.x0 <= 0.5f, right = layer.x1 >= layer.width - 0.5f;
            // Only a compact layer is a corner element (location banner, date panel).
            const float visible = std::min(layer.x1, layer.width) - std::max(layer.x0, 0.0f);
            const bool compact = visible <= 0.6f * layer.width;
            if (left && right)
                placement = Placement::Stretch;
            else if (left && compact)
                placement = Placement::Left;
            else if (right && compact)
                placement = Placement::Right;
            else if (layer.hasStrip)
            {
                // A wide panel with content on it (the dialogue box): the panel's own
                // texture is stretched across the screen, what hangs over the right edge
                // (the speaker's portrait) is pinned to the right undeformed, and the rest
                // (name and text glyphs) keeps its shape and follows the panel's left end.
                // A panel of the same texture that does not run across the screen (the choice box) and what
                // is inside it stay together, centred.
                const int32_t piece = slot < drawStripPanel.size() ? drawStripPanel[slot] : -1;
                float x1 = screen.vertices[0].x, y0 = screen.vertices[0].y, y1 = y0, x0 = x1;
                for (const ScreenVertex &v : screen.vertices)
                {
                    x0 = std::min(x0, v.x); x1 = std::max(x1, v.x);
                    y0 = std::min(y0, v.y); y1 = std::max(y1, v.y);
                }
                bool inLoosePanel = false;
                if (piece < 0)
                    for (const StripPanel &panel : stripPanels)
                        if (!panel.spanning && panel.z == layer.z && 0.5f * (x0 + x1) >= panel.x0 && 0.5f * (x0 + x1) <= panel.x1 &&
                            0.5f * (y0 + y1) >= panel.y0 && 0.5f * (y0 + y1) <= panel.y1)
                            inLoosePanel = true;
                if (piece >= 0 && stripPanels[static_cast<size_t>(piece)].spanning)
                    placement = Placement::Stretch;
                else if (piece >= 0 || inLoosePanel)
                    placement = Placement::Centre;
                else if (x1 > layer.width + 0.5f)
                    placement = Placement::Right;
                else
                    placement = Placement::Left;
            }
        }
        result.placement = placement;
        return result;
    };
    // Extends the quad `screen` sideways to the edge of the framebuffer by repeating its column of texels at the
    // edge of the source area (the sliver is one column wide and reaches far out; Wide placement shows as much of
    // it as there is room for). The quad itself is drawn centred and clipped to the source area.
    const auto drawBleed = [&](const ScreenView &screen, bool left) {
        static std::vector<ScreenVertex> sliver;
        sliver.assign(screen.vertices.begin(), screen.vertices.end());
        float xl = sliver[0].x, xr = sliver[0].x;
        for (const ScreenVertex &v : sliver)
        {
            xl = std::min(xl, v.x);
            xr = std::max(xr, v.x);
        }
        if (xr - xl < 1.0f) return;
        float uL = 0.0f, uR = 0.0f;
        for (const ScreenVertex &v : screen.vertices)
            (std::fabs(v.x - xl) <= 0.01f ? uL : uR) = v.u;
        const float edge = left ? std::max(xl, 0.0f) : std::min(xr, screen.sourceWidth);
        float edgeU = uL + (edge - xl) / (xr - xl) * (uR - uL);
        // half a texel inside, so that point sampling (and the atlas neighbours of a small texture) cannot reach past the column
        if (const TextureDefinition *definition = screen.textureName.empty() ? nullptr : findHostTexture(screen.textureName))
            if (definition->texture.width > 0)
            {
                const float half = 0.5f / static_cast<float>(definition->texture.width);
                const bool increasing = uR >= uL;
                edgeU += ((left == increasing) ? half : -half);
            }
        const float far = left ? edge - 1000.0f : edge + 1000.0f;
        for (ScreenVertex &v : sliver)
        {
            const bool onEdgeSide = std::fabs(v.x - (left ? xl : xr)) <= 0.01f;
            // the colour is that of the vertex on the edge side of the same row (a vertical gradient stays one)
            const ScreenVertex *row = &v;
            for (const ScreenVertex &e : screen.vertices)
                if (std::fabs(e.x - (left ? xl : xr)) <= 0.01f && std::fabs(e.y - v.y) <= 0.01f) { row = &e; break; }
            v.color = row->color;
            v.u = edgeU;
            // outer side (reaching out) and inner side (on the edge of the source area)
            v.x = onEdgeSide ? far : edge;
        }
        g_renderer->setScreenPlacement(Renderer::ScreenPlacement::Wide);
        g_renderer->drawScreenTriangles(sliver, screen.sourceWidth, screen.sourceHeight, screen.textureName, screen.state);
    };
    lap(g_timing.prepass);
    const auto placeScreenDraw = [&](const ScreenView &screen, size_t slot) {
        const ScreenPlace place = choosePlacement(screen, slot);
        if (place.bleedLeft && !screen.lines) drawBleed(screen, true);
        if (place.bleedRight && !screen.lines) drawBleed(screen, false);
        g_renderer->setScreenPlacement(place.placement);
    };
    const FrameDiag diag = frameDiagFor(g_presentedFrames);
    if (diag.capture) requestCapture();
#if defined(PS2X_P3FES_FRAME_TRACE)
    const uint64_t texturePreloadStartNs = traceFrame ? p3fes_frame_trace::nowNs() : 0u;
    const uint64_t textureUploadsBefore = g_textureUploads;
#endif
    buildHostTextureIndex();
    if (widescreen == 2 && anyMixed)
        classifyMixedDraws();
    if (diag.dump)
    {
        static const char *const kNames[] = {"centre", "left", "right", "stretch", "wide"};
        dumpFrame(frame, [&](const ScreenView &screen, size_t slot) {
            if (widescreen != 2) return std::string();
            const ScreenPlace place = choosePlacement(screen, slot);
            std::string text = kNames[static_cast<size_t>(place.placement)];
            if (place.bleedLeft) text += "+bleedL";
            if (place.bleedRight) text += "+bleedR";
            if (slot < drawMenu.size() && drawMenu[slot] != kMenuNone) text += "(mixed)";
            return text;
        });
        if (widescreen == 2)
            std::fprintf(stderr, "[p3fes-frame] menuFrame=%d polygonBackdrop=%d mixedLayers=%d\n", menuFrame ? 1 : 0, polygonBackdrop ? 1 : 0,
                         anyMixed ? 1 : 0);
    }
    for (const TextureDefinition *definition : g_hostTextureList)
        ensureTexture(definition->texture.name);
#if defined(PS2X_P3FES_FRAME_TRACE)
    if (traceFrame)
        p3fes_frame_trace::texturePreload(traceHandle,
            p3fes_frame_trace::nowNs() - texturePreloadStartNs,
            g_textureUploads - textureUploadsBefore);
#endif
    lap(g_timing.preload);
    uint64_t transientIndex = 0u;
    g_lastFrameDraws = static_cast<uint32_t>(frame.draws.size());
    g_lastFrameMeshes = g_lastFrameColorClearsAfterMesh = 0u;
    g_lastFrameCamera = frame.camera;
    g_cullCameraValid = false;
    ++g_cullFrames;
    // Two replays of the same list: first only the render-to-texture brackets (before the display
    // frame begins, so the display scene is never split), then everything outside them.
    const auto runDraws = [&](const bool targetPass, size_t rangeBegin = 0u, size_t rangeEnd = static_cast<size_t>(-1)) {
#if defined(PS2X_P3FES_FRAME_TRACE)
    uint32_t drawIndex = static_cast<uint32_t>(rangeBegin);
#endif
    bool inTarget = false;
    size_t drawSlot = rangeBegin - 1u;
    for (size_t rangeIndex = rangeBegin; rangeIndex < frame.draws.size() && rangeIndex < rangeEnd; ++rangeIndex)
    {
        const Draw &draw = frame.draws[rangeIndex];
        ++drawSlot;
        if (const auto *target = std::get_if<TargetDraw>(&draw))
        {
            if (targetPass)
            {
                if (inTarget) g_renderer->endTextureTarget();
                g_cullCameraValid = false;
                if (target->begin)
                    g_renderer->beginTextureTarget(target->name, static_cast<int>(target->width),
                                                   static_cast<int>(target->height));
            }
            inTarget = target->begin;
#if defined(PS2X_P3FES_FRAME_TRACE)
            ++drawIndex;
#endif
            continue;
        }
        if (inTarget != targetPass)
        {
#if defined(PS2X_P3FES_FRAME_TRACE)
            ++drawIndex;
#endif
            continue;
        }
#if defined(PS2X_P3FES_FRAME_TRACE)
        const bool traceDraw = traceFrame;
        if (traceDraw) p3fes_frame_trace::beginDraw(traceHandle, drawInfo(frame, draw, drawIndex));
        const uint64_t ensureStartNs = traceDraw ? p3fes_frame_trace::nowNs() : 0u;
        uint64_t submitStartNs = 0u;
#endif
        const uint64_t drawStartUs = timing ? nowUs() : 0u;
        if (const auto *mesh = std::get_if<MeshDraw>(&draw); mesh || std::holds_alternative<SharedMeshDraw>(draw))
        {
            // MeshDraw and SharedMeshDraw replay the same way; the shared one draws its retained state, with the colour
            // override patched in when the draw has one.
            const SharedMeshDraw *shared = mesh ? nullptr : &std::get<SharedMeshDraw>(draw);
            const MeshId meshId = mesh ? mesh->id : shared->id;
            ++g_lastFrameMeshes;
            // P3FES_SKIP_MESH=<hex id>[,<hex id>...]: leave those meshes out (to find which draw paints what).
            static const std::vector<MeshId> skipped = [] {
                std::vector<MeshId> ids;
                if (const char *list = std::getenv("P3FES_SKIP_MESH"))
                    for (const char *cursor = list; *cursor;)
                    {
                        char *end = nullptr;
                        const unsigned long long id = std::strtoull(cursor, &end, 16);
                        if (end == cursor) break;
                        ids.push_back(id);
                        cursor = *end == ',' ? end + 1 : end;
                    }
                return ids;
            }();
            if (!skipped.empty() && std::find(skipped.begin(), skipped.end(), meshId) != skipped.end())
                continue;
            if (hostCullMode() && shared && !targetPass)
            {
                ++g_cullTested;
                if (hostCullMode() == 2)
                {
                    const float e = boxScreenExtent(cullBoxOf(meshId), shared->model);
                    ++g_extentHist[e < 0 ? 7 : e < 1 ? 0 : e < 2 ? 1 : e < 4 ? 2 : e < 8 ? 3 : e < 16 ? 4 : e < 64 ? 5 : 6];
                }
                if (boxOutsideView(cullBoxOf(meshId), shared->model))
                {
                    ++g_cullCulled;
                    if (hostCullMode() == 1)
                        continue;
                }
            }
            if (timing) ++g_timing.meshDraws;
            const bool meshReady = ensureMesh(meshId);
            const uint64_t meshEnsuredUs = timing ? nowUs() : 0u;
            if (timing) g_timing.meshEnsure += meshEnsuredUs - drawStartUs;
#if defined(PS2X_P3FES_FRAME_TRACE)
            if (traceDraw) submitStartNs = p3fes_frame_trace::nowNs();
#endif
            if (meshReady)
            {
                uint64_t meshPatchedUs = meshEnsuredUs;
                if (mesh)
                    g_renderer->drawMesh(mesh->id, mesh->model, mesh->state);
                else if (shared->colorCount)
                {
                    // retained state with this draw's own material colours: patch a copy (host thread only)
                    static MeshDrawState patched;
                    // P3FES_PATCH_CACHE=1: draws of one retained state follow each other (particles): copy it once per
                    // frame and only reset + patch the colours for the next draw.
                    static const bool patchCache = [] { const char *v = std::getenv("P3FES_PATCH_CACHE"); return v && *v == '1'; }();
                    static const MeshDrawState *patchedFrom = nullptr;
                    static uint64_t patchedSequence = 0;
                    if (patchCache && patchedFrom == shared->state.get() && patchedSequence == frame.sequence)
                    {
                        for (size_t i = 0; i < patched.materialColors.size() && i < shared->state->materialColors.size(); ++i)
                            patched.materialColors[i] = shared->state->materialColors[i];
                    }
                    else
                    {
                        patched = *shared->state;
                        patchedFrom = shared->state.get();
                        patchedSequence = frame.sequence;
                    }
                    for (uint32_t i = 0; i < shared->colorCount && i < patched.materialColors.size(); ++i)
                        std::memcpy(patched.materialColors[i].data(), &shared->colorOverride[i], 4);
                    if (timing) { meshPatchedUs = nowUs(); g_timing.meshPatch += meshPatchedUs - meshEnsuredUs; }
                    g_renderer->drawMesh(shared->id, shared->model, patched);
                }
                else
                    g_renderer->drawMesh(shared->id, shared->model, *shared->state);
                if (timing) g_timing.meshBackend += nowUs() - meshPatchedUs;
            }
        }
        else if (const auto *transient = std::get_if<TransientMeshDraw>(&draw))
        {
            ++g_lastFrameMeshes;
            bool texturesReady = true;
            for (const Material &material : transient->mesh.materials)
                if (!ensureTexture(material.textureName))
                    texturesReady = false;
            bool uploaded = false;
            MeshId id = 0;
            if (texturesReady)
            {
                // Bit 62 is outside the persistent atomic/sector ID spaces used by
                // this port. The mesh is removed immediately after the draw.
                id = (1ull << 62u) | ((frame.sequence & 0x3FFFFFFFull) << 20u) |
                     (transientIndex++ & 0xFFFFFull);
                std::string error;
                uploaded = g_renderer->uploadMesh(id, transient->mesh, error);
                if (!uploaded && g_errors++ < 8u)
                    std::fprintf(stderr, "[p3fes-native] transient mesh upload failed: %s\n", error.c_str());
                if (!uploaded)
                    noteSkip(kSkipTransientUpload, id, error.c_str());
            }
            else
                noteSkip(kSkipTransientTexture, 0u, "");
#if defined(PS2X_P3FES_FRAME_TRACE)
            if (traceDraw) submitStartNs = p3fes_frame_trace::nowNs();
#endif
            if (uploaded)
            {
                g_renderer->drawMesh(id, transient->model, transient->state);
                g_renderer->removeMesh(id);
            }
            if (timing) ++g_timing.meshDraws;
        }
        else if (const auto *lines = std::get_if<WorldLineDraw>(&draw))
        {
            const bool textureReady = ensureTexture(lines->textureName);
#if defined(PS2X_P3FES_FRAME_TRACE)
            if (traceDraw) submitStartNs = p3fes_frame_trace::nowNs();
#endif
            if (textureReady)
                g_renderer->drawWorldLines(lines->vertices, lines->model, lines->textureName, lines->state);
            else
                noteSkip(kSkipLinesTexture, 0u, lines->textureName.c_str());
            if (timing) ++g_timing.meshDraws;
        }
        else if (const ScreenView screen = screenOf(frame, draw))
        {
            const bool textureReady = ensureTexture(screen->textureName);
            if (textureReady && !targetPass && g_anyFramebufferTexture.load(std::memory_order_acquire) &&
                screen->textureName.compare(0, 3, "rt.") == 0)
            {
                // A draw that samples the display frame buffer: take the copy once per presented frame, before the first one.
                FramebufferTexture copy{};
                bool wanted = false;
                {
                    std::lock_guard<std::mutex> lock(g_mutex);
                    const auto found = g_framebufferTextures.find(screen->textureName);
                    if (found != g_framebufferTextures.end() && (found->second.snapshotFrame != g_presentedFrames || g_fbPerDraw))
                    {
                        found->second.snapshotFrame = g_presentedFrames;
                        copy = found->second;
                        wanted = true;
                    }
                }
                if (wanted)
                    g_renderer->snapshotFramebuffer(screen->textureName, static_cast<int>(copy.texWidth), static_cast<int>(copy.texHeight),
                                                    static_cast<int>(copy.srcWidth), static_cast<int>(copy.srcHeight));
            }
            const uint64_t ensuredUs = timing ? nowUs() : 0u;
#if defined(PS2X_P3FES_FRAME_TRACE)
            if (traceDraw) submitStartNs = p3fes_frame_trace::nowNs();
#endif
            uint64_t placedUs = ensuredUs;
            if (textureReady)
            {
                if (widescreen == 2 && !targetPass) placeScreenDraw(*screen, drawSlot);
                if (timing) placedUs = nowUs();
                if (screen->lines)
                    g_renderer->drawScreenLines(backendVertices(screen), screen->sourceWidth, screen->sourceHeight,
                                                screen->textureName, screen->state);
                else
                    g_renderer->drawScreenTriangles(backendVertices(screen), screen->sourceWidth, screen->sourceHeight,
                                                    screen->textureName, screen->state);
            }
            else
                noteSkip(kSkipScreenTexture, 0u, screen->textureName.c_str());
            if (timing && !targetPass)
            {
                const uint64_t doneUs = nowUs();
                g_timing.screenEnsure += ensuredUs - drawStartUs;
                g_timing.screenPlace += placedUs - ensuredUs;
                g_timing.screenDraw += doneUs - placedUs;
                ++g_timing.screenDraws;
                g_timing.screenVertices += static_cast<uint32_t>(screen->vertices.size());
            }
        }
        else if (const auto *clear = std::get_if<ClearDraw>(&draw))
        {
            if (clear->colorBuffer && g_lastFrameMeshes) ++g_lastFrameColorClearsAfterMesh;
#if defined(PS2X_P3FES_FRAME_TRACE)
            if (traceDraw) submitStartNs = p3fes_frame_trace::nowNs();
#endif
            g_renderer->clear(clear->color, clear->colorBuffer, clear->depthBuffer);
        }
        else if (const auto *camera = std::get_if<CameraDraw>(&draw))
        {
#if defined(PS2X_P3FES_FRAME_TRACE)
            if (traceDraw) submitStartNs = p3fes_frame_trace::nowNs();
#endif
            g_renderer->setCamera(camera->camera);
            g_lastFrameCamera = camera->camera;
            g_cullCamera = camera->camera;
            g_cullCameraValid = true;
        }
        if (timing && !targetPass)
        {
            // mesh-like draws and the rest; the screen draws account for themselves
            if (std::holds_alternative<MeshDraw>(draw) || std::holds_alternative<SharedMeshDraw>(draw) ||
                std::holds_alternative<TransientMeshDraw>(draw) || std::holds_alternative<WorldLineDraw>(draw))
                g_timing.meshes += nowUs() - drawStartUs;
            else if (!isScreenDraw(draw))
                g_timing.other += nowUs() - drawStartUs;
        }
#if defined(PS2X_P3FES_FRAME_TRACE)
        if (traceDraw)
        {
            const uint64_t endNs = p3fes_frame_trace::nowNs();
            const uint64_t submitNs = submitStartNs ? endNs - submitStartNs : 0u;
            const uint64_t ensureNs = submitStartNs ? submitStartNs - ensureStartNs : endNs - ensureStartNs;
            p3fes_frame_trace::endDraw(traceHandle, ensureNs, submitNs);
        }
#endif
#if defined(PS2X_P3FES_FRAME_TRACE)
        ++drawIndex;
#endif
    }
    if (targetPass && inTarget) g_renderer->endTextureTarget();
    };
    timingMark = timing ? nowUs() : 0u;
    if (frame.hasTargets) runDraws(true);
    lap(g_timing.targets);
#if defined(PS2X_P3FES_FRAME_TRACE)
    const uint64_t beginFrameStartNs = traceFrame ? p3fes_frame_trace::nowNs() : 0u;
#endif
    g_renderer->beginFrame(frame.camera, frame.clear);
    g_cullCamera = frame.camera;
    g_cullCameraValid = true;
    lap(g_timing.beginFrame);
#if defined(PS2X_P3FES_FRAME_TRACE)
    const uint64_t beginFrameNs = traceFrame
        ? p3fes_frame_trace::nowNs() - beginFrameStartNs : 0u;
#endif
    if (backdropFrom < backdropTo && widescreen == 2 && menuFrame && g_menuBackdropEdges)
    {
        // The polygon backdrop of a menu: drawn in the centred 4:3 area like the rest of the menu (the 2-D content is
        // laid out for it), then replayed into each side margin with its outermost columns magnified. A backend
        // without world placements (setWorldPlacement returns false) draws it once, over the whole framebuffer.
        runDraws(false, 0u, backdropFrom);
        const bool placed = g_renderer->setWorldPlacement(Renderer::WorldPlacement::Centre);
        runDraws(false, backdropFrom, backdropTo);
        if (placed)
        {
            g_renderer->setWorldPlacement(Renderer::WorldPlacement::EdgeLeft);
            runDraws(false, backdropFrom, backdropTo);
            g_renderer->setWorldPlacement(Renderer::WorldPlacement::EdgeRight);
            runDraws(false, backdropFrom, backdropTo);
            g_renderer->setWorldPlacement(Renderer::WorldPlacement::Full);
        }
        runDraws(false, backdropTo);
    }
    else
        runDraws(false);
    timingMark = timing ? nowUs() : 0u;
#if defined(PS2X_P3FES_FRAME_TRACE)
    const uint64_t endFrameStartNs = traceFrame ? p3fes_frame_trace::nowNs() : 0u;
#endif
    if (p3fes_scene_forward::active.load(std::memory_order_relaxed))
    {
        static std::vector<ScreenVertex> tracking;
        tracking.clear();
        p3fes_vhs::draw([&](int x, int y, int w, int h, p3fes_vhs::Ink ink) {
            if (y < 0 || y >= 448) return;
            const std::array<uint8_t, 4> color{ink.r, ink.g, ink.b, ink.a};
            const ScreenVertex a{float(x), float(y), 0, 0, 0, color};
            const ScreenVertex b{float(x+w), float(y), 0, 0, 0, color};
            const ScreenVertex c{float(x), float(y+h), 0, 0, 0, color};
            const ScreenVertex d{float(x+w), float(y+h), 0, 0, 0, color};
            tracking.insert(tracking.end(), {a, b, c, c, b, d});
        });
        g_renderer->setScreenPlacement(Renderer::ScreenPlacement::Stretch);
        g_renderer->drawScreenTriangles(tracking, 640, 448, {}, {});
    }
    g_renderer->endFrame(overlay);
    lap(g_timing.endFrame);
#if defined(PS2X_P3FES_FRAME_TRACE)
    const uint64_t endFrameNs = traceFrame
        ? p3fes_frame_trace::nowNs() - endFrameStartNs : 0u;
#endif
    ++g_presentedFrames;
    if (diag.capture) finishCapture();
    // Hand the drawn states (and their vectors' storage) back to the producer: it picks them up in
    // one lock at the next beginFrame instead of allocating per draw.
    std::vector<MeshDrawState> recycled;
    for (Draw &draw : g_hostFrame->draws)
        if (auto *mesh = std::get_if<MeshDraw>(&draw))
        {
            resetForReuse(mesh->state);
            recycled.push_back(std::move(mesh->state));
        }
        else if (auto *transient = std::get_if<TransientMeshDraw>(&draw); transient && recycleTransientStates())
        {
            resetForReuse(transient->state);
            recycled.push_back(std::move(transient->state));
        }
    ScreenArena spareArena = std::move(g_hostFrame->screen);
    const uint64_t renderedSequence = g_hostFrame->sequence;
    g_hostFrame.reset();
    if (spareArena.vertices.capacity)
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (g_arenaPool.size() < kArenaPoolLimit)
            g_arenaPool.push_back(std::move(spareArena));
    }
    lap(g_timing.postFree);
    if (!recycled.empty())
    {
        // Pushed in one go so the lock is held for a few instructions (the vector's storage is the host's).
        std::vector<MeshDrawState> pool;
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            pool.swap(g_statePool);
        }
        for (MeshDrawState &state : recycled)
            if (pool.size() < kStatePoolLimit)
                pool.push_back(std::move(state));
        std::lock_guard<std::mutex> lock(g_mutex);
        // The producer may have taken (and emptied) the pool meanwhile: put ours back behind what is there now.
        if (g_statePool.empty())
            g_statePool.swap(pool);
        else
            for (MeshDrawState &state : pool)
                if (g_statePool.size() < kStatePoolLimit)
                    g_statePool.push_back(std::move(state));
    }
    recycled.clear();
    collectRetiredMeshes(renderedSequence);
    collectRetiredTextures();
    lap(g_timing.post);
    if (timing)
    {
        ++g_timing.frames;
        g_timing.total += nowUs() - timingStart;
    }
    reportResources();
    // P3FES_PRESENT_STATS=1: every 10 s, from this (host) thread, how many game frames were
    // submitted, how many of them were replaced before being shown, and how many were presented.
    {
        static const bool stats = [] {
            const char *value = std::getenv("P3FES_PRESENT_STATS");
            return value && *value == '1';
        }();
        if (stats)
        {
            static auto windowStart = std::chrono::steady_clock::now();
            static unsigned presented = 0u, lastSubmitted = 0u, lastSuperseded = 0u;
            ++presented;
            const auto now = std::chrono::steady_clock::now();
            // Interval between consecutive presents in display refreshes (16.68 ms): an even
            // 30 fps is all "2"; a mix of 1 and 3 is the same average shown unevenly.
            static auto lastPresent = now;
            static unsigned intervals[5] = {};
            {
                const double ms = std::chrono::duration<double, std::milli>(now - lastPresent).count();
                const int fields = static_cast<int>(ms / 16.683 + 0.5);
                ++intervals[fields <= 0 ? 0 : fields >= 4 ? 4 : fields];
                lastPresent = now;
            }
            const double seconds = std::chrono::duration<double>(now - windowStart).count();
            if (seconds >= 10.0)
            {
                const unsigned submitted = g_submittedFrames.load(std::memory_order_relaxed);
                const unsigned superseded = g_supersededFrames.load(std::memory_order_relaxed);
                std::fprintf(stderr, "[native-present] stats %.1fs submitted=%u superseded=%u presented=%u intervals 0:%u 1:%u 2:%u 3:%u 4+:%u\n",
                             seconds, submitted - lastSubmitted, superseded - lastSuperseded, presented,
                             intervals[0], intervals[1], intervals[2], intervals[3], intervals[4]);
                for (unsigned &count : intervals) count = 0u;
                lastSubmitted = submitted; lastSuperseded = superseded; presented = 0u; windowStart = now;
            }
        }
    }
#if defined(PS2X_P3FES_FRAME_TRACE)
    if (traceFrame)
    {
        p3fes_frame_trace::resourceActivity(traceHandle,
            g_textureUploads - traceUploadsBefore, g_textureDeletes - traceDeletesBefore);
        p3fes_frame_trace::endRender(traceHandle, beginFrameNs, endFrameNs);
    }
#endif
#if defined(PLATFORM_VITA)
#if defined(PS2X_P3FES_FRAME_TRACE)
    if (traceFrame && p3fes_frame_trace::captureScreenshot(traceHandle))
    {
        sceDisplayWaitVblankStartMulti(2);
        sceClibPrintf("VITA3K_SCREENSHOT p3fes-frame-trace\n");
    }
#endif
    // The local Vita3K accepts named screenshots from sceClibPrintf. Capture
    // early UI frames deterministically: wall-time screenshots can miss the
    // short memory-card check entirely. Enable only for visual checks, since
    // waiting for the display/screenshot deliberately pauses this thread.
    static const bool capture = [] {
        const char *value = std::getenv("P3FES_VITA3K_CAPTURE");
        return value && *value == '1';
    }();
    if (capture)
    {
        static unsigned capturedFrame = 0;
        ++capturedFrame;
        if (capturedFrame == 1 || capturedFrame == 4 || capturedFrame == 8 ||
            capturedFrame == 16 || capturedFrame == 32 || capturedFrame == 64 ||
            capturedFrame == 96 || capturedFrame == 97 || capturedFrame == 128 || capturedFrame == 129 ||
            capturedFrame == 160 || capturedFrame == 161 || capturedFrame == 192 || capturedFrame == 193)
        {
            sceDisplayWaitVblankStartMulti(2);
            sceClibPrintf("VITA3K_SCREENSHOT p3fes-ui-%03u\n", capturedFrame);
        }
    }
#endif
    return true;
}

void shutdownHost()
{
    p3fes_native_movie::shutdownHost();
    if (g_renderer)
        g_renderer->close();
    g_renderer.reset();
    g_uploaded.clear();
    g_uploadedTextures.clear();
    ++g_uploadEpoch;
    g_presentedFrames = g_textureUploads = g_textureDeletes = 0;
    g_textureUploadLogged = false;
    g_textureUpdateLogged = false;
    g_hostFrame.reset();
    g_hostTextureIndex.clear();
    g_hostTextureList.clear();
    g_active.store(false, std::memory_order_release);
    // The producer-private frame and texture table are dropped by the producer itself at its next
    // call (syncProducer), which also clears the shared mesh/retired/state tables.
    g_resetEpoch.fetch_add(1u, std::memory_order_acq_rel);
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_pending.reset();
    }
    g_hostPresentationPaused.store(false, std::memory_order_release);
    ps2x::gs::setPrimitiveRasterSuppressed(false);
}
} // namespace p3fes_native_present

#endif
