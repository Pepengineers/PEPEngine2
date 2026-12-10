#include "Engine.RendererDX12/GDX12GeometryBuffer.h"

#include "Engine.RendererDX12/GDX12CommandQueue.h"
#include "Engine.RendererDX12/GDX12CommandList.h"

#include <cstring>

GDX12GeometryBuffer::GDX12GeometryBuffer(GDX12Device* device) : _device(device)
{
}

GDX12GeometryBuffer::~GDX12GeometryBuffer() = default;

void GDX12GeometryBuffer::Clear()
{
    _meshCache.clear();
    _vertexBuffer.Reset();
    _indexBuffer.Reset();
    _vertexBufferView = {};
    _indexBufferView = {};
    _totalIndices = 0;
    _totalVertices = 0;
}

void GDX12GeometryBuffer::AddMesh(const Mesh* mesh, MeshHandle handle)
{
    const auto key = handle.GetValue();
    if (_meshCache.find(key) != _meshCache.end())
    {
        return;
    }

    auto gpuMesh = std::make_unique<GPUMesh>(mesh);
    UINT vertexEnd = _totalVertices;
    UINT indexEnd = _totalIndices;
    for (auto& submesh : gpuMesh->SubMeshes)
    {
        const auto& source = *submesh.CPUSubmesh;
        submesh.StartVertexLocation = vertexEnd;
        submesh.StartIndexLocation = indexEnd;
        submesh.MaterialIndex = source.MaterialIndex;
        vertexEnd += static_cast<UINT>(source.GetVertexCount());
        indexEnd += static_cast<UINT>(source.GetIndexCount());
    }

    struct Upload
    {
        ComPtr<ID3D12Resource> Staging;
        ComPtr<ID3D12Resource> Target;
        UINT64 Offset;
        UINT64 Size;
    };
    const auto prepare = [&](auto members, UINT64 usedBytes, UINT64 endBytes, const ComPtr<ID3D12Resource>& buffer)
    {
        const auto uploadSize = endBytes - usedBytes;
        const CD3DX12_HEAP_PROPERTIES uploadHeap(D3D12_HEAP_TYPE_UPLOAD);
        const auto uploadDesc = CD3DX12_RESOURCE_DESC::Buffer(uploadSize);
        ComPtr<ID3D12Resource> staging;
        ThrowIfFailed(_device->GetDevice()->CreateCommittedResource(&uploadHeap, D3D12_HEAP_FLAG_NONE,
            &uploadDesc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&staging)));
        BYTE* mapped = nullptr;
        const D3D12_RANGE noRead{0, 0};
        ThrowIfFailed(staging->Map(0, &noRead, reinterpret_cast<void**>(&mapped)));
        for (const auto& submesh : mesh->GetSubMeshes())
        {
            const auto& data = submesh.*members;
            const auto byteCount = data.size() * sizeof(data.front());
            if (byteCount) { std::memcpy(mapped, data.data(), byteCount); }
            mapped += byteCount;
        }
        staging->Unmap(0, nullptr);

        const auto capacity = buffer ? buffer->GetDesc().Width : 0;
        auto target = buffer;
        if (endBytes > capacity)
        {
            const CD3DX12_HEAP_PROPERTIES defaultHeap(D3D12_HEAP_TYPE_DEFAULT);
            const auto desc = CD3DX12_RESOURCE_DESC::Buffer((std::max)(endBytes, capacity * 2));
            ThrowIfFailed(_device->GetDevice()->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE,
                &desc, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&target)));
        }
        return Upload{std::move(staging), std::move(target), usedBytes, uploadSize};
    };

    auto vertices = prepare(&SubMesh::Vertices, UINT64(_totalVertices) * VERTEX_SIZE, UINT64(vertexEnd) * VERTEX_SIZE, _vertexBuffer);
    auto indices = prepare(&SubMesh::Indices, UINT64(_totalIndices) * INDEX_SIZE, UINT64(indexEnd) * INDEX_SIZE, _indexBuffer);
    auto* queue = _device->GetCommandQueue();
    auto* list = queue->GetCommandList();
    const auto recordUpload = [&](const Upload& upload, const ComPtr<ID3D12Resource>& previous)
    {
        auto* commands = list->GetCommandList().Get();
        if (previous && previous.Get() != upload.Target.Get())
        {
            commands->CopyBufferRegion(upload.Target.Get(), 0, previous.Get(), 0, upload.Offset);
            list->RetainResource(previous);
        }
        commands->CopyBufferRegion(upload.Target.Get(), upload.Offset, upload.Staging.Get(), 0, upload.Size);
        list->RetainResource(upload.Staging);
        list->RetainResource(upload.Target);
    };
    recordUpload(vertices, _vertexBuffer);
    recordUpload(indices, _indexBuffer);
    queue->ExecuteCommandList(list);

    _vertexBuffer = std::move(vertices.Target);
    _indexBuffer = std::move(indices.Target);
    _totalVertices = vertexEnd;
    _totalIndices = indexEnd;
    _vertexBufferView = {_vertexBuffer->GetGPUVirtualAddress(), static_cast<UINT>(vertexEnd * VERTEX_SIZE), VERTEX_SIZE};
    _indexBufferView = {_indexBuffer->GetGPUVirtualAddress(), static_cast<UINT>(indexEnd * INDEX_SIZE), DXGI_FORMAT_R32_UINT};
    _meshCache.emplace(key, std::move(gpuMesh));
}

const GPUMesh* GDX12GeometryBuffer::GetGPUMeshByHandle(MeshHandle handle)
{
    const auto it = _meshCache.find(handle.GetValue());
    return it != _meshCache.end() ? it->second.get() : nullptr;
}
