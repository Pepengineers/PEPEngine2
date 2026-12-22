#include "App.Base/ECS/World.h"

#include <algorithm>
#include <atomic>
#include <cassert>
#include <unordered_set>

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
    PlaceEntity(child, parent, siblings, std::distance(siblings.begin(), position));
    return true;
}

World::HierarchyPosition World::GetHierarchyPosition(Entity child) const
{
    const Entity parent = GetParent(child);
    const auto hierarchy = GetHierarchy();
    const auto& siblings = hierarchy.at(parent);
    return {parent, static_cast<size_t>(std::find(siblings.begin(), siblings.end(), child) - siblings.begin())};
}

bool World::MoveEntityToPosition(Entity child, HierarchyPosition position)
{
    if (!_ecs.IsAlive(child) || (GetParent(child) != position.Parent && !CanSetParent(child, position.Parent)))
    {
        return false;
    }

    auto hierarchy = GetHierarchy();
    auto& siblings = hierarchy[position.Parent];
    siblings.erase(std::remove(siblings.begin(), siblings.end(), child), siblings.end());
    PlaceEntity(child, position.Parent, siblings, (std::min)(position.Index, siblings.size()));
    return true;
}

void World::PlaceEntity(Entity child, Entity parent, std::vector<Entity>& siblings, size_t index)
{
    siblings.insert(siblings.begin() + index, child);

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
    const auto subtree = GetSubtree(root);
    return CaptureSubtreeNodes(subtree, subtree.empty() ? 0 : 1);
}

World::SubtreeSnapshot World::CaptureSubtrees(const std::vector<Entity>& roots) const
{
    const std::unordered_set<Entity> requested(roots.begin(), roots.end());
    std::unordered_set<Entity> included;
    std::vector<Entity> entities;
    for (const Entity root : roots)
    {
        if (!_ecs.IsAlive(root) || !included.insert(root).second)
        {
            continue;
        }
        Entity ancestor = GetParent(root);
        while (ancestor != InvalidEntity && !requested.count(ancestor))
        {
            ancestor = GetParent(ancestor);
        }
        if (ancestor == InvalidEntity)
        {
            entities.push_back(root);
        }
    }

    const auto rootCount = entities.size();
    const auto hierarchy = GetHierarchy();
    for (size_t i = 0; i < entities.size(); ++i)
    {
        if (const auto it = hierarchy.find(entities[i]); it != hierarchy.end())
        {
            entities.insert(entities.end(), it->second.begin(), it->second.end());
        }
    }
    return CaptureSubtreeNodes(entities, rootCount);
}

World::SubtreeSnapshot World::CaptureSubtreeNodes(const std::vector<Entity>& entities, size_t rootCount) const
{
    SubtreeSnapshot snapshot;
    snapshot._worldId = _instanceId;
    snapshot._rootCount = rootCount;
    snapshot._nodes.reserve(entities.size());
    for (Entity entity : entities)
    {
        auto& node = snapshot._nodes.emplace_back();
        node.Source = entity;
        node.Parent = GetParent(entity);
        node.Version = _ecs.GetEntityVersion(entity);
        node.Id = ReadComponent<WorldEntityId>(_ecs, entity);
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
    auto roots = PasteSubtrees(snapshot, parent);
    return roots.empty() ? InvalidEntity : roots.front();
}

std::vector<Entity> World::PasteSubtrees(const SubtreeSnapshot& snapshot, Entity parent)
{
    if (!CanPasteSubtree(snapshot, parent))
    {
        return {};
    }

    return CloneSubtrees(snapshot, parent);
}

std::vector<Entity> World::DuplicateSubtrees(const std::vector<Entity>& roots)
{
    return CloneSubtrees(CaptureSubtrees(roots), std::nullopt);
}

std::vector<Entity> World::CloneSubtrees(const SubtreeSnapshot& snapshot, std::optional<Entity> parentOverride)
{
    std::vector<Entity> created;
    created.reserve(snapshot._nodes.size());
    try
    {
        for (size_t i = 0; i < snapshot._nodes.size(); ++i)
        {
            created.push_back(_ecs.CreateEntity().GetId());
        }

        AddSubtreeComponents(snapshot, created, false);
        for (size_t i = 0; i < snapshot._rootCount; ++i)
        {
            if (parentOverride)
            {
                MoveEntity(created[i], *parentOverride, HierarchyPlacement::Into);
            }
            else
            {
                MoveEntity(created[i], snapshot._nodes[i].Source, HierarchyPlacement::After);
            }
        }
    }
    catch (...)
    {
        for (auto it = created.rbegin(); it != created.rend(); ++it)
        {
            _ecs.DestroyEntity(*it);
        }
        throw;
    }
    created.resize(snapshot._rootCount);
    return created;
}

void World::AddSubtreeComponents(const SubtreeSnapshot& snapshot, const std::vector<Entity>& entities, bool restoring)
{
    std::unordered_map<Entity, Entity> remapped;
    remapped.reserve(entities.size());
    for (size_t i = 0; i < entities.size(); ++i)
    {
        remapped.emplace(snapshot._nodes[i].Source, entities[i]);
    }
    const auto resolve = [&](Entity source, std::uint64_t version)
    {
        if (const auto it = remapped.find(source); it != remapped.end())
        {
            return it->second;
        }
        return version != 0 && _ecs.GetEntityVersion(source) == version ? source : InvalidEntity;
    };

    for (size_t i = 0; i < entities.size(); ++i)
    {
        const auto& node = snapshot._nodes[i];
        const Entity entity = entities[i];
        const auto add = [&](const auto& component)
        {
            if (component)
            {
                using Component = typename std::decay_t<decltype(component)>::value_type;
                _ecs.Add<Component>(entity, *component);
            }
        };

        // The roots come first, followed by descendants in sibling order.
        if (i >= snapshot._rootCount)
        {
            _ecs.Add<ParentComponent>(entity, remapped.at(node.Parent), i);
        }
        if (restoring)
        {
            add(node.Id);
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
}

std::optional<World::RemovedSubtree> World::RemoveSubtree(Entity root)
{
    const auto subtree = GetSubtree(root);
    if (subtree.empty() || std::find(subtree.begin(), subtree.end(), ActiveCamera) != subtree.end())
    {
        return std::nullopt;
    }

    RemovedSubtree removed;
    removed._snapshot = CaptureSubtreeNodes(subtree, 1);
    removed._position = GetHierarchyPosition(root);
    removed._parentVersion = _ecs.GetEntityVersion(removed._position.Parent);

    const std::unordered_set<Entity> members(subtree.begin(), subtree.end());
    _ecs.ForEach<SplineFollowComponent>([&](Entity owner, const SplineFollowComponent& follow)
    {
        if (members.count(follow.CurveEntity) && !members.count(owner))
        {
            removed._followers.push_back({owner, _ecs.GetEntityVersion(owner), follow});
        }
    });
    _ecs.ForEach<LookAtTargetComponent>([&](Entity owner, const LookAtTargetComponent& lookAt)
    {
        if (members.count(lookAt.TargetEntity) && !members.count(owner))
        {
            removed._lookAtTargets.push_back({owner, _ecs.GetEntityVersion(owner), lookAt});
        }
    });

    for (const auto& reference : removed._followers)
    {
        _ecs.Remove<SplineFollowComponent>(reference.Owner);
    }
    for (const auto& reference : removed._lookAtTargets)
    {
        _ecs.Remove<LookAtTargetComponent>(reference.Owner);
    }
    for (Entity entity : subtree)
    {
        _ecs.DestroyEntity(entity);
    }
    return removed;
}

Entity World::RestoreSubtree(const RemovedSubtree& removed)
{
    const auto& snapshot = removed._snapshot;
    if (!CanPasteSubtree(snapshot, removed._position.Parent) ||
        _ecs.GetEntityVersion(removed._position.Parent) != removed._parentVersion)
    {
        return InvalidEntity;
    }

    std::vector<Entity> entities;
    std::vector<std::pair<Entity, std::uint64_t>> slots;
    entities.reserve(snapshot._nodes.size());
    slots.reserve(snapshot._nodes.size());
    for (const auto& node : snapshot._nodes)
    {
        entities.push_back(node.Source);
        slots.emplace_back(node.Source, node.Version);
    }
    if (!_ecs.RestoreEntitySlots(slots))
    {
        return InvalidEntity;
    }

    const auto restoreReferences = [&](const auto& references, std::vector<Entity>& restored)
    {
        for (const auto& reference : references)
        {
            using Component = std::decay_t<decltype(reference.Value)>;
            if (_ecs.GetEntityVersion(reference.Owner) == reference.Version && !_ecs.Has<Component>(reference.Owner))
            {
                restored.push_back(reference.Owner);
                _ecs.Add<Component>(reference.Owner, reference.Value);
            }
        }
    };

    std::vector<Entity> restoredFollowers;
    std::vector<Entity> restoredLookAtTargets;
    try
    {
        AddSubtreeComponents(snapshot, entities, true);
        restoreReferences(removed._followers, restoredFollowers);
        restoreReferences(removed._lookAtTargets, restoredLookAtTargets);
        MoveEntityToPosition(entities.front(), removed._position);
    }
    catch (...)
    {
        for (Entity owner : restoredFollowers)
        {
            _ecs.Remove<SplineFollowComponent>(owner);
        }
        for (Entity owner : restoredLookAtTargets)
        {
            _ecs.Remove<LookAtTargetComponent>(owner);
        }
        for (auto it = entities.rbegin(); it != entities.rend(); ++it)
        {
            _ecs.DestroyEntity(*it);
        }
        throw;
    }
    return entities.front();
}

WorldECS& World::GetECS()
{
    return _ecs;
}

const WorldECS& World::GetECS() const
{
    return _ecs;
}
