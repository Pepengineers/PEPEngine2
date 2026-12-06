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
    case TrialFailure::EstimatedTooSlow: return u8"РїСЂРѕРїСѓС‰РµРЅ РїРѕ РѕС†РµРЅРєРµ";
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
    _transferJournal = &journal;
    _transferAsyncQueues = &console.FindConsoleVariable(L"Render.Queues.AsyncEnabled");
    _customCloudPicture = {console.FindConsoleVariable(L"Render.CloudPicture.Width").GetUInt(),
        console.FindConsoleVariable(L"Render.CloudPicture.Height").GetUInt()};
    _remote = remote;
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
    const auto* saved = SavedPreset(false);
    if (!check)
    {
        auto trial = Make(saved ? saved->Settings : _high, saved ? "remeasure saved preset and capture route checkpoints" :
            "Native High and route checkpoints", true);
        trial.IsCalibration = true;
        if (saved) trial.SourcePass = saved->PassId;
        return trial;
    }

    auto selected = _high;
    selected.Levels.fill(Epic);
    const auto fits = [&](const Config& config) { return check(Patch(Canonical(config))).empty(); };
    if (!fits(selected))
    {
        selected = _minimum;
        if (fits(selected))
        {
            for (size_t i = 0; i < selected.Levels.size(); ++i)
                for (int level = Epic; level > Low; --level)
                {
                    auto candidate = selected;
                    candidate.Levels[i] = static_cast<Level>(level);
                    if (!fits(candidate)) continue;
                    selected = std::move(candidate);
                    break;
                }
        }
        else
        {
            // Calibration still needs a full route to capture the common-window checkpoints.
            for (size_t i = 0; i < selected.Levels.size(); ++i)
                if (selected.Levels[i] != Off && (_techniques[i].Enable || _techniques[i].ScaledOff))
                {
                    selected.Levels[i] = Off;
                    if (fits(selected)) break;
                }
        }
    }
    selected = Canonical(std::move(selected));
    const bool reuse = saved && saved->Settings == selected;
    auto trial = Make(selected, reuse ? "remeasure saved preset and capture route checkpoints" :
        "Native calibration within the estimated memory budget", true);
    trial.IsCalibration = true;
    if (reuse) trial.SourcePass = saved->PassId;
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
    _primaryPostChallenger = 0;
    _primaryPostSettings.reset();
    _primaryPostSample.reset();
    _hotFullTrial = 0;
    _saturatedProbes = _otherStageProbes = 0;
    _pendingRecheck = {};
    _completedRecheckControl.reset();
    _rechecks.clear();
    _recheckAttempts.clear();
    _nextPlacementImagePeer = 0;
    _inheritedLayout.reset();
    _inheritedImageReference.reset();
    _nativeHybrid.reset();
    _nativeHybridFamily.clear();
    _nativeHybridTransferPresent.clear();
    _stageAnchor.reset();
    _transferAnchor.reset();
    if (Upscaled() && !_allowUpscalers) return false;
    if (RemotePhase())
    {
        const auto* reference = ModeLeader(Upscaled());
        if (_profile == Quality && !Upscaled() && reference && reference->Fps < Threshold[Quality])
        {
            journal.Config("PlacementDecision", "Native transfers skipped: confirmed Native route below minimum FPS");
            return false;
        }
        if (!reference)
        {
            journal.Config("PlacementDecision", "stage skipped without a confirmed reference in this image mode");
            return false;
        }
        _stageAnchor = *reference;
        _transferAnchor = *reference;
        auto& control = _stageHandoffControls[Upscaled()];
        if (reuseControl && control && SameMeasuredRoute(*control, *reference))
        {
            journal.Config("PlacementDecision", "reused common-window control trial " + std::to_string(control->Id) +
                " for stage anchor trial " + std::to_string(reference->Id));
            _short.emplace(reference->Settings, std::move(*control));
            _scheduled.insert(reference->Settings);
        }
        control.reset();
        journal.Config("PlacementDecision", RemoteUpscaled() ?
            "start Upscaled placement from Single GPU trial " + std::to_string(reference->Id) :
            "GPU " + std::to_string(peer) + " added to Native trial " + std::to_string(reference->Id) +
            " / additional adapters outside this stage held back");
        if (RemoteUpscaled()) PrepareInheritedPlacement(journal);
        if (!_inheritedLayout) SeedRemotePhase(journal);
        if (!Upscaled()) QueuePerformanceRestorations();
        return true;
    }
    if (HighFirst()) _quality = {};
    if (LocalNativePerformance()) _performance = {};
    return true;
}

bool Search::UsesStagePeer(const Config& config) const
{
    return std::find(config.Owners.begin(), config.Owners.end(), _stagePeer) != config.Owners.end();
}

bool Search::CanAddWorkOn(int peer) const
{
    return peer == _stagePeer || (RemoteUpscaled() && std::find(_adapters.begin(), _adapters.end(), peer) != _adapters.end());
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
    const auto& base = _nativeHybridFamily.count(config) && !_nativeHybridTransferPresent.count(config) ?
        _nativeHybrid->Settings : _transferAnchor->Settings;
    return RetainsAssignedOwners(base, config);
}

bool Search::PreservesPlacementQuality(const Config& config, const Config* qualityFloor) const
{
    if (_profile != Quality || !_stageAnchor) return true;
    const auto& base = qualityFloor ? *qualityFloor :
        _nativeHybridFamily.count(config) ? _nativeHybrid->Settings : _stageAnchor->Settings;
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
    if (!_nativeHybrid || !_nativeHybrid->Confirmed) return;
    const auto& base = _nativeHybrid->Settings;
    if (config.Provider != base.Provider || config.Preset != base.Preset || config.Owners[Post] != base.Owners[Post] ||
        !RetainsAssignedOwners(base, config)) return;
    const auto* source = MeasuredPlacement(sourceTrial);
    if (sourceTrial == _nativeHybrid->Full || (source && _nativeHybridFamily.count(source->Settings)))
        _nativeHybridFamily.insert(config);
}

bool Search::EligiblePlacement(const Result& result) const
{
    if (_profile == Quality && _stageAnchor)
    {
        const auto& base = *_stageAnchor;
        if (!PreservesPlacementQuality(result.Settings) || result.Output != base.Output) return false;
        if (result.Settings.Preset == base.Settings.Preset)
        {
            if (result.Render != base.Render) return false;
        }
        else if (result.Render.first < base.Render.first || result.Render.second < base.Render.second ||
            result.Render == base.Render) return false;
        if (_nativeHybridFamily.count(result.Settings) &&
            !(_nativeHybrid->SharedProbe && result.Settings == _nativeHybrid->Settings))
        {
            const auto transfer = _nativeHybridTransferPresent.find(result.Settings);
            const int present = transfer == _nativeHybridTransferPresent.end() ? _nativeHybrid->PresentOwner : transfer->second;
            if (result.PresentOwner != present || !PreservesNativeHybridActivity(result)) return false;
        }
    }
    return !result.MixedOwners && (RemoteUpscaled() ? result.Remote : UsesStagePeer(result.Settings)) &&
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
    ReportResult(journal, prefix + ".BestTransfer.", transfer);
    if (transfer)
    {
        std::string work;
        for (size_t role = 0; role < transfer->Settings.Owners.size(); ++role)
            if (const auto owner = transfer->Settings.Owners[role]; owner >= 0 &&
                (RemoteUpscaled() || owner == _stagePeer))
            {
                if (!work.empty()) work += ", ";
                work += _placements[role].Owner;
                if (RemoteUpscaled())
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
    journal.Config("PlacementDecision", "GPU " + std::to_string(_stagePeer) + ", " +
        ImageModeName(_stageAnchor->Settings.Mode()) + ": next-stage anchor trial " + std::to_string(best->Id) +
        (won || newPrimary ? " (new full-route leader)" : " (previous layout retained)"));
    _stageLeaders[Upscaled()] = *best;
    _stageComparisons[Upscaled()] = {comparedAnchor, transfer ? transfer->Id : 0, criterion};
    _stageAnchor.reset();
    _transferAnchor.reset();
}

std::optional<Trial> Search::InspectNative(bool canInspect, BistroBenchmarkData::RunJournal& journal)
{
    if (_phase != SearchPhase::LocalNative) return {};
    if (LocalNativePerformance())
        while (_nativeInspection < std::size(NativeProviders) && _nativeProviders[-1].count(int(NativeProviders[_nativeInspection])))
            ++_nativeInspection;
    if (_nativeInspection == std::size(NativeProviders)) return {};
    if (!canInspect)
    {
        journal.Config("NativeDiscovery", "remaining modes skipped to reserve a probe and a full route");
        _nativeInspection = std::size(NativeProviders);
        return {};
    }
    auto config = LocalNativePerformance() ? _minimum : _calibration ? _calibration->Settings : _high;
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
    if (native && native->Remote && !native->MixedOwners &&
        (native->Settings.Owners[Post] < 0 || native->Settings.Owners[Post] == native->PresentOwner))
    {
        auto config = _stageAnchor->Settings;
        config.Owners = native->Settings.Owners;
        if (_profile != Quality)
        {
            config.Sync = native->Settings.Sync;
            config.RemoteAOFilter = native->Settings.RemoteAOFilter;
            config.ProbeDelivery = native->Settings.ProbeDelivery;
        }
        config = Canonical(std::move(config));
        if (std::any_of(config.Owners.begin(), config.Owners.end(), [](int owner) { return owner >= 0; }))
        {
            _inheritedLayout = std::move(config);
            journal.Config("PlacementDecision", "try Native layout from full-route trial " + std::to_string(native->Id) +
                " on Upscaled anchor trial " + std::to_string(_stageAnchor->Id));
        }
        auto exact = native->Settings;
        exact.Provider = _stageAnchor->Settings.Provider;
        exact.Preset = _stageAnchor->Settings.Preset;
        const bool sharedProbe = _inheritedLayout && *_inheritedLayout == exact;
        _nativeHybrid = NativeHybridSearch{std::move(exact), native->Activity, native->PresentOwner,
            native->Id, native->PassId, sharedProbe};
        if (_profile == Quality) _nativeHybridFamily.insert(_nativeHybrid->Settings);
    }
    if (!_inheritedLayout)
        journal.Config("PlacementDecision",
            "no compatible confirmed Native layout; search the eligible adapters from Single GPU Upscaled");
}

const Config* Search::PendingNativeHybrid(bool extraOnly) const
{
    if (!_nativeHybrid || _nativeHybrid->Probe || _nativeHybrid->SharedProbe || _stageFinalIssued) return nullptr;
    const auto& config = _nativeHybrid->Settings;
    const auto owner = config.Owners[Post];
    if (_unavailableModes.count({owner, config.Provider, config.Preset}) || _scheduled.count(config)) return nullptr;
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
    _nativeHybrid->Probe = trial.Id;
    _scheduled.insert(*config);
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
        if (!_scheduled.insert(settings).second) return {};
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
        const auto& source = _profile == Quality ? *_stageAnchor : native;
        trial.SourceTrial = source.Id;
        trial.SourcePass = source.PassId;
        if (owner == _stageAnchor->Settings.Owners[Post])
        {
            trial.ExpectedRender = _stageAnchor->Render;
            trial.ExpectedPresentOwner = _stageAnchor->PresentOwner;
        }
        EstimateTransfers(trial);
        return trial;
    };
    const bool unavailable = _unavailableModes.count({owner, config.Provider, config.Preset});
    if (!unavailable && !_scheduled.count(config) && (!_extraPlacement || CanContinueWithExtra(config)))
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
    if (!Upscaled()) return canProbe ? NextProbe(journal) : std::nullopt;
    if (_inheritedLayout)
    {
        if (auto trial = ProbeInheritedPlacement(journal, canInspect, canProbe, canCompare)) return trial;
        if (_inheritedLayout) return {};
    }
    if (_profile != Quality && _transferAnchor->Settings.Owners[Post] < 0 && _nextPlacementImagePeer < _adapters.size() && !_extraPlacement)
    {
        if (canProbe && !_tuningImage)
            if (auto trial = NextProbe(journal, true)) return trial;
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

auto PlacementWindowRank(const Result& sample, const Result& control)
{
    const auto wins = WonWindows(sample.CommonWindowFrameMs, control.CommonWindowFrameMs);
    return std::tuple{wins && sample.Fps > control.Fps, wins, sample.Fps, -sample.P95};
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
        if ((_profile != Quality || !_nativeHybrid || _nativeHybrid->SharedProbe || !(settings == _nativeHybrid->Settings)) &&
            EligiblePlacement(result) && !result.Reused && result.CommonPlacementsConsumed && !FullRouteCovered(result) &&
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
        const auto bestWins = WonWindows(best->CommonWindowFrameMs, control->CommonWindowFrameMs);
        const auto threshold = Threshold[_profile];
        const Result* second = nullptr;
        for (const auto* candidate : StageFinalists(false))
        {
            if (candidate == best || TransferControl(*candidate) != control ||
                (GateFps(*candidate) >= threshold) != (GateFps(*best) >= threshold)) continue;
            const auto wins = WonWindows(candidate->CommonWindowFrameMs, control->CommonWindowFrameMs);
            const auto gap = std::abs(MeanFrameMs(*candidate) - MeanFrameMs(*best));
            if (wins + 1 < bestWins || bestWins + 1 < wins || gap > .04 * MeanFrameMs(*best)) continue;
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

std::optional<Trial> Search::NextProbe(BistroBenchmarkData::RunJournal& journal, bool singlesOnly)
{
    while (SingleTransfersPending() || (!singlesOnly && (!_priority.empty() || !_pending.empty() || !_proposals.empty())))
    {
        ++_probeIndex;
        Trial trial;
        constexpr CandidateClass proposalSlots[]{
            CandidateClass::Scheduled, CandidateClass::Mixed, CandidateClass::MeasuredRefinement,
            CandidateClass::Scheduled, CandidateClass::Mixed, CandidateClass::NativeAA};
        const auto slot = proposalSlots[_probeIndex % std::size(proposalSlots)];
        auto adjustment = _proposals.end();
        if (_qualityUpgradeParent && _probeIndex % 2)
        {
            const auto rank = [this](const MeasuredProposal& proposal) {
                return std::tuple{proposal.Probe.SourceTrial != _qualityUpgradeParent, proposal.ParentFrameMs, proposal.Probe.Id};
            };
            for (auto it = _proposals.begin(); it != _proposals.end(); ++it)
                if (it->second.Probe.Candidate == CandidateClass::RaiseQuality &&
                    (adjustment == _proposals.end() || rank(it->second) < rank(adjustment->second))) adjustment = it;
        }
        if (adjustment != _proposals.end())
        {
            trial = std::move(adjustment->second.Probe);
            _proposals.erase(adjustment);
        }
        else if (SingleTransfersPending())
        {
            trial = std::move(_singleTransfers.front());
            _singleTransfers.pop_front();
        }
        else if (!_proposals.empty() && (slot != CandidateClass::Scheduled || (_priority.empty() && _pending.empty())))
        {
            const auto order = [slot](const MeasuredProposal& proposal) {
                return std::pair{proposal.Probe.Candidate != slot, proposal.ParentFrameMs};
            };
            const auto best = std::min_element(_proposals.begin(), _proposals.end(), [&](const auto& a, const auto& b) {
                return order(a.second) < order(b.second);
            });
            trial = std::move(best->second.Probe);
            _proposals.erase(best);
        }
        else
        {
            const bool preferPriority = RemotePhase() || slot != CandidateClass::Scheduled;
            const bool priority = !_priority.empty() && (_pending.empty() || preferPriority);
            auto& queue = priority ? _priority : _pending;
            trial = std::move(queue.front());
            trial.Candidate = priority ? CandidateClass::Priority : CandidateClass::Scheduled;
            queue.pop_front();
            _proposals.erase(trial.Settings);
        }
        if (RemoteUpscaled() && !PreservesStageAssignments(trial.Settings)) continue;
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
    while (!singlesOnly && !_deferredTransfers.empty())
    {
        auto trial = std::move(_deferredTransfers.front());
        _deferredTransfers.pop_front();
        if (RemoteUpscaled() && !PreservesStageAssignments(trial.Settings)) continue;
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

std::optional<Trial> Search::PerformanceConfirmation(BistroBenchmarkData::RunJournal& journal)
{
    if (!LocalNativePerformance()) return {};
    for (;;)
    {
        if (_performance.Full.empty() && _pending.empty() && _priority.empty()) AdvancePerformance(journal);
        if (_performance.Full.empty()) return {};
        auto [settings, source, sourceTrial, sourcePass] = std::move(_performance.Full.front());
        _performance.Full.pop_front();
        if (!_fullSettings.count(settings) && SupportsImage(settings))
        {
            auto trial = Make(settings, std::move(source), true);
            trial.SourceTrial = sourceTrial;
            trial.SourcePass = sourcePass;
            return trial;
        }
    }
}

std::optional<Trial> Search::NextQualityTrial(BistroBenchmarkData::RunJournal& journal, bool canProbe)
{
    if (_quality.RecheckSaved)
    {
        _quality.RecheckSaved = false;
        if (const auto* saved = SavedPreset(false); saved && SupportsImage(saved->Settings) && !_fullSettings.count(saved->Settings))
        {
            auto trial = Make(saved->Settings, "remeasure saved preset", true);
            trial.SourcePass = saved->PassId;
            return trial;
        }
    }
    if (!HasQueuedProbes())
        if (auto full = AdvanceQuality(journal, canProbe)) return full;
    if (canProbe)
        if (auto probe = NextProbe(journal)) return probe;
    if (const auto* finalist = QualityFinalist()) return Confirm(*finalist);
    if (const auto* reserve = Finalist()) return Confirm(*reserve);
    return {};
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

Trial Search::Confirm(const Result& result)
{
    if (SingleStageConfirmation()) _stageFinalIssued = true;
    if (GateFps(result) < Threshold[_profile]) _triedClosest = true;
    const auto source = _retryFullRoutes.count({result.ConfirmationSettings, result.Render, result.PresentOwner}) ?
        "retry finalist of trial " : LocalNativePerformance() && GateFps(result) < Threshold[Performance] ?
        "confirm fastest below-target Native probe for reference / trial " : "finalist of trial ";
    auto trial = Make(result.ConfirmationSettings, source + std::to_string(result.Id), true);
    if (HighFirst() && result.RestoredEffect) trial.Candidate = CandidateClass::RaiseQuality;
    trial.PrimaryPostControl = _primaryPostSample && _primaryPostSample->Id == result.Id;
    trial.SourceTrial = result.Id;
    trial.SourcePass = result.PassId;
    trial.ExpectedRender = result.Render;
    trial.ExpectedPresentOwner = result.PresentOwner;
    return trial;
}

const Result* Search::NativeHybridFinalist(bool extraOnly) const
{
    if (_profile != Quality || !_nativeHybrid || !_nativeHybrid->Probe || _nativeHybrid->Full || _stageFinalIssued) return nullptr;
    const auto* sample = PlacementSample(_nativeHybrid->Probe);
    if (!sample || !sample->Valid || sample->Reused || !sample->PassId || !sample->CommonPlacementsConsumed ||
        !EligiblePlacement(*sample) || !PreservesNativeHybridActivity(*sample) ||
        sample->PresentOwner != _nativeHybrid->PresentOwner || GateFps(*sample) < Threshold[Quality] || FullRouteCovered(*sample)) return nullptr;
    if ((extraOnly || _extraPlacement) && (!CanContinueWithExtra(sample->ConfirmationSettings) ||
        sample->PresentOwner != ExtraPresentOwner(sample->ConfirmationSettings))) return nullptr;
    return sample;
}

std::optional<Trial> Search::ConfirmNativeHybrid(bool continueSearch)
{
    const auto* sample = NativeHybridFinalist();
    if (!sample) return {};
    auto full = Confirm(*sample);
    full.Source = "confirm exact Native MGPU with Upscaled reconstruction / trial " + std::to_string(sample->Id);
    full.NativeHybrid = true;
    _nativeHybrid->Full = full.Id;
    _stageFinalIssued = !continueSearch;
    return full;
}

bool Search::ReservesAnotherFinal(const Trial& trial) const
{
    return !_stageFinalIssued && ((_hotFullTrial && trial.Id == _hotFullTrial) ||
        (_nativeHybrid && _nativeHybrid->Full && trial.Id == _nativeHybrid->Full));
}

std::optional<Trial> Search::ConfirmHotPlacement(size_t sourceTrial, bool continueSearch, size_t winningTransferSource)
{
    if (_profile != Quality || !RemoteUpscaled() || !_stageAnchor || _stageFinalIssued || _hotFullTrial) return {};
    if (winningTransferSource)
    {
        const auto* followUp = PlacementSample(sourceTrial);
        const auto* original = PlacementSample(winningTransferSource);
        if (followUp && GateFps(*followUp) >= Threshold[Quality] &&
            (!original || Better(*followUp, *original, false, true))) return {};
        sourceTrial = winningTransferSource;
    }
    if (_nativeHybrid && !_nativeHybrid->Confirmed && !_nativeHybrid->SharedProbe &&
        (sourceTrial == _nativeHybrid->Probe || sourceTrial == _nativeHybrid->Full)) sourceTrial = _nativeHybrid->CleanProbe;
    const auto* sample = PlacementSample(sourceTrial);
    if (!sample || !sample->Valid || sample->Reused || !sample->PassId || !sample->CommonPlacementsConsumed ||
        !EligiblePlacement(*sample) || FullRouteCovered(*sample) || !WinsAtAnchorQuality(*sample)) return {};
    if (_extraPlacement && (!CanContinueWithExtra(sample->ConfirmationSettings) ||
        sample->PresentOwner != ExtraPresentOwner(sample->ConfirmationSettings))) return {};

    auto full = Confirm(*sample);
    full.Source = "confirm winning placement while active / trial " + std::to_string(sourceTrial);
    _hotFullTrial = full.Id;
    _stageFinalIssued = !continueSearch;
    return full;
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
        const bool hybridFull = trial.NativeHybrid && _nativeHybrid && trial.Id == _nativeHybrid->Full;
        if (hybridFull)
        {
            _nativeHybrid->Confirmed = result.Valid && result.Settings == trial.Settings && EligiblePlacement(result) &&
                result.PresentOwner == _nativeHybrid->PresentOwner && PreservesNativeHybridActivity(result) &&
                result.Fps >= Threshold[Quality];
            if (!_nativeHybrid->Confirmed)
            {
                _stageFinalIssued = false;
                journal.TrialField(trial.Id, "NativeHybrid", "exact hybrid did not confirm the layout, activity and minimum FPS");
                if (!_nativeHybrid->SharedProbe || !result.Valid)
                {
                    _failedFullRoutes.insert({trial.Settings, trial.ExpectedRender, *trial.ExpectedPresentOwner});
                    return;
                }
            }
            else journal.TrialField(trial.Id, "NativeHybrid", "confirmed on the full route");
        }
        if (SingleStageConfirmation() && !result.Valid && !result.PassId && trial.ExpectedPresentOwner && trial.ExpectedRender.first)
        {
            _failedFullRoutes.insert({trial.Settings, trial.ExpectedRender, *trial.ExpectedPresentOwner});
            if (ReservesAnotherFinal(trial) && rejection == TrialFailure::MemoryBudget) _hotFullTrial = 0;
            _stageFinalIssued = false;
            journal.TrialField(trial.Id, "ComparisonEligibility", "trying the next measured layout after the finalist was skipped");
            return;
        }
        const bool hybridFamily = _nativeHybridFamily.count(trial.Settings) &&
            !(_nativeHybrid->SharedProbe && trial.Settings == _nativeHybrid->Settings && !_nativeHybrid->Confirmed);
        const bool lostActivity = hybridFamily ? !PreservesNativeHybridActivity(result) : _profile == Quality && _stageAnchor && !std::equal(_stageAnchor->Activity.begin(),
            _stageAnchor->Activity.end(), result.Activity.begin(), [](bool required, bool active) { return !required || active; });
        if (SingleStageConfirmation() && (!result.Valid || !result.Remote || !EligiblePlacement(result) || lostActivity ||
            !(trial.Settings == result.Settings)))
        {
            if (hybridFull || (_hotFullTrial && trial.Id == _hotFullTrial))
                _failedFullRoutes.insert({trial.Settings, trial.ExpectedRender, *trial.ExpectedPresentOwner});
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
        if (LocalNativePerformance() && _performance.ConfirmingHigh && trial.Settings == _performance.Quality)
        {
            _performance.ConfirmingHigh = false;
            if (!result.Valid || result.Fps < Threshold[Performance])
                ReducePerformanceQuality(result.Valid ? &result : nullptr);
        }
        if (HighFirst())
        {
            _fullSettings.insert(trial.Settings);
            if (trial.Candidate == CandidateClass::RaiseQuality)
            {
                const auto* sample = PlacementSample(trial.SourceTrial);
                if (!result.Valid || !sample || !SameMeasuredRoute(*sample, result) ||
                    !std::equal(sample->Activity.begin(), sample->Activity.end(), result.Activity.begin(),
                        [](bool required, bool active) { return !required || active; }))
                {
                    journal.TrialField(trial.Id, "ComparisonEligibility", "full route did not reproduce restored effects");
                    return;
                }
                if (_quality.Stage == QualityStage::Restore && result.Fps >= Threshold[Quality])
                    _quality.Anchor = result.Settings;
            }
            if (result.Valid && trial.Settings.Owners == result.Settings.Owners)
            {
                ObserveComposition(result);
                _confirmed.push_back(result);
                _referencesChanged = true;
            }
            return;
        }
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
            if (hybridFull && _nativeHybrid->Confirmed && !_stageFinalIssued)
            {
                _qualityUpgradeParent = 0;
                Expand(result, journal);
            }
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
        trial.Candidate == CandidateClass::RaiseQuality || _nativeHybridFamily.count(trial.Settings);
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
    if (HighFirst() && trial.Candidate == CandidateClass::RaiseQuality)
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
        if (_quality.Stage == QualityStage::Reduce)
            if (const auto* base = QualityShort(_quality.Candidate))
            {
                const auto* full = QualityFull(_quality.Candidate);
                const double deficit = 1000. / (full ? full->Fps : base->Fps) - 1000. / Threshold[Quality];
                const double saved = 1000. / base->Fps - 1000. / result.Fps;
                journal.TrialField(result.Id, "QualityTrade.ComparedTrial", std::to_string(base->Id));
                journal.TrialField(result.Id, "QualityTrade.DeficitMs", BistroBenchmarkData::RunJournal::Number((std::max)(0., deficit)));
                journal.TrialField(result.Id, "QualityTrade.SavedMeanMs", BistroBenchmarkData::RunJournal::Number(saved));
            }
        return;
    }
    if (trial.InheritedPlacement) return;
    if (LocalNativePerformance() || imageTuning)
    {
        ObserveComposition(result);
        if (LocalNativePerformance() && !result.Reused && !result.Remote && trial.Settings == result.Settings)
            _nativeProviders[-1].insert(result.Settings.Provider);
        return;
    }
    if (!RemotePhase() || (EligiblePlacement(effective) && SupportsImage(effective.Settings) &&
        (!RemoteUpscaled() || effective.CommonPlacementsConsumed)))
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
    _short.clear();
    _singleTransfers.clear();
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
        const auto& base = _stageAnchor->Settings;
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
    auto reduced = high;
    if (auto trial = reduce(reduced, High, Medium, "measure High to Medium frame-time change")) return trial;
    if (!passed(QualityShort(reduced))) reduced = medium;
    auto minimum = high;
    minimum.Levels = _minimum.Levels;
    minimum = Canonical(std::move(minimum));
    if (!passed(QualityShort(reduced)))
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
    const auto* base = QualityShort(minimum);
    if (base)
        for (size_t i = 0; i < minimum.Levels.size(); ++i)
            if (base->Activity[i] && (_techniques[i].Enable || _techniques[i].ScaledOff))
            {
                auto reduced = minimum;
                reduced.Levels[i] = Off;
                if (auto trial = tryProbe(reduced, "measure effect removal at the lowest reference preset")) return trial;
            }
    return {};
}

std::optional<Trial> Search::NextImageTrial(BistroBenchmarkData::RunJournal& journal, bool canInspect, bool canProbe,
    bool canConfirm)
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
    if (_imageReferenceIssued) return {};
    if (!_discoveryInterruptedByBudget)
        if (auto inspection = InspectNextImage(canInspect)) return inspection;
    if (Steps(_imageOwner).empty())
    {
        const bool exhausted = !_discoveryInterruptedByBudget && _discoveryProvider == _discoveryProviders.size();
        journal.Config(ownerPrefix + "Status", exhausted ? "no working reference SDK" : "reference discovery stopped by budget");
        return {};
    }
    std::vector<const Result*> candidates;
    for (const auto& [settings, result] : _short)
        if (settings.Owners[Post] == _imageOwner && SupportsImage(settings) &&
            !result.Reused && !FullRouteCovered(result))
            candidates.push_back(&result);
    const auto* best = SelectBest(candidates, true);
    if (canProbe)
    {
        if (_profile == Quality)
        {
            if (auto probe = NextImageQualityProbe()) return probe;
        }
        else if (!HasQueuedProbes()) AdvancePerformance(journal);
        if (auto probe = NextProbe(journal)) return probe;
    }
    if (!best || !canConfirm)
    {
        journal.Config(ownerPrefix + "Status", best ? "reference confirmation skipped by budget" :
            canProbe ? "no valid reference probe" : "reference FPS probe skipped by budget");
        return {};
    }
    _imageReferenceIssued = true;
    auto trial = Make(best->Settings, "confirm reference upscaler / trial " + std::to_string(best->Id), true);
    trial.Reference = true;
    trial.ExpectedRender = best->Render;
    trial.ExpectedPresentOwner = best->PresentOwner;
    trial.SourceTrial = best->Id;
    trial.SourcePass = best->PassId;
    trial.Comparison = ++_nextComparison;
    const auto prefix = "ReconstructionComparison." + std::to_string(trial.Comparison) + ".";
    journal.Config(prefix + "Mode", ModeName(trial.Settings.Preset));
    journal.Config(prefix + "Owner", std::to_string(_imageOwner));
    journal.Config(prefix + "ReferenceTrial", std::to_string(trial.Id));
    journal.Config(prefix + "Participant", std::to_string(trial.Id) + " " + std::to_string(trial.Settings.Provider));
    journal.Config(prefix + "Status", "confirming reference");
    return trial;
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

const Result* Search::QualityFinalist(const std::vector<Config>* alternatives, const Result* reductionBase) const
{
    std::vector<const Result*> candidates, covering;
    const auto* fullBase = reductionBase ? QualityFull(reductionBase->Settings, reductionBase) : nullptr;
    const double deficit = reductionBase ? (std::max)(0., 1000. / (fullBase ? fullBase->Fps : reductionBase->Fps) -
        1000. / Threshold[Quality]) : 0.;
    for (const auto& [settings, result] : _short)
    {
        if ((alternatives && std::find(alternatives->begin(), alternatives->end(), settings) == alternatives->end()) ||
            GateFps(result) < Threshold[Quality] * .96 || FullRouteCovered(result)) continue;
        if (std::any_of(_confirmed.begin(), _confirmed.end(), [&](const Result& full) {
                return full.Fps >= Threshold[Quality] && QualityOutranks(full, result);
            })) continue;
        const bool covers = reductionBase && GateFps(result) >= Threshold[Quality] &&
            1000. / reductionBase->Fps - 1000. / result.Fps >= deficit;
        (covers ? covering : candidates).push_back(&result);
    }
    return SelectBest(covering.empty() ? candidates : covering, true);
}

void Search::QueueQualityAlternative(Config settings, const std::string& source)
{
    settings = Canonical(std::move(settings));
    const auto choices = AtStep(settings, 0);
    for (const auto& choice : choices)
    {
        if (std::find(_quality.Alternatives.begin(), _quality.Alternatives.end(), choice) != _quality.Alternatives.end())
            continue;
        _quality.Alternatives.push_back(choice);
        if (!QualityFull(choice) && !_fullSettings.count(choice)) Schedule(choice, source, choice == settings);
    }
}

std::optional<Trial> Search::AdvanceQuality(BistroBenchmarkData::RunJournal& journal, bool canProbe)
{
    auto& progress = _quality;
    const double threshold = Threshold[Quality];
    const auto passes = [&](const Result* result) { return result && result->Fps >= threshold; };
    const auto bestFull = [&]()
    {
        std::vector<const Result*> candidates;
        for (const auto& config : progress.Alternatives)
            if (const auto* result = QualityFull(config); passes(result)) candidates.push_back(result);
        return SelectBest(candidates);
    };
    while (StepCount(-1) && progress.Stage != QualityStage::Done && !HasQueuedProbes())
    {
        switch (progress.Stage)
        {
        case QualityStage::High:
        case QualityStage::RaiseDetail:
        {
            const bool raising = progress.Stage == QualityStage::RaiseDetail;
            const auto& base = raising ? progress.Anchor : _high;
            size_t step = StepCount(-1) - 1, upper = StepCount(-1);
            std::optional<size_t> lower;
            for (;;)
            {
                std::vector<const Result*> passingProbes, passingRoutes, reserveProbes, reserveRoutes;
                for (auto candidate : AtStep(base, step))
                {
                    for (;;)
                    {
                        const auto* full = QualityFull(candidate);
                        const auto* sample = QualityShort(candidate);
                        if (full && !sample && canProbe && !_failedProbes.count(candidate))
                            Schedule(candidate, "compare confirmed Native AA on common windows", true,
                                full->PassId, full->Id);
                        if (!full && !sample && !_fullSettings.count(candidate) && !_failedProbes.count(candidate))
                        {
                            if (canProbe) Schedule(candidate, "find largest internal size for the full composition");
                            break;
                        }
                        if (sample) reserveProbes.push_back(sample);
                        if (full) reserveRoutes.push_back(full);
                        const auto* anchor = raising ? QualityFull(progress.Anchor) : nullptr;
                        const bool retainsEffects = !full ? false : anchor ?
                            std::equal(anchor->Activity.begin(), anchor->Activity.end(), full->Activity.begin(),
                                [](bool required, bool active) { return !required || active; }) : QualityComplete(*full);
                        if (full && passes(full) && retainsEffects)
                        {
                            passingRoutes.push_back(full);
                            break;
                        }
                        if (!full && sample && !_fullSettings.count(candidate) && GateFps(*sample) >= threshold * .96)
                        {
                            passingProbes.push_back(sample);
                            break;
                        }
                        if (raising || candidate.ProbeFrequency == Frequency::Off) break;
                        candidate.ProbeFrequency = Frequency::Off;
                    }
                }
                if (HasQueuedProbes()) return {};
                const auto* passingFull = SelectBest(passingRoutes);
                const auto* control = passingFull ? QualityShort(passingFull->Settings, passingFull) : nullptr;
                if (control) passingProbes.insert(passingProbes.begin(), control);
                const auto* passingProbe = SelectBest(passingProbes, true);
                if (passingProbe || passingFull)
                {
                    lower = step;
                    if (upper == step + 1)
                    {
                        if (passingProbe && passingProbe != control) return Confirm(*passingProbe);
                        progress.Anchor = passingFull->Settings;
                        progress.Stage = raising ? QualityStage::Reflections : QualityStage::Epic;
                        break;
                    }
                }
                else upper = step;
                if (lower) step = *lower + (upper - *lower) / 2;
                else if (step) step /= 2;
                else
                {
                    const auto* reserve = SelectBest(reserveRoutes);
                    if (!reserve) reserve = SelectBest(reserveProbes, true);
                    if (raising) { progress.Stage = QualityStage::Reflections; break; }
                    progress.Anchor = reserve ? reserve->Settings : _high;
                    progress.Stage = QualityStage::Fallback;
                    break;
                }
            }
            break;
        }
        case QualityStage::Done: return {};
        case QualityStage::Epic:
        {
            auto epic = progress.Anchor;
            const auto& high = *QualityFull(progress.Anchor);
            for (size_t i = 0; i < epic.Levels.size(); ++i)
                if (high.Activity[i] && PerformanceScale(i) && QualityValue(i, Epic) != QualityValue(i, High))
                    epic.Levels[i] = Epic;
            if (epic.Levels != progress.Anchor.Levels)
            {
                std::vector<const Result*> routes, passingProbes, probes;
                for (const auto& candidate : AtStep(epic, Step(epic)))
                {
                    if (const auto* full = QualityFull(candidate); passes(full) && QualityComplete(*full))
                    {
                        routes.push_back(full);
                    }
                    else if (const auto* sample = QualityShort(candidate))
                    {
                        probes.push_back(sample);
                        if (!FullRouteCovered(*sample) && GateFps(*sample) >= threshold * .96) passingProbes.push_back(sample);
                    }
                    else if (canProbe && !_fullSettings.count(candidate) && !_failedProbes.count(candidate))
                        Schedule(candidate, "all Epic at the confirmed High internal size");
                }
                if (HasQueuedProbes()) return {};
                if (const auto* bestProbe = SelectBest(passingProbes, true)) return Confirm(*bestProbe);
                if (const auto* bestRoute = SelectBest(routes)) progress.Anchor = bestRoute->Settings;
                else if (const auto* bestProbe = SelectBest(probes, true)) epic = bestProbe->Settings;
                if (epic.Levels != progress.Anchor.Levels)
                {
                    progress.Candidate = epic;
                    progress.Stage = QualityStage::Reduce;
                    break;
                }
            }
            progress.Stage = QualityStage::Reflections;
            break;
        }
        case QualityStage::Reduce:
        {
            if (!canProbe && progress.Alternatives.empty()) return {};
            if (progress.Alternatives.empty())
                for (size_t i = 0; i < progress.Candidate.Levels.size(); ++i)
                    if (progress.Candidate.Levels[i] == Epic)
                    {
                        auto next = progress.Candidate;
                        next.Levels[i] = High;
                        QueueQualityAlternative(next,
                            "measure Epic to High frame-time change for " + std::string(_techniques[i].Pass));
                    }
            if (HasQueuedProbes()) break;
            const auto* base = QualityShort(progress.Candidate);
            if (const auto* finalist = QualityFinalist(&progress.Alternatives, base)) return Confirm(*finalist);
            if (const auto* full = bestFull())
            {
                const auto* anchor = QualityFull(progress.Anchor);
                if (!anchor || SelectBest({anchor, full}) == full) progress.Anchor = full->Settings;
                progress.Alternatives.clear();
                progress.Stage = QualityStage::Reflections;
                break;
            }
            std::vector<const Result*> savings;
            for (const auto& config : progress.Alternatives)
                if (const auto* sample = QualityShort(config); sample && (!base || sample->Fps > base->Fps) &&
                    (savings.empty() || sample->Fps >= savings.front()->Fps))
                {
                    if (!savings.empty() && sample->Fps > savings.front()->Fps) savings.clear();
                    savings.push_back(sample);
                }
            progress.Alternatives.clear();
            const auto* saving = SelectBest(savings, true, true);
            if (saving && !(saving->Settings == progress.Anchor))
                progress.Candidate = saving->Settings;
            else progress.Stage = QualityStage::Reflections;
            break;
        }
        case QualityStage::Reflections:
        {
            if (!canProbe && progress.Alternatives.empty()) return {};
            if (progress.Alternatives.empty() && progress.Anchor.Levels[ProbeQuality] != Off)
                for (int frequency = int(Frequency::Epic); frequency >= int(progress.Anchor.ProbeFrequency); --frequency)
                    for (int capture : {progress.Anchor.ProbeCapture, 1 - progress.Anchor.ProbeCapture})
                    {
                        auto next = progress.Anchor;
                        next.ProbeFrequency = Frequency(frequency);
                        next.ProbeCapture = capture;
                        QueueQualityAlternative(next, "probe cadence and capture at confirmed spatial quality");
                    }
            if (HasQueuedProbes()) break;
            if (const auto* finalist = QualityFinalist(&progress.Alternatives)) return Confirm(*finalist);
            progress.Stage = QualityStage::Done;
            break;
        }
        case QualityStage::Fallback:
        {
            if (!canProbe && progress.Alternatives.empty()) return {};
            auto minimum = progress.Anchor;
            minimum.Levels = _minimum.Levels;
            minimum = Canonical(std::move(minimum));
            if (progress.Alternatives.empty())
            {
                auto medium = progress.Anchor;
                for (size_t i = 0; i < medium.Levels.size(); ++i)
                    if (PerformanceScale(i) && QualityValue(i, Medium) != QualityValue(i, High))
                    {
                        auto next = progress.Anchor;
                        next.Levels[i] = medium.Levels[i] = Medium;
                        QueueQualityAlternative(next, "reduce one technique after High failed at minimum internal size");
                    }
                QueueQualityAlternative(medium, "full Medium after High failed at minimum internal size");
                QueueQualityAlternative(minimum, "minimum active levels at minimum internal size");
            }
            if (HasQueuedProbes()) break;
            if (const auto* finalist = QualityFinalist(&progress.Alternatives)) return Confirm(*finalist);
            const auto* full = bestFull();
            progress.Alternatives.clear();
            if (full && QualityComplete(*full))
            {
                progress.Anchor = full->Settings;
                progress.Stage = std::find(full->Settings.Levels.begin(), full->Settings.Levels.end(), Off) !=
                    full->Settings.Levels.end() ? QualityStage::Restore : QualityStage::RaiseDetail;
                break;
            }
            std::vector<const Result*> reserveRoutes, reserveProbes;
            for (const auto& candidate : AtStep(minimum, Step(minimum)))
            {
                if (const auto* full = QualityFull(candidate)) reserveRoutes.push_back(full);
                else if (const auto* probe = QualityShort(candidate); probe && !FullRouteCovered(*probe))
                    reserveProbes.push_back(probe);
            }
            const auto* reserve = SelectBest(reserveRoutes);
            if (!reserve) reserve = SelectBest(reserveProbes, true);
            if (!reserve && _calibration) reserve = &*_calibration;
            if (reserve)
            {
                progress.Anchor = reserve->Settings;
                WriteRemovalEvidence(*reserve, journal);
                progress.Stage = QualityStage::Remove;
            }
            else progress.Stage = QualityStage::Done;
            break;
        }
        case QualityStage::Remove:
        case QualityStage::Restore:
            if (auto trial = AdjustQualityEffects(journal, canProbe)) return trial;
            break;
        }
    }
    return {};
}

std::optional<Trial> Search::AdjustQualityEffects(BistroBenchmarkData::RunJournal& journal, bool canProbe)
{
    auto& progress = _quality;
    const auto probe = [&](const Config& settings, const Result* parent, const std::string& reason)
        -> std::optional<Trial>
    {
        if (!canProbe || _failedProbes.count(settings) || !_dispatched.insert(settings).second) return {};
        auto trial = Make(settings, reason, false);
        trial.RequireLive = true;
        if (parent)
        {
            trial.SourceTrial = parent->Id;
            trial.SourcePass = parent->PassId;
        }
        return trial;
    };

    const auto* full = QualityFull(progress.Anchor);
    if (full && full->Fps >= Threshold[Quality]) progress.Stage = QualityStage::Restore;
    const bool restoring = progress.Stage == QualityStage::Restore;
    const auto* control = restoring ? full : QualityShort(progress.Anchor);
    if (!control)
    {
        if (auto trial = probe(progress.Anchor, full, "measure the Native effect-removal control")) return trial;
        progress.Stage = QualityStage::Done;
        return {};
    }

    const auto* parent = control;
    for (size_t i = 0; i < control->Settings.Levels.size(); ++i)
    {
        if (!_techniques[i].Enable && !_techniques[i].ScaledOff) continue;
        auto settings = parent->Settings;
        if (restoring)
        {
            if (settings.Levels[i] != Off || _minimum.Levels[i] == Off) continue;
            settings.Levels[i] = _minimum.Levels[i];
            if (i == ProbeQuality)
            {
                settings.ProbeFrequency = _minimum.ProbeFrequency;
                settings.ProbeCapture = _minimum.ProbeCapture;
            }
        }
        else
        {
            if (!parent->Activity[i] || settings.Levels[i] == Off) continue;
            settings.Levels[i] = Off;
        }
        settings = Canonical(std::move(settings));
        if (settings == parent->Settings) continue;
        if (restoring && _fullSettings.count(settings)) continue;
        const auto* sample = QualityShort(settings);
        if (!sample)
        {
            const auto reason = std::string(restoring ? "restore " : "remove ") + _techniques[i].Pass;
            if (auto trial = probe(settings, parent, reason))
            {
                if (restoring) trial->Candidate = CandidateClass::RaiseQuality;
                return trial;
            }
            continue;
        }
        if (restoring)
        {
            if (GateFps(*sample) >= Threshold[Quality] && sample->Activity[i] &&
                std::equal(parent->Activity.begin(), parent->Activity.end(), sample->Activity.begin(),
                    [](bool required, bool active) { return !required || active; }))
                parent = sample;
        }
        else
        {
            if (const auto* measured = QualityFull(settings); measured && measured->Fps >= Threshold[Quality])
            {
                progress.Anchor = settings;
                progress.Stage = QualityStage::Restore;
                return {};
            }
            if (GateFps(*sample) >= Threshold[Quality] && !FullRouteCovered(*sample)) return Confirm(*sample);
            if (sample->Fps > parent->Fps)
            {
                progress.Anchor = settings;
                WriteRemovalEvidence(*sample, journal);
                return {}; // Revisit previously unhelpful removals on the faster base.
            }
        }
    }
    if (restoring && parent != control)
    {
        auto trial = Confirm(*parent);
        trial.Candidate = CandidateClass::RaiseQuality;
        return trial;
    }
    progress.Stage = restoring ? QualityStage::RaiseDetail : QualityStage::Done;
    return {};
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

void Search::ReducePerformanceQuality(const Result* full)
{
    _performance.Stage = PerformanceStage::Reduce;
    _performance.RemainingDeficit = full ? 1000. / full->Fps - 1000. / Threshold[Performance] : 0;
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
    while (_pending.empty() && progress.Full.empty())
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
            {
                progress.Stage = PerformanceStage::NeighborHigh;
                if (_tuningImage) break;
                if (!_fullSettings.count(next))
                {
                    progress.Full.push_back({next, "confirm High / trial " + std::to_string(result->Id), result->Id, result->PassId});
                    progress.ConfirmingHigh = true;
                }
                else
                {
                    const auto* full = QualityFull(next);
                    if (!full || full->Fps < Threshold[Performance]) ReducePerformanceQuality(full);
                    else progress.Quality = full->Settings;
                }
            }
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
            const double deficit = (std::max)(progress.RemainingDeficit, 1000. / base.Fps - 1000. / Threshold[Performance]);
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
                    const bool covers = passes(result) && gain >= progress.RemainingDeficit;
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
                if (progress.RemainingDeficit > 0)
                    progress.RemainingDeficit = (std::max)(0., progress.RemainingDeficit - bestSaving);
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
    if (_profile == Quality && _stageAnchor && config.Preset == _stageAnchor->Settings.Preset)
        trial.ExpectedRender = _stageAnchor->Render;
    return trial;
}

void Search::Schedule(Config config, const std::string& source, bool priority, std::int64_t sourcePass, size_t sourceTrial,
    bool singleTransfer, bool postComparison)
{
    config = Canonical(std::move(config));
    InheritNativeHybrid(config, sourceTrial);
    if (RemotePhase() && !_tuningImage && ((!RemoteUpscaled() && !UsesStagePeer(config)) || !PreservesStageAssignments(config))) return;
    if (!ApplyLockedImage(config) || !SupportsImage(config) || !_scheduled.insert(config).second) return;
    auto trial = Make(config, source, false);
    trial.RequireLive = _tuningImage || RemotePhase();
    trial.PostComparison = postComparison;
    trial.SourceTrial = sourceTrial;
    trial.SourcePass = sourcePass;
    EstimateTransfers(trial);
    if (singleTransfer)
    {
        trial.Candidate = CandidateClass::Priority;
        _singleTransfers.push_back(std::move(trial));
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
    if (!ApplyLockedImage(config) || !SupportsImage(config) || (!RemoteUpscaled() && !UsesStagePeer(config)) ||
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
            (!RemoteUpscaled() && after.Owners[i] != _stagePeer) ||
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
    if (!(Canonical(config) == config)) return 0;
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

    const bool fromHybrid = _nativeHybrid && _nativeHybrid->Confirmed && _nativeHybridFamily.count(base.Settings);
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
        WonWindows(second->CommonWindowFrameMs, control->CommonWindowFrameMs) == CommonPlacementWindowCount)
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
        if (result.Fps > sample.Fps) it->second = 0;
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
        using Journal = BistroBenchmarkData::RunJournal;
        journal.TrialField(trial.Id, "MatchedTransfer", work + " @ GPU " + std::to_string(peer) +
            " / common windows vs trial " + std::to_string(sample.Id) + " / mean frame savings ms " +
            Journal::Number(controlMs - movedMs) + " / faster in " + std::to_string(faster) + " of " +
            std::to_string(sample.CommonWindowFrameMs.size()) + " windows");
        if (!sample.Reused && !result.Reused)
        {
            const bool wonAll = roles.size() == 1 && faster == CommonPlacementWindowCount &&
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
        if (config.Owners[i] < 0 || (!RemoteUpscaled() && config.Owners[i] != _stagePeer)) continue;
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
    if (_nativeHybrid && _nativeHybrid->Confirmed && _nativeHybridFamily.count(result.Settings))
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
    const bool hybridConfirmation = _nativeHybrid && _nativeHybrid->Confirmed && result.Id == _nativeHybrid->Full;
    if (!result.Valid || result.Reused || result.MixedOwners || !result.Remote ||
        (!result.CommonPlacementsConsumed && !hybridConfirmation) ||
        GateFps(result) < TargetFps[Quality]) return;

    if (!qualityIncrease && !hybridConfirmation && !WinsAtAnchorQuality(result)) return;

    const auto* previous = PlacementSample(_qualityUpgradeParent);
    if (!previous && _nativeHybrid && _nativeHybrid->Confirmed && _qualityUpgradeParent == _nativeHybrid->Full)
    {
        const auto confirmed = std::find_if(_confirmed.begin(), _confirmed.end(),
            [&](const Result& sample) { return sample.Id == _qualityUpgradeParent; });
        if (confirmed != _confirmed.end()) previous = &*confirmed;
    }
    if (previous && !Better(result, *previous, false, true)) return;
    _qualityUpgradeParent = result.Id;
    const auto& config = result.Settings;
    const auto source = " on measured placement / trial " + std::to_string(result.Id);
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
    const bool consumed = result.Remote && (RemoteUpscaled() || UsesStagePeer(config));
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
                if (!CanAddWorkOn(peer)) continue;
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
        if (config.Owners[AO] == _stagePeer && !config.RemoteAOFilter)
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

bool Search::QualityOutranks(const Result& full, const Result& sample) const
{
    const auto& a = full.Settings;
    const auto& b = sample.Settings;
    if (a.Provider != b.Provider || a.Preset != b.Preset || full.Activity != sample.Activity) return false;
    if (full.Render != sample.Render && (a.ProbeFrequency != b.ProbeFrequency || a.ProbeCapture != b.ProbeCapture)) return false;
    return QualityImageRank(full) > QualityImageRank(sample);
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
    std::vector<const Result*> candidates;
    for (const auto& result : _confirmed)
        if (result.Settings.Mode() == (upscaled ? ImageMode::Upscaled : ImageMode::NativeAA) && result.Remote == remote)
            candidates.push_back(&result);
    return SelectBest(candidates);
}

const Result* Search::Winner() const
{
    const auto* native = ModeLeader(false);
    const auto* upscaled = ModeLeader(true);
    return upscaled && (!native || Better(*upscaled, *native)) ? upscaled : native;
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
