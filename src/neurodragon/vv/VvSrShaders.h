#pragma once

namespace neurodragon::vv::sr {

// VV SR inline HLSL: kept out of the translation unit so the shader text and
// the pipeline that compiles it stay readable side by side.

constexpr char const* kPrepShader = R"hlsl(
cbuffer P : register(b0)
{
    uint W;
    uint H;
    uint Mode;   // bit 2: the engine texture carries the vector in .zw; bit 4: force zero motion
    uint Pad;
};
Texture2D<float4>   Color    : register(t0);
Texture2D<float>    Depth    : register(t1);
// R3 stage C: the engine's own motion vectors (arg11 / InputBufferMotionVectors) - a
// composite G-buffer whose .zw is the render-resolution-normalized displacement.
Texture2D<float4>   EngineMv : register(t7);
RWTexture2D<float4> OutColor : register(u0);
RWTexture2D<float>  OutDepth : register(u1);
RWTexture2D<float2> OutMv    : register(u2);

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= W || id.y >= H)
    {
        return;
    }
    OutColor[id.xy] = float4(Color.Load(int3(id.xy, 0)).rgb, 1.0);
    const float d = Depth.Load(int3(id.xy, 0));
    OutDepth[id.xy] = d;

    float4 engineMv = EngineMv.Load(int3(id.xy, 0));
    float2 stored = ((Mode & 2u) != 0u) ? engineMv.zw : engineMv.xy;
    // {z, -w} is the velocity (current - previous). DLSS wants the map current ->
    // previous in render pixels: negate x, keep y.
    OutMv[id.xy] = ((Mode & 4u) != 0u)
        ? float2(0.0, 0.0)
        : float2(-stored.x, stored.y) * float2(float(W), float(H));
}
)hlsl";

// R3 stage B: the DLSS output (RGBA16F, display size) is already in the same domain
// as TAAU's output, so this pass is a straight copy - no exposure, no encode. The
// fullscreen triangle needs no vertex buffer; the PS loads the source by pixel.
constexpr char const* kArg10VsShader = R"hlsl(
void main(uint id : SV_VertexID, out float4 pos : SV_Position)
{
    float2 p = float2((id << 1) & 2, id & 2);
    pos = float4(p * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
}
)hlsl";

constexpr char const* kArg10PsShader = R"hlsl(
Texture2D<float4> Src : register(t0);
float4 main(float4 pos : SV_Position) : SV_Target
{
    return Src.Load(int3(int2(pos.xy), 0));
}
)hlsl";

} // namespace neurodragon::vv::sr
