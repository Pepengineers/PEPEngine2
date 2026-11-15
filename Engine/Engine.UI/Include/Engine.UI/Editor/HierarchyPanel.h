#pragma once

#include <optional>
#include <string>

#include "Engine.Core/ECS/Entity.h"

struct SplineCurveComponent;
class World;
class SceneManagerModule;

namespace Engine::UI
{
    class HierarchyPanel
    {
    public:
        void Draw(SceneManagerModule* sceneManager);
        void ApplyPendingCreate(SceneManagerModule* sceneManager);

    private:
        enum class CreateKind { None, Empty, Camera, Spline };
        CreateKind _pendingCreate = CreateKind::None;
        
        Entity _selectedEntity = InvalidEntity;
        World* _selectedWorld = nullptr;
        
        Entity _entityToRename = InvalidEntity;
        World* _worldToRename = nullptr;
        std::optional<std::string> _renameDraft;
        bool _renameAfterClick = false;
        
        World* _cutWorld = nullptr;
        Entity _cutEntity = InvalidEntity;
    };
}
