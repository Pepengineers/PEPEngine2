#pragma once
#include <cstdint>
#include <directx-headers/directx/d3d12.h>
#include <filesystem>
#include <functional>
#include <optional>
#include <vector>
#include <string>
namespace Engine::Core { class Mesh; }
class GDX12Material;
class RenderModule;

class World;

class WorldLoader
{
public:

    static std::vector<GDX12Material*> BuildMaterialSlots(RenderModule& render,
        const Engine::Core::Mesh& mesh, const std::string& resourceName);

    struct ObjAssetFootprint
    {
        std::uint64_t VertexBytes = 0;
        std::uint64_t IndexBytes = 0;
        std::vector<D3D12_RESOURCE_DESC> Textures;
    };

    static std::optional<ObjAssetFootprint> PrepareObjSceneFootprint(const std::filesystem::path& directory, bool importMeshes);

    using ObjSceneReplay = std::function<void(World&)>;
    static bool LoadFromFile(World& world, const std::filesystem::path& path, ObjSceneReplay* replay = nullptr);

    static bool SaveToFile(World& world, const std::filesystem::path& path);
};
