#pragma once

#include <cstdint>
#include <optional>
#include "Engine.RendererDX12/D3DHelpers.h"

#include "Engine.Core/Types/TextureTypes.h"

class GDX12Texture;

enum class MaterialType : std::uint8_t
{
	Opaque = 0,
	Masked = 1,
	Transparent = 2,
	WorldCanvas = 3,
};

struct GPUTexture
{
	std::string Name;
	GDX12Texture* PrimaryDeviceTexture = nullptr;
    uint64_t CPUSourceBytes = 0;
    std::optional<uint32_t> MaterialMaxDimension;
};

class GDX12Material
{
public:
    uint64_t GetRevision() const { return _revision; }
	std::string Name;

	GPUTexture* Diffuse;
	GPUTexture* Normal;
	GPUTexture* Specular;
	GPUTexture* RoughnessMap;
	GPUTexture* Emissive;
	GPUTexture* Displacement;

	float Metallic;
	float Roughness;
	float Opacity;
	Vector3 SpecularColor;
	Vector3 EmissiveColor;
	bool HasNormalMap;
	bool HasSpecularMap;
	bool HasRoughnessMap;
	bool HasEmissiveMap;
	bool UseBakedLighting;
	MaterialType Type;
    UINT ReflectionProbePreview = 0; // 0: ordinary material; otherwise one-based published cubemap slot.
	bool DirtyFlag;
	UINT _CBufferIndex;

private:
	friend class RenderModule;
	friend class GDX12DeviceResources;

	GDX12Material() : Name(""), Diffuse(nullptr), Normal(nullptr), Specular(nullptr), RoughnessMap(nullptr),
		Emissive(nullptr), Displacement(nullptr), Metallic(0.f), Roughness(1.f), Opacity(1.f),
		SpecularColor(0.04f, 0.04f, 0.04f), EmissiveColor(0.0f, 0.0f, 0.0f),
		HasNormalMap(false), HasSpecularMap(false), HasRoughnessMap(false), HasEmissiveMap(false),
		UseBakedLighting(false), DirtyFlag(true), _CBufferIndex(0), _numPrimaryFramesDirty(0), Type(MaterialType::Opaque)
	{

	}
    uint64_t _revision = 0;
	UINT _numPrimaryFramesDirty;
};
