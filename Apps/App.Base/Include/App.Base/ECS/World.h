#pragma once
#include <string>
#include <filesystem>
#include <unordered_map>
#include <vector>

#include "Engine.Core/ECS/ECSStorage.h"
#include "App.Base/ECS/Components/CameraComponent.h"
#include "App.Base/ECS/Components/CircleMovementComponent.h"
#include "App.Base/ECS/Components/LookAtTargetComponent.h"
#include "App.Base/ECS/Components/NameComponent.h"
#include "App.Base/ECS/Components/SplineCurveComponent.h"
#include "App.Base/ECS/Components/SplineFollowComponent.h"
#include "App.Base/ECS/Components/StaticMeshRenderComponent.h"
#include "App.Base/ECS/Components/TransformComponent.h"
#include "App.Base/ECS/Components/VelocityComponent.h"
#include "Components/ParentComponent.h"

struct WorldDesc {
    std::filesystem::path WorldFilePath;
    std::string Name;
    // todo add obj count and some basic info
};

struct WorldEntityId
{
    std::string Value;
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
    ParentComponent,
    WorldEntityId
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
    const std::string& GetName() const { return _desc.Name; }

    const std::filesystem::path& GetPath() const;
    
    
    Entity GetParent(Entity child) const;
    bool CanSetParent(Entity child, Entity parent) const;
    bool SetParent(Entity child, Entity parent);
    enum class HierarchyPlacement { Before, After, Into };
    bool CanMoveEntity(Entity child, Entity target, HierarchyPlacement placement) const;
    bool MoveEntity(Entity child, Entity target, HierarchyPlacement placement);
    std::unordered_map<Entity, std::vector<Entity>> GetHierarchy() const;
    std::vector<Entity> GetSubtree(Entity parent) const;

    Entity ActiveCamera = InvalidEntity;

private:
    
    WorldDesc _desc;

    WorldECS _ecs;

    float _timeScale = 1.0f;
    bool _bPaused = false;
};
