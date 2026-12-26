Texture2D<float4> image : register(t0, space0);
RWTexture2D<float4> presented : register(u0, space1);

cbuffer Present : register(b0, space2) {
    uint2 picture, output;
};

// Every output pixel is the average of the picture area it covers, so all dots keep the same size
// at any window size and nothing crawls when the picture scrolls. runner/present_scale.c does the same.
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= output))
        return;
    // In units of 1/output of a picture pixel, so that the edges are exact.
    const uint2 first = id.xy * picture, last = first + picture;
    const uint2 low = first / output, high = (last - 1) / output;
    float3 sum = 0;
    for (uint y = low.y; y <= high.y; ++y) {
        const uint rows = min(last.y, (y + 1) * output.y) - max(first.y, y * output.y);
        float3 row = 0;
        for (uint x = low.x; x <= high.x; ++x) {
            const uint columns = min(last.x, (x + 1) * output.x) - max(first.x, x * output.x);
            row += image.Load(int3(x, y, 0)).rgb * columns;
        }
        sum += row * rows;
    }
    presented[id.xy] = float4(sum / ((float)picture.x * picture.y), 1);
}
