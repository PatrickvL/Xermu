#pragma once
// ---------------------------------------------------------------------------
// nv2a_glsl_cpp.hpp — GLSL as C++: the types and built-in functions that
// let the NV2A shaders' shared GLSL files compile as C++ with GLSL's
// semantics.  Used by the CPU pusher (pushbuf_parse.glsl, whose
// source macros nv2a_cpu_pusher.cpp defines, see nv2a_common.glsl) and the
// texel decode (nv2a_texdecode.glsl, nv2a_texdecode_cpp.hpp).  Include it,
// then the GLSL source inside a struct in namespace systems::xbox::glsl (or with
// `using namespace glsl`), after defining the source's resources.
// ---------------------------------------------------------------------------
#include <cmath>
#include <cstdint>
#include <cstring>
#if defined(_MSC_VER)
#include <intrin.h>
#endif

namespace systems::inline microsoft::xbox {
// GLSL's `precise` (no contraction): C++ does not contract across the
// statements it marks (the shared sources keep one operation each).
#ifndef precise
#define precise
#endif
// GLSL's loop attribute [[dont_unroll]] (GL_EXT_control_flow_attributes):
// nothing in C++ (an empty [[]]).
#ifndef dont_unroll
#define dont_unroll
#endif

namespace glsl {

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
struct ivec4 : gvec<int, 4> {
    using gvec::gvec;
    constexpr ivec4(gvec<int, 4> v) : gvec(v) {}
    constexpr explicit ivec4(gvec<unsigned, 4> v) : gvec(int(v.x), int(v.y), int(v.z), int(v.w)) {}
};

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
// round(x): GLSL leaves the direction of a .5 to the implementation; this is
// std::round's (away from zero).  A float overload, so a shared shader's
// round(float) stays in float (no promotion to C's double round).
inline float round(float x) { return std::round(x); }
inline uvec2 min(uvec2 a, uvec2 b) { return uvec2(min(a.x, b.x), min(a.y, b.y)); }
inline uvec2 max(uvec2 a, uvec2 b) { return uvec2(max(a.x, b.x), max(a.y, b.y)); }
inline uvec4 min(uvec4 a, uvec4 b) { return uvec4(min(a.x, b.x), min(a.y, b.y), min(a.z, b.z), min(a.w, b.w)); }
inline uvec4 max(uvec4 a, uvec4 b) { return uvec4(max(a.x, b.x), max(a.y, b.y), max(a.z, b.z), max(a.w, b.w)); }
inline int abs(int a) { return a < 0 ? int(0u - uint(a)) : a; }
inline float abs(float a) { return std::fabs(a); }
inline float floor(float a) { return std::floor(a); }
inline float ceil(float a) { return std::ceil(a); }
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

// ---- Vector math of the vertex transform (nv2a_xform.glsl) ----
struct bvec3 : gvec<bool, 3> { using gvec::gvec; constexpr bvec3(gvec<bool, 3> v) : gvec(v) {} };
inline vec2 operator+(vec2 a, vec2 b) { return vec2(a.x + b.x, a.y + b.y); }
inline vec2 operator-(vec2 a, vec2 b) { return vec2(a.x - b.x, a.y - b.y); }
inline vec2 operator*(vec2 a, float s) { return vec2(a.x * s, a.y * s); }
inline vec2 operator/(vec2 a, float s) { return vec2(a.x / s, a.y / s); }
inline vec2 operator+(vec2 a, float s) { return vec2(a.x + s, a.y + s); }
inline vec3 operator*(vec3 a, float s) { return vec3(gvec<float, 3>(a) * s); }
inline vec3 operator/(vec3 a, float s) { return vec3(gvec<float, 3>(a) / s); }
inline vec3 operator+(vec3 a, float s) { return vec3(gvec<float, 3>(a) + s); }
inline vec3 operator-(vec3 a, float s) { return vec3(gvec<float, 3>(a) - s); }
inline vec3 operator*(float s, vec3 a) { return a * s; }
inline vec4 operator*(float s, vec4 a) { return a * s; }
inline vec3 operator-(vec3 a) { return vec3(-gvec<float, 3>(a)); }
inline vec3& operator+=(vec3& a, vec3 b) { return a = a + b; }
inline vec3& operator-=(vec3& a, vec3 b) { return a = a - b; }
inline vec3& operator*=(vec3& a, vec3 b) { return a = a * b; }
inline vec3& operator*=(vec3& a, float s) { return a = a * s; }
inline vec4& operator+=(vec4& a, vec4 b) { return a = a + b; }
inline float dot(vec2 a, vec2 b) { return a.x * b.x + a.y * b.y; }
inline float dot(vec3 a, vec3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
inline float dot(vec4 a, vec4 b) { return a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w; }
inline float length(vec2 v) { return std::sqrt(dot(v, v)); }
inline float length(vec3 v) { return std::sqrt(dot(v, v)); }
inline float length(vec4 v) { return std::sqrt(dot(v, v)); }
inline vec3 normalize(vec3 v) { return v * inversesqrt(dot(v, v)); }
inline vec2 normalize(vec2 v) { return v * inversesqrt(dot(v, v)); }
inline vec3 reflect(vec3 i, vec3 n) { return i - 2.0f * dot(n, i) * n; }
inline float trunc(float a) { return std::trunc(a); }
inline vec2 trunc(vec2 v) { return vec2(std::trunc(v.x), std::trunc(v.y)); }
inline float sqrt(float a) { return std::sqrt(a); }
inline float pow(float a, float b) { return std::pow(a, b); }
inline float sign(float a) { return a > 0.0f ? 1.0f : a < 0.0f ? -1.0f : 0.0f; }
inline vec3 max(vec3 a, vec3 b) { return vec3(max(a.x, b.x), max(a.y, b.y), max(a.z, b.z)); }
inline vec3 min(vec3 a, vec3 b) { return vec3(min(a.x, b.x), min(a.y, b.y), min(a.z, b.z)); }
inline vec3 clamp(vec3 v, float a, float b) { return vec3(clamp(v.x, a, b), clamp(v.y, a, b), clamp(v.z, a, b)); }
inline vec4 clamp(vec4 v, float a, float b) { return vec4(clamp(v.x, a, b), clamp(v.y, a, b), clamp(v.z, a, b), clamp(v.w, a, b)); }
inline bvec3 equal(vec3 a, vec3 b) { return bvec3(a.x == b.x, a.y == b.y, a.z == b.z); }
inline vec3 mix(vec3 a, vec3 b, bvec3 s) { return vec3(s.x ? b.x : a.x, s.y ? b.y : a.y, s.z ? b.z : a.z); }
inline float mix(float a, float b, float t) { return a * (1.0f - t) + b * t; }
inline vec3 xyz_(vec3 v) { return v; }
inline vec2 xy_(vec4 v) { return vec2(v.x, v.y); }
inline vec2 xy_(vec3 v) { return vec2(v.x, v.y); }
inline void set_xy_(vec4& v, vec2 e) { v.x = e.x; v.y = e.y; }
inline void set_xyz_(vec4& v, vec3 e) { v.x = e.x; v.y = e.y; v.z = e.z; }

} // namespace glsl
} // namespace systems::xbox
