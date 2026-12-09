#include "BistroPlacementSearch.h"
#include "BistroParticleBudget.h"
#include "BistroBenchmarkModel.h"
#include "BistroProbeSettings.h"
#include "Techniques/CloudPictureTexture.h"
#include "Techniques/SceneAO.h"
#include "Engine.RendererDX12/GDX12LocalLights.h"
#include "Engine.RendererDX12/GDX12Reconstruction.h"
#include "Engine.RendererDX12/RenderPasses/GDX12DepthOfFieldPass.h"
#include "Engine.RendererDX12/RenderPasses/GDX12SSSRPass.h"
#include <cassert>
#include <cmath>
#include <filesystem>
#include <numeric>
#include <ostream>
#include <utility>

namespace BistroPlacement
{
namespace
{
using Provider = GDX12UpscalerProvider;
using Preset = GDX12UpscalerQuality;
constexpr Provider NativeProviders[]{Provider::TAA, Provider::DLSS, Provider::FSR, Provider::XeSS};
constexpr Preset ImageOrder[]{Preset::UltraPerformance, Preset::Performance, Preset::Balanced,
    Preset::Quality, Preset::UltraQuality, Preset::UltraQualityPlus};
constexpr std::array UpscaleComparisonProviders{Provider::DLSS, Provider::FSR, Provider::XeSS, Provider::NIS};
constexpr size_t CommonPlacementWindowCount = 4;
bool CanRequestMode(int provider, int preset);
size_t ImageRank(int preset);

constexpr std::pair<size_t, size_t> TechniqueOwners[]{
    {0, AO}, {2, Wind}, {3, 2}, {WaterQuality, Water}, {5, Clouds}, {10, 6}, {10, 7},
    {13, HUD}, {16, 5}, {SunShadowQuality, SunShadow}};

constexpr TechniqueId QualityTechniqueOrder[]{
    TechniqueId::Water, TechniqueId::SunShadows, TechniqueId::LocalShadows, TechniqueId::VolumetricClouds,
    TechniqueId::ReflectionProbes, TechniqueId::Particles, TechniqueId::Atmosphere, TechniqueId::ScreenSpaceReflections,
    TechniqueId::AmbientOcclusion, TechniqueId::Grass, TechniqueId::DepthOfField, TechniqueId::CloudPicture,
    TechniqueId::Wind, TechniqueId::MotionBlur, TechniqueId::Skinning, TechniqueId::Trees,
    TechniqueId::Sky, TechniqueId::Hud, TechniqueId::Canvas};
static_assert(std::size(QualityTechniqueOrder) == std::size(Techniques));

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

const char* ModeName(int preset)
{
    switch (Preset(preset))
    {
    case Preset::UltraPerformance: return "Ultra Performance";
    case Preset::Performance: return "Performance";
    case Preset::Balanced: return "Balanced";
    case Preset::Quality: return "Quality";
    case Preset::UltraQuality: return "Ultra Quality";
    case Preset::UltraQualityPlus: return "Ultra Quality Plus";
    default: return "Native";
    }
}
}

const char* ImageModeName(ImageMode mode)
{
    switch (mode)
    {
    case ImageMode::NoAA: return "No AA";
    case ImageMode::NativeAA: return "Native AA";
    case ImageMode::Upscaled: return "Upscaled";
    }
    return "";
}

const char* ReasonText(TrialFailure reason)
{
    switch (reason)
    {
    case TrialFailure::None: return "";
    case TrialFailure::OutputUnavailable: return "requested output size unavailable";
    case TrialFailure::PostAdapterUnavailable: return "requested post adapter unavailable";
    case TrialFailure::ImageModeUnavailable: return "requested image mode unavailable";
    case TrialFailure::DifferentInternalResolution: return "internal resolution differs from measured probe";
    case TrialFailure::CloudTextureUnavailable: return "requested cloud picture texture unavailable";
    case TrialFailure::FrameGenerationActive: return "frame generation is active";
    case TrialFailure::NoReconstructionFrame: return "no successful reconstruction frame";
    case TrialFailure::ReconstructionFailed: return "reconstruction failed";
    case TrialFailure::DisplayChanged: return "effective display or reconstruction changed";
    case TrialFailure::FrameConfigurationChanged: return "effective display, reconstruction or frame generation changed";
    case TrialFailure::PostAdapterChanged: return "post adapter changed during measurement";
    case TrialFailure::PresentationChanged: return "effective presentation adapter differs from the measured layout";
    case TrialFailure::PostPresentationUnavailable: return "presentation could not move to the post adapter";
    case TrialFailure::RenderSettingsChanged: return "render settings changed during measurement";
    case TrialFailure::IncompleteCoverage: return "incomplete route coverage";
    case TrialFailure::UnexpectedCrossGpuWork: return "unexpected cross-GPU work";
    case TrialFailure::NoRenderedSamples: return "no rendered samples";
    case TrialFailure::MemoryBudget: return "skipped: estimated GPU memory budget";
    case TrialFailure::ReflectionDeadlineMissed: return "reflection face deadline missed";
    case TrialFailure::RemotePublicationStalled: return "remote publication did not become ready";
    case TrialFailure::SdkBudget: return "time reserved for reference FPS probe and full route";
    case TrialFailure::MeasurementBudget: return "phase budget exhausted";
    case TrialFailure::FullRouteReserve: return "time reserved for full route";
    case TrialFailure::SubmissionMissing: return "reconstruction submission missing";
    case TrialFailure::EstimatedTooSlow: return u8"Р С—РЎР‚Р С•Р С—РЎС“РЎвЂ°Р ВµР Р… Р С—Р С• Р С•РЎвЂ Р ВµР Р…Р С”Р Вµ";
    }
    return "";
}

TrialPurpose Trial::Purpose() const
{
    if (IsCalibration) return TrialPurpose::Calibration;
    if (InspectImage) return TrialPurpose::SdkAvailability;
    if (Reference) return TrialPurpose::Reference;
    if (Comparison) return Full ? TrialPurpose::ChallengerFullRoute : TrialPurpose::ChallengerProbe;
    return Full ? TrialPurpose::FullRoute : TrialPurpose::Probe;
}

void Config::WriteCacheKey(std::ostream& key) const
{
    key << Provider << ' ' << Preset << ' ' << int(ProbeFrequency) << ' ' << ProbeCapture << ' ' << ProbeDelivery << ' ' << RemoteAOFilter;
    for (auto level : Levels) key << ' ' << int(level);
    for (size_t i = 0; i < Owners.size(); ++i) key << ' ' << Owners[i] << '/' << Sync[i];
    if (LocalProjectedWind) key << " projected wind";
    if (SingleRemoteSunCascade) key << " single remote sun cascade";
}

const char* PurposeName(TrialPurpose purpose)
{
    switch (purpose)
    {
    case TrialPurpose::Calibration: return "Checkpoint calibration";
    case TrialPurpose::Probe: return "Candidate probe";
    case TrialPurpose::FullRoute: return "Full route";
    case TrialPurpose::SdkAvailability: return "SDK availability";
    case TrialPurpose::Reference: return "Full-route reference";
    case TrialPurpose::ChallengerProbe: return "Challenger probe";
    case TrialPurpose::ChallengerFullRoute: return "Full-route challenger";
    }
    return "";
}

const char* CandidateClassName(CandidateClass candidate)
{
    switch (candidate)
    {
    case CandidateClass::Default: return "Default";
    case CandidateClass::Scheduled: return "Scheduled probe";
    case CandidateClass::Priority: return "Priority probe";
    case CandidateClass::MeasuredRefinement: return "Refinement of measured placement";
    case CandidateClass::Mixed: return "Combination of measured placements";
    case CandidateClass::NativeAA: return "Native AA on a measured placement";
    case CandidateClass::RaiseQuality: return "Single quality increase on a measured placement";
    }
    return "";
}

void Search::LinkBaseline(const std::vector<ReferenceSeed>& references)
{
    for (const auto& reference : references)
    {
        const auto mode = ReconstructionMode(reference.Provider, reference.Preset);
        if (!reference.PassId || reference.Output != _output || mode == ImageMode::NoAA ||
            (!_allowUpscalers && mode == ImageMode::Upscaled) ||
            !AllowsAutomaticReconstruction(reference.Provider, reference.Preset) ||
            reference.Provider < 0 || reference.Provider >= int(Provider::Count) ||
            reference.Preset < 0 || reference.Preset >= int(Preset::Count) ||
            reference.ProbeFrequency < Frequency::Off || reference.ProbeFrequency > Frequency::Epic ||
            reference.ProbeCapture < 0 || reference.ProbeCapture > 1 || reference.ProbeDelivery != 0 ||
            !std::isfinite(reference.Fps) || reference.Fps <= 0 ||
            !std::isfinite(reference.P95) || reference.P95 <= 0 ||
            std::any_of(reference.Levels.begin(), reference.Levels.end(), [](Level level) { return level < Off || level > Epic; }))
            continue;

        Result result;
        result.Id = reference.TrialId;
        result.PassId = reference.PassId;
        result.Output = reference.Output;
        result.Render = reference.Render;
        result.Fps = reference.Fps;
        result.P95 = reference.P95;
        result.Activity = reference.Activity;
        if (reference.ShadowTexels && std::isfinite(*reference.ShadowTexels) && *reference.ShadowTexels >= 0 &&
            std::all_of(reference.SectionShadowTexels.begin(), reference.SectionShadowTexels.end(), [](double texels) {
                return std::isfinite(texels) && (texels >= 0 || texels == -1);
            }))
        {
            result.ShadowTexels = reference.ShadowTexels;
            result.SectionShadowTexels = reference.SectionShadowTexels;
        }
        result.Valid = true;
        result.Settings.Provider = reference.Provider;
        result.Settings.Preset = reference.Preset;
        result.Settings.ProbeFrequency = reference.ProbeFrequency;
        result.Settings.ProbeCapture = reference.ProbeCapture;
        result.Settings.ProbeDelivery = reference.ProbeDelivery;
        result.Settings.LocalProjectedWind = reference.ProjectedWind && _windAlgorithm != "1";
        result.Settings.Levels = reference.Levels;
        result.Settings.Owners = _high.Owners;
        result.Settings.Sync = _high.Sync;
        auto effective = Canonical(result.Settings);
        if (effective.Levels != result.Settings.Levels) continue;
        result.Settings = std::move(effective);
        if (reference.Selected) _savedSelection = std::move(result);
        else _references.push_back(std::move(result));
    }
    std::sort(_references.begin(), _references.end(), [](const auto& a, const auto& b) {
        return std::tie(a.PassId, a.Id) < std::tie(b.PassId, b.Id);
    });
}

UnsupportedTechniques QueryUnsupportedTechniques(GDX12Device& device)
{
    UnsupportedTechniques reasons{};
    reasons[size_t(TechniqueId::AmbientOcclusion)] =
        BistroRender::SceneAO::UnsupportedReason(device, GetAmbientOcclusionSettings());
    reasons[size_t(TechniqueId::DepthOfField)] = GDX12DepthOfFieldPass::UnsupportedReason(device);
    reasons[size_t(TechniqueId::ScreenSpaceReflections)] = GDX12SSSRPass::UnsupportedReason(device);
    reasons[size_t(TechniqueId::CloudPicture)] = BistroRender::CloudPictureTexture::UnsupportedReason(device, true);
    return reasons;
}

void Search::Start(ConsoleModule& console, Size output, std::vector<int> adapters, bool remote,
    bool fixedWaterSubsteps, bool usesSkinningPreset, const std::set<std::wstring>& shadowFixtures, BistroBenchmarkData::RunJournal& journal,
    bool allowUpscalers, std::map<int, int> preferredProviders, PlacementSupport support)
{
    _adapters = std::move(adapters);
    _support = std::move(support);
    _rankedSingleTransfers.clear();
    _singleSunCascadePassed.clear();
    _transferJournal = &journal;
    _transferAsyncQueues = &console.FindConsoleVariable(L"Render.Queues.AsyncEnabled");
    _customCloudPicture = {console.FindConsoleVariable(L"Render.CloudPicture.Width").GetUInt(),
        console.FindConsoleVariable(L"Render.CloudPicture.Height").GetUInt()};
    _remote = remote;
    if (_remote)
    {
        _sunCascadeCount = console.FindConsoleVariable(L"Render.Shadows.Sun.CascadeCount").GetUInt();
        _sunNearCascades = console.FindConsoleVariable(L"Render.Shadows.Sun.NearCascades").GetUInt();
    }
    _aoDepthNormals = console.FindConsoleVariable(L"Render.DepthNormals.PrepassEnabled").GetBool();
    _windAlgorithm = console.FindConsoleVariable(L"Render.Wind.Algorithm").GetString();
    _output = output;
    _allowUpscalers = allowUpscalers;
    _preferredProviders = std::move(preferredProviders);
    _placements.assign(std::begin(Placements), std::end(Placements));
    for (size_t i = 0; i < BistroReflections::AdapterNames.size(); ++i)
        _placements.push_back({BistroReflections::AdapterNames[i], "Probe " + std::to_string(i)});
    _firstLocalShadow = _placements.size();
    if (!shadowFixtures.empty())
    {
        const UINT pages = console.FindConsoleVariable(L"Render.Shadows.Local.AtlasCount").GetUInt();
        for (UINT page = 0; page < pages; ++page)
        {
            RegisterLocalShadowPageSettings(page);
            _placements.push_back({LocalShadowPageAdapterName(page), "Local shadow page " + std::to_string(page),
                LocalShadowPageCrossSyncName(page), {int(ShadowCrossSync::Exact), int(ShadowCrossSync::Latest)}});
        }
    }
    _high.Owners.assign(_placements.size(), -1);
    _high.Sync.assign(_placements.size(), -1);
    _high.Levels.fill(High);
    _high.Provider = int(Provider::TAA);
    _high.Preset = int(Preset::NativeAA);
    _minimum = _high;
    for (size_t i = 0; i < std::size(Techniques); ++i)
    {
        const auto& technique = _techniques[i];
        if (!technique.Quality) continue;
        const auto& variable = console.FindConsoleVariable(technique.Quality);
        auto& levels = _values[i];
        levels.fill(-1);
        int firstActive = -1;
        for (int v = variable.GetEnumFirstValue(); v < variable.GetEnumFirstValue() + variable.GetEnumCount(); ++v)
        {
            const auto name = variable.GetEnumValueName(v);
            if (firstActive == -1 && name != "Off" && variable.IsValidString(std::to_string(v))) firstActive = v;
            if (name == "Off") levels[Off] = v;
            if (name == "Low") levels[Low] = v;
            if (name == "Mid" || name == "Medium") levels[Medium] = v;
            if (name == "High") levels[High] = v;
            if (name == "Epic" || name == "Ultra") levels[Epic] = v;
        }
        if (levels[Low] == -1 && firstActive >= 0 &&
            std::find(levels.begin() + Low, levels.end(), firstActive) == levels.end())
            levels[Low] = firstActive;
        for (const auto level : {Low, Medium, High, Epic})
            if (levels[level] >= 0)
            {
                _minimum.Levels[i] = level;
                break;
            }
        if (levels[High] == -1) levels[High] = variable.GetInt();
        if (levels[Medium] == -1) levels[Medium] = levels[High];
        if (levels[Epic] == -1) levels[Epic] = levels[High];
        if (levels[Off] == -1) levels[Off] = levels[High];
    }
    // The renderer exposes shadow quality as a discrete resolution.
    _values[SunShadowQuality] = {0, 512, 1024, 2048, 4096};
    using ShadowLevel = GDX12LocalShadowLevel;
    _values[LocalShadowQuality] = {int(GetLocalShadowProfile(ShadowLevel::Off).Face),
        int(GetLocalShadowProfile(ShadowLevel::Low).Face), int(GetLocalShadowProfile(ShadowLevel::Medium).Face),
        int(GetLocalShadowProfile(ShadowLevel::High).Face), int(GetLocalShadowProfile(ShadowLevel::Epic).Face)};
    _values[SkinningQuality][Epic] = _values[SkinningQuality][High];
    if (!usesSkinningPreset)
        _values[SkinningQuality][Medium] = _values[SkinningQuality][High];
    _values[WaterQuality][Epic] = _values[WaterQuality][High];
    if (fixedWaterSubsteps)
        _values[WaterQuality][Medium] = _values[WaterQuality][High];
    _fixedQuality[SkinningQuality] = !usesSkinningPreset;
    _fixedQuality[WaterQuality] = fixedWaterSubsteps;
    _minimum.Levels[SunShadowQuality] = _minimum.Levels[LocalShadowQuality] = Low;
    _high = Canonical(std::move(_high));
    _minimum = Canonical(std::move(_minimum));
    _medium = _high;
    _medium.Levels.fill(Medium);
    _medium = Canonical(std::move(_medium));
    if (_profile == Quality)
    {
        auto owners = _adapters;
        owners.insert(owners.begin(), -1);
        for (const int owner : owners)
        {
            auto config = _minimum;
            config.Owners[Post] = owner;
            config = Canonical(std::move(config));
            if (config.Owners[Post] != owner) continue;
            for (const auto provider : NativeProviders)
            {
                config.Provider = int(provider);
                _qualityWarmup.push_back(config);
            }
            if (!_allowUpscalers) continue;
            for (const auto provider : UpscaleComparisonProviders)
                for (auto it = std::rbegin(ImageOrder); it != std::rend(ImageOrder); ++it)
                    if (CanRequestMode(int(provider), int(*it)))
                    {
                        config.Provider = int(provider);
                        config.Preset = int(*it);
                        _qualityWarmup.push_back(config);
                    }
        }
    }
    if (_adapters.empty() && _remote)
        journal.Config("MultiGPU.Reason", "no secondary GPU available");
}

ConsoleVariablePatch Search::Patch(const Config& config) const
{
    ConsoleVariablePatch patch{
        {L"Render.Upscaler.Provider", std::to_string(config.Provider)},
        {L"Render.Upscaler.Quality", std::to_string(config.Preset)},
        {L"Render.AO.BlurOnSecondary", config.RemoteAOFilter ? "1" : "0"},
        {L"Render.Wind.Algorithm", config.Owners[Wind] >= 0 || config.LocalProjectedWind ? "1" : _windAlgorithm},
        {L"Render.ReflectionProbes.UseQualityPreset", "true"},
        {L"Render.ReflectionProbes.Count", std::to_string(config.Levels[ProbeQuality])},
        {L"Render.ReflectionProbes.Resolution", std::to_string(BistroReflections::Side(config.Levels[ProbeQuality] ?
            config.Levels[ProbeQuality] : Medium))},
        {L"Render.ReflectionProbes.PrefilterSamples", std::to_string(BistroReflections::Samples(config.Levels[ProbeQuality] ?
            config.Levels[ProbeQuality] : Medium))},
        {L"Render.ReflectionProbes.UpdateFrequency", std::to_string(int(config.ProbeFrequency))},
        {L"Render.ReflectionProbes.Implementation", std::to_string(config.ProbeCapture)},
        {L"Render.ReflectionProbes.First.Implementation", "-1"},
        {L"Render.ReflectionProbes.Schedule.Enabled", "false"},
        {L"Render.ReflectionProbes.TransferMode", std::to_string(config.ProbeDelivery)},
    };
    if (_remote)
        patch.emplace_back(L"Render.Shadows.Sun.NearCascades",
            std::to_string(config.SingleRemoteSunCascade ? _sunCascadeCount - 1 : _sunNearCascades));
    for (size_t i = 0; i < std::size(Techniques); ++i)
    {
        if (_techniques[i].Enable)
            patch.emplace_back(_techniques[i].Enable, config.Levels[i] == Off ? "false" : "true");
        if (_techniques[i].Quality && QualityValue(i, config.Levels[i]) >= 0)
            patch.emplace_back(_techniques[i].Quality, std::to_string(QualityValue(i, config.Levels[i])));
    }
    for (size_t i = 0; i < _placements.size(); ++i)
    {
        patch.emplace_back(_placements[i].Variable, std::to_string(config.Owners[i]));
        if (!_placements[i].Modes.empty())
            patch.emplace_back(_placements[i].Sync, std::to_string(config.Sync[i] < 0 ?
                _placements[i].Modes.front() : config.Sync[i]));
    }
    return patch;
}

unsigned Search::ParticlePopulation(Level level) const
{
    return level == Off ? 0u : BistroParticles::GetBudget(QualityValue(size_t(TechniqueId::Particles), level));
}

Trial Search::InitialTrial(const std::function<std::string(const ConsoleVariablePatch&)>& check)
{
    if (_profile == Performance)
    {
        const bool mediumFits = !check || check(Patch(_medium)).empty();
        auto trial = Make(mediumFits ? _medium : _minimum, mediumFits ? "first Native Medium probe" :
            "first Native minimum probe after Medium exceeded the estimated memory budget", false);
        trial.RequireLive = true;
        return trial;
    }
    auto trial = Make(_high, "first Native High probe", false);
    trial.RequireLive = true;
    return trial;
}

bool Search::BeginPhase(SearchPhase phase, int peer, BistroBenchmarkData::RunJournal& journal, bool reuseControl)
{
    if (_profile == Performance && _phase == SearchPhase::LocalUpscaled && _remote)
        _localUpscaledProbes = std::move(_short);
    _phase = phase;
    _stagePeer = peer;
    _fullMemorySkipsAtStageStart = _fullMemorySkips[Upscaled()];
    _extraPlacement = false;
    _tuningImage = false;
    _comparison.reset();
    _triedClosest = false;
    ClearProbeState();
    _probeIndex = 0;
    _controlAttempts = 0;
    _retryControl = false;
    _controlSkippedBeforeMeasurement = false;
    _stageFinalIssued = false;
    _stageFullConfirmed = false;
    _primaryPostChallenger = 0;
    _primaryPostSettings.reset();
    _primaryPostSample.reset();
    _saturatedProbes = _otherStageProbes = 0;
    _pendingRecheck = {};
    _completedRecheckControl.reset();
    _placementFinalists.clear();
    _finalistRecheck = false;
    _rechecks.clear();
    _recheckAttempts.clear();
    _nextPlacementImagePeer = 0;
    _inheritedLayout.reset();
    _inheritedImageReference.reset();
    _nativeHybrid.reset();
    _nativeHybridFamily.clear();
    _nativeLayoutFamily.clear();
    _nativeHybridTransferPresent.clear();
    _stageAnchor.reset();
    _transferAnchor.reset();
    if (Upscaled() && !_allowUpscalers) return false;
    if (_profile == Quality)
    {
        _quality = {};
        if (RemotePhase())
            if (const auto* incumbent = ModeLeader(Upscaled())) _quality.Incumbent = *incumbent;
        return Upscaled() ? ModeLeader(false) != nullptr : !RemotePhase() || _quality.Incumbent.has_value();
    }
    if (RemotePhase())
    {
        const auto* reference = ModeLeader(Upscaled());
        if (!reference)
        {
            journal.Config("PlacementDecision", "stage skipped without a confirmed reference in this image mode");
            return false;
        }
        _stageAnchor = *reference;
        _transferAnchor = *reference;
        _postTransfersPending = true;
        auto& control = _stageHandoffControls[Upscaled()];
        if (reuseControl && control && SameMeasuredRoute(*control, *reference))
        {
            journal.Config("PlacementDecision", "reused common-window control trial " + std::to_string(control->Id) +
                " for stage anchor trial " + std::to_string(reference->Id));
            _short.emplace(reference->Settings, std::move(*control));
            _scheduled.insert(reference->Settings);
        }
        control.reset();
        journal.Config("PlacementDecision", AllPlacementPeers() ?
            std::string("start shared ") + (Upscaled() ? "Upscaled" : "Native") +
                " placement from Single GPU trial " + std::to_string(reference->Id) :
            "GPU " + std::to_string(peer) + " added to " + ImageModeName(reference->Settings.Mode()) +
                " trial " + std::to_string(reference->Id) +
            " / additional adapters outside this stage held back");
        if (RemoteUpscaled()) PrepareInheritedPlacement(journal);
        SeedRemotePhase(journal);
        if (!Upscaled()) QueuePerformanceRestorations();
        return true;
    }
    if (LocalNativePerformance()) _performance = {};
    return true;
}

bool Search::UsesStagePeer(const Config& config) const
{
    return std::find(config.Owners.begin(), config.Owners.end(), _stagePeer) != config.Owners.end();
}

bool Search::CanAddWorkOn(int peer) const
{
    return peer == _stagePeer || (AllPlacementPeers() && std::find(_adapters.begin(), _adapters.end(), peer) != _adapters.end());
}

bool Search::StageHasPeer(int peer) const
{
    const auto rank = std::find(_adapters.begin(), _adapters.end(), peer);
    const auto last = std::find(_adapters.begin(), _adapters.end(), _stagePeer);
    return rank != _adapters.end() && (AllPlacementPeers() || (last != _adapters.end() &&
        (_profile == Quality ? rank <= last : rank == last)));
}

namespace
{
bool RetainsAssignedOwners(const Config& before, const Config& after)
{
    return std::equal(before.Owners.begin(), before.Owners.end(), after.Owners.begin(),
        [](int original, int effective) { return original < 0 || original == effective; });
}
}

bool Search::PreservesStageAssignments(const Config& config) const
{
    const auto* inherited = NativePlacementBase(config);
    const auto& base = inherited && !_nativeHybridTransferPresent.count(config) ? *inherited : _transferAnchor->Settings;
    return RetainsAssignedOwners(base, config);
}

const Config* Search::NativePlacementBase(const Config& config) const
{
    if (_nativeHybridFamily.count(config)) return &_nativeHybrid->Settings;
    if (_nativeLayoutFamily.count(config)) return &*_nativeHybrid->CleanSettings;
    return nullptr;
}

bool Search::PreservesPlacementQuality(const Config& config, const Config* qualityFloor) const
{
    if (_profile != Quality || !_stageAnchor) return true;
    const auto* inherited = NativePlacementBase(config);
    const auto& base = qualityFloor ? *qualityFloor : inherited ? *inherited : _stageAnchor->Settings;
    return std::equal(base.Levels.begin(), base.Levels.end(), config.Levels.begin(),
        [](Level minimum, Level level) { return level >= minimum; }) &&
        config.ProbeFrequency >= base.ProbeFrequency &&
        (base.Levels[ProbeQuality] == Off || config.ProbeCapture == base.ProbeCapture);
}

bool Search::PreservesNativeHybridActivity(const Result& result) const
{
    return std::equal(_nativeHybrid->Activity.begin(), _nativeHybrid->Activity.end(), result.Activity.begin(),
        [](bool required, bool active) { return !required || active; });
}

void Search::InheritNativeHybrid(const Config& config, size_t sourceTrial)
{
    const auto* source = MeasuredPlacement(sourceTrial);
    const auto* base = source ? NativePlacementBase(source->Settings) : nullptr;
    if (!base || config.Provider != base->Provider || config.Preset != base->Preset ||
        config.Owners[Post] != base->Owners[Post] || !RetainsAssignedOwners(*base, config)) return;
    auto& family = _nativeHybridFamily.count(source->Settings) ? _nativeHybridFamily : _nativeLayoutFamily;
    family.insert(config);
}

bool Search::EligiblePlacement(const Result& result) const
{
    if (_profile == Quality && _stageAnchor)
    {
        const auto* inherited = NativePlacementBase(result.Settings);
        const auto& base = inherited ? *BestReference(true) : *_stageAnchor;
        if (std::any_of(result.Settings.Owners.begin(), result.Settings.Owners.end(),
            [this](int owner) { return owner >= 0 && !StageHasPeer(owner); })) return false;
        if (!PreservesPlacementQuality(result.Settings) || result.Output != base.Output) return false;
        if (result.Settings.Preset == base.Settings.Preset)
        {
            if (result.Render != base.Render) return false;
        }
        else if (result.Render.first < base.Render.first || result.Render.second < base.Render.second ||
            result.Render == base.Render) return false;
        if (inherited)
        {
            const auto transfer = _nativeHybridTransferPresent.find(result.Settings);
            const int present = transfer == _nativeHybridTransferPresent.end() ? _nativeHybrid->PresentOwner : transfer->second;
            if (result.PresentOwner != present ||
                (_nativeHybridFamily.count(result.Settings) && !PreservesNativeHybridActivity(result))) return false;
        }
    }
    return !result.MixedOwners && ((AllPlacementPeers() || NativePlacementBase(result.Settings)) ?
        result.Remote : UsesStagePeer(result.Settings)) &&
        PreservesStageAssignments(result.Settings);
}

Search::StageSelection Search::SelectStage() const
{
    if (!_stageAnchor) return {};
    const auto* anchor = &*_stageAnchor;
    if (_profile == Performance && RemoteUpscaled())
        if (const auto* local = BestReference(true); local && Better(*local, *anchor)) anchor = local;
    std::vector<const Result*> candidates{anchor};
    for (const auto& result : _confirmed)
        if (result.Settings.Upscaled() == Upscaled() && EligiblePlacement(result))
            candidates.push_back(&result);
    StageSelection selection{SelectBest(candidates)};
    selection.ComparedAnchor = anchor->Id;
    if (selection.Leader != anchor)
        selection.Transfer = selection.Leader;
    else
    {
        std::vector<const Result*> transfers(candidates.begin() + 1, candidates.end());
        selection.Transfer = SelectBest(transfers);
    }
    if (selection.Transfer)
        Better(*selection.Transfer, *anchor, false, false, &selection.Criterion);
    return selection;
}

bool Search::StageWon() const
{
    const auto selection = SelectStage();
    return selection.Transfer && selection.Leader == selection.Transfer;
}

void Search::QueuePerformanceRestorations()
{
    const auto& leader = *_stageAnchor;
    if (_profile != Performance || leader.Fps < Threshold[Performance]) return;
    for (size_t i = 0; i < leader.Settings.Levels.size(); ++i)
    {
        if (leader.Settings.Levels[i] != Off) continue;
        auto restored = leader.Settings;
        restored.Levels[i] = _minimum.Levels[i];
        for (const auto [technique, owner] : TechniqueOwners)
            if (technique == i) restored.Owners[owner] = _stagePeer;
        if (i == ProbeQuality)
            std::fill_n(restored.Owners.begin() + FirstProbe, restored.Levels[i], _stagePeer);
        if (i == LocalShadowQuality)
            std::fill(restored.Owners.begin() + _firstLocalShadow, restored.Owners.end(), _stagePeer);
        Schedule(std::move(restored), "restore " + std::string(_techniques[i].Pass), true, leader.PassId, leader.Id);
    }
}

const Result* Search::MatchingControl(const Result& full) const
{
    const auto [first, last] = _short.equal_range(full.Settings);
    const auto found = std::find_if(first, last, [&](const auto& entry) {
        const auto& result = entry.second;
        return result.Valid && !result.Reused && !result.MixedOwners && result.CommonPlacementsConsumed &&
            !result.CommonWindowFrameMs.empty() && result.CommonEvidence.size() == result.CommonWindowFrameMs.size() &&
            SameMeasuredRoute(result, full);
    });
    return found == last ? nullptr : &found->second;
}

bool Search::CanReuseStageControl() const
{
    const auto selection = SelectStage();
    return selection.Leader && MatchingControl(*selection.Leader);
}

std::optional<Trial> Search::NextStageControl(BistroBenchmarkData::RunJournal& journal, bool canProbe)
{
    if (!canProbe || !StageControlPending()) return {};
    const auto& anchor = *_stageAnchor;
    auto trial = Make(anchor.Settings, _controlAttempts ? "retry incomplete common-window control" :
        "remeasure stage anchor on common windows", false);
    ++_controlAttempts;
    _retryControl = false;
    trial.StageControl = trial.RequireLive = true;
    trial.SourceTrial = anchor.Id;
    trial.SourcePass = anchor.PassId;
    trial.ExpectedRender = anchor.Render;
    trial.ExpectedPresentOwner = anchor.PresentOwner;
    journal.Config("PlacementDecision", trial.Source + " / full-route anchor trial " + std::to_string(anchor.Id));
    return trial;
}

void Search::EndPhase(BistroBenchmarkData::RunJournal& journal, const std::string& prefix)
{
    if (_profile == Quality)
    {
        EndQualityPhase(journal, prefix);
        return;
    }
    const auto [best, transfer, criterion, comparedAnchor] = SelectStage();
    const auto* leader = best;
    if (_remote && !RemotePhase()) leader = BestReference(Upscaled());
    if (leader)
    {
        auto& handoff = _stageHandoffControls[Upscaled()];
        handoff.reset();
        if (const auto* control = MatchingControl(*leader)) handoff = *control;
    }
    if (!_stageAnchor) return;
    const bool won = transfer && best == transfer;
    const bool newPrimary = !best->Remote && best->Id != _stageAnchor->Id;
    for (const auto* queue : {&_singleTransfers, &_priority, &_pending})
        for (const auto& trial : *queue) ReportPlacementDeferral(trial, journal);
    for (const auto& [settings, proposal] : _proposals) ReportPlacementDeferral(proposal.Probe, journal);
    journal.Config(prefix + ".AnchorTrial", std::to_string(_stageAnchor->Id));
    if (_controlSkippedBeforeMeasurement)
        journal.Config(prefix + ".ComparisonStatus", transfer ? "compared full routes after the common-window control was skipped" :
            "no full-route challenger confirmed after the control was skipped");
    else if (!HasStageControl())
        journal.Config(prefix + ".ComparisonStatus", "incomplete: no comparable common-window control");
    journal.Config(prefix + ".Selection", newPrimary ? "New Single GPU full-route leader" :
        won ? "New full-route leader" : "Previous layout retained");
    if (criterion) journal.Config(prefix + ".RankingCriterion", criterion);
    ReportResult(journal, prefix + ".Leader.", best);
    ReportTransfer(journal, prefix, transfer, AllPlacementPeers() || (transfer && NativePlacementBase(transfer->Settings)));
    journal.Config("PlacementDecision", "GPU " + std::to_string(_stagePeer) + ", " +
        ImageModeName(_stageAnchor->Settings.Mode()) + ": next-stage anchor trial " + std::to_string(best->Id) +
        (won || newPrimary ? " (new full-route leader)" : " (previous layout retained)"));
    _stageLeaders[Upscaled()] = *best;
    _stageComparisons[Upscaled()] = {comparedAnchor, transfer ? transfer->Id : 0, criterion};
    _stageAnchor.reset();
    _transferAnchor.reset();
}

void Search::ReportTransfer(BistroBenchmarkData::RunJournal& journal, const std::string& prefix,
    const Result* transfer, bool allOwners) const
{
    ReportResult(journal, prefix + ".BestTransfer.", transfer);
    if (transfer)
    {
        std::string work;
        for (size_t role = 0; role < transfer->Settings.Owners.size(); ++role)
            if (const auto owner = transfer->Settings.Owners[role]; owner >= 0 && (allOwners || owner == _stagePeer))
            {
                if (!work.empty()) work += ", ";
                work += _placements[role].Owner;
                if (allOwners)
                    work += " @ " + (_transferSubmissions ? _transferSubmissions->AdapterLabel(owner + 1) :
                        "adapter " + std::to_string(owner));
            }
        journal.Config(prefix + ".BestTransfer.Work", work);
        constexpr const char* names[] = {"Off", "Low", "Medium", "High", "Epic"};
        std::string levels;
        for (size_t i = 0; i < transfer->Activity.size(); ++i)
        {
            if (!transfer->Activity[i]) continue;
            if (!levels.empty()) levels += ", ";
            levels += _techniques[i].Pass;
            if (_techniques[i].Quality) levels += std::string(" ") + names[transfer->Settings.Levels[i]];
        }
        journal.Config(prefix + ".BestTransfer.ActiveLevels", levels);
    }
}

std::optional<Trial> Search::InspectNative(bool canInspect, BistroBenchmarkData::RunJournal& journal)
{
    if (_phase != SearchPhase::LocalNative) return {};
    if (HighFirst() || LocalNativePerformance())
        while (_nativeInspection < std::size(NativeProviders) && _nativeProviders[-1].count(int(NativeProviders[_nativeInspection])))
            ++_nativeInspection;
    if (_nativeInspection == std::size(NativeProviders)) return {};
    if (!canInspect)
    {
        journal.Config("NativeDiscovery", "remaining modes skipped to reserve a probe and a full route");
        _nativeInspection = std::size(NativeProviders);
        return {};
    }
    auto config = _minimum;
    config.Provider = int(NativeProviders[_nativeInspection++]);
    auto trial = Make(config, "verify Native AA on the scene adapter", false);
    trial.RequireLive = trial.InspectImage = true;
    return trial;
}

std::optional<std::pair<int, int>> Search::ExtraPostMode(int owner) const
{
    if (owner < 0 || !RemoteUpscaled() || !_transferAnchor || _transferAnchor->Settings.Owners[Post] >= 0 ||
        !_transferSubmissions || !CanAddWorkOn(owner)) return {};
    const auto vendor = _transferSubmissions->AdapterVendor(0);
    if (vendor && vendor == _transferSubmissions->AdapterVendor(owner + 1))
        if (const auto* primary = BestReference(true))
            return std::pair{primary->Settings.Provider, primary->Settings.Preset};
    return {};
}

bool Search::CanContinueWithExtra(const Config& config) const
{
    if (_primaryPostSettings && config == *_primaryPostSettings) return true;
    const auto owner = config.Owners[Post];
    if (!_transferAnchor || owner == _transferAnchor->Settings.Owners[Post])
        return SupportsImage(config);
    const bool modeAvailable = !_unavailableModes.count({owner, config.Provider, config.Preset});
    if ((_profile == Quality || (RemoteUpscaled() && modeAvailable)) && std::any_of(_short.begin(), _short.end(), [&](const auto& entry) {
        const auto& [settings, sample] = entry;
        return settings.Owners[Post] == owner && settings.Provider == config.Provider && settings.Preset == config.Preset &&
            sample.CommonPlacementsConsumed && !sample.Reused && !sample.MixedOwners && sample.PresentOwner == owner;
    })) return true;
    return modeAvailable && ExtraPostMode(owner) == std::pair{config.Provider, config.Preset};
}

int Search::ExtraPresentOwner(const Config& config) const
{
    const auto owner = config.Owners[Post];
    return owner == _transferAnchor->Settings.Owners[Post] ? _transferAnchor->PresentOwner : owner;
}

void Search::BeginExtraPlacement(BistroBenchmarkData::RunJournal& journal)
{
    assert(!_tuningImage && !_comparison);
    _extraPlacement = true;
    if (RemoteUpscaled()) SeedRemotePhase(journal, true);
}

void Search::SeedRemotePhase(BistroBenchmarkData::RunJournal& journal, bool postOnly)
{
    const auto& reference = *_transferAnchor;
    using Proposals = std::vector<std::pair<Config, std::string>>;
    const auto moveTo = [&](const std::vector<size_t>& roles, int peer, Proposals& proposals)
    {
        if (roles.empty()) return;
        auto next = reference.Settings;
        if (postOnly)
        {
            const auto mode = ExtraPostMode(peer);
            if (!mode) return;
            std::tie(next.Provider, next.Preset) = *mode;
        }
        std::string work;
        for (const auto role : roles)
        {
            if (next.Owners[role] >= 0) return;
            next.Owners[role] = peer;
            if (role == CloudPicture)
            {
                constexpr auto cloud = size_t(TechniqueId::CloudPicture);
                const auto primary = _support.Unsupported.find(-1);
                if (primary != _support.Unsupported.end() && primary->second[cloud] && next.Levels[cloud] == Off)
                    next.Levels[cloud] = Low;
            }
            if (!work.empty()) work += " + ";
            work += _placements[role].Owner;
        }
        if (next.Owners[AO] == peer && reference.Settings.Owners[AO] != peer) next.RemoteAOFilter = true;
        const auto source = "move " + work + " to GPU " + std::to_string(peer);
        const auto schedule = [&](Config config, const std::string& label)
        {
            config = Canonical(std::move(config));
            if (std::find(config.Owners.begin(), config.Owners.end(), peer) == config.Owners.end() ||
                !PreservesStageAssignments(config)) return;
            if (!ApplyLockedImage(config) || !SupportsImage(config))
            {
                const bool pendingPost = _profile != Quality && Upscaled() && config.Owners[Post] != reference.Settings.Owners[Post] &&
                    !_referenceProviders.count(config.Owners[Post]) && !_lockedImages.count(config.Owners[Post]);
                journal.Config("PlacementDecision", label + " / trial " + std::to_string(reference.Id) +
                    " / provider " + std::to_string(config.Provider) +
                    (pendingPost ? " / waiting for image mode discovery" : " / skipped: image mode unavailable on post adapter"));
                return;
            }
            proposals.emplace_back(std::move(config), label);
        };
        schedule(next, source);
        if (_profile == Quality)
        {
            if (next.Owners[Post] != reference.Settings.Owners[Post] &&
                _unavailableModes.count({peer, next.Provider, next.Preset}))
                SchedulePlacementSdkAlternatives(next, reference.PassId, reference.Id);
            return;
        }
        if (RemoteUpscaled() && !postOnly && next.Owners[Post] != reference.Settings.Owners[Post])
            if (const auto provider = _referenceProviders.find(peer); provider != _referenceProviders.end())
                for (auto it = Steps(peer).rbegin(); it != Steps(peer).rend(); ++it)
                {
                    if (next.Provider == provider->second && next.Preset == *it) continue;
                    auto alternate = next;
                    alternate.Provider = provider->second;
                    alternate.Preset = *it;
                    schedule(alternate, source + " and measure a supported internal size");
                }
        if (!Upscaled() && next.Owners[Post] == peer)
            for (const auto provider : NativeProviders)
            {
                if (int(provider) == next.Provider) continue;
                auto alternate = next;
                alternate.Provider = int(provider);
                alternate.Preset = int(Preset::NativeAA);
                schedule(alternate, source + " and change Native AA");
            }
    };
    const auto move = [&](const std::vector<size_t>& roles) {
        std::vector<Proposals> byPeer;
        size_t rounds = 0;
        for (const int peer : _adapters)
            if (CanAddWorkOn(peer))
            {
                auto& proposals = byPeer.emplace_back();
                moveTo(roles, peer, proposals);
                rounds = std::max(rounds, proposals.size());
            }
        for (size_t round = 0; round < rounds; ++round)
            for (auto& proposals : byPeer)
                if (round < proposals.size())
                {
                    auto& [config, label] = proposals[round];
                    Schedule(std::move(config), label, false, reference.PassId, reference.Id, roles.size() == 1);
                }
    };
    if (postOnly)
    {
        move({Post});
        move({Post, HUD});
        return;
    }
    move({AO});
    if (_sunNearCascades < _sunCascadeCount && reference.Settings.Owners[SunShadow] < 0)
        for (const int peer : _adapters)
            if (CanAddWorkOn(peer) && !_singleSunCascadePassed.count(peer))
            {
                auto config = reference.Settings;
                config.Owners[SunShadow] = peer;
                config.Sync[SunShadow] = int(ShadowCrossSync::Exact);
                config.SingleRemoteSunCascade = true;
                config = Canonical(std::move(config));
                if (config.Owners[SunShadow] == peer)
                    Schedule(std::move(config), "move one far sun cascade to GPU " + std::to_string(peer),
                        false, reference.PassId, reference.Id, true);
            }
    move({SunShadow});
    move({Post});
    for (size_t role = 0; role < _placements.size(); ++role) move({role});
    constexpr size_t Particles = 2, SkyView = 6, AerialPerspective = 7, Transparency = 8, AtriumCanvas = 9, TerraceCanvas = 10;
    for (const auto [a, b] : {std::pair{Post, HUD}, {SkyView, AerialPerspective}, {AtriumCanvas, TerraceCanvas}, {Particles, Transparency}})
        move({a, b});
    std::vector<size_t> group(reference.Settings.Levels[ProbeQuality]);
    std::iota(group.begin(), group.end(), FirstProbe);
    if (group.size() > 1) move(group);
    group.resize(_placements.size() - _firstLocalShadow);
    std::iota(group.begin(), group.end(), _firstLocalShadow);
    if (group.size() > 1) move(group);
}

void Search::SchedulePlacementSdkAlternatives(const Config& config, std::int64_t sourcePass, size_t sourceTrial)
{
    const auto schedule = [&](Provider provider)
    {
        if (int(provider) == config.Provider) return;
        auto alternate = config;
        alternate.Provider = int(provider);
        Schedule(std::move(alternate), "measure an alternate SDK at the same quality and internal size after the original SDK was unavailable",
            true, sourcePass, sourceTrial, false, Upscaled());
    };
    for (const auto provider : UpscaleComparisonProviders)
        if (Upscaled() || provider != Provider::NIS) schedule(provider);
    if (!Upscaled()) schedule(Provider::TAA);
}

void Search::PrepareInheritedPlacement(BistroBenchmarkData::RunJournal& journal)
{
    const auto* native = ModeLeader(false);
    const auto* upscaled = _profile == Quality ? BestReference(true) : &*_stageAnchor;
    if (native && native->Remote && !native->MixedOwners &&
        upscaled &&
        (_profile != Quality || std::all_of(native->Settings.Owners.begin(), native->Settings.Owners.end(),
            [this](int owner) { return owner < 0 || StageHasPeer(owner); })) &&
        (native->Settings.Owners[Post] < 0 || native->Settings.Owners[Post] == native->PresentOwner))
    {
        auto config = upscaled->Settings;
        config.Owners = native->Settings.Owners;
        config.Sync = native->Settings.Sync;
        config.RemoteAOFilter = native->Settings.RemoteAOFilter;
        config.ProbeDelivery = native->Settings.ProbeDelivery;
        config = Canonical(std::move(config));
        if ((_profile != Quality || config.Owners[Post] == native->Settings.Owners[Post]) &&
            std::any_of(config.Owners.begin(), config.Owners.end(), [](int owner) { return owner >= 0; }))
        {
            _inheritedLayout = std::move(config);
            journal.Config("PlacementDecision", "try Native layout from full-route trial " + std::to_string(native->Id) +
                " on Upscaled anchor trial " + std::to_string(upscaled->Id));
        }
        auto exact = native->Settings;
        exact.Provider = upscaled->Settings.Provider;
        exact.Preset = upscaled->Settings.Preset;
        const bool sharedProbe = _inheritedLayout && *_inheritedLayout == exact;
        _nativeHybrid = NativeHybridSearch{std::move(exact), native->Activity, native->PresentOwner,
            native->Id, native->PassId, sharedProbe};
        if (_profile == Quality)
        {
            _nativeHybridFamily.insert(_nativeHybrid->Settings);
            if (_inheritedLayout)
            {
                _nativeHybrid->CleanSettings = *_inheritedLayout;
                _nativeLayoutFamily.insert(*_inheritedLayout);
            }
        }
    }
    if (!_inheritedLayout && (_profile != Quality || !_nativeHybrid))
        journal.Config("PlacementDecision",
            "no compatible confirmed Native layout; search the eligible adapters from Single GPU Upscaled");
}

const Config* Search::PendingNativeHybrid(bool extraOnly) const
{
    if ((_profile != Quality && _postTransfersPending) || !_nativeHybrid ||
        _nativeHybrid->Probe || _nativeHybrid->SharedProbe || _stageFinalIssued) return nullptr;
    const auto& config = _nativeHybrid->Settings;
    if (!ShadowTransfersAllowed(config)) return nullptr;
    const auto owner = config.Owners[Post];
    const bool alreadyProbed = _profile == Quality ?
        _dispatched.count(config) || _short.count(config) || _failedProbes.count(config) : _scheduled.count(config);
    if (_unavailableModes.count({owner, config.Provider, config.Preset}) || alreadyProbed) return nullptr;
    if (!_nativeHybrid->CleanProbe && _inheritedLayout)
    {
        const auto& clean = *_inheritedLayout;
        if (!_unavailableModes.count({clean.Owners[Post], clean.Provider, clean.Preset})) return nullptr;
    }
    // Both inherited Performance probes verify the anchor's SDK live, including on a new Post adapter.
    if (_profile == Quality && !SupportsImage(config)) return nullptr;
    if ((extraOnly || _extraPlacement) &&
        (!CanContinueWithExtra(config) || ExtraPresentOwner(config) != _nativeHybrid->PresentOwner)) return nullptr;
    return &config;
}

std::optional<Trial> Search::NextNativeHybridProbe(BistroBenchmarkData::RunJournal& journal)
{
    const auto* config = PendingNativeHybrid();
    if (!config) return {};
    auto trial = Make(*config, "measure exact Native MGPU layout and quality with Single GPU Upscaled reconstruction", false);
    trial.NativeHybrid = trial.InheritedPlacement = trial.RequireLive = true;
    trial.SourceTrial = _nativeHybrid->SourceTrial;
    trial.SourcePass = _nativeHybrid->SourcePass;
    trial.ExpectedPresentOwner = _nativeHybrid->PresentOwner;
    if (_profile == Quality) trial.ExpectedRender = BestReference(true)->Render;
    _nativeHybrid->Probe = trial.Id;
    _scheduled.insert(*config);
    if (_profile == Quality) _dispatched.insert(*config);
    journal.TrialField(trial.Id, "NativeHybrid", "exact Native preset with Single GPU Upscaled reconstruction");
    EstimateTransfers(trial);
    return trial;
}

std::optional<Trial> Search::ProbeInheritedPlacement(BistroBenchmarkData::RunJournal& journal, bool canInspect,
    bool canProbe, bool canCompare)
{
    const auto& config = *_inheritedLayout;
    const auto owner = config.Owners[Post];
    const auto& native = *ModeLeader(false);
    const auto probe = [&](const Config& settings, bool alternative = false) -> std::optional<Trial>
    {
        if (_profile == Quality)
        {
            if (!_dispatched.insert(settings).second) return {};
            _scheduled.insert(settings);
        }
        else if (!_scheduled.insert(settings).second) return {};
        auto trial = Make(settings, alternative ? "measure fallback SDK on the inherited Native layout" :
            "measure inherited Native layout on common windows", false);
        trial.InheritedPlacement = trial.RequireLive = true;
        trial.PostComparison = alternative;
        if (_nativeHybrid && !alternative)
        {
            _nativeHybrid->CleanProbe = trial.Id;
            if (_nativeHybrid->SharedProbe)
            {
                _nativeHybrid->Probe = trial.Id;
                trial.NativeHybrid = true;
                journal.TrialField(trial.Id, "NativeHybrid", "shared with the regular inherited placement probe");
            }
        }
        const auto& source = _profile == Quality ? *BestReference(true) : native;
        trial.SourceTrial = source.Id;
        trial.SourcePass = source.PassId;
        if (_profile == Quality)
        {
            trial.ExpectedRender = source.Render;
            trial.ExpectedPresentOwner = native.PresentOwner;
            journal.TrialField(trial.Id, "NativeLayoutTrial", std::to_string(native.Id));
        }
        else if (owner == _stageAnchor->Settings.Owners[Post])
        {
            trial.ExpectedRender = _stageAnchor->Render;
            trial.ExpectedPresentOwner = _stageAnchor->PresentOwner;
        }
        EstimateTransfers(trial);
        return trial;
    };
    const bool unavailable = _unavailableModes.count({owner, config.Provider, config.Preset});
    const bool alreadyProbed = _profile == Quality ?
        _dispatched.count(config) || _short.count(config) || _failedProbes.count(config) : _scheduled.count(config);
    if (!unavailable && !alreadyProbed && (!_extraPlacement || CanContinueWithExtra(config)))
        return canProbe ? probe(config) : std::nullopt;

    std::vector<const Result*> inherited;
    for (const auto& [settings, result] : _short)
        if (result.Remote && !result.Reused && result.CommonPlacementsConsumed && !result.MixedOwners &&
            (!_nativeHybrid || _nativeHybrid->SharedProbe || !(settings == _nativeHybrid->Settings)) &&
            RetainsAssignedOwners(config, settings))
            inherited.push_back(&result);
    const auto* best = SelectBest(inherited, true);
    if (_profile != Quality && canCompare && !_inheritedImageReference && owner != _stageAnchor->Settings.Owners[Post] && unavailable &&
        (!best || GateFps(*best) < Threshold[_profile]))
    {
        if (!_tuningImage && BeginImageSearch(owner)) _imageLayout = config;
        for (;;)
        {
            if (_tuningImage && !_discoveryInterruptedByBudget)
                if (auto inspection = InspectNextImage(canInspect)) return inspection;
            const auto provider = _referenceProviders.find(owner);
            if (provider == _referenceProviders.end()) break;
            const auto unavailable = [&](int preset) {
                return _unavailableModes.count({owner, provider->second, preset});
            };
            const auto& steps = Steps(owner);
            for (auto it = steps.rbegin(); it != steps.rend(); ++it)
            {
                if (unavailable(*it)) continue;
                auto alternative = config;
                alternative.Provider = provider->second;
                alternative.Preset = *it;
                if (auto trial = probe(alternative, true)) return trial;
            }
            if (best || !_tuningImage || _discoveryInterruptedByBudget ||
                !std::all_of(steps.begin(), steps.end(), unavailable)) break;
            _referenceProviders.erase(provider);
            _images.erase(owner);
        }
    }
    if (_profile != Quality && unavailable && best && !_inheritedImageReference)
        _inheritedImageReference = *best;
    if (_inheritedImageReference)
        if (auto trial = ProbeInheritedChallenger(canCompare, best)) return trial;

    _tuningImage = false;
    _inheritedLayout.reset();
    if (best)
    {
        if (_profile != Quality && best->Settings.Levels == _stageAnchor->Settings.Levels &&
            best->Settings.ProbeFrequency == _stageAnchor->Settings.ProbeFrequency) _transferAnchor = *best;
        journal.Config("PlacementDecision", "refine measured Native layout on Upscaled trial " + std::to_string(best->Id));
    }
    else
    {
        journal.Config("PlacementDecision",
            "inherited Upscaled layout unverified; search the eligible adapters from Single GPU Upscaled");
    }
    _inheritedImageReference.reset();
    SeedRemotePhase(journal);
    if (best) Expand(*best, journal);
    return {};
}

std::optional<Trial> Search::ProbeInheritedChallenger(bool canCompare, const Result*& best)
{
    const auto& reference = *_inheritedImageReference;
    const auto owner = reference.Settings.Owners[Post];
    const auto probe = [&](const Config& config, const char* source) -> std::optional<Trial> {
        if (!canCompare || !CanRequestMode(config.Provider, config.Preset) ||
            _unavailableModes.count({owner, config.Provider, config.Preset}) || !_scheduled.insert(config).second) return {};
        auto trial = Make(config, source, false);
        trial.InheritedPlacement = trial.RequireLive = trial.PostComparison = true;
        trial.ExtendedWindows = reference.CoveredExtraWindows;
        trial.SourceTrial = reference.Id;
        trial.SourcePass = reference.PassId;
        trial.ExpectedPresentOwner = reference.PresentOwner;
        EstimateTransfers(trial);
        return trial;
    };
    const auto rank = [&](const Result& result) {
        const bool passed = GateFps(result) >= Threshold[_profile];
        return std::tuple{passed, passed ? ImageRank(result.Settings.Preset) : 0, result.Fps, -result.P95};
    };
    const Result* challenger = nullptr;
    for (const auto provider : UpscaleComparisonProviders)
    {
        auto config = reference.Settings;
        config.Provider = int(provider);
        if (config.Provider == reference.Settings.Provider) continue;
        if (auto trial = probe(config, "compare SDK on the inherited reference preset")) return trial;
        if (const auto* result = QualityShort(config); result && result->CommonPlacementsConsumed &&
            (!challenger || rank(*result) > rank(*challenger))) challenger = result;
    }
    if (challenger && GateFps(*challenger) >= Threshold[_profile])
    {
        auto higher = challenger->Settings;
        const auto next = ImageRank(higher.Preset) + 1;
        if (next < std::size(ImageOrder))
        {
            higher.Preset = int(ImageOrder[next]);
            if (auto trial = probe(higher, "one preset higher for the best inherited-layout challenger")) return trial;
            if (const auto* result = QualityShort(higher); result && result->CommonPlacementsConsumed &&
                rank(*result) > rank(*challenger)) challenger = result;
        }
    }
    best = challenger && rank(*challenger) > rank(reference) ? challenger : &reference;
    return {};
}

std::optional<Trial> Search::NextFinalStageProbe(BistroBenchmarkData::RunJournal& journal, bool canInspect,
    bool canProbe, bool canCompare)
{
    if (_stageFinalIssued || _pendingRecheck.front()) return {};
    if (_postTransfersPending)
    {
        if (!canProbe) return {};
        if (auto trial = NextProbe(journal, ProbeQueue::SingleTransfers)) return trial;
        _postTransfersPending = false;
        _singleTransfers.swap(_postTransfers);
        journal.Config("PlacementDecision", std::string(Upscaled() ? "Upscaled" : "Native") +
            " " + ProfileName[_profile] + ": Post placement enabled after standalone transfers");
    }
    if (!Upscaled()) return canProbe ? NextProbe(journal) : std::nullopt;
    if (_inheritedLayout && !ShadowTransfersAllowed(*_inheritedLayout))
    {
        journal.Config("PlacementDecision", "inherited layout skipped without a passing single-cascade probe");
        _inheritedLayout.reset();
    }
    if (_inheritedLayout)
    {
        if (auto trial = ProbeInheritedPlacement(journal, canInspect, canProbe, canCompare)) return trial;
        if (_inheritedLayout) return {};
    }
    if (_profile != Quality && _transferAnchor->Settings.Owners[Post] < 0 && _nextPlacementImagePeer < _adapters.size() && !_extraPlacement)
    {
        if (canProbe && !_tuningImage)
            if (auto trial = NextProbe(journal, ProbeQueue::SingleTransfers)) return trial;
        while (_nextPlacementImagePeer < _adapters.size())
        {
            const auto owner = _adapters[_nextPlacementImagePeer];
            if (canInspect && CanAddWorkOn(owner) && (_tuningImage || BeginImageSearch(owner)) && !_discoveryInterruptedByBudget)
                if (auto trial = InspectNextImage(canInspect)) return trial;
            _tuningImage = false;
            ++_nextPlacementImagePeer;
        }
        SeedRemotePhase(journal);
    }
    return canProbe ? NextProbe(journal) : std::nullopt;
}

namespace
{
size_t WonWindows(const std::vector<double>& sample, const std::vector<double>& control)
{
    assert(sample.size() == control.size());
    size_t wins = 0;
    for (size_t i = 0; i < sample.size(); ++i)
        wins += sample[i] < control[i];
    return wins;
}

int IndependentWaterTransferLosses(const Config& candidate, const Config& control)
{
    constexpr int independentWaterSync = 2;
    return candidate.Owners[Water] >= 0 && candidate.Owners[Water] != control.Owners[Water] &&
        candidate.Sync[Water] == independentWaterSync ? 2 : 0;
}

int PlacementWindowScore(const Result& sample, const Result& control)
{
    return int(WonWindows(sample.CommonWindowFrameMs, control.CommonWindowFrameMs)) -
        IndependentWaterTransferLosses(sample.Settings, control.Settings);
}

auto PlacementWindowRank(const Result& sample, const Result& control)
{
    const auto score = PlacementWindowScore(sample, control);
    return std::tuple{score > 0 && sample.Fps > control.Fps, score, sample.Fps, -sample.P95};
}

bool ComparablePlacementWindows(const Result& sample, const Result& control, bool extra)
{
    const auto& samples = extra ? sample.ExtraEvidence : sample.CommonEvidence;
    const auto& controls = extra ? control.ExtraEvidence : control.CommonEvidence;
    if (samples.empty() || samples.size() != controls.size()) return false;
    for (size_t i = 0; i < samples.size(); ++i)
    {
        const auto& a = samples[i];
        const auto& b = controls[i];
        if (a.Index != b.Index || a.Activity != b.Activity || a.Roles.size() != b.Roles.size()) return false;
        for (size_t role = 0; role < a.Roles.size(); ++role)
        {
            const auto& x = a.Roles[role];
            const auto& y = b.Roles[role];
            if (x.Active != y.Active) return false;
            if (sample.Settings.Owners[role] == control.Settings.Owners[role])
            {
                if (x.ConsumedRemote != y.ConsumedRemote || x.SimulationLanes != y.SimulationLanes ||
                    x.Publications != y.Publications) return false;
            }
            else if (x.Active && !x.ConsumedRemote) return false;
        }
    }
    return true;
}

Result PlacementSampleWithEightWindows(Result result)
{
    result.CommonWindowFrameMs.insert(result.CommonWindowFrameMs.end(), result.ExtraWindowFrameMs.begin(), result.ExtraWindowFrameMs.end());
    auto& intervals = result.CommonIntervals;
    intervals.insert(intervals.end(), result.ExtraIntervals.begin(), result.ExtraIntervals.end());
    result.Fps = result.ThresholdFps = 1000. * intervals.size() / std::accumulate(intervals.begin(), intervals.end(), 0.);
    result.P95 = BistroBenchmarkData::MeasureP95(intervals);
    return result;
}

bool HasSupplementalPlacementWindows(const Result& result)
{
    const auto count = result.CommonWindowFrameMs.size();
    return count && result.ExtraPlacementsConsumed && result.ExtraWindowFrameMs.size() == count &&
        result.ExtraEvidence.size() == count && !result.ExtraIntervals.empty();
}

bool HasMeasuredPlacementWindows(const Result& result)
{
    return result.Valid && !result.Reused && !result.MixedOwners && result.CommonPlacementsConsumed &&
        result.CommonWindowFrameMs.size() == CommonPlacementWindowCount &&
        result.CommonEvidence.size() == CommonPlacementWindowCount;
}

bool MeasuredWinningTransferRoute(const Result& result, const Result& base)
{
    return HasMeasuredPlacementWindows(result) && result.Activity == base.Activity;
}

}

const Result* Search::PlacementSample(size_t id) const
{
    const auto found = std::find_if(_short.begin(), _short.end(), [id](const auto& entry) { return entry.second.Id == id; });
    return found == _short.end() ? nullptr : &found->second;
}

const Result* Search::MeasuredPlacement(size_t id) const
{
    if (const auto* sample = PlacementSample(id)) return sample;
    if (_stageAnchor && _stageAnchor->Id == id) return &*_stageAnchor;
    const auto found = std::find_if(_confirmed.begin(), _confirmed.end(), [id](const Result& sample) { return sample.Id == id; });
    return found == _confirmed.end() ? nullptr : &*found;
}

const Result* Search::TransferControl(const Result& result) const
{
    const auto match = std::find_if(_transfers.begin(), _transfers.end(), [&](const auto& t) { return t.Trial == result.Id; });
    const auto* control = match == _transfers.end() ? nullptr : PlacementSample(match->ControlTrial);
    return control && control->CommonWindowFrameMs.size() == result.CommonWindowFrameMs.size() &&
        ComparablePlacementWindows(result, *control, false) ? control : nullptr;
}

std::vector<const Result*> Search::StageFinalists(bool extraOnly) const
{
    std::vector<const Result*> candidates;
    if (_stageFinalIssued || !_stageAnchor) return candidates;
    const auto* control = MatchingControl(*_stageAnchor);
    if (!control && !_controlSkippedBeforeMeasurement) return candidates;
    for (const auto& [settings, result] : _short)
        if (EligiblePlacement(result) && !result.Reused && result.CommonPlacementsConsumed && !FullRouteCovered(result) &&
            !result.CommonWindowFrameMs.empty() &&
            (!control || result.CommonWindowFrameMs.size() == control->CommonWindowFrameMs.size()) &&
            (!extraOnly || (CanContinueWithExtra(result.ConfirmationSettings) &&
                result.PresentOwner == ExtraPresentOwner(result.ConfirmationSettings))))
            candidates.push_back(&result);
    return candidates;
}

const Result& Search::WithExtraWindows(const Result& result) const
{
    const auto found = _rechecks.find(result.Id);
    return found == _rechecks.end() ? result : found->second;
}

const Result* Search::RankPlacementFinalists(std::vector<const Result*> candidates) const
{
    const auto threshold = Threshold[_profile];
    std::map<std::pair<size_t, bool>, const Result*> faster;
    for (const auto* result : candidates)
        if (const auto* control = TransferControl(*result); control && std::get<0>(PlacementWindowRank(*result, *control)))
        {
            auto& best = faster[{control->Id, GateFps(*result) >= threshold}];
            if (!best || PlacementWindowRank(*result, *control) > PlacementWindowRank(*best, *control))
                best = result;
        }
    const auto weaker = std::remove_if(candidates.begin(), candidates.end(), [&](const Result* result) {
        const auto* control = TransferControl(*result);
        if (!control) return false;
        const auto best = faster.find({control->Id, GateFps(*result) >= threshold});
        return best != faster.end() && best->second != result;
    });
    candidates.erase(weaker, candidates.end());
    return SelectBest(candidates, true);
}

const Result* Search::FinalStageChallenger(bool extraOnly) const
{
    auto candidates = StageFinalists(extraOnly);
    const auto* sourceControl = _completedRecheckControl ? PlacementSample(*_completedRecheckControl) : nullptr;
    if (!sourceControl) return RankPlacementFinalists(std::move(candidates));
    const auto& control = WithExtraWindows(*sourceControl);
    if (!HasSupplementalPlacementWindows(control)) return RankPlacementFinalists(std::move(candidates));

    // Rank the cohort with eight comparable windows together. Compare its representatives with
    // the rest of the pool on the original four windows, retaining their updated FPS qualification.
    const auto extendedControl = PlacementSampleWithEightWindows(control);
    const auto threshold = Threshold[_profile];
    std::array<std::vector<Result>, 2> cohorts;
    const auto extended = std::remove_if(candidates.begin(), candidates.end(), [&](const Result* candidate) {
        if (TransferControl(*candidate) != sourceControl) return false;
        const auto& sample = WithExtraWindows(*candidate);
        if (!HasSupplementalPlacementWindows(sample) || !ComparablePlacementWindows(sample, control, true)) return false;
        auto measured = PlacementSampleWithEightWindows(sample);
        cohorts[GateFps(measured) >= threshold].push_back(std::move(measured));
        return true;
    });
    candidates.erase(extended, candidates.end());

    std::array<std::optional<Result>, 2> representatives;
    for (size_t i = 0; i < cohorts.size(); ++i)
    {
        std::vector<const Result*> measured;
        const Result* faster = nullptr;
        for (const auto& result : cohorts[i])
        {
            measured.push_back(&result);
            const auto rank = PlacementWindowRank(result, extendedControl);
            if (std::get<0>(rank) && (!faster || rank > PlacementWindowRank(*faster, extendedControl))) faster = &result;
        }
        if (const auto* best = faster ? faster : SelectBest(measured, true))
        {
            auto& representative = representatives[i].emplace(*PlacementSample(best->Id));
            representative.ThresholdFps = best->ThresholdFps;
            candidates.push_back(&representative);
        }
    }
    const auto* best = RankPlacementFinalists(std::move(candidates));
    return best ? PlacementSample(best->Id) : nullptr;
}

bool Search::NeedsPrimaryPostControl(const Result& finalist) const
{
    if (_profile != Performance || !RemoteUpscaled() || _stageFinalIssued || _primaryPostChallenger == finalist.Id ||
        !finalist.Remote || finalist.Settings.Owners[Post] < 0 || !HasMeasuredPlacementWindows(finalist)) return false;
    const auto* local = BestReference(true);
    return local && local->Output == finalist.Output && local->Render != finalist.Render &&
        local->Render.first <= finalist.Render.first && local->Render.second <= finalist.Render.second;
}

bool Search::ComparablePrimaryPost(const Result& remote, const Result& local) const
{
    const auto& measured = WithExtraWindows(remote);
    return HasMeasuredPlacementWindows(local) && !local.Remote && local.PresentOwner == -1 &&
        local.Render == remote.Render && local.Output == remote.Output && local.Activity == remote.Activity &&
        ComparablePlacementWindows(remote, local, false) && (!HasSupplementalPlacementWindows(measured) ||
            (HasSupplementalPlacementWindows(local) && ComparablePlacementWindows(measured, local, true)));
}

std::optional<Trial> Search::NextPrimaryPostControl(const Result& finalist, const std::function<Size(int, int)>& primaryGrid,
    BistroBenchmarkData::RunJournal& journal, bool canProbe)
{
    if (!NeedsPrimaryPostControl(finalist)) return {};
    auto settings = finalist.Settings;
    if (settings.Owners[Wind] >= 0 && _windAlgorithm != "1") settings.LocalProjectedWind = true;
    std::fill(settings.Owners.begin(), settings.Owners.end(), -1);
    settings = Canonical(std::move(settings));
    settings.Provider = BestReference(true)->Settings.Provider;
    for (const auto step : ImageOrder)
    {
        settings.Preset = int(step);
        const auto mode = PostMode{-1, settings.Provider, settings.Preset};
        if (!CanRequestMode(settings.Provider, settings.Preset) || _unavailableModes.count(mode)) continue;
        const auto seen = _transferRenderSizes.find(mode);
        const auto grid = seen == _transferRenderSizes.end() ? primaryGrid(settings.Provider, settings.Preset) :
            seen->second.value_or(Size{});
        if (grid != finalist.Render) continue;

        for (const auto* probes : {&_localUpscaledProbes, &_short})
        {
            const auto [first, last] = probes->equal_range(settings);
            for (auto it = first; it != last; ++it)
            {
                const auto& local = it->second;
                if (!ComparablePrimaryPost(finalist, local)) continue;
                _primaryPostChallenger = finalist.Id;
                _primaryPostSettings = settings;
                _primaryPostSample = local;
                _primaryPostSample->ConfirmationSettings = settings;
                journal.TrialField(finalist.Id, "PrimaryPostControl", "reused measured local trial " + std::to_string(local.Id));
                return {};
            }
        }
        if (!canProbe) return {};
        _primaryPostChallenger = finalist.Id;
        _primaryPostSettings = settings;
        _primaryPostSample.reset();
        auto trial = Make(settings, "compare primary GPU at the remote Post finalist render size", false);
        trial.PrimaryPostControl = trial.RequireLive = true;
        trial.ExtendedWindows = HasSupplementalPlacementWindows(WithExtraWindows(finalist));
        trial.ExpectedRender = grid;
        trial.ExpectedPresentOwner = -1;
        trial.SourceTrial = finalist.Id;
        trial.SourcePass = finalist.PassId;
        journal.TrialField(finalist.Id, "PrimaryPostControl", "local trial " + std::to_string(trial.Id));
        return trial;
    }
    _primaryPostChallenger = finalist.Id;
    _primaryPostSettings.reset();
    _primaryPostSample.reset();
    journal.TrialField(finalist.Id, "PrimaryPostControl", "no primary upscaler preset at the measured render size");
    return {};
}

const Result* Search::PendingPrimaryPostFull(const Trial& remoteFull) const
{
    if (!_primaryPostSample || !_stageFinalIssued || !remoteFull.Full || remoteFull.PrimaryPostControl ||
        remoteFull.SourceTrial != _primaryPostChallenger || QualityFull(_primaryPostSample->Settings, &*_primaryPostSample))
        return nullptr;
    const auto confirmed = std::find_if(_confirmed.begin(), _confirmed.end(), [&](const Result& result) {
        return result.Id == remoteFull.Id && result.Remote && result.PassId && !result.Reused;
    });
    return confirmed == _confirmed.end() ? nullptr : &*_primaryPostSample;
}

std::optional<Trial> Search::NextPlacementRecheck(double available, double cost, double nextProbeCost,
    BistroBenchmarkData::RunJournal& journal)
{
    if (_completedRecheckControl) return {};
    auto group = _pendingRecheck;
    if (!group.front())
    {
        if (available < 0) return {};
        const auto* best = FinalStageChallenger(false);
        const auto* control = best ? TransferControl(*best) : nullptr;
        if (!control) return {};
        const auto bestScore = PlacementWindowScore(*best, *control);
        const auto threshold = Threshold[_profile];
        const Result* second = nullptr;
        for (const auto* candidate : StageFinalists(false))
        {
            if (candidate == best || TransferControl(*candidate) != control ||
                (GateFps(*candidate) >= threshold) != (GateFps(*best) >= threshold)) continue;
            const auto score = PlacementWindowScore(*candidate, *control);
            const auto gap = std::abs(MeanFrameMs(*candidate) - MeanFrameMs(*best));
            if (std::abs(score - bestScore) > 1 || gap > .04 * MeanFrameMs(*best)) continue;
            if (!second || PlacementWindowRank(*candidate, *control) > PlacementWindowRank(*second, *control))
                second = candidate;
        }
        if (!second) return {};
        group = {control, best, second};
    }

    const auto needsExtra = [&](const Result* result) {
        return !HasSupplementalPlacementWindows(WithExtraWindows(*result));
    };
    const auto* control = group.front();
    const auto incompatible = !needsExtra(control) && std::any_of(group.begin() + 1, group.end(), [&](const Result* source) {
        return !needsExtra(source) && !ComparablePlacementWindows(WithExtraWindows(*source), WithExtraWindows(*control), true);
    });
    const auto failed = std::any_of(group.begin(), group.end(), [&](const Result* source) {
        return needsExtra(source) && _recheckAttempts.count(source->Id);
    });
    const auto missing = std::count_if(group.begin(), group.end(), needsExtra);
    const auto required = cost * missing;
    if (incompatible || failed || (missing && available < required))
    {
        _pendingRecheck = {};
        return {};
    }
    if (!_pendingRecheck.front() && nextProbeCost > 0 && available >= required + nextProbeCost) return {};
    if (!missing)
    {
        _completedRecheckControl = control->Id;
        _pendingRecheck = {};
        return {};
    }
    _pendingRecheck = group;
    for (const auto* source : group)
    {
        if (!needsExtra(source)) continue;
        _recheckAttempts.insert(source->Id);
        auto trial = Make(source->Settings, "measure additional common windows for trial " + std::to_string(source->Id), false);
        trial.PlacementRecheck = trial.RequireLive = true;
        trial.SourceTrial = source->Id;
        trial.SourcePass = source->PassId;
        trial.ExpectedRender = source->Render;
        trial.ExpectedPresentOwner = source->PresentOwner;
        journal.Config("PlacementDecision", trial.Source);
        return trial;
    }
    return {};
}

void Search::ReportProbeBudget(BistroBenchmarkData::RunJournal& journal) const
{
    if (HasQueuedProbes() || !_proposals.empty())
        journal.Config("PlacementDecision", std::string(ImageModeName(Upscaled() ? ImageMode::Upscaled : ImageMode::NativeAA)) +
            " GPU " + std::to_string(_stagePeer) + ": remaining probes skipped by budget to reserve a full route");
}

std::optional<Trial> Search::NextProbe(BistroBenchmarkData::RunJournal& journal, ProbeQueue queue)
{
    const bool singlesOnly = queue == ProbeQueue::SingleTransfers;
    const bool qualityOnly = queue == ProbeQueue::QualityUpgrades;
    const auto isQualityUpgrade = [](const Trial& trial) { return trial.Candidate == CandidateClass::RaiseQuality; };
    const auto skipShadows = [&](const Trial& trial) {
        if (trial.Settings.SingleRemoteSunCascade || ShadowTransfersAllowed(trial.Settings)) return false;
        journal.TrialField(trial.Id, "Source", trial.Source);
        journal.TrialField(trial.Id, "Status", "skipped: shadow adapter has no passing single-cascade probe");
        return true;
    };
    while (qualityOnly ? !_proposals.empty() :
        SingleTransfersPending() || (!singlesOnly && (!_priority.empty() || !_pending.empty() || !_proposals.empty())))
    {
        if (!qualityOnly) ++_probeIndex;
        Trial trial;
        constexpr CandidateClass proposalSlots[]{
            CandidateClass::Scheduled, CandidateClass::Mixed, CandidateClass::MeasuredRefinement,
            CandidateClass::Scheduled, CandidateClass::Mixed, CandidateClass::NativeAA};
        const auto slot = proposalSlots[_probeIndex % std::size(proposalSlots)];
        if (!qualityOnly && SingleTransfersPending())
        {
            trial = std::move(_singleTransfers.front());
            _singleTransfers.pop_front();
        }
        else
        {
            const bool hasScheduled = !_priority.empty() || !_pending.empty();
            auto best = _proposals.end();
            if (qualityOnly || slot != CandidateClass::Scheduled || !hasScheduled)
            {
                const auto rank = [&](const MeasuredProposal& proposal) {
                    const auto& probe = proposal.Probe;
                    return std::tuple{isQualityUpgrade(probe) != qualityOnly,
                        qualityOnly ? probe.SourceTrial != _qualityUpgradeParent : probe.Candidate != slot,
                        proposal.ParentFrameMs, qualityOnly ? probe.Id : size_t{0}};
                };
                best = std::min_element(_proposals.begin(), _proposals.end(), [&](const auto& a, const auto& b) {
                    return rank(a.second) < rank(b.second);
                });
            }
            if (best != _proposals.end() && isQualityUpgrade(best->second.Probe) == qualityOnly)
            {
                trial = std::move(best->second.Probe);
                _proposals.erase(best);
            }
            else if (!qualityOnly && hasScheduled)
            {
                const bool preferPriority = RemotePhase() || slot != CandidateClass::Scheduled;
                const bool priority = !_priority.empty() && (_pending.empty() || preferPriority);
                auto& scheduled = priority ? _priority : _pending;
                trial = std::move(scheduled.front());
                trial.Candidate = priority ? CandidateClass::Priority : CandidateClass::Scheduled;
                scheduled.pop_front();
                _proposals.erase(trial.Settings);
            }
            else break;
        }
        assert(isQualityUpgrade(trial) == qualityOnly);
        if (RemoteUpscaled() && !PreservesStageAssignments(trial.Settings)) continue;
        if (skipShadows(trial)) continue;
        const auto previous = _short.find(trial.Settings);
        const bool needsLiveTiming = trial.RequireLive && previous != _short.end() && previous->second.Reused;
        if (!needsLiveTiming && (previous != _short.end() || (RemotePhase() && !_dispatched.insert(trial.Settings).second))) continue;
        if (SupportsImage(trial.Settings))
        {
            if (SkipSaturatedTransfer(trial, journal) || SkipSlowerTransfer(trial, journal)) continue;
            const bool loss = ReportPlacementDeferral(trial, journal);
            if (!trial.TransferDeferred && !loss)
            {
                ++_otherStageProbes;
                return trial;
            }
            _deferredTransfers.push_back(std::move(trial));
            continue;
        }
        journal.TrialField(trial.Id, "Source", trial.Source);
        journal.TrialField(trial.Id, "SourceTrial", std::to_string(trial.SourceTrial));
        journal.TrialField(trial.Id, "Status", "skipped: image mode unavailable on post adapter");
    }
    while (!singlesOnly || _postTransfersPending)
    {
        const auto next = std::find_if(_deferredTransfers.begin(), _deferredTransfers.end(), [&](const Trial& trial) {
            return isQualityUpgrade(trial) == qualityOnly;
        });
        if (next == _deferredTransfers.end()) break;
        auto trial = std::move(*next);
        _deferredTransfers.erase(next);
        if (RemoteUpscaled() && !PreservesStageAssignments(trial.Settings)) continue;
        if (skipShadows(trial)) continue;
        const auto previous = _short.find(trial.Settings);
        if (previous != _short.end() && (!trial.RequireLive || !previous->second.Reused)) continue;
        if (SupportsImage(trial.Settings))
        {
            if (SkipSaturatedTransfer(trial, journal) || SkipSlowerTransfer(trial, journal)) continue;
            ++_otherStageProbes;
            return trial;
        }
        journal.TrialField(trial.Id, "Status", "skipped: image mode unavailable on post adapter");
    }
    return {};
}

bool Search::SkipSaturatedTransfer(const Trial& trial, BistroBenchmarkData::RunJournal& journal)
{
    if (!trial.SharedBandwidthSaturated) return false;
    ++_saturatedProbes;
    journal.TrialField(trial.Id, "Status", "skipped: matched shared transport at capacity");
    journal.TrialField(trial.Id, "TransferBudget.Outcome", "skipped: matched shared transport at capacity");
    return true;
}

std::optional<Trial> Search::NextPerformanceProbe(BistroBenchmarkData::RunJournal& journal)
{
    if (auto probe = NextProbe(journal)) return probe;
    AdvancePerformance(journal);
    return NextProbe(journal);
}

std::vector<const Result*> Search::PlacementFinalists(bool extraOnly) const
{
    auto candidates = RemotePhase() ? StageFinalists(extraOnly) : std::vector<const Result*>{};
    if (!RemotePhase())
        for (const auto& [settings, result] : _short)
            if (!result.Reused && !result.MixedOwners && SupportsImage(result.ConfirmationSettings) && !FullRouteCovered(result))
                candidates.push_back(&result);
    std::stable_sort(candidates.begin(), candidates.end(),
        [this](const Result* a, const Result* b) { return Better(*a, *b, false, true); });
    return candidates;
}

size_t Search::PlacementFinalistCount() const
{
    const auto candidates = PlacementFinalists(false);
    return std::count_if(candidates.begin(), candidates.end(),
        [this](const Result* result) { return GateFps(*result) >= Threshold[_profile]; });
}

void Search::PreparePlacementFinalists(size_t compareCount, bool extraOnly)
{
    _placementFinalists = PlacementFinalists(extraOnly);
    const auto passing = std::count_if(_placementFinalists.begin(), _placementFinalists.end(),
        [this](const Result* result) { return GateFps(*result) >= Threshold[_profile]; });
    compareCount = (std::min)(compareCount, size_t(passing));
    _finalistRecheck = compareCount >= 2;
    const size_t count = _finalistRecheck ? compareCount : 2;
    if (_placementFinalists.size() > count) _placementFinalists.resize(count);
}

std::optional<Trial> Search::NextFinalistRecheck(BistroBenchmarkData::RunJournal& journal)
{
    if (!_finalistRecheck) return {};
    for (const auto* source : _placementFinalists)
    {
        if (HasSupplementalPlacementWindows(WithExtraWindows(*source)) || !_recheckAttempts.insert(source->Id).second) continue;
        auto trial = Make(source->Settings, "measure four additional windows for finalist trial " + std::to_string(source->Id), false);
        trial.PlacementRecheck = trial.RequireLive = true;
        trial.SourceTrial = source->Id;
        trial.SourcePass = source->PassId;
        trial.ExpectedRender = source->Render;
        trial.ExpectedPresentOwner = source->PresentOwner;
        journal.TrialField(trial.Id, _profile == Quality ? "QualityFinalistRecheck" : "PerformanceFinalistRecheck",
            std::to_string(source->Id));
        return trial;
    }
    return {};
}

const Result* Search::PlacementFinalist() const
{
    const bool comparable = _finalistRecheck && std::all_of(_placementFinalists.begin(), _placementFinalists.end(),
        [this](const Result* candidate) { return HasSupplementalPlacementWindows(WithExtraWindows(*candidate)); });
    const Result* best = nullptr;
    std::optional<Result> bestMeasure;
    for (const auto* candidate : _placementFinalists)
    {
        if (FullRouteCovered(*candidate)) continue;
        if (!comparable) return candidate;
        auto measured = PlacementSampleWithEightWindows(WithExtraWindows(*candidate));
        if (!bestMeasure || Better(measured, *bestMeasure, false, true))
        {
            best = candidate;
            bestMeasure = std::move(measured);
        }
    }
    return best;
}

const Result* Search::Finalist() const
{
    const auto* incumbent = _stageAnchor && _stageAnchor->Settings.Upscaled() == Upscaled() ?
        &*_stageAnchor : BestReference(Upscaled());
    std::vector<const Result*> eligible, candidates, detailed;
    for (const auto& entry : _short)
    {
        const auto& result = entry.second;
        if (FullRouteCovered(result) || !SupportsImage(result.ConfirmationSettings) ||
            (RemotePhase() && !EligiblePlacement(result))) continue;
        eligible.push_back(&result);
    }
    for (const auto* result : eligible)
    {
        if (GateFps(*result) < Threshold[_profile])
        {
            detailed.push_back(result);
            candidates.push_back(result);
            continue;
        }
        const bool dominated = std::any_of(eligible.begin(), eligible.end(), [&](const Result* other) {
            return GateFps(*other) >= Threshold[_profile] && Dominates(*other, *result) &&
                !_retryFullRoutes.count({other->ConfirmationSettings, other->Render, other->PresentOwner});
        });
        if (!dominated) candidates.push_back(result);
    }
    const auto* best = SelectBest(candidates, true);
    if (LocalNativePerformance() && best && GateFps(*best) < Threshold[Performance])
        return incumbent ? nullptr : best;
    if ((!incumbent || incumbent->Fps < Threshold[_profile]) && _triedClosest &&
        (!best || GateFps(*best) < Threshold[_profile]))
    {
        if (const auto* detail = SelectBest(detailed, true, true)) return detail;
    }
    if (!best && !RemotePhase() && !Upscaled() && !incumbent && _calibration && SupportsImage(_calibration->Settings) && !_fullSettings.count(_calibration->Settings))
        return &*_calibration;
    if (!best || RemotePhase() || !incumbent || GateFps(*best) >= Threshold[_profile] * .96) return best;
    const auto* incumbentProbe = QualityShort(incumbent->Settings, incumbent);
    const bool worthConfirming = incumbentProbe ?
        std::pair{best->Fps, -best->P95} > std::pair{incumbentProbe->Fps, -incumbentProbe->P95} :
        incumbent->Fps < Threshold[_profile];
    return worthConfirming ? best : nullptr;
}

bool Search::FullRouteCovered(const Result& sample) const
{
    if (_failedFullRoutes.count({sample.ConfirmationSettings, sample.Render, sample.PresentOwner})) return true;
    bool hasConfig = false;
    for (const auto& result : _confirmed)
        if (result.Settings == sample.ConfirmationSettings)
        {
            if (SameMeasuredRoute(result, sample)) return true;
            hasConfig = true;
        }
    return !RemotePhase() && !hasConfig && _fullSettings.count(sample.ConfirmationSettings);
}

Trial Search::Confirm(const Result& result, bool stageAnchor)
{
    if (SingleStageConfirmation()) _stageFinalIssued = true;
    if (GateFps(result) < Threshold[_profile]) _triedClosest = true;
    const auto source = stageAnchor ? "confirm retained layout from trial " :
        _retryFullRoutes.count({result.ConfirmationSettings, result.Render, result.PresentOwner}) ?
        "retry finalist of trial " : LocalNativePerformance() && GateFps(result) < Threshold[Performance] ?
        "confirm fastest below-target Native probe for reference / trial " : "finalist of trial ";
    auto trial = Make(stageAnchor ? result.Settings : result.ConfirmationSettings, source + std::to_string(result.Id), true);
    if (HighFirst() && result.RestoredEffect) trial.Candidate = CandidateClass::RaiseQuality;
    trial.PrimaryPostControl = _primaryPostSample && _primaryPostSample->Id == result.Id;
    trial.StageAnchorConfirmation = stageAnchor;
    trial.SourceTrial = result.Id;
    trial.SourcePass = result.PassId;
    trial.ExpectedRender = result.Render;
    trial.ExpectedPresentOwner = result.PresentOwner;
    return trial;
}

void Search::RecordStageFull(const Trial& trial, const Result& result, BistroBenchmarkData::RunJournal& journal)
{
    const auto* sample = trial.StageAnchorConfirmation ? MeasuredPlacement(trial.SourceTrial) : PlacementSample(trial.SourceTrial);
    const bool comparable = result.Valid && !result.Reused && !result.MixedOwners && sample &&
        SameMeasuredRoute(result, *sample) &&
        std::equal(sample->Activity.begin(), sample->Activity.end(), result.Activity.begin(),
            [](bool required, bool active) { return !required || active; }) &&
        (trial.StageAnchorConfirmation || !RemotePhase() || (result.Remote && EligiblePlacement(result)));
    if (!trial.StageAnchorConfirmation) _fullSettings.insert(trial.Settings);
    if (comparable && !trial.StageAnchorConfirmation)
    {
        ObserveComposition(result);
        _confirmed.push_back(result);
        _referencesChanged = true;
        if (_profile == Performance && _phase == SearchPhase::LocalUpscaled)
            if (const auto* best = BestReference(true)) _lockedImages.insert_or_assign(-1, best->Settings);
    }
    _stageFullConfirmed = comparable && result.Fps >= Threshold[_profile];
    if (!_stageFullConfirmed)
    {
        _stageFinalIssued = false;
        if (!trial.StageAnchorConfirmation)
            _failedFullRoutes.insert({trial.Settings, trial.ExpectedRender.first ? trial.ExpectedRender : result.Render,
                trial.ExpectedPresentOwner.value_or(result.PresentOwner)});
    }
    journal.TrialField(trial.Id, _profile == Quality ? "QualityConfirmation" : "PerformanceConfirmation",
        _stageFullConfirmed ? "confirmed" :
        comparable ? "below minimum FPS" : "full route did not reproduce the measured candidate");
}

void Search::Record(const Trial& trial, const Result& result, BistroBenchmarkData::RunJournal& journal, TrialFailure rejection,
    bool placementExtra)
{
    if (!AllowsAutomaticReconstruction(result.Settings.Provider, result.Settings.Preset)) return;
    FinishTransferScene(trial, result);
    if (trial.PrimaryPostControl)
    {
        const auto* remote = PlacementSample(_primaryPostChallenger);
        const bool sameRoute = remote && result.Valid && !result.Remote && !result.Reused && !result.MixedOwners &&
            result.Settings == trial.Settings && result.PresentOwner == -1 && result.Output == remote->Output &&
            result.Render == remote->Render;
        if (!trial.Full)
        {
            if (sameRoute && ComparablePrimaryPost(*remote, result))
            {
                _primaryPostSample = result;
                _primaryPostSample->ConfirmationSettings = result.Settings;
                journal.TrialField(trial.Id, "PrimaryPostControl", "primary GPU measured at the remote Post finalist render size");
            }
            else journal.TrialField(trial.Id, "PrimaryPostControl", "no comparable local measurement; retain remote Post");
            return;
        }
        if (sameRoute && _primaryPostSample &&
            std::equal(_primaryPostSample->Activity.begin(), _primaryPostSample->Activity.end(), result.Activity.begin(),
                [](bool required, bool active) { return !required || active; }))
        {
            ObserveComposition(result);
            _confirmed.push_back(result);
            _fullSettings.insert(result.Settings);
            _referencesChanged = true;
            journal.TrialField(trial.Id, "PrimaryPostControl", "confirmed primary GPU at the remote Post render size");
        }
        else
        {
            journal.TrialField(trial.Id, "PrimaryPostControl", "primary finalist did not reproduce the measured route");
        }
        return;
    }
    if (trial.PlacementRecheck)
    {
        const auto* source = PlacementSample(trial.SourceTrial);
        if (source && result.Valid && !result.MixedOwners && !result.Reused && result.CommonPlacementsConsumed &&
            result.ExtraPlacementsConsumed && SameMeasuredRoute(result, *source) &&
            result.ExtraWindowFrameMs.size() == source->CommonWindowFrameMs.size())
        {
            auto extended = *source;
            extended.ExtraWindowFrameMs = result.ExtraWindowFrameMs;
            extended.ExtraIntervals = result.ExtraIntervals;
            extended.ExtraEvidence = result.ExtraEvidence;
            extended.ExtraPlacementsConsumed = true;
            _rechecks.emplace(source->Id, std::move(extended));
        }
        else
        {
            _pendingRecheck = {};
            journal.TrialField(trial.Id, "ComparisonEligibility", "additional windows did not reproduce the selected route and placement");
        }
        return;
    }
    const auto post = trial.Settings.Owners[Post];
    if (placementExtra && Upscaled() && _transferAnchor && _transferAnchor->Settings.Owners[Post] != post &&
        !result.Valid && post >= 0 &&
        (rejection == TrialFailure::PostAdapterUnavailable || rejection == TrialFailure::PostPresentationUnavailable ||
            rejection == TrialFailure::ImageModeUnavailable))
        _unavailableModes.emplace(post, trial.Settings.Provider, trial.Settings.Preset);

    if (RemotePhase())
        for (size_t i = 0; i < trial.Settings.Owners.size(); ++i)
        {
            const int peer = trial.Settings.Owners[i];
            if (peer < 0) continue;
            auto& seen = _peerCoverage[trial.Settings.Upscaled()][peer];
            seen.Attempt = trial.Id;
            if (!result.Valid) continue;
            seen.Completed = trial.Id;
            if (result.Settings.Owners[i] == peer) seen.Consumed = trial.Id;
        }
    if (_profile == Quality)
    {
        const auto* source = PlacementSample(trial.SourceTrial);
        const bool valid = result.Valid && !result.Reused && !result.MixedOwners && trial.Settings == result.Settings;
        if (trial.Full)
        {
            _failedFullRoutes.insert({trial.Settings, trial.ExpectedRender, trial.ExpectedPresentOwner.value_or(result.PresentOwner)});
            if (RemotePhase() && rejection == TrialFailure::MemoryBudget && !result.PassId) ++_fullMemorySkips[Upscaled()];
            const bool reproduced = valid && source && SameMeasuredRoute(result, *source) &&
                QualityPreserves(result, *source);
            if (reproduced)
            {
                _confirmed.push_back(result);
                _quality.Full.push_back(result.Id);
                const bool betterReserve = _quality.Incumbent && _quality.Incumbent->Fps < Threshold[Quality] &&
                    result.Fps < Threshold[Quality] && result.Fps > _quality.Incumbent->Fps;
                if (!_quality.ReportOnly.count(source->Id) || betterReserve) _quality.EligibleFull.insert(result.Id);
                _referencesChanged = true;
                _quality.Finished = result.Fps >= Threshold[Quality] &&
                    (_quality.ReportOnly.count(source->Id) || !_quality.Incumbent || QualityWins(result, *_quality.Incumbent));
            }
            journal.TrialField(trial.Id, "QualityConfirmation", !reproduced ? "full route did not reproduce the probe" :
                result.Fps >= Threshold[Quality] ? "confirmed" : "reserve below minimum FPS");
        }
        else if (valid && HasMeasuredPlacementWindows(result) &&
            (trial.Candidate != CandidateClass::RaiseQuality || !source || QualityPreserves(result, *source)))
        {
            const auto& measured = _short.emplace(result.Settings, result)->second;
            auto& nearest = _nearest[Upscaled()];
            if (!nearest || Better(measured, *nearest, false, true)) nearest = measured;
            ObserveComposition(measured);
        }
        else
        {
            ++_rejected[Upscaled()];
            if (result.Valid) journal.TrialField(trial.Id, "ComparisonEligibility", "requested layout or technique activity was not reproduced");
        }
        return;
    }
    if (trial.Settings.SingleRemoteSunCascade)
    {
        RecordSingleSunCascade(trial, result, journal, rejection);
        return;
    }
    if (trial.StageControl)
    {
        _retryControl = _controlAttempts == 1 && rejection == TrialFailure::IncompleteCoverage;
        _controlSkippedBeforeMeasurement = !result.Valid && !result.PassId && rejection != TrialFailure::IncompleteCoverage;
        if (_controlSkippedBeforeMeasurement)
            journal.Config("PlacementDecision", "testing other layouts after the control was skipped before measurement");
        if (result.Valid && !result.Reused && !result.MixedOwners && result.CommonPlacementsConsumed &&
            SameMeasuredRoute(result, *_stageAnchor))
            _short.emplace(result.Settings, result);
        else
            journal.TrialField(trial.Id, "ComparisonEligibility", "incomplete: no comparable common-window control");
        return;
    }
    if (trial.Settings.Mode() == ImageMode::NativeAA && !result.Valid)
    {
        if (rejection == TrialFailure::ImageModeUnavailable || rejection == TrialFailure::ReconstructionFailed ||
            rejection == TrialFailure::NoReconstructionFrame || rejection == TrialFailure::PostAdapterUnavailable)
        {
            _nativeFailure = ReasonText(rejection);
            _unavailableModes.emplace(trial.Settings.Owners[Post], trial.Settings.Provider, trial.Settings.Preset);
        }
    }
    if (trial.Full && !trial.IsCalibration && !trial.Comparison && !trial.Reference)
    {
        RecordStageFull(trial, result, journal);
        return;
    }
    if (trial.Comparison || trial.Reference)
    {
        RecordComparison(trial, result, journal);
        return;
    }
    if (trial.IsCalibration)
    {
        if (result.Valid && !result.MixedOwners && !result.Remote && trial.Settings == result.Settings)
        {
            ObserveComposition(result);
            _calibration = result;
            _nativeProviders[-1].insert(result.Settings.Provider);
            if (result.Settings.Mode() == ImageMode::NativeAA)
            {
                _fullSettings.insert(result.Settings);
                _confirmed.push_back(result);
                _referencesChanged = true;
                journal.TrialField(trial.Id, "FullRouteCredit", "calibration also confirms this Native preset");
            }
        }
        return;
    }
    if (trial.Full)
    {
        if (RemotePhase() && rejection == TrialFailure::MemoryBudget && !result.PassId)
            ++_fullMemorySkips[Upscaled()];
        if (SingleStageConfirmation() && !result.Valid && !result.PassId && trial.ExpectedPresentOwner && trial.ExpectedRender.first)
        {
            _failedFullRoutes.insert({trial.Settings, trial.ExpectedRender, *trial.ExpectedPresentOwner});
            _stageFinalIssued = false;
            journal.TrialField(trial.Id, "ComparisonEligibility", "trying the next measured layout after the finalist was skipped");
            return;
        }
        if (SingleStageConfirmation() && (!result.Valid || !result.Remote || !EligiblePlacement(result) ||
            !(trial.Settings == result.Settings)))
        {
            journal.TrialField(trial.Id, "ComparisonEligibility", "finalist did not reproduce the selected route and placement");
            return;
        }
        const bool terminalFailure = rejection == TrialFailure::OutputUnavailable ||
            rejection == TrialFailure::ImageModeUnavailable || rejection == TrialFailure::ReconstructionFailed ||
            rejection == TrialFailure::PostAdapterUnavailable || rejection == TrialFailure::FrameGenerationActive ||
            rejection == TrialFailure::PostPresentationUnavailable;
        if (trial.ExpectedPresentOwner && trial.ExpectedRender.first)
        {
            const FullAttempt route{trial.Settings, trial.ExpectedRender, *trial.ExpectedPresentOwner};
            if ((result.Valid && !(trial.Settings == result.Settings)) || terminalFailure ||
                (!result.Valid && !_retryFullRoutes.insert(route).second))
                _failedFullRoutes.insert(route);
        }
        if (_tuningImage && (result.MixedOwners || !(trial.Settings == result.Settings))) return;
        if (result.Valid)
        {
            ObserveComposition(result);
            _fullSettings.insert(trial.Settings);
            if (result.MixedOwners || (RemotePhase() && !EligiblePlacement(result))) return;
            _fullSettings.insert(result.Settings);
            if (QualityFull(result.Settings, &result)) return;
            if (trial.Settings.Owners != result.Settings.Owners)
                journal.TrialField(trial.Id, "PlacementComparison", "full route credited to measured owners");
            _confirmed.push_back(result);
            _referencesChanged = true;
        }
        else if (terminalFailure || !_retryFull.insert(trial.Settings).second)
            _fullSettings.insert(trial.Settings);
        return;
    }
    const bool imageTuning = _tuningImage;
    if (trial.InheritedPlacement && (rejection == TrialFailure::PostAdapterUnavailable || rejection == TrialFailure::ImageModeUnavailable ||
        rejection == TrialFailure::ReconstructionFailed || rejection == TrialFailure::NoReconstructionFrame))
        _unavailableModes.emplace(trial.Settings.Owners[Post], trial.Settings.Provider, trial.Settings.Preset);
    if (result.Valid && trial.Settings.Owners[Post] != result.Settings.Owners[Post])
        _unavailableModes.emplace(trial.Settings.Owners[Post], trial.Settings.Provider, trial.Settings.Preset);
    if (_profile == Quality && _stageAnchor && post >= 0 && post != _stageAnchor->Settings.Owners[Post] &&
        !result.Valid && (rejection == TrialFailure::ImageModeUnavailable || rejection == TrialFailure::NoReconstructionFrame ||
            rejection == TrialFailure::ReconstructionFailed || rejection == TrialFailure::DifferentInternalResolution))
    {
        _unavailableModes.emplace(post, trial.Settings.Provider, trial.Settings.Preset);
        if (trial.Settings.Provider == _stageAnchor->Settings.Provider && trial.Settings.Preset == _stageAnchor->Settings.Preset)
            SchedulePlacementSdkAlternatives(trial.Settings, trial.SourcePass, trial.Id);
    }
    const bool exactSettings = imageTuning || trial.InheritedPlacement || trial.WinningTransferSource ||
        trial.Candidate == CandidateClass::RaiseQuality || NativePlacementBase(trial.Settings);
    const bool differentLayout = result.MixedOwners || (exactSettings && !(trial.Settings == result.Settings));
    if (!result.Valid || differentLayout)
    {
        _failedProbes.insert(trial.Settings);
        ++_rejected[Upscaled()];
        ContinuePairedTransfer(trial.Id, journal);
        if (result.Valid && differentLayout)
            journal.TrialField(trial.Id, "ComparisonEligibility", "effective placement differs from requested layout");
        if (!RemotePhase() || imageTuning) return;
        if (rejection == TrialFailure::ReflectionDeadlineMissed)
        {
            ExpandPolicies(trial.Id, result);
            ScheduleReflectionVariants(trial.Settings, "different reflection workload after missed deadline", true);
        }
        return;
    }
    if (trial.PostComparison && _inheritedImageReference &&
        (result.Activity != _inheritedImageReference->Activity || result.PresentOwner != _inheritedImageReference->PresentOwner))
    {
        journal.TrialField(trial.Id, "ComparisonEligibility", "technique activity or Present differs from the SDK reference");
        return;
    }
    const auto* winningBase = trial.WinningTransferSource ? MeasuredPlacement(trial.SourceTrial) : nullptr;
    if (trial.WinningTransferSource)
    {
        if (!winningBase || !MeasuredWinningTransferRoute(result, *winningBase) || result.Render != trial.ExpectedRender ||
            result.PresentOwner != trial.ExpectedPresentOwner)
        {
            _failedProbes.insert(trial.Settings);
            journal.TrialField(trial.Id, "ComparisonEligibility", "image, technique activity or Present differs from the measured base");
            ContinuePairedTransfer(trial.Id, journal);
            return;
        }
    }
    if (_profile == Quality && _stageAnchor && (!EligiblePlacement(result) ||
        trial.Settings.Provider != result.Settings.Provider || trial.Settings.Preset != result.Settings.Preset))
    {
        if (trial.WinningTransferSource) _failedProbes.insert(trial.Settings);
        journal.TrialField(trial.Id, "ComparisonEligibility", "measured placement did not preserve the stage quality or image");
        ContinuePairedTransfer(trial.Id, journal);
        return;
    }
    if (_profile == Quality && trial.Candidate == CandidateClass::RaiseQuality)
    {
        const auto* parent = MeasuredPlacement(trial.SourceTrial);
        if (!parent) return;
        for (size_t i = 0; i < result.Activity.size(); ++i)
            if ((parent->Activity[i] || (parent->Settings.Levels[i] == Off && trial.Settings.Levels[i] != Off)) &&
                !result.Activity[i])
            {
                journal.TrialField(trial.Id, "ComparisonEligibility", "restored layout did not retain the required effects");
                return;
            }
    }
    const auto [first, last] = _short.equal_range(result.Settings);
    const auto existing = std::find_if(first, last, [&](const auto& entry) {
        return SameMeasuredRoute(entry.second, result) && (!winningBase || MeasuredWinningTransferRoute(entry.second, *winningBase));
    });
    if (existing != last && (!trial.RequireLive || !existing->second.Reused || result.Reused))
    {
        ContinuePairedTransfer(trial.Id, journal);
        return;
    }
    auto& effective = existing == last ? _short.emplace_hint(last, result.Settings, result)->second : existing->second;
    if (existing != last) effective = result;
    effective.RestoredEffect = HighFirst() && trial.Candidate == CandidateClass::RaiseQuality;
    effective.ConfirmationSettings = effective.Settings;
    if (RemotePhase() && (!imageTuning || trial.InheritedPlacement)) ComparePlacement(trial, effective, journal);
    ContinuePairedTransfer(trial.Id, journal);
    auto& probe = _nearest[Upscaled()];
    if (!probe || Better(result, *probe, false, true)) probe = result;
    auto& detail = _detail[Upscaled()];
    if (GateFps(result) < Threshold[_profile] && (!detail || Better(result, *detail, true, true))) detail = result;
    auto& nearMiss = _nearMiss[Upscaled()];
    if (GateFps(result) < Threshold[_profile] &&
        (!nearMiss || std::pair{result.Fps, -result.P95} > std::pair{nearMiss->Fps, -nearMiss->P95})) nearMiss = result;
    if (HighFirst())
    {
        ObserveComposition(result);
        if (!result.Reused && !result.Remote && trial.Settings == result.Settings)
            _nativeProviders[-1].insert(result.Settings.Provider);
        return;
    }
    if (trial.InheritedPlacement)
    {
        if (_profile == Quality && trial.NativeHybrid && effective.CommonPlacementsConsumed &&
            PreservesNativeHybridActivity(effective) && GateFps(effective) >= Threshold[Quality])
        {
            _nativeHybrid->Measured = true;
            ImprovePlacementQuality(effective, true);
        }
        return;
    }
    if (LocalNativePerformance() || imageTuning)
    {
        ObserveComposition(result);
        if (LocalNativePerformance() && !result.Reused && !result.Remote && trial.Settings == result.Settings)
            _nativeProviders[-1].insert(result.Settings.Provider);
        return;
    }
    if (!RemotePhase() || (EligiblePlacement(effective) && SupportsImage(effective.Settings) &&
        (!AllPlacementPeers() || effective.CommonPlacementsConsumed)))
        Expand(effective, journal, trial.Candidate == CandidateClass::RaiseQuality);
}

std::vector<PresetChoice> Search::Report(BistroBenchmarkData::RunJournal& journal, std::string_view reason) const
{
    std::vector<PresetChoice> presets;
    if (const auto* selected = Winner()) journal.Config("SelectedImage", selected->Settings.Upscaled() ? "Upscaled" : "Native");
    const Result* native = nullptr;
    const auto changes = [&](const std::string& key, const Result& before, const Result& after, bool improvementsOnly)
    {
        static constexpr const char* names[] = {"Off", "Low", "Medium", "High", "Epic"};
        for (size_t i = 0; i < std::size(Techniques); ++i)
        {
            const auto from = before.Activity[i] ? before.Settings.Levels[i] : Off;
            const auto to = after.Activity[i] ? after.Settings.Levels[i] : Off;
            if (from != to && (!improvementsOnly || to > from))
                journal.Config(key, std::string(_techniques[i].Pass) + " " + names[from] + " -> " + names[to]);
        }
        if (after.Activity[ProbeQuality] && before.Activity[ProbeQuality] && after.Settings.ProbeFrequency != before.Settings.ProbeFrequency &&
            (!improvementsOnly || after.Settings.ProbeFrequency > before.Settings.ProbeFrequency))
            journal.Config(key, "reflection probe update frequency " + std::to_string(int(before.Settings.ProbeFrequency)) +
                " -> " + std::to_string(int(after.Settings.ProbeFrequency)));
    };
    for (bool upscaled : {false, true})
    {
        if (upscaled && !_allowUpscalers) continue;
        const auto prefix = std::string(upscaled ? "Upscaled." : "Native.") + ProfileName[_profile] + ".";
        const auto* reference = BestReference(upscaled);
        const auto* best = ModeLeader(upscaled);
        const auto* remote = !_remote ? nullptr : (best && best->Remote ? best : Best(upscaled, true));
        const auto [anchorTrial, transferTrial, criterion] = _stageComparisons[upscaled];
        ReportResult(journal, prefix, best);
        if (criterion && reference && remote && anchorTrial == reference->Id && transferTrial == remote->Id)
            journal.Config(prefix + "RankingCriterion", criterion);
        if (!upscaled)
        {
            native = best;
            if (!native)
            {
                const bool verified = _calibration || _nearest[false] ||
                    std::any_of(_nativeProviders.begin(), _nativeProviders.end(), [](const auto& entry) { return !entry.second.empty(); });
                journal.Config(prefix + "Reason", verified || _nativeFailure.empty() ?
                    "no Native AA full route confirmed" : _nativeFailure);
                const auto* nearest = _nearest[false] ? &*_nearest[false] : _calibration ? &*_calibration : nullptr;
                if (nearest)
                {
                    journal.Config(prefix + "ClosestMeasuredTrial", std::to_string(nearest->Id));
                    journal.Config(prefix + "ClosestMeasuredFPS", BistroBenchmarkData::RunJournal::Number(nearest->Fps));
                    journal.Config(prefix + "ClosestMeasuredMode", ImageModeName(nearest->Settings.Mode()));
                    journal.Config(prefix + "ClosestMeasuredProvider", std::to_string(nearest->Settings.Provider));
                    journal.Config(prefix + "ClosestMeasuredPostDevice", nearest->PostDevice);
                }
            }
        }
        else if (native && best) changes(prefix + "ChangeFromNative", *native, *best, false);
        if (best) presets.push_back({upscaled, prefix, Patch(best->Settings), best->PassId});
        if (_remote)
        {
            for (const int peer : _adapters)
            {
                const auto it = _peerCoverage[upscaled].find(peer);
                const PeerCoverage seen = it == _peerCoverage[upscaled].end() ? PeerCoverage{} : it->second;
                const auto key = prefix + "Peer." + std::to_string(peer) + ".";
                if (seen.Consumed)
                    journal.Config(key + "ConsumedTrial", std::to_string(seen.Consumed));
                else if (seen.Completed)
                    journal.Config(key + "NoConsumedWork", "placement fell back or no consumer observed / trial " + std::to_string(seen.Completed));
                else
                    journal.Config(key + "NoCompletedMeasurement", seen.Attempt ? "last unsuccessful trial " +
                        std::to_string(seen.Attempt) : "no trial completed before search ended");
            }
            ReportResult(journal, prefix + "SingleGPU.", reference);
            ReportResult(journal, prefix + "MultiGPU.", remote);
            if (reference && !remote && _fullMemorySkips[upscaled])
                journal.Config(prefix + "Comparison", "no confirmed MGPU full route; memory admission skipped " +
                    std::to_string(_fullMemorySkips[upscaled]) + " full-route attempts before measurement");
            else if (!reference || !remote)
                journal.Config(prefix + "Comparison", !reference ?
                    "no confirmed Single GPU route in this run for this image mode" :
                    "no verified route with a consumed remote publication");
            else
            {
                journal.Config(prefix + "Winner", best && best->Remote ? "Multi-GPU" : "Single GPU");
                if (_profile == Quality)
                    journal.Config(prefix + "MeasuredFpsGainPct",
                        BistroBenchmarkData::RunJournal::Number(100 * (remote->Fps / reference->Fps - 1)));
                const auto* comparable = SameImage(*remote, *reference) ? reference : nullptr;
                if (upscaled && !comparable)
                    for (const auto& measured : _supersededImages)
                        if (!measured.Remote && SameImage(*remote, measured) && (!comparable || Better(measured, *comparable)))
                            comparable = &measured;
                if (comparable)
                {
                    journal.Config(prefix + "SameImageBaselineTrial", std::to_string(comparable->Id));
                    if (comparable->PassId) journal.Config(prefix + "SameImageBaselinePassId", std::to_string(comparable->PassId));
                    journal.Config(prefix + "SameImageFpsGainPct",
                        BistroBenchmarkData::RunJournal::Number(100 * (remote->Fps / comparable->Fps - 1)));
                }
                else
                {
                    journal.Config(prefix + "Comparison", "compare measured render size and technique levels");
                    changes(prefix + "ImprovedSetting", *reference, *remote, true);
                }
            }
        }
        if (const auto& probe = _nearest[upscaled]; probe)
        {
            journal.Config(prefix + "ProbeTrial", std::to_string(probe->Id));
            journal.Config(prefix + "ProbeFPS", BistroBenchmarkData::RunJournal::Number(probe->Fps));
        }
        if (const auto& detail = _detail[upscaled]; detail)
            journal.Config(prefix + "DetailedBelowTargetTrial", std::to_string(detail->Id));
        if (const auto& closest = _nearMiss[upscaled]; closest)
            journal.Config(prefix + "ClosestBelowTargetTrial", std::to_string(closest->Id));
        journal.Config(prefix + "RejectedProbes", std::to_string(_rejected[upscaled]));
        journal.Config(prefix + "StopReason", reason);
    }
    return presets;
}

bool Search::BeginImageSearch(int owner)
{
    if (_stageAnchor && (_stageAnchor->Settings.Owners[Post] >= 0 || _lockedImages.count(owner))) return false;
    auto layout = _transferAnchor ? _transferAnchor->Settings : _high;
    layout.Owners[Post] = owner;
    layout = Canonical(std::move(layout));
    if (layout.Owners[Post] != owner) return false;
    _imageOwner = owner;
    _tuningImage = true;
    _imageReferenceIssued = false;
    _imageNative = false;
    _performance = {};
    _imageLayout = std::move(layout);
    _discoveryProviders.clear();
    const auto preferred = _preferredProviders.at(owner);
    if (preferred && AllowsAutomaticReconstruction(preferred, int(Preset::Quality))) _discoveryProviders.push_back(preferred);
    for (auto provider : {Provider::FSR, Provider::XeSS, Provider::NIS})
        if (int(provider) != preferred) _discoveryProviders.push_back(int(provider));
    _discoveryProvider = _discoveryStep = 0;
    _discoveryInterruptedByBudget = false;
    return true;
}

void Search::ClearProbeState()
{
    _qualityUpgradeParent = 0;
    _postTransfersPending = false;
    _short.clear();
    _singleTransfers.clear();
    _postTransfers.clear();
    _pending.clear();
    _priority.clear();
    _deferredTransfers.clear();
    _scheduled.clear();
    _dispatched.clear();
    _failedProbes.clear();
    _proposals.clear();
    _transfers.clear();
    _winningTransferProbe.reset();
    _pairedTransfer.reset();
}

Config Search::OnImageLayout(Config config) const
{
    config.Owners = _imageLayout.Owners;
    config.Sync = _imageLayout.Sync;
    config.RemoteAOFilter = _imageLayout.RemoteAOFilter;
    config.ProbeCapture = _imageLayout.ProbeCapture;
    config.ProbeDelivery = _imageLayout.ProbeDelivery;
    return Canonical(std::move(config));
}

namespace
{
bool CanRequestMode(int provider, int preset)
{
    return AllowsAutomaticReconstruction(provider, preset) &&
        !(provider == int(Provider::DLSS) && preset == int(Preset::UltraQualityPlus)) &&
        !(provider == int(Provider::FSR) && preset >= int(Preset::UltraQuality)) &&
        !(provider == int(Provider::NIS) && preset >= int(Preset::UltraPerformance));
}

size_t ImageRank(int preset)
{
    return std::distance(std::begin(ImageOrder), std::find(std::begin(ImageOrder), std::end(ImageOrder), Preset(preset)));
}
}

std::optional<Trial> Search::InspectNextImage(bool canInspect)
{
    while (_discoveryProvider < _discoveryProviders.size())
    {
        const auto provider = _discoveryProviders[_discoveryProvider];
        while (_discoveryStep < std::size(ImageOrder))
        {
            const auto step = _profile == Quality ? std::size(ImageOrder) - 1 - _discoveryStep : _discoveryStep;
            const auto preset = int(ImageOrder[step]);
            const bool supported = CanRequestMode(provider, preset) &&
                !_unavailableModes.count({_imageOwner, provider, preset});
            if (supported && !canInspect) return {};
            ++_discoveryStep;
            if (!supported) continue;
            auto config = RemoteUpscaled() ? _imageLayout : OnImageLayout(_profile == Performance ? _minimum : _high);
            config.Provider = provider;
            config.Preset = preset;
            auto trial = Make(config, "verify reference SDK on post adapter", false);
            trial.RequireLive = trial.InspectImage = true;
            return trial;
        }
        if (_referenceProviders.count(_imageOwner)) break;
        ++_discoveryProvider;
        _discoveryStep = 0;
    }
    return {};
}

void Search::RecordImageMode(const Trial& trial, std::optional<bool> available, BistroBenchmarkData::RunJournal& journal)
{
    if (!AllowsAutomaticReconstruction(trial.Settings.Provider, trial.Settings.Preset)) return;
    if (!available)
    {
        if (trial.Settings.Upscaled()) _discoveryInterruptedByBudget = true;
        return;
    }
    const auto owner = trial.Settings.Owners[Post];
    if (!*available)
    {
        _unavailableModes.emplace(owner, trial.Settings.Provider, trial.Settings.Preset);
        if (!trial.Settings.Upscaled()) _nativeFailure = "Native AA settings did not produce a verified reconstruction frame";
        return;
    }
    if (!trial.Settings.Upscaled())
    {
        _nativeProviders[owner].insert(trial.Settings.Provider);
        return;
    }
    if (_referenceProviders.try_emplace(owner, trial.Settings.Provider).second)
        journal.Config("ReconstructionOwner." + std::to_string(owner) + ".ReferenceProvider", std::to_string(trial.Settings.Provider));
    auto& steps = _images[owner];
    steps.push_back(trial.Settings.Preset);
    std::sort(steps.begin(), steps.end(), [](int a, int b) { return ImageRank(a) < ImageRank(b); });
}

const Search::ImageSteps& Search::Steps(int owner) const
{
    static const ImageSteps empty;
    const auto it = _images.find(owner);
    return it == _images.end() ? empty : it->second;
}

size_t Search::Step(const Config& settings) const
{
    if (!settings.Upscaled()) return 0;
    const auto& steps = Steps(settings.Owners[Post]);
    return std::distance(steps.begin(), std::find(steps.begin(), steps.end(), settings.Preset));
}

bool Search::SupportsImage(const Config& config, const Config* qualityFloor) const
{
    const auto owner = config.Owners[Post];
    if (config.Mode() == ImageMode::NoAA || config.Upscaled() != Upscaled() ||
        !AllowsAutomaticReconstruction(config.Provider, config.Preset) ||
        _unavailableModes.count({owner, config.Provider, config.Preset})) return false;
    if (_profile == Quality && _stageAnchor)
    {
        const auto* inherited = NativePlacementBase(config);
        const auto& base = inherited ? *inherited : _stageAnchor->Settings;
        if (!PreservesPlacementQuality(config, qualityFloor) || !CanRequestMode(config.Provider, config.Preset)) return false;
        if (config.Preset != base.Preset && (!Upscaled() || ImageRank(config.Preset) <= ImageRank(base.Preset)))
            return false;
        if (config.Provider != base.Provider && (owner == base.Owners[Post] ||
            !_unavailableModes.count({owner, base.Provider, base.Preset}))) return false;
        return !_extraPlacement || owner == base.Owners[Post] || CanContinueWithExtra(config);
    }
    if (_transferAnchor && owner == _transferAnchor->Settings.Owners[Post])
        return config.Provider == _transferAnchor->Settings.Provider && config.Preset == _transferAnchor->Settings.Preset;
    if (_extraPlacement && _stageAnchor)
        return CanContinueWithExtra(config);
    if (!Upscaled())
    {
        if (RemotePhase()) return true;
        const auto it = _nativeProviders.find(owner);
        return it != _nativeProviders.end() && it->second.count(config.Provider);
    }
    if (_tuningImage)
    {
        if (_stageAnchor && !PreservesStageAssignments(config)) return false;
        if (!RemotePhase())
            return owner == _imageOwner && CanRequestMode(config.Provider, config.Preset);
        const auto provider = _referenceProviders.find(owner);
        return owner == _imageOwner && provider != _referenceProviders.end() &&
            config.Provider == provider->second && Step(config) < Steps(owner).size();
    }
    const auto locked = _lockedImages.find(owner);
    if (locked != _lockedImages.end() && config.Provider == locked->second.Provider && config.Preset == locked->second.Preset)
        return true;
    const auto provider = _referenceProviders.find(owner);
    return _stageAnchor && provider != _referenceProviders.end() &&
        config.Provider == provider->second && Step(config) < Steps(owner).size();
}

bool Search::ApplyLockedImage(Config& config) const
{
    if (_profile == Quality && _stageAnchor) return true;
    if (_transferAnchor && config.Owners[Post] == _transferAnchor->Settings.Owners[Post])
    {
        config.Provider = _transferAnchor->Settings.Provider;
        config.Preset = _transferAnchor->Settings.Preset;
        return true;
    }
    if (_extraPlacement && _stageAnchor) return SupportsImage(config);
    if (!Upscaled() || _tuningImage) return true;
    if (SupportsImage(config)) return true;
    const auto locked = _lockedImages.find(config.Owners[Post]);
    if (locked == _lockedImages.end()) return false;
    config.Provider = locked->second.Provider;
    config.Preset = locked->second.Preset;
    return true;
}

std::vector<Config> Search::AtStep(const Config& base, size_t step) const
{
    const auto owner = base.Owners[Post];
    if (!Upscaled())
    {
        std::vector<Config> candidates;
        for (const auto provider : NativeProviders)
        {
            auto candidate = base;
            candidate.Provider = int(provider);
            candidate.Preset = int(Preset::NativeAA);
            if (SupportsImage(candidate)) candidates.push_back(std::move(candidate));
        }
        return candidates;
    }
    const auto& steps = Steps(owner);
    if (step >= steps.size() || !_tuningImage) return {};
    auto candidate = base;
    candidate.Provider = _referenceProviders.at(owner);
    candidate.Preset = steps[step];
    return {std::move(candidate)};
}

std::optional<Trial> Search::NextImageQualityProbe()
{
    auto high = OnImageLayout(_high);
    const auto threshold = Threshold[Quality];
    const auto passed = [&](const Result* result) { return result && GateFps(*result) >= threshold && QualityComplete(*result); };
    const auto tryProbe = [&](Config config, const char* source) -> std::optional<Trial>
    {
        config = Canonical(std::move(config));
        if (!SupportsImage(config) || _short.count(config) || _failedProbes.count(config) ||
            _scheduled.count(config)) return {};
        auto trial = Make(config, source, false);
        trial.RequireLive = true;
        EstimateTransfers(trial);
        if (trial.TransferDeferred)
        {
            _scheduled.insert(config);
            _deferredTransfers.push_back(std::move(trial));
            return {};
        }
        return trial;
    };
    const auto reduce = [&](Config& base, Level from, Level to, const char* source) -> std::optional<Trial>
    {
        while (!passed(QualityShort(base)))
        {
            const auto* current = QualityShort(base);
            const Result* fastest = current;
            std::vector<const Result*> passing;
            for (size_t i = 0; i < base.Levels.size(); ++i)
            {
                if (base.Levels[i] != from || !PerformanceScale(i) || QualityValue(i, from) == QualityValue(i, to)) continue;
                auto candidate = base;
                candidate.Levels[i] = to;
                candidate = Canonical(std::move(candidate));
                if (auto trial = tryProbe(candidate, source)) return trial;
                const auto* measured = QualityShort(candidate);
                if (!measured || !QualityComplete(*measured)) continue;
                if (passed(measured)) passing.push_back(measured);
                if (!fastest || measured->Fps > fastest->Fps) fastest = measured;
            }
            if (const auto* best = SelectBest(passing, true)) { base = best->Settings; break; }
            if (!fastest || fastest == current) break;
            base = fastest->Settings;
        }
        return {};
    };
    const auto count = StepCount(_imageOwner);
    size_t step = count - 1, upper = count;
    std::optional<size_t> lower;
    for (;;)
    {
        high = AtStep(high, step).front();
        if (auto trial = tryProbe(high, "find the highest reference preset with full High")) return trial;
        const auto key = Canonical(high);
        if (!QualityShort(key) && _scheduled.count(key) && !_failedProbes.count(key))
        {
            for (size_t alternate = step; alternate-- > 0;)
                if (auto trial = tryProbe(AtStep(high, alternate).front(), "measure another full High reference preset"))
                    return trial;
            return {};
        }
        if (passed(QualityShort(high)))
        {
            lower = step;
            if (upper == step + 1) break;
        }
        else upper = step;
        if (lower) step = *lower + (upper - *lower) / 2;
        else if (step) step /= 2;
        else break;
    }
    if (lower)
    {
        auto epic = high;
        const auto& activity = QualityShort(high)->Activity;
        for (size_t i = 0; i < epic.Levels.size(); ++i)
            if (activity[i] && PerformanceScale(i)) epic.Levels[i] = Epic;
        if (auto trial = tryProbe(epic, "measure Epic at the reference High preset")) return trial;
        epic = Canonical(std::move(epic));
        if (auto trial = reduce(epic, Epic, High, "measure Epic to High frame-time change")) return trial;
        const auto base = passed(QualityShort(epic)) ? epic : high;
        if (base.Levels[ProbeQuality] != Off)
            for (int frequency = int(Frequency::Epic); frequency >= int(base.ProbeFrequency); --frequency)
            {
                auto reflection = base;
                reflection.ProbeFrequency = Frequency(frequency);
                if (auto trial = tryProbe(reflection, "measure reflection cadence at the chosen reference preset")) return trial;
            }
        return {};
    }
    auto medium = high;
    for (size_t i = 0; i < medium.Levels.size(); ++i)
        if (PerformanceScale(i)) medium.Levels[i] = Medium;
    medium = Canonical(std::move(medium));
    if (auto trial = tryProbe(medium, "full Medium after High missed the target")) return trial;
    auto reduced = medium;
    auto minimum = high;
    minimum.Levels = _minimum.Levels;
    minimum = Canonical(std::move(minimum));
    if (passed(QualityShort(medium)))
    {
        auto detailed = high;
        if (auto trial = reduce(detailed, High, Medium, "measure High to Medium frame-time change")) return trial;
        if (passed(QualityShort(detailed))) reduced = detailed;
    }
    else
    {
        if (auto trial = tryProbe(minimum, "minimum active quality at the lowest reference preset")) return trial;
        reduced = minimum;
    }
    if (passed(QualityShort(reduced)))
    {
        for (size_t i = 1; i < count; ++i)
            if (auto trial = tryProbe(AtStep(reduced, i).front(), "raise reference preset at reduced quality")) return trial;
        return {};
    }
    auto parent = minimum;
    const auto* base = QualityShort(parent);
    if (base)
        for (size_t i = 0; i < parent.Levels.size(); ++i)
        {
            if (!base->Activity[i] || (!_techniques[i].Enable && !_techniques[i].ScaledOff)) continue;
            auto reduced = parent;
            reduced.Levels[i] = Off;
            reduced = Canonical(std::move(reduced));
            if (auto trial = tryProbe(reduced, "measure effect removal at the lowest reference preset")) return trial;
            if (const auto* sample = QualityShort(reduced); sample && sample->Fps > base->Fps)
            {
                base = sample;
                parent = reduced;
                if (GateFps(*sample) >= threshold) break;
            }
        }
    return {};
}

std::optional<Trial> Search::NextUpscaledSdkProbe(const Result& reference)
{
    for (const auto provider : UpscaleComparisonProviders)
    {
        auto config = reference.Settings;
        config.Provider = int(provider);
        if (config.Provider == reference.Settings.Provider || !SupportsImage(config) ||
            _short.count(config) || _failedProbes.count(config) || !_scheduled.insert(config).second) continue;
        auto trial = Make(config, "compare SDK on the measured finalist's settings", false);
        trial.RequireLive = true;
        trial.SourceTrial = reference.Id;
        trial.SourcePass = reference.PassId;
        return trial;
    }
    return {};
}

Config Search::RestoreTechnique(const Config& config, size_t technique) const
{
    auto next = config;
    next.Levels[technique] = _minimum.Levels[technique];
    if (technique == ProbeQuality)
    {
        next.ProbeFrequency = _minimum.ProbeFrequency;
        next.ProbeCapture = _minimum.ProbeCapture;
    }
    return next;
}

std::optional<Trial> Search::NextUpscaledQualityUpgrade(const Result& base)
{
    const auto probe = [&](Config config, const char* action, size_t technique) -> std::optional<Trial>
    {
        config = Canonical(std::move(config));
        if (config == base.Settings || !SupportsImage(config) || _short.count(config) ||
            _failedProbes.count(config) || !_scheduled.insert(config).second) return {};
        auto trial = Make(config, std::string(action) + _techniques[technique].Pass +
            " on measured Upscaled trial " + std::to_string(base.Id), false);
        trial.Candidate = CandidateClass::RaiseQuality;
        trial.RequireLive = true;
        trial.SourceTrial = base.Id;
        trial.SourcePass = base.PassId;
        trial.ExpectedRender = base.Render;
        trial.ExpectedPresentOwner = base.PresentOwner;
        return trial;
    };
    for (const auto technique : QualityTechniqueOrder)
    {
        const auto i = size_t(technique);
        if (base.Settings.Levels[i] == Off && _available[i] && _minimum.Levels[i] != Off)
            if (auto trial = probe(RestoreTechnique(base.Settings, i), "restore ", i)) return trial;
    }
    for (const auto technique : QualityTechniqueOrder)
    {
        const auto i = size_t(technique);
        const auto current = base.Settings.Levels[i];
        if (!base.Activity[i] || _fixedQuality[i]) continue;
        for (int level = current + 1; level <= Epic; ++level)
        {
            if (QualityValue(i, Level(level)) <= QualityValue(i, current)) continue;
            auto next = base.Settings;
            next.Levels[i] = Level(level);
            if (auto trial = probe(std::move(next), "raise ", i)) return trial;
            break;
        }
    }
    return {};
}

std::optional<Trial> Search::NextImageTrial(BistroBenchmarkData::RunJournal& journal, bool canInspect, bool canProbe)
{
    const auto ownerPrefix = "ReconstructionOwner." + std::to_string(_imageOwner) + ".";
    if (!_imageNative)
    {
        const auto* full = _profile == Quality && !RemotePhase() ? BestReference(false) : ModeLeader(false);
        if (full)
            journal.Config(ownerPrefix + "NativeTrial", std::to_string(full->Id));
        else
        {
            journal.Config(ownerPrefix + "NativeStatus", "no confirmed local Native route");
            if (_profile != Performance || RemotePhase())
            {
                journal.Config(ownerPrefix + "Status", "upscaled search skipped without confirmed Native");
                return {};
            }
        }
        _imageNative = true;
    }
    if (!_discoveryInterruptedByBudget)
        if (auto inspection = InspectNextImage(canInspect)) return inspection;
    if (Steps(_imageOwner).empty())
    {
        const bool exhausted = !_discoveryInterruptedByBudget && _discoveryProvider == _discoveryProviders.size();
        journal.Config(ownerPrefix + "Status", exhausted ? "no working reference SDK" : "reference discovery stopped by budget");
        return {};
    }
    if (_profile == Quality)
    {
        if (!canProbe) return {};
        const auto* native = BestReference(false);
        auto seed = AtStep(native->Settings, 0).front();
        if (SupportsImage(seed) && _scheduled.insert(seed).second)
        {
            auto trial = Make(seed, "probe the confirmed Native composition with Upscaled reconstruction", false);
            trial.RequireLive = true;
            trial.SourceTrial = native->Id;
            trial.SourcePass = native->PassId;
            return trial;
        }
        if (const auto* reference = QualityShort(seed))
            if (auto alternative = NextUpscaledSdkProbe(*reference)) return alternative;
        const Result* passing = nullptr;
        for (const auto& [settings, result] : _short)
            if (result.Valid && !result.Reused && !result.MixedOwners && !result.Remote &&
                GateFps(result) >= Threshold[Quality] &&
                (!passing || Better(result, *passing, false, true))) passing = &result;
        if (passing)
        {
            if (auto upgrade = NextUpscaledQualityUpgrade(*passing)) return upgrade;
            return NextUpscaledSdkProbe(*passing);
        }
        if (auto probe = NextImageQualityProbe()) return probe;
        const Result* best = nullptr;
        for (const auto& [settings, result] : _short)
            if (settings.Provider == _referenceProviders.at(_imageOwner) && (!best || Better(result, *best, false, true)))
                best = &result;
        return best ? NextUpscaledSdkProbe(*best) : std::nullopt;
    }
    if (!canProbe) return {};
    if (auto probe = NextPerformanceProbe(journal)) return probe;
    const Result* best = nullptr;
    for (const auto& [settings, result] : _short)
        if (settings.Provider == _referenceProviders.at(_imageOwner) && (!best || Better(result, *best, false, true)))
            best = &result;
    return best ? NextUpscaledSdkProbe(*best) : std::nullopt;
}

std::optional<Trial> Search::NextComparisonTrial(BistroBenchmarkData::RunJournal& journal, bool canProbe, bool canConfirm)
{
    if (!_comparison) return {};
    auto& state = *_comparison;
    const auto& reference = state.Reference;
    const auto prefix = "ReconstructionComparison." + std::to_string(_nextComparison) + ".";
    const auto make = [&](Config config, const char* source, bool full)
    {
        auto trial = Make(config, source, full);
        trial.RequireLive = true;
        trial.Comparison = _nextComparison;
        trial.ExtendedWindows = !full && state.ReferenceProbe.CoveredExtraWindows;
        trial.SourceTrial = reference.Id;
        trial.SourcePass = reference.PassId;
        journal.Config(prefix + "Participant", std::to_string(trial.Id) + " " + std::to_string(config.Provider));
        return trial;
    };
    while (state.NextProvider < UpscaleComparisonProviders.size())
    {
        auto config = reference.Settings;
        config.Provider = int(UpscaleComparisonProviders[state.NextProvider++]);
        if (config.Provider == reference.Settings.Provider) continue;
        const bool supported = CanRequestMode(config.Provider, config.Preset) &&
            !_unavailableModes.count({config.Owners[Post], config.Provider, config.Preset});
        if (supported)
        {
            auto trial = make(config, "challenger on the reference preset", false);
            EstimateTransfers(trial);
            if (canProbe && !trial.TransferDeferred) return trial;
            if (trial.TransferDeferred)
            {
                state.Deferred.push_back(std::move(trial));
                continue;
            }
        }
        journal.Config(prefix + (supported ? "SkippedBudget" : "UnavailablePreset"),
            std::to_string(config.Provider) + " " + ModeName(config.Preset));
    }
    if (canProbe && !state.Deferred.empty())
    {
        auto trial = std::move(state.Deferred.front());
        state.Deferred.pop_front();
        return trial;
    }
    const double target = Threshold[_profile];
    if (state.Challenger && !std::exchange(state.CheckedHigher, true) && GateFps(*state.Challenger) >= target)
    {
        auto higher = state.Challenger->Settings;
        const auto next = ImageRank(higher.Preset) + 1;
        if (next < std::size(ImageOrder))
        {
            higher.Preset = int(ImageOrder[next]);
            const bool supported = CanRequestMode(higher.Provider, higher.Preset) &&
                !_unavailableModes.count({higher.Owners[Post], higher.Provider, higher.Preset});
            if (supported)
            {
                auto trial = make(higher, "one preset higher for the best challenger", false);
                EstimateTransfers(trial);
                if (canProbe) return trial;
            }
            journal.Config(prefix + (supported ? "SkippedBudget" : "UnavailablePreset"),
                std::to_string(higher.Provider) + " " + ModeName(higher.Preset));
        }
    }
    const auto* candidate = state.Upgraded ? &*state.Upgraded : state.Challenger ? &*state.Challenger : nullptr;
    if (candidate && (reference.Fps < target || (GateFps(*candidate) >= target &&
        (state.Upgraded || std::pair{candidate->Fps, -candidate->P95} > std::pair{state.ReferenceProbe.Fps, -state.ReferenceProbe.P95}))))
    {
        if (const auto* full = QualityFull(candidate->Settings, candidate))
        {
            journal.Config(prefix + "ReusedFullTrial", std::to_string(full->Id));
            SelectComparisonRoute(*full, full->Activity == reference.Activity && full->PresentOwner == reference.PresentOwner,
                true, journal);
            return {};
        }
        if (canConfirm && !FullRouteCovered(*candidate))
        {
            auto trial = make(candidate->Settings, "confirm the best challenger", true);
            trial.ExpectedRender = candidate->Render;
            trial.ExpectedPresentOwner = candidate->PresentOwner;
            trial.SourceTrial = candidate->Id;
            trial.SourcePass = candidate->PassId;
            return trial;
        }
        if (!canConfirm) journal.Config(prefix + "SkippedBudget", std::to_string(candidate->Settings.Provider) + " full route");
    }
    FinishComparison(journal, "reference retained");
    return {};
}

void Search::InterruptComparison(BistroBenchmarkData::RunJournal& journal, const Trial& trial) const
{
    if (_comparison || trial.Reference)
        journal.Config("ReconstructionComparison." + std::to_string(_nextComparison) + ".Status", "interrupted");
}

void Search::FinishComparison(BistroBenchmarkData::RunJournal& journal, std::string_view status)
{
    const auto& reference = _comparison->Reference;
    const auto prefix = "ReconstructionComparison." + std::to_string(_nextComparison) + ".";
    journal.Config(prefix + "WinningTrial", std::to_string(reference.Id));
    journal.Config(prefix + "Status", status);
    _lockedImages.insert_or_assign(_imageOwner, reference.Settings);
    _comparison.reset();
}

void Search::RecordComparison(const Trial& trial, const Result& result, BistroBenchmarkData::RunJournal& journal)
{
    const auto prefix = "ReconstructionComparison." + std::to_string(trial.Comparison) + ".";
    const bool requested = result.Valid && !result.MixedOwners && trial.Settings == result.Settings &&
        (!_stageAnchor || EligiblePlacement(result));
    if (trial.Reference)
    {
        _fullSettings.insert(trial.Settings);
        const auto* control = QualityShort(trial.Settings, &result, trial.SourceTrial);
        if (!requested || !control)
        {
            journal.Config(prefix + "Status", "reference route rejected");
            return;
        }
        ObserveComposition(result);
        _confirmed.push_back(result);
        _referencesChanged = true;
        _lockedImages.insert_or_assign(_imageOwner, result.Settings);
        _comparison = ImageComparison{result, *control};
        journal.Config(prefix + "Status", "probing challengers");
        return;
    }

    auto& state = *_comparison;
    auto& reference = state.Reference;
    const auto& control = trial.Full ? reference : state.ReferenceProbe;
    const bool sameActivity = result.Activity == control.Activity;
    const bool samePresent = result.PresentOwner == control.PresentOwner;
    if (result.Valid && (!requested || !sameActivity || !samePresent))
        journal.TrialField(trial.Id, "ComparisonEligibility",
            !requested ? "effective placement differs from requested layout" :
            !samePresent ? "effective Present differs from the provider control" : "measured technique activity differs");
    const auto target = Threshold[_profile];
    if (!trial.Full)
    {
        if (!requested || !sameActivity || !samePresent) return;
        if (_remote && !RemotePhase() && !result.Reused && result.CommonPlacementsConsumed)
            _short.emplace(result.Settings, result);
        if (state.CheckedHigher)
        {
            if (GateFps(result) >= target) state.Upgraded = result;
        }
        else if (!state.Challenger ||
            std::tuple{GateFps(result) >= target, result.Fps, -result.P95} >
            std::tuple{GateFps(*state.Challenger) >= target, state.Challenger->Fps, -state.Challenger->P95})
            state.Challenger = result;
        return;
    }

    _fullSettings.insert(trial.Settings);
    SelectComparisonRoute(result, requested && sameActivity && samePresent, false, journal);
}

void Search::SelectComparisonRoute(const Result& result, bool comparable, bool reused, BistroBenchmarkData::RunJournal& journal)
{
    auto& reference = _comparison->Reference;
    const auto target = Threshold[_profile];
    const auto rank = [target](const Result& r)
    {
        const bool passed = r.Fps >= target;
        return std::tuple{passed, passed ? ImageRank(r.Settings.Preset) : 0, r.Fps, -r.P95};
    };
    const bool wins = comparable && rank(result) > rank(reference);
    if (wins)
    {
        auto winner = result;
        _supersededImages.push_back(reference);
        const auto incumbent = std::find_if(_confirmed.begin(), _confirmed.end(), [&](const Result& r) { return r.Id == reference.Id; });
        if (reused) _confirmed.erase(incumbent);
        else *incumbent = winner;
        reference = std::move(winner);
        _referencesChanged = true;
    }
    else if (comparable && !reused) _supersededImages.push_back(result);
    FinishComparison(journal, wins ? "challenger selected" : "reference retained");
}

const Result* Search::SavedPreset(bool upscaled) const
{
    if (_savedSelection && _savedSelection->Settings.Upscaled() == upscaled) return &*_savedSelection;
    std::vector<const Result*> candidates;
    for (const auto& result : _references)
        if (result.Settings.Upscaled() == upscaled) candidates.push_back(&result);
    return SelectBest(candidates);
}

bool Search::SameMeasuredRoute(const Result& a, const Result& b)
{
    return a.Settings == b.Settings && a.Output == b.Output && a.Render == b.Render && a.PresentOwner == b.PresentOwner;
}

const Result* Search::QualityFull(const Config& settings, const Result* route) const
{
    std::vector<const Result*> candidates;
    for (const auto& result : _confirmed)
        if (result.Settings == settings && (!route || SameMeasuredRoute(result, *route))) candidates.push_back(&result);
    return SelectBest(candidates);
}

const Result* Search::QualityShort(const Config& settings, const Result* route, size_t trialId) const
{
    std::vector<const Result*> candidates;
    const auto [first, last] = _short.equal_range(settings);
    for (auto it = first; it != last; ++it)
    {
        const auto& result = it->second;
        if ((!route || SameMeasuredRoute(result, *route)) && (!trialId || result.Id == trialId))
            candidates.push_back(&result);
    }
    return SelectBest(candidates, true);
}

std::optional<Trial> Search::NextQualityWarmup()
{
    if (_qualityWarmup.empty()) return {};
    auto settings = std::move(_qualityWarmup.front());
    _qualityWarmup.pop_front();
    auto trial = Make(settings, "verify reconstruction on the requested Post adapter before timed search", false);
    trial.RequireLive = trial.InspectImage = true;
    return trial;
}

void Search::RecordQualityWarmup(const Trial& trial, std::optional<Size> render)
{
    if (render)
        _qualityModes.emplace(std::make_tuple(trial.Settings.Owners[Post], trial.Settings.Provider, trial.Settings.Preset), *render);
}

bool Search::QualityPreserves(const Result& candidate, const Result& base) const
{
    for (size_t i = 0; i < base.Activity.size(); ++i)
        if (base.Activity[i] && (!candidate.Activity[i] || candidate.Settings.Levels[i] < base.Settings.Levels[i]))
            return false;
    return !base.Activity[ProbeQuality] || candidate.Settings.ProbeFrequency >= base.Settings.ProbeFrequency;
}

std::optional<Trial> Search::QualityProbe(const Config& config, std::string source, const Result* parent)
{
    const auto settings = Canonical(config);
    const auto mode = _qualityModes.find({settings.Owners[Post], settings.Provider, settings.Preset});
    if (mode == _qualityModes.end() || !_dispatched.insert(settings).second) return {};
    auto trial = Make(settings, std::move(source), false);
    trial.RequireLive = true;
    trial.ExpectedRender = mode->second;
    if (parent)
    {
        trial.SourceTrial = parent->Id;
        trial.SourcePass = parent->PassId;
    }
    return trial;
}

std::optional<Trial> Search::QualityNativeBase(const Result*& base)
{
    for (auto tier : {_high, _medium, _minimum})
    {
        for (const auto provider : NativeProviders)
        {
            tier.Provider = int(provider);
            if (auto trial = QualityProbe(tier, "measure Native preset on common windows")) return trial;
            if (const auto* sample = QualityShort(tier))
            {
                base = sample;
                break;
            }
        }
        if (base && GateFps(*base) >= Threshold[Quality]) return {};
    }
    if (!base) return {};
    const auto* low = base;
    std::vector<std::pair<double, size_t>> removals;
    for (const auto technique : QualityTechniqueOrder)
    {
        const auto i = size_t(technique);
        if (!low->Activity[i] || (!_techniques[i].Enable && !_techniques[i].ScaledOff)) continue;
        auto config = low->Settings;
        config.Levels[i] = Off;
        config = Canonical(std::move(config));
        if (auto trial = QualityProbe(config, "measure cost of " + std::string(_techniques[i].Pass), low)) return trial;
        if (const auto* sample = QualityShort(config))
            removals.emplace_back(1000. / low->Fps - 1000. / sample->Fps, i);
    }
    std::stable_sort(removals.begin(), removals.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
    auto reduced = low->Settings;
    for (const auto& [saving, i] : removals)
    {
        reduced.Levels[i] = Off;
        reduced = Canonical(std::move(reduced));
        if (auto trial = QualityProbe(reduced, "combine removals by measured frame-time savings", low)) return trial;
        if (const auto* sample = QualityShort(reduced); sample && GateFps(*sample) >= Threshold[Quality])
        {
            base = sample;
            break;
        }
    }
    return {};
}

std::optional<Trial> Search::QualityUpscaledBase(const Config& layout, const Result*& base)
{
    const int owner = layout.Owners[Post];
    const int preferred = _preferredProviders.at(owner);
    const auto pixels = [](Size size) { return uint64_t(size.first) * size.second; };
    std::vector<std::pair<Size, Config>> modes;
    for (const auto& [mode, render] : _qualityModes)
    {
        const auto [device, provider, preset] = mode;
        if (device != owner || ReconstructionMode(provider, preset) != ImageMode::Upscaled) continue;
        auto config = layout;
        config.Provider = provider;
        config.Preset = preset;
        modes.emplace_back(render, config);
    }
    std::stable_sort(modes.begin(), modes.end(), [&](const auto& a, const auto& b) {
        return std::tuple{pixels(a.first), a.second.Provider == preferred, ImageRank(a.second.Preset)} >
            std::tuple{pixels(b.first), b.second.Provider == preferred, ImageRank(b.second.Preset)};
    });
    for (const auto& [render, config] : modes)
    {
        if (auto trial = QualityProbe(config, "measure Upscaled with Native layout and technique levels")) return trial;
        if (const auto* sample = QualityShort(config); sample && QualityPreserves(*sample, *ModeLeader(false)))
        {
            if (!base || Better(*sample, *base, false, true)) base = sample;
            if (GateFps(*base) >= Threshold[Quality]) break;
        }
    }
    return {};
}

bool Search::QualityMaximum(const Result& result) const
{
    if (!QualityComplete(result) || result.Fps < Threshold[Quality]) return false;
    for (size_t i = 0; i < result.Activity.size(); ++i)
        if (result.Activity[i] && PerformanceScale(i) && _values[i][result.Settings.Levels[i]] != _values[i][Epic])
            return false;
    return !result.Activity[ProbeQuality] || result.Settings.ProbeFrequency ==
        GDX12ReflectionSchedule::CanonicalFrequency(Frequency::Epic, result.Settings.Levels[ProbeQuality]);
}

std::optional<Trial> Search::QualityRaise(const Result*& base)
{
    while (base && GateFps(*base) >= Threshold[Quality])
    {
        const auto& anchor = *base;
        const auto raised = [&](Config config, size_t technique)
        {
            const auto level = anchor.Settings.Levels[technique];
            if (level == Off && !RemotePhase() && !Upscaled()) return config;
            for (int next = level + 1; next <= Epic; ++next)
            {
                if (level != Off && _values[technique][next] == _values[technique][level]) continue;
                config.Levels[technique] = Level(next);
                if (level == Off && technique == ProbeQuality)
                    config.ProbeFrequency = _minimum.ProbeFrequency;
                config = Canonical(std::move(config));
                return config.Owners == anchor.Settings.Owners && config.Sync == anchor.Settings.Sync ? config : anchor.Settings;
            }
            return config;
        };
        const auto probe = [&](const Config& config, std::string reason) -> std::optional<Trial>
        {
            auto trial = QualityProbe(config, std::move(reason), &anchor);
            if (trial) trial->Candidate = CandidateClass::RaiseQuality;
            return trial;
        };
        const auto passes = [&](const Result* sample) {
            return sample && GateFps(*sample) >= Threshold[Quality] && QualityPreserves(*sample, anchor);
        };
        const auto executor = [&](size_t technique)
        {
            if (technique == size_t(TechniqueId::DepthOfField) || technique == size_t(TechniqueId::MotionBlur))
                return anchor.Settings.Owners[Post];
            if (technique == ProbeQuality || technique == LocalShadowQuality)
            {
                const auto first = anchor.Settings.Owners.begin() + (technique == ProbeQuality ? FirstProbe : _firstLocalShadow);
                const auto last = technique == ProbeQuality ? first + anchor.Settings.Levels[ProbeQuality] :
                    anchor.Settings.Owners.end();
                if (first != last) return *std::min_element(first, last);
            }
            for (const auto [id, role] : TechniqueOwners)
                if (technique == id) return anchor.Settings.Owners[role];
            return -1;
        };
        std::vector<TechniqueId> techniques(std::begin(QualityTechniqueOrder), std::end(QualityTechniqueOrder));
        std::stable_sort(techniques.begin(), techniques.end(), [&](TechniqueId a, TechniqueId b) {
            const auto owners = [&](TechniqueId id) {
                return std::find(_adapters.begin(), _adapters.end(), executor(size_t(id)));
            };
            const int left = executor(size_t(a)), right = executor(size_t(b));
            if (left < 0 || right < 0) return left < 0 && right >= 0;
            return owners(a) < owners(b);
        });
        std::vector<std::pair<double, size_t>> upgrades;
        for (const auto technique : techniques)
        {
            const auto i = size_t(technique);
            auto config = raised(anchor.Settings, i);
            if (config == anchor.Settings) continue;
            if (auto trial = probe(config, "round: raise " + std::string(_techniques[i].Pass))) return trial;
            const auto* sample = QualityShort(config);
            if (sample && sample->Activity[i] && QualityPreserves(*sample, anchor))
                upgrades.emplace_back(1000. / sample->Fps - 1000. / anchor.Fps, i);
        }
        std::stable_sort(upgrades.begin(), upgrades.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
        auto combined = anchor.Settings;
        const Result* best = base;
        for (const auto& [cost, i] : upgrades)
        {
            const auto config = raised(combined, i);
            if (config == anchor.Settings || config == combined) continue;
            if (auto trial = probe(config, "round: combine the least costly measured upgrades")) return trial;
            if (const auto* sample = QualityShort(config); passes(sample) && sample->Activity[i])
            {
                combined = config;
                if (Better(*sample, *best, false, true)) best = sample;
            }
        }
        base = best;
        if (base != &anchor) continue;
        if (anchor.Activity[ProbeQuality])
            for (int cadence = int(anchor.Settings.ProbeFrequency) + 1; cadence <= int(Frequency::Epic); ++cadence)
            {
                auto config = anchor.Settings;
                config.ProbeFrequency = Frequency(cadence);
                config = Canonical(std::move(config));
                if (config == anchor.Settings) continue;
                if (auto trial = probe(config, "increase reflection probe update frequency")) return trial;
                if (const auto* sample = QualityShort(config); passes(sample) && Better(*sample, anchor, false, true))
                    base = sample;
                break;
            }
        if (base == &anchor) break;
    }
    return {};
}

std::optional<Trial> Search::QualityCompareProviders(const Result*& base, const Result*& comparisonAnchor,
    bool canProbe, bool brief)
{
    if (!base) return {};
    if (!comparisonAnchor) comparisonAnchor = base;
    const auto& anchor = *comparisonAnchor;
    const auto layout = anchor.Settings;
    const int owner = layout.Owners[Post];
    const auto preferred = _preferredProviders.find(owner);
    const auto pixels = [](Size size) { return uint64_t(size.first) * size.second; };
    std::vector<std::pair<Size, Config>> modes;
    for (const auto& [mode, render] : _qualityModes)
    {
        const auto [device, provider, preset] = mode;
        if (device != owner || ReconstructionMode(provider, preset) != layout.Mode()) continue;
        auto config = layout;
        config.Provider = provider;
        config.Preset = preset;
        if (!(config == layout)) modes.emplace_back(render, config);
    }
    std::sort(modes.begin(), modes.end(), [&](const auto& a, const auto& b) { return pixels(a.first) > pixels(b.first); });
    std::set<int> tried{layout.Provider};
    const Result* best = &anchor;
    for (const auto& [render, config] : modes)
    {
        if (brief && !tried.insert(config.Provider).second) continue;
        const bool thirdParty = Upscaled() && preferred != _preferredProviders.end() &&
            layout.Provider == preferred->second && config.Provider != preferred->second;
        const auto* sample = QualityShort(config);
        const bool measure = !Upscaled() || brief || pixels(render) >= pixels(anchor.Render) ||
            (preferred != _preferredProviders.end() && config.Provider == preferred->second);
        if (canProbe && measure)
            if (auto trial = QualityProbe(config, "compare reconstruction at the achieved technique levels", &anchor)) return trial;
        if (thirdParty && pixels(render) <= pixels(anchor.Render)) continue;
        if (sample && QualityPreserves(*sample, anchor) && QualityWins(*sample, *best))
            best = sample;
    }
    base = best;
    return {};
}

bool Search::QualityCurrentFrame(const Config& config) const
{
    for (size_t role = 0; role < config.Sync.size(); ++role)
        if (config.Owners[role] >= 0 && !_placements[role].Modes.empty() &&
            config.Sync[role] != _placements[role].Modes.front()) return false;
    return config.ProbeDelivery == 0;
}

void Search::SeedQualityTransfers(const Config& base)
{
    const auto& evidence = _qualityGpu2Transfers[Upscaled()];
    const auto gain = [&](size_t role, int sync) {
        const auto it = evidence.find({role, sync});
        return it == evidence.end() ? 0. : it->second;
    };
    const auto current = [&](size_t role) {
        const auto& modes = _placements[role].Modes;
        return modes.empty() ? -1 : modes.front();
    };
    std::vector<size_t> roles(_placements.size());
    std::iota(roles.begin(), roles.end(), 0);
    std::stable_sort(roles.begin(), roles.end(), [&](size_t a, size_t b) {
        return (gain(a, current(a)) < 0) < (gain(b, current(b)) < 0);
    });
    std::set<Config> seen, alternatives;
    const auto schedule = [&](Config config) {
        config.Sync.assign(config.Sync.size(), -1);
        config.ProbeDelivery = 0;
        config = Canonical(std::move(config));
        if (config.Levels != base.Levels || config.Owners == base.Owners || !UsesStagePeer(config) ||
            !seen.insert(config).second) return;
        const auto add = [&](Config candidate) {
            for (size_t role = 0; role < base.Owners.size(); ++role)
                if (candidate.Owners[role] >= 0 && candidate.Owners[role] != base.Owners[role] &&
                    !candidate.SingleRemoteSunCascade && gain(role, candidate.Sync[role]) < -.04) return;
            auto control = base;
            const auto owner = candidate.Owners[Post];
            if (owner != base.Owners[Post])
            {
                const int preferred = Upscaled() ? _preferredProviders.at(owner) : base.Provider;
                std::optional<std::tuple<bool, bool, uint64_t, bool>> best;
                for (const auto& [postMode, render] : _qualityModes)
                {
                    const auto [device, provider, preset] = postMode;
                    if (device != owner || ReconstructionMode(provider, preset) != base.Mode()) continue;
                    for (const auto& [controlMode, controlRender] : _qualityModes)
                    {
                        const auto [controlDevice, controlProvider, controlPreset] = controlMode;
                        if (controlDevice != base.Owners[Post] || controlRender != render ||
                            ReconstructionMode(controlProvider, controlPreset) != base.Mode()) continue;
                        const auto rank = std::tuple{render == _quality.Base->Render, provider == preferred,
                            uint64_t(render.first) * render.second, controlProvider == base.Provider};
                        if (best && rank <= *best) continue;
                        best = rank;
                        std::tie(candidate.Provider, candidate.Preset) = std::tie(provider, preset);
                        std::tie(control.Provider, control.Preset) = std::tie(controlProvider, controlPreset);
                    }
                }
                if (!best) return;
            }
            _quality.TransferControls.emplace(candidate, control);
            if (QualityCurrentFrame(candidate)) _quality.Current.push_back(std::move(candidate));
            else if (alternatives.insert(candidate).second) _quality.Alternative.push_back(std::move(candidate));
        };
        add(config);
        const auto addAlternatives = [&](const Config& layout) {
            for (size_t i = 0; i < layout.Owners.size(); ++i)
            {
                if (layout.Owners[i] < 0) continue;
                const auto& modes = _placements[i].Modes;
                for (size_t m = 1; m < modes.size(); ++m)
                {
                    auto alternate = layout;
                    alternate.Sync[i] = modes[m];
                    add(std::move(alternate));
                }
            }
            for (const int delivery : {1, 2})
            {
                auto alternate = layout;
                alternate.ProbeDelivery = delivery;
                alternate = Canonical(std::move(alternate));
                if (alternate.ProbeDelivery) add(std::move(alternate));
            }
        };
        addAlternatives(config);
        auto inherited = config;
        inherited.Sync = base.Sync;
        inherited.ProbeDelivery = base.ProbeDelivery;
        inherited = Canonical(std::move(inherited));
        if (!QualityCurrentFrame(inherited))
        {
            add(inherited);
            addAlternatives(inherited);
        }
    };
    for (const auto role : roles)
    {
        if (base.Owners[role] == _stagePeer) continue;
        auto config = base;
        config.Owners[role] = _stagePeer;
        if (role == AO) config.RemoteAOFilter = true;
        if (role == SunShadow) config.SingleRemoteSunCascade = false;
        if (base.Owners[role] < 0)
        {
            schedule(config);
            if (role == SunShadow && _sunNearCascades + 1 < _sunCascadeCount)
            {
                config.SingleRemoteSunCascade = true;
                schedule(config);
            }
        }
        else
            for (const auto replacement : roles)
                if (config.Owners[replacement] < 0)
                {
                    auto swapped = config;
                    swapped.Owners[replacement] = base.Owners[role];
                    if (replacement == AO) swapped.RemoteAOFilter = true;
                    schedule(std::move(swapped));
                }
    }
    for (const auto [first, second] : {std::pair{Post, HUD}, {size_t(6), size_t(7)}, {size_t(9), size_t(10)},
        {size_t(2), Transparency}})
        if (base.Owners[first] < 0 && base.Owners[second] < 0)
        {
            auto config = base;
            config.Owners[first] = config.Owners[second] = _stagePeer;
            schedule(std::move(config));
        }
    for (const auto [begin, end] : {std::pair{FirstProbe, FirstProbe + base.Levels[ProbeQuality]},
        {_firstLocalShadow, _placements.size()}})
    {
        if (end <= begin + 1) continue;
        auto config = base;
        for (size_t role = begin; role < end; ++role)
            if (config.Owners[role] < 0) config.Owners[role] = _stagePeer;
        schedule(std::move(config));
    }
}

std::vector<const Result*> Search::QualityTransfers(bool contenders) const
{
    const auto comparable = [](const Result& sample, const Result& control) {
        return sample.CommonEvidence.size() == control.CommonEvidence.size() &&
            std::equal(sample.CommonEvidence.begin(), sample.CommonEvidence.end(), control.CommonEvidence.begin(),
                [](const auto& a, const auto& b) { return a.Index == b.Index && a.Activity == b.Activity; });
    };
    std::vector<const Result*> candidates;
    for (const auto* queue : {&_quality.Current, &_quality.Alternative})
        for (const auto& settings : *queue)
        {
            const auto* control = QualityTransferControl(settings);
            const auto* sample = QualityShort(settings);
            if (!control || !sample || !sample->Remote || sample->Render != control->Render || sample->Activity != control->Activity ||
                !comparable(*sample, *control)) continue;
            if (!contenders || (sample->Fps > control->Fps * 1.04 && sample->Fps >= Threshold[Quality]))
                candidates.push_back(sample);
        }
    std::stable_sort(candidates.begin(), candidates.end(), [](const Result* a, const Result* b) {
        return std::pair{a->Fps, -a->P95} > std::pair{b->Fps, -b->P95};
    });
    return candidates;
}

const Result* Search::QualityTransferControl(const Config& candidate) const
{
    const auto& control = _quality.TransferControls.at(candidate);
    return control == _quality.Base->Settings ? _quality.Base : QualityShort(control);
}

std::optional<Trial> Search::NextQualityTrial(BistroBenchmarkData::RunJournal& journal, double remaining,
    double probeCost, double recheckCost, double fullCost)
{
    auto& state = _quality;
    const bool canProbe = remaining >= fullCost + probeCost;
    const auto* native = ModeLeader(false);
    const bool preserveNativeMaximum = Upscaled() && !RemotePhase() && QualityMaximum(*native);
    if (state.Finished) return {};
    if (!state.Seeded)
    {
        if (canProbe)
        {
            if (Upscaled())
            {
                if (auto trial = QualityUpscaledBase(native->Settings, state.Base)) return trial;
            }
            else if (RemotePhase())
            {
                const auto& incumbent = *state.Incumbent;
                if (auto trial = QualityProbe(incumbent.Settings, "remeasure Native anchor on common windows", &incumbent))
                    return trial;
                state.Base = QualityShort(incumbent.Settings, &incumbent);
            }
            else if (auto trial = QualityNativeBase(state.Base)) return trial;
        }
        if (RemotePhase() && state.Base) SeedQualityTransfers(state.Base->Settings);
        state.Seeded = true;
    }
    if (!state.Selected)
    {
        if (!RemotePhase() && state.Base)
        {
            auto& comparisonAnchor = state.ProviderAnchors[0];
            if (!comparisonAnchor && !preserveNativeMaximum && remaining >= fullCost + probeCost + 2 * recheckCost)
                if (auto trial = QualityRaise(state.Base)) return trial;
            const bool canCompare = canProbe && (preserveNativeMaximum || remaining >= fullCost + probeCost + recheckCost);
            if (auto trial = QualityCompareProviders(state.Base, comparisonAnchor, canCompare, preserveNativeMaximum)) return trial;
        }
        auto contenders = QualityTransfers(true);
        const double reserve = contenders.empty() ? 0. :
            std::min<size_t>(4, contenders.size()) * recheckCost + std::min<size_t>(2, contenders.size()) * probeCost;
        if (canProbe && remaining >= fullCost + probeCost + reserve)
        {
            const auto probeTransfer = [&](const Config& config, std::string source) -> std::optional<Trial> {
                if (_dispatched.count(config)) return {};
                const auto& settings = state.TransferControls.at(config);
                if (auto trial = QualityProbe(settings, "measure placement anchor at the same internal resolution", state.Base))
                    return trial;
                const auto* control = QualityTransferControl(config);
                return control ? QualityProbe(config, std::move(source), control) : std::nullopt;
            };
            for (const auto& config : state.Current)
                if (auto trial = probeTransfer(config, "compare CurrentFrame placement at the anchor quality"))
                    return trial;
            state.AlternativeOpened |= contenders.empty();
            if (state.AlternativeOpened)
                for (const auto& config : state.Alternative)
                    if (auto trial = probeTransfer(config, "compare alternative synchronization after CurrentFrame"))
                        return trial;
        }
        state.HadContender = !contenders.empty();
        if (RemotePhase())
        {
            const auto measured = QualityTransfers(false);
            if (_stagePeer == _adapters.front())
                for (const auto* sample : measured)
                {
                    const auto& control = *QualityTransferControl(sample->Settings);
                    if (sample->Settings.SingleRemoteSunCascade || sample->Settings.ProbeDelivery != control.Settings.ProbeDelivery) continue;
                    std::optional<size_t> transferred;
                    for (size_t role = 0; role < sample->Settings.Owners.size(); ++role)
                        if (sample->Settings.Owners[role] != control.Settings.Owners[role])
                        {
                            if (transferred) { transferred.reset(); break; }
                            transferred = role;
                        }
                    if (transferred)
                    {
                        const auto key = std::pair{*transferred, sample->Settings.Sync[*transferred]};
                        const double gain = sample->Fps / control.Fps - 1.;
                        auto [entry, inserted] = _qualityGpu2Transfers[Upscaled()].try_emplace(key, gain);
                        if (!inserted) entry->second = std::max(entry->second, gain);
                    }
                }
            if (contenders.empty() && !measured.empty())
            {
                contenders.push_back(measured.front());
                state.ReportOnly.insert(measured.front()->Id);
            }
        }
        else
            for (const auto& [settings, sample] : _short) contenders.push_back(&sample);
        if (!RemotePhase())
            std::stable_sort(contenders.begin(), contenders.end(),
                [&](const Result* a, const Result* b) { return Better(*a, *b, false, true); });
        const auto capacity = size_t(std::clamp(std::floor((remaining - fullCost) / recheckCost), 0., 4.));
        for (const auto* sample : contenders)
        {
            if (state.Finalists.size() == std::max<size_t>(capacity, 1)) break;
            if (std::none_of(state.Finalists.begin(), state.Finalists.end(), [&](const Result* other) {
                return sample->Settings.Owners == other->Settings.Owners &&
                    sample->Settings.SingleRemoteSunCascade == other->Settings.SingleRemoteSunCascade &&
                    (RemotePhase() || sample->Settings == other->Settings);
            }))
                state.Finalists.push_back(sample);
        }
        if (!RemotePhase() && state.Base)
        {
            const auto existing = std::find(state.Finalists.begin(), state.Finalists.end(), state.Base);
            if (existing == state.Finalists.end()) state.Finalists.back() = state.Base;
        }
        state.Selected = true;
        journal.Config("PlacementDecision", state.HadContender ? "select placement finalists by comparable FPS" :
            RemotePhase() ? "no placement met both the relative FPS gain and Quality minimum" : "select measured image finalists");
    }
    if (!state.Ranked)
    {
        if (!preserveNativeMaximum && remaining >= fullCost + recheckCost)
            for (const auto* source : state.Finalists)
            {
                if (state.ReportOnly.count(source->Id) || HasSupplementalPlacementWindows(WithExtraWindows(*source)) ||
                    !_recheckAttempts.insert(source->Id).second) continue;
                auto trial = Make(source->Settings, "remeasure finalist on additional route windows", false);
                trial.PlacementRecheck = trial.RequireLive = true;
                trial.SourceTrial = source->Id;
                trial.SourcePass = source->PassId;
                trial.ExpectedRender = source->Render;
                trial.ExpectedPresentOwner = source->PresentOwner;
                return trial;
            }
        const auto rank = [&](const Result* source) {
            const auto& rechecked = WithExtraWindows(*source);
            return HasSupplementalPlacementWindows(rechecked) ? PlacementSampleWithEightWindows(rechecked) : *source;
        };
        std::stable_sort(state.Finalists.begin(), state.Finalists.end(), [&](const Result* a, const Result* b) {
            if (state.ReportOnly.count(a->Id) != state.ReportOnly.count(b->Id)) return !state.ReportOnly.count(a->Id);
            const bool recheckedA = HasSupplementalPlacementWindows(WithExtraWindows(*a));
            const bool recheckedB = HasSupplementalPlacementWindows(WithExtraWindows(*b));
            if (recheckedA != recheckedB) return recheckedA;
            const auto left = rank(a), right = rank(b);
            return Better(left, right, false, true);
        });
        if (RemotePhase())
        {
            size_t branch = 0;
            for (const auto* sample : state.Finalists)
                if (!state.ReportOnly.count(sample->Id) && branch < state.Branches.size())
                    state.Branches[branch++] = sample;
            if (Upscaled() && state.Base && state.Base->Remote && branch < state.Branches.size())
                state.Branches[branch] = state.Base;
        }
        else state.Branches[0] = state.Base ? state.Base : (state.Finalists.empty() ? nullptr : state.Finalists.front());
        state.Ranked = true;
    }
    if (RemotePhase())
        for (size_t i = 0; i < state.Branches.size(); ++i)
        {
            const size_t branch = state.Branch++ % state.Branches.size();
            auto& base = state.Branches[branch];
            if (!base) continue;
            auto& comparisonAnchor = state.ProviderAnchors[branch];
            if (canProbe && !comparisonAnchor)
                if (auto trial = QualityRaise(base)) return trial;
            if (auto trial = QualityCompareProviders(base, comparisonAnchor, canProbe)) return trial;
        }
    if (remaining < fullCost) return {};
    std::vector<const Result*> routes;
    for (const auto* base : state.Branches)
        if (base) routes.push_back(base);
    routes.insert(routes.end(), state.Finalists.begin(), state.Finalists.end());
    if (!RemotePhase())
        for (const auto& [settings, sample] : _short) routes.push_back(&sample);
    const auto ranked = [&](const Result& source) {
        const auto& extended = WithExtraWindows(source);
        return HasSupplementalPlacementWindows(extended) ? PlacementSampleWithEightWindows(extended) : source;
    };
    const Result* best = nullptr;
    for (const auto* sample : routes)
    {
        if (FullRouteCovered(*sample) || (Upscaled() && !QualityPreserves(*sample, *native))) continue;
        if (best && state.ReportOnly.count(sample->Id) > state.ReportOnly.count(best->Id)) continue;
        if (!best || state.ReportOnly.count(sample->Id) < state.ReportOnly.count(best->Id) ||
            (HasSupplementalPlacementWindows(WithExtraWindows(*sample)) == HasSupplementalPlacementWindows(WithExtraWindows(*best)) ?
                QualityWins(ranked(*sample), ranked(*best)) : QualityWins(*sample, *best)))
            best = sample;
    }
    if (!best) return {};
    auto trial = Confirm(*best);
    if (state.ReportOnly.count(best->Id)) trial.Source = "confirm best non-qualifying Multi-GPU placement for report";
    return trial;
}

void Search::EndQualityPhase(BistroBenchmarkData::RunJournal& journal, const std::string& prefix)
{
    const Result* leader = _quality.Incumbent ? &*_quality.Incumbent : nullptr;
    const Result* confirmed = nullptr;
    const Result* transfer = nullptr;
    const char* criterion = nullptr;
    for (const auto& result : _confirmed)
    {
        if (std::find(_quality.Full.begin(), _quality.Full.end(), result.Id) == _quality.Full.end()) continue;
        if (!confirmed || QualityWins(result, *confirmed)) confirmed = &result;
        if (result.Remote && (!transfer || QualityWins(result, *transfer))) transfer = &result;
        if (_quality.EligibleFull.count(result.Id) && (!leader || QualityWins(result, *leader, &criterion)))
            leader = &result;
    }
    if (_quality.Incumbent)
    {
        const auto& incumbent = *_quality.Incumbent;
        journal.Config(prefix + ".AnchorTrial", std::to_string(incumbent.Id));
        if (transfer)
        {
            QualityWins(*transfer, incumbent, &criterion);
            journal.Config(prefix + ".RankingCriterion", criterion ? criterion : "same rank");
            journal.Config(prefix + ".BestTransfer.FpsGainPct",
                BistroBenchmarkData::RunJournal::Number(100 * (transfer->Fps / incumbent.Fps - 1)));
        }
        journal.Config(prefix + ".Selection", leader == &incumbent ? "previous full-route leader retained" : "new full-route leader");
    }
    ReportResult(journal, prefix + ".Leader.", leader);
    if (RemotePhase())
    {
        ReportTransfer(journal, prefix, transfer, true);
        journal.Config(prefix + ".ComparisonStatus", !_quality.Base ? "no measured common-window anchor" :
            !_quality.HadContender ? "no transfer reached 28 FPS and exceeded the anchor by more than 4%" :
            "at least one qualifying transfer measured on common windows");
    }
    journal.Config(prefix + ".FinalStatus", !confirmed ? "no new full route confirmed" :
        confirmed->Fps >= Threshold[Quality] ? "confirmed" : "full route below minimum FPS");
    if (leader) _stageLeaders[Upscaled()] = *leader;
}

const Result* Search::PerformanceMeasure(const Config& settings, bool reuseCalibration) const
{
    if (const auto* sample = QualityShort(settings)) return sample;
    if (reuseCalibration)
    {
        if (const auto* full = QualityFull(settings); full && !full->MixedOwners) return full;
        if (_calibration && _calibration->Settings == settings) return &*_calibration;
    }
    return nullptr;
}

Config Search::PerformanceHigh(Config settings) const
{
    const auto* measured = PerformanceMeasure(settings, true);
    for (size_t i = 0; i < settings.Levels.size(); ++i)
        if (settings.Levels[i] != Off && !_fixedQuality[i] && (_available[i] || (measured && measured->Activity[i])))
            settings.Levels[i] = High;
    return Canonical(std::move(settings));
}

void Search::WriteRemovalEvidence(const Result& base, BistroBenchmarkData::RunJournal& journal) const
{
    journal.TrialField(base.Id, "Removal.ImageMode", base.Settings.Upscaled() ? "upscaled provider " +
        std::to_string(base.Settings.Provider) + " preset " + std::to_string(base.Settings.Preset) : "Native");
    journal.TrialField(base.Id, "Removal.Output", std::to_string(base.Output.first) + "x" + std::to_string(base.Output.second));
    journal.TrialField(base.Id, "Removal.FPS", BistroBenchmarkData::RunJournal::Number(base.Fps));
    for (size_t i = 0; i < base.Activity.size(); ++i)
        if (base.Activity[i])
            journal.TrialField(base.Id, "Removal.ActiveTechnique", std::string(_techniques[i].Pass) + "=" +
                (_techniques[i].Quality ? std::to_string(QualityValue(i, base.Settings.Levels[i])) : "On"));
}

void Search::AdvancePerformance(BistroBenchmarkData::RunJournal& journal)
{
    auto& progress = _performance;
    const auto passes = [&](const Result* result) { return result && GateFps(*result) >= Threshold[Performance]; };
    const auto measure = [&](const Config& settings, const std::string& source)
    {
        if (!_short.count(settings) && !_failedProbes.count(settings)) Schedule(settings, source);
        return !_pending.empty();
    };
    const auto measureStep = [&](const Config& base, size_t step, const char* source)
    {
        const Result* best = nullptr;
        for (const auto& candidate : AtStep(base, step))
        {
            if (const auto* result = PerformanceMeasure(candidate, Upscaled()))
            {
                if (!best || Better(*result, *best, false, true)) best = result;
            }
            else measure(candidate, source);
        }
        return best;
    };
    const auto alternateAA = [&](const std::string& source, const Result& origin)
    {
        if (Upscaled()) return;
        const auto count = progress.Alternatives.size();
        for (const auto provider : NativeProviders)
            for (size_t i = 0; i < count; ++i)
            {
                auto candidate = progress.Alternatives[i];
                if (candidate.Provider == int(provider)) continue;
                candidate.Provider = int(provider);
                if (!SupportsImage(candidate)) continue;
                Schedule(candidate, source, false, origin.PassId, origin.Id);
                progress.Alternatives.push_back(std::move(candidate));
            }
    };
    const auto owner = _tuningImage ? _imageOwner : -1;
    if (!StepCount(owner)) return;
    while (_pending.empty())
    {
        auto next = progress.Anchor;
        switch (progress.Stage)
        {
        case PerformanceStage::Medium:
        {
            const auto* result = LocalNativePerformance() ? QualityShort(_medium) : nullptr;
            if (!result)
                result = measureStep(_tuningImage ? OnImageLayout(_medium) : _medium, 0, "measure Medium at the first image step");
            if (!_pending.empty()) return;
            if (passes(result))
            {
                progress.Anchor = result->Settings;
                progress.Stage = PerformanceStage::Raise;
            }
            else progress.Stage = PerformanceStage::Lower;
            break;
        }
        case PerformanceStage::Lower:
        {
            const auto* result = measureStep(_tuningImage ? OnImageLayout(_minimum) : _minimum, 0, "minimum internal size with all effects at minimum active levels");
            if (!_pending.empty()) return;
            if (!result) { progress.Stage = PerformanceStage::Done; break; }
            progress.Anchor = result->Settings;
            progress.Stage = passes(result) ? PerformanceStage::RecoverMedium : PerformanceStage::Remove;
            break;
        }
        case PerformanceStage::Remove:
        {
            const auto* measure = PerformanceMeasure(progress.Anchor, true);
            if (!measure) { progress.Stage = PerformanceStage::Done; break; }
            const auto& base = *measure;
            WriteRemovalEvidence(base, journal);
            progress.Alternatives.clear();
            for (size_t i = 0; i < base.Activity.size(); ++i)
                if (base.Activity[i] && (_techniques[i].Enable || _techniques[i].ScaledOff))
                {
                    next = progress.Anchor;
                    next.Levels[i] = Off;
                    next = Canonical(std::move(next));
                    progress.Alternatives.push_back(next);
                    Schedule(next, "remove " + std::string(_techniques[i].Pass) + " at lower anchor / trial " +
                        std::to_string(base.Id), false, base.PassId, base.Id);
                }
            progress.Stage = PerformanceStage::RemovalResults;
            break;
        }
        case PerformanceStage::RemovalResults:
        {
            const auto* base = PerformanceMeasure(progress.Anchor, true);
            const Result* best = nullptr;
            for (const auto& candidate : progress.Alternatives)
                if (const auto* result = PerformanceMeasure(candidate); base && result && (passes(result) || result->Fps > base->Fps) &&
                    (!best || Better(*result, *best, false, true))) best = result;
            if (!best) { progress.Stage = PerformanceStage::Done; break; }
            progress.Anchor = best->Settings;
            progress.Stage = passes(best) ? PerformanceStage::RecoverMedium : PerformanceStage::Remove;
            break;
        }
        case PerformanceStage::RecoverMedium:
        {
            const auto* base = PerformanceMeasure(progress.Anchor, true);
            if (!base) { progress.Stage = PerformanceStage::Done; break; }
            for (; progress.NextMediumTechnique < progress.Anchor.Levels.size(); ++progress.NextMediumTechnique)
            {
                const auto i = progress.NextMediumTechnique;
                if (!base->Activity[i] || !PerformanceScale(i) || progress.Anchor.Levels[i] != Low ||
                    _medium.Levels[i] != Medium || QualityValue(i, Low) == QualityValue(i, Medium)) continue;
                auto candidate = progress.Anchor;
                candidate.Levels[i] = Medium;
                candidate = Canonical(std::move(candidate));
                const auto* result = PerformanceMeasure(candidate);
                if (!result)
                {
                    if (!_failedProbes.count(candidate))
                        Schedule(candidate, "raise " + std::string(_techniques[i].Pass) + " from Low to Medium",
                            false, base->PassId, base->Id);
                    if (!_pending.empty()) return;
                    continue;
                }
                if (passes(result) && Better(*result, *base, false, true))
                {
                    progress.Anchor = result->Settings;
                    base = result;
                }
            }
            progress.AfterResolution = PerformanceStage::Improve;
            progress.Stage = PerformanceStage::Raise;
            break;
        }
        case PerformanceStage::Raise:
        {
            const size_t current = Step(next);
            if (current + 1 >= StepCount(owner))
            {
                progress.Quality = progress.Anchor;
                progress.Stage = progress.AfterResolution;
                break;
            }
            const size_t step = (std::min)(StepCount(owner) - 1, current + (StepCount(owner) - current) / 2);
            const auto* result = measureStep(next, step, "increase internal size with the same active levels");
            if (!_pending.empty()) return;
            if (passes(result)) progress.Anchor = result->Settings;
            else
            {
                progress.RefineStep = step - 1;
                progress.Stage = PerformanceStage::Refine;
            }
            break;
        }
        case PerformanceStage::Refine:
        {
            if (progress.RefineStep <= Step(next))
            {
                progress.Quality = progress.Anchor;
                progress.Stage = progress.AfterResolution;
                break;
            }
            const auto* result = measureStep(next, progress.RefineStep, "refine internal size after a missed target");
            if (!_pending.empty()) return;
            if (passes(result)) progress.Anchor = result->Settings;
            --progress.RefineStep;
            break;
        }
        case PerformanceStage::High:
        {
            const auto* result = measureStep(PerformanceHigh(progress.Anchor), Step(progress.Anchor), "raise all active techniques to High");
            if (!_pending.empty()) return;
            next = result ? result->Settings : progress.Anchor;
            progress.Quality = next;
            if (passes(result))
                progress.Stage = PerformanceStage::NeighborHigh;
            else
            {
                progress.Stage = result ? PerformanceStage::Reduce : PerformanceStage::NeighborHigh;
                if (progress.Stage == PerformanceStage::NeighborHigh) progress.Quality = progress.Anchor;
            }
            break;
        }
        case PerformanceStage::Reduce:
        {
            const auto* measure = PerformanceMeasure(progress.Quality, true);
            if (!measure) { progress.Stage = PerformanceStage::Done; break; }
            const auto& base = *measure;
            progress.Alternatives.clear();
            for (size_t i = 0; i < base.Activity.size(); ++i)
            {
                if (!PerformanceScale(i) || (!base.Activity[i] && !_available[i])) continue;
                const int level = base.Settings.Levels[i];
                for (int lower = level - 1; lower >= _minimum.Levels[i]; --lower)
                {
                    if (QualityValue(i, Level(lower)) < 0 ||
                        QualityValue(i, Level(lower)) == QualityValue(i, Level(level))) continue;
                    next = progress.Quality;
                    next.Levels[i] = Level(lower);
                    next = Canonical(std::move(next));
                    progress.Alternatives.push_back(next);
                    Schedule(next, "lower " + std::string(_techniques[i].Pass) + " / trial " +
                        std::to_string(base.Id));
                    if (!progress.DeepReduction) break;
                }
            }
            alternateAA("compare Native AA for quality reduction", base);
            progress.Stage = PerformanceStage::ReductionResults;
            break;
        }
        case PerformanceStage::ReductionResults:
        {
            const auto* measure = PerformanceMeasure(progress.Quality, true);
            if (!measure) { progress.Stage = PerformanceStage::Done; break; }
            const auto& base = *measure;
            const double deficit = (std::max)(0., 1000. / base.Fps - 1000. / Threshold[Performance]);
            const Result* best = nullptr;
            double bestSaving = 0;
            bool covered = false;
            for (const auto& candidate : progress.Alternatives)
                if (const auto* result = PerformanceMeasure(candidate))
                {
                    const auto gain = 1000. / base.Fps - 1000. / result->Fps;
                    journal.TrialField(result->Id, "QualityTrade.ComparedTrial", std::to_string(base.Id));
                    journal.TrialField(result->Id, "QualityTrade.DeficitMs", BistroBenchmarkData::RunJournal::Number(deficit));
                    journal.TrialField(result->Id, "QualityTrade.SavedMeanMs", BistroBenchmarkData::RunJournal::Number(gain));
                    if (gain <= 0) continue;
                    const bool covers = passes(result);
                    if (covers ? (!covered || Better(*result, *best, false, true)) :
                        (!covered && (!best || gain > bestSaving)))
                    {
                        best = result;
                        bestSaving = gain;
                        covered = covers;
                    }
                }
            if (!covered && !progress.DeepReduction)
            {
                progress.DeepReduction = true;
                progress.Stage = PerformanceStage::Reduce;
            }
            else if (best && !covered)
            {
                progress.Quality = best->Settings;
                progress.DeepReduction = false;
                progress.Stage = PerformanceStage::Reduce;
            }
            else
            {
                if (best) progress.Quality = best->Settings;
                else if (const auto* anchor = PerformanceMeasure(progress.Anchor, true);
                    passes(anchor) && anchor->Fps > base.Fps)
                    progress.Quality = progress.Anchor;
                progress.Stage = PerformanceStage::NeighborHigh;
            }
            break;
        }
        case PerformanceStage::NeighborHigh:
        {
            const auto* quality = PerformanceMeasure(progress.Quality, true);
            const size_t step = Step(progress.Quality);
            if (quality && step && step < StepCount(owner) && !HighMajority(progress.Quality, quality->Activity))
            {
                const auto* neighbor = measureStep(PerformanceHigh(progress.Anchor), step - 1,
                    "compare the adjacent smaller internal size with all active techniques at High");
                if (!_pending.empty()) return;
                if (passes(neighbor) && Better(*neighbor, *quality, false, true)) progress.Quality = neighbor->Settings;
            }
            progress.Stage = PerformanceStage::Improve;
            break;
        }
        case PerformanceStage::Improve:
            ImprovePerformance(progress.Quality);
            progress.Stage = PerformanceStage::ImprovementResults;
            break;
        case PerformanceStage::ImprovementResults:
        {
            const auto* best = PerformanceMeasure(progress.Quality, true);
            for (const auto& candidate : progress.Alternatives)
                if (const auto* result = PerformanceMeasure(candidate); passes(result) && best &&
                    Better(*result, *best, false, true))
                {
                    const auto* full = QualityFull(candidate, result);
                    if (!full || full->Fps >= Threshold[Performance]) best = result;
                }
            if (best && !(best->Settings == progress.Quality))
            {
                progress.Quality = best->Settings;
                progress.Stage = PerformanceStage::Improve;
            }
            else
            {
                if (passes(best)) ScheduleReflectionVariants(progress.Quality, "reflection options at the chosen internal size");
                progress.Stage = PerformanceStage::Done;
            }
            break;
        }
        case PerformanceStage::Done:
            return;
        }
    }
}

void Search::ImprovePerformance(const Config& settings)
{
    _performance.Alternatives.clear();
    const auto* measured = PerformanceMeasure(settings, true);
    if (!measured || GateFps(*measured) < Threshold[Performance]) return;
    // Recover lost quality before spending the remaining probes on Epic upgrades.
    for (const auto current : {Off, Low, Medium, High})
        for (size_t i = 0; i < settings.Levels.size(); ++i)
        {
            if (settings.Levels[i] != current ||
                (current == Off ? !_available[i] : !measured->Activity[i] || !PerformanceScale(i))) continue;
            auto next = settings;
            int level = current == Off ? int(_minimum.Levels[i]) : int(current) + 1;
            while (level <= Epic && current != Off && (QualityValue(i, Level(level)) < 0 ||
                QualityValue(i, Level(level)) == QualityValue(i, current))) ++level;
            if (level > Epic) continue;
            next.Levels[i] = Level(level);
            next = Canonical(std::move(next));
            _performance.Alternatives.push_back(next);
            Schedule(next, "raise " + std::string(_techniques[i].Pass) + " at the chosen internal size");
        }
}

Config Search::EffectiveSettings(Config config) const
{
    for (size_t i = 0; i < config.Levels.size(); ++i)
    {
        auto& level = config.Levels[i];
        if (level != Off && (_values[i][level] < 0 || _values[i][level] == _values[i][High])) level = High;
    }
    return config;
}

Config Search::Canonical(Config config) const
{
    config = EffectiveSettings(std::move(config));
    const auto unsupported = [&](int owner, TechniqueId technique) {
        const auto device = _support.Unsupported.find(owner);
        return device != _support.Unsupported.end() && device->second[size_t(technique)];
    };
    const auto blocked = [&](int first, int second) { return _support.UnsupportedSharedBuffers.count({first, second}); };
    const auto post = config.Owners[Post];
    if (post >= 0 && (blocked(-1, post) || blocked(post, -1) ||
        (config.Levels[size_t(TechniqueId::DepthOfField)] != Off && unsupported(post, TechniqueId::DepthOfField))))
        config.Owners[Post] = -1;
    for (size_t role = 0; role < config.Owners.size(); ++role)
    {
        auto& owner = config.Owners[role];
        if (owner < 0 || role == Post) continue;
        const bool usesReplica = role == Transparency || role == SunShadow || role >= FirstProbe;
        if ((usesReplica && _support.MissingSceneReplica.count(owner)) ||
            (role == HUD ? owner != config.Owners[Post] && blocked(owner, config.Owners[Post]) : blocked(-1, owner)))
            owner = -1;
    }
    if (config.Owners[AO] >= 0 && unsupported(config.Owners[AO], TechniqueId::AmbientOcclusion)) config.Owners[AO] = -1;
    if (config.Owners[CloudPicture] >= 0 &&
        (!_support.CanSampleCloudPicture || unsupported(config.Owners[CloudPicture], TechniqueId::CloudPicture)))
        config.Owners[CloudPicture] = -1;
    for (size_t i = 0; i < config.Levels.size(); ++i)
    {
        const auto technique = static_cast<TechniqueId>(i);
        const int device = technique == TechniqueId::CloudPicture ? config.Owners[CloudPicture] :
            technique == TechniqueId::DepthOfField ? config.Owners[Post] : -1;
        if (unsupported(device, technique)) config.Levels[i] = Off;
    }
    if (config.Levels[size_t(TechniqueId::Wind)] == Off || config.Owners[Wind] >= 0) config.LocalProjectedWind = false;
    for (const auto [technique, owner] : TechniqueOwners)
        if (config.Levels[technique] == Off) config.Owners[owner] = -1;
    if (config.Owners[SunShadow] < 0) config.SingleRemoteSunCascade = false;
    if (config.Owners[AO] >= 0)
    {
        auto settings = GetAmbientOcclusionSettings(QualityValue(AO, config.Levels[AO]));
        settings.Enabled = config.Levels[AO] != Off;
        if (!BistroRender::SceneAO::SupportsRemote(settings, _aoDepthNormals)) config.Owners[AO] = -1;
        if (settings.Implementation == 3) config.RemoteAOFilter = false;
    }
    if (config.Owners[AO] < 0) config.RemoteAOFilter = false;
    const auto probes = config.Levels[ProbeQuality];
    std::fill(config.Owners.begin() + FirstProbe + probes, config.Owners.begin() + _firstLocalShadow, -1);
    const auto remoteProbes = std::count_if(config.Owners.begin() + FirstProbe,
        config.Owners.begin() + _firstLocalShadow, [](int owner) { return owner >= 0; });
    config.ProbeFrequency = GDX12ReflectionSchedule::CanonicalFrequency(config.ProbeFrequency, probes);
    if (!probes) config.ProbeCapture = 0;
    if (!remoteProbes || config.ProbeFrequency <= Frequency::Low || (remoteProbes == 1 && config.ProbeDelivery == 1))
        config.ProbeDelivery = 0;
    if (config.Levels[LocalShadowQuality] == Off)
        std::fill(config.Owners.begin() + _firstLocalShadow, config.Owners.end(), -1);
    for (size_t i = 0; i < _placements.size(); ++i)
    {
        const auto& modes = _placements[i].Modes;
        if (config.Owners[i] < 0 || modes.empty()) config.Sync[i] = -1;
        else if (std::find(modes.begin(), modes.end(), config.Sync[i]) == modes.end()) config.Sync[i] = modes.front();
    }
    return config;
}

Config Search::WithMediumShadows(Config config)
{
    for (const auto shadow : {SunShadowQuality, LocalShadowQuality})
        if (config.Levels[shadow] == High) config.Levels[shadow] = Medium;
    return config;
}

bool Search::KeepsComposition(const Config& config) const
{
    for (size_t i = 0; i < _available.size(); ++i)
        if (_available[i] && config.Levels[i] == Off) return false;
    return true;
}

void Search::ObserveComposition(const Result& result)
{
    if (_profile == Quality && RemotePhase()) return;
    const auto primary = _support.Unsupported.find(-1);
    for (size_t i = 0; i < result.Settings.Levels.size(); ++i)
        if (result.Settings.Levels[i] == Off && (primary == _support.Unsupported.end() || !primary->second[i])) return;
    auto& available = _qualityAvailable[result.Settings.Upscaled()];
    for (size_t i = 0; i < _available.size(); ++i)
    {
        _available[i] |= result.Activity[i];
        available[i] |= result.Activity[i];
    }
}

std::optional<std::vector<ReferenceSeed>> Search::TakeReferenceUpdate()
{
    if (!std::exchange(_referencesChanged, false)) return {};
    std::vector<ReferenceSeed> references;
    const auto append = [&](const Result& result, bool selected)
    {
        if (!result.PassId) return;
        const auto& settings = result.Settings;
        references.push_back({selected, result.PassId, result.Id, settings.Provider, settings.Preset,
            result.Output, result.Render, result.Fps, result.P95, settings.ProbeFrequency, settings.ProbeCapture,
            settings.ProbeDelivery, settings.Levels, result.Activity, result.ShadowTexels, result.SectionShadowTexels,
            settings.LocalProjectedWind || _windAlgorithm == "1"});
    };
    const auto* winner = BestReference(false);
    if (const auto* upscaled = BestReference(true); upscaled && (!winner || Better(*upscaled, *winner))) winner = upscaled;
    if (winner)
    {
        auto seed = *winner;
        seed.Settings.Owners = _high.Owners;
        seed.Settings.Sync = _high.Sync;
        seed.Settings = Canonical(std::move(seed.Settings));
        append(seed, true);
    }
    for (const auto& result : _confirmed)
        if (!result.Remote) append(result, false);
    return references;
}

bool Search::SameImage(const Result& a, const Result& b)
{
    // Route totals cannot establish that the same lights received the same maps.
    if (a.Activity[LocalShadowQuality] || b.Activity[LocalShadowQuality] ||
        a.Settings.Levels[LocalShadowQuality] != Off || b.Settings.Levels[LocalShadowQuality] != Off)
        return false;
    return a.Output == b.Output && a.Render == b.Render && a.Settings.Provider == b.Settings.Provider &&
        a.Settings.Preset == b.Settings.Preset && a.Activity == b.Activity && a.Settings.Levels == b.Settings.Levels &&
        a.Settings.Owners[Wind] == b.Settings.Owners[Wind] && a.Settings.LocalProjectedWind == b.Settings.LocalProjectedWind &&
        a.Settings.ProbeFrequency == b.Settings.ProbeFrequency && a.Settings.ProbeCapture == b.Settings.ProbeCapture &&
        a.Settings.ProbeDelivery == b.Settings.ProbeDelivery && a.Settings.Sync == b.Settings.Sync;
}

const Result* Search::BestReference(bool upscaled) const
{
    return Best(upscaled, false);
}

Trial Search::Make(const Config& config, std::string source, bool full)
{
    assert(AllowsAutomaticReconstruction(config.Provider, config.Preset));
    Trial trial{++_nextId, config, std::move(source), full, full};
    if (_profile == Quality && _stageAnchor)
    {
        if (NativePlacementBase(config)) trial.ExpectedRender = BestReference(true)->Render;
        else if (config.Preset == _stageAnchor->Settings.Preset) trial.ExpectedRender = _stageAnchor->Render;
    }
    return trial;
}

void Search::Schedule(Config config, const std::string& source, bool priority, std::int64_t sourcePass, size_t sourceTrial,
    bool singleTransfer, bool postComparison)
{
    config = Canonical(std::move(config));
    InheritNativeHybrid(config, sourceTrial);
    if (RemotePhase() && !_tuningImage &&
        ((!AllPlacementPeers() && !NativePlacementBase(config) && !UsesStagePeer(config)) || !PreservesStageAssignments(config))) return;
    if (!ApplyLockedImage(config) || !SupportsImage(config) || !_scheduled.insert(config).second) return;
    auto trial = Make(config, source, false);
    trial.RequireLive = _tuningImage || RemotePhase();
    trial.PostComparison = postComparison;
    trial.SourceTrial = sourceTrial;
    trial.SourcePass = sourcePass;
    if (!config.SingleRemoteSunCascade) EstimateTransfers(trial);
    if (singleTransfer)
    {
        trial.Candidate = CandidateClass::Priority;
        auto& queue = _postTransfersPending && config.Owners[Post] != _transferAnchor->Settings.Owners[Post] ?
            _postTransfers : _singleTransfers;
        queue.push_back(std::move(trial));
    }
    else if (priority) _priority.push_back(std::move(trial));
    else _pending.push_back(std::move(trial));
}

void Search::ScheduleReflectionVariants(const Config& config, const std::string& source, bool priority)
{
    auto next = config;
    for (const auto quality : {Low, Medium, High, Epic})
    {
        if (config.Levels[SSRQuality] == Off) break;
        next.Levels[SSRQuality] = quality;
        Schedule(next, source, priority);
    }
    for (const auto quality : {Low, Medium, High, Epic})
    {
        if (config.Levels[ProbeQuality] == Off) break;
        next = config;
        next.Levels[ProbeQuality] = quality;
        Schedule(next, source, priority);
    }
    if (!config.Levels[ProbeQuality]) return;
    next = config;
    for (const auto frequency : {Frequency::Off, Frequency::Low, Frequency::Medium, Frequency::High, Frequency::Epic})
    {
        next.ProbeFrequency = frequency;
        Schedule(next, source, priority);
    }
    next = config;
    next.ProbeCapture = 1 - next.ProbeCapture;
    Schedule(next, source, priority);
}

void Search::ScheduleMeasured(Config config, std::string source, const Result& parent, CandidateClass kind)
{
    config = Canonical(std::move(config));
    InheritNativeHybrid(config, parent.Id);
    if (!ApplyLockedImage(config) || !SupportsImage(config) ||
        (!AllPlacementPeers() && !NativePlacementBase(config) && !UsesStagePeer(config)) ||
        _dispatched.count(config) || _short.count(config) || _failedProbes.count(config) ||
        !PreservesStageAssignments(config)) return;
    const double cost = MeanFrameMs(parent);
    const bool adjustment = kind == CandidateClass::RaiseQuality;
    if (adjustment && (config.Owners != parent.Settings.Owners || config.Sync != parent.Settings.Sync ||
        config == parent.Settings)) return;
    auto it = _proposals.find(config);
    if (it == _proposals.end())
    {
        if (_scheduled.count(config) && !adjustment) return;
        auto trial = Make(config, std::move(source), false);
        trial.RequireLive = RemotePhase();
        trial.Candidate = kind;
        trial.SourceTrial = parent.Id;
        trial.SourcePass = parent.PassId;
        EstimateTransfers(trial);
        _proposals.emplace(config, MeasuredProposal{cost, std::move(trial)});
    }
    else if (((kind == CandidateClass::Mixed || adjustment) && it->second.Probe.Candidate != CandidateClass::RaiseQuality) ||
        (it->second.Probe.Candidate == kind && (cost < it->second.ParentFrameMs || (adjustment && parent.Id == _qualityUpgradeParent))))
    {
        it->second.ParentFrameMs = cost;
        auto& trial = it->second.Probe;
        trial.Candidate = kind;
        trial.Source = std::move(source);
        trial.SourceTrial = parent.Id;
        trial.SourcePass = parent.PassId;
    }
    _scheduled.insert(std::move(config));
}

std::vector<size_t> Search::TransferredRoles(const Config& before, const Config& after, bool allowReassignment) const
{
    auto restored = after;
    std::vector<size_t> roles;
    for (size_t i = 0; i < after.Owners.size(); ++i)
    {
        if (before.Owners[i] == after.Owners[i]) continue;
        if ((!allowReassignment && before.Owners[i] >= 0) || after.Owners[i] < 0 ||
            !StageHasPeer(after.Owners[i]) ||
            (!roles.empty() && after.Owners[i] != after.Owners[roles.front()]) ||
            (i == Wind && _windAlgorithm != "1")) return {};
        roles.push_back(i);
        restored.Owners[i] = before.Owners[i];
        restored.Sync[i] = before.Sync[i];
        if (i == AO) restored.RemoteAOFilter = before.RemoteAOFilter;
    }
    if (!(restored == before)) return {};
    return roles;
}

namespace
{
Config SingleTransferKey(Config config, size_t role)
{
    // Preserve the image path and the transferred workload when combining it with unrelated placements.
    for (size_t i = 0; i < config.Owners.size(); ++i)
        if (i != role && i != Post)
        {
            config.Owners[i] = -1;
            config.Sync[i] = 0;
        }
    if (role != AO) config.RemoteAOFilter = false;
    return config;
}
}

bool Search::SkipSlowerTransfer(const Trial& trial, BistroBenchmarkData::RunJournal& journal) const
{
    if (_profile != Performance || !RemotePhase() || _rankedSingleTransfers.empty()) return false;
    const auto& config = trial.Settings;
    for (size_t role = 0; role < config.Owners.size(); ++role)
    {
        const auto peer = config.Owners[role];
        if (peer < 0 || peer == _transferAnchor->Settings.Owners[role]) continue;
        const auto rank = std::find(_adapters.begin(), _adapters.end(), peer);
        if (rank == _adapters.begin() || rank == _adapters.end()) continue;
        auto key = std::pair{role, SingleTransferKey(config, role)};
        const auto local = _rankedSingleTransfers.find(key);
        if (local != _rankedSingleTransfers.end() && !local->second) continue;
        for (auto higher = _adapters.begin(); higher != rank; ++higher)
        {
            key.second.Owners[role] = *higher;
            const auto prior = _rankedSingleTransfers.find(key);
            if (prior == _rankedSingleTransfers.end() || !prior->second) continue;
            const auto reason = "skipped: " + _placements[role].Owner + " gained no FPS on higher-ranked GPU " +
                std::to_string(*higher) + " in single-transfer trial " + std::to_string(prior->second);
            journal.TrialField(trial.Id, "Status", reason);
            journal.TrialField(trial.Id, "TransferBudget.Outcome", reason);
            return true;
        }
    }
    return false;
}

bool Search::ShadowTransfersAllowed(const Config& config) const
{
    if (!RemotePhase()) return true;
    const auto allowed = [this](int owner) {
        const auto probe = _singleSunCascadePassed.find(owner);
        return owner < 0 || (probe != _singleSunCascadePassed.end() && probe->second);
    };
    return allowed(config.Owners[SunShadow]) &&
        std::all_of(config.Owners.begin() + _firstLocalShadow, config.Owners.end(), allowed);
}

void Search::RecordSingleSunCascade(const Trial& trial, const Result& result, BistroBenchmarkData::RunJournal& journal,
    TrialFailure rejection)
{
    const auto* control = MatchingControl(*_stageAnchor);
    const bool comparable = control && HasMeasuredPlacementWindows(*control) && HasMeasuredPlacementWindows(result) &&
        result.Settings == trial.Settings && result.Output == control->Output && result.Render == control->Render &&
        result.PresentOwner == control->PresentOwner && ComparablePlacementWindows(result, *control, false);
    const bool faster = comparable && std::get<0>(PlacementWindowRank(result, *control));
    const bool passed = faster && (_profile == Performance || GateFps(result) >= Threshold[Quality]);
    const auto peer = trial.Settings.Owners[SunShadow];
    _singleSunCascadePassed.emplace(peer, passed);
    const std::string reason = passed ? "passed" :
        rejection != TrialFailure::None ? ReasonText(rejection) :
        !comparable ? "no comparable measurement with consumed remote shadows" :
        !faster ? "no FPS gain over the common-window control" : "below the Quality minimum FPS";
    journal.TrialField(trial.Id, "SingleSunCascade", reason);
    journal.Config("PlacementDecision", "GPU " + std::to_string(peer) + " single sun cascade / trial " +
        std::to_string(trial.Id) + " / " + reason + (passed ? "" : " / skip further shadow transfers on this adapter"));
}

const Search::TransferObservation* Search::LosingSingleTransfer(const Config& candidate) const
{
    const auto& anchor = *_transferAnchor;
    for (auto it = _transfers.rbegin(); it != _transfers.rend(); ++it)
    {
        const auto& previous = *it;
        if (previous.Roles.size() != 1 ||
            previous.MovedFrameMs <= previous.ControlFrameMs * 1.04 || !(previous.Control == anchor.Settings)) continue;
        const auto role = previous.Roles.front();
        if (candidate.Owners[role] != previous.Peer) continue;
        auto single = candidate;
        for (size_t other = 0; other < single.Owners.size(); ++other)
            if (other != role && single.Owners[other] != anchor.Settings.Owners[other])
            {
                single.Owners[other] = anchor.Settings.Owners[other];
                single.Sync[other] = anchor.Settings.Sync[other];
                if (other == AO) single.RemoteAOFilter = anchor.Settings.RemoteAOFilter;
            }
        if (!(single == candidate) && single == previous.Moved) return &previous;
    }
    return nullptr;
}

bool Search::ReportPlacementDeferral(const Trial& trial, BistroBenchmarkData::RunJournal& journal) const
{
    if (!_stageAnchor) return false;
    const auto* loss = LosingSingleTransfer(trial.Settings);
    if (!loss) return false;
    journal.TrialField(trial.Id, "PlacementPriority", "deferred after single transfer trial " +
        std::to_string(loss->Trial) + " lost vs common-window control trial " +
        std::to_string(loss->ControlTrial) + " / placement anchor trial " + std::to_string(_transferAnchor->Id));
    return true;
}

size_t Search::PromoteWinningTransfer(size_t role, const Result& result, BistroBenchmarkData::RunJournal& journal)
{
    const Result* best = nullptr;
    const auto consider = [&](const Result& sample) {
        if (!sample.Valid || sample.Reused || sample.MixedOwners || !sample.PassId || sample.Output != _stageAnchor->Output ||
            sample.Settings.Upscaled() != Upscaled() ||
            (&sample != &*_stageAnchor && !EligiblePlacement(sample))) return;
        const bool hybrid = _nativeHybridFamily.count(sample.Settings) &&
            !(_nativeHybrid->SharedProbe && sample.Settings == _nativeHybrid->Settings);
        const auto& activity = hybrid ? _nativeHybrid->Activity : _stageAnchor->Activity;
        if (!std::equal(activity.begin(), activity.end(), sample.Activity.begin(),
            [](bool required, bool active) { return !required || active; })) return;
        if (!best || Better(sample, *best, false, true)) best = &sample;
    };
    consider(*_stageAnchor);
    for (const auto& full : _confirmed) consider(full);
    for (const auto& [settings, sample] : _short)
        if (sample.CommonPlacementsConsumed && sample.CommonWindowFrameMs.size() == CommonPlacementWindowCount && !FullRouteCovered(sample))
            consider(sample);

    const auto owner = result.Settings.Owners[role];
    if (!best || !CanAddWorkOn(owner)) return 0;
    auto config = best->Settings;
    config.Owners[role] = owner;
    config.Sync[role] = result.Settings.Sync[role];
    if (role == AO) config.RemoteAOFilter = result.Settings.RemoteAOFilter;
    if (config == best->Settings) return best->Id;
    const int present = role == Post ? owner : best->PresentOwner;
    auto source = "repeat winning transfer of " + _placements[role].Owner + " on current best preset / trial " +
        std::to_string(best->Id) + " using transfer trial " + std::to_string(result.Id);
    return PrioritizeWinningTransfer(std::move(config), *best, result.Id, present, std::move(source), journal);
}

size_t Search::PrioritizeWinningTransfer(Config config, const Result& base, size_t proof, int present, std::string source,
    BistroBenchmarkData::RunJournal& journal, bool paired, bool queuedOnly)
{
    if (!ShadowTransfersAllowed(config) || !(Canonical(config) == config)) return 0;
    const auto measured = [&](const Result& sample) {
        return sample.Valid && !sample.Reused && sample.Settings == config && sample.Output == base.Output &&
            sample.Render == base.Render && sample.PresentOwner == present && sample.Activity == base.Activity;
    };
    const auto [first, last] = _short.equal_range(config);
    const auto alreadyShort = std::find_if(first, last, [&](const auto& entry) {
        const auto& sample = entry.second;
        return measured(sample) && MeasuredWinningTransferRoute(sample, base);
    });
    if (alreadyShort != last) return alreadyShort->second.Id;
    if (!queuedOnly)
    {
        const auto alreadyFull = std::find_if(_confirmed.begin(), _confirmed.end(), measured);
        if (alreadyFull != _confirmed.end()) return alreadyFull->Id;
    }
    if (_failedProbes.count(config)) return 0;

    const bool fromHybrid = _nativeHybrid && _nativeHybrid->Measured && _nativeHybridFamily.count(base.Settings);
    const bool preservesOwners = fromHybrid ? RetainsAssignedOwners(_transferAnchor->Settings, config) : PreservesStageAssignments(config);
    if (!preservesOwners || !SupportsImage(config, fromHybrid ? &_nativeHybrid->Settings : nullptr)) return 0;

    const auto compatible = [&](const Trial& trial) {
        return trial.Settings == config && (!trial.ExpectedRender.first || trial.ExpectedRender == base.Render) &&
            (!trial.ExpectedPresentOwner || *trial.ExpectedPresentOwner == present);
    };
    const Trial* queued = nullptr;
    auto candidate = CandidateClass::MeasuredRefinement;
    const auto find = [&](const Trial& trial, CandidateClass defaultClass) {
        if (compatible(trial) && (!queued || trial.Id < queued->Id))
        {
            queued = &trial;
            candidate = trial.Candidate == CandidateClass::Default ? defaultClass : trial.Candidate;
        }
    };
    for (const auto* queue : {&_singleTransfers, &_priority, &_pending, &_deferredTransfers})
        for (const auto& trial : *queue) find(trial, queue == &_priority ? CandidateClass::Priority : CandidateClass::Scheduled);
    if (const auto proposal = _proposals.find(config); proposal != _proposals.end()) find(proposal->second.Probe, CandidateClass::MeasuredRefinement);
    if (_winningTransferProbe) find(*_winningTransferProbe, CandidateClass::MeasuredRefinement);
    if (!queued && queuedOnly) return 0;
    auto probe = queued ? *queued : Make(config, source, false);
    probe.Candidate = candidate;
    probe.RequireLive = true;
    probe.Source = source;
    probe.SourceTrial = base.Id;
    probe.SourcePass = base.PassId;
    probe.WinningTransferSource = proof;
    probe.PairedTransfer = paired;
    probe.ExpectedRender = base.Render;
    probe.ExpectedPresentOwner = present;
    if (!probe.HasTransferEstimate) EstimateTransfers(probe);
    if (SkipSaturatedTransfer(probe, journal)) return 0;
    if (fromHybrid)
    {
        _nativeHybridFamily.insert(config);
        _nativeHybridTransferPresent.try_emplace(config, present);
    }
    journal.TrialField(probe.Id, "Source", probe.Source);
    journal.TrialField(probe.Id, "SourceTrial", std::to_string(base.Id));
    journal.TrialField(probe.Id, "WinningTransferSource", std::to_string(proof));
    _scheduled.insert(config);
    _winningTransferProbe = std::move(probe);
    return _winningTransferProbe->Id;
}

void Search::ContinuePairedTransfer(size_t trialId, BistroBenchmarkData::RunJournal& journal)
{
    if (!_pairedTransfer) return;
    auto& pair = *_pairedTransfer;
    if (trialId != pair.FirstProbe && trialId != pair.SecondProbe && (trialId != pair.First || !MeasuredPlacement(pair.FirstProbe))) return;
    const auto* control = PlacementSample(pair.Control);
    const auto* firstProof = PlacementSample(pair.First);
    const auto* first = PairedTransferBase(pair.FirstProbe, pair.First);
    if (!control || !firstProof || !first)
    {
        _pairedTransfer.reset();
        return;
    }
    const auto role = pair.Role;
    if (!pair.SecondProbe)
    {
        for (const int peer : _adapters)
        {
            if (peer == firstProof->Settings.Owners[role] || !CanAddWorkOn(peer)) continue;
            auto settings = firstProof->Settings;
            settings.Owners[role] = peer;
            const auto present = role == Post ? peer : control->PresentOwner;
            const auto source = "measure the second GPU on the same single-transfer control / trial " + std::to_string(control->Id) +
                " after measuring the first GPU / trial " + std::to_string(first->Id);
            pair.SecondProbe = PrioritizeWinningTransfer(std::move(settings), *control, first->Id, present, source, journal, true, true);
            if (pair.SecondProbe) break;
        }
        if (pair.SecondProbe && !PlacementSample(pair.SecondProbe)) return;
    }

    const auto* second = pair.SecondProbe ? PlacementSample(pair.SecondProbe) : nullptr;
    if (second && MeasuredWinningTransferRoute(*second, *control) && ComparablePlacementWindows(*second, *control, false) &&
        PlacementWindowScore(*second, *control) == int(CommonPlacementWindowCount))
        CompareWinningPeers(role, *first, *second, journal);
    _pairedTransfer.reset();
}

const Result* Search::PairedTransferBase(size_t elevated, size_t original) const
{
    if (elevated)
        if (const auto* first = MeasuredPlacement(elevated))
        {
            if (HasMeasuredPlacementWindows(*first)) return first;
            if (first->CommonWindowFrameMs.empty() && first->Valid && !first->Reused && !first->MixedOwners && first->PassId)
            {
                if (const auto* control = MatchingControl(*first)) return control;
                return first;
            }
        }
    return PlacementSample(original);
}

void Search::CompareWinningPeers(size_t role, const Result& first, const Result& second, BistroBenchmarkData::RunJournal& journal)
{
    const int owner = second.Settings.Owners[role];
    if (first.Settings.Owners[role] == owner || !CanAddWorkOn(owner)) return;
    auto settings = first.Settings;
    settings.Owners[role] = owner;
    const auto present = role == Post ? owner : first.PresentOwner;
    const auto source = "compare both winning GPUs on the same measured preset / trial " + std::to_string(first.Id) +
        " using single-transfer trial " + std::to_string(second.Id);
    PrioritizeWinningTransfer(std::move(settings), first, first.Id, present, source, journal, true);
}

const Trial* Search::PendingWinningTransferProbe(bool extraOnly) const
{
    if (!_winningTransferProbe || _stageFinalIssued) return nullptr;
    const auto& trial = *_winningTransferProbe;
    if (_postTransfersPending && trial.Settings.Owners[Post] != _transferAnchor->Settings.Owners[Post]) return nullptr;
    if (_failedProbes.count(trial.Settings) || !PreservesStageAssignments(trial.Settings) || !SupportsImage(trial.Settings)) return nullptr;
    const auto* base = MeasuredPlacement(trial.SourceTrial);
    if (!base) return nullptr;
    const auto [first, last] = _short.equal_range(trial.Settings);
    if (std::any_of(first, last, [&](const auto& entry) {
        const auto& result = entry.second;
        return MeasuredWinningTransferRoute(result, *base) && result.Render == trial.ExpectedRender &&
            result.PresentOwner == trial.ExpectedPresentOwner;
    })) return nullptr;
    if ((extraOnly || _extraPlacement) && (!CanContinueWithExtra(trial.Settings) ||
        trial.ExpectedPresentOwner != ExtraPresentOwner(trial.Settings))) return nullptr;
    return &trial;
}

std::optional<Trial> Search::NextWinningTransferProbe()
{
    if (!PendingWinningTransferProbe()) return {};
    auto trial = std::exchange(_winningTransferProbe, {});
    const auto sameProbe = [&](const Trial& queued) { return queued.Id == trial->Id ||
        (queued.Settings == trial->Settings && (!queued.ExpectedRender.first || queued.ExpectedRender == trial->ExpectedRender) &&
            (!queued.ExpectedPresentOwner || queued.ExpectedPresentOwner == trial->ExpectedPresentOwner)); };
    for (auto* queue : {&_singleTransfers, &_priority, &_pending, &_deferredTransfers})
        queue->erase(std::remove_if(queue->begin(), queue->end(), sameProbe), queue->end());
    if (const auto proposal = _proposals.find(trial->Settings); proposal != _proposals.end() && sameProbe(proposal->second.Probe))
        _proposals.erase(proposal);
    _dispatched.insert(trial->Settings);
    ++_otherStageProbes;
    return trial;
}

void Search::ComparePlacement(const Trial& trial, const Result& result, BistroBenchmarkData::RunJournal& journal)
{
    if (trial.Settings.Owners != result.Settings.Owners)
        journal.TrialField(trial.Id, "EffectiveLayout", "credited to measured owners");
    if (result.MixedOwners || !result.Remote || !result.CommonPlacementsConsumed) return;
    const auto& config = result.Settings;
    const auto matchedRoles = [&](const Result& sample, bool allowReassignment) -> std::vector<size_t>
    {
        if (sample.Id == result.Id || sample.Reused || sample.MixedOwners || !sample.CommonPlacementsConsumed ||
            result.Activity != sample.Activity || result.Render != sample.Render || result.Output != sample.Output) return {};
        if (result.PresentOwner != sample.PresentOwner && config.Owners[Post] == sample.Settings.Owners[Post]) return {};
        auto roles = TransferredRoles(sample.Settings, config, allowReassignment);
        if (roles.empty() || sample.CommonWindowFrameMs.size() != result.CommonWindowFrameMs.size() ||
            !ComparablePlacementWindows(result, sample, false)) return {};
        return roles;
    };
    const auto recordRankedTransfer = [&](const Result& sample, const std::vector<size_t>& roles) {
        if (_profile != Performance || roles.size() != 1 || !HasMeasuredPlacementWindows(result) ||
            !HasMeasuredPlacementWindows(sample)) return;
        const auto role = roles.front();
        if (sample.Settings.Owners[role] >= 0 || std::none_of(result.CommonEvidence.begin(), result.CommonEvidence.end(),
            [role](const auto& window) { return role < window.Roles.size() &&
                window.Roles[role].Active && window.Roles[role].ConsumedRemote; })) return;
        // A gain on any matching layout keeps lower-ranked adapters eligible.
        const auto key = std::pair{role, SingleTransferKey(config, role)};
        const auto it = _rankedSingleTransfers.try_emplace(key, result.Id).first;
        if (result.Fps > sample.Fps &&
            (!IndependentWaterTransferLosses(config, sample.Settings) || PlacementWindowScore(result, sample) > 0))
            it->second = 0;
    };
    const auto* control = MatchingControl(*_stageAnchor);
    if (_profile == Performance)
        if (const auto* parent = PlacementSample(trial.SourceTrial); parent && parent != control)
            recordRankedTransfer(*parent, matchedRoles(*parent, false));
    if (!control)
    {
        journal.TrialField(trial.Id, "PlacementComparison", "incomplete: no comparable common-window control");
        return;
    }
    const auto compare = [&](const Result& sample, bool allowReassignment = false)
    {
        auto roles = matchedRoles(sample, allowReassignment);
        if (roles.empty()) return false;
        recordRankedTransfer(sample, roles);
        const auto peer = config.Owners[roles.front()];
        std::string work;
        for (const auto role : roles)
        {
            if (!work.empty()) work += " + ";
            work += _placements[role].Owner;
        }
        const auto controlMs = MeanFrameMs(sample), movedMs = MeanFrameMs(result);
        const auto faster = WonWindows(result.CommonWindowFrameMs, sample.CommonWindowFrameMs);
        const auto waterLosses = IndependentWaterTransferLosses(config, sample.Settings);
        using Journal = BistroBenchmarkData::RunJournal;
        journal.TrialField(trial.Id, "MatchedTransfer", work + " @ GPU " + std::to_string(peer) +
            " / common windows vs trial " + std::to_string(sample.Id) + " / mean frame savings ms " +
            Journal::Number(controlMs - movedMs) + " / faster in " + std::to_string(faster) + " of " +
            std::to_string(sample.CommonWindowFrameMs.size()) + " windows" +
            (waterLosses ? " / " + std::to_string(waterLosses) + " additional losses for Independent water" : ""));
        if (!sample.Reused && !result.Reused)
        {
            const bool wonAll = roles.size() == 1 && !waterLosses && faster == CommonPlacementWindowCount &&
                sample.CommonWindowFrameMs.size() == CommonPlacementWindowCount;
            size_t promoted = 0;
            const bool advancesPair = _pairedTransfer &&
                (trial.Id == _pairedTransfer->FirstProbe || trial.Id == _pairedTransfer->SecondProbe);
            if (_profile == Quality && !advancesPair && !trial.PairedTransfer && wonAll)
            {
                if (_pairedTransfer)
                {
                    // A distinct live win reached the scheduler while the previous pair was waiting for budget.
                    if (_winningTransferProbe && (_winningTransferProbe->Id == _pairedTransfer->FirstProbe ||
                        _winningTransferProbe->Id == _pairedTransfer->SecondProbe)) _winningTransferProbe.reset();
                    _pairedTransfer.reset();
                }
                const auto role = roles.front();
                const auto matchedPeer = std::find_if(_transfers.rbegin(), _transfers.rend(), [&](const TransferObservation& prior) {
                    if (!prior.WonAllCommonWindows || prior.ControlTrial != sample.Id || prior.Roles.front() != role || prior.Peer == peer)
                        return false;
                    auto sameTransfer = prior.Moved;
                    sameTransfer.Owners[role] = peer;
                    return sameTransfer == config;
                });
                if (matchedPeer != _transfers.rend())
                {
                    if (const auto* first = PairedTransferBase(matchedPeer->ElevatedTrial, matchedPeer->Trial))
                        CompareWinningPeers(role, *first, result, journal);
                }
                else
                {
                    promoted = PromoteWinningTransfer(role, result, journal);
                    if (!trial.WinningTransferSource && std::any_of(_adapters.begin(), _adapters.end(),
                        [&](int other) { return other != peer && CanAddWorkOn(other); }))
                    {
                        const auto firstProbe = promoted ? promoted : result.Id;
                        _pairedTransfer = PairedTransfer{role, sample.Id, result.Id, firstProbe};
                    }
                }
            }
            _transfers.push_back({std::move(roles), sample.Settings, config, peer,
                result.Id, sample.Id, controlMs, movedMs, wonAll, promoted});
        }
        return true;
    };
    if (trial.WinningTransferSource)
        if (const auto* base = MeasuredPlacement(trial.SourceTrial))
        {
            const auto* paired = base->CommonWindowFrameMs.empty() ? MatchingControl(*base) : base;
            if (paired && compare(*paired, true)) return;
        }
    if (compare(*control) || compare(*_transferAnchor)) return;
    for (const auto& [settings, sample] : _short)
        if (compare(sample)) return;
    journal.TrialField(trial.Id, "PlacementComparison", "separate measured preset; no matched transfer control");
}

void Search::CombinePlacements(const Result& result)
{
    const auto& base = _transferAnchor->Settings;
    const auto transfers = [&](const Result& sample)
    {
        if (!sample.CommonPlacementsConsumed || sample.MixedOwners) return std::vector<size_t>{};
        return TransferredRoles(base, sample.Settings);
    };
    const auto own = transfers(result);
    if (own.empty()) return;
    for (const auto& [requested, sample] : _short)
    {
        if (sample.Id == result.Id || result.Render != sample.Render || result.Activity != sample.Activity) continue;
        const auto other = transfers(sample);
        if (other.empty() || std::find_first_of(other.begin(), other.end(), own.begin(), own.end()) != other.end()) continue;
        auto combined = result.Settings;
        for (const auto role : other)
        {
            combined.Owners[role] = sample.Settings.Owners[role];
            combined.Sync[role] = sample.Settings.Sync[role];
        }
        combined.RemoteAOFilter |= sample.Settings.RemoteAOFilter;
        const auto& parent = result.Fps >= sample.Fps ? result : sample;
        ScheduleMeasured(std::move(combined), "combine placements / trials " +
            std::to_string(sample.Id) + " and " + std::to_string(result.Id), parent, CandidateClass::Mixed);
    }
}

void Search::ExpandPolicies(size_t trialId, const Result& result)
{
    const auto& config = result.Settings;
    auto next = config;
    const auto source = " / trial " + std::to_string(trialId);
    for (size_t i = 0; i < _placements.size(); ++i)
    {
        if (config.Owners[i] < 0 || (!AllPlacementPeers() && config.Owners[i] != _stagePeer)) continue;
        const bool prioritizePolicyProbe = std::any_of(_transfers.begin(), _transfers.end(), [&](const auto& transfer) {
            return transfer.Trial == result.Id && transfer.MovedFrameMs > transfer.ControlFrameMs &&
                std::find(transfer.Roles.begin(), transfer.Roles.end(), i) != transfer.Roles.end();
        });
        for (const auto mode : _placements[i].Modes)
        {
            next = config;
            next.Sync[i] = mode;
            Schedule(next, "publication policy for " + _placements[i].Owner + source, prioritizePolicyProbe, result.PassId, result.Id);
        }
    }
    if (config.ProbeFrequency > Frequency::Low)
        for (const auto mode : {0, 1, 2})
        {
            next = config;
            next.ProbeDelivery = mode;
            Schedule(next, "reflection transfer policy" + source, false, result.PassId, result.Id);
        }
}

bool Search::WinsAtAnchorQuality(const Result& result) const
{
    const auto* control = MatchingControl(*_stageAnchor);
    if (_nativeHybrid && _nativeHybrid->Measured && _nativeHybridFamily.count(result.Settings))
        if (const auto* source = TransferControl(result); source && _nativeHybridFamily.count(source->Settings)) control = source;
    if (!control || result.Output != control->Output || result.Render != control->Render ||
        result.CommonWindowFrameMs.size() != control->CommonWindowFrameMs.size()) return false;
    auto reference = control->Settings;
    reference.Owners = result.Settings.Owners;
    reference.Sync = result.Settings.Sync;
    reference.RemoteAOFilter = result.Settings.RemoteAOFilter;
    return reference == result.Settings && ComparablePlacementWindows(result, *control, false) &&
        std::get<0>(PlacementWindowRank(result, *control));
}

void Search::ImprovePlacementQuality(const Result& result, bool qualityIncrease)
{
    if (!result.Valid || result.Reused || result.MixedOwners || !result.Remote ||
        !result.CommonPlacementsConsumed ||
        GateFps(result) < TargetFps[Quality]) return;

    if (!qualityIncrease && !WinsAtAnchorQuality(result)) return;

    const auto* previous = PlacementSample(_qualityUpgradeParent);
    if (previous && !Better(result, *previous, false, true)) return;
    _qualityUpgradeParent = result.Id;
    const auto& config = result.Settings;
    const auto source = " on measured placement / trial " + std::to_string(result.Id);
    for (const auto technique : QualityTechniqueOrder)
    {
        const auto i = size_t(technique);
        if (config.Levels[i] != Off || !_available[i] || _minimum.Levels[i] == Off) continue;
        ScheduleMeasured(RestoreTechnique(config, i), "restore " + std::string(_techniques[i].Pass) + source,
            result, CandidateClass::RaiseQuality);
    }
    for (size_t i = 0; i < config.Levels.size(); ++i)
    {
        if (!result.Activity[i] || _fixedQuality[i]) continue;
        for (int level = config.Levels[i] + 1; level <= Epic; ++level)
        {
            if (QualityValue(i, Level(level)) <= QualityValue(i, config.Levels[i])) continue;
            auto next = config;
            next.Levels[i] = Level(level);
            ScheduleMeasured(std::move(next), "raise " + std::string(_techniques[i].Pass) + source, result, CandidateClass::RaiseQuality);
            break;
        }
    }
    if (result.Activity[ProbeQuality] && config.ProbeFrequency < Frequency::Epic)
    {
        auto next = config;
        next.ProbeFrequency = Frequency(int(config.ProbeFrequency) + 1);
        ScheduleMeasured(std::move(next), "raise reflection update frequency" + source, result, CandidateClass::RaiseQuality);
    }
}

void Search::Expand(const Result& result, BistroBenchmarkData::RunJournal& journal, bool qualityIncrease)
{
    const auto& config = result.Settings;
    const auto source = std::to_string(result.Id);
    const auto threshold = Threshold[_profile];
    const bool consumed = result.Remote && (AllPlacementPeers() || NativePlacementBase(config) || UsesStagePeer(config));
    const bool inheritedBase = RemoteUpscaled() && _transferAnchor->Id == result.Id;
    const bool placementQuality = RemotePhase() && _profile == Quality;
    if (placementQuality)
    {
        ImprovePlacementQuality(result, qualityIncrease);
        if (qualityIncrease) return;
    }
    if (consumed) CombinePlacements(result);
    const auto enqueue = [&](const Config& next, const char* reason, bool priority = false)
    {
        const auto origin = std::string(reason) + " / trial " + source;
        if (consumed && priority) ScheduleMeasured(next, origin, result, CandidateClass::MeasuredRefinement);
        else Schedule(next, origin, priority, result.PassId, result.Id);
    };
    auto next = config;
    if (!placementQuality && (inheritedBase || GateFps(result) >= threshold * .75))
        ScheduleReflectionVariants(config, "reflection options / trial " + source);
    ExpandPolicies(result.Id, result);
    if (!placementQuality && result.ThresholdFps < threshold)
    {
        const size_t step = Step(config);
        if (_tuningImage && step && step < StepCount(config.Owners[Post]))
        {
            for (const auto& smaller : AtStep(config, step - 1)) enqueue(smaller, "smaller internal size, same effects", true);
        }
        else
        {
            auto minimum = config;
            for (size_t i = 0; i < minimum.Levels.size(); ++i)
                if (minimum.Levels[i] != Off) minimum.Levels[i] = _minimum.Levels[i];
            minimum.ProbeFrequency = (std::min)(minimum.ProbeFrequency, _minimum.ProbeFrequency);
            minimum = Canonical(std::move(minimum));
            if (!(minimum == config))
                enqueue(minimum, "measure minimum active levels at minimum internal size", true);
            else
            {
                WriteRemovalEvidence(result, journal);
                for (size_t i = 0; i < config.Levels.size(); ++i)
                    if ((_techniques[i].Enable || _techniques[i].ScaledOff) && result.Activity[i])
                    {
                        next = config;
                        next.Levels[i] = Off;
                        enqueue(next, "effect removal at measured minimum", true);
                    }
            }
        }
    }
    if (!placementQuality && (inheritedBase || GateFps(result) >= threshold * .96))
    {
        if (Step(config) + 1 < StepCount(config.Owners[Post]))
            for (const auto& higher : AtStep(config, Step(config) + 1))
            {
                enqueue(higher, "larger internal size", consumed);
                if (_profile != Performance || !KeepsComposition(config)) continue;
                const auto mediumShadows = WithMediumShadows(higher);
                if (HighMajority(mediumShadows, result.Activity))
                    enqueue(mediumShadows, "larger internal size with Medium shadows", true);
                for (size_t i = 0; i < std::size(Techniques); ++i)
                    if (config.Levels[i] == High && _values[i][Medium] != _values[i][High])
                    {
                        next = higher;
                        next.Levels[i] = Medium;
                        if (HighMajority(next, result.Activity))
                            enqueue(next, "larger internal size with Medium", _techniques[i].ScaledOff);
                    }
            }
        const bool allHigh = std::none_of(config.Levels.begin(), config.Levels.end(), [](Level l) { return l == Low || l == Medium; });
        for (size_t i = 0; i < std::size(Techniques); ++i)
        {
            if (config.Levels[i] == Epic) continue;
            next = config;
            if (config.Levels[i] == Off)
            {
                if (GateFps(result) < threshold) continue;
                next.Levels[i] = _minimum.Levels[i];
                enqueue(next, "restore one technique", true);
                continue;
            }
            next.Levels[i] = Level(config.Levels[i] + 1);
            if ((!allHigh && next.Levels[i] == Epic) || _values[i][next.Levels[i]] == _values[i][config.Levels[i]])
                continue;
            enqueue(next, "raise effect quality");
        }
    }
    if (RemotePhase())
    {
        if (GateFps(result) >= threshold * .75)
            for (const int peer : _adapters)
            {
                if (!StageHasPeer(peer)) continue;
                for (size_t i = 0; i < _placements.size(); ++i)
                {
                    if (config.Owners[i] >= 0) continue;
                    if (i == Post && _nativeHybridFamily.count(config)) continue;
                    next = config;
                    next.Owners[i] = peer;
                    enqueue(next, "neighbor placement", false);
                    if (i == Post && !Upscaled())
                        for (const auto provider : NativeProviders)
                        {
                            next.Provider = int(provider);
                            next.Preset = int(Preset::NativeAA);
                            enqueue(next, "move Post and select Native AA", false);
                        }
                }
            }
        if (!config.RemoteAOFilter && (config.Owners[AO] == _stagePeer ||
            (placementQuality && !Upscaled() && config.Owners[AO] >= 0 && CanAddWorkOn(config.Owners[AO]))))
        {
            next = config;
            next.RemoteAOFilter = true;
            enqueue(next, "AO and filter on one adapter", true);
        }
    }
}

bool Search::HasQualityScale(size_t i) const
{
    return _values[i][Medium] != _values[i][High] || _values[i][High] != _values[i][Epic];
}

bool Search::PerformanceScale(size_t i) const
{
    return !_fixedQuality[i] && (HasQualityScale(i) || (_values[i][Low] >= 0 && _values[i][Low] != _values[i][High]));
}

bool Search::HighMajority(const Config& config, const std::array<bool, std::size(Techniques)>& active) const
{
    size_t high = 0, medium = 0;
    for (size_t i = 0; i < active.size(); ++i)
        if (active[i] && PerformanceScale(i))
        {
            high += config.Levels[i] >= High;
            medium += config.Levels[i] == Medium || config.Levels[i] == Low;
        }
    return high > medium;
}

bool Search::QualityComplete(const Result& result) const
{
    const auto& available = _qualityAvailable[result.Settings.Upscaled()];
    for (size_t i = 0; i < available.size(); ++i)
        if (available[i] && !result.Activity[i]) return false;
    return true;
}

auto Search::QualityImageRank(const Result& result) const
{
    bool allHigh = true;
    unsigned active = 0, high = 0, medium = 0, epic = 0;
    for (size_t i = 0; i < result.Activity.size(); ++i)
    {
        if (!result.Activity[i]) continue;
        ++active;
        if (!PerformanceScale(i)) continue;
        const auto level = result.Settings.Levels[i];
        allHigh &= level >= High;
        high += level >= High;
        medium += level >= Medium;
        epic += level == Epic;
    }
    const uint64_t pixels = uint64_t(result.Render.first) * result.Render.second;
    const auto probe = result.Activity[ProbeQuality] ? result.Settings.Levels[ProbeQuality] : Off;
    return std::tuple{QualityComplete(result), active, allHigh, allHigh ? pixels : 0, high, medium, pixels, epic,
        probe, probe == Off ? Frequency::Off : result.Settings.ProbeFrequency};
}

const Result* Search::SelectBest(const std::vector<const Result*>& candidates, bool shortWindow, bool preferDetail) const
{
    const Result* best = nullptr;
    for (const auto* result : candidates)
        if (!best || Better(*result, *best, preferDetail, shortWindow)) best = result;
    return best;
}

bool Search::Better(const Result& a, const Result& b, bool preferDetail, bool shortWindow, const char** criterion) const
{
    const auto decides = [criterion](bool preferred, const char* name)
    {
        if (criterion) *criterion = name;
        return preferred;
    };
    const auto threshold = Threshold[_profile];
    const double fpsA = a.Fps, fpsB = b.Fps;
    const bool meetsA = (shortWindow ? GateFps(a) : fpsA) >= threshold;
    const bool meetsB = (shortWindow ? GateFps(b) : fpsB) >= threshold;
    if (meetsA != meetsB) return decides(meetsA, "minimum FPS");
    if (meetsA && (a.Settings.Upscaled() || b.Settings.Upscaled()))
    {
        const auto* native = _profile == Quality && !a.Remote && !b.Remote ? BestReference(false) : ModeLeader(false);
        if (native)
        {
            const auto preserves = [native](const Result& r)
            {
                if (!r.Settings.Upscaled()) return true;
                for (size_t i = 0; i < r.Activity.size(); ++i)
                    if (native->Activity[i] && (!r.Activity[i] || r.Settings.Levels[i] < native->Settings.Levels[i]))
                        return false;
                return !native->Activity[ProbeQuality] || r.Settings.ProbeFrequency >= native->Settings.ProbeFrequency;
            };
            const bool preservesA = preserves(a), preservesB = preserves(b);
            if (preservesA != preservesB) return decides(preservesA, "preserves Native technique levels");
        }
    }
    if (!meetsA && !preferDetail && fpsA != fpsB) return decides(fpsA > fpsB, "FPS below minimum");
    if (_profile == Quality)
    {
        if (meetsA && a.Settings.Mode() == b.Settings.Mode())
        {
            const bool currentA = QualityCurrentFrame(a.Settings), currentB = QualityCurrentFrame(b.Settings);
            if (a.Remote && b.Remote && currentA != currentB)
                return decides(currentA, "current-frame synchronization");
            if (a.Remote != b.Remote && currentA != currentB && QualityImageRank(a) == QualityImageRank(b))
                return decides(!a.Remote, "Single GPU at the same image quality");
        }
        const auto rank = [&](const Result& result) {
            return std::tuple{QualityImageRank(result), result.Fps, -result.P95};
        };
        const auto left = rank(a), right = rank(b);
        if (criterion)
        {
            const auto& leftImage = std::get<0>(left);
            const auto& rightImage = std::get<0>(right);
            *criterion = leftImage < rightImage || rightImage < leftImage ? RankCriterion(leftImage, rightImage,
                {"complete High composition", "active techniques", "all active techniques at High",
                 "internal resolution at High", "High technique count", "Medium technique count",
                 "internal resolution", "Epic technique count", "reflection probe level", "reflection probe frequency"}) :
                RankCriterion(left, right, {"image quality", "FPS", "P95"});
        }
        return left > right;
    }
    const bool sameFamily = a.Settings.Mode() == b.Settings.Mode();
    const bool samePreset = a.Settings.Provider == b.Settings.Provider && a.Settings.Preset == b.Settings.Preset;
    if (meetsA && a.Output == b.Output && a.Render == b.Render && sameFamily &&
        (samePreset || a.Settings.Mode() == ImageMode::NativeAA))
    {
        const auto comparable = [&](const Result& result) {
            auto levels = result.Settings.Levels;
            for (size_t i = 0; i < levels.size(); ++i)
                if (!result.Activity[i] || i == ProbeQuality) levels[i] = Off;
            return levels;
        };
        if (comparable(a) == comparable(b))
        {
            const auto rankProbe = [&](const Result& result) {
                const int quality = result.Activity[ProbeQuality] ? result.Settings.Levels[ProbeQuality] : Off;
                const int cadence = quality ? int(result.Settings.ProbeFrequency) : 0;
                return std::pair{cadence, quality};
            };
            const auto probeA = rankProbe(a), probeB = rankProbe(b);
            if (probeA != probeB)
                return decides(probeA > probeB, probeA.first != probeB.first ? "reflection probe frequency" : "reflection probe level");
            if (fpsA != fpsB) return decides(fpsA > fpsB, "FPS");
            if (a.P95 != b.P95) return decides(a.P95 < b.P95, "P95");
        }
    }
    const auto count = [this](const Result& r, Level level)
    {
        size_t n = 0;
        for (size_t i = 0; i < r.Activity.size(); ++i)
        {
            if (level > Low && !PerformanceScale(i)) continue;
            n += r.Activity[i] && r.Settings.Levels[i] >= level;
        }
        return n;
    };
    const auto activeA = count(a, Low), activeB = count(b, Low);
    if (activeA != activeB) return decides(activeA > activeB, "active techniques");
    const auto rank = [&](const Result& r)
    {
        const auto high = count(r, High);
        const auto epic = count(r, Epic);
        const bool resolutionFirst = _profile == Performance && KeepsComposition(r.Settings) &&
            HighMajority(r.Settings, r.Activity);
        const auto pixels = uint64_t(r.Render.first) * r.Render.second;
        return std::tuple{resolutionFirst, resolutionFirst ? pixels : 0, high, count(r, Medium),
            pixels, epic, r.Fps, -r.P95};
    };
    const auto left = rank(a), right = rank(b);
    if (criterion) *criterion = RankCriterion(left, right,
        {"High composition maintained", "internal resolution at High", "High technique count", "Medium technique count",
         "internal resolution", "Epic technique count", "FPS", "P95"});
    return left > right;
}

bool Search::Dominates(const Result& a, const Result& b)
{
    if (a.Settings.Provider != b.Settings.Provider || a.Settings.Preset != b.Settings.Preset ||
        a.Output.first < b.Output.first || a.Output.second < b.Output.second ||
        a.Render.first < b.Render.first || a.Render.second < b.Render.second ||
        a.Settings.ProbeFrequency < b.Settings.ProbeFrequency)
        return false;
    // Keep layouts whose short-window results are indistinguishable within measurement noise.
    if (a.Fps <= b.Fps * 1.04) return false;
    for (size_t i = 0; i < a.Activity.size(); ++i)
    {
        const auto left = a.Activity[i] ? a.Settings.Levels[i] : Off;
        const auto right = b.Activity[i] ? b.Settings.Levels[i] : Off;
        if (left < right) return false;
    }
    return true;
}

const Result* Search::Best(bool upscaled, bool remote) const
{
    if (_profile == Quality)
    {
        const Result* best = nullptr;
        for (const auto& result : _confirmed)
            if (result.Settings.Upscaled() == upscaled && result.Remote == remote && (!best || QualityWins(result, *best)))
                best = &result;
        return best;
    }
    std::vector<const Result*> candidates;
    for (const auto& result : _confirmed)
        if (result.Settings.Mode() == (upscaled ? ImageMode::Upscaled : ImageMode::NativeAA) && result.Remote == remote)
            candidates.push_back(&result);
    return SelectBest(candidates);
}

const Result* Search::Winner() const
{
    const auto* native = ModeLeader(false);
    if (_profile == Quality && native && QualityMaximum(*native)) return native;
    const auto* upscaled = ModeLeader(true);
    return upscaled && (!native || Better(*upscaled, *native)) ? upscaled : native;
}

bool Search::QualityWins(const Result& candidate, const Result& incumbent, const char** criterion) const
{
    const bool shortWindow = !candidate.CommonWindowFrameMs.empty() && !incumbent.CommonWindowFrameMs.empty();
    const auto fps = [shortWindow](const Result& result) { return shortWindow ? GateFps(result) : result.Fps; };
    const int owner = candidate.Settings.Owners[Post];
    if (candidate.Settings.Upscaled() && incumbent.Settings.Upscaled() &&
        candidate.Settings.Owners == incumbent.Settings.Owners && candidate.Settings.Sync == incumbent.Settings.Sync &&
        fps(candidate) >= Threshold[Quality] && fps(incumbent) >= Threshold[Quality])
        if (const auto preferred = _preferredProviders.find(owner); preferred != _preferredProviders.end())
        {
            const bool brandedCandidate = candidate.Settings.Provider == preferred->second;
            const bool brandedIncumbent = incumbent.Settings.Provider == preferred->second;
            if (brandedCandidate != brandedIncumbent)
            {
                const auto& branded = brandedCandidate ? candidate : incumbent;
                const auto& other = brandedCandidate ? incumbent : candidate;
                const bool otherWins = uint64_t(other.Render.first) * other.Render.second >
                    uint64_t(branded.Render.first) * branded.Render.second && QualityPreserves(other, branded);
                if (criterion) *criterion = "Post adapter preferred upscaler and measured internal resolution";
                return otherWins != brandedCandidate;
            }
        }
    return Better(candidate, incumbent, false, shortWindow, criterion);
}

const Result* Search::ModeLeader(bool upscaled) const
{
    const auto& leader = _stageLeaders[upscaled];
    return leader ? &*leader : BestReference(upscaled);
}

void Search::ReportResult(BistroBenchmarkData::RunJournal& journal, const std::string& prefix, const Result* r) const
{
    journal.Config(prefix + "Status", !r ? "no confirmed result" : r->Fps < Threshold[_profile] ? "reserve below target" :
        _profile != Quality ? "confirmed" : r->Fps < TargetFps[Quality] ? "confirmed within tolerance" : "confirmed at or above target");
    if (!r) return;
    journal.Config(prefix + "Trial", std::to_string(r->Id));
    if (r->PassId) journal.Config(prefix + "PassId", std::to_string(r->PassId));
    journal.Config(prefix + "Provider", std::to_string(r->Settings.Provider));
    journal.Config(prefix + "Preset", std::to_string(r->Settings.Preset));
    journal.Config(prefix + "ImageMode", ImageModeName(r->Settings.Mode()));
    if (r->Activity[size_t(TechniqueId::Particles)])
        journal.Config(prefix + "ParticlePopulation", std::to_string(ParticlePopulation(r->Settings.Levels[size_t(TechniqueId::Particles)])));
    journal.Config(prefix + "PostDevice", r->PostDevice);
    if (!r->PresentDevice.empty()) journal.Config(prefix + "PresentDevice", r->PresentDevice);
    for (size_t i = 0; i < r->Settings.Owners.size(); ++i)
    {
        journal.Config(prefix + std::filesystem::path(_placements[i].Variable).u8string() + ".EffectiveOwner",
            std::to_string(r->Settings.Owners[i]));
        if (!_placements[i].Modes.empty())
            journal.Config(prefix + std::filesystem::path(_placements[i].Sync).u8string() + ".Effective",
                r->Settings.Sync[i] < 0 ? "local" : std::to_string(r->Settings.Sync[i]));
    }
    for (const auto& [name, value] : Patch(r->Settings))
        journal.Config(prefix + "Preset." + std::filesystem::path(name).u8string(), value);
    journal.Config(prefix + "ReflectionPreference", _profile == Quality ?
        "spatial quality, update cadence, FPS/P95" : "update cadence, spatial quality, FPS/P95");
    for (size_t i = 0; i < r->Activity.size(); ++i)
        if (r->Activity[i]) journal.Config(prefix + "Technique", std::string(_techniques[i].Pass) + "=" +
            (_techniques[i].Quality ? std::to_string(QualityValue(i, r->Settings.Levels[i])) : "enabled"));
    journal.Config(prefix + "Output", std::to_string(r->Output.first) + "x" + std::to_string(r->Output.second));
    journal.Config(prefix + "Render", std::to_string(r->Render.first) + "x" + std::to_string(r->Render.second));
    journal.Config(prefix + "ScaleX", BistroBenchmarkData::RunJournal::Number(double(r->Render.first) / r->Output.first));
    journal.Config(prefix + "ScaleY", BistroBenchmarkData::RunJournal::Number(double(r->Render.second) / r->Output.second));
    journal.Config(prefix + "FPS", BistroBenchmarkData::RunJournal::Number(r->Fps));
    journal.Config(prefix + "P95ms", BistroBenchmarkData::RunJournal::Number(r->P95));
    if (r->OverTargetPct)
        journal.Config(prefix + "OverTargetPct", BistroBenchmarkData::RunJournal::Number(*r->OverTargetPct));
    if (r->ShadowTexels)
        journal.Config(prefix + "MeanLocalShadowTexels", BistroBenchmarkData::RunJournal::Number(*r->ShadowTexels));
}
} // namespace BistroPlacement
