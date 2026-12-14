#include "App.Base/ECS/World.h"

#include <algorithm>
#include <atomic>
#include <cassert>

#include "App.Base/ECS/WorldLoader.h"

namespace
{
    std::atomic<std::uint64_t> nextWorldId{1};

    template<typename Component>
    std::optional<Component> ReadComponent(const WorldECS& ecs, Entity entity)
    {
        if (ecs.Has<Component>(entity))
        {
            return ecs.Get<Component>(entity);
        }
        return std::nullopt;
    }
}

World::World(const WorldDesc& desc)
    : _desc(desc), _instanceId(nextWorldId.fetch_add(1, std::memory_order_relaxed))
{
}

bool World::Load()
{
    return WorldLoader::LoadFromFile(*this, _desc.WorldFilePath);
}

bool World::Save(std::filesystem::path path)
{
    return WorldLoader::SaveToFile(*this, path);
}

void World::Tick(float dt) // not implemented
{
    if (_bPaused) { return; }

    float scaledDt = dt * _timeScale;

    // scripting here
}

void World::SetTimeScale(float scale) { _timeScale = scale; }

float World::GetTimeScale() const { return _timeScale; }

void World::SetPaused(bool paused) { _bPaused = paused; }

bool World::IsPaused() const { return _bPaused; }

void World::SetName(std::string name) {
    _desc.Name = name;
}

const std::filesystem::path& World::GetPath() const { return _desc.WorldFilePath; }

Entity World::GetParent(Entity child) const
{
    if (!_ecs.Has<ParentComponent>(child))
    {
        return InvalidEntity;
    }
    
    const Entity parent = _ecs.Get<ParentComponent>(child).Parent;
    return _ecs.IsAlive(parent) ? parent : InvalidEntity;
}

bool World::CanSetParent(Entity child, Entity parent) const
{
    if (!_ecs.IsAlive(child) || (parent != InvalidEntity && !_ecs.IsAlive(parent)) || GetParent(child) == parent)
    {
        return false;
    }
    
    //to remove cycling
    for (Entity ancestor = parent; ancestor != InvalidEntity; ancestor = GetParent(ancestor))
    {
        if (ancestor == child)
        {
            return false;
        }
    }
    
    return true;
}

bool World::SetParent(Entity child, Entity parent)
{
    if (!CanSetParent(child, parent))
    {
        return false;
    }
    
    _ecs.Add<ParentComponent>(child, parent);
    
    return true;
}

bool World::CanMoveEntity(Entity child, Entity target, HierarchyPlacement placement) const
{
    if (!_ecs.IsAlive(child) || child == target ||
        (target == InvalidEntity ? placement != HierarchyPlacement::Into : !_ecs.IsAlive(target)))
    {
        return false;
    }

    const Entity parent = placement == HierarchyPlacement::Into ? target : GetParent(target);
    return GetParent(child) == parent || CanSetParent(child, parent);
}

bool World::MoveEntity(Entity child, Entity target, HierarchyPlacement placement)
{
    if (!CanMoveEntity(child, target, placement))
    {
        return false;
    }

    const Entity parent = placement == HierarchyPlacement::Into ? target : GetParent(target);
    auto hierarchy = GetHierarchy();
    auto& siblings = hierarchy[parent];
    siblings.erase(std::remove(siblings.begin(), siblings.end(), child), siblings.end());
    auto position = siblings.end();
    if (placement != HierarchyPlacement::Into)
    {
        position = std::find(siblings.begin(), siblings.end(), target);
        assert(position != siblings.end());
        if (placement == HierarchyPlacement::After)
        {
            ++position;
        }
    }
    siblings.insert(position, child);

    for (size_t i = 0; i < siblings.size(); ++i)
    {
        const Entity sibling = siblings[i];
        if (sibling == child || !_ecs.Has<ParentComponent>(sibling))
        {
            _ecs.Add<ParentComponent>(sibling, parent, i);
        }
        else
        {
            _ecs.Get<ParentComponent>(sibling).SiblingOrder = i;
        }
    }
    return true;
}

std::unordered_map<Entity, std::vector<Entity>> World::GetHierarchy() const
{
    std::unordered_map<Entity, std::vector<Entity>> children;
    _ecs.ForEachEntity([&](const Entity entity)
    {
        children[GetParent(entity)].push_back(entity);
    });

    const auto siblingOrder = [&](Entity entity)
    {
        return _ecs.Has<ParentComponent>(entity) ? _ecs.Get<ParentComponent>(entity).SiblingOrder : InvalidIndex;
    };
    const auto inOrder = [&](Entity left, Entity right)
    {
        const size_t leftOrder = siblingOrder(left);
        const size_t rightOrder = siblingOrder(right);
        return leftOrder == rightOrder ? left < right : leftOrder < rightOrder;
    };
    for (auto& [parent, siblings] : children)
    {
        if (!std::is_sorted(siblings.begin(), siblings.end(), inOrder))
        {
            std::sort(siblings.begin(), siblings.end(), inOrder);
        }
    }
    return children;
}

std::vector<Entity> World::GetSubtree(const Entity parent) const
{
    if (!_ecs.IsAlive(parent))
    {
        return {};
    }

    const auto children = GetHierarchy();
    std::vector subtree = {parent};
    for (size_t i = 0; i < subtree.size(); i++)
    {
        const auto it = children.find(subtree[i]);
        if (it != children.end())
        {
            subtree.insert(subtree.end(), it->second.begin(), it->second.end());
        }
    }
    
    return subtree;
}

World::SubtreeSnapshot World::CaptureSubtree(Entity root) const
{
    SubtreeSnapshot snapshot;
    snapshot._worldId = _instanceId;
    const auto subtree = GetSubtree(root);
    snapshot._nodes.reserve(subtree.size());
    for (Entity entity : subtree)
    {
        auto& node = snapshot._nodes.emplace_back();
        node.Source = entity;
        node.Parent = GetParent(entity);
        node.Name = ReadComponent<NameComponent>(_ecs, entity);
        node.Velocity = ReadComponent<VelocityComponent>(_ecs, entity);
        node.CircleMovement = ReadComponent<CircleMovementComponent>(_ecs, entity);
        node.SplineCurve = ReadComponent<SplineCurveComponent>(_ecs, entity);
        node.SplineFollow = ReadComponent<SplineFollowComponent>(_ecs, entity);
        node.LookAtTarget = ReadComponent<LookAtTargetComponent>(_ecs, entity);
        if (node.SplineFollow)
        {
            node.CurveVersion = _ecs.GetEntityVersion(node.SplineFollow->CurveEntity);
        }
        if (node.LookAtTarget)
        {
            node.TargetVersion = _ecs.GetEntityVersion(node.LookAtTarget->TargetEntity);
        }

        if (_ecs.Has<TransformComponent>(entity))
        {
            const auto& transform = _ecs.Get<TransformComponent>(entity);
            node.Transform.emplace(transform.Location, transform.Rotation, transform.Scale);
        }
        if (_ecs.Has<CameraComponent>(entity))
        {
            const auto& camera = _ecs.Get<CameraComponent>(entity);
            node.Camera.emplace();
            node.Camera->FOV = camera.FOV;
            node.Camera->NearPlane = camera.NearPlane;
            node.Camera->FarPlane = camera.FarPlane;
        }
        if (_ecs.Has<StaticMeshRenderComponent>(entity))
        {
            const auto& mesh = _ecs.Get<StaticMeshRenderComponent>(entity);
            node.Mesh.emplace(mesh.MeshHandler, mesh.Materials);
            node.Mesh->Bounds = mesh.Bounds;
            node.Mesh->SourcePath = mesh.SourcePath;
            node.Mesh->ResourceId = mesh.ResourceId;
            node.Mesh->MaterialIds = mesh.MaterialIds;
        }
    }
    return snapshot;
}

bool World::CanPasteSubtree(const SubtreeSnapshot& snapshot, Entity parent) const
{
    return snapshot._worldId == _instanceId && !snapshot._nodes.empty() &&
        (parent == InvalidEntity || _ecs.IsAlive(parent));
}

Entity World::PasteSubtree(const SubtreeSnapshot& snapshot, Entity parent)
{
    if (!CanPasteSubtree(snapshot, parent))
    {
        return InvalidEntity;
    }

    std::vector<Entity> created;
    created.reserve(snapshot._nodes.size());
    std::unordered_map<Entity, Entity> remapped;
    remapped.reserve(snapshot._nodes.size());
    const auto resolve = [&](Entity source, std::uint64_t version)
    {
        if (const auto it = remapped.find(source); it != remapped.end())
        {
            return it->second;
        }
        return version != 0 && _ecs.GetEntityVersion(source) == version ? source : InvalidEntity;
    };

    try
    {
        for (const auto& node : snapshot._nodes)
        {
            created.push_back(_ecs.CreateEntity().GetId());
            remapped.emplace(node.Source, created.back());
        }

        for (size_t i = 0; i < snapshot._nodes.size(); ++i)
        {
            const auto& node = snapshot._nodes[i];
            const Entity entity = created[i];
            const auto add = [&](const auto& component)
            {
                if (component)
                {
                    using Component = typename std::decay_t<decltype(component)>::value_type;
                    _ecs.Add<Component>(entity, *component);
                }
            };

            // GetSubtree visits siblings in hierarchy order, even when entity slots are reused.
            if (i != 0)
            {
                _ecs.Add<ParentComponent>(entity, remapped.at(node.Parent), i);
            }
            add(node.Name);
            add(node.Transform);
            add(node.Velocity);
            add(node.Camera);
            add(node.Mesh);
            add(node.CircleMovement);
            add(node.SplineCurve);
            if (auto follow = node.SplineFollow)
            {
                follow->CurveEntity = resolve(follow->CurveEntity, node.CurveVersion);
                if (follow->CurveEntity != InvalidEntity)
                {
                    add(follow);
                }
            }
            if (auto lookAt = node.LookAtTarget)
            {
                lookAt->TargetEntity = resolve(lookAt->TargetEntity, node.TargetVersion);
                if (lookAt->TargetEntity != InvalidEntity)
                {
                    add(lookAt);
                }
            }
        }

        MoveEntity(created.front(), parent, HierarchyPlacement::Into);
    }
    catch (...)
    {
        for (auto it = created.rbegin(); it != created.rend(); ++it)
        {
            _ecs.DestroyEntity(*it);
        }
        throw;
    }
    return created.front();
}

WorldECS& World::GetECS()
{
    return _ecs;
}

const WorldECS& World::GetECS() const
{
    return _ecs;
}
