#include "Engine.UI/Editor/HierarchyPanel.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <iterator>
#include <string>
#include <string_view>
#include <unordered_set>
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
        const auto& io = ImGui::GetIO();
        const bool leftPressed = ImGui::IsMouseClicked(ImGuiMouseButton_Left);
        const bool leftReleased = ImGui::IsMouseReleased(ImGuiMouseButton_Left);
        const bool leftDragging = ImGui::IsMouseDragging(ImGuiMouseButton_Left);
        if (leftPressed || leftDragging)
        {
            _pressedRow = 0;
        }

        const auto clearRename = [&]
        {
            _renameWorld = 0;
            _entityToRename = InvalidEntity;
            _renameTargets.clear();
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
                if (World* world = FindWorld(sceneManager, _renameWorld))
                {
                    auto& ecs = world->GetECS();
                    HistoryBatch edits{_renameWorld};
                    for (const auto& [entity, version] : _renameTargets)
                    {
                        if (ecs.GetEntityVersion(entity) != version ||
                            (_renameTargets.size() == 1 && *_renameDraft == displayName(ecs, entity)))
                        {
                            continue;
                        }
                        RenameEdit edit{std::nullopt, *_renameDraft};
                        if (ecs.Has<NameComponent>(entity))
                        {
                            edit.before = ecs.Get<NameComponent>(entity).value;
                            if (edit.before == _renameDraft)
                            {
                                continue;
                            }
                        }
                        ecs.Add<NameComponent>(entity, *_renameDraft);
                        edits.entries.push_back({entity, version, std::move(edit)});
                    }
                    RecordEdits(std::move(edits));
                }
            }

            clearRename();
        };

        if (_clipboard)
        {
            const World* source = FindWorld(sceneManager, _clipboard->worldId);
            if (!source)
            {
                _clipboard.reset();
            }
            else if (auto* cut = std::get_if<std::vector<EntityRef>>(&_clipboard->contents))
            {
                cut->erase(std::remove_if(cut->begin(), cut->end(), [&](const EntityRef& ref)
                {
                    return source->GetECS().GetEntityVersion(ref.entity) != ref.version;
                }), cut->end());
                if (cut->empty())
                {
                    _clipboard.reset();
                }
            }
        }

        if (!FindWorld(sceneManager, _selectedWorld))
        {
            _selectedWorld = 0;
            _selection.clear();
            _selectionAnchor = InvalidEntity;
        }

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
        const auto drawCreateItems = [&](std::uint64_t worldId, const auto& getParents)
        {
            if (ImGui::MenuItem("Empty Object"))
            {
                _pendingCreate = {CreateKind::Empty, worldId, getParents()};
            }

            if (ImGui::MenuItem("Camera"))
            {
                _pendingCreate = {CreateKind::Camera, worldId, getParents()};
            }

            if (ImGui::MenuItem("Spline"))
            {
                _pendingCreate = {CreateKind::Spline, worldId, getParents()};
            }

            ImGui::Separator();
            if (ImGui::MenuItem("Mesh...", nullptr, false, !loadingMesh))
            {
                _pendingCreate = {CreateKind::Mesh, worldId, getParents()};
            }
        };

        ImGui::BeginDisabled(!hasWorlds);

        if (ImGui::Button("+"))
        {
            ImGui::OpenPopup("CreateObject");
        }

        if (ImGui::BeginPopup("CreateObject"))
        {
            drawCreateItems(0, [] { return std::vector<EntityRef>{{InvalidEntity, 0}}; });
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
        const auto matchesSearch = [&](const WorldECS& ecs, Entity entity)
        {
            const std::string name = displayName(ecs, entity);
            return ImStristr(name.c_str(), nullptr, search.data(), search.data() + search.size()) != nullptr;
        };

        if (!hasWorlds)
        {
            ImGui::TextDisabled("No world loaded");
        }

        const bool allowShortcuts = !searchActive && !_renameDraft && !ImGui::GetDragDropPayload();
        const bool selectAllShortcut = allowShortcuts && ImGui::Shortcut(ImGuiMod_Ctrl | ImGuiKey_A);
        const bool cutShortcut = allowShortcuts && ImGui::Shortcut(ImGuiMod_Ctrl | ImGuiKey_X);
        const bool copyShortcut = allowShortcuts && ImGui::Shortcut(ImGuiMod_Ctrl | ImGuiKey_C);
        const bool pasteShortcut = allowShortcuts && ImGui::Shortcut(ImGuiMod_Ctrl | ImGuiKey_V);
        const bool duplicateShortcut = allowShortcuts && ImGui::Shortcut(ImGuiMod_Ctrl | ImGuiKey_D);
        const bool renameShortcut = allowShortcuts && ImGui::Shortcut(ImGuiKey_F2);
        const bool deleteShortcut = allowShortcuts && ImGui::Shortcut(ImGuiKey_Delete);
        bool selectAllPending = selectAllShortcut;

        World* deleteWorld = nullptr;
        std::vector<EntityRef> deleteEntities;

        World* moveWorld = nullptr;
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
            const auto worldId = world->GetInstanceId();
            PruneSelection(*world);

            auto hierarchy = world->GetHierarchy();
            auto filtered = searching ? hierarchy : decltype(hierarchy){};
            const auto& children = searching ? filtered : hierarchy;
            const auto roots = children.find(InvalidEntity);
            if (searching)
            {
                const auto filter = [&](const auto& self, std::vector<Entity>& siblings) -> void
                {
                    const auto hidden = [&](Entity entity)
                    {
                        const auto childList = filtered.find(entity);
                        if (childList != filtered.end())
                        {
                            self(self, childList->second);
                            if (!childList->second.empty())
                            {
                                return false;
                            }
                        }

                        return !matchesSearch(ecs, entity);
                    };
                    siblings.erase(std::remove_if(siblings.begin(), siblings.end(), hidden), siblings.end());
                };
                if (const auto filteredRoots = filtered.find(InvalidEntity); filteredRoots != filtered.end())
                {
                    filter(filter, filteredRoots->second);
                }
                if (roots == children.end() || roots->second.empty())
                {
                    continue;
                }
                hasMatches = true;
            }

            const auto visitEntities = [](const auto& self, const auto& tree, Entity parent, const auto& visit) -> void
            {
                if (const auto it = tree.find(parent); it != tree.end())
                {
                    for (const Entity entity : it->second)
                    {
                        if (visit(entity))
                        {
                            self(self, tree, entity, visit);
                        }
                    }
                }
            };

            const auto isSelected = [&](Entity entity)
            {
                return _selectedWorld == worldId && _selection.count(entity) != 0;
            };

            const auto ref = [&](Entity entity) { return EntityRef{entity, ecs.GetEntityVersion(entity)}; };
            const auto selectAll = [&]
            {
                SelectOnly(*world, InvalidEntity);
                visitEntities(visitEntities, children, InvalidEntity, [&](Entity entity)
                {
                    if (!searching || matchesSearch(ecs, entity))
                    {
                        _selection.emplace(entity, ecs.GetEntityVersion(entity));
                        if (_selectionAnchor == InvalidEntity)
                        {
                            _selectionAnchor = entity;
                        }
                    }
                    return true;
                });
                selectAllPending = false;
            };
            if (selectAllPending && (_selectedWorld == worldId || !_selectedWorld))
            {
                finishRename();
                selectAll();
            }

            const auto selectedEntities = [&](bool subtreeRoots, bool deleting = false)
            {
                std::unordered_set<Entity> protectedEntities;
                if (deleting)
                {
                    for (Entity entity = world->ActiveCamera; entity != InvalidEntity; entity = world->GetParent(entity))
                    {
                        protectedEntities.insert(entity);
                    }
                }
                std::vector<EntityRef> entities;
                visitEntities(visitEntities, hierarchy, InvalidEntity, [&](Entity entity)
                {
                    if (!isSelected(entity) || protectedEntities.count(entity))
                    {
                        return true;
                    }
                    entities.push_back(ref(entity));
                    return !subtreeRoots;
                });
                return entities;
            };
            const auto targets = [&](Entity entity)
            {
                return isSelected(entity) ? selectedEntities(false) : std::vector<EntityRef>{ref(entity)};
            };

            const auto markCut = [&]
            {
                _clipboard = Clipboard{worldId, selectedEntities(true)};
            };

            const auto markCopy = [&]
            {
                std::vector<Entity> rootsToCopy;
                for (const auto& source : selectedEntities(true))
                {
                    rootsToCopy.push_back(source.entity);
                }
                _clipboard = Clipboard{worldId, world->CaptureSubtrees(rootsToCopy)};
            };

            const auto markDelete = [&]
            {
                deleteWorld = world;
                deleteEntities = selectedEntities(true, true);
            };

            const auto* cutSources = _clipboard && _clipboard->worldId == worldId
                ? std::get_if<std::vector<EntityRef>>(&_clipboard->contents) : nullptr;
            std::unordered_set<Entity> cutRows;
            if (cutSources)
            {
                for (const auto& source : *cutSources)
                {
                    cutRows.insert(source.entity);
                }
            }

            const auto canPaste = [&](Entity parent)
            {
                if (!_clipboard || _clipboard->worldId != worldId)
                {
                    return false;
                }
                if (const auto* copy = std::get_if<World::SubtreeSnapshot>(&_clipboard->contents))
                {
                    return world->CanPasteSubtree(*copy, parent);
                }
                const auto& sources = std::get<std::vector<EntityRef>>(_clipboard->contents);
                return std::all_of(sources.begin(), sources.end(), [&](const EntityRef& source)
                    {
                        return world->CanMoveEntity(source.entity, parent, Placement::Into);
                    }) &&
                    std::any_of(sources.begin(), sources.end(), [&](const EntityRef& source)
                    {
                        return world->CanSetParent(source.entity, parent);
                    });
            };

            const auto queuePaste = [&](Entity parent)
            {
                const bool pasteCut = std::holds_alternative<std::vector<EntityRef>>(_clipboard->contents);
                _pendingSubtreeEdit = SubtreeRequest{pasteCut ? SubtreeAction::Move : SubtreeAction::Paste,
                    worldId, pasteCut ? std::vector<EntityRef>{ref(parent)} : targets(parent)};
            };

            const auto queueDuplicate = [&]
            {
                _pendingSubtreeEdit = SubtreeRequest{SubtreeAction::Duplicate, worldId, selectedEntities(true)};
            };

            const auto markToRename = [&](Entity entity, bool afterClick = false)
            {
                _renameWorld = worldId;
                _entityToRename = entity;
                _renameTargets = targets(entity);
                _renameDraft.reset();
                _renameAfterClick = afterClick;
            };

            std::vector<Entity> visibleRows;
            Entity rangeTarget = InvalidEntity;
            const auto handleRow = [&](Entity entity)
            {
                const auto hoverFlags = _renameDraft ? ImGuiHoveredFlags_AllowWhenBlockedByActiveItem : ImGuiHoveredFlags_None;
                const bool hovered = ImGui::IsItemHovered(hoverFlags);
                const auto row = ImGui::GetItemID();
                if (hovered && ImGui::IsItemClicked(ImGuiMouseButton_Left))
                {
                    _pressedRow = row;
                    if (isSelected(entity) && _selection.size() == 1 && !_renameWorld &&
                        !io.KeyCtrl && !io.KeyShift &&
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

                const bool rightClicked = hovered && ImGui::IsItemClicked(ImGuiMouseButton_Right);
                if ((leftClicked || rightClicked) && _renameDraft &&
                    (_renameWorld != worldId || _entityToRename != entity))
                {
                    finishRename();
                }
                if (leftClicked || (rightClicked && !isSelected(entity)))
                {
                    if (leftClicked && entity != InvalidEntity && _selectedWorld == worldId && io.KeyShift)
                    {
                        rangeTarget = entity;
                    }
                    else if (leftClicked && entity != InvalidEntity && _selectedWorld == worldId && io.KeyCtrl)
                    {
                        if (_selection.erase(entity) == 0)
                        {
                            _selection.emplace(entity, ecs.GetEntityVersion(entity));
                        }
                        _selectionAnchor = entity;
                    }
                    else
                    {
                        SelectOnly(*world, entity);
                    }
                }

                if (ImGui::BeginPopupContextItem())
                {
                    if (ImGui::BeginMenu("Create"))
                    {
                        drawCreateItems(worldId, [&] { return targets(entity); });
                        ImGui::EndMenu();
                    }
                    
                    ImGui::Separator();

                    if (entity != InvalidEntity && ImGui::MenuItem("Cut", "Ctrl+X"))
                    {
                        markCut();
                    }
                    if (entity != InvalidEntity && ImGui::MenuItem("Copy", "Ctrl+C"))
                    {
                        markCopy();
                    }

                    const char* label = entity == InvalidEntity ? "Paste at Root" : "Paste as Child";

                    if (ImGui::MenuItem(label, "Ctrl+V", false, canPaste(entity)))
                    {
                        queuePaste(entity);
                    }
                    if (entity != InvalidEntity && ImGui::MenuItem("Duplicate", "Ctrl+D"))
                    {
                        queueDuplicate();
                    }

                    if (entity != InvalidEntity && ImGui::MenuItem("Rename", "F2"))
                    {
                        markToRename(entity);
                    }

                    ImGui::Separator();

                    if (entity != InvalidEntity && ImGui::MenuItem("Delete", "Del"))
                    {
                        markDelete();
                    }

                    ImGui::EndPopup();
                    if (_pendingCreate.worldId == worldId)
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
                if (payload && payload->IsDataType(dragType) && payload->DataSize == sizeof(worldId))
                {
                    std::uint64_t sourceWorldId;
                    std::memcpy(&sourceWorldId, payload->Data, sizeof(sourceWorldId));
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

                    if (sourceWorldId == worldId &&
                        std::all_of(_draggedEntities.begin(), _draggedEntities.end(), [&](const EntityRef& source)
                        {
                            return ecs.GetEntityVersion(source.entity) == source.version &&
                                world->CanMoveEntity(source.entity, target, placement);
                        }))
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
                                moveWorld = world;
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

            ImGui::PushID(static_cast<int>(i));

            const auto drawEntity = [&](const auto& self, Entity entity) -> void
            {
                const auto childList = children.find(entity);
                const bool hasChildren = childList != children.end() && !childList->second.empty();

                const std::string name = displayName(ecs, entity);

                visibleRows.push_back(entity);
                const bool selected = isSelected(entity);
                if (renameShortcut && selected && !_renameWorld)
                {
                    markToRename(entity);
                }

                const bool toRename = _renameWorld == worldId && _entityToRename == entity && !_renameAfterClick;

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

                const bool isCut = cutRows.count(entity) != 0;
                if (isCut)
                {
                    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
                }

                if (selected)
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
                    if (!ImGui::GetDragDropPayload())
                    {
                        _draggedEntities = selected ? selectedEntities(true) : std::vector<EntityRef>{ref(entity)};
                    }
                    ImGui::SetDragDropPayload(dragType, &worldId, sizeof(worldId));
                    if (_draggedEntities.size() > 1)
                    {
                        ImGui::Text("%zu entities", _draggedEntities.size());
                    }
                    else if (icon != ImTextureID_Invalid)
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

                renameRowDrawn |= _renameWorld == worldId && _entityToRename == entity;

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
            if (_selectedWorld == worldId && _selection.empty())
            {
                worldFlags |= ImGuiTreeNodeFlags_Selected;
            }

            const std::string worldName = world->GetPath().stem().u8string();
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

            if (rangeTarget != InvalidEntity)
            {
                auto start = std::find(visibleRows.begin(), visibleRows.end(), _selectionAnchor);
                auto end = std::find(visibleRows.begin(), visibleRows.end(), rangeTarget);
                if (start == visibleRows.end())
                {
                    _selectionAnchor = rangeTarget;
                    start = end;
                }
                if (start > end)
                {
                    std::swap(start, end);
                }
                for (auto it = start; it != std::next(end); ++it)
                {
                    _selection.emplace(*it, ecs.GetEntityVersion(*it));
                }
            }

            if (_selectedWorld == worldId)
            {
                if (cutShortcut && !_selection.empty())
                {
                    markCut();
                }
                if (copyShortcut && !_selection.empty())
                {
                    markCopy();
                }
                if (pasteShortcut)
                {
                    Entity target = _selectionAnchor;
                    if (!isSelected(target))
                    {
                        target = _selection.empty() ? InvalidEntity : selectedEntities(false).front().entity;
                    }
                    if (canPaste(target))
                    {
                        queuePaste(target);
                    }
                }
                if (duplicateShortcut && !_selection.empty())
                {
                    queueDuplicate();
                }
                if (deleteShortcut && !_selection.empty())
                {
                    markDelete();
                }
            }
        }

        if (selectAllPending)
        {
            _selection.clear();
            _selectionAnchor = InvalidEntity;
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

        if (moveWorld)
        {
            HistoryBatch edits{moveWorld->GetInstanceId()};
            const auto move = [&](const EntityRef& source)
            {
                const auto before = moveWorld->GetHierarchyPosition(source.entity);
                if (moveWorld->MoveEntity(source.entity, moveTarget, movePlacement))
                {
                    AppendMove(edits, *moveWorld, source.entity, before);
                }
            };
            if (movePlacement == Placement::After)
            {
                std::for_each(_draggedEntities.rbegin(), _draggedEntities.rend(), move);
            }
            else
            {
                std::for_each(_draggedEntities.begin(), _draggedEntities.end(), move);
            }
            RecordEdits(std::move(edits));
        }

        if (_pendingSubtreeEdit && _pendingSubtreeEdit->action == SubtreeAction::Move)
        {
            ApplyPendingSubtreeEdit(sceneManager);
        }

        if (deleteWorld)
        {
            HistoryBatch edits{deleteWorld->GetInstanceId()};
            for (const auto& [entity, version] : deleteEntities)
            {
                if (auto removed = deleteWorld->RemoveSubtree(entity))
                {
                    edits.entries.push_back({entity, version, SubtreeEdit{std::move(removed)}});
                }
            }
            RecordEdits(std::move(edits));
            PruneSelection(*deleteWorld);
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

    void HierarchyPanel::SelectOnly(const World& world, Entity entity)
    {
        _selectedWorld = world.GetInstanceId();
        _selectionAnchor = entity;
        _selection.clear();
        if (entity != InvalidEntity)
        {
            _selection.emplace(entity, world.GetECS().GetEntityVersion(entity));
        }
    }

    void HierarchyPanel::PruneSelection(const World& world)
    {
        if (_selectedWorld == world.GetInstanceId())
        {
            for (auto it = _selection.begin(); it != _selection.end();)
            {
                if (world.GetECS().GetEntityVersion(it->first) == it->second)
                {
                    ++it;
                }
                else
                {
                    if (it->first == _selectionAnchor)
                    {
                        _selectionAnchor = InvalidEntity;
                    }
                    it = _selection.erase(it);
                }
            }
        }
    }

    void HierarchyPanel::RecordEdits(HistoryBatch batch)
    {
        if (batch.entries.empty())
        {
            return;
        }
        constexpr size_t historyLimit = 100;
        _history.erase(_history.begin() + _historyCursor, _history.end());
        _history.push_back(std::move(batch));
        if (_history.size() > historyLimit)
        {
            _history.erase(_history.begin());
        }
        _historyCursor = _history.size();
    }

    void HierarchyPanel::AppendMove(HistoryBatch& batch, World& world, Entity entity, World::HierarchyPosition before)
    {
        const auto after = world.GetHierarchyPosition(entity);
        if (before.Parent != after.Parent || before.Index != after.Index)
        {
            const auto& ecs = world.GetECS();
            batch.entries.push_back({entity, ecs.GetEntityVersion(entity), MoveEdit{
                before, after, ecs.GetEntityVersion(before.Parent), ecs.GetEntityVersion(after.Parent)}});
        }
    }

    bool HierarchyPanel::ReplayEdit(World& world, HistoryEntry& entry, bool undo)
    {
        auto& ecs = world.GetECS();
        const Entity entity = entry.entity;
        if (auto* subtree = std::get_if<SubtreeEdit>(&entry.edit); subtree && subtree->removed)
        {
            if (world.RestoreSubtree(*subtree->removed) == InvalidEntity)
            {
                return false;
            }
            subtree->removed.reset();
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
        subtree.removed = world.RemoveSubtree(entity);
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
            auto& batch = _history[index];
            World* world = FindWorld(sceneManager, batch.worldId);
            if (!world)
            {
                _history.erase(_history.begin() + index);
                _historyCursor = index;
                continue;
            }

            const auto entryAt = [&](size_t offset) -> HistoryEntry&
            {
                return batch.entries[undo ? batch.entries.size() - 1 - offset : offset];
            };
            const auto isRestore = [](const HistoryEntry& entry)
            {
                const auto* subtree = std::get_if<SubtreeEdit>(&entry.edit);
                return subtree && subtree->removed.has_value();
            };
            std::vector<Entity> restored;
            restored.reserve(batch.entries.size());
            size_t applied = 0;
            try
            {
                if (std::any_of(batch.entries.begin(), batch.entries.end(), isRestore))
                {
                    FlushBeforeCreatingEntities();
                }
                for (; applied < batch.entries.size(); ++applied)
                {
                    auto& entry = entryAt(applied);
                    const bool restores = isRestore(entry);
                    if (!ReplayEdit(*world, entry, undo))
                    {
                        Logger::Error("Could not {} hierarchy edit because its entities changed", undo ? "undo" : "redo");
                        break;
                    }
                    if (restores)
                    {
                        restored.push_back(entry.entity);
                    }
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
            if (applied == batch.entries.size())
            {
                _historyCursor = undo ? index : index + 1;
                if (!restored.empty())
                {
                    SelectOnly(*world, restored.front());
                    for (const Entity entity : restored)
                    {
                        _selection.emplace(entity, world->GetECS().GetEntityVersion(entity));
                    }
                }
            }
            else if (applied > 0)
            {
                try
                {
                    FlushBeforeCreatingEntities();
                    while (applied > 0)
                    {
                        if (!ReplayEdit(*world, entryAt(--applied), !undo))
                        {
                            Logger::Error("Could not roll back hierarchy history replay");
                            break;
                        }
                    }
                }
                catch (...)
                {
                    Logger::Error("Could not roll back hierarchy history replay");
                }
            }
            PruneSelection(*world);
            return;
        }
    }

    void HierarchyPanel::ApplyPendingSubtreeEdit(SceneManagerModule* sceneManager)
    {
        auto request = std::exchange(_pendingSubtreeEdit, std::nullopt);
        if (!request || request->targets.empty())
        {
            return;
        }

        const bool duplicate = request->action == SubtreeAction::Duplicate;
        if (!duplicate && (!_clipboard || _clipboard->worldId != request->worldId))
        {
            return;
        }

        auto* world = FindWorld(sceneManager, request->worldId);
        if (!world)
        {
            return;
        }

        const auto& ecs = world->GetECS();
        if (std::any_of(request->targets.begin(), request->targets.end(), [&](const EntityRef& target)
        {
            return ecs.GetEntityVersion(target.entity) != target.version;
        }))
        {
            return;
        }

        HistoryBatch edits{request->worldId};
        if (request->action == SubtreeAction::Move)
        {
            const auto* cut = std::get_if<std::vector<EntityRef>>(&_clipboard->contents);
            const Entity parent = request->targets.front().entity;
            if (!cut || cut->empty() || std::any_of(cut->begin(), cut->end(), [&](const EntityRef& source)
            {
                return ecs.GetEntityVersion(source.entity) != source.version ||
                    !world->CanMoveEntity(source.entity, parent, World::HierarchyPlacement::Into);
            }))
            {
                return;
            }

            SelectOnly(*world, cut->front().entity);
            for (const auto& source : *cut)
            {
                const auto before = world->GetHierarchyPosition(source.entity);
                if (world->MoveEntity(source.entity, parent, World::HierarchyPlacement::Into))
                {
                    AppendMove(edits, *world, source.entity, before);
                }
                _selection.emplace(source.entity, source.version);
            }
            RecordEdits(std::move(edits));
            _clipboard.reset();
            return;
        }

        const auto* copy = duplicate ? nullptr : std::get_if<World::SubtreeSnapshot>(&_clipboard->contents);
        if (!duplicate && !copy)
        {
            return;
        }

        const auto recordCreated = [&](const std::vector<Entity>& roots)
        {
            for (const Entity entity : roots)
            {
                edits.entries.push_back({entity, ecs.GetEntityVersion(entity), SubtreeEdit{}});
            }
        };
        try
        {
            FlushBeforeCreatingEntities();
            if (duplicate)
            {
                std::vector<Entity> roots;
                roots.reserve(request->targets.size());
                for (const auto& target : request->targets)
                {
                    roots.push_back(target.entity);
                }
                edits.entries.reserve(roots.size());
                recordCreated(world->DuplicateSubtrees(roots));
            }
            else
            {
                for (const auto& parent : request->targets)
                {
                    recordCreated(world->PasteSubtrees(*copy, parent.entity));
                }
            }
        }
        catch (const DxException& error)
        {
            Logger::Error("{} hierarchy objects failed with HRESULT {}", duplicate ? "Duplicating" : "Pasting", error.ErrorCode);
        }
        catch (const std::exception& error)
        {
            Logger::Error("{} hierarchy objects failed: {}", duplicate ? "Duplicating" : "Pasting", error.what());
        }
        if (!edits.entries.empty())
        {
            SelectOnly(*world, edits.entries.front().entity);
            for (const auto& entry : edits.entries)
            {
                _selection.emplace(entry.entity, entry.version);
            }
            RecordEdits(std::move(edits));
        }
    }

    void HierarchyPanel::ApplyPendingCreate(SceneManagerModule* sceneManager)
    {
        const bool continuingMesh = _pendingCreate.kind == CreateKind::None && (_meshPreparation.valid() || _meshCommitter);
        auto request = continuingMesh ? _meshTarget : std::exchange(_pendingCreate, {});
        const CreateKind kind = request.kind;

        if (kind == CreateKind::None)
        {
            return;
        }

        World* world = request.worldId
            ? FindWorld(sceneManager, request.worldId)
            : (sceneManager && sceneManager->GetWorldCount() ? sceneManager->GetWorld(0) : nullptr);
        if (world)
        {
            const auto& ecs = world->GetECS();
            auto& parents = request.parents;
            parents.erase(std::remove_if(parents.begin(), parents.end(), [&](const EntityRef& parent)
            {
                return ecs.GetEntityVersion(parent.entity) != parent.version;
            }), parents.end());
        }
        const bool validTarget = world && !request.parents.empty();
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

            _meshTarget = {CreateKind::Mesh, world->GetInstanceId(), std::move(request.parents)};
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
            FlushBeforeCreatingEntities();
        }

        const char* baseName = kind == CreateKind::Camera
            ? "Camera"
            : kind == CreateKind::Spline
            ? "Spline"
            : "Empty";

        auto& ecs = world->GetECS();
        HistoryBatch edits{world->GetInstanceId()};
        edits.entries.reserve(request.parents.size());
        for (const auto& parent : request.parents)
        {
            auto entity = ecs.CreateEntity();
            const Entity id = entity.GetId();
            if (parent.entity != InvalidEntity && !world->SetParent(id, parent.entity))
            {
                ecs.DestroyEntity(id);
                continue;
            }

            try
            {
                entity.AddComponent<NameComponent>(mesh ? mesh->SourcePath.stem().u8string() :
                    std::string(baseName) + " " + std::to_string(id));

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
                        entity.AddComponent<StaticMeshRenderComponent>(*mesh);
                    }
                }
            }
            catch (...)
            {
                ecs.DestroyEntity(id);
                Logger::Error("Creating a hierarchy entity failed");
                _meshCreateFailed = kind == CreateKind::Mesh;
                break;
            }
            edits.entries.push_back({id, ecs.GetEntityVersion(id), SubtreeEdit{}});
        }

        if (!edits.entries.empty())
        {
            SelectOnly(*world, edits.entries.front().entity);
            for (const auto& entry : edits.entries)
            {
                _selection.emplace(entry.entity, entry.version);
            }
            RecordEdits(std::move(edits));
        }
    }

    void HierarchyPanel::LoadIcons(RenderModule& renderer)
    {
        _cameraIcon = LoadEditorTexture(renderer, "Assets/Editor/Icons/camera.png");
        _splineIcon = LoadEditorTexture(renderer, "Assets/Editor/Icons/spline.png");
        _meshIcon = LoadEditorTexture(renderer, "Assets/Editor/Icons/mesh.png");
    }
}

//todo: duplicate - locate in assets panel - copy UUID copy PATH
