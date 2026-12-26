// A small picture of the brightness, each texel the mean of 4 by 4 dots.
Texture2D<float4> source : register(t0, space0);
RWTexture2D<float4> image : register(u0, space1);

cbuffer Reduce : register(b0, space2) {
    uint width, height, scale, unused;
};

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    const uint2 size = uint2(width, height) / (4 * scale);
    if (any(id.xy >= size))
        return;
    float sum = 0;
    for (uint y = 0; y < 4; ++y)
        for (uint x = 0; x < 4; ++x)
            sum += dot(source.Load(int3((id.xy * 4 + uint2(x, y)) * scale + scale / 2, 0)).rgb, float3(0.25, 0.5, 0.25));
    image[id.xy] = sum / 16;
}
