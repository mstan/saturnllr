Texture2D<float4> previous : register(t0, space0);
Texture2D<float4> current : register(t1, space0);
Texture2D<float4> vectors : register(t2, space0);
Texture2D<float4> cut : register(t3, space0);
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

float difference(float4 a, float4 b)
{
    return max(abs(a.r - b.r), max(abs(a.g - b.g), abs(a.b - b.b)));
}

// Whether both pictures have the same thing here: this dot and the ones around it.
bool still(int2 position)
{
    const int dot_size = int(block / 8);
    for (int i = 0; i < 9; ++i) {
        const int3 at = int3(clamp(position + int2(i % 3 - 1, i / 3 - 1) * dot_size, int2(0, 0), int2(width, height) - 1), 0);
        if (difference(previous.Load(at), current.Load(at)) > 0.03)
            return false;
    }
    return true;
}

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    const uint2 size = uint2(width, height);
    if (any(id.xy >= size))
        return;
    // Nothing lies between two scenes.
    if (cut.Load(int3(0, 0, 0)).r > 0.5) {
        image[id.xy] = previous.Load(int3(id.xy, 0));
        return;
    }
    if (still(int2(id.xy))) {
        image[id.xy] = current.Load(int3(id.xy, 0));
        return;
    }
    const float4 flow = sample_image(vectors, float2(id.xy) / block - 0.5, (size + block - 1) / block);
    const float2 from = float2(id.xy) - flow.xy * time, to = float2(id.xy) - flow.zw * (1.0 - time);
    const float4 a = sample_image(previous, from, size), b = sample_image(current, to, size);
    if (difference(a, b) < 0.2) {
        image[id.xy] = lerp(a, b, time);
        return;
    }
    // One of them is covered here. A display over the picture stands still and is nobody's motion. Otherwise take the nearer in time.
    const bool a_still = still(int2(from)), b_still = still(int2(to));
    image[id.xy] = a_still != b_still ? (a_still ? b : a) : time < 0.5 ? a : b;
}
