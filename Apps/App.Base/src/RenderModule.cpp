#include <directxtex/DirectXTex.h>
#include "Engine.Core/IO/TextureLoader.h"
#include "App.Base/Modules/RenderModule.h"

#include "App.Base/Window.h"
#include "Engine.UI/UI_test.h"
#include <algorithm>
#include <cassert>
#include <chrono>
#include <cstddef>
#include <stdexcept>
#include <climits>
#include <cstring>
#include <shellapi.h>
#include <string_view>
#include <utility>
#include <unordered_set>
#pragma comment(lib, "shell32.lib")
#include "App.Base/App.h"
#include "Engine.Core/AssetManager.h"

#include "App.Base/Modules/SceneManagerModule.h"
#include "Common/ConsoleVariables.h"
#include "Engine.Core/Logging/Logger.h"

#include "Engine.RendererDX12/GDX12SwapChain.h"
#include "Engine.RendererDX12/RenderPasses/GDX12ReconstructionPass.h"
#include "Engine.RendererDX12/GDX12StreamlineSDK.h"
#include "Engine.RendererDX12/GDX12FrameGeneration.h"
#include "Engine.RendererDX12/GDX12GPUTimer.h"
#include "Engine.RendererDX12/GDX12ShadowCascades.h"
#include <limits>
#include <cmath>
#include "Common/ConsoleVariables.h"

static AutoConsoleVariable<int> PrimaryAdapter(L"Render.Device.PrimaryAdapter", 0,
    L"Primary adapter in the renderer hardware list. Startup only.", EConsoleVariableFlags::ReadOnly);
RenderModule::GpuOwners::GpuOwners() = default;
RenderModule::GpuOwners::~GpuOwners() = default;



RenderModule::RenderModule(Window* window, GameTimer* timer, std::unique_ptr<IRenderPipeline> pipeline,
                           std::vector<DeviceDesc> adapters, bool startInSettings) :
    _timer(timer), _window(window),
    _primaryPipelineFlags(0)
{
    _settingsScene = startInSettings;
    if (!pipeline) throw std::invalid_argument("Cannot use a null render pipeline");
    _pipeline = std::move(pipeline);
    _adapters = std::move(adapters);
    _RPcommonData.GameTimer = _timer;
}

RenderPipelineContext RenderModule::PipelineContext()
{
    return { *this, _primaryResources, _RPcommonData, _backBuffer.get() };
}



void RenderPipelineContext::Resize() { Runtime.OnResize(); }

void RenderPipelineContext::SetPresentationDevice(GDX12Device& device)
{
    if (BackBuffer && &BackBuffer->Device() == &device) return;
    // The pipeline has drained scene and presentation work and released any back-buffer recordings.
    Runtime._backBuffer.reset();
    BackBuffer = nullptr;
    const UINT width = Common.WindowWidth, height = Common.WindowHeight;
    try
    {
        auto chain = std::make_unique<GDX12SwapChain>(&device, Runtime._window->GetWindowHandle(),
            DXGI_FORMAT_R8G8B8A8_UNORM, 2, width, height, true);
        chain->BeginFrame(Common);
        Runtime._backBuffer = std::move(chain);
    }
    catch (...)
    {
        if (&device != Primary.Device)
        {
            Runtime.BuildBackBuffer();
            BackBuffer = Runtime._backBuffer.get();
        }
        throw;
    }
    BackBuffer = Runtime._backBuffer.get();
    Common.RequestHistoryReset = Common.ResetUpscalerHistory = true;
}

void RenderModule::RefreshPipelineFlags()
{
    _primaryPipelineFlags = 0;
    for (auto* pass : _pipeline->GetBindings().PrimaryPasses) _primaryPipelineFlags |= pass->GetFlags();
}

RenderModule::~RenderModule()
{
    try
    {
        if (_primaryDevice && _primaryDevice->GetCommandQueue()) DrainFrameWork();
    }
    catch (...)
    {
        QuarantineGpuOwners();
        return;
    }
    if (_uiInitialized) Engine::UI::ShutdownUI();

    _primaryResources.GeometrySources.clear();
    _backBuffer.reset();
    _pipeline.reset();
    GDX12ShaderCompiler::Shutdown();
    GDX12DeviceFactory::Reset();
    // sl.common can shut down all NGX devices. All post passes and swapchains are retired above.
    GDX12StreamlineSDK::Get().Shutdown();
}

void RenderModule::Initialize()
{
    Log::Info("Renderer", "Initializing rendering devices and frame resources");
    if (!GDX12StreamlineSDK::Get().Initialize())
        Log::Warning("Renderer", "Streamline unavailable. DLSS Frame Generation and Reflex are unavailable");

    int argumentCount = 0;
    auto arguments = CommandLineToArgvW(GetCommandLineW(), &argumentCount);
    if (!arguments) throw std::runtime_error("Cannot read renderer startup arguments");
    bool debugLayerRequested = false;
    for (int index = 1; index < argumentCount; ++index)
    {
        if (std::wstring_view(arguments[index]) == L"-d3ddebug") debugLayerRequested = true;
        else if (std::wstring_view(arguments[index]) == L"--debug-ui") Engine::UI::EnableDebugUI();
    }
    LocalFree(arguments);
    if (debugLayerRequested)
    {
        ComPtr<ID3D12Debug> debugController;
        ThrowIfFailed(D3D12GetDebugInterface(IID_PPV_ARGS(&debugController)));
        debugController->EnableDebugLayer();
        Log::Info("Renderer", "D3D12 debug layer enabled by -d3ddebug");
    }

    ThrowIfFailed(GDX12DeviceFactory::Initialize());
    const auto& adapters = _adapters;
    const int primaryAdapter = PrimaryAdapter.GetValue();
    if (primaryAdapter < 0 || static_cast<size_t>(primaryAdapter) >= adapters.size())
        throw std::invalid_argument("Primary adapter index out of range");
    _primaryDevice = std::make_unique<GDX12Device>();
    ThrowIfFailed(_primaryDevice->Initialize(adapters[primaryAdapter].Adapter));
    _primaryResources.Initialize(_primaryDevice.get());

    Log::Info("Renderer", "Creating back buffers");
    BuildBackBuffer();
    if (!_settingsScene) BeginSceneRendering();

    Engine::UI::Initialize(_window->GetWindowHandle(), _primaryDevice.get(),
        static_cast<int>(_primaryResources.FrameConstants.size()), _backBuffer->GetFormat(), adapters);
    _uiInitialized = true;

    SubscribeToSceneManager();
    Log::Info("Renderer", "Rendering initialization complete");
}

void RenderModule::BeginSceneRendering()
{
    if (_settingsFence) _primaryDevice->GetCommandQueue()->CPUWaitForFenceValue(_settingsFence);
    _settingsScene = false;
    if (!_pipelineInitialized)
    {
        auto context = PipelineContext();
        _pipeline->Initialize(context, _adapters);
        _pipelineInitialized = true;
        RefreshPipelineFlags();
        RebuildRenderGraph();
    }
}

void RenderModule::BeginSettingsRendering()
{
    _settingsScene = true;
    DrainFrameWork();
    if (_pipelineInitialized)
    {
        auto context = PipelineContext();
        _pipeline->UsePrimaryPresentation(context);
    }
    _backBuffer->SetFrameGenerationSuspended(true);
}

bool RenderModule::PresentSettings()
{
    auto* queue = _primaryDevice->GetCommandQueue();
    queue->CPUWaitForFenceValue(_settingsFence);
    auto* commands = queue->GetCommandList();
    auto* target = _backBuffer->GetCurrentBuffer();
    commands->ResourceBarrier({target->GetResource()->GetRenderTargetBarrier()});
    commands->ClearRenderTargetView(target);
    Engine::UI::Render(commands, target);
    commands->ResourceBarrier({target->GetResource()->GetPresentBarrier()});
    queue->ExecuteCommandList(commands);
    _settingsFence = queue->FenceValue;
    return _backBuffer->Present(true);
}

void RenderModule::Uninitialize()
{
    UnsubscribeFromSceneManager();
}

void RenderModule::QuarantineGpuOwners() noexcept
{
    // shortcut: retain the complete device domain until process exit when no safe drain is known.
    _gpu.release();
    OutputDebugStringA("Renderer GPU retirement failed; retaining device and frame owners until process exit.\n");
    try
    {
        try { throw; }
        catch (const DxException& error) { Log::Error("Renderer", "GPU retirement failed. HRESULT=", error.ErrorCode); }
        catch (const std::exception& error) { Log::Error("Renderer", "GPU retirement failed. ", error.what()); }
        catch (...) { Log::Error("Renderer", "GPU retirement failed with an unknown error."); }
    }
    catch (...) {}
}

void RenderModule::OnResize()
{
    _RPcommonData.RequestHistoryReset = true;
    if (_pipelineInitialized) _pipeline->DrainExecution();
    _primaryDevice->GetCommandQueue()->Flush();

    uint16_t width, height;
    _window->GetWindowSize(width, height);

    _backBuffer->Resize(width, height, !_settingsScene);

    _RPcommonData.WindowWidth = width;
    _RPcommonData.WindowHeight = height;
    if (_settingsScene) return;
    auto context = PipelineContext();
    _pipeline->Resize(context);
    RefreshPipelineFlags();
    RebuildRenderGraph();
}

bool RenderModule::OwnsMaterial(const GDX12Material* material) const
{
    return std::any_of(_materials.begin(), _materials.end(),
        [material](const auto& entry) { return entry.second.get() == material; });
}

GDX12Material* RenderModule::GetMaterialByName(const std::string& name)
{
    auto it = _materials.find(name);
    if (it != _materials.end()) { return it->second.get(); }

    std::string errorMsg = "ERROR: Material " + name + " not found in materials directory.\n";
    OutputDebugStringA(errorMsg.c_str());
    return nullptr;
}

GDX12Material* RenderModule::CreateMaterial(const std::string& name)
{
    if (_materials.find(name) != _materials.end()) 
    {
        std::string errorMsg = "ERROR: Material with name " + name + " already exists in materials directory.\n";
        OutputDebugStringA(errorMsg.c_str());
        return nullptr;
    }

    _materials[name] = std::unique_ptr<GDX12Material>(new GDX12Material());

    _materials[name]->Name = name;
    
    if (_primaryPipelineFlags & RENDER_PASS_FLAG_USE_MATERIALS)
    {
        _materials[name]->_CBufferIndex = _primaryResources.FrameConstants[0]->MaterialCache->GetElementCount();

        for (auto& constants : _primaryResources.FrameConstants)
        {
            auto& CBuffer = constants->MaterialCache;
            CBuffer->Resize(CBuffer->GetElementCount() + 1);
        }
    }
    return _materials[name].get();
}

GPUTexture* RenderModule::GetTextureByName(const std::string& name)
{
    auto it = _textures.find(name);
    if (it != _textures.end()) { return it->second.get(); }

    std::string errorMsg = "ERROR: Texture " + name + " not found in textures directory.\n";
    OutputDebugStringA(errorMsg.c_str());
    return nullptr;
}

AutoConsoleVariable<UINT> RenderModule::MaterialMaxDimension(L"Render.Textures.MaterialMaxDimension", 0u,
    L"Maximum imported material texture dimension at load time; 0 keeps all mip levels");

static uint64_t TextureCPUBytes(const Texture& texture)
{
    uint64_t bytes = 0;
    for (const auto& subresource : texture.GetSubresources()) bytes += subresource.Data.size();
    return bytes;
}

namespace
{
class SceneReplicaUnavailable : public std::runtime_error
{
public:
    using std::runtime_error::runtime_error;
};
}

GPUTexture* RenderModule::LoadMaterialTexture(const std::string& name, const std::filesystem::path& path, ETextureType type)
{
    const UINT limit = MaterialMaxDimension.GetValue();
    const auto existing = _textures.find(name);
    if (existing != _textures.end() && (!existing->second->MaterialMaxDimension ||
        *existing->second->MaterialMaxDimension == limit))
        return existing->second.get();
    const auto image = TextureLoader::LoadTextureAsset(path, true, type);
    if (!image) return nullptr;
    bool updated = false;
    auto* texture = CreateMaterialTexture(name, image.get(), type, limit, updated);
    if (updated)
        SetTextureReplicaSource(name, type, [path, type](auto& temporary) {
            temporary = TextureLoader::LoadTextureAsset(path, true, type);
            return temporary.get();
        }, limit);
    return texture;
}

GPUTexture* RenderModule::CreateMaterialTexture(const std::string& name, const Texture* texture, ETextureType type, UINT limit, bool& updated)
{
    updated = false;
    const auto existing = _textures.find(name);
    if (existing != _textures.end())
    {
        if (!existing->second->MaterialMaxDimension || *existing->second->MaterialMaxDimension == limit)
            return existing->second.get();
        if (!_textureUploadBudget || !_materialTextureBatchDrained)
        {
            DrainFrameWork();
            _materialTextureBatchDrained = true;
        }
        if (_primaryPipelineFlags & RENDER_PASS_FLAG_USE_MATERIALS)
            existing->second->PrimaryDeviceTexture = CreateDX12Texture(name, &_primaryResources, texture, type, limit);
        existing->second->CPUSourceBytes = TextureCPUBytes(*texture);
        existing->second->MaterialMaxDimension = limit;
        ++_importedMaterialRevision;
        updated = true;
        return existing->second.get();
    }
    auto* result = CreateTexture(name, texture, type, limit);
    if (result)
    {
        result->MaterialMaxDimension = limit;
        ++_importedMaterialRevision;
        updated = true;
    }
    return result;
}

GPUTexture* RenderModule::CreateTexture(const std::string& name, const Texture* texture, ETextureType type, UINT maxDimension)
{
    if (_textures.find(name) != _textures.end())
    {
        std::string errorMsg = "WARNING: Texture with name " + name + " already exists in Textures directory. Texture creation Skipped\n";
        OutputDebugStringA(errorMsg.c_str());
        return nullptr;
    }

    _textures[name] = std::make_unique<GPUTexture>();
    _textures[name]->Name = name;
    _textures[name]->CPUSourceBytes = TextureCPUBytes(*texture);
    if (_primaryPipelineFlags & RENDER_PASS_FLAG_USE_MATERIALS)
    { _textures[name]->PrimaryDeviceTexture = CreateDX12Texture(name, &_primaryResources, texture, type, maxDimension); }
    return _textures[name].get();
}

void RenderModule::SetTextureReplicaSource(const std::string& name, ETextureType type, TextureSource source, UINT maxDimension)
{
    auto& loader = _primaryResources.TextureReplicaLoaders[name];
    if (const auto it = _textures.find(name); it != _textures.end()) loader.CPUSourceBytes = it->second->CPUSourceBytes;
    loader.Load = [this, name, type, maxDimension, source = std::move(source)](auto& owner) {
        if (_textureUploadBudget && owner.Device != _textureUploadDevice)
            throw std::logic_error("Cannot replicate a texture during another device's upload batch");
        std::unique_ptr<Texture> temporary;
        const auto* texture = source(temporary);
        if (!texture) throw SceneReplicaUnavailable("missing CPU source for texture " + name);
        try
        {
            ThrowIfFailed(owner.Device->GetDevice()->GetDeviceRemovedReason());
            return CreateDX12Texture(name, &owner, texture, type, maxDimension);
        }
        catch (const DxException&)
        {
            Log::Error("Renderer", "Texture replica upload failed for ", name, " format=", UINT(texture->GetFormat()),
                " dimensions=", texture->GetWidth(), "x", texture->GetHeight(), " mips=", texture->GetMipLevels(),
                " deviceReason=", uint32_t(owner.Device->GetDevice()->GetDeviceRemovedReason()));
            throw;
        }
    };
    ++loader.Revision;
    ++_primaryResources.TextureReplicaSourceRevision;
}

void RenderModule::WaitForUploads()
{
    auto* queue = (_textureUploadDevice ? _textureUploadDevice : _primaryDevice.get())->GetCommandQueue();
    if (auto* commands = std::exchange(_primaryTextureCommands, nullptr)) queue->ExecuteCommandList(commands);
    queue->Flush();
    _textureUploadResources.clear();
    _textureUploadBytes = 0;
}

void RenderModule::DrainFrameWork()
{
    if (_pipeline) _pipeline->DrainExecution();
    WaitForUploads();
}

void RenderModule::ResetWorldHistory()
{
    _RPcommonData.RequestHistoryReset = _RPcommonData.ResetUpscalerHistory = true;
    _pipeline->ResetWorldHistory();
}

void RenderModule::BeginTextureUploadBatch(std::uint64_t budgetBytes)
{
    if (!budgetBytes || _textureUploadBudget) throw std::logic_error("Invalid or nested texture upload batch");
    _materialTextureBatchDrained = false;
    _textureUploadBudget = budgetBytes;
    _textureUploadDevice = _primaryDevice.get();
}

void RenderModule::EndTextureUploadBatch()
{
    WaitForUploads();
    _textureUploadBudget = 0;
    _textureUploadDevice = nullptr;
}

namespace
{
constexpr uint64_t MiB = 1024ull * 1024;
constexpr uint64_t SceneReplicaUploadBatch = 32 * MiB;

std::string SceneReplicaMemoryLimit(GDX12Device& owner, uint64_t localBytes, uint64_t uploadBytes,
                                    uint64_t decodedBytes)
{
    auto* adapter = owner.GetAdapter();
    D3D12_FEATURE_DATA_ARCHITECTURE1 architecture{};
    DXGI_QUERY_VIDEO_MEMORY_INFO local{}, nonLocal{};
    MEMORYSTATUSEX system{sizeof(MEMORYSTATUSEX)};
    if (!adapter || FAILED(owner.GetDevice()->CheckFeatureSupport(D3D12_FEATURE_ARCHITECTURE1,
                       &architecture, sizeof(architecture))) ||
        FAILED(adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &local)) ||
        !GlobalMemoryStatusEx(&system))
        return "live video or system memory budget is unavailable";

    const uint64_t dedicated = owner.GetDeviceFeatures().DedicatedVideoMemory;
    const uint64_t limit = !architecture.UMA && dedicated ? (std::min)(local.Budget, dedicated) : local.Budget;
    const uint64_t headroom = (std::max)(64 * MiB, limit / 20);
    const uint64_t available = limit - (std::min)(limit, local.CurrentUsage + headroom);
    const uint64_t needed = localBytes + (architecture.UMA ? uploadBytes : 0);
    if (needed > available)
        return "replica and technique need about " + std::to_string((needed + MiB - 1) / MiB) +
            " MiB LOCAL, " + std::to_string(available / MiB) + " MiB available";

    if (!architecture.UMA && uploadBytes)
    {
        if (FAILED(adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL, &nonLocal)))
            return "DXGI NON_LOCAL upload budget unavailable";
        if (uploadBytes > nonLocal.Budget - (std::min)(nonLocal.Budget, nonLocal.CurrentUsage))
            return "Insufficient DXGI NON_LOCAL memory for texture or geometry upload";
    }
    const uint64_t systemAvailable = (std::min)(system.ullAvailPhys, system.ullAvailPageFile);
    const uint64_t systemNeeded = uploadBytes + decodedBytes + (architecture.UMA ? localBytes : 0);
    if (systemNeeded > systemAvailable)
        return "replica needs about " + std::to_string((systemNeeded + MiB - 1) / MiB) +
            " MiB of system memory, " + std::to_string(systemAvailable / MiB) + " MiB available";
    return {};
}

GDX12ResourceHandle UploadSceneBuffer(GDX12Device& owner, const void* data, uint64_t bytes, uint64_t reserve)
{
    if (!bytes) return {};
    const auto desc = CD3DX12_RESOURCE_DESC::Buffer(bytes);
    const auto allocation = owner.GetDevice()->GetResourceAllocationInfo(0, 1, &desc).SizeInBytes;
    const uint64_t batch = (std::min)(bytes, SceneReplicaUploadBatch);
    if (const auto reason = SceneReplicaMemoryLimit(owner, allocation + reserve, batch, 0); !reason.empty())
        throw SceneReplicaUnavailable(reason);
    auto target = owner.CreateResource(D3D12_HEAP_TYPE_DEFAULT, desc, D3D12_RESOURCE_STATE_COMMON);
    auto stage = owner.CreateResource(D3D12_HEAP_TYPE_UPLOAD, CD3DX12_RESOURCE_DESC::Buffer(batch),
        D3D12_RESOURCE_STATE_GENERIC_READ);
    auto* queue = owner.GetCommandQueue();
    for (uint64_t offset = 0; offset < bytes; offset += batch)
    {
        const auto size = (std::min)(bytes - offset, batch);
        void* mapped = nullptr;
        const D3D12_RANGE noReads{0, 0};
        ThrowIfFailed(stage->Map(0, &noReads, &mapped));
        memcpy(mapped, static_cast<const std::byte*>(data) + offset, static_cast<size_t>(size));
        const D3D12_RANGE written{0, static_cast<SIZE_T>(size)};
        stage->Unmap(0, &written);
        auto* commands = queue->GetCommandList();
        commands->GetCommandList()->CopyBufferRegion(target.Get(), offset, stage.Get(), 0, size);
        queue->ExecuteCommandList(commands);
        queue->Flush();
    }
    return target;
}
}

std::pair<uint64_t, uint64_t> RenderModule::SceneGeometrySizes() const
{
    const auto& geometry = _primaryResources.GeometryBuffer;
    if (!geometry) return {};
    const auto binding = geometry->FreezeRecordingBinding();
    return {binding.Vertices.SizeInBytes, binding.Indices.SizeInBytes};
}

uint64_t RenderModule::SceneGeometryAllocatedBytes() const
{
    const auto& geometry = _primaryResources.GeometryBuffer;
    if (!geometry) return 0;
    const auto binding = geometry->FreezeRecordingBinding();
    const auto* vertex = binding.VertexAllocation.GetAllocation();
    const auto* index = binding.IndexAllocation.GetAllocation();
    return (vertex ? vertex->GetSize() : 0) + (index ? index->GetSize() : 0);
}

uint64_t RenderModule::ImportedMaterialBytes(UINT mipLimit) const
{
    uint64_t bytes = 0;
    for (const auto& [name, texture] : _textures)
        if (texture->MaterialMaxDimension && *texture->MaterialMaxDimension == mipLimit && texture->PrimaryDeviceTexture)
            if (const auto* allocation = texture->PrimaryDeviceTexture->GetResource()->D3DResource.GetAllocation())
                bytes += allocation->GetSize();
    return bytes;
}

bool RenderModule::HasSceneReplica(const GDX12Device& owner) const
{
    return &owner == _primaryDevice.get() || _primaryResources.FindSceneReplica(owner);
}

std::string RenderModule::PrepareSceneReplica(GDX12Device& owner, uint64_t techniqueReserveBytes)
{
    if (&owner == _primaryDevice.get()) return {};
    if (_textureUploadBudget) throw std::logic_error("Cannot prepare a scene replica inside another upload batch");
    if (!_sceneReplicaAssetsPrepared)
    {
        PreloadSkeletalMeshGeometry();
        _sceneReplicaAssetsPrepared = true;
    }
    const auto& geometry = *_primaryResources.GeometryBuffer;
    const auto primary = geometry.FreezeRecordingBinding();
    auto existing = _primaryResources.SceneReplicas.find(&owner);
    const bool replacing = existing != _primaryResources.SceneReplicas.end();
    const bool meshChanged = !replacing || existing->second.MeshRevision != geometry.GetMeshCacheRevision();
    const bool vertexChanged = meshChanged || existing->second.Geometry.Vertices.SizeInBytes != primary.Vertices.SizeInBytes;
    const bool indexChanged = meshChanged || existing->second.Geometry.Indices.SizeInBytes != primary.Indices.SizeInBytes;

    uint64_t local = 0, largestUpload = 0, totalUploads = 0, largestSource = 0;
    const auto bytesFor = [&](D3D12_RESOURCE_DESC desc) {
        const auto size = owner.GetDevice()->GetResourceAllocationInfo(0, 1, &desc).SizeInBytes;
        if (size == UINT64_MAX) throw std::runtime_error("Cannot estimate replica resource allocation on " + owner.GetDeviceFeatures().Name);
        return size;
    };
    if (vertexChanged && primary.VertexResource) local += bytesFor(CD3DX12_RESOURCE_DESC::Buffer(primary.Vertices.SizeInBytes));
    if (indexChanged && primary.IndexResource) local += bytesFor(CD3DX12_RESOURCE_DESC::Buffer(primary.Indices.SizeInBytes));
    using Loader = GDX12DeviceResources::TextureReplicaLoader;
    struct PendingTexture { const std::string* Name; const Loader* Source; };
    std::vector<PendingTexture> pending;
    std::unordered_set<std::string_view> usedTextures;
    const auto include = [&](const GPUTexture* texture) {
        if (texture && texture->PrimaryDeviceTexture) usedTextures.insert(texture->Name);
    };
    for (const auto& [name, material] : _materials)
    {
        if (material->Type == MaterialType::WorldCanvas || material->ReflectionProbePreview) continue;
        include(material->Diffuse);
        if (material->HasNormalMap) include(material->Normal);
        if (material->HasSpecularMap) include(material->Specular);
        if (material->HasRoughnessMap) include(material->RoughnessMap);
        if (material->HasEmissiveMap) include(material->Emissive);
    }
    for (const auto& [name, loader] : _primaryResources.TextureReplicaLoaders)
    {
        const auto texture = _primaryResources.Textures.find(name);
        if (texture == _primaryResources.Textures.end() || !loader.Load || !usedTextures.count(name)) continue;
        if (replacing)
        {
            const auto uploaded = existing->second.TextureRevisions.find(name);
            if (uploaded != existing->second.TextureRevisions.end() && uploaded->second == loader.Revision) continue;
        }
        const auto desc = texture->second->GetResource()->D3DResource->GetDesc();
        local += bytesFor(desc);
        uint64_t upload = 0;
        owner.GetDevice()->GetCopyableFootprints(&desc, 0, UINT(desc.MipLevels) * desc.DepthOrArraySize,
            0, nullptr, nullptr, nullptr, &upload);
        largestUpload = (std::max)(largestUpload, upload);
        largestSource = (std::max)(largestSource, loader.CPUSourceBytes);
        totalUploads += upload;
        pending.push_back({&name, &loader});
    }
    const uint64_t vertexUpload = vertexChanged ? primary.Vertices.SizeInBytes : 0;
    const uint64_t indexUpload = indexChanged ? primary.Indices.SizeInBytes : 0;
    const uint64_t textureUpload = (std::max)(largestUpload, (std::min)(totalUploads, SceneReplicaUploadBatch));
    const uint64_t upload = (std::max)({textureUpload, (std::min)(vertexUpload, SceneReplicaUploadBatch),
        (std::min)(indexUpload, SceneReplicaUploadBatch)});
    const auto refreshMetadata = [&](GDX12DeviceResources::SceneReplica& replica) {
        replica.MeshRevision = geometry.GetMeshCacheRevision();
        replica.TextureRevision = _primaryResources.TextureRevision;
        replica.SourceRevision = _primaryResources.TextureReplicaSourceRevision;
        replica.MaterialRevision = _primaryResources.MaterialRevision;
    };
    if (replacing && existing->second.Ready && !vertexChanged && !indexChanged && pending.empty() &&
        std::all_of(existing->second.Assets->Textures.begin(), existing->second.Assets->Textures.end(), [&](const auto& asset) {
            return _primaryResources.Textures.count(asset.first) && usedTextures.count(asset.first) &&
                _primaryResources.TextureReplicaLoaders.count(asset.first);
        }))
    {
        refreshMetadata(existing->second);
        return {};
    }

    GDX12DeviceResources::SceneReplica replica;
    if (replacing)
    {
        DrainFrameWork();
        replica = std::move(existing->second);
        _primaryResources.SceneReplicas.erase(existing);
    }
    replica.Ready = false;
    replica.SourceTextures.clear();
    replica.TextureSlots.clear();
    if (vertexChanged)
    {
        replica.Geometry.VertexAllocation.Reset();
        replica.Geometry.VertexResource = nullptr;
        replica.Geometry.Vertices = {};
    }
    if (indexChanged)
    {
        replica.Geometry.IndexAllocation.Reset();
        replica.Geometry.IndexResource = nullptr;
        replica.Geometry.Indices = {};
    }
    if (replica.Assets)
        for (const auto& item : pending)
        {
            replica.Assets->Textures.erase(*item.Name);
            replica.TextureRevisions.erase(*item.Name);
        }
    const auto retry = [&](const std::string& reason) {
        if (vertexChanged)
        {
            replica.Geometry.VertexAllocation.Reset();
            replica.Geometry.VertexResource = nullptr;
            replica.Geometry.Vertices = {};
        }
        if (indexChanged)
        {
            replica.Geometry.IndexAllocation.Reset();
            replica.Geometry.IndexResource = nullptr;
            replica.Geometry.Indices = {};
        }
        if (replica.Assets)
            for (const auto& item : pending)
            {
                replica.Assets->Textures.erase(*item.Name);
                replica.TextureRevisions.erase(*item.Name);
            }
        DXGI_QUERY_VIDEO_MEMORY_INFO info{};
        if (auto* adapter = owner.GetAdapter()) adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info);
        replica.RetryBudget = info.Budget / (8 * MiB);
        replica.RetryUsage = info.CurrentUsage / (8 * MiB);
        replica.RetrySettings = IConsoleVariable::ValueRevision();
        refreshMetadata(replica);
        _primaryResources.SceneReplicas.emplace(&owner, std::move(replica));
        return reason;
    };
    if (const auto reason = SceneReplicaMemoryLimit(owner, local + techniqueReserveBytes, upload,
            (std::max)(largestUpload, largestSource)); !reason.empty())
        return retry(reason);

    const auto finishUpload = [&] {
        if (_textureUploadDevice) EndTextureUploadBatch();
        _sceneReplicaReserveBytes = 0;
    };
    try
    {
        if (!replica.Assets)
        {
            replica.Assets = std::make_unique<GDX12DeviceResources>();
            replica.Assets->Device = &owner;
            replica.Assets->SRV_UAV_Heap = std::make_shared<GDX12DescriptorHeap>(&owner,
                D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, TextureCube_StartIndex + TextureCube_RangeLength,
                D3D12_DESCRIPTOR_HEAP_FLAG_NONE);
        }
        auto& binding = replica.Geometry;
        if (vertexChanged)
        {
            binding.VertexAllocation = UploadSceneBuffer(owner, geometry.CPUVertices().data(), vertexUpload, techniqueReserveBytes);
            binding.VertexResource = binding.VertexAllocation.Get();
            binding.Vertices = primary.Vertices;
            if (binding.VertexResource) binding.Vertices.BufferLocation = binding.VertexResource->GetGPUVirtualAddress();
        }
        if (indexChanged)
        {
            binding.IndexAllocation = UploadSceneBuffer(owner, geometry.CPUIndices().data(), indexUpload, techniqueReserveBytes);
            binding.IndexResource = binding.IndexAllocation.Get();
            binding.Indices = primary.Indices;
            if (binding.IndexResource) binding.Indices.BufferLocation = binding.IndexResource->GetGPUVirtualAddress();
        }
        if (!pending.empty())
        {
            _textureUploadBudget = SceneReplicaUploadBatch;
            _textureUploadDevice = &owner;
            _sceneReplicaReserveBytes = techniqueReserveBytes;
            for (const auto& item : pending)
            {
                item.Source->Load(*replica.Assets);
                replica.TextureRevisions[*item.Name] = item.Source->Revision;
            }
            finishUpload();
        }
        replica.SourceTextures.clear();
        for (auto it = replica.Assets->Textures.begin(); it != replica.Assets->Textures.end();)
        {
            const auto primaryTexture = _primaryResources.Textures.find(it->first);
            if (primaryTexture != _primaryResources.Textures.end() && usedTextures.count(it->first) &&
                _primaryResources.TextureReplicaLoaders.count(it->first))
            {
                replica.SourceTextures.emplace(primaryTexture->second.get(), it->second.get());
                replica.TextureSlots.emplace(primaryTexture->second->GetSRV()->HeapIndex, it->second.get());
                ++it;
            }
            else
            {
                replica.TextureRevisions.erase(it->first);
                it = replica.Assets->Textures.erase(it);
            }
        }
        refreshMetadata(replica);
        replica.Ready = true;
        if (!replacing || vertexUpload || indexUpload || !pending.empty())
            Log::Info("Loading", "Scene replica on ", owner.GetDeviceFeatures().Name, ": ",
                (vertexUpload + indexUpload) / MiB, " MiB of CPU geometry and ", pending.size(), " CPU textures uploaded");
        _primaryResources.SceneReplicas.emplace(&owner, std::move(replica));
    }
    catch (const SceneReplicaUnavailable& error)
    {
        finishUpload();
        return retry(error.what());
    }
    catch (const DxException& error)
    {
        finishUpload();
        ThrowIfFailed(owner.GetDevice()->GetDeviceRemovedReason());
        if (error.ErrorCode == E_OUTOFMEMORY || error.ErrorCode == HRESULT_FROM_WIN32(ERROR_NOT_ENOUGH_MEMORY))
            return retry("scene replica allocation ran out of memory");
        throw;
    }
    catch (const std::bad_alloc&)
    {
        finishUpload();
        return retry("scene replica CPU loading ran out of memory");
    }
    catch (...)
    {
        finishUpload();
        throw;
    }
    return {};
}

void RenderModule::RefreshSceneReplicas()
{
    if (_primaryResources.SceneReplicas.empty()) return;
    const auto& geometry = *_primaryResources.GeometryBuffer;
    const auto primary = geometry.FreezeRecordingBinding();
    std::vector<GDX12Device*> refresh;
    for (const auto& [owner, replica] : _primaryResources.SceneReplicas)
    {
        const bool changed = replica.MeshRevision != geometry.GetMeshCacheRevision() ||
            replica.TextureRevision != _primaryResources.TextureRevision ||
            replica.SourceRevision != _primaryResources.TextureReplicaSourceRevision ||
            replica.MaterialRevision != _primaryResources.MaterialRevision;
        if (!replica.Ready && !changed)
        {
            DXGI_QUERY_VIDEO_MEMORY_INFO info{};
            if (auto* adapter = owner->GetAdapter()) adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info);
            if (replica.RetrySettings == IConsoleVariable::ValueRevision() && replica.RetryBudget == info.Budget / (8 * MiB) &&
                replica.RetryUsage == info.CurrentUsage / (8 * MiB)) continue;
        }
        if (!replica.Ready || changed || replica.Geometry.Vertices.SizeInBytes != primary.Vertices.SizeInBytes ||
            replica.Geometry.Indices.SizeInBytes != primary.Indices.SizeInBytes)
            refresh.push_back(const_cast<GDX12Device*>(owner));
    }
    for (auto* owner : refresh)
        // Live usage includes the existing techniques and unchanged replicas.
        if (const auto reason = PrepareSceneReplica(*owner, 0); !reason.empty())
        {
            Log::Warning("Loading", "Scene replica unavailable on ", owner->GetDeviceFeatures().Name, ": ", reason);
            ResetWorldHistory();
        }
}

GDX12Texture* RenderModule::CreateDX12Texture(const std::string& name, GDX12DeviceResources* resources, const Texture* texture, ETextureType type, UINT maxDimension)
{
    const auto existing = resources->Textures.find(name);
    GDX12Texture* primaryReplicaSource = nullptr;
    if (_textureUploadDevice && _textureUploadDevice != _primaryDevice.get())
        primaryReplicaSource = _primaryResources.Textures.at(name).get();
    const UINT originalIndex = primaryReplicaSource ? primaryReplicaSource->GetSRV()->HeapIndex : UINT_MAX;
    GDX12TextureDesc desc;
    desc.SRV_UAV_Heap = resources->SRV_UAV_Heap.get();
    desc.Format = desc.SRVDesc.Format = texture->GetFormat();
    desc.Semantic = ConvertTextureSemantic(type);
    desc.Width = texture->GetWidth();
    desc.Height = texture->GetHeight();

    desc.SRVDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;

    uint32_t numMipLevels = texture->GetMipLevels();
    uint32_t numArraySlices = texture->GetArraySize();

    UINT firstMip = 0;
    while (maxDimension && numMipLevels > 1 && (desc.Width > maxDimension || desc.Height > maxDimension))
    {
        const auto& mip = texture->GetSubresource(firstMip + 1, 0);
        if (DirectX::IsCompressed(desc.Format) && ((mip.Width % 4) || (mip.Height % 4))) break;
        ++firstMip;
        --numMipLevels;
        desc.Width = mip.Width;
        desc.Height = mip.Height;
    }
    D3D12_RESOURCE_DESC texDesc{};

    bool convertToSRGB = type == Engine::Core::ETextureType::Color;
    if (convertToSRGB) { desc.Format = desc.SRVDesc.Format = FormatToSRGB(texture->GetFormat()); }

    if (texture->IsCubeMap())
    {
        // CubeMap: 6 faces, array size is multiple of 6
        desc.SRVDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE;
        desc.SRVDesc.TextureCube.MipLevels = numMipLevels;
        desc.SRVDesc.TextureCube.MostDetailedMip = 0;
        desc.SRVDesc.TextureCube.ResourceMinLODClamp = 0.0f;
        if (existing != resources->Textures.end() && existing->second->ShaderViewDescription().ViewDimension != desc.SRVDesc.ViewDimension)
            throw std::logic_error("Cannot change the dimension of a texture binding: " + name);
        desc.SRVHeapIndex = originalIndex != UINT_MAX ? originalIndex :
            existing != resources->Textures.end() ? existing->second->GetSRV()->HeapIndex :
            resources->SRV_UAV_Heap->GetAvailableIndex(TextureCube_StartIndex, TextureCube_RangeLength);

        texDesc = CD3DX12_RESOURCE_DESC::Tex2D(
            desc.Format, desc.Width, desc.Height,
            numArraySlices, numMipLevels, 1, 0,
            D3D12_RESOURCE_FLAG_NONE,
            D3D12_TEXTURE_LAYOUT_UNKNOWN,
            D3D12_RESOURCE_DIMENSION_TEXTURE2D);

    }
    else
    {
        // 2D Texture
        desc.SRVDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        desc.SRVDesc.Texture2D.MipLevels = numMipLevels;
        desc.SRVDesc.Texture2D.MostDetailedMip = 0;
        desc.SRVDesc.Texture2D.PlaneSlice = 0;
        desc.SRVDesc.Texture2D.ResourceMinLODClamp = 0.0f;
        if (existing != resources->Textures.end() && existing->second->ShaderViewDescription().ViewDimension != desc.SRVDesc.ViewDimension)
            throw std::logic_error("Cannot change the dimension of a texture binding: " + name);
        desc.SRVHeapIndex = originalIndex != UINT_MAX ? originalIndex :
            existing != resources->Textures.end() ? existing->second->GetSRV()->HeapIndex :
            resources->SRV_UAV_Heap->GetAvailableIndex(Texture2D_StartIndex, Texture2D_RangeLength);

        texDesc = CD3DX12_RESOURCE_DESC::Tex2D(
            desc.Format, desc.Width, desc.Height,
            numArraySlices, numMipLevels);

    }

    if (primaryReplicaSource)
    {
        const auto expected = primaryReplicaSource->GetResource()->D3DResource->GetDesc();
        if (texDesc.Width != expected.Width || texDesc.Height != expected.Height || texDesc.Format != expected.Format ||
            texDesc.MipLevels != expected.MipLevels || texDesc.DepthOrArraySize != expected.DepthOrArraySize ||
            desc.SRVDesc.ViewDimension != primaryReplicaSource->ShaderViewDescription().ViewDimension)
            throw SceneReplicaUnavailable("CPU source no longer matches primary texture " + name);
    }

    UINT totalSubresources = numMipLevels * numArraySlices;

    UINT64 totalSize = 0;
    std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> footprints(totalSubresources);
    std::vector<UINT> rowCounts(totalSubresources);
    std::vector<UINT64> rowSizes(totalSubresources);

    resources->Device->GetDevice()->GetCopyableFootprints(
        &texDesc, 0, totalSubresources,
        0, footprints.data(), rowCounts.data(), rowSizes.data(), &totalSize);

    auto uploadDesc = CD3DX12_RESOURCE_DESC::Buffer(totalSize);

    if (_textureUploadBudget && _textureUploadBytes &&
        totalSize > _textureUploadBudget - (std::min)(_textureUploadBytes, _textureUploadBudget))
        WaitForUploads();
    if (_textureUploadBudget && totalSize > _textureUploadBudget)
        OutputDebugStringA("Loading: one texture upload exceeds Loading.TransientBudgetMiB; uploading alone\n");

    if (_textureUploadBudget)
    {
        const auto size = resources->Device->GetDevice()->GetResourceAllocationInfo(0, 1, &texDesc).SizeInBytes;
        if (const auto reason = SceneReplicaMemoryLimit(*resources->Device, size + _sceneReplicaReserveBytes,
                totalSize, 0); !reason.empty()) throw SceneReplicaUnavailable(reason);
    }
    auto textureResource = resources->Device->CreateResource(D3D12_HEAP_TYPE_DEFAULT, texDesc,
        D3D12_RESOURCE_STATE_COMMON, nullptr);
    auto uploadBuffer = resources->Device->CreateResource(D3D12_HEAP_TYPE_UPLOAD, uploadDesc,
        D3D12_RESOURCE_STATE_GENERIC_READ, nullptr);

    void* mappedData = nullptr;
    ThrowIfFailed(uploadBuffer->Map(0, nullptr, &mappedData));

    for (uint32_t arraySlice = 0; arraySlice < numArraySlices; arraySlice++)
    {
        for (uint32_t mipLevel = 0; mipLevel < numMipLevels; mipLevel++)
        {
            uint32_t subresourceIndex = arraySlice * numMipLevels + mipLevel;
            auto& subresource = texture->GetSubresource(firstMip + mipLevel, arraySlice);

            uint8_t* dest = static_cast<uint8_t*>(mappedData) + footprints[subresourceIndex].Offset;
            const uint8_t* src = reinterpret_cast<const uint8_t*>(subresource.Data.data());

            size_t srcRowPitch = subresource.RowPitch;
            size_t dstRowPitch = footprints[subresourceIndex].Footprint.RowPitch;
            size_t numRows = rowCounts[subresourceIndex];

            for (size_t row = 0; row < numRows; row++)
            {
                memcpy(dest + row * dstRowPitch, src + row * srcRowPitch, std::min(srcRowPitch, dstRowPitch));
            }
        }
    }
    uploadBuffer->Unmap(0, nullptr);

    auto cmdQueue = resources->Device->GetCommandQueue();
    auto*& pendingCommands = _primaryTextureCommands;
    if (_textureUploadBudget && !pendingCommands) pendingCommands = cmdQueue->GetCommandList();
    auto cmdList = _textureUploadBudget ? pendingCommands : cmdQueue->GetCommandList();
    if (_textureUploadBudget)
    {
        _textureUploadResources.push_back(uploadBuffer);
        _textureUploadResources.push_back(textureResource);
        _textureUploadBytes += totalSize;
    }

    for (uint32_t arraySlice = 0; arraySlice < numArraySlices; arraySlice++)
    {
        for (uint32_t mipLevel = 0; mipLevel < numMipLevels; mipLevel++)
        {
            uint32_t subresourceIndex = arraySlice * numMipLevels + mipLevel;

            D3D12_TEXTURE_COPY_LOCATION destLocation = {};
            destLocation.pResource = textureResource.Get();
            destLocation.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            destLocation.SubresourceIndex = subresourceIndex;

            D3D12_TEXTURE_COPY_LOCATION srcLocation = {};
            srcLocation.pResource = uploadBuffer.Get();
            srcLocation.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            srcLocation.PlacedFootprint = footprints[subresourceIndex];

            cmdList->GetCommandList()->CopyTextureRegion(&destLocation, 0, 0, 0, &srcLocation, nullptr);
        }
    }

    auto Barrier = CD3DX12_RESOURCE_BARRIER::Transition(
        textureResource.Get(),
        D3D12_RESOURCE_STATE_COPY_DEST,
        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

    cmdList->GetCommandList()->ResourceBarrier(1, &Barrier);

    if (!_textureUploadBudget)
    {
        cmdQueue->ExecuteCommandList(cmdList);
        cmdQueue->Flush();
    }

    desc.ExternalResource = textureResource;

    auto& target = resources->Textures[name];
    if (!target) target = std::make_unique<GDX12Texture>();
    target->Initialize(desc);
    ++resources->TextureRevision;
    // The upload already transitioned every mip to SRV before the wrapper was created.
    target->GetResource()->GDX12Resource::SetCurrentState(
        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

    return target.get();
}

void RenderModule::SubmitMesh(const Mesh* mesh, MeshHandle handle)
{
    if (_primaryPipelineFlags & RENDER_PASS_FLAG_USE_GEOMETRY) 
    {
        _primaryResources.GeometryBuffer->AddMesh(mesh, handle, AssetManager::GetInstance().Meshes().GetContentRevision(handle));
        ++_primaryResources.ReflectionStaticRevision;
    }
}

void RenderModule::SubmitSky(World& world)
{
    _skyWorld = &world;
    GDX12SkyState sky;
    sky.Source = world.GetSkySource();
    auto& ecs = world.GetECS();
    uint64_t revision = world.GetSkyRevision();
    if (sky.Source == SkySource::SkyBox)
    {
        if (!ecs.Has<SkyBoxComponent>(world.GetSkyEntity()))
            throw std::runtime_error("Selected SkyBox component was removed; choose Off or another component");
        const auto& component = ecs.Get<SkyBoxComponent>(world.GetSkyEntity());
        sky.Box = component.GetSettings();
        ValidateSkySettings(sky.Box);
        sky.Quality = GetSkyBoxQuality();
        revision ^= component.GetRevision() * 1099511628211ull;
        if (!sky.Box.Enabled || !sky.Quality) sky.Source = SkySource::Off;
    }
    else if (sky.Source == SkySource::SkyAtmosphere)
    {
        if (!ecs.Has<SkyAtmosphereComponent>(world.GetSkyEntity()))
            throw std::runtime_error("Selected SkyAtmosphere component was removed; choose Off or another component");
        const auto& component = ecs.Get<SkyAtmosphereComponent>(world.GetSkyEntity());
        sky.Atmosphere = component.GetSettings();
        ValidateSkySettings(sky.Atmosphere);
        sky.Quality = GetSkyAtmosphereQuality();
        revision ^= component.GetRevision() * 1099511628211ull;
        if (!sky.Atmosphere.Enabled || !sky.Quality) sky.Source = SkySource::Off;
    }
    uint64_t hash = revision;
    hash = (hash ^ reinterpret_cast<uintptr_t>(&world)) * 1099511628211ull;
    hash = (hash ^ world.GetSkyEntity()) * 1099511628211ull;
    hash = (hash ^ static_cast<UINT>(sky.Source)) * 1099511628211ull;
    hash = (hash ^ sky.Quality) * 1099511628211ull;
    if (_skyHash != hash)
    {
        _skyHash = hash;
        ++_primaryResources.Sky.Revision;
        _RPcommonData.RequestHistoryReset = true;
    }
    sky.Revision = _primaryResources.Sky.Revision;
    _primaryResources.Sky = std::move(sky);
}

void RenderModule::SubmitLights(std::vector<GDX12LocalLightConstants> lights, const GDX12MainConstants& settings)
{
    uint16_t width, height;
    _window->GetWindowSize(width, height);
    const auto upload = [&](GDX12DeviceResources& resources)
    {
        resources.LocalLights = lights;
        resources.Lighting = settings;
        const auto& sky = _primaryResources.Sky;
        if (sky.Source == SkySource::SkyAtmosphere)
        {
            Vector3 direction = sky.Atmosphere.DirectionToSun;
            direction.Normalize();
            resources.Lighting.LightDirection = -direction;
            resources.Lighting.LightRadiance = sky.Atmosphere.SunIlluminanceLux * sky.Atmosphere.LuminanceScale;
            resources.Lighting.SunShadowFlags = sky.Atmosphere.SunCastsShadows ? 3u : 0u;
            resources.Lighting.SunShadowRevision = static_cast<UINT>(sky.Revision);
        }
        ApplyShadowQuality(resources.ShadowQuality, resources.Lighting, resources.LocalLights);
        auto& cache = resources.FrameConstants[resources.CurrFrameConstantsIndex]->LocalLightCache;
        cache->Resize((std::max)(static_cast<UINT>(lights.size()), 1u));
        if (!resources.LocalLights.empty())
            cache->CopyData(0, resources.LocalLights.data(), static_cast<UINT>(resources.LocalLights.size()));
        resources.UpdateMainCB(width, height, _timer);
    };
    upload(_primaryResources);
}

void RenderModule::SubmitCameraShadows(const GDX12ShadowConstants& shadows)
{
    _primaryResources.ShadowSettings = shadows;
    GetCurrentPrimaryFrameConstants()->ShadowCB->CopyData(0, shadows);
}

void RenderModule::SetActiveCamera(CameraComponent* camera)
{
    if (_RPcommonData.ActiveCameraCBufferIndex != camera->_CBufferIndex)
        _RPcommonData.RequestHistoryReset = true;
    _RPcommonData.ActiveCameraCBufferIndex = camera->_CBufferIndex;
    _RPcommonData.ActiveCameraFOV = camera->FOV;
    _RPcommonData.ActiveCameraNearPlane = camera->NearPlane;
    _RPcommonData.ActiveCameraFarPlane = camera->FarPlane;
}

TransformCompGPUData& RenderModule::GetTransformGPUData(World& world, Entity entity)
{
    return _worldSubscriptions.at(&world).Transforms.at(entity);
}

void RenderModule::SubscribeToWorld(World& world)
{
    if (_worldSubscriptions.find(&world) != _worldSubscriptions.end())
    {
        return;
    }

    auto& ecs = world.GetECS();

    auto& transformPool = ecs.GetPool<TransformComponent>();
    auto& cameraPool = ecs.GetPool<CameraComponent>();
    auto& renderCompPool = ecs.GetPool<StaticMeshRenderComponent>();

    WorldRenderSubscriptions subscriptions;

    subscriptions.TransformCreated =
        transformPool.OnComponentCreated.AddListener(
            [this, &world](Entity entity, TransformComponent& component)
            {
                OnTransformComponentCreated(world, entity, component);
            });

    subscriptions.TransformDestroyed =
        transformPool.OnComponentDestroyed.AddListener(
            [this, &world](Entity entity, TransformComponent& component)
            {
                OnTransformComponentDestroyed(world, entity, component);
            });

    subscriptions.TransformUpdated =
        transformPool.OnComponentUpdated.AddListener(
            [this, &world](Entity entity, TransformComponent& component)
            {
                OnTransformComponentUpdated(world, entity, component);
            });

    subscriptions.CameraCreated =
        cameraPool.OnComponentCreated.AddListener(
            [this, &world](Entity entity, CameraComponent& component)
            {
                OnCameraComponentCreated(world, entity, component);
            });

    subscriptions.CameraDestroyed =
        cameraPool.OnComponentDestroyed.AddListener(
            [this, &world](Entity entity, CameraComponent& component)
            {
                OnCameraComponentDestroyed(world, entity, component);
            });

    subscriptions.CameraUpdated =
        cameraPool.OnComponentUpdated.AddListener(
            [this, &world](Entity entity, CameraComponent& component)
            {
                OnCameraComponentUpdated(world, entity, component);
            });

    subscriptions.RenderCompCreated =
        renderCompPool.OnComponentCreated.AddListener(
            [this, &world](Entity entity, StaticMeshRenderComponent& component)
            {
                OnRenderComponentCreated(world, entity, component);
            });

    subscriptions.RenderCompDestroyed =
        renderCompPool.OnComponentDestroyed.AddListener(
            [this, &world](Entity entity, StaticMeshRenderComponent& component)
            {
                OnRenderComponentDestroyed(world, entity, component);
            });

    subscriptions.RenderCompUpdated =
        renderCompPool.OnComponentUpdated.AddListener(
            [this, &world](Entity entity, StaticMeshRenderComponent& component)
            {
                OnRenderComponentUpdated(world, entity, component);
            });

    auto& skeletalPool = ecs.GetPool<SkeletalMeshRenderComponent>();
    subscriptions.SkeletalDestroyed = skeletalPool.OnComponentDestroyed.AddListener(
        [this, &world](Entity entity, SkeletalMeshRenderComponent&) { ReleaseSkeletalState(world, entity); });
    subscriptions.SkeletalUpdated = skeletalPool.OnComponentUpdated.AddListener(
        [this, &world](Entity entity, SkeletalMeshRenderComponent&) { ReleaseSkeletalState(world, entity); });
    _worldSubscriptions.emplace(&world, std::move(subscriptions));
    ++_primaryResources.ReflectionWorldRevision;
}

void RenderModule::UnsubscribeFromWorld(World& world)
{
    auto it = _worldSubscriptions.find(&world);

    if (it == _worldSubscriptions.end())
    {
        return;
    }

    const auto& subscriptions = it->second;
    const bool lastWorld = _worldSubscriptions.size() == 1;
    if (lastWorld) DrainFrameWork();
    struct BatchRelease
    {
        bool& Active;
        ~BatchRelease() { Active = false; }
    } release{_batchWorldRelease};
    _batchWorldRelease = lastWorld;

    auto& ecs = world.GetECS();
    auto& transformPool = ecs.GetPool<TransformComponent>();
    auto& cameraPool = ecs.GetPool<CameraComponent>();

    transformPool.OnComponentCreated.RemoveListener(subscriptions.TransformCreated);
    transformPool.OnComponentDestroyed.RemoveListener(subscriptions.TransformDestroyed);
    transformPool.OnComponentUpdated.RemoveListener(subscriptions.TransformUpdated);

    cameraPool.OnComponentCreated.RemoveListener(subscriptions.CameraCreated);
    cameraPool.OnComponentDestroyed.RemoveListener(subscriptions.CameraDestroyed);
    cameraPool.OnComponentUpdated.RemoveListener(subscriptions.CameraUpdated);

    auto& skeletalPool = ecs.GetPool<SkeletalMeshRenderComponent>();
    skeletalPool.OnComponentDestroyed.RemoveListener(subscriptions.SkeletalDestroyed);
    skeletalPool.OnComponentUpdated.RemoveListener(subscriptions.SkeletalUpdated);
    ecs.ForEach<SkeletalMeshRenderComponent>([&](Entity entity, SkeletalMeshRenderComponent&)
    {
        ReleaseSkeletalState(world, entity);
    });
    auto& renderPool = ecs.GetPool<StaticMeshRenderComponent>();
    renderPool.OnComponentCreated.RemoveListener(subscriptions.RenderCompCreated);
    renderPool.OnComponentDestroyed.RemoveListener(subscriptions.RenderCompDestroyed);
    renderPool.OnComponentUpdated.RemoveListener(subscriptions.RenderCompUpdated);
    ecs.ForEach<StaticMeshRenderComponent>([&](Entity entity, StaticMeshRenderComponent& component)
    {
        OnRenderComponentDestroyed(world, entity, component);
    });
    if (lastWorld)
    {
        _primaryResources.SceneReplicas.clear();
        _sceneReplicaAssetsPrepared = false;
        _transformCount = _instanceCount = _cameraCount = 0;
        _freeSkeletalInstances.clear();
        _meshSnapshots.clear();
        _staticRendererSnapshots.clear();
        _staticSnapshotInstances.clear();
        _nonStaticMeshPrimitives.clear();
        _staticMeshSnapshotCount = SIZE_MAX;
        _primaryResources.StaticMeshShadowCasters.clear();
        ++_primaryResources.StaticMeshShadowRevision;
        _primaryResources.ReflectionProbes.clear();
        _RPcommonData.ActiveCameraCBufferIndex = UINT_MAX;
        _RPcommonData.RequestHistoryReset = true;
    }
    ++_primaryResources.ReflectionStaticRevision;
    ++_primaryResources.ReflectionWorldRevision;
    if (_skyWorld == &world)
    {
        _skyWorld = nullptr;
        _skyHash = 0;
        _primaryResources.Sky.Source = SkySource::Off;
        _primaryResources.Sky.Quality = 0;
        ++_primaryResources.Sky.Revision;
        _RPcommonData.RequestHistoryReset = true;
    }
    _worldSubscriptions.erase(it);
}

GDX12FrameConstants* RenderModule::GetCurrentPrimaryFrameConstants()
{
    return _primaryResources.FrameConstants[_primaryResources.CurrFrameConstantsIndex].get();
}

const GPUMesh* RenderModule::GetPrimaryGPUMesh(MeshHandle handle)
{
    return _primaryResources.GeometryBuffer->GetGPUMeshByHandle(handle);
}

GDX12UploadBuffer<GDX12IndirectDrawArgs>* RenderModule::GetPrimaryIndirectCommandsCache()
{
    return _primaryResources.IndirectCommandsCache.get();
}

uint32_t RenderModule::GetPrimaryPipelineFlags()
{
    return _primaryPipelineFlags;
}

RenderPipelineCommonData* RenderModule::GetRenderPipelineCommonData()
{
    return &_RPcommonData;
}

bool RenderModule::PrimaryPipelineHasFlag(uint32_t flag)
{
    return _primaryPipelineFlags & flag;
}

void RenderModule::ReserveTransformCapacity(UINT additionalTransforms)
{
    if (additionalTransforms > UINT_MAX - _transformCount) throw std::overflow_error("Too many transforms");
    const UINT capacity = _transformCount + additionalTransforms;
    const auto grow = [capacity](GDX12DeviceResources& resources)
    {
        if (resources.FrameConstants.front()->TransformCache->GetElementCount() >= capacity) return;
        resources.Device->GetCommandQueue()->Flush();
        for (auto& frame : resources.FrameConstants) frame->TransformCache->Resize(capacity);
    };
    if (PrimaryPipelineHasFlag(RENDER_PASS_FLAG_USE_INSTANCES)) grow(_primaryResources);
}

void RenderModule::OnTransformComponentCreated(World& world, Entity entity, TransformComponent&)
{
    ReserveTransformCapacity(1);
    TransformCompGPUData data;
    data.CBufferIndex = _transformCount++;
    _worldSubscriptions.at(&world).Transforms[entity] = data;
}

void RenderModule::OnTransformComponentDestroyed(World& world, Entity entity, TransformComponent& component)
{
    _worldSubscriptions.at(&world).Transforms.erase(entity);
}

void RenderModule::OnTransformComponentUpdated(World& world, Entity entity, TransformComponent& component)
{
}

void RenderModule::OnCameraComponentCreated(World& world, Entity entity, CameraComponent& component)
{
    if (!PrimaryPipelineHasFlag(RENDER_PASS_FLAG_USE_CAMERAS)) return;
    component._CBufferIndex = _cameraCount++;
    for (auto& frame : _primaryResources.FrameConstants)
        frame->CameraCB->Resize(component._CBufferIndex + 1);
}

void RenderModule::OnCameraComponentDestroyed(World& world, Entity entity, CameraComponent& component)
{
}

void RenderModule::OnCameraComponentUpdated(World& world, Entity entity, CameraComponent& component)
{
}

void RenderModule::ReserveInstanceCapacity(UINT additionalInstances)
{
    if (additionalInstances > UINT_MAX - _instanceCount) throw std::overflow_error("Too many render instances");
    EnsureInstanceCapacity(_instanceCount + additionalInstances);
}

void RenderModule::EnsureInstanceCapacity(UINT capacity)
{
    const auto grow = [capacity](GDX12DeviceResources& resources)
    {
        if (resources.IndirectCommandsCache->GetElementCount() >= capacity) return;
        resources.Device->GetCommandQueue()->Flush();
        resources.IndirectCommandsCache->Resize(capacity);
        for (auto& frame : resources.FrameConstants)
            frame->InstanceCache->Resize(capacity);
    };
    if (PrimaryPipelineHasFlag(RENDER_PASS_FLAG_USE_INSTANCES)) grow(_primaryResources);
}

void RenderModule::OnRenderComponentCreated(World&, Entity, StaticMeshRenderComponent& component)
{
    if (!PrimaryPipelineHasFlag(RENDER_PASS_FLAG_USE_INSTANCES)) return;
    const GPUMesh* mesh = GetPrimaryGPUMesh(component.MeshHandler);
    const size_t count = component.GetSubMeshCount(mesh->SubMeshes.size());
    if (count > UINT_MAX - _instanceCount) throw std::overflow_error("Too many render instances");
    for (size_t i = 0; i < count; ++i)
        if (component.GetSubMeshIndex(i) >= mesh->SubMeshes.size()) throw std::out_of_range("Invalid render submesh index");
    EnsureInstanceCapacity(_instanceCount + static_cast<UINT>(count));
    component._CBufferIndices.reserve(count);
    for (UINT i = 0; i < count; ++i) component._CBufferIndices.push_back(_instanceCount + i);
    _instanceCount += static_cast<UINT>(count);
}

void RenderModule::OnRenderComponentDestroyed(World&, Entity, StaticMeshRenderComponent& component)
{
    // Removed entities must stop participating in every indirect pass, including probes.
    if (!_batchWorldRelease)
    {
        if (_primaryDevice) _primaryDevice->GetCommandQueue()->Flush();
    }
    const GDX12IndirectDrawArgs empty = {};
    for (const auto index : component._CBufferIndices)
    {
        _primaryResources.RemoveMeshPrimitive(index);
        if (_primaryResources.IndirectCommandsCache) _primaryResources.IndirectCommandsCache->CopyData(index, empty);
    }
}

void RenderModule::OnRenderComponentUpdated(World& world, Entity entity, StaticMeshRenderComponent& component)
{
}

const float RenderModule::GetAspectRatio()
{
    return _window->GetAspectRatio();
}

void RenderModule::OnUpdate()
{
    if (!_gpu) throw std::logic_error("Renderer device domain is quarantined");
    const auto shadowQuality = ReadShadowQuality();
    ReadLocalShadowPageSettings(_primaryResources.LocalShadowPageAdapters, _primaryResources.LocalShadowPageSync,
                                shadowQuality.LocalAtlasCount);
    if (!(shadowQuality == _primaryResources.ShadowQuality))
    {
        DrainFrameWork();
        _primaryResources.ShadowQuality = shadowQuality;
        _RPcommonData.RequestHistoryReset = true;
    }
    GDX12_SCOPED_CPU_EVENT("Frame slot wait and upload");
    uint16_t width, height;
    _window->GetWindowSize(width, height);
    auto context = PipelineContext();
    if (width && height) _pipeline->UpdateFrameSettings(context);
    RefreshPipelineFlags();
    auto consoleModule = BenchmarkEngine::GetLocator().GetModule<ConsoleModule>();
    const auto numFrames = consoleModule->FindConsoleVariable(L"Render.Device.FramesInFlight").GetUInt();

    //sync & update Primary Device
    _primaryResources.CurrFrameConstantsIndex = (_primaryResources.CurrFrameConstantsIndex + 1) % numFrames;

    auto cmdQueue = _primaryDevice->GetCommandQueue();
    auto& frameConsts = _primaryResources.FrameConstants[_primaryResources.CurrFrameConstantsIndex];

    if (frameConsts->FenceValue > cmdQueue->GetFence()->GetCompletedValue())
    {
        cmdQueue->CPUWaitForFenceValue(frameConsts->FenceValue);
    }

    _primaryResources.UpdateMainCB(width, height, _timer);
    // Materials are uploaded once in OnRender, after lazy component resource creation.
}

void RenderModule::OnRender()
{
    if (!_gpu) throw std::logic_error("Renderer device domain is quarantined");
    _RPcommonData.Jobs = &App::GetInstance()->GetJobs();
    _backBuffer->GetFrameGeneration().BeginRenderSubmission(_RPcommonData);
    _primaryResources.BeginMeshPrimitiveUpdate();
    auto context = PipelineContext();
    _pipeline->PrepareMaterialBindings(context);
    using Clock = std::chrono::steady_clock;
    const auto skeletalStarted = _measureSkeletalPreparation ? Clock::now() : Clock::time_point{};
    PrepareSkeletalMeshes();
    if (_measureSkeletalPreparation)
        _skeletalPreparationTimeMS = std::chrono::duration<double, std::milli>(Clock::now() - skeletalStarted).count();
    if (PrimaryPipelineHasFlag(RENDER_PASS_FLAG_USE_MATERIALS))
        _primaryResources.UpdateMaterialCB(_materials);
    RefreshSceneReplicas();
    CollectParticleEmitters();
    auto* timer = _primaryGPUTimer.get();
    auto* commands = timer ? _primaryDevice->GetCommandQueue()->GetCommandList() : nullptr;
    if (timer) timer->Start(commands);
    _pipeline->PrepareFrame(context);
    RefreshPipelineFlags();
    const auto completion = _pipeline->ExecuteFrame(context, commands,
        [timer](GDX12CommandList* list) { if (timer) timer->Stop(list); }, IRenderPipeline::PrefixContents::TimestampOnly);
    ++_frameSubmission;
    GetCurrentPrimaryFrameConstants()->FenceValue = completion;
    if (timer) timer->OnCommandListExecuted(completion);
    _backBuffer->GetFrameGeneration().EndRendering();
    _pipeline->BeforePresent();
    if (_backBuffer->Present(false)) _pipeline->FramePresented();
}

void RenderModule::CollectParticleEmitters()
{
    _primaryResources.ParticleEmitters.clear();
    auto scenes = BenchmarkEngine::GetLocator().GetModule<SceneManagerModule>();
    for (size_t i = 0; i < scenes->GetWorldCount(); ++i)
    {
        auto* world = scenes->GetWorld(i);
        auto& ecs = world->GetECS();
        ecs.ForEach<ParticleEmitterComponent>([&](Entity entity, ParticleEmitterComponent& component)
        {
            if (!component.IsEnabled() || !ecs.Has<TransformComponent>(entity)) return;
            const auto& transform = ecs.Get<TransformComponent>(entity);
            GDX12ParticleEmitter emitter;
            static_cast<GDX12ParticleEmitterSettings&>(emitter) = component.GetSettings();
            emitter.Id = component.GetId();
            emitter.ResetRevision = component.GetResetRevision();
            emitter.BurstTotal = component.GetBurstTotal();
            emitter.Paused = component.IsPaused() || world->IsPaused();
            emitter.DeltaTime = _timer->DeltaTime() * world->GetTimeScale();
            emitter.World = Matrix::CreateScale(transform.Scale) * Matrix::CreateFromYawPitchRoll(
                XMConvertToRadians(transform.Rotation.y), XMConvertToRadians(transform.Rotation.x),
                XMConvertToRadians(transform.Rotation.z)) * Matrix::CreateTranslation(transform.Location);
            _primaryResources.ParticleEmitters.push_back(emitter);
        });
    }
}

void RenderModule::BuildBackBuffer()
{
    uint16_t width, height;
    _window->GetWindowSize(width, height);

    _backBuffer = std::make_unique<GDX12SwapChain>(_primaryDevice.get(), _window->GetWindowHandle(),
        DXGI_FORMAT_R8G8B8A8_UNORM, 2, width, height);

    _RPcommonData.WindowWidth = width;
    _RPcommonData.WindowHeight = height;
}

void RenderModule::SubscribeToSceneManager()
{
    auto sceneManager = BenchmarkEngine::GetLocator().GetModule<SceneManagerModule>();

    if (sceneManager)
    {
        _worldCreatedListener =
            sceneManager->OnWorldCreated.AddListener(
                [this](World& world)
                {
                    SubscribeToWorld(world);
                });

        _worldDestroyedListener =
            sceneManager->OnWorldDestroyed.AddListener(
                [this](World& world)
                {
                    UnsubscribeFromWorld(world);
                });

        // just in case
        for (size_t i = 0; i < sceneManager->GetWorldCount(); ++i)
        {
            World* world = sceneManager->GetWorld(i);

            if (world)
            {
                SubscribeToWorld(*world);
            }
        }
    }
}

void RenderModule::UnsubscribeFromSceneManager()
{
    auto sceneManager = BenchmarkEngine::GetLocator().GetModule<SceneManagerModule>();

    if (sceneManager)
    {
        if (_worldCreatedListener != 0)
        {
            sceneManager->OnWorldCreated.RemoveListener(_worldCreatedListener);
            _worldCreatedListener = 0;
        }

        if (_worldDestroyedListener != 0)
        {
            sceneManager->OnWorldDestroyed.RemoveListener(_worldDestroyedListener);
            _worldDestroyedListener = 0;
        }
    }

    UnsubscribeFromAllWorlds();
}

void RenderModule::UnsubscribeFromAllWorlds()
{
    std::vector<World*> worlds;
    worlds.reserve(_worldSubscriptions.size());

    for (const auto& pair : _worldSubscriptions)
    {
        worlds.push_back(pair.first);
    }

    for (World* world : worlds)
    {
        if (world)
        {
            UnsubscribeFromWorld(*world);
        }
    }
}

bool RenderModule::ShouldTick()
{
    return true;
}

bool RenderModule::ShouldRender()
{
    return true;
}

const GDX12ReconstructionStatus& RenderModule::GetReconstructionStatus() const
{
    auto* reconstruction = _pipeline->GetBindings().Reconstruction;
    if (!reconstruction) throw std::logic_error("Render pipeline has no reconstruction status");
    return reconstruction->GetStatus();
}

void RenderModule::BeginFrame()
{
    if (_uiInitialized)
    {
        Engine::UI::BeginFrame();
        if (auto* reconstruction = _pipeline->GetBindings().Reconstruction)
            Engine::UI::DrawReconstructionStatus(reconstruction->GetStatus(), _RPcommonData.DownscaledWidth,
                _RPcommonData.DownscaledHeight, _RPcommonData.WindowWidth, _RPcommonData.WindowHeight);
    }
    if (_backBuffer)
    {
        _backBuffer->SetFrameGenerationSuspended(_renderingSuspended);
        if (_backBuffer->NeedsPresentationReset()) _pipeline->DrainExecution();
        _backBuffer->BeginFrame(_RPcommonData);
    }
}

void RenderModule::SetFrameGenerationSuspended(bool suspended)
{
    if (_renderingSuspended == suspended) return;
    _renderingSuspended = suspended;
    _RPcommonData.RequestHistoryReset = true;
    if (_backBuffer) _backBuffer->SetFrameGenerationSuspended(suspended || _settingsScene);
}

const GDX12FrameGenerationStatus& RenderModule::GetFrameGenerationStatus() const
{
    if (!_backBuffer) throw std::logic_error("Render pipeline has not been initialized");
    return _backBuffer->GetFrameGeneration().GetStatus();
}

GDX12GPUTimer* RenderModule::PrimaryTimer() const
{
    if (!_gpu || !_primaryDevice) return nullptr;
    if (!_primaryGPUTimer) _primaryGPUTimer = std::make_unique<GDX12GPUTimer>(_primaryDevice.get());
    return _primaryGPUTimer.get();
}

double RenderModule::GetPrimaryGPUTimeMS()
{
    return GetGPUFrameTimeMS();
}

GDX12GPUTimingTotals RenderModule::GetPrimaryGPUTimingTotals()
{
    auto* timer = PrimaryTimer();
    return timer ? timer->GetSampleTotals() : GDX12GPUTimingTotals{};
}

D3D12MA::Statistics RenderModule::GetMemoryStatistics() const
{
    D3D12MA::TotalStatistics statistics = {};
    if (_primaryDevice && _primaryDevice->GetMemoryAllocator())
        _primaryDevice->GetMemoryAllocator()->CalculateStatistics(&statistics);
    return statistics.Total.Stats;
}

void RenderModule::RebuildRenderGraph()
{
    _primaryDevice->GetCommandQueue()->Flush();
    auto context = PipelineContext();
    _pipeline->RebuildExecution(context);
    _RPcommonData.RequestHistoryReset = true;
}



double RenderModule::GetGPUFrameTimeMS() const
{
    auto* timer = PrimaryTimer();
    return timer ? timer->GetTimeMS() : -1.0;
}

void RenderModule::WriteRenderGraph(std::ostream& output) const
{
    _pipeline->WriteExecution(output);
}
