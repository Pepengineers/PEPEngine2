#pragma once
#include <string>
#include <filesystem>
#include <optional>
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
    class SubtreeSnapshot
    {
        friend class World;

        struct Node
        {
            Entity Source;
            Entity Parent;
            std::optional<TransformComponent> Transform;
            std::optional<VelocityComponent> Velocity;
            std::optional<NameComponent> Name;
            std::optional<StaticMeshRenderComponent> Mesh;
            std::optional<CameraComponent> Camera;
            std::optional<CircleMovementComponent> CircleMovement;
            std::optional<SplineCurveComponent> SplineCurve;
            std::optional<SplineFollowComponent> SplineFollow;
            std::optional<LookAtTargetComponent> LookAtTarget;
            std::uint64_t CurveVersion = 0;
            std::uint64_t TargetVersion = 0;
        };

        std::vector<Node> _nodes;
        std::uint64_t _worldId = 0;
    };

    World(const WorldDesc& desc);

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
    std::uint64_t GetInstanceId() const { return _instanceId; }
    
    
    Entity GetParent(Entity child) const;
    bool CanSetParent(Entity child, Entity parent) const;
    bool SetParent(Entity child, Entity parent);
    enum class HierarchyPlacement { Before, After, Into };
    bool CanMoveEntity(Entity child, Entity target, HierarchyPlacement placement) const;
    bool MoveEntity(Entity child, Entity target, HierarchyPlacement placement);
    std::unordered_map<Entity, std::vector<Entity>> GetHierarchy() const;
    std::vector<Entity> GetSubtree(Entity parent) const;
    [[nodiscard]] SubtreeSnapshot CaptureSubtree(Entity root) const;
    bool CanPasteSubtree(const SubtreeSnapshot& snapshot, Entity parent) const;
    Entity PasteSubtree(const SubtreeSnapshot& snapshot, Entity parent);

    Entity ActiveCamera = InvalidEntity;

private:
    
    WorldDesc _desc;
    std::uint64_t _instanceId;

    WorldECS _ecs;

    float _timeScale = 1.0f;
    bool _bPaused = false;
};
