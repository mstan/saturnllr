Texture2D<float4> previous : register(t0, space0);
Texture2D<float4> current : register(t1, space0);
Texture2D<float4> previous_small : register(t2, space0);
Texture2D<float4> current_small : register(t3, space0);
RWTexture2D<float4> vectors : register(u0, space1);

cbuffer Motion : register(b0, space2) {
    uint width, height, scale, block;
};

float luminance(Texture2D<float4> image, int2 dot_position)
{
    const int2 bounds = int2(width, height) - 1;
    return dot(image.Load(int3(clamp(dot_position * int(scale) + int(scale / 2), int2(0, 0), bounds), 0)).rgb, float3(0.25, 0.5, 0.25));
}

float reduced(Texture2D<float4> image, int2 position)
{
    const int2 bounds = int2(width, height) / int(4 * scale) - 1;
    return image.Load(int3(clamp(position, int2(0, 0), bounds), 0)).r;
}

// How far the 8 by 8 dots at corner go, in dots: first over the small picture, then to the dot.
float2 estimate(Texture2D<float4> from, Texture2D<float4> to, Texture2D<float4> from_small, Texture2D<float4> to_small, int2 corner)
{
    const int2 place = corner / 4 - 1;
    float wide[16], near[16];
    uint i;
    for (i = 0; i < 16; ++i) {
        wide[i] = reduced(from_small, place + int2(i % 4, i / 4));
        near[i] = luminance(from, corner + int2(i % 4, i / 4) * 2);
    }
    int2 coarse = 0;
    float best = 1e9;
    int x, y;
    for (y = -7; y <= 7; ++y) {
        for (x = -10; x <= 10; ++x) {
            float cost = 0.012 * (abs(x) + abs(y));
            for (i = 0; i < 16; ++i)
                cost += abs(wide[i] - reduced(to_small, place + int2(i % 4, i / 4) + int2(x, y)));
            if (cost < best) {
                best = cost;
                coarse = int2(x, y);
            }
        }
    }
    int2 fine = 0;
    best = 1e9;
    // Zero motion again, so that what stands still stays exactly there.
    for (int candidate = -1; candidate < 49; ++candidate) {
        const int2 motion = candidate < 0 ? int2(0, 0) : coarse * 4 + int2(candidate % 7, candidate / 7) - 3;
        float cost = 0.004 * (abs(motion.x) + abs(motion.y));
        for (i = 0; i < 16; ++i)
            cost += abs(near[i] - luminance(to, corner + int2(i % 4, i / 4) * 2 + motion));
        if (cost < best) {
            best = cost;
            fine = motion;
        }
    }
    return best < 1.6 ? float2(fine) * scale : float2(0, 0);
}

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    const uint2 extent = (uint2(width, height) + block - 1) / block;
    if (any(id.xy >= extent))
        return;
    const int2 corner = int2(id.xy * (block / scale));
    vectors[id.xy] = float4(estimate(previous, current, previous_small, current_small, corner),
                            estimate(current, previous, current_small, previous_small, corner));
}
