#pragma once
#include <string>
#include <filesystem>
#include <cstdint>

#include "Engine.Core/ECS/ECSStorage.h"
#include "App.Base/ECS/SoundBankResource.h"
#include "App.Base/ECS/Components/Audio2DComponent.h"
#include "App.Base/ECS/Components/Audio3DComponent.h"
#include "App.Base/ECS/Components/BillboardComponent.h"
#include "App.Base/ECS/Components/CameraComponent.h"
#include "App.Base/ECS/Components/CircleMovementComponent.h"
#include "App.Base/ECS/Components/LookAtTargetComponent.h"
#include "App.Base/ECS/Components/NameComponent.h"
#include "App.Base/ECS/Components/SplineCurveComponent.h"
#include "App.Base/ECS/Components/SplineFollowComponent.h"
#include "App.Base/ECS/Components/StaticMeshRenderComponent.h"
#include "App.Base/ECS/Components/TransformComponent.h"
#include "App.Base/ECS/Components/VelocityComponent.h"

struct WorldDesc {
    std::filesystem::path WorldFilePath;
    std::string Name;
    // todo add obj count and some basic info
};

using WorldECS = ECSStorage<
    TransformComponent,
    VelocityComponent,
    NameComponent,
    StaticMeshRenderComponent,
    CameraComponent,
    CircleMovementComponent,
    SplineCurveComponent,
    SplineFollowComponent,
    LookAtTargetComponent,
    Audio2DComponent,
    Audio3DComponent,
    BillboardComponent
>;

class World {
public:
    World(const WorldDesc& desc)
        : _desc(desc)
    {
    }

    bool Load();

    bool Save(std::filesystem::path path);
    
    void Tick(float dt);

    void SetTimeScale(float scale);
    float GetTimeScale() const;

    void SetPaused(bool paused);
    bool IsPaused() const;

    WorldECS& GetECS();
    const WorldECS& GetECS() const;

    void SetName(std::string name);

    const std::filesystem::path& GetPath() const;

    SoundBanks Banks;
    Entity ActiveCamera = InvalidEntity;

private:
    
    WorldDesc _desc;

    WorldECS _ecs;

    float _timeScale = 1.0f;
    bool _bPaused = false;
};
