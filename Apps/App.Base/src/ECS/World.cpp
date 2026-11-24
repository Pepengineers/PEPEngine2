#include "App.Base/ECS/World.h"

#include <algorithm>
#include <cassert>

#include "App.Base/ECS/WorldLoader.h"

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

WorldECS& World::GetECS()
{
    return _ecs;
}

const WorldECS& World::GetECS() const
{
    return _ecs;
}
