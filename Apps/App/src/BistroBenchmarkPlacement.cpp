#include "BistroBenchmark.h"
#include "BistroCharacters.h"
#include "BistroParticleBudget.h"
#include "BistroPlacementMetrics.h"
#include "Components/FluidRenderComponent.h"
#include "Engine.Core/Logging/Logger.h"
#include "Engine.RendererDX12/GDX12AmbientOcclusion.h"
#include "Techniques/CloudPictureTexture.h"
#include <iomanip>
#include <numeric>
#include <sstream>

void BistroBenchmark::StartPlacement(World& world, ConsoleModule& console, const RenderModule& render,
    BistroRenderPipeline& pipeline, const std::vector<int>& adapters, bool manual)
{
    _manualPlacement = manual;
    _manualGpuTimings = manual && ManualPacketTimings.GetValue();
    _placementPhase = SearchPhase::LocalNative;
    _placementStages = {-1};
    if (_multiGPU) _placementStages.insert(_placementStages.end(), adapters.begin(), adapters.end());
    _placementStage = 0;
    _stageCarry = _stageSpent = _phaseComparisonSeconds = 0;
    _remoteBudget = _remoteModeBudget = 0;
    _localNativeSpent = 0;
    _livePlacement.reset();
    _releasedComparisonSeconds = _extraPlacementSpent = 0;
    _phaseStarted = _phaseExtraStart = _trialExtraStart = {};
    _calibrating = !manual && _placementProfile == BistroPlacement::Quality;
    _placementSeenOnRoute = {};
    _transferRetirementStarted.reset();
    _reportedMeasuredPeers.clear();
    _placementSearch = BistroPlacement::Search(_placementProfile, _launch.Level->Techniques);
    _placementSetupReserve = 2;
    _primaryPostReserveSeconds = 0;
    _comparisonBudgets.clear();
    _imageOwnerActive = false;
    _comparisonDeadline = {};
    _trial = {};
    _placementWaitsOpen = false;
    if (!manual)
    {
        _journal.Config("Profile", BistroPlacement::ProfileName[_placementProfile]);
        Report("TargetFps", BistroPlacement::TargetFps[_placementProfile]);
        _journal.Config("MinimumFps", RunJournal::Number(BistroPlacement::Threshold[_placementProfile]));
    }
    _initialScene = CaptureScene(world, pipeline);
    ConsoleVariablePatch patch{{L"Render.Sky.SunCycle.Enabled", "false"}};
    if (!manual)
    {
        patch.emplace_back(L"Render.FrameGeneration.Provider", "0");
        if (world.GetECS().GetPool<RigidBodyComponent>().Size() != _startupBodies)
            throw std::runtime_error("Cannot replay the Bistro startup scene after changing its physics bodies");
        std::set<std::wstring> shadowNames;
        world.GetECS().ForEach<NameComponent, LightComponent>([&](Entity, const NameComponent& name, const LightComponent& light)
        {
            if (!light.Enabled || !light.CastShadows || light.Type == LightType::Directional) return;
            const auto decoded = std::filesystem::u8path(name.value).wstring();
            shadowNames.insert(decoded);
        });
        bool fixedWaterSubsteps = true;
        world.GetECS().ForEach<FluidRenderComponent>([&](Entity, const FluidRenderComponent& fluid)
        {
            fixedWaterSubsteps &= fluid.GetSettings().MaxSubsteps != 0;
        });
        auto& submissions = pipeline.BenchmarkSubmissions();
        std::map<int, int> preferredProviders;
        const auto vendorProvider = [&](BistroRender::Id id)
        {
            using Provider = GDX12UpscalerProvider;
            switch (submissions.AdapterVendor(id))
            {
            case 0x10de: return int(Provider::DLSS);
            case 0x1002: return int(Provider::FSR);
            case 0x8086: return int(Provider::XeSS);
            default: return int(Provider::Native);
            }
        };
        if (_launch.AllowUpscalers)
        {
            preferredProviders.emplace(-1, vendorProvider(0));
            for (const int index : _placementStages)
                if (index >= 0) preferredProviders.emplace(index, vendorProvider(index + 1));
            for (const auto& [owner, provider] : preferredProviders)
            {
                _comparisonBudgets.try_emplace(owner);
                const auto prefix = "ReconstructionOwner." + std::to_string(owner) + ".";
                _journal.Config(prefix + "Device", submissions.AdapterLabel(owner < 0 ? 0 : owner + 1));
                _journal.Config(prefix + "PreferredProvider", std::to_string(provider));
            }
        }
        BistroPlacement::PlacementSupport support;
        support.CanSampleCloudPicture = !BistroRender::CloudPictureTexture::UnsupportedReason(submissions.Device(0), false);
        std::map<int, BistroRender::Id> devices;
        for (const int adapter : _placementStages)
        {
            const auto id = submissions.SelectAdapter(adapter);
            if (adapter >= 0 && !id) continue;
            devices.emplace(adapter, id);
            auto& device = submissions.Device(id);
            const auto reasons = BistroPlacement::QueryUnsupportedTechniques(device);
            support.Unsupported.emplace(adapter, reasons);
            for (size_t i = 0; i < reasons.size(); ++i)
                if (reasons[i])
                    _journal.Config("Unsupported." + submissions.AdapterLabel(id) + "." + BistroPlacement::Techniques[i].Pass, reasons[i]);
            if (adapter >= 0 && !render.HasSceneReplica(device))
            {
                support.MissingSceneReplica.insert(adapter);
                _journal.Config("PlacementPrerequisite." + submissions.AdapterLabel(id), "scene replica unavailable for probes, shadows and transparency");
            }
        }
        for (const auto& [first, firstId] : devices)
            for (const auto& [second, secondId] : devices)
            {
                if (first == second) continue;
                const auto key = "SharedBuffer." + submissions.AdapterLabel(secondId) + " allocated, " +
                    submissions.AdapterLabel(firstId) + " opened";
                try
                {
                    submissions.CreateTransferBuffer(firstId, secondId, D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT);
                    _journal.Config(key, "available");
                }
                catch (const DxException& error)
                {
                    submissions.CheckHealth();
                    const auto code = error.ErrorCode;
                    const bool unsupported = code == DXGI_ERROR_UNSUPPORTED || code == E_NOTIMPL || code == E_INVALIDARG;
                    if (unsupported) support.UnsupportedSharedBuffers.emplace(first, second);
                    const char* status = unsupported ? "unsupported: " : code == E_OUTOFMEMORY ? "memory: " : "probe failed: ";
                    _journal.Config(key, status + std::filesystem::path(error.ToString()).u8string());
                }
            }
        _placementSearch.Start(console, _launch.Output, adapters, _multiGPU, fixedWaterSubsteps,
            render.UsesSkinningPoseRatePreset(), shadowNames, _journal, _launch.AllowUpscalers, std::move(preferredProviders),
            std::move(support));
        const auto local = LocalAdapters(console);
        patch.insert(patch.end(), local.begin(), local.end());
        const auto controlled = _placementSearch.ControlledSettings();
        wchar_t executable[32768]{};
        const auto exeLength = GetModuleFileNameW(nullptr, executable, DWORD(std::size(executable)));
        if (!exeLength || exeLength == std::size(executable))
            throw std::runtime_error("Cannot identify benchmark executable");
        std::ostringstream conditions;
        conditions << "native-aa-staged-placement-v7 packet-timing-off measurement-" << BistroBenchmarkData::MeasurementVersion << ' ' <<
            std::quoted(_launch.Level->Id) << ' ' << std::quoted(_launch.Level->Route) << ' ' <<
            _launch.Output.first << 'x' << _launch.Output.second << ' ' << _launch.AllowUpscalers << ' ' <<
            std::setprecision(17) << Duration() << ' ' << _paintingHold << ' ' << _warmup << ' ' <<
            std::filesystem::last_write_time(executable).time_since_epoch().count() << ' ' <<
            world.GetTimeScale() << ' ' << _characters->Seed() << ' ' << _startupLayout << ' ' <<
            fixedWaterSubsteps << ' ' << render.UsesSkinningPoseRatePreset();
        const auto identifyAdapter = [&](BistroRender::Id id)
        {
            const auto luid = submissions.AdapterLuid(id);
            conditions << ' ' << std::quoted(submissions.AdapterLabel(id)) << ' ' << luid.HighPart << ' ' << luid.LowPart;
        };
        identifyAdapter(0);
        for (const int index : adapters) identifyAdapter(index + 1);
        for (const auto& name : shadowNames) conditions << ' ' << std::quoted(std::filesystem::path(name).u8string());
        for (size_t i = 0; i < _placementWindows.size(); ++i)
        {
            const auto window = PlacementWindow(i);
            conditions << ' ' << window.Begin << ' ' << window.End;
        }
        for (size_t technique = 0; technique < std::size(BistroPlacement::Techniques); ++technique)
            for (auto level : {BistroPlacement::Off, BistroPlacement::Low, BistroPlacement::Medium, BistroPlacement::High, BistroPlacement::Epic})
                conditions << ' ' << _placementSearch.QualityValue(technique, level);
        conditions << "\nparticle quality populations";
        for (auto level : {BistroPlacement::Off, BistroPlacement::Low, BistroPlacement::Medium, BistroPlacement::High, BistroPlacement::Epic})
            conditions << ' ' << _placementSearch.ParticlePopulation(level);
        auto renderConditions = RenderConfig(console);
        std::sort(renderConditions.begin(), renderConditions.end());
        _measurementDefaults.clear();
        _measurementDefaults.insert(renderConditions.begin(), renderConditions.end());
        for (const auto& [name, value] : patch) _measurementDefaults[name] = value;
        for (const auto& [name, value] : controlled)
            _measurementDefaults.erase(name);
        const auto controls = [](const auto& entries, const auto& name) {
            return std::any_of(entries.begin(), entries.end(), [&](const auto& entry) { return entry.first == name; });
        };
        for (const auto& [name, value] : renderConditions)
            if (name.compare(0, 14, L"App.Benchmark.") != 0 && !controls(patch, name) &&
                (!controls(controlled, name) || name == L"Render.Wind.Algorithm"))
                conditions << '\n' << std::quoted(std::filesystem::path(name).u8string()) << ' ' << std::quoted(value);
        if (_placementProfile == BistroPlacement::Performance) conditions << "\nstartup-scene probe windows";
        _measurementConditions = conditions.str();
        _placementSearch.LinkBaseline(_store.LoadReferences(_measurementConditions, _placementProfile));
        _trial = _placementSearch.InitialTrial(_memoryCheck);
        for (const auto& [name, value] : _placementSearch.Patch(_trial.Settings))
        {
            const auto existing = std::find_if(patch.begin(), patch.end(), [&](const auto& entry) { return entry.first == name; });
            // Save all search controls for restoration. Performance admits its first probe like every later candidate.
            if (existing == patch.end())
                patch.emplace_back(name, _calibrating ? value : console.FindConsoleVariable(name).GetString());
            else if (_calibrating) existing->second = value;
        }
        _stageBaseSeconds = PlacementBudgetSeconds.GetValue();
        _comparisonBudgetPerGpu = ComparisonBudgetSeconds.GetValue();
        const double total = _stageBaseSeconds * _placementStages.size() + _comparisonBudgetPerGpu * _comparisonBudgets.size();
        _placementDeadline = _started + std::chrono::ceil<Clock::duration>(std::chrono::duration<double>(total - FinishReserve));
        _phaseStarted = _started;
        _phaseDeadline = std::min(_placementDeadline, _started + std::chrono::ceil<Clock::duration>(
            std::chrono::duration<double>(_stageBaseSeconds - FinishReserve)));
        WritePlacementBudget();
        for (size_t i = 0; i < _placementStages.size(); ++i)
        {
            const auto peer = _placementStages[i];
            const auto prefix = "PlacementStage." + std::to_string(i) + ".";
            _journal.Config(prefix + "BaseSeconds", RunJournal::Number(_stageBaseSeconds));
            _journal.Config(prefix + "AddedAdapter", submissions.AdapterLabel(peer < 0 ? 0 : peer + 1));
        }
        BeginPlacementStage();
        _journal.Config("SingleGPUBudgetSeconds", RunJournal::Number(_stageBaseSeconds));
        _journal.Config("SkinningOwnerRestriction", "Remote skinning selection is startup-only; search uses scene GPU");
        _journal.Config("SceneOwnerRestriction", "The scene adapter is fixed at application startup");
        if (_calibrating && Seconds(Clock::now(), _phaseDeadline) < PlacementFullCost())
        {
            const auto* reason = "stage budget cannot fit Native calibration and full-route confirmation";
            _journal.Config("PlacementStage.0.NativeStatus", reason);
            Stop(world, console, pipeline, "insufficient time", reason);
            return;
        }
        if (_calibrating && _memoryCheck)
            if (const auto reason = _memoryCheck(patch); !reason.empty())
            {
                _journal.Config("PlacementStage.0.NativeStatus", reason);
                Stop(world, console, pipeline, "memory budget", reason);
                return;
            }
        if (const auto result = console.ApplyPatch(patch, &_previous); !result.Error.empty())
            throw std::runtime_error(result.Error);
        const auto transferDeadline = (std::min)(_phaseDeadline - std::chrono::ceil<Clock::duration>(
            std::chrono::duration<double>(PlacementFullCost())), Clock::now() + std::chrono::seconds(2));
        if (_multiGPU) _placementSearch.SetTransferLindenResponses(pipeline.BenchmarkLindenResponsePayloads());
        _placementSearch.CalibrateTransfers(submissions, transferDeadline);
        if (!submissions.TransferCalibrationRetired()) _transferRetirementStarted = Clock::now();
        else if (_multiGPU) _journal.Config("TransferCalibration.RetirementSeconds", "0");
        if (_calibrating && Seconds(Clock::now(), _phaseDeadline) < PlacementFullCost())
        {
            const auto* reason = "stage budget cannot fit Native route after transfer calibration";
            _journal.Config("PlacementStage.0.NativeStatus", reason);
            Stop(world, console, pipeline, "insufficient time", reason);
            return;
        }
    }
    else
    {
        if (const auto result = console.ApplyPatch(patch, &_previous); !result.Error.empty())
            throw std::runtime_error(result.Error);
        _trial = {1, {}, "current settings", true};
    }
    if (!manual && !_calibrating)
        BeginNextPlacementPhase(world, console, pipeline, true);
    else
        BeginPlacementTrial(world, console, pipeline, _trial, true);
}

void BistroBenchmark::BeginPlacementTrial(World& world, ConsoleModule& console, BistroRenderPipeline& pipeline,
    BistroPlacement::Trial trial, bool first)
{
    _trial = std::move(trial);
    _placementAdmissionRejected = false;
    _trialStarted = Clock::now();
    if (_placementSearch.SingleStageConfirmation() && _placementSearch.ExtraPlacementActive() && !_trial.PrimaryPostControl)
        _trial.ExpectedPresentOwner = _placementSearch.ExtraPresentOwner(_trial.Settings);
    if (UsesPostOwnerBudget())
    {
        _comparisonBudgets.at(_trial.Settings.Owners[BistroPlacement::Post]).Started = _trialStarted;
        TrialField("BudgetSource", "Post adapter upscaler reserve");
    }
    _trialPostDevice = 0;
    _trialResult = {};
    _trialResult.Id = _trial.Id;
    _trialResult.Settings = _trial.Settings;
    _trialResult.ConfirmationSettings = _trial.Settings;
    _trialResult.Valid = true;
    _placementWindowIndex = _trial.PlacementRecheck ? _windows.size() : 0;
    _trialMeasurements = {};
    _extraPlacementsSeen.assign(_trial.Settings.Owners.size(), false);
    _scheduleEvidence.clear();
    _trialWindowCount = (_trial.ExtendedWindows || _trial.PlacementRecheck) ? _placementWindows.size() : _windows.size();
    _trialConfig.clear();
    _trialParticlePopulation = 0;
    _trialFallback.clear();
    _trialReconstructionFailed = false;
    _trialSdkFrameVerified = false;
    _preparationSeconds.reset();
    _trialFailure = TrialFailure::None;
    _trialLastPass = 0;
    _trialCompletedPasses = 0;
    _trialPending = true;
    TrialField("Purpose", BistroPlacement::PurposeName(_trial.Purpose()));
    TrialField("CandidateClass", BistroPlacement::CandidateClassName(_trial.Candidate));
    TrialField("Phase", std::to_string(unsigned(_placementPhase)));
    if (!_manualPlacement)
    {
        TrialField("PlacementStage", std::to_string(_placementStage));
        TrialField("RequestedImageMode", BistroPlacement::ImageModeName(_trial.Settings.Mode()));
        const auto peer = _placementStages[_placementStage];
        if (peer >= 0)
            TrialField("AddedAdapter", pipeline.BenchmarkSubmissions().AdapterLabel(peer + 1));
    }
    _trialExtraStart = _phaseDeadline > _phaseExtraStart ? _phaseExtraStart : Clock::time_point{};
    if (_trial.SourceTrial) TrialField("SourceTrial", std::to_string(_trial.SourceTrial));
    if (_trial.SourcePass) TrialField("SourcePassId", std::to_string(_trial.SourcePass));
    if (_trial.HasTransferEstimate) TrialField("TransferBudget.Outcome", "probe started");
    TrialField("Source", _trial.Source);
    TrialField("Scope", _trial.InspectImage ? "image mode discovery" : _trial.Full ? "full route" :
        _trial.PlacementRecheck ? "additional common windows" : "common windows");
    TrialField("PacketTimingRequested", ManualGpuTimings() ? "true" : "false");
    const auto shadowCeiling = _manualPlacement ? console.FindConsoleVariable(L"Render.Shadows.Local.Resolution").GetInt() :
        _placementSearch.QualityValue(BistroPlacement::LocalShadowQuality, _trial.Settings.Levels[BistroPlacement::LocalShadowQuality]);
    TrialField("RequestedLocalShadowCeiling", std::to_string(shadowCeiling));
    if (!_manualPlacement)
    {
        if (!first)
            pipeline.RetireBenchmarkSunAtlases(_placementSearch.QualityValue(BistroPlacement::SunShadowQuality,
                _trial.Settings.Levels[BistroPlacement::SunShadowQuality]), _trial.Settings.Owners[BistroPlacement::SunShadow],
                _trial.Settings.Sync[BistroPlacement::SunShadow] == int(ShadowCrossSync::Latest));
        if (_trial.Comparison)
        {
            TrialField("ReconstructionComparison", std::to_string(_trial.Comparison));
            TrialField("ComparisonRole", _trial.Reference ? "reference" : _trial.Full ? "challenger final" : "challenger probe");
        }
        const auto owner = _trial.Settings.Owners[BistroPlacement::Post];
        _trialPostLabel = pipeline.BenchmarkSubmissions().AdapterLabel(owner < 0 ? 0 : owner + 1);
        TrialField("RequestedPostDevice", _trialPostLabel);
        if (!first)
        {
            const auto patch = _placementSearch.Patch(_trial.Settings);
            const auto reason = _memoryCheck ? _memoryCheck(patch) : std::string{};
            if (!reason.empty())
            {
                AccountPostOwnerTrial(Clock::now());
                _trialResult.Valid = false;
                _trialPending = _frameConfigPending = _legOpen = _legDone = false;
                _frames.clear();
                _store.SetMeasuring(false);
                _trialFailure = TrialFailure::MemoryBudget;
                for (const auto& [name, value] : patch)
                    TrialField(std::filesystem::path(name).u8string(), value);
                TrialField("MemoryBudgetReason", reason);
                TrialField("FailureCode", std::to_string(int(_trialFailure)));
                TrialField("Status", ReasonText(_trialFailure));
                if (_trial.HasTransferEstimate) TrialField("TransferBudget.Outcome", ReasonText(_trialFailure));
                if (_trial.InspectImage)
                {
                    if (_placementProfile == BistroPlacement::Quality)
                        _placementSearch.RecordImageMode(_trial, std::nullopt, _journal);
                }
                else
                    _placementSearch.Record(_trial, _trialResult, _journal, _trialFailure,
                        _trialExtraStart != Clock::time_point{});
                _store.Publish(_journal);
                _placementAdmissionRejected = true;
                return;
            }
            Apply(console, patch);
            _livePlacement.reset();
        }
        if (_trial.InspectImage)
        {
            // Use the first verified reconstruction frame without resetting the route or caching a sample.
            _placementPreparationFence = {};
            _legOpen = _legDone = _frameConfigPending = false;
            TrialField("Render.Upscaler.Provider", std::to_string(_trial.Settings.Provider));
            TrialField("Render.Upscaler.Quality", std::to_string(_trial.Settings.Preset));
            _store.SetMeasuring(true);
            return;
        }
        pipeline.ResetBenchmarkProbeCaptures();
        const auto [width, height] = _placementSearch.Output();
        if (!_placementSearch.RemotePhase())
            Log::Info("BistroBenchmark", "SingleGPU ", BistroPlacement::ProfileName[_placementProfile], " trial ", _trial.Id, "; ", _trial.Source,
                "; requested output=", width, "x", height, "; provider=", _trial.Settings.Provider,
                "; preset=", _trial.Settings.Preset);
    }
    _trialRequested = RenderConfig(console);
    for (const auto& [name, value] : _trialRequested)
        TrialField(std::filesystem::path(name).u8string(), value);
    if (_manualPlacement)
        for (const auto& [name, value] : _launch.Settings)
            if (name.rfind(L"Render.", 0) != 0 && name.rfind(L"App.", 0) != 0)
                TrialField(std::filesystem::path(name).u8string(), console.FindConsoleVariable(name).GetString());
    BeginPlacementLeg(world, pipeline);
}

void BistroBenchmark::CapturePlacementWindows(World& world, BistroRenderPipeline& pipeline)
{
    for (auto& window : _placementWindows)
    {
        const double snapshot = std::max(0., window.Range.Begin - _warmup - 1.);
        if (window.Restore || _routeTime < snapshot) continue;
        window.Restore = snapshot == 0 ? _replayScene : CaptureScene(world, pipeline);
    }
}

BistroBenchmark::Window BistroBenchmark::PlacementWindow(size_t index) const
{
    return _placementWindows.at(index).Range;
}

void BistroBenchmark::BeginPlacementLeg(World& world, BistroRenderPipeline& pipeline)
{
    _placementLegStarted = Clock::now();
    _windowObservation.reset();
    _reusedPass = 0;
    _legMeasurements = {};
    _scheduleEvidence.clear();
    const auto window = _trial.Full ? Window{0, Duration(), 0} : PlacementWindow(_placementWindowIndex);
    PreparePlacementWindow(window);
    BeginLeg(world, pipeline, window);
}

BistroBenchmark::ScheduleEvidence& BistroBenchmark::ObserveSchedule(const BistroRenderPipeline& pipeline)
{
    const auto slot = pipeline.BenchmarkSlot();
    if (_scheduleEvidence.size() <= slot) _scheduleEvidence.resize(slot + 1);
    auto& cached = _scheduleEvidence[slot];
    const auto& plan = pipeline.BenchmarkSchedule();
    if (cached.Plan == plan) return cached;
    cached = {};
    cached.Plan = plan;
    using BistroPlacement::TechniqueId;
    const auto activity = [&](TechniqueId id) -> bool& { return cached.Activity[size_t(id)]; };
    const auto match = [&](std::string_view name)
    {
        const auto starts = [name](std::string_view prefix) { return name.substr(0, prefix.size()) == prefix; };
        auto& roles = cached.Roles;
        roles.AO |= starts("AO resolve") || starts("SSAO/HBAO visibility") || starts("CACAO dispatch") ||
            starts("XeGTAO GPU0 import terms") || starts("XeGTAO denoise");
        roles.LightGrid |= starts("GPU light grid masks") || starts("GPU0 import Exact light grid masks");
        roles.Particles |= starts("particle simulation") || starts("opaque particles G-buffer") || starts("transparent particles cull");
        roles.Water |= starts("water seed") || starts("water draw");
        roles.Wind |= starts("grass wind stage") || starts("linden wind stage");
        activity(TechniqueId::AmbientOcclusion) |= name == "AO resolve" || name == "SSAO/HBAO visibility" || starts("CACAO dispatch") ||
            name == "XeGTAO GPU0 import terms" || name == "XeGTAO denoise";
        activity(TechniqueId::Grass) |= name == "grass opaque depth HiZ" || starts("grass G-buffer");
        activity(TechniqueId::Wind) |= starts("grass wind stage ") || starts("linden wind stage ") || name == "GPU0 import ProjectedGrid publication";
        activity(TechniqueId::Particles) |= name == "opaque particles G-buffer (read-only depth)" ||
            name == "transparent particles cull and global sort" || name == "GPU0 import particle snapshot";
        activity(TechniqueId::Water) |= name == "water draw unlit opaque particles" || name == "GPU0 import water display";
        activity(TechniqueId::ScreenSpaceReflections) |= name == "SSR specular composition";
        activity(TechniqueId::Atmosphere) |= name == "GPU0 import visible SkyView" || name == "GPU0 import aerial pair" ||
            starts("camera environment / atmosphere/source kernel");
        activity(TechniqueId::Skinning) |= name == "skin deformation";
        activity(TechniqueId::Hud) |= name == "Game HUD raster" || name == "GPU0 import game HUD layer";
        activity(TechniqueId::Canvas) |= name == "world-space canvases over G-buffer";
        activity(TechniqueId::Trees) |= starts("linden vertex fetch view ");
        activity(TechniqueId::CloudPicture) |= name == "cloud picture generation" || name == "cloud picture GPU0 import";
        activity(TechniqueId::SunShadows) |= starts("sun atlas ") || name == "publish dirty remote CSM tiles on GPU0";
        activity(TechniqueId::LocalShadows) |= name == "local shadow CPU lists ExecuteIndirect" || name == "publish local shadow tiles";
    };
    for (const auto& packet : plan->Packets)
    {
        if (_stage == Stage::Placement)
        {
            _legMeasurements.Passes.emplace(BistroPlacement::OperationId(packet.Name));
            match(packet.Name);
        }
        else if (const int group = QueueGroup(packet.Name); group >= 0)
            cached.Groups |= 1u << group;
    }
    return cached;
}

void BistroBenchmark::ObservePlacement(BistroRenderPipeline& pipeline)
{
    auto& measurements = _legMeasurements;
    using BistroRender::Invalid;
    using BistroRender::Mode;
    auto& schedule = ObserveSchedule(pipeline);
    const auto& activity = schedule.Activity;
    const auto& packets = schedule.Plan->Packets;
    const auto observe = [&](std::string_view role, BistroRender::Id owner, std::string_view consumer)
    {
        if (owner && owner != Invalid) measurements.Publications.insert({std::string(role), owner, std::string(consumer)});
    };
    pipeline.BenchmarkPlacement(schedule.Roles, _framePlacement);
    auto& owners = _framePlacement.ActiveOwners;
    if (owners != measurements.PreviousOwners)
    {
        measurements.HasPublishedProbes = false;
        for (const auto& [role, owner] : owners)
        {
            const bool probe = role.compare(0, 6, "Probe ") == 0;
            measurements.HasPublishedProbes |= probe;
            if (!measurements.ActiveOwners[role].insert(owner).second) continue;
            if (role == "PostAdapter" || role == "GameHUDAdapter" || role == "TransparencyAdapter" || role == "SkyViewAdapter" ||
                role == "AerialPerspectiveAdapter" || role == "SunShadowAdapter" || role.compare(0, 18, "Local shadow page ") == 0 || probe)
                measurements.UsefulOwners[role].insert(owner);
            if (probe) observe(role, owner, "clustered deferred lighting");
        }
        measurements.PreviousOwners.swap(owners);
    }
    for (const auto& link : pipeline.BenchmarkLinks())
    {
        if (link.Import >= packets.size() || !schedule.Links.insert({link.Import, link.Owner}).second) continue;
        const auto& source = packets[link.Import];
        if (source.Name == "GPU0 import texture inspector atlas" || source.Name == "GPU0 publish remote reflection probe faces")
            continue;
        for (size_t i = link.Import + 1; i < packets.size(); ++i)
        {
            const auto& consumer = packets[i];
            const bool reads = std::any_of(consumer.Accesses.begin(), consumer.Accesses.end(), [&](const auto& read)
            {
                return read.Usage != Mode::Write && std::any_of(source.Accesses.begin(), source.Accesses.end(),
                    [&](const auto& write) { return write.Usage != Mode::Read && read.Resource == write.Resource; });
            });
            if (!reads) continue;
            observe(source.Name, link.Owner, consumer.Name);
            const auto role = BistroPlacement::PublicationRole(source.Name);
            if (!role.empty()) measurements.UsefulOwners[std::string(role)].insert(link.Owner);
            break;
        }
    }
    const auto& shadowUpdates = pipeline.BenchmarkShadowUpdates();
    for (const auto& [page, owner] : shadowUpdates.LocalPages)
        observe("Local shadow page " + std::to_string(page), owner, "local shadow atlas");
    UINT remainingCascades = shadowUpdates.SunCascades;
    for (UINT cascade = 0; remainingCascades; ++cascade, remainingCascades >>= 1)
        if (remainingCascades & 1u)
            observe("SunShadowAdapter", shadowUpdates.SunOwner, "sun cascade " + std::to_string(cascade));
    const auto [post, hud] = _framePlacement.PostPublication;
    if (measurements.PostPublication != std::make_pair(post, hud))
    {
        measurements.PostPublication = {post, hud};
        observe("PostAdapter", post, "presented post stack");
        observe("GameHUDAdapter", hud, "presented HUD composite");
    }
    for (const auto& snapshot : pipeline.BenchmarkSimulations())
    {
        if (!snapshot.Version) continue;
        const auto key = std::make_tuple(std::string(snapshot.Role), snapshot.Owner, snapshot.Lane);
        auto [it, first] = measurements.Simulations.try_emplace(key);
        if (first) measurements.UsefulOwners[std::string(snapshot.Role)].insert(snapshot.Owner);
        auto& stats = it->second;
        ++stats.Frames;
        if (stats.Generation != snapshot.Generation || stats.LastVersion != snapshot.Version)
            ++stats.UsedVersions;
        stats.Generation = snapshot.Generation;
        stats.LastVersion = snapshot.Version;
        stats.SimulatedSeconds = snapshot.SimulatedSeconds;
    }

    const auto [dof, blur] = pipeline.BenchmarkPostEffects();
    const auto shadowTexels = _framePlacement.ShadowTexels;
    const auto section = Section(_routeTime);
    measurements.SectionShadowTexels[section] += shadowTexels;
    ++measurements.SectionShadowSamples[section];
    const auto skySource = pipeline.BenchmarkSkySource();
    auto effectiveActivity = activity;
    effectiveActivity[size_t(BistroPlacement::TechniqueId::Particles)] &= _trialParticlePopulation != 0;
    effectiveActivity[size_t(BistroPlacement::TechniqueId::VolumetricClouds)] = pipeline.BenchmarkCloudsActive();
    effectiveActivity[size_t(BistroPlacement::TechniqueId::ReflectionProbes)] = measurements.HasPublishedProbes;
    effectiveActivity[size_t(BistroPlacement::TechniqueId::DepthOfField)] = dof;
    effectiveActivity[size_t(BistroPlacement::TechniqueId::MotionBlur)] = blur;
    effectiveActivity[size_t(BistroPlacement::TechniqueId::Atmosphere)] |= skySource == SkySource::SkyAtmosphere;
    effectiveActivity[size_t(BistroPlacement::TechniqueId::Sky)] = skySource == SkySource::SkyBox && !effectiveActivity[size_t(BistroPlacement::TechniqueId::VolumetricClouds)];
    effectiveActivity[size_t(BistroPlacement::TechniqueId::Hud)] |= hud != Invalid;
    effectiveActivity[BistroPlacement::LocalShadowQuality] = shadowTexels != 0;
    for (size_t i = 0; i < activity.size(); ++i)
    {
        measurements.Activity[i] |= effectiveActivity[i] && (_manualPlacement || _trial.Settings.Levels[i] != BistroPlacement::Off);
        if (_calibrating || (!_manualPlacement && _placementProfile == BistroPlacement::Performance &&
            !_placementSearch.RemotePhase())) _placementSeenOnRoute[i] |= measurements.Activity[i];
    }
}

void BistroBenchmark::ObservePlacementImage(RenderModule& render, BistroRenderPipeline& pipeline)
{
    _trialConfig = EffectiveConfig(render);
    _trialParticlePopulation = BistroParticles::GetBudget();
    const auto& common = *render.GetRenderPipelineCommonData();
    _trialResult.Output = {common.WindowWidth, common.WindowHeight};
    _trialResult.Render = {common.DownscaledWidth, common.DownscaledHeight};
    const auto& status = render.GetReconstructionStatus();
    _trialProvider = status.Effective;
    _trialFrameGeneration = render.GetFrameGenerationStatus().Effective;
    if (!_trialReconstructionFailed)
    {
        const auto& postFallback = pipeline.BenchmarkPostFallback();
        _trialFallback = postFallback.empty() ? status.FallbackReason : postFallback;
    }
    _trialPostDevice = pipeline.BenchmarkPostDevice();
    _trialResult.PostDevice = pipeline.BenchmarkSubmissions().AdapterLabel(_trialPostDevice);
    const auto presentDevice = pipeline.BenchmarkPresentationDevice();
    _trialResult.PresentOwner = int(presentDevice) - 1;
    _trialResult.PresentDevice = pipeline.BenchmarkSubmissions().AdapterLabel(presentDevice);
    if (_trialResult.Output != _launch.Output)
        _trialFailure = TrialFailure::OutputUnavailable;
    else if (!_manualPlacement)
    {
        const auto owner = _trial.Settings.Owners[BistroPlacement::Post];
        const auto requestedPost = owner < 0 ? 0 : BistroRender::Id(owner + 1);
        if (_trialPostDevice != requestedPost)
        {
            if (_trialFallback.empty()) _trialFallback = "post processing executed on another adapter";
            if (requestedPost || _trial.InspectImage || _trial.Full)
                _trialFailure = TrialFailure::PostAdapterUnavailable;
        }
        else if (requestedPost && presentDevice != requestedPost)
        {
            _trialFailure = TrialFailure::PostPresentationUnavailable;
            if (_trialFallback.empty()) _trialFallback = BistroPlacement::ReasonText(_trialFailure);
        }
        if (_trialFailure == TrialFailure::None && (int(status.Requested.Provider) != _trial.Settings.Provider ||
            int(status.Requested.Quality) != _trial.Settings.Preset ||
            int(status.Effective) != _trial.Settings.Provider ||
            (_trial.Settings.Upscaled() ? !_trialResult.Render.first || !_trialResult.Render.second ||
                _trialResult.Render.first >= _launch.Output.first || _trialResult.Render.second >= _launch.Output.second :
                _trialResult.Render != _launch.Output)))
        {
            _trialFailure = TrialFailure::ImageModeUnavailable;
            if (_trialFallback.empty() && status.Effective == GDX12UpscalerProvider::Native)
                _trialFallback = "requested AA or upscaler fell back to Provider=0 (no AA)";
        }
        if (_trialFailure == TrialFailure::None)
        {
            if (_trialParticlePopulation != _placementSearch.ParticlePopulation(
                _trial.Settings.Levels[size_t(BistroPlacement::TechniqueId::Particles)]))
                _trialFailure = TrialFailure::RenderSettingsChanged;
            else if (_trial.ExpectedRender.first && _trialResult.Render != _trial.ExpectedRender)
                _trialFailure = TrialFailure::DifferentInternalResolution;
            else if (_trial.ExpectedPresentOwner && _trialResult.PresentOwner != *_trial.ExpectedPresentOwner)
                _trialFailure = TrialFailure::PresentationChanged;
            else if (!_trial.InspectImage && pipeline.CloudPictureSizeUnavailable())
                _trialFailure = TrialFailure::CloudTextureUnavailable;
            else if (_trialFrameGeneration != GDX12FrameGenerationProvider::Off)
                _trialFailure = TrialFailure::FrameGenerationActive;
        }
    }
    CheckPlacementReconstruction(pipeline, _trialProvider);
}

void BistroBenchmark::CheckPlacementReconstruction(const BistroRenderPipeline& pipeline, GDX12UpscalerProvider provider)
{
    if (_trialReconstructionFailed || provider == GDX12UpscalerProvider::Native || pipeline.BenchmarkReconstructionRecorded()) return;
    _trialReconstructionFailed = true;
    const auto& failure = pipeline.BenchmarkReconstructionFailure();
    if (!_trialFallback.empty() && !failure.empty() && _trialFallback != failure)
        _trialFallback += " / " + failure;
    else if (!failure.empty())
        _trialFallback = failure;
    if (_trialFailure == TrialFailure::None)
        _trialFailure = failure.empty() ? TrialFailure::NoReconstructionFrame : TrialFailure::ReconstructionFailed;
}

bool BistroBenchmark::RecordPlacementFrame(RenderModule& render, BistroRenderPipeline& pipeline, Clock::time_point now)
{
    if (_legDone && !_calibrating) return false;
    if (!_legConfigured)
    {
        _legConfigured = true;
        if (_trialConfig.empty())
        {
            ObservePlacementImage(render, pipeline);
            _frameConfigPending = true;
        }
        else if (_trialFailure == TrialFailure::None && _trialConfig != EffectiveConfig(render))
            _trialFailure = TrialFailure::DisplayChanged;
        if (_trialFailure != TrialFailure::None && !_calibrating)
        {
            _elapsed = Seconds(_legStarted, now);
            _legDone = true;
            return false;
        }
    }
    const auto& common = *render.GetRenderPipelineCommonData();
    const auto& reconstruction = render.GetReconstructionStatus();
    const auto provider = reconstruction.Effective;
    if (provider != _trialProvider || (!_manualPlacement && int(reconstruction.Requested.Quality) != _trial.Settings.Preset) ||
        render.GetFrameGenerationStatus().Effective != _trialFrameGeneration ||
        _trialResult.Output != BistroPlacement::Size{common.WindowWidth, common.WindowHeight} ||
        _trialResult.Render != BistroPlacement::Size{common.DownscaledWidth, common.DownscaledHeight})
        _trialFailure = TrialFailure::FrameConfigurationChanged;
    if (pipeline.BenchmarkPostDevice() != _trialPostDevice)
        _trialFailure = TrialFailure::PostAdapterChanged;
    if (!_manualPlacement && int(pipeline.BenchmarkPresentationDevice()) - 1 != _trialResult.PresentOwner)
        _trialFailure = TrialFailure::PresentationChanged;
    const auto particlePopulation = BistroParticles::GetBudget();
    if (_trialFailure == TrialFailure::None && particlePopulation != _trialParticlePopulation)
        _trialFailure = TrialFailure::RenderSettingsChanged;
    CheckPlacementReconstruction(pipeline, provider);
    if (_trialFailure != TrialFailure::None && !_calibrating)
    {
        _legDone = true;
        return false;
    }
    ObservePlacement(pipeline);
    if (_multiGPU && !_manualPlacement && _placementSearch.ShouldObserveTransferScene(_trial))
    {
        for (const bool ownerDraw : {false, true})
        {
            const auto [snapshots, interaction, depth] = pipeline.BenchmarkParticleTransfer(ownerDraw);
            _placementSearch.ObserveParticleTransfer(ownerDraw, snapshots, interaction, depth, particlePopulation);
        }
        const auto [lights, waterPayload, transparency, wind, atmosphere, sun] = pipeline.BenchmarkTransferScene();
        _placementSearch.ObserveTransferScene(lights, waterPayload, transparency.Observed, transparency.Invariant,
            transparency.Possible, wind, transparency.AlwaysOwnsParticles, transparency.MayOwnParticles, atmosphere, sun);
        if (!_placementSearch.HasTransferAtmosphere())
            if (const auto payloads = pipeline.BenchmarkAtmospherePayloads())
                _placementSearch.SetTransferAtmosphere(*payloads);
    }
    if (!_manualPlacement)
    {
        if (!_trial.Full && _frames.empty() && _trialFailure == TrialFailure::None)
        {
            _windowObservation = ObserveWindow(pipeline);
            if (!_preparedWindows.empty() && RestorePlacementWindow())
            {
                _trialResult.Reused = true;
                _legDone = true;
                return false;
            }
        }
        if (_placementSearch.RemotePhase() && _placementWindowIndex == 0 && _frames.empty())
            _placementSetupReserve = std::max(_placementSetupReserve, Seconds(_trialStarted, now) - _warmup);
        if (_placementSearch.HighFirst() && _placementWindowIndex == 0 && _frames.empty())
            _preparationSeconds = Seconds(_trialStarted, now);
        _legMeasurements.Freshness.Observe(pipeline.BenchmarkProbeFrame(), now);
        const auto bytes = pipeline.BenchmarkTransferBytes();
        for (size_t i = 0; i < bytes.size(); ++i) _legMeasurements.TransferBytes[i] += bytes[i];
    }
    _frames.push_back({_routeTime, Seconds(_frameStart, now) * 1000,
        Seconds(*_lastPresent, now) * 1000, Section(_routeTime)});
    return true;
}

void BistroBenchmark::CompletePlacementLeg(World& world, ConsoleModule& console, BistroRenderPipeline& pipeline)
{
    _store.SetMeasuring(false);
    if (_trial.InspectImage)
    {
        AccountPostOwnerTrial(Clock::now());
        const auto available = _trialFailure == TrialFailure::SdkBudget ? std::nullopt : std::optional{_trialSdkFrameVerified};
        if (available.value_or(false))
        {
            _placementSearch.ObserveTransferLayout(_trial.Settings, _trialResult.Render, _trialResult.PresentOwner);
        }
        _placementSearch.RecordImageMode(_trial, available, _journal);
        if (!_trialConfig.empty())
        {
            const auto owner = _trial.Settings.Owners[BistroPlacement::Post];
            const auto requested = owner < 0 ? 0 : BistroRender::Id(owner + 1);
            TrialField("EffectivePostDevice", _trialResult.PostDevice);
            TrialField("EffectivePresentDevice", _trialResult.PresentDevice);
            TrialField("SdkAcceptedOnRequestedDevice", _trialPostDevice == requested &&
                int(_trialProvider) == _trial.Settings.Provider ? "true" : "false");
        }
        TrialField("ReconstructionFrameVerified", _trialSdkFrameVerified ? "true" : "false");
        for (const auto& [name, value] : _trialConfig) TrialField(name, value);
        if (_trialReconstructionFailed) TrialField("ReconstructionApplied", "Display transform fallback");
        if (!_trialFallback.empty()) TrialField("ReconstructionFallback", _trialFallback);
        const auto elapsed = RunJournal::Number(SecondsSince(_trialStarted));
        TrialField("SdkCheckSeconds", elapsed);
        TrialField("WallSeconds", elapsed);
        TrialField("FailureCode", std::to_string(unsigned(_trialFailure)));
        TrialField("Status", _trialFailure == TrialFailure::None ? "working frame" : ReasonText(_trialFailure));
        _store.Publish(_journal);
        _trialPending = false;
        NextPlacementTrial(world, console, pipeline);
        return;
    }
    auto& measurements = _trialMeasurements;
    const bool reachedEnd = _elapsed >= LegWarmup() + _window.End - _preroll;
    const bool covered = BistroBenchmarkData::CoversWindow(_frames, _window.Begin, _window.End);
    if (_trialFailure == TrialFailure::None &&
        (RenderConfig(console) != _trialRequested || BistroParticles::GetBudget() != _trialParticlePopulation))
        _trialFailure = TrialFailure::RenderSettingsChanged;
    if (_trialFailure == TrialFailure::None && _reusedPass == 0 && (!reachedEnd || !covered))
        _trialFailure = TrialFailure::IncompleteCoverage;
    EndPlacementDiagnostics(pipeline);
    const auto window = PlacementLegTiming(Clock::now());
    if (_reusedPass == 0)
    {
        if (_trialFailure == TrialFailure::None && !_frames.empty())
        {
            for (const auto& [role, owners] : _legMeasurements.ActiveOwners)
                for (const auto owner : owners)
                    if (owner != 0 && _reportedMeasuredPeers.insert(owner).second)
                        _journal.Config("MeasuredPeer", pipeline.BenchmarkSubmissions().AdapterLabel(owner));
        }
        _legMeasurements.Frames = _frames.size();
        for (const auto& frame : _frames)
            _legMeasurements.Seconds += frame.PresentIntervalMs / 1000;
        if (!_trial.Full)
        {
            _legMeasurements.PrimaryIntervals.reserve(_frames.size());
            for (const auto& frame : _frames)
                _legMeasurements.PrimaryIntervals.push_back(frame.PresentIntervalMs);
        }
        const bool cache = _trialFailure == TrialFailure::None && !_manualPlacement && !_trial.Full && _windowObservation &&
            _legMeasurements.Frames && _legMeasurements.Seconds > 0;
        const auto stats = WriteLeg(_trialFailure == TrialFailure::None ? "completed" : ReasonText(_trialFailure),
            pipeline, &window, cache);
        if (_trial.Full)
        {
            _legMeasurements.FullP95 = stats.P95;
            if (!_manualPlacement && !_frames.empty())
            {
                const double target = 1000. / BistroPlacement::TargetFps[_placementProfile];
                const auto slowFrames = std::count_if(_frames.begin(), _frames.end(),
                    [target](const auto& frame) { return frame.PresentIntervalMs > target; });
                _trialResult.OverTargetPct = 100. * slowFrames / _frames.size();
            }
        }
    }
    else
    {
        _legOpen = _frameConfigPending = false;
        for (const auto& [name, value] : _trialConfig) TrialField(name, value);
        _store.Publish(_journal, &window);
        _trialLastPass = _reusedPass;
        Log::Info("BistroBenchmark", "SQLite window reused after typed compatibility check; window=", window.Index, "; source pass=", _reusedPass);
    }
    if (_trialFailure == TrialFailure::None) ++_trialCompletedPasses;
    AccumulatePlacementWindow(_trial.PlacementRecheck || _window.Role != WindowRole::ThresholdRecheck);
    if (_trialFailure == TrialFailure::None && !_trial.Full && ++_placementWindowIndex == _windows.size() && measurements.Seconds > 0)
    {
        if (_multiGPU && !_manualPlacement)
            _trialResult.CommonPlacementsConsumed = PlacementPublicationsConsumed();
        const double fps = measurements.Frames / measurements.Seconds;
        const auto threshold = BistroPlacement::Threshold[_placementProfile];
        bool missing = _placementSearch.RemotePhase() && !_trialResult.CommonPlacementsConsumed;
        for (size_t i = 0; i < _placementSeenOnRoute.size(); ++i)
            missing |= _placementSeenOnRoute[i] && _trial.Settings.Levels[i] != BistroPlacement::Off &&
                !_trialResult.Activity[i];
        if (missing || std::abs(fps - threshold) <= threshold * .04) _trialWindowCount = _placementWindows.size();
    }
    if (_trialFailure == TrialFailure::None && !_trial.Full && _placementWindowIndex < _trialWindowCount)
    {
        if (Clock::now() >= _placementDeadline)
            Finish(world, console, pipeline, "placement budget exhausted");
        else
            BeginPlacementLeg(world, pipeline);
        return;
    }
    CompletePlacementTrial(world, console, pipeline);
}

bool BistroBenchmark::PlacementPublicationsConsumed() const
{
    for (size_t i = 0; i < _trial.Settings.Owners.size(); ++i)
        if (!PlacementPublicationConsumed(_trialMeasurements, i)) return false;
    return true;
}

bool BistroBenchmark::PlacementPublicationConsumed(const TrialMeasurements& measurements, size_t role) const
{
    const auto peer = _trial.Settings.Owners[role];
    if (peer < 0) return true;
    const auto& name = _placementSearch.Candidates()[role].Owner;
    const auto active = measurements.ActiveOwners.find(name);
    const auto useful = measurements.UsefulOwners.find(name);
    const auto device = BistroRender::Id(peer + 1);
    return active != measurements.ActiveOwners.end() && active->second.count(device) &&
        useful != measurements.UsefulOwners.end() && useful->second.count(device);
}

void BistroBenchmark::EndPlacementDiagnostics(BistroRenderPipeline& pipeline)
{
    if (!_placementWaitsOpen) return;
    _placementWaitsOpen = false;
    pipeline.BenchmarkSubmissions().EndBenchmarkWaits();
    pipeline.BenchmarkSubmissions().TakeBenchmarkPackets();
}

void BistroBenchmark::ReportPlacementEvidence(BistroRenderPipeline& pipeline)
{
    const auto& measurements = _trialMeasurements;
    const std::string reflections = "Reflection.";
    TrialField(reflections + "DueFaces", std::to_string(measurements.Freshness.Due));
    TrialField(reflections + "FirstUsedVersions", std::to_string(measurements.Freshness.Used));
    TrialField(reflections + "MissedDeadlines", std::to_string(measurements.Freshness.Missed[_placementProfile]));
    TrialField(reflections + "MaxFirstUseLatenessMs", RunJournal::Number(measurements.Freshness.MaxLatenessMs));
    if (measurements.Freshness.AgeSamples)
    {
        TrialField(reflections + "MeanDataAgeMs", RunJournal::Number(measurements.Freshness.MeanAgeSumMs / measurements.Freshness.AgeSamples));
        TrialField(reflections + "MaxDataAgeMs", RunJournal::Number(measurements.Freshness.MaxAgeMs));
    }
    for (const auto& [source, sim] : measurements.Simulations)
    {
        const auto& [role, adapter, lane] = source;
        const auto prefix = "Simulation." + role + "." + pipeline.BenchmarkSubmissions().AdapterLabel(adapter) + "." + std::to_string(lane) + ".";
        TrialField(prefix + "ConsumedFrames", std::to_string(sim.Frames));
        TrialField(prefix + "ConsumedVersions", std::to_string(sim.UsedVersions));
        TrialField(prefix + "LastSnapshotSimulationSeconds", RunJournal::Number(sim.SimulatedSeconds));
    }
}

void BistroBenchmark::CompletePlacementTrial(World& world, ConsoleModule& console, BistroRenderPipeline& pipeline)
{
    AccountPostOwnerTrial(Clock::now());
    auto& measurements = _trialMeasurements;
    _trialResult.Remote = std::any_of(measurements.UsefulOwners.begin(), measurements.UsefulOwners.end(), [](const auto& entry) {
            return std::any_of(entry.second.begin(), entry.second.end(), [](auto owner) { return owner != 0; });
        });
    const auto& samples = measurements.SectionShadowSamples;
    const auto& texels = measurements.SectionShadowTexels;
    const uint64_t totalSamples = std::accumulate(samples.begin(), samples.end(), uint64_t{0});
    if (totalSamples)
        _trialResult.ShadowTexels = double(std::accumulate(texels.begin(), texels.end(), uint64_t{0})) / totalSamples;
    for (size_t i = 0; i < samples.size(); ++i)
        if (samples[i]) _trialResult.SectionShadowTexels[i] = double(texels[i]) / samples[i];
    const bool remote = _placementSearch.RemotePhase();
    if (!_manualPlacement && !remote && _trialResult.Remote && _trialFailure == TrialFailure::None)
        _trialFailure = TrialFailure::UnexpectedCrossGpuWork;
    if (!_manualPlacement)
    {
        const auto& placements = _placementSearch.Candidates();
        for (size_t i = 0; i < placements.size(); ++i)
        {
            const auto& placement = placements[i];
            const auto requested = _trial.Settings.Owners[i];
            const auto evidence = measurements.ActiveOwners.find(placement.Owner);
            const auto useful = measurements.UsefulOwners.find(placement.Owner);
            auto effective = -1;
            if (evidence != measurements.ActiveOwners.end())
            {
                _trialResult.MixedOwners |= evidence->second.size() > 1;
                for (const auto device : evidence->second)
                {
                    if (device && useful != measurements.UsefulOwners.end() && useful->second.count(device) &&
                        (effective < 0 || int(device - 1) == requested))
                        effective = int(device - 1);
                }
            }
            _trialResult.Settings.Owners[i] = effective;
            if (effective != requested && evidence != measurements.ActiveOwners.end())
                _trialResult.EquivalentInactiveOwners = false;
            const auto key = std::filesystem::path(placement.Variable).u8string();
            TrialField(key + ".RequestedOwner", std::to_string(requested));
            TrialField(key + ".EffectiveOwner", std::to_string(effective));
            if (!placement.Modes.empty())
            {
                const auto sync = _trial.Settings.Sync[i];
                TrialField(key + ".RequestedSync", sync < 0 ? "local" : std::to_string(sync));
                TrialField(key + ".EffectiveSync", effective < 0 ? "local" : std::to_string(sync));
            }
            if (evidence == measurements.ActiveOwners.end())
                TrialField(key + ".PlacementStatus", placement.Owner.compare(0, 18, "Local shadow page ") == 0 ?
                    "empty page" : "inactive");
            else
            {
                for (const auto device : evidence->second)
                    TrialField(key + ".ObservedOwner", pipeline.BenchmarkSubmissions().AdapterLabel(device));
                TrialField(key + ".PlacementStatus", requested >= 0 && effective < 0 ?
                    (evidence->second.count(0) ? "GPU0 fallback" : "remote result had no observed consumer") :
                    evidence->second.size() > 1 ? "mixed owners" : "confirmed");
            }
        }
        _trialResult.Settings = _placementSearch.EffectiveConfig(std::move(_trialResult.Settings));
    }
    if (_trial.PlacementRecheck) _trialResult.CommonPlacementsConsumed = PlacementPublicationsConsumed();
    _trialResult.ExtraPlacementsConsumed = !_trialResult.ExtraWindowFrameMs.empty() &&
        std::all_of(_extraPlacementsSeen.begin(), _extraPlacementsSeen.end(), [](bool seen) { return seen; });
    _trialResult.CoveredExtraWindows = !_trial.Full && _trialCompletedPasses == _placementWindows.size();
    _trialResult.Fps = measurements.PrimarySeconds > 0 ? measurements.PrimaryFrames / measurements.PrimarySeconds : 0;
    _trialResult.P95 = measurements.FullP95;
    _trialResult.ThresholdFps = measurements.Seconds > 0 ? measurements.Frames / measurements.Seconds : 0;
    if (!measurements.PrimaryIntervals.empty())
    {
        _trialResult.P95 = BistroBenchmarkData::MeasureP95(measurements.PrimaryIntervals);
        const double target = 1000. / BistroPlacement::TargetFps[_placementProfile];
        const auto slowFrames = std::count_if(measurements.PrimaryIntervals.begin(), measurements.PrimaryIntervals.end(),
            [target](double ms) { return ms > target; });
        _trialResult.OverTargetPct = 100. * slowFrames / measurements.PrimaryIntervals.size();
    }
    if (_trialFailure == TrialFailure::None && _trialResult.Fps <= 0) _trialFailure = TrialFailure::NoRenderedSamples;
    if (_trialFailure == TrialFailure::None && !_manualPlacement && measurements.Freshness.Missed[_placementProfile])
        _trialFailure = TrialFailure::ReflectionDeadlineMissed;
    if (!_manualPlacement) ReportPlacementEvidence(pipeline);
    if (_trial.Comparison && _trialFailure == TrialFailure::None &&
        (_trial.Settings.Owners != _trialResult.Settings.Owners || _trial.Settings.Sync != _trialResult.Settings.Sync))
        TrialField("ComparisonEligibility", "effective placement differs from requested layout");
    _trialResult.Valid = _trialFailure == TrialFailure::None;
    if (!_manualPlacement || _trialResult.Valid)
    {
        TrialField("FPS", RunJournal::Number(_trialResult.Fps));
        if (_trialWindowCount > _windows.size())
            TrialField("FPSWithThresholdRecheck", RunJournal::Number(_trialResult.ThresholdFps));
        TrialField("P95ms", RunJournal::Number(_trialResult.P95));
        if (_trialResult.OverTargetPct)
            TrialField("OverTargetPct", RunJournal::Number(*_trialResult.OverTargetPct));
    }
    WritePlacementTrialReport(pipeline, _trialResult.Valid ? "measured" : ReasonText(_trialFailure));
    if (!_manualPlacement && !_placementSearch.RemotePhase())
        Log::Info("BistroBenchmark", "SingleGPU ", BistroPlacement::ProfileName[_placementProfile], " trial ", _trial.Id,
            "; effective output=", _trialResult.Output.first, "x", _trialResult.Output.second,
            "; render=", _trialResult.Render.first, "x", _trialResult.Render.second,
            "; measured FPS=", _trialResult.ThresholdFps, "; status=", _trialResult.Valid ? "measured" : ReasonText(_trialFailure));
    if (_manualPlacement)
    {
        Finish(world, console, pipeline, _trialResult.Valid ? "completed" : ReasonText(_trialFailure), {}, 0,
            _trialResult.Valid ? Outcome::Completed : Outcome::Failed);
        return;
    }
    _trialResult.PassId = _trialLastPass;
    if (_trialResult.Valid && !_trialResult.Reused && !_trialResult.MixedOwners && !_trial.InspectImage && _trialLastPass)
        _livePlacement = _trialResult.Settings;
    if (_trialResult.Valid && !_trialResult.Reused)
        _placementSearch.ObserveTransferLayout(_trialResult.Settings, _trialResult.Render, _trialResult.PresentOwner);
    _placementSearch.Record(_trial, _trialResult, _journal, _trialFailure, _trialExtraStart != Clock::time_point{});
    if (auto references = _placementSearch.TakeReferenceUpdate())
        _store.SaveReferences(_measurementConditions, _placementProfile, std::move(*references));
    _store.Publish(_journal);
    if (_calibrating)
    {
        _calibrating = false;
        if (std::any_of(_placementWindows.begin(), _placementWindows.end(), [](const auto& window) { return !window.Restore; }))
        {
            Finish(world, console, pipeline, "incomplete route checkpoints", {}, 0, Outcome::Failed);
            return;
        }
        BeginNextPlacementPhase(world, console, pipeline);
        return;
    }
    NextPlacementTrial(world, console, pipeline);
}

std::vector<BistroBenchmarkData::Field> BistroBenchmark::PlacementObservations(const BistroRenderPipeline& pipeline,
    const TrialMeasurements& measurements, const decltype(TrialMeasurements::Activity)& activity) const
{
    std::vector<BistroBenchmarkData::Field> fields;
    if (activity[size_t(BistroPlacement::TechniqueId::Particles)])
        fields.push_back({"ParticlePopulation", std::to_string(_trialParticlePopulation)});
    const auto& submissions = pipeline.BenchmarkSubmissions();
    for (const auto& [name, owners] : measurements.ActiveOwners)
        for (const auto owner : owners) fields.push_back({name, submissions.AdapterLabel(owner)});
    for (size_t i = 0; i < activity.size(); ++i)
    {
        if (!activity[i]) continue;
        const auto& technique = _launch.Level->Techniques[i];
        std::string level = "On";
        if (technique.Quality)
        {
            if (_manualPlacement)
            {
                const auto found = std::find_if(_trialRequested.begin(), _trialRequested.end(), [&](const auto& entry) {
                    return entry.first == technique.Quality;
                });
                if (found != _trialRequested.end()) level = found->second;
            }
            else level = std::to_string(_placementSearch.QualityValue(i, _trialResult.Settings.Levels[i]));
        }
        fields.push_back({"ActiveTechnique", technique.Pass});
        fields.push_back({"ActiveTechniqueLevel", std::string(technique.Pass) + "=" + level});
        fields.push_back({"Technique." + std::to_string(size_t(technique.Id)) + ".Level", std::move(level)});
    }
    for (const auto& pass : measurements.Passes) fields.push_back({"ActivePass", pass});
    for (const auto& [role, adapter, consumer] : measurements.Publications)
        fields.push_back({"ConsumedRemotePublication", role + " @ " + submissions.AdapterLabel(adapter) + " -> " + consumer});
    return fields;
}

void BistroBenchmark::WritePlacementTrialReport(BistroRenderPipeline& pipeline, std::string_view status)
{
    const auto finishedAt = Clock::now();
    TrialField("WallSeconds", RunJournal::Number(Seconds(_trialStarted, finishedAt)));
    if (_trialExtraStart != Clock::time_point{} && finishedAt > _trialExtraStart)
        TrialField("BudgetSource", "released upscaler reserve");
    auto& measurements = _trialMeasurements;
    const auto& submissions = pipeline.BenchmarkSubmissions();
    if (!_trialConfig.empty())
    {
        TrialField("EffectivePostDevice", _trialResult.PostDevice);
        TrialField("EffectivePresentDevice", _trialResult.PresentDevice);
        TrialField("EffectiveImageMode", BistroPlacement::ImageModeName(
            BistroPlacement::ReconstructionMode(int(_trialProvider), _trial.Settings.Preset)));
        if (_trialResult.Output.first && _trialResult.Output.second)
            TrialField("InternalScale", RunJournal::Number(double(_trialResult.Render.first) / _trialResult.Output.first) +
                " x " + RunJournal::Number(double(_trialResult.Render.second) / _trialResult.Output.second));
    }
    if (_manualPlacement && _trialCompletedPasses)
    {
        TrialField("PlacementEvidenceScope", "measured route frames");
    }
    for (const auto& field : PlacementObservations(pipeline, measurements, _trialResult.Activity))
        TrialField(field.Name, field.Value);
    if (_trialResult.ShadowTexels)
        TrialField("MeanLocalShadowTexels", RunJournal::Number(*_trialResult.ShadowTexels));
    constexpr std::array transferNames{"PostSceneInputBytes", "PostHUDBytes", "PostInspectorBytes", "PostReturnBytes"};
    if (!_manualPlacement)
        for (size_t i = 0; i < transferNames.size(); ++i)
            TrialField(transferNames[i], std::to_string(measurements.TransferBytes[i]));
    if (_trialLastPass) TrialField("LastPassId", std::to_string(_trialLastPass));
    TrialField("CompletedPasses", std::to_string(_trialCompletedPasses));
    const auto requiredPasses = _trial.Full ? 1u : _trialWindowCount - (_trial.PlacementRecheck ? _windows.size() : 0);
    TrialField("Partial", _trialCompletedPasses < requiredPasses ? "true" : "false");
    if (_trial.InspectImage)
    {
        TrialField("SdkCheckSeconds", RunJournal::Number(SecondsSince(_trialStarted)));
        TrialField("ReconstructionFrameVerified", _trialSdkFrameVerified ? "true" : "false");
    }
    TrialField("FailureCode", std::to_string(unsigned(_trialFailure)));
    TrialField("Status", status);
    if (_trial.HasTransferEstimate) TrialField("TransferBudget.Outcome", status);
    _trialPending = false;
}

BistroBenchmarkData::TrialWindow BistroBenchmark::PlacementLegTiming(Clock::time_point now) const
{
    const auto start = _window.Id ? _placementLegStarted : _trialStarted;
    const double warmup = std::clamp(_elapsed, 0., LegWarmup());
    return {_trial.Id, _window.Id, _window.Role, _window.Begin, _window.End, _window.Weight,
        std::max(0., Seconds(start, now) - _elapsed), warmup, std::max(0., _elapsed - warmup), _reusedPass,
        _window.Role == WindowRole::FullRoute ? "Full route" : SectionName(Section(_window.Begin))};
}

void BistroBenchmark::RecordTransferRetirement(Clock::time_point now, bool retired)
{
    if (!_transferRetirementStarted) return;
    _journal.Config("TransferCalibration.RetirementSeconds", RunJournal::Number(Seconds(*_transferRetirementStarted, now)));
    _journal.Config("TransferCalibration.RetirementStatus", retired ? "completed" : "completion not observed before the run ended");
    _transferRetirementStarted.reset();
    // Native preparation starts after the retired copies. The stage deadline still counts the full wait.
    _trialStarted = (std::max)(_trialStarted, now);
    _placementLegStarted = (std::max)(_placementLegStarted, now);
}

bool BistroBenchmark::CheckPlacementDeadline(World& world, ConsoleModule& console, BistroRenderPipeline& pipeline, Clock::time_point now)
{
    if (_stage != Stage::Placement || _manualPlacement) return false;
    if (now >= _placementDeadline)
    {
        Finish(world, console, pipeline, "placement budget exhausted");
        return true;
    }
    if (_trial.InspectImage && !_legDone)
    {
        _trialSdkFrameVerified = _trialFailure == TrialFailure::None && _placementPreparationFence &&
            pipeline.BenchmarkSubmissions().Complete(_placementPreparationFence);
        _legDone = _trialSdkFrameVerified || _trialFailure != TrialFailure::None;
    }

    const bool postOwnerBudget = UsesPostOwnerBudget();
    const bool comparing = _trial.Comparison && !_trial.Reference;
    auto deadline = comparing ? _comparisonDeadline : _phaseDeadline;
    if (postOwnerBudget)
    {
        const auto& budget = _comparisonBudgets.at(_trial.Settings.Owners[BistroPlacement::Post]);
        const auto ownerEnd = budget.Started + std::chrono::ceil<Clock::duration>(
            std::chrono::duration<double>(_comparisonBudgetPerGpu - budget.Spent));
        const auto reserved = _trial.InspectImage ? PlacementProbeAndFullReserve() + FinishReserve : PlacementFullReserve();
        deadline = std::min(ownerEnd, _placementDeadline - std::chrono::ceil<Clock::duration>(
            std::chrono::duration<double>(reserved + _primaryPostReserveSeconds)));
    }
    const bool stalled = !_trial.InspectImage && _placementSearch.RemotePhase() &&
        !_placementInitialProbesReady && Seconds(_placementLegStarted, now) >= PlacementProbeCost();
    // Budget the handoff from discovery to the FPS probe, or from the FPS probe to the full route.
    const double reserve = postOwnerBudget ? 0 : _trial.InspectImage ? PlacementProbeAndFullReserve() + FinishReserve :
        _trial.Full && !_placementSearch.ReservesAnotherFinal(_trial) ? 0 : PlacementFullReserve();
    const auto placementReserve = reserve + (postOwnerBudget ? 0. : _primaryPostReserveSeconds);
    if (!stalled && Seconds(now, deadline) > placementReserve) return false;

    if (!stalled && !postOwnerBudget && !_calibrating && !_trial.InspectImage && !_trial.Comparison && !_imageOwnerActive &&
        _trialFailure == TrialFailure::None)
    {
        std::optional<int> present;
        if (_placementSearch.SingleStageConfirmation())
            present = _trial.PrimaryPostControl ? -1 : _placementSearch.ExtraPresentOwner(_trial.Settings);
        if ((!present || _trialConfig.empty() || _trialResult.PresentOwner == *present) &&
            TryUsePlacementExtra(now, placementReserve, &_trial.Settings))
        {
            if (present) _trial.ExpectedPresentOwner = present;
            return false;
        }
    }

    if (_trial.InspectImage && _legDone)
    {
        CompletePlacementLeg(world, console, pipeline);
        return true;
    }

    _trialFailure = stalled ? TrialFailure::RemotePublicationStalled : _trial.InspectImage ? TrialFailure::SdkBudget :
        (_trial.Full || postOwnerBudget) ? TrialFailure::MeasurementBudget : TrialFailure::FullRouteReserve;
    if (_calibrating)
    {
        const auto* reason = "Native calibration exhausted its budget before the reserved full-route confirmation";
        _journal.Config("PlacementStage.0.NativeStatus", reason);
        Finish(world, console, pipeline, reason, {}, 0, Outcome::Failed);
        return true;
    }
    CompletePlacementLeg(world, console, pipeline);
    return true;
}

bool BistroBenchmark::GroupPlacementByImage() const
{
    return _placementProfile == BistroPlacement::Quality && _launch.AllowUpscalers && _placementStages.size() > 1;
}

bool BistroBenchmark::IsLivePlacementLeader(bool upscaled) const
{
    const auto* leader = _placementSearch.ModeLeader(upscaled);
    return leader && _livePlacement && *_livePlacement == leader->Settings;
}

void BistroBenchmark::BeginPlacementStage()
{
    const auto prefix = "PlacementStage." + std::to_string(_placementStage) + ".";
    if (_placementStage == 0)
    {
        _journal.Config(prefix + "CarryInSeconds", RunJournal::Number(_stageCarry));
        _journal.Config(prefix + "AvailableSeconds", RunJournal::Number(_stageBaseSeconds + _stageCarry));
    }
    if (_placementStage == 1 && !BistroPlacement::IsUpscaled(_placementPhase))
        _journal.Config("MultiGPUStartSeconds", RunJournal::Number(SecondsSince(_started)));
}

std::string BistroBenchmark::PlacementPhasePrefix(size_t stage) const
{
    return "PlacementStage." + std::to_string(stage) +
        (BistroPlacement::IsUpscaled(_placementPhase) ? ".Upscaled" : ".Native");
}

void BistroBenchmark::ClosePlacementPhase()
{
    if (_phaseStarted == Clock::time_point{}) return;
    const auto now = Clock::now();
    const double wall = Seconds(_phaseStarted, now);
    const double extra = _phaseExtraStart == Clock::time_point{} ? 0. : std::max(0., Seconds(_phaseExtraStart, now));
    const double spent = std::max(0., wall - _phaseComparisonSeconds - extra);
    const auto prefix = PlacementPhasePrefix(_placementStage);
    _journal.Config(prefix + "SpentSeconds", RunJournal::Number(spent));
    _journal.Config(prefix + "ComparisonSeconds", RunJournal::Number(_phaseComparisonSeconds));
    if (_phaseExtraStart != Clock::time_point{})
    {
        _extraPlacementSpent += extra;
        _journal.Config(prefix + ".ExtraPlacementSpentSeconds", RunJournal::Number(extra));
        _journal.Config("ExtraPlacementSpentSeconds", RunJournal::Number(_extraPlacementSpent));
    }
    _stageSpent += spent;
    _phaseComparisonSeconds = 0;
    _phaseStarted = _phaseExtraStart = {};
}

void BistroBenchmark::AdvancePlacementPhase()
{
    const bool won = _placementSearch.StageWon();
    const bool reuseControl = _placementSearch.CanReuseStageControl();
    const bool canProbe = _placementSearch.CanProbePlacements();
    const bool lost = !won && _placementSearch.StageHasMeasuredFinal();
    const auto prefix = PlacementPhasePrefix(_placementStage);
    ClosePlacementPhase();
    _placementSearch.EndPhase(_journal, prefix);
    const bool upscaled = BistroPlacement::IsUpscaled(_placementPhase);
    if (upscaled) ReleaseComparisonBudget(_placementStages[_placementStage]);
    if (_placementPhase == SearchPhase::RemoteUpscaled)
    {
        for (size_t stage = _placementStage + 1; stage < _placementStages.size(); ++stage)
            ReleaseComparisonBudget(_placementStages[stage]);
        _placementStage = _placementStages.size();
        return;
    }
    if (_placementStage == 0)
    {
        if (_launch.AllowUpscalers && !upscaled)
        {
            if (GroupPlacementByImage())
            {
                // Keep the remaining local budget for the Single GPU Upscaled reference.
                _localNativeSpent = _stageSpent;
                _stageSpent = 0;
                _remoteBudget = _stageBaseSeconds * (_placementStages.size() - 1);
                _remoteModeBudget = _remoteBudget / 2.;
                _placementStage = 1;
                _placementPhase = SearchPhase::RemoteNative;
                BeginPlacementStage();
                return;
            }
            _placementPhase = SearchPhase::LocalUpscaled;
            return;
        }
        _stageCarry = std::max(0., _stageBaseSeconds - _stageSpent);
        ++_placementStage;
        _journal.Config("PlacementStage.0.CarryOutSeconds", RunJournal::Number(
            _placementStage < _placementStages.size() ? _stageCarry : 0.));
        if (_placementStage >= _placementStages.size())
        {
            _journal.Config("PlacementStage.0.UnusedSeconds", RunJournal::Number(_stageCarry));
            return;
        }
        if (GroupPlacementByImage())
            _remoteModeBudget += _stageCarry;
        else
        {
            _remoteBudget = _stageBaseSeconds * (_placementStages.size() - 1) + _stageCarry;
            _remoteModeBudget = _remoteBudget / (_launch.AllowUpscalers ? 2. : 1.);
        }
        if (upscaled && !_placementSearch.HasUpscaledReference())
            for (size_t stage = 1; stage < _placementStages.size(); ++stage)
            {
                const auto owner = _placementStages[stage];
                _journal.Config("ReconstructionOwner." + std::to_string(owner) + ".Status",
                    "comparison skipped without a confirmed Single GPU Upscaled reference");
                ReleaseComparisonBudget(owner);
            }
        _stageSpent = 0;
        _placementPhase = GroupPlacementByImage() ? SearchPhase::RemoteUpscaled : SearchPhase::RemoteNative;
        BeginPlacementStage();
        return;
    }

    const auto remaining = std::max(0., std::min(_remoteModeBudget - _stageSpent,
        Seconds(Clock::now(), _placementDeadline)));
    _journal.Config(prefix + ".RemainingSeconds", RunJournal::Number(remaining));
    const bool hotControl = _placementProfile != BistroPlacement::Quality || IsLivePlacementLeader(false);
    const auto nextStageReserve = PlacementStageMinimum(reuseControl && hotControl);
    const bool hasNextStage = canProbe && !lost && _placementStage + 1 < _placementStages.size();
    const auto withExtra = std::min(remaining + AvailablePlacementExtra(), Seconds(Clock::now(), _placementDeadline));
    if (hasNextStage && withExtra >= nextStageReserve)
    {
        ++_placementStage;
        BeginPlacementStage();
        return;
    }
    for (size_t stage = _placementStage + 1; stage < _placementStages.size(); ++stage)
    {
        const auto skipped = PlacementPhasePrefix(stage);
        _journal.Config(skipped + ".Status", lost ? "skipped: faster adapter lost the full-route comparison" :
            !canProbe ? "skipped: no comparable control for the confirmed layout" :
            "skipped: insufficient time for a probe and full-route confirmation");
        _journal.Config(skipped + ".RemainingSeconds", RunJournal::Number(remaining));
    }
    if (_launch.AllowUpscalers && !upscaled)
    {
        _remoteModeBudget = std::max(0., _remoteBudget - _stageSpent);
        if (GroupPlacementByImage())
        {
            _stageSpent = _localNativeSpent;
            _placementPhase = SearchPhase::LocalUpscaled;
            _placementStage = 0;
            return;
        }
        _stageSpent = 0;
        _placementPhase = SearchPhase::RemoteUpscaled;
        _placementStage = 1;
        BeginPlacementStage();
    }
    else _placementStage = _placementStages.size();
}

void BistroBenchmark::BeginNextPlacementPhase(World& world, ConsoleModule& console, BistroRenderPipeline& pipeline,
    bool firstProbe)
{
    while (_placementStage < _placementStages.size() && Clock::now() < _placementDeadline)
    {
        const auto now = Clock::now();
        const bool upscaled = BistroPlacement::IsUpscaled(_placementPhase);
        if (_phaseStarted == Clock::time_point{}) _phaseStarted = now;
        const bool remote = _placementStage != 0;
        const auto peer = _placementStages[_placementStage];
        const bool reuseControl = !remote || _placementProfile != BistroPlacement::Quality || IsLivePlacementLeader(upscaled);
        const bool active = _placementSearch.BeginPhase(_placementPhase, peer, _journal, reuseControl);
        const auto available = remote ? _remoteModeBudget : _stageBaseSeconds;
        auto budget = std::max(0., remote || upscaled ? available - _stageSpent :
            available / (_launch.AllowUpscalers ? 2. : 1.));
        if (_placementPhase == SearchPhase::RemoteNative)
        {
            const auto minimum = PlacementStageMinimum(_placementSearch.HasStageControl());
            const auto remainingStages = _placementStages.size() - _placementStage;
            budget = std::min(budget, std::max(minimum, budget / remainingStages));
            const auto extra = AvailablePlacementExtra();
            _nativeStageExtraBudget = std::min(extra, std::max(minimum - budget, extra / remainingStages));
        }
        if (_placementPhase == SearchPhase::LocalNative)
            budget = std::min(available, std::max(budget, Seconds(_phaseStarted, now) +
                (firstProbe ? PlacementProbeAndFullReserve() : PlacementFullReserve())));
        _phaseDeadline = std::min(_placementDeadline, _phaseStarted +
            std::chrono::ceil<Clock::duration>(std::chrono::duration<double>(budget)));
        const auto prefix = PlacementPhasePrefix(_placementStage);
        _journal.Config(prefix + "BudgetSeconds", RunJournal::Number(budget));
        if (!active)
        {
            _journal.Config(prefix + "Status", "no confirmed anchor");
            AdvancePlacementPhase();
            continue;
        }
        _imageOwnerActive = upscaled && !remote && _placementSearch.BeginImageSearch(peer);
        if (firstProbe && _placementPhase == SearchPhase::LocalNative)
            BeginPlacementTrial(world, console, pipeline, _trial);
        else
            NextPlacementTrial(world, console, pipeline, now);
        return;
    }
    Finish(world, console, pipeline, "placement search finished");
}

void BistroBenchmark::WritePlacementBudget()
{
    const auto base = _stageBaseSeconds * _placementStages.size();
    _journal.Config("BaseBudgetSeconds", RunJournal::Number(base));
    const auto extra = _comparisonBudgetPerGpu * _comparisonBudgets.size();
    _journal.Config("ReconstructionBudgetPerGpuSeconds", RunJournal::Number(_comparisonBudgetPerGpu));
    _journal.Config("ReconstructionBudgetSeconds", RunJournal::Number(extra));
    _journal.Config("BudgetSeconds", RunJournal::Number(base + extra));
    for (const auto& [owner, entry] : _comparisonBudgets)
        _journal.Config("ReconstructionOwner." + std::to_string(owner) + ".AllocatedSeconds", RunJournal::Number(_comparisonBudgetPerGpu));
}

void BistroBenchmark::ReleaseComparisonBudget(int owner)
{
    auto& entry = _comparisonBudgets.at(owner);
    if (std::exchange(entry.Released, true)) return;
    const auto prefix = "ReconstructionOwner." + std::to_string(owner) + ".";
    const double remaining = std::clamp(_comparisonBudgetPerGpu - entry.Spent, 0., _comparisonBudgetPerGpu);
    _releasedComparisonSeconds += remaining;
    _journal.Config(prefix + "SpentSeconds", RunJournal::Number(entry.Spent));
    _journal.Config(prefix + "UnusedSeconds", RunJournal::Number(remaining));
    _journal.Config(prefix + "ReleasedSeconds", RunJournal::Number(remaining));
}

double BistroBenchmark::AvailablePlacementExtra() const
{
    return std::max(0., _releasedComparisonSeconds - _extraPlacementSpent);
}

bool BistroBenchmark::TryUsePlacementExtra(Clock::time_point now, double required,
    const BistroPlacement::Config* inFlight)
{
    const auto baseEnd = _phaseExtraStart == Clock::time_point{} ? _phaseDeadline : _phaseExtraStart;
    if (inFlight && !_placementSearch.CanContinueWithExtra(*inFlight)) return false;

    const auto nextProbeReserve = PlacementProbeAndFullReserve() + _primaryPostReserveSeconds;
    if (_placementPhase == SearchPhase::RemoteUpscaled && Seconds(now, baseEnd) < nextProbeReserve)
    {
        // The Upscaled base can no longer pay for a probe. Release unused SDK time for placement.
        for (size_t stage = _placementStage; stage < _placementStages.size(); ++stage)
            ReleaseComparisonBudget(_placementStages[stage]);
    }
    auto extra = AvailablePlacementExtra();
    if (_placementPhase == SearchPhase::RemoteNative)
        extra = std::min(extra, _nativeStageExtraBudget);
    const auto extraEnd = std::min(_placementDeadline, baseEnd + std::chrono::ceil<Clock::duration>(
        std::chrono::duration<double>(extra)));
    if (extraEnd <= baseEnd || extraEnd <= _phaseDeadline || Seconds(now, extraEnd) < required) return false;

    _phaseExtraStart = baseEnd;
    _phaseDeadline = extraEnd;
    if (inFlight) _trialExtraStart = baseEnd;
    else if (!_placementSearch.ExtraPlacementActive()) _placementSearch.BeginExtraPlacement(_journal);
    _journal.Config(PlacementPhasePrefix(_placementStage) + ".ExtraPlacementBudgetSeconds",
        RunJournal::Number(Seconds(baseEnd, extraEnd)));
    return true;
}

void BistroBenchmark::SettlePlacementComparison(bool interrupted)
{
    if (_comparisonDeadline != Clock::time_point{})
    {
        const auto now = Clock::now();
        const auto owner = _placementSearch.ImageOwner();
        auto& entry = _comparisonBudgets.at(owner);
        entry.Spent = Seconds(entry.Started, now);
        _phaseComparisonSeconds += entry.Spent;
        _phaseDeadline = std::min(_placementDeadline, _phaseDeadline + (now - entry.Started));
        _comparisonDeadline = {};
        if (!interrupted) ReleaseComparisonBudget(owner);
    }
    if (!interrupted) return;
    if (_trialPending || _placementSearch.Comparing()) _placementSearch.InterruptComparison(_journal, _trial);
    for (const auto& [owner, entry] : _comparisonBudgets)
        if (!entry.Released)
        {
            const auto prefix = "ReconstructionOwner." + std::to_string(owner) + ".";
            _journal.Config(prefix + "SpentSeconds", RunJournal::Number(entry.Spent));
            _journal.Config(prefix + "UnusedSeconds", RunJournal::Number((std::max)(0., _comparisonBudgetPerGpu - entry.Spent)));
        }
}

void BistroBenchmark::AccountPostOwnerTrial(Clock::time_point now)
{
    if (!UsesPostOwnerBudget()) return;
    const auto owner = _trial.Settings.Owners[BistroPlacement::Post];
    auto& budget = _comparisonBudgets.at(owner);
    const auto started = std::exchange(budget.Started, Clock::time_point{});
    if (started == Clock::time_point{}) return;
    const auto elapsed = now - started;
    budget.Spent += Seconds(started, now);
    _phaseComparisonSeconds += Seconds(started, now);
    _phaseDeadline = std::min(_placementDeadline, _phaseDeadline + elapsed);
}

void BistroBenchmark::ConfirmPlacementFinalist(World& world, ConsoleModule& console, BistroRenderPipeline& pipeline,
    const BistroPlacement::Result& finalist)
{
    _primaryPostReserveSeconds = 0;
    if (_placementSearch.NeedsPrimaryPostControl(finalist))
    {
        const auto now = Clock::now();
        const auto probeAndFull = PlacementProbeAndFullReserve();
        const bool canProbe = Seconds(now, _phaseDeadline) >= probeAndFull ||
            (_placementSearch.CanContinueWithExtra(finalist.ConfirmationSettings) && TryUsePlacementExtra(now, probeAndFull));
        const auto primaryGrid = [&](int provider, int preset) {
            return QuerySdkRenderSize(pipeline.BenchmarkSubmissions().Device(0),
                GDX12UpscalerProvider(provider), GDX12UpscalerQuality(preset), finalist.Output.first, finalist.Output.second);
        };
        if (auto trial = _placementSearch.NextPrimaryPostControl(finalist, primaryGrid, _journal, canProbe))
        {
            BeginPlacementTrial(world, console, pipeline, std::move(*trial));
            return;
        }
        if (!canProbe && _placementSearch.NeedsPrimaryPostControl(finalist))
            _journal.TrialField(finalist.Id, "PrimaryPostControl", "insufficient time for the control and full route");
    }
    const auto now = Clock::now();
    const auto fullCost = PlacementFullCost();
    if (Seconds(now, _phaseDeadline) >= fullCost || TryUsePlacementExtra(now, fullCost, &finalist.ConfirmationSettings))
    {
        BeginPlacementTrial(world, console, pipeline, _placementSearch.Confirm(finalist));
        return;
    }
    _journal.Config(PlacementPhasePrefix(_placementStage) + ".FinalStatus", "final confirmation skipped by budget");
    AdvancePlacementPhase();
    BeginNextPlacementPhase(world, console, pipeline);
}

void BistroBenchmark::NextPlacementTrial(World& world, ConsoleModule& console, BistroRenderPipeline& pipeline,
    Clock::time_point now)
{
    _primaryPostReserveSeconds = 0;
    const bool inBase = !_placementSearch.ExtraPlacementActive();
    if (inBase && _phaseExtraStart != Clock::time_point{})
    {
        // Extending one trial does not switch the queue to the rules for extra time.
        _phaseDeadline = _phaseExtraStart;
        if (now <= _phaseDeadline) _phaseExtraStart = {};
    }
    const double fullCost = PlacementFullCost();
    const double fullReserve = PlacementFullReserve();
    const double probeAndFull = PlacementProbeAndFullReserve();
    const double inspectAndMeasure = probeAndFull + SdkCheckCost + FinishReserve;
    const auto start = [&](BistroPlacement::Trial trial)
    {
        BeginPlacementTrial(world, console, pipeline, std::move(trial));
    };
    const auto advance = [&] {
        AdvancePlacementPhase();
        BeginNextPlacementPhase(world, console, pipeline);
    };
    if (_placementSearch.RemotePhase() && !_placementSearch.CanProbePlacements())
    {
        const double reserve = _placementProfile == BistroPlacement::Quality ? PlacementStageMinimum(false) : probeAndFull;
        if (_placementSearch.StageControlPending() && Seconds(now, _phaseDeadline) < reserve)
            TryUsePlacementExtra(now, reserve);
        if (auto control = _placementSearch.NextStageControl(_journal, Seconds(now, _phaseDeadline) >= reserve))
            start(std::move(*control));
        else
            advance();
        return;
    }
    if (_placementSearch.SingleStageConfirmation())
    {
        if (_placementSearch.StageFinalIssued())
        {
            if (const auto* local = _placementSearch.PendingPrimaryPostFull(_trial))
            {
                if (Seconds(now, _phaseDeadline) >= fullCost || TryUsePlacementExtra(now, fullCost, &local->ConfirmationSettings))
                {
                    start(_placementSearch.Confirm(*local));
                    return;
                }
                _journal.TrialField(local->Id, "PrimaryPostControl", "kept the existing Single GPU full route: insufficient time for a matched full route");
            }
            advance();
            return;
        }
        if (_placementProfile == BistroPlacement::Performance && _placementSearch.RemoteUpscaled())
            if (const auto* finalist = _placementSearch.FinalStageChallenger(false))
            {
                // Keep one full route for MGPU and time to measure the local control at the same resolution.
                if (_placementSearch.NeedsPrimaryPostControl(*finalist))
                    _primaryPostReserveSeconds = PlacementProbeCost() + fullCost;
                const double nextProbeAndFinals = probeAndFull + _primaryPostReserveSeconds;
                if (_trial.PrimaryPostControl || (_primaryPostReserveSeconds > 0 && Seconds(now, _phaseDeadline) < nextProbeAndFinals &&
                    !(_placementSearch.CanContinueWithExtra(finalist->ConfirmationSettings) && TryUsePlacementExtra(now, nextProbeAndFinals))))
                {
                    ConfirmPlacementFinalist(world, console, pipeline, *finalist);
                    return;
                }
            }
        if (_placementSearch.PendingNativeHybrid())
        {
            if (Seconds(now, _phaseDeadline) >= probeAndFull ||
                (_placementSearch.PendingNativeHybrid(true) && TryUsePlacementExtra(now, probeAndFull)))
            {
                if (auto trial = _placementSearch.NextNativeHybridProbe(_journal))
                {
                    start(std::move(*trial));
                    return;
                }
            }
            else
                _journal.Config("PlacementDecision", "Native MGPU preset with Upscaled reconstruction skipped: insufficient time for a probe and full route");
        }
        if (!_trial.Full && Seconds(now, _phaseDeadline) < fullCost && _placementSearch.NativeHybridFinalist(true))
            TryUsePlacementExtra(now, fullCost);
        auto remaining = Seconds(now, _phaseDeadline);
        if (!_trial.Full && remaining >= fullCost)
            if (auto confirmation = _placementSearch.ConfirmNativeHybrid(remaining >= fullCost + fullReserve))
            {
                start(std::move(*confirmation));
                return;
            }
        const auto baseEnd = _phaseExtraStart == Clock::time_point{} ? _phaseDeadline : _phaseExtraStart;
        const auto postReserveAvailable = [&] {
            return _placementSearch.RemoteUpscaled() && !_placementSearch.ExtraPlacementActive() &&
                Seconds(now, baseEnd) >= fullReserve;
        };
        const auto fitsAdapterBudget = [&](const BistroPlacement::Trial& trial) {
            const auto& budget = _comparisonBudgets.at(trial.Settings.Owners[BistroPlacement::Post]);
            const double cost = trial.InspectImage ? SdkCheckCost : PlacementProbeCost();
            return !budget.Released && _comparisonBudgetPerGpu - budget.Spent >= cost;
        };
        if (const auto* promoted = _placementSearch.PendingWinningTransferProbe())
        {
            const bool canStart = promoted->PostComparison ?
                postReserveAvailable() && Seconds(now, _placementDeadline) >= probeAndFull && fitsAdapterBudget(*promoted) :
                remaining >= probeAndFull || (_placementSearch.PendingWinningTransferProbe(true) && TryUsePlacementExtra(now, probeAndFull));
            if (canStart)
            {
                if (auto trial = _placementSearch.NextWinningTransferProbe())
                {
                    start(std::move(*trial));
                    return;
                }
            }
            else
                _journal.TrialField(promoted->Id, "PlacementPriority", promoted->PostComparison ?
                    "promoted probe does not fit the Post adapter budget and full-route reserve" :
                    "insufficient placement time for the promoted probe and full route");
            remaining = Seconds(now, _phaseDeadline);
        }
        const bool canSearchAfterHotFull = remaining >= fullCost + probeAndFull;
        // The last full route belongs to the stage's best measured candidate after a paired comparison.
        if ((!_trial.Full || _trial.NativeHybrid) && remaining >= fullCost && (!_trial.PairedTransfer || canSearchAfterHotFull))
            if (auto confirmation = _placementSearch.ConfirmHotPlacement(_trial.Id,
                canSearchAfterHotFull, _trial.WinningTransferSource))
            {
                start(std::move(*confirmation));
                return;
            }
        const bool canUsePostReserve = postReserveAvailable();
        const bool canInspect = canUsePostReserve && Seconds(now, _placementDeadline) >= inspectAndMeasure;
        const bool canCompare = canUsePostReserve && Seconds(now, _placementDeadline) >= probeAndFull;
        const auto recheckCost = PlacementSupplementalCost();
        const auto recheck = [&](double nextProbeCost) {
            const auto available = Seconds(Clock::now(), baseEnd) - fullReserve - _primaryPostReserveSeconds;
            return _placementSearch.NextPlacementRecheck(available, recheckCost, nextProbeCost, _journal);
        };
        if (!_placementSearch.SingleTransfersPending())
            if (auto trial = recheck(PlacementProbeCost()))
            {
                start(std::move(*trial));
                return;
            }
        while (auto trial = _placementSearch.NextFinalStageProbe(_journal, canInspect, remaining >= probeAndFull, canCompare))
        {
            if (trial->InspectImage || trial->PostComparison)
            {
                const auto owner = trial->Settings.Owners[BistroPlacement::Post];
                if (!fitsAdapterBudget(*trial))
                {
                    _journal.Config("ReconstructionOwner." + std::to_string(owner) + ".Status",
                        "SDK comparison limited by adapter budget");
                    if (trial->InspectImage) _placementSearch.RecordImageMode(*trial, std::nullopt, _journal);
                    else
                    {
                        _journal.TrialField(trial->Id, "Source", trial->Source);
                        _journal.TrialField(trial->Id, "Status", "SDK probe skipped by adapter budget");
                    }
                    continue;
                }
            }
            start(std::move(*trial));
            return;
        }
        if (auto trial = recheck(0))
        {
            start(std::move(*trial));
            return;
        }
        now = Clock::now();
        const auto initialDeadline = _phaseExtraStart == Clock::time_point{} ? _phaseDeadline : _phaseExtraStart;
        if (Seconds(now, initialDeadline) >= fullCost && Seconds(now, initialDeadline) < probeAndFull)
            if (const auto* finalist = _placementSearch.FinalStageChallenger(false);
                finalist && finalist != _placementSearch.FinalStageChallenger(true))
            {
                _placementSearch.ReportProbeBudget(_journal);
                ConfirmPlacementFinalist(world, console, pipeline, *finalist);
                return;
            }
        if (Seconds(now, _phaseDeadline) < probeAndFull && TryUsePlacementExtra(now, probeAndFull))
            if (auto trial = _placementSearch.NextFinalStageProbe(_journal, false, true, false))
            {
                start(std::move(*trial));
                return;
            }
        now = Clock::now();
        const bool finalNeedsExtra = Seconds(now, initialDeadline) < fullCost;
        if (Seconds(now, _phaseDeadline) < probeAndFull) _placementSearch.ReportProbeBudget(_journal);
        if (const auto* finalist = _placementSearch.FinalStageChallenger(finalNeedsExtra))
        {
            ConfirmPlacementFinalist(world, console, pipeline, *finalist);
            return;
        }
        else if (finalNeedsExtra && _placementSearch.FinalStageChallenger(false))
            _journal.Config(PlacementPhasePrefix(_placementStage) + ".FinalStatus",
                "remaining budget does not allow the finalist Post and Present layout");
        else if (const auto skipped = _placementSearch.StageFullMemorySkips())
            _journal.Config(PlacementPhasePrefix(_placementStage) + ".FinalStatus",
                "memory admission skipped " + std::to_string(skipped) + " full-route attempts before measurement");
        else _journal.Config(PlacementPhasePrefix(_placementStage) + ".FinalStatus",
            _placementSearch.StageBlockedBySharedBandwidth() ? "matching shared transport at capacity" :
            "no eligible measured finalist");
        advance();
        return;
    }
    if (_placementSearch.Comparing())
    {
        if (_comparisonDeadline == Clock::time_point{})
        {
            _comparisonBudgets.at(_placementSearch.ImageOwner()).Started = now;
            _comparisonDeadline = std::min(_placementDeadline,
                now + std::chrono::ceil<Clock::duration>(std::chrono::duration<double>(_comparisonBudgetPerGpu)));
        }
        const auto remaining = Seconds(now, _comparisonDeadline);
        if (auto trial = _placementSearch.NextComparisonTrial(_journal, remaining >= probeAndFull, remaining >= fullCost))
        {
            start(std::move(*trial));
            return;
        }
    }
    if (_comparisonDeadline != Clock::time_point{})
    {
        SettlePlacementComparison();
        now = Clock::now();
    }

    if (_imageOwnerActive)
    {
        now = Clock::now();
        const double remaining = Seconds(now, _phaseDeadline);
        if (auto trial = _placementSearch.NextImageTrial(_journal, remaining >= inspectAndMeasure,
            remaining >= probeAndFull, remaining >= fullCost))
        {
            start(std::move(*trial));
            return;
        }
        ReleaseComparisonBudget(_placementSearch.ImageOwner());
        _imageOwnerActive = false;
        _placementSearch.EndImageSearch();
    }
    if (_placementPhase == SearchPhase::LocalUpscaled)
    {
        AdvancePlacementPhase();
        BeginNextPlacementPhase(world, console, pipeline);
        return;
    }
    now = Clock::now();
    if (auto inspection = _placementSearch.InspectNative(Seconds(now, _phaseDeadline) >= inspectAndMeasure, _journal))
    {
        start(std::move(*inspection));
        return;
    }
    const double baseRemaining = Seconds(now, inBase ? _phaseDeadline : _phaseExtraStart);
    if (baseRemaining < probeAndFull)
    {
        if (inBase && _placementSearch.RemotePhase() && baseRemaining >= fullCost)
            if (const auto* finalist = _placementSearch.Finalist())
            {
                start(_placementSearch.Confirm(*finalist));
                return;
            }
        TryUsePlacementExtra(now, baseRemaining < fullCost ? fullCost : probeAndFull);
    }
    const double remaining = Seconds(now, _phaseDeadline);
    const bool canProbe = remaining >= probeAndFull;
    if (_placementSearch.HighFirst())
    {
        if (remaining >= fullCost)
            if (auto trial = _placementSearch.NextQualityTrial(_journal, canProbe))
            {
                start(std::move(*trial));
                return;
            }
    }
    else
    {
        if (remaining >= fullCost)
            if (auto confirmation = _placementSearch.PerformanceConfirmation(_journal))
            {
                start(std::move(*confirmation));
                return;
            }
        if (canProbe)
            if (auto probe = _placementSearch.NextProbe(_journal))
            {
                start(std::move(*probe));
                return;
            }
        if (remaining >= fullCost)
            if (const auto* finalist = _placementSearch.Finalist())
            {
                start(_placementSearch.Confirm(*finalist));
                return;
            }
    }
    if (!canProbe) _placementSearch.ReportProbeBudget(_journal);
    AdvancePlacementPhase();
    BeginNextPlacementPhase(world, console, pipeline);
}
