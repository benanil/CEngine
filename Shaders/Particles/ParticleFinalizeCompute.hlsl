// turns the alive counter into the indirect draw command and resets it for the next frame
#include "ParticleCommon.hlsl"

RWStructuredBuffer<uint> drawArgs   : register(u0, space1); // vertexCount, instanceCount, firstVertex, firstInstance
RWStructuredBuffer<uint> aliveCount : register(u1, space1);

[numthreads(1, 1, 1)]
void main()
{
    drawArgs[0] = 6u;
    drawArgs[1] = aliveCount[0];
    drawArgs[2] = 0u;
    drawArgs[3] = 0u;
    aliveCount[0] = 0u;
}
