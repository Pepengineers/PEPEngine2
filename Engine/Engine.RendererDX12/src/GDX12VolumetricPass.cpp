#include "Engine.RendererDX12/RenderPasses/GDX12VolumetricPass.h"
#include "Engine.RendererDX12/GDX12RenderHelpers.h"
#include <stdexcept>

namespace
{
    void CheckInputs(GDX12Texture& hdr, GDX12Texture& depth)
    {
        if (hdr.GetFormat() != DXGI_FORMAT_R16G16B16A16_FLOAT || !hdr.HasSRV() || !depth.HasSRV() ||
            hdr.GetWidth() != depth.GetWidth() || hdr.GetHeight() != depth.GetHeight())
            throw std::invalid_argument("Volumetrics require matching HDR and reverse-Z depth textures");
    }
}

GDX12VolumetricPass::GDX12VolumetricPass(Effect effect) : _effect(effect)
{
    _flags = RENDER_PASS_FLAG_USE_CAMERAS;
    _numInputs = 2;
    _numOutputs = 2;
    _outputs = {&_color, &_layer};
}

void GDX12VolumetricPass::Initialize()
{
    auto& hdr = *_inputs.at(0)->GetTexture();
    CheckInputs(hdr, *_inputs.at(1)->GetTexture());
    const bool fog = _effect == Effect::HeightFog;
    static_assert(sizeof(VolumeParameters) == 13 * sizeof(UINT));
    static_assert(sizeof(FogParameters) == 9 * sizeof(UINT));
    GDX12RootSignatureDesc signature;
    signature.Constants = {fog ? 9u : 13u};
    signature.NumSingleCBVSlots = 1;
    signature.NumSingleSRVSlots = 2;
    signature.NumSingleUAVSlots = 1;
    _root = std::make_unique<GDX12RootSignature>(_resources->Device, signature);
    _trace = GDX12RenderHelpers::CreateComputePipeline(_resources->Device, _root.get(),
        fog ? SHADERS_FOLDER "HeightFog.hlsl" : SHADERS_FOLDER "LocalVolume.hlsl", "Trace");
    const D3D_SHADER_MACRO fogDefine[] = {{"HEIGHT_FOG", "1"}, {}};
    _composite = GDX12RenderHelpers::CreateComputePipeline(_resources->Device, _root.get(),
        SHADERS_FOLDER "VolumetricComposite.hlsl", "Composite", fog ? fogDefine : nullptr);
    GDX12RenderHelpers::InitializeComputeTexture(_color, *_resources, hdr.GetWidth(), hdr.GetHeight(), hdr.GetFormat());
    GDX12RenderHelpers::InitializeComputeTexture(_layer, *_resources, hdr.GetWidth(), hdr.GetHeight(),
        fog ? DXGI_FORMAT_R16_FLOAT : DXGI_FORMAT_R16G16B16A16_FLOAT);
}

void GDX12VolumetricPass::Resize()
{
    auto& hdr = *_inputs.at(0)->GetTexture();
    CheckInputs(hdr, *_inputs.at(1)->GetTexture());
    _layer.Resize(hdr.GetWidth(), hdr.GetHeight());
    _color.Resize(hdr.GetWidth(), hdr.GetHeight());
}

void GDX12VolumetricPass::Execute(GDX12CommandList* commands)
{
    auto& hdr = *_inputs[0]->GetTexture();
    auto& depth = *_inputs[1]->GetTexture();
    const UINT groupsX = (_color.GetWidth() + 7) / 8;
    const UINT groupsY = (_color.GetHeight() + 7) / 8;
    auto& frame = *_resources->FrameConstants.at(_resources->CurrFrameConstantsIndex);
    commands->SetComputeRootSignature(_root.get());
    commands->SetDescriptorHeaps({_resources->SRV_UAV_Heap.get()});
    auto* list = commands->GetCommandList().Get();
    if (_effect == Effect::HeightFog)
        list->SetComputeRoot32BitConstants(0, sizeof(Fog) / sizeof(UINT), &Fog, 0);
    else
        list->SetComputeRoot32BitConstants(0, sizeof(Volume) / sizeof(UINT), &Volume, 0);
    commands->SetComputeRootConstantBufferView(1, frame.CameraCB->GetElementAddress(_commonData->ActiveCameraCBufferIndex));
    commands->ResourceBarrier({depth.GetResource()->GetNonPixelShaderResourceBarrier(),
                               _layer.GetResource()->GetUnorderedAccessBarrier()});
    commands->SetComputeSRV(0, depth.GetSRV()->GPUHandle);
    commands->SetComputeUAV(0, _layer.GetUAV()->GPUHandle);
    commands->SetPipelineState(_trace.Get());
    commands->Dispatch(groupsX, groupsY, 1);

    commands->ResourceBarrier({_layer.GetResource()->GetNonPixelShaderResourceBarrier(),
                               hdr.GetResource()->GetNonPixelShaderResourceBarrier(),
                               _color.GetResource()->GetUnorderedAccessBarrier()});
    commands->SetComputeSRV(0, hdr.GetSRV()->GPUHandle);
    commands->SetComputeSRV(1, _layer.GetSRV()->GPUHandle);
    commands->SetComputeUAV(0, _color.GetUAV()->GPUHandle);
    commands->SetPipelineState(_composite.Get());
    commands->Dispatch(groupsX, groupsY, 1);
    commands->ResourceBarrier({_color.GetResource()->GetNonPixelShaderResourceBarrier()});
}
