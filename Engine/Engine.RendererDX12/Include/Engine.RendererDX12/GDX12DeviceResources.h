#pragma once
#include "Engine.RendererDX12/D3DHelpers.h"
#include "Engine.RendererDX12/GDX12DescriptorHeap.h"
#include "Engine.RendererDX12/GDX12FrameConstants.h"
#include "Engine.RendererDX12/GDX12RootSignature.h"
#include "Engine.RendererDX12/GDX12Texture.h"
#include "Engine.RendererDX12/GDX12Material.h"
#include "Engine.RendererDX12/GDX12GeometryBuffer.h"
#include "Engine.RendererDX12/GDX12Particles.h"
#include "Engine.RendererDX12/GDX12LocalLights.h"
#include "Engine.RendererDX12/GDX12RenderGeometry.h"
#include <optional>
#include <functional>
#include <unordered_set>

class GDX12Device;
class GameTimer;
class IRenderGeometrySource;
struct GDX12GeometryContext;

class GDX12DeviceResources
{
public:
    GDX12DeviceResources() : CurrFrameConstantsIndex(0), Device(nullptr) {}

    std::unordered_map<std::string, std::vector<D3D12_INPUT_ELEMENT_DESC>> InputLayouts;
    std::unique_ptr<GDX12GeometryBuffer> GeometryBuffer;
    UINT SkeletalBatchCount = 0;
    UINT SkeletalInstanceCount = 0;

    // All heaps created in one high-capacity instance
    std::unique_ptr<GDX12DescriptorHeap> RTVHeap;
    std::shared_ptr<GDX12DescriptorHeap> SRV_UAV_Heap;
    std::unique_ptr<GDX12DescriptorHeap> DSVHeap;

    std::vector<std::unique_ptr<GDX12FrameConstants>> FrameConstants;
    UINT CurrFrameConstantsIndex;

    std::unique_ptr<GDX12UploadBuffer<GDX12IndirectDrawArgs>> IndirectCommandsCache;

    std::unordered_map<std::string, ComPtr<ID3DBlob>> Shaders;
    std::unordered_map<std::string, ComPtr<ID3D12PipelineState>> PSOs;
    std::unordered_map<std::string, std::unique_ptr<GDX12RootSignature>> RootSignatures;
    std::unordered_map <std::string, ComPtr<ID3D12CommandSignature>> CommandSignatures;
    std::unordered_map<std::string, std::unique_ptr<GDX12Texture>> Textures;
    struct TextureReplicaLoader
    {
        uint64_t Revision = 0;
        uint64_t CPUSourceBytes = 0;
        std::function<GDX12Texture*(GDX12DeviceResources&)> Load;
    };
    std::unordered_map<std::string, TextureReplicaLoader> TextureReplicaLoaders;
    uint64_t TextureReplicaSourceRevision = 0;

    struct SceneReplica
    {
        GDX12GeometryBuffer::RecordingBinding Geometry{};
        std::unique_ptr<GDX12DeviceResources> Assets;
        std::unordered_map<std::string, uint64_t> TextureRevisions;
        std::unordered_map<const GDX12Texture*, GDX12Texture*> SourceTextures;
        std::unordered_map<UINT, GDX12Texture*> TextureSlots;
        bool Ready = false;
        uint64_t RetryBudget = 0, RetryUsage = 0, RetrySettings = 0;
        uint64_t MeshRevision = 0, TextureRevision = 0, SourceRevision = 0, MaterialRevision = 0;

        GDX12GeometryBuffer::RecordingBinding BorrowGeometry() const
        {
            // Scene replica retirement drains the consumers' queues.
            return {Geometry.Vertices, Geometry.Indices, Geometry.VertexResource, Geometry.IndexResource, {}, {}};
        }

        GDX12Texture* TextureAt(UINT index) const
        {
            const auto it = TextureSlots.find(index);
            return it == TextureSlots.end() ? nullptr : it->second;
        }

        GDX12Texture* FindTexture(const GDX12Texture& source) const
        {
            const auto it = SourceTextures.find(&source);
            return it == SourceTextures.end() ? nullptr : it->second;
        }
    };
    std::unordered_map<const GDX12Device*, SceneReplica> SceneReplicas;
    const SceneReplica* FindSceneReplica(const GDX12Device& owner) const
    {
        const auto it = SceneReplicas.find(&owner);
        return it == SceneReplicas.end() || !it->second.Ready ? nullptr : &it->second;
    }

    std::vector<IRenderGeometrySource*> GeometrySources; // Borrowed from the pipeline owner.
    GDX12RenderPrimitiveRegistry Primitives;
    void BeginMeshPrimitiveUpdate();
    GDX12RenderPrimitiveHandle PublishMeshPrimitive(UINT instance, const GDX12RenderPrimitive& primitive);
    const GDX12RenderPrimitive* GetMeshPrimitive(UINT instance) const
    {
        return instance < _meshPrimitives.size() ? Primitives.Get(_meshPrimitives[instance].Handle) : nullptr;
    }
    bool RetainMeshPrimitive(UINT instance, GDX12RenderPrimitiveHandle handle)
    {
        if (instance >= _meshPrimitives.size()) return false;
        auto& entry = _meshPrimitives[instance];
        if (!(entry.Handle == handle) || !Primitives.Get(handle)) return false;
        entry.Epoch = _meshPrimitiveEpoch;
        return true;
    }
    // Retain a range whose handles were already checked at this membership revision.
    bool RetainKnownMeshPrimitives(UINT first, size_t count, uint64_t membershipRevision)
    {
        if (Primitives.GetMembershipRevision() != membershipRevision ||
            first >= _meshPrimitives.size() || count > _meshPrimitives.size() - first) return false;
        auto* entries = _meshPrimitives.data() + first;
        for (size_t i = 0; i < count; ++i) entries[i].Epoch = _meshPrimitiveEpoch;
        return true;
    }
    void RemoveMeshPrimitive(UINT instance);
    void EndMeshPrimitiveUpdate()
    {
        for (auto& entry : _meshPrimitives)
            if (entry.Handle.Index != UINT_MAX && entry.Epoch != _meshPrimitiveEpoch)
            {
                Primitives.Remove(entry.Handle);
                entry = {};
            }
    }
    void GatherGeometryBatches(const GDX12GeometryContext&, const GDX12RenderBatch& mesh, std::vector<GDX12RenderBatch>&) const;
    void EmitGeometry(GDX12CommandList*, const GDX12GeometryContext&, const GDX12RenderBatch& mesh);
    std::vector<GDX12ResourceAccess> GetGeometryBufferAccesses(GDX12GeometryStage stage) const;
    uint64_t GeometryRevision = 0;
    uint64_t MaterialRevision = 0;
    uint64_t TextureRevision = 0;
    GDX12Device* Device;
    GDX12MainConstants Lighting;
    GDX12SkyState Sky;
    GDX12Descriptor SkyTransmittanceSRV;
    GDX12Descriptor SkyViewSRV;
    GDX12Descriptor SkyAerialRadianceSRV;
    GDX12Descriptor SkyAerialTransmittanceSRV;
    std::vector<GDX12ParticleEmitter> ParticleEmitters;
    std::unique_ptr<GDX12ParticleSimulation> ParticleSimulation;
    GDX12Texture* ParticleMotion = nullptr; // Borrowed for this frame only, owned by the particles pass.
    std::vector<GDX12ReflectionProbe> ReflectionProbes;
    GDX12Descriptor ReflectionRadianceSRV;
    uint64_t ReflectionWorldRevision = 0;
    uint64_t ReflectionStaticRevision = 0;
    uint64_t ReflectionStaticGeometryRevision = 0;
    uint64_t ReflectionDynamicRevision = 0;
    uint64_t ReflectionEnvironmentRevision = 0;
    BoundingBox ReflectionSceneBounds = { XMFLOAT3(0, 0, 0), XMFLOAT3(10000, 10000, 10000) };
    GDX12ShadowConstants ShadowSettings;
    GDX12ShadowQuality ShadowQuality;
    std::vector<int> LocalShadowPageAdapters;
    std::vector<ShadowCrossSync> LocalShadowPageSync;
    std::vector<GDX12LocalLightConstants> LocalLights;
    // When present, these casters plus StaticMeshShadowCasters form the current shadow snapshot.
    std::optional<std::vector<GDX12LocalShadowCaster>> LocalShadowCasters;
    // Advance the revision whenever mesh caster membership, bounds, or signatures change.
    std::vector<GDX12LocalShadowCaster> StaticMeshShadowCasters;
    uint64_t StaticMeshShadowRevision = 0;
    std::vector<GDX12LocalShadowVisibility> LocalShadowVisibility;
    void Initialize(GDX12Device* device);
    void UpdateMainCB(UINT width, UINT height, GameTimer* timer);
    void UpdateMaterialCB(std::unordered_map<std::string, std::unique_ptr<GDX12Material>>& materials);
    void PrepareLocalShadowData();
    void UploadLocalShadowData(GDX12CommandList* commands);
private:
    struct MeshPrimitive { GDX12RenderPrimitiveHandle Handle; uint64_t Epoch = 0; };
    // Instance indices already address the dense GPU instance buffers.
    std::vector<MeshPrimitive> _meshPrimitives;
    uint64_t _meshPrimitiveEpoch = 0;
};
