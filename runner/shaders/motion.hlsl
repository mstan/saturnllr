Texture2D<float4> previous : register(t0, space0);
Texture2D<float4> current : register(t1, space0);
RWTexture2D<float4> vectors : register(u0, space1);

cbuffer Motion : register(b0, space2) {
    uint width, height, scale, block;
};

float luminance(Texture2D<float4> image, int2 position)
{
    const int2 bounds = int2(width, height) - 1;
    return dot(image.Load(int3(clamp(position, int2(0, 0), bounds), 0)).rgb,
               float3(0.25, 0.5, 0.25));
}

float2 estimate(Texture2D<float4> from, Texture2D<float4> to, int2 center)
{
    const int2 offsets[5] = {int2(0, 0), int2(-2, -2), int2(2, -2), int2(-2, 2), int2(2, 2)};
    float original[5];
    for (uint i = 0; i < 5; ++i)
        original[i] = luminance(from, center + offsets[i] * int(scale));
    int2 best = 0;
    float best_cost = 0;
    for (int step = 8; step > 0; step /= 2) {
        const int2 seed = best;
        best_cost = 1e9;
        for (int y = -1; y <= 1; ++y) {
            for (int x = -1; x <= 1; ++x) {
                const int2 candidate = seed + int2(x, y) * step;
                float cost = 0.002 * (abs(candidate.x) + abs(candidate.y));
                for (uint j = 0; j < 5; ++j)
                    cost += abs(original[j] - luminance(to, center + (offsets[j] + candidate) * int(scale)));
                if (cost < best_cost) {
                    best_cost = cost;
                    best = candidate;
                }
            }
        }
    }
    return best_cost < 0.54 ? float2(best) * scale : float2(0, 0);
}

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    const uint2 extent = (uint2(width, height) + block - 1) / block;
    if (any(id.xy >= extent))
        return;
    const int2 center = int2(id.xy * block + block / 2);
    vectors[id.xy] = float4(estimate(previous, current, center), estimate(current, previous, center));
}
