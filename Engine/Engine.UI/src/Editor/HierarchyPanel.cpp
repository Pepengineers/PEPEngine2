#include "Engine.UI/Editor/HierarchyPanel.h"

#include <cmath>
#include <string>

#include "App.Base/Modules/RenderModule.h"
#include "App.Base/Modules/SceneManagerModule.h"
#include "Engine.Core/BenchmarkEngine.h"
#include "Engine.UI/EditorUI.h"
#include "imgui/imgui.h"
#include "imgui/misc/imgui_stdlib.h"

namespace Engine::UI
{
    void HierarchyPanel::Draw(SceneManagerModule* sceneManager)
    {
        const auto clearRename = [&]
        {
            _worldToRename = nullptr;
            _entityToRename = InvalidEntity;
            _renameDraft.reset();
            _renameAfterClick = false;
        };

        const auto displayName = [](const WorldECS& ecs, Entity entity) -> std::string
        {
            return ecs.Has<NameComponent>(entity) ? ecs.Get<NameComponent>(entity).value : "Entity" + std::to_string(entity);
        };

        const auto finishRename = [&]
        {
            //validate against empty strings and things like "     "
            if (_renameDraft && _renameDraft->find_first_not_of(" \t\n\r\f\v") != std::string::npos)
            {
                for (size_t i = 0; sceneManager && i < sceneManager->GetWorldCount(); i++)
                {
                    World* world = sceneManager->GetWorld();
                    if (world != _worldToRename)
                    {
                        continue;
                    }

                    auto& ecs = world->GetECS();
                    if (ecs.IsAlive(_entityToRename) && *_renameDraft != displayName(ecs, _entityToRename))
                    {
                        ecs.Add<NameComponent>(_entityToRename, *_renameDraft);
                    }
                    break;
                }
            }

            clearRename();
        };

        if (!ImGui::Begin("Hierarchy"))
        {
            ImGui::End();
            return;
        }

        ImGui::BeginDisabled(!sceneManager || sceneManager->GetWorldCount() == 0);

        if (ImGui::Button("+"))
        {
            ImGui::OpenPopup("CreateObject");
        }

        if (ImGui::BeginPopup("CreateObject"))
        {
            if (ImGui::MenuItem("Empty Object"))
            {
                _pendingCreate = CreateKind::Empty;
            }

            if (ImGui::MenuItem("Camera"))
            {
                _pendingCreate = CreateKind::Camera;
            }

            if (ImGui::MenuItem("Spline"))
            {
                _pendingCreate = CreateKind::Spline;
            }

            ImGui::Separator();
            ImGui::MenuItem("Mesh (asset required)", nullptr, false, false);

            ImGui::EndPopup();
        }

        ImGui::EndDisabled();
        ImGui::Separator();

        if (!sceneManager || sceneManager->GetWorldCount() == 0)
        {
            _selectedWorld = nullptr;
            _selectedEntity = InvalidEntity;
            ImGui::TextDisabled("No world loaded");
        }

        const bool cutShortcut = ImGui::Shortcut(ImGuiMod_Ctrl | ImGuiKey_X);
        const bool pasteShortcut = ImGui::Shortcut(ImGuiMod_Ctrl | ImGuiKey_V);
        const bool renameShortcut = ImGui::Shortcut(ImGuiKey_F2);
        const bool deleteShortcut = ImGui::Shortcut(ImGuiKey_Delete);

        World* pasteWorld = nullptr;
        Entity pasteParent = InvalidEntity;
        bool cutSourceAlive = false;

        World* deleteWorld = nullptr;
        Entity deleteEntity = InvalidEntity;

        if (_renameAfterClick)
        {
            if (ImGui::IsMouseClicked(ImGuiMouseButton_Right) || ImGui::IsMouseClicked(ImGuiMouseButton_Left))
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

        for (size_t i = 0; sceneManager && i < sceneManager->GetWorldCount(); ++i)
        {
            World* world = sceneManager->GetWorld(i);
            auto& ecs = world->GetECS();

            if (_selectedWorld == world && _selectedEntity != InvalidEntity && !ecs.IsAlive(_selectedEntity))
            {
                _selectedWorld = nullptr;
                _selectedEntity = InvalidEntity;
            }

            const auto markCut = [&](Entity entity)
            {
                _cutWorld = world;
                _cutEntity = entity;
            };

            const auto markDelete = [&](Entity entity)
            {
                deleteWorld = world;
                deleteEntity = entity;
            };

            const auto canPaste = [&](Entity parent)
            {
                return _cutWorld == world && world->CanSetParent(_cutEntity, parent);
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
                const bool leftClicked = hovered && ImGui::IsItemClicked(ImGuiMouseButton_Left);
                if (leftClicked && entity != InvalidEntity && !_worldToRename && _selectedWorld == world && _selectedEntity == entity && ImGui::GetMouseClickedCount(ImGuiMouseButton_Left) == 1 && !ImGui::IsItemToggledOpen())
                {
                    markToRename(entity, true);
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
                    if (entity != InvalidEntity && ImGui::MenuItem("Cut", "Ctrl+X"))
                    {
                        markCut(entity);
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
                }
            };

            std::unordered_map<Entity, std::vector<Entity>> children;
            ecs.ForEachEntity([&](Entity entity)
            {
                children[world->GetParent(entity)].push_back(entity);
            });

            ImGui::PushID(static_cast<int>(i));

            const auto drawEntity = [&](const auto& self, Entity entity) -> void
            {
                const auto childList = children.find(entity);
                const bool hasChildren = childList != children.end();

                std::string name = ecs.Has<NameComponent>(entity) ? ecs.Get<NameComponent>(entity).value : "Entity " + std::to_string(entity);

                const bool selected = _selectedWorld == world && _selectedEntity == entity;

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

                const bool isCut = _cutWorld == world && _cutEntity == entity;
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

                ImGui::PopID();
            };

            ImGuiTreeNodeFlags worldFlags = ImGuiTreeNodeFlags_DefaultOpen | ImGuiTreeNodeFlags_OpenOnArrow | ImGuiTreeNodeFlags_SpanAvailWidth;
            if (_selectedWorld == world && _selectedEntity == InvalidEntity)
            {
                worldFlags |= ImGuiTreeNodeFlags_Selected;
            }

            const std::string worldName = world->GetPath().stem().string();
            const bool worldOpen = ImGui::TreeNodeEx("World", worldFlags, "%s", worldName.c_str());

            handleRow(InvalidEntity);

            if (worldOpen)
            {
                const auto roots = children.find(InvalidEntity);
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

            if (_selectedWorld == world)
            {
                if (cutShortcut && ecs.IsAlive(_selectedEntity))
                {
                    markCut(_selectedEntity);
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

            cutSourceAlive |= _cutWorld == world && ecs.IsAlive(_cutEntity);
        }

        if (!renameRowDrawn)
        {
            finishRename();
        }

        if (pasteWorld && pasteWorld == _cutWorld && pasteWorld->SetParent(_cutEntity, pasteParent))
        {
            _selectedWorld = pasteWorld;
            _selectedEntity = _cutEntity;
            cutSourceAlive = false;
        }

        if (!cutSourceAlive)
        {
            _cutWorld = nullptr;
            _cutEntity = InvalidEntity;
        }

        if (deleteWorld && deleteWorld == _selectedWorld)
        {
            //todo: switch to the other camera later instead of blocking deletion
            auto& ecs = _selectedWorld->GetECS();
            auto deleteEntityChildren = deleteWorld->GetSubtree(deleteEntity);

            //we cannot delete something that has active camera in a subtree
            auto activeCameraIt = std::find(deleteEntityChildren.begin(), deleteEntityChildren.end(), deleteWorld->ActiveCamera);
            if (activeCameraIt == deleteEntityChildren.end())
            {
                for (Entity child : deleteEntityChildren)
                {
                    ecs.DestroyEntity(child);
                };

                if (_cutWorld == deleteWorld && std::find(deleteEntityChildren.begin(), deleteEntityChildren.end(), _cutEntity) != deleteEntityChildren.end())
                {
                    _cutWorld = nullptr;
                    _cutEntity = InvalidEntity;
                }

                if (_selectedWorld == deleteWorld && std::find(deleteEntityChildren.begin(), deleteEntityChildren.end(), _selectedEntity) != deleteEntityChildren.end())
                {
                    _selectedWorld = nullptr;
                    _selectedEntity = InvalidEntity;
                }

                if (_worldToRename == deleteWorld && std::find(deleteEntityChildren.begin(), deleteEntityChildren.end(), _entityToRename) != deleteEntityChildren.end())
                {
                    _entityToRename = InvalidEntity;
                    _worldToRename = nullptr;
                }
            }
        }

        ImGui::End();
    }

    void HierarchyPanel::ApplyPendingCreate(SceneManagerModule* sceneManager)
    {
        const CreateKind kind = _pendingCreate;
        _pendingCreate = CreateKind::None;

        if (kind == CreateKind::None)
        {
            return;
        }

        World* world = sceneManager ? sceneManager->GetWorld() : nullptr;
        if (!world)
        {
            return;
        }

        if (kind != CreateKind::Spline)
        {
            auto renderer = BenchmarkEngine::GetLocator().GetModule<RenderModule>();
            renderer->GetPrimaryDevice()->GetCommandQueue()->Flush();
        }

        auto& ecs = world->GetECS();
        auto entity = ecs.CreateEntity();

        const char* baseName = kind == CreateKind::Camera
            ? "Camera"
            : kind == CreateKind::Spline
            ? "Spline"
            : "Empty";

        entity.AddComponent<NameComponent>(std::string(baseName) + " " + std::to_string(entity.GetId()));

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

            //reuploading existing contents because resizing replaces gpu buffers
            for (size_t i = 0; i < sceneManager->GetWorldCount(); ++i)
            {
                auto& worldEcs = sceneManager->GetWorld(i)->GetECS();

                worldEcs.ForEach<TransformComponent>([](Entity, TransformComponent& transform)
                {
                    transform.DirtyFlag = true;
                });

                worldEcs.ForEach<CameraComponent>([](Entity, CameraComponent& camera)
                {
                    camera.DirtyFlag = true;
                });
            }
        }

        _selectedWorld = world;
        _selectedEntity = entity.GetId();
    }

    void HierarchyPanel::LoadIcons(RenderModule& renderer)
    {
        _cameraIcon = LoadEditorTexture(renderer, "Assets/Editor/Icons/camera.png");
        _splineIcon = LoadEditorTexture(renderer, "Assets/Editor/Icons/spline.png");
        _meshIcon = LoadEditorTexture(renderer, "Assets/Editor/Icons/mesh.png");
    }
}

//todo: create - copy duplicate cut paste rename - locate in assets panel - select all - delete - copy UUID copy PATH