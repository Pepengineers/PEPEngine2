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
    _stageCarry = _stageSpent = 0;
    _fullRouteAttempts = 0;
    _phaseStarted = {};
    _placementWarmingUp = !manual;
    _placementSeenOnRoute = {};
    _transferRetirementStarted.reset();
    _reportedMeasuredPeers.clear();
    _trial = {};
    _placementWaitsOpen = false;
    if (!manual)
    {
        _placementSearch = SearchSettings().Create(_launch.Level->Techniques);
        BistroPlacement::RouteTiming timing{};
        timing.Warmup = _warmup;
        timing.Duration = Duration();
        timing.FinishReserve = FinishReserve;
        timing.LongestWindow = _maxProbeSeconds;
        static_assert(std::tuple_size_v<Windows> == std::tuple_size_v<decltype(timing.Primary)>);
        for (size_t i = 0; i < _windows.size(); ++i)
        {
            timing.Primary[i] = {_windows[i].Begin, _windows[i].End};
            timing.Supplemental[i] = {_extraWindows[i].Begin, _extraWindows[i].End};
        }
        _placementSearch->SetRouteTiming(timing);
        _journal.Config("Profile", BistroPlacement::ProfileName[_placementProfile]);
        Report("TargetFps", BistroPlacement::TargetFps[_placementProfile]);
        _journal.Config("MinimumFps", RunJournal::Number(BistroPlacement::Threshold[_placementProfile]));
        if (const auto limit = SearchSettings().MaximumP95) _journal.Config("MaximumP95ms", std::to_string(limit));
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
        _placementSearch->Start(console, _launch.Output, adapters, _multiGPU, fixedWaterSubsteps,
            render.UsesSkinningPoseRatePreset(), shadowNames, _journal, _launch.AllowUpscalers, std::move(preferredProviders),
            std::move(support));
        const auto local = LocalAdapters(console);
        patch.insert(patch.end(), local.begin(), local.end());
        const auto controlled = _placementSearch->ControlledSettings();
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
                conditions << ' ' << _placementSearch->QualityValue(technique, level);
        conditions << "\nparticle quality populations";
        for (auto level : {BistroPlacement::Off, BistroPlacement::Low, BistroPlacement::Medium, BistroPlacement::High, BistroPlacement::Epic})
            conditions << ' ' << _placementSearch->ParticlePopulation(level);
        auto renderConditions = RenderConfig(console);
        std::sort(renderConditions.begin(), renderConditions.end());
        _measurementDefaults.clear();
        _measurementDefaults.insert(renderConditions.begin(), renderConditions.end());
        for (const auto& [name, value] : patch) _measurementDefaults[name] = value;
        for (const auto& [name, value] : controlled)
            if (name != L"Render.Shadows.Sun.NearCascades") _measurementDefaults.erase(name);
        const auto controls = [](const auto& entries, const auto& name) {
            return std::any_of(entries.begin(), entries.end(), [&](const auto& entry) { return entry.first == name; });
        };
        for (const auto& [name, value] : renderConditions)
            if (name.compare(0, 14, L"App.Benchmark.") != 0 && !controls(patch, name) &&
                (!controls(controlled, name) || name == L"Render.Wind.Algorithm" || name == L"Render.Shadows.Sun.NearCascades"))
                conditions << '\n' << std::quoted(std::filesystem::path(name).u8string()) << ' ' << std::quoted(value);
        conditions << "\nstartup-scene probe windows";
        _measurementConditions = conditions.str();
        if (ReplaysDensity()) PreparePerformanceCheckpoints(world, pipeline);
        _trial = _placementSearch->InitialTrial(_memoryCheck);
        for (const auto& [name, value] : _placementSearch->Patch(_trial.Settings))
        {
            const auto existing = std::find_if(patch.begin(), patch.end(), [&](const auto& entry) { return entry.first == name; });
            // Save all search controls for restoration. The search admits its first probe like every later candidate.
            if (existing == patch.end())
                patch.emplace_back(name, console.FindConsoleVariable(name).GetString());
        }
        _stageBaseSeconds = PlacementBudgetSeconds.GetValue();
        _comparisonBudgetPerGpu = ComparisonBudgetSeconds.GetValue();
        const double total = _stageBaseSeconds * _placementStages.size() + (_launch.AllowUpscalers ? _comparisonBudgetPerGpu * _placementStages.size() : 0.);
        _placementDeadline = _started + std::chrono::ceil<Clock::duration>(std::chrono::duration<double>(total - FinishReserve));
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
        _journal.Config("SingleGPUBudgetSeconds", RunJournal::Number(
            _stageBaseSeconds + (_launch.AllowUpscalers ? _comparisonBudgetPerGpu : 0.)));
        _journal.Config("SkinningOwnerRestriction", "Remote skinning selection is startup-only; search uses scene GPU");
        _journal.Config("SceneOwnerRestriction", "The scene adapter is fixed at application startup");
        if (const auto result = console.ApplyPatch(patch, &_previous); !result.Error.empty())
            throw std::runtime_error(result.Error);
        if (_multiGPU) _placementSearch->SetTransferLindenResponses(pipeline.BenchmarkLindenResponsePayloads());
        _placementSearch->CalibrateTransfers(submissions, Clock::now() + std::chrono::seconds(2));
        if (!submissions.TransferCalibrationRetired()) _transferRetirementStarted = Clock::now();
        else if (_multiGPU) _journal.Config("TransferCalibration.RetirementSeconds", "0");
    }
    else
    {
        if (const auto result = console.ApplyPatch(patch, &_previous); !result.Error.empty())
            throw std::runtime_error(result.Error);
        _trial = {1, {}, "current settings", true};
    }
    if (!manual)
        NextPlacementTrial(world, console, pipeline);
    else
        BeginPlacementTrial(world, console, pipeline, _trial);
}

void BistroBenchmark::BeginPlacementTrial(World& world, ConsoleModule& console, BistroRenderPipeline& pipeline,
    BistroPlacement::Trial trial)
{
    _trial = std::move(trial);
    _placementAdmissionRejected = false;
    _trialStarted = Clock::now();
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
    _trialWindowCount = _trial.PlacementRecheck ? _placementWindows.size() : _windows.size();
    _trialConfig.clear();
    _trialParticlePopulation = 0;
    _trialCpuMs = 0;
    _trialFallback.clear();
    _trialReconstructionFailed = false;
    _trialSdkFrameVerified = false;
    _preparationSeconds.reset();
    _trialFailure = TrialFailure::None;
    _trialLastPass = 0;
    _trialCompletedPasses = 0;
    _trialPending = true;
    TrialField("Purpose", BistroPlacement::PurposeName(_trial.Purpose()));
    if (_placementWarmingUp) TrialField("BudgetSource", "preliminary warmup");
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
    if (_trial.SourceTrial) TrialField("SourceTrial", std::to_string(_trial.SourceTrial));
    if (_trial.SourcePass) TrialField("SourcePassId", std::to_string(_trial.SourcePass));
    if (_trial.HasTransferEstimate) TrialField("TransferBudget.Outcome", "probe started");
    TrialField("Source", _trial.Source);
    TrialField("Scope", _trial.InspectImage ? "image mode discovery" : _trial.Full ? "full route" :
        _trial.PlacementRecheck ? "additional common windows" : "common windows");
    TrialField("PacketTimingRequested", ManualGpuTimings() ? "true" : "false");
    const auto shadowCeiling = _manualPlacement ? console.FindConsoleVariable(L"Render.Shadows.Local.Resolution").GetInt() :
        _placementSearch->QualityValue(BistroPlacement::LocalShadowQuality, _trial.Settings.Levels[BistroPlacement::LocalShadowQuality]);
    TrialField("RequestedLocalShadowCeiling", std::to_string(shadowCeiling));
    if (!_manualPlacement)
    {
        pipeline.RetireBenchmarkSunAtlases(_placementSearch->QualityValue(BistroPlacement::SunShadowQuality,
            _trial.Settings.Levels[BistroPlacement::SunShadowQuality]), _trial.Settings.Owners[BistroPlacement::SunShadow],
            _trial.Settings.Sync[BistroPlacement::SunShadow] == int(ShadowCrossSync::Latest),
            _placementSearch->RetryShadowResize());
        const auto owner = _trial.Settings.Owners[BistroPlacement::Post];
        _trialPostLabel = pipeline.BenchmarkSubmissions().AdapterLabel(owner < 0 ? 0 : owner + 1);
        TrialField("RequestedPostDevice", _trialPostLabel);
        {
            const auto patch = _placementSearch->Patch(_trial.Settings);
            const auto reason = _memoryCheck ? _memoryCheck(patch) : std::string{};
            if (!reason.empty())
            {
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
                if (!_trial.InspectImage)
                    _placementSearch->Record(_trial, _trialResult, _journal, _trialFailure);
                _store.Publish(_journal);
                _placementAdmissionRejected = true;
                return;
            }
            Apply(console, patch);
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
        if (ReplaysDensity())
        {
            SetPerformanceDensity(world, pipeline, _trial.Settings.Density);
            const auto [people, foxes] = _characters->Population();
            _trialResult.People = people;
            _trialResult.Foxes = foxes;
            _trialResult.DynamicBodies = _dynamicProps;
            TrialField("CPU.People", std::to_string(people));
            TrialField("CPU.Foxes", std::to_string(foxes));
            TrialField("CPU.DynamicBodies", std::to_string(_dynamicProps));
            TrialField("CPU.PhysicsCategory", std::to_string(int(_trial.Settings.Density)));
        }
        pipeline.ResetBenchmarkProbeCaptures();
        const auto [width, height] = _placementSearch->Output();
        if (!_placementSearch->RemotePhase())
            Log::Info("BistroBenchmark", "SingleGPU ", BistroPlacement::ProfileName[_placementProfile], " trial ", _trial.Id, "; ", _trial.Source,
                "; requested output=", width, "x", height, "; provider=", _trial.Settings.Provider,
                "; preset=", _trial.Settings.Preset);
    }
    _trialRequested = RenderConfig(console);
    if (!_manualPlacement && _trial.Full)
        _journal.Config(PlacementPhasePrefix(_placementStage) + ".FullRouteAttempts",
            std::to_string(++_fullRouteAttempts));
    for (const auto& [name, value] : _trialRequested)
        TrialField(std::filesystem::path(name).u8string(), value);
    if (_manualPlacement)
        for (const auto& [name, value] : _launch.Settings)
            if (name.rfind(L"Render.", 0) != 0 && name.rfind(L"App.", 0) != 0)
                TrialField(std::filesystem::path(name).u8string(), console.FindConsoleVariable(name).GetString());
    BeginPlacementLeg(world, pipeline);
}

BistroBenchmark::Window BistroBenchmark::PlacementWindow(size_t index) const
{
    return _placementWindows.at(index);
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
        if (!_manualPlacement && !_placementSearch->RemotePhase()) _placementSeenOnRoute[i] |= measurements.Activity[i];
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
            if (_trialParticlePopulation != _placementSearch->ParticlePopulation(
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
    if (_legDone) return false;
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
        if (_trialFailure != TrialFailure::None)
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
    if (_trialFailure != TrialFailure::None)
    {
        _legDone = true;
        return false;
    }
    ObservePlacement(pipeline);
    if (_multiGPU && !_manualPlacement && _placementSearch->ShouldObserveTransferScene(_trial))
    {
        for (const bool ownerDraw : {false, true})
        {
            const auto [snapshots, interaction, depth] = pipeline.BenchmarkParticleTransfer(ownerDraw);
            _placementSearch->ObserveParticleTransfer(ownerDraw, snapshots, interaction, depth, particlePopulation);
        }
        const auto [lights, waterPayload, transparency, wind, atmosphere, sun] = pipeline.BenchmarkTransferScene();
        _placementSearch->ObserveTransferScene(lights, waterPayload, transparency.Observed, transparency.Invariant,
            transparency.Possible, wind, transparency.AlwaysOwnsParticles, transparency.MayOwnParticles, atmosphere, sun);
        if (!_placementSearch->HasTransferAtmosphere())
            if (const auto payloads = pipeline.BenchmarkAtmospherePayloads())
                _placementSearch->SetTransferAtmosphere(*payloads);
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
        if (_frames.empty())
        {
            const double setup = std::max(0., Seconds(_placementLegStarted, _legStarted));
            if (const auto duration = _placementSearch->ObservePreparation(_trial.Full, _placementWindowIndex,
                setup, Seconds(_trialStarted, now)))
                _preparationSeconds = duration;
        }
        _legMeasurements.Freshness.Observe(pipeline.BenchmarkProbeFrame(), now);
        if (ReplaysDensity()) _trialCpuMs += _cpuUpdateMs;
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
        const auto available = _trialFailure == TrialFailure::SdkBudget ? std::nullopt : std::optional{_trialSdkFrameVerified};
        if (available.value_or(false))
        {
            _placementSearch->ObserveTransferLayout(_trial.Settings, _trialResult.Render, _trialResult.PresentOwner);
        }
        if (_placementWarmingUp)
            _placementSearch->RecordWarmup(_trial, available.value_or(false) ? std::optional{_trialResult.Render} : std::nullopt);
        else
            _placementSearch->RecordImageMode(_trial, available, _journal);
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
        if (!_manualPlacement)
            _trialResult.CommonPlacementsConsumed = PlacementPublicationsConsumed();
        const double fps = measurements.Frames / measurements.Seconds;
        bool missing = _placementSearch->RemotePhase() && !_trialResult.CommonPlacementsConsumed;
        for (size_t i = 0; i < _placementSeenOnRoute.size(); ++i)
            missing |= _placementSeenOnRoute[i] && _trial.Settings.Levels[i] != BistroPlacement::Off &&
                !_trialResult.Activity[i];
        const auto p95 = BistroBenchmarkData::MeasureP95(measurements.PrimaryIntervals);
        if (_placementSearch->ExtendProbe(fps, p95, missing, _placementSearch->Budget(Seconds(Clock::now(), _phaseDeadline))))
            _trialWindowCount = _placementWindows.size();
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
    const auto& name = _placementSearch->Candidates()[role].Owner;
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
    const bool remote = !_manualPlacement && _placementSearch->RemotePhase();
    if (!_manualPlacement && !remote && _trialResult.Remote && _trialFailure == TrialFailure::None)
        _trialFailure = TrialFailure::UnexpectedCrossGpuWork;
    if (!_manualPlacement)
    {
        const auto& placements = _placementSearch->Candidates();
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
        _trialResult.Settings = _placementSearch->EffectiveConfig(std::move(_trialResult.Settings));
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
    if (ReplaysDensity())
    {
        if (measurements.Frames) _trialResult.CpuMs = _trialCpuMs / measurements.Frames;
        _trialResult.ReflectionAgeSamples = measurements.Freshness.AgeSamples;
        if (measurements.Freshness.AgeSamples)
            _trialResult.ReflectionAgeMs = measurements.Freshness.MeanAgeSumMs / measurements.Freshness.AgeSamples;
        TrialField("CPU.MeanUpdateMs", RunJournal::Number(_trialResult.CpuMs));
    }
    if (_trialFailure == TrialFailure::None && !_manualPlacement && _placementSearch->RejectMissedDeadline() && measurements.Freshness.Missed[_placementProfile])
        _trialFailure = TrialFailure::ReflectionDeadlineMissed;
    if (!_manualPlacement) ReportPlacementEvidence(pipeline);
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
    if (!_manualPlacement && !_placementSearch->RemotePhase())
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
    if (_trialResult.Valid && !_trialResult.Reused)
        _placementSearch->ObserveTransferLayout(_trialResult.Settings, _trialResult.Render, _trialResult.PresentOwner);
    _placementSearch->Record(_trial, _trialResult, _journal, _trialFailure);
    if (auto references = _placementSearch->TakeReferenceUpdate())
        _store.SaveReferences(_measurementConditions, _placementProfile, std::move(*references));
    _store.Publish(_journal);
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
            else level = std::to_string(_placementSearch->QualityValue(i, _trialResult.Settings.Levels[i]));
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
    if (!_placementWarmingUp && now >= _placementDeadline)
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
    if (_placementWarmingUp)
    {
        if (!_legDone && Seconds(_trialStarted, now) < 8.) return false;
        if (!_legDone) _trialFailure = TrialFailure::MeasurementBudget;
        CompletePlacementLeg(world, console, pipeline);
        return true;
    }

    const bool stalled = !_trial.InspectImage && _placementSearch->RemotePhase() &&
        !_placementInitialProbesReady && Seconds(_placementLegStarted, now) >= _placementSearch->ProbeTimeout();
    if (!stalled && Seconds(now, _phaseDeadline) > _placementSearch->DeadlineReserve(_trial)) return false;
    if (!_trial.InspectImage || !_legDone) _trialFailure = _placementSearch->Timeout(_trial, stalled);
    CompletePlacementLeg(world, console, pipeline);
    return true;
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
    const double spent = std::max(0., wall);
    const auto prefix = PlacementPhasePrefix(_placementStage);
    _journal.Config(prefix + ".SpentSeconds", RunJournal::Number(spent));
    _journal.Config(prefix + "ComparisonSeconds", RunJournal::Number(0.));
    _stageSpent += spent;
    _phaseStarted = {};
}

void BistroBenchmark::AdvancePlacementPhase()
{
    const auto prefix = PlacementPhasePrefix(_placementStage);
    ClosePlacementPhase();
    _placementSearch->EndPhase(_journal, prefix);
    const bool upscaled = BistroPlacement::IsUpscaled(_placementPhase);
    _stageCarry = std::max(0., PlacementPhaseBudget() + _stageCarry - _stageSpent);
    _journal.Config(prefix + ".RemainingSeconds", RunJournal::Number(_stageCarry));
    _stageSpent = 0;
    if (_launch.AllowUpscalers && !upscaled)
    {
        _placementPhase = _placementStage == 0 ? SearchPhase::LocalUpscaled : SearchPhase::RemoteUpscaled;
        return;
    }
    ++_placementStage;
    if (_placementStage < _placementStages.size())
    {
        _placementPhase = SearchPhase::RemoteNative;
        BeginPlacementStage();
    }
}

void BistroBenchmark::BeginNextPlacementPhase(World& world, ConsoleModule& console, BistroRenderPipeline& pipeline)
{
    while (_placementStage < _placementStages.size() && Clock::now() < _placementDeadline)
    {
        const auto now = Clock::now();
        if (_phaseStarted == Clock::time_point{}) _phaseStarted = now;
        const auto peer = _placementStages[_placementStage];
        _fullRouteAttempts = 0;
        const bool active = _placementSearch->BeginPhase(_placementPhase, peer);
        const auto budget = PlacementPhaseBudget() + _stageCarry;
        _phaseDeadline = std::min(_placementDeadline, _phaseStarted +
            std::chrono::ceil<Clock::duration>(std::chrono::duration<double>(budget)));
        const auto prefix = PlacementPhasePrefix(_placementStage);
        _journal.Config(prefix + ".BudgetSeconds", RunJournal::Number(budget));
        if (!active)
        {
            _journal.Config(prefix + ".Status", _placementSearch->ChainStopped()
                ? "skipped after confirmed comparable loss on previous GPU" : "skipped without a confirmed anchor for this image mode");
            AdvancePlacementPhase();
            continue;
        }
        NextPlacementTrial(world, console, pipeline, now);
        return;
    }
    Finish(world, console, pipeline, "placement search finished");
}

void BistroBenchmark::WritePlacementBudget()
{
    const auto base = _stageBaseSeconds * _placementStages.size();
    _journal.Config("BaseBudgetSeconds", RunJournal::Number(base));
    const auto extra = _launch.AllowUpscalers ? _comparisonBudgetPerGpu * _placementStages.size() : 0.;
    _journal.Config("ReconstructionBudgetPerGpuSeconds", RunJournal::Number(_comparisonBudgetPerGpu));
    _journal.Config("ReconstructionBudgetSeconds", RunJournal::Number(extra));
    _journal.Config("BudgetSeconds", RunJournal::Number(base + extra));
}

void BistroBenchmark::NextPlacementTrial(World& world, ConsoleModule& console, BistroRenderPipeline& pipeline,
    Clock::time_point now)
{
    if (_placementWarmingUp)
    {
        if (auto trial = _placementSearch->NextWarmup())
        {
            BeginPlacementTrial(world, console, pipeline, std::move(*trial));
            return;
        }
        _placementWarmingUp = false;
        const double secondsPerGpu = _stageBaseSeconds + (_launch.AllowUpscalers ? _comparisonBudgetPerGpu : 0.);
        _placementDeadline = now + std::chrono::ceil<Clock::duration>(
            std::chrono::duration<double>(secondsPerGpu * _placementStages.size()));
        _phaseStarted = now;
        _journal.Config("PreliminaryWarmupSeconds", RunJournal::Number(Seconds(_started, now)));
        BeginNextPlacementPhase(world, console, pipeline);
        return;
    }
    auto trial = _placementSearch->NextTrial(_journal, _placementSearch->Budget(Seconds(now, _phaseDeadline)));
    if (trial)
    {
        BeginPlacementTrial(world, console, pipeline, std::move(*trial));
        return;
    }
    AdvancePlacementPhase();
    BeginNextPlacementPhase(world, console, pipeline);
}
