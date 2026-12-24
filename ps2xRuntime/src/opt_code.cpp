// Out-of-line part of ps2_opt_code.h, built into the executable with the optimised code.
#include "ps2_opt_code.h"
#include <cstdio>
#include <cstdlib>

OptGlobals g_opt;

static uint8_t slowLoad(R5900Context *c, u32 a, u8 *) { return ps2SlowLoad8(g_opt.mem, c, g_opt.runtime, a); }
static uint16_t slowLoad(R5900Context *c, u32 a, u16 *) { return ps2SlowLoad16(g_opt.mem, c, g_opt.runtime, a); }
static uint32_t slowLoad(R5900Context *c, u32 a, u32 *) { return ps2SlowLoad32(g_opt.mem, c, g_opt.runtime, a); }
static uint64_t slowLoad(R5900Context *c, u32 a, u64 *) { return ps2SlowLoad64(g_opt.mem, c, g_opt.runtime, a); }
static vq4 slowLoad(R5900Context *c, u32 a, vq4 *)
{
    const __m128i v = ps2SlowLoad128(g_opt.mem, c, g_opt.runtime, a);
    return vq_load(&v);
}
static void slowStore(R5900Context *c, u32 a, u8 v) { ps2SlowStore8(g_opt.mem, c, g_opt.runtime, a, v); }
static void slowStore(R5900Context *c, u32 a, u16 v) { ps2SlowStore16(g_opt.mem, c, g_opt.runtime, a, v); }
static void slowStore(R5900Context *c, u32 a, u32 v) { ps2SlowStore32(g_opt.mem, c, g_opt.runtime, a, v); }
static void slowStore(R5900Context *c, u32 a, u64 v) { ps2SlowStore64(g_opt.mem, c, g_opt.runtime, a, v); }
static void slowStore(R5900Context *c, u32 a, vq4 v)
{
    __m128i w;
    vq_store(&w, v);
    ps2SlowStore128(g_opt.mem, c, g_opt.runtime, a, w);
}

template <typename T>
OPT_COLD T opt_slow_load(R5900Context *c, u32 a)
{
    if (PS2_IS_PLAIN_RAM(a))
        return opt_host_load<T>(g_opt.mem + (a & PS2_RAM_MASK));
    return slowLoad(c, a, (T *)nullptr);
}
template <typename T>
OPT_COLD void opt_slow_store(R5900Context *c, u32 a, T v)
{
    if (PS2_IS_PLAIN_RAM(a))
        opt_host_store<T>(g_opt.mem + (a & PS2_RAM_MASK), v);
    else
        slowStore(c, a, v);
}
template u8 opt_slow_load<u8>(R5900Context *, u32);
template u16 opt_slow_load<u16>(R5900Context *, u32);
template u32 opt_slow_load<u32>(R5900Context *, u32);
template u64 opt_slow_load<u64>(R5900Context *, u32);
template vq4 opt_slow_load<vq4>(R5900Context *, u32);
template void opt_slow_store<u8>(R5900Context *, u32, u8);
template void opt_slow_store<u16>(R5900Context *, u32, u16);
template void opt_slow_store<u32>(R5900Context *, u32, u32);
template void opt_slow_store<u64>(R5900Context *, u32, u64);
template void opt_slow_store<vq4>(R5900Context *, u32, vq4);
float opt_slow_load_f(R5900Context *c, u32 a) { return rt_f(opt_slow_load<u32>(c, a)); }
void opt_slow_store_f(R5900Context *c, u32 a, float v) { opt_slow_store<u32>(c, a, rt_u(v)); }

void opt_icall(R5900Context *c, u32 target, u32 ra)
{
    OPT_G32(31, 0) = ra;
    OPT_G32(31, 1) = 0;
    g_opt.runtime->eeGuestCall(g_opt.mem, c, target, ra);
}

void opt_ijump(R5900Context *c, u32 target)
{
    g_opt.runtime->eeGuestJump(g_opt.mem, c, target);
}

void opt_bad_jump(u32 pc, u32 target)
{
    std::fprintf(stderr, "[opt] 0x%08X: jump to 0x%08X, which is in none of its tables\n", (unsigned)pc, (unsigned)target);
    std::fflush(stderr);
    std::abort();
}

void opt_unexpected_entry(uint8_t *, R5900Context *c, PS2Runtime *)
{
    std::fprintf(stderr, "[opt] 0x%08X called from 0x%08X: p3fes_opt.py found nobody who could call it that way\n",
                 (unsigned)c->pc, (unsigned)OPT_G32(31, 0));
    std::fflush(stderr);
    std::abort();
}

void opt_choose_entries()
{
#if defined(PS2X_OPT_SWITCHABLE)
    const char *ranges = std::getenv("P3FES_OPT_RANGE");
    unsigned used = 0;
    for (const OptEntry *e = g_optEntries; e->function; ++e)
    {
        bool in = ranges == nullptr;
        for (const char *p = ranges; p && *p && !in; p += *p == ',')
        {
            char *end;
            const unsigned long a = std::strtoul(p, &end, 16);
            const unsigned long b = *end == '-' ? std::strtoul(end + 1, &end, 16) : a + 4;
            in = e->address >= a && e->address < b;
            if (end == p)
                break;
            p = end;
        }
        if (in)
        {
            g_ps2RecompiledFunctionTable[e->slot] = e->function;
            ++used;
        }
    }
    std::fprintf(stderr, "[opt] %u optimised functions in use\n", used);
#endif
}
