#include "SceneGeometry.h"
#include "SceneEnvironment.h"
#include "Techniques/UI/BistroUIPosters.h"
#include "NativeWork.h"
#include "ProbeInputMirror.h"
#include "ShadowGeometry.h"
#include "Common/ConsoleVariables.h"
#include "Engine.Core/BenchmarkEngine.h"
#include "Engine.Core/Logging/Logger.h"
#include "App.Base/Modules/SceneManagerModule.h"
#include "Engine.RendererDX12/GDX12RenderHelpers.h"
#include "Engine.RendererDX12/GDX12ShaderCompiler.h"
#include "Engine.RendererDX12/GDX12TextureResource.h"
#include <algorithm>
#include <fstream>

namespace BistroRender
{
namespace
{
constexpr DXGI_FORMAT Formats[] = {DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R16G16_FLOAT, DXGI_FORMAT_R16G16B16A16_FLOAT,
                                   DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R16G16B16A16_FLOAT};
AutoConsoleVariable<bool> DepthNormalsPrepass(L"Render.DepthNormals.PrepassEnabled", true,
    L"Allow consumers to request camera material normals before the G-buffer.");
constexpr UINT UploadBucketCount = 4;
constexpr UINT CounterBytes = sizeof(UINT);
constexpr UINT EmptyGeometryBytes = 64;
constexpr Id GBufferResourceBegin = 12;
constexpr Id DepthResource = 17;
constexpr Id VertexResource = SceneVertices;
constexpr Id IndexResource = SceneIndices;
constexpr Id SkinResourceBegin = 20;
constexpr Id PaletteUploadOperation = 0;
constexpr Id SkinningOperation = 1;
constexpr Id SceneUploadOperation = 2;
constexpr Id ClearCountsOperation = 3;
constexpr Id CullingOperation = 4;
constexpr Id DepthOperation = 5;
constexpr Id GBufferOperation = 6;
constexpr Id BatchingOperationCount = 4;
constexpr State ShaderRead =
    D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
} // namespace
bool SceneGeometry::DepthNormalsEnabled() { return DepthNormalsPrepass.GetValue(); }

SceneGeometry::SceneGeometry(RenderPipelineContext& c)
    : _resources(c.Primary), _slots(c.Primary.FrameConstants.size()), _lindenSimulation(c.Primary),
      _lindenDraw(c.Primary), _common(c.Common)
{
	auto& r = c.Primary;
	_grass = std::make_unique<SceneGrass>(c);
	for (auto& frame : r.FrameConstants)
	{
		frame->MaterialCache->TrackChanges();
	}
	_emptyVertices = r.Device->CreateResource(
	    D3D12_HEAP_TYPE_DEFAULT,
	    CD3DX12_RESOURCE_DESC::Buffer(EmptyGeometryBytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS),
	    D3D12_RESOURCE_STATE_COMMON);
	_emptyIndices = r.Device->CreateResource(D3D12_HEAP_TYPE_DEFAULT, CD3DX12_RESOURCE_DESC::Buffer(EmptyGeometryBytes),
	                                         D3D12_RESOURCE_STATE_COMMON);

	GDX12RootSignatureDesc d;
	d.NumSingleCBVSlots = 1;
	d.NumSingleSRVSlots = 3;
	d.NumSingleUAVSlots = 4;
	_cullRoot = std::make_unique<GDX12RootSignature>(r.Device, d);
	const D3D_SHADER_MACRO cullDefines[] = {{"LATE_SCENE_OVERLAYS", "1"}, {nullptr, nullptr}};
	_cull = GDX12RenderHelpers::CreateComputePipeline(r.Device, _cullRoot.get(), SHADERS_FOLDER "Culling.hlsl", "CS",
	                                                  cullDefines);
	d = {};
	d.NumSingleUAVSlots = 2;
	_clearRoot = std::make_unique<GDX12RootSignature>(r.Device, d);
	_clear =
	    GDX12RenderHelpers::CreateComputePipeline(r.Device, _clearRoot.get(), SHADERS_FOLDER "BufferClear.hlsl", "CS");
	d = {};
	d.InstancedGeometry = true;
	d.Constants = {1};
	d.NumSingleCBVSlots = 2;
	d.NumSingleSRVSlots = 3;
	d.SRVRanges.emplace_back(Texture2D_RangeLength);
	d.StaticSamplers = GetStaticSamplers();
	_drawRoot = std::make_unique<GDX12RootSignature>(r.Device, d);
	_signature = GDX12RenderHelpers::CreateIndexedDrawSignature(r.Device, _drawRoot.get());
	auto& compiler = GDX12ShaderCompiler::GetInstance();
	D3D12_GRAPHICS_PIPELINE_STATE_DESC p{};
	p.pRootSignature = _drawRoot->GetRootSignature().Get();
	p.InputLayout = {r.InputLayouts.at("Default").data(), UINT(r.InputLayouts.at("Default").size())};
	p.RasterizerState = CD3DX12_RASTERIZER_DESC(D3D12_DEFAULT);
	p.RasterizerState.FrontCounterClockwise = TRUE;
	p.BlendState = CD3DX12_BLEND_DESC(D3D12_DEFAULT);
	p.DepthStencilState = CD3DX12_DEPTH_STENCIL_DESC(D3D12_DEFAULT);
	p.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_GREATER_EQUAL;
	p.DSVFormat = DXGI_FORMAT_D32_FLOAT;
	p.SampleMask = UINT_MAX;
	p.SampleDesc.Count = 1;
	p.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
	auto vs = compiler.CompileShader(r.Device, SHADERS_FOLDER "OpaquePass.hlsl", nullptr, "DepthVS", "vs");
	auto ps = compiler.CompileShader(r.Device, SHADERS_FOLDER "OpaquePass.hlsl", nullptr, "DepthPS", "ps");
	p.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
	p.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
	ThrowIfFailed(r.Device->GetDevice()->CreateGraphicsPipelineState(&p, IID_PPV_ARGS(&_depth)));
	vs = compiler.CompileShader(r.Device, SHADERS_FOLDER "OpaquePass.hlsl", nullptr, "VS", "vs");
	ps = compiler.CompileShader(r.Device, SHADERS_FOLDER "OpaquePass.hlsl", nullptr, "PrepassPS", "ps");
	p.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
	p.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
	p.NumRenderTargets = 1;
	p.RTVFormats[0] = Formats[2];
	ThrowIfFailed(r.Device->GetDevice()->CreateGraphicsPipelineState(&p, IID_PPV_ARGS(&_depthNormals)));
	ps = compiler.CompileShader(r.Device, SHADERS_FOLDER "OpaquePass.hlsl", nullptr, "PS", "ps");
	p.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
	p.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_EQUAL;
	p.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
	p.NumRenderTargets = 5;
	std::copy(std::begin(Formats), std::end(Formats), p.RTVFormats);
	ThrowIfFailed(r.Device->GetDevice()->CreateGraphicsPipelineState(&p, IID_PPV_ARGS(&_gbuffer)));
	p.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_GREATER_EQUAL;
	ThrowIfFailed(r.Device->GetDevice()->CreateGraphicsPipelineState(&p, IID_PPV_ARGS(&_worldCanvas)));
}
void SceneGeometry::PrepareVegetation(RenderPipelineContext& c, float dt, Executor& executor)
{
	_linden = FindLindenMesh(*BenchmarkEngine::GetLocator().GetModule<SceneManagerModule>());
	if (!_linden) _lindenDraw.Reset();
	_grass->Prepare(c, dt, executor, _linden, _lindenSimulation);
}

std::vector<GDX12RenderPrimitive> SceneGeometry::VegetationPrimitives() const
{
	auto result = _grass->Primitives();
	if (_linden)
	{
		GDX12RenderPrimitive tree;
		tree.Bounds = _linden->WoodBounds;
		tree.GeometryRevision = reinterpret_cast<uintptr_t>(_linden.get());
		result.push_back(tree);
		tree.Dynamic = true;
		tree.Bounds = _linden->WindBounds(_linden->CrownBounds);
		tree.DeformationRevision = _lindenSimulation.DisplayRevision();
		result.push_back(tree);
	}
	return result;
}

void SceneGeometry::BufferFor(Buffer& b, UINT64 bytes, UINT stride, bool upload)
{
	bytes = (std::max)(bytes, UINT64(stride));
	if (b.Data && b.Bytes == bytes)
	{
		return;
	}
	b.Bytes = bytes;
	b.Revision = 0;
	if (upload)
	{
		b.Source = _resources.Device->CreateResource(D3D12_HEAP_TYPE_UPLOAD, CD3DX12_RESOURCE_DESC::Buffer(bytes),
		                                             D3D12_RESOURCE_STATE_GENERIC_READ);
	}
	auto desc = CD3DX12_RESOURCE_DESC::Buffer(bytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
	b.Data = _resources.Device->CreateResource(D3D12_HEAP_TYPE_DEFAULT, desc, D3D12_RESOURCE_STATE_COMMON);
	auto* heap = _resources.SRV_UAV_Heap.get();
	const auto srvIndex = b.Srv.HeapIndex == UINT_MAX ? heap->GetAvailableIndex(SceneDescriptorStart) : b.Srv.HeapIndex;
	const auto uavIndex = b.Uav.HeapIndex == UINT_MAX ? heap->GetAvailableIndex(SceneDescriptorStart) : b.Uav.HeapIndex;
	D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
	srv.Format = DXGI_FORMAT_UNKNOWN;
	srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
	srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	srv.Buffer.NumElements = UINT(bytes / stride);
	srv.Buffer.StructureByteStride = stride;
	b.Srv.InitAsSRV(b.Data.Get(), &srv, heap, srvIndex);
	D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
	uav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
	uav.Buffer.NumElements = UINT(bytes / stride);
	uav.Buffer.StructureByteStride = stride;
	b.Uav.InitAsUAV(b.Data.Get(), nullptr, &uav, heap, uavIndex);
}
void SceneGeometry::Resize(UINT width, UINT height)
{
	_width = width;
	_height = height;
	for (auto& s : _slots)
	{
		s.PlannedBindings.clear();
		if (s.EarlyNormals) s.EarlyNormals->Resize(width, height);
		for (UINT i = 0; i < 5; ++i)
		{
			if (!s.Color[i])
			{
				s.Color[i] = std::make_unique<GDX12Texture>();
				GDX12RenderHelpers::InitializeRenderTarget(*s.Color[i], _resources, width, height, Formats[i],
				                                           {0, 0, 0, 0});
			}
			else
			{
				s.Color[i]->Resize(width, height);
			}
		}
		auto desc = CD3DX12_RESOURCE_DESC::Tex2D(DXGI_FORMAT_R32_TYPELESS, width, height, 1, 1, 1, 0,
		                                         D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL);
		D3D12_CLEAR_VALUE clear{};
		clear.Format = DXGI_FORMAT_D32_FLOAT;
		s.Depth = _resources.Device->CreateResource(D3D12_HEAP_TYPE_DEFAULT, desc, D3D12_RESOURCE_STATE_COMMON, &clear);
		if (!s.DepthView)
		{
			s.DepthView = std::make_unique<GDX12Texture>();
		}
		GDX12TextureDesc depthView;
		depthView.ExternalResource = s.Depth;
		depthView.Width = width;
		depthView.Height = height;
		depthView.Format = DXGI_FORMAT_R32_FLOAT;
		depthView.SRVDesc.Format = DXGI_FORMAT_R32_FLOAT;
		depthView.SRV_UAV_Heap = _resources.SRV_UAV_Heap.get();
		depthView.SRVHeapIndex = s.DepthView->IsInitialized()
		                             ? s.DepthView->GetSRV()->HeapIndex
		                             : depthView.SRV_UAV_Heap->GetAvailableIndex(SceneDescriptorStart);
		depthView.SRVDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
		depthView.SRVDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		depthView.SRVDesc.Texture2D.MipLevels = 1;
		s.DepthView->Initialize(depthView);
		auto* heap = _resources.DSVHeap.get();
		D3D12_DEPTH_STENCIL_VIEW_DESC dsv{};
		dsv.Format = DXGI_FORMAT_D32_FLOAT;
		dsv.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
		s.Dsv.InitAsDSV(s.Depth.Get(), &dsv, heap,
		                s.Dsv.HeapIndex == UINT_MAX ? heap->GetAvailableIndex() : s.Dsv.HeapIndex);
		dsv.Flags = D3D12_DSV_FLAG_READ_ONLY_DEPTH;
		s.ReadDepth.InitAsDSV(s.Depth.Get(), &dsv, heap,
		                      s.ReadDepth.HeapIndex == UINT_MAX ? heap->GetAvailableIndex() : s.ReadDepth.HeapIndex);
	}
}
void SceneGeometry::PrepareOpaquePrepass(UINT index, bool normals, bool completeDepth)
{
	auto& s = _slots.at(index);
	s.CompletePrepass = normals || completeDepth;
	if (!normals)
		s.EarlyNormals.reset();
	else if (!s.EarlyNormals)
	{
		s.EarlyNormals = std::make_unique<GDX12Texture>();
		GDX12RenderHelpers::InitializeRenderTarget(*s.EarlyNormals, _resources, _width, _height, Formats[2],
		                                           {0, 0, 0, 0});
	}
}
void SceneGeometry::Freeze(UINT index, UINT camera, std::vector<GDX12SkinningWork> skin,
                           const std::shared_ptr<QueueSubmission>& submit)
{
	auto& s = _slots.at(index);
	auto& f = *_resources.FrameConstants.at(index);
	// CPU preparation is complete. These per-frame uploads cannot change until
	// the returned frame fence; workers only record copies of assigned ranges.
	auto input = [&](Buffer& destination, auto& buffer, bool frameLocal = false)
	{
		BufferFor(destination, UINT64(buffer->GetElementCount()) * buffer->GetElementSize(), buffer->GetElementSize(),
		          true);
		const auto revision = buffer->GetRevision();
		destination.Upload =
		    destination.Revision != revision || destination.Origin.Get() != buffer->GetResource().D3DResource.Get();
		if (!destination.Upload)
		{
			return;
		}
		const UINT stride = buffer->GetElementSize(), count = buffer->GetElementCount();
		destination.Ranges.clear();
		const bool resident =
		    destination.Revision && destination.Origin.Get() == buffer->GetResource().D3DResource.Get();
		// The global indirect buffer has several slot consumers; its journal cannot describe an older slot.
		auto changed = frameLocal && resident ? buffer->ChangedElements() : std::vector<UINT>{};
		if (changed.empty())
		{
			destination.Ranges.push_back({0, UINT(destination.Bytes / stride)});
		}
		else
		{
			std::sort(changed.begin(), changed.end());
			for (UINT element : changed)
			{
				if (element >= count)
				{
					throw std::out_of_range("Scene upload change exceeds buffer size");
				}
				if (!destination.Ranges.empty() && element <= destination.Ranges.back().second)
				{
					destination.Ranges.back().second = (std::max)(destination.Ranges.back().second, element + 1);
				}
				else
				{
					destination.Ranges.push_back({element, element + 1});
				}
			}
		}
		void* data = nullptr;
		D3D12_RANGE noRead{};
		ThrowIfFailed(destination.Source->Map(0, &noRead, &data));
		const auto* source = buffer->GetCPUData();
		if (!resident)
		{
			std::memset(data, 0, SIZE_T(destination.Bytes));
		}
		for (const auto& [begin, end] : destination.Ranges)
		{
			const UINT readableEnd = (std::min)(end, count);
			if (begin >= readableEnd)
			{
				continue;
			}
			auto* target = static_cast<BYTE*>(data) + UINT64(begin) * stride;
			if (stride == sizeof(*source))
			{
				std::memcpy(target, source + begin, SIZE_T(readableEnd - begin) * stride);
			}
			else
			{
				for (UINT i = begin; i < readableEnd; ++i)
				{
					std::memcpy(static_cast<BYTE*>(data) + UINT64(i) * stride, source + i, sizeof(*source));
				}
			}
		}
		destination.Source->Unmap(0, nullptr);
		destination.Revision = revision;
		destination.Origin = buffer->GetResource().D3DResource;
		++destination.ContentRevision;
	};
	input(s.Buffers[SceneInstances], f.InstanceCache, true);
	input(s.Buffers[SceneCommands], _resources.IndirectCommandsCache);
	input(s.Buffers[SceneMaterials], f.MaterialCache, true);
	input(s.Buffers[SceneTransforms], f.TransformCache, true);
	{
		s.FrameBuffers[0].Data = f.MainCB->GetResource().D3DResource;
		s.FrameBuffers[0].Bytes = UINT64(f.MainCB->GetElementCount()) * f.MainCB->GetElementSize();
		s.FrameBuffers[1].Data = f.CameraCB->GetResource().D3DResource;
		s.FrameBuffers[1].Bytes = UINT64(f.CameraCB->GetElementCount()) * f.CameraCB->GetElementSize();
	}
	s.FrameStrides = {f.MainCB->GetElementSize(), f.CameraCB->GetElementSize()};
	s.Draws = _resources.IndirectCommandsCache->GetElementCount();
	s.CanvasDraws.clear();
	s.CanvasOperation = Invalid;
	const auto* draws = _resources.IndirectCommandsCache->GetCPUData();
	const auto* instances = f.InstanceCache->GetCPUData();
	const auto* materials = f.MaterialCache->GetCPUData();
	for (UINT i = 0; i < s.Draws; ++i)
	{
		const auto& draw = draws[i];
		if (draw.InstanceCount && materials[instances[draw.InstanceID].MaterialIndex].RenderLayer ==
		                              UINT(MaterialType::WorldCanvas))
		{
			s.CanvasDraws.push_back(draw);
		}
	}
	for (UINT i : {4u, 6u})
	{
		BufferFor(s.Buffers[i], UINT64((std::max)(s.Draws, 1u)) * sizeof(GDX12IndirectDrawArgs),
		          sizeof(GDX12IndirectDrawArgs));
	}
	for (UINT i : {5u, 7u})
	{
		BufferFor(s.Buffers[i], CounterBytes, CounterBytes);
	}
	s.Camera = s.FrameBuffers[1].Data->GetGPUVirtualAddress() + UINT64(camera) * s.FrameStrides[1];
	s.Main = s.FrameBuffers[0].Data->GetGPUVirtualAddress();
	s.Geometry = _resources.GeometryBuffer->FreezeRecordingBinding();
	if (!s.Geometry.VertexResource)
	{
		s.Geometry.VertexResource = _emptyVertices.Get();
		s.Geometry.Vertices = {_emptyVertices->GetGPUVirtualAddress(), EmptyGeometryBytes, sizeof(Vertex)};
	}
	if (!s.Geometry.IndexResource)
	{
		s.Geometry.IndexResource = _emptyIndices.Get();
		s.Geometry.Indices = {_emptyIndices->GetGPUVirtualAddress(), EmptyGeometryBytes, DXGI_FORMAT_R32_UINT};
	}
	if (_vertexChangeSource.Get() != s.Geometry.VertexResource)
	{
		_vertexChangeSource = s.Geometry.VertexAllocation ? s.Geometry.VertexAllocation : _emptyVertices;
		_vertexWriteRevisions = {{0, 0}};
	}
	s.Skin.clear();
	for (auto& [owner, remote] : s.RemoteSkin)
	{
		remote.Ranges.clear();
		remote.VertexCount = 0;
	}
	if (!skin.empty()) ++_vertexDeformationRevision;
	for (auto& work : skin)
	{
		if ((UINT64(work.OutputVertex) + work.VertexCount) * sizeof(Vertex) > s.Geometry.Vertices.SizeInBytes)
			throw std::logic_error("Skinning range exceeds the frozen vertex buffer");
		const UINT end = work.OutputVertex + work.VertexCount;
		const auto first = _vertexWriteRevisions.lower_bound(work.OutputVertex);
		const auto after = _vertexWriteRevisions.upper_bound(end);
		const auto nextRevision = std::prev(after)->second;
		const bool joinPrevious = first != _vertexWriteRevisions.begin() &&
		    std::prev(first)->second == _vertexDeformationRevision;
		_vertexWriteRevisions.erase(first, after);
		if (!joinPrevious) _vertexWriteRevisions.emplace(work.OutputVertex, _vertexDeformationRevision);
		if (nextRevision != _vertexDeformationRevision) _vertexWriteRevisions.emplace(end, nextRevision);
		if (!work.Owner)
		{
			s.Skin.push_back(std::move(work));
			continue;
		}
		auto& remote = s.RemoteSkin.try_emplace(work.Owner, submit, work.Owner).first->second;
		remote.Ranges.push_back({std::move(work), remote.VertexCount});
		remote.VertexCount += remote.Ranges.back().Work.VertexCount;
	}
	for (auto& [owner, remote] : s.RemoteSkin)
	{
		if (remote.Ranges.empty()) continue;
		const UINT64 bytes = UINT64(remote.VertexCount) * sizeof(Vertex);
		// A pending Latest shadow can still read this slot's old owner-local output.
		if (!remote.Output || remote.Output.use_count() > 1 || (*remote.Output)->GetDesc().Width < bytes)
			remote.Output = std::make_shared<GDX12ResourceHandle>(submit->Device(owner).CreateResource(
			    D3D12_HEAP_TYPE_DEFAULT, CD3DX12_RESOURCE_DESC::Buffer(bytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS),
			    D3D12_RESOURCE_STATE_COMMON));
		if (remote.TransferBytes < bytes)
		{
			remote.Transfer = submit->CreateTransferBuffer(owner, bytes);
			remote.TransferBytes = bytes;
		}
	}
	s.Batches = _resources.SkeletalBatchCount;
	s.InstanceCount = _resources.SkeletalInstanceCount;
	if (s.Batches)
	{
		if (!s.Batcher)
		{
			s.Batcher = std::make_unique<GDX12InstanceBatcher>(_resources.Device);
		}
		s.Batcher->ReserveRecording(s.Draws, s.Batches, s.InstanceCount);
		if (!s.BatchCounter)
		{
			s.BatchCounter = _resources.Device->CreateResource(
			    D3D12_HEAP_TYPE_DEFAULT,
			    CD3DX12_RESOURCE_DESC::Buffer(CounterBytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS),
			    D3D12_RESOURCE_STATE_COMMON);
		}
	}
	s.SkinBindings.clear();
	s.SkinDeclarations.clear();
	s.SkinIds.clear();
	std::unordered_map<ID3D12Resource*, Id> skinIds;
	for (const auto& work : s.Skin)
	{
		std::array<Id, 5> ids{};
		for (UINT j = 0; j < 5; ++j)
		{
			auto* resource = work.Resources[j].Get();
			const auto [found, inserted] = skinIds.try_emplace(resource, SkinResourceBegin + Id(s.SkinBindings.size()));
			ids[j] = found->second;
			if (inserted)
			{
				s.SkinBindings.push_back(resource);
				const State initial = j == 0 ? State(D3D12_RESOURCE_STATE_GENERIC_READ) : 0;
				s.SkinDeclarations.push_back({"skin input " + std::to_string(ids[j]), initial, initial, j == 1, j != 0,
				                              j == 0 ? Heap::Upload : Heap::Default});
			}
		}
		s.SkinIds.push_back(ids);
	}
}

std::vector<std::pair<UINT, UINT>> SceneGeometry::ChangedVertexRanges(uint64_t since) const
{
	std::vector<std::pair<UINT, UINT>> changed;
	for (auto span = _vertexWriteRevisions.begin(), next = std::next(span);
	     next != _vertexWriteRevisions.end(); ++span, ++next)
	{
		if (span->second <= since) continue;
		if (!changed.empty() && changed.back().second == span->first)
			changed.back().second = next->first;
		else
			changed.emplace_back(span->first, next->first);
	}
	return changed;
}

std::vector<std::pair<UINT, UINT>> SceneGeometry::ActiveSkinVertexRanges() const
{
	std::vector<std::pair<UINT, UINT>> ranges;
	for (const auto& [first, count] : _resources.GeometryBuffer->SkinnedRanges())
	{
		if (!ranges.empty() && ranges.back().second == first)
			ranges.back().second += count;
		else
			ranges.emplace_back(first, first + count);
	}
	return ranges;
}

void SceneGeometry::AppendSkinImports(Graph& graph, Slot& slot)
{
	slot.SkinImports.Commands.clear();
	slot.SkinImport = Invalid;
	UINT64 bytes = 0;
	std::vector<Access> accesses{{VertexResource, Mode::Write, D3D12_RESOURCE_STATE_COPY_DEST}};
	for (const auto& [owner, remote] : slot.RemoteSkin)
	{
		if (remote.Ranges.empty()) continue;
		bytes += UINT64(remote.VertexCount) * sizeof(Vertex);
		const Id shared = NativeWork::ResourceFor(graph, slot.PlannedBindings,
		    remote.Transfer.Resources[0].Get(), "shared exact skinning output");
		accesses.push_back({shared, Mode::Read, D3D12_RESOURCE_STATE_COPY_SOURCE});
	}
	if (accesses.size() == 1) return;
	slot.SkinImport = slot.SkinImports.Add(graph, "GPU0 import exact skinning ranges", std::move(accesses),
	    [&slot](auto* cmd)
	    {
		    for (const auto& [owner, remote] : slot.RemoteSkin)
			    for (const auto& range : remote.Ranges)
				    cmd->CopyBufferRegion(slot.Geometry.VertexResource, UINT64(range.Work.OutputVertex) * sizeof(Vertex),
				        remote.Transfer.Resources[0].Get(), UINT64(range.FirstVertex) * sizeof(Vertex),
				        range.Work.VertexBytes());
	    }, {}, Queue::Copy);
	graph.Operations[slot.SkinImport].TransferBytes = bytes;
}

void SceneGeometry::SubmitSkinning(UINT index, const Schedule& primary, std::vector<PacketWait>& waits)
{
	auto& slot = _slots.at(index);
	if (slot.SkinImport == Invalid) return;
	const Id imported = primary.PacketFor(slot.SkinImport);
	for (auto& [owner, remote] : slot.RemoteSkin)
	{
		if (remote.Ranges.empty()) continue;
		Graph graph;
		graph.Device = owner;
		graph.FrameBoundary = false;
		graph.TerminalQueue = Queue::Copy;
		std::vector<ID3D12Resource*> bindings;
		auto* output = remote.Output->Get();
		auto* transfer = remote.Transfer.Resources[1].Get();
		const auto bind = [&](ID3D12Resource* resource, const char* name)
		{ return NativeWork::ResourceFor(graph, bindings, resource, name); };
		const Id vertices = bind(output, "owner-local deformed vertices");
		const Id shared = bind(transfer, "shared exact skinning output");
		Operation palette{"owner skin palette uploads"}, skin{"owner skin deformation"};
		palette.Target = Queue::Copy;
		skin.Target = Queue::Compute;
		skin.Accesses.push_back({vertices, Mode::Write, UnorderedAccess});
		for (const auto& range : remote.Ranges)
		{
			const auto& resources = range.Work.Resources;
			const Id upload = bind(resources[0].Get(), "owner palette upload");
			const Id pose = bind(resources[1].Get(), "owner palette");
			palette.Accesses.push_back({upload, Mode::Read, D3D12_RESOURCE_STATE_GENERIC_READ});
			palette.Accesses.push_back({pose, Mode::Write, D3D12_RESOURCE_STATE_COPY_DEST});
			for (UINT i = 1; i < resources.size(); ++i)
			{
				const Id input = bind(resources[i].Get(), "owner skin input");
				if (std::none_of(skin.Accesses.begin(), skin.Accesses.end(),
				    [input](const auto& access) { return access.Resource == input; }))
					skin.Accesses.push_back({input, Mode::Read, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE});
			}
		}
		Operation exportRanges{"owner export exact skinning ranges",
		    {{vertices, Mode::Read, D3D12_RESOURCE_STATE_COPY_SOURCE}, {shared, Mode::Write, D3D12_RESOURCE_STATE_COPY_DEST}}};
		exportRanges.Target = Queue::Copy;
		const UINT64 bytes = UINT64(remote.VertexCount) * sizeof(Vertex);
		exportRanges.TransferBytes = bytes;
		graph.Operations = {std::move(palette), std::move(skin), std::move(exportRanges)};
		const auto schedule = Compile(graph);
		remote.GPU.Begin(0);
		remote.GPU.Reserve(schedule);
		remote.GPU.Execute(schedule, bindings, [&](Id operation, UINT, auto* cmd)
		{
			if (operation == 0)
				for (const auto& range : remote.Ranges) range.Work.RecordPalette(cmd);
			else if (operation == 1)
				for (const auto& range : remote.Ranges)
					range.Work.Record(cmd, output->GetGPUVirtualAddress(), range.FirstVertex);
			else
				cmd->CopyBufferRegion(transfer, 0, output, 0, bytes);
		});
		waits.push_back({imported, remote.GPU.Completions().back()});
	}
}

void SceneGeometry::SkinningSubmitted(UINT index, uint64_t order, CompletionToken consumer)
{
	auto& slot = _slots.at(index);
	slot.SkinOrder = order;
	slot.SkinConsumer = slot.SkinImport == Invalid ? CompletionToken{} : consumer;
}

void SceneGeometry::RetireSkinning(UINT index, const QueueSubmission& submit)
{
	auto& slot = _slots.at(index);
	if (!slot.SkinConsumer || !submit.Complete(slot.SkinConsumer)) return;
	for (const auto& [owner, remote] : slot.RemoteSkin)
	{
		if (remote.Ranges.empty() || !_reportedSkinOwners.insert(owner).second) continue;
		UINT64 paletteBytes = 0;
		for (const auto& range : remote.Ranges)
		{
			const auto& work = range.Work;
			paletteBytes += work.PaletteBytes();
			Log::Info("RenderGraph", "Exact skinning order=", slot.SkinOrder, " instance=", work.Instance,
			    " firstVertex=", work.OutputVertex, " vertexCount=", work.VertexCount,
			    " paletteBytes=", work.PaletteBytes(), " returnedVertexBytes=", work.VertexBytes());
		}
		Log::Info("RenderGraph", "GPU0 completed Exact skinning geometry consumer order=", slot.SkinOrder,
		    " slot=", index, " owner=", submit.AdapterLabel(owner), " consumer=", submit.AdapterLabel(0),
		    " exportFence=", remote.GPU.Completions().back().Value, " frameFence=", slot.SkinConsumer.Value,
		    " paletteBytes=", paletteBytes, " returnedVertexBytes=", UINT64(remote.VertexCount) * sizeof(Vertex));
	}
	slot.SkinConsumer = {};
}

void SceneGeometry::DrainSkinning()
{
	for (auto& slot : _slots)
		for (auto& [owner, remote] : slot.RemoteSkin) remote.GPU.Drain();
}
void SceneGeometry::AppendWorldCanvases(Graph& graph, UINT index, const std::vector<CanvasRead>& textureReads)
{
	auto& s = _slots.at(index);
	s.ProbeCanvases.clear();
	if (s.CanvasDraws.empty())
	{
		return;
	}
	Operation operation{"world-space canvases over G-buffer", {}};
	const auto& frame = *_resources.FrameConstants[index];
	const auto* instances = frame.InstanceCache->GetCPUData();
	const auto* materials = frame.MaterialCache->GetCPUData();
	for (const auto& read : textureReads)
	{
		if (std::none_of(s.CanvasDraws.begin(), s.CanvasDraws.end(), [&](const auto& draw) {
			    return instances[draw.InstanceID].MaterialIndex == read.MaterialIndex;
		    })) continue;
		if (materials[read.MaterialIndex].DiffuseIndex != read.TextureIndex)
			throw std::logic_error("World canvas draw uses a different material texture");
		operation.Accesses.push_back(read.Texture);
		s.ProbeCanvases.push_back(read.Image);
	}
	for (Id id : {SceneInstances, SceneMaterials, SceneTransforms})
	{
		operation.Accesses.push_back({id, Mode::Read, ShaderRead});
	}
	for (Id id : s.FrameIds)
	{
		operation.Accesses.push_back({id, Mode::Read, D3D12_RESOURCE_STATE_GENERIC_READ});
	}
	operation.Accesses.insert(operation.Accesses.end(),
	    {{VertexResource, Mode::Read, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER |
	                                  D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE},
	     {IndexResource, Mode::Read, D3D12_RESOURCE_STATE_INDEX_BUFFER},
	     {DepthResource, Mode::Read, D3D12_RESOURCE_STATE_DEPTH_READ}});
	for (Id id = GBufferResourceBegin; id < DepthResource; ++id)
	{
		operation.Accesses.push_back({id, Mode::ReadWrite, D3D12_RESOURCE_STATE_RENDER_TARGET});
	}
	s.CanvasOperation = Id(graph.Operations.size());
	graph.Operations.push_back(std::move(operation));
}
Graph SceneGeometry::BuildBasePlan(Slot& s)
{
	Graph g;
	for (UINT i = 0; i < 8; ++i)
	{
		g.Resources.push_back({"scene buffer " + std::to_string(i), 0, 0, true, true});
	}
	for (UINT i = 0; i < 4; ++i)
	{
		g.Resources.push_back({"frozen upload " + std::to_string(i), D3D12_RESOURCE_STATE_GENERIC_READ,
		                       D3D12_RESOURCE_STATE_GENERIC_READ, false, false, Heap::Upload});
	}
	for (UINT i = 0; i < 5; ++i)
	{
		g.Resources.push_back({"GBuffer " + std::to_string(i), 0, 0});
	}
	g.Resources.push_back({"depth", 0, 0});
	g.Resources.push_back({"scene vertices", 0, 0, true, true});
	g.Resources.push_back({"scene indices", 0, 0, false, true});
	g.Resources.insert(g.Resources.end(), s.SkinDeclarations.begin(), s.SkinDeclarations.end());
	Operation palettes{"skin palette uploads"}, skinning{"skin deformation"};
	palettes.Target = Queue::Copy;
	skinning.Target = Queue::Compute;
	const auto add = [](Operation& op, Access access)
	{
		if (std::none_of(op.Accesses.begin(), op.Accesses.end(),
		                 [&](const auto& a) { return a.Resource == access.Resource; }))
		{
			op.Accesses.push_back(access);
		}
	};
	for (const auto& ids : s.SkinIds)
	{
		add(palettes, {ids[0], Mode::Read, D3D12_RESOURCE_STATE_GENERIC_READ});
		add(palettes, {ids[1], Mode::Write, D3D12_RESOURCE_STATE_COPY_DEST});
		for (UINT j = 1; j < 5; ++j)
		{
			add(skinning, {ids[j], Mode::Read, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE});
		}
	}
	if (!s.Skin.empty())
	{
		skinning.Accesses.push_back({VertexResource, Mode::Write, UnorderedAccess});
	}
	g.Operations.push_back(palettes);
	g.Operations.push_back(skinning);
	Operation upload{"scene upload buckets"};
	upload.Lists = UploadBucketCount;
	upload.Target = Queue::Copy;
	upload.FrameSlotLocal = true; // Source and DEFAULT buffers are both owned by s.
	for (UINT i = 0; i < 4; ++i)
	{
		if (s.Buffers[i].Upload)
		{
			upload.Accesses.push_back({i, Mode::Write, D3D12_RESOURCE_STATE_COPY_DEST});
			upload.Accesses.push_back({8 + i, Mode::Read, D3D12_RESOURCE_STATE_GENERIC_READ});
		}
	}
	g.Operations.push_back(upload);
	g.Operations.push_back(
	    {"reset visible counts", {{5, Mode::Write, UnorderedAccess}, {7, Mode::Write, UnorderedAccess}}});
	Operation cull{"GPU scene culling"};
	for (UINT i = 0; i < 3; ++i)
	{
		cull.Accesses.push_back({i, Mode::Read, ShaderRead});
	}
	for (UINT i = 4; i < 8; ++i)
	{
		cull.Accesses.push_back({i, Mode::ReadWrite, UnorderedAccess});
	}
	cull.Target = Queue::Compute;
	cull.FrameSlotLocal = true; // Reads this slot's camera and scene buffers; writes its indirect buffers.
	for (auto& a : cull.Accesses)
	{
		if (a.Usage == Mode::Read)
		{
			a.Required = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
		}
	}
	g.Operations[ClearCountsOperation].Target = Queue::Compute;
	g.Operations[ClearCountsOperation].FrameSlotLocal = true;
	g.Operations.push_back(cull);
	Operation depth{s.EarlyNormals ? "scene DepthNormals ExecuteIndirect" : "scene depth ExecuteIndirect"};
	for (UINT i : {0u, 2u, 3u})
	{
		depth.Accesses.push_back({i, Mode::Read, ShaderRead});
	}
	for (UINT i : {4u, 5u})
	{
		depth.Accesses.push_back({i, Mode::Read, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT});
	}
	depth.Accesses.push_back({DepthResource, Mode::Write, D3D12_RESOURCE_STATE_DEPTH_WRITE});
	g.Operations.push_back(depth);
	auto draw = depth;
	draw.Name = GBufferOperationName;
	draw.Accesses.back() = {DepthResource, Mode::Read, D3D12_RESOURCE_STATE_DEPTH_READ};
	for (auto* operation : {&g.Operations.back(), &draw})
	{
		operation->Accesses.push_back(
		    {VertexResource, Mode::Read,
		     D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE});
		operation->Accesses.push_back({IndexResource, Mode::Read, D3D12_RESOURCE_STATE_INDEX_BUFFER});
	}
	for (UINT i = 12; i < 17; ++i)
	{
		draw.Accesses.push_back({i, Mode::Write, D3D12_RESOURCE_STATE_RENDER_TARGET});
	}
	g.Operations.push_back(draw);
	if (s.Batches)
	{
		for (UINT i = 0; i < 5; ++i)
		{
			s.BatchIds[i] = Id(g.Resources.size());
			g.Resources.push_back({"skeletal batching " + std::to_string(i), 0, 0, true, true, Heap::Default});
		}
		for (Id op : {DepthOperation, GBufferOperation})
		{
			auto& accesses = g.Operations[op].Accesses;
			accesses.erase(std::remove_if(accesses.begin(), accesses.end(),
			                              [](auto a) { return a.Resource == 4 || a.Resource == 5; }),
			               accesses.end());
			accesses.push_back({s.BatchIds[1], Mode::Read, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT});
			accesses.push_back({s.BatchIds[4], Mode::Read, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT});
			accesses.push_back({s.BatchIds[2], Mode::Read, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE});
		}
		std::vector<Operation> batching;
		batching.push_back({"skeletal private counter snapshot",
		                    {{5, Mode::Read, D3D12_RESOURCE_STATE_COPY_SOURCE},
		                     {s.BatchIds[4], Mode::Write, D3D12_RESOURCE_STATE_COPY_DEST}}});
		for (UINT stage = 0; stage < 3; ++stage)
		{
			Operation operation{"skeletal batching stage " + std::to_string(stage),
			                    {{0, Mode::Read, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE},
			                     {4, Mode::Read, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE}}};
			for (UINT i = 0; i < 5; ++i)
			{
				operation.Accesses.push_back({s.BatchIds[i], Mode::ReadWrite, UnorderedAccess});
			}
			batching.push_back(operation);
		}
		g.Operations.insert(g.Operations.begin() + DepthOperation, batching.begin(), batching.end());
	}
	for (UINT i = 0; i < 2; ++i)
	{
		s.FrameIds[i] = Id(g.Resources.size());
		const State state = D3D12_RESOURCE_STATE_GENERIC_READ;
		g.Resources.push_back({"frame constants " + std::to_string(i), state, state, false, false, Heap::Upload});
	}

	const State frameRead = D3D12_RESOURCE_STATE_GENERIC_READ;
	g.Operations[CullingOperation].Accesses.push_back({s.FrameIds[1], Mode::Read, frameRead});
	for (UINT op : {s.Batches ? DepthOperation + BatchingOperationCount : DepthOperation,
	                s.Batches ? GBufferOperation + BatchingOperationCount : GBufferOperation})
	{
		for (UINT i = 0; i < 2; ++i)
		{
			g.Operations[op].Accesses.push_back({s.FrameIds[i], Mode::Read, frameRead});
		}
	}
	return g;
}
std::shared_ptr<const Schedule> SceneGeometry::Plan(UINT index, const AppendTechnique& append, const AppendTechnique& prelude,
                             bool singleDirect, const AppendTechnique& afterInteraction,
                             const AppendTechnique& afterDepth, const AppendOpaqueDepth& afterOpaqueDepth)
{
	auto& s = _slots.at(index);
	s.PlannedBindings.clear();
	UINT uploadMask = 0;
	for (UINT i = 0; i < 4; ++i)
		if (s.Buffers[i].Upload) uploadMask |= 1u << i;
	auto& base = _basePlan;
	// Skin IDs encode the first use (and hence the heap/state declaration) of each input.
	if (base.Template.Operations.empty() || base.UploadMask != uploadMask || base.Batched != bool(s.Batches) ||
	    base.DepthNormals != bool(s.EarlyNormals) || base.SkinIds != s.SkinIds)
	{
		base.Template = BuildBasePlan(s);
		base.UploadMask = uploadMask;
		base.Batched = bool(s.Batches);
		base.DepthNormals = bool(s.EarlyNormals);
		base.SkinIds = s.SkinIds;
		base.BatchIds = s.BatchIds;
		base.FrameIds = s.FrameIds;
	}
	s.BatchIds = base.BatchIds;
	s.FrameIds = base.FrameIds;
	Graph g = base.Template;
	GeometryTarget depthTarget;
	depthTarget.View = {s.EarlyNormals ? GDX12GeometryStage::DepthNormals : GDX12GeometryStage::Depth, _common.CameraView * _common.CameraProjection,
	                    _common.CameraView.Invert().Translation(), s.Camera};
	depthTarget.View.Key = 1;
	depthTarget.View.FrameSlot = index;
	depthTarget.View.DepthFormat = DXGI_FORMAT_D32_FLOAT;
	depthTarget.Depth = DepthResource;
	depthTarget.Dsv = s.Dsv.CPUHandle;
	depthTarget.Width = _width;
	depthTarget.Height = _height;
	depthTarget.Camera = s.FrameIds[1];
	depthTarget.View.SceneDepth = s.DepthView.get();
	auto gbufferTarget = depthTarget;
	gbufferTarget.View.Stage = GDX12GeometryStage::GBuffer;
	gbufferTarget.Dsv = s.ReadDepth.CPUHandle;
	gbufferTarget.View.ColorTargetCount = 5;
	gbufferTarget.Colors.clear();
	gbufferTarget.Rtvs.clear();
	for (UINT i = 0; i < 5; ++i)
	{
		gbufferTarget.Colors.push_back(GBufferResourceBegin + i);
		gbufferTarget.Rtvs.push_back(s.Color[i]->GetRTV()->CPUHandle);
		gbufferTarget.View.ColorFormats[i] = Formats[i];
	}
	s.PlannedBindings = Resources(index);
	AppendSkinImports(g, s);
	const Id sceneDepth = DepthOperation + (s.Batches ? BatchingOperationCount : 0);
	const Id sceneGBuffer = GBufferOperation + (s.Batches ? BatchingOperationCount : 0);
	Id normals = Invalid;
	s.OpaqueDepthReady = Invalid;
	if (s.EarlyNormals)
	{
		normals = NativeWork::ResourceFor(g, s.PlannedBindings, s.EarlyNormals->GetResource()->D3DResource.Get(),
		                                  "Scene.DepthNormals.Normals");
		depthTarget.Colors.push_back(normals);
		depthTarget.Rtvs.push_back(s.EarlyNormals->GetRTV()->CPUHandle);
		depthTarget.View.ColorTargetCount = 1;
		depthTarget.View.ColorFormats[0] = Formats[2];
		g.Operations[sceneDepth].Accesses.push_back({normals, Mode::Write, D3D12_RESOURCE_STATE_RENDER_TARGET});
	}
	const std::vector<GeometryTarget> targets{depthTarget, gbufferTarget};
	s.LindenWork.Commands.clear();
	s.ShadowInputCopies.clear();
	s.Linden = _linden;
	s.LindenPose = {};
	const Id grassBegin = Id(g.Operations.size());
	Id interactionEnd = grassBegin;
	Id firstGrassGBuffer = Invalid;
	_grass->Append(g, index, s.PlannedBindings, s.Buffers[2].Srv, targets, false,
	    [&]
	    {
		    if (afterInteraction)
		    {
			    afterInteraction(g, s.PlannedBindings);
			    interactionEnd = Id(g.Operations.size());
		    }
	    },
	    [&]
	    {
		    if (afterDepth) afterDepth(g, s.PlannedBindings);
		    if (s.CompletePrepass)
		    {
			    s.OpaqueDepthReady = Id(g.Operations.size());
			    Operation ready{s.EarlyNormals ? "scene DepthNormals ready" : "scene opaque depth ready",
			        {{DepthResource, Mode::Read, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE}}};
			    if (s.EarlyNormals)
				    ready.Accesses.push_back({normals, Mode::Read, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE});
			    g.Operations.push_back(std::move(ready));
			    g.Operations[sceneGBuffer].Dependencies.push_back(s.OpaqueDepthReady);
			    if (afterOpaqueDepth) afterOpaqueDepth(g, s.PlannedBindings, s.OpaqueDepthReady);
		    }
		    firstGrassGBuffer = Id(g.Operations.size());
		    if (s.CompletePrepass && s.Linden)
			    _lindenDraw.Append(g, s.PlannedBindings, s.LindenWork, index, gbufferTarget, s.Buffers[2].Srv,
			                       s.Linden, s.LindenPose);
	    },
	    [&]
	    {
		    s.LindenPose = _lindenSimulation.Append(g, s.PlannedBindings, s.LindenWork, s.Linden, _grass->LindenWind());
		    if (!s.Linden) return;
		    _lindenDraw.Append(g, s.PlannedBindings, s.LindenWork, index, depthTarget, s.Buffers[2].Srv,
		                      s.Linden, s.LindenPose);
	    });
	if (s.Linden && !s.CompletePrepass)
	{
		_lindenDraw.Append(g, s.PlannedBindings, s.LindenWork, index, gbufferTarget, s.Buffers[2].Srv,
		                   s.Linden, s.LindenPose);
	}
	if (append)
	{
		append(g, s.PlannedBindings);
	}
	const Id preludeBegin = Id(g.Operations.size());
	if (prelude)
	{
		prelude(g, s.PlannedBindings);
	}
	std::vector<Id> order;
	order.reserve(g.Operations.size());
	for (Id id = preludeBegin; id < g.Operations.size(); ++id)
	{
		order.push_back(id);
	}
	// Interaction sources are frozen upload inputs, so the field and its particle consumers can start before scene depth.
	for (Id id = grassBegin; id < interactionEnd; ++id)
	{
		order.push_back(id);
	}
	for (Id id = 0; id <= preludeBegin; ++id)
	{
		if (id == SceneUploadOperation && s.SkinImport != Invalid)
		{
			order.push_back(s.SkinImport);
		}
		if (id == s.SkinImport) continue;
		if (id == firstGrassGBuffer)
		{
			order.push_back(sceneGBuffer);
		}
		if (id == preludeBegin || (id >= grassBegin && id < interactionEnd) ||
		    (id == sceneGBuffer && firstGrassGBuffer != Invalid))
		{
			continue;
		}
		if (g.Operations[id].Accesses.empty() && !g.Operations[id].SideEffect)
		{
			continue;
		}
		order.push_back(id);
	}
	for (const auto& [exportOp, restoreOp] : s.ShadowInputCopies)
	{
		const auto& inputs = g.Operations[exportOp].Accesses;
		const auto& dependencies = g.Operations[exportOp].Dependencies;
		const auto original = std::find(order.begin(), order.end(), exportOp);
		auto destination = order.begin();
		for (auto operation = order.begin(); operation != original; ++operation)
		{
			const auto& accesses = g.Operations[*operation].Accesses;
			if (std::find(dependencies.begin(), dependencies.end(), *operation) != dependencies.end() ||
			    std::any_of(accesses.begin(), accesses.end(), [&](const auto& access)
			{
				return access.Usage != Mode::Read && std::any_of(inputs.begin(), inputs.end(),
				    [&](const auto& input) { return input.Resource == access.Resource; });
			})) destination = operation + 1;
		}
		const auto insertion = destination - order.begin();
		order.erase(original);
		if (restoreOp != Invalid) order.erase(std::find(order.begin(), order.end(), restoreOp));
		// The export depends on the frozen input producers, leaving G-buffer draws independent of GPU1.
		auto inserted = order.insert(order.begin() + insertion, exportOp);
		if (restoreOp != Invalid) order.insert(inserted + 1, restoreOp);
	}
	// These producers consume only frozen slot data. Issue them before persistent
	// simulations or shadow exports can block their queues on the previous frame.
	if (!singleDirect)
		std::stable_partition(order.begin(), order.end(), [](Id id) {
			return id == SceneUploadOperation || id == ClearCountsOperation || id == CullingOperation;
		});
	std::vector<Id> remap(g.Operations.size(), Invalid);
	for (Id i = 0; i < order.size(); ++i)
	{
		remap[order[i]] = i;
	}
	Graph reordered;
	reordered.Operations.reserve(order.size());
	reordered.Resources = std::move(g.Resources);
	for (auto id : order)
	{
		auto op = std::move(g.Operations[id]);
		for (auto& dep : op.Dependencies)
		{
			dep = remap.at(dep);
			if (dep == Invalid)
			{
				throw std::logic_error("Scene plan removed an explicit producer");
			}
		}
		reordered.Operations.push_back(std::move(op));
	}
	// Cache only logical declarations. Bindings and recording callbacks are rebuilt for this frame.
	if (s.CompiledSchedule && s.SingleDirect == singleDirect && s.CompiledOrder == order &&
	    s.CompiledGraph.Operations == reordered.Operations && s.CompiledGraph.Resources == reordered.Resources)
		return s.CompiledSchedule;
	auto compiled = std::make_shared<Schedule>(Compile(reordered, singleDirect));
	auto& schedule = *compiled;
	// Record callbacks and feature waits use the original operation IDs, including gaps from culled work.
	for (Id i = 0; i < order.size(); ++i)
	{
		const Id original = order[i];
		const Id packet = schedule.PacketFor(i);
		schedule.Packets[packet].Operation = original;
		remap[original] = packet;
	}
	schedule.PacketByOperation = std::move(remap);
	if (s.CompletePrepass)
	{
		if (schedule.PacketFor(s.OpaqueDepthReady) >= schedule.PacketFor(sceneGBuffer))
			throw std::logic_error("Opaque depth publication must precede the scene G-buffer");
	}
	s.CompiledGraph = std::move(reordered);
	s.CompiledOrder = std::move(order);
	s.SingleDirect = singleDirect;
	s.CompiledSchedule = std::move(compiled);
	return s.CompiledSchedule;
}
void SceneGeometry::AppendVegetationView(Graph& graph, std::vector<ID3D12Resource*>& bindings, UINT slot,
                                    const GeometryTarget& target)
{
	auto& s = _slots.at(slot);
	_grass->Append(graph, slot, bindings, s.Buffers[2].Srv, {target}, true);
	if (s.Linden)
	{
		_lindenDraw.Append(graph, bindings, s.LindenWork, slot, target, s.Buffers[2].Srv, s.Linden, s.LindenPose);
	}
}

std::unordered_set<ID3D12Resource*> SceneGeometry::LiveProbeInputs() const
{
	const auto geometry = _resources.GeometryBuffer->FreezeRecordingBinding();
	std::unordered_set<ID3D12Resource*> live{geometry.VertexResource, geometry.IndexResource,
	                                       _emptyVertices.Get(), _emptyIndices.Get()};
	const auto addBuffer = [&](const auto& buffer) {
		if (buffer) live.insert(buffer->GetResource().D3DResource.Get());
	};
	for (const auto& slot : _slots)
		for (UINT i = 0; i < 4; ++i)
			live.insert(slot.Buffers[i].Data.Get());
	for (const auto& frame : _grass->_frames)
		for (const auto& patch : frame.Built)
			addBuffer(patch.Vertices);
	for (const auto& [id, grass] : _grass->_gpu->_grass)
		for (const auto& roots : grass.Roots)
			addBuffer(roots);
	for (const auto& frame : _grass->_gpu->_frames)
		for (const auto& parameters : frame.DrawParameters)
			addBuffer(parameters);
	if (const auto& linden = _lindenSimulation._resident)
		for (const auto& pose : linden->Poses)
			addBuffer(pose);
	return live;
}

std::unordered_set<ID3D12Resource*> SceneGeometry::LiveProbeCaptureInputs(
    SceneEnvironment& environment, UINT slot, std::vector<GDX12Texture*>* materialTextures) const
{
	auto live = LiveProbeInputs();
	for (const auto& frame : _resources.FrameConstants)
		live.insert(frame->SkyCB->GetResource().D3DResource.Get());
	for (UINT i = 0; i < 4; ++i)
	{
		auto* link = environment.Output(i);
		if (link && link->IsInitialized()) live.insert(link->GetTexture()->GetResource()->D3DResource.Get());
	}
	if (auto* transmittance = environment.CaptureTransmittance())
		live.insert(transmittance->GetResource()->D3DResource.Get());
	const auto textureIndex = [](GDX12Texture* texture) {
		const UINT index = texture->GetSRV()->HeapIndex;
		return index >= Texture2D_StartIndex && index < Texture2D_StartIndex + Texture2D_RangeLength ?
		    index - Texture2D_StartIndex : UINT_MAX;
	};
	if (slot >= _slots.size() || !_slots[slot].Buffers[SceneInstances].Data)
	{
		// Preflight budgets run before a new frame slot is populated.
		for (const auto& [name, texture] : _resources.Textures)
			if (textureIndex(texture.get()) != UINT_MAX)
				live.insert(texture->GetResource()->D3DResource.Get());
		live.erase(nullptr);
		return live;
	}
	const auto& scene = _slots.at(slot);
	const auto& frame = *_resources.FrameConstants.at(slot);
	const auto* materials = frame.MaterialCache->GetCPUData();
	const UINT materialCount = frame.MaterialCache->GetElementCount();
	std::unordered_set<UINT> textureIndices;
	const auto addMaterial = [&](UINT index, bool mesh = false) {
		if (index >= materialCount) return;
		const auto& material = materials[index];
		if (mesh && (material.RenderLayer == UINT(MaterialType::Transparent) || material.ReflectionProbePreview)) return;
		textureIndices.insert(material.DiffuseIndex);
		if (material.Flags & 1u) textureIndices.insert(material.NormalIndex);
		if (material.Flags & 2u) textureIndices.insert(material.SpecularIndex);
		if (material.Flags & 4u) textureIndices.insert(material.RoughnessIndex);
		if (material.Flags & 8u) textureIndices.insert(material.EmissiveIndex);
	};
	const auto* instances = frame.InstanceCache->GetCPUData();
	const UINT instanceCount = frame.InstanceCache->GetElementCount();
	const auto* draws = _resources.IndirectCommandsCache->GetCPUData();
	const UINT drawCount = (std::min)(scene.Draws, _resources.IndirectCommandsCache->GetElementCount());
	for (UINT draw = 0; draw < drawCount; ++draw)
		if (draws[draw].InstanceCount && draws[draw].InstanceID < instanceCount)
			addMaterial(instances[draws[draw].InstanceID].MaterialIndex, true);
	if (scene.Batches)
		for (UINT i = 0; i < instanceCount; ++i)
			if (instances[i].SkinBatch != UINT_MAX)
				addMaterial(instances[i].MaterialIndex);
	for (const auto& grass : _grass->Primitives())
		if (grass.Visible && grass.CapturedInReflections)
			addMaterial(grass.MaterialIndex);
	if (scene.Linden)
		for (const auto& batch : scene.Linden->Batches)
			addMaterial(batch.MaterialIndex);

	const auto addTexture = [&](GDX12Texture* texture) {
		const UINT index = textureIndex(texture);
		if (index == UINT_MAX || !textureIndices.erase(index)) return;
		live.insert(texture->GetResource()->D3DResource.Get());
		if (materialTextures) materialTextures->push_back(texture);
	};
	if (materialTextures)
		for (auto* texture : scene.ProbeCanvases)
			addTexture(texture);
	for (const auto& [name, texture] : _resources.Textures)
		addTexture(texture.get());
	live.erase(nullptr);
	return live;
}

void SceneGeometry::RemoteProbeVegetation::Forget(ID3D12Resource* retired)
{
	for (auto view = Views.lower_bound({retired, 0}); view != Views.end() && view->first.first == retired;)
		view = Views.erase(view);
}

void SceneGeometry::AppendVegetationView(Graph& primary, std::vector<ID3D12Resource*>& primaryBindings,
                                         ProbeInputMirror& inputs, Graph& remote,
                                         std::vector<ID3D12Resource*>& remoteBindings, NativeWork& work,
                                         RemoteProbeVegetation& vegetation, UINT slot, const GeometryTarget& view,
                                         const GDX12Descriptor& remoteMaterials, Id material, Id main,
                                         D3D12_GPU_VIRTUAL_ADDRESS mainAddress, D3D12_GPU_DESCRIPTOR_HANDLE localLights)
{
	if (!view.View.IncludeApplicationGeometry) return;
	const bool capture = view.View.Stage == GDX12GeometryStage::ReflectionCapture && view.View.CaptureLighting;
	if (!capture && view.View.Stage != GDX12GeometryStage::Shadow)
		throw std::invalid_argument("Unsupported remote vegetation view");
	auto& scene = _slots.at(slot);
	auto& owner = vegetation.Grass.Owner;
	const auto mirror = [&](GDX12Resource& source, UINT stride) {
		auto* original = source.D3DResource.Get();
		const Id primaryId = NativeWork::ResourceFor(primary, primaryBindings, original, "probe vegetation input");
		auto* local = inputs.Mirror(primary, primaryBindings, original, primaryId, true);
		ProbeVegetationBuffer result{
		    NativeWork::ResourceFor(remote, remoteBindings, local, "probe owner vegetation input"), local, {}};
		if (stride)
		{
			auto& descriptor = vegetation.Views[{local, stride}];
			if (!descriptor)
			{
				auto* heap = owner.SRV_UAV_Heap.get();
				D3D12_SHADER_RESOURCE_VIEW_DESC desc{};
				desc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
				desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
				desc.Buffer.NumElements = UINT(local->GetDesc().Width / stride);
				desc.Buffer.StructureByteStride = stride;
				descriptor = std::make_unique<GDX12Descriptor>();
				descriptor->InitAsSRV(local, &desc, heap, heap->GetAvailableIndex(SceneDescriptorStart));
			}
			result.Srv = descriptor->GPUHandle;
		}
		return result;
	};
	auto target = view;
	const auto read = [&](Id resource, State state) {
		if (std::none_of(target.AdditionalReads.begin(), target.AdditionalReads.end(),
		                 [resource](auto access) { return access.Resource == resource; }))
			target.AdditionalReads.push_back({resource, Mode::Read, state});
	};
	read(material, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
	for (const auto constant : {main, target.Camera})
	{
		if (constant == Invalid) continue;
		read(constant, remote.Resources.at(constant).Memory == Heap::Upload ? D3D12_RESOURCE_STATE_GENERIC_READ :
		                                                                    D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
	}
	_grass->AppendProbeCapture(remote, remoteBindings, work, vegetation.Grass, slot, target, remoteMaterials,
	                           mainAddress, localLights, mirror);
	if (scene.Linden)
	{
		if (!vegetation.Linden) vegetation.Linden = std::make_unique<LindenDraw>(owner, true);
		const auto pose = mirror(scene.LindenPose.Current->GetResource(), sizeof(LindenPoseVertex));
		const LindenDraw::CaptureInputs capture{pose.Resource, material, main, pose.Srv, localLights, mainAddress};
		vegetation.Linden->Append(remote, remoteBindings, work, slot, target, remoteMaterials, scene.Linden,
		                          scene.LindenPose, &capture);
	}
}
std::vector<ID3D12Resource*> SceneGeometry::Resources(UINT index) const
{
	const auto& s = _slots.at(index);
	std::vector<ID3D12Resource*> result;
	for (auto& b : s.Buffers)
	{
		result.push_back(b.Data.Get());
	}
	for (UINT i = 0; i < 4; ++i)
	{
		result.push_back(s.Buffers[i].Source.Get());
	}
	for (auto& c : s.Color)
	{
		result.push_back(c->GetResource()->D3DResource.Get());
	}
	result.push_back(s.Depth.Get());
	result.push_back(s.Geometry.VertexResource ? s.Geometry.VertexResource : s.Buffers[0].Data.Get());
	result.push_back(s.Geometry.IndexResource ? s.Geometry.IndexResource : s.Buffers[1].Data.Get());
	result.insert(result.end(), s.SkinBindings.begin(), s.SkinBindings.end());
	if (s.Batches)
	{
		for (auto* resource : s.Batcher->RecordingResources())
		{
			result.push_back(resource);
		}
		result.push_back(s.BatchCounter.Get());
	}
	for (const auto& buffer : s.FrameBuffers)
	{
		result.push_back(buffer.Data.Get());
	}

	return result;
}
void SceneGeometry::Record(UINT index, Id op, UINT bucket, ID3D12GraphicsCommandList* cmd) const
{
	const auto& s = _slots.at(index);
	const auto& b = s.Buffers;
	if (op == s.OpaqueDepthReady) return;
	if (op == s.CanvasOperation)
	{
		auto* heap = _resources.SRV_UAV_Heap->GetHeap().Get();
		cmd->SetDescriptorHeaps(1, &heap);
		RecordGeometry(s, GeometryPass::WorldCanvas, cmd);
		return;
	}
	if (s.SkinImports.Record(op, cmd) || s.LindenWork.Record(op, cmd) || _grass->Record(index, op, cmd))
	{
		return;
	}
	if (s.Batches && op >= DepthOperation && op < DepthOperation + BatchingOperationCount)
	{
		if (op == DepthOperation)
		{
			cmd->CopyBufferRegion(s.BatchCounter.Get(), 0, b[5].Data.Get(), 0, CounterBytes);
		}
		else
		{
			s.Batcher->RecordStage(cmd, op - (DepthOperation + 1), s.Draws, s.Batches,
			                       b[0].Data->GetGPUVirtualAddress(), b[4].Data->GetGPUVirtualAddress(),
			                       s.BatchCounter->GetGPUVirtualAddress());
		}
		return;
	}
	if (s.Batches && op >= DepthOperation + BatchingOperationCount)
	{
		op -= BatchingOperationCount;
	}
	if (op == PaletteUploadOperation)
	{
		for (const auto& skin : s.Skin)
		{
			skin.RecordPalette(cmd);
		}
		return;
	}
	if (op == SkinningOperation)
	{
		for (const auto& skin : s.Skin)
		{
			skin.Record(cmd, s.Geometry.Vertices.BufferLocation, skin.OutputVertex);
		}
		return;
	}
	op -= SceneUploadOperation;
	if (op == 0)
	{
		RecordUploads(s, bucket, cmd);
		return;
	}
	ID3D12DescriptorHeap* heap = _resources.SRV_UAV_Heap->GetHeap().Get();
	cmd->SetDescriptorHeaps(1, &heap);
	if (op == 1)
	{
		cmd->SetComputeRootSignature(_clearRoot->GetRootSignature().Get());
		cmd->SetPipelineState(_clear.Get());
		cmd->SetComputeRootDescriptorTable(_clearRoot->GetURootParamIndex(0), b[5].Uav.GPUHandle);
		cmd->SetComputeRootDescriptorTable(_clearRoot->GetURootParamIndex(1), b[7].Uav.GPUHandle);
		cmd->Dispatch(1, 1, 1);
	}
	else if (op == 2)
	{
		cmd->SetComputeRootSignature(_cullRoot->GetRootSignature().Get());
		cmd->SetPipelineState(_cull.Get());
		cmd->SetComputeRootConstantBufferView(_cullRoot->GetBRootParamIndex(0), s.Camera);
		for (UINT i = 0; i < 3; ++i)
		{
			cmd->SetComputeRootDescriptorTable(_cullRoot->GetTRootParamIndex(i), b[i].Srv.GPUHandle);
		}
		for (UINT i = 0; i < 4; ++i)
		{
			cmd->SetComputeRootDescriptorTable(_cullRoot->GetURootParamIndex(i), b[4 + i].Uav.GPUHandle);
		}
		if (s.Draws)
		{
			cmd->Dispatch((s.Draws + 63) / 64, 1, 1);
		}
	}
	else if (op == 3 || op == 4)
	{
		RecordGeometry(s, op == 3 ? GeometryPass::Depth : GeometryPass::GBuffer, cmd);
	}
}

void SceneGeometry::RecordUploads(const Slot& slot, UINT bucket, ID3D12GraphicsCommandList* cmd) const
{
	const auto& b = slot.Buffers;
	for (UINT i = 0; i < 4; ++i)
	{
		if (!b[i].Upload)
		{
			continue;
		}
		const UINT stride = i == 0   ? sizeof(GDX12InstanceData)
		                    : i == 1 ? sizeof(GDX12IndirectDrawArgs)
		                    : i == 2 ? sizeof(GDX12MaterialConstants)
		                             : sizeof(GDX12TransformConstants);
		const UINT count = UINT(b[i].Bytes / stride), begin = count * bucket / UploadBucketCount,
		           end = count * (bucket + 1) / UploadBucketCount;
		for (const auto& range : b[i].Ranges)
		{
			const UINT first = (std::max)(begin, range.first), last = (std::min)(end, range.second);
			if (last > first)
			{
				cmd->CopyBufferRegion(b[i].Data.Get(), UINT64(first) * stride, b[i].Source.Get(),
				                      UINT64(first) * stride, UINT64(last - first) * stride);
			}
		}
	}
}
void SceneGeometry::RecordGeometry(const Slot& s, GeometryPass pass, ID3D12GraphicsCommandList* cmd) const
{
	const auto& b = s.Buffers;
	const bool depth = pass == GeometryPass::Depth;
	cmd->SetGraphicsRootSignature(_drawRoot->GetRootSignature().Get());
	cmd->SetPipelineState(depth ? (s.EarlyNormals ? _depthNormals.Get() : _depth.Get())
	                            : pass == GeometryPass::GBuffer ? _gbuffer.Get() : _worldCanvas.Get());
	cmd->SetGraphicsRootConstantBufferView(_drawRoot->GetBRootParamIndex(1), s.Main);
	cmd->SetGraphicsRootConstantBufferView(_drawRoot->GetBRootParamIndex(2), s.Camera);
	const UINT buffers[] = {2, 3, 0};
	for (UINT i = 0; i < 3; ++i)
	{
		cmd->SetGraphicsRootDescriptorTable(_drawRoot->GetTRootParamIndex(i), b[buffers[i]].Srv.GPUHandle);
	}
	cmd->SetGraphicsRootDescriptorTable(_drawRoot->GetTRootParamIndex(3),
	                                    _resources.SRV_UAV_Heap->GetGPUHandle(Texture2D_StartIndex));
	const auto geom = _drawRoot->GetGeometryRootParamIndex();
	// Valid bindings even for branches unused by static geometry.
	const auto vertex = s.Geometry.Vertices.BufferLocation;
	cmd->SetGraphicsRootShaderResourceView(geom, vertex ? vertex : b[0].Data->GetGPUVirtualAddress());
	cmd->SetGraphicsRootShaderResourceView(geom + 1, s.Batches ? s.Batcher->VisibleInstancesAddress()
	                                                           : b[0].Data->GetGPUVirtualAddress());
	D3D12_VIEWPORT vp{0, 0, float(_width), float(_height), 0, 1};
	D3D12_RECT rect{0, 0, LONG(_width), LONG(_height)};
	cmd->RSSetViewports(1, &vp);
	cmd->RSSetScissorRects(1, &rect);
	D3D12_CPU_DESCRIPTOR_HANDLE rt[5];
	for (UINT i = 0; i < 5; ++i)
	{
		rt[i] = s.Color[i]->GetRTV()->CPUHandle;
	}
	const auto dsv = depth ? s.Dsv.CPUHandle : s.ReadDepth.CPUHandle;
	const auto normals = depth && s.EarlyNormals ? s.EarlyNormals->GetRTV()->CPUHandle : D3D12_CPU_DESCRIPTOR_HANDLE{};
	cmd->OMSetRenderTargets(depth ? UINT(bool(s.EarlyNormals)) : 5, depth ? &normals : rt, FALSE, &dsv);
	if (depth)
	{
		if (s.EarlyNormals)
		{
			const float clear[4] = {};
			cmd->ClearRenderTargetView(normals, clear, 0, nullptr);
		}
		cmd->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 0, 0, 0, nullptr);
	}
	else if (pass == GeometryPass::GBuffer)
	{
		const float clear[4] = {};
		for (auto handle : rt)
		{
			cmd->ClearRenderTargetView(handle, clear, 0, nullptr);
		}
	}
	cmd->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	if (s.Draws && s.Geometry.VertexResource)
	{
		cmd->IASetVertexBuffers(0, 1, &s.Geometry.Vertices);
		cmd->IASetIndexBuffer(&s.Geometry.Indices);
		if (pass == GeometryPass::WorldCanvas)
		{
			for (const auto& draw : s.CanvasDraws)
			{
				cmd->SetGraphicsRoot32BitConstant(0, draw.InstanceID, 0);
				cmd->DrawIndexedInstanced(draw.IndexCountPerInstance, draw.InstanceCount, draw.StartIndexLocation,
				                          draw.BaseVertexLocation, draw.StartInstanceLocation);
			}
		}
		else
		{
			cmd->ExecuteIndirect(_signature.Get(), s.Draws,
			                     s.Batches ? s.Batcher->RecordingResources()[1] : b[4].Data.Get(), 0,
			                     s.Batches ? s.BatchCounter.Get() : b[5].Data.Get(), 0);
		}
	}
}
} // namespace BistroRender
