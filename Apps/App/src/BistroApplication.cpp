#include "BistroApplication.h"
#include "BistroIniMigration.h"
#include "BistroMemoryBudget.h"
#include "Rendering/BistroRenderPipeline.h"
#include "App.Base/ECS/Components/ReflectionProbeComponent.h"
#include "App.Base/BistroLightPlacements.h"
#include "App.Base/App.h"
#include "Common/RuntimePaths.h"
#include "Engine.Core/ConsoleModule.h"
#include "Engine.RendererDX12/GDX12DeviceFactory.h"
#include "Engine.Core/Logging/Logger.h"
#include "Engine.Core/AssetManager.h"
#include "Components/BistroGrassComponents.h"
#include "Techniques/Grass/BistroGrass.h"
#include "BistroScene.h"
#include "BistroBounds.h"
#include "BistroCharacters.h"
#include "Techniques/Water/BistroWater.h"
#include "BistroReflections.h"
#include "BistroBenchmark.h"
#include "BistroTaskbar.h"
#include "Techniques/UI/BistroInfoPanel.h"
#include "Techniques/UI/BistroLoadingScreen.h"
#include "Techniques/UI/BistroWindowBounds.h"
#include "Techniques/UI/BistroUICanvases.h"
#include "Techniques/UI/SceneTextureInspector.h"
#include "Components/BistroInteractionSource.h"
#include "Components/FluidRenderComponent.h"
#include <stdexcept>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <map>
#include <optional>
#include <tuple>
#include <WindowsX.h>
#include <shellapi.h>
#include <tlhelp32.h>
#include "Engine.UI/UI_test.h"

namespace
{
struct MapStartupError : std::runtime_error
{
	MapStartupError(const char* status, const std::string& reason) : std::runtime_error(reason), Status(status) {}
	const char* Status;
};

bool LaunchedFromWindowsShell()
{
	STARTUPINFOW startup{};
	GetStartupInfoW(&startup);
	if ((startup.dwFlags & STARTF_USESHOWWINDOW) && startup.wShowWindow == SW_HIDE) return false;
	if (startup.dwFlags & STARTF_TITLEISLINKNAME) return true;
	const HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
	if (snapshot == INVALID_HANDLE_VALUE) return false;
	PROCESSENTRY32W process{sizeof(process)};
	DWORD parent = 0;
	for (BOOL found = Process32FirstW(snapshot, &process); found; found = Process32NextW(snapshot, &process))
		if (process.th32ProcessID == GetCurrentProcessId())
		{
			parent = process.th32ParentProcessID;
			break;
		}
	bool fromExplorer = false;
	for (BOOL found = parent && Process32FirstW(snapshot, &process); found; found = Process32NextW(snapshot, &process))
		if (process.th32ProcessID == parent)
		{
			fromExplorer = _wcsicmp(process.szExeFile, L"explorer.exe") == 0;
			break;
		}
	CloseHandle(snapshot);
	return fromExplorer;
}

void ShowStartupError(const std::wstring& reason)
{
	if (!LaunchedFromWindowsShell()) return;
	const auto log = Engine::Core::GetExecutableDirectory() / L"Logs" / L"Engine.log";
	std::error_code error;
	const bool hasLog = std::filesystem::is_regular_file(log, error);
	auto message = L"Pepengine2 could not prepare startup settings.\n\n" + reason;
	if (hasLog) message += L"\n\nOpen the startup log?\n" + log.wstring();
	if (MessageBoxW(nullptr, message.c_str(), L"Pepengine2 startup", MB_ICONERROR | (hasLog ? MB_YESNO : MB_OK) |
		(hasLog ? MB_DEFBUTTON2 : 0)) == IDYES)
		ShellExecuteW(nullptr, L"open", log.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

#if !defined(_DEBUG) && !defined(DEBUG)
bool HasBenchmarkFlag(const wchar_t* flag)
{
	int count = 0;
	auto** args = CommandLineToArgvW(GetCommandLineW(), &count);
	if (!args) return false;
	const bool found = std::any_of(args + 1, args + count, [flag](const wchar_t* arg)
	{
		return _wcsicmp(arg, flag) == 0;
	});
	LocalFree(args);
	return found;
}
#endif

bool IsLegacyLocalShadowPlacement(const std::wstring& key)
{
	constexpr std::wstring_view prefix = L"Render.Shadows.Local.";
	if (_wcsnicmp(key.c_str(), prefix.data(), prefix.size()) != 0) return false;
	const auto suffix = key.find_last_of(L'.');
	if (suffix <= prefix.size() ||
	    (_wcsicmp(key.c_str() + suffix, L".Adapter") != 0 && _wcsicmp(key.c_str() + suffix, L".CrossSync") != 0))
		return false;
	const auto fixtureName = key.substr(prefix.size(), suffix - prefix.size());
	return std::any_of(std::begin(BistroLightPlacements), std::end(BistroLightPlacements), [&](const auto& fixture)
	{
		const std::string_view name(fixture.Name);
		const std::wstring wide(name.begin(), name.end());
		return _wcsicmp(wide.c_str(), fixtureName.c_str()) == 0;
	});
}

constexpr float SunDiskScale = 2.5f;
constexpr float DaylightSunElevation = 70.f;
constexpr float MouseDegreesPerPixel = 0.15f;
constexpr float CameraPitchLimit = 89.0f;
constexpr float CameraSpeedStep = 1.25f;
constexpr float MinCameraSpeed = 0.1f;
constexpr float MaxCameraSpeed = 10000.0f;
constexpr float CameraSpeedBoost = 4.0f;
const Vector3 InitialCameraPosition{400, 230, -370};
const Vector3 InitialCameraRotation{8, 40, 0};

AutoConsoleVariable<int> BistroSkySource(L"Render.Sky.Source", 2,
                                         L"Ordinary Bistro sky: 0 Off, 1 original SkyBox, 2 SkyAtmosphere",
                                         EConsoleVariableFlags::Default,
                                         [](int value) { return value >= 0 && value <= 2; });
AutoConsoleVariable<bool> BistroSunCycle(
    L"Render.Sky.SunCycle.Enabled", true,
    L"Start in daylight, fade to dusk, and return to daylight");
AutoConsoleVariable<float> BistroSunCyclePeriod(L"Render.Sky.SunCycle.PeriodSeconds", 120.f,
                                                L"Seconds for a full daylight to dusk and back cycle",
                                                EConsoleVariableFlags::Default,
                                                [](float value) { return std::isfinite(value) && value > 0; });
void Require(bool value, const char* message)
{
	if (!value)
	{
		throw std::runtime_error(message);
	}
}

void ValidateStartupAdapters(ConsoleModule& console, const std::vector<DeviceDesc>& adapters)
{
    Require(!adapters.empty(), "Bistro requires a hardware GPU");
    for (size_t index = 0; index < adapters.size(); ++index)
        Log::Info("Bistro", "Hardware GPU [", index, "] ", adapters[index].Name);

    ConsoleVariablePatch reset{
        {L"Render.Device.PrimaryAdapter", "0"},
        {L"Render.CloudPicture.Adapter", "-1"},
        {L"Render.AO.Adapter", "-1"},
        {L"Render.Particles.Adapter", "-1"},
        {L"Render.Water.Adapter", "-1"},
        {L"Render.Sky.SkyView.Adapter", "-1"},
        {L"Render.Sky.AerialPerspective.Adapter", "-1"},
        {L"Render.Wind.Adapter", "-1"}};
    for (const auto& poster : BistroUICanvases::Posters)
        if (poster.Adapter) reset.emplace_back(poster.Adapter, "-1");
    bool invalid = false;
    for (const auto& [name, fallback] : reset)
    {
        const int index = console.FindConsoleVariable(name).GetInt();
        if ((index == -1 && fallback == "-1") || (index >= 0 && size_t(index) < adapters.size())) continue;
        Log::Warning("Bistro", name, " requests missing hardware GPU [", index,
                     "]. Switching all techniques to primary GPU [0].");
        invalid = true;
    }
    if (!invalid) return;

    const auto result = console.ApplyPatch(reset);
    if (!result.Error.empty()) throw ConsoleConfigError(result.Error);
}

using RenderDefaults = std::map<std::wstring, std::string, std::less<>>;

std::vector<DeviceDesc> PrepareStartup(RenderDefaults& renderDefaults)
{
	ConsoleModule console;
	std::vector<DeviceDesc> adapters;
	const auto queueDefaults = BistroBenchmark::DefaultsPath();
	const auto overlay = std::filesystem::exists(queueDefaults) ? queueDefaults : std::filesystem::path{};
	console.InitializeWithOverlay(overlay, {}, [&] {
		adapters = GDX12DeviceFactory::GetDeviceDescriptors();
		ValidateStartupAdapters(console, adapters);
	}, [](std::wstring& key)
	{
		MigrateBistroConfigKey(key);
		if (const auto page = LocalShadowPageSettingsIndex(key))
		{
			RegisterLocalShadowPageSettings(*page);
			return;
		}
		// Fixture placement has no stable mapping to a physical page.
		if (IsLegacyLocalShadowPlacement(key)) key.clear();
	}, [&]
	{
		for (const auto* variable : console.GetConsoleVariables(L"Render."))
			renderDefaults.emplace(variable->GetName(), variable->GetString());
	});
	if (!overlay.empty())
		Log::Info("BistroBenchmark", "Loaded startup queue defaults from ", overlay.u8string());
	Log::Info("Bistro", "SCENE EXECUTOR; primary=", console.FindConsoleVariable(L"Render.Device.PrimaryAdapter").GetInt(),
	          "; Render.Queues.AsyncEnabled=",
	          console.FindConsoleVariable(L"Render.Queues.AsyncEnabled").GetBool(),
	          " Render.Water.Adapter=", console.FindConsoleVariable(L"Render.Water.Adapter").GetInt(),
	          " Render.Water.CrossSync=", console.FindConsoleVariable(L"Render.Water.CrossSync").GetInt());
	return adapters;
}

class BistroApplication final : public App
{
	enum class MapMode { Benchmark, Open, Debug };

  public:
	BistroApplication(std::vector<DeviceDesc> adapters, RenderDefaults renderDefaults)
	    : App(GetModuleHandleW(nullptr)), _adapters(std::move(adapters)), _renderDefaults(std::move(renderDefaults)) {}
	bool AddModules() override
	{
		auto pipeline = std::make_unique<BistroRenderPipeline>();
		_bistroPipeline = pipeline.get();
		Locator.RegisterModule(std::make_shared<RenderModule>(GetWindow(), &Timer, std::move(pipeline), _adapters, true));
		Locator.RegisterModule(std::make_shared<SceneManagerModule>());
		return BenchmarkEngine::AddModules();
	}
	bool Initialize() override
	{
		if (!App::Initialize())
		{
			return false;
		}
		_info.InitializeFont();
		Engine::UI::EnableApplicationUIInput();
		Engine::UI::HideSettings();
		EnableLauncherSettingsReset();
		_info.SetLaunchMemoryCheck([this](auto size, const auto& patch) { return CachedMemoryCheck(size, patch); });
		Engine::UI::SetRenderSettingsCheck([this](const auto& patch) {
			const auto size = _map ? _memoryOutput : _info.SelectedLaunch().Output;
			const auto error = CachedMemoryCheck(size, patch);
			if (!_map && !error.empty() && MemoryDemand(size, patch).LoadPeakBytes() <= MemoryDemand(size, {}).LoadPeakBytes())
				return std::string{};
			return error;
		});
		_benchmark.SetMemoryCheck([this](const auto& patch) {
			return _benchmark.PlacementSearch() ? CheckBenchmarkMemory(patch) : CheckMemory(_memoryOutput, patch);
		});
		Engine::UI::SetDebugReconstructionStatusVisible(false);
#if !defined(_DEBUG) && !defined(DEBUG)
		_nativeQualityExperiment = HasBenchmarkFlag(L"-NativeQuality1080p");
		_fullQualityExperiment = HasBenchmarkFlag(L"-Quality1080p");
		_performanceExperiment = HasBenchmarkFlag(L"-Performance1080p");
		_autoBenchmarkPending = (BistroBenchmark::AutoStart.GetValue() || _nativeQualityExperiment || _fullQualityExperiment ||
			_performanceExperiment) &&
			!BistroBenchmark::SkipBenchmark.GetValue() && !HasBenchmarkFlag(L"-SkipBenchmark");
#endif
		RefreshWindowCaption();
		Log::Info("Bistro", "Benchmark settings ready; VSync on");
		return true;
	}

	void LoadBistro(const BistroRun::Map& map)
	{
		const auto scene = std::filesystem::absolute(ASSETS_FOLDER) / map.Scene;
		for (const auto* part : {"Exterior/exterior.obj", "Interior/interior.obj"})
			Require(std::filesystem::is_regular_file(scene / part), "Missing Bistro scene part");
		auto render = Locator.GetModule<RenderModule>();
		auto scenes = Locator.GetModule<SceneManagerModule>();
		_loadingPhase = BistroLoadingScreen::SceneAssets;
		ReportLoading(L"Opening scene files");
		const auto assets = WorldLoader::PrepareObjSceneFootprint(scene, true);
		Require(bool(assets), "Cannot estimate Bistro scene memory");
		PrepareMapQuality(map, *assets);
		ReportLoading(L"Initializing the render pipeline and frame resources");
		render->BeginSceneRendering();
		render->OnResize();
		render->ResetWorldHistory();
		scenes->LoadMap(scene);
		_loadedMaterialLimit = RenderModule::MaterialMaxDimension.GetValue();
		const auto loaded = MemoryDemand(_memoryOutput, {});
		_memoryResident = BistroMemory::Footprint{};
		_memoryResident->SceneBytes = loaded.SceneBytes;
		for (const auto kind : {BistroMemory::Resource::Geometry, BistroMemory::Resource::Textures, BistroMemory::Resource::Swapchain})
			_memoryResident->Allocations[size_t(kind)] = loaded.Allocations[size_t(kind)];
		_loadingPhase = BistroLoadingScreen::World;
		ReportLoading(L"Preparing sunlight and reflection probes");
		_map = std::make_unique<MapScene>();
		auto& world = *scenes->GetWorld();
		world.SetPaused(false);
		InitializeSky(world);
		_map->Reflections.Update(world, 0);
		UpdateSky(world);
		ReportLoading(L"Creating vegetation, particles and water");
		_map->Grass.Update(world, 0);
		CreateBistroParticles(world);
		_map->Water.Update(world, 0);
		world.GetECS().ForEach<FluidRenderComponent>(
		    [](Entity, const FluidRenderComponent& fluid)
		    {
			    Log::Info("Bistro", "Bistro water target=", BistroWater::ParticleCount.GetValue(),
			              "; seed particles=", fluid.GetParticles() ? fluid.GetParticles()->size() : 0);
		    });
		ReportLoading(L"Placing characters and setting up scene bounds");
		_map->Characters.Update(world, 0, GetJobs());
		_map->Bounds = std::make_unique<BistroBounds::Scene>(world);
		_map->Bounds->UpdateEmitters(world);
		BistroParticles::Update(world);
		ReportLoading(_mapMode == MapMode::Benchmark ? L"Preparing the camera route and physics snapshots" : L"Preparing the free camera");
		InitializeCamera(world);
		if (_mapMode == MapMode::Benchmark) _benchmark.Initialize(world, _map->Characters, *_bistroPipeline,
			GetJobs(), [this, &world](float step) { UpdatePhysics(world, step); });
		_loadingPhase = BistroLoadingScreen::FirstFrame;
		ReportLoading(L"Building draw commands for the first frame");
		IndirectCommandBuildSystem commands;
		commands.Schedule(GetJobs(), world, 0).Complete();
		PreparePeerReplicas(*render);
		if (const auto error = ReplicaPlacementError({}); !error.empty()) throw MapStartupError("scene replica unavailable", error);
		if (const auto error = CheckPeerMemory(_memoryOutput, {}); !error.empty()) throw MapStartupError("memory budget", error);
		ReportLoading(L"Rendering the first frame");
		Log::Info("Bistro", "Loaded ", map.Name, " / ", _mapMode == MapMode::Benchmark ? map.Route : "free camera");
	}
	void Update(const GameTimer& timer) override
	{
		auto render = Locator.GetModule<RenderModule>();
		auto console = Locator.GetModule<ConsoleModule>();
		if (!_map && _settingsPresented && !_memoryPreviewAttempted)
			PrepareLauncherMemory();
		if (!_map && _autoBenchmarkPending && _settingsPresented)
		{
			_autoBenchmarkPending = false;
			if (_benchmark.CanStart())
			{
				auto launch = _info.SelectedLaunch();
				launch.Kind = BistroRun::Mode::Automatic;
				if (_nativeQualityExperiment || _fullQualityExperiment || _performanceExperiment)
				{
					launch.Kind = BistroRun::Mode::Profile;
					launch.Profile = _performanceExperiment ? BistroPlacement::Performance : BistroPlacement::Quality;
					launch.AllowUpscalers = _fullQualityExperiment || _performanceExperiment;
					launch.Output = {1920, 1080};
				}
				_benchmark.Launch(std::move(launch), *console);
			}
		}
		if (std::exchange(_resizePending, false) && !bMinimized)
		{
			_openMapLastPresent.reset();
			if (_map)
			{
				uint16_t width = 0, height = 0;
				GetWindow()->GetWindowSize(width, height);
				if (width && height && _memoryOutput != BistroPlacement::Size{width, height})
				{
					const auto reason = CheckMemory({width, height}, {});
					if (!reason.empty())
					{
						StopBenchmark("memory budget", reason);
						ReturnToSettings(reason);
						return;
					}
					_memoryOutput = {width, height};
				}
			}
			App::OnResize();
		}
		if (std::exchange(_leaveMap, false)) ReturnToSettings();
		if (auto launch = _info.TakeOpenMap(); !_map && launch)
			StartMap(*launch->Level, MapMode::Open, launch->Output);
#if defined(_DEBUG) || defined(DEBUG)
		if (const auto* level = _info.TakeDebugMap(); !_map && level) StartMap(*level, MapMode::Debug);
#endif
		if (const auto* launch = _benchmark.PendingLaunch(); !_map && launch)
			StartMap(*launch->Level, MapMode::Benchmark, launch->Output);
		if (_map && _mapMode == MapMode::Benchmark && !_loadingScreen)
		{
			auto& world = *Locator.GetModule<SceneManagerModule>()->GetWorld();
			_benchmark.Update(world, *console, *render, *_bistroPipeline, *GetWindow());
			if (!_benchmark.Active()) ReturnToSettings();
		}
		if (!_map)
		{
			Engine::UI::BeginFrame();
			_info.DrawSettings(_benchmark);
			return;
		}
		auto& world = *Locator.GetModule<SceneManagerModule>()->GetWorld();
		if (_legNumber != _benchmark.LegNumber())
		{
			_legNumber = _benchmark.LegNumber();
			_info.ResetMeasurementSeries();
			RefreshWindowCaption();
		}
		const auto cpuUpdate = std::chrono::steady_clock::now();
		_map->Reflections.Update(world, timer.DeltaTime());
		const float sceneDelta = world.IsPaused() ? 0.f : timer.DeltaTime() * world.GetTimeScale();
		UpdateSky(world, sceneDelta);
		_map->Water.Update(world, timer.DeltaTime());
		_map->Characters.Update(world, timer.DeltaTime(), GetJobs());
		_map->Grass.Update(world, timer.DeltaTime());
		_map->Bounds->UpdateEmitters(world);
		BistroParticles::Update(world);
		App::Update(timer);
		if (_benchmark.Active() && _benchmark.ReplaysDensity())
			_benchmark.RecordCpuUpdate(std::chrono::duration<double>(std::chrono::steady_clock::now() - cpuUpdate).count());
		_map->Reflections.DrawBounds(world, *render);
		if (_mapMode != MapMode::Debug && !_loadingScreen)
		{
			const auto window = GetWindow()->GetWindowHandle();
			auto visible = VisibleClientOnMonitor(window, _mapMonitor);
			if (!IsRectEmpty(&visible)) MapWindowPoints(nullptr, window, reinterpret_cast<POINT*>(&visible), 2);
			_info.DrawFrameTimings(visible, _mapMode == MapMode::Benchmark ? &_benchmark : nullptr);
		}
	}
	void Render(const GameTimer& timer) override
	{
		auto render = Locator.GetModule<RenderModule>();
		if (!_map)
		{
			if (render->PresentSettings()) _settingsPresented = true;
			return;
		}
		const auto framesBefore = _bistroPipeline->PresentedFrames();
		const auto submissionsBefore = render->GetFrameSubmissionId();
		App::Render(timer);
		const auto materialRevision = render->ImportedMaterialRevision();
		if (render->GetFrameSubmissionId() != submissionsBefore &&
		    (!_map->MaterialMemory || _map->MaterialMemory->Revision != materialRevision))
		{
			// The submitted frame includes lazily imported materials such as skeletal meshes.
			_map->MaterialMemory = MapScene::LoadedMaterials{
				render->ImportedMaterialBytes(_loadedMaterialLimit), materialRevision};
			_memoryRevision = UINT64_MAX;
			_memoryUiResults.clear();
		}
		if (_bistroPipeline->PresentedFrames() != framesBefore &&
		    (_memoryRevision != IConsoleVariable::ValueRevision() || _memoryOutput != _residentOutput))
			RememberResidentMemory(*render);
		if (_loadingScreen)
		{
			const bool cancelled = _loadingScreen->Cancelled();
			// The first draw can compile shaders. Finish it before starting the route or its warmup clock.
			// A covering window can make Present report occlusion even when that draw was submitted.
			_loadingScreen.reset();
			Timer.Tick(0);
			if (cancelled)
			{
				if (_mapMode == MapMode::Benchmark)
					_benchmark.AbortLaunch("Map loading cancelled", BistroBenchmark::Outcome::Cancelled);
				ReturnToSettings("Map loading cancelled");
			}
			else if (_mapMode != MapMode::Benchmark)
			{
				if (_mapMode == MapMode::Open)
				{
					auto& submissions = _bistroPipeline->BenchmarkSubmissions();
					_openMapGpuTimings = !submissions.BenchmarkAdapterIndices().empty();
					if (_openMapGpuTimings) submissions.BeginBenchmarkWaits();
				}
				RefreshWindowCaption();
			}
			return;
		}
		const bool presented = _bistroPipeline->PresentedFrames() != framesBefore;
		if (_mapMode == MapMode::Open)
		{
			auto& submissions = _bistroPipeline->BenchmarkSubmissions();
			const auto previous = std::exchange(_openMapLastPresent,
				presented ? std::optional{_bistroPipeline->PresentTime()} : std::nullopt);
			if (previous && _openMapLastPresent)
				_info.RecordPresent(*previous, *_openMapLastPresent, submissions, _openMapGpuTimings);
			else if (_openMapGpuTimings)
				submissions.TakeBenchmarkPackets();
			return;
		}
		if (_mapMode != MapMode::Benchmark) return;
		if (const auto interval = _benchmark.FrameRendered(*Locator.GetModule<SceneManagerModule>()->GetWorld(),
			*Locator.GetModule<ConsoleModule>(), *render, *_bistroPipeline, presented))
			_info.RecordPresent(interval->Begin, interval->End, _bistroPipeline->BenchmarkSubmissions(), _benchmark.ManualGpuTimings());
		if (_benchmark.Active()) _taskbar.Set(GetWindow()->GetWindowHandle(), BistroTaskbar::State::Running, _benchmark.RunPercent());
	}
	int Run()
	{
		try
		{
			const auto result = App::Run();
			StopBenchmark();
			StopOpenMapTimings();
			return result;
		}
		catch (const DxException& error)
		{
			StopFailedBenchmark(error.ErrorCode, std::filesystem::path(error.ToString()).u8string());
			throw;
		}
		catch (const std::exception& error)
		{
			StopFailedBenchmark(S_OK, error.what());
			throw;
		}
		catch (...)
		{
			StopFailedBenchmark();
			throw;
		}
	}

  private:
	void OnLoadingProgress(const std::wstring& detail, size_t completed, size_t total) override
	{
		if (_loadingScreen) _loadingScreen->Update(_loadingPhase, detail, completed, total);
	}
	bool LoadingCancelRequested() const override
	{
		return _loadingScreen && _loadingScreen->Cancelled();
	}
	LRESULT MsgProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) override
	{
		if (_loadingScreen && msg == WM_KEYUP && wParam == VK_ESCAPE) _loadingScreen->RequestCancel();
		if (_map && _mapMode != MapMode::Benchmark && !_loadingScreen && wParam == VK_ESCAPE)
		{
			const bool settings = Engine::UI::SettingsVisible();
#if defined(_DEBUG) || defined(DEBUG)
			using BistroRender::SceneTextureInspector;
			const bool textures = SceneTextureInspector::Visible();
#else
			constexpr bool textures = false;
#endif
			if (msg == WM_KEYDOWN && !(lParam & (1L << 30)))
				_escapeForWidget = (_mapMode == MapMode::Debug || textures) &&
					(settings || textures) && Engine::UI::HasActiveToolInteraction();
			if (msg == WM_KEYUP)
			{
				const bool widget = std::exchange(_escapeForWidget, false);
				if (widget || settings || textures)
				{
					Engine::UI::HandleMessage(hwnd, msg, wParam, lParam);
					if (!widget)
					{
#if defined(_DEBUG) || defined(DEBUG)
						if (textures && (SceneTextureInspector::Focused() || !settings))
							SceneTextureInspector::SetVisible(false);
						else
#endif
							Engine::UI::HideSettings();
					}
					return 0;
				}
			}
		}
		_taskbar.OnMessage(hwnd, msg, wParam);
		return App::MsgProc(hwnd, msg, wParam, lParam);
	}

	void SetMapWindow(BistroPlacement::Size size)
	{
		const HWND hwnd = GetWindow()->GetWindowHandle();
		_savedPlacement.length = sizeof(_savedPlacement);
		Require(GetWindowPlacement(hwnd, &_savedPlacement), "Cannot save window placement");
		_savedStyle = GetWindowLongPtrW(hwnd, GWL_STYLE);
		_windowChanged = true;
		MONITORINFO monitor{sizeof(monitor)};
		_mapMonitor = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
		Require(GetMonitorInfoW(_mapMonitor, &monitor), "Cannot locate the output monitor");
		if (IsZoomed(hwnd)) ShowWindow(hwnd, SW_RESTORE);
		SetLastError(0);
		const auto previous = SetWindowLongPtrW(hwnd, GWL_STYLE, (_savedStyle & ~(WS_OVERLAPPEDWINDOW | WS_MAXIMIZE)) | WS_POPUP);
		Require(previous || !GetLastError(), "Cannot switch to a borderless map window");
		const auto& rect = monitor.rcMonitor;
		const int x = rect.left + (rect.right - rect.left - int(size.first)) / 2;
		const int y = rect.top + (rect.bottom - rect.top - int(size.second)) / 2;
		Require(SetWindowPos(hwnd, nullptr, x, y, int(size.first), int(size.second),
		    SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED), "Cannot set map output size");
	}
	void StartMap(const BistroRun::Map& map, MapMode mode, std::optional<BistroPlacement::Size> output = {})
	{
		_mapMode = mode;
		_loadingPhase = BistroLoadingScreen::Renderer;
		Engine::UI::HideSettings();
		Engine::UI::SetSettingsReset({});
		Engine::UI::SetSettingsEditingEnabled(mode != MapMode::Benchmark);
		SetCaptionTimingEnabled(mode == MapMode::Debug);
		std::string error;
		bool cancelled = false;
		try
		{
			if (output) SetMapWindow(*output);
			uint16_t width = 0, height = 0;
			GetWindow()->GetWindowSize(width, height);
			_memoryOutput = output.value_or(BistroPlacement::Size{width, height});
			Require(_memoryOutput.first && _memoryOutput.second, "Bistro needs a nonempty output size");
			_loadingScreen.emplace(GetWindow()->GetWindowHandle(), std::filesystem::u8path(map.Name).wstring(),
				output ? _mapMonitor : nullptr);
			if (LoadWithProgress(L"Opening the map", [&] { LoadBistro(map); }))
			{
				// Loading pumps WM_SIZE without resizing a partially initialized scene.
				_resizePending = bMinimized;
				if (!bMinimized)
				{
					uint16_t width, height;
					GetWindow()->GetWindowSize(width, height);
					GetWindow()->UpdateClientSize(width, height);
					const auto* frame = Locator.GetModule<RenderModule>()->GetRenderPipelineCommonData();
					if (width && height && (width != frame->WindowWidth || height != frame->WindowHeight))
					{
						if (const auto reason = CheckMemory({width, height}, {}); !reason.empty())
							throw MapStartupError("memory budget", reason);
						_memoryOutput = {width, height};
						App::OnResize();
					}
				}
				Timer.Tick(0);
#if defined(_DEBUG) || defined(DEBUG)
				if (mode == MapMode::Debug) BistroRender::SceneTextureInspector::SetVisible(true);
#endif
				return;
			}
			cancelled = true;
			error = "Map loading cancelled";
		}
		catch (const MapStartupError& failure)
		{
			error = failure.what();
			if (mode == MapMode::Benchmark && StopFailedBenchmark(S_OK, error, failure.Status)) throw;
		}
		catch (const std::exception& failure)
		{
			error = failure.what();
			if (mode == MapMode::Benchmark && StopFailedBenchmark(S_OK, error)) throw;
		}
		catch (const DxException& failure)
		{
			error = std::filesystem::path(failure.ToString()).u8string();
			if (mode == MapMode::Benchmark && StopFailedBenchmark(failure.ErrorCode, error)) throw;
		}
		if (cancelled) Log::Info("Bistro", error);
		else Log::Warning("Bistro", error);
		if (mode == MapMode::Benchmark && _benchmark.PendingLaunch())
			_benchmark.AbortLaunch(error, cancelled ? BistroBenchmark::Outcome::Cancelled : BistroBenchmark::Outcome::Failed);
		ReturnToSettings(error);
	}
	void ReturnToSettings(const std::string& error = {})
	{
		const auto outcome = _benchmark.TakeOutcome();
		const bool completed = outcome == BistroBenchmark::Outcome::Completed;
		const bool failed = outcome == BistroBenchmark::Outcome::Failed;
		auto* hwnd = GetWindow()->GetWindowHandle();
		if (_mapMode != MapMode::Benchmark && GetCapture() == hwnd) ReleaseCapture();
		_taskbar.Set(hwnd, completed ? BistroTaskbar::State::Completed : failed ? BistroTaskbar::State::Failed : BistroTaskbar::State::Idle);
		if (_mapMode == MapMode::Benchmark) _benchmark.ReleaseScene();
		StopOpenMapTimings();
#if defined(_DEBUG) || defined(DEBUG)
		if (_mapMode != MapMode::Benchmark) BistroRender::SceneTextureInspector::SetVisible(false);
#endif
		Engine::UI::HideSettings();
		auto render = Locator.GetModule<RenderModule>();
		render->GetRenderPipelineCommonData()->AdmittedReconstructionGrid = {};
		_sdkGrids.clear();
		render->BeginSettingsRendering();
		Locator.GetModule<SceneManagerModule>()->Uninitialize();
		_map.reset();
		if (_memoryResident)
		{
			_memoryResident->Probes.clear();
			_memoryResident->Canvases = {};
			for (size_t i = 0; i < _memoryResident->Allocations.size(); ++i)
				if (i != size_t(BistroMemory::Resource::Geometry) && i != size_t(BistroMemory::Resource::Textures) &&
				    i != size_t(BistroMemory::Resource::GBuffer) && i != size_t(BistroMemory::Resource::PrepassNormals) &&
				    i != size_t(BistroMemory::Resource::Sun) && i != size_t(BistroMemory::Resource::LocalShadows))
					_memoryResident->Allocations[i] = {};
		}
		_residentPeerMemory.clear();
		_peerReplicaStatus.clear();
		_memoryRevision = UINT64_MAX;
		_residentOutput = {};
		_memoryUiResults.clear();
		if (!_startupQualityRestore.empty())
		{
			if (const auto restored = Locator.GetModule<ConsoleModule>()->ApplyPatch(_startupQualityRestore);
			    !restored.Error.empty())
				Log::Warning("Memory", "Cannot restore launcher quality: ", restored.Error);
			_startupQualityRestore.clear();
		}
		_mapMode = MapMode::Debug;
		if (std::exchange(_windowChanged, false))
		{
			SetWindowLongPtrW(hwnd, GWL_STYLE, _savedStyle);
			SetWindowPlacement(hwnd, &_savedPlacement);
			SetWindowPos(hwnd, nullptr, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
		}
		if (!bMinimized) App::OnResize();
		_resizePending = false;
		_loadingScreen.reset();
		Engine::UI::SetSettingsEditingEnabled(true);
		EnableLauncherSettingsReset();
		_info.ShowSettings(completed || (failed && error.empty()), error);
		SetCaptionTimingEnabled(true);
		RefreshWindowCaption();
		Log::Info("Bistro", "Returned to benchmark settings; VSync on");
	}
	std::wstring StatusCaption() const override
	{
		if (_benchmark.Active()) return _benchmark.Caption() + L" | Esc: cancel";
		if (_map && _mapMode == MapMode::Open) return L"Open map";
#if defined(_DEBUG) || defined(DEBUG)
		if (_map && _mapMode == MapMode::Debug) return L"Debug map | WASD + RMB: camera | F1: settings | F8: textures | Esc: launcher";
#endif
		return L"Benchmark settings";
	}
	bool OnKeyReleased(WPARAM key) override
	{
		if (_map && _mapMode != MapMode::Benchmark)
		{
			if (key == VK_ESCAPE)
			{
				if (!_loadingScreen) _leaveMap = true;
				return true;
			}
#if defined(_DEBUG) || defined(DEBUG)
			if (key == VK_F8)
			{
				using BistroRender::SceneTextureInspector;
				SceneTextureInspector::SetVisible(!SceneTextureInspector::Visible());
				return true;
			}
#endif
			return false; // The engine settings window handles F1 and its own input.
		}
		if (key == VK_ESCAPE && _map) { _benchmark.RequestCancel(); return true; }
		return (key == VK_F1 && _map) || key == VK_F6 || key == VK_F7 || key == VK_F8;
	}
	uint64_t _legNumber = 0;
	bool _escapeForWidget = false, _leaveMap = false;
	std::optional<BistroLoadingScreen> _loadingScreen;
	HMONITOR _mapMonitor = nullptr;
	BistroLoadingScreen::Phase _loadingPhase = BistroLoadingScreen::Renderer;
	MapMode _mapMode = MapMode::Debug;
	std::optional<std::chrono::steady_clock::time_point> _openMapLastPresent;
	bool _openMapGpuTimings = false;
	bool _settingsPresented = false, _windowChanged = false;
	WINDOWPLACEMENT _savedPlacement{};
	LONG_PTR _savedStyle = 0;

	void StopBenchmark(const char* status = "cancelled", const std::string& reason = {})
	{
		if (_benchmark.Active() && _map)
			_benchmark.Stop(*Locator.GetModule<SceneManagerModule>()->GetWorld(), *Locator.GetModule<ConsoleModule>(),
			    *_bistroPipeline, status, reason);
	}
	bool StopFailedBenchmark(HRESULT failure = S_OK, const std::string& detail = "Unknown exception", const char* status = "error")
	{
		if (_benchmark.CanStart()) return false;
		const auto* submit = _bistroPipeline ? _bistroPipeline->TryBenchmarkSubmissions() : nullptr;
		const auto [device, reason] = submit ? submit->RemovedDevice() : std::pair{BistroRender::Invalid, HRESULT(S_OK)};
		const bool lost = device != BistroRender::Invalid || failure == DXGI_ERROR_DEVICE_REMOVED ||
		    failure == DXGI_ERROR_DEVICE_HUNG || failure == DXGI_ERROR_DEVICE_RESET || failure == DXGI_ERROR_DRIVER_INTERNAL_ERROR;
		if (lost) status = "device lost";
		else if (failure == E_OUTOFMEMORY) status = "out of memory";
		std::string message = detail;
		const auto code = [](HRESULT result) {
			char value[11]{};
			std::snprintf(value, sizeof(value), "0x%08lx", static_cast<unsigned long>(result));
			return std::string(value);
		};
		if (FAILED(failure)) message = code(failure) + " " + message;
		if (device != BistroRender::Invalid)
			message = submit->AdapterLabel(device) + " GetDeviceRemovedReason " + code(reason) + " | " + message;
		if (_benchmark.Active()) StopBenchmark(status, message);
		else
		{
			const auto* stage = !_benchmark.PendingLaunch() ? "Finalizing benchmark" :
			    _loadingPhase == BistroLoadingScreen::FirstFrame ? "First frame" : "Map startup";
			_benchmark.AbortLaunch(std::string(stage) + ": " + message, BistroBenchmark::Outcome::Failed, status);
		}
		return lost;
	}

	void StopOpenMapTimings()
	{
		_openMapLastPresent.reset();
		if (!std::exchange(_openMapGpuTimings, false)) return;
		auto& submissions = _bistroPipeline->BenchmarkSubmissions();
		submissions.EndBenchmarkWaits();
		submissions.TakeBenchmarkPackets();
	}
	void PrepareLauncherMemory()
	{
		_memoryPreviewAttempted = true;
		const auto& map = *_info.SelectedLaunch().Level;
		const auto directory = std::filesystem::absolute(ASSETS_FOLDER) / map.Scene;
		_loadingPhase = BistroLoadingScreen::SceneAssets;
		_loadingScreen.emplace(GetWindow()->GetWindowHandle(), L"Estimating Bistro GPU memory", nullptr);
		try
		{
			if (!LoadWithProgress(L"Reading scene sizes", [&] {
				if (const auto assets = WorldLoader::PrepareObjSceneFootprint(directory, false))
					_memoryScene = DescribeMemoryScene(map, *assets, false);
			}))
				_autoBenchmarkPending = false;
		}
		catch (const std::exception& error)
		{
			Log::Warning("Memory", "Cannot estimate Bistro memory in settings: ", error.what());
		}
		_loadingScreen.reset();
		_memoryUiResults.clear();
		Timer.Tick(0);
	}

	BistroPlacement::Size ReuseInternalSize(const ConsoleModule& console, BistroPlacement::Size size,
	    const ConsoleVariablePatch& patch) const
	{
		const BistroMemory::Detail::Settings settings{console, patch};
		const std::array<int, 3> reconstruction{settings.Int(L"Render.Upscaler.Provider"),
		    settings.Int(L"Render.Upscaler.Quality"), settings.Int(L"Render.Post.Adapter", -1)};
		return size == _residentOutput && reconstruction == _residentReconstruction ? _residentInternal : BistroPlacement::Size{};
	}

	RenderPipelineCommonData::ReconstructionGridAdmission PredictSdkGrid(BistroMemory::Size output,
	    const BistroMemory::Detail::Settings& settings)
	{
		const auto provider = GDX12UpscalerProvider(settings.Int(L"Render.Upscaler.Provider"));
		if (provider == GDX12UpscalerProvider::NIS && !_benchmark.UsesAvailableMemory())
		{
			// A failed NIS setup must not silently allocate the Native grid that failed admission.
			auto* primary = Locator.GetModule<RenderModule>()->GetPrimaryDevice();
			auto* post = primary;
			if (const auto adapter = settings.Int(L"Render.Post.Adapter", -1); adapter >= 0)
			{
				auto& submit = _bistroPipeline->BenchmarkSubmissions();
				post = &submit.Device(submit.SelectAdapter(adapter));
			}
			return {output, BistroMemory::Detail::InternalSize(settings, output), provider,
			    GDX12UpscalerQuality(settings.Int(L"Render.Upscaler.Quality")), primary, post};
		}
		if (provider != GDX12UpscalerProvider::XeSS && provider != GDX12UpscalerProvider::FSR &&
		    provider != GDX12UpscalerProvider::DLSS) return {};
		const auto quality = GDX12UpscalerQuality(settings.Int(L"Render.Upscaler.Quality"));
		auto& submit = _bistroPipeline->BenchmarkSubmissions();
		const auto owner = submit.SelectAdapter(settings.Int(L"Render.Post.Adapter", -1));
		const auto query = [&](BistroRender::Id id) {
			const auto key = std::make_tuple(output, id, provider, quality);
			const auto found = _sdkGrids.find(key);
			if (found != _sdkGrids.end()) return found->second;
			const auto grid = QuerySdkRenderSize(submit.Device(id), provider, quality, output.first, output.second);
			return _sdkGrids.emplace(key, grid).first->second;
		};
		auto grid = query(owner);
		if (!grid.first || !grid.second) grid = output;
		else if (owner)
		{
			// A rejected remote Post can switch back to a differently sized primary SDK context.
			const auto local = query(0);
			if (!local.first || !local.second) grid = output;
			else grid = {(std::max)(grid.first, local.first), (std::max)(grid.second, local.second)};
		}
		return {output, grid, provider, quality, &submit.Device(0), &submit.Device(owner)};
	}

	std::string CheckBenchmarkMemory(const ConsoleVariablePatch& patch)
	{
		const auto console = Locator.GetModule<ConsoleModule>();
		const BistroMemory::Detail::Settings settings{*console, patch};
		if (!BistroPlacement::AllowsAutomaticReconstruction(settings.Int(L"Render.Upscaler.Provider"),
		    settings.Int(L"Render.Upscaler.Quality")))
			return "TAA upscaling is unavailable in automatic Bistro search";
		const auto admission = PredictSdkGrid(_memoryOutput, settings);
		const auto reason = CheckMemory(_memoryOutput, patch, admission.Grid, true, !_benchmark.UsesAvailableMemory());
		if (reason.empty())
			Locator.GetModule<RenderModule>()->GetRenderPipelineCommonData()->AdmittedReconstructionGrid = admission;
		return reason;
	}

	BistroMemory::Scene LiveMemoryScene()
	{
		auto result = _memoryScene;
		const auto render = Locator.GetModule<RenderModule>();
		const auto [vertex, index] = render->SceneGeometrySizes();
		result.VertexBytes = (std::max)(result.VertexBytes, vertex);
		result.IndexBytes = (std::max)(result.IndexBytes, index);
		if (_map && _map->MaterialMemory && _map->MaterialMemory->Revision == render->ImportedMaterialRevision())
			result.LoadedMaterialBytes = _map->MaterialMemory->Bytes;
		return result;
	}

	BistroMemory::Footprint MemoryDemand(BistroPlacement::Size size, const ConsoleVariablePatch& patch, BistroMemory::Size internal = {})
	{
		const auto console = Locator.GetModule<ConsoleModule>();
		auto* device = Locator.GetModule<RenderModule>()->GetPrimaryDevice();
		if (!internal.first) internal = ReuseInternalSize(*console, size, patch);
		if (!_map)
			return BistroMemory::Demand(*console, *device, size, LiveMemoryScene(), patch, internal);
		auto active = patch;
		active.emplace_back(RenderModule::MaterialMaxDimension.GetName(), std::to_string(_loadedMaterialLimit));
		return BistroMemory::Demand(*console, *device, size, LiveMemoryScene(), active, internal);
	}

	std::string ReplicaPlacementError(const ConsoleVariablePatch& patch)
	{
		if (!_map) return {};
		const auto console = Locator.GetModule<ConsoleModule>();
		const BistroMemory::Detail::Settings settings{*console, patch};
		auto render = Locator.GetModule<RenderModule>();
		auto& submit = _bistroPipeline->BenchmarkSubmissions();
		const auto check = [&](std::wstring_view name) -> std::string {
			const auto index = settings.Int(name, -1);
			if (index < 0 || index == settings.Int(L"Render.Device.PrimaryAdapter")) return {};
			const auto id = submit.SelectAdapter(index);
			if (id && render->HasSceneReplica(submit.Device(id))) return {};
			const auto found = _peerReplicaStatus.find(index);
			return found == _peerReplicaStatus.end() || found->second.empty()
			    ? "Requested GPU has no scene replica" : found->second;
		};
		const int quality = settings.Int(L"Render.ReflectionProbes.Enabled") ? settings.Int(L"Render.ReflectionProbes.Quality") : 0;
		const int count = settings.Int(L"Render.ReflectionProbes.Count");
		if (quality)
			for (int i = 0; i < (count && !settings.Int(L"Render.ReflectionProbes.UseQualityPreset") ? count : quality) &&
			                i < int(BistroReflections::AdapterNames.size()); ++i)
				if (const auto reason = check(BistroReflections::AdapterNames[i]); !reason.empty()) return reason;
		if (const auto reason = check(L"Render.WBOIT.Adapter"); !reason.empty()) return reason;
		if (settings.Int(L"Render.Shadows.Sun.Resolution") > 0)
			if (const auto reason = check(L"Render.Shadows.Sun.Adapter"); !reason.empty()) return reason;
		if (settings.Int(L"Render.Shadows.Local.Resolution") > 0)
			for (int page = 0; page < settings.Int(L"Render.Shadows.Local.AtlasCount"); ++page)
			{
				RegisterLocalShadowPageSettings(UINT(page));
				if (const auto reason = check(LocalShadowPageAdapterName(UINT(page))); !reason.empty()) return reason;
			}
		return {};
	}

	void ReadAllocatedShadows(BistroMemory::Footprint& resident, BistroRender::Id owner)
	{
		using Resource = BistroMemory::Resource;
		const auto& sun = resident.Allocations[size_t(Resource::Sun)].Shape;
		const auto actual = _bistroPipeline->AllocatedShadowMemory(owner, sun.empty() ? 0u : UINT(sun.front()));
		resident.Allocations[size_t(Resource::Sun)].Size = actual.Sun;
		auto& local = resident.Allocations[size_t(Resource::LocalShadows)];
		local.Size = local.RetiresBeforeReplacement = actual.Local;
		resident.Allocations[size_t(Resource::ProbeVertices)].Size = actual.ProbePose;
		resident.Allocations[size_t(Resource::ShadowBaseline)].Size = actual.ShadowBaseline;
		resident.Allocations[size_t(Resource::SunVertices)].Size = actual.SunPose;
		resident.Allocations[size_t(Resource::LocalShadowVertices)].Size = actual.LocalPose;
	}

	static void ObserveWaterRing(BistroMemory::Footprint& resident, uint64_t shared)
	{
		if (!resident.UnifiedMemory) return;
		auto& ring = resident.Allocations[size_t(BistroMemory::Resource::WaterShared)];
		ring.Size = (std::min)(ring.Size, shared);
	}

	uint64_t WaterSharedResident(const ConsoleModule& console, const ConsoleVariablePatch& patch) const
	{
		const BistroMemory::Detail::Settings settings{console, patch};
		const int owner = settings.Int(L"Render.Water.Adapter", -1);
		return owner >= 0 ? _bistroPipeline->WaterSharedBytes(BistroRender::Id(owner + 1)) : 0;
	}

	std::string CheckMemory(BistroPlacement::Size size, const ConsoleVariablePatch& patch, BistroMemory::Size internal = {},
	                        bool reportAdmission = false, bool retryLocalShadows = false)
	{
		if (!size.first || !size.second) return {};
		if (const auto error = ReplicaPlacementError(patch); !error.empty()) return error;
		const auto console = Locator.GetModule<ConsoleModule>();
		auto* device = Locator.GetModule<RenderModule>()->GetPrimaryDevice();
		const auto required = MemoryDemand(size, patch, internal);
		auto resident = _memoryResident.value_or(BistroMemory::Footprint{});
		const auto render = Locator.GetModule<RenderModule>();
		const auto* common = render->GetRenderPipelineCommonData();
		const size_t swap = size_t(BistroMemory::Resource::Swapchain);
		if (size == BistroPlacement::Size{common->WindowWidth, common->WindowHeight})
			resident.Allocations[swap] = required.Allocations[swap];
		else
			resident.Allocations[swap] = {};
		auto& geometry = resident.Allocations[size_t(BistroMemory::Resource::Geometry)];
		geometry.Size = (std::min)(geometry.Size, render->SceneGeometryAllocatedBytes());
		auto& material = resident.Allocations[size_t(BistroMemory::Resource::Textures)];
		if (_map && _map->MaterialMemory)
		{
			if (_map->MaterialMemory->Revision == render->ImportedMaterialRevision())
				material = required.Allocations[size_t(BistroMemory::Resource::Textures)];
			else material = {};
		}
		else if (!material.Shape.empty())
			material.Size = (std::min)(material.Size, render->ImportedMaterialBytes(UINT(material.Shape.front())));
		ReadAllocatedShadows(resident, 0);
		auto& sun = resident.Allocations[size_t(BistroMemory::Resource::Sun)];
		const auto& requestedSun = required.Allocations[size_t(BistroMemory::Resource::Sun)];
		// Primary CSM keeps its destination atlas when only the remote cascade placement changes.
		if (!sun.Shape.empty() && !requestedSun.Shape.empty() && sun.Shape.front() == requestedSun.Shape.front())
			sun.Shape = requestedSun.Shape;

		ObserveWaterRing(resident, WaterSharedResident(*console, {}));
		const auto shared = WaterSharedResident(*console, patch);
		if (const auto reason = BistroMemory::CheckWorkingMemory(*device, required, resident, shared, true); !reason.empty())
			return reason;
		const bool dxgiBudgetOnly = _benchmark.Active() && _benchmark.UsesAvailableMemory();
		auto admission = BistroMemory::Check(*device, required, resident, dxgiBudgetOnly);
		const auto local = size_t(BistroMemory::Resource::LocalShadows);
		if (retryLocalShadows && !admission.Fits() && admission.Known && admission.Required != BistroMemory::Unknown &&
		    resident.Allocations[local].Size && required.Allocations[local].Size > resident.Allocations[local].Size)
		{
			// Remote tile transfers still occupy DXGI budget until the previous layout retires.
			_bistroPipeline->RetireLocalShadows();
			ReadAllocatedShadows(resident, 0);
			admission = BistroMemory::Check(*device, required, resident, dxgiBudgetOnly);
		}
		if (reportAdmission && admission.Known && admission.Required != BistroMemory::Unknown)
			Log::Info("Memory", device->GetDeviceFeatures().Name, " placement probe: additional ",
				admission.Required,
				" bytes, available ", admission.Available, " bytes");
		if (!admission.Fits()) return device->GetDeviceFeatures().Name + " " + admission.Reason();
		return CheckPeerMemory(size, patch, internal);
	}

	std::string CheckPeerMemory(BistroPlacement::Size size, const ConsoleVariablePatch& patch,
	    BistroMemory::Size internal = {})
	{
		if (_peerReplicaStatus.empty()) return {};
		const auto console = Locator.GetModule<ConsoleModule>();
		if (!internal.first) internal = ReuseInternalSize(*console, size, patch);

		auto& submit = _bistroPipeline->BenchmarkSubmissions();
		for (const auto& [index, status] : _peerReplicaStatus)
		{
			const auto id = submit.SelectAdapter(index);
			if (!id)
			{
				auto& primary = submit.Device(0);
				if (BistroMemory::Demand(*console, primary, size, _memoryScene, patch, internal, index).ResidentBytes())
					return status;
				continue;
			}
			auto& peer = submit.Device(id);
			const auto demand = BistroMemory::Demand(*console, peer, size, LiveMemoryScene(), patch, internal, index);
			if (!demand.ResidentBytes()) continue;
			const auto previous = _residentPeerMemory.find(index);
			auto resident = previous == _residentPeerMemory.end() ? BistroMemory::Footprint{} : previous->second;
			ReadAllocatedShadows(resident, id);

			const auto shared = _bistroPipeline->WaterSharedBytes(id);
			ObserveWaterRing(resident, shared);
			if (const auto reason = BistroMemory::CheckWorkingMemory(peer, demand, resident, shared, false); !reason.empty())
				return submit.AdapterLabel(id) + " " + reason;
			const auto check = BistroMemory::Check(peer, demand, resident, _benchmark.Active() && _benchmark.UsesAvailableMemory());
			if (!check.Fits()) return submit.AdapterLabel(id) + " " + check.Reason();
		}
		return {};
	}

	std::string CachedMemoryCheck(BistroPlacement::Size size, const ConsoleVariablePatch& patch)
	{
		const auto now = std::chrono::steady_clock::now();
		const auto revision = IConsoleVariable::ValueRevision();
		if (_memoryUiSize != size || _memoryUiRevision != revision || now >= _memoryUiExpiry)
		{
			_memoryUiSize = size;
			_memoryUiRevision = revision;
			_memoryUiExpiry = now + std::chrono::milliseconds(500);
			_memoryUiResults.clear();
		}
		const auto existing = _memoryUiResults.find(patch);
		if (existing != _memoryUiResults.end()) return existing->second;
		return _memoryUiResults.try_emplace(patch, CheckMemory(size, patch)).first->second;
	}

	BistroMemory::Scene DescribeMemoryScene(const BistroRun::Map& map, const WorldLoader::ObjAssetFootprint& assets, bool loadCharacters)
	{
		const auto* launch = _benchmark.PendingLaunch();
		const bool fullPopulation = launch && launch->Kind == BistroRun::Mode::Profile && BistroPlacement::DefinitionFor(launch->Profile).ReplayDensity;
		const auto actors = BistroCharacters::DescribeGeometry(loadCharacters, fullPopulation);
		const auto revision = _memoryScene.Revision + (_memoryScenePath != map.Scene);
		_memoryScenePath = map.Scene;
		return {assets.VertexBytes + actors.SourceVertices + actors.PosedVertices, assets.IndexBytes + actors.Indices,
		    assets.Textures, revision, actors.PosedVertices};
	}

	void PrepareMapQuality(const BistroRun::Map& map, const WorldLoader::ObjAssetFootprint& assets)
	{
		_memoryScene = DescribeMemoryScene(map, assets, true);
		_memoryUiResults.clear();
		const auto* launch = _benchmark.PendingLaunch();
		const bool automatic = launch && launch->Kind != BistroRun::Mode::Manual;
		ConsoleVariablePatch patch = launch ? launch->Settings : ConsoleVariablePatch{};
		if (automatic)
		{
			const auto console = Locator.GetModule<ConsoleModule>();
			const auto set = [&](std::wstring_view name, std::string value) {
				const auto found = std::find_if(patch.begin(), patch.end(), [&](const auto& entry) {
					return entry.first.size() == name.size() && _wcsnicmp(entry.first.data(), name.data(), name.size()) == 0;
				});
				if (found == patch.end())
				{
					patch.emplace_back(name, std::move(value));
					return patch.size() - 1;
				}
				found->second = std::move(value);
				return size_t(std::distance(patch.begin(), found));
			};
			const auto* search = launch->Kind == BistroRun::Mode::Profile ? &BistroPlacement::DefinitionFor(launch->Profile) : nullptr;
			const bool quality = search && launch->Profile == BistroPlacement::Quality;
			const bool medium = search && search->InitialLevel == BistroPlacement::Medium;
			const auto unsupported = BistroPlacement::QueryUnsupportedTechniques(
			    *Locator.GetModule<RenderModule>()->GetPrimaryDevice());
			if (search && search->ForceNativeStart)
				set(L"Render.FrameGeneration.Provider", "0");
			const BistroMemory::Detail::Settings settings{*console, patch};
			if ((search && search->ForceNativeStart) || !BistroPlacement::AllowsAutomaticReconstruction(settings.Int(L"Render.Upscaler.Provider"),
			    settings.Int(L"Render.Upscaler.Quality")))
			{
				set(L"Render.Upscaler.Provider", std::to_string(int(GDX12UpscalerProvider::TAA)));
				set(L"Render.Upscaler.Quality", std::to_string(int(GDX12UpscalerQuality::NativeAA)));
			}
			constexpr std::wstring_view suffix = L".Adapter";
			for (const auto* variable : console->GetConsoleVariables(L"Render."))
			{
				const auto name = variable->GetName();
				if (!variable->HasFlag(EConsoleVariableFlags::ReadOnly) && name.size() > suffix.size() &&
				    std::wstring_view(name).substr(name.size() - suffix.size()) == suffix)
					set(name, "-1");
			}
			struct StartupLevel
			{
				size_t Index;
				std::vector<int> Choices;
				int High, Medium;
			};
			std::vector<StartupLevel> levels;
			for (const auto& technique : map.Techniques)
			{
				if (const auto* reason = unsupported[size_t(technique.Id)])
				{
					if (technique.Enable) set(technique.Enable, "false");
					Log::Info("Bistro", "Startup ", technique.Pass, " disabled: ", reason);
					continue;
				}
				if (!technique.Quality || (technique.Enable && !console->FindConsoleVariable(technique.Enable).GetBool()))
					continue;
				const auto& variable = console->FindConsoleVariable(technique.Quality);
				std::vector<int> choices;
				if (technique.Id == BistroPlacement::TechniqueId::SunShadows) choices = {512, 1024, 2048, 4096};
				else if (technique.Id == BistroPlacement::TechniqueId::LocalShadows) choices = {128, 256, 512, 1024};
				else
					for (int i = 0; i < variable.GetEnumCount(); ++i)
					{
						const int level = variable.GetEnumFirstValue() + i;
						const auto name = variable.GetEnumValueName(level);
						if (name == "Low" || name == "Mid" || name == "Medium" || name == "High" ||
						    name == "Epic" || name == "Ultra") choices.push_back(level);
					}
				choices.erase(std::remove_if(choices.begin(), choices.end(), [&](int level) {
					return !variable.IsValidString(std::to_string(level));
				}), choices.end());
				if (choices.empty() || (technique.ScaledOff && !variable.GetInt())) continue;
				if (technique.Id == BistroPlacement::TechniqueId::ReflectionProbes)
					set(L"Render.ReflectionProbes.UseQualityPreset", "true");
				int high = choices.back(), mid = high;
				if (search)
				{
					if (technique.Id == BistroPlacement::TechniqueId::SunShadows)
					{
						high = 2048;
						mid = 1024;
					}
					else if (technique.Id == BistroPlacement::TechniqueId::LocalShadows)
					{
						high = GetLocalShadowProfile(GDX12LocalShadowLevel::High).Face;
						mid = GetLocalShadowProfile(GDX12LocalShadowLevel::Medium).Face;
					}
					else
					{
						high = variable.GetInt();
						mid = -1;
						for (int level : choices)
						{
							const auto name = variable.GetEnumValueName(level);
							if (name == "High") high = level;
							if (name == "Mid" || name == "Medium") mid = level;
						}
						if (mid < 0) mid = high;
					}
				}
				const size_t index = set(technique.Quality, std::to_string(medium ? mid : high));
				levels.push_back({index, std::move(choices), high, mid});
			}
			if (quality)
			{
				set(L"Render.ReflectionProbes.Implementation", std::to_string(BistroPlacement::Config{}.ProbeCapture));
				set(L"Render.ReflectionProbes.First.Implementation", "-1");
				// Textures stay loaded for the entire search. Keep the requested limit whenever possible.
				const auto limit = RenderModule::MaterialMaxDimension.GetValue();
				std::vector<UINT> limits{limit};
				for (const UINT mip : {2048u, 1024u, 512u, 256u})
					if (!limit || mip < limit) limits.push_back(mip);
				const auto select = [&](GDX12UpscalerQuality preset) {
					const bool native = preset == GDX12UpscalerQuality::NativeAA;
					set(L"Render.Upscaler.Provider", std::to_string(int(native ? GDX12UpscalerProvider::TAA : GDX12UpscalerProvider::NIS)));
					set(L"Render.Upscaler.Quality", std::to_string(int(preset)));
					for (const UINT mip : limits)
					{
						set(RenderModule::MaterialMaxDimension.GetName(), std::to_string(mip));
						for (const auto tier : {BistroPlacement::High, BistroPlacement::Medium, BistroPlacement::Low})
						{
							for (const auto& level : levels)
								patch[level.Index].second = std::to_string(tier == BistroPlacement::High ? level.High :
								    tier == BistroPlacement::Medium ? level.Medium : level.Choices.front());
							const auto reason = CheckMemory(_memoryOutput, patch);
							Log::Info("Memory", "Quality startup ", native ? "Native" : "NIS", " preset=", int(preset),
							    " tier=", tier == BistroPlacement::High ? "High" : tier == BistroPlacement::Medium ? "Medium" : "Low",
							    " material limit=", mip, " ", reason.empty() ? "admitted" : reason);
							if (reason.empty()) return true;
						}
					}
					return false;
				};
				if (!select(GDX12UpscalerQuality::NativeAA) && launch->AllowUpscalers)
					for (const auto preset : {GDX12UpscalerQuality::Quality, GDX12UpscalerQuality::Balanced, GDX12UpscalerQuality::Performance})
						if (select(preset)) break;
			}
			else if (!CheckMemory(_memoryOutput, patch).empty())
			{
				for (const auto& level : levels) patch[level.Index].second = std::to_string(level.Choices.front());
				if (search && search->AllowUpscaledMemoryFallback && launch->AllowUpscalers && !CheckMemory(_memoryOutput, patch).empty())
				{
					set(L"Render.Upscaler.Provider", std::to_string(int(GDX12UpscalerProvider::NIS)));
					set(L"Render.Upscaler.Quality", std::to_string(int(GDX12UpscalerQuality::Performance)));
				}
				if (!CheckMemory(_memoryOutput, patch).empty())
				{
					const auto limit = RenderModule::MaterialMaxDimension.GetValue();
					for (const UINT mip : {2048u, 1024u, 512u, 256u})
					{
						if (limit && mip >= limit) continue;
						set(RenderModule::MaterialMaxDimension.GetName(), std::to_string(mip));
						if (CheckMemory(_memoryOutput, patch).empty()) break;
					}
				}
				if (!search && CheckMemory(_memoryOutput, patch).empty())
					for (const auto& level : levels)
						for (auto it = level.Choices.rbegin(); it != level.Choices.rend(); ++it)
						{
							patch[level.Index].second = std::to_string(*it);
							if (CheckMemory(_memoryOutput, patch).empty()) break;
						}
			}
			if (const auto reason = CheckMemory(_memoryOutput, patch); !reason.empty())
				throw MapStartupError("memory budget", reason);
			if (quality)
				Locator.GetModule<RenderModule>()->GetRenderPipelineCommonData()->AdmittedReconstructionGrid =
				    PredictSdkGrid(_memoryOutput, settings);
			if (const auto applied = console->ApplyPatch(patch, &_startupQualityRestore); !applied.Error.empty())
				throw ConsoleConfigError(applied.Error);
		}
		else if (const auto reason = CheckMemory(_memoryOutput, patch); !reason.empty())
			throw MapStartupError("memory budget", reason);
	}

	void PreparePeerReplicas(RenderModule& render)
	{
		const auto console = Locator.GetModule<ConsoleModule>();
		auto& submit = _bistroPipeline->BenchmarkSubmissions();
		for (const int index : submit.BenchmarkAdapterIndices(true))
		{
			const auto id = submit.SelectAdapter(index);
			if (!id)
			{
				_peerReplicaStatus.emplace(index, "Requested GPU is unavailable: " + submit.AdapterLabel(index + 1));
				continue;
			}
			auto& peer = submit.Device(id);
			const auto owner = std::to_string(index);
			const auto requested = BistroMemory::PeerTechniqueBytes(*console, peer, _memoryOutput, index, LiveMemoryScene());
			RegisterLocalShadowPageSettings(0);
			const std::wstring roles[]{BistroReflections::AdapterNames.front(), L"Render.WBOIT.Adapter",
			    L"Render.Shadows.Sun.Adapter", LocalShadowPageAdapterName(0)};
			uint64_t reserve = (std::numeric_limits<uint64_t>::max)();
			for (const auto& role : roles)
			{
				const auto bytes = BistroMemory::PeerTechniqueBytes(*console, peer, _memoryOutput, index, LiveMemoryScene(),
				    {{role, owner}});
				if (bytes) reserve = (std::min)(reserve, bytes);
			}
			const auto reasonReserve = _mapMode == MapMode::Benchmark && _benchmark.PendingLaunch() &&
			    _benchmark.PendingLaunch()->Kind == BistroRun::Mode::Manual && requested ? requested : reserve;
			const auto allocationReserve = reasonReserve == (std::numeric_limits<uint64_t>::max)() ? 0 : reasonReserve;
			ReportLoading(L"Preparing a scene replica on " + std::filesystem::u8path(submit.AdapterLabel(id)).wstring());
			auto reason = render.PrepareSceneReplica(peer, allocationReserve);
			if (!reason.empty())
			{
				reason = submit.AdapterLabel(id) + " has no scene replica: " + reason;
				Log::Warning("Memory", reason);
			}
			_peerReplicaStatus.emplace(index, std::move(reason));
		}
	}

	void RememberResidentMemory(RenderModule& render)
	{
		const auto* common = render.GetRenderPipelineCommonData();
		const BistroPlacement::Size internal{common->DownscaledWidth, common->DownscaledHeight};
		const auto console = Locator.GetModule<ConsoleModule>();
		const ConsoleVariablePatch sceneSettings{{std::wstring(RenderModule::MaterialMaxDimension.GetName()), std::to_string(_loadedMaterialLimit)}};
		_memoryResident = BistroMemory::Demand(*console, *render.GetPrimaryDevice(), _memoryOutput, LiveMemoryScene(), sceneSettings, internal);
		const auto& reconstruction = render.GetReconstructionStatus();
		const auto& postDevice = _bistroPipeline->BenchmarkSubmissions().Device(_bistroPipeline->BenchmarkPostDevice());
		const bool admitted = common->AdmittedReconstructionGrid.AppliesTo(_memoryOutput, reconstruction.Requested, &postDevice);
		_residentInternal = admitted && !reconstruction.FallbackReason.empty() ? BistroMemory::Size{} : internal;
		if (admitted && reconstruction.FallbackReason.empty() &&
		    reconstruction.Effective == reconstruction.Requested.Provider && internal.first && internal.second)
			_sdkGrids[{_memoryOutput, _bistroPipeline->BenchmarkPostDevice(), reconstruction.Effective,
			    reconstruction.Requested.Quality}] = internal;
		const BistroMemory::Detail::Settings settings{*console, sceneSettings};
		_residentReconstruction = {settings.Int(L"Render.Upscaler.Provider"), settings.Int(L"Render.Upscaler.Quality"),
		    settings.Int(L"Render.Post.Adapter", -1)};
		auto& submit = _bistroPipeline->BenchmarkSubmissions();
		for (const auto& [index, status] : _peerReplicaStatus)
		{
			const auto id = submit.SelectAdapter(index);
			if (id)
				_residentPeerMemory[index] = BistroMemory::Demand(*console, submit.Device(id), _memoryOutput, LiveMemoryScene(), {}, internal, index);
		}
		if (reconstruction.Effective != reconstruction.Requested.Provider || !reconstruction.FallbackReason.empty())
		{
			const auto clearContext = [](BistroMemory::Footprint& footprint) {
				footprint.Allocations[size_t(BistroMemory::Resource::Reconstruction)] = {};
				footprint.Allocations[size_t(BistroMemory::Resource::NisTables)] = {};
			};
			clearContext(*_memoryResident);
			for (auto& entry : _residentPeerMemory) clearContext(entry.second);
		}
		_residentOutput = _memoryOutput;
		_memoryRevision = IConsoleVariable::ValueRevision();
		_memoryUiResults.clear();
	}

	void EnableLauncherSettingsReset()
	{
		Engine::UI::SetSettingsReset([this] { return ResetRenderParameters(); });
	}
	std::string ResetRenderParameters()
	{
		auto& console = *Locator.GetModule<ConsoleModule>();
		const auto queues = BistroBenchmark::DefaultsPath();
		auto backup = queues;
		backup += L".reset.bak";
		std::error_code error;
		const bool hasQueueDefaults = std::filesystem::exists(queues, error);
		if (error) return "Cannot read queue defaults: " + error.message();

		ConsoleVariablePatch reset;
		for (const auto* variable : console.GetConsoleVariables(L"Render."))
		{
			if (variable->HasFlag(EConsoleVariableFlags::ReadOnly)) continue;
			const auto name = variable->GetName();
			std::string value;
			if (const auto preset = _renderDefaults.find(name); preset != _renderDefaults.end())
				value = preset->second;
			else if (LocalShadowPageAdapterIndex(name)) value = std::to_string(DefaultLocalShadowPageAdapter);
			else if (LocalShadowPageCrossSyncIndex(name)) value = std::to_string(int(DefaultLocalShadowPageCrossSync));
			else continue;
			if (variable->GetString() != value) reset.emplace_back(name, std::move(value));
		}
		ConsoleVariablePatch previous;
		if (const auto applied = console.ApplyPatch(reset, &previous); !applied.Error.empty())
			return "Cannot apply render defaults: " + applied.Error;

		if (hasQueueDefaults) std::filesystem::rename(queues, backup, error);
		std::string failure;
		if (error) failure = "Cannot archive queue defaults: " + error.message();
		else if (const auto saved = console.RemoveIniPrefix(ConsoleModule::GetOverrideConfigPath(), L"Render.");
		    !saved.Error.empty())
		{
			failure = "Cannot clear render overrides: " + saved.Error;
			if (hasQueueDefaults)
			{
				std::filesystem::rename(backup, queues, error);
				if (error) failure += ". Cannot restore queue defaults: " + error.message();
			}
		}
		if (!failure.empty())
		{
			if (const auto restored = console.ApplyPatch(previous); !restored.Error.empty())
				failure += ". Cannot restore render parameters: " + restored.Error;
		}
		return failure;
	}
	// WM_SIZE can arrive inside a benchmark patch. Resize once all requested settings are known.
	void OnResize() override { _resizePending = true; }
	bool _resizePending = false;
	std::vector<DeviceDesc> _adapters;
	const RenderDefaults _renderDefaults;
	Entity _skyEntity = InvalidEntity;
	double _sunCyclePhase = 0;
	struct MapScene
	{
		struct LoadedMaterials { uint64_t Bytes, Revision; };
		std::optional<LoadedMaterials> MaterialMemory;
		BistroGrass::Scene Grass;
		BistroCharacters::Scene Characters{20261122};
		BistroWater::Scene Water;
		BistroReflections::Scene Reflections;
		std::unique_ptr<BistroBounds::Scene> Bounds;
	};
	std::unique_ptr<MapScene> _map;
	BistroBenchmark _benchmark;
	BistroMemory::Scene _memoryScene;
	std::string _memoryScenePath;
	std::optional<BistroMemory::Footprint> _memoryResident;
	bool _memoryPreviewAttempted = false;
	UINT _loadedMaterialLimit = 0;
	std::array<int, 3> _residentReconstruction{};
	std::map<std::tuple<BistroMemory::Size, BistroRender::Id, GDX12UpscalerProvider, GDX12UpscalerQuality>,
	    BistroMemory::Size> _sdkGrids;
	BistroPlacement::Size _memoryOutput{}, _residentOutput{}, _residentInternal{}, _memoryUiSize{};
	uint64_t _memoryRevision = UINT64_MAX, _memoryUiRevision = UINT64_MAX;
	std::map<int, std::string> _peerReplicaStatus;
	std::map<int, BistroMemory::Footprint> _residentPeerMemory;
	std::chrono::steady_clock::time_point _memoryUiExpiry{};
	std::map<ConsoleVariablePatch, std::string> _memoryUiResults;
	ConsoleVariablePatch _startupQualityRestore;
	BistroTaskbar _taskbar;
	bool _autoBenchmarkPending = false;
	bool _nativeQualityExperiment = false;
	bool _fullQualityExperiment = false;
	bool _performanceExperiment = false;
	BistroInfoPanel _info;
	BistroRenderPipeline* _bistroPipeline = nullptr;
	void InitializeSky(World& world)
	{
		_sunCyclePhase = 0;
		_skyEntity = world.GetSkyEntity();
		Require(world.GetECS().Has<SkyBoxComponent>(_skyEntity) && world.GetECS().Has<LightComponent>(_skyEntity),
		        "Bistro sky must use the existing Sun");
		if (!world.GetECS().Has<SkyAtmosphereComponent>(_skyEntity))
		{
			world.GetECS().Add<SkyAtmosphereComponent>(_skyEntity);
			auto& atmosphere = world.GetECS().Get<SkyAtmosphereComponent>(_skyEntity);
			auto settings = atmosphere.GetSettings();
			settings.SunAngularRadiusRadians *= SunDiskScale;
			atmosphere.SetSettings(settings);
		}
	}

	void InitializeCamera(World& world)
	{
		auto& camera = world.GetECS().Get<TransformComponent>(world.ActiveCamera);
		camera.Location = InitialCameraPosition;
		camera.Rotation = InitialCameraRotation;
		camera.DirtyFlag = true;
		world.GetECS().Get<CameraComponent>(world.ActiveCamera).InvalidateHistory();
	}

	void UpdateSky(World& world, float deltaTime = 0)
	{
		const auto source = static_cast<SkySource>(BistroSkySource.GetValue());
		if (source == SkySource::SkyAtmosphere)
		{
			auto angles = world.GetECS().Get<TransformComponent>(_skyEntity).Rotation;
			if (BistroSunCycle.GetValue())
			{
				_sunCyclePhase = std::fmod(_sunCyclePhase + double(deltaTime) / BistroSunCyclePeriod.GetValue(), 1.0);
				const double dusk = 0.5 * (1.0 - std::cos(_sunCyclePhase * XM_2PI));
				angles.x = DaylightSunElevation * float(1.0 - dusk * dusk);
				angles.z = 0;
			}
			const auto rotation = Matrix::CreateFromYawPitchRoll(XMConvertToRadians(angles.y),
			                                                     XMConvertToRadians(angles.x),
			                                                     XMConvertToRadians(angles.z));
			auto& atmosphere = world.GetECS().Get<SkyAtmosphereComponent>(_skyEntity);
			const Vector3 directionToSun = rotation.Forward();
			if (atmosphere.GetSettings().DirectionToSun != directionToSun)
				atmosphere.UpdateSunDirection(directionToSun);
		}
		if (world.GetSkySource() == source && (source == SkySource::Off || world.GetSkyEntity() == _skyEntity))
		{
			return;
		}
		world.SetSkySource(source, _skyEntity);
		Log::Info("Bistro", "Ordinary sky source=", static_cast<unsigned>(source),
		          "; atmosphere quality=", GetSkyAtmosphereQuality(), "; daylight cycle=", BistroSunCycle.GetValue(),
		          "; daylight seconds=", BistroSunCyclePeriod.GetValue());
	}

	void OnPauseChanged(bool paused) override
	{
		if (paused && _map)
		{
			_openMapLastPresent.reset();
			StopBenchmark();
			_bistroPipeline->PauseIndependentClocks();
		}
	}
	POINT _lastMousePos{};
	float _cameraSpeed = 500.f;
	void OnMouseDown(WPARAM buttons, int x, int y) override
	{
		_lastMousePos = {x, y};
		if (!_map || _mapMode == MapMode::Benchmark || !(buttons & MK_RBUTTON) || Engine::UI::WantsMouseInput())
		{
			return;
		}
		SetCapture(GetWindow()->GetWindowHandle());
	}

	void OnMouseUp(WPARAM buttons, int, int) override
	{
		if (_map && _mapMode != MapMode::Benchmark && !(buttons & MK_RBUTTON) && GetCapture() == GetWindow()->GetWindowHandle()) ReleaseCapture();
	}

	void OnMouseMove(WPARAM buttons, int x, int y) override
	{
		if (_map && _mapMode != MapMode::Benchmark && !Engine::UI::WantsMouseInput() && (buttons & MK_RBUTTON))
		{
			auto* world = Locator.GetModule<SceneManagerModule>()->GetWorld();
			auto& camera = world->GetECS().Get<TransformComponent>(world->ActiveCamera);
			camera.Rotation.x = std::clamp(camera.Rotation.x + (y - _lastMousePos.y) * MouseDegreesPerPixel,
			                               -CameraPitchLimit, CameraPitchLimit);
			camera.Rotation.y =
			    std::remainder(camera.Rotation.y - (x - _lastMousePos.x) * MouseDegreesPerPixel, 360.0f);
			camera.DirtyFlag = true;
		}
		_lastMousePos = {x, y};
	}

	void OnMouseWheelMove(WPARAM rotation) override
	{
		if (!_map || _mapMode == MapMode::Benchmark || Engine::UI::WantsMouseInput())
		{
			return;
		}
		_cameraSpeed =
		    std::clamp(_cameraSpeed * (GET_WHEEL_DELTA_WPARAM(rotation) > 0 ? CameraSpeedStep : 1.0f / CameraSpeedStep),
		               MinCameraSpeed, MaxCameraSpeed);
	}

	void OnKeyboardInput(const GameTimer& timer) override
	{
		if (!_map || _mapMode == MapMode::Benchmark)
		{
			return;
		}
		auto* world = Locator.GetModule<SceneManagerModule>()->GetWorld();
		auto& camera = world->GetECS().Get<TransformComponent>(world->ActiveCamera);
		const auto rotation = Matrix::CreateFromYawPitchRoll(XMConvertToRadians(camera.Rotation.y),
		                                                     XMConvertToRadians(camera.Rotation.x), 0.0f);
		Vector3 movement = Vector3::Zero;
		if (GetAsyncKeyState('W') & 0x8000)
		{
			movement -= rotation.Forward();
		}
		if (GetAsyncKeyState('S') & 0x8000)
		{
			movement += rotation.Forward();
		}
		if (GetAsyncKeyState('A') & 0x8000)
		{
			movement += rotation.Right();
		}
		if (GetAsyncKeyState('D') & 0x8000)
		{
			movement -= rotation.Right();
		}
		if (GetAsyncKeyState('Q') & 0x8000)
		{
			movement -= Vector3::Up;
		}
		if (GetAsyncKeyState('E') & 0x8000)
		{
			movement += Vector3::Up;
		}
		if (movement.LengthSquared() > 0.0f)
		{
			movement.Normalize();
			const float boost = (GetAsyncKeyState(VK_SHIFT) & 0x8000) ? CameraSpeedBoost : 1.0f;
			camera.Location += movement * _cameraSpeed * boost * timer.DeltaTime();
			camera.DirtyFlag = true;
		}
	}
};
} // namespace

int RunBistroApplication()
{
	SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
	SetErrorMode(SEM_NOGPFAULTERRORBOX | SEM_FAILCRITICALERRORS);
	bool preparing = true;
	std::wstring startupError;
	try
	{
		std::filesystem::current_path(Engine::Core::GetExecutableDirectory());
		RenderDefaults renderDefaults;
		auto adapters = PrepareStartup(renderDefaults);
		preparing = false;
		BistroApplication app(std::move(adapters), std::move(renderDefaults));
		Require(app.Initialize(), "Application initialization failed");
		return app.Run();
	}
	catch (const DxException& error)
	{
		Log::Error("App", error.ToString());
		if (preparing) startupError = error.ToString();
	}
	catch (const std::exception& error)
	{
		Log::Error("App", error.what());
		if (preparing)
		{
			const auto size = MultiByteToWideChar(CP_UTF8, 0, error.what(), -1, nullptr, 0);
			if (size > 0)
			{
				startupError.resize(size);
				MultiByteToWideChar(CP_UTF8, 0, error.what(), -1, startupError.data(), size);
				startupError.pop_back();
			}
		}
	}
	catch (...) { Log::Error("App", "Unknown exception"); }
	Log::Flush();
	if (preparing) ShowStartupError(startupError.empty() ? L"Could not load the startup configuration or enumerate adapters." : startupError);
	return 1;
}
