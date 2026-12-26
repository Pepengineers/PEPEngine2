#include "App.Base/Modules/AudioModule.h"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <mutex>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

#include "App.Base/ECS/SoundBankResource.h"
#include "App.Base/Modules/RenderModule.h"
#include "App.Base/Modules/SceneManagerModule.h"
#include "Common/Logger.h"
#include "Engine.Core/BenchmarkEngine.h"

#include <AK/SoundEngine/Common/AkMemoryMgrModule.h>
#include <AK/SoundEngine/Common/AkStreamMgrModule.h>
#include <AK/SoundEngine/Common/AkSoundEngine.h>

namespace
{
	namespace Sound = AK::SoundEngine;
	namespace fs = std::filesystem;

	constexpr AkGameObjectID gListener = 1;
	constexpr AkGameObjectID gApplication = 2;
	constexpr char gPlaybackSwitch[] = "PEPE_Playback";
	constexpr char gPositionSwitch[] = "PEPE_Position";
	constexpr char gDistanceParameter[] = "PEPE_Distance";
	constexpr char gPitchParameter[] = "PEPE_PitchCents";

	bool Check(AKRESULT result, const char* operation)
	{
		if (result == AK_Success)
		{
			return true;
		}
		Logger::Error("Wwise {} failed (AKRESULT {})", operation, static_cast<int>(result));
		return false;
	}

#pragma region Banks
	// The last source using a bank releases it on the main thread.
	struct Bank
	{
		AkBankID Id = AK_INVALID_BANK_ID;

		Bank() = default;
		Bank(const Bank&) = delete;
		Bank& operator=(const Bank&) = delete;

		~Bank()
		{
			if (Id != AK_INVALID_BANK_ID)
			{
				Check(Sound::UnloadBank(Id, nullptr), "UnloadBank");
			}
		}

		static std::shared_ptr<Bank> Load(const fs::path& path, std::vector<char> bytes = {})
		{
			if (bytes.empty())
			{
				bytes = ReadSoundBank(path);
			}
			if (bytes.empty())
			{
				return {};
			}

			// User-defined banks have embedded media. Wwise owns its copy after this call.
			auto bank = std::make_shared<Bank>();
			AkBankID id = AK_INVALID_BANK_ID;
			const auto result = Sound::LoadBankMemoryCopy(bytes.data(), static_cast<AkUInt32>(bytes.size()), id);
			if (result != AK_Success)
			{
				Logger::Error("Wwise LoadBankMemoryCopy '{}' failed (AKRESULT {})", path.u8string(), static_cast<int>(result));
				return {};
			}
			bank->Id = id;
			Logger::Info("Wwise loaded bank '{}', ID {}", path.u8string(), id);
			return bank;
		}
	};
#pragma endregion

#pragma region Sources
	void SetTransform(AkGameObjectID object, const Vector3& position, const Vector3& angles, bool bCamera = false)
	{
		const auto rotation = Matrix::CreateFromYawPitchRoll(
			DirectX::XMConvertToRadians(angles.y),
			DirectX::XMConvertToRadians(angles.x),
			DirectX::XMConvertToRadians(angles.z));

		// GPUDataUpdateSystem looks along -Forward() with world up. Reflect X
		// to map the right-handed view to Wwise (+Z front, +X right).
		const auto front = -rotation.Forward();
		auto up = rotation.Up();
		if (bCamera)
		{
			up = front.Cross(Vector3::Up.Cross(front));
			up.Normalize();
		}

		AkSoundPosition pose = {};
		pose.SetPosition(-position.x, position.y, position.z);
		pose.SetOrientation(-front.x, front.y, front.z, -up.x, up.y, up.z);
		Sound::SetPosition(object, pose);
	}

	// Playback intent survives culling even when the Wwise object is gone.
	struct Source
	{
		AkGameObjectID Object = AK_INVALID_GAME_OBJECT;
		AkPlayingID Playing = AK_INVALID_PLAYING_ID;
		std::shared_ptr<Bank> Loaded;
		AudioComponent Settings = {};
		float AppliedVolume = 1.0f;
		int AppliedPitchCents = 0;
		bool bIs3D = false;
		bool bSpatialized = false;
		bool bPending = false;
		bool bManualStart = false;
		bool bManualPause = false;
		bool bPaused = false;
		bool bMissingTransform = false;

		Source() = default;
		Source(const Source&) = delete;
		Source& operator=(const Source&) = delete;

		~Source()
		{
			Release();
		}

		void Release()
		{
			if (Playing != AK_INVALID_PLAYING_ID)
			{
				Sound::ExecuteActionOnPlayingID(Sound::AkActionOnEventType_Stop, Playing);
				Playing = AK_INVALID_PLAYING_ID;
			}
			if (Object != AK_INVALID_GAME_OBJECT)
			{
				Sound::UnregisterGameObj(Object);
				Object = AK_INVALID_GAME_OBJECT;
			}
			Loaded.reset();
			AppliedVolume = 1.0f;
			AppliedPitchCents = 0;
			bPaused = false;
		}

		void Stop()
		{
			Release();
			bPending = false;
			bManualStart = false;
			bManualPause = false;
		}

		// Apply gain before posting or resuming without changing distance attenuation.
		void ApplyVolume()
		{
			if (Settings.Volume == AppliedVolume)
			{
				return;
			}
			if (Check(Sound::SetGameObjectOutputBusVolume(Object, gListener, Settings.Volume), "SetGameObjectOutputBusVolume"))
			{
				AppliedVolume = Settings.Volume;
			}
		}

		void SetPaused(bool bPause)
		{
			if (Playing == AK_INVALID_PLAYING_ID || bPaused == bPause)
			{
				return;
			}
			const auto action = bPause ? Sound::AkActionOnEventType_Pause : Sound::AkActionOnEventType_Resume;
			Sound::ExecuteActionOnPlayingID(action, Playing);
			bPaused = bPause;
		}

		template<typename T>
		void UpdateSettings(const T& component)
		{
			bool bNewSpatialized = false;
			if constexpr (std::is_same_v<T, Audio3DComponent>)
			{
				bNewSpatialized = component.bSpatialized;
			}

			const bool bEventChanged = Settings.Bank != component.Bank || Settings.Event != component.Event;
			const bool bModeChanged = Settings.bLoop != component.bLoop || bSpatialized != bNewSpatialized;
			if (bEventChanged)
			{
				Stop();
				bPending = component.bAutoPlay;
			}
			else if (bModeChanged && Playing != AK_INVALID_PLAYING_ID)
			{
				// Step switch containers select their branch at PostEvent.
				Release();
				bPending = true;
			}
			else if (component.bAutoPlay != Settings.bAutoPlay && !Playing && !bManualStart)
			{
				bPending = component.bAutoPlay;
			}
			Settings = component;
			Settings.Volume = std::isfinite(component.Volume) ? std::clamp(component.Volume, 0.0f, 1.0f) : 0.0f;
			bSpatialized = bNewSpatialized;
		}
	};

	struct Subscription
	{
		ListenerHandle Created = 0;
		ListenerHandle Updated = 0;
		ListenerHandle Destroyed = 0;
	};

	struct WorldAudio
	{
		Subscription TwoD = {};
		Subscription ThreeD = {};
		std::unordered_map<Entity, Source> Sources;
	};
#pragma endregion
}

struct AudioModule::Impl
{
	std::shared_ptr<SceneManagerModule> Scenes;
	std::shared_ptr<RenderModule> Renderer;
	ListenerHandle Created = 0;
	ListenerHandle Destroyed = 0;
	std::shared_ptr<Bank> InitBank;
	std::unordered_map<fs::path, std::weak_ptr<Bank>> Banks;
	std::unordered_map<World*, WorldAudio> Worlds;
	std::unordered_map<AkPlayingID, std::shared_ptr<Bank>> Globals;
	AkGameObjectID NextObject = gApplication + 1;
	std::mutex EndMutex;
	std::vector<AkPlayingID> Ended;
	std::vector<AkPlayingID> Completed;
	bool bReady = false;

#pragma region Wwise
	bool Start()
	{
		AkMemSettings memory = {};
		AK::MemoryMgr::GetDefaultSettings(memory);
		if (!Check(AK::MemoryMgr::Init(&memory), "MemoryMgr::Init"))
		{
			return false;
		}

		AkStreamMgrSettings stream = {};
		AK::StreamMgr::GetDefaultSettings(stream);
		if (!AK::StreamMgr::Create(stream))
		{
			Logger::Error("Wwise StreamMgr::Create failed");
			return false;
		}

		AkInitSettings init = {};
		AkPlatformInitSettings platform = {};
		Sound::GetDefaultInitSettings(init);
		Sound::GetDefaultPlatformInitSettings(platform);
		if (!Check(Sound::Init(&init, &platform), "SoundEngine::Init"))
		{
			return false;
		}
		Logger::Info("Wwise SoundEngine initialized");
		if (!Check(Sound::RegisterGameObj(gListener, "Camera"), "register listener") ||
			!Check(Sound::SetDefaultListeners(&gListener, 1), "set listener") ||
			!Check(Sound::RegisterGameObj(gApplication, "Application"), "register application"))
		{
			return false;
		}

		Ended.reserve(64);
		Completed.reserve(64);
		InitBank = Bank::Load(fs::absolute("Assets/Audio/Windows/Init.bnk"));
		return true;
	}

	std::shared_ptr<Bank> Acquire(SoundBankResource& resource)
	{
		auto bytes = std::move(resource.PreparedData);
		if (!InitBank || resource.Path.empty())
		{
			Logger::Error("Wwise unavailable for bank {} '{}' (check Init.bnk and asset .meta)",
				resource.Asset, resource.Path.u8string());
			return {};
		}
		const auto entry = Banks.find(resource.Path);
		if (entry != Banks.end())
		{
			if (auto bank = entry->second.lock())
			{
				return bank;
			}
		}

		PruneBanks();
		auto bank = Bank::Load(resource.Path, std::move(bytes));
		if (bank)
		{
			Banks.emplace(resource.Path, bank);
		}
		return bank;
	}

	void PruneBanks()
	{
		for (auto it = Banks.begin(); it != Banks.end();)
		{
			if (it->second.expired())
			{
				it = Banks.erase(it);
			}
			else
			{
				++it;
			}
		}
	}

	// The callback may run on the audio thread. Only the main thread releases banks.
	static void AKSOUNDENGINE_CALL End(AkCallbackType, AkEventCallbackInfo* info, void*, void* cookie)
	{
		auto& self = *static_cast<Impl*>(cookie);
		std::lock_guard lock(self.EndMutex);
		self.Ended.push_back(info->playingID);
	}

	AkPlayingID Post(const std::string& event, AkGameObjectID object)
	{
		const auto id = Sound::PostEvent(event.c_str(), object, AK_EndOfEvent, End, this);
		if (id == AK_INVALID_PLAYING_ID)
		{
			Logger::Error("Wwise PostEvent '{}' failed on object {}", event, object);
		}
		return id;
	}

	void CollectCompleted()
	{
		Completed.clear();
		{
			std::lock_guard lock(EndMutex);
			Completed.swap(Ended);
		}
		std::sort(Completed.begin(), Completed.end());
		bool bReleasedGlobal = false;
		for (auto id : Completed)
		{
			bReleasedGlobal |= Globals.erase(id) != 0;
		}
		if (bReleasedGlobal)
		{
			PruneBanks();
		}
	}
#pragma endregion

#pragma region WorldSubscriptions
	template<typename T>
	void AddSource(WorldAudio& state, Entity entity, const T& component)
	{
		auto [it, bInserted] = state.Sources.try_emplace(entity);
		if (!bInserted)
		{
			Logger::Error("Entity {} already has an audio source. Only one of Audio2D and Audio3D is allowed", entity);
			return;
		}

		auto& source = it->second;
		source.bIs3D = std::is_same_v<T, Audio3DComponent>;
		source.UpdateSettings(component);
	}

	template<typename T>
	Subscription Subscribe(World& world, WorldAudio& state)
	{
		auto& ecs = world.GetECS();
		auto& pool = ecs.GetPool<T>();
		auto addSource = [this, &state](Entity entity, T& component)
		{
			AddSource(state, entity, component);
		};

		Subscription subscription = {};
		subscription.Created = pool.OnComponentCreated.AddListener(addSource);
		subscription.Updated = pool.OnComponentUpdated.AddListener([&state](Entity entity, T& component)
		{
			auto it = state.Sources.find(entity);
			if (it != state.Sources.end() && it->second.bIs3D == std::is_same_v<T, Audio3DComponent>)
			{
				it->second.UpdateSettings(component);
			}
		});
		subscription.Destroyed = pool.OnComponentDestroyed.AddListener([this, &state, &ecs](Entity entity, T&)
		{
			constexpr bool bIs3D = std::is_same_v<T, Audio3DComponent>;
			auto it = state.Sources.find(entity);
			if (it == state.Sources.end() || it->second.bIs3D != bIs3D)
			{
				return;
			}
			state.Sources.erase(it);

			// A second component added through the ECS becomes eligible once the first is gone.
			using Other = std::conditional_t<bIs3D, Audio2DComponent, Audio3DComponent>;
			if (ecs.Has<Other>(entity))
			{
				AddSource(state, entity, ecs.Get<Other>(entity));
			}
		});
		ecs.ForEach<T>(addSource);
		return subscription;
	}

	void Attach(World& world)
	{
		auto [it, bInserted] = Worlds.try_emplace(&world);
		if (!bInserted)
		{
			return;
		}
		auto& state = it->second;
		state.TwoD = Subscribe<Audio2DComponent>(world, state);
		state.ThreeD = Subscribe<Audio3DComponent>(world, state);
	}

	template<typename T>
	void Unsubscribe(World& world, const Subscription& subscription)
	{
		auto& pool = world.GetECS().GetPool<T>();
		pool.OnComponentCreated.RemoveListener(subscription.Created);
		pool.OnComponentUpdated.RemoveListener(subscription.Updated);
		pool.OnComponentDestroyed.RemoveListener(subscription.Destroyed);
	}

	void Detach(World& world)
	{
		auto it = Worlds.find(&world);
		if (it == Worlds.end())
		{
			return;
		}
		Unsubscribe<Audio2DComponent>(world, it->second.TwoD);
		Unsubscribe<Audio3DComponent>(world, it->second.ThreeD);
		Worlds.erase(it);
		PruneBanks();
	}

	Source* Find(World& world, Entity entity)
	{
		auto it = Worlds.find(&world);
		if (it == Worlds.end())
		{
			return nullptr;
		}
		auto& sources = it->second.Sources;
		auto source = sources.find(entity);
		return source == sources.end() ? nullptr : &source->second;
	}
#pragma endregion

#pragma region Playback
	// Acquire resources only after the source passes the range and pause checks.
	bool PreparePlayback(World& world, Entity entity, Source& source)
	{
		const auto& settings = source.Settings;
		auto bank = world.Banks.find(settings.Bank);
		if (bank == world.Banks.end())
		{
			Logger::Error("Entity {} has unknown SoundBank '{}'", entity, settings.Bank);
			return false;
		}
		source.Loaded = Acquire(bank->second);
		if (!source.Loaded)
		{
			Logger::Error("Entity {} cannot play '{}' from SoundBank '{}'", entity, settings.Event, settings.Bank);
			return false;
		}

		if (!Check(Sound::RegisterGameObj(NextObject), "register source"))
		{
			return false;
		}
		source.Object = NextObject++;
		const auto* playback = settings.bLoop ? "Loop" : "OneShot";
		if (!Check(Sound::SetSwitch(gPlaybackSwitch, playback, source.Object), gPlaybackSwitch))
		{
			return false;
		}
		const auto* mode = source.bSpatialized ? "Spatial" : "DistanceOnly";
		return !source.bIs3D || Check(Sound::SetSwitch(gPositionSwitch, mode, source.Object), gPositionSwitch);
	}

	void UpdateSource(World& world, Entity entity, Source& source, const TransformComponent* listener)
	{
		auto& ecs = world.GetECS();
		if (source.Playing && std::binary_search(Completed.begin(), Completed.end(), source.Playing))
		{
			source.Playing = AK_INVALID_PLAYING_ID;
			source.Stop();
		}
		const bool bMissingTransform = source.bIs3D && !ecs.Has<TransformComponent>(entity);
		if (bMissingTransform && !source.bMissingTransform)
		{
			Logger::Error("Entity {} Audio3D requires TransformComponent", entity);
		}
		source.bMissingTransform = bMissingTransform;

		if (!source.Playing && !source.bPending)
		{
			return;
		}
		if (!listener || bMissingTransform)
		{
			source.SetPaused(true);
			return;
		}

		float distance = 0.0f;
		if (source.bIs3D)
		{
			const auto& component = ecs.Get<Audio3DComponent>(entity);
			const auto& position = ecs.Get<TransformComponent>(entity).Location;
			const float squared = Vector3::DistanceSquared(listener->Location, position);
			const float radius = component.MaxDistance;
			if (squared >= radius * radius)
			{
				if (source.Playing)
				{
					source.Release();
					source.bPending = true;
				}
				return;
			}
			const float start = component.AttenuationStartDistance;
			distance = std::clamp((std::sqrt(squared) - start) / (radius - start), 0.0f, 1.0f);
		}

		if (world.IsPaused() || source.bManualPause)
		{
			source.SetPaused(true);
			return;
		}

		if (source.bPending)
		{
			source.bPending = false;
			if (!PreparePlayback(world, entity, source))
			{
				source.Stop();
				return;
			}
		}

		source.ApplyVolume();
		if (source.bIs3D)
		{
			const auto& transform = ecs.Get<TransformComponent>(entity);
			const auto& component = ecs.Get<Audio3DComponent>(entity);
			SetTransform(source.Object, transform.Location, component.bFollowRotation ? transform.Rotation : Vector3::Zero);
			if (component.PitchCents != source.AppliedPitchCents)
			{
				Check(Sound::SetRTPCValue(gPitchParameter, static_cast<float>(component.PitchCents), source.Object),
					gPitchParameter);
				source.AppliedPitchCents = component.PitchCents;
			}
			Check(Sound::SetRTPCValue(gDistanceParameter, distance, source.Object), gDistanceParameter);
		}
		if (source.Playing)
		{
			source.SetPaused(false);
		}
		else
		{
			source.Playing = Post(source.Settings.Event, source.Object);
			if (!source.Playing)
			{
				source.Stop();
			}
		}
	}

	void Tick()
	{
		CollectCompleted();

		World* active = Renderer->GetCameraWorld();
		const Entity camera = Renderer->GetCameraEntity();
		const TransformComponent* listener = nullptr;
		if (active && active->GetECS().Has<CameraComponent>(camera) && active->GetECS().Has<TransformComponent>(camera))
		{
			listener = &active->GetECS().Get<TransformComponent>(camera);
			SetTransform(gListener, listener->Location, listener->Rotation, true);
		}

		for (auto& [world, state] : Worlds)
		{
			for (auto& [entity, source] : state.Sources)
			{
				UpdateSource(*world, entity, source, world == active ? listener : nullptr);
			}
		}
		Check(Sound::RenderAudio(), "RenderAudio");
	}
#pragma endregion
};

#pragma region Module
AudioModule::AudioModule(const SoundBanks& globalBanks)
	: _globalBanks(globalBanks)
{
}

AudioModule::~AudioModule()
{
	Uninitialize();
}

void AudioModule::Initialize()
{
	if (_impl)
	{
		return;
	}
	_impl = std::make_unique<Impl>();
	auto& impl = *_impl;
	if (!impl.Start())
	{
		Uninitialize();
		return;
	}
	impl.bReady = true;
	impl.Scenes = BenchmarkEngine::GetLocator().GetModule<SceneManagerModule>();
	impl.Renderer = BenchmarkEngine::GetLocator().GetModule<RenderModule>();
	impl.Created = impl.Scenes->OnWorldCreated.AddListener([this](World& world)
	{
		_impl->Attach(world);
	});
	impl.Destroyed = impl.Scenes->OnWorldDestroyed.AddListener([this](World& world)
	{
		_impl->Detach(world);
	});
	for (size_t i = 0; i < impl.Scenes->GetWorldCount(); ++i)
	{
		impl.Attach(*impl.Scenes->GetWorld(i));
	}
}

void AudioModule::Uninitialize()
{
	if (!_impl)
	{
		return;
	}
	if (_impl->Scenes)
	{
		_impl->Scenes->OnWorldCreated.RemoveListener(_impl->Created);
		_impl->Scenes->OnWorldDestroyed.RemoveListener(_impl->Destroyed);
		while (!_impl->Worlds.empty())
		{
			_impl->Detach(*_impl->Worlds.begin()->first);
		}
	}
	if (Sound::IsInitialized())
	{
		Sound::CancelEventCallbackCookie(_impl.get());
		Sound::StopAll();
		_impl->Globals.clear();
		_impl->InitBank.reset();
		Sound::UnregisterAllGameObj();
		Sound::Term();
	}
	if (AK::IAkStreamMgr::Get())
	{
		AK::IAkStreamMgr::Get()->Destroy();
	}
	if (AK::MemoryMgr::IsInitialized())
	{
		AK::MemoryMgr::Term();
	}
	_impl.reset();
}

bool AudioModule::ShouldTick()
{
	return _impl && _impl->bReady;
}

void AudioModule::OnUpdate()
{
	_impl->Tick();
}
#pragma endregion

#pragma region Playback
void AudioModule::Play(World& world, Entity entity)
{
	auto* source = _impl ? _impl->Find(world, entity) : nullptr;
	if (!source)
	{
		return;
	}

	source->Stop();
	auto& ecs = world.GetECS();
	if (source->bIs3D)
	{
		source->UpdateSettings(ecs.Get<Audio3DComponent>(entity));
	}
	else
	{
		source->UpdateSettings(ecs.Get<Audio2DComponent>(entity));
	}
	source->bManualStart = true;
	source->bPending = true;
}

void AudioModule::Pause(World& world, Entity entity)
{
	if (auto* source = _impl ? _impl->Find(world, entity) : nullptr)
	{
		source->bManualPause = true;
	}
}

void AudioModule::Resume(World& world, Entity entity)
{
	if (auto* source = _impl ? _impl->Find(world, entity) : nullptr)
	{
		source->bManualPause = false;
	}
}

void AudioModule::Stop(World& world, Entity entity)
{
	if (auto* source = _impl ? _impl->Find(world, entity) : nullptr)
	{
		source->Stop();
	}
}

uint32_t AudioModule::PlayGlobal(const std::string& bankId, const std::string& event)
{
	if (!_impl || !_impl->bReady)
	{
		return AK_INVALID_PLAYING_ID;
	}

	auto resource = _globalBanks.find(bankId);
	if (resource == _globalBanks.end())
	{
		Logger::Error("PlayGlobal '{}': unknown bank '{}' in App.Resources.SoundBanks", event, bankId);
		return AK_INVALID_PLAYING_ID;
	}

	auto bank = _impl->Acquire(resource->second);
	if (!bank)
	{
		return AK_INVALID_PLAYING_ID;
	}

	const auto id = _impl->Post(event, gApplication);
	if (id != AK_INVALID_PLAYING_ID)
	{
		_impl->Globals.emplace(id, std::move(bank));
	}
	return id;
}

void AudioModule::PauseGlobal(uint32_t id)
{
	if (_impl && _impl->Globals.count(id))
	{
		Sound::ExecuteActionOnPlayingID(Sound::AkActionOnEventType_Pause, id);
	}
}

void AudioModule::ResumeGlobal(uint32_t id)
{
	if (_impl && _impl->Globals.count(id))
	{
		Sound::ExecuteActionOnPlayingID(Sound::AkActionOnEventType_Resume, id);
	}
}

void AudioModule::StopGlobal(uint32_t id)
{
	if (_impl && _impl->Globals.count(id))
	{
		Sound::ExecuteActionOnPlayingID(Sound::AkActionOnEventType_Stop, id);
		_impl->Globals.erase(id);
		_impl->PruneBanks();
	}
}
#pragma endregion
