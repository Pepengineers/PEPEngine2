#pragma once
#include <cstdint>
#include "Common/EnumMetadata.h"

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

// Local AO execution point in Bistro.
enum class GDX12AOExecutionPoint : std::uint8_t { AfterDepthPrepass, BeforeLighting, Auto, Count };
PEP_ENUM_METADATA(GDX12AOExecutionPoint,
    PEP_DISPLAY_NAME(AfterDepthPrepass, "After depth prepass")
    PEP_DISPLAY_NAME(BeforeLighting, "Before lighting")
)
GDX12AOExecutionPoint GetAmbientOcclusionExecutionPoint();
