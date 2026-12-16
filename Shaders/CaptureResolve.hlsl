// filters a supersampled MeshCapture target down to straight alpha: rgb is the average of the covered samples,
// alpha the share of them. pixels with none take the color of covered neighbours (alpha stays 0), so filtering
// and mips do not fringe the edges

cbuffer ps_params : register(b0, space3)
{
    float4 uSource;   // x, y size of the supersampled source, z samples per side, w dilation radius in pixels
    float4 uTarget;   // x, y top left of the output rect, z width of one view in pixels
    float4 uFallback; // rgb of pixels with no covered neighbour
};

Texture2D<float4> Source : register(t0, space2);
SamplerState      SourceSampler : register(s0, space2);

float4 vert(uint vertexID : SV_VertexID) : SV_Position
{
    float2 corner = float2((vertexID << 1) & 2, vertexID & 2);
    return float4(corner * 2.0f - 1.0f, 0.0f, 1.0f);
}

// adds the covered samples of one output pixel
float4 Block(int2 pixel, int samples)
{
    float3 sum = float3(0.0f, 0.0f, 0.0f);
    float hits = 0.0f;
    for (int y = 0; y < samples; y++)
    {
        for (int x = 0; x < samples; x++)
        {
            float2 uv = (float2(pixel * samples + int2(x, y)) + 0.5f) / uSource.xy;
            float4 texel = Source.SampleLevel(SourceSampler, uv, 0.0f);
            sum += texel.rgb * step(0.5f, texel.a);
            hits += step(0.5f, texel.a);
        }
    }
    return float4(sum, hits);
}

float4 frag(float4 position : SV_Position) : SV_Target0
{
    int2 pixel = int2(position.xy - uTarget.xy);
    int samples = int(uSource.z + 0.5f);
    float4 own = Block(pixel, samples);
    if (own.a > 0.0f) return float4(own.rgb / own.a, own.a / float(samples * samples));

    int radius = int(uSource.w + 0.5f);
    int viewWidth = int(uTarget.z + 0.5f);
    int column = pixel.x / viewWidth;
    int2 size = int2(uSource.xy) / samples;
    float3 sum = float3(0.0f, 0.0f, 0.0f);
    float weight = 0.0f;
    [loop] for (int dy = -radius; dy <= radius; dy++)
    {
        [loop] for (int dx = -radius; dx <= radius; dx++)
        {
            int2 other = pixel + int2(dx, dy);
            if (other.y < 0 || other.y >= size.y || other.x < column * viewWidth || other.x >= (column + 1) * viewWidth)
                continue;
            float4 block = Block(other, samples);
            float w = 1.0f / (1.0f + float(dx * dx + dy * dy) * float(dx * dx + dy * dy));
            sum += block.rgb * w;
            weight += block.a * w;
        }
    }
    return float4(weight > 0.0f ? sum / weight : uFallback.rgb, 0.0f);
}
