Texture2D<float4> image : register(t0, space0);
RWTexture2D<float4> resolved : register(u0, space1);

cbuffer Resolve : register(b0, space2) {
    uint width, height, grid, samples;
};

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= width || id.y >= height)
        return;
    float4 sum = 0;
    for (uint y = 0; y < grid; ++y) {
        for (uint x = 0; x < grid; ++x) {
            if (samples == grid * grid || ((x + y) & 1) == 0)
                sum += image.Load(int3(id.xy * grid + uint2(x, y), 0));
        }
    }
    resolved[id.xy] = sum / samples;
}
