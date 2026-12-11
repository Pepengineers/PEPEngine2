#include "QueueSubmission.h"
#include "Engine.RendererDX12/GDX12CommandQueue.h"
#include "Engine.RendererDX12/GDX12CommandList.h"
#include "Engine.Core/Logging/Logger.h"
#include <algorithm>
#include <atomic>
#include <stdexcept>
#include <climits>
#include <cassert>
#include <filesystem>
#include <thread>
namespace BistroRender {
namespace {
std::atomic<uint64_t> NextIncarnation{1};
size_t Index(Queue queue) {
    switch(queue) { case Queue::Direct:return 0; case Queue::Compute:return 1; case Queue::Copy:return 2; }
    throw std::invalid_argument("unknown queue identity");
}
bool Equal(LUID a,LUID b) { return a.HighPart==b.HighPart && a.LowPart==b.LowPart; }
}
namespace {
ComPtr<ID3D12Fence> CreateSharedFence(ID3D12Device& device)
{
    ComPtr<ID3D12Fence> fence;
    ThrowIfFailed(device.CreateFence(0, D3D12_FENCE_FLAG_SHARED | D3D12_FENCE_FLAG_SHARED_CROSS_ADAPTER,
                                     IID_PPV_ARGS(&fence)));
    return fence;
}

ComPtr<ID3D12Fence> OpenFence(ID3D12Device& source, ID3D12Fence& fence, ID3D12Device& destination)
{
    HANDLE handle = nullptr;
    ThrowIfFailed(source.CreateSharedHandle(&fence, nullptr, GENERIC_ALL, nullptr, &handle));
    ComPtr<ID3D12Fence> opened;
    const auto hr = destination.OpenSharedHandle(handle, IID_PPV_ARGS(&opened));
    CloseHandle(handle);
    ThrowIfFailed(hr);
    return opened;
}
}

struct QueueSubmission::TransferCalibration
{
    static constexpr unsigned Deliveries = 8, SlotCount = 3;
    using Event = std::unique_ptr<void, decltype(&CloseHandle)>;
    struct Stream
    {
        Id From = Invalid, To = Invalid;
        Queue Export{}, Import{};
        struct Texture
        {
            std::array<TransferBuffer, SlotCount> Shared;
            std::array<GDX12ResourceHandle, 2> Local;
            D3D12_PLACED_SUBRESOURCE_FOOTPRINT Layout{};
        };
        std::vector<Texture> Textures;
        std::array<ComPtr<ID3D12CommandAllocator>, 2> Allocators;
        std::array<std::array<ComPtr<ID3D12GraphicsCommandList>, Deliveries>, 2> Commands;
        std::array<std::array<std::vector<ID3D12CommandList*>, Deliveries>, 2> Packets;
        ComPtr<ID3D12Fence> Gate;
    };
    struct Progress
    {
        std::array<CompletionToken, SlotCount> Imported{};
        CompletionToken LastExport, LastImport;
        uint64_t GateRetirement = 0;
        bool Gated = false, Released = false;
        bool EventRegistered = false, EventObserved = false;
    };
    std::array<Stream, 2> Streams;
    std::array<Progress, 2> Run;
    std::array<Event, 2> Events{Event(nullptr, CloseHandle), Event(nullptr, CloseHandle)};
};

QueueSubmission::DeviceContext::DeviceContext(GDX12Device& device, std::unique_ptr<GDX12Device> owned)
    : Owned(std::move(owned)), Device(device), Identity(device.GetDevice())
{
    ThrowIfFailed(Identity.As(&ComIdentity));
    Queues[0].Queue = device.GetCommandQueue();
    for (auto queue : {Queue::Compute, Queue::Copy})
    {
        auto& timeline = Queues[Index(queue)];
        timeline.Owned = std::make_unique<GDX12CommandQueue>(&device, queue == Queue::Copy ?
            D3D12_COMMAND_LIST_TYPE_COPY : D3D12_COMMAND_LIST_TYPE_COMPUTE);
        timeline.Queue = timeline.Owned.get();
    }
}

QueueSubmission::QueueSubmission(GDX12Device& primary, std::vector<DeviceDesc> adapters, int primaryIndex)
    : _adapters(std::move(adapters)), _primaryIndex(primaryIndex), _devices(_adapters.size() + 1),
      _unavailable(_devices.size()), _incarnation(NextIncarnation.fetch_add(1))
{
    if (!Equal(primary.GetAdapterLuid(), _adapters.at(primaryIndex).AdapterLuid))
        throw std::invalid_argument("Bistro primary device differs from the selected DXGI adapter");
    for (size_t index = 0; index < _adapters.size(); ++index)
        _adapterLabels.push_back("[" + std::to_string(index) + "] " +
            std::filesystem::path(_adapters[index].Name).u8string());
    _devices[0] = std::make_unique<DeviceContext>(primary);
}

Id QueueSubmission::SelectAdapter(int hardwareIndex)
{
    if (hardwareIndex == -1 || hardwareIndex == _primaryIndex) return 0;
    if (hardwareIndex < 0 || size_t(hardwareIndex) >= _adapters.size())
        return 0;
    // Zero is the primary recording context. Other IDs map to absolute hardware indices plus one.
    const Id id = Id(hardwareIndex) + 1;
    std::lock_guard lock(_mutex);
    if (_devices[id]) return id;
    if (_unavailable[id]) return 0;

    try {
        const auto& adapter = _adapters[hardwareIndex];
        auto device = std::make_unique<GDX12Device>();
        ThrowIfFailed(device->Initialize(adapter.Adapter));
        if (!Equal(device->GetAdapterLuid(), adapter.AdapterLuid))
            throw std::runtime_error("Bistro remote device differs from the selected DXGI adapter");
        auto& remoteDevice = *device;
        auto context = std::make_unique<DeviceContext>(remoteDevice, std::move(device));
        auto& primary = *_devices[0];
        std::array<ComPtr<ID3D12Fence>, 3> primaryFences;
        for (size_t index = 0; index < primary.Queues.size(); ++index)
        {
            auto& local = primary.Queues[index];
            auto& remote = context->Queues[index];
            auto& fence = primaryFences[index];
            fence = local.Shared;
            if (!fence) fence = CreateSharedFence(*primary.Identity.Get());
            remote.PrimaryOnRemote = OpenFence(*primary.Identity.Get(), *fence.Get(), *context->Identity.Get());
            remote.Shared = CreateSharedFence(*context->Identity.Get());
            remote.OnPrimary = OpenFence(*context->Identity.Get(), *remote.Shared.Get(), *primary.Identity.Get());
        }
        for (size_t index = 0; index < primary.Queues.size(); ++index)
        {
            auto& local = primary.Queues[index];
            if (local.Shared) continue;
            // Cover primary tokens issued before a remote adapter was selected in F1.
            if (local.Issued)
                ThrowIfFailed(local.Queue->GetCommandQueue()->Signal(primaryFences[index].Get(), local.Issued));
            local.Shared = std::move(primaryFences[index]);
        }
        _devices[id] = std::move(context);
        return id;
    } catch (const DxException& error) {
        Log::Warning("RenderGraph", "Bistro adapter ", AdapterLabel(id), " unavailable: ", error.ToString());
    } catch (const std::exception& error) {
        Log::Warning("RenderGraph", "Bistro adapter ", AdapterLabel(id), " unavailable: ", error.what());
    }
    _unavailable[id] = true;
    return 0;
}

const std::string& QueueSubmission::AdapterLabel(Id id) const
{
    return _adapterLabels.at(id == 0 ? _primaryIndex : id - 1);
}

LUID QueueSubmission::AdapterLuid(Id id) const
{
    return _adapters.at(id == 0 ? _primaryIndex : id - 1).AdapterLuid;
}

UINT QueueSubmission::AdapterVendor(Id id) const
{
    DXGI_ADAPTER_DESC3 desc{};
    if (FAILED(_adapters.at(id == 0 ? _primaryIndex : id - 1).Adapter->GetDesc3(&desc))) return 0;
    return desc.VendorId;
}

void QueueSubmission::BeginBenchmarkWaits()
{
    std::lock_guard<std::mutex> lock(_mutex);
    _benchmarkWaits.clear();
    _benchmarkPackets.clear();
    _benchmarkSlots.clear();
    _benchmarkEpoch.store(++_nextBenchmarkEpoch, std::memory_order_relaxed);
}

std::vector<QueueSubmission::BenchmarkWait> QueueSubmission::EndBenchmarkWaits()
{
    std::vector<std::shared_ptr<BenchmarkSlot>> slots;
    {
        std::lock_guard lock(_mutex);
        _benchmarkEpoch.store(0, std::memory_order_relaxed);
        slots.swap(_benchmarkSlots);
    }
    // The measurement window is closed. Finish only the captured submissions, including
    // secondary producers that can retire their normal frame slots on a different thread.
    for (const auto& slot : slots)
    {
        std::lock_guard lock(slot->Mutex);
        CollectBenchmarkSlot(*slot, true);
    }
    std::lock_guard lock(_mutex);
    return std::exchange(_benchmarkWaits, {});
}

bool QueueSubmission::TrackBenchmarkSlot(const std::shared_ptr<BenchmarkSlot>& slot, uint64_t epoch)
{
    std::lock_guard lock(_mutex);
    if (epoch != BenchmarkEpoch()) return false;
    if (slot->Epoch != epoch) _benchmarkSlots.push_back(slot);
    return true;
}

std::vector<QueueSubmission::BenchmarkPacket> QueueSubmission::TakeBenchmarkPackets()
{
    std::lock_guard<std::mutex> lock(_mutex);
    return std::exchange(_benchmarkPackets, {});
}

std::vector<QueueSubmission::PacketInterval> QueueSubmission::ReadBenchmarkIntervals(
    uint64_t& epoch, size_t& cursor, bool consume)
{
    std::vector<PacketInterval> intervals;
    if (!BenchmarkEpoch()) return intervals;
    std::lock_guard lock(_mutex);
    const auto active = BenchmarkEpoch();
    if (epoch != active)
    {
        epoch = active;
        cursor = 0;
    }
    if (!active) return intervals;
    for (; cursor < _benchmarkPackets.size(); ++cursor)
    {
        const auto& packet = _benchmarkPackets[cursor];
        if (packet.Token && packet.Calibrated && packet.BeginMs > 0 && packet.EndMs > packet.BeginMs)
            intervals.push_back({packet.Token.Device, packet.BeginMs, packet.EndMs});
    }
    // Search owns the detailed packets until it has ranked the probe. A manual run only draws them.
    if (consume)
    {
        _benchmarkPackets.clear();
        cursor = 0;
    }
    return intervals;
}

std::vector<int> QueueSubmission::BenchmarkAdapterIndices(bool includeUnavailable) const
{
    std::lock_guard lock(_mutex);
    std::vector<int> adapters;
    for (int i = 0; i < int(_adapters.size()); ++i)
        if (i != _primaryIndex && (includeUnavailable || !_unavailable[i + 1])) adapters.push_back(i);
    return adapters;
}

void QueueSubmission::LogFirstImport(const char* technique, CompletionToken source, CompletionToken imported) const
{
    assert(source && source.Device != 0 && imported && imported.Device == 0);
    Log::Info("RenderGraph", technique, " first import from ", AdapterLabel(source.Device), " on primary ",
              AdapterLabel(0), " exportFence=", source.Value, " importFence=", imported.Value);
}

QueueSubmission::~QueueSubmission() {
    // A failed Signal leaves unknown in-flight work. Quarantine every connected queue and fence.
    try {
        Check();
        while (!TransferCalibrationRetired()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    } catch(...) { _quarantined.store(true); }
    if(!_quarantined.load()) return;
    static_cast<void>(_transferRetirement.release());
    for (auto& [route, fence] : _peerFences) fence.Detach();
    for (auto& device : _devices) if (device)
    {
        device->Identity.Detach();
        for (auto& timeline : device->Queues)
        {
            timeline.Owned.release();
            timeline.Shared.Detach();
            timeline.OnPrimary.Detach();
            timeline.PrimaryOnRemote.Detach();
            if (timeline.Queue) timeline.Queue->GetCommandQueue()->AddRef();
        }
        device->Owned.release();
    }
}
GDX12Device& QueueSubmission::Device(Id id) const {
    const auto& context = _devices.at(id);
    if (!context) throw std::invalid_argument("unconfigured device context");
    return context->Device;
}
QueueSubmission::TransferBuffer QueueSubmission::CreateTransferBuffer(Id remote, uint64_t bytes) const {
    return CreateTransferBuffer(0, remote, bytes);
}
QueueSubmission::TransferBuffer QueueSubmission::CreateTransferBuffer(Id first, Id second, uint64_t bytes) const {
    if (first == second || !bytes) throw std::invalid_argument("invalid cross-adapter buffer");
    auto* primary = Device(first).GetDevice().Get();
    auto* secondary = Device(second).GetDevice().Get();
    const auto desc = CD3DX12_RESOURCE_DESC::Buffer(bytes, D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER);
    const auto a = primary->GetResourceAllocationInfo(0, 1, &desc);
    const auto b = secondary->GetResourceAllocationInfo(0, 1, &desc);
    if (a.SizeInBytes == UINT64_MAX || b.SizeInBytes == UINT64_MAX)
        ThrowIfFailed(DXGI_ERROR_UNSUPPORTED);
    D3D12_HEAP_DESC heap{};
    heap.SizeInBytes = (std::max)(a.SizeInBytes, b.SizeInBytes);
    heap.Alignment = (std::max)(a.Alignment, b.Alignment);
    heap.Properties = CD3DX12_HEAP_PROPERTIES(D3D12_HEAP_TYPE_DEFAULT);
    heap.Flags = D3D12_HEAP_FLAG_SHARED | D3D12_HEAP_FLAG_SHARED_CROSS_ADAPTER;
    // The heap has two adapter views and one physical backing store.
    const std::lock_guard lock(_transferAllocationMutex);
    MEMORYSTATUSEX memory{sizeof(memory)};
    if (!GlobalMemoryStatusEx(&memory) || heap.SizeInBytes > (std::min)(memory.ullAvailPhys, memory.ullAvailPageFile))
        ThrowIfFailed(E_OUTOFMEMORY);
    for (const Id id : {first, second})
    {
        auto& device = Device(id);
        D3D12_FEATURE_DATA_ARCHITECTURE1 arch{};
        ThrowIfFailed(device.GetDevice()->CheckFeatureSupport(D3D12_FEATURE_ARCHITECTURE1, &arch, sizeof(arch)));
        const auto segment = arch.UMA ? DXGI_MEMORY_SEGMENT_GROUP_LOCAL : DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL;
        DXGI_QUERY_VIDEO_MEMORY_INFO info{};
        ThrowIfFailed(device.GetAdapter()->QueryVideoMemoryInfo(0, segment, &info));
        if (heap.SizeInBytes > info.Budget - (std::min)(info.Budget, info.CurrentUsage))
            ThrowIfFailed(E_OUTOFMEMORY);
    }
    TransferBuffer buffer;
    ThrowIfFailed(secondary->CreateHeap(&heap, IID_PPV_ARGS(&buffer.Heaps[1])));
    HANDLE handle = nullptr;
    ThrowIfFailed(secondary->CreateSharedHandle(buffer.Heaps[1].Get(), nullptr, GENERIC_ALL, nullptr, &handle));
    const auto opened = primary->OpenSharedHandle(handle, IID_PPV_ARGS(&buffer.Heaps[0]));
    CloseHandle(handle);
    ThrowIfFailed(opened);
    for (Id id = 0; id < 2; ++id) {
        const auto device = id == 0 ? first : second;
        ThrowIfFailed(Device(device).GetDevice()->CreatePlacedResource(buffer.Heaps[id].Get(), 0, &desc,
            D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&buffer.Resources[id])));
        ValidateResource(device, buffer.Resources[id].Get());
    }
    return buffer;
}

bool QueueSubmission::TransferCalibrationRetired()
{
    if (!_transferRetirement) return true;
    auto& work = *_transferRetirement;
    try
    {
        CheckHealth();
        for (size_t i = 0; i < work.Run.size(); ++i)
        {
            auto& p = work.Run[i];
            if (!p.Gated) continue;
            if (p.LastExport && !Complete(p.LastExport)) return false;
            if (p.LastImport && !Complete(p.LastImport)) return false;
            if (p.GateRetirement)
            {
                const auto completed = work.Streams[i].Gate->GetCompletedValue();
                if (completed == UINT64_MAX) ThrowIfFailed(DXGI_ERROR_DEVICE_REMOVED);
                if (completed < p.GateRetirement) return false;
            }
            if (p.EventRegistered && !p.EventObserved)
            {
                const auto status = WaitForSingleObject(work.Events[i].get(), 0);
                if (status == WAIT_TIMEOUT) return false;
                // Preserve the event handle if the OS cannot confirm that notification was delivered.
                if (status == WAIT_FAILED) static_cast<void>(work.Events[i].release());
                p.EventObserved = true;
            }
        }
    }
    catch (...)
    {
        _quarantined.store(true);
        static_cast<void>(_transferRetirement.release());
        throw;
    }
    _transferRetirement.reset();
    return true;
}

QueueSubmission::TransferSample QueueSubmission::MeasureTransfer(const TransferStream& first,
    const TransferStream* second, std::chrono::steady_clock::time_point deadline)
{
    using Clock = std::chrono::steady_clock;
    constexpr unsigned deliveries = TransferCalibration::Deliveries;
    constexpr unsigned slotCount = TransferCalibration::SlotCount;
    const size_t count = second ? 2 : 1;
    const auto requireTime = [&] {
        if (Clock::now() >= deadline) throw std::runtime_error("calibration time expired");
    };
    if (!TransferCalibrationRetired()) throw std::runtime_error("previous calibration copies still retiring");
    auto work = std::make_unique<TransferCalibration>();
    auto& streams = work->Streams;
    TransferSample result;
    for (size_t i = 0; i < count; ++i)
    {
        requireTime();
        auto& stream = streams[i];
        const auto& request = i == 0 ? first : *second;
        const auto& [from, to, exportQueue, importQueue, shapes] = request;
        const auto [low, high] = std::minmax(from, to);
        stream.From = from;
        stream.To = to;
        stream.Export = exportQueue;
        stream.Import = importQueue;
        for (const auto& shape : shapes)
        {
            auto& texture = stream.Textures.emplace_back();
            D3D12_PLACED_SUBRESOURCE_FOOTPRINT peerLayout{};
            UINT rows = 0;
            UINT64 rowBytes = 0, bytes = 0, peerBytes = 0;
            Device(from).GetDevice()->GetCopyableFootprints(&shape, 0, 1, 0, &texture.Layout, &rows, &rowBytes, &bytes);
            Device(to).GetDevice()->GetCopyableFootprints(&shape, 0, 1, 0, &peerLayout, nullptr, nullptr, &peerBytes);
            if (!bytes || bytes == UINT64_MAX || peerBytes != bytes ||
                peerLayout.Footprint.RowPitch != texture.Layout.Footprint.RowPitch)
                throw std::runtime_error("incompatible calibration texture footprints");
            result.Bytes[i] += rows * rowBytes * texture.Layout.Footprint.Depth;
            for (auto& slot : texture.Shared)
            {
                requireTime();
                slot = CreateTransferBuffer(low, high, bytes);
            }
            const auto sourceState = exportQueue == Queue::Copy ? D3D12_RESOURCE_STATE_COMMON : D3D12_RESOURCE_STATE_COPY_SOURCE;
            const auto destinationState = importQueue == Queue::Copy ? D3D12_RESOURCE_STATE_COMMON : D3D12_RESOURCE_STATE_COPY_DEST;
            texture.Local[0] = Device(from).CreateResource(D3D12_HEAP_TYPE_DEFAULT, shape, sourceState);
            texture.Local[1] = Device(to).CreateResource(D3D12_HEAP_TYPE_DEFAULT, shape, destinationState);
        }
        if (!result.Bytes[i]) throw std::invalid_argument("empty calibration packet");
        ThrowIfFailed(Device(from).GetDevice()->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&stream.Gate)));
        work->Events[i].reset(CreateEventW(nullptr, FALSE, FALSE, nullptr));
        if (!work->Events[i]) ThrowIfFailed(HRESULT_FROM_WIN32(GetLastError()));
        for (size_t side = 0; side < 2; ++side)
        {
            requireTime();
            const auto id = side == 0 ? from : to;
            auto& device = Device(id);
            const auto queue = side == 0 ? exportQueue : importQueue;
            const auto type = queue == Queue::Copy ? D3D12_COMMAND_LIST_TYPE_COPY :
                queue == Queue::Compute ? D3D12_COMMAND_LIST_TYPE_COMPUTE : D3D12_COMMAND_LIST_TYPE_DIRECT;
            ThrowIfFailed(device.GetDevice()->CreateCommandAllocator(type, IID_PPV_ARGS(&stream.Allocators[side])));
            for (unsigned round = 0; round < deliveries; ++round)
            {
                requireTime();
                auto& list = stream.Commands[side][round];
                ThrowIfFailed(device.GetDevice()->CreateCommandList(0, type, stream.Allocators[side].Get(), nullptr,
                    IID_PPV_ARGS(&list)));
                for (const auto& texture : stream.Textures)
                {
                    const auto& slot = texture.Shared[round % slotCount];
                    const CD3DX12_TEXTURE_COPY_LOCATION shared(slot.Resources[id == low ? 0 : 1].Get(), texture.Layout);
                    const CD3DX12_TEXTURE_COPY_LOCATION local(texture.Local[side].Get(), 0);
                    list->CopyTextureRegion(side == 0 ? &shared : &local, 0, 0, 0, side == 0 ? &local : &shared, nullptr);
                }
                ThrowIfFailed(list->Close());
                stream.Packets[side][round].push_back(list.Get());
            }
        }
    }

    const auto run = [&](unsigned rounds, uint64_t gateValue)
    {
        auto& progress = work->Run;
        progress = {};
        std::array<HANDLE, 2> pending{};
        const auto checkGate = [&](HRESULT hr)
        {
            if (FAILED(hr)) _quarantined.store(true);
            ThrowIfFailed(hr);
        };
        const auto wait = [&](DWORD active)
        {
            for (;;)
            {
                const auto now = Clock::now();
                if (now >= deadline) throw std::runtime_error("calibration time expired while waiting for GPU copies");
                const auto remaining = std::chrono::ceil<std::chrono::milliseconds>(deadline - now).count();
                const auto done = WaitForMultipleObjects(active, pending.data(), FALSE, DWORD((std::min)(remaining, decltype(remaining){10})));
                if (done == WAIT_TIMEOUT) { CheckHealth(); continue; }
                if (done == WAIT_FAILED) ThrowIfFailed(HRESULT_FROM_WIN32(GetLastError()));
                return done - WAIT_OBJECT_0;
            }
        };
        try
        {
            for (size_t i = 0; i < count; ++i)
            {
                requireTime();
                auto& s = streams[i];
                auto& queue = _devices[s.From]->Queues[Index(s.Export)].Queue;
                progress[i].Gated = true;
                checkGate(queue->GetCommandQueue()->Wait(s.Gate.Get(), gateValue));
            }
            for (unsigned round = 0; round < rounds; ++round)
                for (size_t i = 0; i < count; ++i)
                {
                    requireTime();
                    auto& s = streams[i];
                    auto& p = progress[i];
                    auto& reuse = p.Imported[round % slotCount];
                    // Only reusing a slot requires the earlier import to finish.
                    p.LastExport = Submit(s.From, s.Export, &s.Packets[0][round], 1,
                        reuse ? std::vector<CompletionToken>{reuse} : std::vector<CompletionToken>{});
                    requireTime();
                    p.LastImport = Submit(s.To, s.Import, &s.Packets[1][round], 1, {p.LastExport});
                    reuse = p.LastImport;
                }
            for (size_t i = 0; i < count; ++i)
            {
                requireTime();
                pending[i] = work->Events[i].get();
                NotifyOnCompletion(progress[i].LastImport, pending[i]);
                progress[i].EventRegistered = true;
            }
            requireTime();
            const auto start = Clock::now();
            for (size_t i = 0; i < count; ++i)
            {
                checkGate(streams[i].Gate->Signal(gateValue));
                progress[i].Released = true;
            }
            std::array<double, 2> seconds{};
            const auto stream = wait(DWORD(count));
            progress[stream].EventObserved = true;
            seconds[stream] = std::chrono::duration<double>(Clock::now() - start).count();
            if (second)
            {
                pending[0] = pending[1 - stream];
                wait(1);
                progress[1 - stream].EventObserved = true;
                seconds[1 - stream] = std::chrono::duration<double>(Clock::now() - start).count();
            }
            CheckHealth();
            requireTime();
            return seconds;
        }
        catch (...)
        {
            // Release every armed gate before checking health. A failed Submit may
            // already have executed a list even when it never returned a token.
            HRESULT releaseFailure = S_OK;
            for (size_t i = 0; i < count; ++i)
            {
                const auto& p = progress[i];
                if (!p.Gated || p.Released) continue;
                const auto hr = streams[i].Gate->Signal(gateValue);
                if (FAILED(hr)) releaseFailure = hr;
            }
            const auto retainQuarantinedWork = [&]
            {
                _quarantined.store(true);
                // Native failure can leave GPU objects or registered events in use.
                static_cast<void>(work.release());
            };
            try
            {
                ThrowIfFailed(releaseFailure);
                if (_quarantined.load()) throw; // Preserve the native submission failure.
                CheckHealth();
                bool armed = false;
                for (size_t i = 0; i < count; ++i)
                {
                    auto& p = progress[i];
                    if (!p.Gated) continue;
                    armed = true;
                    if (!p.LastExport)
                    {
                        // A queued gate may still reference its fence with no export to retire it.
                        const auto& stream = streams[i];
                        auto* queue = _devices[stream.From]->Queues[Index(stream.Export)].Queue;
                        p.GateRetirement = gateValue + 1;
                        checkGate(queue->GetCommandQueue()->Signal(stream.Gate.Get(), p.GateRetirement));
                    }
                }
                // Return to the benchmark immediately. Its first window waits for retirement.
                if (armed) _transferRetirement = std::move(work);
            }
            catch (...)
            {
                retainQuarantinedWork();
                throw;
            }
            throw;
        }
    };
    if (!second) result.DeliveryMs = 1000 * run(1, 1)[0];
    const auto seconds = run(deliveries, 2);
    for (size_t i = 0; i < count; ++i)
        result.MBps[i] = double(deliveries) * result.Bytes[i] / 1e6 / seconds[i];
    result.TotalMBps = double(deliveries) * (result.Bytes[0] + result.Bytes[1]) / 1e6 / (std::max)(seconds[0], seconds[1]);
    return result;
}

void QueueSubmission::Check() const {
    if(_quarantined.load()) throw std::runtime_error("submission domain quarantined");
    try {
        for (const auto& device : _devices) if (device)
        {
            if (device->Device.GetDevice().Get() != device->Identity.Get())
                throw std::runtime_error("device context incarnation changed");
            ThrowIfFailed(device->Identity->GetDeviceRemovedReason());
            for (const auto& timeline : device->Queues)
                if (timeline.Poisoned) throw std::runtime_error("submission domain quarantined after native failure");
        }
    } catch(...) { _quarantined.store(true); throw; }
}
void QueueSubmission::CheckHealth() const { std::lock_guard<std::mutex> lock(_mutex); Check(); }
std::pair<Id, HRESULT> QueueSubmission::RemovedDevice() const
{
    const std::lock_guard lock(_mutex);
    for (Id id = 0; id < _devices.size(); ++id)
        if (_devices[id])
            if (const auto result = _devices[id]->Identity->GetDeviceRemovedReason(); FAILED(result))
                return {id, result};
    return {Invalid, S_OK};
}

const QueueSubmission::Timeline& QueueSubmission::Resolve(CompletionToken token) const {
    Device(token.Device);
    const auto& t=_devices[token.Device]->Queues[Index(token.Target)];
    if(!token || token.Incarnation!=_incarnation || token.Value>t.Issued)
        throw std::invalid_argument("stale or unissued completion token");
    return t;
}
ID3D12Fence* QueueSubmission::CompletionFence(CompletionToken token) const {
    // RDP disconnect can invalidate cross-adapter fences while the owning queue remains healthy.
    return Resolve(token).Queue->GetFence().Get();
}
void QueueSubmission::NotifyOnCompletion(CompletionToken token, HANDLE event) const {
    if(!event) throw std::invalid_argument("missing completion event");
    std::lock_guard<std::mutex> lock(_mutex); Check();
    ThrowIfFailed(CompletionFence(token)->SetEventOnCompletion(token.Value, event));
}
bool QueueSubmission::Complete(CompletionToken token) const {
    std::lock_guard<std::mutex> lock(_mutex); Check();
    const auto value=CompletionFence(token)->GetCompletedValue();
    if(value==UINT64_MAX) { _quarantined.store(true); ThrowIfFailed(DXGI_ERROR_DEVICE_REMOVED); }
    return value>=token.Value;
}
void QueueSubmission::Wait(CompletionToken token) const {
    if (Complete(token)) return;
    std::unique_ptr<void, decltype(&CloseHandle)> event(CreateEventW(nullptr, FALSE, FALSE, nullptr), CloseHandle);
    if (!event) ThrowIfFailed(HRESULT_FROM_WIN32(GetLastError()));
    NotifyOnCompletion(token, event.get());
    do {
        const auto result = WaitForSingleObject(event.get(), 100);
        if (result == WAIT_FAILED) ThrowIfFailed(HRESULT_FROM_WIN32(GetLastError()));
        // An otherwise healthy queue may be waiting for a removed peer device.
    } while (!Complete(token));
}
void QueueSubmission::Drain() const {
    std::vector<CompletionToken> pending;
    {
        std::lock_guard<std::mutex> lock(_mutex);
        Check();
        for (Id device = 0; device < _devices.size(); ++device) if (_devices[device])
            for (const auto queue : {Queue::Direct, Queue::Compute, Queue::Copy})
                if (const auto issued = _devices[device]->Queues[Index(queue)].Issued)
                    pending.push_back({device, queue, issued, _incarnation});
    }
    for (const auto token : pending) Wait(token);
}
GraphResourceInfo QueueSubmission::ValidateResource(Id id, ID3D12Resource* resource) const {
    const auto info = GraphResourceInfo::Read(resource);
    const auto& device = Device(id);
    if (info.Owner != _devices[id]->ComIdentity.Get() || !Equal(info.Adapter, device.GetAdapterLuid()))
        throw std::invalid_argument("resource bound to wrong physical device/incarnation");
    return info;
}
CompletionToken QueueSubmission::Submit(Id device,BistroRender::Queue target,
    const std::vector<ID3D12CommandList*>* packets,size_t count,const std::vector<CompletionToken>& waits,
    GDX12CommandList* external, uint64_t benchmarkEpoch) {
    std::lock_guard<std::mutex> lock(_mutex); Check();
    Device(device); auto& t=_devices[device]->Queues[Index(target)];
    if (!count && !external)
        throw std::invalid_argument("empty/oversized packet submission");
    for (size_t i = 0; i < count; ++i) {
        const auto& lists = packets[i];
        if (lists.empty() || lists.size() > UINT_MAX) throw std::invalid_argument("invalid packet size");
        for(auto* list:lists) {
            ComPtr<ID3D12Device> owner; ThrowIfFailed(list->GetDevice(IID_PPV_ARGS(&owner)));
            ComPtr<IUnknown> a,b;
            ThrowIfFailed(owner.As(&a)); ThrowIfFailed(Device(device).GetDevice().As(&b));
            if(a.Get()!=b.Get()) throw std::invalid_argument("foreign command list device");
        }
    }
    for (auto token : waits) {
        const auto& producer = Resolve(token);
        if (device && token.Device && token.Device != device)
        {
            auto& fence = _peerFences[{token.Device, device, Index(token.Target)}];
            if (!fence) fence = OpenFence(*_devices[token.Device]->Identity.Get(), *producer.Shared.Get(), *_devices[device]->Identity.Get());
        }
    }
    try {
        t.Poisoned=true;
        for(auto token:waits) {
            const auto& producer=Resolve(token);
            if(token.Device==device && token.Target==target) continue;
            auto* fence = token.Device == device ? producer.Queue->GetFence().Get() :
                device == 0 ? producer.OnPrimary.Get() :
                token.Device == 0 ? _devices[device]->Queues[Index(token.Target)].PrimaryOnRemote.Get() :
                _peerFences.at({token.Device, device, Index(token.Target)}).Get();
            if(!fence) throw std::invalid_argument("missing cross-device fence handle");
            ThrowIfFailed(t.Queue->GetCommandQueue()->Wait(fence,token.Value));
            if (benchmarkEpoch && benchmarkEpoch == _nextBenchmarkEpoch && token.Device != device)
            {
                const auto wait = std::find_if(_benchmarkWaits.begin(), _benchmarkWaits.end(), [&](const auto& w)
                {
                    return w.From == token.Device && w.To == device && w.SourceQueue == token.Target && w.TargetQueue == target;
                });
                if (wait == _benchmarkWaits.end())
                    _benchmarkWaits.push_back({token.Device, device, token.Target, target, token.Value, 1});
                else ++wait->Count;
            }
        }
        uint64_t value=0;
        if(external) { t.Queue->ExecuteCommandList(external); value=external->FenceValue; }
        else {
            // The executor has already grouped lists that can share a native execution boundary.
            for (size_t i = 0; i < count; ++i) {
                const auto& lists = packets[i];
                t.Queue->GetCommandQueue()->ExecuteCommandLists(UINT(lists.size()),lists.data());
            }
            value=t.Queue->Signal();
        }
        if(t.Shared) ThrowIfFailed(t.Queue->GetCommandQueue()->Signal(t.Shared.Get(),value));
        t.Issued=value; t.Poisoned=false;
        return {device,target,value,_incarnation};
    } catch(...) { _quarantined.store(true); throw; } // No token is published.
}
}
