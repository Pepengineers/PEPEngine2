#pragma once

#include "BistroProbeSettings.h"
#include "BistroParticleBudget.h"
#include "Techniques/CloudPictureQuality.h"
#include "Techniques/Grass/GDX12GrassWind.h"
#include "Techniques/SceneEnvironment.h"
#include "Techniques/UI/BistroUICanvases.h"
#include "Engine.Core/ConsoleModule.h"
#include "Engine.RendererDX12/GDX12AmbientOcclusion.h"
#include "Engine.RendererDX12/GDX12Device.h"
#include "Engine.RendererDX12/GDX12LocalLights.h"
#include "Engine.RendererDX12/GDX12Reconstruction.h"
#include "Engine.RendererDX12/GDX12RenderHelpers.h"
#include "Engine.RendererDX12/GDX12Sky.h"
#include "Engine.RendererDX12/RenderPasses/GDX12DepthOfFieldPass.h"
#include "Engine.RendererDX12/RenderPasses/GDX12NISUpscalePass.h"
#include "Engine.RendererDX12/RenderPasses/GDX12SSSRPass.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <initializer_list>
#include <limits>
#include <string>
#include <utility>
#include <vector>
#include <optional>

namespace BistroMemory
{
using Bytes = uint64_t;
using Size = std::pair<UINT, UINT>;
inline constexpr Bytes MiB = 1024 * 1024;
inline constexpr Bytes Unknown = (std::numeric_limits<Bytes>::max)();

struct Scene
{
    Bytes VertexBytes = 0, IndexBytes = 0;
    std::vector<D3D12_RESOURCE_DESC> Textures;
    // Use a new revision for a scene whose source resources changed without changing their size.
    uint64_t Revision = 0;
    Bytes PosedVertexBytes = 0;
    std::optional<Bytes> LoadedMaterialBytes;
};

constexpr Bytes Add(Bytes a, Bytes b) { return b > Unknown - a ? Unknown : a + b; }
constexpr Bytes Multiply(Bytes a, Bytes b) { return a && b > Unknown / a ? Unknown : a * b; }

enum class Resource
{
    Geometry, Textures, Swapchain, GBuffer, PrepassNormals,
    Sun, LocalShadows, ProbeOutput, ProbeDepth, ProbeFilter, ProbeVertices, ShadowBaseline,
    SunVertices, LocalShadowVertices, CloudPicture, SkyDiffuse, SkySpecular, SkyCube, SkySourceTexture,
    Transmittance, MultipleScattering, SkyView, Aerial, Clouds, AoOutput, AoNormals, AoHalf, AoDepth,
    AoVisibility, AoDenoise, AoEdges, AoMips, AmbientOcclusion, LightGrid, Transparency, PostColor,
    SSR, MotionBlur, Dof, PostOutput, FrameGeneration, Reconstruction, NisTables, Hud, WaterSolver,
    WaterDisplay, WaterShared, GrassRoots, GrassVertices, GrassIndices, Wind, ParticleSolver, ParticleDraw, Count
};

struct Footprint
{
    struct Allocation
    {
        Bytes Size = 0;
        std::vector<Bytes> Shape;
        Bytes RetiresBeforeReplacement = 0;
    };

    // A probe or canvas can move independently of the others on the same adapter.
    struct Probe { Allocation Raw, BakedColor, BakedDepth, Transfer; };
    std::vector<Probe> Probes;
    std::array<Allocation, BistroUICanvases::Posters.size()> Canvases;

    Bytes SceneBytes = 0, TransientBytes = 0, TechniqueBytes = 0, WaterSharedBytes = 0;
    Bytes PriorGeometry = 0, GeometryUpload = 0, TextureUpload = 0;
    bool UnifiedMemory = false;
    std::array<Allocation, size_t(Resource::Count)> Allocations;
    Bytes ResidentBytes() const { return Add(SceneBytes, TechniqueBytes); }

    Bytes LoadPeakBytes() const
    {
        // BeginSceneRendering/OnResize precede OBJ publication. Scene technique work starts after the uploads retire.
        const Bytes targets = Add(Allocations[size_t(Resource::Swapchain)].Size, Add(Allocations[size_t(Resource::GBuffer)].Size, Allocations[size_t(Resource::PrepassNormals)].Size));
        return (std::max)(ResidentBytes(), Add(Add(SceneBytes, targets), TransientBytes));
    }
};

struct Estimate
{
    Bytes Required = 0, Available = 0;
    bool Known = true;
    Bytes DxgiBudget = 0, CurrentUsage = 0;
    bool Fits() const { return Known && Required != Unknown && Required <= Available; }

    std::string Reason() const
    {
        if (!Known) return "DXGI local memory budget unavailable";
        if (Required == Unknown) return "GPU allocation size unavailable";
        if (Fits()) return {};
        return "Additional GPU memory required " + std::to_string(Required / MiB + (Required % MiB != 0)) +
            " MiB, available " + std::to_string(Available / MiB) + " MiB (DXGI LOCAL budget " +
            std::to_string(DxgiBudget / MiB) + ", current usage " + std::to_string(CurrentUsage / MiB) + " MiB)";
    }
};

namespace Detail
{
struct Settings
{
    const ConsoleModule& Console;
    const ConsoleVariablePatch& Patch;

    std::string_view Override(std::wstring_view name) const
    {
        for (auto entry = Patch.rbegin(); entry != Patch.rend(); ++entry)
            if (entry->first.size() == name.size() && _wcsnicmp(entry->first.data(), name.data(), name.size()) == 0)
                return entry->second;
        return {};
    }

    int Int(std::wstring_view name, int fallback = 0) const
    {
        IConsoleVariable* variable = nullptr;
        Console.TryFindConsoleVariable(name, variable);
        const auto text = Override(name);
        if (!text.empty() && (!variable || variable->IsValidString(text)))
        {
            int value = 0;
            if (ConsoleVariableDetail::ParseValue(text, value)) return value;
            bool enabled = false;
            if (ConsoleVariableDetail::ParseValue(text, enabled)) return enabled;
            if (variable)
                for (int i = 0; i < variable->GetEnumCount(); ++i)
                {
                    const int index = variable->GetEnumFirstValue() + i;
                    const auto label = variable->GetEnumValueName(index);
                    if (label.size() == text.size() && _strnicmp(label.data(), text.data(), text.size()) == 0)
                        return index;
                }
        }
        return variable ? variable->GetInt() : fallback;
    }

    float Float(std::wstring_view name, float fallback) const
    {
        IConsoleVariable* variable = nullptr;
        Console.TryFindConsoleVariable(name, variable);
        const auto text = Override(name);
        float value = 0;
        if (ConsoleVariableDetail::ParseValue(text, value) && (!variable || variable->IsValidString(text)))
        {
            return value;
        }
        return variable ? variable->GetFloat() : fallback;
    }
};

inline D3D12_RESOURCE_DESC MaterialTexture(D3D12_RESOURCE_DESC desc, UINT limit)
{
    while (limit && desc.MipLevels > 1 && (desc.Width > limit || desc.Height > limit))
    {
        const UINT64 width = (std::max)(UINT64(1), desc.Width / 2);
        const UINT height = (std::max)(1u, desc.Height / 2);
        if (DirectX::IsCompressed(desc.Format) && ((width % 4) || (height % 4))) break;
        desc.Width = width;
        desc.Height = height;
        --desc.MipLevels;
    }
    return desc;
}

inline bool Uma(GDX12Device& device)
{
    D3D12_FEATURE_DATA_ARCHITECTURE1 arch{};
    return SUCCEEDED(device.GetDevice()->CheckFeatureSupport(D3D12_FEATURE_ARCHITECTURE1, &arch, sizeof(arch))) && arch.UMA;
}

inline Size InternalSize(const Settings& settings, Size output)
{
    const auto provider = GDX12UpscalerProvider(settings.Int(L"Render.Upscaler.Provider"));
    const auto quality = GDX12UpscalerQuality(settings.Int(L"Render.Upscaler.Quality"));
    const bool nis = provider == GDX12UpscalerProvider::NIS;
    if ((!nis && provider != GDX12UpscalerProvider::TAA) || quality > GDX12UpscalerQuality::Performance)
        return output;
    // TAA and NIS resolve their grids without asking an SDK for device-specific dimensions.
    // Until a temporal SDK provider is initialized, it can also fall back to the full output grid.
    constexpr float scale[] = {1, 1, 1.f / 1.5f, 1.f / 1.7f, 0.5f};
    constexpr float ratio[] = {1.5f, 1, 1.5f, 1.7f, 2};
    const auto edge = [&](UINT size) {
        if (nis) return (std::max)((size + 1) / 2, UINT(size / ratio[size_t(quality)]));
        return size ? (std::max)(1u, UINT(size * scale[size_t(quality)])) : 0u;
    };
    return {edge(output.first), edge(output.second)};
}

constexpr Bytes Headroom(Bytes budget, Bytes usage)
{
    return budget - (std::min)(budget, usage);
}

static_assert(Headroom(5226 * MiB, 3918 * MiB) == 1308 * MiB);
static_assert(Headroom(100, 120) == 0);

constexpr Bytes Uncovered(Bytes predicted, Bytes alreadyLive)
{
    return predicted - (std::min)(predicted, alreadyLive);
}

static_assert(Uncovered(480 * MiB, 256 * MiB) == 224 * MiB);
static_assert(Uncovered(480 * MiB, 512 * MiB) == 0);

inline Estimate Capacity(GDX12Device& device, Bytes required, bool dxgiBudgetOnly = false)
{
    DXGI_QUERY_VIDEO_MEMORY_INFO info{};
    auto* adapter = device.GetAdapter();
    if (!adapter || FAILED(adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info)))
        return {required, 0, false};
    Bytes budget = info.Budget;
    if (!dxgiBudgetOnly && !Uma(device))
    {
        const auto dedicated = device.GetDeviceFeatures().DedicatedVideoMemory;
        if (dedicated) budget = (std::min)(budget, Bytes(dedicated));
    }
    return {required, Headroom(budget, info.CurrentUsage), true, info.Budget, info.CurrentUsage};
}
}

inline Footprint Demand(const ConsoleModule& console, GDX12Device& device, Size output, const Scene& scene,
                        const ConsoleVariablePatch& patch = {}, Size internal = {}, int peerHardwareIndex = -1)
{
    const Detail::Settings v{console, patch};
    const auto value = [&](std::wstring_view name) { return UINT((std::max)(0, v.Int(name))); };
    const int primaryIndex = v.Int(L"Render.Device.PrimaryAdapter");
    const bool primary = peerHardwareIndex < 0;
    const auto local = [&](int owner) { return owner < 0 || owner == primaryIndex; };
    const auto ownerKey = [&](int adapter) -> Bytes { return local(adapter) ? 0 : Bytes(adapter) + 1; };
    const auto owns = [&](int owner) { return primary ? local(owner) : owner == peerHardwareIndex; };
    const auto owner = [&](std::wstring_view name) { return v.Int(name, -1); };
    const auto quality = [&](const wchar_t* enabled, const wchar_t* setting) { return v.Int(enabled) ? value(setting) : 0u; };
    const UINT frames = (std::max)(1u, value(L"Render.Device.FramesInFlight"));
    const bool uma = Detail::Uma(device);
    if (!internal.first || !internal.second) internal = Detail::InternalSize(v, output);
    const auto [width, height] = internal;
    const auto [outputWidth, outputHeight] = output;
    const Bytes pixels = Bytes(width) * height, displayPixels = Bytes(outputWidth) * outputHeight;

    Footprint result;
    result.UnifiedMemory = uma;
    const auto add = [&](Resource resource, Bytes bytes, std::initializer_list<Bytes> shape, bool sceneResource = false)
    {
        if (!bytes) return;
        auto& allocation = result.Allocations[size_t(resource)];
        allocation = {bytes, shape};
        auto& subtotal = sceneResource ? result.SceneBytes : result.TechniqueBytes;
        subtotal = Add(subtotal, bytes);
    };
    const auto size = [&](const D3D12_RESOURCE_DESC& desc)
    {
        return device.GetDevice()->GetResourceAllocationInfo(0, 1, &desc).SizeInBytes;
    };
    const auto buffer = [&](Bytes bytes, D3D12_RESOURCE_FLAGS flags = D3D12_RESOURCE_FLAG_NONE)
    {
        return bytes ? size(CD3DX12_RESOURCE_DESC::Buffer(bytes, flags)) : Bytes(0);
    };
    const auto transfer = [&](const D3D12_RESOURCE_DESC& desc)
    {
        Bytes bytes = 0;
        device.GetDevice()->GetCopyableFootprints(&desc, 0, UINT(desc.MipLevels) * desc.DepthOrArraySize,
            0, nullptr, nullptr, nullptr, &bytes);
        return bytes == Unknown ? Unknown : buffer(bytes);
    };
    const auto texture = [&](DXGI_FORMAT format, UINT w, UINT h, UINT16 slices = 1, UINT16 mips = 1,
                             D3D12_RESOURCE_FLAGS flags = D3D12_RESOURCE_FLAG_NONE)
    {
        return w && h && slices ? size(CD3DX12_RESOURCE_DESC::Tex2D(format, w, h, slices, mips, 1, 0, flags)) : Bytes(0);
    };
    const auto depth = [&](UINT w, UINT h, UINT16 slices = 1, UINT16 mips = 1)
    {
        return texture(DXGI_FORMAT_R32_TYPELESS, w, h, slices, mips, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL);
    };
    const auto color = [&](DXGI_FORMAT format, UINT w, UINT h)
    {
        return texture(format, w, h, 1, 1, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
    };
    if (primary)
    {
        const Bytes vertex = buffer(scene.VertexBytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        const Bytes index = buffer(scene.IndexBytes);
        add(Resource::Geometry, Add(vertex, index), {scene.VertexBytes, scene.IndexBytes, scene.Revision}, true);
        const UINT maxMip = value(L"Render.Textures.MaterialMaxDimension");
        Bytes textureBytes = scene.LoadedMaterialBytes.value_or(0);
        if (!scene.LoadedMaterialBytes)
        {
            Bytes largestUpload = 0, allUploads = 0;
            for (auto desc : scene.Textures)
            {
                desc = Detail::MaterialTexture(desc, maxMip);
                textureBytes = Add(textureBytes, size(desc));
                const Bytes upload = transfer(desc);
                allUploads = Add(allUploads, upload);
                largestUpload = (std::max)(largestUpload, upload);
            }
            const Bytes uploadBudget = Multiply(value(L"Loading.TransientBudgetMiB"), MiB);
            result.TextureUpload = (std::max)(largestUpload, (std::min)(uploadBudget, allUploads));
        }
        add(Resource::Textures, textureBytes, {maxMip, scene.Revision, scene.Textures.size()}, true);
        // The final skin-output reserve copies from the still-live source VB into the larger VB.
        const auto previousVertex = buffer(scene.VertexBytes - scene.PosedVertexBytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        result.PriorGeometry = (std::max)(previousVertex, index);
        result.GeometryUpload = buffer((std::max)(scene.VertexBytes, scene.IndexBytes));
        result.TransientBytes = uma ? (std::max)(Add(result.PriorGeometry, result.GeometryUpload), result.TextureUpload)
            : result.PriorGeometry;

        const auto rgba = color(DXGI_FORMAT_R8G8B8A8_UNORM, width, height);
        const auto motion = color(DXGI_FORMAT_R16G16_FLOAT, width, height);
        const auto hdr = color(DXGI_FORMAT_R16G16B16A16_FLOAT, width, height);
        const auto z = depth(width, height);
        const bool prepass = v.Int(L"Render.DepthNormals.PrepassEnabled") != 0;
        const Bytes gbuffer = Add(Add(rgba, motion), Add(Multiply(hdr, 3), z));
        add(Resource::GBuffer, Multiply(gbuffer, frames), {width, height, frames});
        if (prepass) add(Resource::PrepassNormals, Multiply(hdr, frames), {width, height, frames});
    }

    const int post = owner(L"Render.Post.Adapter");
    const UINT upscaler = value(L"Render.Upscaler.Provider"), preset = value(L"Render.Upscaler.Quality");
    const UINT frameGeneration = value(L"Render.FrameGeneration.Provider");
    if (primary || owns(post))
    {
        // A failed remote presentation path can return to the two-buffer scene swapchain.
        constexpr UINT swapBuffers = 2;
        add(Resource::Swapchain, Multiply(color(DXGI_FORMAT_R8G8B8A8_UNORM, outputWidth, outputHeight), swapBuffers),
            {outputWidth, outputHeight, swapBuffers});
    }
    const Bytes posedBuffer = !primary && scene.PosedVertexBytes ? buffer(scene.VertexBytes) : 0;
    UINT sunPoseLanes = 0, localPoseLanes = 0, localPoseModes = 0;
    const UINT sun = value(L"Render.Shadows.Sun.Resolution");
    const int sunOwner = owner(L"Render.Shadows.Sun.Adapter");
    if (sun && (primary || owns(sunOwner)))
    {
        const Bytes atlas = depth(2 * sun, 2 * sun);
        const UINT cascades = value(L"Render.Shadows.Sun.CascadeCount");
        const UINT nearCount = value(L"Render.Shadows.Sun.NearCascades");
        const UINT16 remoteCount = local(sunOwner) ? 0 : UINT16(cascades - (std::min)(cascades, nearCount));
        // Latest retains a separate Exact lane to render cascades when no publication can be reused.
        const UINT ownerLanes = remoteCount ? 1u + UINT(value(L"Render.Shadows.Sun.CrossSync") == UINT(ShadowCrossSync::Latest)) : 0u;
        const auto tileShape = CD3DX12_RESOURCE_DESC::Tex2D(DXGI_FORMAT_R32_TYPELESS, sun, sun, remoteCount, 1, 1, 0,
            primary ? D3D12_RESOURCE_FLAG_NONE : D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        const Bytes tiles = remoteCount ? size(tileShape) : 0;
        const Bytes shared = uma && remoteCount ? transfer(tileShape) : 0;
        if (primary || remoteCount)
        {
            const Bytes atlases = Multiply(atlas, primary ? 1u : ownerLanes);
            const Bytes transfers = Multiply(Add(tiles, shared), ownerLanes);
            add(Resource::Sun, Multiply(Add(atlases, transfers), frames), {sun, frames, remoteCount, ownerKey(sunOwner), ownerLanes});
        }
        sunPoseLanes = primary ? 0u : ownerLanes;
    }
    const auto profile = GetLocalShadowProfile(value(L"Render.Shadows.Local.Resolution"));
    const UINT pages = value(L"Render.Shadows.Local.AtlasCount");
    if (profile.Page && pages)
    {
        UINT ownedPages = 0;
        bool exact = false, latest = false;
        std::vector<Bytes> owners{profile.Page, pages, frames};
        for (UINT i = 0; i < pages; ++i)
        {
            const int pageOwner = owner(LocalShadowPageAdapterName(i));
            ownedPages += owns(pageOwner);
            if (!primary && owns(pageOwner))
            {
                const bool async = v.Int(LocalShadowPageCrossSyncName(i), int(ShadowCrossSync::Exact)) == int(ShadowCrossSync::Latest);
                latest |= async;
                exact |= !async;
            }
            owners.push_back(ownerKey(pageOwner));
        }
        const Bytes outputDepth = primary ? depth(profile.Page, profile.Page, UINT16(pages)) : 0;
        const Bytes staticDepth = depth(profile.Page, profile.Page, UINT16(ownedPages));
        // A remote frame can transfer a whole page or a set of packed tiles. Budget up to their page area per slot.
        const UINT remotePages = primary ? pages - ownedPages : ownedPages;
        const auto packed = CD3DX12_RESOURCE_DESC::Tex2D(DXGI_FORMAT_R32_TYPELESS, profile.Page, profile.Page,
            UINT16(remotePages), 1, 1, 0, primary ? D3D12_RESOURCE_FLAG_NONE : D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        const Bytes tiles = remotePages ? size(packed) : 0;
        const Bytes shared = uma && remotePages ? transfer(packed) : 0;
        const Bytes atlases = primary ? Add(outputDepth, staticDepth) : Multiply(staticDepth, 2);
        add(Resource::LocalShadows, Multiply(Add(atlases, Add(tiles, shared)), frames), {});
        result.Allocations[size_t(Resource::LocalShadows)].Shape = std::move(owners);
        localPoseLanes = UINT(exact) + UINT(latest);
        localPoseModes = UINT(exact) | (UINT(latest) << 1);
    }
    if (posedBuffer && (sunPoseLanes || localPoseLanes))
    {
        add(Resource::ShadowBaseline, posedBuffer, {scene.VertexBytes});
        add(Resource::SunVertices, Multiply(posedBuffer, frames * sunPoseLanes),
            {scene.VertexBytes, frames, Bytes(value(L"Render.Shadows.Sun.CrossSync"))});
        add(Resource::LocalShadowVertices, Multiply(posedBuffer, frames * localPoseLanes), {scene.VertexBytes, frames, localPoseModes});
    }

    const UINT probeQuality = (std::min)(4u, quality(L"Render.ReflectionProbes.Enabled", L"Render.ReflectionProbes.Quality"));
    if (probeQuality)
    {
        const bool usePreset = v.Int(L"Render.ReflectionProbes.UseQualityPreset") != 0;
        const UINT authoredCount = value(L"Render.ReflectionProbes.Count");
        const UINT count = usePreset || !authoredCount ? probeQuality : authoredCount;
        const UINT side = usePreset ? BistroReflections::Side(probeQuality) : value(L"Render.ReflectionProbes.Resolution");
        const UINT16 mips = UINT16(GDX12RenderHelpers::MipCount(side)), faces = 6;
        constexpr auto hdr = DXGI_FORMAT_R16G16B16A16_FLOAT;
        const auto cube = [&](UINT countFaces, D3D12_RESOURCE_FLAGS flags)
        {
            return texture(hdr, side, side, UINT16(countFaces), mips, flags);
        };
        UINT captures = 0;
        result.Probes.resize(count);
        for (UINT i = 0; i < count; ++i)
        {
            const int adapter = i < BistroReflections::AdapterNames.size() ? owner(BistroReflections::AdapterNames[i]) : -1;
            const int first = v.Int(L"Render.ReflectionProbes.First.Implementation", -1);
            const UINT implementation = i == 0 && first >= 0 ? UINT(first) : value(L"Render.ReflectionProbes.Implementation");
            auto& probe = result.Probes[i];
            const auto part = [&](Footprint::Allocation& allocation, Bytes bytes)
            {
                allocation = {bytes, {side, count, ownerKey(adapter)}};
                result.TechniqueBytes = Add(result.TechniqueBytes, bytes);
            };
            if (owns(adapter))
            {
                ++captures;
                part(probe.Raw, cube(faces, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET));
                if (implementation == 1)
                {
                    part(probe.BakedColor, texture(hdr, side, side, faces, 1, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET));
                    part(probe.BakedDepth, depth(side, side, faces));
                }
            }
            if (uma && !local(adapter) && (primary || owns(adapter)))
                part(probe.Transfer, transfer(CD3DX12_RESOURCE_DESC::Tex2D(hdr, side, side, faces, mips)));
        }
        const UINT published = primary ? count : captures;
        add(Resource::ProbeOutput, cube(faces * published, D3D12_RESOURCE_FLAG_NONE), {side, published});
        if (captures)
        {
            add(Resource::ProbeDepth, depth(side, side, faces, mips), {side});
            add(Resource::ProbeFilter, cube(faces, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS), {side});
            if (posedBuffer) add(Resource::ProbeVertices, posedBuffer, {scene.VertexBytes});
        }
    }

    if (v.Int(L"Render.CloudPicture.Enabled") && (primary || owns(owner(L"Render.CloudPicture.Adapter"))))
    {
        const UINT choice = value(L"Render.CloudPicture.Quality");
        const auto& sizes = BistroRender::CloudPictureSizes;
        const Size picture = choice < sizes.size() ? Size(sizes[choice]) :
            Size{value(L"Render.CloudPicture.Width"), value(L"Render.CloudPicture.Height")};
        const auto bytes = texture(DXGI_FORMAT_R8G8B8A8_UNORM, picture.first, picture.second, 1, 1,
            D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        add(Resource::CloudPicture, Multiply(bytes, frames), {picture.first, picture.second, frames, ownerKey(owner(L"Render.CloudPicture.Adapter"))});
    }

    const auto skySource = SkySource(value(L"Render.Sky.Source"));
    const UINT sky = skySource == SkySource::SkyBox ? quality(L"Render.Sky.SkyBox.Enabled", L"Render.Sky.SkyBox.Quality") : 0;
    const UINT atmosphere = skySource == SkySource::SkyAtmosphere ?
        quality(L"Render.Sky.Atmosphere.Enabled", L"Render.Sky.Atmosphere.Quality") : 0;
    const UINT cloud = atmosphere ? quality(L"Render.Sky.Clouds.Enabled", L"Render.Sky.Clouds.Quality") : 0;
    const int skyView = owner(L"Render.Sky.SkyView.Adapter"), aerial = owner(L"Render.Sky.AerialPerspective.Adapter");
    const int clouds = owner(L"Render.Sky.Clouds.Adapter");
    constexpr auto hdr = DXGI_FORMAT_R16G16B16A16_FLOAT;
    constexpr auto uav = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    if (primary && (sky || atmosphere))
    {
        const UINT cube = ResolveSkyIBLSettings({}, sky ? sky : atmosphere).CubeResolution;
        add(Resource::SkyDiffuse, texture(hdr, 32, 32, 6, 1, uav), {Bytes(skySource)});
        add(Resource::SkySpecular, texture(hdr, 128, 128, 6, 8, uav), {Bytes(skySource)});
        add(Resource::SkyCube, texture(hdr, cube, cube, 6, UINT16(GDX12RenderHelpers::MipCount(cube)), uav),
            {Bytes(skySource), cube});
        if (sky) add(Resource::SkySourceTexture, texture(DXGI_FORMAT_R8G8B8A8_UNORM, 1024, 1024, 6, 11), {});
    }
    if (atmosphere)
    {
        const auto shape = ResolveSkyAtmosphereSettings({}, atmosphere);
        if (primary)
        {
            add(Resource::Transmittance, texture(hdr, shape.TransmittanceWidth, shape.TransmittanceHeight, 1, 1, uav),
                {shape.TransmittanceWidth, shape.TransmittanceHeight});
            add(Resource::MultipleScattering, texture(hdr, shape.MultipleScatteringSize, shape.MultipleScatteringSize, 1, 1, uav),
                {shape.MultipleScatteringSize});
        }
        if (primary || owns(skyView))
        {
            const auto view = texture(hdr, shape.SkyViewWidth, shape.SkyViewHeight, 1, 1, uav);
            add(Resource::SkyView, Multiply(view, (primary ? 2 : 1) + (uma && !local(skyView) ? frames + 2 : 0)),
                {shape.SkyViewWidth, shape.SkyViewHeight, frames, ownerKey(skyView)});
        }
        if (primary || owns(aerial))
        {
            const auto lut = size(CD3DX12_RESOURCE_DESC::Tex3D(hdr, shape.AerialWidth, shape.AerialHeight,
                UINT16(shape.AerialDepth), 1, uav));
            add(Resource::Aerial, Multiply(lut, 2 * (1 + (uma && !local(aerial) ? frames + 2 : 0))),
                {shape.AerialWidth, shape.AerialHeight, shape.AerialDepth, frames, ownerKey(aerial)});
        }
    }
    if (cloud && (primary || owns(clouds)))
    {
        auto desc = BistroRender::SceneEnvironment::CloudTransferShape(width, height, cloud);
        desc.Flags = uav;
        const Bytes bytes = Multiply(size(desc), 1 + (uma && !local(clouds) ? frames : 0));
        add(Resource::Clouds, bytes, {desc.Width, desc.Height, frames, ownerKey(clouds)});
        result.Allocations[size_t(Resource::Clouds)].RetiresBeforeReplacement = bytes;
    }

    const UINT ao = quality(L"Render.AO.Enabled", L"Render.AO.Quality");
    const int aoOwner = owner(L"Render.AO.Adapter");
    const UINT aoImpl = value(L"Render.AO.Implementation"), aoResolution = value(L"Render.AO.Resolution");
    if (ao && (primary || owns(aoOwner)))
    {
        const bool half = aoResolution == UINT(GDX12AOResolution::Half);
        if (primary && local(aoOwner) && aoImpl < 3)
        {
            // SceneLighting owns one SceneAO per frame slot. Grid textures persist across sample-count changes.
            const UINT w = half ? (width + 1) / 2 : width, h = half ? (height + 1) / 2 : height;
            const auto work = [&](DXGI_FORMAT format) { return texture(format, w, h, 1, 1, uav); };
            const auto point = GDX12AOExecutionPoint(value(L"Render.AO.ExecutionPoint"));
            const bool early = v.Int(L"Render.DepthNormals.PrepassEnabled") &&
                (point == GDX12AOExecutionPoint::AfterDepthPrepass || (point == GDX12AOExecutionPoint::Auto &&
                    v.Int(L"Render.Queues.AsyncEnabled") && v.Int(L"Render.AO.AsyncCompute")));
            const bool denoise = v.Int(L"Render.AO.DenoisePasses", -1) != 0;
            const auto scalar = work(DXGI_FORMAT_R32_FLOAT);
            const auto target = [&](Resource id, Bytes bytes, DXGI_FORMAT format)
            {
                add(id, Multiply(bytes, frames), {w, h, frames, Bytes(format)});
            };
            add(Resource::AoOutput, Multiply(texture(DXGI_FORMAT_R32_FLOAT, width, height, 1, 1, uav), frames),
                {width, height, frames});
            target(Resource::AoNormals, work(hdr), hdr);
            if (half) target(Resource::AoHalf, scalar, DXGI_FORMAT_R32_FLOAT);
            if (half || early) target(Resource::AoDepth, scalar, DXGI_FORMAT_R32_FLOAT);
            const auto visibility = aoImpl == 2 ? DXGI_FORMAT_R8_UINT : DXGI_FORMAT_R32_FLOAT;
            target(Resource::AoVisibility, work(visibility), visibility);
            if (denoise) target(Resource::AoDenoise, work(visibility), visibility);
            if (aoImpl == 2)
            {
                target(Resource::AoEdges, work(DXGI_FORMAT_R8_UNORM), DXGI_FORMAT_R8_UNORM);
                const UINT mw = (w + 15) / 16 * 16, mh = (h + 15) / 16 * 16;
                add(Resource::AoMips, Multiply(texture(DXGI_FORMAT_R32_FLOAT, mw, mh, 1, 5, uav), frames),
                    {mw, mh, frames});
            }
        }
        else
        {
            // Remote sharing/history and the CACAO SDK still use a per-slot estimate.
            add(Resource::AmbientOcclusion, Multiply(pixels * (half ? 12 : 24), frames),
                {aoImpl, aoResolution, width, height, frames, ownerKey(aoOwner)});
        }
    }
    const int gridOwner = owner(L"Render.LightGrid.Adapter");
    if (primary || owns(gridOwner))
    {
        const UINT tile = (std::max)(1u, value(L"Render.LightGrid.Cluster.TileSize"));
        const UINT slices = (std::max)(1u, value(L"Render.LightGrid.Cluster.DepthSlices"));
        const Bytes masks = ((Bytes(width) + tile - 1) / tile) * ((Bytes(height) + tile - 1) / tile) * slices * 5 * sizeof(UINT);
        add(Resource::LightGrid, masks * frames, {width, height, tile, slices, frames, ownerKey(gridOwner)});
    }
    const int wboit = owner(L"Render.WBOIT.Adapter");
    if (primary || owns(wboit))
    {
        const Bytes working = pixels * 24;
        const Bytes shared = uma && !local(wboit) ?
            Add(transfer(CD3DX12_RESOURCE_DESC::Tex2D(hdr, width, height)),
                transfer(CD3DX12_RESOURCE_DESC::Tex2D(DXGI_FORMAT_R32_TYPELESS, width, height))) : 0;
        add(Resource::Transparency, Multiply(Add(working, shared), frames), {width, height, frames, ownerKey(wboit)});
    }
    const UINT ssr = quality(L"Render.SSR.Enabled", L"Render.SSR.Quality");
    const UINT blur = quality(L"Render.MotionBlur.Enabled", L"Render.MotionBlur.Quality");
    const UINT dof = quality(L"Render.DOF.Enabled", L"Render.DOF.Quality");
    if (primary)
    {
        add(Resource::PostColor, pixels * 8, {width, height});
        if (ssr && !GDX12SSSRPass::UnsupportedReason(device))
            add(Resource::SSR, pixels * 64, {width, height});
    }
    if (primary || owns(post))
    {
        // The primary stack can retain resources while remote Post runs and handles fallback.
        const Bytes stack = ownerKey(post);
        if (blur) add(Resource::MotionBlur, pixels * 16, {width, height, stack});
        if (dof && !GDX12DepthOfFieldPass::UnsupportedReason(device))
            add(Resource::Dof, pixels * 24, {width, height, stack});
        add(Resource::PostOutput, displayPixels * 8, {outputWidth, outputHeight, stack});
        if (frameGeneration)
            add(Resource::FrameGeneration, displayPixels * 48, {outputWidth, outputHeight, frameGeneration, stack});
        const bool restart = !v.Override(L"Render.Reconstruction.Restart").empty();
        if (upscaler == UINT(GDX12UpscalerProvider::NIS))
        {
            const auto coefficients = GDX12NISUpscalePass::CoefficientTextureDesc();
            const auto tables = Multiply(size(coefficients), GDX12NISUpscalePass::CoefficientCount);
            const auto outputTexture = texture(GDX12NISUpscalePass::OutputFormat, outputWidth, outputHeight, 1, 1, uav);
            // Setup waits for both coefficient uploads before the output texture is created.
            const auto uploads = uma ? Multiply(transfer(coefficients), GDX12NISUpscalePass::CoefficientCount) : 0;
            add(Resource::NisTables, tables, {preset, stack, restart});
            add(Resource::Reconstruction, (std::max)(outputTexture, uploads),
                {upscaler, preset, outputWidth, outputHeight, stack, restart});
        }
        else if (upscaler)
            add(Resource::Reconstruction, displayPixels * 48,
                {upscaler, preset, width, height, outputWidth, outputHeight, stack, restart});
    }
    const int hud = owner(L"Render.GameHUD.Adapter");
    if (v.Int(L"Render.GameHUD.Enabled") && (primary || owns(hud)))
        add(Resource::Hud, displayPixels * 4 * frames, {outputWidth, outputHeight, frames, ownerKey(hud)});
    const UINT canvasQuality = value(L"Render.WorldCanvas.Quality");
    for (size_t i = 0; i < result.Canvases.size(); ++i)
    {
        const auto& poster = BistroUICanvases::Posters[i];
        const int deviceIndex = poster.Adapter ? owner(poster.Adapter) : -1;
        if (!primary && !owns(deviceIndex)) continue;
        const auto canvasProfile = Engine::UI::GetCanvasProfile(poster.Size, Engine::UI::CanvasQuality(canvasQuality));
        const Bytes bytes = (Bytes(canvasProfile.RasterSize.Width) * canvasProfile.RasterSize.Height +
            2 * Bytes(canvasProfile.EffectsSize.Width) * canvasProfile.EffectsSize.Height) * 4 * frames;
        result.Canvases[i] = {bytes, {canvasProfile.RasterSize.Width, canvasProfile.RasterSize.Height,
            canvasProfile.EffectsSize.Width, canvasProfile.EffectsSize.Height, frames, ownerKey(deviceIndex)}};
        result.TechniqueBytes = Add(result.TechniqueBytes, bytes);
    }

    const int waterOwner = owner(L"Render.Water.Adapter");
    if (quality(L"Render.Water.Enabled", L"Render.Water.Quality") && (primary || owns(waterOwner)))
    {
        const UINT presetCount = value(L"Render.Water.PresetParticleCount");
        const UINT target = presetCount ? presetCount : value(L"Render.Water.ParticleCount");
        // The basin seed rounds each lattice axis, including an even count on X for mirroring.
        const Bytes count = target ? Bytes(target) + target / 10 + 16 : 0;
        Bytes sortCapacity = 1;
        while (sortCapacity < count) sortCapacity <<= 1;
        const UINT containers = value(L"Render.Water.Count");
        const Bytes simulation = 3 * buffer(count * 24, uav) + buffer(count * 8, uav) +
            buffer(sortCapacity * 8, uav) + buffer(sortCapacity * 4, uav);
        const Bytes seed = uma ? buffer(count * 24) : 0;
        const Bytes solver = count && owns(waterOwner) ? Add(simulation, seed) : 0;
        const Bytes display = buffer(count * 16, owns(waterOwner) ? uav : D3D12_RESOURCE_FLAG_NONE);
        // An imported snapshot is system memory and contributes to LOCAL usage on UMA.
        if (!local(waterOwner) && count && containers)
            result.WaterSharedBytes = Multiply(buffer(Multiply(count * 16, containers), D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER),
                Bytes(frames) + 1);
        add(Resource::WaterSolver, Multiply(solver, containers), {count, containers, ownerKey(waterOwner)});
        add(Resource::WaterDisplay, Multiply(display, Bytes(frames) * containers), {count, frames, containers, ownerKey(waterOwner)});
        auto& ring = result.Allocations[size_t(Resource::WaterShared)];
        ring.Shape = {count, frames, containers, ownerKey(waterOwner)};
        if (uma) add(Resource::WaterShared, result.WaterSharedBytes, {count, frames, containers, ownerKey(waterOwner)});
    }
    const UINT grass = quality(L"Render.Grass.Enabled", L"Render.Grass.Quality");
    const UINT patchCount = value(L"Render.Grass.Count");
    if (primary && grass && patchCount)
    {
        GDX12GrassSettings author;
        author.Implementation = GDX12GrassImplementation(value(L"Render.Grass.Implementation"));
        author.ExtentsCm = {v.Float(L"Render.Grass.ExtentsXCm", 500.f), v.Float(L"Render.Grass.ExtentsZCm", 500.f)};
        author.DensityPerSquareMetre = v.Float(L"Render.Grass.DensityPerSquareMetre", 0.f);
        author.MaxBlades = value(L"Render.Grass.MaxBlades");
        author.Segments = value(L"Render.Grass.Segments");
        const auto settings = ResolveGrassSettings(author, int(grass));
        const UINT blades = GrassBladeCount(settings), segments = settings.Segments;
        const UINT ribbons = settings.Implementation == GDX12GrassImplementation::CrossedRibbons ? 2 : 1;
        const Bytes vertices = ((segments + 1) + ((std::max)(1u, segments / 2) + 1)) * 2 * ribbons + 4;
        // Procedurally seeded Bistro patches bind one dummy root when there are no authored positions.
        const Bytes roots = buffer((std::max)(size_t(1), settings.RootsCm.size()) * sizeof(XMFLOAT3));
        add(Resource::GrassRoots, Multiply(roots, Bytes(patchCount) * frames * (uma ? 2 : 1)), {patchCount, frames});
        add(Resource::GrassVertices, Multiply(buffer(Bytes(blades) * vertices * 44, uav), Bytes(patchCount) * frames),
            {patchCount, frames});
        // GDX12GrassRenderer shares one index buffer across all patches.
        add(Resource::GrassIndices, buffer(Bytes(blades) * segments * 6 * ribbons * 4, uav), {});
    }
    const UINT wind = quality(L"Render.Wind.Enabled", L"Render.Wind.Quality");
    const int windOwner = owner(L"Render.Wind.Adapter");
    if (wind && v.Int(L"Render.Wind.FieldEnabled") && (primary || owns(windOwner)))
    {
        GDX12WindSettings author;
        author.Implementation = GDX12WindImplementation(value(L"Render.Wind.Algorithm"));
        author.GridResolution = value(L"Render.Wind.GridResolution");
        const UINT side = ResolveWindSettings(author, int(wind)).GridResolution;
        const UINT fields = (std::max)(1u, patchCount);
        const Bytes memory = Bytes(side) * side * 16 * (owns(windOwner) ? frames + 4 : frames) * fields;
        add(Resource::Wind, memory, {side, frames, fields, ownerKey(windOwner), UINT(author.Implementation)});
    }
    const UINT particles = quality(L"Render.Particles.Enabled", L"Render.Particles.Quality");
    const int particleOwner = owner(L"Render.Particles.Adapter");
    if (particles && (primary || owns(particleOwner)))
    {
        const Bytes count = BistroParticles::GetBudget(particles);
        const bool draw = v.Int(L"Render.Particles.DrawEnabled") != 0;
        if (owns(particleOwner))
            add(Resource::ParticleSolver, count * 84, {count, ownerKey(particleOwner)});
        if (draw)
            add(Resource::ParticleDraw, count * frames * 32, {count, frames, ownerKey(particleOwner)});
    }
    return result;
}

inline Bytes PeerTechniqueBytes(const ConsoleModule& console, GDX12Device& peer, Size output, int hardwareIndex,
                                const Scene& scene, const ConsoleVariablePatch& patch = {}, Size internal = {})
{
    return Demand(console, peer, output, scene, patch, internal, hardwareIndex).TechniqueBytes;
}

inline std::string CheckWorkingMemory(GDX12Device& device, const Footprint& requested, const Footprint& resident,
                                      Bytes waterSharedResident, bool checkSystem)
{
    const auto changed = [&](Resource resource) {
        const auto& next = requested.Allocations[size_t(resource)];
        const auto& old = resident.Allocations[size_t(resource)];
        return next.Shape != old.Shape || next.Size > old.Size;
    };
    const Bytes upload = (std::max)(changed(Resource::Geometry) ? requested.GeometryUpload : 0,
        changed(Resource::Textures) ? requested.TextureUpload : 0);
    const auto water = size_t(Resource::WaterShared);
    const Bytes shared = requested.Allocations[water].Shape != resident.Allocations[water].Shape ? requested.WaterSharedBytes :
        requested.WaterSharedBytes - (std::min)(requested.WaterSharedBytes, waterSharedResident);
    // Geometry/material uploads retire before the solver opens the shared ring.
    const Bytes required = (std::max)(upload, shared);
    if (!required) return {};
    if (checkSystem)
    {
        MEMORYSTATUSEX memory{sizeof(memory)};
        if (!GlobalMemoryStatusEx(&memory)) return "System memory budget unavailable";
        const auto available = (std::min)(memory.ullAvailPhys, memory.ullAvailPageFile);
        if (required > available)
            return "Estimated upload/shared memory " + std::to_string(required / MiB + (required % MiB != 0)) +
                " MiB, available system RAM/commit " + std::to_string(available / MiB) + " MiB";
    }
    if (!Detail::Uma(device))
    {
        DXGI_QUERY_VIDEO_MEMORY_INFO info{};
        if (!device.GetAdapter() || FAILED(device.GetAdapter()->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL, &info)))
            return "DXGI NON_LOCAL budget unavailable";
        const auto available = Detail::Headroom(info.Budget, info.CurrentUsage);
        if (required > available)
            return "Estimated upload/shared memory " + std::to_string(required / MiB + (required % MiB != 0)) +
                " MiB, available DXGI NON_LOCAL " + std::to_string(available / MiB) + " MiB";
    }
    return {};
}

inline Bytes AllocationGrowth(const Footprint::Allocation& next, const Footprint::Allocation& old, bool retired = false)
{
    if (next.Size == Unknown) return Unknown;
    const Bytes reusable = retired || next.Shape == old.Shape ? old.Size : old.RetiresBeforeReplacement;
    return Detail::Uncovered(next.Size, reusable == Unknown ? 0 : reusable);
}

inline Bytes AdditionalShadowBytes(const Footprint& requested, const Footprint& resident)
{
    Bytes additional = 0;
    for (const auto resource : {Resource::Sun, Resource::LocalShadows, Resource::ShadowBaseline,
        Resource::SunVertices, Resource::LocalShadowVertices})
        additional = Add(additional, AllocationGrowth(requested.Allocations[size_t(resource)],
            resident.Allocations[size_t(resource)]));
    return additional;
}

inline Bytes AdditionalBytes(const Footprint& requested, const Footprint& resident)
{
    Bytes additional = 0, earlyAdditional = 0;
    for (size_t i = 0; i < requested.Allocations.size(); ++i)
    {
        const auto& next = requested.Allocations[i];
        const auto& old = resident.Allocations[i];
        // Grass buffers retain their capacity on shrink and allocate a replacement on growth.
        const bool grassGrows = i >= size_t(Resource::GrassRoots) && i <= size_t(Resource::GrassIndices) && next.Size > old.Size;
        const Bytes bytes = grassGrows ? next.Size : AllocationGrowth(next, old);
        additional = Add(additional, bytes);
        if (i <= size_t(Resource::PrepassNormals)) earlyAdditional = Add(earlyAdditional, bytes);
    }
    const Footprint::Probe empty{};
    for (size_t i = 0; i < requested.Probes.size(); ++i)
    {
        const auto& next = requested.Probes[i];
        const auto& old = i < resident.Probes.size() ? resident.Probes[i] : empty;
        // The reflection pass flushes and clears the old captures before rebuilding a changed topology.
        const bool clearsCaptures = requested.Probes.size() != resident.Probes.size();
        for (auto part : {&Footprint::Probe::Raw, &Footprint::Probe::BakedColor, &Footprint::Probe::BakedDepth})
            additional = Add(additional, AllocationGrowth(next.*part, old.*part, clearsCaptures));
        additional = Add(additional, AllocationGrowth(next.Transfer, old.Transfer));
    }
    for (size_t i = 0; i < requested.Canvases.size(); ++i)
        additional = Add(additional, AllocationGrowth(requested.Canvases[i], resident.Canvases[i]));
    const auto changed = [&](Resource resource)
    {
        const auto i = size_t(resource);
        return requested.Allocations[i].Size > resident.Allocations[i].Size ||
            requested.Allocations[i].Shape != resident.Allocations[i].Shape;
    };

    // CurrentUsage already includes the old live geometry. Charge only the part of the predicted overlap that is new.
    const Bytes liveGeometry = resident.Allocations[size_t(Resource::Geometry)].Size;
    const Bytes geometryScratch = changed(Resource::Geometry) ?
        Add(Detail::Uncovered(requested.PriorGeometry, liveGeometry),
            requested.UnifiedMemory ? requested.GeometryUpload : 0) : 0;
    const Bytes textureScratch = changed(Resource::Textures) && requested.UnifiedMemory ? requested.TextureUpload : 0;
    const Bytes transient = (std::max)(geometryScratch, textureScratch);
    const bool frameTechniquesLive = std::any_of(resident.Allocations.begin() + size_t(Resource::Sun), resident.Allocations.end(),
        [](const Footprint::Allocation& allocation) { return allocation.Size != 0; });
    return (std::max)(additional, Add(frameTechniquesLive ? additional : earlyAdditional, transient));
}

inline Estimate Check(GDX12Device& device, const Footprint& requested, const Footprint& resident,
    bool dxgiBudgetOnly = false)
{
    return Detail::Capacity(device, AdditionalBytes(requested, resident), dxgiBudgetOnly);
}
}
