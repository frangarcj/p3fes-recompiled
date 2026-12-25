#pragma once

#include <cstdint>

class PS2Runtime;

// Native versions of small, pure guest leaf functions that the scene draw calls hundreds of times a frame. Each one is a
// separate cut with its own switch, default OFF (the lead flips defaults after validation); `=verify` runs the native
// version and the original on the same input and compares everything the caller can see.
//   0x4C9DF0  RwCameraFrustumTestSphere(camera, sphere)   P3FES_CUT_FRUSTUM=1|verify
//             returns 0 (outside), 1 (intersects), 2 (inside) for the six planes at camera+0x94 (stride 0x14)
//   0x461900  RpCollision triangle scan (ray / line against every triangle of a geometry without a collision tree; the
//             field's per-frame ray casts call it ~9 times a frame with ~440 triangles each)   P3FES_NATIVE_COLL  unset / 1 = on, verify, 0 = original
//             Answers only when no triangle is hit (then the guest function does nothing but return); a hit, or memory
//             that looks unsafe, runs the original from the start. The float operations are the guest's, in order. On
//             ARM NEON builds four triangles are tested per step with plain IEEE operations; that is only used for
//             "ordinary" data (line and vertices zero or 2^-16..2^24 in magnitude, checked after the scan, else the
//             scan repeats with the PS2 FPU helpers) and every lane that would hit is re-decided by the exact helpers.
//             verify: every call also runs the exact helpers and the original (frame words below sp are compared for a
//             callback call, v0 and callee-saved registers); [p3fes-coll] tri-scan line shows the counters.
//   P3FES_COLL_FUZZ=n  at start: n random geometry/line pairs, NEON path against the exact helpers ([p3fes-coll] fuzz line)
//   P3FES_COLL_LOG=1   measurement: pass-through wrappers on P3FES_COLL_LIST=hex,hex,... (default the field ray-cast chain
//                      and some effect / scene-draw functions) with inclusive / exclusive game-thread instructions (Vita
//                      PS2X_VITA_PMU=1; nanoseconds elsewhere) per 5 s window, printed with P3FES_RESOURCE_DIAG=1
//   P3FES_CUT_LEAF_VERIFY_EVERY=n  verify every n-th call (default 7)
namespace p3fes_native_leaf
{
    bool install(PS2Runtime &runtime);
    void logCounters();
}
