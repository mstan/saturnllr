Texture2D<float4> previous : register(t0, space0);
Texture2D<float4> current : register(t1, space0);
Texture2D<float4> vectors : register(t2, space0);
RWTexture2D<float4> image : register(u0, space1);

cbuffer Interpolate : register(b0, space2) {
    uint width, height, block;
    float time;
};

float4 sample_image(Texture2D<float4> texture, float2 position, uint2 size)
{
    position = clamp(position, 0.0, float2(size - 1));
    const int2 bounds = int2(size) - 1;
    const int2 lo = int2(position), hi = min(lo + 1, bounds);
    const float2 t = frac(position);
    const float4 top = lerp(texture.Load(int3(lo, 0)), texture.Load(int3(hi.x, lo.y, 0)), t.x);
    const float4 bottom = lerp(texture.Load(int3(lo.x, hi.y, 0)), texture.Load(int3(hi, 0)), t.x);
    return lerp(top, bottom, t.y);
}

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    const uint2 size = uint2(width, height);
    if (any(id.xy >= size))
        return;
    const float4 flow = sample_image(vectors, float2(id.xy) / block - 0.5, (size + block - 1) / block);
    const float4 a = sample_image(previous, float2(id.xy) - flow.xy * time, size);
    const float4 b = sample_image(current, float2(id.xy) - flow.zw * (1.0 - time), size);
    const float history_difference = max(abs(a.r - b.r), max(abs(a.g - b.g), abs(a.b - b.b)));
    // Pick the nearer image at disocclusions and hard cuts to avoid double silhouettes.
    image[id.xy] = history_difference > 0.4 ? (time < 0.5 ? a : b) : lerp(a, b, time);
}
