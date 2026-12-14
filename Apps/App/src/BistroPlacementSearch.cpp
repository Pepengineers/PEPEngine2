#include "BistroSearchShared.h"
#include "BistroParticleBudget.h"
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
#include <stdexcept>
#include <ostream>
#include <utility>

namespace BistroPlacement
{

const SearchDefinition& DefinitionFor(Profile profile)
{
    switch (profile)
    {
    case Quality: return QualityDefinition;
    case Performance: return PerformanceDefinition;
    }
    throw std::invalid_argument("Unknown Bistro search profile");
}

namespace
{
constexpr Preset ImageOrder[]{Preset::UltraPerformance, Preset::Performance, Preset::Balanced,
    Preset::Quality, Preset::UltraQuality, Preset::UltraQualityPlus};
constexpr std::array UpscaleComparisonProviders{Provider::DLSS, Provider::FSR, Provider::XeSS, Provider::NIS};
constexpr size_t CommonPlacementWindowCount = 4;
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
    case TrialFailure::EstimatedTooSlow: return u8"Р В РЎвЂ”Р РЋР вЂљР В РЎвЂўР В РЎвЂ”Р РЋРЎвЂњР РЋРІР‚В°Р В Р’ВµР В Р вЂ¦ Р В РЎвЂ”Р В РЎвЂў Р В РЎвЂўР РЋРІР‚В Р В Р’ВµР В Р вЂ¦Р В РЎвЂќР В Р’Вµ";
    }
    return "";
}

TrialPurpose Trial::Purpose() const
{
    if (InspectImage) return TrialPurpose::SdkAvailability;
    return Full ? TrialPurpose::FullRoute : TrialPurpose::Probe;
}

void Config::WriteCacheKey(std::ostream& key) const
{
    key << Provider << ' ' << Preset << ' ' << int(ProbeFrequency) << ' ' << ProbeCapture << ' ' << ProbeDelivery << ' ' << RemoteAOFilter;
    for (auto level : Levels) key << ' ' << int(level);
    if (Density != Epic) key << " density " << int(Density);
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

void SearchStrategy::Start(ConsoleModule& console, Size output, std::vector<int> adapters, bool remote,
    bool fixedWaterSubsteps, bool usesSkinningPreset, const std::set<std::wstring>& shadowFixtures, BistroBenchmarkData::RunJournal& journal,
    bool allowUpscalers, std::map<int, int> preferredProviders, PlacementSupport support)
{
    _adapters = std::move(adapters);
    _support = std::move(support);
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
                _warmupQueue.push_back(config);
            }
            if (!_allowUpscalers) continue;
            for (const auto provider : UpscaleComparisonProviders)
                for (auto it = std::rbegin(ImageOrder); it != std::rend(ImageOrder); ++it)
                    if (CanRequestMode(int(provider), int(*it)))
                    {
                        config.Provider = int(provider);
                        config.Preset = int(*it);
                        _warmupQueue.push_back(config);
                    }
        }
    }
    if (_adapters.empty() && _remote)
        journal.Config("MultiGPU.Reason", "no secondary GPU available");
}

ConsoleVariablePatch SearchStrategy::Patch(const Config& config) const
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

unsigned SearchStrategy::ParticlePopulation(Level level) const
{
    return level == Off ? 0u : BistroParticles::GetBudget(QualityValue(size_t(TechniqueId::Particles), level));
}

bool SearchStrategy::BeginPhase(SearchPhase phase, int peer)
{
    _phase = phase;
    _stagePeer = peer;
    _short.clear();
    _dispatched.clear();
    _rechecks.clear();
    _recheckAttempts.clear();
    _transferAnchor.reset();
    return (!Upscaled() || _allowUpscalers) && StartPhase();
}

void SearchStrategy::Record(const Trial& trial, const Result& result, Journal& journal, TrialFailure rejection)
{
    if (!AllowsAutomaticReconstruction(result.Settings.Provider, result.Settings.Preset)) return;
    FinishTransferScene(trial, result);
    RecordTrial(trial, result, journal, rejection);
}

bool SearchStrategy::UsesStagePeer(const Config& config) const
{
    return std::find(config.Owners.begin(), config.Owners.end(), _stagePeer) != config.Owners.end();
}

void SearchStrategy::ReportTransfer(BistroBenchmarkData::RunJournal& journal, const std::string& prefix,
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

const Result* SearchStrategy::PlacementSample(size_t id) const
{
    const auto found = std::find_if(_short.begin(), _short.end(), [id](const auto& entry) { return entry.second.Id == id; });
    return found == _short.end() ? nullptr : &found->second;
}

const Result& SearchStrategy::WithExtraWindows(const Result& result) const
{
    const auto found = _rechecks.find(result.Id);
    return found == _rechecks.end() ? result : found->second;
}

bool SearchStrategy::FullRouteCovered(const Result& sample) const
{
    if (_failedFullRoutes.count({sample.ConfirmationSettings, sample.Render, sample.PresentOwner})) return true;
    for (const auto& result : _confirmed)
        if (result.Settings == sample.ConfirmationSettings && SameMeasuredRoute(result, sample)) return true;
    return false;
}

Trial SearchStrategy::Confirm(const Result& result)
{
    const auto source = ConfirmationSource(result);
    auto trial = Make(result.ConfirmationSettings, source + std::to_string(result.Id), true);
    trial.SourceTrial = result.Id;
    trial.SourcePass = result.PassId;
    trial.ExpectedRender = result.Render;
    trial.ExpectedPresentOwner = result.PresentOwner;
    return trial;
}

bool SearchStrategy::SameMeasuredRoute(const Result& a, const Result& b)
{
    return a.Settings == b.Settings && a.Output == b.Output && a.Render == b.Render && a.PresentOwner == b.PresentOwner;
}

const Result* SearchStrategy::FindFull(const Config& settings, const Result* route) const
{
    std::vector<const Result*> candidates;
    for (const auto& result : _confirmed)
        if (result.Settings == settings && (!route || SameMeasuredRoute(result, *route))) candidates.push_back(&result);
    return SelectBest(candidates);
}

const Result* SearchStrategy::FindShort(const Config& settings, const Result* route, size_t trialId) const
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

std::optional<Trial> SearchStrategy::NextWarmup()
{
    if (_warmupQueue.empty()) return {};
    auto settings = std::move(_warmupQueue.front());
    _warmupQueue.pop_front();
    auto trial = Make(settings, "verify reconstruction on the requested Post adapter before timed search", false);
    trial.RequireLive = trial.InspectImage = true;
    return trial;
}

void SearchStrategy::RecordWarmup(const Trial& trial, std::optional<Size> render)
{
    if (render)
        _imageModes.emplace(std::make_tuple(trial.Settings.Owners[Post], trial.Settings.Provider, trial.Settings.Preset), *render);
}

bool SearchStrategy::PreservesLevels(const Config& settings, const Result* floor)
{
    if (!floor) return true;
    for (size_t i = 0; i < floor->Activity.size(); ++i)
        if (floor->Activity[i] && settings.Levels[i] < floor->Settings.Levels[i]) return false;
    return !floor->Activity[ProbeQuality] || settings.ProbeFrequency >= floor->Settings.ProbeFrequency;
}

std::optional<Trial> SearchStrategy::Probe(const Config& config, std::string source, const Result* parent)
{
    const auto settings = Canonical(config);
    const auto mode = _imageModes.find({settings.Owners[Post], settings.Provider, settings.Preset});
    if (mode == _imageModes.end()) return {};
    if (RemotePhase())
    {
        const auto* single = BestReference(Upscaled());
        const bool fullLow = _profile == Performance && settings.Levels == _minimum.Levels && settings.Density == Low;
        if (!PreservesLevels(settings, parent) || (!fullLow && !PreservesLevels(settings, single)) ||
            (_profile != Performance && Upscaled() && !PreservesLevels(settings, ModeLeader(false))) ||
            !AcceptRemoteProbe(settings, mode->second, parent, single)) return {};
    }
    if (!_dispatched.insert(settings).second) return {};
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

std::vector<std::pair<Size, Config>> SearchStrategy::ImageModes(const Config& layout, ImageMode image) const
{
    const int owner = layout.Owners[Post];
    const auto preferred = _preferredProviders.find(owner);
    const int branded = preferred != _preferredProviders.end() ? preferred->second : -1;
    const auto pixels = [](Size size) { return uint64_t(size.first) * size.second; };
    std::vector<std::pair<Size, Config>> modes;
    for (const auto& [mode, render] : _imageModes)
    {
        const auto [device, provider, preset] = mode;
        if (device != owner || ReconstructionMode(provider, preset) != image) continue;
        auto config = layout;
        config.Provider = provider;
        config.Preset = preset;
        modes.emplace_back(render, config);
    }
    std::stable_sort(modes.begin(), modes.end(), [&](const auto& a, const auto& b) {
        return std::tuple{pixels(a.first), a.second.Provider == branded, ImageRank(a.second.Preset)} >
            std::tuple{pixels(b.first), b.second.Provider == branded, ImageRank(b.second.Preset)};
    });
    return modes;
}

bool SearchStrategy::AtMaximumDetail(const Result& result) const
{
    if (!CompleteComposition(result)) return false;
    for (size_t i = 0; i < result.Activity.size(); ++i)
        if (result.Activity[i] && HasAdjustableLevels(i) && _values[i][result.Settings.Levels[i]] != _values[i][Epic])
            return false;
    return !result.Activity[ProbeQuality] || result.Settings.ProbeFrequency ==
        GDX12ReflectionSchedule::CanonicalFrequency(Frequency::Epic, result.Settings.Levels[ProbeQuality]);
}

bool SearchStrategy::CurrentFrame(const Config& config) const
{
    for (size_t role = 0; role < config.Sync.size(); ++role)
        if (config.Owners[role] >= 0 && !_placements[role].Modes.empty() &&
            config.Sync[role] != _placements[role].Modes.front()) return false;
    return config.ProbeDelivery == 0;
}

std::optional<Trial> SearchStrategy::RecheckFinalist(const Result& sample)
{
    if (_rechecks.count(sample.Id) || !_recheckAttempts.insert(sample.Id).second) return {};
    auto trial = Make(sample.Settings, "remeasure finalist on additional route windows", false);
    trial.PlacementRecheck = trial.RequireLive = true;
    trial.SourceTrial = sample.Id;
    trial.SourcePass = sample.PassId;
    trial.ExpectedRender = sample.Render;
    trial.ExpectedPresentOwner = sample.PresentOwner;
    return trial;
}

Config SearchStrategy::EffectiveSettings(Config config) const
{
    for (size_t i = 0; i < config.Levels.size(); ++i)
    {
        auto& level = config.Levels[i];
        if (level != Off && (_values[i][level] < 0 || _values[i][level] == _values[i][High])) level = High;
    }
    return config;
}

Config SearchStrategy::Canonical(Config config) const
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

bool SearchStrategy::KeepsComposition(const Config& config) const
{
    for (size_t i = 0; i < _available.size(); ++i)
        if (_available[i] && config.Levels[i] == Off) return false;
    return true;
}

void SearchStrategy::ObserveComposition(const Result& result)
{
    const auto primary = _support.Unsupported.find(-1);
    for (size_t i = 0; i < result.Settings.Levels.size(); ++i)
        if (result.Settings.Levels[i] == Off && (primary == _support.Unsupported.end() || !primary->second[i])) return;
    auto& available = _modeActivity[result.Settings.Upscaled()];
    for (size_t i = 0; i < _available.size(); ++i)
    {
        _available[i] |= result.Activity[i];
        available[i] |= result.Activity[i];
    }
}

std::optional<std::vector<ReferenceSeed>> SearchStrategy::TakeReferenceUpdate()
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

Trial SearchStrategy::Make(const Config& config, std::string source, bool full)
{
    assert(AllowsAutomaticReconstruction(config.Provider, config.Preset));
    Trial trial{++_nextId, config, std::move(source), full, full};
    return trial;
}

bool SearchStrategy::HasQualityScale(size_t i) const
{
    return _values[i][Medium] != _values[i][High] || _values[i][High] != _values[i][Epic];
}

bool SearchStrategy::HasAdjustableLevels(size_t i) const
{
    return !_fixedQuality[i] && (HasQualityScale(i) || (_values[i][Low] >= 0 && _values[i][Low] != _values[i][High]));
}

bool SearchStrategy::HighMajority(const Config& config, const std::array<bool, std::size(Techniques)>& active) const
{
    size_t high = 0, medium = 0;
    for (size_t i = 0; i < active.size(); ++i)
        if (active[i] && HasAdjustableLevels(i))
        {
            high += config.Levels[i] >= High;
            medium += config.Levels[i] == Medium || config.Levels[i] == Low;
        }
    return high > medium;
}

bool SearchStrategy::CompleteComposition(const Result& result) const
{
    const auto& available = _modeActivity[result.Settings.Upscaled()];
    for (size_t i = 0; i < available.size(); ++i)
        if (available[i] && !result.Activity[i]) return false;
    return true;
}

const Result* SearchStrategy::SelectBest(const std::vector<const Result*>& candidates, bool shortWindow, bool preferDetail) const
{
    const Result* best = nullptr;
    for (const auto* result : candidates)
        if (!best || Better(*result, *best, preferDetail, shortWindow)) best = result;
    return best;
}

std::vector<PresetChoice> SearchStrategy::Report(BistroBenchmarkData::RunJournal& journal, std::string_view reason) const
{
    std::vector<PresetChoice> presets;
    const auto* selected = Winner();
    if (selected) journal.Config("SelectedImage", selected->Settings.Upscaled() ? "Upscaled" : "Native");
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
        const auto mode = SelectReport(upscaled, selected);
        const auto* best = mode.Leader;
        const auto* reference = mode.Reference;
        const auto* remote = mode.Remote;
        ReportResult(journal, prefix, best);
        if (mode.LowSingle)
        {
            ReportResult(journal, prefix + "LowSingle.", mode.LowSingle);
            if (mode.LowRemote)
            {
                ReportResult(journal, prefix + "LowMulti.", mode.LowRemote);
                journal.Config(prefix + "LowFpsGainPct",
                    BistroBenchmarkData::RunJournal::Number(100 * (mode.LowRemote->Fps / mode.LowSingle->Fps - 1)));
            }
        }
        if (mode.Rejection) journal.Config(prefix + "RankingCriterion", mode.Rejection);
        if (!upscaled)
        {
            native = best;
            if (!native)
            {
                journal.Config(prefix + "Reason", "no Native AA full route confirmed");
                const auto* nearest = _nearest[false] ? &*_nearest[false] : nullptr;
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
        if (best)
        {
            auto patch = Patch(best->Settings);
            AppendPreset(patch, *best);
            presets.push_back({upscaled, prefix, std::move(patch), best->PassId});
        }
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
                if (mode.ReportGain)
                    journal.Config(prefix + "MeasuredFpsGainPct",
                        BistroBenchmarkData::RunJournal::Number(100 * (remote->Fps / reference->Fps - 1)));
                const auto* comparable = mode.SameImage ? reference : nullptr;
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
        journal.Config(prefix + "RejectedProbes", std::to_string(_rejected[upscaled]));
        journal.Config(prefix + "StopReason", reason);
    }
    return presets;
}

void SearchStrategy::ReportResult(BistroBenchmarkData::RunJournal& journal, const std::string& prefix, const Result* r, bool confirmed) const
{
    journal.Config(prefix + "Status", !r ? "no confirmed result" : !confirmed ? "measured on short windows" :
        ResultStatus(*r));
    if (!r) return;
    journal.Config(prefix + "Trial", std::to_string(r->Id));
    if (r->PassId) journal.Config(prefix + "PassId", std::to_string(r->PassId));
    ReportMetrics(journal, prefix, *r);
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
    journal.Config(prefix + "ReflectionPreference", ReflectionPreference());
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
