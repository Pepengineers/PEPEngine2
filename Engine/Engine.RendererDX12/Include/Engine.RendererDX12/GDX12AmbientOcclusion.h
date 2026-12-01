#pragma once
#include <cstdint>

enum class GDX12AOResolution : int { Full, Half, Count };

struct GDX12AOSettings
{
    int Enabled;
    int Quality;
    int Implementation;
    GDX12AOResolution Resolution;
    int Samples;
    int Directions;
    int Steps;
    int DenoisePasses;
    int GTAOSlices;
    int GTAOSteps;
    int CACAOQuality;
    float RadiusCm;
    float Intensity;
    float BiasCm;
    float HorizonBias;
    float FadeStartCm;
    float FadeEndCm;
    float Sharpness;
    float GTAOFalloff;
    float GTAOThinOccluder;
    float CACAOPower;
    float CACAOClamp;
    float CACAODetail;
    float CACAOAdaptiveLimit;

    bool IsActive() const { return Enabled && Quality != 0 && Intensity > 0; }
};

// One validated snapshot per frame; resolving presets never writes back to CVars.
GDX12AOSettings GetAmbientOcclusionSettings();
GDX12AOSettings GetAmbientOcclusionSettings(int quality);

// 0 after depth prepass, 1 before deferred lighting. Snapshotted by RenderModule.
enum class GDX12AOExecutionPoint : std::uint8_t { AfterDepthPrepass, BeforeLighting, Auto, Count };
GDX12AOExecutionPoint GetAmbientOcclusionExecutionPoint();
