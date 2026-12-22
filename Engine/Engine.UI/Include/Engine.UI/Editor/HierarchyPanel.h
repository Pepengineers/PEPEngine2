#pragma once

#include <atomic>
#include <future>
#include <optional>
#include <string>
#include <unordered_map>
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
        void ApplyPendingSubtreeEdit(SceneManagerModule* sceneManager);
        void LoadIcons(RenderModule& renderer);

    private:
        struct EntityRef
        {
            Entity entity;
            std::uint64_t version;
        };

        enum class CreateKind { None, Empty, Camera, Spline, Mesh };
        struct CreateRequest
        {
            CreateKind kind = CreateKind::None;
            std::uint64_t worldId = 0;
            std::vector<EntityRef> parents;
        };
        CreateRequest _pendingCreate;
        CreateRequest _meshTarget;
        std::atomic<bool> _cancelMeshLoad{false};
        std::future<PreparedStaticMesh> _meshPreparation;
        std::unique_ptr<WorldLoader::MeshCommitter> _meshCommitter;
        bool _meshCreateFailed = false;
        std::string _searchText;
        
        std::uint64_t _selectedWorld = 0;
        Entity _selectionAnchor = InvalidEntity;
        std::unordered_map<Entity, std::uint64_t> _selection;
        std::vector<EntityRef> _draggedEntities;
        std::uint32_t _pressedRow = 0;
        
        Entity _entityToRename = InvalidEntity;
        std::uint64_t _renameWorld = 0;
        std::vector<EntityRef> _renameTargets;
        std::optional<std::string> _renameDraft;
        bool _renameAfterClick = false;
        
        struct Clipboard
        {
            std::uint64_t worldId;
            std::variant<std::vector<EntityRef>, World::SubtreeSnapshot> contents;
        };
        enum class SubtreeAction { Move, Paste, Duplicate };
        struct SubtreeRequest
        {
            SubtreeAction action;
            std::uint64_t worldId;
            std::vector<EntityRef> targets;
        };
        std::optional<Clipboard> _clipboard;
        std::optional<SubtreeRequest> _pendingSubtreeEdit;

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
            Entity entity;
            std::uint64_t version;
            Edit edit;
        };
        struct HistoryBatch
        {
            std::uint64_t worldId;
            std::vector<HistoryEntry> entries;
        };
        enum class HistoryAction { None, Undo, Redo };

        struct DrawState;
        struct WorldTree;
        bool DrawToolbar(bool hasWorlds);
        CreateKind DrawCreateMenu() const;
        void ApplyRowEdits(const DrawState& frame);
        void PruneClipboard(SceneManagerModule* sceneManager);
        void ClearRename();
        void FinishRename(SceneManagerModule* sceneManager);

        bool IsLoadingMesh() const { return _meshPreparation.valid() || _meshCommitter; }
        void StartMeshImport(CreateRequest request);
        std::optional<StaticMeshRenderComponent> PollMeshImport();

        void SelectOnly(const World& world, Entity entity);
        void PruneSelection(const World& world);
        void RecordCreation(const World& world, HistoryBatch edits);
        void RecordEdits(HistoryBatch batch);
        void AppendMove(HistoryBatch& batch, World& world, Entity entity, World::HierarchyPosition before);
        bool ReplayEdit(World& world, HistoryEntry& entry, bool undo);
        std::vector<HistoryBatch> _history;
        size_t _historyCursor = 0;
        HistoryAction _pendingHistory = HistoryAction::None;
        
        std::uint64_t _cameraIcon = 0;
        std::uint64_t _splineIcon = 0;
        std::uint64_t _meshIcon = 0;
    };
}
