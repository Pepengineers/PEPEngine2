#pragma once
#include <chrono>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>

#include "App.Base/ECS/Components/StaticMeshRenderComponent.h"
#include "Engine.Core/Types/MeshTypes.h"
#include "Engine.Core/Types/TextureTypes.h"

struct PreparedScene;
struct AppConfig;
class RenderModule;
class SceneManagerModule;
class World;

using SceneLoadProgressCallback = std::function<void(float, const std::string&)>;
using SceneLoadCancellationCallback = std::function<bool()>;

struct PreparedStaticMesh
{
    std::filesystem::path SourcePath;
    std::unique_ptr<Engine::Core::Mesh> Mesh;
    std::unordered_map<std::filesystem::path, std::unique_ptr<Engine::Core::Texture>> Textures;
    std::unordered_map<std::wstring, std::unique_ptr<Engine::Core::Texture>> MergedDiffuseTextures;
};

class WorldLoader
{
public:
    static std::unique_ptr<PreparedScene> PrepareScene(const std::filesystem::path& scenePath,
                                                        SceneLoadProgressCallback progressCallback, 
                                                        SceneLoadCancellationCallback cancellationCallback = {});
    
    class Committer
    {
    public:
        static std::unique_ptr<Committer> Create(std::unique_ptr<PreparedScene> preparedScene, 
                                                    SceneManagerModule& sceneManagerModule, 
                                                    RenderModule& renderModule,
                                                    const AppConfig& config);
        ~Committer();
        
        Committer(Committer&&) noexcept;
        Committer& operator=(Committer&&) noexcept;
        
        Committer(const Committer&) = delete;
        Committer& operator=(const Committer&) = delete;
        
        bool Tick(std::chrono::milliseconds budget);
        
        bool IsComplete() const;
        bool HasFailed() const;
        float GetProgress() const;
        std::string GetStatus() const;
        std::string GetError() const;
        
    private:
        struct Impl;
        
        explicit Committer(std::unique_ptr<Impl> impl);
        
        std::unique_ptr<Impl> _impl;
    };
    
    static bool LoadFromFile(World& world, const std::filesystem::path& path);

    static PreparedStaticMesh PrepareStaticMesh(const std::filesystem::path& path,
        const SceneLoadCancellationCallback& cancelled = {});

    class MeshCommitter
    {
    public:
        explicit MeshCommitter(PreparedStaticMesh prepared);
        ~MeshCommitter();
        std::optional<StaticMeshRenderComponent> Tick(RenderModule& render);

    private:
        struct Impl;
        std::unique_ptr<Impl> _impl;
    };

    static bool SaveToFile(World& world, const std::filesystem::path& path);
};
