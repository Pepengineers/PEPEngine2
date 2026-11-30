#pragma once

#include "Engine.RendererDX12\D3DHelpers.h"
#include <stdexcept>

class GDX12CommandQueue;

// Distinguishes missing adapter features from configuration and initialization errors.
class UnsupportedDeviceFeatureError : public std::runtime_error
{
public:
    using std::runtime_error::runtime_error;
};

//info on device capabilities
struct DeviceSpecs
{
	D3D_FEATURE_LEVEL MaxFeatureLevel;
	std::string Name;  // UTF-8
	size_t DedicatedVideoMemory;  // in bytes
	size_t DedicatedSystemMemory; // in bytes
	size_t SharedSystemMemory;    // in bytes
	unsigned PCIeGeneration = 0;  // 0 when unavailable or not applicable
	CD3DX12FeatureSupport Features;

	void InitializeFeatures(ID3D12Device* device);
	HRESULT GetFormatSupport(D3D12_FEATURE_DATA_FORMAT_SUPPORT& support) const;

private:
	// Populated on the render thread during resource and graph setup.
	mutable std::unordered_map<DXGI_FORMAT, D3D12_FEATURE_DATA_FORMAT_SUPPORT> _formatSupport;
};

enum EDeviceRole
{
	DEVICE_ROLE_PRIMARY,
	DEVICE_ROLE_SECONDARY
};

class GDX12Device : public std::enable_shared_from_this<GDX12Device>
{
public:
	GDX12Device();
	~GDX12Device();

	HRESULT Initialize(ComPtr<IDXGIAdapter4> adapter);
	void Reset();

	const ComPtr<ID3D12Device14>& GetDevice();
	const ComPtr<ID3D12Device14>& GetCommandQueueCreationDevice();
	GDX12CommandQueue* GetCommandQueue();
	GDX12CommandQueue* GetCopyCommandQueue();
	void Flush();
	HRESULT TryFlush() noexcept;
	const DeviceSpecs& GetDeviceFeatures() const;
	LUID GetAdapterLuid() const;
	const bool IsInitialized();

	EDeviceRole Role;
private:
	void CollectDeviceFeatures();

	ComPtr<IDXGIAdapter4> _adapter;
	ComPtr<ID3D12Device14> _device;
	ComPtr<ID3D12Device14> _proxyDevice;

	std::unique_ptr<GDX12CommandQueue> _commandQueue;
	std::unique_ptr<GDX12CommandQueue> _copyCommandQueue;

	bool _isInitialized;

	UINT _rtvDescriptorSize;
	UINT _dsvDescriptorSize;
	UINT _cbvSrvUavDescriptorSize;

	DeviceSpecs _specs;
};
