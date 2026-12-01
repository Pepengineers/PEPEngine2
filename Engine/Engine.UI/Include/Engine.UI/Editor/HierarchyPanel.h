#pragma once

#include <optional>
#include <string>

#include "Engine.Core/ECS/Entity.h"

class RenderModule;
struct SplineCurveComponent;
class World;
class SceneManagerModule;

namespace Engine::UI
{
    class HierarchyPanel
    {
    public:
        void Draw(SceneManagerModule* sceneManager, bool saveRequested = false);
        void ApplyPendingCreate(SceneManagerModule* sceneManager);
        void LoadIcons(RenderModule& renderer);

    private:
        enum class CreateKind { None, Empty, Camera, Spline };
        struct CreateRequest
        {
            CreateKind kind = CreateKind::None;
            World* world = nullptr;
            Entity parent = InvalidEntity;
        };
        CreateRequest _pendingCreate;
        std::string _searchText;
        
        Entity _selectedEntity = InvalidEntity;
        World* _selectedWorld = nullptr;
        std::uint32_t _pressedRow = 0;
        
        Entity _entityToRename = InvalidEntity;
        World* _worldToRename = nullptr;
        std::optional<std::string> _renameDraft;
        bool _renameAfterClick = false;
        
        World* _cutWorld = nullptr;
        Entity _cutEntity = InvalidEntity;
        
        std::uint64_t _cameraIcon = 0;
        std::uint64_t _splineIcon = 0;
        std::uint64_t _meshIcon = 0;
    };
}
