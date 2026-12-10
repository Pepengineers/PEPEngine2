#include "BistroBenchmark.h"
#include "App.Base/Systems/LookAtTargetSystem.h"
#include "App.Base/Systems/SplineFollowSystem.h"
#include "App.Base/Window.h"
#include "BistroArch.h"
#include "BistroCharacters.h"
#include "BistroProps.h"
#include <numeric>
#include "BistroIniMigration.h"
#include "Common/RuntimePaths.h"
#include "Engine.Core/Logging/Logger.h"
#include "Engine.RendererDX12/GDX12LocalLights.h"
#include <cstdio>
#include <ctime>
#include <sstream>
#include <dxcore.h>

#pragma comment(lib, "dxcore.lib")

namespace
{
void RecordIntegratedAdapters(BistroBenchmarkData::RunJournal& journal, const BistroRender::QueueSubmission& submissions)
{
    ComPtr<IDXCoreAdapterFactory> factory;
    if (FAILED(DXCoreCreateAdapterFactory(IID_PPV_ARGS(factory.GetAddressOf())))) return;

    wchar_t buffer[256]{};
    DWORD size = sizeof(buffer);
    if (RegGetValueW(HKEY_LOCAL_MACHINE, LR"(HARDWARE\DESCRIPTION\System\CentralProcessor\0)",
            L"ProcessorNameString", RRF_RT_REG_SZ, nullptr, buffer, &size) != ERROR_SUCCESS) return;

    std::wstring_view model(buffer);
    for (const std::wstring_view suffix : {L" with ", L" w/ ", L" @"})
        model = model.substr(0, model.find(suffix));
    const auto first = model.find_first_not_of(L" \t");
    if (first == model.npos) return;
    model = model.substr(first, model.find_last_not_of(L" \t") - first + 1);
    const auto processor = std::filesystem::path(model).u8string();

    const auto record = [&](BistroRender::Id id) {
        ComPtr<IDXCoreAdapter> adapter;
        bool integrated = false;
        if (SUCCEEDED(factory->GetAdapterByLuid(submissions.AdapterLuid(id), adapter.GetAddressOf())) &&
            SUCCEEDED(adapter->GetProperty(DXCoreAdapterProperty::IsIntegrated, &integrated)) && integrated)
            journal.Config("IntegratedAdapter." + submissions.AdapterLabel(id), processor);
    };
    record(0);
    for (const int index : submissions.BenchmarkAdapterIndices()) record(index + 1);
}
}

BistroBenchmark::Pose BistroBenchmark::Shot::Sample(float time) const
{
    time = std::clamp(time, 0.f, Duration());
    const auto next = std::upper_bound(_times.begin(), _times.end(), time);
    const size_t i = std::min(size_t(next - _times.begin() - 1), _count - 2);
    const float departure = _times[i] + Hold(i);
    if (time < departure)
    {
        const auto& point = _points[i];
        return {point.Position, point.Target - point.Position};
    }
    const float u = (time - departure) / (_times[i + 1] - departure);
    const float speed = SegmentSpeed(i);
    const float start = KnotSpeed(i) / speed;
    const float finish = KnotSpeed(i + 1) / speed;
    // Hermite timing shares the same velocity at each knot and stops at a held pose.
    const float t = u * (start + u * (3 - 2 * start - finish + u * (start + finish - 2)));
    const auto position = EvaluateSplineSegment(_curve.Points[i], _curve.Points[i+1], t);
    if (_points[i].AlongPaintingWall && _points[i + 1].AlongPaintingWall)
    {
        // Height and path knots do not interrupt the pan between paintings.
        size_t from = i;
        size_t to = i + 1;
        while (_points[from].Target == Vector3::Zero) --from;
        while (_points[to].Target == Vector3::Zero) ++to;
        const float panStart = _times[from] + Hold(from);
        const float panTime = (time - panStart) / (_times[to] - panStart);
        return {position, BlendDirection(_points[from].Target - position,
            _points[to].Target - position, panTime)};
    }
    auto tangent = EvaluateSplineSegment(_curve.Points[i], _curve.Points[i+1], std::min(1.f,t + .002f)) -
        EvaluateSplineSegment(_curve.Points[i], _curve.Points[i+1], std::max(0.f,t - .002f));
    tangent.Normalize();
    const auto look = [&](const Point& p)
    {
        if (p.Target == Vector3::Zero) return tangent;
        auto direction = p.Target - position;
        direction.Normalize();
        return direction;
    };
    const auto a = look(_points[i]);
    const auto b = look(_points[i+1]);
    return {position, BlendDirection(a, b, t)};
}

float BistroBenchmark::Shot::SegmentSpeed(size_t i) const
{
    return Distance(i, i + 1) / (_times[i + 1] - _times[i] - Hold(i));
}

float BistroBenchmark::Shot::KnotSpeed(size_t i) const
{
    if (Hold(i) > 0) return 0;
    if (i == 0) return SegmentSpeed(0);
    if (i + 1 == _count) return SegmentSpeed(i - 1);
    return std::min(SegmentSpeed(i - 1), SegmentSpeed(i));
}

Vector3 BistroBenchmark::Shot::Tangent(size_t i) const
{
    size_t before = i > 0 ? i - 1 : i;
    size_t after = std::min(i + 1, _count - 1);
    if (_points[i].AlongPaintingWall)
    {
        if (!_points[before].AlongPaintingWall) before = i;
        if (!_points[after].AlongPaintingWall) after = i;
    }
    auto result = _points[after].Position - _points[before].Position;
    if (result.LengthSquared() < .01f)
        result = _points[i+1].Position - _points[i].Position;
    result.Normalize();
    return result;
}

const char* BistroBenchmark::SectionName(size_t section)
{
    constexpr std::array names{"Approach", "Fountain", "Arch and tree", "Bistro interior", "Cloud painting",
        "Painting corridor", "Return"};
    return names.at(section);
}

void BistroBenchmark::Launch(BistroRun::Launch launch, ConsoleModule& console)
{
    if (!CanStart()) return;
    const auto pages = console.FindConsoleVariable(L"Render.Shadows.Local.AtlasCount").GetUInt();
    for (UINT page = 0; page < pages; ++page) RegisterLocalShadowPageSettings(page);
    if (launch.Kind == BistroRun::Mode::Manual)
    {
        launch.Settings.clear();
        for (const auto* variable : console.GetConsoleVariables())
            launch.Settings.emplace_back(variable->GetName(), variable->GetString());
    }
    _launch = std::move(launch);
    Request(_launch.Kind == BistroRun::Mode::Manual ? Action::PlacementRun :
        _launch.Kind == BistroRun::Mode::Profile ? Action::MultiGPU : Action::Automatic, _launch.Profile);
}

void BistroBenchmark::AbortLaunch(std::string message, Outcome outcome, const char* status)
{
    _action = Action::None;
    _outcome = outcome;
    _message = std::move(message);
    if (outcome == Outcome::Failed) SaveFailure(status, _message);
}

void BistroBenchmark::SaveFailure(const char* status, const std::string& reason)
{
    Log::Error("BistroBenchmark", status, ": ", reason);
    try
    {
        if (!_store.IsOpen())
        {
            if (!_launch.Level) return;
            _started = Clock::now();
            OpenResult({}, _launch.Kind == BistroRun::Mode::Manual ? "manual_placement" :
                _launch.Kind == BistroRun::Mode::Profile ? "multi_gpu_profiles" : "automatic_search");
        }
        _store.SetMeasuring(false);
        _journal.Config("FailureReason", reason);
        _journal.Config("FinalStatus", status);
        _journal.Config("StopReason", status);
        _store.Finish(_journal, _started);
    }
    catch (const std::exception& storage) { Log::Error("BistroBenchmark", "Cannot save failure to SQLite: ", storage.what()); }
    _store.Close();
}

double BistroBenchmark::HudRemainingSeconds() const
{
    if (_qualityWarmingUp && _stage == Stage::Placement && !_manualPlacement)
        return (_stageBaseSeconds + (_launch.AllowUpscalers ? _comparisonBudgetPerGpu : 0.)) * _placementStages.size();
    if (_stage == Stage::Placement && !_manualPlacement)
        return std::max(0., Seconds(Clock::now(), _placementDeadline) +
            (_placementProfile == BistroPlacement::Quality ? 0. : FinishReserve));
    if (TimedSearch()) return std::max(0., Remaining());
    return std::max(0., LegWarmup() + _window.End - _preroll - _elapsed);
}

std::optional<double> BistroBenchmark::HudPhaseRemainingSeconds() const
{
    if (_stage != Stage::Placement || _manualPlacement || _qualityWarmingUp) return {};
    const auto deadline = _comparisonDeadline == Clock::time_point{} ? _phaseDeadline : _comparisonDeadline;
    return std::max(0., Seconds(Clock::now(), deadline));
}

std::string BistroBenchmark::HudPhase() const
{
    if (_stage != Stage::Placement) return StageName();
    if (_manualPlacement) return Measuring() ? "Manual route" : "Route warmup";
    if (_qualityWarmingUp) return "Preliminary warmup / verify reconstruction";
    std::string stage = _placementSearch.RemotePhase() ? "Multi-GPU / " : "Single GPU / ";
    if (_calibrating) return stage + "Native AA and route checkpoints";
    if (_trial.InspectImage) stage += _trial.Settings.Upscaled() ? "Check reference SDK" : "Check Native AA";
    else if (_trial.Reference) stage += "Confirm reference";
    else if (_trial.Comparison) stage += _trial.Full ? "Confirm challenger" : "Probe challenger";
    else if (_trial.Full) stage += "Confirm layout";
    else stage += _placementSearch.RemotePhase() ? "Probe layout" : "Tune profile";
    if (_trial.Settings.Provider)
    {
        ConsoleModule console;
        stage += " / " + std::string(console.FindConsoleVariable(L"Render.Upscaler.Provider").GetEnumValueName(_trial.Settings.Provider));
        stage += " / " + std::string(console.FindConsoleVariable(L"Render.Upscaler.Quality").GetEnumValueName(_trial.Settings.Preset));
    }
    else stage += " / No AA";
    if (!_trialPostLabel.empty()) stage += " / Post: " + _trialPostLabel;
    if (_placementSearch.RemotePhase())
        stage += " / Stage " + std::to_string(_placementStage + 1) + " of " + std::to_string(_placementStages.size());
    return stage;
}

int BistroBenchmark::RunPercent() const
{
    if (_stage != Stage::Exhaustive && !(_stage == Stage::Placement && _manualPlacement)) return -1;
    const double duration = LegWarmup() + _window.End - _preroll;
    const double pass = duration > 0 ? std::clamp(_elapsed / duration, 0., 1.) : 0.;
    return int(100 * (_stage == Stage::Exhaustive ? (_mask + pass) / Cases : pass));
}

std::filesystem::path BistroBenchmark::DefaultsPath()
{
    return ConsoleModule::GetDefaultConfigPath().parent_path() / "BistroQueueDefaults.ini";
}

int BistroBenchmark::QueueGroup(std::string_view name)
{
    const auto starts = [name](std::string_view prefix) { return name.substr(0, prefix.size()) == prefix; };
    if (starts("AO ") || starts("CACAO ") || starts("XeGTAO ") || starts("SSAO/")) return 0;
    if (starts("cached environment / ") || starts("camera environment / ")) return 1;
    if (name == "GPU light grid masks") return 2;
    if (starts("particle simulation ")) return 3;
    if (starts("water seed / ") || name == "water pack position and speed") return 4;
    if (name == "cloud picture generation" || name == "cloud picture GPU0 import") return 5;
    return -1;
}

void BistroBenchmark::Stop(World& world, ConsoleModule& console, BistroRenderPipeline& pipeline, const char* status,
    const std::string& reason)
{
    if (!_active) return;
    if (!reason.empty())
    {
        _journal.Config("FailureReason", reason);
        if (_trialPending) TrialField("FailureReason", reason);
        _journal.Config("StopReason", status);
        _journal.Config("FinalStatus", status);
        _store.SetMeasuring(false);
        try { _store.Publish(_journal); }
        catch (const std::exception& storage) { Log::Error("BistroBenchmark", "Cannot publish failure before cleanup: ", storage.what()); }
    }
    try { Finish(world, console, pipeline, status, {}, 0, std::string_view(status) == "cancelled" ? Outcome::Cancelled : Outcome::Failed, reason); }
    catch (const std::exception& cleanup)
    {
        _active = false;
        if (!reason.empty()) _journal.Config("CleanupFailure", cleanup.what());
        SaveFailure(reason.empty() ? "error" : status, reason.empty() ? cleanup.what() : reason);
        throw;
    }
    catch (...)
    {
        _active = false;
        SaveFailure(reason.empty() ? "error" : status, reason.empty() ? "Exception while finalizing the run" : reason);
        throw;
    }
}

void BistroBenchmark::Initialize(World& world, BistroCharacters::Scene& characters, BistroRenderPipeline& pipeline,
    JobSystem& jobs, std::function<void(float)> replayPhysics)
{
    _route.emplace();
    _characters = &characters;
    _replayJobs = &jobs;
    _replayPhysics = std::move(replayPhysics);
    _replayProps.clear();
    _densityPrepared = false;
    auto& ecs = world.GetECS();
    ecs.ForEach<NameComponent, TransformComponent, RigidBodyComponent>(
        [&](Entity entity, const NameComponent& name, const TransformComponent& transform, const RigidBodyComponent& body)
        {
            if (body.AllowDynamic)
                _replayProps.push_back({entity, transform.Location, int(ClassifyBistroProp(name.value)),
                    body.MotionType == PhysicsMotionType::Dynamic});
        });
    _startupLayout = 14695981039346656037ull;
    _doors.fill(InvalidEntity);
    _fountain = InvalidEntity;
    // Capture authored startup state before either simulation or interactive play can advance it.
    _replayScene = CaptureScene(world, pipeline);
    std::vector<std::string> bodies;
    world.GetECS().ForEach<TransformComponent, RigidBodyComponent>(
        [&](Entity, const TransformComponent& transform, const RigidBodyComponent& body)
    {
        const auto& p = transform.Location;
        const auto& r = transform.Rotation;
        const auto& s = transform.Scale;
        std::ostringstream state;
        state << std::hexfloat << p.x << ' ' << p.y << ' ' << p.z << ' ' <<
            r.x << ' ' << r.y << ' ' << r.z << ' ' << s.x << ' ' << s.y << ' ' << s.z << ' ' << int(body.MotionType);
        bodies.push_back(state.str());
    });
    std::sort(bodies.begin(), bodies.end());
    _startupBodies = world.GetECS().GetPool<RigidBodyComponent>().Size();
    for (const auto& body : bodies)
    {
        for (unsigned char c : body) _startupLayout = (_startupLayout ^ c) * 1099511628211ull;
        _startupLayout = (_startupLayout ^ '\n') * 1099511628211ull;
    }
    world.GetECS().ForEach<NameComponent>([&](Entity entity, const NameComponent& name)
    {
        for (size_t leaf = 0; leaf < _doors.size(); ++leaf)
            if (name.value == BistroEntrance::Names[leaf]) _doors[leaf] = entity;
        if (name.value == "BistroEntranceFountain") _fountain = entity;
    });
}

void BistroBenchmark::ReleaseScene()
{
    _route.reset();
    _characters = nullptr;
    _replayJobs = nullptr;
    _replayPhysics = {};
    _replayProps.clear();
    _densityReplay = {};
    _densityPrepared = false;
    _replayScene = {};
    _placementWindows = {};
    _initialScene = {};
    _windowPhysics = {};
    _extraPhysics = {};
    _primaryProbes = {};
    _extraProbes = {};
    _activityProbes = {};
    _checkpoints.clear();
    _roundProbe = nullptr;
    _scheduleEvidence.clear();
    _placementSearch = BistroPlacement::Search{};
    _placementAdmissionRejected = false;
    _preparedWindows.clear();
    _measurementDefaults.clear();
    _legMeasurements = {};
    _trialMeasurements = {};
}

std::wstring BistroBenchmark::Caption() const
{
    const std::string_view stage = StageName();
    auto caption = L"Benchmark: " + std::wstring(stage.begin(), stage.end());
    if (_stage != Stage::Placement) caption += L" | mask " + std::to_wstring(_mask);
    else if (!_manualPlacement)
    {
        caption += L" | trial " + std::to_wstring(_trial.Id);
        if (!_trial.Full) caption += L" | window " + std::to_wstring(_placementWindowIndex + 1);
    }
    double remaining = LegWarmup() + _window.End - _preroll - _elapsed;
    bool budget = false;
    if (_stage == Stage::Exhaustive)
        remaining += (Cases - _mask - 1) * (_warmup + Duration());
    else if (_stage == Stage::Placement && !_manualPlacement && !_qualityWarmingUp)
    {
        remaining = Seconds(Clock::now(), _placementDeadline);
        budget = true;
    }
    else if (TimedSearch())
    {
        const double limit = Remaining() - FinishReserve;
        if (_stage == Stage::Final) remaining = std::min(remaining, limit);
        else { remaining = limit; budget = true; }
    }
    const auto estimate = std::chrono::system_clock::now() + std::chrono::seconds(int64_t(std::ceil(std::max(0., remaining))));
    const auto time = std::chrono::system_clock::to_time_t(estimate);
    std::tm local{};
    wchar_t clock[6];
    if (localtime_s(&local, &time) == 0 && std::wcsftime(clock, std::size(clock), L"%H:%M", &local))
        caption += std::wstring(budget ? L" | budget ends " : L" | ETA ") + clock;
    return caption;
}

void BistroBenchmark::Update(World& world, ConsoleModule& console, RenderModule& render, BistroRenderPipeline& pipeline, ::Window& window)
{
    const auto action = std::exchange(_action, Action::None);
    try
    {
        if (action == Action::Cancel) { Stop(world, console, pipeline); return; }
        if (action != Action::None && !_active) Start(world, console, render, pipeline, window, action);
        if (!_active) return;
        if (TimedSearch() && Remaining() <= FinishReserve)
        {
            Finish(world, console, pipeline, "gain unconfirmed: deadline", 0);
            return;
        }
        if (std::exchange(_placementAdmissionRejected, false))
        {
            NextPlacementTrial(world, console, pipeline);
            return;
        }
        if ((!_legDone || (_stage == Stage::Placement && _trial.InspectImage)) &&
            CheckPlacementDeadline(world, console, pipeline, Clock::now())) return;
        if (_legDone) CompleteLeg(world, console, render, pipeline);
        if (!_active || (_stage == Stage::Placement && _trial.InspectImage)) return;

        _routeTime = std::min(_window.End, _preroll + std::max(0., _elapsed - LegWarmup()));
        if (_stage == Stage::Baseline)
        {
            CaptureWindows(world, pipeline, _windows, _windowPhysics);
            CaptureWindows(world, pipeline, _extraWindows, _extraPhysics);
            CaptureCheckpoint(world, pipeline);
        }
        if (_stage == Stage::Placement && _calibrating) CapturePlacementWindows(world, pipeline);
        if (ManualGpuTimings() &&
            _placementInitialProbesReady && !_placementWaitsOpen && Measuring() && _routeTime < _window.End)
        {
            pipeline.BenchmarkSubmissions().BeginBenchmarkWaits();
            _placementWaitsOpen = true;
        }
        pipeline.SetBenchmarkTime(_routeTime, _warmup, true,
            _stage == Stage::Placement && _placementInitialProbesReady && Measuring() && _routeTime < _window.End);
        const auto pose = Flight(float(_routeTime));
        auto& ecs = world.GetECS();
        auto& camera = ecs.Get<TransformComponent>(_camera);
        camera.Location = pose.Position;
        camera.Rotation = MakeEulerFromForwardLH(pose.Forward);
        camera.DirtyFlag = true;
        AnimateDoor(ecs, float(_routeTime));
        const auto source = pose.Position - Vector3(0, 95, 0);
        auto& influence = ecs.Get<BistroInteractionSource>(_camera);
        const Vector3 previous(influence.PositionRadius.x, influence.PositionRadius.y, influence.PositionRadius.z);
        const auto start = (source - previous).LengthSquared() > 250000 ? source : previous;
        const float ceiling = BistroArch::SwarmBounds.Center.y + BistroArch::SwarmBounds.Extents.y;
        influence.PositionRadius = {source.x, source.y, source.z, 180};
        influence.PreviousHeight = {start.x, start.y, start.z, std::max(190.f, ceiling + 40.f - source.y)};
        _frameStart = Clock::now();
    }
    catch (const std::exception& error) { Fail(world, console, pipeline, error.what()); }
    catch (...)
    {
        if (!_active && action != Action::Cancel) _action = action;
        throw;
    }
}

std::optional<BistroBenchmark::PresentInterval> BistroBenchmark::FrameRendered(
    World& world, ConsoleModule& console, RenderModule& render, BistroRenderPipeline& pipeline,
    bool presented)
{
    if (!_active || _placementAdmissionRejected) return {};
    const auto now = _stage == Stage::Placement ? pipeline.PresentTime() : Clock::now();
    const PresentInterval interval{_lastPresent.value_or(now), now};
    bool recorded = false;
    try
    {
        if (!presented)
        {
            Finish(world, console, pipeline, "interrupted: frame not presented", {}, 0, Outcome::Failed);
            return {};
        }
        if (_stage == Stage::Placement)
        {
            const auto presentedAt = pipeline.PresentCompletedAt();
            if (_trial.InspectImage && _trialConfig.empty() && (_qualityWarmingUp || presentedAt < _placementDeadline))
            {
                ObservePlacementImage(render, pipeline);
                if (_trialFailure == TrialFailure::None)
                {
                    _placementPreparationFence = pipeline.BenchmarkReconstructionFence();
                    if (!_placementPreparationFence) _trialFailure = TrialFailure::SubmissionMissing;
                }
            }
            if (CheckPlacementDeadline(world, console, pipeline, presentedAt) || _trial.InspectImage) return {};
        }
        if (_stage == Stage::Placement && !_placementInitialProbesReady)
        {
            if (!pipeline.BenchmarkSubmissions().TransferCalibrationRetired())
            {
                if (_calibrating && Seconds(pipeline.PresentCompletedAt(), _phaseDeadline) < PlacementFullCost())
                {
                    const auto* reason = "stage budget cannot fit Native route while transfer calibration copies retire";
                    _journal.Config("PlacementStage.0.NativeStatus", reason);
                    Finish(world, console, pipeline, reason, {}, 0, Outcome::Failed);
                }
                return {};
            }
            RecordTransferRetirement(Clock::now(), true);
            if (!_manualPlacement)
            {
                ObservePlacementImage(render, pipeline);
                if (_trialFailure != TrialFailure::None && !_calibrating)
                {
                    _frameConfigPending = true;
                    _legDone = true;
                    return {};
                }
                _trialConfig.clear();
            }
            const auto [published, expected] = pipeline.GetWorldProbeReadiness();
            if (published == expected && (_manualPlacement || (_calibrating && _trialFailure != TrialFailure::None) ||
                expected == size_t(_trial.Settings.Levels[BistroPlacement::ProbeQuality])) && pipeline.BenchmarkPublicationsReady())
            {
                if (!_placementPreparationFence) _placementPreparationFence = pipeline.BenchmarkFrameFence();
                _placementInitialProbesReady = _placementPreparationFence &&
                    pipeline.BenchmarkSubmissions().Complete(_placementPreparationFence);
                // GPU preparation takes a different amount of time for each placement.
                // Start each short Performance warmup with the same actors and physics.
                if (_placementInitialProbesReady && PerformanceSearch())
                    RestorePerformanceWindow();
            }
            else _placementPreparationFence = {};
            // The first fully prepared GPU frame starts the warmup at the same route position.
            _legStarted = now;
            _lastPresent = now;
            _elapsed = 0;
            return {};
        }
        if (_lastPresent && Measuring() && _routeTime < _window.End)
        {
            if (_stage == Stage::Placement)
            {
                recorded = RecordPlacementFrame(render, pipeline, now);
                _lastPresent = now;
                _elapsed = Seconds(_legStarted, now);
                _legDone |= _elapsed >= LegWarmup() + _window.End - _preroll;
                return recorded ? std::optional{interval} : std::nullopt;
            }
            if (!_legConfigured)
            {
                const auto config = EffectiveConfig(render);
                if (_effective.empty())
                {
                    _effective = config;
                    _pendingAdapters = pipeline.BenchmarkAdapters();
                    _frameConfigPending = true;
                }
                if (_search && config != _effective)
                    throw std::runtime_error("Bistro benchmark display or reconstruction changed");
                _legConfigured = true;
            }
            unsigned groups = 0;
            if (_stage == Stage::Baseline || _stage == Stage::Control || _roundNeedsControl)
            {
                groups = ObserveSchedule(pipeline).Groups;
                _legGroups |= groups;
                if (_stage == Stage::Baseline)
                {
                    _activity[Phase(_routeTime)] |= groups;
                    CaptureActivity(groups);
                }
            }
            _frames.push_back({_routeTime, Seconds(_frameStart, now) * 1000,
                Seconds(interval.Begin, interval.End) * 1000, Section(_routeTime), groups});
            recorded = true;
        }
        _lastPresent = now;
        _elapsed = Seconds(_legStarted, now);
        _legDone = _elapsed >= LegWarmup() + _window.End - _preroll;
        if (TimedSearch() && Remaining() <= FinishReserve)
            Finish(world, console, pipeline, "gain unconfirmed: deadline", 0);
    }
    catch (const std::exception& error) { Fail(world, console, pipeline, error.what()); }
    return recorded ? std::optional{interval} : std::nullopt;
}

float BistroBenchmark::Ease(float t)
{
    t = std::clamp(t, 0.f, 1.f);
    return t*t*(3 - 2*t);
}

Vector3 BistroBenchmark::BlendDirection(Vector3 a, Vector3 b, float t)
{
    auto ra = MakeEulerFromForwardLH(a);
    const auto rb = MakeEulerFromForwardLH(b);
    const auto blend = Ease(t);
    ra.x += (rb.x - ra.x) * blend;
    ra.y += std::remainder(rb.y - ra.y, 360.f) * blend;
    const auto yaw = XMConvertToRadians(ra.y);
    const auto pitch = XMConvertToRadians(ra.x);
    return {std::cos(pitch)*std::sin(yaw), -std::sin(pitch), std::cos(pitch)*std::cos(yaw)};
}

void BistroBenchmark::SetFlightDuration(float seconds)
{
    using namespace BistroBenchmarkRoute;
    constexpr float movingSeconds = 75.f;
    constexpr float greenSeconds = 35.f;
    constexpr float exteriorSeconds = 20.f;
    constexpr float interiorSeconds = movingSeconds - greenSeconds - exteriorSeconds;
    const auto stops = std::count_if(std::begin(Yellow), std::end(Yellow), [](const Point& p) { return p.PaintingStop; });
    const double moving = seconds - double(stops) * _paintingHold;
    if (moving < 1.)
        throw std::runtime_error("FlightSeconds must allow all painting stops plus at least one second of movement.");
    const float scale = float(moving / movingSeconds);
    const float interior = _route->Yellow.Distance(BistroBenchmarkRoute::EntryDoor, BistroBenchmarkRoute::ExitDoor);
    const float exterior = 2 * _route->Red.Distance() + _route->Blue.Distance() + _route->Yellow.Distance() - interior;
    const float outsidePace = exteriorSeconds * scale / exterior;
    _route->Red.SetPace([&](size_t) { return outsidePace; });
    _route->Blue.SetPace([&](size_t) { return outsidePace; });
    _route->Yellow.SetPace([&](size_t i)
    {
        return i > EntryDoor && i <= ExitDoor ? interiorSeconds * scale / interior : outsidePace;
    }, _paintingHold);

    constexpr size_t ArchEntrance = 4, ArchExit = 6, TreeStart = 9, TreeEnd = 21;
    constexpr size_t ReturnArchEntrance = 25, ReturnArchExit = 27;
    const float streetPace = 20.f / _route->Green.Distance();
    constexpr float archPace = 1.f / 300.f, connectorPace = 1.f / 500.f;
    const float street = _route->Green.Distance(0, ArchEntrance) + _route->Green.Distance(ReturnArchExit, std::size(Green) - 1);
    const float arch = _route->Green.Distance(ArchEntrance, ArchExit) + _route->Green.Distance(ReturnArchEntrance, ReturnArchExit);
    const float connectors = _route->Green.Distance(ArchExit, TreeStart) + _route->Green.Distance(TreeEnd, ReturnArchEntrance);
    const float orbitSeconds = greenSeconds - street * streetPace - arch * archPace - connectors * connectorPace;
    const float orbitPace = orbitSeconds / _route->Green.Distance(TreeStart, TreeEnd);
    _route->Green.SetPace([&](size_t i)
    {
        if (i <= ArchEntrance || i > ReturnArchExit) return streetPace * scale;
        if (i <= ArchExit || i > ReturnArchEntrance) return archPace * scale;
        if (i <= TreeStart || i > TreeEnd) return connectorPace * scale;
        return orbitPace * scale;
    });
    assert(std::abs(Duration() - seconds) < seconds * .0001f);
}

BistroBenchmark::Pose BistroBenchmark::Flight(float time) const
{
    const auto fly = [](const Shot& shot, const Shot& next, float t, float nextTime)
    {
        auto pose = shot.Sample(t);
        constexpr float transition = .65f;
        const float blend = (t - shot.Duration() + transition) / transition;
        if (blend > 0)
            pose.Forward = BlendDirection(pose.Forward, next.Sample(nextTime).Forward, blend);
        return pose;
    };
    if (time < _route->Red.Duration()) return _route->Red.Sample(time);
    time -= _route->Red.Duration();
    if (time < _route->Blue.Duration()) return fly(_route->Blue, _route->Green, time, 0);
    time -= _route->Blue.Duration();
    if (time < _route->Green.Duration()) return fly(_route->Green, _route->Yellow, time, 0);
    time -= _route->Green.Duration();
    if (time < _route->Yellow.Duration()) return fly(_route->Yellow, _route->Red, time, _route->Red.Duration());
    return _route->Red.Sample(_route->Red.Duration() - (time - _route->Yellow.Duration()));
}

void BistroBenchmark::AnimateDoor(WorldECS& ecs, float time)
{
    const float yellowTime = time - (_route->Red.Duration() + _route->Blue.Duration() + _route->Green.Duration());
    const auto opening = [&](size_t threshold)
    {
        const auto offset = yellowTime - _route->Yellow.At(threshold);
        return Ease((offset + 1.55f) / 1.15f) * Ease((1.55f - offset) / 1.15f);
    };
    const float swing = 85 * std::max(opening(BistroBenchmarkRoute::EntryDoor), opening(BistroBenchmarkRoute::ExitDoor));
    for (size_t leaf = 0; leaf < _doors.size(); ++leaf)
    {
        auto& door = ecs.Get<TransformComponent>(_doors[leaf]);
        const float angle = -BistroEntrance::Side(leaf) * swing;
        if (door.Rotation.y == angle) continue;
        const auto hinge = BistroEntrance::Hinge(leaf);
        door.Location = hinge - Vector3::Transform(hinge, BistroEntrance::Rotation(angle));
        door.Rotation.y = angle;
        door.DirtyFlag = true;
    }
    if (_fountain != InvalidEntity)
    {
        auto& fountain = ecs.Get<ParticleEmitterComponent>(_fountain);
        auto settings = fountain.GetSettings();
        const bool closed = swing == 0;
        // One particle box can cover the closed doorway only.
        if (settings.CollisionBoxEnabled != closed)
        {
            settings.CollisionBoxEnabled = closed;
            fountain.SetSettings(settings);
        }
    }
}

ConsoleVariablePatch BistroBenchmark::Placement(unsigned mask)
{
    ConsoleVariablePatch patch;
    for (size_t i = 0; i < Techniques.size(); ++i)
        patch.emplace_back(Techniques[i], (mask & (1u << i)) ? "true" : "false");
    return patch;
}

ConsoleVariablePatch BistroBenchmark::EnabledPlacement(unsigned mask)
{
    auto patch = Placement(mask);
    patch.emplace_back(L"Render.Queues.AsyncEnabled", "true");
    return patch;
}

unsigned BistroBenchmark::CurrentMask(const ConsoleModule& console)
{
    unsigned mask = 0;
    for (size_t i = 0; i < Techniques.size(); ++i)
        if (console.FindConsoleVariable(Techniques[i]).GetBool()) mask |= 1u << i;
    return mask;
}

void BistroBenchmark::Apply(ConsoleModule& console, const ConsoleVariablePatch& patch)
{
    if (const auto result = console.ApplyPatch(patch); !result.Error.empty())
        throw std::runtime_error(result.Error);
}

double BistroBenchmark::Seconds(Clock::time_point begin, Clock::time_point end)
{
    return std::chrono::duration<double>(end - begin).count();
}

void BistroBenchmark::Request(Action action, BistroPlacement::Profile profile)
{
    _action = action;
    _placementProfile = profile;
}

const char* BistroBenchmark::StageName() const
{
    if (_stage == Stage::Placement)
        return _manualPlacement ? "Manual route" : _trial.InspectImage ? "Image mode discovery" :
            _trial.Full ? "Full route" : "Placement window";
    if (_roundNeedsControl && (_stage == Stage::Tiebreak || _stage == Stage::Elimination)) return "Short window control";
    constexpr std::array names{"Baseline", "Short window controls", "Control repeat", "Single transfers", "Combinations",
        "Neighbor masks", "Elimination expansion", "Boundary recheck", "Full route control repeat", "Finalist", "Full sweep"};
    return names.at(size_t(_stage));
}

std::string BistroBenchmark::PlacementName(unsigned mask)
{
    constexpr std::array names{"AO", "Environment", "LightGrid", "Particles", "Water", "CloudPicture"};
    static_assert(names.size() == Techniques.size());
    std::string result;
    for (size_t i = 0; i < names.size(); ++i)
        if (mask & (1u << i)) result += (result.empty() ? "COMPUTE: " : " + ") + std::string(names[i]);
    return result.empty() ? "Benchmark groups on DIRECT" : result;
}

size_t BistroBenchmark::Section(double time) const
{
    return size_t(std::upper_bound(_sections.begin(), _sections.end(), time) - _sections.begin());
}

size_t BistroBenchmark::Phase(double time) const
{
    return size_t(std::upper_bound(_phaseEnds.begin(), _phaseEnds.end() - 1, time) - _phaseEnds.begin());
}

void BistroBenchmark::SetWindows()
{
    const double blue = _route->Red.Duration();
    const double green = blue + _route->Blue.Duration();
    const double yellow = green + _route->Green.Duration();
    const double entry = yellow + _route->Yellow.At(BistroBenchmarkRoute::EntryDoor);
    const double clouds = yellow + _route->Yellow.At(10); // Painting C hosts CloudPicture.
    const double returnFlight = yellow + _route->Yellow.Duration();
    const double paintingEnd = clouds + _paintingHold;
    _sections = {blue, green, entry, clouds, paintingEnd, returnFlight};
    _phaseEnds = {green, entry, clouds, Duration()};
    const auto window = [](double begin, double end, double anchor, double length, double weight)
    {
        length = std::min(length, end - begin);
        begin = std::clamp(anchor, begin, std::max(begin, end - length));
        return Window{begin, begin + length, weight};
    };
    const bool quickQuality = (_runMode == BistroBenchmarkData::RunMode::SingleGPU ||
        _runMode == BistroBenchmarkData::RunMode::MultiGPU) &&
        _placementProfile == BistroPlacement::Quality;
    const double primarySeconds = quickQuality ? std::min<double>(PrimaryProbeSeconds.GetValue(), .75) : PrimaryProbeSeconds.GetValue();
    const double supplementalSeconds = quickQuality ? std::min<double>(SupplementalProbeSeconds.GetValue(), 1.) : SupplementalProbeSeconds.GetValue();
    _maxProbeSeconds = 0;
    _windows = {{
        window(blue, green, blue + _route->Blue.At(3), primarySeconds, green),
        window(green, yellow, green + _route->Green.At(4), primarySeconds, entry - green),
        window(entry, clouds, yellow + _route->Yellow.At(7), primarySeconds, clouds - entry),
        window(clouds, std::min(returnFlight, std::max(paintingEnd, clouds + primarySeconds)), clouds + .5, primarySeconds, Duration() - clouds),
    }};
    _extraWindows = {{
        window(blue, green, blue + _route->Blue.At(10), supplementalSeconds, _windows[0].Weight),
        window(green, yellow, green + _route->Green.At(13), supplementalSeconds, _windows[1].Weight),
        window(entry, clouds, entry, supplementalSeconds, _windows[2].Weight),
        window(paintingEnd, returnFlight, yellow + _route->Yellow.At(16) + 1., supplementalSeconds, _windows[3].Weight),
    }};
    for (size_t i = 0; i < _placementWindows.size(); ++i)
    {
        const bool primary = i < _windows.size();
        auto& range = primary ? _windows[i] : _extraWindows[i - _windows.size()];
        _maxProbeSeconds = std::max(_maxProbeSeconds, range.End - range.Begin);
        range.Role = primary ? WindowRole::Primary : WindowRole::Supplemental;
        range.Id = i;
        _placementWindows[i] = {range, {}};
        if (!primary) _placementWindows[i].Range.Role = WindowRole::ThresholdRecheck;
    }
}

BistroBenchmark::Config BistroBenchmark::EffectiveConfig(RenderModule& render)
{
    const auto& common = *render.GetRenderPipelineCommonData();
    const auto dimensions = [](unsigned width, unsigned height)
    {
        return std::to_string(width) + "x" + std::to_string(height);
    };
    const auto& image = render.GetReconstructionStatus();
    return {{"Render.Display.OutputResolution", dimensions(common.WindowWidth, common.WindowHeight)},
        {"Render.Display.InternalResolution", dimensions(common.DownscaledWidth, common.DownscaledHeight)},
        {"Render.Display.ImageMode", BistroPlacement::ImageModeName(
            BistroPlacement::ReconstructionMode(int(image.Effective), int(image.Requested.Quality)))},
        {"Render.Upscaler.EffectiveProvider", std::to_string(int(image.Effective))},
        {"Render.Upscaler.EffectiveQuality", image.Effective == GDX12UpscalerProvider::Native ?
            "n/a" : std::to_string(int(image.Requested.Quality))},
        {"Render.FrameGeneration.EffectiveProvider", std::to_string(int(render.GetFrameGenerationStatus().Effective))}};
}

ConsoleVariablePatch BistroBenchmark::RenderConfig(ConsoleModule& console)
{
    ConsoleVariablePatch config;
    for (auto prefix : {L"App.", L"Render.", L"Jobs."})
        for (const auto* variable : console.GetConsoleVariables(prefix))
            config.emplace_back(variable->GetName(), variable->GetString());
    return config;
}

bool BistroBenchmark::AppendMeasuredPresetSettings(ConsoleModule& console, BistroBenchmarkData::PassId pass,
    ConsoleVariablePatch& patch)
{
    const auto fields = BistroBenchmarkData::LoadPassDetails(
        Engine::Core::GetExecutableDirectory() / "BenchmarkResults", pass);
    for (const auto& [key, value] : fields)
    {
        auto name = std::filesystem::u8path(key).wstring();
        MigrateBistroConfigKey(name);
        if (name.rfind(L"App.Benchmark.", 0) == 0 && name != FlightSeconds.GetName() &&
            name != WarmupSeconds.GetName() && name != PaintingHoldSeconds.GetName()) continue;
        if (const auto page = LocalShadowPageSettingsIndex(name)) RegisterLocalShadowPageSettings(*page);
        IConsoleVariable* variable = nullptr;
        if (console.TryFindConsoleVariable(name, variable) && !variable->HasFlag(EConsoleVariableFlags::ReadOnly) &&
            std::none_of(patch.begin(), patch.end(), [&](const auto& entry) {
                return _wcsicmp(entry.first.c_str(), name.c_str()) == 0;
            }))
            patch.emplace_back(variable->GetName(), value);
    }
    return !fields.empty();
}

ConsoleVariablePatch BistroBenchmark::SearchConfig(ConsoleModule& console)
{
    auto config = RenderConfig(console);
    config.erase(std::remove_if(config.begin(), config.end(), [](const auto& entry)
    {
        return std::find(Techniques.begin(), Techniques.end(), entry.first) != Techniques.end();
    }), config.end());
    return config;
}

void BistroBenchmark::WriteRequestedConfig(ConsoleModule& console)
{
    for (const auto& [name, value] : RenderConfig(console))
        if (name != L"Render.Shadows.Local.AtlasCount") _journal.Config(std::filesystem::path(name).u8string(), value);
    _configured = true;
}

ConsoleVariablePatch BistroBenchmark::LocalAdapters(ConsoleModule& console)
{
    ConsoleVariablePatch patch;
    for (const auto* variable : console.GetConsoleVariables())
    {
        const auto name = variable->GetName();
        constexpr std::wstring_view suffix = L".Adapter";
        if (!variable->HasFlag(EConsoleVariableFlags::ReadOnly) && name.size() > suffix.size() &&
            name.substr(name.size() - suffix.size()) == suffix)
            patch.emplace_back(name, "-1");
    }
    return patch;
}

void BistroBenchmark::Start(World& world, ConsoleModule& console, RenderModule& render, BistroRenderPipeline& pipeline,
    ::Window& window, Action action)
{
    uint16_t width, height;
    window.GetWindowSize(width, height);
    if (IsIconic(window.GetWindowHandle()) || _launch.Output != BistroPlacement::Size{width, height})
        throw std::runtime_error("Requested benchmark output size is unavailable");
    std::vector<int> adapters;
    auto& submissions = pipeline.BenchmarkSubmissions();
    if (action == Action::MultiGPU)
        for (int index : submissions.BenchmarkAdapterIndices(true))
            if (submissions.SelectAdapter(index)) adapters.push_back(index);
    _multiGPU = !adapters.empty();
    if (std::find(_doors.begin(), _doors.end(), InvalidEntity) != _doors.end())
        throw std::runtime_error("Both Bistro entrance door leaves are required");
    _started = Clock::now();
    if (action == Action::PlacementRun)
    {
        // The selection was captured in the settings scene. Startup-only values
        // are already locked and remain part of the reported configuration.
        ConsoleVariablePatch changed;
        for (const auto& [name, value] : _launch.Settings)
        {
            const auto& variable = console.FindConsoleVariable(name);
            if (variable.GetString() != value && !variable.HasFlag(EConsoleVariableFlags::ReadOnly))
                changed.emplace_back(name, value);
        }
        if (_memoryCheck)
            if (const auto reason = _memoryCheck(changed); !reason.empty())
            {
                AbortLaunch(reason, Outcome::Failed, "memory budget");
                return;
            }
        Apply(console, changed);
    }
    _search = action == Action::Automatic || action == Action::Search || action == Action::Exhaustive;
    using BistroBenchmarkData::RunMode;
    _runMode = action == Action::PlacementRun ? RunMode::Manual : _search ? RunMode::Async :
        _multiGPU ? RunMode::MultiGPU : RunMode::SingleGPU;
    _stage = action == Action::Exhaustive ? Stage::Exhaustive : _search ? Stage::Baseline : Stage::Placement;
    _sweepBest = {};
    _sweepBestMask = 0;
    _message.clear();
    _configured = _frameConfigPending = false;
    _effective.clear();
    _pendingAdapters.clear();
    _scheduleEvidence.clear();
    _frames.clear();
    _activity = {};
    _seen = {};
    _scores = {};
    _ratings = {};
    _reference = {};
    _activityProbes = {};
    _checkpoints.clear();
    _round = 0;
    _coveredGroups = 0;
    _usedExpansions = {};
    _roundProbe = nullptr;
    _roundNeedsControl = false;
    _observedMeanNoise = 0;
    _meanThreshold = .01;
    _p95Threshold = .02;
    _probeScale = 1;
    _pending.clear();
    _previous.clear();
    _initialScene = {};
    _windowPhysics = {};
    _extraPhysics = {};
    _legOpen = false;
    _trialPending = false;
    _userMask = CurrentMask(console);
    _mask = _search ? 0 : _userMask;
    _asyncSearchBudget = AsyncSearchBudgetSeconds.GetValue();
    _warmup = WarmupSeconds.GetValue();
    _paintingHold = PaintingHoldSeconds.GetValue();
    SetFlightDuration(FlightSeconds.GetValue());
    SetWindows();

    OpenResult(_stage == Stage::Exhaustive ? "Exhaustive" : _stage != Stage::Placement ? "" :
        action == Action::PlacementRun ? "Manual" : _multiGPU ? "MultiGPU" : "SingleGPU",
        action == Action::Exhaustive ? "exhaustive_search" : action == Action::Automatic ? "automatic_search" :
        _search ? "manual_search" : action == Action::PlacementRun ? "manual_placement" :
        _multiGPU ? "multi_gpu_profiles" : "single_gpu_profiles");
    _asyncTrialId = 0;
    _journal.Config("PrimaryAdapter", submissions.AdapterLabel(0));
    RecordIntegratedAdapters(_journal, submissions);
    if (action == Action::MultiGPU)
    {
        _journal.Config("AllowUpscalers", _launch.AllowUpscalers ? "true" : "false");
        for (int index : submissions.BenchmarkAdapterIndices(true))
        {
            const bool eligible = std::find(adapters.begin(), adapters.end(), index) != adapters.end();
            _journal.Config(eligible ? "EligiblePeer" : "UnavailablePeer", submissions.AdapterLabel(index + 1));
        }
    }
    for (const auto& [name, value] : RenderConfig(console))
        _journal.Config("Before." + std::filesystem::path(name).u8string(), value);
    for (const auto& [name, value] : EffectiveConfig(render))
        _journal.Config("Before." + name, value);
    if (TimedSearch()) Report("BudgetSeconds", _asyncSearchBudget);
    _journal.Config("RouteVersion", "1");
    _journal.Config("RouteSeconds", RunJournal::Number(Duration()));
    _journal.Config("WarmupSeconds", RunJournal::Number(_warmup));
    _journal.Config("PaintingHoldSeconds", RunJournal::Number(_paintingHold));
    for (size_t i = 0; i < Techniques.size(); ++i)
        _journal.Config("MaskBit" + std::to_string(i), std::filesystem::path(Techniques[i]).u8string());

    auto& ecs = world.GetECS();
    _camera = world.ActiveCamera;
    const auto& camera = ecs.Get<TransformComponent>(_camera);
    _previousPose = {camera.Location, camera.Rotation};
    _hadInfluence = ecs.Has<BistroInteractionSource>(_camera);
    if (_hadInfluence) _previousInfluence = ecs.Get<BistroInteractionSource>(_camera);
    else ecs.Add<BistroInteractionSource>(_camera);
    _active = true;
    _inspectorWasVisible = BistroRender::SceneTextureInspector::Visible();
    BistroRender::SceneTextureInspector::SetVisible(false);
    if (_stage == Stage::Placement)
    {
        StartPlacement(world, console, render, pipeline, adapters, action == Action::PlacementRun);
        return;
    }
    if (_search)
    {
        auto patch = EnabledPlacement(0);
        patch.insert(patch.end(), {{L"Render.FrameGeneration.Provider", "0"}, {L"Render.Sky.SunCycle.Enabled", "false"}});
        const auto local = LocalAdapters(console);
        patch.insert(patch.end(), local.begin(), local.end());
        if (_memoryCheck)
            if (const auto reason = _memoryCheck(patch); !reason.empty())
            {
                _journal.Decision(_round, 0, "baseline skipped: GPU memory", reason);
                Finish(world, console, pipeline, reason.c_str(), {}, 0, Outcome::Failed);
                return;
            }
        if (const auto result = console.ApplyPatch(patch, &_previous); !result.Error.empty())
            throw std::runtime_error(result.Error);
        _searchConfig = SearchConfig(console);
        WriteRequestedConfig(console);
        if (TimedSearch() && Remaining() < _warmup + Duration() + FinishReserve)
        {
            Finish(world, console, pipeline, "baseline does not fit", 0, 0, Outcome::Failed);
            return;
        }
        _initialScene = CaptureScene(world, pipeline);
        if (_stage == Stage::Baseline) _checkpoints.push_back({-_warmup, _initialScene});
    }
    BeginLeg(world, pipeline, {0, Duration(), 0});
}

void BistroBenchmark::OpenResult(const std::filesystem::path& directory, const char* mode)
{
    const auto root = Engine::Core::GetExecutableDirectory() / "BenchmarkResults";
    std::filesystem::create_directories(root / directory);
    const auto started = std::chrono::system_clock::now();
    const auto stamp = started.time_since_epoch().count();
    const auto id = std::to_string(stamp) + "-" + std::to_string(GetCurrentProcessId()) + "-" + std::to_string(++_runId);
    _path = root / directory / ("bistro-" + id + ".ini");
    _journal = {};
    _store.Open(root, id, _path);
    _journal.Config("RunId", id);
    _journal.Config("MeasurementVersion", BistroBenchmarkData::MeasurementVersion);
    const auto time = std::chrono::system_clock::to_time_t(started);
    std::tm local{};
    char date[11];
    if (localtime_s(&local, &time) == 0 && std::strftime(date, sizeof(date), "%d-%m-%Y", &local))
        _journal.Config("RunDate", date);
    _journal.Config("MapId", _launch.Level->Id);
    _journal.Config("RouteId", _launch.Level->Route);
    _journal.Config("RequestedOutput", std::to_string(_launch.Output.first) + "x" + std::to_string(_launch.Output.second));
#if defined(_DEBUG) || defined(DEBUG)
    _journal.Config("Build", "Debug");
#else
    _journal.Config("Build", "Release");
#endif
    _journal.Config("Mode", mode);
}

void BistroBenchmark::BeginLeg(World& world, BistroRenderPipeline& pipeline, Window window, bool nextTrial)
{
    if (nextTrial && _runMode == BistroBenchmarkData::RunMode::Async)
    {
        ++_asyncTrialId;
        _asyncWindows = 0;
        const bool common = _stage >= Stage::Control && _stage <= Stage::Neighbors;
        _asyncExpectedWindows = common ? _windows.size() : 1;
        _journal.TrialField(_asyncTrialId, "Purpose", StageName());
        _journal.TrialField(_asyncTrialId, "Mask", std::to_string(_mask));
        _journal.TrialField(_asyncTrialId, "Scope", common ? "common windows" :
            window.Role == WindowRole::FullRoute ? "full route" : "boundary window");
    }
    ++_legNumber;
    _window = window;
    _preroll = std::max(0., window.Begin - 1.);
    _elapsed = 0;
    _routeTime = _preroll;
    _legDone = false;
    _legOpen = true;
    _store.SetMeasuring(true);
    _legConfigured = false;
    _placementInitialProbesReady = false;
    _placementPreparationFence = {};
    _legGroups = 0;
    _frames.clear();
    auto& ecs = world.GetECS();
    ecs.Get<CameraComponent>(_camera).InvalidateHistory();
    ecs.Get<BistroInteractionSource>(_camera) = {};
    if (_search || _stage == Stage::Placement)
    {
        if (_stage == Stage::Placement)
        {
            if (PerformanceSearch() && _densityPrepared) RestorePerformanceWindow();
            else _replayScene();
            pipeline.RetireLocalShadows();
        }
        else if (_stage == Stage::FinalControl || _stage == Stage::Final || _stage == Stage::Exhaustive) _initialScene();
        else if (_stage != Stage::Baseline)
        {
            const auto& restore = _roundProbe ? _roundProbe->Restore : _windowPhysics[_windowIndex];
            restore();
        }
        ecs.ForEach<ParticleEmitterComponent>([](Entity, ParticleEmitterComponent& emitter)
        {
            const auto burst = emitter.GetBurstTotal();
            emitter.Reset();
            for (auto remaining = burst; remaining;)
            {
                const auto count = UINT(std::min<uint64_t>(remaining, 1048576));
                emitter.Emit(count);
                remaining -= count;
            }
        });
        ecs.ForEach<FluidRenderComponent>([](Entity, FluidRenderComponent& fluid) { fluid.Reset(); });
        pipeline.ResetBenchmarkClouds();
    }
    _legStarted = Clock::now();
    _lastPresent.reset();
}

void BistroBenchmark::SetPerformanceDensity(World& world, BistroRenderPipeline& pipeline, BistroPlacement::Level density)
{
    const auto target = density == BistroPlacement::Off
        ? BistroPlacement::CpuDensity{_originalPeople, _originalFoxes, _originalPhysics}
        : BistroPlacement::Densities[density - BistroPlacement::Low];
    _characters->SetPopulation(world, target.People, target.Foxes, *_replayJobs);
    auto& physics = *BenchmarkEngine::GetLocator().GetModule<PhysicsModule>();
    auto& ecs = world.GetECS();
    _dynamicProps = 0;
    for (const auto& prop : _replayProps)
    {
        const auto category = static_cast<BistroPropCategory>(prop.Category);
        const bool dynamic = density == BistroPlacement::Off ? prop.InitiallyDynamic : BistroPropDynamic(category, target.Physics);
        _dynamicProps += dynamic;
        auto& body = ecs.Get<RigidBodyComponent>(prop.Id);
        const auto motion = dynamic ? PhysicsMotionType::Dynamic : PhysicsMotionType::Static;
        if (body.MotionType == motion) continue;
        physics.SetBodyDynamic(world, body.Body, dynamic, prop.Authored);
        body.MotionType = motion;
        body._hasPhysicsRotation = false;
        auto& transform = ecs.Get<TransformComponent>(prop.Id);
        transform.Location = prop.Authored;
        transform.Rotation = Vector3::Zero;
        transform.DirtyFlag = true;
        ecs.Get<StaticMeshRenderComponent>(prop.Id).ReflectionDynamic = dynamic;
        if (dynamic)
        {
            pipeline.BenchmarkWaves().Register(prop.Id);
            physics.AddBodyVelocityImpulse(world, body.Body, Vector3::Zero, BistroWaves::MaxSpeed);
        }
        else pipeline.BenchmarkWaves().Unregister(prop.Id);
    }
    BistroPhysics::EffectiveQuality = target.Physics;
}

void BistroBenchmark::PreparePerformanceCheckpoints(World& world, BistroRenderPipeline& pipeline)
{
    std::tie(_originalPeople, _originalFoxes) = _characters->Population();
    _originalPhysics = BistroPhysics::EffectiveQuality;
    _journal.Config("Before.CPU.People", std::to_string(_originalPeople));
    _journal.Config("Before.CPU.Foxes", std::to_string(_originalFoxes));
    _journal.Config("Before.CPU.PhysicsCategory", std::to_string(_originalPhysics));
    _densityPrepared = true;
    std::array<size_t, 8> order{};
    std::iota(order.begin(), order.end(), 0);
    std::stable_sort(order.begin(), order.end(), [this](size_t a, size_t b) {
        return _placementWindows[a].Range.Begin < _placementWindows[b].Range.Begin;
    });
    for (auto density : {BistroPlacement::Low, BistroPlacement::Medium, BistroPlacement::High, BistroPlacement::Epic})
    {
        SetPerformanceDensity(world, pipeline, BistroPlacement::Off);
        _replayScene();
        SetPerformanceDensity(world, pipeline, density);
        auto& replay = _densityReplay[density - BistroPlacement::Low];
        replay.Start = CaptureScene(world, pipeline);
        unsigned ticks = 0;
        constexpr float step = 1.f / 60.f;
        for (const size_t index : order)
        {
            // Full and windowed runs both advance the simulation during warmup.
            const double preroll = std::max(0., _placementWindows[index].Range.Begin - 1.);
            const auto targetTick = static_cast<unsigned>(std::floor(preroll * 60.));
            while (ticks < targetTick)
            {
                AnimateDoor(world.GetECS(), float(std::max(0., ticks * double(step) - _warmup)));
                ++ticks;
                _characters->Update(world, step, *_replayJobs);
                _characters->AdvanceReplayAnimation(world, step);
                _replayPhysics(step);
            }
            replay.Windows[index] = CaptureScene(world, pipeline);
        }
    }
    _densityReplay.back().Start();
}

void BistroBenchmark::RestorePerformanceWindow()
{
    const auto& replay = _densityReplay[_trial.Settings.Density - BistroPlacement::Low];
    if (_trial.Full) replay.Start();
    else replay.Windows.at(_placementWindowIndex)();
}

void BistroBenchmark::CaptureWindows(World& world, BistroRenderPipeline& pipeline, const Windows& windows, PhysicsStates& snapshots)
{
    for (size_t i = 0; i < windows.size(); ++i)
        if (!snapshots[i] && _routeTime >= windows[i].Begin - 1 - _warmup)
            snapshots[i] = _routeTime == 0 ? _initialScene : CaptureScene(world, pipeline);
}

std::function<void()> BistroBenchmark::CaptureScene(World& world, BistroRenderPipeline& pipeline)
{
    return [physics = pipeline.CaptureBenchmarkPhysics(world), characters = _characters->CaptureReplayState(world)]
    {
        physics();
        characters();
    };
}

void BistroBenchmark::CaptureCheckpoint(World& world, BistroRenderPipeline& pipeline)
{
    const double time = _elapsed - _warmup;
    // Once all six activity windows have their replay snapshot, no later checkpoint can be used.
    if (std::all_of(_activityProbes.begin(), _activityProbes.end(), [](const auto& probe) { return bool(probe.Restore); }) ||
        time - _checkpoints.back().Time < .5) return;
    _checkpoints.push_back({time, CaptureScene(world, pipeline)});
    while (_checkpoints.size() > 1 && _checkpoints[1].Time <= time - _warmup - 3.)
        _checkpoints.pop_front();
}

void BistroBenchmark::CaptureActivity(unsigned groups)
{
    for (size_t group = 0; group < Techniques.size(); ++group)
    {
        auto& probe = _activityProbes[group];
        if (!(groups & (1u << group)) || probe.Restore) continue;
        const auto begin = std::min(_routeTime, double(Duration()) - 1.5);
        const double entry = std::max(0., begin - 1.) - _warmup;
        const auto checkpoint = std::find_if(_checkpoints.rbegin(), _checkpoints.rend(),
            [entry](const auto& sample) { return sample.Time <= entry; });
        if (checkpoint == _checkpoints.rend()) continue;
        probe = {{begin, begin + 1.5, 0, entry - checkpoint->Time, WindowRole::Supplemental}, {}, 0, Phase(begin), checkpoint->Restore};
    }
}

BistroBenchmark::Stats BistroBenchmark::WriteLeg(const char* status, const BistroRenderPipeline& pipeline,
    const BistroBenchmarkData::TrialWindow* window, bool cacheWindow)
{
    if (!_legOpen) return {};
    _legOpen = false;
    _store.SetMeasuring(false);
    const auto saveStarted = Clock::now();

    const bool placement = _stage == Stage::Placement;
    if (_frameConfigPending)
    {
        if (placement)
            for (const auto& [name, value] : _trialConfig) TrialField(name, value);
        else
        {
            for (const auto& [name, value] : _effective) _journal.Config(name, value);
            for (const auto& [name, value] : _pendingAdapters) _journal.Config(name, value);
        }
        _frameConfigPending = false;
    }
    if (placement)
    {
        if (_trialReconstructionFailed) TrialField("ReconstructionApplied", "Display transform fallback");
        if (!_trialFallback.empty())
        {
            TrialField("ReconstructionFallback", _trialFallback);
            _trialFallback.clear();
        }
        if (_preparationSeconds)
        {
            TrialField("PreparationAndWarmupSeconds", RunJournal::Number(*_preparationSeconds));
            _preparationSeconds.reset();
        }
    }

    BistroBenchmarkData::PassSummary pass;
    pass.Round = _stage == Stage::Elimination || _stage == Stage::Tiebreak ? _round : 0;
    pass.Mask = _mask;
    pass.Mode = _runMode;
    pass.Stage = StageName();
    pass.Status = status;
    pass.Section = _window.Role == WindowRole::FullRoute && _window.Begin == 0 && _window.End == Duration() ?
        "Full route" : SectionName(Section(_window.Begin));
    pass.Role = _window.Role;
    pass.Begin = _window.Begin;
    pass.End = std::clamp(_preroll + _elapsed - LegWarmup(), _window.Begin, _window.End);
    pass.Elapsed = _elapsed;
    pass.Present = BistroBenchmarkData::MeasurePresent(_frames);
    pass.Cpu = BistroBenchmarkData::Measure(_frames, pass.Begin, pass.End);
    const double warmup = std::clamp(_elapsed, 0., LegWarmup());
    BistroBenchmarkData::TrialWindow asyncWindow{};
    if (!window && _asyncTrialId)
    {
        asyncWindow = {_asyncTrialId, _asyncWindows, _window.Role, _window.Begin, _window.End, _window.Weight,
            0., warmup, pass.End - pass.Begin, 0, pass.Section};
        window = &asyncWindow;
        asyncWindow.TrialStatus = pass.Status != "completed" ? pass.Status :
            _asyncWindows + 1 == _asyncExpectedWindows ? "measured" : "in progress";
    }
    if (placement && window)
    {
        pass.Fields = PlacementObservations(pipeline, _legMeasurements, _legMeasurements.Activity);
        pass.Fields.push_back({"PreparationSeconds", RunJournal::Number(window->Preparation)});
        pass.Fields.push_back({"WarmupSeconds", RunJournal::Number(window->Warmup)});
        pass.Fields.push_back({"RouteSeconds", RunJournal::Number(window->Route)});
        pass.Fields.push_back({"Source", _trial.Source});
        pass.Fields.push_back({"ReplayScene", _trial.Full ? "placement full" : "placement window " + std::to_string(_window.Id)});
        if (!_trialConfig.empty())
        {
            pass.Fields.push_back({"EffectivePostDevice", _trialResult.PostDevice});
            pass.Fields.push_back({"EffectivePresentDevice", _trialResult.PresentDevice});
        }
        for (const auto& [name, value] : _trialRequested)
            pass.Fields.push_back({std::filesystem::path(name).u8string(), value});
        for (const auto& [name, value] : _trialConfig) pass.Fields.push_back({name, value});
    }
    else
    {
        pass.Fields.push_back({"WarmupSeconds", RunJournal::Number(warmup)});
        pass.Fields.push_back({"RouteSeconds", RunJournal::Number(pass.End - pass.Begin)});
        if (_stage == Stage::FinalControl || _stage == Stage::Final || _stage == Stage::Exhaustive)
            pass.Fields.push_back({"ReplayScene", "async full"});
        else if (window && !_roundProbe && _window.Role == WindowRole::Primary)
            pass.Fields.push_back({"ReplayScene", "async window " + std::to_string(_window.Id)});
        for (const auto& [name, value] : _searchConfig)
            pass.Fields.push_back({std::filesystem::path(name).u8string(), value});
        for (const auto& [name, value] : _effective) pass.Fields.push_back({name, value});
        for (const auto& [name, value] : _pendingAdapters) pass.Fields.push_back({name, value});
    }

    if (pass.Present.Count && pass.Present.Mean > 0)
        Log::Info("BistroBenchmark", "Before SQLite publication: ", pass.Status, " / ", pass.Stage,
            "; frames=", pass.Present.Count, "; FPS=", 1000 / pass.Present.Mean, "; P95 ms=", pass.Present.P95);
    const auto cache = cacheWindow ? std::optional{PackPlacementWindow()} : std::nullopt;
    PassId id;
    try
    {
        id = _store.Publish(_journal, pass, _frames, SectionName, window, _measurementConditions,
            _measurementRequest, cache ? &*cache : nullptr, saveStarted);
    }
    catch (const std::exception& error)
    {
        if (window == &asyncWindow)
        {
            _journal.TrialField(_asyncTrialId, "Status", "window publication failed");
            _journal.TrialField(_asyncTrialId, "PublicationError", error.what());
        }
        throw;
    }
    if (window == &asyncWindow) ++_asyncWindows;
    Log::Info("BistroBenchmark", "SQLite pass ", id, " published; cumulative save ms=", _store.SaveSeconds() * 1000);
    if (placement) _trialLastPass = id;
    return pass.Present;
}

void BistroBenchmark::SetProbeActivity(Probe& probe)
{
    for (const auto& frame : _frames)
        if (probe.Range.Begin <= frame.RouteSeconds && frame.RouteSeconds < probe.Range.End)
            probe.Groups |= frame.Groups;
}

void BistroBenchmark::PrepareEliminationWindows()
{
    for (size_t phase = 0; phase < _windows.size(); ++phase)
    {
        auto& primary = _primaryProbes[phase];
        auto& extra = _extraProbes[phase];
        primary = {_windows[phase], {}, 0, phase, _windowPhysics[phase]};
        extra = {_extraWindows[phase], {}, 0, phase, _extraPhysics[phase]};
        SetProbeActivity(primary);
        SetProbeActivity(extra);
    }
    for (auto& probe : _activityProbes)
        if (probe.Restore) SetProbeActivity(probe);
    _checkpoints.clear();
}

double BistroBenchmark::Score(const Rating& rating) const
{
    double gain = 0, weight = 0;
    for (size_t phase = 0; phase < _windows.size(); ++phase)
    {
        assert(rating.Samples[phase] > 0);
        gain += _windows[phase].Weight * rating.Gain[phase] / rating.Samples[phase];
        weight += _windows[phase].Weight;
    }
    return gain / weight;
}

void BistroBenchmark::Rank(std::vector<unsigned>& masks) const
{
    std::sort(masks.begin(), masks.end(), [&](unsigned a, unsigned b)
    {
        if (_scores[a] != _scores[b]) return _scores[a] > _scores[b];
        return a < b;
    });
}

std::vector<unsigned> BistroBenchmark::Leaders() const
{
    std::vector<unsigned> masks;
    for (unsigned mask = 1; mask < Cases; ++mask)
        if (_scores[mask].value_or(0) > 0) masks.push_back(mask);
    Rank(masks);
    return masks;
}

void BistroBenchmark::AddPairs()
{
    unsigned combined = 0;
    const auto leaders = Leaders();
    for (size_t i = 0; i < std::min(size_t(3), leaders.size()); ++i) combined |= leaders[i];
    if (combined) _pending.push_back(combined);
    std::vector<std::pair<unsigned, double>> pairs;
    unsigned withoutGain = 0;
    double bestOverlap = -1;
    for (unsigned a = 1; a < Cases; a <<= 1)
        for (unsigned b = a << 1; b < Cases; b <<= 1)
        {
            if ((_activeGroups & (a | b)) != (a | b)) continue;
            double overlap = 0;
            for (size_t i = 0; i < _activity.size(); ++i)
                if ((_activity[i] & (a | b)) == (a | b))
                    overlap += _phaseEnds[i] - (i ? _phaseEnds[i - 1] : 0);
            pairs.emplace_back(a | b, overlap);
            if (_scores[a] && *_scores[a] <= 0 && _scores[b] && *_scores[b] <= 0 && overlap > bestOverlap)
            {
                withoutGain = a | b;
                bestOverlap = overlap;
            }
        }
    if (withoutGain) _pending.push_back(withoutGain);
    std::stable_sort(pairs.begin(), pairs.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
    unsigned added = 0;
    for (const auto& pair : pairs)
        if (std::find(_pending.begin(), _pending.end(), pair.first) == _pending.end())
        {
            _pending.push_back(pair.first);
            if (++added == 2) break;
        }
}

void BistroBenchmark::AddNeighbors()
{
    auto leaders = Leaders();
    if (leaders.size() > 2) leaders.resize(2);
    for (const auto mask : leaders)
        for (unsigned bit = 1; bit < Cases; bit <<= 1)
            if ((_activeGroups & bit) && (mask ^ bit) && !_seen[mask ^ bit] &&
                std::find(_pending.begin(), _pending.end(), mask ^ bit) == _pending.end())
            {
                _pending.push_back(mask ^ bit);
                break;
            }
}

double BistroBenchmark::NominalCost(const Windows& windows, size_t first) const
{
    double seconds = 0;
    for (size_t i = first; i < windows.size(); ++i)
        seconds += _warmup + windows[i].End - std::max(0., windows[i].Begin - 1.);
    return seconds;
}

double BistroBenchmark::ProbeCost(const Probe& probe) const
{
    const auto& w = probe.Range;
    return _warmup + w.AdditionalWarmup + w.End - std::max(0., w.Begin - 1.);
}

std::string BistroBenchmark::CheckAsyncPlacement(unsigned mask)
{
    if (!_memoryCheck) return {};
    auto reason = _memoryCheck(Placement(mask));
    if (reason.empty()) return reason;
    ++_asyncTrialId;
    _journal.TrialField(_asyncTrialId, "Purpose", StageName());
    _journal.TrialField(_asyncTrialId, "Mask", std::to_string(mask));
    _journal.TrialField(_asyncTrialId, "Status", "skipped: estimated GPU memory");
    _journal.TrialField(_asyncTrialId, "MemoryBudgetReason", reason);
    return reason;
}

void BistroBenchmark::NextProbe(World& world, ConsoleModule& console, BistroRenderPipeline& pipeline)
{
    for (;;)
    {
        while (!_pending.empty())
        {
            const unsigned mask = _pending.front();
            _pending.pop_front();
            if (_seen[mask]) continue;
            double cost = NominalCost(_windows);
            if (_stage == Stage::Neighbors) cost += 6 * ((Leaders().size() + 1) / 2);
            if (!Fits(cost))
            {
                _journal.Decision(_round, mask, "probe skipped: budget", StageName());
                for (auto queued : _pending)
                    if (!_seen[queued]) _journal.Decision(_round, queued, "probe skipped: budget", StageName());
                break;
            }
            _seen[mask] = true;
            if (const auto reason = CheckAsyncPlacement(mask); !reason.empty())
            {
                if (mask) continue;
                Finish(world, console, pipeline, reason.c_str(), {}, 0, Outcome::Failed);
                return;
            }
            _mask = mask;
            _windowIndex = 0;
            _measurements = {};
            _probeStarted = Clock::now();
            Apply(console, Placement(mask));
            BeginLeg(world, pipeline, _windows[0]);
            return;
        }
        _pending.clear();
        switch (_stage)
        {
        case Stage::Control:
            _stage = Stage::Repeat;
            _seen.reset(0);
            _pending.push_back(0);
            break;
        case Stage::Repeat:
            if (!_repeatComparable)
            {
                Finish(world, console, pipeline, "baseline windows not comparable", 0, 0, Outcome::Failed);
                return;
            }
            _stage = Stage::Singles;
            for (unsigned bit = 1; bit < Cases; bit <<= 1)
                if (_activeGroups & bit) _pending.push_back(bit);
            break;
        case Stage::Singles:
            _stage = Stage::Pairs;
            AddPairs();
            break;
        case Stage::Pairs:
            _stage = Stage::Neighbors;
            AddNeighbors();
            break;
        default:
            _ranked.clear();
            for (unsigned mask = 1; mask < Cases; ++mask)
                if (_scores[mask]) _ranked.push_back(mask);
            Rank(_ranked);
            _round = 1;
            CutRound(world, console, pipeline);
            return;
        }
    }
}

void BistroBenchmark::StartFinal(World& world, ConsoleModule& console, BistroRenderPipeline& pipeline)
{
    _roundProbe = nullptr;
    _roundNeedsControl = false;
    const bool gain = !_ranked.empty() && _scores[_ranked.front()].value_or(0) > 0;
    if (!gain || Remaining() < _finalReserve)
    {
        Finish(world, console, pipeline,
            gain ? "gain unconfirmed: no time for full control and finalist" : "no advantage in short comparisons", 0);
        return;
    }
    _stage = Stage::FinalControl;
    _mask = 0;
    if (const auto reason = CheckAsyncPlacement(_mask); !reason.empty())
    {
        Finish(world, console, pipeline, reason.c_str(), {}, 0, Outcome::Failed);
        return;
    }
    Apply(console, Placement(_mask));
    BeginLeg(world, pipeline, {0, Duration(), 0});
}

BistroBenchmark::Probe* BistroBenchmark::BoundaryProbe(unsigned missing)
{
    if (!missing)
    {
        for (size_t i = 0; i < _extraProbes.size(); ++i)
            if (!_usedExpansions[i] && _extraProbes[i].Restore) return &_extraProbes[i];
        return &_primaryProbes.back();
    }
    Probe* best = nullptr;
    size_t covered = 0;
    const auto consider = [&](auto& probes)
    {
        for (auto& probe : probes)
        {
            const auto overlap = std::bitset<Techniques.size()>(probe.Groups & missing).count();
            if (overlap > covered && probe.Restore)
            {
                best = &probe;
                covered = overlap;
            }
        }
    };
    consider(_extraProbes);
    consider(_activityProbes);
    return best;
}

void BistroBenchmark::StartRoundLeg(World& world, ConsoleModule& console, BistroRenderPipeline& pipeline)
{
    _roundNeedsControl = !Comparable(_roundProbe->Reference);
    _mask = _roundNeedsControl ? 0 : _roundMasks[_roundIndex];
    if (const auto reason = CheckAsyncPlacement(_mask); !reason.empty())
    {
        Finish(world, console, pipeline, reason.c_str(), {}, 0, Outcome::Failed);
        return;
    }
    _probeStarted = Clock::now();
    Apply(console, Placement(_mask));
    BeginLeg(world, pipeline, _roundProbe->Range);
}

bool BistroBenchmark::TryBoundaryCheck(World& world, ConsoleModule& console, BistroRenderPipeline& pipeline, unsigned missing)
{
    const auto passing = _ranked[_cut - 1];
    auto* probe = BoundaryProbe(missing);
    if (!probe || !Fits((Comparable(probe->Reference) ? 2 : 3) * ProbeCost(*probe) + 1))
    {
        _journal.Decision(_round, passing, "recheck", probe ? "skipped: budget" : "skipped: no comparable active window");
        return false;
    }
    _stage = Stage::Tiebreak;
    _roundProbe = probe;
    _roundMasks = {passing, _ranked[_cut]};
    _roundIndex = 0;
    _journal.Decision(_round, passing, "recheck", "scheduled");
    _journal.Decision(_round, passing, "recheck_activity_mask", std::to_string(probe->Groups));
    if (Comparable(probe->Reference))
        _journal.Decision(_round, 0, "matched_control_mean_ms", RunJournal::Number(probe->Reference.Mean));
    StartRoundLeg(world, console, pipeline);
    return true;
}

void BistroBenchmark::CutRound(World& world, ConsoleModule& console, BistroRenderPipeline& pipeline)
{
    for (const auto mask : _ranked)
        _journal.Decision(_round, mask, "ranked_gain", RunJournal::Number(*_scores[mask]));
    if (_ranked.size() < 2)
    {
        StartFinal(world, console, pipeline);
        return;
    }
    _cut = (_ranked.size() + 1) / 2;
    const auto passing = _ranked[_cut - 1];
    const auto dropping = _ranked[_cut];
    const double gap = *_scores[passing] - *_scores[dropping];
    const unsigned missing = (passing ^ dropping) & ~_coveredGroups;
    const bool close = gap <= _observedMeanNoise;
    _journal.Decision(_round, passing, "last_advancing", RunJournal::Number(*_scores[passing]));
    _journal.Decision(_round, dropping, "first_eliminated", RunJournal::Number(*_scores[dropping]));
    _journal.Decision(_round, passing, "boundary_gap", RunJournal::Number(gap));
    _journal.Decision(_round, passing, "uncovered_mask", std::to_string(missing));
    _journal.Decision(_round, passing, "boundary_reason",
        missing ? (close ? "noise and uncovered activity" : "uncovered activity") : (close ? "noise" : "clear"));
    if ((missing || close) && TryBoundaryCheck(world, console, pipeline, missing)) return;
    AdvanceRound(world, console, pipeline);
}

void BistroBenchmark::AdvanceRound(World& world, ConsoleModule& console, BistroRenderPipeline& pipeline)
{
    for (size_t i = 0; i < _ranked.size(); ++i)
        _journal.Decision(_round, _ranked[i], "decision", i < _cut ? "advance" : "eliminate");
    _ranked.resize(_cut);
    if (_ranked.size() < 2)
    {
        StartFinal(world, console, pipeline);
        return;
    }

    for (size_t i = 0; i < _extraProbes.size(); ++i)
    {
        auto& probe = _extraProbes[i];
        const auto legs = _ranked.size() + (Comparable(probe.Reference) ? 0 : 1);
        if (_usedExpansions[i] || !probe.Restore || !Fits(legs * ProbeCost(probe))) continue;
        _usedExpansions[i] = true;
        _roundProbe = &probe;
        _stage = Stage::Elimination;
        ++_round;
        _roundMasks = _ranked;
        _roundIndex = 0;
        if (Comparable(probe.Reference))
            _journal.Decision(_round, 0, "matched_control_mean_ms", RunJournal::Number(probe.Reference.Mean));
        for (auto mask : _ranked) _journal.Decision(_round, mask, "entered", RunJournal::Number(*_scores[mask]));
        StartRoundLeg(world, console, pipeline);
        return;
    }
    _journal.Decision(_round, _ranked.front(), "expansion", "skipped: budget or no comparable new window");
    StartFinal(world, console, pipeline);
}

void BistroBenchmark::CompleteRoundLeg(World& world, ConsoleModule& console, BistroRenderPipeline& pipeline, Stats stats)
{
    auto& probe = *_roundProbe;
    const double cost = ProbeCost(probe);
    _probeScale = std::max(_probeScale, SecondsSince(_probeStarted) / cost);
    const bool recheck = _stage == Stage::Tiebreak;
    const bool enoughData = Comparable(stats);
    if (_roundNeedsControl)
    {
        if (enoughData)
        {
            probe.Reference = stats;
            probe.Groups = _legGroups;
            _journal.Decision(_round, 0, "matched_control_mean_ms", RunJournal::Number(stats.Mean));
            _journal.Decision(_round, 0, "matched_control_activity_mask", std::to_string(probe.Groups));
            if (recheck)
            {
                const unsigned missing = (_roundMasks[0] ^ _roundMasks[1]) & ~_coveredGroups;
                if (missing && !(probe.Groups & missing))
                {
                    _journal.Decision(_round, 0, "recheck", "control did not show the distinguishing activity");
                    if (!TryBoundaryCheck(world, console, pipeline, missing)) AdvanceRound(world, console, pipeline);
                    return;
                }
            }
        }
    }
    else if (enoughData)
        _roundGains[_mask] = 1 - stats.Mean / probe.Reference.Mean;
    if (!_roundNeedsControl) ++_roundIndex;
    if (enoughData && _roundIndex < _roundMasks.size() && Fits((_roundMasks.size() - _roundIndex) * cost))
    {
        StartRoundLeg(world, console, pipeline);
        return;
    }

    if (!enoughData || _roundIndex < _roundMasks.size())
    {
        _journal.Decision(_round, _mask, recheck ? "recheck" : "expansion",
            enoughData ? "incomplete: budget; prior scores kept" : "incomplete: insufficient frames; prior scores kept");
        if (recheck) AdvanceRound(world, console, pipeline);
        else StartFinal(world, console, pipeline);
        return;
    }

    if (recheck)
    {
        const auto updated = [&](unsigned mask)
        {
            auto rating = _ratings[mask];
            rating.Add(probe.Phase, _roundGains[mask]);
            const auto score = Score(rating);
            _journal.Decision(_round, mask, "recheck_gain", RunJournal::Number(score));
            return score;
        };
        const auto passing = _roundMasks[0];
        const auto dropping = _roundMasks[1];
        const auto a = updated(passing);
        const auto b = updated(dropping);
        const bool tied = std::abs(b - a) <= _observedMeanNoise;
        const bool swap = tied ? dropping < passing : b > a;
        if (swap) std::swap(_ranked[_cut - 1], _ranked[_cut]);
        if (_cut == 1) _scores[_ranked.front()] = swap ? b : a;
        _journal.Decision(_round, _ranked[_cut - 1], "recheck",
            tied ? "advanced by mask order after tied recheck" : "advanced after paired recheck");
        AdvanceRound(world, console, pipeline);
        return;
    }

    for (auto mask : _roundMasks)
    {
        _ratings[mask].Add(probe.Phase, _roundGains[mask]);
        _scores[mask] = Score(_ratings[mask]);
    }
    _coveredGroups |= probe.Groups;
    Rank(_ranked);
    CutRound(world, console, pipeline);
}

void BistroBenchmark::CompleteLeg(World& world, ConsoleModule& console, RenderModule& render, BistroRenderPipeline& pipeline)
{
    if (_stage == Stage::Placement)
    {
        CompletePlacementLeg(world, console, pipeline);
        return;
    }
    if (!BistroBenchmarkData::CoversWindow(_frames, _window.Begin, _window.End))
    {
        Finish(world, console, pipeline, "incomplete: route coverage", {}, 0, Outcome::Failed);
        return;
    }
    const auto stats = BistroBenchmarkData::Measure(_frames, _window.Begin, _window.End);
    const auto placement = Placement(_mask);
    const bool placementChanged = std::any_of(placement.begin(), placement.end(), [&](const auto& entry)
    {
        return console.FindConsoleVariable(entry.first).GetBool() != (entry.second == "true");
    });
    if (placementChanged || EffectiveConfig(render) != _effective || SearchConfig(console) != _searchConfig)
    {
        Finish(world, console, pipeline, "render settings changed",
            TimedSearch() ? std::optional<unsigned>{0} : std::nullopt, 0, Outcome::Failed);
        return;
    }
    WriteLeg("completed", pipeline);
    if (_stage == Stage::Exhaustive)
    {
        if (_mask == 0) _baseline = stats;
        if (_mask == 0 || std::tie(stats.Mean, stats.P95) < std::tie(_sweepBest.Mean, _sweepBest.P95))
        {
            _sweepBest = stats;
            _sweepBestMask = _mask;
        }
        while (_mask + 1 < Cases)
        {
            ++_mask;
            if (!CheckAsyncPlacement(_mask).empty()) continue;
            Apply(console, Placement(_mask));
            BeginLeg(world, pipeline, {0, Duration(), 0});
            return;
        }
        const double gain = 1 - _sweepBest.Mean / _baseline.Mean;
        Report("BaselineMeanMs", _baseline.Mean);
        Report("BaselineP95Ms", _baseline.P95);
        Report("FastestMask", _sweepBestMask);
        Report("FastestMeanMs", _sweepBest.Mean);
        Report("FastestP95Ms", _sweepBest.P95);
        Report("MeanGain", gain);
        Finish(world, console, pipeline, "full sweep completed", _sweepBestMask, gain);
        return;
    }
    if (_stage == Stage::Baseline)
    {
        _baseline = stats;
        PrepareEliminationWindows();
        _finalReserve = 2 * SecondsSince(_started) + FinishReserve;
        _activeGroups = 0;
        for (size_t i = 0; i < _activity.size(); ++i)
        {
            _activeGroups |= _activity[i];
            Report("ActiveMask.Phase" + std::to_string(i), _activity[i]);
            Report("PhaseEndSeconds." + std::to_string(i), _phaseEnds[i]);
        }
        if (!Comparable(stats) || !_activeGroups)
        {
            Finish(world, console, pipeline, "no usable baseline or active groups", 0, 0, Comparable(stats) ? Outcome::Completed : Outcome::Failed);
            return;
        }
        if (!Fits(2 * NominalCost(_windows)))
        {
            Finish(world, console, pipeline, "gain unconfirmed: no time for short comparisons and full confirmation", 0);
            return;
        }
        _stage = Stage::Control;
        _repeatComparable = false;
        _pending.push_back(0);
        NextProbe(world, console, pipeline);
        return;
    }
    if (_stage == Stage::Elimination || _stage == Stage::Tiebreak)
    {
        CompleteRoundLeg(world, console, pipeline, stats);
        return;
    }
    if (_stage == Stage::FinalControl)
    {
        if (!Comparable(stats))
        {
            Finish(world, console, pipeline, "gain unconfirmed: full control data insufficient", 0, 0, Outcome::Failed);
            return;
        }
        Report("BaselineFirstMeanMs", _baseline.Mean);
        Report("BaselineFirstP95Ms", _baseline.P95);
        Report("BaselineRepeatMeanMs", stats.Mean);
        Report("BaselineRepeatP95Ms", stats.P95);
        const double meanNoise = std::abs(stats.Mean / _baseline.Mean - 1);
        const double p95Noise = std::abs(stats.P95 / _baseline.P95 - 1);
        Report("ObservedFullMeanNoise", meanNoise);
        Report("ObservedFullP95Noise", p95Noise);
        _meanThreshold = std::max(_meanThreshold, meanNoise);
        _p95Threshold = std::max(_p95Threshold, p95Noise);
        _baseline.Mean = (_baseline.Mean + stats.Mean) / 2;
        _baseline.P95 = (_baseline.P95 + stats.P95) / 2;
        if (Remaining() <= SecondsSince(_legStarted) + FinishReserve)
        {
            Finish(world, console, pipeline, "gain unconfirmed: no time for finalist after full control", 0);
            return;
        }
        _stage = Stage::Final;
        _mask = _ranked.front();
        if (const auto reason = CheckAsyncPlacement(_mask); !reason.empty())
        {
            Finish(world, console, pipeline, reason.c_str(), {}, 0, Outcome::Failed);
            return;
        }
        Apply(console, Placement(_mask));
        BeginLeg(world, pipeline, {0, Duration(), 0});
        return;
    }
    if (_stage == Stage::Final)
    {
        const double gain = 1 - stats.Mean / _baseline.Mean;
        const double p95Change = stats.P95 / _baseline.P95 - 1;
        Report("BaselineMeanMs", _baseline.Mean);
        Report("BaselineP95Ms", _baseline.P95);
        Report("FinalistMask", _mask);
        Report("FinalistMeanMs", stats.Mean);
        Report("FinalistP95Ms", stats.P95);
        Report("MeanGain", gain);
        Report("P95Change", p95Change);
        const bool win = Comparable(stats) && gain > _meanThreshold && p95Change <= _p95Threshold;
        Finish(world, console, pipeline, !Comparable(stats) ? "finalist data insufficient" :
            win ? "winner confirmed" : gain <= _meanThreshold ? "mean gain below threshold" : "p95 above tolerance",
            win ? _mask : 0, gain, Comparable(stats) ? Outcome::Completed : Outcome::Failed);
        return;
    }

    const auto& windows = _windows;
    if (_stage == Stage::Control) _coveredGroups |= _legGroups;
    _measurements[_windowIndex++] = stats;
    const double used = NominalCost(windows) - NominalCost(windows, _windowIndex);
    _probeScale = std::max(_probeScale, SecondsSince(_probeStarted) / used);
    if (_windowIndex < windows.size())
    {
        if (Fits(NominalCost(windows, _windowIndex))) BeginLeg(world, pipeline, windows[_windowIndex], false);
        else
        {
            _journal.TrialField(_asyncTrialId, "Status", "remaining windows skipped: budget");
            NextProbe(world, console, pipeline);
        }
        return;
    }
    if (_stage == Stage::Control)
    {
        _reference = _measurements;
        for (size_t i = 0; i < _primaryProbes.size(); ++i)
            _primaryProbes[i].Reference = _reference[i];
    }
    else if (_stage == Stage::Repeat)
    {
        _repeatComparable = true;
        for (size_t i = 0; i < windows.size(); ++i)
        {
            const auto& first = _reference[i];
            const auto& second = _measurements[i];
            if (!Comparable(first) || !Comparable(second))
            {
                _repeatComparable = false;
                break;
            }
            _observedMeanNoise = std::max(_observedMeanNoise, std::abs(second.Mean / first.Mean - 1));
        }
    }
    else
    {
        Rating rating;
        for (size_t i = 0; i < windows.size(); ++i)
        {
            if (!Comparable(_reference[i]) || !Comparable(_measurements[i]))
            {
                NextProbe(world, console, pipeline);
                return;
            }
            rating.Add(i, 1 - _measurements[i].Mean / _reference[i].Mean);
        }
        _ratings[_mask] = rating;
        _scores[_mask] = Score(rating);
        Report(std::string(StageName()) + ".RelativeMeanGain.Mask" + std::to_string(_mask), *_scores[_mask]);
    }
    NextProbe(world, console, pipeline);
}

void BistroBenchmark::RestoreSettings(ConsoleModule& console, std::optional<unsigned> selected)
{
    if (_previous.empty()) return;
    auto restore = _previous;
    if (selected)
        for (const auto& entry : EnabledPlacement(*selected))
            for (auto& saved : restore)
                if (saved.first == entry.first) saved.second = entry.second;
    Apply(console, restore);
}

void BistroBenchmark::Finish(World& world, ConsoleModule& console, BistroRenderPipeline& pipeline, const char* status,
    std::optional<unsigned> selected, double gain, Outcome outcome, const std::string& reason)
{
    const auto* initialStatus = status;
    std::string error;
    double presetSaveSeconds = 0;
    const auto savePreset = [&](const auto& path, const auto& patch)
    {
        const auto start = Clock::now();
        const auto result = console.SavePatchIni(path, patch);
        presetSaveSeconds += SecondsSince(start);
        return result;
    };
    try
    {
        if (_stage == Stage::Placement)
        {
            RecordTransferRetirement(Clock::now(), false);
            if (!_manualPlacement)
            {
                AccountPostOwnerTrial(Clock::now());
                SettlePlacementComparison(true);
                if (_qualityWarmingUp)
                    _journal.Config("PreliminaryWarmupSeconds", RunJournal::Number(SecondsSince(_started)));
                if (_phaseStarted != Clock::time_point{})
                {
                    if ((_placementStage || !_manualPlacement) &&
                        Clock::now() >= _placementDeadline && status == "placement budget exhausted")
                        AdvancePlacementPhase();
                    else
                    {
                        ClosePlacementPhase();
                        const auto prefix = PlacementPhasePrefix(_placementStage);
                        const auto budget = !_manualPlacement ? PlacementPhaseBudget() + _stageCarry :
                            _placementStage ? _remoteModeBudget : _stageBaseSeconds;
                        _journal.Config(prefix + ".RemainingSeconds", RunJournal::Number(std::max(0., budget - _stageSpent)));
                        _placementSearch.EndPhase(_journal, prefix);
                    }
                }
            }
            EndPlacementDiagnostics(pipeline);
            if (_legOpen)
            {
                const auto window = PlacementLegTiming(Clock::now());
                WriteLeg(status, pipeline, &window);
            }
            _store.SetMeasuring(false);
            if (_trialPending)
            {
                WritePlacementTrialReport(pipeline, status);
            }
            const bool failed = outcome == Outcome::Failed;
            if (!_manualPlacement && !failed)
            {
                for (auto preset : _placementSearch.Report(_journal, status))
                {
                    const auto path = _path.parent_path() /
                        (_path.stem().wstring() + (preset.Upscaled ? L"-upscaled.ini" : L"-native.ini"));
                    constexpr auto atlasCount = L"Render.Shadows.Local.AtlasCount";
                    const auto extraBegin = preset.Settings.size();
                    preset.Settings.emplace_back(atlasCount, console.FindConsoleVariable(atlasCount).GetString());
                    preset.Settings.emplace_back(L"Render.FrameGeneration.Provider", "0");
                    preset.Settings.emplace_back(L"Render.Sky.SunCycle.Enabled", "false");
                    preset.Settings.emplace_back(ManualPacketTimings.GetName(), "false");
                    const auto reportedSettings = preset.Settings.size();
                    if (!AppendMeasuredPresetSettings(console, preset.SourcePass, preset.Settings))
                    {
                        _journal.Config(preset.Prefix + "PresetError", "The confirmed pass configuration is unavailable");
                        continue;
                    }
                    const auto saved = savePreset(path, preset.Settings);
                    if (saved.Error.empty())
                    {
                        _journal.Config(preset.Prefix + "PresetFile", path.filename().u8string());
                        for (size_t i = extraBegin; i < reportedSettings; ++i)
                            _journal.Config(preset.Prefix + "Preset." + std::filesystem::path(preset.Settings[i].first).u8string(),
                                preset.Settings[i].second);
                    }
                    else _journal.Config(preset.Prefix + "PresetError", saved.Error);
                }
            }
            const auto* winner = _manualPlacement || failed ? nullptr : _placementSearch.Winner();
            const char* finalStatus = "no confirmed result";
            if (failed) finalStatus = std::string_view(status) == "device lost" || std::string_view(status) == "out of memory" ? status :
                _manualPlacement && std::string_view(status) != "error" ? "invalid measurement" : "error";
            else if (outcome == Outcome::Cancelled) finalStatus = "cancelled";
            else if (winner)
            {
                if (PerformanceSearch()) finalStatus = BistroPlacement::MeetsPerformance(winner->Fps, winner->P95)
                    ? "target reached" : "reserve: Performance target not reached";
                else if (winner->Fps >= BistroPlacement::TargetFps[_placementProfile]) finalStatus = "target reached";
                else if (winner->Fps >= BistroPlacement::Threshold[_placementProfile]) finalStatus = "confirmed within tolerance";
                else finalStatus = "reserve";
            }
            else if (_manualPlacement)
                finalStatus = outcome == Outcome::Completed && _trialResult.Valid && _trialCompletedPasses ?
                    "completed" : "invalid measurement";
            _journal.Config("FinalStatus", finalStatus);
            if (winner) _journal.Config("WinningTrial", std::to_string(winner->Id));
            if (!winner && outcome == Outcome::Completed && !_manualPlacement) outcome = Outcome::Failed;
        }
        else
        {
            if (!_configured) WriteRequestedConfig(console);
            WriteLeg(status, pipeline);
        }
        if (TimedSearch())
        {
            Report("MeanGainThreshold", _meanThreshold);
            Report("ObservedMeanNoise", _observedMeanNoise);
            Report("P95Tolerance", _p95Threshold);
        }
    }
    catch (const std::exception& failure) { error = failure.what(); }
    _active = false;
    _scheduleEvidence.clear();
    BistroRender::SceneTextureInspector::SetVisible(_inspectorWasVisible);
    pipeline.SetBenchmarkTime({});
    auto& ecs = world.GetECS();
    auto& camera = ecs.Get<TransformComponent>(_camera);
    camera.Location = _previousPose.Position;
    camera.Rotation = _previousPose.Forward;
    camera.DirtyFlag = true;
    ecs.Get<CameraComponent>(_camera).InvalidateHistory();
    if (_hadInfluence) ecs.Get<BistroInteractionSource>(_camera) = _previousInfluence;
    else ecs.Remove<BistroInteractionSource>(_camera);
    AnimateDoor(ecs, 0);
    if (_initialScene)
    {
        try
        {
            if (_densityPrepared)
            {
                SetPerformanceDensity(world, pipeline, BistroPlacement::Off);
                _densityPrepared = false;
                _densityReplay = {};
            }
            _initialScene();
        }
        catch (const std::exception& failure) { error = failure.what(); }
        _initialScene = {};
    }
    _windowPhysics = {};
    _extraPhysics = {};
    _primaryProbes = {};
    _extraProbes = {};
    _activityProbes = {};
    _checkpoints.clear();
    _roundProbe = nullptr;
    if (!error.empty())
    {
        selected.reset();
        status = "error";
    }
    bool appliedWinner = false;
    bool applicationFailed = false;
    const bool timed = TimedSearch();
    const bool exhaustive = _stage == Stage::Exhaustive;
    const bool shouldApply = error.empty() && outcome == Outcome::Completed && selected &&
        (exhaustive || (timed && *selected != 0));
    const auto keepOriginal = [&]
    {
        selected.reset();
        RestoreSettings(console, {});
    };
    if (shouldApply)
    {
        bool applicationStarted = false;
        try
        {
            _journal.Config("FinalStatus", "application pending");
            _store.Publish(_journal);
            if (timed && Remaining() <= 1)
                status = "deadline";
            else
            {
                applicationStarted = true;
                RestoreSettings(console, selected);
                if (timed && Remaining() <= 0)
                    status = "deadline";
                else if (exhaustive)
                {
                    const auto path = DefaultsPath();
                    const auto saved = savePreset(path, EnabledPlacement(*selected));
                    if (!saved.Error.empty()) throw std::runtime_error("Cannot save queue defaults: " + saved.Error);
                    status = "full sweep defaults saved";
                    appliedWinner = true;
                    Log::Info("BistroBenchmark", "Full sweep ", Cases, "/", Cases, "; mask=", *selected,
                        "; ", PlacementName(*selected), "; mean=", _sweepBest.Mean, " ms; p95=", _sweepBest.P95,
                        " ms; baseline mean=", _baseline.Mean, " ms; baseline p95=", _baseline.P95,
                        " ms; mean gain=", 100 * gain, "%; defaults: ", path.u8string());
                }
                else
                {
                    status = "winner applied";
                    appliedWinner = true;
                }
            }
        }
        catch (const std::exception& failure)
        {
            error = failure.what();
            applicationFailed = applicationStarted;
            status = applicationFailed ? "apply failed" : "error";
        }
    }
    if (!appliedWinner)
    {
        try { keepOriginal(); }
        catch (const std::exception& failure)
        {
            error += (error.empty() ? "" : " | ") + std::string(failure.what());
            applicationFailed = true;
            status = "apply failed";
        }
    }
    try
    {
        if (!error.empty()) _journal.Config(reason.empty() ? "FailureReason" : "CleanupFailure", error);
        if (presetSaveSeconds > 0) Report("PresetSaveSeconds", presetSaveSeconds);
        if (appliedWinner) _journal.Config("FinalMask", std::to_string(*selected));
        else if (timed && error.empty() && outcome == Outcome::Completed)
            _journal.Config("FinalMask", std::to_string(CurrentMask(console)));
        _journal.Config("StopReason", reason.empty() ? status : initialStatus);
        if (!reason.empty()) _journal.Config("FinalStatus", initialStatus);
        else if (applicationFailed) _journal.Config("FinalStatus", "apply failed");
        else if (!error.empty()) _journal.Config("FinalStatus", "error");
        else if (_stage != Stage::Placement)
            _journal.Config("FinalStatus", outcome == Outcome::Failed ? "error" :
                outcome == Outcome::Cancelled ? "cancelled" : "completed");
        _store.Finish(_journal, _started);
    }
    catch (const std::exception& failure)
    {
        error += (error.empty() ? "" : " | ") + std::string(failure.what());
        if (appliedWinner && timed)
        {
            try { keepOriginal(); }
            catch (const std::exception& restore) { error += " | " + std::string(restore.what()); }
        }
    }
    _store.Close();

    _outcome = error.empty() ? outcome : Outcome::Failed;
    _message = status;
    if (appliedWinner && selected)
    {
        char measured[64]{};
        std::snprintf(measured, sizeof(measured), " | %.1fs | %.1f%% lower mean", SecondsSince(_started), 100 * gain);
        _message = PlacementName(*selected) + " (" + status + ")" + measured;
    }
    else if (timed && error.empty() && outcome == Outcome::Completed)
        _message = std::string("Original queues kept (") + status + ")";
    if (!error.empty())
    {
        _message = reason.empty() ? error : reason + " | Cleanup: " + error;
        Log::Error("BistroBenchmark", _message);
    }
    else if (!reason.empty())
    {
        _message = reason;
        Log::Error("BistroBenchmark", initialStatus, ": ", reason);
    }
    else Log::Info("BistroBenchmark", _message, "; SQLite save ms=", _store.SaveSeconds() * 1000);
}

void BistroBenchmark::Fail(World& world, ConsoleModule& console, BistroRenderPipeline& pipeline, std::string error)
{
    try
    {
        if (_active) Stop(world, console, pipeline, "error", error);
        else AbortLaunch(std::move(error), Outcome::Failed);
        return;
    }
    catch (const std::exception& cleanup)
    {
        error += " | ";
        error += cleanup.what();
    }
    _outcome = Outcome::Failed;
    _message = std::move(error);
    Log::Error("BistroBenchmark", _message);
}
