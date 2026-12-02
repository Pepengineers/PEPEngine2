#include "BistroBenchmark.h"
#include "BistroPlacementMetrics.h"
#include "Engine.Core/Logging/Logger.h"
#include <iomanip>
#include <sstream>

std::string BistroBenchmark::RequestedWindowKey(const Window& window) const
{
    const auto& settings = _trial.Settings;
    std::ostringstream key;
    key << std::setprecision(17) << window.Id << ' ' << window.Begin << ' ' << window.End << ' ' <<
        settings.Provider << ' ' << settings.Preset << ' ' << int(settings.ProbeFrequency) << ' ' <<
        settings.ProbeCapture << ' ' << settings.ProbeDelivery << ' ' << settings.RemoteAOFilter;
    for (auto level : settings.Levels) key << ' ' << int(level);
    for (size_t i = 0; i < settings.Owners.size(); ++i) key << ' ' << settings.Owners[i] << '/' << settings.Sync[i];
    return key.str();
}

void BistroBenchmark::PreparePlacementWindow(const Window& window)
{
    _preparedWindows.clear();
    _measurementRequest.clear();
    _measurementChanges.clear();
    if (_manualPlacement || _trial.Full) return;
    _measurementRequest = RequestedWindowKey(window);
    std::map<std::wstring, std::string> changes;
    for (const auto& [name, value] : _trialRequested)
    {
        if (name.compare(0, 14, L"App.Benchmark.") == 0) continue;
        const auto initial = _measurementDefaults.find(name);
        if (initial == _measurementDefaults.end() || value != initial->second) changes.emplace(name, value);
    }
    for (const auto& [name, value] : changes)
        _measurementChanges.emplace_back(std::filesystem::path(name).u8string(), value);
    if (_calibrating || _trial.RequireLive) return;
    auto windows = _store.LoadWindows(_measurementConditions, _measurementRequest);
    for (auto& record : windows)
        if (auto observed = UnpackWindowObservation(record.Key))
            if (auto evidence = UnpackPlacementWindow(record.Data))
                _preparedWindows.push_back({record.Source, std::move(*observed), std::move(*evidence)});
    Log::Info("BistroBenchmark", "SQLite window prepared before warmup; window=", window.Id,
        "; candidates=", _preparedWindows.size(), "; loaded=", windows.size());
}

BistroBenchmark::WindowObservation BistroBenchmark::ObserveWindow(const BistroRenderPipeline& pipeline) const
{
    WindowObservation result{_trialConfig, _measurementChanges, _legMeasurements.Activity, _legMeasurements.ActiveOwners,
        _legMeasurements.UsefulOwners, _legMeasurements.Publications};
    result.Effective.emplace_back("EffectivePresentDevice", _trialResult.PresentDevice);
    const auto& links = pipeline.BenchmarkLinks();
    const auto& packets = pipeline.BenchmarkSchedule()->Packets;
    result.Imports.reserve(links.size());
    for (const auto& link : links)
        if (link.Import < packets.size())
        {
            const auto& packet = packets[link.Import];
            result.Imports.push_back({link.Owner, packet.Name, int(packet.Target), packet.TransferBytes.value_or(0)});
        }
    return result;
}

std::string BistroBenchmark::PackWindowObservation(const WindowObservation& observed)
{
    std::ostringstream key;
    for (const auto& [name, value] : observed.Effective) key << " E " << std::quoted(name) << ' ' << std::quoted(value);
    for (const auto& [name, value] : observed.RequestedChanges) key << " R " << std::quoted(name) << ' ' << std::quoted(value);
    key << " T";
    for (bool active : observed.Activity) key << ' ' << active;
    for (const auto& [role, owners] : observed.ActiveOwners)
        for (auto owner : owners) key << " A " << std::quoted(role) << ' ' << owner;
    for (const auto& [role, owners] : observed.UsefulOwners)
        for (auto owner : owners) key << " U " << std::quoted(role) << ' ' << owner;
    for (const auto& [role, owner, consumer] : observed.Publications)
        key << " P " << std::quoted(role) << ' ' << owner << ' ' << std::quoted(consumer);
    for (const auto& [owner, name, queue, bytes] : observed.Imports)
        key << " I " << owner << ' ' << std::quoted(name) << ' ' << queue << ' ' << bytes;
    key << " Z";
    return key.str();
}

std::optional<BistroBenchmark::WindowObservation> BistroBenchmark::UnpackWindowObservation(std::string_view data)
{
    std::istringstream input{std::string(data)};
    WindowObservation observed;
    char tag;
    while (input >> tag)
    {
        switch (tag)
        {
        case 'E':
        case 'R':
        {
            std::string name, value;
            if (!(input >> std::quoted(name) >> std::quoted(value))) return {};
            auto& fields = tag == 'E' ? observed.Effective : observed.RequestedChanges;
            fields.emplace_back(std::move(name), std::move(value));
            break;
        }
        case 'T':
            for (auto& active : observed.Activity)
                if (!(input >> active)) return {};
            break;
        case 'A':
        case 'U':
        case 'P':
        {
            std::string role, consumer;
            BistroRender::Id owner;
            if (!(input >> std::quoted(role) >> owner)) return {};
            if (tag == 'A') observed.ActiveOwners[role].insert(owner);
            else if (tag == 'U') observed.UsefulOwners[role].insert(owner);
            else
            {
                if (!(input >> std::quoted(consumer))) return {};
                observed.Publications.insert({std::move(role), owner, std::move(consumer)});
            }
            break;
        }
        case 'I':
        {
            WindowObservation::Import path;
            if (!(input >> path.Owner >> std::quoted(path.Name) >> path.Queue >> path.Bytes)) return {};
            observed.Imports.push_back(std::move(path));
            break;
        }
        case 'Z': return observed;
        default: return {};
        }
    }
    return {};
}

BistroBenchmarkData::CachedWindow BistroBenchmark::PackPlacementWindow() const
{
    const auto& w = _legMeasurements;
    std::ostringstream row;
    row << std::setprecision(17) << w.Frames << ' ' << w.Seconds << ' ' << w.FullP95;
    const auto& f = w.Freshness;
    row << ' ' << f.Due << ' ' << f.Used << ' ' << f.Missed[0] << ' ' << f.Missed[1] << ' ' <<
        f.AgeSamples << ' ' << f.MaxLatenessMs << ' ' << f.MeanAgeSumMs << ' ' << f.MaxAgeMs;
    for (auto active : w.Activity) row << ' ' << active;
    for (auto bytes : w.TransferBytes) row << ' ' << bytes;
    for (size_t i = 0; i < w.SectionShadowSamples.size(); ++i)
        row << ' ' << w.SectionShadowTexels[i] << ' ' << w.SectionShadowSamples[i];
    // The short windows need intervals to compute the joint p95. A full route already has its p95.
    for (auto ms : w.PrimaryIntervals) row << " T " << ms;
    for (const auto& pass : w.Passes) row << " N " << std::quoted(pass);
    for (const auto& [role, owners] : w.ActiveOwners)
        for (auto owner : owners) row << " A " << std::quoted(role) << ' ' << owner;
    for (const auto& [role, owners] : w.UsefulOwners)
        for (auto owner : owners) row << " U " << std::quoted(role) << ' ' << owner;
    for (const auto& [role, owner, consumer] : w.Publications)
        row << " P " << std::quoted(role) << ' ' << owner << ' ' << std::quoted(consumer);
    for (const auto& [source, sim] : w.Simulations)
        row << " S " << std::quoted(std::get<0>(source)) << ' ' << std::get<1>(source) << ' ' << std::get<2>(source)
            << ' ' << sim.Frames << ' ' << sim.UsedVersions << ' ' << sim.SimulatedSeconds;
    row << " E";
    return {0, PackWindowObservation(*_windowObservation), row.str()};
}

std::optional<BistroBenchmark::TrialMeasurements> BistroBenchmark::UnpackPlacementWindow(std::string_view data)
{
    std::istringstream row{std::string(data)};
    TrialMeasurements w;
    auto& f = w.Freshness;
    if (!(row >> w.Frames >> w.Seconds >> w.FullP95 >> f.Due >> f.Used >> f.Missed[0] >>
        f.Missed[1] >> f.AgeSamples >> f.MaxLatenessMs >> f.MeanAgeSumMs >> f.MaxAgeMs) ||
        !w.Frames || !(w.Seconds > 0)) return {};
    for (auto& active : w.Activity) row >> active;
    for (auto& bytes : w.TransferBytes) row >> bytes;
    for (size_t i = 0; i < w.SectionShadowSamples.size(); ++i)
        row >> w.SectionShadowTexels[i] >> w.SectionShadowSamples[i];
    char tag;
    std::string role, consumer;
    BistroRender::Id owner;
    while (row >> tag)
    {
        if (tag == 'E')
        {
            if (w.PrimaryIntervals.size() != w.Frames) return {};
            return w;
        }
        if (tag == 'T')
        {
            double ms;
            if (!(row >> ms) || ms < 0) return {};
            w.PrimaryIntervals.push_back(ms);
            continue;
        }
        if (!(row >> std::quoted(role))) return {};
        if (tag == 'N') { w.Passes.insert(role); continue; }
        if (!(row >> owner)) return {};
        switch (tag)
        {
        case 'A': w.ActiveOwners[role].insert(owner); break;
        case 'U': w.UsefulOwners[role].insert(owner); break;
        case 'P':
            if (!(row >> std::quoted(consumer))) return {};
            w.Publications.insert({role, owner, consumer});
            break;
        case 'S':
        {
            size_t lane;
            if (!(row >> lane)) return {};
            auto& sim = w.Simulations[{role, owner, lane}];
            row >> sim.Frames >> sim.UsedVersions >> sim.SimulatedSeconds;
            break;
        }
        default: return {};
        }
    }
    return {};
}

bool BistroBenchmark::RestorePlacementWindow()
{
    const auto found = std::find_if(_preparedWindows.begin(), _preparedWindows.end(),
        [&](const auto& saved) { return saved.Observed == *_windowObservation; });
    if (found == _preparedWindows.end() || !CompatibleRemotePaths(found->Evidence)) return false;
    _reusedPass = found->Source;
    _legMeasurements = std::move(found->Evidence);
    return true;
}

bool BistroBenchmark::CompatibleRemotePaths(const TrialMeasurements& saved) const
{
    // Reuse only if every remote consumer seen in the source window is visible
    // after preparation. A different route phase or fallback requires live work.
    if (saved.Publications != _legMeasurements.Publications) return false;
    const auto& placements = _placementSearch.Candidates();
    for (size_t i = 0; i < placements.size(); ++i)
    {
        const int requested = _trial.Settings.Owners[i];
        if (requested < 0) continue;
        const auto& role = placements[i].Owner;
        const auto owner = BistroRender::Id(requested + 1);
        const auto active = saved.ActiveOwners.find(role);
        const auto current = _legMeasurements.ActiveOwners.find(role);
        if (!_trial.Full && active == saved.ActiveOwners.end() && current == _legMeasurements.ActiveOwners.end()) continue;
        if (active == saved.ActiveOwners.end() || current == _legMeasurements.ActiveOwners.end() ||
            active->second != current->second || active->second.size() != 1 || !active->second.count(owner)) return false;
        const auto used = saved.UsefulOwners.find(role);
        const auto liveUsed = _legMeasurements.UsefulOwners.find(role);
        if (used == saved.UsefulOwners.end() || liveUsed == _legMeasurements.UsefulOwners.end() ||
            !used->second.count(owner) || used->second != liveUsed->second) return false;
    }
    return true;
}

void BistroBenchmark::AccumulatePlacementWindow(bool primary)
{
    const auto& w = _legMeasurements;
    auto& t = _trialMeasurements;
    t.Frames += w.Frames;
    t.Seconds += w.Seconds;
    if (!_trial.Full && _placementSearch.RemotePhase() && w.Frames && w.Seconds > 0)
    {
        const bool extra = _window.Role == WindowRole::ThresholdRecheck;
        auto& windows = extra ? _trialResult.ExtraWindowFrameMs : _trialResult.CommonWindowFrameMs;
        auto& intervals = extra ? _trialResult.ExtraIntervals : _trialResult.CommonIntervals;
        auto& evidence = extra ? _trialResult.ExtraEvidence : _trialResult.CommonEvidence;
        windows.push_back(1000 * w.Seconds / w.Frames);
        intervals.insert(intervals.end(), w.PrimaryIntervals.begin(), w.PrimaryIntervals.end());
        auto& sample = evidence.emplace_back(BistroPlacement::Result::WindowEvidence{_window.Id, w.Activity});
        const auto& placements = _placementSearch.Candidates();
        sample.Roles.resize(placements.size());
        for (size_t i = 0; i < placements.size(); ++i)
        {
            const auto& role = placements[i].Owner;
            const bool consumed = PlacementPublicationConsumed(w, i);
            auto& observed = sample.Roles[i];
            observed.Active = w.ActiveOwners.count(role) != 0;
            observed.ConsumedRemote = _trial.Settings.Owners[i] >= 0 && consumed;
            for (const auto& entry : w.Simulations)
            {
                const auto& [source, owner, lane] = entry.first;
                if (source == role) observed.SimulationLanes.emplace_back(owner, lane);
            }
            for (const auto& publication : w.Publications)
            {
                if (publication.Role != role && BistroPlacement::PublicationRole(publication.Role) != role) continue;
                observed.Publications.emplace(publication.Owner, BistroPlacement::OperationId(publication.Role),
                    BistroPlacement::OperationId(publication.Consumer));
            }
            if (extra && consumed) _extraPlacementsSeen[i] = true;
        }
    }
    if (primary)
    {
        t.PrimaryFrames += w.Frames;
        t.PrimarySeconds += w.Seconds;
        t.FullP95 = w.FullP95;
        t.PrimaryIntervals.insert(t.PrimaryIntervals.end(), w.PrimaryIntervals.begin(), w.PrimaryIntervals.end());
        for (size_t i = 0; i < w.Activity.size(); ++i) _trialResult.Activity[i] |= w.Activity[i];
        for (size_t i = 0; i < w.SectionShadowSamples.size(); ++i)
        {
            t.SectionShadowTexels[i] += w.SectionShadowTexels[i];
            t.SectionShadowSamples[i] += w.SectionShadowSamples[i];
        }
    }
    for (size_t i = 0; i < w.TransferBytes.size(); ++i) t.TransferBytes[i] += w.TransferBytes[i];
    t.Passes.insert(w.Passes.begin(), w.Passes.end());
    t.Publications.insert(w.Publications.begin(), w.Publications.end());
    for (const auto& [role, owners] : w.ActiveOwners) t.ActiveOwners[role].insert(owners.begin(), owners.end());
    for (const auto& [role, owners] : w.UsefulOwners) t.UsefulOwners[role].insert(owners.begin(), owners.end());
    for (const auto& [source, s] : w.Simulations)
    {
        auto& sim = t.Simulations[source];
        sim.Frames += s.Frames;
        sim.UsedVersions += s.UsedVersions;
        sim.SimulatedSeconds = s.SimulatedSeconds;
    }
    const auto& f = w.Freshness;
    t.Freshness.Due += f.Due;
    t.Freshness.Used += f.Used;
    for (size_t i = 0; i < f.Missed.size(); ++i) t.Freshness.Missed[i] += f.Missed[i];
    t.Freshness.AgeSamples += f.AgeSamples;
    t.Freshness.MeanAgeSumMs += f.MeanAgeSumMs;
    t.Freshness.MaxAgeMs = std::max(t.Freshness.MaxAgeMs, f.MaxAgeMs);
    t.Freshness.MaxLatenessMs = std::max(t.Freshness.MaxLatenessMs, f.MaxLatenessMs);
}
