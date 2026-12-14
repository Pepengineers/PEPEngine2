#pragma once

#include "Graph/QueueSubmission.h"
#include "Engine.Core/ConsoleModule.h"
#include "Engine.RendererDX12/GDX12ReflectionSchedule.h"
#include "Engine.RendererDX12/GDX12Quality.h"
#include "Engine.RendererDX12/GDX12Reconstruction.h"
#include <cstdint>
#include <array>
#include <chrono>
#include <deque>
#include <iosfwd>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

namespace BistroBenchmarkData { class RunJournal; }
namespace BistroRender { class QueueSubmission; }

namespace BistroPlacement
{
using Size = std::pair<unsigned, unsigned>;

enum class TechniqueId : size_t
{
    AmbientOcclusion = 0, Grass = 1, Wind = 2, Particles = 3, Water = 4, VolumetricClouds = 5,
    ReflectionProbes = 6, ScreenSpaceReflections = 7, DepthOfField = 8, MotionBlur = 9, Atmosphere = 10,
    Sky = 11, Skinning = 12, Hud = 13, Canvas = 14, Trees = 15, CloudPicture = 16,
    SunShadows = 17, LocalShadows = 18, Count = 19
};
using UnsupportedTechniques = std::array<const char*, size_t(TechniqueId::Count)>;
UnsupportedTechniques QueryUnsupportedTechniques(GDX12Device&);

struct PlacementSupport
{
    std::map<int, UnsupportedTechniques> Unsupported;
    std::set<int> MissingSceneReplica;
    std::set<std::pair<int, int>> UnsupportedSharedBuffers;
    bool CanSampleCloudPicture = true;
};

struct Technique
{
    TechniqueId Id;
    const wchar_t* Enable;
    const wchar_t* Quality;
    const char* Pass;
    bool ScaledOff = false;
};

inline constexpr Technique Techniques[]{
    {TechniqueId::AmbientOcclusion, L"Render.AO.Enabled", L"Render.AO.Quality", "AO"},
    {TechniqueId::Grass, L"Render.Grass.Enabled", L"Render.Grass.Quality", "grass"},
    {TechniqueId::Wind, L"Render.Wind.Enabled", L"Render.Wind.Quality", "wind"},
    {TechniqueId::Particles, L"Render.Particles.Enabled", L"Render.Particles.Quality", "particle"},
    {TechniqueId::Water, L"Render.Water.Enabled", L"Render.Water.Quality", "water"},
    {TechniqueId::VolumetricClouds, L"Render.Sky.Clouds.Enabled", L"Render.Sky.Clouds.Quality", "volumetric clouds"},
    {TechniqueId::ReflectionProbes, L"Render.ReflectionProbes.Enabled", L"Render.ReflectionProbes.Quality", "reflection probes"},
    {TechniqueId::ScreenSpaceReflections, L"Render.SSR.Enabled", L"Render.SSR.Quality", "SSR"},
    {TechniqueId::DepthOfField, L"Render.DOF.Enabled", L"Render.DOF.Quality", "DoF"},
    {TechniqueId::MotionBlur, L"Render.MotionBlur.Enabled", L"Render.MotionBlur.Quality", "motion blur"},
    {TechniqueId::Atmosphere, L"Render.Sky.Atmosphere.Enabled", L"Render.Sky.Atmosphere.Quality", "atmosphere"},
    {TechniqueId::Sky, L"Render.Sky.SkyBox.Enabled", L"Render.Sky.SkyBox.Quality", "sky"},
    {TechniqueId::Skinning, L"Render.Skinning.Enabled", L"Render.Skinning.Quality", "skin deformation"},
    {TechniqueId::Hud, L"Render.GameHUD.Enabled", L"Render.GameHUD.Quality", "HUD"},
    {TechniqueId::Canvas, nullptr, L"Render.WorldCanvas.Quality", "canvas"},
    {TechniqueId::Trees, nullptr, L"Render.Tree.Quality", "Linden"},
    {TechniqueId::CloudPicture, L"Render.CloudPicture.Enabled", L"Render.CloudPicture.Quality", "cloud picture"},
    {TechniqueId::SunShadows, nullptr, L"Render.Shadows.Sun.Resolution", "sun shadow", true},
    {TechniqueId::LocalShadows, nullptr, L"Render.Shadows.Local.Resolution", "local shadow", true},
};
static_assert([] {
    if (std::size(Techniques) != size_t(TechniqueId::Count)) return false;
    for (size_t i = 0; i < std::size(Techniques); ++i)
        if (size_t(Techniques[i].Id) != i) return false;
    return true;
}());

struct Placement
{
    std::wstring Variable;
    std::string Owner;
    std::wstring Sync;
    std::vector<int> Modes;
};

inline const Placement Placements[]{
    {L"Render.AO.Adapter", "AOAdapter", L"Render.AO.CrossSync", {1, 0}},
    {L"Render.LightGrid.Adapter", "LightGridAdapter"},
    {L"Render.Particles.Adapter", "ParticleAdapter", L"Render.Particles.CrossSync", {1, 0, 2, 3}},
    {L"Render.Water.Adapter", "WaterAdapter", L"Render.Water.CrossSync", {1, 0, 2}},
    {L"Render.Wind.Adapter", "GrassWindAdapter", L"Render.Wind.CrossSync", {1, 0}},
    {L"Render.CloudPicture.Adapter", "CloudPictureAdapter", L"Render.CloudPicture.CrossSync", {1, 0, 2}},
    {L"Render.Sky.SkyView.Adapter", "SkyViewAdapter", L"Render.Sky.SkyView.CrossSync", {1, 0, 3}},
    {L"Render.Sky.AerialPerspective.Adapter", "AerialPerspectiveAdapter", L"Render.Sky.AerialPerspective.CrossSync", {1}},
    {L"Render.WBOIT.Adapter", "TransparencyAdapter"},
    {L"Render.WorldCanvas.Atrium.Adapter", "AtriumCanvasAdapter", L"Render.WorldCanvas.Atrium.CrossSync", {1, 0}},
    {L"Render.WorldCanvas.Terrace.Adapter", "TerraceCanvasAdapter", L"Render.WorldCanvas.Terrace.CrossSync", {1, 0}},
    {L"Render.Post.Adapter", "PostAdapter"},
    {L"Render.GameHUD.Adapter", "GameHUDAdapter"},
    {L"Render.Shadows.Sun.Adapter", "SunShadowAdapter", L"Render.Shadows.Sun.CrossSync", {1, 3}},
    {L"Render.Sky.Clouds.Adapter", "VolumetricCloudsAdapter"},
};
inline constexpr size_t AO = 0, Water = 3, Wind = 4, CloudPicture = 5, Transparency = 8,
                        Post = 11, HUD = 12, SunShadow = 13, Clouds = 14;
inline constexpr size_t FirstProbe = std::size(Placements);
inline constexpr auto WaterQuality = size_t(TechniqueId::Water);
inline constexpr auto ProbeQuality = size_t(TechniqueId::ReflectionProbes);
inline constexpr auto SSRQuality = size_t(TechniqueId::ScreenSpaceReflections);
inline constexpr auto SkinningQuality = size_t(TechniqueId::Skinning);
inline constexpr auto SunShadowQuality = size_t(TechniqueId::SunShadows);
inline constexpr auto LocalShadowQuality = size_t(TechniqueId::LocalShadows);

enum Level { Off, Low, Medium, High, Epic };
enum Profile { Performance, Quality };
struct CpuDensity
{
    int People, Foxes, Physics;
};
inline constexpr CpuDensity Densities[]{{3, 1, 1}, {5, 2, 2}, {8, 4, 3}, {10, 5, 4}};
inline constexpr bool MeetsPerformance(double fps, double p95) { return fps >= 60. && p95 > 0. && p95 <= 20.; }
using Frequency = GDX12ReflectionSchedule::Frequency;
inline constexpr double Threshold[]{60, 28};
inline constexpr double TargetFps[]{60, 30};
inline constexpr const char* ProfileName[]{"Performance", "Quality"};

enum class SearchPhase : unsigned { LocalNative, LocalUpscaled, RemoteNative, RemoteUpscaled };
enum class ImageMode { NoAA, NativeAA, Upscaled };
inline constexpr ImageMode ReconstructionMode(int provider, int preset)
{
    if (provider == int(GDX12UpscalerProvider::Native)) return ImageMode::NoAA;
    return preset == int(GDX12UpscalerQuality::NativeAA) ||
        (provider == int(GDX12UpscalerProvider::TAA) && preset == int(GDX12UpscalerQuality::Default))
        ? ImageMode::NativeAA : ImageMode::Upscaled;
}
inline constexpr bool AllowsAutomaticReconstruction(int provider, int preset)
{
    return provider != int(GDX12UpscalerProvider::TAA) || ReconstructionMode(provider, preset) == ImageMode::NativeAA;
}
const char* ImageModeName(ImageMode mode);
inline constexpr bool IsRemote(SearchPhase phase)
{
    return phase == SearchPhase::RemoteNative || phase == SearchPhase::RemoteUpscaled;
}
inline constexpr bool IsUpscaled(SearchPhase phase)
{
    return phase == SearchPhase::LocalUpscaled || phase == SearchPhase::RemoteUpscaled;
}

enum class TrialFailure
{
    None, OutputUnavailable, PostAdapterUnavailable, ImageModeUnavailable, DifferentInternalResolution,
    CloudTextureUnavailable, FrameGenerationActive, NoReconstructionFrame, ReconstructionFailed, DisplayChanged,
    FrameConfigurationChanged, PostAdapterChanged, RenderSettingsChanged, IncompleteCoverage, UnexpectedCrossGpuWork,
    NoRenderedSamples, ReflectionDeadlineMissed, RemotePublicationStalled, SdkBudget, MeasurementBudget, FullRouteReserve,
    SubmissionMissing, EstimatedTooSlow, PresentationChanged, PostPresentationUnavailable, MemoryBudget
};
const char* ReasonText(TrialFailure reason);

enum class TrialPurpose { Calibration, Probe, FullRoute, SdkAvailability, Reference, ChallengerProbe, ChallengerFullRoute };
const char* PurposeName(TrialPurpose purpose);

enum class CandidateClass { Default, Scheduled, Priority, MeasuredRefinement, Mixed, NativeAA, RaiseQuality };
const char* CandidateClassName(CandidateClass candidate);

struct Config
{
    int Provider = 0, Preset = 0;
    Level Density = Epic;
    ImageMode Mode() const { return ReconstructionMode(Provider, Preset); }
    bool Upscaled() const { return Mode() == ImageMode::Upscaled; }
    std::array<Level, std::size(Techniques)> Levels{};
    std::vector<int> Owners;
    std::vector<int> Sync;
    Frequency ProbeFrequency = Frequency::Low;
    int ProbeCapture = 1, ProbeDelivery = 0;
    bool RemoteAOFilter = false;
    bool LocalProjectedWind = false;
    bool SingleRemoteSunCascade = false;
    auto PlacementKey() const { return std::make_tuple(Owners, Sync, ProbeDelivery, RemoteAOFilter, SingleRemoteSunCascade); }
    void WriteCacheKey(std::ostream& key) const;

    bool operator<(const Config& rhs) const
    {
        return std::tie(Provider, Preset, Density, Levels, Owners, Sync, ProbeFrequency, ProbeCapture, ProbeDelivery, RemoteAOFilter,
                LocalProjectedWind, SingleRemoteSunCascade) <
            std::tie(rhs.Provider, rhs.Preset, rhs.Density, rhs.Levels, rhs.Owners, rhs.Sync, rhs.ProbeFrequency,
                rhs.ProbeCapture, rhs.ProbeDelivery, rhs.RemoteAOFilter, rhs.LocalProjectedWind, rhs.SingleRemoteSunCascade);
    }
    bool operator==(const Config& rhs) const
    {
        return !(*this < rhs) && !(rhs < *this);
    }
};

struct Result
{
    size_t Id = 0;
    Config Settings;
    Config ConfirmationSettings;
    Size Output{}, Render{};
    double Fps = 0, P95 = 0, ThresholdFps = 0;
    double CommonSeconds = 0, ExtraSeconds = 0, CpuMs = 0;
    size_t CommonFrames = 0, ExtraFrames = 0, DynamicBodies = 0;
    std::optional<double> ReflectionAgeMs;
    uint64_t ReflectionAgeSamples = 0;
    int People = 0, Foxes = 0;
    std::optional<double> ShadowTexels;
    std::optional<double> OverTargetPct;
    std::array<double, 7> SectionShadowTexels{{-1, -1, -1, -1, -1, -1, -1}};
    bool Valid = false, Remote = false, EquivalentInactiveOwners = true;
    bool MixedOwners = false;
    bool CommonPlacementsConsumed = false, CoveredExtraWindows = false, ExtraPlacementsConsumed = false;
    std::vector<double> CommonWindowFrameMs;
    std::vector<double> ExtraWindowFrameMs, CommonIntervals, ExtraIntervals;
    struct WindowEvidence
    {
        size_t Index;
        std::array<bool, std::size(Techniques)> Activity;
        struct Role
        {
            bool Active = false, ConsumedRemote = false;
            std::vector<std::pair<BistroRender::Id, size_t>> SimulationLanes;
            std::set<std::tuple<BistroRender::Id, std::string, std::string>> Publications;
        };
        std::vector<Role> Roles;
    };
    std::vector<WindowEvidence> CommonEvidence, ExtraEvidence;
    bool Reused = false;
    std::array<bool, std::size(Techniques)> Activity{};
    std::int64_t PassId = 0;
    int PresentOwner = -1;
    std::string PostDevice, PresentDevice;
};

struct ReferenceSeed
{
    bool Selected = false;
    std::int64_t PassId = 0;
    size_t TrialId = 0;
    int Provider = 0, Preset = 0;
    Size Output{}, Render{};
    double Fps = 0, P95 = 0;
    Frequency ProbeFrequency = Frequency::Low;
    int ProbeCapture = 1, ProbeDelivery = 0;
    std::array<Level, std::size(Techniques)> Levels{};
    std::array<bool, std::size(Techniques)> Activity{};
    std::optional<double> ShadowTexels;
    std::array<double, 7> SectionShadowTexels{{-1, -1, -1, -1, -1, -1, -1}};
    bool ProjectedWind = false;
};

struct PresetChoice
{
    bool Upscaled;
    std::string Prefix;
    ConsoleVariablePatch Settings;
    std::int64_t SourcePass = 0;
};

struct Trial
{
    size_t Id = 0;
    Config Settings;
    std::string Source;
    bool Full = false;
    bool RequireLive = false;
    bool InspectImage = false;
    Size ExpectedRender{};
    std::optional<int> ExpectedPresentOwner;
    size_t SourceTrial = 0;
    std::int64_t SourcePass = 0;
    CandidateClass Candidate = CandidateClass::Default;
    bool HasTransferEstimate = false;
    bool TransferDeferred = false;
    bool PlacementRecheck = false;
    bool SharedBandwidthSaturated = false;

    TrialPurpose Purpose() const;
};

class SearchStrategy;

// Startup settings are also needed before the scene and search instance exist.
struct SearchDefinition
{
    std::unique_ptr<SearchStrategy> (*Create)(decltype(Techniques)&);
    Level InitialLevel;
    bool ReplayDensity = false;
    bool UseAvailableMemory = false;
    bool AllowUpscaledMemoryFallback = false;
    bool ForceNativeStart = false;
    double PrimaryLimit = std::numeric_limits<double>::max();
    double SupplementalLimit = std::numeric_limits<double>::max();
    bool IncludeFinishReserve = false;
    int MaximumP95 = 0;
};

const SearchDefinition& DefinitionFor(Profile profile);

struct RouteTiming
{
    struct Window { double Begin, End; };
    std::array<Window, 4> Primary{}, Supplemental{};
    double Warmup, Duration, FinishReserve, LongestWindow;
};

struct TrialBudget
{
    double Remaining, Probe, Recheck, Full;
};

class SearchStrategy
{
public:
    using Journal = BistroBenchmarkData::RunJournal;
    using MemoryCheck = std::function<std::string(const ConsoleVariablePatch&)>;
    virtual ~SearchStrategy() = default;
    void SetRouteTiming(const RouteTiming& timing) { _timing = timing; }
    virtual TrialBudget Budget(double remaining) const = 0;
    virtual std::optional<double> ObservePreparation(bool full, size_t window, double legSetup, double elapsed) = 0;
    double ProbeTimeout() const { return ConservativeWindowCost(_timing.Primary.size() + _timing.Supplemental.size()); }
    double DeadlineReserve(const Trial& trial) const
    {
        if (trial.InspectImage) return ProbeTimeout() + FullReserve() + _timing.FinishReserve;
        return trial.Full ? 0. : FullReserve();
    }

    virtual Trial InitialTrial(const MemoryCheck& check) = 0;
    bool BeginPhase(SearchPhase phase, int peer);
    virtual std::optional<Trial> NextTrial(Journal& journal, TrialBudget budget) = 0;
    void Record(const Trial& trial, const Result& result, Journal& journal, TrialFailure rejection);
    virtual void EndPhase(Journal& journal, const std::string& prefix) = 0;
    virtual const Result* Winner() const = 0;
    virtual const char* FinalStatus(const Result& result) const = 0;
    virtual bool ExtendProbe(double fps, double p95, bool missing, TrialBudget budget) const = 0;
    virtual bool ChainStopped() const { return false; }
    virtual bool RetryShadowResize() const { return false; }
    virtual bool RejectMissedDeadline() const { return false; }
    virtual TrialFailure Timeout(const Trial& trial, bool stalled) const = 0;
    virtual void RecordImageMode(const Trial&, std::optional<bool>, Journal&) {}
    std::optional<Trial> NextWarmup();
    void RecordWarmup(const Trial& trial, std::optional<Size> render);
    std::vector<PresetChoice> Report(Journal& journal, std::string_view reason) const;
    bool Upscaled() const { return IsUpscaled(_phase); }
    bool RemotePhase() const { return IsRemote(_phase); }
    bool RemoteUpscaled() const { return _phase == SearchPhase::RemoteUpscaled; }
    void CalibrateTransfers(BistroRender::QueueSubmission& submissions, std::chrono::steady_clock::time_point deadline);
    void ObserveTransferLayout(const Config& config, Size render, int presentOwner);
    using AtmospherePayloads = std::array<std::array<uint64_t, 2>, size_t(GDX12LegacyQuality::High)>;
    bool ShouldObserveTransferScene(const Trial& trial) const;
    void ObserveTransferScene(unsigned lights, uint64_t waterPayload,
        const std::array<std::array<bool, 2>, 2>& transparency,
        const std::array<std::array<bool, 2>, 2>& invariantTransparency,
        const std::array<std::array<bool, 2>, 2>& possibleTransparency,
        const std::array<std::array<uint64_t, 4>, 2>& wind, bool wboitAlwaysOwnsParticles, bool wboitMayOwnParticles,
        const std::array<bool, 2>& atmosphereUpdates, const std::array<unsigned, 2>& sunCascades);
    void SetTransferLindenResponses(std::array<uint64_t, 4> payloads) { _lindenResponsePayloads = payloads; }
    void SetTransferAtmosphere(AtmospherePayloads payloads) { _atmospherePayloads = payloads; }
    bool HasTransferAtmosphere() const { return _atmospherePayloads.has_value(); }
    void ObserveParticleTransfer(bool ownerDraw, const std::array<std::array<uint64_t, 4>, 3>& snapshots,
        uint64_t interaction, bool depth, unsigned population);
    std::optional<std::vector<ReferenceSeed>> TakeReferenceUpdate();
    void Start(ConsoleModule& console, Size output, std::vector<int> adapters, bool remote,
        bool fixedWaterSubsteps, bool usesSkinningPreset, const std::set<std::wstring>& shadowFixtures, BistroBenchmarkData::RunJournal& journal,
        bool allowUpscalers, std::map<int, int> preferredProviders, PlacementSupport support = {});

    Size Output() const { return _output; }
    const auto& Candidates() const { return _placements; }
    Config EffectiveConfig(Config config) const { return Canonical(std::move(config)); }
    int QualityValue(size_t technique, Level level) const { return _values[technique][level]; }
    unsigned ParticlePopulation(Level level) const;

    ConsoleVariablePatch Patch(const Config& config) const;
    ConsoleVariablePatch ControlledSettings() const { return Patch(_high); }

protected:
    SearchStrategy(Profile profile, decltype(Techniques)& techniques) : _profile(profile), _techniques(techniques) {}
    RouteTiming _timing{};
    double _setupReserve = 2.;
    double FullReserve() const { return _timing.Warmup + _timing.Duration + _setupReserve + _timing.FinishReserve; }
    double ConservativeWindowCost(size_t count) const
    {
        return count * (_timing.Warmup + 1 + _timing.LongestWindow) + 3 + _setupReserve;
    }

    virtual bool StartPhase() = 0;
    virtual void RecordTrial(const Trial& trial, const Result& result, Journal& journal, TrialFailure rejection) = 0;
    virtual const Result* ModeLeader(bool upscaled) const = 0;
    virtual const Result* Best(bool upscaled, bool remote) const = 0;
    virtual bool Better(const Result& a, const Result& b, bool preferDetail = false, bool shortWindow = false,
        const char** criterion = nullptr) const = 0;

    struct ModeReport
    {
        const Result* Leader;
        const Result* Reference;
        const Result* Remote;
        const char* Rejection = nullptr;
        bool ReportGain = false;
        bool SameImage = false;
        const Result* LowSingle = nullptr;
        const Result* LowRemote = nullptr;
    };
    virtual ModeReport SelectReport(bool upscaled, const Result* selected) const = 0;
    virtual const char* ResultStatus(const Result& result) const = 0;
    virtual const char* ReflectionPreference() const = 0;
    virtual void AppendPreset(ConsoleVariablePatch&, const Result&) const {}
    virtual void ReportMetrics(Journal&, const std::string&, const Result&) const {}
    virtual const char* ConfirmationSource(const Result&) const { return "finalist of trial "; }
    virtual bool AcceptRemoteProbe(const Config&, Size, const Result*, const Result*) const { return true; }

    bool UsesStagePeer(const Config& config) const;
    Trial Confirm(const Result& result);
    std::optional<Trial> Probe(const Config& config, std::string source, const Result* parent = nullptr);
    static bool PreservesLevels(const Config& settings, const Result* floor);
    bool AtMaximumDetail(const Result& result) const;
    bool FullRouteCovered(const Result& result) const;
    static double GateFps(const Result& result) { return result.ThresholdFps; }
    static bool SameMeasuredRoute(const Result& a, const Result& b);
    Config EffectiveSettings(Config config) const;
    Config Canonical(Config config) const;
    bool KeepsComposition(const Config& config) const;
    void ObserveComposition(const Result& result);
    const Result* BestReference(bool upscaled) const { return Best(upscaled, false); }
    Trial Make(const Config& config, std::string source, bool full);
    void EstimateTransfers(Trial& trial);
    void EstimateTransfers(Trial& trial, bool asyncQueues);
    double TransferCost(const Config& config) const;
    std::vector<std::pair<Size, Config>> ImageModes(const Config& layout, ImageMode mode) const;
    std::optional<Trial> RecheckFinalist(const Result& sample);
    bool CurrentFrame(const Config& config) const;
    void ReportTransfer(BistroBenchmarkData::RunJournal& journal, const std::string& prefix,
        const Result* transfer, bool allOwners) const;
    const Result* PlacementSample(size_t id) const;
    const Result& WithExtraWindows(const Result& result) const;
    const Result* FindFull(const Config& settings, const Result* route = nullptr) const;
    const Result* FindShort(const Config& settings, const Result* route = nullptr, size_t trialId = 0) const;
    bool HasQualityScale(size_t i) const;
    bool HasAdjustableLevels(size_t i) const;
    bool HighMajority(const Config& config, const std::array<bool, std::size(Techniques)>& active) const;
    bool CompleteComposition(const Result& result) const;
    const Result* SelectBest(const std::vector<const Result*>& candidates, bool shortWindow = false,
        bool preferDetail = false) const;
    void ReportResult(BistroBenchmarkData::RunJournal& journal, const std::string& prefix, const Result* r, bool confirmed = true) const;

    SearchPhase _phase = SearchPhase::LocalNative;
    Profile _profile;
    const Technique* _techniques;
    PlacementSupport _support;
    bool _remote = false, _aoDepthNormals = false;
    size_t _nextId = 0;
    bool _allowUpscalers = false;
    Size _output{};
    std::map<int, int> _preferredProviders;
    std::deque<Config> _warmupQueue;
    std::map<std::tuple<int, int, int>, Size> _imageModes;
    std::string _windAlgorithm;
    Config _high, _medium, _minimum;
    std::vector<int> _adapters;
    int _stagePeer = -1;
    std::optional<Result> _transferAnchor;
    std::map<size_t, Result> _rechecks;
    std::set<size_t> _recheckAttempts;
    std::array<std::optional<Result>, 2> _nearest;
    std::array<unsigned, 2> _rejected{}, _fullMemorySkips{};
    using FullAttempt = std::tuple<Config, Size, int>;
    std::set<FullAttempt> _failedFullRoutes;
    std::vector<Result> _confirmed;
    bool _referencesChanged = false;
    std::array<std::optional<Result>, 2> _stageLeaders;
    std::vector<Placement> _placements;
    size_t _firstLocalShadow = 0;
    unsigned _sunCascadeCount = 0, _sunNearCascades = 0;
    std::array<std::array<int, Epic + 1>, std::size(Techniques)> _values{};
    std::array<bool, std::size(Techniques)> _fixedQuality{};
    std::array<bool, std::size(Techniques)> _available{};
    std::array<std::array<bool, std::size(Techniques)>, 2> _modeActivity{};
    using TransferPath = std::pair<int, int>;  // DXGI indices, -1 is the scene adapter.
    struct TransferSample
    {
        uint64_t Bytes;
        double DeliveryMs, MBps;
    };
    enum class JointPacket { None, AOInput, AODirectInput, AOResult, AOResultWithEdges, WboitDepth, WboitLayer };
    struct JointSample
    {
        std::array<uint64_t, 2> Bytes;
        double MBps;
    };
    struct TransferTraffic;
    void FinishTransferScene(const Trial& trial, const Result& result);
    TransferTraffic DescribeTraffic(const Config& config, Size render, std::optional<int> present) const;
    std::map<TransferPath, std::vector<TransferSample>> _transferPaths;
    std::map<std::pair<TransferPath, JointPacket>, TransferSample> _nativeTransferPaths;
    std::map<std::tuple<TransferPath, TransferPath, JointPacket, JointPacket>, JointSample> _jointTransfers;
    using PostMode = std::tuple<int, int, int>;
    std::map<PostMode, std::optional<Size>> _transferRenderSizes;
    std::map<std::pair<Config, Size>, std::optional<int>> _presentLayouts;
    std::map<std::pair<PostMode, Size>, std::optional<int>> _presentModes;
    BistroRender::QueueSubmission* _transferSubmissions = nullptr;
    BistroBenchmarkData::RunJournal* _transferJournal = nullptr;
    const IConsoleVariable* _transferAsyncQueues = nullptr;
    bool _calibratedAsyncQueues = false;
    Size _customCloudPicture{};
    struct TransferSceneSource
    {
        size_t TrialId;
        int Provider, Preset, SunResolution;
        Size Render;
    };
    std::optional<TransferSceneSource> _transferSceneSource;
    std::optional<unsigned> _minTransferLights;
    std::optional<uint64_t> _minWaterPayload;
    size_t _transferSceneFrames = 0;
    std::array<std::array<size_t, 2>, 2> _wboitTransferFrames{};
    std::array<std::array<size_t, 2>, 2> _wboitInvariantFrames{};
    std::array<std::array<bool, 2>, 2> _wboitPossible{};
    bool _wboitAlwaysOwnsParticles = true, _wboitMayOwnParticles = false;
    std::array<std::array<uint64_t, 4>, 2> _minWindPayload{};
    std::array<uint64_t, 4> _lindenResponsePayloads{};
    std::array<size_t, 2> _atmosphereUpdateFrames{};
    std::optional<AtmospherePayloads> _atmospherePayloads;
    std::optional<unsigned> _minDirtySunCascades;
    unsigned _maxRemoteSunCascades = 0;
    struct ParticleTransfer
    {
        std::array<std::array<uint64_t, 4>, 3> Snapshots{};
        uint64_t Interaction = 0;
        bool DepthCamera = false;
    };
    std::array<ParticleTransfer, 2> _minParticleTransfer{};
    unsigned _particleTransferPopulation = 0;
    bool _particleDepthMayTransfer = false;
    struct PeerCoverage
    {
        size_t Attempt = 0, Completed = 0, Consumed = 0;
    };
    std::array<std::map<int, PeerCoverage>, 2> _peerCoverage;
    std::set<Config> _dispatched;
    std::multimap<Config, Result> _short;
};
}
