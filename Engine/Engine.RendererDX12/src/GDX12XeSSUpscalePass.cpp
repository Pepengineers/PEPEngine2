#include "Engine.RendererDX12/RenderPasses/GDX12XeSSUpscalePass.h"
#include "xess/xess_d3d12.h"

GDX12XeSSUpscalePass::GDX12XeSSUpscalePass(xess_quality_settings_t quality)
	: _defaultQuality(quality)
{
	ValidateQuality(quality);
	_flags = RENDER_PASS_FLAG_UPSCALER | RENDER_PASS_FLAG_USE_JITTER;
}

GDX12XeSSUpscalePass::~GDX12XeSSUpscalePass()
{ ReleaseContext(); }

void GDX12XeSSUpscalePass::Describe(PassDescription& s) const
{
	s.AddParameter("Quality", _defaultQuality);
	auto& source = s.AddInputTexture(InColorTexture);
	source.Formats = {DXGI_FORMAT_R16G16B16A16_FLOAT};
	source.Usages = ResourceUsage::NonPixelShaderRead;
	auto& depth = s.AddInputTexture(InDepthBuffer);
	depth.Formats = {DXGI_FORMAT_D32_FLOAT};
	depth.Usages = ResourceUsage::NonPixelShaderRead;
	auto& velocity = s.AddInputTexture(InVelocityBuffer);
	velocity.Formats = {DXGI_FORMAT_R16G16_FLOAT};
	velocity.Usages = ResourceUsage::NonPixelShaderRead;
	auto& mask = s.AddInputTexture(InTransparencyMask);
	mask.Formats = {DXGI_FORMAT_R8_UNORM};
	mask.Usages = ResourceUsage::NonPixelShaderRead;
	mask.IsOptionalInput = true;
	auto& color = s.AddOutputTexture(OutColorTexture);
	color.Formats = {DXGI_FORMAT_R16G16B16A16_FLOAT};
	color.Size = Extent::Display();
	color.Usages = ResourceUsage::UnorderedAccess;
	s.RequireSameTextureSize({InColorTexture, InDepthBuffer, InVelocityBuffer, InTransparencyMask});
}

void GDX12XeSSUpscalePass::ResolveResourceRequirements(PassResourceRequirementsContext& context)
{
	const auto quality = context.GetParameter<xess_quality_settings_t>("Quality");
	ValidateQuality(quality);
	ReleaseContext();
	const auto displaySize = context.GetDisplaySize();
	Check(xessD3D12CreateContext(context.GetDevice()->GetDevice().Get(), &_context), "create context");
	xess_d3d12_init_params_t params = {};
	params.outputResolution = {displaySize.x, displaySize.y};
	params.qualitySetting = quality;
	params.initFlags = XESS_INIT_FLAG_INVERTED_DEPTH |
		XESS_INIT_FLAG_USE_NDC_VELOCITY;
	if (context.IsInputConnected(InTransparencyMask)) { params.initFlags |= XESS_INIT_FLAG_RESPONSIVE_PIXEL_MASK; }
	Check(xessD3D12Init(_context, &params), "initialize context");
	xess_2d_t recommended{}, minimum{}, maximum{};
	Check(xessGetOptimalInputResolution(_context, &params.outputResolution, quality,
		&recommended, &minimum, &maximum), "query input resolution");
	const UInt2 renderSize = {recommended.x, recommended.y};
	if (!renderSize.x || !renderSize.y) { throw std::runtime_error("ERROR: XeSS returned a zero or invalid input resolution. Use non-zero display dimensions and a supported XeSS "
		"quality mode, then recreate the XeSS context."); }
	context.RequireTextureSize(InColorTexture, renderSize);
	context.RequireTextureSize(InDepthBuffer, renderSize);
	context.RequireTextureSize(InVelocityBuffer, renderSize);
	if (context.IsInputConnected(InTransparencyMask)) { context.RequireTextureSize(InTransparencyMask, renderSize); }
	_resetHistory = true;
}

void GDX12XeSSUpscalePass::Execute(PassExecutionContext& context)
{
	const auto renderSize = context.GetInputResourceDescription(InColorTexture).GetSize();
	auto* cmdList = context.GetCommandList();
	const auto* frame = context.GetFrameData();
	const auto* mask = context.GetInputTexture(InTransparencyMask);
	xess_d3d12_execute_params_t params = {};
	params.pColorTexture = context.GetInputTexture(InColorTexture)->GetTexture()->GetResource()->D3DResource.Get();
	params.pDepthTexture = context.GetInputTexture(InDepthBuffer)->GetTexture()->GetResource()->D3DResource.Get();
	params.pVelocityTexture = context.GetInputTexture(InVelocityBuffer)->GetTexture()->GetResource()->D3DResource.Get();
	params.pResponsivePixelMaskTexture = mask ? mask->GetTexture()->GetResource()->D3DResource.Get() : nullptr;
	params.pOutputTexture = context.GetOutputTexture(OutColorTexture).GetTexture()->GetResource()->D3DResource.Get();
	params.jitterOffsetX = -frame->ActiveCameraJitterOffsetX;
	params.jitterOffsetY = -frame->ActiveCameraJitterOffsetY;
	params.inputWidth = renderSize.x;
	params.inputHeight = renderSize.y;
	params.resetHistory = _resetHistory;
	params.exposureScale = 1.f;
	cmdList->BeginPixEvent("XeSS Upscale", Colors::OrangeRed);
	Check(xessD3D12Execute(_context, cmdList->GetCommandList().Get(), &params), "execute");
	cmdList->EndPixEvent();
	_resetHistory = false;
}

void GDX12XeSSUpscalePass::OnResourcesRecreated(PassInitContext&)
{ _resetHistory = true; }

void GDX12XeSSUpscalePass::ValidateQuality(xess_quality_settings_t quality)
{
	if (quality < XESS_QUALITY_SETTING_ULTRA_PERFORMANCE || quality > XESS_QUALITY_SETTING_AA)
	{ throw std::invalid_argument("ERROR: Given XeSS quality mode is unsupported. Use an xess_quality_settings_t value from "
		"XESS_QUALITY_SETTING_ULTRA_PERFORMANCE through XESS_QUALITY_SETTING_AA."); }
}

void GDX12XeSSUpscalePass::ReleaseContext()
{
	if (_context) { xessDestroyContext(_context); _context = nullptr; }
}

void GDX12XeSSUpscalePass::Check(xess_result_t result, const char* operation)
{
	if (result != XESS_RESULT_SUCCESS)
	{
		const auto message = std::string("ERROR: XeSS failed to ") + operation + " (" + XeSSResultToString(result) + "). Check the reported SDK result, XeSS context initialization, and device support.";
		if (result == XESS_RESULT_ERROR_UNSUPPORTED_DEVICE || result == XESS_RESULT_ERROR_UNSUPPORTED_DRIVER || result == XESS_RESULT_ERROR_UNSUPPORTED)
		{ throw UnsupportedDeviceFeatureError(message); }
		throw std::runtime_error(message);
	}
}

std::string GDX12XeSSUpscalePass::XeSSResultToString(const xess_result_t result)
{
	switch (result)
	{
	case XESS_RESULT_SUCCESS: return "XESS_RESULT_SUCCESS";
	case XESS_RESULT_WARNING_NONEXISTING_FOLDER: return "XESS_RESULT_WARNING_NONEXISTING_FOLDER";
	case XESS_RESULT_WARNING_OLD_DRIVER: return "XESS_RESULT_WARNING_OLD_DRIVER";
	case XESS_RESULT_ERROR_UNSUPPORTED_DEVICE: return "XESS_RESULT_ERROR_UNSUPPORTED_DEVICE";
	case XESS_RESULT_ERROR_UNSUPPORTED_DRIVER: return "XESS_RESULT_ERROR_UNSUPPORTED_DRIVER";
	case XESS_RESULT_ERROR_UNINITIALIZED: return "XESS_RESULT_ERROR_UNINITIALIZED";
	case XESS_RESULT_ERROR_INVALID_ARGUMENT: return "XESS_RESULT_ERROR_INVALID_ARGUMENT";
	case XESS_RESULT_ERROR_DEVICE_OUT_OF_MEMORY: return "XESS_RESULT_ERROR_DEVICE_OUT_OF_MEMORY";
	case XESS_RESULT_ERROR_DEVICE: return "XESS_RESULT_ERROR_DEVICE";
	case XESS_RESULT_ERROR_NOT_IMPLEMENTED: return "XESS_RESULT_ERROR_NOT_IMPLEMENTED";
	case XESS_RESULT_ERROR_INVALID_CONTEXT: return "XESS_RESULT_ERROR_INVALID_CONTEXT";
	case XESS_RESULT_ERROR_OPERATION_IN_PROGRESS: return "XESS_RESULT_ERROR_OPERATION_IN_PROGRESS";
	case XESS_RESULT_ERROR_UNSUPPORTED: return "XESS_RESULT_ERROR_UNSUPPORTED";
	case XESS_RESULT_ERROR_CANT_LOAD_LIBRARY: return "XESS_RESULT_ERROR_CANT_LOAD_LIBRARY";
	case XESS_RESULT_ERROR_WRONG_CALL_ORDER: return "XESS_RESULT_ERROR_WRONG_CALL_ORDER";
	case XESS_RESULT_ERROR_UNKNOWN: return "XESS_RESULT_ERROR_UNKNOWN";
	default: return "XESS_RESULT_UNKNOWN_ENUM";
	}
}
