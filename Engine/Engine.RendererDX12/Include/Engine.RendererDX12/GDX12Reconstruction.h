#pragma once
#include <cstdint>
#include <string>
#include <utility>
#include "Common/EnumMetadata.h"

enum class GDX12UpscalerProvider : std::uint8_t { Native, XeSS, FSR, DLSS, NIS, TAA = 5, Count };
PEP_ENUM_METADATA(GDX12UpscalerProvider, PEP_DISPLAY_NAME(TAA, "TAA / TAAU"))
// Default keeps each SDK's preferred preset; XeSS defaults to Ultra Quality Plus.
enum class GDX12UpscalerQuality : std::uint8_t { Default, NativeAA, Quality, Balanced, Performance, UltraPerformance, UltraQuality, UltraQualityPlus, Count };
PEP_ENUM_METADATA(GDX12UpscalerQuality,
    PEP_DISPLAY_NAME(Default, "SDK default")
    PEP_DISPLAY_NAME(NativeAA, "Native AA")
    PEP_DISPLAY_NAME(UltraPerformance, "Ultra Performance")
    PEP_DISPLAY_NAME(UltraQuality, "Ultra Quality")
    PEP_DISPLAY_NAME(UltraQualityPlus, "Ultra Quality Plus")
)

struct GDX12ReconstructionSettings
{
    GDX12UpscalerProvider Provider = GDX12UpscalerProvider::XeSS;
    GDX12UpscalerQuality Quality = GDX12UpscalerQuality::Default;
    uint64_t Restart = 0;
    bool operator==(const GDX12ReconstructionSettings& other) const
    { return Provider == other.Provider && Quality == other.Quality && Restart == other.Restart; }
};

struct GDX12ReconstructionStatus
{
    GDX12ReconstructionSettings Requested;
    GDX12UpscalerProvider Effective = GDX12UpscalerProvider::Native;
    std::string FallbackReason;
    uint64_t Generation = 0;
};

GDX12ReconstructionSettings GetReconstructionSettings();
class GDX12Device;
// Query temporal SDK dimensions without creating frame resources. An empty size means unavailable.
std::pair<uint32_t, uint32_t> QuerySdkRenderSize(GDX12Device&, GDX12UpscalerProvider,
    GDX12UpscalerQuality, uint32_t outputWidth, uint32_t outputHeight);
float GetTAAHistoryWeight();
float GetTAAVarianceGamma();
