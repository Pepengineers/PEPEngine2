#include "BistroSearchShared.h"
#include <cmath>
#include <numeric>

namespace BistroPlacement
{
namespace
{
constexpr double PerformanceMargin = .005;

constexpr bool RecheckCandidate(double fps, double p95)
{
    // Allow 5% extra p95 only for admission to the supplemental windows.
    return MeetsPerformance(fps, p95 / 1.05);
}
static_assert(RecheckCandidate(67.6, 20.0033) && RecheckCandidate(60., 21.) &&
    !RecheckCandidate(60., 21.01) && !RecheckCandidate(59., 20.) && !MeetsPerformance(60., 21.));

constexpr bool RecheckRestoration(double fps, double p95, double control)
{
    return fps >= control * .95 || RecheckCandidate(fps, p95);
}
static_assert(RecheckRestoration(56.57, 24.32, 58.44) && !RecheckRestoration(47.38, 28.44, 58.44));

std::optional<size_t> SinglePerformanceTransfer(const Config& control, const Config& candidate)
{
    std::optional<size_t> changed;
    for (size_t role = 0; role < control.Owners.size(); ++role)
        if (control.Owners[role] != candidate.Owners[role])
        {
            if (changed) return {};
            changed = role;
        }
    return changed;
}

class PerformanceStrategy final : public SearchStrategy
{
public:
    explicit PerformanceStrategy(decltype(Techniques)& techniques) : SearchStrategy(Performance, techniques) {}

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
    double _windowSetup = .5;
    TrialBudget Budget(double remaining) const override
    {
        const auto cost = [&](const auto& windows) {
            double seconds = 0;
            for (const auto& window : windows)
                seconds += _timing.Warmup + 1 + window.End - window.Begin + _windowSetup;
            return seconds;
        };
        return {remaining, cost(_timing.Primary), cost(_timing.Supplemental), FullReserve()};
    }

    std::optional<double> ObservePreparation(bool full, size_t, double legSetup, double) override
    {
        _windowSetup = std::max(.25, _windowSetup * .75 + legSetup * .25);
        if (full) _setupReserve = std::max(2., legSetup);
        return {};
    }

    const char* FinalStatus(const Result& r) const override
    {
        return PerformancePasses(r) ? "target reached" : "reserve: Performance target not reached";
    }
    const char* ResultStatus(const Result& r) const override
    {
        return PerformancePasses(r) ? "confirmed" : "reserve below target";
    }
    const char* ReflectionPreference() const override { return "update cadence, spatial quality, FPS/P95"; }
    void AppendPreset(ConsoleVariablePatch& patch, const Result& best) const override
    {
        patch.emplace_back(L"App.NPC.PresetCount", std::to_string(best.People));
        patch.emplace_back(L"App.Fox.PresetCount", std::to_string(best.Foxes));
        patch.emplace_back(L"App.Physics.Quality", std::to_string(int(best.Settings.Density)));
        patch.emplace_back(L"App.Physics.SimulationEnabled", "true");
    }
    void ReportMetrics(Journal& journal, const std::string& prefix, const Result& r) const override
    {
        journal.Config(prefix + "CPU.People", std::to_string(r.People));
        journal.Config(prefix + "CPU.Foxes", std::to_string(r.Foxes));
        journal.Config(prefix + "CPU.DynamicBodies", std::to_string(r.DynamicBodies));
        journal.Config(prefix + "CPU.PhysicsCategory", std::to_string(int(r.Settings.Density)));
        journal.Config(prefix + "CPU.MeanUpdateMs", BistroBenchmarkData::RunJournal::Number(r.CpuMs));
    }
    bool ChainStopped() const override { return _performanceStopped[Upscaled()]; }
    bool ExtendProbe(double, double, bool missing, TrialBudget budget) const override
    {
        // Compare primary windows first, then extend the shortlist as a group.
        return missing && budget.Remaining >= budget.Full + budget.Recheck;
    }
    TrialFailure Timeout(const Trial& trial, bool stalled) const override
    {
        if (stalled) return TrialFailure::RemotePublicationStalled;
        return trial.Full ? TrialFailure::MeasurementBudget : TrialFailure::FullRouteReserve;
    }
    const char* ConfirmationSource(const Result& r) const override
    {
        return _phase == SearchPhase::LocalNative && GateFps(r) < Threshold[Performance] ?
            "confirm fastest below-target Native probe for reference / trial " : "finalist of trial ";
    }

    struct PerformancePhase
    {
        std::optional<Result> Anchor;
        const Result* Control = nullptr;
        std::set<Config> RejectedRestorations;
        const Result* Restored = nullptr;
        std::set<Config> SlowShadowControls;
        std::vector<Config> Current, Combinations, Alternative;
        std::map<Config, Config> Controls;
        std::map<Config, double> TransferCosts;
        std::vector<const Result*> Layouts, Finalists;
        std::vector<size_t> Full;
        double PlacementBudget = 0;
        size_t SingleCount = 0;
        size_t NextLayout = 0;
        const Result* LowProbe = nullptr;
        bool BoundaryDone = false;
        bool TryInherited = false;
        bool Seeded = false, Combined = false, Ranked = false, Finalized = false, Finished = false;
    };
    PerformancePhase _performancePhase;
    std::array<double, std::size(Techniques)> _removalSavings{};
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
    std::array<std::optional<Result>, 2> _lowSingle, _lowRemote;
    std::optional<Trial> MeasureBoundary(TrialBudget budget);
    std::optional<Trial> RecoverQuality(const Result& low, TrialBudget budget);
    bool PerformancePasses(const Result& result) const;
    bool PerformanceBetter(const Result& a, const Result& b, const char** criterion = nullptr) const;
    const Result* PickPerformance(const std::vector<const Result*>& candidates, bool windows, bool fastest = false) const;
    std::optional<Trial> PerformanceProbe(const Config& config, std::string source, const Result* parent = nullptr);
    std::optional<Trial> PerformanceNative(const Result*& base);
    std::optional<Trial> PerformanceImage(const Config& layout, const Result*& base, const Result* reference,
        bool compare, bool lower = false);
    std::optional<Trial> PerformanceOptimize(const Result*& base, size_t width, bool brief = false);
    std::optional<Trial> PerformanceReduce(const Result*& base, Level floor, size_t width);
    std::optional<Config> RestoreOnPeer(const Config& base) const;
    void SeedPerformanceTransfers(const Config& settings, bool reconsider = false);
    const Result* PerformanceControl(const Result& sample) const;
    std::optional<Trial> PerformanceTransferProbe(const std::vector<Config>& layouts, const Config* baseline = nullptr,
        bool deferred = false);

    static bool BeatsPerformanceMargin(double fps, double reference) { return fps >= reference * (1. + PerformanceMargin); }
    static bool LosesPerformanceMargin(const Result& candidate, const Result& control)
    {
        return candidate.Fps < control.Fps * (1. - PerformanceMargin) &&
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
};

Trial PerformanceStrategy::InitialTrial(const MemoryCheck& check)
{
    _minimum.Density = Low;
    const bool mediumFits = !check || check(Patch(_medium)).empty();
    auto trial = Make(mediumFits ? _medium : _minimum, mediumFits ? "first Native Medium probe" :
        "first Native minimum probe after Medium exceeded the estimated memory budget", false);
    trial.RequireLive = true;
    return trial;
}

bool PerformanceStrategy::StartPhase()
{
    _performancePhase = {};
    if (RemotePhase() && ModeLeader(Upscaled()))
    {
        _performancePhase.Anchor = *ModeLeader(Upscaled());
        _transferAnchor = _performancePhase.Anchor;
    }
    return !RemotePhase() || (!_performanceStopped[Upscaled()] && _performancePhase.Anchor.has_value());
}

bool PerformanceStrategy::PerformancePasses(const Result& result) const
{
    return MeetsPerformance(result.Fps, result.P95);
}

bool PerformanceStrategy::PerformanceBetter(const Result& a, const Result& b, const char** criterion) const
{
    const auto rank = [this](const Result& r) {
        size_t active = 0, medium = 0, high = 0, epic = 0, low = 0;
        for (size_t i = 0; i < r.Activity.size(); ++i)
        {
            if (!r.Activity[i]) continue;
            ++active;
            if (!HasAdjustableLevels(i)) continue;
            const auto level = r.Settings.Levels[i];
            low += level == Low;
            medium += level >= Medium;
            high += level >= High;
            epic += level == Epic && _values[i][Epic] != _values[i][High];
        }
        const auto& c = r.Settings;
        std::set<size_t> stale;
        for (size_t i = 0; i < c.Sync.size(); ++i)
            if (c.Owners[i] >= 0 && !_placements[i].Modes.empty() && c.Sync[i] != _placements[i].Modes.front())
                stale.insert(i >= _firstLocalShadow ? _firstLocalShadow : i);
        if (c.ProbeDelivery) stale.insert(FirstProbe);
        const bool resolutionFirst = KeepsComposition(c) && CompleteComposition(r) && !low && high > medium - high;
        const auto pixels = uint64_t(r.Render.first) * r.Render.second;
        return std::tuple{active, -int(stale.size()), resolutionFirst, resolutionFirst ? pixels : 0,
            medium, high, pixels, epic, c.ProbeFrequency, c.Levels[ProbeQuality], c.Density, r.Fps, -r.P95};
    };
    if (PerformancePasses(a) != PerformancePasses(b))
    {
        if (criterion) *criterion = "60 FPS and p95 at most 20 ms";
        return PerformancePasses(a);
    }
    const auto left = rank(a), right = rank(b);
    if (std::get<0>(left) == std::get<0>(right) && std::get<1>(left) == std::get<1>(right) &&
        a.Settings.ProbeDelivery && b.Settings.ProbeDelivery && a.ReflectionAgeMs && b.ReflectionAgeMs &&
        a.ReflectionAgeMs != b.ReflectionAgeMs)
    {
        if (criterion) *criterion = "measured reflection data age";
        return a.ReflectionAgeMs < b.ReflectionAgeMs;
    }
    if (criterion) *criterion = RankCriterion(left, right, {"active techniques", "fewer delayed techniques",
        "High majority without Low", "internal size at High majority", "Medium technique count", "High technique count",
        "internal size", "Epic technique count", "reflection cadence", "reflection detail", "CPU density", "FPS", "p95"});
    if (left != right) return left > right;
    const auto branded = [this](const Result& result) {
        const auto it = _preferredProviders.find(result.Settings.Owners[Post]);
        return it != _preferredProviders.end() && it->second == result.Settings.Provider;
    };
    return branded(a) && !branded(b);
}

const Result* PerformanceStrategy::PickPerformance(const std::vector<const Result*>& candidates, bool windows, bool fastest) const
{
    const auto sample = [&](const Result& r) -> const Result& { return windows ? WithExtraWindows(r) : r; };
    const auto usable = [&](const Result* r) {
        return !windows || !_recheckAttempts.count(r->Id) || _rechecks.count(r->Id);
    };
    const auto stableTail = [](const Result& r) { return r.P95 > 0. && r.P95 <= 20.; };
    bool passing = false, stable = false;
    for (const auto* r : candidates)
        if (usable(r))
        {
            passing |= PerformancePasses(sample(*r));
            stable |= stableTail(sample(*r));
        }
    double peak = 0;
    size_t peakActive = 0;
    for (const auto* r : candidates)
        if (usable(r) && (!stable || stableTail(sample(*r))) && sample(*r).Fps >= peak)
        {
            const auto& current = sample(*r);
            const size_t active = std::count(current.Activity.begin(), current.Activity.end(), true);
            peakActive = current.Fps > peak ? active : std::max(active, peakActive);
            peak = current.Fps;
        }
    // Compare measured ages within the delayed-reflection group first. Mixing
    // incomparable ages into the same reduction makes the winner order-dependent.
    const Result* best = nullptr;
    const Result* bestWithAge = nullptr;
    for (const auto* r : candidates)
    {
        if (!usable(r)) continue;
        const auto& current = sample(*r);
        const bool restored = current.Remote && size_t(std::count(current.Activity.begin(), current.Activity.end(), true)) > peakActive;
        if (passing ? !PerformancePasses(current) : (stable && !stableTail(current)) ||
            current.Fps < peak * (restored ? .95 : .97)) continue;
        auto& winner = !fastest && current.Settings.ProbeDelivery && current.ReflectionAgeMs ? bestWithAge : best;
        if (!winner || (fastest ? std::pair{current.Fps, -current.P95} > std::pair{sample(*winner).Fps, -sample(*winner).P95}
                              : PerformanceBetter(current, sample(*winner))))
            winner = r;
    }
    if (bestWithAge && (!best || PerformanceBetter(sample(*bestWithAge), sample(*best)))) return bestWithAge;
    return best;
}

std::optional<Trial> PerformanceStrategy::PerformanceProbe(const Config& config, std::string source, const Result* parent)
{
    auto trial = Probe(config, std::move(source), parent);
    if (trial)
    {
        trial->ExpectedPresentOwner = trial->Settings.Owners[Post];
        if (RemotePhase()) EstimateTransfers(*trial);
    }
    return trial;
}

std::optional<Trial> PerformanceStrategy::PerformanceNative(const Result*& base)
{
    const auto measure = [&](Config config, const char* reason) -> std::optional<Trial> {
        auto modes = ImageModes(config, ImageMode::NativeAA);
        if (modes.empty()) return {};
        const auto taa = std::find_if(modes.begin(), modes.end(), [](const auto& mode) { return mode.second.Provider == int(Provider::TAA); });
        config.Provider = (taa == modes.end() ? modes.front() : *taa).second.Provider;
        config.Preset = (taa == modes.end() ? modes.front() : *taa).second.Preset;
        if (base)
        {
            config.Provider = base->Settings.Provider;
            config.Preset = base->Settings.Preset;
            config.Density = base->Settings.Density;
        }
        if (auto trial = PerformanceProbe(config, reason, base)) return trial;
        if (const auto* measured = FindShort(Canonical(config))) base = measured;
        return {};
    };
    if (auto trial = measure(_medium, "Native Medium at full density")) return trial;
    if (base)
    {
        if (PerformancePasses(*base))
            if (auto trial = PerformanceImage(base->Settings, base, nullptr, true)) return trial;
        if (!PerformancePasses(WithExtraWindows(*base)) && WithExtraWindows(*base).CpuMs >= 1000. / 60. * .5)
        {
            const auto* original = base;
            for (auto density : {High, Medium, Low})
            {
                auto config = original->Settings;
                config.Density = density;
                if (auto trial = PerformanceProbe(config, "isolate CPU density at the same image settings", original)) return trial;
                const auto* sample = FindShort(config);
                if (!sample) continue;
                const auto pair = MatchPerformanceWindows(*sample, *original, false);
                const auto improvement = MatchPerformanceWindows(*sample, *base, false);
                if (pair && pair->Wins() && improvement && improvement->Candidate.Fps > improvement->Control.Fps) base = sample;
                if (PerformancePasses(WithExtraWindows(*sample)))
                {
                    base = sample;
                    break;
                }
            }
        }
    }
    if (base && PerformancePasses(WithExtraWindows(*base)))
    {
        if (auto trial = measure(_high, "Native High boundary")) return trial;
        if (base->Settings.Levels == _high.Levels && PerformancePasses(WithExtraWindows(*base)))
        {
            auto epic = _high;
            for (size_t i = 0; i < epic.Levels.size(); ++i)
                if (HasAdjustableLevels(i) && epic.Levels[i] != Off) epic.Levels[i] = Epic;
            if (auto trial = measure(Canonical(epic), "Native Epic boundary")) return trial;
        }
    }
    else
    {
        base = nullptr;
        if (auto trial = measure(_minimum, "Native full minimum composition")) return trial;
        if (auto trial = PerformanceImage(_minimum, base, nullptr, true)) return trial;
    }
    return {};
}

std::optional<Trial> PerformanceStrategy::PerformanceImage(const Config& layout, const Result*& base, const Result* reference,
    bool compare, bool lower)
{
    auto modes = ImageModes(layout, layout.Upscaled() ? ImageMode::Upscaled : ImageMode::NativeAA);
    if (modes.empty()) return {};
    if (!layout.Upscaled())
    {
        std::vector<const Result*> measured;
        for (const auto& [size, config] : modes)
        {
            if (auto trial = PerformanceProbe(config, "compare Native AA at identical quality and 1:1", reference)) return trial;
            if (const auto* sample = FindShort(config)) measured.push_back(sample);
        }
        if (const auto* fastest = PickPerformance(measured, true, true)) base = fastest;
        return {};
    }
    std::vector<int> providers;
    const auto preferred = _preferredProviders.find(layout.Owners[Post]);
    const int brand = preferred == _preferredProviders.end() ? -1 : preferred->second;
    for (const auto provider : {reference ? layout.Provider : brand, brand, int(Provider::FSR), int(Provider::XeSS),
        int(Provider::NIS), int(Provider::DLSS)})
        if (std::find(providers.begin(), providers.end(), provider) == providers.end()) providers.push_back(provider);
    const auto pixels = [](Size size) { return int64_t(size.first) * size.second; };
    std::vector<const Result*> measured;
    for (const int provider : providers)
    {
        std::vector<std::pair<Size, Config>> steps;
        for (const auto& step : modes)
            if (step.second.Provider == provider) steps.push_back(step);
        if (steps.empty()) continue;
        size_t index = 0;
        if (reference)
        {
            const auto nearest = std::min_element(steps.begin(), steps.end(), [&](const auto& a, const auto& b) {
                return std::abs(pixels(a.first) - pixels(reference->Render)) < std::abs(pixels(b.first) - pixels(reference->Render));
            });
            index = size_t(nearest - steps.begin());
        }
        if (lower)
        {
            if (index + 1 == steps.size()) return {};
            ++index;
            steps.resize(index + 1);
        }
        bool climbing = false;
        while (true)
        {
            const auto& config = steps[index].second;
            if (auto trial = PerformanceProbe(config, "measure SDK at its actual internal resolution", reference)) return trial;
            const auto* sample = FindShort(config);
            if (sample) measured.push_back(sample);
            if (lower) break;
            if (sample && PerformancePasses(WithExtraWindows(*sample)))
            {
                if (!index) break;
                climbing = true;
                --index;
            }
            else
            {
                if (climbing || index + 1 == steps.size()) break;
                ++index;
            }
        }
        if (!compare && (!measured.empty() || lower)) break;
    }
    if (base) measured.push_back(base);
    if (const auto* best = PickPerformance(measured, true)) base = best;
    return {};
}

std::optional<Trial> PerformanceStrategy::PerformanceReduce(const Result*& base, Level floor, size_t width)
{
    const auto* origin = base;
    std::vector<const Result*> beam{origin};
    std::vector<const Result*> measured{origin};
    if (floor == Off && !RemotePhase())
    {
        // The confirmation reserve can end the search before the first beam
        // expansion reaches shadows. Measure the combined cost first, then
        // isolate each effect and its interactions on the same route windows.
        constexpr TechniqueId priority[]{TechniqueId::Water, TechniqueId::SunShadows, TechniqueId::LocalShadows};
        unsigned active = 0;
        for (size_t bit = 0; bit < std::size(priority); ++bit)
        {
            const auto i = size_t(priority[bit]);
            if (origin->Activity[i] && origin->Settings.Levels[i] != Off) active |= 1u << bit;
        }
        for (unsigned mask : {7u, 3u, 2u, 1u, 4u, 5u, 6u})
        {
            if ((mask & active) != mask) continue;
            auto config = origin->Settings;
            for (size_t bit = 0; bit < std::size(priority); ++bit)
                if (mask & (1u << bit)) config.Levels[size_t(priority[bit])] = Off;
            config = Canonical(std::move(config));
            if (auto trial = PerformanceProbe(config, "measure water and shadow removal", origin)) return trial;
            if (const auto* sample = FindShort(config)) measured.push_back(sample);
        }
        if (const auto* best = PickPerformance(measured, true))
        {
            if (PerformancePasses(WithExtraWindows(*best)))
            {
                base = best;
                return {};
            }
            if (best != origin) beam.insert(beam.begin(), best);
        }
    }
    for (size_t depth = 0; depth < std::size(Techniques) * (floor == Off ? 1 : 3); ++depth)
    {
        std::vector<const Result*> next;
        std::set<Config> seen;
        for (const auto* parent : beam)
        {
            for (int level = Epic; level > floor; --level)
            {
                bool useful = false;
                for (size_t i = 0; i < parent->Activity.size(); ++i)
                {
                    const auto current = parent->Settings.Levels[i];
                    if (!parent->Activity[i] || current == Off || (floor != Off && current != level)) continue;
                    if (floor == Off ? !_techniques[i].Enable && !_techniques[i].ScaledOff : !HasAdjustableLevels(i)) continue;
                    auto config = parent->Settings;
                    if (floor == Off) config.Levels[i] = Off;
                    else
                    {
                        int lower = level - 1;
                        while (lower >= Low && (QualityValue(i, Level(lower)) < 0 ||
                            QualityValue(i, Level(lower)) == QualityValue(i, current))) --lower;
                        if (lower < Low) continue;
                        config.Levels[i] = Level(lower);
                    }
                    config = Canonical(std::move(config));
                    if (config == parent->Settings || !seen.insert(config).second) continue;
                    if (auto trial = PerformanceProbe(config, floor == Off ? "measure effect removal combination" :
                        "measure quality reduction and whole-frame savings", parent)) return trial;
                    if (const auto* sample = FindShort(config); sample &&
                        (!_recheckAttempts.count(sample->Id) || _rechecks.count(sample->Id)))
                    {
                        const auto pair = MatchPerformanceWindows(*sample, *parent, false);
                        useful |= pair && pair->Wins();
                        next.push_back(sample);
                    }
                }
                if (useful || floor == Off) break;
            }
        }
        if (next.empty()) break;
        measured.insert(measured.end(), next.begin(), next.end());
        if (const auto* best = PickPerformance(next, true); best && PerformancePasses(WithExtraWindows(*best)))
        {
            base = best;
            return {};
        }
        std::stable_sort(next.begin(), next.end(), [&](const auto* a, const auto* b) {
            const auto& left = WithExtraWindows(*a);
            const auto& right = WithExtraWindows(*b);
            const auto cost = [](const Result& r) { return std::max(1000. / r.Fps, r.P95 * (1000. / 60. / 20.)); };
            return cost(left) < cost(right);
        });
        if (next.size() > width) next.resize(width);
        beam = std::move(next);
    }
    if (const auto* best = PickPerformance(measured, true)) base = best;
    return {};
}

std::optional<Trial> PerformanceStrategy::PerformanceOptimize(const Result*& base, size_t width, bool brief)
{
    if (!base || brief) return {};
    const auto* boundary = !RemotePhase() && base == _performancePhase.LowProbe ? FindFull(base->Settings, base) : nullptr;
    if (boundary && !PerformancePasses(*boundary))
    {
        if (auto trial = PerformanceReduce(base, Off, width)) return trial;
    }
    else if (!boundary && !PerformancePasses(WithExtraWindows(*base)))
    {
        const auto* origin = base;
        if (WithExtraWindows(*base).CpuMs >= 1000. / 60. * .5)
            for (int density = base->Settings.Density - 1; density >= Low; --density)
            {
                auto config = origin->Settings;
                config.Density = Level(density);
                if (auto trial = PerformanceProbe(config, "test CPU relief before reducing image quality", origin)) return trial;
                if (const auto* sample = FindShort(config))
                {
                    const auto pair = MatchPerformanceWindows(*sample, *base, false);
                    if (PerformancePasses(WithExtraWindows(*sample)) || (pair && pair->Wins()))
                        base = sample;
                }
                if (PerformancePasses(WithExtraWindows(*base))) break;
            }
        if (!PerformancePasses(WithExtraWindows(*base)))
            if (auto trial = PerformanceReduce(base, Low, width)) return trial;
        if (!PerformancePasses(WithExtraWindows(*base)))
        {
            auto minimum = base->Settings;
            minimum.ProbeFrequency = _minimum.ProbeFrequency;
            for (size_t i = 0; i < minimum.Levels.size(); ++i)
                if (minimum.Levels[i] != Off && HasAdjustableLevels(i)) minimum.Levels[i] = _minimum.Levels[i];
            minimum = Canonical(std::move(minimum));
            if (auto trial = PerformanceProbe(minimum, "verify full minimum before disabling techniques", base)) return trial;
            if (const auto* sample = FindShort(minimum))
            {
                base = sample;
                if (!PerformancePasses(WithExtraWindows(*base)) && _lowSingle[Upscaled()] &&
                    !PerformancePasses(*_lowSingle[Upscaled()]))
                    if (auto trial = PerformanceReduce(base, Off, width)) return trial;
            }
        }
    }
    if (!PerformancePasses(WithExtraWindows(*base)) && !(boundary && PerformancePasses(*boundary))) return {};
    for (int target = Low; target <= Epic; ++target)
    {
        for (;;)
        {
            std::vector<const Result*> upgrades;
            for (size_t i = 0; i < base->Activity.size(); ++i)
            {
                auto config = base->Settings;
                const auto level = config.Levels[i];
                if (target == Low ? (level != Off || _minimum.Levels[i] == Off) :
                    (!base->Activity[i] || !HasAdjustableLevels(i) || level >= target)) continue;
                config.Levels[i] = target == Low ? _minimum.Levels[i] : Level(target);
                if (level == Off && i == ProbeQuality)
                {
                    config.ProbeFrequency = _minimum.ProbeFrequency;
                    config.ProbeCapture = _minimum.ProbeCapture;
                }
                config = Canonical(std::move(config));
                if (config == base->Settings) continue;
                if (auto trial = PerformanceProbe(config, target == Low ? "restore one disabled technique" :
                    "measure the cost of one quality increase", base)) return trial;
                if (const auto* sample = FindShort(config); sample && PerformancePasses(WithExtraWindows(*sample)))
                    upgrades.push_back(sample);
            }
            if (upgrades.empty()) break;
            const auto cheapest = std::max_element(upgrades.begin(), upgrades.end(), [&](auto* a, auto* b) {
                return WithExtraWindows(*a).Fps < WithExtraWindows(*b).Fps;
            });
            auto combined = base->Settings;
            const auto* next = *cheapest;
            std::stable_sort(upgrades.begin(), upgrades.end(), [&](auto* a, auto* b) {
                return WithExtraWindows(*a).Fps > WithExtraWindows(*b).Fps;
            });
            for (const auto* upgrade : upgrades)
            {
                if (combined.Levels[ProbeQuality] == Off && upgrade->Settings.Levels[ProbeQuality] != Off)
                {
                    combined.ProbeFrequency = upgrade->Settings.ProbeFrequency;
                    combined.ProbeCapture = upgrade->Settings.ProbeCapture;
                }
                for (size_t i = 0; i < combined.Levels.size(); ++i)
                    if (upgrade->Settings.Levels[i] > combined.Levels[i]) combined.Levels[i] = upgrade->Settings.Levels[i];
                combined = Canonical(std::move(combined));
                if (auto trial = PerformanceProbe(combined, "combine affordable quality increases", base)) return trial;
                if (const auto* sample = FindShort(combined); sample && PerformancePasses(WithExtraWindows(*sample)) &&
                    PerformanceBetter(WithExtraWindows(*sample), WithExtraWindows(*next))) next = sample;
            }
            if (!PerformanceBetter(WithExtraWindows(*next), WithExtraWindows(*base))) break;
            base = next;
        }
    }
    const auto* origin = base;
    for (auto frequency : {Frequency::Epic, Frequency::High, Frequency::Medium})
    {
        auto config = origin->Settings;
        config.ProbeFrequency = frequency;
        config = Canonical(std::move(config));
        if (auto trial = PerformanceProbe(config, "increase reflection update frequency", origin)) return trial;
        if (const auto* candidate = FindShort(config); candidate &&
            PerformanceBetter(WithExtraWindows(*candidate), WithExtraWindows(*base))) base = candidate;
    }
    for (int density = Epic; density > base->Settings.Density; --density)
    {
        auto config = base->Settings;
        config.Density = Level(density);
        if (auto trial = PerformanceProbe(config, "restore CPU workload after image optimization", base)) return trial;
        if (const auto* candidate = FindShort(config); candidate &&
            PerformanceBetter(WithExtraWindows(*candidate), WithExtraWindows(*base))) base = candidate;
    }
    return {};
}

bool PerformanceStrategy::ComparablePerformance(const Result& a, const Result& b, bool windows, bool extra) const
{
    const auto& x = a.Settings;
    const auto& y = b.Settings;
    if (a.Output != b.Output || a.Render != b.Render || x.Provider != y.Provider || x.Preset != y.Preset ||
        x.Levels != y.Levels || x.Density != y.Density || a.Activity != b.Activity ||
        x.ProbeFrequency != y.ProbeFrequency || x.ProbeCapture != y.ProbeCapture ||
        x.LocalProjectedWind != y.LocalProjectedWind) return false;
    const auto projectedWind = [this](const Config& settings) {
        return settings.Owners[Wind] >= 0 || settings.LocalProjectedWind || _windAlgorithm == "1";
    };
    if (projectedWind(x) != projectedWind(y)) return false;
    if (!windows) return true;
    const auto& left = extra ? a.ExtraEvidence : a.CommonEvidence;
    const auto& right = extra ? b.ExtraEvidence : b.CommonEvidence;
    return !left.empty() && left.size() == right.size() &&
        std::equal(left.begin(), left.end(), right.begin(), [](const auto& m, const auto& n) {
            return m.Index == n.Index && m.Activity == n.Activity;
        });
}

bool PerformanceStrategy::SamePerformanceFreshness(const Config& a, const Config& b) const
{
    if (a.ProbeDelivery != b.ProbeDelivery || a.SingleRemoteSunCascade != b.SingleRemoteSunCascade) return false;
    for (size_t role = 0; role < a.Sync.size(); ++role)
    {
        const auto& modes = _placements[role].Modes;
        if (modes.empty()) continue;
        const int left = a.Owners[role] < 0 ? modes.front() : a.Sync[role];
        const int right = b.Owners[role] < 0 ? modes.front() : b.Sync[role];
        if (left != right) return false;
    }
    return true;
}

std::optional<PerformanceStrategy::PerformanceWindowPair> PerformanceStrategy::MatchPerformanceWindows(
    const Result& candidate, const Result& control, bool equalWorkload) const
{
    const auto match = [&](const Result& a, const Result& b, bool extra) {
        if (equalWorkload) return ComparablePerformance(a, b, true, extra);
        const auto& left = extra ? a.ExtraEvidence : a.CommonEvidence;
        const auto& right = extra ? b.ExtraEvidence : b.CommonEvidence;
        return !left.empty() && left.size() == right.size() &&
            std::equal(left.begin(), left.end(), right.begin(), [](const auto& x, const auto& y) { return x.Index == y.Index; });
    };
    if (!match(candidate, control, false)) return {};
    if ((_recheckAttempts.count(candidate.Id) && !_rechecks.count(candidate.Id)) ||
        (_recheckAttempts.count(control.Id) && !_rechecks.count(control.Id))) return {};
    const auto& a = WithExtraWindows(candidate);
    const auto& b = WithExtraWindows(control);
    if (_rechecks.count(candidate.Id) && _rechecks.count(control.Id) && match(a, b, true))
        return PerformanceWindowPair{a, b, true};
    return PerformanceWindowPair{candidate, control, false};
}

const Result* PerformanceStrategy::BestPerformanceTransfer(bool anchorOnly) const
{
    const auto& phase = _performancePhase;
    const Result* best = nullptr;
    double bestRatio = 0.;
    std::vector<const Result*> measured;
    for (const auto& [settings, sample] : _short)
    {
        if (!UsesStagePeer(settings)) continue;
        measured.push_back(&sample);
        const auto* control = PerformanceControl(sample);
        if (!control || (anchorOnly && control != phase.Control) ||
            !SamePerformanceFreshness(sample.Settings, control->Settings)) continue;
        const auto pair = MatchPerformanceWindows(sample, *control, true);
        if (!pair) continue;
        const double ratio = pair->Candidate.Fps / pair->Control.Fps;
        if (!best || ratio > bestRatio ||
            (ratio == bestRatio && PerformanceBetter(WithExtraWindows(sample), WithExtraWindows(*best))))
        {
            best = &sample;
            bestRatio = ratio;
        }
    }
    return best || anchorOnly ? best : PickPerformance(measured, true);
}

std::optional<Config> PerformanceStrategy::RestoreOnPeer(const Config& base) const
{
    const auto* native = Upscaled() ? ModeLeader(false) : nullptr;
    std::optional<Config> best;
    std::pair<bool, double> priority{};
    const auto consider = [&](size_t technique, size_t role) {
        if (base.Levels[technique] != Off || _minimum.Levels[technique] == Off || role >= base.Owners.size()) return;
        const bool inherit = native && native->Activity[technique] && native->Settings.Owners[role] == _stagePeer;
        const auto rank = std::pair{inherit, _removalSavings[technique]};
        if (best && rank <= priority) return;
        auto config = base;
        config.Levels[technique] = inherit ? native->Settings.Levels[technique] : _minimum.Levels[technique];
        config.Owners[role] = _stagePeer;
        config.Sync[role] = inherit ? native->Settings.Sync[role] : -1;
        if (technique == ProbeQuality)
        {
            const auto& source = inherit ? native->Settings : _minimum;
            config.ProbeFrequency = source.ProbeFrequency;
            config.ProbeCapture = source.ProbeCapture;
        }
        config = Canonical(std::move(config));
        if (config.Levels[technique] == Off || config.Owners[role] != _stagePeer ||
            _performancePhase.RejectedRestorations.count(config)) return;
        priority = rank;
        best = std::move(config);
    };
    for (const auto [technique, role] : TechniqueOwners) consider(technique, role);
    if (FirstProbe < _firstLocalShadow) consider(ProbeQuality, FirstProbe);
    consider(LocalShadowQuality, _firstLocalShadow);
    return best;
}

void PerformanceStrategy::SeedPerformanceTransfers(const Config& base, bool reconsider)
{
    auto& phase = _performancePhase;
    const auto add = [&](Config candidate, const Config& control) {
        candidate = Canonical(std::move(candidate));
        if (candidate == control || candidate.Levels != control.Levels || !UsesStagePeer(candidate)) return;
        if (!reconsider)
            for (const bool mode : {false, true})
            {
                if (mode && !Upscaled()) continue;
                for (const auto& loss : _performanceLosses[mode])
                {
                    const auto role = loss.Role;
                    if (candidate.Owners[role] < 0 || candidate.Owners[role] == control.Owners[role]) continue;
                    auto earlierLayout = loss.Layout;
                    auto earlierControl = loss.Control;
                    earlierLayout.Owners[role] = candidate.Owners[role];
                    const auto render = _imageModes.find({candidate.Owners[Post], candidate.Provider, candidate.Preset});
                    const bool sameSize = render != _imageModes.end() && render->second == loss.Render;
                    const bool particlesWithoutDepth = role == ParticlePlacement && _transferSceneFrames &&
                        _particleTransferPopulation == ParticlePopulation(candidate.Levels[size_t(TechniqueId::Particles)]) &&
                        !_particleDepthMayTransfer;
                    if (Upscaled() && !mode)
                    {
                        const bool samePayload = role == Water || role == Wind || role == SkyView || role == AerialPerspective ||
                            role == AtriumCanvas || role == TerraceCanvas || role == CloudPicture || role == SunShadow ||
                            role >= FirstProbe || role == HUD || (role == ParticlePlacement && (sameSize || particlesWithoutDepth));
                        if (!samePayload) continue;
                        earlierLayout.Provider = candidate.Provider;
                        earlierLayout.Preset = candidate.Preset;
                        earlierControl.Provider = control.Provider;
                        earlierControl.Preset = control.Preset;
                    }
                    else if (!sameSize) continue;
                    if (earlierControl == control && earlierLayout == candidate) return;
                }
            }
        if (!phase.Controls.emplace(candidate, control).second) return;
        (CurrentFrame(candidate) ? phase.Current : phase.Alternative).push_back(std::move(candidate));
    };
    const auto schedule = [&](Config config, bool alternatives = true) {
        config = Canonical(std::move(config));
        if (!UsesStagePeer(config)) return;
        if (config.Owners[Post] != base.Owners[Post])
        {
            const auto render = _imageModes.find({base.Owners[Post], base.Provider, base.Preset});
            if (render == _imageModes.end()) return;
            auto modes = ImageModes(config, base.Mode());
            std::stable_sort(modes.begin(), modes.end(), [&](const auto& a, const auto& b) {
                const auto pixels = [](Size size) { return int64_t(size.first) * size.second; };
                const auto key = [&](const auto& mode) {
                    return std::pair{mode.second.Provider != base.Provider, std::abs(pixels(mode.first) - pixels(render->second))};
                };
                return key(a) < key(b);
            });
            std::set<int> providers;
            for (const auto& [size, mode] : modes)
                if (providers.insert(mode.Provider).second) add(mode, base);
            if (!modes.empty()) config = modes.front().second;
        }
        add(config, base);
        if (!alternatives) return;
        for (size_t role = 0; role < config.Sync.size(); ++role)
        {
            if (config.Owners[role] < 0) continue;
            const auto& modes = _placements[role].Modes;
            for (size_t index = 1; index < modes.size(); ++index)
            {
                auto alternate = config;
                alternate.Sync[role] = modes[index];
                add(std::move(alternate), base);
            }
        }
        for (const int delivery : {1, 2})
        {
            auto alternate = config;
            alternate.ProbeDelivery = delivery;
            add(std::move(alternate), base);
        }
    };
    if (RemoteUpscaled() && !reconsider)
        if (const auto* native = ModeLeader(false))
        {
            auto config = base;
            config.Owners = native->Settings.Owners;
            config.Sync = native->Settings.Sync;
            config.RemoteAOFilter = native->Settings.RemoteAOFilter;
            config.SingleRemoteSunCascade = native->Settings.SingleRemoteSunCascade;
            config.ProbeDelivery = native->Settings.ProbeDelivery;
            const auto prior = phase.Alternative.size();
            schedule(std::move(config), false);
            const auto inherited = phase.Alternative.begin() + prior;
            phase.Current.insert(phase.Current.end(), inherited, phase.Alternative.end());
            phase.Alternative.erase(inherited, phase.Alternative.end());
            phase.TryInherited = !phase.Current.empty();
        }
    const auto group = [&](size_t first, size_t second) {
        auto config = base;
        config.Owners[first] = config.Owners[second] = _stagePeer;
        schedule(std::move(config));
    };
    for (size_t role = 0; role < base.Owners.size(); ++role)
    {
        if (base.Owners[role] == _stagePeer) continue;
        auto config = base;
        config.Owners[role] = _stagePeer;
        config.Sync[role] = -1;
        if (role == AO) config.RemoteAOFilter = true;
        schedule(config);
        if (role == SunShadow && _sunNearCascades + 1 < _sunCascadeCount)
        {
            config.SingleRemoteSunCascade = true;
            schedule(config);
        }
    }
    if (!reconsider) phase.SingleCount = phase.Current.size();
    for (const auto [first, second] : PlacementGroups) group(first, second);
    for (const auto [begin, end] : {std::pair{FirstProbe, FirstProbe + base.Levels[ProbeQuality]},
        {_firstLocalShadow, _placements.size()}})
        if (end > begin + 1)
        {
            auto config = base;
            std::fill(config.Owners.begin() + begin, config.Owners.begin() + end, _stagePeer);
            schedule(std::move(config));
        }
    if (reconsider) return;
    if (_stagePeer == _adapters.front()) return;
    for (const auto& previous : _performanceAlternatives[Upscaled()])
    {
        auto config = base;
        config.Owners = previous.Owners;
        config.Sync = previous.Sync;
        config.ProbeDelivery = previous.ProbeDelivery;
        config.RemoteAOFilter = previous.RemoteAOFilter;
        config.SingleRemoteSunCascade = previous.SingleRemoteSunCascade;
        for (size_t role = 0; role < config.Owners.size(); ++role)
        {
            auto alternative = config;
            alternative.Owners[role] = _stagePeer;
            alternative.Sync[role] = -1;
            schedule(std::move(alternative), false);
        }
    }
    for (size_t role = 0; role < base.Owners.size(); ++role)
        if (base.Owners[role] >= 0)
            for (size_t replacement = 0; replacement < base.Owners.size(); ++replacement)
                if (base.Owners[replacement] < 0)
                {
                    auto swapped = base;
                    swapped.Owners[replacement] = base.Owners[role];
                    swapped.Owners[role] = _stagePeer;
                    schedule(std::move(swapped), false);
                }
}

const Result* PerformanceStrategy::PerformanceControl(const Result& sample) const
{
    const auto& controls = _performancePhase.Controls;
    const auto it = controls.find(sample.ConfirmationSettings);
    return it == controls.end() ? nullptr : FindShort(it->second);
}

std::optional<Trial> PerformanceStrategy::PerformanceTransferProbe(const std::vector<Config>& layouts, const Config* baseline,
    bool deferred)
{
    auto& phase = _performancePhase;
    // Predict combinations from isolated whole-frame savings at the same workload.
    std::map<Config, std::map<std::pair<size_t, int>, double>> isolated;
    for (const auto& [settings, sample] : _short)
    {
        const auto* control = PerformanceControl(sample);
        if (!control || (baseline && !(control->Settings == *baseline))) continue;
        const auto role = SinglePerformanceTransfer(control->Settings, settings);
        if (!role) continue;
        const auto pair = MatchPerformanceWindows(sample, *control, true);
        if (!pair) continue;
        const double saving = 1000. / pair->Control.Fps - 1000. / pair->Candidate.Fps;
        auto& measurements = isolated[control->Settings];
        const auto [it, inserted] = measurements.emplace(std::pair{*role, settings.Owners[*role]}, saving);
        if (!inserted) it->second = std::max(it->second, saving);
    }
    struct Proposal
    {
        const Config* Settings;
        double Saving, TransferCost;
    };
    std::vector<Proposal> proposals;
    for (const auto& config : layouts)
    {
        if (_dispatched.count(config)) continue;
        const auto& control = phase.Controls.at(config);
        if (baseline && !(control == *baseline)) continue;
        const auto role = SinglePerformanceTransfer(control, config);
        const bool slowPage = role && *role >= _firstLocalShadow && CurrentFrame(config) &&
            control.Owners[*role] < 0 && phase.SlowShadowControls.count(control);
        if (slowPage != deferred) continue;
        if (_dispatched.count(control) && !FindShort(control)) continue;
        double saving = 0.;
        if (const auto evidence = isolated.find(control); evidence != isolated.end())
            for (size_t role = 0; role < config.Owners.size(); ++role)
                if (config.Owners[role] != control.Owners[role])
                    if (const auto measured = evidence->second.find({role, config.Owners[role]}); measured != evidence->second.end())
                        saving += measured->second;
        const auto [cost, inserted] = phase.TransferCosts.try_emplace(config, 0.);
        if (inserted) cost->second = TransferCost(config);
        proposals.push_back({&config, saving, cost->second});
    }
    std::stable_sort(proposals.begin(), proposals.end(), [](const auto& a, const auto& b) {
        return std::pair{a.Saving, -a.TransferCost} > std::pair{b.Saving, -b.TransferCost};
    });
    for (const auto& proposal : proposals)
    {
        const auto& config = *proposal.Settings;
        const auto& control = phase.Controls.at(config);
        if (auto trial = PerformanceProbe(control, "remeasure placement control on common route windows")) return trial;
        if (const auto* base = FindShort(control))
            if (auto trial = PerformanceProbe(config, "compare placement at the anchor workload", base)) return trial;
    }
    return {};
}

std::optional<Trial> PerformanceStrategy::MeasureBoundary(TrialBudget budget)
{
    const auto [remaining, probeCost, recheckCost, fullCost] = budget;
    auto& phase = _performancePhase;
    if (!phase.LowProbe && remaining >= fullCost + probeCost + recheckCost)
    {
        if (_phase == SearchPhase::LocalNative)
        {
            const Result* base = nullptr;
            if (auto trial = PerformanceNative(base)) return trial;
            if (!base || base->Settings.Levels != _minimum.Levels) return {};
            phase.LowProbe = base;
        }
        else if (!RemotePhase() && _lowSingle[false])
        {
            auto config = _lowSingle[false]->Settings;
            config.Provider = int(Provider::FSR);
            config.Preset = int(Preset::Quality);
            const Result* base = nullptr;
            if (auto trial = PerformanceImage(config, base, nullptr, false)) return trial;
            phase.LowProbe = base;
        }
        else if (RemotePhase() && _lowSingle[Upscaled()])
        {
            const auto& single = *_lowSingle[Upscaled()];
            const auto& previous = _lowRemote[Upscaled()];
            const auto& start = previous && previous->Fps > single.Fps ? *previous : single;
            _transferAnchor = start;
            std::vector<const Result*> measured;
            // Keep the reconstruction and all effects fixed, including after a reduced preset won.
            constexpr size_t lightGrid = 1;
            for (const size_t role : {Water, SkyView, Clouds, lightGrid, FirstProbe, SunShadow})
            {
                auto config = start.Settings;
                config.Owners[role] = _stagePeer;
                config.Sync[role] = -1;
                config = Canonical(std::move(config));
                if (!UsesStagePeer(config) || config.Levels != single.Settings.Levels) continue;
                if (measured.empty() || remaining >= 2 * fullCost + 3 * probeCost + 3 * recheckCost)
                    if (auto trial = PerformanceProbe(config, "full Low placement at Single GPU settings", &start)) return trial;
                if (const auto* sample = FindShort(config); sample && sample->Remote && sample->Render == single.Render &&
                    SamePerformanceFreshness(config, single.Settings))
                    measured.push_back(sample);
            }
            phase.LowProbe = PickPerformance(measured, true, true);
        }
    }
    const auto* sample = phase.LowProbe;
    if (!sample || remaining < fullCost) return {};
    if (remaining >= fullCost + recheckCost)
        if (auto trial = RecheckFinalist(*sample)) return trial;
    if (!_rechecks.count(sample->Id) || FullRouteCovered(*sample)) return {};
    if (_phase == SearchPhase::LocalNative && PerformancePasses(WithExtraWindows(*sample))) return {};
    auto trial = Confirm(WithExtraWindows(*sample));
    trial.Source = "confirm all effects at Low / trial " + std::to_string(sample->Id);
    return trial;
}

std::optional<Trial> PerformanceStrategy::RecoverQuality(const Result& low, TrialBudget budget)
{
    const double available = budget.Remaining - budget.Full;
    const double pairCost = budget.Probe + budget.Recheck;
    const Result* best = nullptr;
    const auto test = [&](Config config, const char* reason, double reserve = 0.) -> std::optional<Trial> {
        config = Canonical(std::move(config));
        if (RemotePhase() && !UsesStagePeer(config)) return {};
        if (available >= pairCost + reserve)
            if (auto trial = PerformanceProbe(config, reason)) return trial;
        const auto* sample = FindShort(config);
        if (!sample || FullRouteCovered(*sample) || !RecheckCandidate(sample->Fps, sample->P95)) return {};
        if (available >= budget.Recheck)
            if (auto trial = RecheckFinalist(*sample)) return trial;
        if (_rechecks.count(sample->Id) && PerformancePasses(WithExtraWindows(*sample)) &&
            (!best || PerformanceBetter(WithExtraWindows(*sample), WithExtraWindows(*best))))
            best = sample;
        return {};
    };

    // Keep the Low placement, but respect the quality floor for reduced MGPU presets.
    auto layout = low.Settings;
    if (const auto& anchor = _performancePhase.Anchor)
    {
        for (size_t i = 0; i < layout.Levels.size(); ++i)
            if (anchor->Activity[i]) layout.Levels[i] = std::max(layout.Levels[i], anchor->Settings.Levels[i]);
        layout.ProbeFrequency = std::max(layout.ProbeFrequency, anchor->Settings.ProbeFrequency);
        layout.Density = std::max(layout.Density, anchor->Settings.Density);
    }
    const auto modes = ImageModes(layout, Upscaled() ? ImageMode::Upscaled : ImageMode::NativeAA);
    for (const auto& [size, config] : modes)
    {
        if (config.Provider != low.Settings.Provider) continue;
        if (size.first > low.Render.first)
            if (auto trial = test(config, "raise resolution with all effects", 2 * pairCost)) return trial;
        if (best) break;
        for (const auto disabled : {LocalShadowQuality, SunShadowQuality, WaterQuality})
        {
            if (!low.Activity[disabled]) continue;
            auto candidate = config;
            candidate.Levels[disabled] = Off;
            if (auto trial = test(candidate, "recover resolution with one effect disabled", RemotePhase() ? 0. : pairCost)) return trial;
            if (best) break;
        }
        if (best) break;
    }

    // Reserve a verified fallback with one of the three effects still running.
    if (!best)
    {
        for (const auto& [size, config] : modes)
        {
            if (config.Provider != low.Settings.Provider) continue;
            auto fallback = config;
            fallback.Levels[LocalShadowQuality] = Off;
            fallback.Levels[RemotePhase() ? SunShadowQuality : WaterQuality] = Off;
            if (auto trial = test(fallback, "recover resolution with reduced effects")) return trial;
            if (best) break;
        }
    }
    if (!best) return {};
    for (const auto shadow : {SunShadowQuality, LocalShadowQuality})
    {
        while (best->Settings.Levels[shadow] != Off && best->Settings.Levels[shadow] < Epic)
        {
            auto candidate = best->Settings;
            candidate.Levels[shadow] = Level(candidate.Levels[shadow] + 1);
            const auto* previous = best;
            if (auto trial = test(candidate, "raise shadow resolution at recovered render size")) return trial;
            if (best == previous) break;
        }
    }
    return {};
}

std::optional<Trial> PerformanceStrategy::NextTrial(Journal& journal, TrialBudget budget)
{
    auto& phase = _performancePhase;
    if (!phase.BoundaryDone)
    {
        if (auto trial = MeasureBoundary(budget)) return trial;
        phase.BoundaryDone = true;
        _transferAnchor = phase.Anchor;
    }
    // Leave one route in the carry for the matching Upscaled comparison.
    if (_allowUpscalers && !Upscaled() && _lowSingle[false])
        budget.Remaining -= budget.Full;
    const auto [remaining, probeCost, recheckCost, fullCost] = budget;
    const double available = remaining - fullCost;
    const auto canWork = [&](double cost) { return available >= cost; };
    const auto confirmTransfer = [&](bool anchorOnly, const char* reason) -> std::optional<Trial> {
        if (remaining < fullCost) return {};
        const auto* sample = BestPerformanceTransfer(true);
        if (!sample && !anchorOnly) sample = BestPerformanceTransfer();
        if (!sample) return {};
        if (canWork(recheckCost))
        {
            if (const auto* control = PerformanceControl(*sample); control &&
                SamePerformanceFreshness(sample->Settings, control->Settings))
                if (auto trial = RecheckFinalist(*control)) return trial;
            if (auto trial = RecheckFinalist(*sample)) return trial;
        }
        // Rechecks rerank both candidates and the comparable control on the next call.
        if (!_rechecks.count(sample->Id) || FullRouteCovered(*sample)) return {};
        auto trial = Confirm(WithExtraWindows(*sample));
        trial.Source = reason;
        return trial;
    };
    if (phase.Finished)
        return RemotePhase() ? confirmTransfer(true, "measure full route at the previous leader's image quality") : std::nullopt;
    if (!phase.Finalized && (Upscaled() || RemotePhase()) && phase.LowProbe && canWork(recheckCost))
        if (const auto* low = FindFull(phase.LowProbe->Settings, phase.LowProbe); low && !PerformancePasses(*low))
            if (auto trial = RecoverQuality(*low, budget)) return trial;
    const auto width = size_t(std::clamp(std::floor(available / (6 * probeCost)), 1., 3.));
    const auto* native = ModeLeader(false);
    const auto collect = [&] {
        std::vector<const Result*> measured;
        for (const auto& [config, result] : _short)
            if ((!RemotePhase() || UsesStagePeer(result.Settings)) && !FullRouteCovered(result)) measured.push_back(&result);
        return measured;
    };
    const auto selectLayouts = [&](std::vector<const Result*> candidates, size_t limit) {
        std::vector<const Result*> choices;
        while (choices.size() < limit)
        {
            const auto* best = PickPerformance(candidates, true);
            if (!best) break;
            choices.push_back(best);
            candidates.erase(std::remove_if(candidates.begin(), candidates.end(), [&](const Result* sample) {
                return sample->Settings.Owners == best->Settings.Owners && sample->Settings.Sync == best->Settings.Sync &&
                    sample->Settings.ProbeDelivery == best->Settings.ProbeDelivery;
            }), candidates.end());
        }
        return choices;
    };
    const bool refine = canWork(probeCost + 2 * recheckCost);
    if (!phase.Finalized && !RemotePhase() && (refine || (_short.empty() && canWork(probeCost))))
    {
        const Result* base = phase.LowProbe;
        const bool brief = Upscaled() && native && AtMaximumDetail(*native) && PerformancePasses(*native);
        if (!base && Upscaled())
        {
            auto config = native ? native->Settings : _medium;
            config.Provider = int(Provider::FSR);
            config.Preset = int(Preset::Quality);
            if (auto trial = PerformanceImage(config, base, nullptr, false)) return trial;
        }
        else if (!base)
            if (auto trial = PerformanceNative(base)) return trial;
        if (auto trial = PerformanceOptimize(base, width, brief)) return trial;
        if (base)
        {
            const auto* anchor = base;
            if (Upscaled() && !brief && (!KeepsComposition(anchor->Settings) ||
                !HighMajority(anchor->Settings, anchor->Activity) ||
                std::find(anchor->Settings.Levels.begin(), anchor->Settings.Levels.end(), Low) != anchor->Settings.Levels.end()))
            {
                const Result* lower = nullptr;
                if (auto trial = PerformanceImage(anchor->Settings, lower, anchor, false, true)) return trial;
                if (auto trial = PerformanceOptimize(lower, width)) return trial;
                if (lower && PerformanceBetter(WithExtraWindows(*lower), WithExtraWindows(*base))) base = lower;
            }
            anchor = base;
            if (auto trial = PerformanceImage(anchor->Settings, base, anchor, true)) return trial;
            if (Upscaled() && base != anchor)
                if (auto trial = PerformanceOptimize(base, width, brief)) return trial;
        }
    }
    if (!phase.Finalized && RemotePhase() && phase.Anchor)
    {
        const auto& anchor = *phase.Anchor;
        if (!phase.Seeded && canWork(probeCost + recheckCost))
        {
            if (auto trial = PerformanceProbe(anchor.Settings, "remeasure previous confirmed leader on common windows", &anchor)) return trial;
            phase.Control = FindShort(anchor.Settings);
            while (phase.Control)
            {
                const auto restoration = RestoreOnPeer(anchor.Settings);
                if (!restoration) break;
                if (auto trial = PerformanceProbe(*restoration, "restore disabled technique on added GPU", phase.Control))
                    return trial;
                if (const auto* restored = FindShort(*restoration); restored &&
                    RecheckRestoration(restored->Fps, restored->P95, phase.Control->Fps))
                {
                    if (canWork(recheckCost))
                    {
                        if (auto trial = RecheckFinalist(*phase.Control)) return trial;
                        if (auto trial = RecheckFinalist(*restored)) return trial;
                    }
                    const auto pair = MatchPerformanceWindows(*restored, *phase.Control, false);
                    if (pair && pair->Supplemental && PickPerformance({phase.Control, restored}, true) == restored)
                    {
                        phase.Restored = restored;
                        break;
                    }
                }
                phase.RejectedRestorations.insert(*restoration);
            }
            if (phase.Control) SeedPerformanceTransfers(anchor.Settings);
            phase.PlacementBudget = std::max(0., available);
            phase.Seeded = true;
        }
        const auto slots = std::clamp(std::floor((available - probeCost) / recheckCost), 0., 4.);
        const auto transferBudget = recheckCost * std::min<double>(2., slots) + 2 * probeCost;
        if (!phase.Ranked && canWork(probeCost) && (canWork(probeCost + transferBudget) || collect().empty()))
        {
            const double usable = available;
            if (phase.TryInherited)
            {
                if (auto trial = PerformanceTransferProbe({phase.Current.front()})) return trial;
                phase.TryInherited = false;
            }
            if (usable > phase.PlacementBudget * .45)
            {
                const auto end = usable > phase.PlacementBudget * .65 ?
                    phase.Current.begin() + phase.SingleCount : phase.Current.end();
                const std::vector<Config> current(phase.Current.begin(), end);
                if (auto trial = PerformanceTransferProbe(current)) return trial;
            }
            if (!phase.Combined && phase.Control)
            {
                auto candidates = collect();
                candidates.erase(std::remove_if(candidates.begin(), candidates.end(), [&](const Result* sample) {
                    return sample->Settings.Levels != anchor.Settings.Levels;
                }), candidates.end());
                const auto measuredSaving = [&](const Result& sample) {
                    const auto* control = PerformanceControl(sample);
                    if (control)
                        if (const auto pair = MatchPerformanceWindows(sample, *control, true))
                            return 1000. / pair->Control.Fps - 1000. / pair->Candidate.Fps;
                    return 0.;
                };
                std::stable_sort(candidates.begin(), candidates.end(), [&](const auto* a, const auto* b) {
                    return std::pair{measuredSaving(*a), WithExtraWindows(*a).Fps} >
                        std::pair{measuredSaving(*b), WithExtraWindows(*b).Fps};
                });
                if (candidates.size() > 5) candidates.resize(5);
                for (size_t i = 0; i < candidates.size(); ++i)
                    for (size_t j = i + 1; j < candidates.size(); ++j)
                    {
                        auto config = candidates[i]->Settings;
                        const auto& second = candidates[j]->Settings;
                        for (size_t role = 0; role < config.Owners.size(); ++role)
                            if (second.Owners[role] != anchor.Settings.Owners[role] && config.Owners[role] == anchor.Settings.Owners[role])
                            {
                                config.Owners[role] = second.Owners[role];
                                config.Sync[role] = second.Sync[role];
                                if (role == AO) config.RemoteAOFilter = second.RemoteAOFilter;
                                if (role == Post)
                                {
                                    config.Provider = second.Provider;
                                    config.Preset = second.Preset;
                                }
                            }
                        config = Canonical(std::move(config));
                        if (phase.Controls.emplace(config, anchor.Settings).second) phase.Combinations.push_back(std::move(config));
                    }
                phase.Combined = true;
            }
            if (usable > phase.PlacementBudget * .25)
                if (auto trial = PerformanceTransferProbe(phase.Combinations)) return trial;
            if (auto trial = PerformanceTransferProbe(phase.Alternative)) return trial;
            if (auto trial = PerformanceTransferProbe(phase.Combinations)) return trial;
            if (auto trial = PerformanceTransferProbe(phase.Current, nullptr, true)) return trial;
        }
        if (!phase.Ranked)
        {
            if (phase.Layouts.empty())
            {
                phase.Layouts = selectLayouts(collect(), std::max<size_t>(1, size_t(slots)));
                if (const auto* comparable = BestPerformanceTransfer(true); !phase.Layouts.empty() && comparable &&
                    std::find(phase.Layouts.begin(), phase.Layouts.end(), comparable) == phase.Layouts.end())
                    phase.Layouts.back() = comparable;
            }
            if (phase.Control && canWork(recheckCost) && !phase.Layouts.empty())
                if (auto trial = RecheckFinalist(*phase.Control)) return trial;
            for (const auto* sample : phase.Layouts)
                if (canWork(recheckCost))
                    if (auto trial = RecheckFinalist(*sample)) return trial;
            phase.Layouts = selectLayouts(phase.Layouts, 4);
            _performanceAlternatives[Upscaled()].clear();
            for (const auto* sample : phase.Layouts)
                _performanceAlternatives[Upscaled()].push_back(sample->Settings);
            phase.Ranked = true;
        }
        const auto count = std::min<size_t>(2, phase.Layouts.size());
        const auto first = phase.NextLayout;
        if (refine)
            for (size_t offset = 0; offset < count; ++offset)
            {
                // Each call can dispatch only one trial. Alternate the two branches.
                const auto i = (first + offset) % count;
                phase.NextLayout = (i + 1) % count;
                const auto* layout = phase.Layouts[i];
                const auto* control = PerformanceControl(*layout);
                const auto pair = control ? MatchPerformanceWindows(*layout, *control, true) : std::nullopt;
                if (pair && !pair->Wins() && !PerformancePasses(WithExtraWindows(*layout))) continue;
                const auto* improved = layout;
                if (auto trial = PerformanceOptimize(improved, width)) return trial;
                if (Upscaled())
                {
                    const auto* before = improved;
                    if (auto trial = PerformanceImage(before->Settings, improved, before, true)) return trial;
                    if (improved != before)
                        if (auto trial = PerformanceOptimize(improved, width)) return trial;
                }
                const auto change = MatchPerformanceWindows(*improved, *layout, false);
                if (improved != layout && (improved->Settings.Levels != layout->Settings.Levels ||
                    improved->Render != layout->Render || (change && (change->Wins() || change->Loses()))))
                {
                    SeedPerformanceTransfers(improved->Settings, true);
                    if (auto trial = PerformanceTransferProbe(phase.Current, &improved->Settings)) return trial;
                    if (auto trial = PerformanceTransferProbe(phase.Alternative, &improved->Settings)) return trial;
                    if (auto trial = PerformanceTransferProbe(phase.Current, &improved->Settings, true)) return trial;
                }
            }
    }
    if (!phase.Finalized)
    {
        auto candidates = collect();
        const auto count = size_t(std::clamp(std::floor(available / recheckCost), 1., 4.));
        while (phase.Finalists.size() < count)
        {
            const auto* best = PickPerformance(candidates, true, phase.Finalists.size() == 1);
            if (!best) break;
            phase.Finalists.push_back(best);
            candidates.erase(std::remove(candidates.begin(), candidates.end(), best), candidates.end());
        }
        phase.Finalized = true;
    }
    for (const auto* sample : phase.Finalists)
        if (canWork(recheckCost))
            if (auto trial = RecheckFinalist(*sample)) return trial;
    if (remaining < fullCost) return {};
    std::vector<const Result*> checked;
    const bool restoring = phase.Restored && !FullRouteCovered(*phase.Restored);
    for (const auto* sample : collect())
    {
        if (!_rechecks.count(sample->Id)) continue;
        if (PerformancePasses(WithExtraWindows(*sample)) || sample == phase.Restored || (!restoring &&
            (std::find(phase.Layouts.begin(), phase.Layouts.end(), sample) != phase.Layouts.end() ||
             std::find(phase.Finalists.begin(), phase.Finalists.end(), sample) != phase.Finalists.end())))
            checked.push_back(sample);
    }
    if (const auto* best = PickPerformance(checked, true)) return Confirm(WithExtraWindows(*best));
    if (RemotePhase())
        if (auto trial = confirmTransfer(false, "confirm best comparable transfer for stage report")) return trial;
    return {};
}

bool PerformanceStrategy::EligiblePerformanceWin(const Result& result, const Result* anchor) const
{
    if (!PerformancePasses(result)) return false;
    if (!anchor || !PerformancePasses(*anchor)) return true;
    const char* criterion = nullptr;
    if (!PerformanceBetter(result, *anchor, &criterion)) return false;
    const bool speedOnly = ComparablePerformance(result, *anchor, false) && criterion && std::string_view(criterion) == "FPS";
    return !speedOnly || BeatsPerformanceMargin(result.Fps, anchor->Fps);
}

const Result* PerformanceStrategy::PerformanceWinner(std::optional<bool> upscaled) const
{
    std::vector<const Result*> eligible;
    for (const auto& result : _confirmed)
        if ((!upscaled || result.Settings.Upscaled() == *upscaled) &&
            (!PerformancePasses(result) || _performanceEligibleWins.count(result.Id)))
            eligible.push_back(&result);
    return PickPerformance(eligible, false);
}

void PerformanceStrategy::RecordTrial(const Trial& trial, const Result& result, Journal& journal, TrialFailure rejection)
{
    auto& phase = _performancePhase;
    const bool valid = result.Valid && !result.Reused && !result.MixedOwners && trial.Settings == result.Settings &&
        result.PresentOwner == trial.Settings.Owners[Post];
    const auto combine = [](Result sample) {
        auto intervals = sample.CommonIntervals;
        intervals.insert(intervals.end(), sample.ExtraIntervals.begin(), sample.ExtraIntervals.end());
        sample.Fps = sample.ThresholdFps = (sample.CommonFrames + sample.ExtraFrames) / (sample.CommonSeconds + sample.ExtraSeconds);
        sample.P95 = BistroBenchmarkData::MeasureP95(intervals);
        sample.OverTargetPct = 100. * std::count_if(intervals.begin(), intervals.end(), [](double frame) {
            return frame > 1000. / 60.;
        }) / intervals.size();
        return sample;
    };
    const auto* source = trial.SourceTrial ? PlacementSample(trial.SourceTrial) : nullptr;
    if (trial.PlacementRecheck)
    {
        if (valid && source && result.ExtraPlacementsConsumed && SameMeasuredRoute(result, *source) &&
            result.ExtraEvidence.size() == source->CommonEvidence.size())
        {
            auto extended = *source;
            extended.ExtraWindowFrameMs = result.ExtraWindowFrameMs;
            extended.ExtraIntervals = result.ExtraIntervals;
            extended.ExtraEvidence = result.ExtraEvidence;
            for (size_t i = 0; i < extended.Activity.size(); ++i)
                extended.Activity[i] |= result.Activity[i];
            extended.ExtraSeconds = result.ExtraSeconds;
            extended.ExtraFrames = result.ExtraFrames;
            extended.ExtraPlacementsConsumed = true;
            if (source->CommonFrames && result.ExtraFrames && HasSupplementalPlacementWindows(extended))
            {
                extended.CpuMs = (source->CpuMs * source->CommonFrames + result.CpuMs * result.ExtraFrames) /
                    (source->CommonFrames + result.ExtraFrames);
                extended.ReflectionAgeSamples += result.ReflectionAgeSamples;
                if (extended.ReflectionAgeSamples)
                    extended.ReflectionAgeMs = (source->ReflectionAgeMs.value_or(0.) * source->ReflectionAgeSamples +
                        result.ReflectionAgeMs.value_or(0.) * result.ReflectionAgeSamples) / extended.ReflectionAgeSamples;
                _rechecks.insert_or_assign(source->Id, combine(std::move(extended)));
                const auto& measured = _rechecks.at(source->Id);
                journal.TrialField(trial.Id, "CombinedFPS", BistroBenchmarkData::RunJournal::Number(measured.Fps));
                journal.TrialField(trial.Id, "CombinedP95ms", BistroBenchmarkData::RunJournal::Number(measured.P95));
            }
        }
        return;
    }
    if (trial.Full)
    {
        _failedFullRoutes.emplace(trial.Settings, trial.ExpectedRender, trial.ExpectedPresentOwner.value_or(result.PresentOwner));
        if (rejection == TrialFailure::MemoryBudget) ++_fullMemorySkips[Upscaled()];
        const auto* measured = source ? &WithExtraWindows(*source) : nullptr;
        const bool reproduced = valid && measured && SameMeasuredRoute(result, *measured) &&
            std::equal(measured->Activity.begin(), measured->Activity.end(), result.Activity.begin(),
                [](bool required, bool observed) { return !required || observed; });
        if (reproduced)
        {
            _confirmed.push_back(result);
            phase.Full.push_back(result.Id);
            const bool boundary = source == phase.LowProbe;
            if (boundary && !RemotePhase() && (Upscaled() || !PerformancePasses(result)))
                _lowSingle[Upscaled()] = result;
            if (boundary && RemotePhase() && result.Remote)
            {
                const auto& single = _lowSingle[Upscaled()];
                auto& best = _lowRemote[Upscaled()];
                if (single && ComparablePerformance(result, *single, false) && SamePerformanceFreshness(result.Settings, single->Settings) &&
                    (!best || PickPerformance({&*best, &result}, false, true) == &result))
                    best = result;
            }
            if (EligiblePerformanceWin(result, phase.Anchor ? &*phase.Anchor : nullptr))
            {
                _performanceEligibleWins.insert(result.Id);
                phase.Finished = !boundary;
            }
        }
        journal.TrialField(trial.Id, "PerformanceConfirmation", !reproduced ? "full route did not reproduce the probe" :
            PerformancePasses(result) ? "confirmed at target" : "confirmed below target");
        return;
    }
    if (!valid || !HasMeasuredPlacementWindows(result))
    {
        ++_rejected[Upscaled()];
        if (result.Valid) journal.TrialField(trial.Id, "ComparisonEligibility", "requested execution or route coverage was not reproduced");
        return;
    }
    const auto& sample = _short.emplace(result.Settings, result)->second;
    if (HasSupplementalPlacementWindows(sample)) _rechecks.emplace(sample.Id, combine(sample));
    if (source && !RemotePhase())
    {
        for (size_t i = 0; i < sample.Activity.size(); ++i)
        {
            if (sample.Settings.Levels[i] != Off || !source->Activity[i]) continue;
            auto removed = source->Settings;
            removed.Levels[i] = Off;
            if (Canonical(std::move(removed)) == sample.Settings)
                _removalSavings[i] = std::max(_removalSavings[i], 1000. / source->Fps - 1000. / sample.Fps);
        }
    }
    if (const auto* control = PerformanceControl(sample); control && CurrentFrame(sample.Settings))
    {
        const auto role = SinglePerformanceTransfer(control->Settings, sample.Settings);
        if (role && *role >= _firstLocalShadow && control->Settings.Owners[*role] < 0)
            if (const auto pair = MatchPerformanceWindows(sample, *control, true); pair && pair->Loses())
                phase.SlowShadowControls.insert(control->Settings);
    }
    ObserveComposition(sample);
    for (const auto owner : sample.Settings.Owners)
        if (owner >= 0) _peerCoverage[Upscaled()][owner].Consumed = sample.Id;
}

void PerformanceStrategy::EndPhase(BistroBenchmarkData::RunJournal& journal, const std::string& prefix)
{
    const auto& phase = _performancePhase;
    const auto* anchor = phase.Anchor ? &*phase.Anchor : nullptr;
    if (RemotePhase() && (ChainStopped() || !anchor)) return;
    std::vector<const Result*> transfers;
    if (RemotePhase())
        for (const auto& result : _confirmed)
            if (std::find(phase.Full.begin(), phase.Full.end(), result.Id) != phase.Full.end())
                transfers.push_back(&result);
    const auto* leader = PerformanceWinner(Upscaled());
    const bool retainedAnchor = anchor && leader && leader->Id == anchor->Id;
    const auto* transfer = PickPerformance(transfers, false);
    ReportResult(journal, prefix + ".Anchor.", anchor);
    ReportResult(journal, prefix + ".Leader.", leader);
    const auto* shortTransfer = RemotePhase() ? BestPerformanceTransfer(true) : nullptr;
    if (RemotePhase() && !shortTransfer) shortTransfer = BestPerformanceTransfer();
    if (shortTransfer)
        ReportResult(journal, prefix + ".BestMeasuredTransfer.", &WithExtraWindows(*shortTransfer), false);
    if (RemotePhase()) ReportTransfer(journal, prefix, transfer, true);
    if (anchor) journal.Config(prefix + ".AnchorTrial", std::to_string(anchor->Id));
    if (!RemotePhase() && leader) _performanceSingle[Upscaled()] = *leader;
    if (anchor && leader)
        journal.Config(prefix + ".FinalFpsChangePct", BistroBenchmarkData::RunJournal::Number(100 * (leader->Fps / anchor->Fps - 1)));
    if (anchor && leader && !retainedAnchor)
    {
        const char* reason = nullptr;
        PerformanceBetter(*leader, *anchor, &reason);
        journal.Config(prefix + ".RankingCriterion", reason ? reason : "confirmed fallback");
        static constexpr const char* levels[]{"Off", "Low", "Medium", "High", "Epic"};
        std::string changes;
        for (size_t i = 0; i < leader->Activity.size(); ++i)
        {
            const auto before = anchor->Activity[i] ? anchor->Settings.Levels[i] : Off;
            const auto after = leader->Activity[i] ? leader->Settings.Levels[i] : Off;
            if (before == after) continue;
            if (!changes.empty()) changes += ", ";
            changes += std::string(_techniques[i].Pass) + " " + levels[before] + " -> " + levels[after];
        }
        if (!changes.empty()) journal.Config(prefix + ".QualityChange", changes);
    }
    const Result* equalFindFull = nullptr;
    if (anchor)
        for (const auto* full : transfers)
            if (ComparablePerformance(*full, *anchor, false) && SamePerformanceFreshness(full->Settings, anchor->Settings) &&
                (!equalFindFull || std::pair{full->Fps, -full->P95} > std::pair{equalFindFull->Fps, -equalFindFull->P95}))
                equalFindFull = full;
    if (equalFindFull)
    {
        journal.Config(prefix + ".EqualQualityScope", "full route");
        journal.Config(prefix + ".EqualQualityGainPct",
            BistroBenchmarkData::RunJournal::Number(100 * (equalFindFull->Fps / anchor->Fps - 1)));
        if (retainedAnchor && phase.Control && LosesPerformanceMargin(*equalFindFull, *anchor))
            if (const auto* sample = FindShort(equalFindFull->Settings, equalFindFull); sample &&
                SamePerformanceFreshness(sample->Settings, phase.Control->Settings))
            {
                const auto pair = MatchPerformanceWindows(*sample, *phase.Control, true);
                if (pair && pair->Supplemental && pair->Loses()) _performanceStopped[Upscaled()] = true;
            }
    }
    else if (shortTransfer)
    {
        const auto* control = PerformanceControl(*shortTransfer);
        const auto pair = control && SamePerformanceFreshness(shortTransfer->Settings, control->Settings)
            ? MatchPerformanceWindows(*shortTransfer, *control, true) : std::nullopt;
        if (pair)
        {
            journal.Config(prefix + ".EqualQualityScope", pair->Supplemental ? "common and supplemental windows" : "common windows");
            journal.Config(prefix + ".EqualQualityGainPct", BistroBenchmarkData::RunJournal::Number(100 * pair->Gain()));
        }
    }

    if (RemotePhase())
        for (const auto& [settings, sample] : _short)
        {
            const auto* control = PerformanceControl(sample);
            if (!control) continue;
            const auto role = SinglePerformanceTransfer(control->Settings, settings);
            if (!role || settings.Owners[*role] < 0) continue;
            const auto pair = MatchPerformanceWindows(sample, *control, true);
            if (!pair || !pair->Supplemental || !pair->Loses()) continue;
            const auto* full = FindFull(settings, &sample);
            const auto* fullControl = FindFull(control->Settings, control);
            if (full && fullControl && ComparablePerformance(*full, *fullControl, false) &&
                !LosesPerformanceMargin(*full, *fullControl)) continue;
            _performanceLosses[Upscaled()].push_back({*role, settings, control->Settings, sample.Render});
        }
    journal.Config(prefix + ".FinalStatus", !leader ? "no confirmed result" :
        retainedAnchor ? "previous confirmed leader retained" :
        PerformancePasses(*leader) ? "confirmed at target" : "confirmed reserve below target");
    if (_performanceStopped[Upscaled()])
        journal.Config(prefix + ".ComparisonStatus", "further GPUs skipped after confirmed loss greater than 0.5%");
    if (leader) _stageLeaders[Upscaled()] = *leader;
}

const Result* PerformanceStrategy::Best(bool upscaled, bool remote) const
{
    std::vector<const Result*> candidates;
    for (const auto& result : _confirmed)
        if (result.Settings.Mode() == (upscaled ? ImageMode::Upscaled : ImageMode::NativeAA) && result.Remote == remote)
            candidates.push_back(&result);
    return PickPerformance(candidates, false);
}

const Result* PerformanceStrategy::Winner() const
{
    return PerformanceWinner();
}

bool PerformanceStrategy::Better(const Result& a, const Result& b, bool, bool, const char** criterion) const
{
    return PerformanceBetter(a, b, criterion);
}

const Result* PerformanceStrategy::ModeLeader(bool upscaled) const
{
    const auto& leader = _stageLeaders[upscaled];
    return leader ? &*leader : nullptr;
}

PerformanceStrategy::ModeReport PerformanceStrategy::SelectReport(bool upscaled, const Result* selected) const
{
    const auto* best = selected && selected->Settings.Upscaled() == upscaled ? selected : PerformanceWinner(upscaled);
    const auto* reference = best && !best->Remote ? best : _performanceSingle[upscaled] ? &*_performanceSingle[upscaled] : nullptr;
    const auto* remote = !_remote ? nullptr : (best && best->Remote ? best : Best(upscaled, true));
    ModeReport report{best, reference, remote};
    report.SameImage = reference && remote && ComparablePerformance(*remote, *reference, false) &&
        SamePerformanceFreshness(remote->Settings, reference->Settings);
    report.ReportGain = report.SameImage && best && best->Remote;
    if (_lowSingle[upscaled]) report.LowSingle = &*_lowSingle[upscaled];
    if (_lowRemote[upscaled]) report.LowRemote = &*_lowRemote[upscaled];
    return report;
}
} // namespace

const SearchDefinition PerformanceDefinition = [] {
    SearchDefinition definition{};
    definition.Create = [](decltype(Techniques)& techniques) -> std::unique_ptr<SearchStrategy> {
        return std::make_unique<PerformanceStrategy>(techniques);
    };
    definition.InitialLevel = Medium;
    definition.ReplayDensity = true;
    definition.UseAvailableMemory = true;
    definition.AllowUpscaledMemoryFallback = true;
    definition.ForceNativeStart = true;
    definition.IncludeFinishReserve = true;
    definition.MaximumP95 = 20;
    return definition;
}();
} // namespace BistroPlacement
