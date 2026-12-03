// ---------------------------------------------------------------------------
// nv2a_cpu_pusher.cpp — the NV2A PFIFO DMA pusher + PGRAPH method processing
// on the CPU ("CPU pusher").
//
// The parser itself is src/gpu/shaders/pushbuf_parse.glsl, the GPU parser's
// source (with the parts of nv2a_common.glsl, nv2a_vsh.glsl and
// nv2a_fetch.glsl it includes), compiled here as C++: the body of struct
// Parser below, with NV2A_CPP defined and PARSE_LANES = 1.  One dispatch()
// writes exactly the state buffer and RAM dwords one vkCmdDispatch of the
// shader with PARSE_LANES = 1 writes.  This file is the prelude that makes
// that source C++: GLSL's types and built-in functions (with GLSL's
// semantics where C++'s differ), the shader's resources and the macros
// nv2a_common.glsl documents.
//
// Mapping of the shader's resources:
//   - gpu.data[] / gpu4.data4[]: the state buffer.  Reads come from a host
//                 copy (Nv2aCpuPusher::shadow: mapped GPU memory can be
//                 uncached for CPU reads), writes go to the copy and to the
//                 state buffer.
//   - ram.d[]:    guest RAM (an out-of-range index stays inside it).
//   - shared variables: members of Parser, a fresh object per dispatch (as
//                 are the shader's other globals, with their initial values).
//   - barriers:   nothing to order with one lane.
//   - s_draw_copy[] / s_mclass[]: their set-up loops (the same every
//                 dispatch) are copies of tables built once per process.
// ---------------------------------------------------------------------------
#include "nv2a_cpu_pusher.hpp"

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include "cpu/log.hpp"
#if defined(_MSC_VER)
#include <intrin.h>
#elif defined(__x86_64__) || defined(__i386__)
#include <x86intrin.h>
#endif

// The parser's source is GLSL: [[dont_unroll]] / [[unroll]]
// (GL_EXT_control_flow_attributes) are statement attributes C++ compilers
// do not know (ignored), and GLSL's implicit conversions, unused lane
// parameters and switch fall-through are not C++ style.
#if defined(__clang__)
#pragma clang diagnostic ignored "-Wunknown-attributes"
#pragma clang diagnostic ignored "-Wunused-parameter"
#pragma clang diagnostic ignored "-Wunused-variable"
#pragma clang diagnostic ignored "-Wunused-but-set-variable"
#pragma clang diagnostic ignored "-Wsign-compare"
#pragma clang diagnostic ignored "-Wimplicit-fallthrough"
#pragma clang diagnostic ignored "-Wunused-function"
#elif defined(__GNUC__)
#pragma GCC diagnostic ignored "-Wattributes"
#pragma GCC diagnostic ignored "-Wunused-parameter"
#pragma GCC diagnostic ignored "-Wunused-variable"
#pragma GCC diagnostic ignored "-Wunused-but-set-variable"
#pragma GCC diagnostic ignored "-Wsign-compare"
#pragma GCC diagnostic ignored "-Wimplicit-fallthrough"
#pragma GCC diagnostic ignored "-Wmaybe-uninitialized"
#pragma GCC diagnostic ignored "-Wtype-limits"
#pragma GCC diagnostic ignored "-Wunused-function"
#elif defined(_MSC_VER)
#pragma warning(disable : 5030)    // attribute is not recognized
#pragma warning(disable : 5222)    // unscoped attribute names are reserved
#pragma warning(disable : 4244)    // GLSL's implicit int / float conversions
#pragma warning(disable : 4146)    // unary minus on unsigned (GLSL defines it)
#endif

namespace xbox {
namespace {

using uint = uint32_t;

// ===================== GLSL types ==========================================
// The vector types and operations the parser's source uses, componentwise
// as in GLSL.

template <typename T, int N> struct gvec;

template <typename T> struct gvec<T, 2> {
    T x, y;
    constexpr gvec() : x(), y() {}
    constexpr explicit gvec(T s) : x(s), y(s) {}
    constexpr gvec(T a, T b) : x(a), y(b) {}
    T& operator[](uint i) { return (&x)[i]; }
    constexpr T operator[](uint i) const { return i == 0 ? x : y; }
};
template <typename T> struct gvec<T, 3> {
    T x, y, z;
    constexpr gvec() : x(), y(), z() {}
    constexpr explicit gvec(T s) : x(s), y(s), z(s) {}
    constexpr gvec(T a, T b, T c) : x(a), y(b), z(c) {}
    T& operator[](uint i) { return (&x)[i]; }
    constexpr T operator[](uint i) const { return i == 0 ? x : i == 1 ? y : z; }
};
template <typename T> struct gvec<T, 4> {
    T x, y, z, w;
    constexpr gvec() : x(), y(), z(), w() {}
    constexpr explicit gvec(T s) : x(s), y(s), z(s), w(s) {}
    constexpr gvec(T a, T b, T c, T d) : x(a), y(b), z(c), w(d) {}
    constexpr gvec(gvec<T, 3> v, T d) : x(v.x), y(v.y), z(v.z), w(d) {}
    T& operator[](uint i) { return (&x)[i]; }
    constexpr T operator[](uint i) const { return i == 0 ? x : i == 1 ? y : i == 2 ? z : w; }
};

// GLSL constructors from other component types (vec4(uvec4), vec4(bvec4), ...).
struct vec2 : gvec<float, 2> { using gvec::gvec; vec2(gvec<float, 2> v) : gvec(v) {} };
struct vec3 : gvec<float, 3> { using gvec::gvec; vec3(gvec<float, 3> v) : gvec(v) {} };
struct bvec4 : gvec<bool, 4> { using gvec::gvec; constexpr bvec4(gvec<bool, 4> v) : gvec(v) {} };
struct vec4 : gvec<float, 4> {
    using gvec::gvec;
    constexpr vec4(gvec<float, 4> v) : gvec(v) {}
    template <typename A, typename B, typename C, typename D>
    constexpr vec4(A a, B b, C c, D d) : gvec(float(a), float(b), float(c), float(d)) {}
    constexpr explicit vec4(bvec4 b) : gvec(b.x ? 1.0f : 0.0f, b.y ? 1.0f : 0.0f, b.z ? 1.0f : 0.0f, b.w ? 1.0f : 0.0f) {}
};
struct uvec2 : gvec<uint, 2> { using gvec::gvec; constexpr uvec2(gvec<uint, 2> v) : gvec(v) {} };
struct uvec3 : gvec<uint, 3> { using gvec::gvec; constexpr uvec3(gvec<uint, 3> v) : gvec(v) {} };
struct uvec4 : gvec<uint, 4> { using gvec::gvec; constexpr uvec4(gvec<uint, 4> v) : gvec(v) {} };
struct ivec4 : gvec<int, 4> { using gvec::gvec; constexpr ivec4(gvec<int, 4> v) : gvec(v) {} };

// Componentwise operators: vector op vector, vector op scalar.
#define GLSL_BINOP(OP)                                                                              \
    template <typename T, int N> constexpr gvec<T, N> operator OP(gvec<T, N> a, gvec<T, N> b) {     \
        gvec<T, N> r; for (int i = 0; i < N; ++i) r[uint(i)] = a[uint(i)] OP b[uint(i)]; return r; } \
    template <typename T, int N> constexpr gvec<T, N> operator OP(gvec<T, N> a, T s) {              \
        gvec<T, N> r; for (int i = 0; i < N; ++i) r[uint(i)] = a[uint(i)] OP s; return r; }
GLSL_BINOP(+) GLSL_BINOP(-) GLSL_BINOP(*) GLSL_BINOP(/) GLSL_BINOP(&) GLSL_BINOP(|) GLSL_BINOP(^)
GLSL_BINOP(<<) GLSL_BINOP(>>)
#undef GLSL_BINOP
template <typename T, int N> constexpr gvec<T, N> operator-(gvec<T, N> a) {
    gvec<T, N> r; for (int i = 0; i < N; ++i) r[uint(i)] = -a[uint(i)]; return r;
}
template <typename T, int N> constexpr bool operator==(gvec<T, N> a, gvec<T, N> b) {
    for (int i = 0; i < N; ++i) if (!(a[uint(i)] == b[uint(i)])) return false;
    return true;
}
template <typename T, int N> constexpr bool operator!=(gvec<T, N> a, gvec<T, N> b) { return !(a == b); }
// (The derived types: operators on their base, results converted back.)
#define GLSL_VEC_OPS(V)                                                                             \
    inline V operator+(V a, V b) { return V(gvec(a) + gvec(b)); }                                   \
    inline V operator-(V a, V b) { return V(gvec(a) - gvec(b)); }                                   \
    inline V operator*(V a, V b) { return V(gvec(a) * gvec(b)); }                                   \
    inline V operator/(V a, V b) { return V(gvec(a) / gvec(b)); }
GLSL_VEC_OPS(vec4) GLSL_VEC_OPS(vec3)
#undef GLSL_VEC_OPS
inline vec4 operator/(vec4 a, float s) { return vec4(gvec<float, 4>(a) / s); }
inline vec4 operator*(vec4 a, float s) { return vec4(gvec<float, 4>(a) * s); }
inline vec4 operator-(vec4 a) { return vec4(-gvec<float, 4>(a)); }
inline uvec4 operator^(uvec4 a, uvec4 b) { return uvec4(gvec<uint, 4>(a) ^ gvec<uint, 4>(b)); }
inline uvec4 operator&(uvec4 a, uint s) { return uvec4(gvec<uint, 4>(a) & s); }
inline uvec4 operator>>(uvec4 a, uint s) { return uvec4(gvec<uint, 4>(a) >> s); }
inline ivec4 operator^(ivec4 a, ivec4 b) { return ivec4(gvec<int, 4>(a) ^ gvec<int, 4>(b)); }

// Swizzles (nv2a_common.glsl's macros).
inline vec3 xyz_(vec4 v) { return vec3(v.x, v.y, v.z); }
inline vec4 yyyy_(vec4 v) { return vec4(v.y, v.y, v.y, v.y); }
inline vec4 zyxw_(vec4 v) { return vec4(v.z, v.y, v.x, v.w); }
inline uvec2 xy_(uvec4 v) { return uvec2(v.x, v.y); }
inline uvec2 zw_(uvec4 v) { return uvec2(v.z, v.w); }
inline void set_xy_(uvec4& v, uvec2 e) { v.x = e.x; v.y = e.y; }

// ===================== GLSL built-in functions =============================

inline float uintBitsToFloat(uint u) { float f; std::memcpy(&f, &u, 4); return f; }
inline uint floatBitsToUint(float f) { uint u; std::memcpy(&u, &f, 4); return u; }
inline int floatBitsToInt(float f) { int32_t i; std::memcpy(&i, &f, 4); return i; }
inline vec4 uintBitsToFloat(uvec4 u) { return vec4(uintBitsToFloat(u.x), uintBitsToFloat(u.y), uintBitsToFloat(u.z), uintBitsToFloat(u.w)); }
inline uvec4 floatBitsToUint(vec4 v) { return uvec4(floatBitsToUint(v.x), floatBitsToUint(v.y), floatBitsToUint(v.z), floatBitsToUint(v.w)); }
inline ivec4 floatBitsToInt(vec4 v) { return ivec4(floatBitsToInt(v.x), floatBitsToInt(v.y), floatBitsToInt(v.z), floatBitsToInt(v.w)); }

// min / max / clamp: min(x, y) = y < x ? y : x, max(x, y) = x < y ? y : x,
// clamp(x, a, b) = min(max(x, a), b) (also for floats: what a NaN gives).
inline uint min(uint a, uint b) { return b < a ? b : a; }
inline uint max(uint a, uint b) { return a < b ? b : a; }
inline int min(int a, int b) { return b < a ? b : a; }
inline int max(int a, int b) { return a < b ? b : a; }
inline float min(float a, float b) { return b < a ? b : a; }
inline float max(float a, float b) { return a < b ? b : a; }
inline uint clamp(uint x, uint a, uint b) { return min(max(x, a), b); }
inline int clamp(int x, int a, int b) { return min(max(x, a), b); }
inline float clamp(float x, float a, float b) { return min(max(x, a), b); }
inline uvec2 min(uvec2 a, uvec2 b) { return uvec2(min(a.x, b.x), min(a.y, b.y)); }
inline uvec2 max(uvec2 a, uvec2 b) { return uvec2(max(a.x, b.x), max(a.y, b.y)); }
inline uvec4 min(uvec4 a, uvec4 b) { return uvec4(min(a.x, b.x), min(a.y, b.y), min(a.z, b.z), min(a.w, b.w)); }
inline uvec4 max(uvec4 a, uvec4 b) { return uvec4(max(a.x, b.x), max(a.y, b.y), max(a.z, b.z), max(a.w, b.w)); }
inline int abs(int a) { return a < 0 ? int(0u - uint(a)) : a; }
inline float abs(float a) { return std::fabs(a); }
inline float floor(float a) { return std::floor(a); }
inline float exp2(float a) { return std::exp2(a); }
inline float log2(float a) { return std::log2(a); }
inline float inversesqrt(float a) { return 1.0f / std::sqrt(a); }
inline float ldexp(float a, int e) { return std::ldexp(a, e); }

inline int findLSB(uint v) {
    if (v == 0u) return -1;
#if defined(_MSC_VER)
    unsigned long i; _BitScanForward(&i, v); return int(i);
#else
    return __builtin_ctz(v);
#endif
}
inline int findMSB(uint v) {
    if (v == 0u) return -1;
#if defined(_MSC_VER)
    unsigned long i; _BitScanReverse(&i, v); return int(i);
#else
    return 31 - __builtin_clz(v);
#endif
}
inline uint bitCount(uint v) {
    v = v - ((v >> 1) & 0x55555555u);
    v = (v & 0x33333333u) + ((v >> 2) & 0x33333333u);
    return (((v + (v >> 4)) & 0x0F0F0F0Fu) * 0x01010101u) >> 24;
}
inline void umulExtended(uint a, uint b, uint& hi, uint& lo) {
    const uint64_t p = uint64_t(a) * uint64_t(b);
    hi = uint(p >> 32);
    lo = uint(p);
}

template <typename T> inline bvec4 lessThan(gvec<T, 4> a, gvec<T, 4> b) { return bvec4(a.x < b.x, a.y < b.y, a.z < b.z, a.w < b.w); }
template <typename T> inline bvec4 greaterThan(gvec<T, 4> a, gvec<T, 4> b) { return bvec4(a.x > b.x, a.y > b.y, a.z > b.z, a.w > b.w); }
template <typename T> inline bvec4 greaterThanEqual(gvec<T, 4> a, gvec<T, 4> b) { return bvec4(a.x >= b.x, a.y >= b.y, a.z >= b.z, a.w >= b.w); }
template <typename T> inline bvec4 equal(gvec<T, 4> a, gvec<T, 4> b) { return bvec4(a.x == b.x, a.y == b.y, a.z == b.z, a.w == b.w); }
template <typename T> inline bvec4 notEqual(gvec<T, 4> a, gvec<T, 4> b) { return bvec4(a.x != b.x, a.y != b.y, a.z != b.z, a.w != b.w); }
inline bool any(bvec4 b) { return b.x || b.y || b.z || b.w; }
inline bool all(bvec4 b) { return b.x && b.y && b.z && b.w; }
template <typename V> inline V mix(V a, V b, bvec4 s) {
    V r = a;
    for (uint i = 0; i < 4u; ++i) if (s[i]) r[i] = b[i];
    return r;
}

// ===================== Profile (XERMU_PUSHER_PROFILE=1) ====================
// Where the CPU pusher's time goes, by category (exclusive: a nested zone's
// time is its own), and the dwords it reads by kind.  TSC cycles, converted
// with the dispatches' steady-clock time.  Off: one predictable branch per
// zone.  (PROF_* in the parser's source.)
enum ProfCat : int { PC_WALK, PC_DECODE, PC_SIDE, PC_PAYLOAD, PC_SNAPSHOT, PC_CARRY, PC_2D, PC_SETUP, PC_ATTR, PC_N };
enum ProfDw : int { PD_HEADER, PD_STATE, PD_PAYLOAD, PD_SIDE, PD_N };
struct Prof {
    bool on = [] { const char* e = std::getenv("XERMU_PUSHER_PROFILE"); return e && *e == '1'; }();
    uint64_t cyc[PC_N] = {}, dw[PD_N] = {}, draws = 0, dispatches = 0, prog_runs = 0, carry_resolves = 0;
    uint64_t vreg_versions = 0, vconst_versions = 0;   // vertex state versions copied
    double ns = 0;
    int cur = PC_SETUP;
    uint64_t t0 = 0;
    std::chrono::steady_clock::time_point last_print = std::chrono::steady_clock::now();
};
Prof g_prof;
inline uint64_t prof_tsc() {
#if defined(_MSC_VER) || defined(__x86_64__) || defined(__i386__)
    return __rdtsc();
#else
    return uint64_t(std::chrono::steady_clock::now().time_since_epoch().count());
#endif
}
struct Zone {
    int prev = -1;
    explicit Zone(int cat) {
        if (!g_prof.on) return;
        uint64_t t = prof_tsc();
        g_prof.cyc[g_prof.cur] += t - g_prof.t0;
        prev = g_prof.cur; g_prof.cur = cat; g_prof.t0 = t;
    }
    ~Zone() {
        if (prev < 0) return;
        uint64_t t = prof_tsc();
        g_prof.cyc[g_prof.cur] += t - g_prof.t0;
        g_prof.cur = prev; g_prof.t0 = t;
    }
};
void prof_print() {
    static const char* cn[PC_N] = { "walk", "decode", "side", "payload", "snapshot", "carry", "2d", "setup", "attr-carry" };
    static const char* dn[PD_N] = { "header", "state", "payload", "side" };
    uint64_t tot = 0;
    for (uint64_t c : g_prof.cyc) tot += c;
    if (!tot) return;
    char line[640];
    int n = std::snprintf(line, sizeof line, "[cpu-pusher-profile] %.1f ms in %llu dispatches, %llu draws:", g_prof.ns * 1e-6,
                          (unsigned long long)g_prof.dispatches, (unsigned long long)g_prof.draws);
    for (int i = 0; i < PC_N && n < int(sizeof line); ++i)
        n += std::snprintf(line + n, sizeof line - n, " %s %.1f", cn[i], g_prof.ns * 1e-6 * double(g_prof.cyc[i]) / double(tot));
    n += std::snprintf(line + n, sizeof line - n, " | vertex state versions: registers %llu, constants %llu",
                       (unsigned long long)g_prof.vreg_versions, (unsigned long long)g_prof.vconst_versions);
    n += std::snprintf(line + n, sizeof line - n, " | program runs %llu in %llu carry resolves | dwords",
                       (unsigned long long)g_prof.prog_runs, (unsigned long long)g_prof.carry_resolves);
    for (int i = 0; i < PD_N && n < int(sizeof line); ++i)
        n += std::snprintf(line + n, sizeof line - n, " %s %llu", dn[i], (unsigned long long)g_prof.dw[i]);
    xlog::print(xlog::Level::info, "%s\n", line);
}

// ===================== The source's macros (see nv2a_common.glsl) ==========

#define NV2A_CPP
#define CONST static constexpr
#define INOUT(T) T&
#define CONST_ARRAY(T, name, n) static constexpr T name[n] = {
#define CONST_ARRAY_END }
#define XYZ(v) xyz_(v)
#define XY(v) xy_(v)
#define ZW(v) zw_(v)
#define YYYY(v) yyyy_(v)
#define ZYXW(v) zyxw_(v)
#define SET_XY(v, e) set_xy_(v, e)
#define PROF_ZONE(category) Zone zone_(category)
#define PROF_COUNT(expr) do { if (g_prof.on) g_prof.expr; } while (0)
#define PROF_METHOD(kelvin, method)                                                                  \
    const int prof_kind_ = prof_kind(kelvin, method);                                               \
    if (g_prof.on) g_prof.dw[prof_kind_ == PC_SIDE ? PD_SIDE : prof_kind_ == PC_PAYLOAD ? PD_PAYLOAD : PD_STATE]++; \
    Zone zone_(prof_kind_)
#define shared
#define PARSE_LANES 1u
#define gl_LocalInvocationIndex 0u

// ===================== The invocation ======================================

struct Parser {
    // ---- The shader's resources ----
    // A state buffer dword: reads from the host copy, writes to both.
    struct Ref {
        uint* s; ptrdiff_t delta;
        operator uint() const { return *s; }
        Ref& operator=(uint v) { *s = v; s[delta] = v; return *this; }
        Ref& operator=(const Ref& o) { return *this = uint(o); }
        Ref& operator+=(uint v) { return *this = *s + v; }
        Ref& operator-=(uint v) { return *this = *s - v; }
        Ref& operator|=(uint v) { return *this = *s | v; }
        Ref& operator&=(uint v) { return *this = *s & v; }
        Ref& operator^=(uint v) { return *this = *s ^ v; }
    };
    struct Data {
        uint* s; ptrdiff_t delta;
        Ref operator[](uint i) const { return Ref{s + i, delta}; }
    };
    struct Gpu { Data data; } gpu;
    // The state buffer as uvec4s (dword offset / 4).
    struct Ref4 {
        uint* s; ptrdiff_t delta;
        operator uvec4() const { return uvec4(s[0], s[1], s[2], s[3]); }
        Ref4& operator=(uvec4 v) {
            s[0] = v.x; s[1] = v.y; s[2] = v.z; s[3] = v.w;
            s[delta] = v.x; s[delta + 1] = v.y; s[delta + 2] = v.z; s[delta + 3] = v.w;
            return *this;
        }
    };
    struct Data4 {
        uint* s; ptrdiff_t delta;
        Ref4 operator[](uint i) const { return Ref4{s + size_t(i) * 4u, delta}; }
    };
    struct Gpu4 { Data4 data4; } gpu4;
    // RAM dwords (the index wraps at the RAM's size): reads from the RAM
    // the GPU passes see, writes also to the second image when there is
    // one (Nv2aCpuPusher::dispatch's ram_copy).
    struct RamRef {
        uint* p; uint* q;
        operator uint() const { return *p; }
        RamRef& operator=(uint v) { *p = v; if (q) *q = v; return *this; }
        RamRef& operator=(const RamRef& o) { return *this = uint(o); }
    };
    struct RamData {
        uint* d; uint* copy; uint mask;
        RamRef operator[](uint i) const { return RamRef{d + (i & mask), copy ? copy + (i & mask) : nullptr}; }
    };
    struct Ram { RamData d; } ram;
    uint frame_id = 0u;   // (the push constant)

    // GLSL's barriers and atomics: one lane.
    static void barrier() {}
    static void memoryBarrierShared() {}
    static void memoryBarrierBuffer() {}
    static uint atomicOr(uint& m, uint v) { uint o = m; m = o | v; return o; }
    static uint atomicAnd(uint& m, uint v) { uint o = m; m = o & v; return o; }
    static uint atomicAdd(uint& m, uint v) { uint o = m; m = o + v; return o; }
    static uint atomicOr(Ref m, uint v) { uint o = m; m = o | v; return o; }
    static uint atomicAnd(Ref m, uint v) { uint o = m; m = o & v; return o; }
    static uint atomicAdd(Ref m, uint v) { uint o = m; m = o + v; return o; }
    static uint atomicOr(RamRef m, uint v) { uint o = m; m = o | v; return o; }
    static uint atomicAnd(RamRef m, uint v) { uint o = m; m = o & v; return o; }
    static uint atomicAdd(RamRef m, uint v) { uint o = m; m = o + v; return o; }

    Parser(uint* shadow, uint* state, uint8_t* ram_ptr, uint ram_bytes, uint8_t* ram_copy)
        : gpu{{shadow, state - shadow}}, gpu4{{shadow, state - shadow}},
          ram{{reinterpret_cast<uint*>(ram_ptr), reinterpret_cast<uint*>(ram_copy), ram_bytes / 4u - 1u}} {}

    // ---- The per-dispatch tables, built once ----
    void cpp_draw_copy_init(uint lane);
    void cpp_method_class_init(uint lane);

    // The profile category of a general-path method (PROF_METHOD): side
    // effects the guest waits on, bulk payload (vertex data, program /
    // constant uploads), or state.
    static int prof_kind(bool kelvin, uint m) {
        if (m == 0x0050u || m == 0x0104u) return PC_SIDE;   // SET_REFERENCE, NOTIFY
        if (!kelvin) return PC_DECODE;
        if (m == NV097_GET_REPORT || m == NV097_BACK_END_WRITE_SEMAPHORE_RELEASE || m == NV097_FLIP_STALL) return PC_SIDE;
        if ((m >= NV097_SET_TRANSFORM_PROGRAM && m < NV097_SET_TRANSFORM_CONSTANT + 128u) ||
            (m >= 0x1500u && m < 0x16A0u) || (m >= NV097_ARRAY_ELEMENT16 && m < NV097_SET_TEXTURE_OFFSET))
            return PC_PAYLOAD;
        return PC_DECODE;
    }

    // ---- The parser (pushbuf_parse.glsl) ----
#include "shaders/pushbuf_parse.glsl"
};

// The tables of draw_copy_init() / method_class_init(), computed by the
// source's own functions on first use.
struct ConstTables {
    uint draw_copy[Parser::DRAW_COPY_N + Parser::DRAW_COPY_TAIL];
    uint mclass[2048u / 16u];
};
const ConstTables& const_tables(Parser& p) {
    static const ConstTables t = [&p] {
        ConstTables c = {};
        for (uint f = 0u; f < Parser::DRAW_COPY_N + Parser::DRAW_COPY_TAIL; f++) {
            uvec2 e = f < Parser::DRAW_COPY_N
                ? p.draw_copy_entry(f)
                : uvec2(Parser::DRAW_COPY_TAIL_E[f - Parser::DRAW_COPY_N].x,
                        Parser::DRAW_COPY_TAIL_E[f - Parser::DRAW_COPY_N].y / 4u);
            c.draw_copy[f] = e.x | (e.y << 16);
        }
        for (uint i = 0u; i < 2048u; i++) {
            uint m = p.method_class_of(i * 4u);
            if (m != 0u) c.mclass[i / 16u] |= m << ((i % 16u) * 2u);
        }
        return c;
    }();
    return t;
}
void Parser::cpp_draw_copy_init(uint) {
    std::memcpy(s_draw_copy, const_tables(*this).draw_copy, sizeof s_draw_copy);
}
void Parser::cpp_method_class_init(uint) {
    std::memcpy(s_mclass, const_tables(*this).mclass, sizeof s_mclass);
}

} // namespace

void Nv2aCpuPusher::dispatch(uint32_t* state, uint8_t* ram, uint32_t ram_bytes, uint32_t frame_id, uint8_t* ram_copy) {
    const bool prof = g_prof.on;
    std::chrono::steady_clock::time_point t_start;
    if (prof) { t_start = std::chrono::steady_clock::now(); g_prof.cur = PC_SETUP; g_prof.t0 = prof_tsc(); }
    if (!shadow_valid || shadow.size() != state_dwords) {
        shadow.assign(state, state + state_dwords);
        shadow_valid = true;
    } else {
        for (int i = 0; i < refresh_n; ++i)
            std::memcpy(shadow.data() + refresh[i].first, state + refresh[i].first, size_t(refresh[i].count) * 4u);
        static const bool check = [] { const char* e = std::getenv("XERMU_PUSHER_SHADOW_CHECK"); return e && *e == '1'; }();
        if (check) {
            uint32_t n = 0, first = 0;
            for (uint32_t i = 0; i < state_dwords; ++i)
                if (shadow[i] != state[i]) { if (!n++) first = i; shadow[i] = state[i]; }
            if (n) xlog::print(xlog::Level::warning, "[cpu-pusher] shadow check: %u dwords differ, first at dword %u\n", n, first);
        }
    }
    {
        // A fresh invocation: the source's globals and shared variables
        // start as in a dispatch (those without an initializer zeroed).
        alignas(Parser) static thread_local unsigned char storage[sizeof(Parser)];
        std::memset(storage, 0, sizeof storage);
        Parser* p = new (storage) Parser(shadow.data(), state, ram, ram_bytes, ram_copy);
        p->frame_id = frame_id;
        p->main();
        p->~Parser();
    }
    if (prof) {
        g_prof.cyc[g_prof.cur] += prof_tsc() - g_prof.t0;
        auto t_end = std::chrono::steady_clock::now();
        g_prof.ns += std::chrono::duration<double, std::nano>(t_end - t_start).count();
        g_prof.dispatches++;
        if (t_end - g_prof.last_print > std::chrono::seconds(2)) { prof_print(); g_prof.last_print = t_end; }
    }
}

float Nv2aCpuPusher::unorm_to_float(uint32_t v, uint32_t n) {
    Parser p(nullptr, nullptr, nullptr, 4u, nullptr);   // (the function reads no buffer)
    return p.nv_unorm_to_float(v, n);
}

} // namespace xbox
