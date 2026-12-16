#pragma once

#include <atomic>
#include <future>
#include <optional>
#include <string>
#include <variant>
#include <vector>

#include "App.Base/ECS/World.h"
#include "App.Base/ECS/WorldLoader.h"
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
        ~HierarchyPanel();
        void Draw(SceneManagerModule* sceneManager, bool saveRequested = false);
        void ReadHistoryShortcuts();
        void ApplyPendingHistory(SceneManagerModule* sceneManager);
        void ApplyPendingCreate(SceneManagerModule* sceneManager);
        void ApplyPendingPaste(SceneManagerModule* sceneManager);
        void LoadIcons(RenderModule& renderer);

    private:
        enum class CreateKind { None, Empty, Camera, Spline, Mesh };
        struct CreateRequest
        {
            CreateKind kind = CreateKind::None;
            World* world = nullptr;
            Entity parent = InvalidEntity;
        };
        CreateRequest _pendingCreate;
        CreateRequest _meshTarget;
        std::atomic<bool> _cancelMeshLoad{false};
        std::future<PreparedStaticMesh> _meshPreparation;
        std::unique_ptr<WorldLoader::MeshCommitter> _meshCommitter;
        bool _meshCreateFailed = false;
        std::string _searchText;
        
        Entity _selectedEntity = InvalidEntity;
        World* _selectedWorld = nullptr;
        std::uint32_t _pressedRow = 0;
        
        Entity _entityToRename = InvalidEntity;
        World* _worldToRename = nullptr;
        std::optional<std::string> _renameDraft;
        bool _renameAfterClick = false;
        
        struct CutSource
        {
            Entity entity;
            std::uint64_t version;
        };
        struct Clipboard
        {
            std::uint64_t worldId;
            std::variant<CutSource, World::SubtreeSnapshot> contents;
        };
        struct PasteRequest
        {
            std::uint64_t worldId;
            Entity parent;
            std::uint64_t parentVersion;
        };
        std::optional<Clipboard> _clipboard;
        std::optional<PasteRequest> _pendingPaste;

        struct RenameEdit
        {
            std::optional<std::string> before;
            std::string after;
        };
        struct MoveEdit
        {
            World::HierarchyPosition before;
            World::HierarchyPosition after;
            std::uint64_t beforeParentVersion;
            std::uint64_t afterParentVersion;
        };
        struct SubtreeEdit
        {
            std::optional<World::RemovedSubtree> removed;
        };
        using Edit = std::variant<RenameEdit, MoveEdit, SubtreeEdit>;
        struct HistoryEntry
        {
            std::uint64_t worldId;
            Entity entity;
            std::uint64_t version;
            Edit edit;
        };
        enum class HistoryAction { None, Undo, Redo };

        void RecordEdit(World& world, Entity entity, std::uint64_t version, Edit edit);
        void RecordMove(World& world, Entity entity, World::HierarchyPosition before);
        bool ReplayEdit(World& world, HistoryEntry& entry, bool undo);
        std::optional<World::RemovedSubtree> RemoveSubtree(World& world, Entity entity);

        std::vector<HistoryEntry> _history;
        size_t _historyCursor = 0;
        HistoryAction _pendingHistory = HistoryAction::None;
        
        std::uint64_t _cameraIcon = 0;
        std::uint64_t _splineIcon = 0;
        std::uint64_t _meshIcon = 0;
    };
}
