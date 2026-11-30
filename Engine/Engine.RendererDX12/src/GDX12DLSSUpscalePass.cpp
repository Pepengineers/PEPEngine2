#include "Engine.RendererDX12/RenderPasses/GDX12DLSSUpscalePass.h"

GDX12DLSSUpscalePass::GDX12DLSSUpscalePass(sl::DLSSMode quality)
	: _viewportHandle(_nextViewport.fetch_add(1)), _quality(quality)
{
	ValidateQuality(quality);
	_flags = RENDER_PASS_FLAG_UPSCALER | RENDER_PASS_FLAG_USE_JITTER | RENDER_PASS_FLAG_USE_STREAMLINE;
}

GDX12DLSSUpscalePass::~GDX12DLSSUpscalePass()
{ ReleaseFeature(); }

void GDX12DLSSUpscalePass::Describe(PassDescription& s) const
{
	s.AddParameter("Quality", _quality);
	// Streamline is initialized against the primary device by RenderModule.
	s.PrimaryOnly = true;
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

void GDX12DLSSUpscalePass::ResolveResourceRequirements(PassResourceRequirementsContext& context)
{
	const auto quality = context.GetParameter<sl::DLSSMode>("Quality");
	ValidateQuality(quality);
	_quality = quality;
	auto& sdk = GDX12StreamlineSDK::Get();
	if (!sdk.IsEnabled()) { throw std::runtime_error("ERROR: DLSS requires initialized Streamline. Initialize GDX12StreamlineSDK and register the primary device "
		"before compiling this pass."); }
	LUID luid = context.GetDevice()->GetAdapterLuid();
	sl::AdapterInfo adapter = {};
	adapter.deviceLUID = reinterpret_cast<uint8_t*>(&luid);
	adapter.deviceLUIDSizeInBytes = sizeof(luid);
	Check(sdk.IsFeatureSupported(sl::kFeatureDLSS, adapter), "check device support");
	const auto displaySize = context.GetDisplaySize();
	sl::DLSSOptions options = {};
	options.mode = _quality;
	options.outputWidth = displaySize.x;
	options.outputHeight = displaySize.y;
	sl::DLSSOptimalSettings settings = {};
	Check(sdk.DLSSGetOptimalSettings(options, settings), "query optimal settings");
	const UInt2 renderSize = {settings.optimalRenderWidth, settings.optimalRenderHeight};
	if (!renderSize.x || !renderSize.y) { throw std::runtime_error("ERROR: DLSS returned a zero or invalid input resolution. Use non-zero display dimensions and a supported DLSS "
		"quality mode, then recreate the DLSS context."); }
	context.RequireTextureSize(InColorTexture, renderSize);
	context.RequireTextureSize(InDepthBuffer, renderSize);
	context.RequireTextureSize(InVelocityBuffer, renderSize);
	if (context.IsInputConnected(InTransparencyMask)) { context.RequireTextureSize(InTransparencyMask, renderSize); }
	_resetHistory = true;
}

void GDX12DLSSUpscalePass::Initialize(PassInitContext& context)
{ CreateFeature(context.GetOutputResourceDescription(OutColorTexture).GetSize()); }

void GDX12DLSSUpscalePass::OnResourcesRecreated(PassInitContext& context)
{
	ReleaseFeature();
	CreateFeature(context.GetOutputResourceDescription(OutColorTexture).GetSize());
	_resetHistory = true;
}

void GDX12DLSSUpscalePass::Execute(PassExecutionContext& context)
{
	const auto renderSize = context.GetInputResourceDescription(InColorTexture).GetSize();
	const auto displaySize = context.GetOutputResourceDescription(OutColorTexture).GetSize();
	auto* cmdList = context.GetCommandList();
	auto& sdk = GDX12StreamlineSDK::Get();
	sl::FrameToken* frame = nullptr;
	const uint32_t frameIndex = static_cast<uint32_t>(context.GetFrameId());
	Check(sdk.GetNewFrameToken(frame, &frameIndex), "get frame token");
	if (!frame) { throw std::runtime_error("ERROR: DLSS returned a null frame token. Verify Streamline initialization and primary-device registration "
		"before requesting a frame token."); }
	SetConstants(frame, *context.GetFrameData());
	auto* source = context.GetInputTexture(InColorTexture)->GetTexture();
	auto* depth = context.GetInputTexture(InDepthBuffer)->GetTexture();
	auto* velocity = context.GetInputTexture(InVelocityBuffer)->GetTexture();
	const auto* mask = context.GetInputTexture(InTransparencyMask);
	auto* output = context.GetOutputTexture(OutColorTexture).GetTexture();
	sl::Resource sourceResource{sl::ResourceType::eTex2d, source->GetResource()->D3DResource.Get(),
		nullptr, nullptr, static_cast<uint32_t>(source->GetResource()->GetCurrentState())};
	sl::Resource depthResource{sl::ResourceType::eTex2d, depth->GetResource()->D3DResource.Get(),
		nullptr, nullptr, static_cast<uint32_t>(depth->GetResource()->GetCurrentState())};
	sl::Resource velocityResource{sl::ResourceType::eTex2d, velocity->GetResource()->D3DResource.Get(),
		nullptr, nullptr, static_cast<uint32_t>(velocity->GetResource()->GetCurrentState())};
	sl::Resource maskResource{};
	if (mask)
	{
		auto* texture = mask->GetTexture();
		maskResource = sl::Resource{sl::ResourceType::eTex2d, texture->GetResource()->D3DResource.Get(),
			nullptr, nullptr, static_cast<uint32_t>(texture->GetResource()->GetCurrentState())};
	}
	sl::Resource outputResource{sl::ResourceType::eTex2d, output->GetResource()->D3DResource.Get(),
		nullptr, nullptr, static_cast<uint32_t>(output->GetResource()->GetCurrentState())};
	sl::Extent inputExtent{};
	inputExtent.width = renderSize.x;
	inputExtent.height = renderSize.y;
	sl::Extent outputExtent{};
	outputExtent.width = displaySize.x;
	outputExtent.height = displaySize.y;
	sl::ResourceTag tags[] = {
		{&sourceResource, sl::kBufferTypeScalingInputColor, sl::ResourceLifecycle::eValidUntilEvaluate, &inputExtent},
		{&depthResource, sl::kBufferTypeDepth, sl::ResourceLifecycle::eValidUntilEvaluate, &inputExtent},
		{&velocityResource, sl::kBufferTypeMotionVectors, sl::ResourceLifecycle::eValidUntilEvaluate, &inputExtent},
		{&outputResource, sl::kBufferTypeScalingOutputColor, sl::ResourceLifecycle::eValidUntilEvaluate, &outputExtent},
		// DLSS consumes history bias through this tag, rather than the FSR reactive-mask tag.
		{&maskResource, sl::kBufferTypeBiasCurrentColorHint, sl::ResourceLifecycle::eValidUntilEvaluate, &inputExtent}};
	cmdList->BeginPixEvent("DLSS Upscale", Colors::Blue);
	const uint32_t tagCount = mask ? _countof(tags) : _countof(tags) - 1;
	Check(sdk.SetTagForFrame(*frame, _viewportHandle, tags, tagCount, cmdList->GetCommandList().Get()), "set resource tags");
	const sl::BaseStructure* inputs[] = {&_viewportHandle};
	Check(sdk.EvaluateFeature(sl::kFeatureDLSS, *frame, inputs, _countof(inputs), cmdList->GetCommandList().Get()), "evaluate");
	cmdList->EndPixEvent();
	_resetHistory = false;
}

void GDX12DLSSUpscalePass::ValidateQuality(sl::DLSSMode quality)
{
	if (quality < sl::DLSSMode::eMaxPerformance || quality > sl::DLSSMode::eDLAA)
	{ throw std::invalid_argument("ERROR: Given DLSS quality mode is unsupported. Use a sl::DLSSMode from eMaxPerformance through eDLAA."); }
}

void GDX12DLSSUpscalePass::CreateFeature(UInt2 displaySize)
{
	sl::DLSSOptions options = {};
	options.mode = _quality;
	options.outputWidth = displaySize.x;
	options.outputHeight = displaySize.y;
	options.sharpness = 0.25f;
	options.colorBuffersHDR = sl::Boolean::eTrue;
	Check(GDX12StreamlineSDK::Get().DLSSSetOptions(_viewportHandle, options), "set options");
	_configured = true;
}

void GDX12DLSSUpscalePass::ReleaseFeature()
{
	if (_configured)
	{
		GDX12StreamlineSDK::Get().FreeResources(sl::kFeatureDLSS, _viewportHandle);
		_configured = false;
	}
}

void GDX12DLSSUpscalePass::Check(sl::Result result, const char* operation)
{
	if (result != sl::Result::eOk)
	{
		const auto message = std::string("ERROR: DLSS failed to ") + operation + " (" + GDX12StreamlineSDK::ResultToString(result) + "). Check the reported SDK result, Streamline initialization, and DLSS support on the primary adapter.";
		if (result == sl::Result::eErrorAdapterNotSupported || result == sl::Result::eErrorNoSupportedAdapterFound ||
			result == sl::Result::eErrorFeatureNotSupported || result == sl::Result::eErrorDriverOutOfDate)
		{ throw UnsupportedDeviceFeatureError(message); }
		throw std::runtime_error(message);
	}
}

void GDX12DLSSUpscalePass::SetConstants(sl::FrameToken* currentFrameToken, const RenderPipelineCommonData& common)
{
	using namespace sl;

	Constants constants = {};

	//expects row major unjittered matrices
	constants.cameraViewToClip = *reinterpret_cast<const sl::float4x4*>(&common.CameraViewToClip);
	constants.clipToCameraView = *reinterpret_cast<const sl::float4x4*>(&common.ClipToCameraView);
	constants.clipToPrevClip = *reinterpret_cast<const sl::float4x4*>(&common.ClipToPrevClip);
	constants.prevClipToClip = *reinterpret_cast<const sl::float4x4*>(&common.PrevClipToClip);

	constants.cameraNear = common.ActiveCameraNearPlane;
	constants.cameraFar = common.ActiveCameraFarPlane;
	constants.cameraFOV = XMConvertToRadians(common.ActiveCameraFOV);
	constants.cameraAspectRatio = static_cast<float>(common.WindowWidth) / common.WindowHeight;

	constants.jitterOffset = { -common.ActiveCameraJitterOffsetX, -common.ActiveCameraJitterOffsetY };
	constants.mvecScale = { 0.5f, -0.5f };

	constants.depthInverted = Boolean::eTrue;
	constants.cameraMotionIncluded = Boolean::eTrue;
	constants.motionVectors3D = Boolean::eFalse;
	constants.reset = _resetHistory ? Boolean::eTrue : Boolean::eFalse;
	constants.orthographicProjection = Boolean::eFalse;
	constants.motionVectorsDilated = Boolean::eFalse;
	constants.motionVectorsJittered = Boolean::eFalse;

	Result result = GDX12StreamlineSDK::Get().SetConstants(constants, *currentFrameToken, _viewportHandle);
	Check(result, "set constants");
}
