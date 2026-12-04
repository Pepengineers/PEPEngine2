#pragma once
#include "Engine.RendererDX12/RenderPasses/GDX12RenderPass.h"
#include "Engine.RendererDX12/GDX12RootSignature.h"

class GDX12NISUpscalePass final : public GDX12RenderPass
{
public:
    static constexpr DXGI_FORMAT OutputFormat = DXGI_FORMAT_R16G16B16A16_FLOAT;
    static constexpr UINT CoefficientCount = 2;
    static D3D12_RESOURCE_DESC CoefficientTextureDesc();
    explicit GDX12NISUpscalePass(float ratio = 1.5f);
    std::pair<UINT, UINT> RenderSize(UINT width, UINT height) const;
    void Setup(GDX12DeviceResources* resources, RenderPipelineCommonData* common) override;
    void QueryRenderTargetResolution() override;
    void Initialize() override;
    void Resize() override;
    void Execute(GDX12CommandList* commands) override;

private:
    void CreateScaler();

    const float _ratio;
    UINT _blockWidth = 0;
    UINT _blockHeight = 0;
    std::unique_ptr<GDX12RootSignature> _root;
    ComPtr<ID3D12PipelineState> _pipeline;
    std::array<GDX12Texture, CoefficientCount> _coefficients;
    GDX12Texture _output;
};
