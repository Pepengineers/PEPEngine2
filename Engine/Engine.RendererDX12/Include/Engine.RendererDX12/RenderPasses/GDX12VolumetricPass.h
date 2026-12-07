#pragma once
#include "Engine.RendererDX12/RenderPasses/GDX12RenderPass.h"

// Input 0: linear RGBA16F HDR. Input 1: matching reverse-Z depth.
// Output 0: composited HDR. Output 1: premultiplied RGBA16F volume or R16F fog mask.
class GDX12VolumetricPass final : public GDX12RenderPass
{
public:
    enum class Effect { LocalVolume, HeightFog };
    explicit GDX12VolumetricPass(Effect effect);
    void Initialize() override;
    void Execute(GDX12CommandList* commands) override;
    void Resize() override;

    // Positions, heights and distances in metres. Density and falloff in inverse metres.
    struct VolumeParameters
    {
        XMFLOAT3 BoxMin = {-1, -1, -1};
        float Density = 1;
        XMFLOAT3 BoxMax = {1, 1, 1};
        float StepSize = 0.25f;
        XMFLOAT3 Color = {1, 1, 1};
        float MaxOpacity = 1;
        float TimeSeconds = 0;
    } Volume;
    struct FogParameters
    {
        XMFLOAT3 Color = {1, 1, 1};
        float Density = 0.01f;
        float HeightFalloff = 0.1f, BaseHeight = 0, StartDistance = 0, MaxOpacity = 1;
        float MaxDistance = 10000;
    } Fog;

private:
    Effect _effect;
    GDX12Texture _color, _layer;
    std::unique_ptr<GDX12RootSignature> _root;
    ComPtr<ID3D12PipelineState> _trace, _composite;
};
