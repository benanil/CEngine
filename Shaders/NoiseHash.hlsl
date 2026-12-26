float Hash11(float p)
{
    p = frac(p * .1031);
    p *= p + 33.33;
    p *= p + p;
    return frac(p);
}

float Hash21(float2 p)
{
    p = frac(p * float2(123.34f, 345.45f));
    p += dot(p, p + 34.345f);
    return frac(p.x * p.y);
}

float Hash31(float3 p)
{
    p = frac(p * 0.1031f);
    p += dot(p, p.yzx + 33.33f);
    return frac((p.x + p.y) * p.z);
}

float Noise(float2 uv)
{
    float2 i = floor(uv);
    float2 f = frac(uv);
    f = f * f * (3.0f - 2.0f * f);

    float lb = Hash21(i + float2(0.0f, 0.0f));
    float rb = Hash21(i + float2(1.0f, 0.0f));
    float lt = Hash21(i + float2(0.0f, 1.0f));
    float rt = Hash21(i + float2(1.0f, 1.0f));
    return lerp(lerp(lb, rb, f.x), lerp(lt, rt, f.x), f.y);
}

// the integer hashes of Math/Perlin.h, for noise that has to match the CPU
uint hashKey(uint c)
{
    uint k = c * 0x27d4eb2fu;
    k ^= (k >> 16);
    return k * 0x85ebca77u;
}

uint hashPartial(uint kx, uint seed)
{
    uint h = seed ^ kx;
    h ^= (h >> 16);
    return h * 0x9e3779b1u;
}

uint hashFinish(uint h, uint ky)
{
    h ^= ky;
    h ^= (h >> 16);
    h *= 0x9e3779b1u;
    h ^= (h >> 16);
    h *= 0xed5ad4bbu;
    return h ^ (h >> 16);
}

#if defined(IS_MOBILE) || defined(IS_WEB)
    #define perlin2D(uv, seed)  (Noise((uv)) * 2.0 - 1.0f)
#else
float gradSigned2D(uint h, float2 d)
{
    float sx = (h & 1u) == 0u ? d.x : -d.x;
    float sy = (h & 2u) == 0u ? d.y : -d.y;
    return sx + sy;
}

float2 fade2D(float2 t)
{
    return t * t * t * (t * (t * 6.0 - 15.0) + 10.0);
}

float perlin2D(float2 position, uint seed)
{
    float2 floorPos = floor(position);
    float2 fractPos = frac(position);
    int2 c = int2(floorPos);

    uint hx0 = hashPartial(hashKey(uint(c.x)), seed);
    uint hx1 = hashPartial(hashKey(uint(c.x + 1)), seed);
    uint ky0 = hashKey(uint(c.y));
    uint ky1 = hashKey(uint(c.y + 1));

    float2 x0y0 = fractPos;
    float2 x1y1 = fractPos - float2(1.0, 1.0);

    float v00 = gradSigned2D(hashFinish(hx0, ky0), x0y0);
    float v10 = gradSigned2D(hashFinish(hx1, ky0), float2(x1y1.x, x0y0.y));
    float v01 = gradSigned2D(hashFinish(hx0, ky1), float2(x0y0.x, x1y1.y));
    float v11 = gradSigned2D(hashFinish(hx1, ky1), x1y1);

    float2 f = fade2D(fractPos);
    return lerp(lerp(v00, v10, f.x), lerp(v01, v11, f.x), f.y);
}
#endif
