#pragma once

#include "Engine.RendererDX12/GDX12DeviceFactory.h"
#include "Common/GameTimer.h"
#include "Common/ConsoleVariables.h"
#include "Common/Module.h"

#include "Engine.RendererDX12/RenderPasses/GDX12RenderPass.h"
#include "Engine.Core/ECS/Entity.h"
#include "Engine.Core/ECS/Event.h"
#include "Engine.RendererDX12/GDX12Skinning.h"
#include "Engine.RendererDX12/GDX12Reconstruction.h"
#include "Engine.RendererDX12/GDX12ResourceAccess.h"
#include "App.Base/Rendering/IRenderPipeline.h"
#include "App.Base/Systems/ShadowVisibilitySystem.h"
#include <map>

class SceneManagerModule;
class World;
class GDX12SwapChain;
class GDX12Device;
class GDX12CommandQueue;
class GDX12CommandList;
class GDX12GPUTimer;
struct GDX12GPUTimingTotals;
struct GDX12FrameGenerationStatus;

struct TransformComponent;
struct CameraComponent;
struct StaticMeshRenderComponent;
class SkeletalMeshRenderComponent;
namespace Engine::Core { class SceneAsset; }

class Window;

using namespace Engine::Core;

struct TransformCompGPUData
{
    UINT CBufferIndex = -1;
    UINT NumFramesDirty = -1;
    Matrix World = Identity4x4();
    Matrix PrevWorld = Identity4x4();
    bool HasPreviousWorld = false;
};

class RenderModule final : public Module
{
public:
    RenderModule(Window* window, GameTimer* timer, std::unique_ptr<IRenderPipeline> pipeline,
                 std::vector<DeviceDesc> adapters, bool startInSettings = false);
    ~RenderModule() override;

    void Initialize() override;
    void Uninitialize() override;

    void OnResize();
    void BeginSceneRendering();
    void BeginSettingsRendering();
    bool PresentSettings();
    void BeginFrame();
    void SetFrameGenerationSuspended(bool);
    const GDX12ReconstructionStatus& GetReconstructionStatus() const;
    const GDX12FrameGenerationStatus& GetFrameGenerationStatus() const;
    bool UsesSkinningPoseRatePreset() const;
    GDX12Device* GetPrimaryDevice() const { return _primaryDevice.get(); }
    std::uint64_t GetFrameSubmissionId() const { return _frameSubmission; }

    bool OwnsMaterial(const GDX12Material* material) const;
    GDX12Material* GetMaterialByName(const std::string& name);

    //returns a pointer to a fully initialized structure that you can specify in components
    GDX12Material* CreateMaterial(const std::string& name);

    static AutoConsoleVariable<UINT> MaterialMaxDimension;
    GPUTexture* LoadMaterialTexture(const std::string& name, const std::filesystem::path& path, ETextureType type);
    GPUTexture* GetTextureByName(const std::string& name);
    //returns a pointer to a fully initialized structure that you can specify in materials
    GPUTexture* CreateTexture(const std::string& name, const Texture* texture, ETextureType type, UINT maxDimension = 0);
    GPUTexture* CreateMaterialTexture(const std::string& name, const Texture* texture, ETextureType type, UINT limit, bool& updated);
    using TextureSource = std::function<const Texture*(std::unique_ptr<Texture>&)>;
    void SetTextureReplicaSource(const std::string& name, ETextureType, TextureSource, UINT maxDimension = 0);
    void WaitForUploads();
    std::string PrepareSceneReplica(GDX12Device& owner, uint64_t techniqueReserveBytes);
    bool HasSceneReplica(const GDX12Device& owner) const;
    std::pair<uint64_t, uint64_t> SceneGeometrySizes() const;
    uint64_t SceneGeometryAllocatedBytes() const;
    uint64_t ImportedMaterialBytes(UINT mipLimit) const;
    uint64_t ImportedMaterialRevision() const { return _importedMaterialRevision; }
    void DrainFrameWork();
    void ResetWorldHistory();
    std::pair<size_t, size_t> GetWorldProbeReadiness() const { return _pipeline->GetWorldProbeReadiness(); }
    const GDX12ShadowQuality& GetShadowQuality() const { return _primaryResources.ShadowQuality; }
    D3D12MA::Statistics GetMemoryStatistics() const;
    // Reading these diagnostics enables sampling from the next frame. The GPU interval is on DIRECT.
    double GetPrimaryGPUTimeMS();
    GDX12GPUTimingTotals GetPrimaryGPUTimingTotals();
    double GetSkeletalPreparationTimeMS() const
    {
        _measureSkeletalPreparation = true;
        return _skeletalPreparationTimeMS;
    }
    double GetGPUFrameTimeMS() const; // Same DIRECT interval as GetPrimaryGPUTimeMS.
    void WriteRenderGraph(std::ostream& output) const;
    void BeginTextureUploadBatch(std::uint64_t budgetBytes);
    void EndTextureUploadBatch();

    //Uploads Mesh geometry to GPU
    void SubmitMesh(const Mesh* mesh, MeshHandle handle);
    std::vector<GDX12SkinningWork> FreezeSkeletalMeshes(
        const std::function<std::pair<UINT, GDX12Device*>(int)>& selectAdapter);
    void ReserveInstanceCapacity(UINT additionalInstances);
    void ReserveTransformCapacity(UINT additionalTransforms);

    void SetActiveCamera(CameraComponent* camera);
    void SubmitSky(World& world);
    void SubmitLights(std::vector<GDX12LocalLightConstants> lights, const GDX12MainConstants& settings);
    void SubmitCameraShadows(const GDX12ShadowConstants& shadows);
    const GDX12MainConstants& GetLightingSettings() const { return _primaryResources.Lighting; }
    
    struct WorldRenderSubscriptions
    {
        std::unordered_map<Entity, TransformCompGPUData> Transforms;
        ListenerHandle TransformCreated = 0;
        ListenerHandle TransformDestroyed = 0;
        ListenerHandle TransformUpdated = 0;

        ListenerHandle CameraCreated = 0;
        ListenerHandle CameraDestroyed = 0;
        ListenerHandle CameraUpdated = 0;

        ListenerHandle RenderCompCreated = 0;
        ListenerHandle RenderCompDestroyed = 0;
        ListenerHandle RenderCompUpdated = 0;
        ListenerHandle SkeletalDestroyed = 0;
        ListenerHandle SkeletalUpdated = 0;
    };

    TransformCompGPUData& GetTransformGPUData(World& world, Entity entity);

    // this function adds listeners to new world
    void SubscribeToWorld(World& world);
    // unsubscribing if world is removed
    void UnsubscribeFromWorld(World& world);
    
    // TransformComponent events
    void OnTransformComponentCreated(World& world, Entity entity, TransformComponent& component);
    void OnTransformComponentDestroyed(World& world, Entity entity, TransformComponent& component);
    void OnTransformComponentUpdated(World& world, Entity entity, TransformComponent& component);

    // CameraComponent events
    void OnCameraComponentCreated(World& world, Entity entity, CameraComponent& component);
    void OnCameraComponentDestroyed(World& world, Entity entity, CameraComponent& component);
    void OnCameraComponentUpdated(World& world, Entity entity, CameraComponent& component);

    // RenderComponent events
    void OnRenderComponentCreated(World& world, Entity entity, StaticMeshRenderComponent& component);
    void OnRenderComponentDestroyed(World& world, Entity entity, StaticMeshRenderComponent& component);
    void OnRenderComponentUpdated(World& world, Entity entity, StaticMeshRenderComponent& component);

    const float GetAspectRatio();
    GDX12FrameConstants* GetCurrentPrimaryFrameConstants();
    const GPUMesh* GetPrimaryGPUMesh(MeshHandle handle);
    GDX12UploadBuffer<GDX12IndirectDrawArgs>* GetPrimaryIndirectCommandsCache();

    void PrepareReflectionScene();

    uint32_t GetPrimaryPipelineFlags();
    RenderPipelineCommonData* GetRenderPipelineCommonData();
    bool PrimaryPipelineHasFlag(uint32_t flag);

protected:
    void OnUpdate() override;
    void OnRender() override;

    bool ShouldTick() override;
    bool ShouldRender() override;

private:
    friend class BistroRenderGraphTests;

    struct SkeletalPart
    {
        MeshHandle Mesh;
        std::uint64_t MeshRevision = 0;
        UINT Node = 0;
        UINT SubMesh = 0;
        UINT Instance = 0;
        UINT Material = 0;
        UINT SourceMaterial = 0;
        UINT Batch = UINT_MAX;
        UINT BatchStart = 0;
        GDX12Material* ImportedMaterial = nullptr;
        GDX12Material* ActiveMaterial = nullptr;
        std::vector<UINT> BoneNodes;
        std::vector<Matrix> InverseBinds;
        DirectX::BoundingBox SourceBounds;
        DirectX::BoundingBox Bounds;
        UINT OutputVertex = 0, VertexCount = 0;
        std::vector<std::unique_ptr<GDX12SkinMesh>> OwnerMeshes;
        std::vector<GDX12SkinPalette> Palette;
    };
    struct SkeletalState
    {
        SceneHandle Scene;
        std::uint64_t SceneRevision = 0;
        std::uint64_t ComponentRevision = 0;
        std::uint64_t DeformationRevision = 0;
        std::vector<SkeletalPart> Parts;
        std::vector<Matrix> Pose;
        double SinceUpdate = 0;
        bool NeedsSettle = false;
        bool Dispatch = false;
        bool Seen = false;
        int RequestedAdapter = -1;
        UINT SkinningOwner = UINT_MAX;
    };
    void PrepareSkeletalMeshes();
    void PreloadSkeletalMeshGeometry();
    void UpdateSkeletalPose(World& world, Entity entity, SkeletalMeshRenderComponent& component,
        SkeletalState& state, const SceneAsset& scene, bool animate, double presetRate);
    void ReleaseSkeletalState(World& world, Entity entity);
    std::vector<UINT> _freeSkeletalInstances;
    bool _skeletalBatchDirty = true;
    bool _skeletalInstancing = false;

    void BuildBackBuffer();
    void CollectReflectionScene();
    struct MeshSnapshot
    {
        MeshHandle Handle;
        const GPUMesh* Mesh = nullptr;
        uint64_t GeometryRevision = 0, MaterialRevision = 0, Signature = 0;
        const GDX12Material* Material = nullptr;
        UINT SubMesh = UINT_MAX;
        GDX12InstanceData Instance = {};
        XMFLOAT4X4 World = {};
        GDX12RenderPrimitive Primitive;
        GDX12RenderPrimitiveHandle PrimitiveHandle;
        bool Valid = false;
    };
    std::vector<MeshSnapshot> _meshSnapshots;
    struct SnapshotMaterial
    {
        const GDX12Material* Material;
        uint64_t Revision;
        MaterialType Type;
        bool Preview;
    };
    struct StaticRendererSnapshot
    {
        MeshHandle Mesh;
        uint64_t MeshCacheRevision = 0;
        uint64_t PrimitiveMembershipRevision = 0;
        std::vector<SnapshotMaterial> Materials;
        std::vector<uint32_t> SubMeshes;
        size_t Count = 0;
        bool Visible = false;
    };
    std::vector<StaticRendererSnapshot> _staticRendererSnapshots;
    std::vector<GDX12InstanceData> _staticSnapshotInstances;
    size_t _staticMeshSnapshotCount = SIZE_MAX;
    uint64_t _staticMeshSnapshotHash = 14695981039346656037ull;
    uint64_t _snapshotPrimitiveMembershipRevision = 0;
    std::vector<GDX12RenderPrimitiveHandle> _nonStaticMeshPrimitives;
    GDX12RenderBounds _staticMeshReflectionBounds, _staticMeshCasterBounds;
    ShadowVisibilitySystem _shadowVisibility;
    void CollectParticleEmitters();
    void QuarantineGpuOwners() noexcept;
    friend struct RenderPipelineContext;
    RenderPipelineContext PipelineContext();
    void RefreshPipelineFlags();
    void RebuildRenderGraph();
    void EnsureInstanceCapacity(UINT capacity);
    
    void SubscribeToSceneManager();
    void UnsubscribeFromSceneManager();
    void UnsubscribeFromAllWorlds();

    GDX12Texture* CreateDX12Texture(const std::string& name, GDX12DeviceResources* resources, const Texture* texture, ETextureType type, UINT maxDimension = 0);
    void RefreshSceneReplicas();

    std::uint64_t _textureUploadBudget = 0;
    std::uint64_t _textureUploadBytes = 0;
    GDX12CommandList* _primaryTextureCommands = nullptr;
    GDX12Device* _textureUploadDevice = nullptr;
    uint64_t _sceneReplicaReserveBytes = 0;
    bool _sceneReplicaAssetsPrepared = false;

    GameTimer* _timer;
    Window* _window;
    
    ListenerHandle _worldCreatedListener = 0;
    ListenerHandle _worldDestroyedListener = 0;
    
    std::unordered_map<World*, WorldRenderSubscriptions> _worldSubscriptions;
    struct GpuOwners
    {
        GpuOwners();
        ~GpuOwners();
        RenderPipelineCommonData Common;
        std::unique_ptr<GDX12Device> PrimaryDevice;
        GDX12DeviceResources Primary;
        std::unique_ptr<GDX12GPUTimer> PrimaryTimer;
        std::unordered_map<std::string, std::unique_ptr<GPUTexture>> Textures;
        std::unordered_map<std::string, std::unique_ptr<GDX12Material>> Materials;
        std::vector<GDX12ResourceHandle> Uploads;
        std::map<std::pair<World*, Entity>, SkeletalState> SkeletalStates;
        std::map<UINT, std::unique_ptr<GDX12Skinning>> Skinning;
        std::unique_ptr<GDX12SwapChain> BackBuffer;
        std::unique_ptr<IRenderPipeline> Pipeline;
    };
    std::unique_ptr<GpuOwners> _gpu = std::make_unique<GpuOwners>();
    decltype(GpuOwners::Common)& _RPcommonData = _gpu->Common;
    decltype(GpuOwners::PrimaryDevice)& _primaryDevice = _gpu->PrimaryDevice;
    decltype(GpuOwners::PrimaryTimer)& _primaryGPUTimer = _gpu->PrimaryTimer;
    decltype(GpuOwners::Primary)& _primaryResources = _gpu->Primary;
    decltype(GpuOwners::Textures)& _textures = _gpu->Textures;
    uint64_t _importedMaterialRevision = 0;
    bool _materialTextureBatchDrained = false;
    decltype(GpuOwners::Materials)& _materials = _gpu->Materials;
    decltype(GpuOwners::Uploads)& _textureUploadResources = _gpu->Uploads;
    decltype(GpuOwners::SkeletalStates)& _skeletalStates = _gpu->SkeletalStates;
    decltype(GpuOwners::Skinning)& _skinning = _gpu->Skinning;
    decltype(GpuOwners::BackBuffer)& _backBuffer = _gpu->BackBuffer;
    std::vector<DeviceDesc> _adapters;
    decltype(GpuOwners::Pipeline)& _pipeline = _gpu->Pipeline;
    std::uint64_t _frameSubmission = 0;
    bool _uiInitialized = false;
    bool _settingsScene = false, _pipelineInitialized = false;
    std::uint64_t _settingsFence = 0;
    bool _renderingSuspended = false;
    GDX12GPUTimer* PrimaryTimer() const;
    mutable bool _measureSkeletalPreparation = false;
    double _skeletalPreparationTimeMS = -1;

    // Flags that are accumulated from every active RenderPass on the device
    // Defines which resources should be uploaded onto respective GPU
    uint32_t _primaryPipelineFlags;
    World* _skyWorld = nullptr;
    uint64_t _skyHash = 0;
    uint64_t _reflectionStaticHash = 0;
    uint64_t _reflectionDynamicHash = 0;
    uint64_t _reflectionStaticGeometryHash = 0;
    uint64_t _reflectionSnapshotWorld = UINT64_MAX, _reflectionSnapshotMesh = UINT64_MAX;
    UINT _reflectionSnapshotInstances = UINT_MAX;
    std::unordered_map<UINT, std::vector<UINT>> _reflectionTransformInstances, _reflectionMaterialInstances;
    std::vector<const GDX12Material*> _reflectionMaterials;
    std::vector<GDX12IndirectDrawArgs> _reflectionCommands;
    uint64_t ReflectionStaticGeometryHash() const;
    void CollectReflectionProbes();
    UINT _instanceCount = 0;
    UINT _transformCount = 0;
    UINT _cameraCount = 0;
    bool _batchWorldRelease = false;
};
