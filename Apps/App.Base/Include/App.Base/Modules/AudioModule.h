#pragma once

#include <cstdint>
#include <memory>
#include <string>

#include "App.Base/ECS/SoundBankResource.h"
#include "Common/Module.h"
#include "Engine.Core/ECS/Entity.h"

class World;

// Owns Wwise playback for world entities and independent global sounds.
class AudioModule final : public Module
{
#pragma region Module
public:
	~AudioModule() override;
	void Initialize() override;
	void Uninitialize() override;

protected:
	bool ShouldTick() override;
	void OnUpdate() override;
#pragma endregion

public:
	explicit AudioModule(const SoundBanks& globalBanks = {});

	// Plays the source from the beginning.
	void Play(World& world, Entity entity);
	// Pauses the source. Manual pause survives a world pause and resume.
	void Pause(World& world, Entity entity);
	// Clears manual pause without overriding the world pause.
	void Resume(World& world, Entity entity);
	// Cancels playback and any pending start, including a return into range.
	void Stop(World& world, Entity entity);

	// Resolves the application bank and returns a playback ID, or zero on failure.
	uint32_t PlayGlobal(const std::string& bankId, const std::string& event);
	// Global controls affect only the instance returned by PlayGlobal.
	void PauseGlobal(uint32_t id);
	void ResumeGlobal(uint32_t id);
	void StopGlobal(uint32_t id);

private:
	struct Impl;
	SoundBanks _globalBanks;
	std::unique_ptr<Impl> _impl;
};
