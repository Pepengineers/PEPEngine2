#pragma once

#include "BistroPlacementSearch.h"
#include "BistroBenchmarkModel.h"

namespace BistroPlacement
{
extern const SearchDefinition QualityDefinition, PerformanceDefinition;

using Provider = GDX12UpscalerProvider;
using Preset = GDX12UpscalerQuality;
inline constexpr Provider NativeProviders[]{Provider::TAA, Provider::DLSS, Provider::FSR, Provider::XeSS};
inline constexpr size_t ParticlePlacement = 2, SkyView = 6, AerialPerspective = 7, AtriumCanvas = 9, TerraceCanvas = 10;
inline constexpr std::pair<size_t, size_t> PlacementGroups[]{
    {Post, HUD}, {SkyView, AerialPerspective}, {AtriumCanvas, TerraceCanvas}, {ParticlePlacement, Transparency}};
inline constexpr std::pair<size_t, size_t> TechniqueOwners[]{
    {0, AO}, {2, Wind}, {3, 2}, {WaterQuality, Water}, {5, Clouds}, {10, 6}, {10, 7},
    {13, HUD}, {16, 5}, {SunShadowQuality, SunShadow}};

template<size_t Field = 0, class... Values>
const char* RankCriterion(const std::tuple<Values...>& a, const std::tuple<Values...>& b,
    const std::array<const char*, sizeof...(Values)>& names)
{
    if constexpr (Field == sizeof...(Values)) return "equal rank";
    else
    {
        const auto& left = std::get<Field>(a);
        const auto& right = std::get<Field>(b);
        if (left < right || right < left) return names[Field];
        return RankCriterion<Field + 1>(a, b, names);
    }
}

bool HasSupplementalPlacementWindows(const Result& result);
bool HasMeasuredPlacementWindows(const Result& result);
}
