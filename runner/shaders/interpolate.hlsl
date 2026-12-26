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

int3 dot_at(int2 position)
{
    return int3(clamp(position, int2(0, 0), int2(width, height) - 1), 0);
}

// Whether both pictures have the same thing here: this dot, and enough around it for the corner of something.
bool still(int2 position)
{
    const int dot_size = int(block / 8);
    int same = 0;
    for (int i = 0; i < 9; ++i) {
        const int3 at = dot_at(position + int2(i % 3 - 1, i / 3 - 1) * dot_size);
        const bool here = difference(previous.Load(at), current.Load(at)) <= 0.004;
        if (i == 4 && !here)
            return false;
        same += here;
    }
    return same >= 4;
}

// How unlike the two pictures are along a motion through this dot.
float mismatch(float2 position, float2 motion)
{
    const int2 from = int2(round(position - motion * time)), to = int2(round(position + motion * (1.0 - time)));
    const int step = int(block / 4);
    float sum = 0;
    for (int i = 0; i < 5; ++i) {
        const int2 place = int2(i == 1 ? -step : i == 2 ? step : 0, i == 3 ? -step : i == 4 ? step : 0);
        sum += difference(previous.Load(dot_at(from + place)), current.Load(dot_at(to + place)));
    }
    return sum;
}

// The motion through this dot: between blocks that go the same way what lies between them, otherwise the one that fits best.
float2 motion_at(float2 position)
{
    const int2 extent = int2((uint2(width, height) + block - 1) / block);
    const float2 place = position / block - 0.5;
    const int2 corner = int2(floor(place));
    float4 flows[4];
    float2 low = 1e9, high = -1e9;
    int i;
    for (i = 0; i < 4; ++i) {
        flows[i] = vectors.Load(int3(clamp(corner + int2(i % 2, i / 2), int2(0, 0), extent - 1), 0));
        low = min(low, min(flows[i].xy, -flows[i].zw));
        high = max(high, max(flows[i].xy, -flows[i].zw));
    }
    const float2 t = saturate(place - corner);
    const float4 between = lerp(lerp(flows[0], flows[1], t.x), lerp(flows[2], flows[3], t.x), t.y);
    const float2 mean = (between.xy - between.zw) / 2;
    if (all(high - low <= float(block / 8)))
        return mean;
    float2 best = 0;
    float least = mismatch(position, best);
    for (i = 0; i < 8; ++i) {
        const float2 motion = i < 4 ? flows[i].xy : -flows[i - 4].zw;
        const float unlike = mismatch(position, motion);
        if (unlike < least) {
            least = unlike;
            best = motion;
        }
    }
    return best;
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
    const float2 motion = motion_at(float2(id.xy));
    const float2 from = float2(id.xy) - motion * time, to = float2(id.xy) + motion * (1.0 - time);
    const float4 a = sample_image(previous, from, size), b = sample_image(current, to, size);
    if (difference(a, b) < 0.2) {
        image[id.xy] = lerp(a, b, time);
        return;
    }
    // One of them is covered here. A display over the picture stands still and is nobody's motion. Otherwise take the nearer in time.
    const bool a_still = still(int2(from)), b_still = still(int2(to));
    image[id.xy] = a_still != b_still ? (a_still ? b : a) : time < 0.5 ? a : b;
}
