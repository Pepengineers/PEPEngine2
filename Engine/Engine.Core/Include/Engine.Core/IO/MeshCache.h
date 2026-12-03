#pragma once
#include "Engine.Core/Types/MeshTypes.h"
#include <functional>
#include <memory>

namespace Engine::Core
{
    // Increment when the stored fields or their interpretation change.
    inline constexpr unsigned MeshCacheVersion = 1;
    struct MeshLoadFootprint
    {
        uint64_t VertexBytes = 0, IndexBytes = 0;
        std::vector<MeshMaterial> Materials;
    };
    bool DescribeMeshCache(const std::filesystem::path&, MeshLoadFootprint&, const std::function<bool()>& keepLoading);
    std::unique_ptr<Mesh> LoadMeshCache(const std::filesystem::path& path, const std::function<bool()>& keepLoading = {});
    bool SaveMeshCache(const std::filesystem::path& path, const Mesh& mesh, const std::function<bool()>& keepLoading = {});
}
