#include "CBufferStructures.hlsl"

ConstantBuffer<CameraCB> Camera : register(b1);
Texture2D<float> SceneDepth : register(t0);

// Camera matrices use centimetres. Both effects integrate density per metre.
void SceneRay(uint2 pixel, uint2 size, out float3 direction, out float distanceMeters)
{
    float2 ndc = (float2(pixel) + 0.5f) / size * float2(2, -2) + float2(-1, 1);
    float4 world = mul(float4(ndc, SceneDepth[pixel], 1), Camera.InvViewProj);
    float3 offset = world.xyz - Camera.CameraLocation * world.w;
    float len = length(offset);
    direction = offset / max(len, 1e-10f);
    // At the clear depth an infinite reverse-Z projection gives a direction with w = 0.
    distanceMeters = world.w > 0 ? 0.01f * len / world.w : 3.402823e+38f;
}
