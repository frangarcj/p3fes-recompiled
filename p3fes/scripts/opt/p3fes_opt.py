#!/usr/bin/env python3
"""Recompiled code for P3FES written by the whole-program optimiser of ps2core (recomp/opt.py).

opt.py knows what every function reads, changes and returns, and keeps the console's registers in C variables. This
script gives it the game, says which functions it may look through and which are only reached through the function
table, and writes code for the runtime of this repository (ps2_opt_code.h) instead of ps2core's. ps2core is used as it is,
from $PS2CORE or ~/Fun/ps2core.

    prepare.py game-mac/SLUS_216.21 p3fes/output-opt/game          once
    p3fes_opt.py --range 0x3e0000,0x420000 [--range ...] | --all   (2 min; writes p3fes/output-opt)
    cmake <build with PS2X_EE_STACK_CODE=ON> -DPS2X_OPT_DIR=$PWD/p3fes/output-opt

Three kinds of functions:
  generated   optimised code here; the function table gets a small wrapper for those somebody else may call
  analysed    code of the ordinary generator (output-stacks), whose effects opt.py still knows
  foreign     runtime stubs, functions with optional patches or with instructions this script leaves alone, and calls
              to functions that native code may replace: they get and may change all that the calling convention allows
"""
import argparse
import bisect
import csv
import glob
import os
import re
import sys
import time

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "..", ".."))
PS2CORE = os.environ.get("PS2CORE", os.path.expanduser("~/Fun/ps2core"))
sys.path.insert(0, os.path.join(PS2CORE, "recomp"))
import opt  # noqa: E402
import recomp  # noqa: E402
from opt import (ACC, ALLQ, ARGS, F0, FCC, HI, LO, MASK, Mi, NPARTS, RA_PARTS, SA, SP, VF0, VQ,  # noqa: E402
                 ZERO_PARTS, GP, LOADS, STORES, bits, mmi_is_move, pF, pG, pH, pL, pQ, pV)
from recomp import Unsupported  # noqa: E402

GAME_GP = 0x7D2CF0
# No call through a pointer in the game is followed by a read of v1.
RESULTS = opt.RESULTS = opt.NATIVE_OUT

# What a foreign function may change: everything the calling convention does not make it keep. v0 and f0 are taken to be
# its results; of the rest, what is wanted after the call goes to the context before it and comes back from there.
VECTORS = ((1 << 132) - 1) << VF0
FOREIGN_SETS = pG(2) | pF(0)
FOREIGN_MAY = (sum(pG(r) for r in (1, 3, *range(4, 16), 24, 25, HI, LO, HI + 2, LO + 2)) | sum(pF(n) for n in range(1, 20))
               | 1 << ACC | 1 << FCC | 1 << SA | 1 << VQ | VECTORS)
FOREIGN_VALUES = {1, 2, 3, *range(4, 16), 24, 25, 32, 33, 34, 35, *range(40, 60)}
FOREIGN_ARGS = opt.SOFT_ARGS | sum(pH(r) for r in range(4, 12))
KNOWN_ON_ENTRY = 1 | 1 << SP | 1 << 31 | 1 << GP     # sign-extended whoever calls


class P3(opt.Program):
    def __init__(self, fns, natives, generated):
        self.generated = generated
        self.odd = set()
        self.switchable = False
        self.roots = {}
        super().__init__(fns, natives, GAME_GP, lambda hw: self.emitter)
        self.emitter = recomp.Emitter(False)
        self.ind_mod = set(FOREIGN_VALUES)

    def known(self, n):
        return self.fns.get(n.arg) if n.kind == "CALL" else None

    def callee(self, n):
        g = self.known(n)
        return (g.mod, g.retS) if g is not None else (FOREIGN_VALUES, 0)

    def call_sets(self, n):
        after = n.live & MASK
        if self.known(n) is not None:
            need, may, mod = super().call_sets(n)
            # Set here, perhaps changed by the callee and wanted afterwards (hand-written code): through the context.
            need |= after & mod & n.have & ~RESULTS & ~ARGS
            if self.switchable or n.arg not in self.generated:
                need |= pL(SP)      # the ordinary code keeps its registers there even if this one would not
            return need, may & ~need, mod
        need = pL(SP) | after & FOREIGN_MAY | n.have & VECTORS | (0 if n.ra else pL(31))
        return need, (FOREIGN_ARGS | ALLQ & ARGS & n.have) & ~need, FOREIGN_SETS | FOREIGN_MAY

    def own_reads(self, fn):
        """parts that are no arguments and the function itself reads before setting them"""
        keep = fn.lin, fn.OUT, [n.live for n in fn.nodes], self.call_sets
        real = self.call_sets
        self.call_sets = lambda n: (0, 0, real(n)[2])
        fn.lin, fn.OUT = [0] * len(fn.blocks), 0
        own = self.live_fn(fn)[0] & ~ARGS & ~RA_PARTS & ~pL(SP) & ~ALLQ & ~opt.KEPT
        fn.lin, fn.OUT, live, self.call_sets = keep
        for n, v in zip(fn.nodes, live):
            n.live = v
        return own

    def settle(self):
        """Before the first round: opt.py takes a function to read all it does not set on some way to its end, in case
        that is a result. Here only what it really reads, and some caller has just set, is handed over; other reads are
        of registers nobody set."""
        if not self.roots:
            for fn in self.fns.values():
                fn.own = self.own_reads(fn)
                if fn.own:
                    given = 0
                    for g in fn.callers:
                        for n in g.nodes:
                            if n.kind == "CALL" and n.arg == fn.s:
                                given |= n.have
                    self.roots[fn.s] = fn.own, fn.own & given
                    fn.own &= given
            self.roots[0] = 0, 0
        return super().settle()

    # ---- instructions
    def set32(self, r, e, u):
        if r == GP:
            raise Unsupported("writes gp")
        return super().set32(r, e, u)

    def move(self, rd, rs, S, q):
        if rd == GP:
            raise Unsupported("writes gp")
        return super().move(rd, rs, S, q)

    def cop1(self, i, S):
        rs, ft, fs, fd, fnc = i.rs, i.rt, i.rd, i.sa, i.fn
        if rs in (2, 6):
            raise Unsupported("cfc1/ctc1")
        if rs != 16:
            return super().cop1(i, S)
        A, B, D, two, acc = f"F{fs}", f"F{ft}", f"F{fd}", pF(fs) | pF(ft), 1 << ACC
        mul = f"FPU_MUL_S({A}, {B})"
        t = {0: (f"FPU_ADD_S({A}, {B})", two), 1: (f"FPU_SUB_S({A}, {B})", two), 2: (mul, two), 3: (f"FPU_DIV_S({A}, {B})", two),
             4: (f"FPU_SQRT_S({B})", pF(ft)), 5: (f"FPU_ABS_S({A})", pF(fs)), 6: (A, pF(fs)), 7: (f"FPU_NEG_S({A})", pF(fs)),
             22: (f"FPU_RSQRT_S({A}, {B})", two), 28: (f"FPU_ADD_S(facc, {mul})", two | acc), 29: (f"FPU_SUB_S(facc, {mul})", two | acc),
             36: (f"opt_f((u32)FPU_CVT_W_S({A}))", pF(fs)), 40: (f"OPT_FMAX({A}, {B})", two), 41: (f"OPT_FMIN({A}, {B})", two)}
        if fnc in t:
            return [] if fnc == 6 and fd == fs else [Mi(pF(fd), t[fnc][1], f"{D} = {t[fnc][0]};")]
        t = {24: (f"FPU_ADD_S({A}, {B})", two), 25: (f"FPU_SUB_S({A}, {B})", two), 26: (mul, two),
             30: (f"FPU_ADD_S(facc, {mul})", two | acc), 31: (f"FPU_SUB_S(facc, {mul})", two | acc)}
        if fnc in t:
            return [Mi(acc, t[fnc][1], f"facc = {t[fnc][0]};")]
        t = {48: ("0", 0), 50: (f"FPU_C_EQ_S({A}, {B})", two), 52: (f"FPU_C_OLT_S({A}, {B})", two), 54: (f"FPU_C_OLE_S({A}, {B})", two)}
        if fnc in t:
            return [Mi(1 << FCC, t[fnc][1], f"fcc = {t[fnc][0]};")]
        raise Unsupported(f"cop1 fn {fnc}")

    def vset(self, target, mask, e, u, scalar=None):
        return super().vset(target, mask, e, u)     # always the vector form: it has the PS2's overflow in it

    def cop2(self, i, S):
        w = i.w
        if i.rs >= 16 and (w & 63) >= 0x3C:
            idx, ft, fs = (w >> 4) & 0x7C | w & 3, (w >> 16) & 31, (w >> 11) & 31
            if 0x14 <= idx <= 0x17:
                mask = sum(1 << k for k in range(4) if (w >> 21) & (8 >> k))
                return self.vset(ft, mask, f"opt_ftoi({self.V(fs)}, {(1, 16, 4096, 32768)[idx - 0x14]}.0f)", pV(fs, mask))
            o = super().cop2(i, S)
            for m in o:
                if isinstance(m.t, str):
                    m.t = re.sub(r"rt_f(div|sqrt|rsqrt)\(", r"opt_v\1(c, ", m.t)
            return o
        return super().cop2(i, S)

    def plain(self, n):
        """is the address surely in main memory? The stack is, and so are constants that say so."""
        b, i = n.vals, n.i
        return i.rs == GP or bool(b) and (b[0] == "SP" or b[0] == "C" and 0 <= b[1] + i.imm < 0x02000000)

    def memory(self, fn, n):
        i, S, op, rt = n.i, n.S, n.i.op, n.i.rt
        if n.slot and n.slot[0] in ("save", "restore"):
            return super().memory(fn, n)
        A, uA = self.addr(i)
        ld = "OPT_LD" if self.plain(n) else "OPT_GLD"
        st = "OPT_ST" if self.plain(n) else "OPT_GST"
        if op == 49:
            return [Mi(pF(rt), uA, f"F{rt} = {ld}(float, {A});")]
        if op == 57:
            return [Mi(0, uA | pF(rt), f"{st}(float, {A}, F{rt});", keep=True)]
        if op == 54:
            return [] if rt == 0 else [Mi(pV(rt), uA, f"V{rt} = {ld}(vq4, ({A}) & ~15u);")]
        if op == 62:
            return [Mi(0, uA | pV(rt), f"{st}(vq4, ({A}) & ~15u, {self.V(rt)});", keep=True)]
        if op in (34, 38):
            m = f"{ld}(u32, ({A}) & ~3u)"
            return self.set32(rt, f"opt_lw{'l' if op == 34 else 'r'}({A}, {m}, {self.L(rt)})", uA | self.uL(rt))
        if op in (42, 46):
            m = f"{ld}(u32, ({A}) & ~3u)"
            return [Mi(0, uA | self.uL(rt), f"{st}(u32, ({A}) & ~3u, opt_sw{'l' if op == 42 else 'r'}({A}, {m}, {self.L(rt)}));", keep=True)]
        if op in (26, 27):
            e = f"opt_ld{'l' if op == 26 else 'r'}({A}, {ld}(u64, ({A}) & ~7u), {self.W(rt, S)})"
            return self.set64(rt, e, uA | self.uW(rt, S), f"(u32){e}", uA | self.uW(rt, S))
        if op in (44, 45):
            m = f"{ld}(u64, ({A}) & ~7u)"
            return [Mi(0, uA | self.uW(rt, S), f"{st}(u64, ({A}) & ~7u, opt_sd{'l' if op == 44 else 'r'}({A}, {m}, {self.W(rt, S)}));", keep=True)]
        base = n.vals
        a = A if base and base[0] == "SP" and (base[1] + i.imm) % 16 == 0 else f"({A}) & ~15u"
        if op in STORES:
            kind = STORES[op][0]
            if kind in ("U8", "U16", "U32"):
                c = "" if kind == "U32" else f"({kind.lower()})"
                return [Mi(0, uA | self.uL(rt), f"{st}({kind.lower()}, {A}, {c}{self.L(rt)});", keep=True)]
            if kind == "U64":
                return [Mi(0, uA | self.uW(rt, S), f"{st}(u64, {A}, {self.W(rt, S)});", keep=True)]
            return [Mi(0, uA | self.uW(rt, S) | self.uQ(rt),
                       f"{st}(vq4, {a}, vq_make({self.L(rt)}, {self.H(rt, S)}, {self.Q(rt)}));", keep=True)]
        kind = LOADS[op][0]
        if rt == GP:
            raise Unsupported("writes gp")
        if rt == 0:
            return []
        if kind == "Q":
            if self.plain(n):
                return [Mi(pQ(rt), uA, f"Q{rt} = {ld}(u64, ({a}) + 8u);"), Mi(pH(rt), uA, f"H{rt} = {ld}(u32, ({a}) + 4u);"),
                        Mi(pL(rt), uA, f"R{rt} = {ld}(u32, {a});")]
            return [Mi(pG(rt), uA, f"{{ vq4 t = {ld}(vq4, {a}); R{rt} = vq_getu(t, 0); H{rt} = vq_getu(t, 1); Q{rt} = vq_hi64(t); }}")]
        if kind == "U64":
            return self.set64(rt, f"{ld}(u64, {A})", uA, f"{ld}(u32, {A})", uA)
        if kind == "U32":
            return [Mi(pL(rt), uA, f"R{rt} = {ld}(u32, {A});"), Mi(pH(rt), 0, f"H{rt} = 0;")]
        if kind in ("U8", "U16"):
            return self.setu(rt, f"{ld}({kind.lower()}, {A})", uA)
        if kind == "S32":
            return self.set32(rt, f"{ld}(u32, {A})", uA)
        return self.set32(rt, f"(u32)(s32)({kind.lower()}){ld}({'u' + kind[1:]}, {A})", uA)

    # ---- C
    @staticmethod
    def ctx(p):
        if p < 96:
            r, k = divmod(p, 3)
            return f"OPT_G64({r})" if k == 2 else f"OPT_G32({r}, {k})"
        if p < F0:
            r, k = divmod(p, 3)
            return f"OPT_HILO({ {HI: 'hi', LO: 'lo', HI + 2: 'hi1', LO + 2: 'lo1'}[r] }, {k})"
        if p < ACC:
            return f"c->f[{p - F0}]"
        if p == FCC:
            raise Unsupported("the float condition outlives a call")
        return {ACC: "c->f_acc", SA: "c->sa", VQ: "c->vu0_q"}[p]

    @staticmethod
    def vec(mask, fmt):
        return [fmt.format(f"vu0_vf[{n}]" if n < 32 else "vu0_acc", f"V{n}" if n < 32 else "vacc")
                for n in range(33) if (mask >> (VF0 + 4 * n)) & 15]

    def in_parts(self, mask):
        mask &= ~ZERO_PARTS & ~pG(GP)
        o = [f"{self.var(p)} = {self.ctx(p)};" for p in bits(mask) if not VF0 <= p < VQ]
        return o + [f"{'vacc' if n == 32 else f'V{n}'} = vq_load(&c->{'vu0_acc' if n == 32 else f'vu0_vf[{n}]'});"
                    for n in range(33) if (mask >> (VF0 + 4 * n)) & 15]

    def out(self, mask, S, whole):
        """whole: the reader may look at the high word of a value that is known to need none"""
        self.hybrid = whole
        o = self.out_parts(mask, S)
        return [x for x in o if not x.startswith("OPT_G32(29, 1)")]     # 0 from the start of the thread on

    def generate(self, fn):
        body, used = [], set()
        out = body.append
        for n in fn.nodes:
            if n.reach and n.kind in ("JMP", "BRC", "BRN", "BRB", "BRZ"):
                used.add(n.arg)
            if n.reach and n.kind == "SW":
                used.update(f"L_{t:x}" for t in n.arg[1])
        for n in fn.nodes:
            if not n.reach:
                continue
            for l in n.labels:
                if l in used:
                    out(f"{l}:;")
            live = self.alive(n)
            if n.kind in ("CALL", "ICALL"):
                live = n.live & MASK
                need, may, mod = self.call_sets(n)
                g = self.known(n)
                direct = g is not None and g.s in self.generated and not self.switchable
                if direct and g.IN & RA_PARTS and n.ra:
                    out(f"    OPT_G32(31, 0) = {n.ra:#x}u; OPT_G32(31, 1) = 0;")
                st = " ".join(self.out(need | may & ~n.junk, n.S, not direct))
                if st:
                    out("    " + st)
                if direct:
                    out(f"    fn_{g.s:06x}(c);")
                elif n.kind == "ICALL":
                    out(f"    opt_icall(c, tt, {n.ra:#x}u);" if n.ra else "    opt_ijump(c, tt);")
                else:
                    t = g.s if g is not None else n.arg[1]
                    self.reached.add(t)
                    out(f"    to_{t:06x}(c, {f'{n.ra:#x}u' if n.ra else 'OPT_G32(31, 0)'});")
                if g is None and live & FOREIGN_MAY:
                    self.odd.add((fn.s, n.ra, self.names(live & FOREIGN_MAY)))
                ld = " ".join(self.in_parts(live & mod & ~RA_PARTS))
                if ld:
                    out("    " + ld)
                continue
            if n.kind == "RET":
                st = " ".join(self.out(fn.OUT & fn.modp & ~RA_PARTS, n.S, True))
                out(f"    {st} return;" if st else "    return;")
                continue
            text = []
            for m in reversed(n.mis):
                if m.alt and not live & m.altkey:
                    m = m.alt
                if m.keep or live & m.d:
                    t = m.t
                    if isinstance(t, tuple):
                        _, name, e, mask, rest = t
                        t = f"{name} = vq_merge({name}, {e}, {mask});" if live & rest else f"{name} = {e};"
                    text.append(t)
                    live = live & ~m.d | m.u
            if text:
                out("    " + " ".join(reversed(text)))
        joined = "\n".join(body)
        names = set(re.findall(r"\b(?:E?[RHQF]\d+|V\d+|facc|fcc|sa|vq|vacc|tb|tt|tz)\b", joined))
        head = [f"void fn_{fn.s:06x}(R5900Context *c)", "{", "    OPT_ENTER();"]
        atentry = (fn.lin[0] | fn.lin[0] >> NPARTS) & MASK
        # A function that returns without a result on some way leaves anything there: no need to read what was in it.
        atentry &= ~RESULTS | fn.given | self.roots.get(fn.s, (0, 0))[0]
        by = {}
        for v in sorted(names, key=lambda x: (x.strip("0123456789"), int("0" + "".join(ch for ch in x if ch.isdigit())))):
            m = re.match(r"(E?)([RHQF])(\d+)$", v)
            if m:
                ty = {"R": "u32", "H": "u32", "Q": "u64", "F": "float"}[m[2]]
                r = int(m[3])
                p = F0 + r if m[2] == "F" else 3 * r + "RHQ".index(m[2])
                init = self.ctx(p) if m[1] or (atentry >> p) & 1 else "0"
                if m[2] == "H" and not m[1] and (atentry >> p) & 1 and (fn.entryS >> r) & 1:
                    init = f"SEXT({self.ctx(3 * r)})"
            elif v[0] == "V" or v == "vacc":
                ty = "vq4"
                n = 32 if v == "vacc" else int(v[1:])
                src = "vu0_acc" if n == 32 else f"vu0_vf[{n}]"
                init = f"vq_load(&c->{src})" if (atentry >> (VF0 + 4 * n)) & 15 else "vq_dup(0.0f)"
            else:
                p = {"facc": ACC, "fcc": FCC, "sa": SA, "vq": VQ}.get(v)
                ty = "float" if v in ("facc", "vq") else "u32"
                init = self.ctx(p) if p is not None and (atentry >> p) & 1 else "0"
            by.setdefault(ty, []).append(f"{v} = {init}")
        for ty, vs in by.items():
            head.append(f"    {ty} " + ", ".join(vs) + ";")
        return "\n".join(head + body + ["}"])


# ---- the game ------------------------------------------------------------------------------------------------------
def left_alone(im, s, e):
    """instructions whose place is the ordinary generator's code"""
    plain = recomp.Emitter(False)
    for a in range(s, e, 4):
        i = recomp.Ins(a, im.word(a))
        op = i.op
        if op == 0 and i.fn in (12, 13, 40, 41) or op == 1 and i.rt in (24, 25) or op == 16 or op in (48, 52, 56, 60):
            return f"{a:#x}: system or shift-amount instruction"
        if op == 28 and not (i.fn in (0, 1, 16, 17, 18, 19, 24, 25, 26, 27) or mmi_is_move(i) is not None):
            try:
                if "qfsrv" in plain.mmi(i)[0]:
                    return f"{a:#x}: qfsrv"
            except Unsupported as ex:
                return f"{a:#x}: {ex}"
        if op == 17 and i.rs in (2, 6):
            return f"{a:#x}: cfc1/ctc1"
        if op == 18 and (i.rs in (2, 6) or i.rs >= 16 and 0x30 <= (i.w & 63) < 0x3C or
                         
                         i.rs >= 16 and (i.w & 63) >= 0x3C and ((i.w >> 4) & 0x7C | i.w & 3) in (*range(0x32, 0x38), *range(0x3E, 0x80))):
            return f"{a:#x}: VU0 control"
        if i.rt == GP and op in (8, 9, 13, 15, 24, 25, 30, 32, 33, 35, 36, 37, 39, 55) or i.rd == GP and op == 0 and i.fn not in (8, 17, 19, 24, 25, 26, 27):
            return f"{a:#x}: writes gp"
    return None


def reads_writes(i):
    """(parts read, parts set) of an instruction, as far as registers a call may change go"""
    op, rs, rt, rd, fn = i.op, i.rs, i.rt, i.rd, i.fn
    g = lambda *r: sum(pL(x) | pH(x) for x in set(r) if x)
    if i.w == 0:
        return 0, 0
    if op == 0:
        if fn in (0, 2, 3, 56, 58, 59, 60, 62, 63):
            return g(rt), g(rd)
        if fn in (8, 17, 19, 41):
            return g(rs), 0
        if fn == 9:
            return g(rs), g(rd)
        if fn in (16, 18, 40):
            return 0, g(rd)
        if fn in (12, 13, 15):
            return 0, 0
        return g(rs, rt, *((rd,) if fn in (10, 11) else ())), 0 if fn in (26, 27) else g(rd)
    if op in (1, 6, 7, 22, 23):
        return g(rs), 0
    if op in (4, 5, 20, 21, 40, 41, 43, 63, 42, 46, 44, 45):
        return g(rs, rt), 0
    if op == 31:
        return g(rs, rt) | (pQ(rt) if rt else 0), 0
    if op in (2, 3):
        return 0, 0
    if op == 15:
        return 0, g(rt)
    if op == 49:
        return g(rs), pF(rt)
    if op == 57:
        return g(rs) | pF(rt), 0
    if op in (54, 62, 47, 51):
        return g(rs), 0
    if op in (26, 27, 34, 38):
        return g(rs, rt), g(rt)
    if op == 28:
        return g(rs, rt) | sum(pQ(x) for x in {rs, rt} if x), g(rd) | (pQ(rd) if rd else 0)
    if op == 17:
        if rs in (0, 2):
            return pF(rd) if rs == 0 else 0, g(rt)
        if rs in (4, 6):
            return g(rt), pF(rd) if rs == 4 else 0
        if rs == 20:
            return pF(rd), pF(i.sa)
        if rs == 16:
            two = pF(rd) | (0 if fn in (5, 6, 7, 36) else pF(rt))
            return two, 0 if fn >= 48 or fn in (24, 25, 26, 30, 31) else pF(i.sa)
        return 0, 0
    if op in (16, 18):
        return (0, g(rt)) if rs in (0, 1, 2) else (g(rt) | (pQ(rt) if rt else 0) if rs == 5 else g(rt) if rs in (4, 6) else 0, 0)
    return g(rs), g(rt)


def wanted_after(im, s, e, a, jt):
    """parts read after the call at a, in [s, e), before anything sets them"""
    found = 0
    work, seen = [(a + 8, (FOREIGN_MAY | FOREIGN_SETS) & ~VECTORS)], {}
    while work:
        p, left = work.pop()
        if not s <= p < e or not left & ~seen.get(p, 0):
            continue
        seen[p] = seen.get(p, 0) | left
        i = recomp.Ins(p, im.word(p))
        b = recomp.branch_info(i)
        r, w = reads_writes(i)
        found |= r & left
        left &= ~w
        if not b:
            work.append((p + 4, left))
            continue
        after = left
        if p + 4 < e:
            r, w = reads_writes(recomp.Ins(p + 4, im.word(p + 4)))
            found |= r & left
            after &= ~w
        if b[0] == "cond":
            work.append((b[1], after))
            if not (i.op in (4, 20) and i.rs == i.rt):
                work.append((p + 8, left if b[2] else after))
        elif b[0] == "j":
            work.append((b[1], after))
        elif p in jt:
            work += [(t, after) for t in jt[p]]
    return found


def constants_in_sources():
    """Guest addresses the native code mentions: any function among them may be replaced or called by it."""
    found = {}
    for top in ("ps2xRuntime/src", "ps2xRuntime/include", "ps2xRuntime/platform", "ps2xIOP"):
        for f in glob.glob(os.path.join(ROOT, top, "**", "*.*"), recursive=True):
            rel = os.path.relpath(f, ROOT)      # GitHub's machines build under /home/runner
            if "/runner/" in rel or "recompiled" in rel or not f.endswith((".cpp", ".h", ".inl", ".inc", ".c")):
                continue
            for m in re.findall(r"\b0x0*([1-5][0-9a-fA-F]{5})[uU]?\b", open(f, errors="replace").read()):
                found.setdefault(int(m, 16), set()).add(os.path.basename(f))
    if not found:
        sys.exit("no guest addresses found in the runtime's sources: the game would run without its native code")
    return found


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    game = os.path.join(ROOT, "p3fes/output-opt/game")
    ap.add_argument("--elf", default=os.path.join(game, "p3.elf"), help="the game with its segments in one (prepare.py)")
    ap.add_argument("--map", default=os.path.join(game, "functions.csv"), help="its functions; the jump tables next to it")
    ap.add_argument("--code", default=os.path.join(ROOT, "p3fes/output-stacks"), help="the ordinary generator's code")
    ap.add_argument("--out", default=os.path.join(ROOT, "p3fes/output-opt"))
    ap.add_argument("--range", action="append", default=[], help="a,b: functions to generate, a <= start < b")
    ap.add_argument("--all", action="store_true")
    ap.add_argument("--only-ranges", action="store_true", help="look at no other function (quick; the rest is foreign)")
    ap.add_argument("--skip", action="append", default=[], help="start of a function to leave to the ordinary generator")
    ap.add_argument("--switchable", action="store_true", help="to look for a fault: both codes in the program, every call "
                    "through the function table, and P3FES_OPT_RANGE=a-b[,c-d...] (hex) says where the optimised one is used")
    ap.add_argument("--files", type=int, default=8)
    ap.add_argument("--report", action="store_true")
    args = ap.parse_args()
    t0 = time.time()

    im = recomp.Image(args.elf)
    funcs = [(int(r["start"], 16), int(r["end"], 16)) for r in csv.DictReader(open(args.map))]
    funcs.sort()
    ends = dict(funcs)
    starts = set(ends)
    order = [s for s, _ in funcs]
    jt = {int(r["jr"], 16): [int(x, 16) for x in r["targets"].split()]
          for r in csv.DictReader(open(args.map.replace(".csv", "_jumptables.csv")))}

    def owner(a):
        k = bisect.bisect_right(order, a) - 1
        return order[k] if k >= 0 and a < ends[order[k]] else None

    # the function table of the ordinary code
    register = open(os.path.join(args.code, "register_functions.cpp")).read()
    slot_of = {int(a, 16): (int(s), nm) for s, nm, a in
               re.findall(r"g_ps2RecompiledFunctionTable\[(\d+)\] = ([\w:]+); // (0x[0-9a-f]+)", register)}
    sources = {os.path.basename(f)[:-4]: open(f).read() for f in glob.glob(os.path.join(args.code, "*_0x*.cpp"))}
    own = {nm for nm, text in sources.items() if "\n// Address: 0x" in text}    # the others are wrappers of runtime handlers
    slots = {}
    for a, (_, nm) in slot_of.items():
        slots.setdefault(nm, []).append(a)

    foreign = {}
    for s in order:
        if s not in slot_of:
            foreign[s] = "not in the function table"
        elif slot_of[s][1] not in own:
            foreign[s] = "native"
        else:
            why = left_alone(im, s, ends[s])
            if why:
                foreign[s] = why
    # Optional patches, and the function whose patch reads a register of its caller (bp_root reads s3 of 0x1fedc8's).
    for nm, text in sources.items():
        a = int(nm[-6:], 16)
        if a in starts and a not in foreign and "ps2xRuntimePatchEnabled" in text:
            foreign[a] = "optional patch"
            for s in order:
                if s not in foreign and any(im.word(x) == 0x0C000000 | a >> 2 for x in range(s, ends[s], 4)):
                    foreign[s] = "calls a function with an optional patch"
    for s in args.skip:
        foreign[int(s, 0)] = "--skip"

    ranges = [tuple(int(x, 0) for x in r.split(",")) for r in args.range]
    chosen = lambda s: args.all or any(a <= s < b for a, b in ranges)
    if args.only_ranges:
        for s in order:
            if not chosen(s) and s not in foreign:
                foreign[s] = "outside"

    consts = constants_in_sources()
    named = {a for a in consts if a in starts}
    inside = {owner(a): a for a in consts if a not in starts and owner(a) is not None and consts[a] - {"default_font.inc", "gs_gpu_shaders.cpp"}}

    fns, extra_starts = {}, starts
    for s, e in funcs:
        if s in foreign:
            continue
        try:
            fns[s] = opt.Fn(recomp.Function(im, s, e, jt), extra_starts, True, None, False)
        except Unsupported as ex:
            foreign[s] = str(ex)
    generated = {s for s in fns if chosen(s) and s not in inside}

    # ---- who may call what
    outside = set(named)                        # callers opt.py does not see: the conventions are all they know
    for fn in fns.values():
        for n in fn.nodes:
            if n.kind == "CALL" and (n.arg not in fns or n.arg in named):
                n.arg = ("table", n.arg[1] if isinstance(n.arg, tuple) else n.arg)
    calls_of = lambda s, e: {((a + 4) & 0xF0000000) | (im.word(a) & 0x3FFFFFF) << 2 for a in range(s, e, 4) if im.word(a) >> 26 in (2, 3)}
    foreign_calls = set()
    wanted = {}                                 # what foreign code looks at after its calls
    for s in foreign:
        foreign_calls |= calls_of(s, ends[s]) & fns.keys()
        for a in range(s, ends[s], 4):
            if im.word(a) >> 26 == 3:
                t = ((a + 4) & 0xF0000000) | (im.word(a) & 0x3FFFFFF) << 2
                if t in fns:
                    wanted[t] = wanted.get(t, 0) | wanted_after(im, s, ends[s], a, jt)
        if ends[s] in fns:
            foreign_calls.add(ends[s])          # may run off its end
    prog = P3(fns, set(foreign), generated)
    prog.switchable = args.switchable
    text = bytearray(im.n)
    for s, e in funcs:
        text[(s - im.base) >> 2:(e - im.base) >> 2] = b"\1" * ((e - s) >> 2)
    taken = {im.w[k] for k in range(im.n) if not text[k] and im.w[k] in starts}
    for fn in fns.values():
        taken |= prog.constants(fn) & starts
    for s in foreign:                           # addresses made by code that is not looked at: any lui/addiu pair
        hi = {}
        for a in range(s, ends[s], 4):
            i = recomp.Ins(a, im.word(a))
            if i.op == 15:
                hi[i.rt] = i.uimm << 16
            elif i.op in (9, 13) and i.rs in hi:
                v = (hi[i.rs] + (i.imm if i.op == 9 else i.uimm)) & 0xFFFFFFFF
                if v in starts:
                    taken.add(v)
    called = {n.arg for fn in fns.values() for n in fn.nodes if n.kind == "CALL"}
    outside |= taken | foreign_calls | {s for s in fns if s not in called}
    outside &= fns.keys()
    for s in outside:
        fns[s].indirect = True
        fns[s].entryS = KNOWN_ON_ENTRY
        fns[s].OUT = opt.NATIVE_OUT | wanted.get(s, 0)
    for fn in fns.values():
        fn.entryS &= KNOWN_ON_ENTRY | 0xFFFFFFFFF
    prog.indirect = [f for f in fns.values() if f.indirect]
    t1 = time.time()
    prog.values()
    t2 = time.time()
    for fn in fns.values():
        prog.finish_values(fn)
    prog.wide_arguments()
    prog.native_indirect = [1]                  # calls through pointers may reach native code: all the arguments
    prog.liveness()
    t3 = time.time()

    # ---- text
    prog.reached = set()
    bodies = {}
    for s in sorted(generated):
        bodies[s] = prog.generate(fns[s])
    by_table = {n.arg for s, fn in fns.items() if s not in generated for n in fn.nodes if n.kind == "CALL" and n.arg in generated}
    # Ordinary code that runs into the next function calls it by its name.
    by_name = {nm: a for a, (_, nm) in slot_of.items() if a in generated}
    named_calls = {}
    for f, text in sources.items():
        if not all(a in generated for a in slots.get(f, [0])):
            for nm in re.findall(r"^\s*(\w+_0x[0-9a-f]+)\(rdram, ctx, runtime\)", text, re.M):
                if nm in by_name:
                    named_calls[nm] = by_name[nm]
    wrapped = sorted(s for s in generated if args.switchable or s in outside or s in by_table or s in named_calls.values())
    if args.report:
        prog.report()
        for s, (own, given) in sorted(prog.roots.items()):
            if own:
                print(f"  {s:#x} reads {prog.names(own)} before setting it; handed over: {prog.names(given) or 'none'}")
        for x in sorted(prog.odd):
            print("  wanted after a foreign call: %#x (return address %#x) %s" % x)
    write(args, prog, bodies, wrapped, named_calls, slot_of, slots, register, ends)
    print(f"{len(funcs)} functions: {len(generated)} generated ({len(wrapped)} with a table entry), "
          f"{len(fns) - len(generated)} only analysed, {len(foreign)} foreign; {len(prog.odd)} odd uses after foreign calls; "
          f"{sum(f.nsaves for f in fns.values() if f.s in generated)} register saves left out; "
          f"load {t1 - t0:.0f} s, values {t2 - t1:.0f} s, liveness {t3 - t2:.0f} s, text {time.time() - t3:.0f} s")
    why = {}
    for s, w in foreign.items():
        w = re.sub(r"0x[0-9a-f]+", "", w)
        why.setdefault(w, []).append(s)
    for w, l in sorted(why.items(), key=lambda x: -len(x[1])):
        print(f"  foreign, {w.strip(': ')}: {len(l)}")


def write(args, prog, bodies, wrapped, named_calls, slot_of, slots, register, ends):
    os.makedirs(args.out, exist_ok=True)
    keep = set()

    def put(name, text):
        keep.add(name)
        p = os.path.join(args.out, name)
        if not os.path.exists(p) or open(p).read() != text:
            open(p, "w").write(text)
    decl = "\n".join(f"void fn_{s:06x}(R5900Context *c);" for s in sorted(bodies))
    decl += "\n" + "\n".join(f"void to_{t:06x}(R5900Context *c, u32 ra);" for t in sorted(prog.reached))
    put("opt_functions.h", f"// Generated by p3fes_opt.py.\n#pragma once\n#include \"ps2_opt_code.h\"\n{decl}\n")
    # rt.h has the helpers for the 128-bit integer instructions
    for h in ("rt.h", "rt_opt.h", "ps2fp.h"):
        put(h, open(os.path.join(PS2CORE, "runtime", "core", h)).read())
    size = sum(ends[s] - s for s in bodies) / max(1, args.files) + 1
    files, acc = [[]], 0
    for s in sorted(bodies):
        if acc > size:
            files.append([])
            acc = 0
        files[-1].append(s)
        acc += ends[s] - s
    for k, l in enumerate(files):
        text = "\n\n".join(f"// {slot_of[s][1]}\n{bodies[s]}" for s in l)
        put(f"opt_{k:03d}.cpp", f"// Generated by p3fes_opt.py.\n#include \"opt_functions.h\"\n\n{text}\n")
    calls = "\n".join(f"void to_{t:06x}(R5900Context *c, u32 ra) {{ opt_table_call(c, {slot_of[t][0]}u, {t:#x}u, ra); }}"
                      for t in sorted(prog.reached) if t in slot_of)
    calls += "\n" + "\n".join(f"void to_{t:06x}(R5900Context *c, u32 ra) {{ opt_icall(c, {t:#x}u, ra); }}"
                              for t in sorted(prog.reached) if t not in slot_of)
    wraps = "\n".join(f"void entry_{s:06x}(uint8_t *m, R5900Context *c, PS2Runtime *r) {{ opt_enter_from_table(m, c, r, fn_{s:06x}); }}"
                      for s in wrapped)
    wraps += "".join(f"\nvoid {nm}(uint8_t *m, R5900Context *c, PS2Runtime *r) {{ entry_{s:06x}(m, c, r); }}" for nm, s in sorted(named_calls.items())
                     if all(a in bodies for a in slots[nm]))
    if args.switchable:
        named_calls = {}
        wraps = "\n".join(l for l in wraps.split("\n") if l.startswith("void entry_"))
        wraps += "\n\nconst OptEntry g_optEntries[] = {\n" + "".join(f"    {{{s:#x}u, {slot_of[s][0]}u, entry_{s:06x}}},\n" for s in wrapped) + "    {0, 0, nullptr}};"
        put("opt_table.cpp", f"// Generated by p3fes_opt.py.\n#include \"opt_functions.h\"\n\n{calls}\n\n{wraps}\n")
        a, b = register.rsplit("    }\n};\nstatic const GeneratedFunctionTableInitializer", 1)
        put("register_functions.cpp", a.replace("\nnamespace {", "\nvoid opt_choose_entries();\n\nnamespace {", 1) +
            "        opt_choose_entries();\n    }\n};\nstatic const GeneratedFunctionTableInitializer" + b)
        put("replaced.txt", "")
        clean(args.out, keep)
        return
    put("opt_table.cpp", f"// Generated by p3fes_opt.py.\n#include \"opt_functions.h\"\n\n{calls}\n\n{wraps}\n")
    # the function table with the new entries, and the ordinary files nothing uses any more
    decls, lines = [], register
    gone = []
    w = set(wrapped)
    for s in bodies:
        slot, nm = slot_of[s]
        new = f"entry_{s:06x}" if s in w else "opt_unexpected_entry"
        if s in w:
            decls.append(f"void {new}(uint8_t *, R5900Context *, PS2Runtime *);")
        lines = lines.replace(f"[{slot}] = {nm}; //", f"[{slot}] = {new}; //")
        if all(a in bodies for a in slots[nm]):
            gone.append(f"{nm}.cpp")
    decls.append("void opt_unexpected_entry(uint8_t *, R5900Context *, PS2Runtime *);")
    put("register_functions.cpp", lines.replace("\nnamespace {", "\n" + "\n".join(decls) + "\n\nnamespace {", 1))
    put("replaced.txt", "".join(f"{g}\n" for g in sorted(set(gone))))
    clean(args.out, keep)


def clean(out, keep):
    for f in os.listdir(out):
        if f not in keep and (f.startswith("opt_") and f.endswith(".cpp")):
            os.remove(os.path.join(out, f))


if __name__ == "__main__":
    sys.exit(main())
