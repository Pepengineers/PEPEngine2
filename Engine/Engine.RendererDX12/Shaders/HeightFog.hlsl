// Adapted from A-661/Multi-GPU-Render-DX12, MGPU-ExponentialHeightFog.
#include "VolumetricRay.hlsli"

cbuffer Fog : register(b0)
{
    float3 Color;
    float Density;
    float HeightFalloff;
    float BaseHeight;
    float StartDistance;
    float MaxOpacity;
    float MaxDistance;
};

RWTexture2D<float> Mask : register(u0);

[numthreads(8, 8, 1)]
void Trace(uint2 pixel : SV_DispatchThreadID)
{
    uint2 size;
    Mask.GetDimensions(size.x, size.y);
    if (any(pixel >= size)) return;
    float3 direction;
    float distance;
    SceneRay(pixel, size, direction, distance);
    float end = min(distance, MaxDistance);
    float start = max(StartDistance, 0);
    float segment = max(end - start, 0);
    float cameraHeight = Camera.CameraLocation.y * 0.01f - BaseHeight;
    float lowerHeight = cameraHeight + min(start * direction.y, end * direction.y);
    float falloff = max(HeightFalloff, 0);
    float delta = falloff * abs(direction.y) * segment;
    // Integral of exp(-height * falloff), including horizontal rays and zero falloff.
    float mean = delta < 1e-3f ? 1 - 0.5f * delta : (1 - exp(-delta)) / delta;
    float tau = max(Density, 0) * exp(clamp(-falloff * lowerHeight, -80, 80)) * segment * mean;
    Mask[pixel] = min(1 - exp(-tau), saturate(MaxOpacity));
}
