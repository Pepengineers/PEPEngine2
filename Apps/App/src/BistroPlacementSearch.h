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
#include <map>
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
    size_t Comparison = 0;
    bool Reference = false;
    bool ExtendedWindows = false;
    Size ExpectedRender{};
    std::optional<int> ExpectedPresentOwner;
    size_t SourceTrial = 0;
    std::int64_t SourcePass = 0;
    bool IsCalibration = false;
    CandidateClass Candidate = CandidateClass::Default;
    bool HasTransferEstimate = false;
    bool TransferDeferred = false;
    bool StageControl = false;
    bool PrimaryPostControl = false;
    bool InheritedPlacement = false;
    bool PostComparison = false;
    bool PlacementRecheck = false;
    bool SharedBandwidthSaturated = false;
    bool NativeHybrid = false;
    size_t WinningTransferSource = 0;
    bool PairedTransfer = false;

    TrialPurpose Purpose() const;
};

class Search
{
public:
    explicit Search(Profile profile = Performance, decltype(Techniques)& techniques = Techniques)
        : _profile(profile), _techniques(techniques) {}

    void LinkBaseline(const std::vector<ReferenceSeed>& references);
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
    const Result* Winner() const;
    void RecordImageMode(const Trial& trial, std::optional<bool> available, BistroBenchmarkData::RunJournal& journal);
    bool BeginImageSearch(int owner);
    void EndImageSearch() { _tuningImage = false; }
    std::optional<Trial> NextImageTrial(BistroBenchmarkData::RunJournal& journal, bool canInspect, bool canProbe);
    bool Comparing() const { return _comparison.has_value(); }
    int ImageOwner() const { return _imageOwner; }
    std::optional<Trial> NextComparisonTrial(BistroBenchmarkData::RunJournal& journal, bool canProbe, bool canConfirm);
    void InterruptComparison(BistroBenchmarkData::RunJournal& journal, const Trial& trial) const;
    const auto& Candidates() const { return _placements; }
    Config EffectiveConfig(Config config) const { return Canonical(std::move(config)); }
    int QualityValue(size_t technique, Level level) const { return _values[technique][level]; }
    unsigned ParticlePopulation(Level level) const;

    ConsoleVariablePatch Patch(const Config& config) const;
    ConsoleVariablePatch ControlledSettings() const { return Patch(_high); }

    bool LocalNativePerformance() const { return _profile == Performance && _phase == SearchPhase::LocalNative; }
    bool HighFirst() const { return _profile == Quality && !RemotePhase() && !Upscaled(); }

    Trial InitialTrial(const std::function<std::string(const ConsoleVariablePatch&)>& check = {});
    bool BeginPhase(SearchPhase phase, int peer, BistroBenchmarkData::RunJournal& journal, bool reuseControl = true);
    const Result* ModeLeader(bool upscaled) const;
    void BeginExtraPlacement(BistroBenchmarkData::RunJournal& journal);
    bool ExtraPlacementActive() const { return _extraPlacement; }
    bool CanContinueWithExtra(const Config& config) const;
    int ExtraPresentOwner(const Config& config) const;
    bool HasUpscaledReference() const { return BestReference(true) != nullptr; }
    void EndPhase(BistroBenchmarkData::RunJournal& journal, const std::string& prefix);
    bool StageWon() const;
    bool CanReuseStageControl() const;
    bool StageHasMeasuredFinal() const { return SelectStage().Transfer != nullptr; }
    unsigned StageFullMemorySkips() const { return _fullMemorySkips[Upscaled()] - _fullMemorySkipsAtStageStart; }
    bool StageBlockedBySharedBandwidth() const
    {
        return _saturatedProbes && !_otherStageProbes && !HasQueuedProbes() && _proposals.empty();
    }
    std::optional<Trial> NextStageControl(BistroBenchmarkData::RunJournal& journal, bool canProbe);
    bool HasStageControl() const { return _stageAnchor && MatchingControl(*_stageAnchor); }
    bool CanProbePlacements() const { return _stageAnchor && (_controlSkippedBeforeMeasurement || HasStageControl()); }
    bool StageControlPending() const { return _stageAnchor && !CanProbePlacements() && (!_controlAttempts || _retryControl); }
    std::optional<Trial> NextFinalStageProbe(BistroBenchmarkData::RunJournal& journal, bool canInspect, bool canProbe,
        bool canCompare);
    const Config* PendingNativeHybrid(bool extraOnly = false) const;
    std::optional<Trial> NextNativeHybridProbe(BistroBenchmarkData::RunJournal& journal);
    const Result* FinalStageChallenger(bool extraOnly) const;
    bool NeedsPrimaryPostControl(const Result& finalist) const;
    std::optional<Trial> NextPrimaryPostControl(const Result& finalist, const std::function<Size(int, int)>& primaryGrid,
        BistroBenchmarkData::RunJournal& journal, bool canProbe = true);
    const Result* PendingPrimaryPostFull(const Trial& remoteFull) const;
    const Trial* PendingWinningTransferProbe(bool extraOnly = false) const;
    std::optional<Trial> NextWinningTransferProbe();
    std::optional<Trial> NextPlacementRecheck(double available, double cost, double nextProbeCost,
        BistroBenchmarkData::RunJournal& journal);
    bool SingleTransfersPending() const { return !_singleTransfers.empty(); }
    std::optional<Trial> InspectNative(bool canInspect, BistroBenchmarkData::RunJournal& journal);
    void ReportProbeBudget(BistroBenchmarkData::RunJournal& journal) const;

    enum class ProbeQueue { General, SingleTransfers };
    std::optional<Trial> NextProbe(BistroBenchmarkData::RunJournal& journal, ProbeQueue queue = ProbeQueue::General);
    std::optional<Trial> NextPerformanceProbe(BistroBenchmarkData::RunJournal& journal);
    std::optional<Trial> NextQualityWarmup();
    void RecordQualityWarmup(const Trial& trial, std::optional<Size> render);
    std::optional<Trial> NextPerformanceTrial(BistroBenchmarkData::RunJournal& journal, double remaining,
        double probeCost, double recheckCost, double fullCost);
    bool PerformanceChainStopped() const { return _performanceStopped[Upscaled()]; }
    double PerformanceRouteReserve(double fullCost) const { return _performancePhase.ReserveSecond ? 2 * fullCost : fullCost; }
    std::optional<Trial> NextQualityTrial(BistroBenchmarkData::RunJournal& journal, double remaining,
        double probeCost, double recheckCost, double fullCost);
    size_t PlacementFinalistCount() const;
    void PreparePlacementFinalists(size_t compareCount, bool extraOnly);
    std::optional<Trial> NextFinalistRecheck(BistroBenchmarkData::RunJournal& journal);
    const Result* PlacementFinalist() const;
    const Result* Finalist() const;
    Trial Confirm(const Result& result);

    void Record(const Trial& trial, const Result& result, BistroBenchmarkData::RunJournal& journal, TrialFailure rejection,
        bool placementExtra);
    std::vector<PresetChoice> Report(BistroBenchmarkData::RunJournal& journal, std::string_view reason) const;

    bool Upscaled() const { return IsUpscaled(_phase); }
    bool RemotePhase() const { return IsRemote(_phase); }
    bool RemoteUpscaled() const { return _phase == SearchPhase::RemoteUpscaled; }
    bool SingleStageConfirmation() const { return RemotePhase(); }
    bool StageFinalIssued() const { return _stageFinalIssued; }
    bool StageFullConfirmed() const { return _stageFullConfirmed; }

private:
    struct QualityBranch
    {
        const Result* Base = nullptr;
        const Result* ProviderAnchor = nullptr;
        std::vector<const Result*> Candidates;
        bool FinalTuning = false;
    };
    struct QualityStage
    {
        std::optional<Result> Incumbent;
        size_t BaseRouteTrial = 0;
        std::optional<Config> ResizeBeforeRetry;
        bool ResizeAttempted = false;
        const Result* Base = nullptr;
        std::array<QualityBranch, 2> Branches{};
        std::vector<const Result*> Finalists;
        const Result* ReportOnly = nullptr;
        std::set<size_t> EligibleFull;
        std::optional<size_t> RefiningBranch;
        std::vector<size_t> Full;
        std::vector<Config> Current, Alternative;
        std::map<Config, Config> TransferControls;
        size_t Branch = 0;
        bool Seeded = false, TransfersSeeded = false, Selected = false, Ranked = false, Finished = false;
        bool HadContender = false, AlternativeOpened = false;
    };
    struct PerformancePhase
    {
        std::optional<Result> Anchor;
        const Result* Control = nullptr;
        std::vector<Config> Current, Combinations, Alternative;
        std::map<Config, Config> Controls;
        std::map<Config, double> TransferCosts;
        std::vector<const Result*> Layouts, Finalists;
        std::vector<size_t> Full;
        double PlacementBudget = 0;
        size_t SingleCount = 0;
        size_t NextLayout = 0;
        bool ReserveSecond = false;
        bool TryInherited = false;
        bool Seeded = false, Combined = false, Ranked = false, Finalized = false, Finished = false;
    };
    PerformancePhase _performancePhase;
    std::array<bool, 2> _performanceStopped{};
    std::array<std::vector<Config>, 2> _performanceAlternatives;
    struct PerformanceLoss
    {
        size_t Role;
        Config Layout, Control;
        Size Render;
    };
    std::array<std::vector<PerformanceLoss>, 2> _performanceLosses;
    std::set<size_t> _performanceEligibleWins;
    std::array<std::optional<Result>, 2> _performanceSingle;
    bool PerformancePasses(const Result& result) const;
    bool PerformanceBetter(const Result& a, const Result& b, const char** criterion = nullptr) const;
    const Result* PickPerformance(const std::vector<const Result*>& candidates, bool windows, bool fastest = false) const;
    std::optional<Trial> PerformanceProbe(const Config& config, std::string source, const Result* parent = nullptr);
    std::optional<Trial> PerformanceNative(const Result*& base);
    std::optional<Trial> PerformanceImage(const Config& layout, const Result*& base, const Result* reference,
        bool compare, bool lower = false);
    std::optional<Trial> PerformanceOptimize(const Result*& base, size_t width, bool brief = false);
    std::optional<Trial> PerformanceReduce(const Result*& base, Level floor, size_t width);
    void SeedPerformanceTransfers(const Config& settings, bool reconsider = false);
    const Result* PerformanceControl(const Result& sample) const;
    std::optional<Trial> PerformanceTransferProbe(const std::vector<Config>& layouts, const Config* baseline = nullptr);
    double PerformanceTransferCost(const Config& config) const;
    static bool BeatsPerformanceMargin(double fps, double reference) { return fps > reference + reference / 50.; }
    static bool LosesPerformanceMargin(const Result& candidate, const Result& control)
    {
        return candidate.Fps < control.Fps - control.Fps / 50. &&
            !(MeetsPerformance(candidate.Fps, candidate.P95) && !MeetsPerformance(control.Fps, control.P95));
    }
    struct PerformanceWindowPair
    {
        const Result& Candidate;
        const Result& Control;
        bool Supplemental;
        bool Wins() const { return BeatsPerformanceMargin(Candidate.Fps, Control.Fps); }
        bool Loses() const { return LosesPerformanceMargin(Candidate, Control); }
        double Gain() const { return Candidate.Fps / Control.Fps - 1.; }
    };
    std::optional<PerformanceWindowPair> MatchPerformanceWindows(const Result& candidate, const Result& control,
        bool equalWorkload) const;
    const Result* BestPerformanceTransfer(bool anchorOnly = false) const;
    bool EligiblePerformanceWin(const Result& result, const Result* anchor) const;
    const Result* PerformanceWinner(std::optional<bool> upscaled = {}) const;
    bool ComparablePerformance(const Result& a, const Result& b, bool windows, bool extra = false) const;
    bool SamePerformanceFreshness(const Config& a, const Config& b) const;
    void RecordPerformance(const Trial& trial, const Result& result, BistroBenchmarkData::RunJournal& journal, TrialFailure rejection);
    void EndPerformancePhase(BistroBenchmarkData::RunJournal& journal, const std::string& prefix);
    std::deque<Config> _qualityWarmup;
    std::map<std::tuple<int, int, int>, Size> _qualityModes;
    std::set<decltype(Config{}.PlacementKey())> _qualityNativeLayouts;
    std::array<std::map<std::pair<size_t, int>, double>, 2> _qualityGpu2Transfers;
    QualityStage _quality;
    std::optional<Trial> QualityProbe(const Config& config, std::string source, const Result* parent = nullptr);
    std::optional<Trial> QualityNativeBase(const Result*& base);
    std::vector<std::pair<Size, Config>> QualityImageModes(const Config& layout, ImageMode mode) const;
    std::optional<Trial> QualityUpscaledBase(const Result& native, const Result*& base, bool canProbe);
    std::optional<Trial> QualityLowerTier(const Result*& base, bool canProbe);
    std::optional<Trial> QualityRaiseGroup(const Result*& base, Level limit, bool canProbe, bool shadows);
    std::optional<Trial> QualityRaise(const Result*& base, Level limit, bool canProbe);
    std::optional<Trial> QualityRefine(QualityBranch& branch, unsigned probesAvailable, bool brief);
    std::optional<Trial> QualityCompareProviders(const Result*& base, const Result*& comparisonAnchor,
        bool canProbe, bool brief = false);
    void SeedQualityTransfers(const Config& base, Size baseRender);
    std::optional<Trial> QualityUnanchoredPlacement(const Config& layout, const Result& incumbent, bool canProbe);
    std::vector<const Result*> QualityTransfers(const std::vector<Config>& layouts) const;
    const Result* QualityTransferControl(const Config& candidate) const;
    bool QualityTransferPasses(const Result& sample) const;
    void RecordQualityTransferEvidence();
    std::optional<Trial> RecheckQualityFinalist(const Result& sample);
    bool QualityCurrentFrame(const Config& config) const;
    bool QualityHigh(const Result& result) const;
    bool QualityMaximum(const Result& result) const;
    bool QualityPreserves(const Result& candidate, const Result& base) const;
    const char* QualityPlacementRejection(const Result& candidate, const Result& single) const;
    const char* QualityStageFloorRejection(const Result& candidate) const;
    bool QualityPasses(const Result& sample) const;
    const Result* BestQualityProbe(const std::vector<const Result*>& candidates, bool preferRechecked = false) const;
    bool QualityWins(const Result& candidate, const Result& incumbent, const char** criterion = nullptr) const;
    void EndQualityPhase(BistroBenchmarkData::RunJournal& journal, const std::string& prefix);
    void ReportTransfer(BistroBenchmarkData::RunJournal& journal, const std::string& prefix,
        const Result* transfer, bool allOwners) const;
    enum class PerformanceStage { Medium, Lower, Remove, RemovalResults, RecoverMedium, Raise, Refine, High, Reduce,
        ReductionResults, NeighborHigh, Improve, ImprovementResults, Done };

    struct PerformanceProgress
    {
        PerformanceStage Stage = PerformanceStage::Medium;
        PerformanceStage AfterResolution = PerformanceStage::High;
        Config Anchor, Quality;
        size_t RefineStep = 0, NextMediumTechnique = 0;
        bool DeepReduction = false;
        std::vector<Config> Alternatives;
    };

    using ImageSteps = std::vector<int>;
    std::optional<Trial> InspectNextImage(bool canInspect);
    void ClearProbeState();
    void SeedRemotePhase(BistroBenchmarkData::RunJournal& journal, bool postOnly = false);
    void PrepareInheritedPlacement(BistroBenchmarkData::RunJournal& journal);
    std::optional<Trial> ProbeInheritedPlacement(BistroBenchmarkData::RunJournal& journal, bool canInspect, bool canProbe,
        bool canCompare);
    std::optional<Trial> ProbeInheritedChallenger(bool canCompare, const Result*& best);
    std::vector<size_t> TransferredRoles(const Config& before, const Config& after, bool allowReassignment = false) const;
    bool UsesStagePeer(const Config& config) const;
    void QueuePerformanceRestorations();
    const Result* PlacementSample(size_t id) const;
    const Result* MeasuredPlacement(size_t id) const;
    const Result* TransferControl(const Result& result) const;
    const Result& WithExtraWindows(const Result& result) const;
    bool ComparablePrimaryPost(const Result& remote, const Result& local) const;
    std::vector<const Result*> StageFinalists(bool extraOnly) const;
    std::vector<const Result*> PlacementFinalists(bool extraOnly) const;
    const Result* RankPlacementFinalists(std::vector<const Result*> candidates) const;
    bool SkipSaturatedTransfer(const Trial& trial, BistroBenchmarkData::RunJournal& journal);
    bool ShadowTransfersAllowed(const Config& config) const;
    void RecordSingleSunCascade(const Trial& trial, const Result& result, BistroBenchmarkData::RunJournal& journal,
        TrialFailure rejection);
    bool AllPlacementPeers() const { return _profile == Performance && RemoteUpscaled(); }
    bool CanAddWorkOn(int peer) const;
    bool StageHasPeer(int peer) const;
    bool PreservesStageAssignments(const Config& config) const;
    const Config* NativePlacementBase(const Config& config) const;
    bool PreservesPlacementQuality(const Config& config, const Config* qualityFloor = nullptr) const;
    bool PreservesNativeHybridActivity(const Result& result) const;
    void InheritNativeHybrid(const Config& config, size_t sourceTrial);
    bool EligiblePlacement(const Result& result) const;
    void SchedulePlacementSdkAlternatives(const Config& config, std::int64_t sourcePass, size_t sourceTrial);
    void ComparePlacement(const Trial& trial, const Result& result, BistroBenchmarkData::RunJournal& journal);
    size_t PromoteWinningTransfer(size_t role, const Result& result, BistroBenchmarkData::RunJournal& journal);
    size_t PrioritizeWinningTransfer(Config config, const Result& base, size_t proof, int present, std::string source,
        BistroBenchmarkData::RunJournal& journal, bool paired = false, bool queuedOnly = false);
    void ContinuePairedTransfer(size_t trialId, BistroBenchmarkData::RunJournal& journal);
    const Result* PairedTransferBase(size_t elevated, size_t original) const;
    void CompareWinningPeers(size_t role, const Result& first, const Result& second, BistroBenchmarkData::RunJournal& journal);
    struct TransferObservation
    {
        std::vector<size_t> Roles;
        Config Control, Moved;
        int Peer;
        size_t Trial, ControlTrial;
        double ControlFrameMs, MovedFrameMs;
        bool WonAllCommonWindows = false;
        size_t ElevatedTrial = 0;
    };
    const TransferObservation* LosingSingleTransfer(const Config& candidate) const;
    bool SkipSlowerTransfer(const Trial& trial, BistroBenchmarkData::RunJournal& journal) const;
    bool ReportPlacementDeferral(const Trial& trial, BistroBenchmarkData::RunJournal& journal) const;
    struct StageSelection
    {
        const Result* Leader = nullptr;
        const Result* Transfer = nullptr;
        const char* Criterion = nullptr;
        size_t ComparedAnchor = 0;
    };
    StageSelection SelectStage() const;
    const Result* MatchingControl(const Result& full) const;
    const ImageSteps& Steps(int owner) const;
    std::optional<std::pair<int, int>> ExtraPostMode(int owner) const;
    bool ApplyLockedImage(Config& config) const;
    bool SupportsImage(const Config& config, const Config* qualityFloor = nullptr) const;
    bool FullRouteCovered(const Result& result) const;
    size_t StepCount(int owner) const { return Upscaled() ? Steps(owner).size() : 1; }
    void RecordComparison(const Trial& trial, const Result& result, BistroBenchmarkData::RunJournal& journal);
    void SelectComparisonRoute(const Result& result, bool comparable, bool reused, BistroBenchmarkData::RunJournal& journal);
    void FinishComparison(BistroBenchmarkData::RunJournal& journal, std::string_view status);
    std::optional<Trial> NextUpscaledSdkProbe(const Result& reference);
    Config OnImageLayout(Config config) const;
    size_t Step(const Config& settings) const;
    std::vector<Config> AtStep(const Config& base, size_t step) const;
    const Result* SavedPreset(bool upscaled) const;

    static double GateFps(const Result& result) { return result.ThresholdFps; }

    static bool SameMeasuredRoute(const Result& a, const Result& b);
    const Result* QualityFull(const Config& settings, const Result* route = nullptr) const;
    const Result* QualityShort(const Config& settings, const Result* route = nullptr, size_t trialId = 0) const;
    bool HasQueuedProbes() const
    {
        return SingleTransfersPending() || !_postTransfers.empty() || !_pending.empty() ||
            !_priority.empty() || !_deferredTransfers.empty();
    }
    void EstimateTransfers(Trial& trial);
    void EstimateTransfers(Trial& trial, bool asyncQueues);
    void RecordStageFull(const Trial& trial, const Result& result, BistroBenchmarkData::RunJournal& journal);

    const Result* PerformanceMeasure(const Config& settings, bool reuseCalibration = false) const;
    Config PerformanceHigh(Config settings) const;
    void WriteRemovalEvidence(const Result& base, BistroBenchmarkData::RunJournal& journal) const;
    void AdvancePerformance(BistroBenchmarkData::RunJournal& journal);
    void ImprovePerformance(const Config& settings);

    Config EffectiveSettings(Config config) const;
    Config Canonical(Config config) const;
    static Config WithMediumShadows(Config config);
    bool KeepsComposition(const Config& config) const;
    void ObserveComposition(const Result& result);

    static bool SameImage(const Result& a, const Result& b);

    const Result* BestReference(bool upscaled) const;
    Trial Make(const Config& config, std::string source, bool full);

    void Schedule(Config config, const std::string& source, bool priority = false, std::int64_t sourcePass = 0,
        size_t sourceTrial = 0, bool singleTransfer = false, bool postComparison = false);
    void ScheduleReflectionVariants(const Config& config, const std::string& source, bool priority = false);
    void ScheduleMeasured(Config config, std::string source, const Result& parent, CandidateClass kind);
    void CombinePlacements(const Result& result);
    static double MeanFrameMs(const Result& result) { return 1000. / result.Fps; }

    void ExpandPolicies(size_t trialId, const Result& result);
    void Expand(const Result& result, BistroBenchmarkData::RunJournal& journal);

    bool HasQualityScale(size_t i) const;
    bool PerformanceScale(size_t i) const;
    bool HighMajority(const Config& config, const std::array<bool, std::size(Techniques)>& active) const;
    bool QualityComplete(const Result& result) const;
    auto QualityImageRank(const Result& result) const;
    const Result* SelectBest(const std::vector<const Result*>& candidates, bool shortWindow = false,
        bool preferDetail = false) const;

    bool Better(const Result& a, const Result& b, bool preferDetail = false, bool shortWindow = false,
        const char** criterion = nullptr) const;
    static bool Dominates(const Result& a, const Result& b);
    const Result* Best(bool upscaled, bool remote) const;

    void ReportResult(BistroBenchmarkData::RunJournal& journal, const std::string& prefix, const Result* r, bool confirmed = true) const;

    SearchPhase _phase = SearchPhase::LocalNative;
    Profile _profile;
    const Technique* _techniques;
    PlacementSupport _support;
    bool _remote = false, _aoDepthNormals = false;
    unsigned _probeIndex = 0;
    size_t _nextId = 0;
    bool _allowUpscalers = false;
    Size _output{};
    std::map<int, int> _preferredProviders;
    std::map<int, std::set<int>> _nativeProviders;
    size_t _nativeInspection = 0;
    std::map<int, Config> _lockedImages;
    std::set<std::tuple<int, int, int>> _unavailableModes;
    std::vector<int> _discoveryProviders;
    size_t _discoveryProvider = 0, _discoveryStep = 0;
    bool _discoveryInterruptedByBudget = false;
    std::map<int, ImageSteps> _images;
    std::map<int, int> _referenceProviders;
    bool _extraPlacement = false;
    int _imageOwner = -1;
    bool _tuningImage = false, _imageReferenceIssued = false;
    bool _imageNative = false;
    Config _imageLayout;
    struct ImageComparison
    {
        Result Reference, ReferenceProbe;
        std::optional<Result> Challenger, Upgraded;
        std::deque<Trial> Deferred;
        size_t NextProvider = 0;
        bool CheckedHigher = false;
    };
    std::optional<ImageComparison> _comparison;
    size_t _nextComparison = 0;
    std::string _windAlgorithm;
    Config _high, _medium, _minimum;
    PerformanceProgress _performance;
    std::optional<Result> _calibration;
    std::vector<int> _adapters;
    int _stagePeer = -1;
    std::optional<Result> _stageAnchor;
    std::array<std::optional<Result>, 2> _stageHandoffControls;
    std::optional<Result> _transferAnchor;
    unsigned _controlAttempts = 0;
    bool _retryControl = false;
    bool _controlSkippedBeforeMeasurement = false;
    bool _stageFinalIssued = false;
    bool _stageFullConfirmed = false;
    size_t _primaryPostChallenger = 0;
    std::optional<Config> _primaryPostSettings;
    std::optional<Result> _primaryPostSample;
    std::multimap<Config, Result> _localUpscaledProbes;
    size_t _saturatedProbes = 0, _otherStageProbes = 0;
    std::array<const Result*, 3> _pendingRecheck{};
    std::optional<size_t> _completedRecheckControl;
    std::vector<const Result*> _placementFinalists;
    bool _finalistRecheck = false;
    std::map<size_t, Result> _rechecks;
    std::set<size_t> _recheckAttempts;
    size_t _nextPlacementImagePeer = 0;
    std::optional<Config> _inheritedLayout;
    std::optional<Result> _inheritedImageReference;
    struct NativeHybridSearch
    {
        Config Settings;
        decltype(Result::Activity) Activity;
        int PresentOwner;
        size_t SourceTrial;
        std::int64_t SourcePass;
        bool SharedProbe;
        size_t CleanProbe = 0, Probe = 0;
        bool Measured = false;
        std::optional<Config> CleanSettings;
    };
    std::optional<NativeHybridSearch> _nativeHybrid;
    std::set<Config> _nativeHybridFamily;
    std::set<Config> _nativeLayoutFamily;
    std::map<Config, int> _nativeHybridTransferPresent;
    std::array<std::optional<Result>, 2> _stageLeaders;
    std::array<std::tuple<size_t, size_t, const char*>, 2> _stageComparisons{};
    std::vector<Placement> _placements;
    size_t _firstLocalShadow = 0;
    unsigned _sunCascadeCount = 0, _sunNearCascades = 0;
    std::map<int, bool> _singleSunCascadePassed;
    std::array<std::array<int, Epic + 1>, std::size(Techniques)> _values{};
    std::array<bool, std::size(Techniques)> _fixedQuality{};
    std::array<bool, std::size(Techniques)> _available{};
    std::array<std::array<bool, std::size(Techniques)>, 2> _qualityAvailable{};
    bool _postTransfersPending = false;
    std::deque<Trial> _singleTransfers, _postTransfers, _pending, _priority, _deferredTransfers;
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
    struct MeasuredProposal
    {
        double ParentFrameMs;
        Trial Probe;
    };
    std::map<Config, MeasuredProposal> _proposals;
    std::set<Config> _dispatched;
    std::set<Config> _scheduled;
    std::multimap<Config, Result> _short;
    std::optional<Trial> _winningTransferProbe;
    struct PairedTransfer
    {
        size_t Role, Control, First, FirstProbe;
        size_t SecondProbe = 0;
    };
    std::optional<PairedTransfer> _pairedTransfer;
    std::vector<TransferObservation> _transfers;
    // Across placement stages, keep the measured loss trial, or zero for a measured gain.
    std::map<std::pair<size_t, Config>, size_t> _rankedSingleTransfers;
    std::set<Config> _failedProbes;
    std::set<Config> _fullSettings, _retryFull;
    using FullAttempt = std::tuple<Config, Size, int>;
    std::set<FullAttempt> _failedFullRoutes, _retryFullRoutes;
    std::vector<Result> _confirmed, _supersededImages;
    std::vector<Result> _references;
    bool _referencesChanged = false;
    std::optional<Result> _savedSelection;
    bool _triedClosest = false;
    std::string _nativeFailure;
    std::array<std::optional<Result>, 2> _nearest, _detail, _nearMiss;
    std::array<unsigned, 2> _rejected{};
    std::array<unsigned, 2> _fullMemorySkips{};
    unsigned _fullMemorySkipsAtStageStart = 0;
};
}
