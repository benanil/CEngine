// spawns the particles of one emit request per thread group into the ring pool.
// the request is already fp16, everything is computed in fp16, only the fp32 world position converts
#include "ParticleCommon.hlsl"

StructuredBuffer<uint4>   requests  : register(t0); // 5 uint4 per request
RWStructuredBuffer<uint4> particles : register(u0, space1); // 3 uint4 per particle

cbuffer params : register(b0, space2)
{
    uint uPoolSize;
    uint uNumRequests;
    uint uPad0;
    uint uPad1;
};

uint Pcg(uint v)
{
    uint s = v * 747796405u + 2891336287u;
    uint w = ((s >> ((s >> 28u) + 4u)) ^ s) * 277803737u;
    return (w >> 22u) ^ w;
}

// two randoms in [0, 1) per hash: 11 bits each, exactly the precision of an fp16 mantissa
f16_2 Rand2(inout uint state)
{
    state = Pcg(state);
    return f16_2(uint2((state >> 5) & 2047u, (state >> 21) & 2047u)) * f16(1.0 / 2048.0);
}

static const f16 kTwoPi = f16(6.2831853);

[numthreads(64, 1, 1)]
void main(uint3 group : SV_GroupID, uint3 thread : SV_GroupThreadID)
{
    if (group.x >= uNumRequests) return;
    uint reqBase = group.x * 5u;
    EmitRequest r = EmitRequestFromRaw(requests[reqBase], requests[reqBase + 1u], requests[reqBase + 2u], requests[reqBase + 3u], requests[reqBase + 4u]);
    f16_4 dirCone    = UnpackHalf4(r.dirCone);
    f16_4 speedLife  = UnpackHalf4(r.speedLife);
    f16_4 sizeParams = UnpackHalf4(r.sizeParams);
    f16_4 motion     = UnpackHalf4(r.motion);

    f16_3 dir = normalize(dirCone.xyz);
    f16_3 up = abs(dir.y) < f16(0.99) ? f16_3(0.0, 1.0, 0.0) : f16_3(1.0, 0.0, 0.0);
    f16_3 tangent = normalize(cross(up, dir));
    f16_3 bitangent = cross(dir, tangent);
    f16 cosCone = cos(dirCone.w);

    for (uint i = thread.x; i < r.count; i += 64u)
    {
        uint slot = (r.baseIndex + i) % uPoolSize;
        uint rng = Pcg(r.seed ^ (slot * 2654435761u));

        // direction uniform over the cone cap
        f16_2 rCone = Rand2(rng);
        f16_2 rSphere = Rand2(rng);
        f16_2 rShape = Rand2(rng);
        f16_2 rMotion = Rand2(rng);
        f16_2 rSpin = Rand2(rng);

        f16 cosT = lerp(f16(1.0), cosCone, rCone.x);
        f16 sinT = sqrt(max(f16(1.0) - cosT * cosT, f16(0.0)));
        f16 phi = kTwoPi * rCone.y;
        f16_3 d = tangent * (sinT * cos(phi)) + bitangent * (sinT * sin(phi)) + dir * cosT;

        // position uniform inside the spawn sphere
        f16 cosS = f16(2.0) * rSphere.x - f16(1.0);
        f16 sinS = sqrt(max(f16(1.0) - cosS * cosS, f16(0.0)));
        f16 phiS = kTwoPi * rSphere.y;
        f16_3 offset = f16_3(sinS * cos(phiS), cosS, sinS * sin(phiS)) * (sizeParams.w * pow(rShape.x, f16(0.3333)));

        f16 jitter = max(f16(1.0) + sizeParams.z * (f16(2.0) * rShape.y - f16(1.0)), f16(0.01));
        f16 speed = lerp(speedLife.x, speedLife.y, rMotion.x);
        f16 life = max(lerp(speedLife.z, speedLife.w, rMotion.y), f16(0.001));
        // stretch particles do not spin, the slot holds their stretch per m/s
        f16 spin = (r.flags & PARTICLE_FLAG_STRETCH) != 0u ? motion.w : motion.w * (f16(2.0) * rSpin.x - f16(1.0));

        Particle p;
        p.position    = r.position + float3(offset);
        p.flags       = r.flags;
        p.velocityAge = PackHalf4(f16_4(d * speed, f16(0.0)));
        p.lifeParams  = PackHalf4(f16_4(life, motion.x, motion.y, motion.z));
        p.spinSize    = PackHalf4(f16_4(spin, sizeParams.x * jitter, sizeParams.y * jitter, f16(0.0)));
        p.spinSize.y  = (p.spinSize.y & 0xFFFFu) | (r.flipbook << 16);
        p.colorStart  = r.colorStart;
        p.colorEnd    = r.colorEnd;
        uint poolBase = slot * 3u;
        particles[poolBase]      = uint4(asuint(p.position), p.flags);
        particles[poolBase + 1u] = uint4(p.velocityAge, p.lifeParams);
        particles[poolBase + 2u] = uint4(p.spinSize, p.colorStart, p.colorEnd);
    }
}
