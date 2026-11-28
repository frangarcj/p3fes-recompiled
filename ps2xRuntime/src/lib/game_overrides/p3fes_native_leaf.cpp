#include "p3fes_native_leaf.h"

#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"
#include "runtime/ps2_memory.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <bit>
#include <cstring>
#include <cmath>
#include <string>
#include <vector>
#include <utility>
#include "p3fes_native_fnprof.h"

// See p3fes_native_leaf.h.
namespace p3fes_native_leaf
{
    namespace
    {
        using GuestFunction = PS2Runtime::RecompiledFunction;
        enum class Mode : uint8_t { Off, On, Verify };

        inline uint32_t rd32(const uint8_t *rdram, uint32_t a) { uint32_t v; std::memcpy(&v, rdram + a, 4u); return v; }
        inline float rdf(const uint8_t *rdram, uint32_t a) { float v; std::memcpy(&v, rdram + a, 4u); return v; }
        inline bool inRam(uint32_t a, uint32_t size) { return a >= 0x100u && static_cast<uint64_t>(a) + size <= PS2_RAM_SIZE && (a & 3u) == 0u; }

        uint32_t g_verifyEvery = 7u;

        // ---- 0x4C9DF0 RwCameraFrustumTestSphere(a0 = camera, a1 = sphere {x, y, z, r}) -----------------------------------------
        //
        //   for the six planes P = camera + 0x94 + 0x14 * i (normal x, y, z at +0, +4, +8, distance at +0xC):
        //     dist = ((y * ny) + x * nx) + z * nz - d      (mula.s / madda.s / madd.s / sub.s, in this order)
        //     dist > r            -> return 0 at once (outside)
        //     dist > -r           -> the result drops from 2 to 1 (the sphere crosses the plane)
        //   returns 2 when every plane left it at 2. The compare bit (FCR31 bit 23) is left by the last comparison made;
        //   $v1, $a0, $a2, $a3 and the FPU temporaries are caller-saved and not reproduced.
        constexpr uint32_t kFrustum = 0x004C9DF0u;
        GuestFunction g_frustumOriginal = nullptr;
        Mode g_frustumMode = Mode::Off;
        uint64_t g_frustumCalls = 0u, g_frustumNative = 0u, g_frustumDeclined = 0u, g_frustumVerified = 0u, g_frustumBad = 0u, g_frustum[3] = {};

        // true: answered (result in v0, cond bit set); false: nothing was touched
        inline bool frustumNative(const uint8_t *rdram, uint32_t camera, uint32_t sphere, uint32_t &result, bool &cond, uint32_t &iterations)
        {
            if (!inRam(camera + 0x94u, 6u * 0x14u) || !inRam(sphere, 16u))
                return false;
            const float x = rdf(rdram, sphere), y = rdf(rdram, sphere + 4u), z = rdf(rdram, sphere + 8u), r = rdf(rdram, sphere + 0xCu);
            const float negR = FPU_NEG_S(r);
            uint32_t v0 = 2u;
            bool lastCond = false;
            uint32_t n = 0u;
            for (uint32_t plane = camera + 0x94u, end = plane + 6u * 0x14u; plane != end; plane += 0x14u)
            {
                ++n;
                const float ny = rdf(rdram, plane + 4u), nx = rdf(rdram, plane), nz = rdf(rdram, plane + 8u), d = rdf(rdram, plane + 0xCu);
                float acc = FPU_MUL_S(y, ny);
                acc = FPU_ADD_S(acc, FPU_MUL_S(x, nx));
                const float f2 = FPU_ADD_S(acc, FPU_MUL_S(z, nz));
                const float dist = FPU_SUB_S(f2, d);
                lastCond = FPU_C_OLE_S(dist, r);
                if (!lastCond)
                {
                    v0 = 0u;
                    break;
                }
                lastCond = FPU_C_OLE_S(dist, negR);
                if (!lastCond)
                    v0 = 1u;
            }
            result = v0;
            cond = lastCond;
            iterations = n;
            return true;
        }

        void frustumHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            ++g_frustumCalls;
            if (ctx->pc != kFrustum)
            {
                g_frustumOriginal(rdram, ctx, runtime);
                return;
            }
            uint32_t result = 0u, iterations = 0u;
            bool cond = false;
            if (!frustumNative(rdram, getRegU32(ctx, 4), getRegU32(ctx, 5), result, cond, iterations))
            {
                ++g_frustumDeclined;
                g_frustumOriginal(rdram, ctx, runtime);
                return;
            }
            if (g_frustumMode == Mode::Verify && (g_frustumCalls % g_verifyEvery) == 0u)
            {
                // the original on a copy of the context: what the caller can see must match
                R5900Context copy = *ctx;
                const uint32_t ra = getRegU32(ctx, 31);
                g_frustumOriginal(rdram, &copy, runtime);
                // a scheduler checkpoint inside the loop returns early with the resume pc: run it to the end
                for (uint32_t resume = 0u; resume < 1000u && copy.pc != ra && copy.pc != 0u && runtime->hasFunction(copy.pc); ++resume)
                    runtime->lookupFunction(copy.pc)(rdram, &copy, runtime);
                ++g_frustumVerified;
                bool ok = copy.pc == getRegU32(ctx, 31) && getRegU32(&copy, 2) == result && ((copy.fcr31 & 0x800000u) != 0u) == cond;
                for (int reg : {16, 17, 18, 19, 20, 21, 22, 23, 28, 29, 30, 31})
                    ok = ok && GPR_U64(&copy, reg) == GPR_U64(ctx, reg);
                for (int f = 20; f < 32; ++f)
                    ok = ok && std::memcmp(&copy.f[f], &ctx->f[f], sizeof(float)) == 0;
                if (!ok && g_frustumBad++ < 8u)
                    std::fprintf(stderr, "[p3fes-leaf] frustum verify MISMATCH native=%u/%d original=%u/%d pc=%08X\n", result, cond ? 1 : 0,
                                 getRegU32(&copy, 2), (copy.fcr31 & 0x800000u) != 0u ? 1 : 0, copy.pc);
                else if (!ok)
                    ++g_frustumBad;
                // continue with the original's result (identical when ok)
                *ctx = copy;
                return;
            }
            ++g_frustumNative;
            ++g_frustum[result];
            ctx->r[2] = _mm_set_epi64x(0, static_cast<int64_t>(result));
            ctx->fcr31 = cond ? (ctx->fcr31 | 0x800000u) : (ctx->fcr31 & ~0x800000u);
            ctx->pc = getRegU32(ctx, 31);
            // the original's loop back edges (32 cycles each); never enters the scheduler
            runtime->eeTryChargeCall(iterations > 1u ? (iterations - 1u) * 32u : 0u);
        }


        // ---- 0x461900 triangle scan of the ray-cast (RpCollision "ctdata": geometry without a collision tree) ---------------------
        //
        //   a0 geometry, a1 line {start xyz, end xyz}, a2 / a3 / t0 = callback arguments / callback (only used on a hit).
        //   For each of the geometry's triangles (u16 index triple at geometry+0x2C, 8 bytes each; count at +0x10; vertex array at
        //   *(geometry+0x5C)+0x14, 12 bytes per vertex) the guest code runs a one-sided ray / triangle test (determinant with
        //   epsilon 1e-8, barycentric limits +-1e-5 * determinant) and calls the callback on a hit. The native version runs the very
        //   same float operations (mula/madda/madd/msub = ACC chains of FPU_MUL_S / FPU_ADD_S / FPU_SUB_S, comparisons with the
        //   same operand order) and only answers when NO triangle is hit: then the original does nothing but return (v0 untouched,
        //   callee-saved registers restored, the stack words below sp are dead). On a hit, or when memory looks unsafe, the
        //   original runs from the start (the scan has no side effects).
        constexpr uint32_t kTriScan = 0x00461900u;
        GuestFunction g_triScanOriginal = nullptr;
        Mode g_collMode = Mode::Off;
        uint64_t g_triCalls = 0u, g_triNative = 0u, g_triHit = 0u, g_triDeclined = 0u, g_triTris = 0u, g_triVerified = 0u, g_triBad = 0u, g_triFastBad = 0u, g_triNeonOk = 0u, g_triNeonLine = 0u, g_triNeonIdx = 0u, g_triNeonData = 0u, g_triNeonCalls = 0u;

        inline uint32_t rd16(const uint8_t *rdram, uint32_t a) { uint16_t v; std::memcpy(&v, rdram + a, 2u); return v; }

        struct TriLine
        {
            float sx, sy, sz, f20, f21, f22; // start and (end - start)
        };

        // The guest's per-triangle test with the exact float operations (true = this triangle is hit).
        inline bool triHitExact(const uint8_t *rdram, uint32_t p0, uint32_t p1, uint32_t p2, const TriLine &L)
        {
            const float epsDet = std::bit_cast<float>(0x322BCC77u), epsBary = std::bit_cast<float>(0x3727C5ACu);
            const float f20 = L.f20, f21 = L.f21, f22 = L.f22;
            const float p0x = rdf(rdram, p0), p0y = rdf(rdram, p0 + 4u), p0z = rdf(rdram, p0 + 8u);
            const float p1x = rdf(rdram, p1), p1y = rdf(rdram, p1 + 4u), p1z = rdf(rdram, p1 + 8u);
            const float p2x = rdf(rdram, p2), p2y = rdf(rdram, p2 + 4u), p2z = rdf(rdram, p2 + 8u);
            const float f11 = FPU_SUB_S(p2x, p0x), f16 = FPU_SUB_S(p1z, p0z), f15 = FPU_SUB_S(p1y, p0y);
            const float f13 = FPU_SUB_S(p2z, p0z), f12 = FPU_SUB_S(p2y, p0y);
            float acc = FPU_MUL_S(f21, f13);
            const float f8 = FPU_SUB_S(acc, FPU_MUL_S(f22, f12));
            acc = FPU_MUL_S(f22, f11);
            const float f9 = FPU_SUB_S(acc, FPU_MUL_S(f20, f13));
            acc = FPU_MUL_S(f20, f12);
            const float f10 = FPU_SUB_S(acc, FPU_MUL_S(f21, f11));
            const float f14 = FPU_SUB_S(p1x, p0x);
            acc = FPU_MUL_S(f15, f9);
            acc = FPU_ADD_S(acc, FPU_MUL_S(f14, f8));
            const float det = FPU_ADD_S(acc, FPU_MUL_S(f16, f10));
            if (FPU_C_OLE_S(det, epsDet))
                return false;
            const float f18 = FPU_MUL_S(epsBary, FPU_NEG_S(det));
            const float f6 = FPU_SUB_S(L.sy, p0y), f4 = FPU_SUB_S(L.sx, p0x);
            acc = FPU_MUL_S(f6, f9);
            const float f1 = FPU_SUB_S(L.sz, p0z);
            acc = FPU_ADD_S(acc, FPU_MUL_S(f4, f8));
            const float f5 = FPU_ADD_S(acc, FPU_MUL_S(f1, f10));
            const float f17 = FPU_SUB_S(det, f18);
            if (FPU_C_OLT_S(f5, f18) || !FPU_C_OLE_S(f5, f17))
                return false;
            acc = FPU_MUL_S(f6, f16);
            const float f2 = FPU_SUB_S(acc, FPU_MUL_S(f1, f15));
            acc = FPU_MUL_S(f1, f14);
            const float f3 = FPU_SUB_S(acc, FPU_MUL_S(f4, f16));
            acc = FPU_MUL_S(f4, f15);
            const float f4b = FPU_SUB_S(acc, FPU_MUL_S(f6, f14));
            acc = FPU_MUL_S(f21, f3);
            acc = FPU_ADD_S(acc, FPU_MUL_S(f20, f2));
            const float f1b = FPU_ADD_S(acc, FPU_MUL_S(f22, f4b));
            if (FPU_C_OLT_S(f1b, f18) || !FPU_C_OLE_S(FPU_ADD_S(f5, f1b), f17))
                return false;
            acc = FPU_MUL_S(f12, f3);
            acc = FPU_ADD_S(acc, FPU_MUL_S(f11, f2));
            const float f23 = FPU_ADD_S(acc, FPU_MUL_S(f13, f4b));
            return !(FPU_C_OLT_S(f23, f18) || !FPU_C_OLE_S(f23, f17));
        }

        // 1 = a triangle is hit (the original must run), 0 = no hit, -1 = memory not trusted. Exact: every float operation
        // through the PS2 FPU helpers.
        int triScanExact(const uint8_t *rdram, uint32_t verts, uint32_t triPtr, int32_t n, const TriLine &L, uint32_t &scanned)
        {
            uint32_t tp = triPtr;
            for (int32_t i = 0; i < n; ++i, tp += 8u)
            {
                const uint32_t p0 = verts + rd16(rdram, tp) * 12u, p1 = verts + rd16(rdram, tp + 2u) * 12u, p2 = verts + rd16(rdram, tp + 4u) * 12u;
                if (triHitExact(rdram, p0, p1, p2, L))
                {
                    scanned = static_cast<uint32_t>(i);
                    return 1;
                }
            }
            scanned = static_cast<uint32_t>(n);
            return 0;
        }

#if defined(__ARM_NEON)
        // ---- NEON path: four triangles per step -------------------------------------------------------------------------------
        //   Plain IEEE single operations (no fused multiply-add, flush-to-zero on ARMv7 NEON) give the same numbers as the PS2
        //   FPU helpers as long as no operand or result is denormal or beyond float range: the helpers treat a denormal as 0 and
        //   the NEON unit does the same, there is no NaN / Inf on the PS2 side and nothing here gets near 2^128. A call takes
        //   this path only when the line and every vertex of the geometry are zero or between 2^-16 and 2^24 in magnitude
        //   (checked after the scan; failing it repeats the scan with the exact helpers). A lane that passes all tests in
        //   NEON is re-tested with the exact helpers, so a NEON "no hit" is the only decision that is not re-checked: the
        //   decision thresholds (|det| > 1e-8 scale, bands of 1e-5 * det) are many orders above the denormal range.
#if defined(__clang__)
#pragma clang fp contract(off)
#endif
        inline bool ordinaryBits(uint32_t bits)
        {
            bits &= 0x7FFFFFFFu;
            return bits == 0u || (bits - 0x27800000u) <= (0x4B800000u - 0x27800000u);
        }
        inline bool ordinaryF(float v) { uint32_t b; std::memcpy(&b, &v, 4u); return ordinaryBits(b); }

        // true when all `count` floats at `base` are ordinary
        inline bool allOrdinary(const uint8_t *rdram, uint32_t base, uint32_t count)
        {
            uint32x4_t bad = vdupq_n_u32(0u);
            const uint32x4_t absMask = vdupq_n_u32(0x7FFFFFFFu), low = vdupq_n_u32(0x27800000u), span = vdupq_n_u32(0x4B800000u - 0x27800000u);
            uint32_t i = 0u;
            for (; i + 4u <= count; i += 4u)
            {
                uint32x4_t b;
                std::memcpy(&b, rdram + base + i * 4u, 16u);
                b = vandq_u32(b, absMask);
                const uint32x4_t ok = vorrq_u32(vceqq_u32(b, vdupq_n_u32(0u)), vcleq_u32(vsubq_u32(b, low), span));
                bad = vorrq_u32(bad, vmvnq_u32(ok));
            }
            uint32_t any = vgetq_lane_u32(bad, 0) | vgetq_lane_u32(bad, 1) | vgetq_lane_u32(bad, 2) | vgetq_lane_u32(bad, 3);
            for (; i < count; ++i)
                any |= ordinaryBits(rd32(rdram, base + i * 4u)) ? 0u : 1u;
            return any == 0u;
        }

        inline uint32_t vmaxv_u16_compat(uint16x4_t v)
        {
            const uint16x4_t m = vpmax_u16(v, v);
            const uint16x4_t m2 = vpmax_u16(m, m);
            return vget_lane_u16(m2, 0);
        }

        // Comparisons through the sign bit of a difference (GCC for ARMv7 turns the NEON compare intrinsics into scalar code):
        // sign(a - b) < 0 is exactly a < b here, because a - b is never a flushed tiny value or a signed zero in these tests (the
        // right-hand side of every comparison is the epsilon 1e-8 scale constant or +-1e-5 * det with det > 1e-8; equal operands give +0).
        inline int32x4_t negMask(float32x4_t a, float32x4_t b) { return vshrq_n_s32(vreinterpretq_s32_f32(vsubq_f32(a, b)), 31); } // all ones where a < b

#define COLL_LANE(k)                                                                                                         \
    {                                                                                                                         \
        const uint32_t tpk = triPtr + (g * 4u + (k)) * 8u;                                                                    \
        const uint32_t i0 = rd16(rdram, tpk), i1 = rd16(rdram, tpk + 2u), i2 = rd16(rdram, tpk + 4u);                         \
        const float *a = reinterpret_cast<const float *>(rdram + verts + i0 * 12u);                                           \
        const float *b = reinterpret_cast<const float *>(rdram + verts + i1 * 12u);                                           \
        const float *c = reinterpret_cast<const float *>(rdram + verts + i2 * 12u);                                           \
        p0x = vld1q_lane_f32(a, p0x, k); p0y = vld1q_lane_f32(a + 1, p0y, k); p0z = vld1q_lane_f32(a + 2, p0z, k);           \
        p1x = vld1q_lane_f32(b, p1x, k); p1y = vld1q_lane_f32(b + 1, p1y, k); p1z = vld1q_lane_f32(b + 2, p1z, k);           \
        p2x = vld1q_lane_f32(c, p2x, k); p2y = vld1q_lane_f32(c + 1, p2y, k); p2z = vld1q_lane_f32(c + 2, p2z, k);           \
    }

        // result as triScanExact; `trusted` is false when the data left the range the NEON path is valid for
        int triScanNeon(const uint8_t *rdram, uint32_t verts, uint32_t numVerts, uint32_t triPtr, int32_t n, const TriLine &L, uint32_t &scanned, bool &trusted)
        {
            trusted = false;
            const float32x4_t F20 = vdupq_n_f32(L.f20), F21 = vdupq_n_f32(L.f21), F22 = vdupq_n_f32(L.f22);
            const float32x4_t SX = vdupq_n_f32(L.sx), SY = vdupq_n_f32(L.sy), SZ = vdupq_n_f32(L.sz);
            const uint16x4_t idxMask = vcreate_u16(0x0000FFFFFFFFFFFFull); // lanes 0..2 are vertex indices, lane 3 the material
            uint16x4_t maxIdxV = vdup_n_u16(0);
            const uint32_t groups = static_cast<uint32_t>(n) / 4u;
            for (uint32_t g = 0u; g < groups; ++g)
            {
                float32x4_t p0x, p0y, p0z, p1x, p1y, p1z, p2x, p2y, p2z;
                p0x = p0y = p0z = p1x = p1y = p1z = p2x = p2y = p2z = F20;
                COLL_LANE(0) COLL_LANE(1) COLL_LANE(2) COLL_LANE(3)
                {
                    const uint8_t *t = rdram + triPtr + g * 32u;
                    maxIdxV = vmax_u16(maxIdxV, vand_u16(vld1_u16(reinterpret_cast<const uint16_t *>(t)), idxMask));
                    maxIdxV = vmax_u16(maxIdxV, vand_u16(vld1_u16(reinterpret_cast<const uint16_t *>(t + 8)), idxMask));
                    maxIdxV = vmax_u16(maxIdxV, vand_u16(vld1_u16(reinterpret_cast<const uint16_t *>(t + 16)), idxMask));
                    maxIdxV = vmax_u16(maxIdxV, vand_u16(vld1_u16(reinterpret_cast<const uint16_t *>(t + 24)), idxMask));
                }
                const float32x4_t f11 = vsubq_f32(p2x, p0x), f16 = vsubq_f32(p1z, p0z), f15 = vsubq_f32(p1y, p0y);
                const float32x4_t f13 = vsubq_f32(p2z, p0z), f12 = vsubq_f32(p2y, p0y), f14 = vsubq_f32(p1x, p0x);
                const float32x4_t f8 = vsubq_f32(vmulq_f32(F21, f13), vmulq_f32(F22, f12));
                const float32x4_t f9 = vsubq_f32(vmulq_f32(F22, f11), vmulq_f32(F20, f13));
                const float32x4_t f10 = vsubq_f32(vmulq_f32(F20, f12), vmulq_f32(F21, f11));
                const float32x4_t det = vaddq_f32(vaddq_f32(vmulq_f32(f15, f9), vmulq_f32(f14, f8)), vmulq_f32(f16, f10));
                const int32x4_t detOk = negMask(vdupq_n_f32(std::bit_cast<float>(0x322BCC77u)), det); // det > epsilon
                const float32x4_t f18 = vmulq_f32(vdupq_n_f32(std::bit_cast<float>(0x3727C5ACu)), vnegq_f32(det));
                const float32x4_t f6 = vsubq_f32(SY, p0y), f4 = vsubq_f32(SX, p0x), f1 = vsubq_f32(SZ, p0z);
                const float32x4_t f5 = vaddq_f32(vaddq_f32(vmulq_f32(f6, f9), vmulq_f32(f4, f8)), vmulq_f32(f1, f10));
                const float32x4_t f17 = vsubq_f32(det, f18);
                int32x4_t fail = vorrq_s32(negMask(f5, f18), negMask(f17, f5));
                const float32x4_t f2 = vsubq_f32(vmulq_f32(f6, f16), vmulq_f32(f1, f15));
                const float32x4_t f3 = vsubq_f32(vmulq_f32(f1, f14), vmulq_f32(f4, f16));
                const float32x4_t f4b = vsubq_f32(vmulq_f32(f4, f15), vmulq_f32(f6, f14));
                const float32x4_t f1b = vaddq_f32(vaddq_f32(vmulq_f32(F21, f3), vmulq_f32(F20, f2)), vmulq_f32(F22, f4b));
                fail = vorrq_s32(fail, vorrq_s32(negMask(f1b, f18), negMask(f17, vaddq_f32(f5, f1b))));
                const float32x4_t f23 = vaddq_f32(vaddq_f32(vmulq_f32(f12, f3), vmulq_f32(f11, f2)), vmulq_f32(f13, f4b));
                fail = vorrq_s32(fail, vorrq_s32(negMask(f23, f18), negMask(f17, f23)));
                const int32x4_t hit = vbicq_s32(detOk, fail); // detOk and not fail
                const int32x2_t any2 = vorr_s32(vget_low_s32(hit), vget_high_s32(hit));
                if (__builtin_expect((vget_lane_s32(any2, 0) | vget_lane_s32(any2, 1)) != 0, 0))
                {
                    for (uint32_t k = 0u; k < 4u; ++k)
                    {
                        const uint32_t tpk = triPtr + (g * 4u + k) * 8u;
                        const uint32_t i0 = rd16(rdram, tpk), i1 = rd16(rdram, tpk + 2u), i2 = rd16(rdram, tpk + 4u);
                        if (triHitExact(rdram, verts + i0 * 12u, verts + i1 * 12u, verts + i2 * 12u, L))
                        {
                            scanned = g * 4u + k;
                            trusted = true; // a hit is always re-decided by the exact helper above
                            return 1;
                        }
                    }
                }
            }
            uint32_t maxIdx = vmaxv_u16_compat(maxIdxV);
            for (uint32_t i = groups * 4u; i < static_cast<uint32_t>(n); ++i)
            {
                const uint32_t tpk = triPtr + i * 8u;
                const uint32_t i0 = rd16(rdram, tpk), i1 = rd16(rdram, tpk + 2u), i2 = rd16(rdram, tpk + 4u);
                maxIdx = std::max(maxIdx, std::max(i0, std::max(i1, i2)));
                if (triHitExact(rdram, verts + i0 * 12u, verts + i1 * 12u, verts + i2 * 12u, L))
                {
                    scanned = i;
                    trusted = true;
                    return 1;
                }
            }
            scanned = static_cast<uint32_t>(n);
            // the no-hit answer holds only for ordinary data
            if (maxIdx >= numVerts)
                ++g_triNeonIdx;
            else if (!allOrdinary(rdram, verts, numVerts * 3u))
                ++g_triNeonData;
            else
                trusted = true;
            g_triNeonOk += trusted ? 1u : 0u;
            return 0;
        }
#undef COLL_LANE
#endif

        // 1 = a triangle is hit (the original must run), 0 = no hit, -1 = memory not trusted
        int triScanNative(const uint8_t *rdram, uint32_t geom, uint32_t line, uint32_t &scanned, bool exactOnly = false)
        {
            if (!inRam(geom, 0x60u) || !inRam(line, 24u))
                return -1;
            const uint32_t morph = rd32(rdram, geom + 0x5Cu);
            if (!inRam(morph, 0x18u))
                return -1;
            const uint32_t verts = rd32(rdram, morph + 0x14u);
            const uint32_t triPtr = rd32(rdram, geom + 0x2Cu);
            const int32_t n = static_cast<int32_t>(rd32(rdram, geom + 0x10u));
            const uint32_t numVerts = rd32(rdram, geom + 0x14u);
            scanned = 0u;
            if (n <= 0)
                return 0;
            if (n > 0x10000 || !inRam(triPtr, static_cast<uint32_t>(n) * 8u) || verts < 0x100u || static_cast<uint64_t>(verts) + 65536ull * 12ull + 16ull > PS2_RAM_SIZE)
                return -1;
            TriLine L;
            L.sx = rdf(rdram, line);
            L.sy = rdf(rdram, line + 4u);
            L.sz = rdf(rdram, line + 8u);
            L.f20 = FPU_SUB_S(rdf(rdram, line + 0xCu), L.sx);
            L.f21 = FPU_SUB_S(rdf(rdram, line + 0x10u), L.sy);
            L.f22 = FPU_SUB_S(rdf(rdram, line + 0x14u), L.sz);
#if defined(__ARM_NEON)
            if (!exactOnly && !(numVerts != 0u && numVerts <= 0x10000u))
                ++g_triNeonLine;
            if (!exactOnly && numVerts != 0u && numVerts <= 0x10000u && ordinaryF(L.sx) && ordinaryF(L.sy) && ordinaryF(L.sz) && ordinaryF(L.f20) && ordinaryF(L.f21) &&
                ordinaryF(L.f22) && ordinaryF(rdf(rdram, line + 0xCu)) && ordinaryF(rdf(rdram, line + 0x10u)) && ordinaryF(rdf(rdram, line + 0x14u)))
            {
                bool trusted = false;
                ++g_triNeonCalls;
                const int r = triScanNeon(rdram, verts, numVerts, triPtr, n, L, scanned, trusted);
                if (trusted)
                    return r;
            }
#endif
            return triScanExact(rdram, verts, triPtr, n, L, scanned);
        }

        // P3FES_COLL_FUZZ=n: n random geometry / line pairs on a private buffer, NEON fast path against the exact helpers
        void triScanFuzz(uint32_t cases)
        {
            std::vector<uint8_t> mem(1u << 20, 0u);
            uint64_t x = 0x9E3779B97F4A7C15ull;
            auto rnd = [&]() { x ^= x << 13; x ^= x >> 7; x ^= x << 17; return static_cast<uint32_t>(x >> 11); };
            auto rf = [&](float lo, float hi) { return lo + (hi - lo) * (static_cast<float>(rnd() & 0xFFFFFF) / 16777216.0f); };
            auto wr32 = [&](uint32_t a, uint32_t v) { std::memcpy(mem.data() + a, &v, 4u); };
            auto wrf = [&](uint32_t a, float v) { std::memcpy(mem.data() + a, &v, 4u); };
            uint64_t hits = 0u, mismatch = 0u, declined = 0u, trustedNeon = 0u;
            for (uint32_t c = 0u; c < cases; ++c)
            {
                const uint32_t geom = 0x1000u, morph = 0x1100u, verts = 0x2000u, tris = 0x40000u, line = 0x1200u;
                const uint32_t nv = 3u + rnd() % 60u, nt = 1u + rnd() % 70u;
                const float scale = (rnd() & 7u) == 0u ? 1e-3f : ((rnd() & 3u) == 0u ? 1e4f : (rnd() & 1u ? 1.0f : 100.0f));
                const bool flat = (rnd() & 3u) == 0u, grid = (rnd() & 3u) == 0u, noise = (rnd() % 50u) == 0u;
                wr32(geom + 0x5Cu, morph); wr32(morph + 0x14u, verts); wr32(geom + 0x2Cu, tris); wr32(geom + 0x10u, nt); wr32(geom + 0x14u, nv);
                for (uint32_t v = 0u; v < nv; ++v)
                {
                    float px = rf(-1.0f, 1.0f) * scale, py = flat ? 0.0f : rf(-1.0f, 1.0f) * scale, pz = rf(-1.0f, 1.0f) * scale;
                    if (grid) { px = std::floor(px * 4.0f) / 4.0f; pz = std::floor(pz * 4.0f) / 4.0f; }
                    if (noise && v == 1u) px = std::bit_cast<float>(0x00000100u); // a denormal vertex coordinate
                    wrf(verts + v * 12u, px); wrf(verts + v * 12u + 4u, py); wrf(verts + v * 12u + 8u, pz);
                }
                for (uint32_t t = 0u; t < nt; ++t)
                {
                    uint16_t idx[4] = {static_cast<uint16_t>(rnd() % nv), static_cast<uint16_t>(rnd() % nv), static_cast<uint16_t>(rnd() % nv), 0};
                    std::memcpy(mem.data() + tris + t * 8u, idx, 8u);
                }
                const bool vertical = (rnd() & 1u) != 0u;
                float s3[3] = {rf(-1.0f, 1.0f) * scale, rf(-1.0f, 1.0f) * scale, rf(-1.0f, 1.0f) * scale};
                float e3[3] = {vertical ? s3[0] : rf(-1.0f, 1.0f) * scale, vertical ? s3[1] - 2.0f * scale : rf(-1.0f, 1.0f) * scale, vertical ? s3[2] : rf(-1.0f, 1.0f) * scale};
                if ((rnd() & 15u) == 0u) { e3[1] = s3[1]; }
                if ((rnd() % 3u) == 0u)
                {
                    // a line through a point at the border of a triangle (u, v, u + v at 0 / 1 +- a few 1e-6)
                    float a[3][3];
                    uint16_t idx[4];
                    std::memcpy(idx, mem.data() + tris + (rnd() % nt) * 8u, 8u);
                    for (int v = 0; v < 3; ++v)
                        for (int k = 0; k < 3; ++k)
                            std::memcpy(&a[v][k], mem.data() + verts + idx[v] * 12u + 4u * k, 4u);
                    const float edges[6] = {0.0f, 1.0f, 0.5f, 0.25f, 0.999999f, 1.000001f};
                    float u = edges[rnd() % 6u], w = rnd() % 2u ? 1.0f - u : edges[rnd() % 6u];
                    u += (static_cast<float>(rnd() % 7u) - 3.0f) * 1e-6f;
                    w += (static_cast<float>(rnd() % 7u) - 3.0f) * 1e-6f;
                    float tgt[3], nrm[3];
                    for (int k = 0; k < 3; ++k)
                        tgt[k] = a[0][k] + u * (a[1][k] - a[0][k]) + w * (a[2][k] - a[0][k]);
                    const float e1[3] = {a[1][0] - a[0][0], a[1][1] - a[0][1], a[1][2] - a[0][2]}, e2[3] = {a[2][0] - a[0][0], a[2][1] - a[0][1], a[2][2] - a[0][2]};
                    nrm[0] = e1[1] * e2[2] - e1[2] * e2[1]; nrm[1] = e1[2] * e2[0] - e1[0] * e2[2]; nrm[2] = e1[0] * e2[1] - e1[1] * e2[0];
                    const float len = std::sqrt(nrm[0] * nrm[0] + nrm[1] * nrm[1] + nrm[2] * nrm[2]);
                    if (len > 0.0f)
                    {
                        const float h = (0.01f + (rnd() % 100u) * 0.01f) * scale * (rnd() & 1u ? 1.0f : -1.0f);
                        for (int k = 0; k < 3; ++k) { s3[k] = tgt[k] + nrm[k] / len * h; e3[k] = tgt[k] - nrm[k] / len * h * (rnd() % 4u == 0u ? 0.5f : 1.0f); }
                    }
                }
                for (int k = 0; k < 3; ++k) { wrf(line + 4u * k, s3[k]); wrf(line + 12u + 4u * k, e3[k]); }
                uint32_t sa = 0u, sb = 0u;
                const int fast = triScanNative(mem.data(), geom, line, sa);
                const int exact = triScanNative(mem.data(), geom, line, sb, true);
                if (fast < 0 || exact < 0) { ++declined; continue; }
                hits += exact == 1 ? 1u : 0u;
                if (fast != exact)
                {
                    if (mismatch++ < 8u)
                        std::fprintf(stderr, "[p3fes-coll] FUZZ MISMATCH case %u: fast=%d exact=%d scale=%g tris=%u\n", c, fast, exact, scale, nt);
                }
                else
                    ++trustedNeon;
            }
            std::fprintf(stderr, "[p3fes-coll] fuzz %u cases: hit %llu, agree %llu, mismatch %llu, declined %llu\n", cases, (unsigned long long)hits, (unsigned long long)trustedNeon,
                         (unsigned long long)mismatch, (unsigned long long)declined);
        }

        void triScanHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            ++g_triCalls;
            if (ctx->pc != kTriScan)
            {
                g_triScanOriginal(rdram, ctx, runtime);
                return;
            }
            uint32_t scanned = 0u;
            const int res = triScanNative(rdram, getRegU32(ctx, 4), getRegU32(ctx, 5), scanned);
            if (g_collMode == Mode::Verify)
            {
                // the fast path against the exact helpers on every call
                uint32_t scannedExact = 0u;
                const int exact = triScanNative(rdram, getRegU32(ctx, 4), getRegU32(ctx, 5), scannedExact, true);
                if (exact != res && res >= 0 && exact >= 0 && g_triFastBad++ < 8u)
                    std::fprintf(stderr, "[p3fes-coll] tri-scan fast/exact MISMATCH fast=%d exact=%d (first hit %u / %u)\n", res, exact, scanned, scannedExact);
                else if (exact != res && res >= 0 && exact >= 0)
                    ++g_triFastBad;
            }
            if (res != 0)
            {
                if (res < 0)
                    ++g_triDeclined;
                else
                    ++g_triHit;
                if (res > 0 && g_collMode == Mode::Verify && (g_triCalls % g_verifyEvery) == 0u)
                {
                    // a hit: the original must really reach its callback (its frame words 0xC0..0xEC change)
                    const uint32_t frame = getRegU32(ctx, 29) - 0xF0u;
                    uint32_t before[12];
                    std::memcpy(before, rdram + frame + 0xC0u, sizeof before);
                    R5900Context copy = *ctx;
                    const uint32_t ra = getRegU32(ctx, 31);
                    g_triScanOriginal(rdram, &copy, runtime);
                    for (uint32_t resume = 0u; resume < 1000u && copy.pc != ra && copy.pc != 0u && runtime->hasFunction(copy.pc); ++resume)
                        runtime->lookupFunction(copy.pc)(rdram, &copy, runtime);
                    ++g_triVerified;
                    if (std::memcmp(before, rdram + frame + 0xC0u, sizeof before) == 0 && g_triBad++ < 8u)
                        std::fprintf(stderr, "[p3fes-coll] tri-scan verify MISMATCH: native saw a hit, the original did not reach the callback (pc=%08X)\n", copy.pc);
                    *ctx = copy;
                    return;
                }
                g_triScanOriginal(rdram, ctx, runtime);
                return;
            }
            if (g_collMode == Mode::Verify && (g_triCalls % g_verifyEvery) == 0u)
            {
                const uint32_t frame = getRegU32(ctx, 29) - 0xF0u;
                uint32_t before[12];
                std::memcpy(before, rdram + frame + 0xC0u, sizeof before);
                R5900Context copy = *ctx;
                const uint32_t ra = getRegU32(ctx, 31);
                g_triScanOriginal(rdram, &copy, runtime);
                for (uint32_t resume = 0u; resume < 1000u && copy.pc != ra && copy.pc != 0u && runtime->hasFunction(copy.pc); ++resume)
                    runtime->lookupFunction(copy.pc)(rdram, &copy, runtime);
                ++g_triVerified;
                bool ok = copy.pc == ra && GPR_U64(&copy, 2) == GPR_U64(ctx, 2) && std::memcmp(before, rdram + frame + 0xC0u, sizeof before) == 0;
                for (int reg : {16, 17, 18, 19, 20, 21, 22, 23, 28, 29, 30, 31})
                    ok = ok && GPR_U64(&copy, reg) == GPR_U64(ctx, reg);
                for (int f = 20; f < 24; ++f)
                    ok = ok && std::memcmp(&copy.f[f], &ctx->f[f], sizeof(float)) == 0;
                if (!ok && g_triBad++ < 8u)
                    std::fprintf(stderr, "[p3fes-coll] tri-scan verify MISMATCH: native saw no hit (tris %u), original pc=%08X v0=%llx/%llx\n", scanned, copy.pc,
                                 (unsigned long long)GPR_U64(&copy, 2), (unsigned long long)GPR_U64(ctx, 2));
                else if (!ok)
                    ++g_triBad;
                *ctx = copy;
                return;
            }
            ++g_triNative;
            g_triTris += scanned;
            // the original's loop back edges (32 cycles per triangle) without entering the scheduler
            runtime->eeTryChargeCall(scanned > 1u ? (scanned - 1u) * 32u : 0u);
            ctx->pc = getRegU32(ctx, 31);
        }

        // ---- P3FES_NATIVE_COLL=log: inclusive / exclusive instruction counters of a list of guest functions (measurement) -----------
        //   P3FES_COLL_LIST=addr,addr,...  (hex, at most 40; default: the field ray-cast chain). Game-thread PMU instructions on the
        //   Vita (PS2X_VITA_PMU=1), nanoseconds elsewhere. Printed with the 5 s resource line as [p3fes-coll] <addr> calls/s
        //   incl/s excl/s per window (calls and instructions per game frame are derived by the reader).
        constexpr int kCollMax = 40;
        uint32_t g_collAddr[kCollMax] = {};
        int g_collN = 0;
        GuestFunction g_collOrig[kCollMax] = {};
        uint64_t g_collCalls[kCollMax] = {}, g_collIncl[kCollMax] = {}, g_collExcl[kCollMax] = {};
        uint64_t g_collType[8] = {};
        uint64_t g_collTris = 0u;
        uint64_t g_collChild[64] = {};
        int g_collDepth = 0;
        uint32_t g_collStampCost = 0u;
        template <int I>
        void collLogHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (ctx->pc != g_collAddr[I])
            {
                g_collOrig[I](rdram, ctx, runtime);
                return;
            }
            const uint32_t ra = getRegU32(ctx, 31);
            if (g_collAddr[I] == 0x464120u)
                ++g_collType[rd32(rdram, getRegU32(ctx, 5) + 0x18u) & 7u];
            if (g_collAddr[I] == 0x461900u)
                g_collTris += rd32(rdram, getRegU32(ctx, 4) + 0x10u);
            const int depth = g_collDepth < 62 ? g_collDepth : 62;
            g_collChild[depth + 1] = 0u;
            ++g_collDepth;
            struct Restore { int v; ~Restore() { g_collDepth = v; } } restore{depth};
            const uint32_t t0 = p3fes_native_fnprof::instrStamp();
            g_collOrig[I](rdram, ctx, runtime);
            const uint32_t t1 = p3fes_native_fnprof::instrStamp();
            if (ctx->pc != ra)
                return;
            uint64_t incl = static_cast<uint32_t>(t1 - t0);
            incl = incl > g_collStampCost ? incl - g_collStampCost : 0u;
            const uint64_t child = g_collChild[depth + 1];
            ++g_collCalls[I];
            g_collIncl[I] += incl;
            g_collExcl[I] += incl > child ? incl - child : 0u;
            g_collChild[depth] += incl;
        }
        template <int... Is>
        void installCollLog(PS2Runtime &runtime, std::integer_sequence<int, Is...>)
        {
            const GuestFunction hooks[kCollMax] = {&collLogHook<Is>...};
            for (int i = 0; i < g_collN; ++i)
            {
                if (!runtime.hasFunction(g_collAddr[i]))
                    continue;
                g_collOrig[i] = runtime.lookupFunction(g_collAddr[i]);
                runtime.replaceFunction(g_collAddr[i], hooks[i]);
            }
        }
        bool g_collLog = false;

        bool installOne(PS2Runtime &runtime, uint32_t address, GuestFunction hookFn, GuestFunction &original)
        {
            if (!runtime.hasFunction(address))
                return false;
            GuestFunction current = runtime.lookupFunction(address);
            if (!current || current == hookFn)
                return false;
            original = current;
            return runtime.replaceFunction(address, hookFn);
        }

        Mode modeOf(const char *name)
        {
            const char *v = std::getenv(name);
            if (!v || !*v || (v[0] == '0' && !v[1]))
                return Mode::Off;
            return std::strcmp(v, "verify") == 0 ? Mode::Verify : Mode::On;
        }
    }

    bool install(PS2Runtime &runtime)
    {
        if (const char *e = std::getenv("P3FES_CUT_LEAF_VERIFY_EVERY"); e && *e)
            g_verifyEvery = static_cast<uint32_t>(std::max(1, std::atoi(e)));
        bool any = false;
        g_frustumMode = modeOf("P3FES_CUT_FRUSTUM");
        if (g_frustumMode != Mode::Off)
        {
            const bool ok = installOne(runtime, kFrustum, &frustumHook, g_frustumOriginal);
            std::fprintf(stderr, "[p3fes-native] leaf frustum-test hook=%u mode=%s\n", ok ? 1u : 0u, g_frustumMode == Mode::Verify ? "verify" : "on");
            any = any || ok;
        }
        if (const char *fz = std::getenv("P3FES_COLL_FUZZ"); fz && *fz)
            triScanFuzz(static_cast<uint32_t>(std::atoi(fz)));
        {
            // default ON (verified on the Mac in the entranceway, the lounge and a corridor: see p3fes_native_leaf.h)
            const char *c = std::getenv("P3FES_NATIVE_COLL");
            g_collMode = (!c || !*c) ? Mode::On : modeOf("P3FES_NATIVE_COLL");
        }
        const char *collLogEnv = std::getenv("P3FES_COLL_LOG");
        if (const char *c = std::getenv("P3FES_NATIVE_COLL"); c && std::strcmp(c, "log") == 0)
            g_collMode = Mode::Off, collLogEnv = "1";
        if (g_collMode != Mode::Off)
        {
            const bool ok = installOne(runtime, kTriScan, &triScanHook, g_triScanOriginal);
            std::fprintf(stderr, "[p3fes-native] leaf coll triangle scan hook=%u mode=%s\n", ok ? 1u : 0u, g_collMode == Mode::Verify ? "verify" : "on");
            any = any || ok;
        }
        if (collLogEnv && *collLogEnv == '1')
        {
            g_collLog = true;
            std::string list = "1AD050,1ACFC0,464120,461EA0,461900,463490,463F20,4912B0,1C0D70,4C9DF0,4CB2F0,4C32A0,4C6C20,321CE0,32AF30,33C1A0,325500,34DC00,321360,19D780,19DE40,19E330,193EC0,194100";
            if (const char *l = std::getenv("P3FES_COLL_LIST"); l && *l)
                list = l;
            list += ",";
            for (size_t pos = 0; pos < list.size() && g_collN < kCollMax;)
            {
                size_t comma = list.find(',', pos);
                const std::string item = list.substr(pos, comma - pos);
                pos = comma + 1u;
                if (!item.empty())
                    g_collAddr[g_collN++] = static_cast<uint32_t>(std::strtoul(item.c_str(), nullptr, 16));
            }
            uint64_t sc = 0u;
            for (int i = 0; i < 100; ++i)
            {
                const uint32_t a0 = p3fes_native_fnprof::instrStamp(), a1 = p3fes_native_fnprof::instrStamp();
                sc += static_cast<uint32_t>(a1 - a0);
            }
            g_collStampCost = static_cast<uint32_t>(sc / 100u);
            installCollLog(runtime, std::make_integer_sequence<int, kCollMax>{});
            std::fprintf(stderr, "[p3fes-native] leaf coll-log: %d functions, stamp cost %u\n", g_collN, g_collStampCost);
            any = true;
        }
        return any;
    }

    void logCounters()
    {
        if (g_collMode != Mode::Off)
            std::fprintf(stderr, "[p3fes-coll] tri-scan calls=%llu native=%llu (tris %llu) hit-declined=%llu unsafe-declined=%llu | verify checked=%llu bad=%llu fast-vs-exact bad=%llu | neon calls=%llu ok=%llu bad-index=%llu non-ordinary=%llu bad-count=%llu\n", (unsigned long long)g_triCalls,
                         (unsigned long long)g_triNative, (unsigned long long)g_triTris, (unsigned long long)g_triHit, (unsigned long long)g_triDeclined, (unsigned long long)g_triVerified,
                         (unsigned long long)g_triBad, (unsigned long long)g_triFastBad, (unsigned long long)g_triNeonCalls, (unsigned long long)g_triNeonOk, (unsigned long long)g_triNeonIdx, (unsigned long long)g_triNeonData, (unsigned long long)g_triNeonLine);
        if (g_collLog)
        {
            static uint64_t last[kCollMax] = {}, lastIn[kCollMax] = {}, lastEx[kCollMax] = {};
            for (int i = 0; i < g_collN; ++i)
            {
                std::fprintf(stderr, "[p3fes-coll] %06X calls=%llu incl=%llu excl=%llu (window; total calls %llu)\n", g_collAddr[i], (unsigned long long)(g_collCalls[i] - last[i]),
                             (unsigned long long)(g_collIncl[i] - lastIn[i]), (unsigned long long)(g_collExcl[i] - lastEx[i]), (unsigned long long)g_collCalls[i]);
                last[i] = g_collCalls[i];
                lastIn[i] = g_collIncl[i];
                lastEx[i] = g_collExcl[i];
            }
            std::fprintf(stderr, "[p3fes-coll] 464120 by intersection type: 1=%llu 3=%llu 4=%llu 5=%llu other=%llu tris(461900)=%llu\n", (unsigned long long)g_collType[1], (unsigned long long)g_collType[3],
                         (unsigned long long)g_collType[4], (unsigned long long)g_collType[5], (unsigned long long)(g_collType[0] + g_collType[2] + g_collType[6] + g_collType[7]), (unsigned long long)g_collTris);
        }
        if (g_frustumMode != Mode::Off)
            std::fprintf(stderr, "[p3fes-leaf] frustum calls=%llu native=%llu declined=%llu results 0/1/2=%llu/%llu/%llu | verify checked=%llu bad=%llu\n",
                         static_cast<unsigned long long>(g_frustumCalls), static_cast<unsigned long long>(g_frustumNative),
                         static_cast<unsigned long long>(g_frustumDeclined), static_cast<unsigned long long>(g_frustum[0]),
                         static_cast<unsigned long long>(g_frustum[1]), static_cast<unsigned long long>(g_frustum[2]),
                         static_cast<unsigned long long>(g_frustumVerified), static_cast<unsigned long long>(g_frustumBad));
    }
}
