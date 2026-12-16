// SPDX-License-Identifier: MIT
#pragma once

#include <windows.h>

#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <emmintrin.h>
#include <smmintrin.h>
#include <vector>

#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4201)
#endif

namespace fb
{

// ============================================================================
// Primitive Types & Scalar Math
// ============================================================================

using uint = unsigned int;
using u8   = unsigned char;
using s8   = signed char;
using u16  = unsigned short;
using s16  = short;
using u32  = unsigned int;
using s32  = int;
using u64  = unsigned long long;
using s64  = long long;

using PropertyId = int;

template <class T>
__forceinline T min(T a, T b)
{
    return static_cast<T>(b <= a ? b : a);
}

template <class T>
__forceinline T max(T a, T b)
{
    return static_cast<T>(a <= b ? b : a);
}

template <class T>
__forceinline T clamp(T val, T low, T high)
{
    return static_cast<T>((fb::min)((fb::max)(low, val), high));
}

template <class T>
__forceinline T lerp(T a, T b, float t)
{
    return static_cast<T>((1.0f - t) * a + t * b);
}

// ============================================================================
// SIMD Vector Types & Operations
// ============================================================================

enum EVecSwizzle
{
    k_xxxx = 0,  k_xxxy = 64, k_xxxz = 128, k_xxxw = 192,
    k_xxyx = 16, k_xxyy = 80, k_xxyz = 144, k_xxyw = 208,
    k_xxzx = 32, k_xxzy = 96, k_xxzz = 160, k_xxzw = 224,
    k_xxwx = 48, k_xxwy = 112, k_xxwz = 176, k_xxww = 240,
    k_xyxx = 4,  k_xyxy = 68, k_xyxz = 132, k_xyxw = 196,
    k_xyyx = 20, k_xyyy = 84, k_xyyz = 148, k_xyyw = 212,
    k_xyzx = 36, k_xyzy = 100, k_xyzz = 164, k_xyzw = 228,
    k_xywx = 52, k_xywy = 116, k_xywz = 180, k_xyww = 244,
    k_xzxx = 8,  k_xzxy = 72, k_xzxz = 136, k_xzxw = 200,
    k_xzyx = 24, k_xzyy = 88, k_xzyz = 152, k_xzyw = 216,
    k_xzzx = 40, k_xzzy = 104, k_xzzz = 168, k_xzzw = 232,
    k_xzwx = 56, k_xzwy = 120, k_xzwz = 184, k_xzww = 248,
    k_xwxx = 12, k_xwxy = 76, k_xwxz = 140, k_xwxw = 204,
    k_xwyx = 28, k_xwyy = 92, k_xwyz = 156, k_xwyw = 220,
    k_xwzx = 44, k_xwzy = 108, k_xwzz = 172, k_xwzw = 236,
    k_xwwx = 60, k_xwwy = 124, k_xwwz = 188, k_xwww = 252,
    k_yxxx = 1,  k_yxxy = 65, k_yxxz = 129, k_yxxw = 193,
    k_yxyx = 17, k_yxyy = 81, k_yxyz = 145, k_yxyw = 209,
    k_yxzx = 33, k_yxzy = 97, k_yxzz = 161, k_yxzw = 225,
    k_yxwx = 49, k_yxwy = 113, k_yxwz = 177, k_yxww = 241,
    k_yyxx = 5,  k_yyxy = 69, k_yyxz = 133, k_yyxw = 197,
    k_yyyx = 21, k_yyyy = 85, k_yyyz = 149, k_yyyw = 213,
    k_yyzx = 37, k_yyzy = 101, k_yyzz = 165, k_yyzw = 229,
    k_yywx = 53, k_yywy = 117, k_yywz = 181, k_yyww = 245,
    k_yzxx = 9,  k_yzxy = 73, k_yzxz = 137, k_yzxw = 201,
    k_yzyx = 25, k_yzyy = 89, k_yzyz = 153, k_yzyw = 217,
    k_yzzx = 41, k_yzzy = 105, k_yzzz = 169, k_yzzw = 233,
    k_yzwx = 57, k_yzwy = 121, k_yzwz = 185, k_yzww = 249,
    k_ywxx = 13, k_ywxy = 77, k_ywxz = 141, k_ywxw = 205,
    k_ywyx = 29, k_ywyy = 93, k_ywyz = 157, k_ywyw = 221,
    k_ywzx = 45, k_ywzy = 109, k_ywzz = 173, k_ywzw = 237,
    k_ywwx = 61, k_ywwy = 125, k_ywwz = 189, k_ywww = 253,
    k_zxxx = 2,  k_zxxy = 66, k_zxxz = 130, k_zxxw = 194,
    k_zxyx = 18, k_zxyy = 82, k_zxyz = 146, k_zxyw = 210,
    k_zxzx = 34, k_zxzy = 98, k_zxzz = 162, k_zxzw = 226,
    k_zxwx = 50, k_zxwy = 114, k_zxwz = 178, k_zxww = 242,
    k_zyxx = 6,  k_zyxy = 70, k_zyxz = 134, k_zyxw = 198,
    k_zyyx = 22, k_zyyy = 86, k_zyyz = 150, k_zyyw = 214,
    k_zyzx = 38, k_zyzy = 102, k_zyzz = 166, k_zyzw = 230,
    k_zywx = 54, k_zywy = 118, k_zywz = 182, k_zyww = 246,
    k_zzxx = 10, k_zzxy = 74, k_zzxz = 138, k_zzxw = 202,
    k_zzyx = 26, k_zzyy = 90, k_zzyz = 154, k_zzyw = 218,
    k_zzzx = 42, k_zzzy = 106, k_zzzz = 170, k_zzzw = 234,
    k_zzwx = 58, k_zzwy = 122, k_zzwz = 186, k_zzww = 250,
    k_zwxx = 14, k_zwxy = 78, k_zwxz = 142, k_zwxw = 206,
    k_zwyx = 30, k_zwyy = 94, k_zwyz = 158, k_zwyw = 222,
    k_zwzx = 46, k_zwzy = 110, k_zwzz = 174, k_zwzw = 238,
    k_zwwx = 62, k_zwwy = 126, k_zwwz = 190, k_zwww = 254,
    k_wxxx = 3,  k_wxxy = 67, k_wxxz = 131, k_wxxw = 195,
    k_wxyx = 19, k_wxyy = 83, k_wxyz = 147, k_wxyw = 211,
    k_wxzx = 35, k_wxzy = 99, k_wxzz = 163, k_wxzw = 227,
    k_wxwx = 51, k_wxwy = 115, k_wxwz = 179, k_wxww = 243,
    k_wyxx = 7,  k_wyxy = 71, k_wyxz = 135, k_wyxw = 199,
    k_wyyx = 23, k_wyyy = 87, k_wyyz = 151, k_wyyw = 215,
    k_wyzx = 39, k_wyzy = 103, k_wyzz = 167, k_wyzw = 231,
    k_wywx = 55, k_wywy = 119, k_wywz = 183, k_wyww = 247,
    k_wzxx = 11, k_wzxy = 75, k_wzxz = 139, k_wzxw = 203,
    k_wzyx = 27, k_wzyy = 91, k_wzyz = 155, k_wzyw = 219,
    k_wzzx = 43, k_wzzy = 107, k_wzzz = 171, k_wzzw = 235,
    k_wzwx = 59, k_wzwy = 123, k_wzwz = 187, k_wzww = 251,
    k_wwxx = 15, k_wwxy = 79, k_wwxz = 143, k_wwxw = 207,
    k_wwyx = 31, k_wwyy = 95, k_wwyz = 159, k_wwyw = 223,
    k_wwzx = 47, k_wwzy = 111, k_wwzz = 175, k_wwzw = 239,
    k_wwwx = 63, k_wwwy = 127, k_wwwz = 191, k_wwww = 255
};

using Vec = __m128;

__forceinline Vec  operator+(const Vec& l, const Vec& r) { return _mm_add_ps(l, r); }
__forceinline Vec  operator-(const Vec& l, const Vec& r) { return _mm_sub_ps(l, r); }
__forceinline Vec  operator*(const Vec& l, const Vec& r) { return _mm_mul_ps(l, r); }
__forceinline Vec  operator/(const Vec& l, const Vec& r) { return _mm_div_ps(l, r); }
__forceinline Vec& operator+=(Vec& l, const Vec& r) { l = _mm_add_ps(l, r); return l; }
__forceinline Vec& operator-=(Vec& l, const Vec& r) { l = _mm_sub_ps(l, r); return l; }
__forceinline Vec& operator*=(Vec& l, const Vec& r) { l = _mm_mul_ps(l, r); return l; }
__forceinline Vec& operator/=(Vec& l, const Vec& r) { l = _mm_div_ps(l, r); return l; }
__forceinline Vec  operator&(const Vec& l, const Vec& r) { return _mm_and_ps(l, r); }
__forceinline Vec  operator|(const Vec& l, const Vec& r) { return _mm_or_ps(l, r); }
__forceinline Vec  operator^(const Vec& l, const Vec& r) { return _mm_xor_ps(l, r); }
__forceinline Vec  operator==(const Vec& l, const Vec& r) { return _mm_cmpeq_ps(l, r); }
__forceinline Vec  operator+(const Vec& l, float r) { return _mm_add_ps(l, _mm_set1_ps(r)); }
__forceinline Vec  operator-(const Vec& l, float r) { return _mm_sub_ps(l, _mm_set1_ps(r)); }
__forceinline Vec  operator*(const Vec& l, float r) { return _mm_mul_ps(l, _mm_set1_ps(r)); }
__forceinline Vec  operator/(const Vec& l, float r) { return _mm_div_ps(l, _mm_set1_ps(r)); }

__forceinline Vec vec(float v) { return _mm_set1_ps(v); }
__forceinline Vec vec(float x_, float y_, float z_)
{
    Vec x = _mm_set_ss(x_);
    Vec y = _mm_set_ss(y_);
    Vec z = _mm_set_ss(z_);
    return _mm_unpacklo_ps(_mm_unpacklo_ps(x, z), y);
}
__forceinline Vec vec(float x_, float y_, float z_, float w_)
{
    Vec x = _mm_set_ss(x_);
    Vec y = _mm_set_ss(y_);
    Vec z = _mm_set_ss(z_);
    Vec w = _mm_set_ss(w_);
    return _mm_unpacklo_ps(_mm_unpacklo_ps(x, z), _mm_unpacklo_ps(y, w));
}

__forceinline Vec vecZero()     { return _mm_setzero_ps(); }
__forceinline Vec vecQuarter()  { return _mm_set1_ps(0.25f); }
__forceinline Vec vecHalf()     { return _mm_set1_ps(0.5f); }
__forceinline Vec vecOne()      { return _mm_set1_ps(1.0f); }
__forceinline Vec vecMinusOne() { return _mm_set1_ps(-1.0f); }
__forceinline Vec vecEpsilon()  { return _mm_set1_ps(1.1920929e-7f); }
__forceinline Vec vecUnitX()    { return _mm_setr_ps(1.0f, 0.0f, 0.0f, 0.0f); }
__forceinline Vec vecUnitY()    { return _mm_setr_ps(0.0f, 1.0f, 0.0f, 0.0f); }
__forceinline Vec vecUnitZ()    { return _mm_setr_ps(0.0f, 0.0f, 1.0f, 0.0f); }
__forceinline Vec vecUnitW()    { return _mm_setr_ps(0.0f, 0.0f, 0.0f, 1.0f); }

__forceinline bool VecIsTrue(const Vec& v)    { return _mm_movemask_ps(v) == 0xF; }
__forceinline bool VecIsTrueAny(const Vec& v) { return _mm_movemask_ps(v) != 0; }
__forceinline bool VecIsTrueXYZ(const Vec& v) { return (_mm_movemask_ps(v) & 0x7) == 0x7; }

__forceinline Vec VecAdd(const Vec& l, const Vec& r)    { return _mm_add_ps(l, r); }
__forceinline Vec VecSub(const Vec& l, const Vec& r)    { return _mm_sub_ps(l, r); }
__forceinline Vec VecMul(const Vec& l, const Vec& r)    { return _mm_mul_ps(l, r); }
__forceinline Vec VecDiv(const Vec& l, const Vec& r)    { return _mm_div_ps(l, r); }
__forceinline Vec VecAnd(const Vec& l, const Vec& r)    { return _mm_and_ps(l, r); }
__forceinline Vec VecAndNot(const Vec& l, const Vec& r) { return _mm_andnot_ps(l, r); }
__forceinline Vec VecOr(const Vec& l, const Vec& r)     { return _mm_or_ps(l, r); }
__forceinline Vec VecXor(const Vec& l, const Vec& r)    { return _mm_xor_ps(l, r); }
__forceinline Vec VecMin(const Vec& a, const Vec& b)    { return _mm_min_ps(a, b); }
__forceinline Vec VecMax(const Vec& a, const Vec& b)    { return _mm_max_ps(a, b); }
__forceinline Vec VecClamp(const Vec& v, const Vec& lo, const Vec& hi) { return VecMin(VecMax(v, lo), hi); }

template <EVecSwizzle InMask>
__forceinline Vec VecShuffle(const Vec& v)
{
    return _mm_castsi128_ps(_mm_shuffle_epi32(_mm_castps_si128(v), InMask));
}

template <EVecSwizzle InMask>
__forceinline Vec VecShuffle(const Vec& v1, const Vec& v2)
{
    return _mm_shuffle_ps(v1, v2, InMask);
}

__forceinline float VecToFloat(const Vec& v) { return _mm_cvtss_f32(v); }

__forceinline Vec VecSelect(const Vec& valIfTrue, const Vec& valIfFalse, const Vec& condition)
{
    return _mm_xor_ps(_mm_and_ps(_mm_xor_ps(valIfTrue, valIfFalse), condition), valIfFalse);
}

__forceinline Vec VecLerp(const Vec& a, const Vec& b, const Vec& t)
{
    return VecAdd(VecSub(a, VecMul(a, t)), VecMul(b, t));
}

__forceinline Vec VecLerp(const Vec& a, const Vec& b, float t)
{
    return VecLerp(a, b, vec(t));
}

__forceinline Vec VecRecipEstX(const Vec& r)
{
    Vec v = _mm_rcp_ss(r);
    return VecShuffle<k_xxxx>(v, v);
}

__forceinline Vec VecRecipX(const Vec& r)
{
    Vec rcp = VecRecipEstX(r);
    Vec nr0 = VecAdd(VecMul(VecSub(vecOne(), VecMul(r, rcp)), rcp), rcp);
    Vec nr1 = VecAdd(VecMul(VecSub(vecOne(), VecMul(r, nr0)), nr0), nr0);
    return VecSelect(nr1, rcp, _mm_cmpeq_ps(nr0, nr0));
}

__forceinline Vec VecDot3(const Vec& a, const Vec& b)
{
    Vec mul = _mm_mul_ps(a, b);
    return VecShuffle<k_xxxx>(mul) + VecShuffle<k_yyyy>(mul) + VecShuffle<k_zzzz>(mul);
}

__forceinline Vec VecDot4(const Vec& a, const Vec& b)
{
    Vec mul = _mm_mul_ps(a, b);
    Vec v0 = VecShuffle<k_yxwz>(mul) + mul;
    return VecShuffle<k_zwxy>(v0) + v0;
}

__forceinline float VecDot3ToFloat(const Vec& a, const Vec& b) { return VecToFloat(VecDot3(a, b)); }
__forceinline Vec   VecDistanceBetween(const Vec& a, const Vec& b) { Vec d = VecSub(a, b); return VecDot3(d, d); }

struct Vec2
{
    using Vec2Ref = const Vec2&;

    union
    {
        struct { float x, y; };
        float data[2];
    };

    Vec2() : x(0.0f), y(0.0f) {}
    explicit Vec2(float in) : x(in), y(in) {}
    Vec2(float inX, float inY) : x(inX), y(inY) {}
    Vec2(const Vec2&) = default;
    Vec2& operator=(const Vec2&) = default;

    Vec2 operator+(Vec2Ref b) const { return Vec2(x + b.x, y + b.y); }
    Vec2 operator-(Vec2Ref b) const { return Vec2(x - b.x, y - b.y); }
    Vec2 operator*(float b) const   { return Vec2(x * b, y * b); }
};
static_assert(sizeof(Vec2) == 0x8, "Wrong Vec2 size!");
using Vec2Ref = Vec2::Vec2Ref;

struct alignas(16) Vec3
{
    using Vec3Ref = const Vec3&;

    union
    {
        __m128 simdValue;
        struct { float x, y, z, pad; };
        float data[4];
    };

    Vec3() : simdValue(_mm_setzero_ps()) {}
    Vec3(float in) : simdValue(_mm_set1_ps(in)) {}
    Vec3(float inX, float inY, float inZ) : simdValue(_mm_setr_ps(inX, inY, inZ, 0.0f)) {}
    Vec3(const Vec3& v) : simdValue(v.simdValue) {}
    Vec3(const __m128& simdIn) : simdValue(simdIn) {}
    Vec3& operator=(const Vec3& v) { simdValue = v.simdValue; return *this; }

    float& operator[](int i) { return data[i]; }
    float  operator[](int i) const { return data[i]; }

    Vec3  operator+(const Vec3& b) const { return Vec3(_mm_add_ps(simdValue, b.simdValue)); }
    Vec3& operator+=(const Vec3& b)      { simdValue = _mm_add_ps(simdValue, b.simdValue); return *this; }
    Vec3  operator-(const Vec3& b) const { return Vec3(_mm_sub_ps(simdValue, b.simdValue)); }
    Vec3& operator-=(const Vec3& b)      { simdValue = _mm_sub_ps(simdValue, b.simdValue); return *this; }
    Vec3  operator*(const Vec3& b) const { return Vec3(_mm_mul_ps(simdValue, b.simdValue)); }
    Vec3  operator*(float s) const       { return Vec3(_mm_mul_ps(simdValue, _mm_set1_ps(s))); }
    Vec3& operator*=(const Vec3& b)      { simdValue = _mm_mul_ps(simdValue, b.simdValue); return *this; }
    Vec3  operator/(const Vec3& b) const { return Vec3(_mm_div_ps(simdValue, b.simdValue)); }
    Vec3& operator/=(const Vec3& b)      { simdValue = _mm_div_ps(simdValue, b.simdValue); return *this; }

    __forceinline float lengthSq() const { return VecDot3ToFloat(simdValue, simdValue); }
    __forceinline float length() const   { return std::sqrt(lengthSq()); }
    __forceinline float distanceSq(const Vec3& other) const { return (*this - other).lengthSq(); }

    operator __m128() const { return simdValue; }
};
static_assert(sizeof(Vec3) == 0x10, "Wrong Vec3 size!");
using Vec3Ref = Vec3::Vec3Ref;

struct alignas(16) Vec4
{
    using Vec4Ref = const Vec4&;

    union
    {
        __m128 simdValue;
        struct { float x, y, z, w; };
        float data[4];
    };

    Vec4() : simdValue(_mm_setzero_ps()) {}
    Vec4(float in) : simdValue(_mm_set1_ps(in)) {}
    Vec4(float inX, float inY, float inZ) : simdValue(_mm_setr_ps(inX, inY, inZ, 0.0f)) {}
    Vec4(float inX, float inY, float inZ, float inW) : simdValue(_mm_setr_ps(inX, inY, inZ, inW)) {}
    Vec4(const Vec4& v) : simdValue(v.simdValue) {}
    Vec4(const __m128& simdIn) : simdValue(simdIn) {}
    Vec4& operator=(const Vec4& v) { simdValue = v.simdValue; return *this; }

    float& operator[](int i) { return data[i]; }
    float  operator[](int i) const { return data[i]; }

    Vec4  operator+(const Vec4& b) const { return Vec4(_mm_add_ps(simdValue, b.simdValue)); }
    Vec4& operator+=(const Vec4& b)      { simdValue = _mm_add_ps(simdValue, b.simdValue); return *this; }
    Vec4  operator-(const Vec4& b) const { return Vec4(_mm_sub_ps(simdValue, b.simdValue)); }
    Vec4& operator-=(const Vec4& b)      { simdValue = _mm_sub_ps(simdValue, b.simdValue); return *this; }
    Vec4  operator*(const Vec4& b) const { return Vec4(_mm_mul_ps(simdValue, b.simdValue)); }
    Vec4  operator*(float s) const       { return Vec4(_mm_mul_ps(simdValue, _mm_set1_ps(s))); }
    Vec4& operator*=(const Vec4& b)      { simdValue = _mm_mul_ps(simdValue, b.simdValue); return *this; }
    Vec4  operator/(const Vec4& b) const { return Vec4(_mm_div_ps(simdValue, b.simdValue)); }
    Vec4& operator/=(const Vec4& b)      { simdValue = _mm_div_ps(simdValue, b.simdValue); return *this; }

    operator __m128() const { return simdValue; }
};
static_assert(sizeof(Vec4) == 0x10, "Wrong Vec4 size!");
using Vec4Ref = Vec4::Vec4Ref;

struct LinearTransform;

struct alignas(16) Quat
{
    using QuatRef = const Quat&;

    Vec4 vec;

    Quat() : vec(vecUnitW()) {}
    Quat(Vec4Ref v) : vec(v) {}
    Quat(const __m128& v) : vec(v) {}
    Quat(float x, float y, float z, float w) : vec(x, y, z, w) {}
    Quat(Vec3Ref axis, float radians)
    {
        float angSin = std::sin(radians * 0.5f);
        float angCos = std::cos(radians * 0.5f);
        vec = _mm_insert_ps(_mm_mul_ps(axis.simdValue, _mm_set1_ps(angSin)), _mm_set1_ps(angCos), 0b00'11'0000);
    }
    explicit Quat(const LinearTransform& t);
};
static_assert(sizeof(Quat) == 0x10, "Wrong Quat size!");
using QuatRef = Quat::QuatRef;

__forceinline float dot(QuatRef q0, QuatRef q1)
{
    return VecToFloat(VecDot4(q0.vec, q1.vec));
}

__forceinline Quat normalize(QuatRef q)
{
    Vec d = VecDot4(q.vec, q.vec);
    float lenSq = VecToFloat(d);
    if (!(lenSq > 1e-12f) || !std::isfinite(lenSq))
    {
        return Quat();
    }
    return Quat(_mm_mul_ps(q.vec.simdValue, _mm_set1_ps(1.0f / std::sqrt(lenSq))));
}

__forceinline Quat::Quat(const LinearTransform& t)
{
    auto native = reinterpret_cast<Quat*(__fastcall*)(Quat*, const LinearTransform&)>(0x140134690);
    native(this, t);
    *this = normalize(*this);
}

// Shortest-path spherical linear interpolation with antipodal hemisphere check
// and normalized-lerp fallback near 0 degrees to prevent sin(0) / acos(>1) NaNs.
__forceinline Quat slerp(QuatRef q0, QuatRef q1, float t)
{
    float d = dot(q0, q1);
    float sign = (d < 0.0f) ? -1.0f : 1.0f;
    float cosTheta = fb::clamp(d * sign, 0.0f, 1.0f);

    if (cosTheta > 0.9995f)
    {
        float a = 1.0f - t;
        float b = t * sign;
        Vec interp = _mm_add_ps(_mm_mul_ps(q0.vec.simdValue, _mm_set1_ps(a)),
                                _mm_mul_ps(q1.vec.simdValue, _mm_set1_ps(b)));
        return normalize(Quat(interp));
    }

    float theta = std::acos(cosTheta);
    float invSin = 1.0f / std::sin(theta);
    float a = std::sin(theta * (1.0f - t)) * invSin;
    float b = std::sin(theta * t) * invSin * sign;

    Vec interp = _mm_add_ps(_mm_mul_ps(q0.vec.simdValue, _mm_set1_ps(a)),
                            _mm_mul_ps(q1.vec.simdValue, _mm_set1_ps(b)));
    return Quat(interp);
}

struct alignas(16) LinearTransform
{
    enum IdentityType  { Identity };
    enum RotationAxisX { RotateX };
    enum RotationAxisY { RotateY };
    enum RotationAxisZ { RotateZ };

    Vec3 left;
    Vec3 up;
    Vec3 forward;
    Vec3 trans;

    LinearTransform() = default;

    explicit LinearTransform(IdentityType)
    {
        Vec one = _mm_set_ss(1.0f);
        left    = one;
        up      = VecShuffle<k_yxyy>(one);
        forward = VecShuffle<k_yyxy>(one);
        trans   = VecShuffle<k_yyyx>(one);
    }

    LinearTransform(RotationAxisX, float radians)
    {
        float c = std::cos(radians);
        float s = std::sin(radians);
        left    = vec(1.0f, 0.0f, 0.0f);
        up      = vec(0.0f, c, s);
        forward = vec(0.0f, -s, c);
        trans   = vecZero();
    }

    LinearTransform(RotationAxisY, float radians)
    {
        float c = std::cos(radians);
        float s = std::sin(radians);
        left    = vec(c, 0.0f, -s);
        up      = vec(0.0f, 1.0f, 0.0f);
        forward = vec(s, 0.0f, c);
        trans   = vecZero();
    }

    LinearTransform(RotationAxisZ, float radians)
    {
        float c = std::cos(radians);
        float s = std::sin(radians);
        left    = vec(c, s, 0.0f);
        up      = vec(-s, c, 0.0f);
        forward = vec(0.0f, 0.0f, 1.0f);
        trans   = vecZero();
    }

    LinearTransform(const LinearTransform&) = default;
    LinearTransform& operator=(const LinearTransform&) = default;

    LinearTransform(Vec3Ref inLeft, Vec3Ref inUp, Vec3Ref inForward, Vec3Ref inTrans)
        : left(inLeft), up(inUp), forward(inForward), trans(inTrans)
    {
    }

    LinearTransform(const Quat& r, Vec3Ref t)
    {
        Vec quat = r.vec;
        Vec dotVec = VecDot4(quat, quat);
        float dot4 = VecToFloat(dotVec);
        if (!(dot4 > 1e-12f) || !std::isfinite(dot4))
        {
            Vec one = _mm_set_ss(1.0f);
            left    = one;
            up      = VecShuffle<k_yxyy>(one);
            forward = VecShuffle<k_yyxy>(one);
            trans   = t;
            return;
        }
        Vec xyz_2 = VecMul(VecRecipX(dotVec), VecAdd(quat, quat));
        Vec quatYZX = VecShuffle<k_yzxy>(quat);
        Vec quatW = VecShuffle<k_wwww>(quat);
        Vec quatZXY = VecShuffle<k_zxyz>(quat);
        Vec yzx_2 = VecShuffle<k_yzxy>(xyz_2);
        Vec zxy_2 = VecShuffle<k_zxyz>(xyz_2);
        Vec v0 = VecMul(yzx_2, quatYZX);
        Vec v1 = VecMul(yzx_2, quatW);
        Vec v2 = VecMul(quatYZX, xyz_2);
        v0 = VecSub(VecSub(vecOne(), v0), VecMul(quatZXY, zxy_2));
        v1 = VecAdd(v1, VecMul(quatZXY, xyz_2));
        v2 = VecSub(v2, VecMul(zxy_2, quatW));
        left    = VecShuffle<k_xyzw>(_mm_move_ss(v1, v0), v2);
        up      = VecShuffle<k_xyzw>(_mm_move_ss(v0, v2), v1);
        forward = VecShuffle<k_xyzw>(_mm_move_ss(v2, v1), v0);
        trans   = t;
    }

    __forceinline LinearTransform operator*(const LinearTransform& T) const
    {
        Vec aRow0 = VecShuffle<k_xxxx>(left);
        Vec aRow1 = VecShuffle<k_xxxx>(up);
        Vec aRow2 = VecShuffle<k_xxxx>(forward);
        Vec aRow3 = VecShuffle<k_xxxx>(trans);

        Vec outRow0 = VecMul(aRow0, T.left);
        Vec outRow1 = VecMul(aRow1, T.left);
        Vec outRow2 = VecMul(aRow2, T.left);
        Vec outRow3 = VecAdd(VecMul(aRow3, T.left), T.trans);

        aRow0 = VecShuffle<k_yyyy>(left);
        aRow1 = VecShuffle<k_yyyy>(up);
        aRow2 = VecShuffle<k_yyyy>(forward);
        aRow3 = VecShuffle<k_yyyy>(trans);

        outRow0 = VecAdd(VecMul(aRow0, T.up), outRow0);
        outRow1 = VecAdd(VecMul(aRow1, T.up), outRow1);
        outRow2 = VecAdd(VecMul(aRow2, T.up), outRow2);
        outRow3 = VecAdd(VecMul(aRow3, T.up), outRow3);

        aRow0 = VecShuffle<k_zzzz>(left);
        aRow1 = VecShuffle<k_zzzz>(up);
        aRow2 = VecShuffle<k_zzzz>(forward);
        aRow3 = VecShuffle<k_zzzz>(trans);

        outRow0 = VecAdd(VecMul(aRow0, T.forward), outRow0);
        outRow1 = VecAdd(VecMul(aRow1, T.forward), outRow1);
        outRow2 = VecAdd(VecMul(aRow2, T.forward), outRow2);
        outRow3 = VecAdd(VecMul(aRow3, T.forward), outRow3);

        return LinearTransform(outRow0, outRow1, outRow2, outRow3);
    }

    __forceinline bool operator==(const LinearTransform& T) const
    {
        Vec maskLeft  = _mm_cmpeq_ps(left, T.left);
        Vec maskUp    = _mm_cmpeq_ps(up, T.up);
        Vec maskFwd   = _mm_cmpeq_ps(forward, T.forward);
        Vec maskTrans = _mm_cmpeq_ps(trans, T.trans);
        Vec compMask  = VecAnd(VecAnd(maskLeft, maskUp), VecAnd(maskFwd, maskTrans));
        return (_mm_movemask_ps(compMask) & 0x7) == 0x7;
    }

    __forceinline bool operator!=(const LinearTransform& T) const
    {
        return !(*this == T);
    }
};
static_assert(sizeof(LinearTransform) == 0x40, "Wrong LinearTransform size!");

__forceinline bool IsFiniteVec3(const Vec3& v) noexcept
{
    return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
}

__forceinline bool IsFiniteQuat(const Quat& q) noexcept
{
    return std::isfinite(q.vec.x) && std::isfinite(q.vec.y) &&
           std::isfinite(q.vec.z) && std::isfinite(q.vec.w);
}

__forceinline bool IsFiniteLinearTransform(const LinearTransform& t) noexcept
{
    return IsFiniteVec3(t.left) && IsFiniteVec3(t.up) &&
           IsFiniteVec3(t.forward) && IsFiniteVec3(t.trans);
}

__forceinline float SanitizeFinite(float v, float fallback = 0.0f) noexcept
{
    return std::isfinite(v) ? v : fallback;
}

__forceinline Vec3 invRotate(Vec3Ref u, const LinearTransform& T)
{
    Vec s = VecRecipX(VecDot3(T.left, T.left));
    Vec uByLeft = VecMul(u, T.left);
    Vec uByUp   = VecMul(u, T.up);
    Vec uByFwd  = VecMul(u, T.forward);
    Vec xyxy = VecShuffle<k_xyxy>(uByLeft, uByUp);
    Vec zwzw = VecShuffle<k_zwzw>(uByLeft, uByUp);
    Vec rot  = VecShuffle<k_xzxx>(xyxy, uByFwd);
    rot = VecAdd(rot, VecShuffle<k_ywyy>(xyxy, uByFwd));
    rot = VecAdd(rot, VecShuffle<k_xzzz>(zwzw, uByFwd));
    return VecMul(rot, s);
}

__forceinline LinearTransform lerp(const LinearTransform& T0, const LinearTransform& T1, float t)
{
    auto native = reinterpret_cast<LinearTransform*(__fastcall*)(LinearTransform*, const LinearTransform&, const LinearTransform&, float)>(0x140139110);
    LinearTransform out;
    native(&out, T0, T1, t);
    return out;
}

// ============================================================================
// Enums & Core Definitions
// ============================================================================

enum Realm
{
    Realm_Client,
    Realm_Server,
    Realm_ClientAndServer,
    Realm_None,
    Realm_Pipeline
};

enum SubRealm
{
    SubRealm_All,
    SubRealm_LocalPlayer,
    SubRealm_RemotePlayer
};

enum EntityCreatorType
{
    EntityCreatorType_Unknown,
    EntityCreatorType_Level,
    EntityCreatorType_Spawner,
    EntityCreatorType_Owner,
    EntityCreatorType_Ghost
};

enum UpdatePass
{
    UpdatePass_PreSim,
    UpdatePass_PostSim,
    UpdatePass_PostFrame,
    UpdatePass_FrameInterpolation,
    UpdatePass_PreInput,
    UpdatePass_PreFrame,
    UpdatePass_PreAnimation,
    UpdatePass_AnimationAttach,
    UpdatePass_PostAnimation,
    UpdatePass_Count
};

enum RadiosityTypeOverride
{
    RadiosityTypeOverride_None,
    RadiosityTypeOverride_Dynamic,
    RadiosityTypeOverride_LightProbe,
    RadiosityTypeOverride_TerrainProjected
};

enum FOVTransitionType
{
    FOVTransitionType_Linear,
    FOVTransitionType_Smooth,
    FOVTransitionType_Count
};

enum RpcDirection
{
    RpcDirectionClientToServer,
    RpcDirectionServerToClient
};

// ============================================================================
// Reflection, Strings, Arrays & WeakPtr
// ============================================================================

class ModuleInfo;
struct AttributeSpec {};

struct MemberInfoFlags
{
    u16 flagBits;

    enum
    {
        kMemberTypeMask    = 3,
        kTypeCategoryShift = 2,
        kTypeCategoryMask  = 3,
        kTypeCodeShift     = 4,
        kTypeCodeMask      = 31,
        kMetadata          = 1 << 11,
        kHomogeneous       = 1 << 12,
        kAlwaysPersist     = 1 << 13,
        kExposed           = 1 << 13,
        kLayoutImmutable   = 1 << 14,
        kBlittable         = 1 << 15
    };

    u16 getTypeCategory() const { return (flagBits >> kTypeCategoryShift) & kTypeCategoryMask; }
    u16 getTypeCode() const     { return (flagBits >> kTypeCodeShift) & kTypeCodeMask; }
};

class TypeInfo;

class MemberInfo
{
public:
    struct MemberInfoData
    {
        const char* name;
        MemberInfoFlags flags;
    };

    const char* getName() const { return m_infoData ? getMemberInfoData()->name : nullptr; }
    MemberInfoFlags getFlags() const { return getMemberInfoData()->flags; }

protected:
    const void* getInfoData() const { return m_infoData; }
    const MemberInfoData* getMemberInfoData() const { return reinterpret_cast<const MemberInfoData*>(m_infoData); }

    const void* m_infoData;
};

struct FieldInfoData
{
    const char* name;
    MemberInfoFlags flags;
    u16 fieldOffset;
    TypeInfo* fieldTypePtr;
};
static_assert(offsetof(FieldInfoData, fieldOffset) == 0x0A, "Wrong FieldInfoData::fieldOffset offset!");
static_assert(sizeof(FieldInfoData) == 0x18, "Wrong FieldInfoData size!");

class TypeInfo : public MemberInfo
{
public:
    struct TypeInfoData
    {
        const char* name;
        MemberInfoFlags flags;
        u16 totalSize;
        u32 pad0C;
        ModuleInfo* module;
        u8 alignment;
        u8 fieldCount;
        u8 pad1A;
        u8 pad1B;
        u32 pad1C;
    };
    static_assert(offsetof(TypeInfoData, totalSize) == 0x0A, "Wrong TypeInfoData::totalSize offset!");
    static_assert(offsetof(TypeInfoData, fieldCount) == 0x19, "Wrong TypeInfoData::fieldCount offset!");
    static_assert(sizeof(TypeInfoData) == 0x20, "Wrong TypeInfoData size!");

    u16 getSize() const       { return getTypeInfoData()->totalSize; }
    u8  getFieldCount() const { return getTypeInfoData()->fieldCount; }
    const TypeInfoData* getTypeInfoData() const { return reinterpret_cast<const TypeInfoData*>(m_infoData); }

    TypeInfo* m_pNext;
    u16 m_runtimeId;
    u16 m_flags;
};

struct ClassInfoData
{
    TypeInfo::TypeInfoData basicInfo;
    class ClassInfo* superClass;
    void* createFun;
    FieldInfoData* fields;
};
static_assert(offsetof(ClassInfoData, superClass) == 0x20, "Wrong ClassInfoData::superClass offset!");
static_assert(offsetof(ClassInfoData, createFun) == 0x28, "Wrong ClassInfoData::createFun offset!");
static_assert(offsetof(ClassInfoData, fields) == 0x30, "Wrong ClassInfoData::fields offset!");
static_assert(sizeof(ClassInfoData) == 0x38, "Wrong ClassInfoData size!");

class ClassInfo : public TypeInfo
{
public:
    const ClassInfoData* getClassInfoData() const { return reinterpret_cast<const ClassInfoData*>(m_infoData); }
    ClassInfo* getSuperClass() const { return m_super; }
    void* getDefaultInstance() const { return m_defaultInstance; }

private:
    ClassInfo* m_super;
    void* m_defaultInstance;
    u16 m_classId;
    u16 m_lastSubClassId;
    u16 m_pad;
    u16 m_pad2;
    ClassInfo* m_firstDerivedClass;
    ClassInfo* m_nextSiblingClass;
    void** m_fieldInfos;
    u32 m_totalFieldCount;
};

struct ITypedObject
{
public:
    TypeInfo* getType() const
    {
        using Fn = TypeInfo*(__fastcall*)(const ITypedObject*);
        return (__vftable && __vftable[0]) ? reinterpret_cast<Fn>(__vftable[0])(this) : nullptr;
    }

protected:
    void** __vftable;
};

class DataContainer : public ITypedObject
{
protected:
    union
    {
        struct
        {
            u16 m_refCnt; // +0x08: low 16 bits, verified via fb::DataContainer::release (0x14015CD50)
            u16 m_flags;  // +0x0A: high 16 bits (0x0100=hasGuidPrefix, 0x0800=destroyed, 0x2000=inPlace)
        };
        u32 m_refCountAndId;
    };
};

class String
{
public:
    const char* c_str() const { return m_chars; }

private:
    char* m_chars;
};

// Frostbite fb::Array<T>: pointer to element 0; uint32 count sits at ((int32_t*)m_firstElement)[-1].
template <typename T>
class Array
{
public:
    T* data() { return m_firstElement; }
    const T* data() const { return m_firstElement; }
    s32 size() const
    {
        if (!m_firstElement)
        {
            return 0;
        }
        return *(reinterpret_cast<const s32*>(m_firstElement) - 1);
    }

private:
    T* m_firstElement;
};

class WeakToken
{
public:
    void* realptr() const { return m_realptr; }

private:
    void* m_realptr;
    volatile int m_refcount;
};

class WeakPtrBase
{
public:
    const void* get() const
    {
        if (m_token)
        {
            if (uintptr_t realptr = reinterpret_cast<uintptr_t>(m_token->realptr()))
            {
                return reinterpret_cast<const void*>(realptr - sizeof(uintptr_t));
            }
        }
        return nullptr;
    }

    bool isValid() const { return m_token && m_token->realptr(); }

protected:
    WeakToken* m_token;
};

template <typename T>
class ConstWeakPtr : public WeakPtrBase
{
public:
    const T* get() const { return static_cast<const T*>(WeakPtrBase::get()); }
};

template <typename T>
class WeakPtr : public ConstWeakPtr<T>
{
public:
    T* get() const { return const_cast<T*>(static_cast<const T*>(WeakPtrBase::get())); }
};

// ============================================================================
// Memory Arena
// ============================================================================

class MemoryArena
{
public:
    void* alloc(size_t size, size_t alignment) const
    {
        auto native = reinterpret_cast<void*(__fastcall*)(const MemoryArena*, size_t, size_t)>(0x140146020);
        return native(this, size, alignment);
    }

protected:
    u32 m_arenaType;
    uint m_flags;
};

extern MemoryArena* s_levelArena;

// ============================================================================
// Property Readers & Writers
// ============================================================================

struct CacheData
{
    void callListeners(bool isFirstTimeWritten)
    {
        auto native = reinterpret_cast<void(__fastcall*)(CacheData*, bool)>(0x140150CB0);
        native(this, isFirstTimeWritten);
    }

    enum
    {
        IsValueWritten   = 1 << 0,
        IsValueSet       = 1 << 1,
        ValuePointerMask = -4
    };

    template <class T>
    void setValue(const T* sourceValue, uint valueFlags)
    {
        T* rawPtr = reinterpret_cast<T*>(value & uintptr_t(ValuePointerMask));
        bool isFirstTimeWritten = (value & IsValueWritten) == 0;
        value |= valueFlags | IsValueSet;
        *rawPtr = *sourceValue;
        callListeners(isFirstTimeWritten);
    }

    uintptr_t value;
    uintptr_t listener;
    union
    {
        PropertyId listenerName;
        uint listenerCount;
    };
    uintptr_t typeInfo;
};

class PropertyReaderBase
{
public:
    bool hasConnection() const      { return m_cache != nullptr; }
    bool hasConnectionValue() const { return m_cache && (m_cache->value & CacheData::IsValueWritten) != 0; }

protected:
    const void* getInternal() const
    {
        if (!m_cache || !m_cache->value || (m_cache->value & CacheData::IsValueWritten) == 0)
        {
            return m_defaultValue;
        }
        return reinterpret_cast<const void*>(m_cache->value & uintptr_t(CacheData::ValuePointerMask));
    }

    CacheData* m_cache = nullptr;
    const void* m_defaultValue = nullptr;
};

template <typename FieldType>
class PropertyReader : public PropertyReaderBase
{
public:
    const FieldType& get() const { return *static_cast<const FieldType*>(PropertyReaderBase::getInternal()); }
};

class PropertyWriterBase
{
public:
    bool hasOutgoingConnections() const { return m_cache != nullptr; }
    bool hasValue() const { return m_cache && (m_cache->value & CacheData::IsValueWritten) != 0; }

protected:
    CacheData* m_cache = nullptr;
};

template <typename FieldType>
class PropertyWriter : public PropertyWriterBase
{
public:
    PropertyWriter() { m_cache = nullptr; }

    void operator=(const FieldType& newValue)
    {
        if (!m_cache)
        {
            return;
        }
        m_cache->setValue(&newValue, CacheData::IsValueWritten);
    }

    const FieldType& get() const
    {
        return *reinterpret_cast<const FieldType*>(m_cache->value & uintptr_t(CacheData::ValuePointerMask));
    }
};

struct IProxySource;

class ProxyPropertyWriterBase
{
protected:
    void** __vftable = nullptr;
    IProxySource* m_source = nullptr;
    PropertyId m_propertyId = 0;
    uint m_index = 0;
};
static_assert(sizeof(ProxyPropertyWriterBase) == 0x18, "Wrong ProxyPropertyWriterBase size!");

template <typename FieldType>
class ProxyPropertyWriter : public ProxyPropertyWriterBase
{
public:
    ProxyPropertyWriter();
    void operator=(const FieldType& value);

    __forceinline const FieldType& get() const { return m_value; }
    __forceinline FieldType get() { return m_value; }

private:
    FieldType m_value{};
    PropertyWriter<FieldType> m_writer{};
};

template <>
ProxyPropertyWriter<float>::ProxyPropertyWriter();
template <>
void ProxyPropertyWriter<float>::operator=(const float& value);

template <>
ProxyPropertyWriter<LinearTransform>::ProxyPropertyWriter();
template <>
void ProxyPropertyWriter<LinearTransform>::operator=(const LinearTransform& value);

template <typename FieldType>
inline ProxyPropertyWriter<FieldType>::ProxyPropertyWriter() = default;

// ============================================================================
// Assets, Blueprints, Entities & Components
// ============================================================================

class GameDataContainer : public DataContainer {};

class DataBusPeer : public GameDataContainer
{
public:
    uint getFlags() const { return m_flags; }

protected:
    uint m_flags;
};

class Asset : public DataContainer
{
public:
    const char* getAssetName() const { return m_name.c_str(); }

protected:
    String m_name;
};

struct PropertyConnection
{
    DataContainer* source;
    DataContainer* target;
    s32 sourceFieldId;
    s32 targetFieldId;
    bool shouldNetworkValue;
};
static_assert(sizeof(PropertyConnection) == 0x20, "Wrong PropertyConnection size!");

struct LinkConnection
{
    DataContainer* source;
    DataContainer* target;
    s32 sourceFieldId;
    s32 targetFieldId;
};

class DynamicDataContainer : public DataContainer
{
protected:
    Array<void*> m_fields;
};

class InterfaceDescriptorData : public DynamicDataContainer
{
protected:
    Array<void*> m_inputEvents;  // +0x18 (Array<DynamicEvent>)
    Array<void*> m_outputEvents; // +0x20 (Array<DynamicEvent>)
    Array<void*> m_inputLinks;   // +0x28 (Array<DynamicLink>)
    Array<void*> m_outputLinks;  // +0x30 (Array<DynamicLink>)
};
static_assert(sizeof(InterfaceDescriptorData) == 0x38, "Wrong InterfaceDescriptorData size!");

class DataBusData : public Asset
{
public:
    Array<PropertyConnection>& propertyConnections() { return m_propertyConnections; }
    const Array<PropertyConnection>& propertyConnections() const { return m_propertyConnections; }

protected:
    Array<PropertyConnection> m_propertyConnections;
    Array<LinkConnection> m_linkConnections;
    InterfaceDescriptorData* m_interface;
    u16 m_flags;
};

class GameObjectData : public DataBusPeer
{
public:
    bool getIsGhost() const
    {
        using Fn = bool(__fastcall*)(const GameObjectData*);
        return reinterpret_cast<Fn>(__vftable[2])(this);
    }
};
static_assert(sizeof(GameObjectData) == 0x18, "Wrong GameObjectData size!");

class EntityData : public GameObjectData {};

class SpatialEntityData : public EntityData
{
protected:
    LinearTransform m_transform;
};

class ComponentEntityData : public SpatialEntityData
{
protected:
    GameObjectData** m_components;
    u8 m_clientRuntimeComponentCount;
    u8 m_serverRuntimeComponentCount;
    u8 m_clientRuntimeTransformationCount;
    u8 m_serverRuntimeTransformationCount;
};

class GameComponentEntityData : public ComponentEntityData
{
protected:
    bool m_enabled;
};

class DataContainerPolicyAsset : public Asset {};

class ComponentData : public GameObjectData
{
protected:
    GameObjectData** m_components;
    LinearTransform m_transform;
    bool m_excluded;
};
static_assert(sizeof(ComponentData) == 0x70, "Wrong ComponentData size!");

class GameComponentData : public ComponentData {};
static_assert(sizeof(GameComponentData) == 0x70, "Wrong GameComponentData size!");

class TransformMultiplierEntityData : public EntityData
{
public:
    const LinearTransform& getIn1() const { return m_in1; }
    const LinearTransform& getIn2() const { return m_in2; }

protected:
    Realm m_realm;
    LinearTransform m_in1;
    LinearTransform m_in2;
};

class AnimationComponentData : public GameComponentData
{
public:
    float m_brakeScalar;
    float m_wingUpSpeedMph;
    float m_wingDownSpeedMph;
    float m_airbrakeUpSpeedMph;
    float m_airbrakeDownSpeedMph;
    float m_maxWingMovement;
    float m_wingMovementSpeed;

    float getBrakeScalar() const          { return m_brakeScalar; }
    float getWingUpSpeedMph() const       { return m_wingUpSpeedMph; }
    float getWingDownSpeedMph() const     { return m_wingDownSpeedMph; }
    float getAirbrakeUpSpeedMph() const   { return m_airbrakeUpSpeedMph; }
    float getAirbrakeDownSpeedMph() const { return m_airbrakeDownSpeedMph; }
    float getMaxWingMovement() const      { return m_maxWingMovement; }
    float getWingMovementSpeed() const    { return m_wingMovementSpeed; }
};
static_assert(sizeof(AnimationComponentData) == 0x90, "Wrong AnimationComponentData size!");

class EntityBus;
class SaveInStream;
class EntityBusPeer;
class Ghost;
class ComponentCollection;
class SubLevel;
class SaveInStreamContext;

class EntityBusPeerCreationInfo
{
public:
    EntityBus* entityBus;
    uintptr_t userData;
    Realm realm;
    SubRealm subRealm;
    EntityCreatorType creatorType;
};

class EntityCreationInfo : public EntityBusPeerCreationInfo
{
public:
    LinearTransform transform;
    SaveInStream* stream;
    EntityBusPeer* parent;
    Ghost* ghost;
    u32 objectVariationNameHash;
    u32 renderFlags;
    RadiosityTypeOverride radiosityTypeOverride;
    bool rootOnCreateIsCalled;
    bool isEntityOwner;
    ComponentCollection* collection;
    u8 collectionCount;
    u8 transformCount;
    bool isAutoLoaded;
    SubLevel* subLevel;
};

class EntityInitInfo
{
public:
    void** __vftable;
    SaveInStream* stream;
    uintptr_t userData;
    Realm realm;
    bool autoAddToSpatialQuerymanager;
    bool isSubClass;
    bool isUsed;
};

class EntityDeinitInfo;

class EntityFactoryParams
{
protected:
    void** __vftable;

public:
    struct CreatedEntities
    {
        struct
        {
            void* mAllocator;
            void* mFirstSegment;
            void* mLastSegment;
            size_t mSegmentCount;
        } initPass[2];
    };

    EntityCreationInfo base;
    const GameObjectData* data;
    SaveInStreamContext* loadContext;
    bool skipNetworkId;
    bool wantsGhost;
    CreatedEntities* createdEntities;
};

class ComponentCollection
{
public:
    LinearTransform* localTransforms()
    {
        u8* data = reinterpret_cast<u8*>(this + 1);
        return reinterpret_cast<LinearTransform*>(data + (16 * offsetCount));
    }

    LinearTransform* worldTransforms()
    {
        u8* data = reinterpret_cast<u8*>(this + 1);
        u8* locals = data + (16 * offsetCount);
        return reinterpret_cast<LinearTransform*>(locals + sizeof(LinearTransform) * transformCount);
    }

    LinearTransform* worldTransform(u8 idx)
    {
        return (idx == 0xFF) ? &worldTransforms()[0] : &worldTransforms()[idx + 1];
    }

    LinearTransform* localTransform(u8 idx)
    {
        return &localTransforms()[idx];
    }

private:
    void* owner;
    u8 totalCount;
    u8 offsetCount;
    u8 transformCount;
};

class Component
{
public:
    void ownerTransformChanged()
    {
        auto native = reinterpret_cast<void(__fastcall*)(Component*)>(0x140258270);
        native(this);
    }
};

class RpcNetworkable;

class InvokerBase
{
protected:
    RpcNetworkable* m_rpcNetworkable;
    u8 m_targetConnection;
    u8 m_flags;
    bool m_hasTarget;
};

template <uint methodId, RpcDirection direction>
class RpcDeclaration
{
public:
    class Invoker : public InvokerBase {};
};

template <uint methodId, RpcDirection direction, typename Param>
class RpcDeclaration1
{
public:
    class Invoker : public InvokerBase {};
};

// ============================================================================
// Vehicle & Camera Interfaces
// ============================================================================

class IRaceVehicle
{
public:
    float brake()
    {
        using Fn = float(__fastcall*)(IRaceVehicle*);
        return reinterpret_cast<Fn>(__vftable[25])(this);
    }

    float rpm()
    {
        using Fn = float(__fastcall*)(IRaceVehicle*);
        return reinterpret_cast<Fn>(__vftable[175])(this);
    }

    float getForwardSpeed()
    {
        using Fn = float(__fastcall*)(IRaceVehicle*);
        return reinterpret_cast<Fn>(__vftable[254])(this);
    }

    // Verified in ClientRaceVehicleComponent::onPostPhysicsUpdateSync (0x14082251E):
    // vt[+0x2F0] (slot 94) writes the 64-byte chassis world LinearTransform into outTransform.
    void getChassisTransform(LinearTransform& outTransform)
    {
        using Fn = void(__fastcall*)(IRaceVehicle*, LinearTransform*);
        reinterpret_cast<Fn>(__vftable[94])(this, &outTransform);
    }

    // Verified in ClientRaceVehicleComponent::onPostPhysicsUpdateSync (0x140822577):
    // vt[+0x50] (slot 10) populates outBuf (64B aligned) and returns const LinearTransform*.
    const LinearTransform* getBodyTransform(LinearTransform& outBuf)
    {
        using Fn = const LinearTransform*(__fastcall*)(IRaceVehicle*, LinearTransform*);
        return reinterpret_cast<Fn>(__vftable[10])(this, &outBuf);
    }

    LinearTransform& localGroundTransform()
    {
        return *reinterpret_cast<LinearTransform*>(reinterpret_cast<char*>(this) + 0x1870);
    }

protected:
    void** __vftable;
};

class ClientRaceVehicleComponentSimulation
{
public:
    void worldTransform(const LinearTransform& transform)
    {
        using Fn = void(__fastcall*)(ClientRaceVehicleComponentSimulation*, const LinearTransform&);
        reinterpret_cast<Fn>(__vftable[3])(this, transform);
    }

protected:
    void** __vftable;
};

class ClientRaceWheelComponentSimulation
{
public:
    Vec3& contactNormal()
    {
        using Fn = Vec3&(__fastcall*)(ClientRaceWheelComponentSimulation*);
        return reinterpret_cast<Fn>(__vftable[7])(this);
    }

    Vec3& contactPosition()
    {
        using Fn = Vec3&(__fastcall*)(ClientRaceWheelComponentSimulation*);
        return reinterpret_cast<Fn>(__vftable[8])(this);
    }

protected:
    void** __vftable;
};

class FovEffect
{
public:
    float m_fov;
    float m_fadeTime;
    float m_delay;
    FOVTransitionType style;
    float m_styleShape;
    float m_styleStartDelay;
    float m_styleStartJump;
    float m_styleStartEarly;
    bool m_styleInvert;
    bool m_active;
};
static_assert(sizeof(FovEffect) == 0x24, "Wrong FovEffect size!");

struct CameraUpdateInfo
{
    float deltaTime;
    float interpolationFactor;
    float filteredDeltaTime;
    Realm realm;
    bool isDebugUpdate; // +0x10: true for background/inactive cameras in ClientCameraView+0xE0, false for activeCameraPtr
};

class IPhysicsManager;
class CameraData;
class ViewFxData;

class Camera
{
public:
    struct CreationInfo
    {
        MemoryArena& memoryArena;
        IPhysicsManager* physicsManager;
        void* userData;
    };

    const LinearTransform& getTransform() const { return m_transform; }

    void setTransform(const LinearTransform& t)
    {
        auto native = reinterpret_cast<void(__fastcall*)(Camera*, const LinearTransform&)>(0x1403C4600);
        native(this, t);
    }

    void setViewportOffset(Vec2Ref offset)
    {
        union { Vec2 v; uint64_t i; } conv{};
        conv.v = offset;
        auto native = reinterpret_cast<void(__fastcall*)(Camera*, uint64_t)>(0x1403C46D0);
        native(this, conv.i);
    }

protected:
    void** __vftable;

private:
    LinearTransform m_transform;
    Vec2 m_viewportOffset;
    float m_screenExposureAreaOffset;

protected:
    FovEffect m_fovInEffect;
    FovEffect m_fovOutEffect;
    const CameraData* m_data;
    float m_fov;
    float m_dofFocusDistance;
};
static_assert(sizeof(Camera) == 0xC0, "Wrong Camera size!");

class TargetCamera : public Camera
{
protected:
    void* m_callback;
    ViewFxData* m_viewFxData;
};
static_assert(sizeof(TargetCamera) == 0xD0, "Wrong TargetCamera size!");

class CameraManager
{
public:
    Camera* getActiveCamera(uint viewIndex)
    {
        using Fn = Camera*(__fastcall*)(CameraManager*, uint);
        return reinterpret_cast<Fn>(__vftable[5])(this, viewIndex);
    }

protected:
    void** __vftable;
};

extern CameraManager** g_cameraManager;

struct CinebotCameraShot
{
    Vec3 position;
    Vec3 target;
    Vec3 focus;
    Vec3 up;
    Vec3 hudShake;
    float hudScale;
    Vec2 viewPortOffset;
    float nearPlane;
    float farPlane;
    float roll;
    float fov;
    float focalPlaneOffset;
    float fStop;
    float minimumNearBlur;
    float timeScale;
    float surfaceNoise;
    bool valid;
    Vec3 safeTarget;
    bool safeTargetValid;

    void calcTransform(LinearTransform& transform) const
    {
        auto native = reinterpret_cast<void(__fastcall*)(const CinebotCameraShot*, LinearTransform&)>(0x1400F4560);
        native(this, transform);
    }
};

class ICinebotDirector
{
public:
    void setTimeScale(float timeScale)
    {
        using Fn = void(__fastcall*)(ICinebotDirector*, float);
        reinterpret_cast<Fn>(__vftable[3])(this, timeScale);
    }

protected:
    void** __vftable;
};

// ============================================================================
// Update Info, Update Managers & Memory-Safe Updaters
// ============================================================================

struct UpdateInfo
{
    void* queryResult;
    float deltaTime;
    float interpolationFactor;
    uint ticks;
    UpdatePass updatePass;
    uint currentTick;
};

struct EntityUpdateInfo : UpdateInfo {};

class UpdateQueryCollector;
class UpdateManagerImpl;
class AtomicLinearAllocator;

class Updater
{
protected:
    void** __vftable;

private:
    const char* m_name;
    uint m_priority;
    int m_addedToManagerCount;
};

class UpdateManager
{
public:
    void addUpdater(Updater* updater)
    {
        auto native = reinterpret_cast<void(__fastcall*)(UpdateManager*, Updater*)>(0x140249750);
        native(this, updater);
    }

    void removeUpdater(Updater* updater)
    {
        auto native = reinterpret_cast<void(__fastcall*)(UpdateManager*, Updater*)>(0x14024DAE0);
        native(this, updater);
    }

private:
    UpdateManagerImpl* m_impl;
};

struct UpdateManagers
{
    UpdateManager manager[UpdatePass_Count];
    AtomicLinearAllocator* m_realmAllocator;
};

extern UpdateManagers* g_updateManagers;

class SimpleUpdaterBase : public Updater
{
public:
    SimpleUpdaterBase(Realm realm, UpdatePass updatePass, const char* debugName, uint prio)
    {
        auto native = reinterpret_cast<SimpleUpdaterBase*(__fastcall*)(SimpleUpdaterBase*, Realm, UpdatePass, const char*, uint)>(0x140247920);
        native(this, realm, updatePass, debugName, prio);
    }

protected:
    void flushCommandBuffer()
    {
        auto native = reinterpret_cast<void(__fastcall*)(SimpleUpdaterBase*)>(0x14024B430);
        native(this);
    }

    struct RawInstances
    {
        void** mpBegin;
        void** mpEnd;
        void** mpCapacity;
        void* mAllocator;
    } m_instances;

    struct Command
    {
        void* instance;
        int action;
    };

    struct CommandBuffer
    {
        Command* mpBegin;
        Command* mpEnd;
        Command* mpCapacity;
        struct { void* mOverflowAllocator; void* mpPoolBegin; } mAllocator;
        char mBuffer[sizeof(Command) * 2];
    } m_commandBuffer;

    Realm m_realm;
    UpdatePass m_updatePass;
};
static_assert(sizeof(SimpleUpdaterBase) == 0x88, "Wrong SimpleUpdaterBase size!");

template <class InstanceType>
class SimpleUpdater : public SimpleUpdaterBase
{
public:
    SimpleUpdater(Realm realm, UpdatePass updatePass, const char* debugName, uint prio)
        : SimpleUpdaterBase(realm, updatePass, debugName, prio)
    {
    }

    void addInstance(InstanceType* e)
    {
        auto native = reinterpret_cast<void(__fastcall*)(SimpleUpdaterBase*, void*)>(0x140249700);
        native(this, static_cast<void*>(e));
    }

    void removeInstance(InstanceType* e)
    {
        auto native = reinterpret_cast<void(__fastcall*)(SimpleUpdaterBase*, void*)>(0x14024C850);
        native(this, static_cast<void*>(e));
    }

    struct Instances
    {
        InstanceType** mpBegin;
        InstanceType** mpEnd;
        InstanceType** mpCapacity;
        void* mAllocator;
    };

    const Instances& getInstances() const
    {
        return *reinterpret_cast<const Instances*>(&m_instances);
    }

    void* preQueryUpdate(const UpdateInfo& info, UpdateQueryCollector&)
    {
        flushCommandBuffer();
        InstanceType** it  = getInstances().mpBegin;
        InstanceType** end = getInstances().mpEnd;
        for (; it != end; ++it)
        {
            (*it)->update(info);
        }
        return nullptr;
    }

    void postQueryUpdate(const UpdateInfo& info, void*)
    {
        flushCommandBuffer();
        InstanceType** it  = getInstances().mpBegin;
        InstanceType** end = getInstances().mpEnd;
        for (; it != end; ++it)
        {
            (*it)->update(info);
        }
    }
};

// Memory-safe SimpleUpdaterWithAutoDelete: clears *m_ptrToThis = nullptr on destruction!
template <class InstanceType>
class SimpleUpdaterWithAutoDelete : public SimpleUpdater<InstanceType>
{
public:
    SimpleUpdaterWithAutoDelete(Realm realm, UpdatePass updatePass, const char* debugName, uint prio, Updater** ptrToThis)
        : SimpleUpdater<InstanceType>(realm, updatePass, debugName, prio)
        , m_ptrToThis(ptrToThis)
    {
    }

    void* dtor(uintptr_t flags)
    {
        if (m_ptrToThis && *m_ptrToThis == static_cast<Updater*>(this))
        {
            *m_ptrToThis = nullptr;
        }
        auto baseDtor     = reinterpret_cast<void(__fastcall*)(SimpleUpdaterBase*)>(0x140248300);
        auto nativeDelete = reinterpret_cast<void(__fastcall*)(void*)>(0x140116300);
        baseDtor(this);
        if ((flags & 1u) != 0u)
        {
            nativeDelete(this);
        }
        return this;
    }

protected:
    Updater** m_ptrToThis;
};

// Re-entrant SRWLOCK wrapper with constant initialization and trivial destruction so concurrent
// worker/GameLoop updater operations synchronize safely without self-deadlock if flushCommandBuffer,
// removeUpdater, or nativeExitLevel synchronously invokes onDtor on the same thread, and without
// touching arena memory after nativeDelete(this) frees the DualPassUpdater object.
class UpdaterSrwLock
{
public:
    constexpr UpdaterSrwLock() noexcept = default;

    void lock() noexcept
    {
        const DWORD tid = GetCurrentThreadId();
        if (m_ownerTid.load(std::memory_order_relaxed) == tid)
        {
            ++m_depth;
            return;
        }
        AcquireSRWLockExclusive(&m_lock);
        m_ownerTid.store(tid, std::memory_order_relaxed);
        m_depth = 1;
    }

    void unlock() noexcept
    {
        if (--m_depth == 0)
        {
            m_ownerTid.store(0, std::memory_order_relaxed);
            ReleaseSRWLockExclusive(&m_lock);
        }
    }

private:
    SRWLOCK m_lock = SRWLOCK_INIT;
    std::atomic<DWORD> m_ownerTid{0};
    uint32_t m_depth = 0;
};

class UpdaterSrwLockGuard
{
public:
    explicit UpdaterSrwLockGuard(UpdaterSrwLock& lk) noexcept : m_lock(lk) { m_lock.lock(); }
    ~UpdaterSrwLockGuard() noexcept { m_lock.unlock(); }
    UpdaterSrwLockGuard(const UpdaterSrwLockGuard&) = delete;
    UpdaterSrwLockGuard& operator=(const UpdaterSrwLockGuard&) = delete;

private:
    UpdaterSrwLock& m_lock;
};

// Thread-safe & memory-safe DualPassUpdater: registers on two UpdatePasses, guards
// m_commandBuffer / m_instances / s_updater lifecycle with an SRWLOCK, snapshots active
// instance pointers onto the stack before releasing the lock to invoke update() without
// lock-order inversion, and unregisters m_pass2 + nulls *m_ptrToThis on destruction/level exit.
// Set RunInPreQuery = true when instances must publish property updates during UpdateManager
// Phase 1 (preQueryUpdate) before Phase 1/2 SequenceEntity jobs (e.g. SequenceEntityUpdater
// at priority 2) read those properties in the same UpdatePass.
template <class InstanceType, bool RunInPreQuery = false>
class DualPassUpdater : public SimpleUpdaterWithAutoDelete<InstanceType>
{
public:
    using IsActiveFn = bool(__fastcall*)(const InstanceType*);

    static UpdaterSrwLock& lock() noexcept
    {
        return s_lock;
    }

    DualPassUpdater(
        Realm realm,
        UpdatePass pass1,
        UpdatePass pass2,
        const char* debugName,
        uint prio,
        Updater** ptrToThis,
        IsActiveFn isActiveFn = nullptr)
        : SimpleUpdaterWithAutoDelete<InstanceType>(realm, pass1, debugName, prio, ptrToThis)
        , m_pass2(pass2)
        , m_pass2Registered(pass2 != pass1)
        , m_isActiveFn(isActiveFn)
    {
        this->__vftable = getVftable();
        if (m_pass2Registered)
        {
            g_updateManagers[this->m_realm].manager[m_pass2].addUpdater(this);
        }
    }

    void addInstance(InstanceType* e)
    {
        UpdaterSrwLockGuard guard(lock());
        SimpleUpdater<InstanceType>::addInstance(e);
    }

    void removeInstance(InstanceType* e)
    {
        UpdaterSrwLockGuard guard(lock());
        SimpleUpdater<InstanceType>::removeInstance(e);
    }

    void* preQueryUpdate(const UpdateInfo& info, UpdateQueryCollector*)
    {
        runUpdate(info);
        return nullptr;
    }

    void postQueryUpdate(const UpdateInfo& info, void*)
    {
        runUpdate(info);
    }

    void unregisterSecondaryPass()
    {
        if (m_pass2Registered)
        {
            m_pass2Registered = false;
            g_updateManagers[this->m_realm].manager[m_pass2].removeUpdater(this);
        }
        if (this->m_ptrToThis && *this->m_ptrToThis == static_cast<Updater*>(this))
        {
            *this->m_ptrToThis = nullptr;
        }
    }

    void* onDtor(uintptr_t flags)
    {
        void* result = nullptr;
        {
            UpdaterSrwLockGuard guard(lock());
            unregisterSecondaryPass();
            result = SimpleUpdaterWithAutoDelete<InstanceType>::dtor(flags);
        }
        return result;
    }

    void onExitLevel()
    {
        UpdaterSrwLockGuard guard(lock());
        unregisterSecondaryPass();
        auto nativeExitLevel = reinterpret_cast<void(__fastcall*)(Updater*)>(0x140813A80);
        nativeExitLevel(this);
    }

private:
    void runUpdate(const UpdateInfo& info)
    {
        constexpr size_t kStackSnapshotCap = 16;
        InstanceType* stackSnapshot[kStackSnapshotCap]{};
        std::vector<InstanceType*> heapSnapshot;
        InstanceType** snapshot = stackSnapshot;
        size_t count = 0;
        IsActiveFn isActiveFn = nullptr;

        {
            UpdaterSrwLockGuard guard(lock());
            this->flushCommandBuffer();
            InstanceType** const begin = this->getInstances().mpBegin;
            InstanceType** const end   = this->getInstances().mpEnd;
            if (begin != nullptr && end != nullptr && end > begin)
            {
                count = static_cast<size_t>(end - begin);
                if (count <= kStackSnapshotCap)
                {
                    for (size_t i = 0; i < count; ++i)
                    {
                        stackSnapshot[i] = begin[i];
                    }
                }
                else
                {
                    heapSnapshot.assign(begin, end);
                    snapshot = heapSnapshot.data();
                }
            }
            isActiveFn = m_isActiveFn;
        }

        for (size_t i = 0; i < count; ++i)
        {
            InstanceType* inst = snapshot[i];
            if (inst == nullptr)
            {
                continue;
            }
            if (isActiveFn != nullptr && !isActiveFn(inst))
            {
                continue;
            }
            inst->update(info);
        }
    }

    inline static UpdaterSrwLock s_lock{};
    inline static void* s_vftable[6]{};
    inline static std::atomic<bool> s_vftableReady{false};

    static void** getVftable() noexcept
    {
        if (!s_vftableReady.load(std::memory_order_acquire))
        {
            UpdaterSrwLockGuard guard(lock());
            if (!s_vftableReady.load(std::memory_order_relaxed))
            {
                auto dtorFn      = &DualPassUpdater<InstanceType, RunInPreQuery>::onDtor;
                auto exitLevelFn = &DualPassUpdater<InstanceType, RunInPreQuery>::onExitLevel;

                static_assert(sizeof(dtorFn) == sizeof(void*),
                              "Member function pointers must be single-inheritance pointer size");
                static_assert(sizeof(exitLevelFn) == sizeof(void*),
                              "Member function pointers must be single-inheritance pointer size");

                union { decltype(dtorFn) m; void* p; } uDtor{ dtorFn };
                union { decltype(exitLevelFn) m; void* p; } uExit{ exitLevelFn };

                s_vftable[0] = uDtor.p;
                if constexpr (RunInPreQuery)
                {
                    auto preQueryFn = &DualPassUpdater<InstanceType, RunInPreQuery>::preQueryUpdate;
                    static_assert(sizeof(preQueryFn) == sizeof(void*),
                                  "Member function pointers must be single-inheritance pointer size");
                    union { decltype(preQueryFn) m; void* p; } uPre{ preQueryFn };
                    s_vftable[1] = uPre.p;                              // preQueryUpdate (Phase 1)
                    s_vftable[2] = reinterpret_cast<void*>(0x140169F90); // postQueryUpdate (void no-op)
                }
                else
                {
                    auto postQueryFn = &DualPassUpdater<InstanceType, RunInPreQuery>::postQueryUpdate;
                    static_assert(sizeof(postQueryFn) == sizeof(void*),
                                  "Member function pointers must be single-inheritance pointer size");
                    union { decltype(postQueryFn) m; void* p; } uPost{ postQueryFn };
                    s_vftable[1] = reinterpret_cast<void*>(0x1400A8390); // preQueryUpdate (no-op return nullptr)
                    s_vftable[2] = uPost.p;                              // postQueryUpdate (Phase 3)
                }
                s_vftable[3] = reinterpret_cast<void*>(0x140169F90); // stub
                s_vftable[4] = uExit.p;                              // exitLevel
                s_vftable[5] = reinterpret_cast<void*>(0x140169F90); // resetTicksTilNextUpdate
                s_vftableReady.store(true, std::memory_order_release);
            }
        }
        return s_vftable;
    }

    UpdatePass m_pass2;
    bool m_pass2Registered;
    IsActiveFn m_isActiveFn;
};

} // namespace fb

void* operator new(size_t sz, const fb::MemoryArena& arena);

__forceinline void* operator new(size_t sz, size_t alignment, const fb::MemoryArena& arena)
{
    return arena.alloc(sz, alignment);
}

__forceinline void operator delete(void*, const fb::MemoryArena&) noexcept {}
__forceinline void operator delete(void*, size_t, const fb::MemoryArena&) noexcept {}

#ifdef _MSC_VER
#pragma warning(pop)
#endif
