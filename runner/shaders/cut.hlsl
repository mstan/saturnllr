// The share of the picture that is not in the other one, wherever it may have moved to. After a cut that is most of it. Something alike
// is found nearly anywhere, but searched for from there, it does not lead back.
Texture2D<float4> previous_small : register(t0, space0);
Texture2D<float4> current_small : register(t1, space0);
Texture2D<float4> vectors : register(t2, space0);
RWTexture2D<float4> share : register(u0, space1);

cbuffer Cut : register(b0, space2) {
    uint width, height, scale, block;
};

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy))
        return;
    const int2 extent = int2((uint2(width, height) + block - 1) / block), bounds = int2(uint2(width, height) / (4 * scale)) - 1;
    float lost = 0;
    for (int y = 0; y < extent.y; ++y) {
        for (int x = 0; x < extent.x; ++x) {
            const float2 flow = vectors.Load(int3(x, y, 0)).xy;
            const int2 at = int2(x, y) * 2, motion = int2(round(flow / (4 * scale)));
            const int2 there = clamp(int2(x, y) + int2(round(flow / block)), int2(0, 0), extent - 1);
            const float2 back = abs(flow + vectors.Load(int3(there, 0)).zw);
            float difference = 0;
            for (int i = 0; i < 4; ++i) {
                const int2 place = at + int2(i % 2, i / 2);
                difference += abs(previous_small.Load(int3(clamp(place, int2(0, 0), bounds), 0)).r -
                                  current_small.Load(int3(clamp(place + motion, int2(0, 0), bounds), 0)).r);
            }
            lost += difference > 0.24 || max(back.x, back.y) > block;
        }
    }
    share[id.xy] = lost / (extent.x * extent.y);
}
