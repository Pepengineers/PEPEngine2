#include "Engine.RendererDX12/RenderPasses/GDX12ReconstructionPass.h"
#include "Engine.RendererDX12/RenderPasses/GDX12XeSSUpscalePass.h"
#include "Engine.RendererDX12/RenderPasses/GDX12FSRUpscalePass.h"
#include "Engine.RendererDX12/RenderPasses/GDX12DLSSUpscalePass.h"
#include "Engine.RendererDX12/RenderPasses/GDX12NISUpscalePass.h"
#include "Engine.RendererDX12/RenderPasses/GDX12TAAPass.h"
#include "Engine.Core/Logging/Logger.h"
#include <stdexcept>

namespace
{
    std::unique_ptr<GDX12RenderPass> CreateProvider(const GDX12ReconstructionSettings& s)
    {
        const auto q = s.Quality;
        switch (s.Provider)
        {
        case GDX12UpscalerProvider::Native: return {};
        case GDX12UpscalerProvider::TAA:
            switch (q)
            {
            case GDX12UpscalerQuality::Default:
            case GDX12UpscalerQuality::NativeAA: return std::make_unique<GDX12TAAPass>();
            case GDX12UpscalerQuality::Quality: return std::make_unique<GDX12TAAPass>(1.0f / 1.5f);
            case GDX12UpscalerQuality::Balanced: return std::make_unique<GDX12TAAPass>(1.0f / 1.7f);
            case GDX12UpscalerQuality::Performance: return std::make_unique<GDX12TAAPass>(0.5f);
            default: throw std::invalid_argument("TAA supports Default, NativeAA, Quality, Balanced and Performance");
            }
        case GDX12UpscalerProvider::XeSS:
        {
            const xess_quality_settings_t modes[] = { XESS_QUALITY_SETTING_ULTRA_QUALITY_PLUS,
                XESS_QUALITY_SETTING_AA, XESS_QUALITY_SETTING_QUALITY, XESS_QUALITY_SETTING_BALANCED,
                XESS_QUALITY_SETTING_PERFORMANCE, XESS_QUALITY_SETTING_ULTRA_PERFORMANCE,
                XESS_QUALITY_SETTING_ULTRA_QUALITY, XESS_QUALITY_SETTING_ULTRA_QUALITY_PLUS };
            return std::make_unique<GDX12XeSSUpscalePass>(modes[static_cast<int>(q)]);
        }
        case GDX12UpscalerProvider::FSR:
        {
            if (q > GDX12UpscalerQuality::UltraPerformance) throw std::invalid_argument("FSR does not expose UltraQuality/UltraQualityPlus");
            const FfxApiUpscaleQualityMode modes[] = { FFX_UPSCALE_QUALITY_MODE_QUALITY,
                FFX_UPSCALE_QUALITY_MODE_NATIVEAA, FFX_UPSCALE_QUALITY_MODE_QUALITY, FFX_UPSCALE_QUALITY_MODE_BALANCED,
                FFX_UPSCALE_QUALITY_MODE_PERFORMANCE, FFX_UPSCALE_QUALITY_MODE_ULTRA_PERFORMANCE };
            return std::make_unique<GDX12FSRUpscalePass>(modes[static_cast<int>(q)]);
        }
        case GDX12UpscalerProvider::DLSS:
        {
            if (q == GDX12UpscalerQuality::UltraQualityPlus) throw std::invalid_argument("DLSS does not expose UltraQualityPlus");
            const NVSDK_NGX_PerfQuality_Value modes[] = { NVSDK_NGX_PerfQuality_Value_MaxQuality, NVSDK_NGX_PerfQuality_Value_DLAA,
                NVSDK_NGX_PerfQuality_Value_MaxQuality, NVSDK_NGX_PerfQuality_Value_Balanced, NVSDK_NGX_PerfQuality_Value_MaxPerf,
                NVSDK_NGX_PerfQuality_Value_UltraPerformance, NVSDK_NGX_PerfQuality_Value_UltraQuality };
            return std::make_unique<GDX12DLSSUpscalePass>(modes[static_cast<int>(q)]);
        }
        case GDX12UpscalerProvider::NIS:
        {
            if (q == GDX12UpscalerQuality::NativeAA || q >= GDX12UpscalerQuality::UltraPerformance)
                throw std::invalid_argument("NIS supports Default/Quality/Balanced/Performance scaling without temporal AA");
            const float ratios[] = { 1.5f, 1.0f, 1.5f, 1.7f, 2.0f };
            return std::make_unique<GDX12NISUpscalePass>(ratios[static_cast<int>(q)]);
        }
        }
        throw std::invalid_argument("Unknown upscaler provider");
    }
}

std::pair<uint32_t, uint32_t> QuerySdkRenderSize(GDX12Device& device, GDX12UpscalerProvider provider,
    GDX12UpscalerQuality quality, uint32_t outputWidth, uint32_t outputHeight)
{
    if (!outputWidth || !outputHeight || quality >= GDX12UpscalerQuality::Count) return {};
    try
    {
        auto pass = CreateProvider({provider, quality});
        if (provider == GDX12UpscalerProvider::XeSS)
        {
            xess_context_handle_t context{};
            if (xessD3D12CreateContext(device.GetDevice().Get(), &context) < XESS_RESULT_SUCCESS) return {};
            xess_2d_t input{};
            const auto code = static_cast<GDX12XeSSUpscalePass&>(*pass).QuerySize(context, {outputWidth, outputHeight}, input);
            xessDestroyContext(context);
            if (code >= XESS_RESULT_SUCCESS) return {input.x, input.y};
        }
        else if (provider == GDX12UpscalerProvider::FSR)
        {
            UINT width{}, height{};
            if (static_cast<GDX12FSRUpscalePass&>(*pass).QuerySize(nullptr, outputWidth, outputHeight, width, height))
                return {width, height};
        }
        else if (provider == GDX12UpscalerProvider::DLSS)
            return static_cast<GDX12DLSSUpscalePass&>(*pass).OptimalGrid(device, outputWidth, outputHeight);
        else if (provider == GDX12UpscalerProvider::NIS)
            return static_cast<GDX12NISUpscalePass&>(*pass).RenderSize(outputWidth, outputHeight);
    }
    catch (const std::exception&) {} // Unsupported adapter/preset or SDK initialization failure.
    return {};
}

GDX12ReconstructionPass::GDX12ReconstructionPass()
{
    _flags = RENDER_PASS_FLAG_UPSCALER;
    _numInputs = 3;
    _numOutputs = 1;
    _outputs.push_back(&_output);
}

GDX12ReconstructionPass::~GDX12ReconstructionPass() { ClearDenendencies(); }

void GDX12ReconstructionPass::Setup(GDX12DeviceResources* resources, RenderPipelineCommonData* common)
{
    GDX12RenderPass::Setup(resources, common);
    Configure();
}

void GDX12ReconstructionPass::Configure()
{
    _output.Target = nullptr;
    if (_provider) _provider->ClearDenendencies();
    _provider.reset();
    _status.Requested = GetReconstructionSettings();
    _status.Effective = GDX12UpscalerProvider::Native;
    _status.FallbackReason.clear();
    try
    {
        _provider = CreateProvider(_status.Requested);
        if (_provider) _provider->Setup(_resources, _commonData);
        if (_provider && (!_commonData->DownscaledWidth || !_commonData->DownscaledHeight))
            throw std::runtime_error("SDK returned an empty render grid");
        _status.Effective = _status.Requested.Provider;
    }
    catch (const std::exception& e)
    {
        if (_provider) _provider->ClearDenendencies();
        _provider.reset();
        _status.FallbackReason = e.what();
        Log::Warning("Reconstruction", "SR fallback to native: ", _status.FallbackReason);
    }
    CheckAdmittedGrid();
    _flags = RENDER_PASS_FLAG_UPSCALER | (_provider ? _provider->GetFlags() : 0);
    _commonData->Upscaler = this;
    _commonData->RequestHistoryReset = _commonData->ResetUpscalerHistory = true;
    _needsInitialize = true;
    ++_status.Generation;
}

bool GDX12ReconstructionPass::ApplySettings()
{
    if (GetReconstructionSettings() == _status.Requested) return false;
    _resources->Device->GetCommandQueue()->Flush();
    Configure();
    return true;
}

void GDX12ReconstructionPass::LinkOutput()
{
    _output.Target = _provider ? _provider->GetOutput(0) : _inputs[2];
    _commonData->Upscaler = this;
}

void GDX12ReconstructionPass::SetInputs(std::vector<IRenderPassLink*> inputs)
{
    GDX12RenderPass::SetInputs(std::move(inputs));
    if (_provider) _provider->SetInputs(_inputs);
}

void GDX12ReconstructionPass::Initialize()
{
    if (_provider)
    {
        _provider->SetInputs(_inputs);
        _provider->Initialize();
    }
    LinkOutput();
    _needsInitialize = false;
}

void GDX12ReconstructionPass::Execute(GDX12CommandList* commands)
{
    if (_provider) _provider->Execute(commands);
    _commonData->ResetUpscalerHistory = false;
    _commonData->ResetHistory = false;
}

GDX12TAAPass* GDX12ReconstructionPass::TAA() const
{
    return _status.Effective == GDX12UpscalerProvider::TAA ? static_cast<GDX12TAAPass*>(_provider.get()) : nullptr;
}

void GDX12ReconstructionPass::PrepareRecording()
{
    if (auto* taa = TAA()) { taa->PrepareRecording(); LinkOutput(); }
}

void GDX12ReconstructionPass::Submitted()
{
    if (auto* taa = TAA())
    {
        taa->Submitted();
        _commonData->ResetUpscalerHistory = _commonData->ResetHistory = false;
    }
}
void GDX12ReconstructionPass::CancelRecording() { if (auto* taa = TAA()) taa->CancelRecording(); }

void GDX12ReconstructionPass::QueryRenderTargetResolution()
{
    if (_provider) _provider->QueryRenderTargetResolution();
    CheckAdmittedGrid();
}

void GDX12ReconstructionPass::CheckAdmittedGrid()
{
    const auto& admitted = _commonData->AdmittedReconstructionGrid;
    const bool limited = admitted.AppliesTo({_commonData->WindowWidth, _commonData->WindowHeight}, _status.Requested, _resources->Device);
    if (limited && _provider && (_commonData->DownscaledWidth > admitted.Grid.first || _commonData->DownscaledHeight > admitted.Grid.second))
    {
        _provider->ClearDenendencies();
        _provider.reset();
        _output.Target = nullptr;
        _status.Effective = GDX12UpscalerProvider::Native;
        _status.FallbackReason = "SDK render grid exceeds the admitted GPU memory budget";
        ++_status.Generation;
        _needsInitialize = true;
        _flags = RENDER_PASS_FLAG_UPSCALER;
        _commonData->Upscaler = this;
        _commonData->RequestHistoryReset = _commonData->ResetUpscalerHistory = true;
    }
    if (!_provider)
    {
        _commonData->DownscaledWidth = _commonData->WindowWidth;
        _commonData->DownscaledHeight = _commonData->WindowHeight;
        if (!_status.FallbackReason.empty() && limited)
        {
            _commonData->DownscaledWidth = (std::min)(_commonData->DownscaledWidth, admitted.Grid.first);
            _commonData->DownscaledHeight = (std::min)(_commonData->DownscaledHeight, admitted.Grid.second);
        }
    }
}

void GDX12ReconstructionPass::Resize()
{
    _commonData->RequestHistoryReset = _commonData->ResetUpscalerHistory = true;
    if (_needsInitialize) Initialize();
    else
    {
        if (_provider) _provider->Resize();
        LinkOutput();
    }
}

void GDX12ReconstructionPass::ClearDenendencies()
{
    _output.Target = nullptr;
    if (_provider) _provider->ClearDenendencies();
    _provider.reset();
    GDX12RenderPass::ClearDenendencies();
}
