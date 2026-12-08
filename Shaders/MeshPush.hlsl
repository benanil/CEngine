// bends vegetation away from a character or object, shared by grass and mesh foliage
#ifndef MESH_PUSH_HLSL
#define MESH_PUSH_HLSL

#define PUSH_STRENGTH      0.55
#define PUSH_FLATTEN       0.55

// positionRadius: xyz world position, w radius. returns the world space offset
float3 ApplyMeshPush(float3 root, float4 positionRadius)
{
    float3 away = root - positionRadius.xyz;
    float radius = max(positionRadius.w, 0.01);
    float len = length(away.xz);
    float force = saturate(1.0 - len / radius) * saturate(1.0 - abs(away.y) / (radius * 2.0));
    float2 side = away.xz / max(len, 0.001) * (force * PUSH_STRENGTH);
    return float3(side.x, -force * PUSH_FLATTEN, side.y);
}

#endif
