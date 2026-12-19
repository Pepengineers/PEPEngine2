#include "BistroSearchShared.h"
#include <cmath>
#include <iterator>
#include <numeric>
#include <stdexcept>

namespace BistroPlacement
{
namespace
{
constexpr double QualityTransferMargin = .005;
constexpr TechniqueId QualityTechniqueOrder[]{
    TechniqueId::Water, TechniqueId::SunShadows, TechniqueId::LocalShadows, TechniqueId::VolumetricClouds,
    TechniqueId::ReflectionProbes, TechniqueId::Particles, TechniqueId::Atmosphere, TechniqueId::ScreenSpaceReflections,
    TechniqueId::AmbientOcclusion, TechniqueId::Grass, TechniqueId::DepthOfField, TechniqueId::CloudPicture,
    TechniqueId::Wind, TechniqueId::MotionBlur, TechniqueId::Skinning, TechniqueId::Trees,
    TechniqueId::Sky, TechniqueId::Hud, TechniqueId::Canvas};
static_assert(std::size(QualityTechniqueOrder) == std::size(Techniques));

Result PlacementSampleWithEightWindows(Result result)
{
    result.CommonWindowFrameMs.insert(result.CommonWindowFrameMs.end(), result.ExtraWindowFrameMs.begin(), result.ExtraWindowFrameMs.end());
    auto& intervals = result.CommonIntervals;
    intervals.insert(intervals.end(), result.ExtraIntervals.begin(), result.ExtraIntervals.end());
    result.Fps = result.ThresholdFps = 1000. * intervals.size() / std::accumulate(intervals.begin(), intervals.end(), 0.);
    result.P95 = BistroBenchmarkData::MeasureP95(intervals);
    return result;
}

class QualityStrategy final : public SearchStrategy
{
public:
    explicit QualityStrategy(decltype(Techniques)& techniques) : SearchStrategy(Quality, techniques) {}

    Trial InitialTrial(const MemoryCheck& check) override;
    bool StartPhase() override;
    std::optional<Trial> NextTrial(Journal& journal, TrialBudget budget) override;
    void RecordTrial(const Trial& trial, const Result& result, Journal& journal, TrialFailure rejection) override;
    void EndPhase(Journal& journal, const std::string& prefix) override;
    const Result* Winner() const override;
    const Result* ModeLeader(bool upscaled) const override;
    const Result* Best(bool upscaled, bool remote) const override;
    bool Better(const Result& a, const Result& b, bool preferDetail = false, bool shortWindow = false,
        const char** criterion = nullptr) const override;
    ModeReport SelectReport(bool upscaled, const Result* selected) const override;

private:
    TrialBudget Budget(double remaining) const override
    {
        return {remaining, ProbeTimeout(), ConservativeWindowCost(_timing.Supplemental.size()), FullReserve()};
    }

    std::optional<double> ObservePreparation(bool, size_t window, double, double elapsed) override
    {
        if (window != 0) return {};
        if (RemotePhase()) _setupReserve = std::max(_setupReserve, elapsed - _timing.Warmup);
        if (_phase == SearchPhase::LocalNative) return elapsed;
        return {};
    }

    const char* FinalStatus(const Result& r) const override
    {
        if (r.Fps >= TargetFps[Quality]) return "target reached";
        return r.Fps >= Threshold[Quality] ? "confirmed within tolerance" : "reserve";
    }
    const char* ResultStatus(const Result& r) const override
    {
        if (r.Fps < Threshold[Quality]) return "reserve below target";
        return r.Fps < TargetFps[Quality] ? "confirmed within tolerance" : "confirmed at or above target";
    }
    const char* ReflectionPreference() const override { return "spatial quality, update cadence, FPS/P95"; }
    bool ExtendProbe(double fps, double, bool missing, TrialBudget) const override
    {
        return missing || std::abs(fps - Threshold[Quality]) <= Threshold[Quality] * .04;
    }
    bool RetryShadowResize() const override { return RemoteUpscaled(); }
    bool RejectMissedDeadline() const override { return true; }
    TrialFailure Timeout(const Trial& trial, bool stalled) const override
    {
        if (stalled) return TrialFailure::RemotePublicationStalled;
        if (trial.InspectImage) return TrialFailure::SdkBudget;
        return trial.Full ? TrialFailure::MeasurementBudget : TrialFailure::FullRouteReserve;
    }
    void RecordImageMode(const Trial& trial, std::optional<bool> available, Journal& journal) override
    {
        if (!available.value_or(false) || !trial.Settings.Upscaled()) return;
        const auto owner = trial.Settings.Owners[Post];
        if (_referenceProviders.try_emplace(owner, trial.Settings.Provider).second)
            journal.Config("ReconstructionOwner." + std::to_string(owner) + ".ReferenceProvider", std::to_string(trial.Settings.Provider));
    }
    std::map<int, int> _referenceProviders;
    static bool SameImage(const Result& a, const Result& b);
    bool AcceptRemoteProbe(const Config& settings, Size render, const Result* parent, const Result* single) const override;
    bool QualityMaximum(const Result& result) const { return result.Fps >= Threshold[Quality] && AtMaximumDetail(result); }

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
    std::set<decltype(Config{}.PlacementKey())> _qualityNativeLayouts;
    std::array<std::map<std::pair<size_t, int>, double>, 2> _qualityGpu2Transfers;
    QualityStage _quality;
    struct Tier
    {
        Level Rank;
        const char* Name;
        const Config& Settings;
    };
    auto StartingTiers() const
    {
        return std::array{Tier{High, "High", _high}, Tier{Medium, "Medium", _medium}, Tier{Low, "minimum", _minimum}};
    }
    Level _nativeStart = High;
    std::string _nativeMemoryLimit;
    std::optional<Trial> QualityLocalBase(const Result*& base);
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
    bool QualityHigh(const Result& result) const;
    bool QualityPreserves(const Result& candidate, const Result& base) const;
    const char* QualityPlacementRejection(const Result& candidate, const Result& single) const;
    const char* QualityStageFloorRejection(const Result& candidate) const;
    bool QualityPasses(const Result& sample) const;
    const Result* BestQualityProbe(const std::vector<const Result*>& candidates, bool preferRechecked = false) const;
    bool QualityWins(const Result& candidate, const Result& incumbent, const char** criterion = nullptr) const;
    auto QualityImageRank(const Result& result) const;
};

Trial QualityStrategy::InitialTrial(const MemoryCheck& check)
{
    // Warmup replaces this trial. Remember where to begin the timed search and leave all upgrades available.
    std::string reason;
    const auto select = [&](const Config& mode) -> std::optional<Trial> {
        for (const auto& tier : StartingTiers())
        {
            auto settings = tier.Settings;
            settings.Provider = mode.Provider;
            settings.Preset = mode.Preset;
            if (check) reason = check(Patch(settings));
            if (!reason.empty())
            {
                if (!settings.Upscaled()) _nativeMemoryLimit = std::string(tier.Name) + " - " + reason;
                continue;
            }
            if (!settings.Upscaled()) _nativeStart = tier.Rank;
            auto trial = Make(settings, std::string("first ") + (settings.Upscaled() ? "Upscaled " : "Native ") +
                tier.Name + " probe", false);
            trial.RequireLive = true;
            return trial;
        }
        return {};
    };
    if (auto trial = select(_high)) return *trial;
    // Verify a fitting local upscaler before other warmups change the resident frame targets.
    if (_allowUpscalers)
        for (const bool nis : {true, false})
            for (auto it = _warmupQueue.begin(); it != _warmupQueue.end(); ++it)
            {
                if (it->Owners[Post] >= 0 || !it->Upscaled() || (it->Provider == int(Provider::NIS)) != nis) continue;
                if (auto trial = select(*it))
                {
                    std::rotate(_warmupQueue.begin(), it, std::next(it));
                    return *trial;
                }
            }
    throw std::runtime_error(reason);
}

bool QualityStrategy::StartPhase()
{
    _quality = {};
    if (RemotePhase())
        if (const auto* incumbent = ModeLeader(Upscaled())) _quality.Incumbent = *incumbent;
    if (Upscaled() && ModeLeader(false)) return true;
    if (RemotePhase()) return _quality.Incumbent.has_value();
    return !Upscaled() || !ImageModes(_minimum, ImageMode::Upscaled).empty();
}

bool QualityStrategy::AcceptRemoteProbe(const Config& settings, Size render, const Result* parent, const Result* single) const
{
    if (!Upscaled() && _quality.Incumbent && !PreservesLevels(settings, &*_quality.Incumbent)) return false;
    if (parent)
        for (size_t role = 0; role < settings.Owners.size(); ++role)
            if (parent->Settings.Owners[role] >= 0 && settings.Owners[role] != parent->Settings.Owners[role])
                return false;
    const auto preservesRender = [&](const Result* floor) {
        return !floor || !floor->Settings.Upscaled() ||
            (render.first >= floor->Render.first && render.second >= floor->Render.second);
    };
    return !Upscaled() || (preservesRender(single) && preservesRender(parent));
}

void QualityStrategy::RecordTrial(const Trial& trial, const Result& result, Journal& journal, TrialFailure rejection)
{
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
            if (HasSupplementalPlacementWindows(extended))
                _rechecks.emplace(source->Id, PlacementSampleWithEightWindows(std::move(extended)));
        }
        else
        {
            journal.TrialField(trial.Id, "ComparisonEligibility", "additional windows did not reproduce the selected route and placement");
        }
        return;
    }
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
    const bool baseRoute = trial.Full && trial.Id == _quality.BaseRouteTrial;
    const auto* source = baseRoute ? ModeLeader(false) : PlacementSample(trial.SourceTrial);
    const bool valid = result.Valid && !result.Reused && !result.MixedOwners && trial.Settings == result.Settings;
    if (RemoteUpscaled() && !_quality.Seeded && !_quality.ResizeAttempted &&
        rejection == TrialFailure::MemoryBudget && !result.PassId)
    {
        const auto* native = ModeLeader(false);
        if (native && native->Id == trial.SourceTrial && trial.Settings.Owners == native->Settings.Owners &&
            trial.Settings.Levels[SunShadowQuality] > native->Settings.Levels[SunShadowQuality] &&
            trial.ExpectedRender.first < native->Render.first && trial.ExpectedRender.second < native->Render.second)
        {
            // Release Native-sized frame targets before checking the larger sun atlases again.
            _quality.ResizeBeforeRetry = native->Settings;
            _quality.ResizeBeforeRetry->Provider = trial.Settings.Provider;
            _quality.ResizeBeforeRetry->Preset = trial.Settings.Preset;
            _dispatched.erase(trial.Settings);
            if (baseRoute) _quality.BaseRouteTrial = 0;
            ++_rejected[Upscaled()];
            return;
        }
    }
    if (trial.Full)
    {
        _failedFullRoutes.insert({trial.Settings, trial.ExpectedRender, trial.ExpectedPresentOwner.value_or(result.PresentOwner)});
        if (RemotePhase() && rejection == TrialFailure::MemoryBudget && !result.PassId) ++_fullMemorySkips[Upscaled()];
        const bool reproduced = valid && source && QualityPreserves(result, *source) &&
            (baseRoute ? source->Id == trial.SourceTrial && result.Output == source->Output &&
                result.Render == trial.ExpectedRender && result.PresentOwner == source->PresentOwner &&
                result.Remote == source->Remote : SameMeasuredRoute(result, *source));
        // Transfers still need a control measured on the same short windows.
        if (baseRoute && reproduced) _dispatched.erase(trial.Settings);
        const auto* floorRejection = reproduced && RemotePhase() ? QualityStageFloorRejection(result) : nullptr;
        if (floorRejection) journal.TrialField(trial.Id, "ComparisonEligibility", floorRejection);
        if (reproduced && !floorRejection)
        {
            _confirmed.push_back(result);
            _quality.Full.push_back(result.Id);
            const bool betterReserve = _quality.Incumbent && _quality.Incumbent->Fps < Threshold[Quality] &&
                result.Fps < Threshold[Quality] && result.Fps > _quality.Incumbent->Fps;
            const bool reportOnly = _quality.ReportOnly && _quality.ReportOnly->Id == trial.SourceTrial;
            const auto* single = RemotePhase() ? BestReference(Upscaled()) : nullptr;
            const auto* placementRejection = single ? QualityPlacementRejection(result, *single) : nullptr;
            if (!placementRejection && (!reportOnly || betterReserve)) _quality.EligibleFull.insert(result.Id);
            if (placementRejection) journal.TrialField(trial.Id, "ComparisonEligibility", placementRejection);
            _referencesChanged = true;
            _quality.Finished = !baseRoute && !placementRejection && result.Fps >= Threshold[Quality] &&
                (reportOnly || !_quality.Incumbent || QualityWins(result, *_quality.Incumbent));
        }
        journal.TrialField(trial.Id, "QualityConfirmation", floorRejection ? "full route lost protected technique quality" :
            !reproduced ? (baseRoute ? "full route did not reproduce the Native layout" : "full route did not reproduce the probe") :
            result.Fps >= Threshold[Quality] ? "confirmed" : "reserve below minimum FPS");
    }
    else if (valid && HasMeasuredPlacementWindows(result) &&
        (!_quality.RefiningBranch || (source && QualityPreserves(result, *source))))
    {
        const auto& measured = _short.emplace(result.Settings, result)->second;
        if (RemotePhase() && !Upscaled()) _qualityNativeLayouts.insert(result.Settings.PlacementKey());
        if (HasSupplementalPlacementWindows(measured))
            _rechecks.emplace(measured.Id, PlacementSampleWithEightWindows(measured));
        if (_quality.RefiningBranch && QualityPasses(measured))
            _quality.Branches[*_quality.RefiningBranch].Candidates.push_back(&measured);
        auto& nearest = _nearest[Upscaled()];
        const auto& sample = WithExtraWindows(measured);
        if (!nearest || Better(sample, *nearest, false, true)) nearest = sample;
        if (!RemotePhase()) ObserveComposition(measured);
    }
    else
    {
        ++_rejected[Upscaled()];
        if (result.Valid) journal.TrialField(trial.Id, "ComparisonEligibility", "requested layout or technique activity was not reproduced");
    }
}

bool QualityStrategy::QualityPreserves(const Result& candidate, const Result& base) const
{
    for (size_t i = 0; i < base.Activity.size(); ++i)
        if (base.Activity[i] && (!candidate.Activity[i] || candidate.Settings.Levels[i] < base.Settings.Levels[i]))
            return false;
    return !base.Activity[ProbeQuality] || candidate.Settings.ProbeFrequency >= base.Settings.ProbeFrequency;
}

const char* QualityStrategy::QualityPlacementRejection(const Result& candidate, const Result& single) const
{
    if (!QualityPreserves(candidate, single)) return "reduces technique quality compared with Single GPU";
    if (QualityPreserves(single, candidate) && candidate.Render == single.Render &&
        candidate.Fps < single.Fps * (1. + QualityTransferMargin))
        return "less than 0.5% FPS gain at the same technique levels and internal resolution";
    return nullptr;
}

const char* QualityStrategy::QualityStageFloorRejection(const Result& candidate) const
{
    if (const auto* single = BestReference(Upscaled()); single && !QualityPreserves(candidate, *single))
        return "reduces technique quality compared with Single GPU";
    if (_quality.Incumbent && !QualityPreserves(candidate, *_quality.Incumbent))
        return "reduces technique quality compared with the previous full-route leader";
    if (const auto* native = Upscaled() ? ModeLeader(false) : nullptr; native && !QualityPreserves(candidate, *native))
        return "reduces technique quality compared with Native";
    return nullptr;
}

std::optional<Trial> QualityStrategy::QualityLocalBase(const Result*& base)
{
    // Without a Native reference, only use upscalers that produced a verified warmup frame.
    for (const auto& tier : StartingTiers())
    {
        if (!Upscaled() && tier.Rank > _nativeStart) continue;
        const auto source = std::string("measure ") + (Upscaled() ? "Upscaled " : "Native ") +
            tier.Name + " on common windows";
        std::vector<Config> modes;
        if (Upscaled())
        {
            for (const auto& mode : ImageModes(tier.Settings, ImageMode::Upscaled)) modes.push_back(mode.second);
        }
        else
        {
            for (const auto provider : NativeProviders)
            {
                modes.push_back(tier.Settings);
                modes.back().Provider = int(provider);
            }
        }
        const Result* measured = nullptr;
        for (const auto& config : modes)
        {
            if (auto trial = Probe(config, source)) return trial;
            if (const auto* sample = FindShort(config))
            {
                if (!measured || Better(*sample, *measured, false, true)) measured = sample;
                if (!Upscaled() || GateFps(*sample) >= Threshold[Quality]) break;
            }
        }
        if (measured) base = measured;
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
        if (auto trial = Probe(config, "measure cost of " + std::string(_techniques[i].Pass), low)) return trial;
        if (const auto* sample = FindShort(config))
            removals.emplace_back(1000. / low->Fps - 1000. / sample->Fps, i);
    }
    std::stable_sort(removals.begin(), removals.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
    auto reduced = low->Settings;
    for (const auto& [saving, i] : removals)
    {
        reduced.Levels[i] = Off;
        reduced = Canonical(std::move(reduced));
        if (auto trial = Probe(reduced, "combine removals by measured frame-time savings", low)) return trial;
        if (const auto* sample = FindShort(reduced); sample && GateFps(*sample) >= Threshold[Quality])
        {
            base = sample;
            break;
        }
    }
    return {};
}

std::optional<Trial> QualityStrategy::QualityUpscaledBase(const Result& native, const Result*& base, bool canProbe)
{
    auto layout = native.Settings;
    const auto* single = RemotePhase() ? BestReference(true) : nullptr;
    if (single)
    {
        for (size_t i = 0; i < single->Activity.size(); ++i)
            if (single->Activity[i]) layout.Levels[i] = std::max(layout.Levels[i], single->Settings.Levels[i]);
        if (single->Activity[ProbeQuality])
            layout.ProbeFrequency = std::max(layout.ProbeFrequency, single->Settings.ProbeFrequency);
    }
    auto modes = ImageModes(layout, ImageMode::Upscaled);
    if (single)
    {
        modes.erase(std::remove_if(modes.begin(), modes.end(), [&](const auto& mode) {
            return mode.first.first < single->Render.first || mode.first.second < single->Render.second;
        }), modes.end());
        std::stable_partition(modes.begin(), modes.end(), [&](const auto& mode) {
            return mode.second.Provider == single->Settings.Provider && mode.second.Preset == single->Settings.Preset;
        });
    }
    for (const auto& [render, config] : modes)
    {
        if (single && native.Remote && !_quality.BaseRouteTrial)
            if (auto trial = Probe(config, "full route with Native placement and maximum Native and Single GPU Upscaled quality", &native))
            {
                trial->Full = true;
                trial->ExpectedPresentOwner = native.PresentOwner;
                _quality.BaseRouteTrial = trial->Id;
                return trial;
            }
        if (canProbe)
            if (auto trial = Probe(config, single ?
                "measure Native layout at the maximum technique levels of Native and Single GPU Upscaled" :
                "measure Upscaled with Native layout and technique levels", &native)) return trial;
        if (const auto* sample = FindShort(config); sample && QualityPreserves(*sample, native))
        {
            if (!base || Better(WithExtraWindows(*sample), WithExtraWindows(*base), false, true)) base = sample;
            if (RemoteUpscaled() || QualityPasses(*sample))
            {
                base = sample;
                break;
            }
        }
    }
    if (!base && RemotePhase() && !modes.empty())
        return QualityUnanchoredPlacement(modes.front().second, native, canProbe);
    return {};
}

std::optional<Trial> QualityStrategy::QualityLowerTier(const Result*& base, bool canProbe)
{
    const auto& anchor = *base;
    const uint64_t pixels = uint64_t(anchor.Render.first) * anchor.Render.second;
    auto modes = ImageModes(anchor.Settings, ImageMode::Upscaled);
    const auto preferred = _preferredProviders.find(anchor.Settings.Owners[Post]);
    if (preferred != _preferredProviders.end())
        std::stable_partition(modes.begin(), modes.end(),
            [&](const auto& mode) { return mode.second.Provider == preferred->second; });
    for (const auto& [render, config] : modes)
    {
        if (uint64_t(render.first) * render.second >= pixels) continue;
        if (canProbe)
            if (auto trial = Probe(config, "measure a smaller internal size to raise technique quality", &anchor)) return trial;
        if (const auto* sample = FindShort(config); sample && QualityPasses(*sample) && QualityPreserves(*sample, anchor))
        {
            base = sample;
            break;
        }
    }
    return {};
}

bool QualityStrategy::QualityHigh(const Result& result) const
{
    if (!CompleteComposition(result)) return false;
    for (size_t i = 0; i < result.Activity.size(); ++i)
        if (result.Activity[i] && HasAdjustableLevels(i) && result.Settings.Levels[i] < High) return false;
    return true;
}

std::optional<Trial> QualityStrategy::QualityRaise(const Result*& base, Level limit, bool canProbe)
{
    if (auto trial = QualityRaiseGroup(base, limit, canProbe, false)) return trial;
    return RemoteUpscaled() ? QualityRaiseGroup(base, limit, canProbe, true) : std::nullopt;
}

std::optional<Trial> QualityStrategy::QualityRaiseGroup(const Result*& base, Level limit, bool canProbe, bool shadows)
{
    while (base && QualityPasses(*base))
    {
        const auto& anchor = *base;
        const auto raised = [&](Config config, size_t technique)
        {
            const auto level = anchor.Settings.Levels[technique];
            if (level == Off && !RemotePhase() && !Upscaled()) return config;
            for (int next = level + 1; next <= limit; ++next)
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
            if (!canProbe) return {};
            auto trial = Probe(config, std::move(reason), &anchor);
            if (trial) trial->Candidate = CandidateClass::RaiseQuality;
            return trial;
        };
        const auto passes = [&](const Result* sample) {
            return sample && QualityPasses(*sample) && QualityPreserves(*sample, anchor);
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
            const bool shadow = technique == TechniqueId::SunShadows || technique == TechniqueId::LocalShadows;
            if (RemoteUpscaled() && shadow != shadows) continue;
            const auto i = size_t(technique);
            auto config = raised(anchor.Settings, i);
            if (config == anchor.Settings) continue;
            if (auto trial = probe(config, "round: raise " + std::string(_techniques[i].Pass))) return trial;
            const auto* sample = FindShort(config);
            if (sample && sample->Activity[i] && QualityPreserves(*sample, anchor))
                upgrades.emplace_back(1000. / WithExtraWindows(*sample).Fps - 1000. / WithExtraWindows(anchor).Fps, i);
        }
        std::stable_sort(upgrades.begin(), upgrades.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
        auto combined = anchor.Settings;
        const Result* best = base;
        for (const auto& [cost, i] : upgrades)
        {
            const auto config = raised(combined, i);
            if (config == anchor.Settings || config == combined) continue;
            if (auto trial = probe(config, "round: combine the least costly measured upgrades")) return trial;
            if (const auto* sample = FindShort(config); passes(sample) && sample->Activity[i])
            {
                combined = config;
                if (Better(WithExtraWindows(*sample), WithExtraWindows(*best), false, true)) best = sample;
            }
        }
        base = best;
        if (base != &anchor) continue;
        if (!shadows && limit == Epic && anchor.Activity[ProbeQuality])
            for (int cadence = int(anchor.Settings.ProbeFrequency) + 1; cadence <= int(Frequency::Epic); ++cadence)
            {
                auto config = anchor.Settings;
                config.ProbeFrequency = Frequency(cadence);
                config = Canonical(std::move(config));
                if (config == anchor.Settings) continue;
                if (auto trial = probe(config, "increase reflection probe update frequency")) return trial;
                if (const auto* sample = FindShort(config); passes(sample) &&
                    Better(WithExtraWindows(*sample), WithExtraWindows(anchor), false, true))
                    base = sample;
                break;
            }
        if (base == &anchor) break;
    }
    return {};
}

std::optional<Trial> QualityStrategy::QualityCompareProviders(const Result*& base, const Result*& comparisonAnchor,
    bool canProbe, bool brief)
{
    if (!base) return {};
    if (!comparisonAnchor) comparisonAnchor = base;
    const auto& anchor = *comparisonAnchor;
    const auto& layout = anchor.Settings;
    const int owner = layout.Owners[Post];
    const auto preferred = _preferredProviders.find(owner);
    const auto pixels = [](Size size) { return uint64_t(size.first) * size.second; };
    std::set<int> tried{layout.Provider};
    std::vector<const Result*> measured{&anchor};
    for (const auto& [render, config] : ImageModes(layout, layout.Mode()))
    {
        if (RemoteUpscaled())
        {
            if (render == anchor.Render || render.first < anchor.Render.first || render.second < anchor.Render.second)
                continue;
        }
        else if (config.Provider == layout.Provider) continue;
        if (brief && !tried.insert(config.Provider).second) continue;
        const bool measure = !Upscaled() || brief || pixels(render) >= pixels(anchor.Render) ||
            (preferred != _preferredProviders.end() && config.Provider == preferred->second);
        if (canProbe && measure)
            if (auto trial = Probe(config, "compare reconstruction at the achieved technique levels", &anchor)) return trial;
        if (const auto* sample = FindShort(config); sample && QualityPreserves(*sample, anchor)) measured.push_back(sample);
    }
    if (const auto* best = BestQualityProbe(measured)) base = best;
    return {};
}

bool QualityStrategy::QualityPasses(const Result& sample) const
{
    return (!_recheckAttempts.count(sample.Id) || _rechecks.count(sample.Id)) &&
        GateFps(WithExtraWindows(sample)) >= Threshold[Quality];
}

const Result* QualityStrategy::BestQualityProbe(const std::vector<const Result*>& candidates, bool preferRechecked) const
{
    const auto better = [this](const Result& a, const Result& b) {
        return Better(WithExtraWindows(a), WithExtraWindows(b), false, true);
    };
    const auto evidence = [&](const Result& result) {
        return std::pair{QualityPasses(result), preferRechecked && _rechecks.count(result.Id) != 0};
    };
    const Result* best = nullptr;
    for (const auto* sample : candidates)
    {
        const bool rechecked = _rechecks.count(sample->Id);
        if (!rechecked && _recheckAttempts.count(sample->Id)) continue;
        const bool passing = QualityPasses(*sample);
        if (passing && sample->Settings.Upscaled())
        {
            const auto& layout = sample->Settings;
            const auto preferred = _preferredProviders.find(layout.Owners[Post]);
            if (preferred != _preferredProviders.end() && layout.Provider != preferred->second)
            {
                const Result* branded = nullptr;
                for (const auto* other : candidates)
                    if (other->Settings.Provider == preferred->second && other->Settings.Owners == layout.Owners &&
                        other->Settings.Sync == layout.Sync && QualityPasses(*other) && (!branded || better(*other, *branded)))
                        branded = other;
                if (branded && !QualityWins(WithExtraWindows(*sample), WithExtraWindows(*branded))) continue;
            }
        }
        if (!best || evidence(*sample) > evidence(*best) || (evidence(*sample) == evidence(*best) && better(*sample, *best)))
            best = sample;
    }
    return best;
}

std::optional<Trial> QualityStrategy::QualityRefine(QualityBranch& branch, unsigned probesAvailable, bool brief)
{
    if (!branch.Base) return {};
    if (Upscaled() && !brief && !branch.FinalTuning)
    {
        while (QualityPasses(*branch.Base) && !QualityHigh(*branch.Base))
        {
            // Reserve a resize and its first upgrade while still working at the starting resolution.
            const auto render = branch.Base->Render;
            const bool reserveLower = !RemotePhase() && render == branch.Candidates.front()->Render &&
                std::any_of(_imageModes.begin(), _imageModes.end(), [&](const auto& entry) {
                    const auto [owner, provider, preset] = entry.first;
                    return owner == branch.Base->Settings.Owners[Post] && ReconstructionMode(provider, preset) == ImageMode::Upscaled &&
                        uint64_t(entry.second.first) * entry.second.second < uint64_t(render.first) * render.second;
                });
            if (auto trial = QualityRaise(branch.Base, High, probesAvailable > (reserveLower ? 2u : 0u))) return trial;
            if (QualityHigh(*branch.Base) || RemotePhase()) break;
            const auto* previous = branch.Base;
            if (auto trial = QualityLowerTier(branch.Base, probesAvailable >= 2)) return trial;
            if (branch.Base == previous) break;
        }
        branch.FinalTuning = true;
        if (const auto* best = BestQualityProbe(branch.Candidates)) branch.Base = best;
    }
    if (!brief && !branch.ProviderAnchor)
    {
        const auto preferred = _preferredProviders.find(branch.Base->Settings.Owners[Post]);
        const bool compareBranded = Upscaled() && preferred != _preferredProviders.end() &&
            branch.Base->Settings.Provider != preferred->second;
        if (auto trial = QualityRaise(branch.Base, Epic, probesAvailable > unsigned(compareBranded))) return trial;
    }
    return QualityCompareProviders(branch.Base, branch.ProviderAnchor, probesAvailable != 0, brief);
}

void QualityStrategy::SeedQualityTransfers(const Config& base, Size baseRender)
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
    const auto* previous = RemoteUpscaled() && _quality.Incumbent ? &_quality.Incumbent->Settings : nullptr;
    const auto canMove = [&](size_t role) {
        return base.Owners[role] < 0 && (!previous || previous->Owners[role] < 0);
    };
    std::set<Config> seen, alternatives;
    const auto schedule = [&](Config config, bool inheritSync = false) {
        config = Canonical(std::move(config));
        if ((inheritSync && _qualityNativeLayouts.count(config.PlacementKey())) || config.Levels != base.Levels ||
            config.Owners == base.Owners || (!RemoteUpscaled() && !UsesStagePeer(config)) ||
            !seen.insert(config).second) return;
        const auto add = [&](Config candidate) {
            for (size_t role = 0; role < base.Owners.size(); ++role)
                if (!inheritSync && candidate.Owners[role] >= 0 && candidate.Owners[role] != base.Owners[role] &&
                    !candidate.SingleRemoteSunCascade && gain(role, candidate.Sync[role]) < -.04) return;
            auto control = base;
            const auto owner = candidate.Owners[Post];
            if (owner != base.Owners[Post])
            {
                const auto brand = _preferredProviders.find(owner);
                const int preferred = Upscaled() && brand != _preferredProviders.end() ? brand->second : base.Provider;
                std::optional<std::tuple<bool, bool, uint64_t, bool>> best;
                for (const auto& [postMode, render] : _imageModes)
                {
                    const auto [device, provider, preset] = postMode;
                    if (device != owner || ReconstructionMode(provider, preset) != base.Mode() ||
                        (Upscaled() && (render.first < baseRender.first || render.second < baseRender.second))) continue;
                    for (const auto& [controlMode, controlRender] : _imageModes)
                    {
                        const auto [controlDevice, controlProvider, controlPreset] = controlMode;
                        if (controlDevice != base.Owners[Post] || controlRender != render ||
                            ReconstructionMode(controlProvider, controlPreset) != base.Mode()) continue;
                        const auto rank = std::tuple{render == baseRender, provider == preferred,
                            uint64_t(render.first) * render.second, controlProvider == base.Provider};
                        if (best && rank <= *best) continue;
                        best = rank;
                        std::tie(candidate.Provider, candidate.Preset) = std::tie(provider, preset);
                        std::tie(control.Provider, control.Preset) = std::tie(controlProvider, controlPreset);
                    }
                }
                if (!best) return;
            }
            const bool currentTransfer = candidate.ProbeDelivery == base.ProbeDelivery &&
                std::all_of(roles.begin(), roles.end(), [&](size_t role) {
                    return candidate.Owners[role] < 0 || base.Owners[role] >= 0 || candidate.Sync[role] == current(role);
                });
            _quality.TransferControls.emplace(candidate, control);
            if (currentTransfer) _quality.Current.push_back(std::move(candidate));
            else if (alternatives.insert(candidate).second) _quality.Alternative.push_back(std::move(candidate));
        };
        add(config);
        if (inheritSync) return;
        const auto addAlternatives = [&](const Config& layout) {
            for (size_t i = 0; i < layout.Owners.size(); ++i)
            {
                if (layout.Owners[i] < 0 || !canMove(i)) continue;
                const auto& modes = _placements[i].Modes;
                for (size_t m = 1; m < modes.size(); ++m)
                {
                    auto alternate = layout;
                    alternate.Sync[i] = modes[m];
                    add(std::move(alternate));
                }
            }
            if (std::all_of(base.Owners.begin() + FirstProbe, base.Owners.begin() + _firstLocalShadow,
                [](int owner) { return owner < 0; }))
                for (const int delivery : {1, 2})
                {
                    auto alternate = layout;
                    alternate.ProbeDelivery = delivery;
                    alternate = Canonical(std::move(alternate));
                    if (alternate.ProbeDelivery) add(std::move(alternate));
                }
        };
        addAlternatives(config);
    };
    if (previous && UsesStagePeer(base))
    {
        const auto& upscaled = *previous;
        auto combined = base;
        for (size_t role = 0; role < base.Owners.size(); ++role)
        {
            if (base.Owners[role] >= 0 || upscaled.Owners[role] < 0) continue;
            const auto prior = _qualityGpu2Transfers[false].find({role, upscaled.Sync[role]});
            if (prior != _qualityGpu2Transfers[false].end() && prior->second < 0) continue;
            combined.Owners[role] = upscaled.Owners[role];
            combined.Sync[role] = upscaled.Sync[role];
            if (role == AO) combined.RemoteAOFilter = upscaled.RemoteAOFilter;
            if (role == SunShadow) combined.SingleRemoteSunCascade = upscaled.SingleRemoteSunCascade;
        }
        if (std::none_of(base.Owners.begin() + FirstProbe, base.Owners.begin() + _firstLocalShadow,
            [](int owner) { return owner >= 0; }))
            combined.ProbeDelivery = upscaled.ProbeDelivery;
        schedule(std::move(combined), true);
    }
    const auto* native = RemoteUpscaled() ? ModeLeader(false) : nullptr;
    if (native && native->Remote)
    {
        for (const auto& [key, improvement] : _qualityGpu2Transfers[false])
        {
            const auto [role, sync] = key;
            if (improvement <= 0 || !canMove(role)) continue;
            for (const int peer : _adapters)
            {
                auto config = base;
                config.Owners[role] = peer;
                config.Sync[role] = sync;
                if (role == AO) config.RemoteAOFilter = true;
                schedule(std::move(config), true);
                if (peer == _stagePeer) break;
            }
        }
        return;
    }
    for (const auto role : roles)
    {
        if (!canMove(role)) continue;
        auto config = base;
        config.Owners[role] = _stagePeer;
        if (role == AO) config.RemoteAOFilter = true;
        if (role == SunShadow) config.SingleRemoteSunCascade = false;
        schedule(config);
        if (role == SunShadow && _sunNearCascades + 1 < _sunCascadeCount)
        {
            config.SingleRemoteSunCascade = true;
            schedule(config);
        }
    }
    for (const auto [first, second] : PlacementGroups)
        if (canMove(first) && canMove(second))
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
            if (canMove(role)) config.Owners[role] = _stagePeer;
        schedule(std::move(config));
    }
}

std::optional<Trial> QualityStrategy::QualityUnanchoredPlacement(const Config& layout, const Result& incumbent, bool canProbe)
{
    auto& state = _quality;
    if (state.TransferControls.empty() && canProbe)
    {
        const auto mode = _imageModes.find({layout.Owners[Post], layout.Provider, layout.Preset});
        if (mode == _imageModes.end()) return {};
        SeedQualityTransfers(layout, mode->second);
    }
    for (const auto* queue : {&state.Current, &state.Alternative})
        for (const auto& config : *queue)
        {
            if (const auto* sample = FindShort(config); sample && sample->Remote && QualityPasses(*sample))
            {
                state.Base = sample;
                state.Current.clear();
                state.Alternative.clear();
                state.TransferControls.clear();
                return {};
            }
            if (canProbe)
                if (auto trial = Probe(config, "measure placement at protected technique levels without a short anchor", &incumbent))
                    return trial;
        }
    return {};
}

std::vector<const Result*> QualityStrategy::QualityTransfers(const std::vector<Config>& layouts) const
{
    const auto comparable = [](const Result& sample, const Result& control) {
        return sample.CommonEvidence.size() == control.CommonEvidence.size() &&
            std::equal(sample.CommonEvidence.begin(), sample.CommonEvidence.end(), control.CommonEvidence.begin(),
                [](const auto& a, const auto& b) { return a.Index == b.Index && a.Activity == b.Activity; });
    };
    std::vector<const Result*> candidates;
    for (const auto& settings : layouts)
    {
        const auto* control = QualityTransferControl(settings);
        const auto* sample = FindShort(settings);
        if (control && sample && sample->Remote && sample->Render == control->Render &&
            sample->Activity == control->Activity && comparable(*sample, *control))
            candidates.push_back(sample);
    }
    return candidates;
}

const Result* QualityStrategy::QualityTransferControl(const Config& candidate) const
{
    const auto& control = _quality.TransferControls.at(candidate);
    return control == _quality.Base->Settings ? _quality.Base : FindShort(control);
}

bool QualityStrategy::QualityTransferPasses(const Result& sample) const
{
    const auto* control = QualityTransferControl(sample.Settings);
    // Use the common windows for the relative gain even when the candidate also has supplemental windows.
    return control && sample.Fps >= control->Fps * (1. + QualityTransferMargin) && QualityPasses(sample);
}

void QualityStrategy::RecordQualityTransferEvidence()
{
    auto& state = _quality;
    for (const auto* queue : {&state.Current, &state.Alternative})
        for (const auto* sample : QualityTransfers(*queue))
        {
            // A finalist that passed the common windows gets a full-route chance before report-only transfers.
            if (!state.HadContender && _recheckAttempts.count(sample->Id) && _rechecks.count(sample->Id))
                state.Branches.front().Candidates.push_back(sample);
            else if (!QualityTransferPasses(*sample) && (!_recheckAttempts.count(sample->Id) || _rechecks.count(sample->Id)))
            {
                const auto& measured = WithExtraWindows(*sample);
                const auto rank = [](const Result& result) { return std::pair{result.Fps, -result.P95}; };
                if (!state.ReportOnly || rank(measured) > rank(WithExtraWindows(*state.ReportOnly)))
                    state.ReportOnly = sample;
            }
            if (_stagePeer != _adapters.front()) continue;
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
}

std::optional<Trial> QualityStrategy::NextTrial(Journal& journal, TrialBudget budget)
{
    const auto [remaining, probeCost, recheckCost, fullCost] = budget;
    auto& state = _quality;
    state.RefiningBranch.reset();
    const bool canProbe = remaining >= fullCost + probeCost;
    const auto* native = ModeLeader(false);
    const bool preserveNativeMaximum = Upscaled() && !RemotePhase() && native && QualityMaximum(*native);
    const auto probeSlots = [&](double reserved) {
        return unsigned(std::clamp(std::floor((remaining - fullCost - reserved) / probeCost), 0., 3.));
    };
    if (state.Finished || remaining < fullCost) return {};
    if (state.ResizeBeforeRetry && !state.ResizeAttempted)
    {
        state.ResizeAttempted = true;
        auto trial = Make(*state.ResizeBeforeRetry, "prepare Upscaled frame targets before retrying the Native layout", false);
        trial.RequireLive = trial.InspectImage = true;
        return trial;
    }
    if (!state.Seeded)
    {
        if (Upscaled() && native)
        {
            if (auto trial = QualityUpscaledBase(*native, state.Base, canProbe)) return trial;
        }
        else if (RemotePhase())
        {
            const auto& incumbent = *state.Incumbent;
            if (canProbe)
                if (auto trial = Probe(incumbent.Settings, Upscaled() ? "remeasure Upscaled anchor on common windows" :
                    "remeasure Native anchor on common windows", &incumbent))
                    return trial;
            state.Base = FindShort(incumbent.Settings, &incumbent);
            if (!state.Base)
                if (auto trial = QualityUnanchoredPlacement(incumbent.Settings, incumbent, canProbe)) return trial;
        }
        else if (canProbe)
        {
            if (auto trial = QualityLocalBase(state.Base)) return trial;
        }
        state.Seeded = true;
    }
    if (!state.TransfersSeeded && RemotePhase() && state.Base)
    {
        if (RemoteUpscaled() && native && native->Remote && state.Base->Remote)
            state.Branches.front().Candidates.push_back(state.Base);
        SeedQualityTransfers(state.Base->Settings, state.Base->Render);
        state.TransfersSeeded = true;
    }
    const bool canRecheck = !preserveNativeMaximum && remaining >= fullCost + recheckCost;
    while (!state.Ranked)
    {
        if (!state.Selected)
        {
            if (!RemotePhase() && state.Base)
            {
                auto& branch = state.Branches.front();
                if (!branch.Base)
                {
                    branch.Base = state.Base;
                    branch.Candidates.push_back(state.Base);
                }
                const auto slots = probeSlots(preserveNativeMaximum ? 0. : recheckCost);
                if (auto trial = QualityRefine(branch, slots, preserveNativeMaximum))
                {
                    state.RefiningBranch = 0;
                    return trial;
                }
            }
            std::vector<const Result*> contenders;
            if (RemotePhase() && state.Base)
            {
                const auto& queue = state.AlternativeOpened ? state.Alternative : state.Current;
                contenders = QualityTransfers(queue);
                contenders.erase(std::remove_if(contenders.begin(), contenders.end(),
                    [&](const Result* sample) { return !QualityTransferPasses(*sample); }), contenders.end());
                const double reserve = std::min<size_t>(4, contenders.size()) * recheckCost +
                    std::min<size_t>(2, contenders.size()) * probeCost;
                if (remaining >= fullCost + probeCost + reserve)
                {
                    for (const auto& config : queue)
                    {
                        if (_dispatched.count(config)) continue;
                        const auto& settings = state.TransferControls.at(config);
                        if (auto trial = Probe(settings, "measure placement anchor at the same internal resolution", state.Base))
                            return trial;
                        if (const auto* control = QualityTransferControl(config))
                            if (auto trial = Probe(config, state.AlternativeOpened ?
                                "compare alternative synchronization after CurrentFrame" :
                                "compare CurrentFrame placement at the anchor quality", control)) return trial;
                    }
                    if (!state.AlternativeOpened && contenders.empty())
                    {
                        state.AlternativeOpened = true;
                        continue;
                    }
                }
            }
            else if (!RemotePhase())
                for (const auto& [settings, sample] : _short)
                    if (!Upscaled() || !native || QualityPreserves(sample, *native)) contenders.push_back(&sample);
            const auto capacity = size_t(std::clamp(std::floor((remaining - fullCost) / recheckCost), 1., 4.));
            while (state.Finalists.size() < capacity)
            {
                const auto* sample = BestQualityProbe(contenders);
                if (!sample) break;
                state.Finalists.push_back(sample);
                contenders.erase(std::remove_if(contenders.begin(), contenders.end(), [&](const Result* other) {
                    return sample == other || (RemotePhase() && sample->Settings.Owners == other->Settings.Owners &&
                        sample->Settings.SingleRemoteSunCascade == other->Settings.SingleRemoteSunCascade);
                }), contenders.end());
            }
            if (RemotePhase() && state.Base && state.Base->Remote &&
                (Upscaled() || UsesStagePeer(state.Base->Settings)) &&
                QualityPasses(*state.Base) && state.Finalists.size() < capacity)
                state.Finalists.push_back(state.Base);
            state.Selected = true;
        }
        if (canRecheck)
            for (const auto* sample : state.Finalists)
                if (auto trial = RecheckFinalist(*sample)) return trial;
        if (RemotePhase())
        {
            std::vector<const Result*> passing;
            bool hadTransfers = false;
            for (const auto* sample : state.Finalists)
            {
                if (sample == state.Base)
                {
                    if (QualityPasses(*sample)) passing.push_back(sample);
                    continue;
                }
                hadTransfers = true;
                if (QualityTransferPasses(*sample))
                {
                    state.HadContender = true;
                    passing.push_back(sample);
                }
            }
            if (hadTransfers && !state.HadContender)
            {
                // The failed rechecks stay recorded. Finish this queue before considering alternative synchronization.
                state.Finalists.clear();
                state.Selected = false;
                continue;
            }
            if (state.Base) RecordQualityTransferEvidence();
            for (auto& branch : state.Branches)
            {
                const auto* best = BestQualityProbe(passing, true);
                if (!best) break;
                branch.Base = best;
                branch.Candidates.push_back(best);
                passing.erase(std::find(passing.begin(), passing.end(), best));
            }
        }
        journal.Config("PlacementDecision", state.HadContender ? "select placement finalists by comparable FPS" :
            RemotePhase() ? "no placement met both the relative FPS gain and Quality minimum" : "select measured image finalists");
        state.Ranked = true;
    }
    if (RemotePhase())
        for (size_t i = 0; i < state.Branches.size(); ++i)
        {
            const size_t branch = state.Branch++ % state.Branches.size();
            auto& refinement = state.Branches[branch];
            const auto slots = probeSlots(0.);
            if (auto trial = QualityRefine(refinement, slots, false))
            {
                state.RefiningBranch = branch;
                return trial;
            }
        }
    std::vector<const Result*> routes;
    if (RemotePhase())
    {
        for (const auto& branch : state.Branches)
        {
            routes.insert(routes.end(), branch.Candidates.begin(), branch.Candidates.end());
            if (branch.Base) routes.push_back(branch.Base);
        }
    }
    else
        for (const auto& [settings, sample] : _short) routes.push_back(&sample);
    routes.erase(std::remove_if(routes.begin(), routes.end(), [&](const Result* sample) {
        return FullRouteCovered(*sample) || (Upscaled() && native && !QualityPreserves(*sample, *native));
    }), routes.end());
    if (const auto* best = BestQualityProbe(routes, !RemotePhase()))
    {
        if (!RemotePhase() && canRecheck)
        {
            if (auto trial = RecheckFinalist(*best)) return trial;
            if (!QualityPasses(*best))
            {
                routes.erase(std::remove_if(routes.begin(), routes.end(), [&](const Result* sample) {
                    return _rechecks.count(sample->Id) || _recheckAttempts.count(sample->Id);
                }), routes.end());
                if (const auto* next = BestQualityProbe(routes))
                    if (auto trial = RecheckFinalist(*next)) return trial;
            }
        }
        return Confirm(WithExtraWindows(*best));
    }
    if (!state.ReportOnly || FullRouteCovered(*state.ReportOnly)) return {};
    auto trial = Confirm(WithExtraWindows(*state.ReportOnly));
    trial.Source = "confirm best non-qualifying Multi-GPU placement for report";
    return trial;
}

void QualityStrategy::EndPhase(BistroBenchmarkData::RunJournal& journal, const std::string& prefix)
{
    if (_phase == SearchPhase::LocalNative && !_nativeMemoryLimit.empty())
        journal.Config(prefix + ".StartupMemoryLimit", _nativeMemoryLimit);
    if (_quality.BaseRouteTrial) journal.Config(prefix + ".BaseRouteTrial", std::to_string(_quality.BaseRouteTrial));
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
            const auto* single = BestReference(Upscaled());
            const auto* placementRejection = single ? QualityPlacementRejection(*transfer, *single) : nullptr;
            if (placementRejection) criterion = placementRejection;
            else QualityWins(*transfer, incumbent, &criterion);
            journal.Config(prefix + ".RankingCriterion", criterion ? criterion : "same rank");
            if (QualityPreserves(*transfer, incumbent))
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
            !_quality.HadContender ? "no matched transfer reached 28 FPS with at least 0.5% gain" :
            "at least one qualifying transfer measured on common windows");
    }
    journal.Config(prefix + ".FinalStatus", !confirmed ? "no new full route confirmed" :
        confirmed->Fps >= Threshold[Quality] ? "confirmed" : "full route below minimum FPS");
    if (leader) _stageLeaders[Upscaled()] = *leader;
}

bool QualityStrategy::SameImage(const Result& a, const Result& b)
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

auto QualityStrategy::QualityImageRank(const Result& result) const
{
    bool allHigh = true;
    unsigned active = 0, high = 0, medium = 0, epic = 0;
    for (size_t i = 0; i < result.Activity.size(); ++i)
    {
        if (!result.Activity[i]) continue;
        ++active;
        if (!HasAdjustableLevels(i)) continue;
        const auto level = result.Settings.Levels[i];
        allHigh &= level >= High;
        high += level >= High;
        medium += level >= Medium;
        epic += level == Epic;
    }
    const uint64_t pixels = uint64_t(result.Render.first) * result.Render.second;
    const auto probe = result.Activity[ProbeQuality] ? result.Settings.Levels[ProbeQuality] : Off;
    return std::tuple{CompleteComposition(result), active, allHigh, allHigh ? pixels : 0, high, medium, pixels, epic,
        probe, probe == Off ? Frequency::Off : result.Settings.ProbeFrequency};
}

bool QualityStrategy::Better(const Result& a, const Result& b, bool preferDetail, bool shortWindow, const char** criterion) const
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
        const auto* native = !a.Remote && !b.Remote ? BestReference(false) : ModeLeader(false);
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
    if (meetsA && a.Settings.Mode() == b.Settings.Mode())
    {
        const bool currentA = CurrentFrame(a.Settings), currentB = CurrentFrame(b.Settings);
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

const Result* QualityStrategy::Best(bool upscaled, bool remote) const
{
    const Result* best = nullptr;
    for (const auto& result : _confirmed)
        if (result.Settings.Upscaled() == upscaled && result.Remote == remote && (!best || QualityWins(result, *best)))
            best = &result;
    return best;
}

const Result* QualityStrategy::Winner() const
{
    const auto* native = ModeLeader(false);
    if (native && QualityMaximum(*native)) return native;
    const auto* upscaled = ModeLeader(true);
    return upscaled && (!native || Better(*upscaled, *native)) ? upscaled : native;
}

bool QualityStrategy::QualityWins(const Result& candidate, const Result& incumbent, const char** criterion) const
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

const Result* QualityStrategy::ModeLeader(bool upscaled) const
{
    const auto& leader = _stageLeaders[upscaled];
    return leader ? &*leader : BestReference(upscaled);
}

QualityStrategy::ModeReport QualityStrategy::SelectReport(bool upscaled, const Result*) const
{
    const auto* best = ModeLeader(upscaled);
    const auto* reference = BestReference(upscaled);
    const auto* remote = !_remote ? nullptr : (best && best->Remote ? best : Best(upscaled, true));
    ModeReport report{best, reference, remote};
    if (reference && remote)
    {
        report.Rejection = QualityPlacementRejection(*remote, *reference);
        report.ReportGain = QualityPreserves(*remote, *reference);
        report.SameImage = SameImage(*remote, *reference);
    }
    return report;
}
} // namespace

const SearchDefinition QualityDefinition = [] {
    SearchDefinition definition{};
    definition.Create = [](decltype(Techniques)& techniques) -> std::unique_ptr<SearchStrategy> {
        return std::make_unique<QualityStrategy>(techniques);
    };
    definition.InitialLevel = High;
    definition.ForceNativeStart = true;
    definition.PrimaryLimit = .75;
    definition.SupplementalLimit = 1.;
    return definition;
}();
} // namespace BistroPlacement
