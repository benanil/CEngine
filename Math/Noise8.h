#ifndef NOISE8_H
#define NOISE8_H
// two independent 4 point noise calls in one 8 lane pass: the two octaves of an fbm, or two warps of the same
// points. lanes are bit identical to Perlin2 and Perlin3 (same operations in the same order), so a field can mix
// both widths and chunks still match. without AVX2 the two calls just run one after the other
#include "Perlin.h"

#if defined(AX_SUPPORT_AVX2) && !defined(AX_ARM) && !defined(__EMSCRIPTEN__)

typedef struct Vec2x8_ { v256f x, y; } Vec2x8;
typedef struct Vec3x8_ { v256f x, y, z; } Vec3x8;

purefn v256f VCALL Join256(v128f lo, v128f hi) { return _mm256_insertf128_ps(_mm256_castps128_ps256(lo), hi, 1); }
purefn v256u VCALL JoinU256(v128u lo, v128u hi) { return _mm256_inserti128_si256(_mm256_castsi128_si256(lo), hi, 1); }
purefn v128f VCALL Low128(v256f v)  { return _mm256_castps256_ps128(v); }
purefn v128f VCALL High128(v256f v) { return _mm256_extractf128_ps(v, 1); }

purefn v256u VCALL HashKey8(v256u c) {
    v256u k = VeciMul256(c, VeciSet1_256(0x27d4eb2f));
    k = VeciXor256(k, VeciSrl32_256(k, 16));
    return VeciMul256(k, VeciSet1_256((int)0x85ebca77u));
}

purefn v256u VCALL HashPartial8(v256u kx, v256u seed) {
    v256u h = VeciXor256(seed, kx);
    h = VeciXor256(h, VeciSrl32_256(h, 16));
    return VeciMul256(h, VeciSet1_256((int)0x9e3779b1u));
}

purefn v256u VCALL HashFinish8(v256u h, v256u ky) {
    h = VeciXor256(h, ky);
    h = VeciXor256(h, VeciSrl32_256(h, 16));
    h = VeciMul256(h, VeciSet1_256((int)0x9e3779b1u));
    h = VeciXor256(h, VeciSrl32_256(h, 16));
    h = VeciMul256(h, VeciSet1_256((int)0xed5ad4bbu));
    return VeciXor256(h, VeciSrl32_256(h, 16));
}

purefn v256f VCALL Lerp8(v256f x, v256f y, v256f t) { return VecFmadd256(VecSub256(y, x), t, x); }

// 6t^5 - 15t^4 + 10t^3, in the order of Fade2W
purefn v256f VCALL Fade8(v256f t) {
    v256f a = VecSub256(VecMul256(t, VecSet1_256f(6.0f)), VecSet1_256f(15.0f));
    a = VecAdd256(VecMul256(t, a), VecSet1_256f(10.0f));
    return VecMul256(t, VecMul256(t, VecMul256(t, a)));
}

purefn v256f VCALL GradSigned8(v256u h, v256f dx, v256f dy) {
    v256u sx = VeciSll32_256(h, 31);
    v256u sy = VeciSll32_256(VeciAnd256(h, VeciSet1_256(2)), 30);
    return VecAdd256(VecXorBits256(dx, sx), VecXorBits256(dy, sy));
}

purefn v256f VCALL GradSigned3x8(v256u h, v256f dx, v256f dy, v256f dz) {
    v256u one = VeciSet1_256(1), zero = VeciSet1_256(0);
    v256u h2 = VeciSrl32_256(h, 2);
    v256u h3 = VeciSrl32_256(h, 3);
    v256u sx = VeciSll32_256(h, 31);
    v256u sy = VeciSll32_256(VeciAnd256(h, VeciSet1_256(2)), 30);
    v256u sz = VeciSll32_256(VeciXor256(h, VeciSrl32_256(h, 1)), 31);
    v256u kx = VeciSub256(zero, VeciAnd256(VeciOr256(h2, h3), one));
    v256u ky = VeciSub256(zero, VeciAnd256(VeciOr256(VeciXor256(h2, one), h3), one));
    v256u kz = VeciSub256(zero, VeciXor256(VeciAnd256(h3, one), one));
    v256f gx = VecAndBits256(VecXorBits256(dx, sx), kx);
    v256f gy = VecAndBits256(VecXorBits256(dy, sy), ky);
    v256f gz = VecAndBits256(VecXorBits256(dz, sz), kz);
    return VecAdd256(VecAdd256(gx, gy), gz);
}

// HashToF01 of eight hashes
purefn v256f VCALL HashToF01x8(v256u h) {
    v256u bits = VeciOr256(VeciSrl32_256(h, 9), VeciSet1_256(0x3f800000));
    return VecSub256(_mm256_castsi256_ps(bits), VecSet1_256f(1.0f));
}

purefn v256f VCALL Perlin2x8(Vec2x8 p, v256u seed) {
    v256f floorX = VecFloor256(p.x), floorY = VecFloor256(p.y);
    v256f x0 = VecSub256(p.x, floorX), y0 = VecSub256(p.y, floorY);
    v256u cx = VecF32ToI32_256(floorX), cy = VecF32ToI32_256(floorY), one = VeciSet1_256(1);

    v256u hx0 = HashPartial8(HashKey8(cx), seed);
    v256u hx1 = HashPartial8(HashKey8(VeciAdd256(cx, one)), seed);
    v256u ky0 = HashKey8(cy);
    v256u ky1 = HashKey8(VeciAdd256(cy, one));

    v256f x1 = VecSub256(x0, VecSet1_256f(1.0f)), y1 = VecSub256(y0, VecSet1_256f(1.0f));
    v256f v00 = GradSigned8(HashFinish8(hx0, ky0), x0, y0);
    v256f v10 = GradSigned8(HashFinish8(hx1, ky0), x1, y0);
    v256f v01 = GradSigned8(HashFinish8(hx0, ky1), x0, y1);
    v256f v11 = GradSigned8(HashFinish8(hx1, ky1), x1, y1);
    v256f tx = Fade8(x0);
    return Lerp8(Lerp8(v00, v10, tx), Lerp8(v01, v11, tx), Fade8(y0));
}

purefn v256f VCALL Perlin3x8(Vec3x8 p, v256u seed) {
    v256f floorX = VecFloor256(p.x), floorY = VecFloor256(p.y), floorZ = VecFloor256(p.z);
    v256f x0 = VecSub256(p.x, floorX), y0 = VecSub256(p.y, floorY), z0 = VecSub256(p.z, floorZ);
    v256u cx = VecF32ToI32_256(floorX), cy = VecF32ToI32_256(floorY), cz = VecF32ToI32_256(floorZ);
    v256u one = VeciSet1_256(1);

    v256u hx0 = HashPartial8(HashKey8(cx), seed);
    v256u hx1 = HashPartial8(HashKey8(VeciAdd256(cx, one)), seed);
    v256u ky0 = HashKey8(cy);
    v256u ky1 = HashKey8(VeciAdd256(cy, one));
    v256u kz0 = HashKey8(cz);
    v256u kz1 = HashKey8(VeciAdd256(cz, one));

    v256u h00 = HashPartial8(hx0, ky0);
    v256u h10 = HashPartial8(hx1, ky0);
    v256u h01 = HashPartial8(hx0, ky1);
    v256u h11 = HashPartial8(hx1, ky1);

    v256f x1 = VecSub256(x0, VecSet1_256f(1.0f));
    v256f y1 = VecSub256(y0, VecSet1_256f(1.0f));
    v256f z1 = VecSub256(z0, VecSet1_256f(1.0f));

    v256f v000 = GradSigned3x8(HashFinish8(h00, kz0), x0, y0, z0);
    v256f v100 = GradSigned3x8(HashFinish8(h10, kz0), x1, y0, z0);
    v256f v010 = GradSigned3x8(HashFinish8(h01, kz0), x0, y1, z0);
    v256f v110 = GradSigned3x8(HashFinish8(h11, kz0), x1, y1, z0);
    v256f v001 = GradSigned3x8(HashFinish8(h00, kz1), x0, y0, z1);
    v256f v101 = GradSigned3x8(HashFinish8(h10, kz1), x1, y0, z1);
    v256f v011 = GradSigned3x8(HashFinish8(h01, kz1), x0, y1, z1);
    v256f v111 = GradSigned3x8(HashFinish8(h11, kz1), x1, y1, z1);

    v256f tx = Fade8(x0), ty = Fade8(y0), tz = Fade8(z0);
    v256f a = Lerp8(Lerp8(v000, v100, tx), Lerp8(v010, v110, tx), ty);
    v256f b = Lerp8(Lerp8(v001, v101, tx), Lerp8(v011, v111, tx), ty);
    return Lerp8(a, b, tz);
}

// Value2 of eight points
purefn v256f VCALL Value2x8(Vec2x8 p, v256u seed) {
    v256f floorX = VecFloor256(p.x), floorY = VecFloor256(p.y);
    v256f fx = VecSub256(p.x, floorX), fy = VecSub256(p.y, floorY);
    v256u cx = VecF32ToI32_256(floorX), cy = VecF32ToI32_256(floorY), one = VeciSet1_256(1);

    v256u hx0 = HashPartial8(HashKey8(cx), seed);
    v256u hx1 = HashPartial8(HashKey8(VeciAdd256(cx, one)), seed);
    v256u ky0 = HashKey8(cy);
    v256u ky1 = HashKey8(VeciAdd256(cy, one));

    v256f tx = VecMul256(VecMul256(fx, fx), VecSub256(VecSet1_256f(3.0f), VecMul256(fx, VecSet1_256f(2.0f))));
    v256f ty = VecMul256(VecMul256(fy, fy), VecSub256(VecSet1_256f(3.0f), VecMul256(fy, VecSet1_256f(2.0f))));
    return Lerp8(Lerp8(HashToF01x8(HashFinish8(hx0, ky0)), HashToF01x8(HashFinish8(hx1, ky0)), tx),
                 Lerp8(HashToF01x8(HashFinish8(hx0, ky1)), HashToF01x8(HashFinish8(hx1, ky1)), tx), ty);
}

static inline void VCALL Value2Pair(Vec2W a, v128u seedA, Vec2W b, v128u seedB, v128f* outA, v128f* outB)
{
    Vec2x8 p = { Join256(a.x, b.x), Join256(a.y, b.y) };
    v256f r = Value2x8(p, JoinU256(seedA, seedB));
    *outA = Low128(r);
    *outB = High128(r);
}

static inline void VCALL Perlin2Pair(Vec2W a, v128u seedA, Vec2W b, v128u seedB, v128f* outA, v128f* outB)
{
    Vec2x8 p = { Join256(a.x, b.x), Join256(a.y, b.y) };
    v256f r = Perlin2x8(p, JoinU256(seedA, seedB));
    *outA = Low128(r);
    *outB = High128(r);
}

static inline void VCALL Perlin3Pair(Vec3W a, v128u seedA, Vec3W b, v128u seedB, v128f* outA, v128f* outB)
{
    Vec3x8 p = { Join256(a.x, b.x), Join256(a.y, b.y), Join256(a.z, b.z) };
    v256f r = Perlin3x8(p, JoinU256(seedA, seedB));
    *outA = Low128(r);
    *outB = High128(r);
}

#else

static inline void Perlin2Pair(Vec2W a, v128u seedA, Vec2W b, v128u seedB, v128f* outA, v128f* outB)
{
    *outA = Perlin2(a, seedA);
    *outB = Perlin2(b, seedB);
}

static inline void Value2Pair(Vec2W a, v128u seedA, Vec2W b, v128u seedB, v128f* outA, v128f* outB)
{
    *outA = Value2(a, seedA);
    *outB = Value2(b, seedB);
}

static inline void Perlin3Pair(Vec3W a, v128u seedA, Vec3W b, v128u seedB, v128f* outA, v128f* outB)
{
    *outA = Perlin3(a, seedA);
    *outB = Perlin3(b, seedB);
}

#endif

// Perlin3FBM with two octaves and a lacunarity of 2
static inline v128f VCALL Perlin3FBM2(Vec3W position, f32 persistence, u32 seed)
{
    v128f first, second;
    Perlin3Pair(position, Hash1D(VeciSet1(0), VeciSet1(seed)),
                Vec3WMulf(position, 2.0f), Hash1D(VeciSet1(1), VeciSet1(seed)), &first, &second);
    return VecFmadd(second, VecSet1(persistence), VecFmadd(first, VecOne(), VecZero()));
}

// Perlin2FBM with two octaves and a lacunarity of 2
static inline v128f VCALL Perlin2FBM2(Vec2W position, f32 persistence, u32 seed)
{
    v128f first, second;
    Perlin2Pair(position, Hash1D(VeciSet1(0), VeciSet1(seed)),
                Vec2WMulf(position, 2.0f), Hash1D(VeciSet1(1), VeciSet1(seed)), &first, &second);
    v128f value = VecFmadd(second, VecSet1(persistence), VecFmadd(first, VecOne(), VecZero()));
    return VecClampf(value, -1.0f, 1.0f);
}

// PerlinDistinct2FBM with its noise calls paired
static inline v128f VCALL PerlinDistinct2FBM8(Vec2W pos, f32 scale, f32 fineMin, u32 seed)
{
    v128u s4 = HashKey(VeciAdd(VeciSet1(seed), VeciSetR(87, 65, 43, 21)));
    v128f fine = Perlin2FBM2(Vec2WMulf(pos, scale * 1.25f), 0.5f, VeciGetX(s4));
    v128f coarse = Perlin2FBM2(Vec2WMulf(pos, scale * 0.75f), 0.5f, VeciGetY(s4));
    v128f absence, blend;
    Perlin2Pair(Vec2WMulf(pos, scale * 0.15f), VeciSplatZ(s4), Vec2WMulf(pos, scale * 0.07f), VeciSplatW(s4), &absence, &blend);

    blend   = SmoothstepV(blend, -0.25f, 0.0f);
    absence = SmoothstepV(absence, -0.65f, -0.25f);
    coarse  = Remap01V(VecLerpV(fine, coarse, blend));
    fine    = VecFmadd(fine, VecSet1(fineMin), VecSet1(fineMin));
    return VecLerpV(fine, coarse, absence);
}

#endif // NOISE8_H
