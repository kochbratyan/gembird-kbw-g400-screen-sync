Texture2D<float4> desktop : register(t0);
RWStructuredBuffer<float4> zones : register(u0);
cbuffer Layout : register(b0) {
    uint2 sourceSize;
    uint2 grid;
    uint4 crop;
    uint rotation;
    uint3 padding;
};

groupshared float3 sums[64];

[numthreads(8, 8, 1)]
void main(uint3 group : SV_GroupID, uint3 thread : SV_GroupThreadID, uint index : SV_GroupIndex) {
    uint2 span = crop.zw - crop.xy;
    uint2 first = crop.xy + group.xy * span / grid;
    uint2 end = max(first + 1, crop.xy + (group.xy + 1) * span / grid);
    float3 total = 0;
    for (uint y = first.y + thread.y; y < end.y; y += 8) {
        for (uint x = first.x + thread.x; x < end.x; x += 8) {
            uint2 p = uint2(x, y);
            if (rotation == 2) p = uint2(y, sourceSize.y - 1 - x);
            if (rotation == 3) p = sourceSize - 1 - p;
            if (rotation == 4) p = uint2(sourceSize.x - 1 - y, x);
            total += desktop.Load(int3(p, 0)).rgb;
        }
    }
    sums[index] = total;
    GroupMemoryBarrierWithGroupSync();
    for (uint offset = 32; offset > 0; offset >>= 1) {
        if (index < offset) sums[index] += sums[index + offset];
        GroupMemoryBarrierWithGroupSync();
    }
    if (index == 0) zones[group.y * grid.x + group.x] = float4(sums[0] / ((end.x - first.x) * (end.y - first.y)), 1);
}
