#pragma once
// What the code written by p3fes/scripts/opt/p3fes_opt.py is made of. There the console's registers are C variables
// and the context only carries what crosses a function: R low word, H high word, Q upper half of a general register,
// F float register, V VU0 register. Generated functions take the context alone; the RAM block and the runtime are in
// g_opt. Arithmetic, memory windows and cycle charges are those of the ordinary generator (ps2_runtime_macros.h).
#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"
#include <algorithm>

// ps2core's helpers for 128-bit integers, division and vectors, with its own context type out of the way.
#define GAME_PREFIX "P3FES_"
#define Ctx OptUnusedCtx
#include "rt_opt.h"
#undef Ctx
#undef MEM_PTR // everything goes through OPT_LD and the rest

#if defined(__GNUC__) && !defined(__clang__)
#define OPT_COLD __attribute__((noinline, cold))
#else
#define OPT_COLD __attribute__((noinline))
#endif
#define OPT_INLINE static inline __attribute__((always_inline))

struct OptGlobals
{
    uint8_t *mem;
    PS2Runtime *runtime;
};
extern OptGlobals g_opt;

typedef uint32_t __attribute__((may_alias)) opt_u32a;
typedef uint64_t __attribute__((may_alias)) opt_u64a;
#define OPT_G32(r_, k) (reinterpret_cast<opt_u32a *>(&c->r[r_])[k])
#define OPT_G64(r_) (reinterpret_cast<opt_u64a *>(&c->r[r_])[1])
#define OPT_HILO(name, k) (reinterpret_cast<opt_u32a *>(&c->name)[k])

// ---- cycles: 8 for a function, 32 for a turn of a loop, where the guest thread may be parked
#define OPT_ENTER()                              \
    [[maybe_unused]] u8 *const mem_ = g_opt.mem; \
    PS2Runtime *const rt_ = g_opt.runtime;       \
    rt_->eeChargeCall()
#define rt_spin(c) rt_->eeCheckpoint()

// ---- memory. OPT_LD/OPT_ST: surely main memory. OPT_GLD/OPT_GST: the address may be anything; the ordinary window is
// tested here, the mirrors of main memory and all the rest out of line.
template <typename T>
OPT_INLINE T opt_host_load(const u8 *p)
{
    typedef T __attribute__((may_alias)) A;
    return *reinterpret_cast<const A *>(p);
}
template <>
inline __attribute__((always_inline)) vq4 opt_host_load<vq4>(const u8 *p) { return vq_load(p); }
template <typename T>
OPT_INLINE void opt_host_store(u8 *p, T v)
{
    typedef T __attribute__((may_alias)) A;
    *reinterpret_cast<A *>(p) = v;
}
template <>
inline __attribute__((always_inline)) void opt_host_store<vq4>(u8 *p, vq4 v) { vq_store(p, v); }

template <typename T>
T opt_slow_load(R5900Context *c, u32 a);
template <typename T>
void opt_slow_store(R5900Context *c, u32 a, T v);
extern template u8 opt_slow_load<u8>(R5900Context *, u32);
extern template u16 opt_slow_load<u16>(R5900Context *, u32);
extern template u32 opt_slow_load<u32>(R5900Context *, u32);
extern template u64 opt_slow_load<u64>(R5900Context *, u32);
extern template vq4 opt_slow_load<vq4>(R5900Context *, u32);
extern template void opt_slow_store<u8>(R5900Context *, u32, u8);
extern template void opt_slow_store<u16>(R5900Context *, u32, u16);
extern template void opt_slow_store<u32>(R5900Context *, u32, u32);
extern template void opt_slow_store<u64>(R5900Context *, u32, u64);
extern template void opt_slow_store<vq4>(R5900Context *, u32, vq4);
OPT_COLD float opt_slow_load_f(R5900Context *c, u32 a);
OPT_COLD void opt_slow_store_f(R5900Context *c, u32 a, float v);
template <>
inline float opt_slow_load<float>(R5900Context *c, u32 a) { return opt_slow_load_f(c, a); }
template <>
inline void opt_slow_store<float>(R5900Context *c, u32 a, float v) { opt_slow_store_f(c, a, v); }

#define OPT_PLAIN(a) __builtin_expect((a) < PS2_RAM_SIZE, 1)
template <typename T>
OPT_INLINE T opt_gld(u8 *mem_, R5900Context *c, u32 a)
{
    return OPT_PLAIN(a) ? opt_host_load<T>(mem_ + a) : opt_slow_load<T>(c, a);
}
template <typename T>
OPT_INLINE void opt_gst(u8 *mem_, R5900Context *c, u32 a, T v)
{
    if (OPT_PLAIN(a))
        opt_host_store<T>(mem_ + a, v);
    else
        opt_slow_store<T>(c, a, v);
}
#define OPT_LD(T, a) opt_host_load<T>(mem_ + (u32)(a))
#define OPT_ST(T, a, v) opt_host_store<T>(mem_ + (u32)(a), v)
#define OPT_GLD(T, a) opt_gld<T>(mem_, c, a)
#define OPT_GST(T, a, v) opt_gst<T>(mem_, c, a, v)

// Unaligned accesses: m is the aligned word around a.
OPT_INLINE u32 opt_lwl(u32 a, u32 m, u32 old)
{
    const u32 sh = a & 3;
    return (m << (24 - 8 * sh)) | (old & (0x00FFFFFFu >> (8 * sh)));
}
OPT_INLINE u32 opt_lwr(u32 a, u32 m, u32 old)
{
    const u32 sh = a & 3;
    return (m >> (8 * sh)) | (sh ? old & (0xFFFFFFFFu << (32 - 8 * sh)) : 0u);
}
OPT_INLINE u32 opt_swl(u32 a, u32 m, u32 v)
{
    const u32 sh = a & 3;
    return (v >> (24 - 8 * sh)) | (sh == 3 ? 0u : m & (0xFFFFFF00u << (8 * sh)));
}
OPT_INLINE u32 opt_swr(u32 a, u32 m, u32 v)
{
    const u32 sh = a & 3;
    return (v << (8 * sh)) | (sh ? m & (0xFFFFFFFFu >> (32 - 8 * sh)) : 0u);
}
OPT_INLINE u64 opt_ldl(u32 a, u64 m, u64 old)
{
    const u32 sh = a & 7;
    return (m << (56 - 8 * sh)) | (old & (0x00FFFFFFFFFFFFFFull >> (8 * sh)));
}
OPT_INLINE u64 opt_ldr(u32 a, u64 m, u64 old)
{
    const u32 sh = a & 7;
    return (m >> (8 * sh)) | (sh ? old & (~0ull << (64 - 8 * sh)) : 0ull);
}
OPT_INLINE u64 opt_sdl(u32 a, u64 m, u64 v)
{
    const u32 sh = a & 7;
    return (v >> (56 - 8 * sh)) | (sh == 7 ? 0ull : m & (~0ull << (8 * (sh + 1))));
}
OPT_INLINE u64 opt_sdr(u32 a, u64 m, u64 v)
{
    const u32 sh = a & 7;
    return (v << (8 * sh)) | (sh ? m & (~0ull >> (64 - 8 * sh)) : 0ull);
}

// ---- floats
#define opt_f rt_f
#define OPT_FMAX(a, b) std::max<float>(a, b)
#define OPT_FMIN(a, b) std::min<float>(a, b)
#undef vq_add
#undef vq_sub
#undef vq_mul
#undef vq_madd
#undef vq_msub
#undef vq_mul_bc
#undef vq_madd_bc
#undef vq_msub_bc
#define vq_add(a, b) ((vq4)PS2_VADD(a, b))
#define vq_sub(a, b) ((vq4)PS2_VSUB(a, b))
#define vq_mul(a, b) ((vq4)PS2_VMUL(a, b))
#define vq_madd(acc, a, b) vq_add(acc, vq_mul(a, b))
#define vq_msub(acc, a, b) vq_sub(acc, vq_mul(a, b))
#define vq_mul_bc(a, b, k) vq_mul(a, vq_bc(b, k))
#define vq_madd_bc(acc, a, b, k) vq_add(acc, vq_mul_bc(a, b, k))
#define vq_msub_bc(acc, a, b, k) vq_sub(acc, vq_mul_bc(a, b, k))

OPT_INLINE vq4 opt_vmax(vq4 a, vq4 b) { return (vq4)_mm_max_ps((__m128)a, (__m128)b); }
OPT_INLINE vq4 opt_vmin(vq4 a, vq4 b) { return (vq4)_mm_min_ps((__m128)a, (__m128)b); }
#define vq_max opt_vmax
#define vq_min opt_vmin
OPT_INLINE vq4 opt_vabs(vq4 a)
{
    const __m128i v = _mm_castps_si128((__m128)a);
    const __m128i denormal = _mm_cmpeq_epi32(_mm_and_si128(v, _mm_set1_epi32(0x7F800000)), _mm_setzero_si128());
    return (vq4)_mm_castsi128_ps(_mm_andnot_si128(denormal, _mm_and_si128(v, _mm_set1_epi32(0x7FFFFFFF))));
}
#define vq_abs opt_vabs
OPT_INLINE vq4 opt_ftoi(vq4 a, float scale)
{
    const __m128 v = _mm_mul_ps((__m128)a, _mm_set1_ps(scale));
    const __m128i over = _mm_andnot_si128(_mm_srai_epi32(_mm_castps_si128(v), 31),
                                          _mm_castps_si128(_mm_cmpnlt_ps(v, _mm_set1_ps(2147483648.0f))));
    return (vq4)_mm_castsi128_ps(_mm_xor_si128(_mm_cvttps_epi32(v), over));
}
OPT_INLINE float opt_vdiv(R5900Context *c, float a, float b) { return ps2VuDivide(c->vu0_status, a, b); }
OPT_INLINE float opt_vsqrt(R5900Context *c, float a) { return ps2VuSqrt(c->vu0_status, a); }
OPT_INLINE float opt_vrsqrt(R5900Context *c, float a, float b) { return ps2VuRsqrt(c->vu0_status, a, b); }

// ---- calls
// Through the function table: runtime stubs, functions native code may replace and those of the ordinary generator.
OPT_INLINE void opt_table_call(R5900Context *c, u32 slot, u32 target, u32 ra)
{
    OPT_G32(31, 0) = ra;
    OPT_G32(31, 1) = 0;
    c->pc = target;
    PS2_SAMPLE_ENTER(target);
    g_ps2RecompiledFunctionTable[slot](g_opt.mem, c, g_opt.runtime);
    PS2_SAMPLE_LEAVE();
}
void opt_icall(R5900Context *c, u32 target, u32 ra); // through a pointer
void opt_ijump(R5900Context *c, u32 target);         // the same, to return where this function would
[[noreturn]] void opt_bad_jump(u32 pc, u32 target);
#define rt_bad_jump(c, pc, target) opt_bad_jump(pc, target)

// Table entry of an optimised function: the ordinary code and the runtime expect the stack pointer as it was, and the
// guest PC at the return address.
OPT_INLINE void opt_enter_from_table(u8 *rdram, R5900Context *c, PS2Runtime *runtime, void (*fn)(R5900Context *))
{
    g_opt.mem = rdram;
    g_opt.runtime = runtime;
    const u32 sp = OPT_G32(29, 0), ra = OPT_G32(31, 0);
    fn(c);
    OPT_G32(29, 0) = sp;
    OPT_G32(31, 0) = ra;
    c->pc = ra;
}
void opt_unexpected_entry(uint8_t *rdram, R5900Context *c, PS2Runtime *runtime);

// p3fes_opt.py --switchable: what may take the place of the ordinary code, chosen by P3FES_OPT_RANGE.
struct OptEntry
{
    uint32_t address, slot;
    void (*function)(uint8_t *, R5900Context *, PS2Runtime *);
};
extern const OptEntry g_optEntries[];
void opt_choose_entries();
