#include "Engine.UI/Editor/HierarchyPanel.h"

#include <algorithm>
#include <cmath>
#include <string>
#include <string_view>
#include <utility>

#include <Windows.h>
#include <commdlg.h>

#include "App.Base/ECS/WorldLoader.h"
#include "App.Base/Modules/RenderModule.h"
#include "App.Base/Modules/SceneManagerModule.h"
#include "Common/Logger.h"
#include "Engine.Core/BenchmarkEngine.h"
#include "Engine.UI/EditorUI.h"
#include "imgui/imgui.h"
#include "imgui/imgui_internal.h"
#include "imgui/misc/imgui_stdlib.h"

#pragma comment(lib, "Comdlg32.lib")

namespace
{
    World* FindWorld(SceneManagerModule* sceneManager, std::uint64_t worldId)
    {
        for (size_t i = 0; sceneManager && i < sceneManager->GetWorldCount(); ++i)
        {
            World* world = sceneManager->GetWorld(i);
            if (world->GetInstanceId() == worldId)
            {
                return world;
            }
        }
        return nullptr;
    }

    void FlushBeforeCreatingEntities()
    {
        // Component-created hooks can resize GPU buffers before the next scene update.
        if (auto* engine = BenchmarkEngine::GetInstance())
        {
            if (auto renderer = engine->GetLocator().GetModule<RenderModule>())
            {
                renderer->Flush();
            }
        }
    }
}

namespace Engine::UI
{
    HierarchyPanel::~HierarchyPanel()
    {
        _cancelMeshLoad.store(true);
    }

    void HierarchyPanel::Draw(SceneManagerModule* sceneManager, bool saveRequested)
    {
        using Placement = World::HierarchyPlacement;
        constexpr char dragType[] = "HIERARCHY_ENTITY";
        constexpr char whitespace[] = " \t\n\r\f\v";
        struct DraggedEntity
        {
            World* world;
            Entity entity;
        };

        const bool leftPressed = ImGui::IsMouseClicked(ImGuiMouseButton_Left);
        const bool leftReleased = ImGui::IsMouseReleased(ImGuiMouseButton_Left);
        const bool leftDragging = ImGui::IsMouseDragging(ImGuiMouseButton_Left);
        if (leftPressed || leftDragging)
        {
            _pressedRow = 0;
        }

        const auto clearRename = [&]
        {
            _worldToRename = nullptr;
            _entityToRename = InvalidEntity;
            _renameDraft.reset();
            _renameAfterClick = false;
        };

        const auto displayName = [](const WorldECS& ecs, Entity entity) -> std::string
        {
            return ecs.Has<NameComponent>(entity) ? ecs.Get<NameComponent>(entity).value : "Entity " + std::to_string(entity);
        };

        const auto finishRename = [&]
        {
            //validate against empty strings and things like "     "
            if (_renameDraft && _renameDraft->find_first_not_of(whitespace) != std::string::npos)
            {
                for (size_t i = 0; sceneManager && i < sceneManager->GetWorldCount(); i++)
                {
                    World* world = sceneManager->GetWorld(i);
                    if (world != _worldToRename)
                    {
                        continue;
                    }

                    auto& ecs = world->GetECS();
                    if (ecs.IsAlive(_entityToRename) && *_renameDraft != displayName(ecs, _entityToRename))
                    {
                        RenameEdit edit{std::nullopt, *_renameDraft};
                        if (ecs.Has<NameComponent>(_entityToRename))
                        {
                            edit.before = ecs.Get<NameComponent>(_entityToRename).value;
                        }
                        ecs.Add<NameComponent>(_entityToRename, *_renameDraft);
                        RecordEdit(*world, _entityToRename, ecs.GetEntityVersion(_entityToRename), std::move(edit));
                    }
                    break;
                }
            }

            clearRename();
        };

        if (_clipboard)
        {
            const World* source = FindWorld(sceneManager, _clipboard->worldId);
            const auto* cut = std::get_if<CutSource>(&_clipboard->contents);
            if (!source || (cut && source->GetECS().GetEntityVersion(cut->entity) != cut->version))
            {
                _clipboard.reset();
            }
        }

        const auto getCutEntity = [&](const World* world)
        {
            if (_clipboard && _clipboard->worldId == world->GetInstanceId())
            {
                if (const auto* cut = std::get_if<CutSource>(&_clipboard->contents))
                {
                    return cut->entity;
                }
            }
            return InvalidEntity;
        };

        const bool hasWorlds = sceneManager && sceneManager->GetWorldCount() > 0;
        if (!ImGui::Begin("Hierarchy"))
        {
            if (saveRequested)
            {
                finishRename();
            }
            ImGui::End();
            return;
        }

        const bool loadingMesh = _meshPreparation.valid() || _meshCommitter;
        const auto drawCreateItems = [&](World* world, Entity parent)
        {
            if (ImGui::MenuItem("Empty Object"))
            {
                _pendingCreate = {CreateKind::Empty, world, parent};
            }

            if (ImGui::MenuItem("Camera"))
            {
                _pendingCreate = {CreateKind::Camera, world, parent};
            }

            if (ImGui::MenuItem("Spline"))
            {
                _pendingCreate = {CreateKind::Spline, world, parent};
            }

            ImGui::Separator();
            if (ImGui::MenuItem("Mesh...", nullptr, false, !loadingMesh))
            {
                _pendingCreate = {CreateKind::Mesh, world, parent};
            }
        };

        ImGui::BeginDisabled(!hasWorlds);

        if (ImGui::Button("+"))
        {
            ImGui::OpenPopup("CreateObject");
        }

        if (ImGui::BeginPopup("CreateObject"))
        {
            drawCreateItems(nullptr, InvalidEntity);
            ImGui::EndPopup();
        }

        ImGui::EndDisabled();
        ImGui::SameLine();
        ImGui::SetNextItemWidth(-1.0f);
        ImGui::InputTextWithHint("##HierarchySearch", "Search by name", &_searchText);
        const bool searchActive = ImGui::IsItemActive();
        ImGui::Separator();

        if (loadingMesh)
        {
            ImGui::TextUnformatted("Loading mesh and materials...");
        }
        else if (_meshCreateFailed)
        {
            ImGui::TextUnformatted("Could not open or import the mesh asset.");
        }

        const auto first = _searchText.find_first_not_of(whitespace);
        const std::string_view search = first == std::string::npos
            ? std::string_view{}
            : std::string_view(_searchText).substr(first, _searchText.find_last_not_of(whitespace) - first + 1);
        const bool searching = !search.empty();

        if (!hasWorlds)
        {
            _selectedWorld = nullptr;
            _selectedEntity = InvalidEntity;
            ImGui::TextDisabled("No world loaded");
        }

        const bool cutShortcut = !searchActive && ImGui::Shortcut(ImGuiMod_Ctrl | ImGuiKey_X);
        const bool copyShortcut = !searchActive && ImGui::Shortcut(ImGuiMod_Ctrl | ImGuiKey_C);
        const bool pasteShortcut = !searchActive && ImGui::Shortcut(ImGuiMod_Ctrl | ImGuiKey_V);
        const bool renameShortcut = !searchActive && ImGui::Shortcut(ImGuiKey_F2);
        const bool deleteShortcut = !searchActive && ImGui::Shortcut(ImGuiKey_Delete);

        World* pasteWorld = nullptr;
        Entity pasteParent = InvalidEntity;

        World* deleteWorld = nullptr;
        Entity deleteEntity = InvalidEntity;

        DraggedEntity pendingMove{};
        Entity moveTarget = InvalidEntity;
        Placement movePlacement = Placement::Into;

        if (_renameAfterClick)
        {
            if (leftPressed || leftDragging || ImGui::IsMouseClicked(ImGuiMouseButton_Right))
            {
                clearRename();
            }
            //if there was a double click, cancel rename request
            else if (ImGui::IsMouseReleasedWithDelay(ImGuiMouseButton_Left, ImGui::GetIO().MouseDoubleClickTime))
            {
                _renameAfterClick = false;
            }
        }

        bool renameRowDrawn = false;
        bool hasMatches = false;

        // Search opens paths independently of the unfiltered tree's saved expansion state.
        if (searching)
        {
            ImGui::PushID("SearchResults");
        }

        for (size_t i = 0; sceneManager && i < sceneManager->GetWorldCount(); ++i)
        {
            World* world = sceneManager->GetWorld(i);
            auto& ecs = world->GetECS();

            if (_selectedWorld == world && _selectedEntity != InvalidEntity && !ecs.IsAlive(_selectedEntity))
            {
                _selectedWorld = nullptr;
                _selectedEntity = InvalidEntity;
            }

            auto children = world->GetHierarchy();
            const auto roots = children.find(InvalidEntity);
            if (searching)
            {
                const auto filter = [&](const auto& self, std::vector<Entity>& siblings) -> void
                {
                    const auto hidden = [&](Entity entity)
                    {
                        const auto childList = children.find(entity);
                        if (childList != children.end())
                        {
                            self(self, childList->second);
                            if (!childList->second.empty())
                            {
                                return false;
                            }
                        }

                        const std::string name = displayName(ecs, entity);
                        return ImStristr(name.c_str(), nullptr, search.data(), search.data() + search.size()) == nullptr;
                    };
                    siblings.erase(std::remove_if(siblings.begin(), siblings.end(), hidden), siblings.end());
                };
                if (roots != children.end())
                {
                    filter(filter, roots->second);
                }
                if (roots == children.end() || roots->second.empty())
                {
                    continue;
                }
                hasMatches = true;
            }

            const auto markCut = [&](Entity entity)
            {
                _clipboard = Clipboard{world->GetInstanceId(), CutSource{entity, ecs.GetEntityVersion(entity)}};
            };

            const auto markCopy = [&](Entity entity)
            {
                _clipboard = Clipboard{world->GetInstanceId(), world->CaptureSubtree(entity)};
            };

            const auto markDelete = [&](Entity entity)
            {
                deleteWorld = world;
                deleteEntity = entity;
            };

            const auto canPaste = [&](Entity parent)
            {
                if (!_clipboard || _clipboard->worldId != world->GetInstanceId())
                {
                    return false;
                }
                if (const auto* copy = std::get_if<World::SubtreeSnapshot>(&_clipboard->contents))
                {
                    return world->CanPasteSubtree(*copy, parent);
                }
                return world->CanSetParent(std::get<CutSource>(_clipboard->contents).entity, parent);
            };

            const auto queuePaste = [&](Entity parent)
            {
                pasteWorld = world;
                pasteParent = parent;
            };

            const auto markToRename = [&](Entity entity, bool afterClick = false)
            {
                _worldToRename = world;
                _entityToRename = entity;
                _renameDraft.reset();
                _renameAfterClick = afterClick;
            };

            const auto handleRow = [&](Entity entity)
            {
                const auto hoverFlags = _renameDraft ? ImGuiHoveredFlags_AllowWhenBlockedByActiveItem : ImGuiHoveredFlags_None;
                const bool hovered = ImGui::IsItemHovered(hoverFlags);
                const auto row = ImGui::GetItemID();
                if (hovered && ImGui::IsItemClicked(ImGuiMouseButton_Left))
                {
                    _pressedRow = row;
                    if (entity != InvalidEntity && !_worldToRename &&
                        _selectedWorld == world && _selectedEntity == entity &&
                        ImGui::GetMouseClickedCount(ImGuiMouseButton_Left) == 1 && !ImGui::IsItemToggledOpen())
                    {
                        markToRename(entity, true);
                    }
                }

                const bool leftClicked = hovered && leftReleased && _pressedRow == row;
                if (leftClicked)
                {
                    _pressedRow = 0;
                }

                if (leftClicked || (hovered && ImGui::IsItemClicked(ImGuiMouseButton_Right)))
                {
                    if (_renameDraft && (_worldToRename != world || _entityToRename != entity))
                    {
                        finishRename();
                    }

                    _selectedWorld = world;
                    _selectedEntity = entity;
                }

                if (ImGui::BeginPopupContextItem())
                {
                    if (ImGui::BeginMenu("Create"))
                    {
                        drawCreateItems(world, entity);
                        ImGui::EndMenu();
                    }
                    
                    ImGui::Separator();

                    if (entity != InvalidEntity && ImGui::MenuItem("Cut", "Ctrl+X"))
                    {
                        markCut(entity);
                    }
                    if (entity != InvalidEntity && ImGui::MenuItem("Copy", "Ctrl+C"))
                    {
                        markCopy(entity);
                    }

                    const char* label = entity == InvalidEntity ? "Paste at Root" : "Paste as Child";

                    if (ImGui::MenuItem(label, "Ctrl+V", false, canPaste(entity)))
                    {
                        queuePaste(entity);
                    }

                    if (entity != InvalidEntity && ImGui::MenuItem("Rename", "F2"))
                    {
                        _worldToRename = world;
                        _entityToRename = entity;
                    }

                    ImGui::Separator();

                    if (entity != InvalidEntity && ImGui::MenuItem("Delete", "Del"))
                    {
                        markDelete(entity);
                    }

                    ImGui::EndPopup();
                    if (_pendingCreate.world == world && _pendingCreate.parent == entity)
                    {
                        ImGui::GetStateStorage()->SetInt(row, 1);
                    }
                }
            };

            const auto handleDropTarget = [&](Entity target)
            {
                if (!ImGui::BeginDragDropTarget())
                {
                    return false;
                }

                bool showAfter = false;
                const auto* payload = ImGui::GetDragDropPayload();
                if (payload && payload->IsDataType(dragType) && payload->DataSize == static_cast<int>(sizeof(DraggedEntity)))
                {
                    DraggedEntity source;
                    std::memcpy(&source, payload->Data, sizeof(source));
                    const ImVec2 min = ImGui::GetItemRectMin();
                    const ImVec2 max = ImGui::GetItemRectMax();
                    const float edge = (max.y - min.y) * 0.25f;
                    const float mouseY = ImGui::GetMousePos().y;
                    Placement placement = Placement::Into;
                    if (target != InvalidEntity)
                    {
                        if (mouseY < min.y + edge)
                        {
                            placement = Placement::Before;
                        }
                        else if (mouseY >= max.y - edge)
                        {
                            placement = Placement::After;
                        }
                    }

                    if (source.world == world && world->CanMoveEntity(source.entity, target, placement))
                    {
                        constexpr auto flags = ImGuiDragDropFlags_AcceptBeforeDelivery | ImGuiDragDropFlags_AcceptNoDrawDefaultRect;
                        if (ImGui::AcceptDragDropPayload(dragType, flags))
                        {
                            ImDrawList* drawList = ImGui::GetWindowDrawList();
                            const ImU32 color = ImGui::GetColorU32(ImGuiCol_DragDropTarget);
                            if (placement == Placement::Into)
                            {
                                drawList->AddRect(min, max, color);
                            }
                            else if (placement == Placement::Before)
                            {
                                drawList->AddLine(min, ImVec2(max.x, min.y), color, 2.0f);
                            }
                            showAfter = placement == Placement::After;

                            if (leftReleased)
                            {
                                pendingMove = source;
                                moveTarget = target;
                                movePlacement = placement;
                                if (placement == Placement::Into)
                                {
                                    ImGui::GetStateStorage()->SetInt(ImGui::GetItemID(), 1);
                                }
                            }
                        }
                    }
                }
                ImGui::EndDragDropTarget();
                return showAfter;
            };

            bool selectionVisible = !searching || _selectedEntity == InvalidEntity;
            ImGui::PushID(static_cast<int>(i));

            const auto drawEntity = [&](const auto& self, Entity entity) -> void
            {
                const auto childList = children.find(entity);
                const bool hasChildren = childList != children.end() && !childList->second.empty();

                const std::string name = displayName(ecs, entity);

                const bool selected = _selectedWorld == world && _selectedEntity == entity;
                selectionVisible |= selected;

                if (renameShortcut && selected && !_renameDraft)
                {
                    markToRename(entity);
                }

                const bool toRename = _worldToRename == world && _entityToRename == entity && !_renameAfterClick;

                ImGuiTreeNodeFlags flags = toRename ? ImGuiTreeNodeFlags_None : ImGuiTreeNodeFlags_SpanAvailWidth;
                if (hasChildren)
                {
                    flags |= ImGuiTreeNodeFlags_OpenOnArrow | ImGuiTreeNodeFlags_DefaultOpen;
                }
                else
                {
                    flags |= ImGuiTreeNodeFlags_Leaf | ImGuiTreeNodeFlags_NoTreePushOnOpen;
                }

                ImGui::PushID(static_cast<int>(entity));

                const bool isCut = getCutEntity(world) == entity;
                if (isCut)
                {
                    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
                }

                if (_selectedEntity == entity && _selectedWorld == world)
                {
                    flags |= ImGuiTreeNodeFlags_Selected;
                }

                ImTextureID icon = ImTextureID_Invalid;
                if (ecs.Has<CameraComponent>(entity))
                {
                    icon = _cameraIcon;
                }
                else if (ecs.Has<SplineCurveComponent>(entity))
                {
                    icon = _splineIcon;
                }
                else if (ecs.Has<StaticMeshRenderComponent>(entity))
                {
                    icon = _meshIcon;
                }

                const float fontSize = ImGui::GetFontSize();
                const float iconSize = std::round(fontSize * 0.85f);
                const float iconInset = std::floor((fontSize - iconSize) * 0.5f);
                const float iconSlotWidth = fontSize + ImGui::GetStyle().ItemInnerSpacing.x;

                if (searching && hasChildren)
                {
                    ImGui::SetNextItemOpen(true, ImGuiCond_Always);
                }
                const bool open = ImGui::TreeNodeEx("Entity", flags, "%s", "");
                const bool toggledOpen = ImGui::IsItemToggledOpen();

                if (ImGui::IsItemVisible())
                {
                    ImVec2 pos = ImGui::GetItemRectMin();
                    pos.x += ImGui::GetTreeNodeToLabelSpacing();

                    ImDrawList* drawList = ImGui::GetWindowDrawList();
                    if (icon != ImTextureID_Invalid)
                    {
                        const ImVec2 iconPos(pos.x + iconInset, pos.y + iconInset);
                        drawList->AddImage(icon, iconPos, ImVec2(iconPos.x + iconSize, iconPos.y + iconSize));
                    }

                    if (!toRename)
                    {
                        drawList->AddText(ImVec2(pos.x + iconSlotWidth, pos.y), ImGui::GetColorU32(ImGuiCol_Text), name.c_str());
                    }
                }

                if (isCut)
                {
                    ImGui::PopStyleColor();
                }

                if (!toRename && ImGui::BeginDragDropSource(ImGuiDragDropFlags_SourceNoHoldToOpenOthers | ImGuiDragDropFlags_PayloadAutoExpire))
                {
                    const DraggedEntity source{world, entity};
                    ImGui::SetDragDropPayload(dragType, &source, sizeof(source));
                    if (icon != ImTextureID_Invalid)
                    {
                        ImGui::Image(icon, ImVec2(iconSize, iconSize));
                        ImGui::SameLine();
                        ImGui::TextUnformatted(name.c_str());
                    }
                    else
                    {
                        ImGui::BulletText("%s", name.c_str());
                    }
                    ImGui::EndDragDropSource();

                    const ImVec2 min = ImGui::GetItemRectMin();
                    const ImVec2 max = ImGui::GetItemRectMax();
                    ImDrawList* drawList = ImGui::GetWindowDrawList();
                    const ImU32 color = ImGui::GetColorU32(ImGuiCol_Text);
                    for (float x = min.x; x < max.x; x += 8.0f)
                    {
                        const float end = (std::min)(x + 4.0f, max.x);
                        drawList->AddLine(ImVec2(x, min.y), ImVec2(end, min.y), color);
                        drawList->AddLine(ImVec2(x, max.y), ImVec2(end, max.y), color);
                    }
                    for (float y = min.y; y < max.y; y += 8.0f)
                    {
                        const float end = (std::min)(y + 4.0f, max.y);
                        drawList->AddLine(ImVec2(min.x, y), ImVec2(min.x, end), color);
                        drawList->AddLine(ImVec2(max.x, y), ImVec2(max.x, end), color);
                    }
                }

                const ImVec2 rowMin = ImGui::GetItemRectMin();
                const ImVec2 rowMax = ImGui::GetItemRectMax();
                const bool showAfter = handleDropTarget(entity);
                handleRow(entity);

                renameRowDrawn |= _worldToRename == world && _entityToRename == entity;

                if (toRename && toggledOpen)
                {
                    finishRename();
                }
                else if (toRename)
                {
                    ImGui::SameLine(0.0f, iconSlotWidth);
                    ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x);

                    if (!_renameDraft)
                    {
                        _renameDraft = name;
                        ImGui::SetKeyboardFocusHere();
                    }

                    if (ImGui::InputText("##rename", &*_renameDraft, ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_AutoSelectAll) || ImGui::IsItemDeactivated())
                    {
                        finishRename();
                    }
                }

                if (open && hasChildren)
                {
                    for (Entity child : childList->second)
                    {
                        self(self, child);
                    }

                    ImGui::TreePop();
                }

                if (showAfter)
                {
                    const float y = ImGui::GetCursorScreenPos().y - ImGui::GetStyle().ItemSpacing.y;
                    ImGui::GetWindowDrawList()->AddLine(ImVec2(rowMin.x, y), ImVec2(rowMax.x, y), ImGui::GetColorU32(ImGuiCol_DragDropTarget), 2.0f);
                }

                ImGui::PopID();
            };

            ImGuiTreeNodeFlags worldFlags = ImGuiTreeNodeFlags_DefaultOpen | ImGuiTreeNodeFlags_OpenOnArrow | ImGuiTreeNodeFlags_SpanAvailWidth;
            if (_selectedWorld == world && _selectedEntity == InvalidEntity)
            {
                worldFlags |= ImGuiTreeNodeFlags_Selected;
            }

            const std::string worldName = world->GetPath().stem().string();
            if (searching)
            {
                ImGui::SetNextItemOpen(true, ImGuiCond_Always);
            }
            const bool worldOpen = ImGui::TreeNodeEx("World", worldFlags, "%s", worldName.c_str());

            // The world row represents entities without a parent.
            handleDropTarget(InvalidEntity);
            handleRow(InvalidEntity);

            if (worldOpen)
            {
                if (roots == children.end())
                {
                    ImGui::TextDisabled("World is empty");
                }
                else
                {
                    for (Entity entity : roots->second)
                    {
                        drawEntity(drawEntity, entity);
                    }
                }

                ImGui::TreePop();
            }

            ImGui::PopID();

            if (_selectedWorld == world && selectionVisible)
            {
                if (cutShortcut && ecs.IsAlive(_selectedEntity))
                {
                    markCut(_selectedEntity);
                }
                if (copyShortcut && ecs.IsAlive(_selectedEntity))
                {
                    markCopy(_selectedEntity);
                }

                if (pasteShortcut && canPaste(_selectedEntity))
                {
                    queuePaste(_selectedEntity);
                }

                if (deleteShortcut && ecs.IsAlive(_selectedEntity))
                {
                    markDelete(_selectedEntity);
                }
            }

        }

        if (searching)
        {
            ImGui::PopID();
            if (hasWorlds && !hasMatches)
            {
                ImGui::TextDisabled("No matching objects");
            }
        }

        if (!renameRowDrawn || saveRequested)
        {
            finishRename();
        }

        if (leftReleased)
        {
            if (_pressedRow && _renameAfterClick)
            {
                clearRename();
            }
            _pressedRow = 0;
        }

        if (pendingMove.world)
        {
            World& world = *pendingMove.world;
            const auto before = world.GetHierarchyPosition(pendingMove.entity);
            if (world.MoveEntity(pendingMove.entity, moveTarget, movePlacement))
            {
                RecordMove(world, pendingMove.entity, before);
            }
        }

        if (pasteWorld && _clipboard && _clipboard->worldId == pasteWorld->GetInstanceId())
        {
            if (const Entity cutEntity = getCutEntity(pasteWorld); cutEntity != InvalidEntity)
            {
                const auto before = pasteWorld->GetHierarchyPosition(cutEntity);
                if (pasteWorld->SetParent(cutEntity, pasteParent))
                {
                    RecordMove(*pasteWorld, cutEntity, before);
                    _selectedWorld = pasteWorld;
                    _selectedEntity = cutEntity;
                    _clipboard.reset();
                }
            }
            else
            {
                _pendingPaste = PasteRequest{_clipboard->worldId, pasteParent,
                    pasteWorld->GetECS().GetEntityVersion(pasteParent)};
            }
        }

        if (deleteWorld && deleteWorld == _selectedWorld)
        {
            const auto version = deleteWorld->GetECS().GetEntityVersion(deleteEntity);
            if (auto removed = RemoveSubtree(*deleteWorld, deleteEntity))
            {
                RecordEdit(*deleteWorld, deleteEntity, version, SubtreeEdit{std::move(removed)});
            }
        }

        ImGui::End();
    }

    void HierarchyPanel::ReadHistoryShortcuts()
    {
        constexpr auto route = ImGuiInputFlags_RouteGlobal;
        const bool undo = ImGui::Shortcut(ImGuiMod_Ctrl | ImGuiKey_Z, route);
        const bool redo = ImGui::Shortcut(ImGuiMod_Ctrl | ImGuiKey_Y, route);
        if (!ImGui::GetIO().WantTextInput && !ImGui::GetDragDropPayload())
        {
            if (undo || redo)
            {
                _pendingHistory = undo ? HistoryAction::Undo : HistoryAction::Redo;
            }
        }
    }

    void HierarchyPanel::RecordEdit(World& world, Entity entity, std::uint64_t version, Edit edit)
    {
        constexpr size_t historyLimit = 100;
        _history.erase(_history.begin() + _historyCursor, _history.end());
        _history.push_back({world.GetInstanceId(), entity, version, std::move(edit)});
        if (_history.size() > historyLimit)
        {
            _history.erase(_history.begin());
        }
        _historyCursor = _history.size();
    }

    void HierarchyPanel::RecordMove(World& world, Entity entity, World::HierarchyPosition before)
    {
        const auto after = world.GetHierarchyPosition(entity);
        if (before.Parent != after.Parent || before.Index != after.Index)
        {
            const auto& ecs = world.GetECS();
            RecordEdit(world, entity, ecs.GetEntityVersion(entity), MoveEdit{
                before, after, ecs.GetEntityVersion(before.Parent), ecs.GetEntityVersion(after.Parent)});
        }
    }

    std::optional<World::RemovedSubtree> HierarchyPanel::RemoveSubtree(World& world, Entity entity)
    {
        auto removed = world.RemoveSubtree(entity);
        if (!removed)
        {
            return std::nullopt;
        }

        const auto& ecs = world.GetECS();
        const auto wasRemoved = [&](Entity candidate) { return candidate != InvalidEntity && !ecs.IsAlive(candidate); };
        if (_meshTarget.world == &world && wasRemoved(_meshTarget.parent))
        {
            _cancelMeshLoad.store(true);
        }
        if (_clipboard && _clipboard->worldId == world.GetInstanceId())
        {
            const auto* cut = std::get_if<CutSource>(&_clipboard->contents);
            if (cut && wasRemoved(cut->entity))
            {
                _clipboard.reset();
            }
        }
        if (_selectedWorld == &world && wasRemoved(_selectedEntity))
        {
            _selectedWorld = nullptr;
            _selectedEntity = InvalidEntity;
        }
        if (_worldToRename == &world && wasRemoved(_entityToRename))
        {
            _worldToRename = nullptr;
            _entityToRename = InvalidEntity;
            _renameDraft.reset();
            _renameAfterClick = false;
        }
        return removed;
    }

    bool HierarchyPanel::ReplayEdit(World& world, HistoryEntry& entry, bool undo)
    {
        auto& ecs = world.GetECS();
        const Entity entity = entry.entity;
        if (auto* subtree = std::get_if<SubtreeEdit>(&entry.edit); subtree && subtree->removed)
        {
            FlushBeforeCreatingEntities();
            if (world.RestoreSubtree(*subtree->removed) == InvalidEntity)
            {
                return false;
            }
            subtree->removed.reset();
            _selectedWorld = &world;
            _selectedEntity = entity;
            return true;
        }
        if (ecs.GetEntityVersion(entity) != entry.version)
        {
            return false;
        }
        if (const auto* rename = std::get_if<RenameEdit>(&entry.edit))
        {
            if (undo && !rename->before)
            {
                ecs.Remove<NameComponent>(entity);
            }
            else
            {
                ecs.Add<NameComponent>(entity, undo ? *rename->before : rename->after);
            }
            return true;
        }
        if (const auto* move = std::get_if<MoveEdit>(&entry.edit))
        {
            const auto position = undo ? move->before : move->after;
            const auto parentVersion = undo ? move->beforeParentVersion : move->afterParentVersion;
            return ecs.GetEntityVersion(position.Parent) == parentVersion && world.MoveEntityToPosition(entity, position);
        }
        auto& subtree = std::get<SubtreeEdit>(entry.edit);
        subtree.removed = RemoveSubtree(world, entity);
        return subtree.removed.has_value();
    }

    void HierarchyPanel::ApplyPendingHistory(SceneManagerModule* sceneManager)
    {
        const auto action = std::exchange(_pendingHistory, HistoryAction::None);
        if (action == HistoryAction::None)
        {
            return;
        }

        const bool undo = action == HistoryAction::Undo;
        while (undo ? _historyCursor > 0 : _historyCursor < _history.size())
        {
            const size_t index = undo ? _historyCursor - 1 : _historyCursor;
            auto& entry = _history[index];
            World* world = FindWorld(sceneManager, entry.worldId);
            if (!world)
            {
                _history.erase(_history.begin() + index);
                _historyCursor = index;
                continue;
            }

            try
            {
                if (ReplayEdit(*world, entry, undo))
                {
                    _historyCursor = undo ? index : index + 1;
                }
                else
                {
                    Logger::Error("Could not {} hierarchy edit because its entities changed", undo ? "undo" : "redo");
                }
            }
            catch (const DxException& error)
            {
                Logger::Error("Could not {} hierarchy edit (HRESULT {})", undo ? "undo" : "redo", error.ErrorCode);
            }
            catch (const std::exception& error)
            {
                Logger::Error("Could not {} hierarchy edit: {}", undo ? "undo" : "redo", error.what());
            }
            return;
        }
    }

    void HierarchyPanel::ApplyPendingPaste(SceneManagerModule* sceneManager)
    {
        const auto request = std::exchange(_pendingPaste, std::nullopt);
        if (!request || !_clipboard || _clipboard->worldId != request->worldId)
        {
            return;
        }

        auto* world = FindWorld(sceneManager, request->worldId);
        const auto* copy = std::get_if<World::SubtreeSnapshot>(&_clipboard->contents);
        if (!world || !copy || !world->CanPasteSubtree(*copy, request->parent) ||
            world->GetECS().GetEntityVersion(request->parent) != request->parentVersion)
        {
            return;
        }

        try
        {
            FlushBeforeCreatingEntities();
            const Entity entity = world->PasteSubtree(*copy, request->parent);
            if (entity != InvalidEntity)
            {
                _selectedWorld = world;
                _selectedEntity = entity;
                RecordEdit(*world, entity, world->GetECS().GetEntityVersion(entity), SubtreeEdit{});
            }
        }
        catch (const DxException& error)
        {
            Logger::Error("Pasting an entity failed with HRESULT {}", error.ErrorCode);
        }
        catch (const std::exception& error)
        {
            Logger::Error("Pasting an entity failed: {}", error.what());
        }
    }

    void HierarchyPanel::ApplyPendingCreate(SceneManagerModule* sceneManager)
    {
        const bool continuingMesh = _pendingCreate.kind == CreateKind::None && (_meshPreparation.valid() || _meshCommitter);
        const CreateRequest request = continuingMesh ? _meshTarget : _pendingCreate;
        _pendingCreate = {};
        const CreateKind kind = request.kind;

        if (kind == CreateKind::None)
        {
            return;
        }

        World* world = nullptr;
        for (size_t i = 0; sceneManager && i < sceneManager->GetWorldCount(); ++i)
        {
            World* candidate = sceneManager->GetWorld(i);
            if (!request.world || request.world == candidate)
            {
                world = candidate;
                break;
            }
        }
        const bool validTarget = world && (request.parent == InvalidEntity || world->GetECS().IsAlive(request.parent));
        if (!validTarget && !continuingMesh)
        {
            return;
        }

        std::optional<StaticMeshRenderComponent> mesh;
        if (continuingMesh)
        {
            if (!validTarget) { _cancelMeshLoad.store(true); }
            try
            {
                if (_meshPreparation.valid())
                {
                    if (_meshPreparation.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready) { return; }
                    auto prepared = _meshPreparation.get();
                    if (_cancelMeshLoad.load()) { return; }
                    _meshCommitter = std::make_unique<WorldLoader::MeshCommitter>(std::move(prepared));
                }
                if (!_cancelMeshLoad.load())
                {
                    auto renderer = BenchmarkEngine::GetLocator().GetModule<RenderModule>();
                    mesh = _meshCommitter->Tick(*renderer);
                    if (!mesh) { return; }
                }
            }
            catch (const DxException& error)
            {
                Logger::Error("Mesh upload failed with HRESULT {}", error.ErrorCode);
            }
            catch (const std::exception& error)
            {
                Logger::Error("Mesh creation failed: {}", error.what());
            }
            _meshCommitter.reset();
            _meshCreateFailed = !mesh && !_cancelMeshLoad.load();
            if (!mesh) { return; }
        }
        else if (kind == CreateKind::Mesh)
        {
            _meshCreateFailed = false;
            const auto projectDirectory = std::filesystem::current_path();
            const auto assetDirectory = projectDirectory / L"Assets";
            wchar_t filename[32768] = {};
            OPENFILENAMEW dialog = {};
            dialog.lStructSize = sizeof(dialog);
            dialog.hwndOwner = static_cast<HWND>(ImGui::GetMainViewport()->PlatformHandleRaw);
            dialog.lpstrFilter = L"Model files (*.obj, *.fbx, *.gltf, *.glb)\0*.obj;*.fbx;*.gltf;*.glb\0All files\0*.*\0";
            dialog.lpstrFile = filename;
            dialog.nMaxFile = ARRAYSIZE(filename);
            dialog.lpstrInitialDir = assetDirectory.c_str();
            dialog.lpstrTitle = L"Select a mesh asset";
            dialog.Flags = OFN_EXPLORER | OFN_FILEMUSTEXIST | OFN_NOCHANGEDIR;
            const bool picked = GetOpenFileNameW(&dialog) != FALSE;
            const auto dialogError = picked ? 0 : CommDlgExtendedError();
            std::filesystem::current_path(projectDirectory);
            if (!picked)
            {
                _meshCreateFailed = dialogError != 0;
                return;
            }

            _meshTarget = {CreateKind::Mesh, world, request.parent};
            _cancelMeshLoad.store(false);
            try
            {
                _meshPreparation = std::async(std::launch::async, [this, path = std::filesystem::path(filename)]
                {
                    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
                    return WorldLoader::PrepareStaticMesh(path, [this] { return _cancelMeshLoad.load(); });
                });
            }
            catch (const std::exception& error)
            {
                Logger::Error("Could not start mesh loading: {}", error.what());
                _meshCreateFailed = true;
            }
            return;
        }
        else if (kind != CreateKind::Spline)
        {
            auto renderer = BenchmarkEngine::GetLocator().GetModule<RenderModule>();
            renderer->Flush();
        }

        auto& ecs = world->GetECS();
        auto entity = ecs.CreateEntity();
        if (request.parent != InvalidEntity && !world->SetParent(entity.GetId(), request.parent))
        {
            ecs.DestroyEntity(entity.GetId());
            return;
        }

        const char* baseName = kind == CreateKind::Camera
            ? "Camera"
            : kind == CreateKind::Spline
            ? "Spline"
            : "Empty";

        entity.AddComponent<NameComponent>(mesh ? mesh->SourcePath.stem().u8string() :
            std::string(baseName) + " " + std::to_string(entity.GetId()));

        if (kind == CreateKind::Spline)
        {
            entity.AddComponent<SplineCurveComponent>(false, std::vector<SplinePoint>{
                { Vector3(-50.f, 0.f, 0.f), Vector3::Zero, Vector3::Zero },
                { Vector3(50.f, 0.f, 0.f), Vector3::Zero, Vector3::Zero }
            });
        }
        else
        {
            entity.AddComponent<TransformComponent>();

            if (kind == CreateKind::Camera)
            {
                entity.AddComponent<CameraComponent>();
            }
            else if (mesh)
            {
                entity.AddComponent<StaticMeshRenderComponent>(std::move(*mesh));
            }
        }

        _selectedWorld = world;
        _selectedEntity = entity.GetId();
        RecordEdit(*world, _selectedEntity, ecs.GetEntityVersion(_selectedEntity), SubtreeEdit{});
    }

    void HierarchyPanel::LoadIcons(RenderModule& renderer)
    {
        _cameraIcon = LoadEditorTexture(renderer, "Assets/Editor/Icons/camera.png");
        _splineIcon = LoadEditorTexture(renderer, "Assets/Editor/Icons/spline.png");
        _meshIcon = LoadEditorTexture(renderer, "Assets/Editor/Icons/mesh.png");
    }
}

//todo: create - copy duplicate cut paste rename - locate in assets panel - select all - delete - copy UUID copy PATH
