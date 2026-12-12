#include "BistroPlacementSearch.h"
#include "BistroBenchmarkModel.h"
#include "BistroProbeSettings.h"
#include "BistroProbeFreshness.h"
#include "Graph/QueueSubmission.h"
#include "Techniques/CloudPictureQuality.h"
#include "Techniques/CloudPictureTexture.h"
#include "Techniques/ProbeTransfer.h"
#include "Techniques/SceneAO.h"
#include "Techniques/SceneEnvironment.h"
#include "Techniques/ShadowDepthTransfer.h"
#include "Techniques/UI/BistroUICanvases.h"
#include "Engine.UI/OffscreenUI.h"
#include "Engine.RendererDX12/GDX12LightGrid.h"
#include <cmath>
#include <numeric>
#include <sstream>

namespace BistroPlacement
{
namespace
{
using BistroBenchmarkData::RunJournal;
using BistroRender::Id;
using BistroRender::Queue;
using Clock = std::chrono::steady_clock;
constexpr double BytesPerMB = 1'000'000;
constexpr unsigned MaskSide = 128, MediumSide = 1024;
constexpr uint64_t MaskBytes = uint64_t(MaskSide) * MaskSide * 4;
constexpr uint64_t MediumBytes = uint64_t(MediumSide) * MediumSide * 4;

struct TransferLimit
{
    std::string Path;
    double Capacity = 0, Occupied = 0, Addition = 0;
    double Remaining() const { return (std::max)(0., Capacity - Occupied); }
    double Excess() const { return (std::max)(0., Addition - Remaining()); }
};

std::array<uint64_t, 4> PacketClasses(Size output)
{
    const auto pixels = uint64_t(output.first) * output.second;
    std::array<uint64_t, 4> classes{MaskBytes, MediumBytes, pixels * 8, pixels * 16};
    std::sort(classes.begin(), classes.end());
    return classes;
}

unsigned FaceCount(unsigned mask)
{
    unsigned count = 0;
    for (; mask; mask &= mask - 1) ++count;
    return count;
}

std::string GpuName(int index, const std::vector<int>& adapters)
{
    return index < 0 ? std::string("GPU0") : "GPU" +
        std::to_string(std::distance(adapters.begin(), std::find(adapters.begin(), adapters.end(), index)) + 1);
}

std::string PathName(std::pair<int, int> path, const std::vector<int>& adapters)
{
    return GpuName(path.first, adapters) + " -> " + GpuName(path.second, adapters);
}

const char* QueueName(Queue queue)
{
    switch (queue)
    {
    case Queue::Copy: return "COPY";
    case Queue::Compute: return "COMPUTE";
    default: return "DIRECT";
    }
}

struct AOPackets
{
    std::vector<D3D12_RESOURCE_DESC> Input, Result;
};

AOPackets AOTransferShapes(const GDX12AOSettings& ao, Size render, bool localXeFilter)
{
    if (!render.first || !render.second) return {};
    if (ao.Resolution == GDX12AOResolution::Half)
        render = {(render.first + 1) / 2, (render.second + 1) / 2};
    if (ao.Implementation == 3 && (std::max)(render.first, render.second) < 16) render.first = 16;
    const auto texture = [&](DXGI_FORMAT format) {
        return CD3DX12_RESOURCE_DESC::Tex2D(format, render.first, render.second, 1, 1);
    };
    AOPackets packets{{texture(DXGI_FORMAT_R32_FLOAT)},
        {texture(ao.Implementation == 2 ? DXGI_FORMAT_R8_UINT : DXGI_FORMAT_R32_FLOAT)}};
    if (ao.Implementation != 1) packets.Input.push_back(texture(DXGI_FORMAT_R16G16B16A16_FLOAT));
    if (localXeFilter) packets.Result.push_back(texture(DXGI_FORMAT_R8_UNORM));
    return packets;
}

template<class Samples>
auto SampleFor(const Samples& sorted, uint64_t bytes)
{
    return std::lower_bound(sorted.begin(), sorted.end(), bytes,
        [](const auto& s, uint64_t size) { return s.Bytes < size; });
}
}

void SearchStrategy::CalibrateTransfers(BistroRender::QueueSubmission& submissions, Clock::time_point deadline)
{
    if (_transferSubmissions) return;
    auto& journal = *_transferJournal;
    if (!_remote || _adapters.empty())
    {
        journal.Config("TransferCalibration.Status", "skipped: fewer than two GPUs selected for search");
        return;
    }
    _transferSubmissions = &submissions;
    _calibratedAsyncQueues = _transferAsyncQueues->GetBool();
    const auto mainCopyQueue = _calibratedAsyncQueues ? Queue::Copy : Queue::Direct;
    journal.Config("TransferCalibration.MainGraphQueueMode", _calibratedAsyncQueues ? "async" : "single DIRECT");
    const auto start = Clock::now();
    const auto device = [](int index) { return index < 0 ? Id(0) : Id(index + 1); };
    std::vector<int> gpu{-1};
    gpu.insert(gpu.end(), _adapters.begin(), _adapters.end());
    for (size_t i = 0; i < gpu.size(); ++i)
    {
        const auto id = device(gpu[i]);
        const auto luid = submissions.AdapterLuid(id);
        journal.Config("TransferCalibration.GPU" + std::to_string(i), submissions.AdapterLabel(id) +
            " LUID " + std::to_string(luid.HighPart) + ":" + std::to_string(luid.LowPart));
    }
    constexpr size_t mediumShapeIndex = 1;
    const std::array shapes{
        CD3DX12_RESOURCE_DESC::Tex2D(DXGI_FORMAT_R32_FLOAT, MaskSide, MaskSide, 1, 1),
        CD3DX12_RESOURCE_DESC::Tex2D(DXGI_FORMAT_R32_FLOAT, MediumSide, MediumSide, 1, 1),
        CD3DX12_RESOURCE_DESC::Tex2D(DXGI_FORMAT_R16G16B16A16_FLOAT, _output.first, _output.second, 1, 1),
        CD3DX12_RESOURCE_DESC::Tex2D(DXGI_FORMAT_R32G32B32A32_FLOAT, _output.first, _output.second, 1, 1)};
    using Stream = BistroRender::QueueSubmission::TransferStream;
    std::ostringstream unmeasuredCopy, unmeasuredNative, unmeasuredJoint;
    const auto measure = [&](const std::string& label, const Stream& first, const Stream* second, std::ostringstream& unmeasured)
        -> std::optional<BistroRender::QueueSubmission::TransferSample>
    {
        if (Clock::now() >= deadline)
        {
            if (unmeasured.tellp() > 0) unmeasured << " | ";
            unmeasured << label;
            return {};
        }
        const auto prefix = "TransferCalibration." + label + " / ";
        const auto blocked = [&](const Stream& stream) {
            const auto [low, high] = std::minmax(stream.From, stream.To);
            return _support.UnsupportedSharedBuffers.count({int(low) - 1, int(high) - 1});
        };
        if (blocked(first) || (second && blocked(*second)))
        {
            journal.Config(prefix + "Status", "unsupported shared buffer path");
            return {};
        }
        const auto unavailable = [&](const std::string& reason) {
            journal.Config(prefix + "Status", "unavailable: " + reason);
            submissions.CheckHealth();
        };
        const auto queues = [](const Stream& stream) {
            return std::string(QueueName(stream.Export)) + "/" + QueueName(stream.Import);
        };
        try
        {
            const auto sample = submissions.MeasureTransfer(first, second, deadline);
            journal.Config(prefix + "FirstQueues", queues(first));
            journal.Config(prefix + "PayloadBytes", std::to_string(sample.Bytes[0]));
            journal.Config(prefix + "FirstMBps", RunJournal::Number(sample.MBps[0]));
            if (second)
            {
                journal.Config(prefix + "SecondQueues", queues(*second));
                journal.Config(prefix + "SecondPayloadBytes", std::to_string(sample.Bytes[1]));
                journal.Config(prefix + "SecondMBps", RunJournal::Number(sample.MBps[1]));
                journal.Config(prefix + "TotalMBps", RunJournal::Number(sample.TotalMBps));
                const auto fps = TargetFps[_profile];
                const TransferLimit estimate{label, sample.TotalMBps,
                    sample.Bytes[0] * fps / BytesPerMB, sample.Bytes[1] * fps / BytesPerMB};
                journal.Config(prefix + "ModelFirstStreamMBps", RunJournal::Number(estimate.Occupied));
                journal.Config(prefix + "ModelSecondStreamMBps", RunJournal::Number(estimate.Addition));
                journal.Config(prefix + "ModelJointAvailableBeforeSecondMBps", RunJournal::Number(estimate.Remaining()));
                journal.Config(prefix + "ModelJointExcessMBps", RunJournal::Number(estimate.Excess()));
            }
            else journal.Config(prefix + "DeliveryMs", RunJournal::Number(sample.DeliveryMs));
            return sample;
        }
        catch (const DxException& e) { unavailable(std::filesystem::path(e.ToString()).u8string()); }
        catch (const std::exception& e) { unavailable(e.what()); }
        return {};
    };

    struct NativeStream
    {
        TransferPath Path;
        JointPacket Kind;
        const char* Name;
        Stream Request;
    };
    auto ao = GetAmbientOcclusionSettings(QualityValue(AO, High));
    ao.Enabled = true;
    const auto aoExport = BistroRender::SceneAO::RemoteInputExportQueue(ao);
    const auto aoInputKind = aoExport == Queue::Direct ? JointPacket::AODirectInput : JointPacket::AOInput;
    const auto aoInputQueue = _calibratedAsyncQueues ? aoExport : Queue::Direct;
    const auto aoPackets = AOTransferShapes(ao, _output, false);
    const auto withEdges = AOTransferShapes(ao, _output, true).Result;
    const auto depth = CD3DX12_RESOURCE_DESC::Tex2D(DXGI_FORMAT_R32_TYPELESS, _output.first, _output.second, 1, 1);
    const auto nativeStreams = [&](int owner) {
        const auto remote = device(owner);
        std::vector<NativeStream> streams{
            {{-1, owner}, JointPacket::WboitDepth, "WBOIT depth", {0, remote, Queue::Direct, Queue::Copy, {depth}}},
            {{owner, -1}, JointPacket::WboitLayer, "WBOIT layer", {remote, 0, Queue::Direct, Queue::Direct, {shapes[2]}}}};
        if (BistroRender::SceneAO::SupportsRemote(ao, _aoDepthNormals))
        {
            streams.push_back({{-1, owner}, aoInputKind, "AO input", {0, remote, aoInputQueue, Queue::Compute, aoPackets.Input}});
            streams.push_back({{owner, -1}, JointPacket::AOResult, "AO result", {remote, 0, Queue::Compute, mainCopyQueue, aoPackets.Result}});
            if (ao.Implementation == 2)
                streams.push_back({{owner, -1}, JointPacket::AOResultWithEdges, "AO result with edges",
                    {remote, 0, Queue::Compute, mainCopyQueue, withEdges}});
        }
        return streams;
    };
    const auto streamName = [&](const NativeStream& stream) { return PathName(stream.Path, _adapters) + " " + stream.Name; };
    const auto directional = [&](TransferPath path, const D3D12_RESOURCE_DESC& shape) {
        const auto [from, to] = path;
        const auto format = shape.Format == DXGI_FORMAT_R32_FLOAT ? " R32_FLOAT" :
            shape.Format == DXGI_FORMAT_R16G16B16A16_FLOAT ? " R16G16B16A16_FLOAT" : " R32G32B32A32_FLOAT bundle";
        const auto label = PathName(path, _adapters) + " / " +
            std::to_string(shape.Width) + "x" + std::to_string(shape.Height) + format;
        const Stream stream{device(from), device(to), Queue::Copy, Queue::Copy, {shape}};
        if (const auto sample = measure(label, stream, nullptr, unmeasuredCopy))
            _transferPaths[path].push_back({sample->Bytes[0], sample->DeliveryMs, sample->MBps[0]});
    };
    const auto nativeDirectional = [&](const std::vector<NativeStream>& streams) {
        for (const auto& stream : streams)
            if (const auto sample = measure(streamName(stream) + " / native", stream.Request, nullptr, unmeasuredNative))
                _nativeTransferPaths.emplace(std::pair{stream.Path, stream.Kind},
                    TransferSample{sample->Bytes[0], sample->DeliveryMs, sample->MBps[0]});
    };
    std::vector<std::vector<NativeStream>> peerStreams;
    for (size_t i = 1; i < gpu.size(); ++i)
    {
        directional({-1, gpu[i]}, shapes[mediumShapeIndex]);
        directional({gpu[i], -1}, shapes[mediumShapeIndex]);
        peerStreams.push_back(nativeStreams(gpu[i]));
        nativeDirectional(peerStreams.back());
    }

    if (_adapters.size() > 1 && !_calibratedAsyncQueues)
        journal.Config("TransferCalibration.JointStatus", "uncovered: single DIRECT main graph");
    const auto aoStream = [](JointPacket kind) {
        return kind == JointPacket::AOInput || kind == JointPacket::AODirectInput ||
            kind == JointPacket::AOResult || kind == JointPacket::AOResultWithEdges;
    };
    const auto primaryQueue = [](const Stream& stream) {
        return stream.From == 0 ? stream.Export : stream.Import;
    };
    if (_calibratedAsyncQueues)
        for (size_t i = 0; i < peerStreams.size(); ++i)
            for (size_t j = i + 1; j < peerStreams.size(); ++j)
                for (const auto& first : peerStreams[i])
                    for (const auto& second : peerStreams[j])
                    {
                        if (aoStream(first.Kind) == aoStream(second.Kind)) continue;
                        const auto label = streamName(first) + " + " + streamName(second);
                        if (primaryQueue(first.Request) == primaryQueue(second.Request))
                        {
                            journal.Config("TransferCalibration." + label + " / Status", "uncovered: shared GPU0 queue");
                            continue;
                        }
                        if (const auto sample = measure(label, first.Request, &second.Request, unmeasuredJoint))
                            _jointTransfers.emplace(std::tuple{first.Path, second.Path, first.Kind, second.Kind},
                                JointSample{sample->Bytes, sample->TotalMBps});
                    }

    for (size_t i = 0; i < shapes.size(); ++i)
        for (int from : gpu)
            for (int to : gpu)
                if (from != to && (i != mediumShapeIndex || (from >= 0 && to >= 0)))
                    directional({from, to}, shapes[i]);
    for (auto& [path, samples] : _transferPaths)
        std::sort(samples.begin(), samples.end(), [](const auto& a, const auto& b) { return a.Bytes < b.Bytes; });
    if (Clock::now() >= deadline)
        journal.Config("TransferCalibration.Coverage", "remaining paths or packet classes unmeasured: warmup budget exhausted");
    const auto reportUnmeasured = [&](const char* category, const std::ostringstream& paths) {
        const auto labels = paths.str();
        if (!labels.empty()) journal.Config("TransferCalibration.Unmeasured." + std::string(category), labels);
    };
    reportUnmeasured("Copy", unmeasuredCopy);
    reportUnmeasured("Native", unmeasuredNative);
    reportUnmeasured("Joint", unmeasuredJoint);
    journal.Config("TransferCalibration.Seconds", RunJournal::Number(std::chrono::duration<double>(Clock::now() - start).count()));
    journal.Config("TransferCalibration.Units", "payload MB = 1,000,000 bytes, source release to completed destination import");
    journal.Config("TransferCalibration.Bundle", "16 bytes/pixel packed representative of an AO or Post input bundle. Its throughput covers the size class; delivery time is for the calibration texture.");
    journal.Config("TransferCalibration.Queues",
        "Generic directional size classes use COPY/COPY and are advisory. Native directional samples use effective AO and WBOIT queues. Joint samples cover separate GPU0 queues at one publication per flow per round.");
    if (!_jointTransfers.empty())
        journal.Config("TransferCalibration.JointReference",
            "The model keeps the first calibrated stream at target FPS and adds the second at the same cadence. Candidate estimates use the measured anchor layout.");
    journal.Config("TransferCalibration.Status", _transferPaths.empty() && _nativeTransferPaths.empty() && _jointTransfers.empty() ? "unavailable" : "see paths and samples");
}

void SearchStrategy::ObserveTransferLayout(const Config& config, Size render, int presentOwner)
{
    if (!_transferSubmissions || render.first == 0 || render.second == 0) return;
    const PostMode mode{config.Owners[Post], config.Provider, config.Preset};
    const auto observe = [](auto& observations, const auto& key, const auto& value) {
        const auto [it, inserted] = observations.try_emplace(key, value);
        if (!inserted && it->second != value) it->second.reset();
    };
    observe(_presentLayouts, std::pair{config, render}, presentOwner);
    observe(_presentModes, std::pair{mode, render}, presentOwner);
    observe(_transferRenderSizes, mode, render);
}

bool SearchStrategy::ShouldObserveTransferScene(const Trial& trial) const
{
    return trial.Full && !RemotePhase() && !_transferSceneSource;
}

void SearchStrategy::FinishTransferScene(const Trial& trial, const Result& result)
{
    if (!_transferSceneFrames || !ShouldObserveTransferScene(trial)) return;
    if (result.Valid && !result.MixedOwners && !result.Remote && trial.Settings == result.Settings)
    {
        _transferSceneSource = TransferSceneSource{trial.Id, result.Settings.Provider, result.Settings.Preset,
            QualityValue(SunShadowQuality, result.Settings.Levels[SunShadowQuality]), result.Render};
        return;
    }
    // A replacement full route must start with its own observations, including the minimum payloads.
    _transferSceneFrames = 0;
    _minTransferLights.reset();
    _minWaterPayload.reset();
    _wboitTransferFrames = {};
    _wboitInvariantFrames = {};
    _wboitPossible = {};
    _wboitAlwaysOwnsParticles = true;
    _wboitMayOwnParticles = false;
    _minWindPayload = {};
    _atmosphereUpdateFrames = {};
    _atmospherePayloads.reset();
    _minDirtySunCascades.reset();
    _maxRemoteSunCascades = 0;
    _minParticleTransfer = {};
    _particleTransferPopulation = 0;
    _particleDepthMayTransfer = false;
}

void SearchStrategy::ObserveTransferScene(unsigned lights, uint64_t waterPayload,
    const std::array<std::array<bool, 2>, 2>& transparency, const std::array<std::array<bool, 2>, 2>& invariantTransparency,
    const std::array<std::array<bool, 2>, 2>& possibleTransparency,
    const std::array<std::array<uint64_t, 4>, 2>& wind, bool wboitAlwaysOwnsParticles, bool wboitMayOwnParticles,
    const std::array<bool, 2>& atmosphereUpdates, const std::array<unsigned, 2>& sunCascades)
{
    _minTransferLights = (std::min)(_minTransferLights.value_or(lights), lights);
    _minWaterPayload = (std::min)(_minWaterPayload.value_or(waterPayload), waterPayload);
    if (!_transferSceneFrames) _minWindPayload = wind;
    for (size_t variant = 0; variant < transparency.size(); ++variant)
    {
        for (size_t leg = 0; leg < transparency[variant].size(); ++leg)
        {
            _wboitTransferFrames[variant][leg] += transparency[variant][leg];
            _wboitInvariantFrames[variant][leg] += invariantTransparency[variant][leg];
            _wboitPossible[variant][leg] |= possibleTransparency[variant][leg];
        }
        for (size_t tier = 0; tier < wind[variant].size(); ++tier)
            _minWindPayload[variant][tier] = (std::min)(_minWindPayload[variant][tier], wind[variant][tier]);
    }
    _wboitAlwaysOwnsParticles &= wboitAlwaysOwnsParticles;
    _wboitMayOwnParticles |= wboitMayOwnParticles;
    for (size_t lut = 0; lut < atmosphereUpdates.size(); ++lut)
        _atmosphereUpdateFrames[lut] += atmosphereUpdates[lut];
    _minDirtySunCascades = (std::min)(_minDirtySunCascades.value_or(sunCascades[0]), sunCascades[0]);
    _maxRemoteSunCascades = (std::max)(_maxRemoteSunCascades, sunCascades[1]);
    ++_transferSceneFrames;
}

void SearchStrategy::ObserveParticleTransfer(bool ownerDraw, const std::array<std::array<uint64_t, 4>, 3>& snapshots,
    uint64_t interaction, bool depth, unsigned population)
{
    _particleDepthMayTransfer |= depth;
    auto& observed = _minParticleTransfer[ownerDraw];
    if (!_transferSceneFrames)
    {
        _particleTransferPopulation = population;
        observed = {snapshots, interaction, depth};
    }
    else
    {
        if (_particleTransferPopulation != population) _particleTransferPopulation = 0;
        for (size_t group = 0; group < snapshots.size(); ++group)
            for (size_t tier = 0; tier < snapshots[group].size(); ++tier)
                observed.Snapshots[group][tier] = (std::min)(observed.Snapshots[group][tier], snapshots[group][tier]);
        observed.Interaction = (std::min)(observed.Interaction, interaction);
        observed.DepthCamera &= depth;
    }
}

struct SearchStrategy::TransferTraffic
{
    struct Stream
    {
        double MBps = 0;
        uint64_t PacketBytes = 0;
    };
    struct Flow : Stream
    {
        std::map<JointPacket, Stream> Native;
    };
    struct Packet
    {
        TransferPath Path;
        uint64_t Bytes;
        JointPacket Kind = JointPacket::None;

        bool operator==(const Packet& other) const
        {
            return std::tie(Path, Bytes, Kind) == std::tie(other.Path, other.Bytes, other.Kind);
        }
    };
    struct Chain
    {
        std::string Name;
        std::vector<Packet> Packets;
        std::optional<double> DeadlineMs;
        bool Reflection = false;
    };
    std::map<TransferPath, Flow> Flows;
    std::map<TransferPath, double> AdditionalPossibleMBps;
    std::map<std::string, double> ObservedPublicationHz;
    std::map<std::string, uint64_t> PayloadBytes;
    std::map<TransferPath, double> ReflectionForecastMBps;
    std::vector<Chain> Exact;
    std::set<std::string> Unknown;
    uint64_t SetupBytes = 0;
    unsigned RemoteProbes = 0, ProbeFacesPerPublication = 0, ProbeScheduleMinimumFrames = 0;
    double ProbeFacesPublishedPerSecond = 0;
    double ProbeFacesDuePerFrame = 0, ProbeScheduleCeilingPerFrame = 0;
    bool ProbeScheduleDeficit = false;
};

SearchStrategy::TransferTraffic SearchStrategy::DescribeTraffic(const Config& config, Size render, std::optional<int> present) const
{
    using namespace BistroRender;
    using Engine::UI::OffscreenFormat;
    TransferTraffic traffic;
    const auto fps = TargetFps[_profile];
    const auto enabled = [&](TechniqueId id) { return config.Levels[size_t(id)] != Off; };
    const auto quality = [&](TechniqueId id) { return QualityValue(size_t(id), config.Levels[size_t(id)]); };
    const auto mode = [&](size_t role) {
        return config.Sync[role] < 0 ? _placements[role].Modes.front() : config.Sync[role];
    };
    const auto add = [&](int from, int to, uint64_t bytes, double hz, uint64_t packetBytes,
                         JointPacket packet = JointPacket::None) {
        if (from == to || !bytes || hz <= 0) return;
        auto& flow = traffic.Flows[{from, to}];
        const double mbps = bytes * hz / BytesPerMB;
        flow.MBps += mbps;
        flow.PacketBytes = (std::max)(flow.PacketBytes, packetBytes);
        if (packet != JointPacket::None)
        {
            auto& stream = flow.Native[packet];
            stream.MBps += mbps;
            stream.PacketBytes = (std::max)(stream.PacketBytes, packetBytes);
        }
    };
    auto& device = _transferSubmissions->Device(0);
    const auto payload = [&](const D3D12_RESOURCE_DESC& shape) {
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
        UINT rows = 0;
        UINT64 rowBytes = 0;
        device.GetDevice()->GetCopyableFootprints(&shape, 0, 1, 0, &footprint, &rows, &rowBytes, nullptr);
        return rowBytes * rows * footprint.Footprint.Depth;
    };
    const auto tex = [&](DXGI_FORMAT format, Size size) -> uint64_t {
        return size.first && size.second ? payload(CD3DX12_RESOURCE_DESC::Tex2D(format, size.first, size.second, 1, 1)) : 0;
    };
    const auto exchange = [&](std::string name, int owner, uint64_t input, uint64_t output, bool exact,
                              JointPacket inputPacket = JointPacket::None, JointPacket outputPacket = JointPacket::None) {
        add(-1, owner, input, fps, input, inputPacket);
        add(owner, -1, output, fps, output, outputPacket);
        if (exact && (input || output))
        {
            auto& chain = traffic.Exact.emplace_back(TransferTraffic::Chain{std::move(name), {}});
            if (input) chain.Packets.push_back({{-1, owner}, input, inputPacket});
            if (output) chain.Packets.push_back({{owner, -1}, output, outputPacket});
        }
    };
    const auto unknown = [&](const char* name) { traffic.Unknown.insert(name); };
    const auto optionalFlow = [&](int from, int to, uint64_t bytes) {
        if (bytes) traffic.AdditionalPossibleMBps[{from, to}] += bytes * fps / BytesPerMB;
    };
    const auto depth = tex(DXGI_FORMAT_R32_FLOAT, render);
    const auto hdr = tex(DXGI_FORMAT_R16G16B16A16_FLOAT, render);
    constexpr size_t Grid = 1, Particles = 2, Picture = 5, SkyView = 6, Aerial = 7, Wboit = 8, Atrium = 9, Terrace = 10;
    for (size_t role = 0; role < config.Owners.size(); ++role)
    {
        const auto owner = config.Owners[role];
        if (owner < 0 && role != HUD) continue;
        if (role == AO && enabled(TechniqueId::AmbientOcclusion))
        {
            auto ao = GetAmbientOcclusionSettings(quality(TechniqueId::AmbientOcclusion));
            ao.Enabled = true;
            if (!SceneAO::SupportsRemote(ao, _aoDepthNormals)) continue;
            if (!depth) { unknown("AO internal size"); continue; }
            const bool edges = ao.Implementation == 2 && !config.RemoteAOFilter && ao.DenoisePasses > 0;
            const auto packets = AOTransferShapes(ao, render, edges);
            const auto packetBytes = [&](const auto& shapes) {
                return std::accumulate(shapes.begin(), shapes.end(), uint64_t{0},
                    [&](uint64_t total, const auto& shape) { return total + payload(shape); });
            };
            const bool exact = mode(role) == 1;
            const auto input = SceneAO::RemoteInputExportQueue(ao) == Queue::Direct ? JointPacket::AODirectInput : JointPacket::AOInput;
            const auto result = edges ? JointPacket::AOResultWithEdges : JointPacket::AOResult;
            exchange("AO", owner, packetBytes(packets.Input), packetBytes(packets.Result), exact,
                exact ? input : JointPacket::None, exact ? result : JointPacket::None);
        }
        else if (role == Grid)
        {
            if (!render.first || !_minTransferLights) unknown("light grid extent or scene light count");
            else if (*_minTransferLights)
            {
                const auto shape = LightGridSize(render.first, render.second, *_minTransferLights, GetLightGridSettings());
                exchange("Light grid Exact", owner, 0, uint64_t(shape.x) * shape.y * shape.z * shape.w * sizeof(UINT), true);
            }
        }
        else if (role == Water && enabled(TechniqueId::Water))
        {
            if (!_minWaterPayload || !*_minWaterPayload) unknown("active water display payload");
            else if (mode(role) == 2) unknown("independent water publication frequency");
            else exchange("Water Exact", owner, 0, *_minWaterPayload, true);
        }
        else if (role == Wind && enabled(TechniqueId::Wind))
        {
            const int tier = quality(TechniqueId::Wind);
            const auto& sizes = _minWindPayload[enabled(TechniqueId::Grass)];
            const uint64_t bytes = tier >= 1 && size_t(tier) <= sizes.size() ? sizes[tier - 1] : 0;
            exchange("ProjectedGrid wind", owner, 0, bytes, true);
            const int treeQuality = quality(TechniqueId::Trees);
            const auto lindenResponse = treeQuality >= 0 && size_t(treeQuality) < _lindenResponsePayloads.size()
                ? _lindenResponsePayloads[treeQuality] : 0;
            if (!bytes && !lindenResponse) unknown("active ProjectedGrid wind fields at candidate quality");
            if (lindenResponse)
            {
                traffic.PayloadBytes["LindenResponse"] = lindenResponse;
                optionalFlow(owner, -1, lindenResponse);
                unknown("Linden fragment publication cadence");
            }
        }
        else if ((role == SkyView || role == Aerial) && enabled(TechniqueId::Atmosphere))
        {
            const auto lut = role == Aerial ? 1 : 0;
            const int tier = quality(TechniqueId::Atmosphere);
            if (!_atmospherePayloads || tier < 1 || size_t(tier) > _atmospherePayloads->size())
            {
                unknown(role == Aerial ? "active AerialPerspective LUT shape" : "active SkyView LUT shape");
                continue;
            }
            const uint64_t bytes = (*_atmospherePayloads)[tier - 1][lut];
            traffic.SetupBytes += bytes;
            if (_transferSceneFrames)
                traffic.ObservedPublicationHz[_placements[role].Owner] = fps * _atmosphereUpdateFrames[lut] / _transferSceneFrames;
            traffic.PayloadBytes[_placements[role].Owner] = bytes;
            optionalFlow(owner, -1, bytes);
            unknown(role == Aerial ? "AerialPerspective camera update cadence" : "SkyView key change or latest publication cadence");
        }
        else if (role == Wboit)
        {
            if (!depth) unknown("WBOIT internal size");
            const auto& counts = _wboitTransferFrames[enabled(TechniqueId::Particles)];
            const auto& invariant = _wboitInvariantFrames[enabled(TechniqueId::Particles)];
            const auto& possible = _wboitPossible[enabled(TechniqueId::Particles)];
            const bool depthRequired = _transferSceneFrames && invariant[0] == _transferSceneFrames;
            const bool layerRequired = _transferSceneFrames && invariant[1] == _transferSceneFrames;
            if (_transferSceneFrames)
            {
                traffic.ObservedPublicationHz["WBOIT depth"] = fps * counts[0] / _transferSceneFrames;
                traffic.ObservedPublicationHz["WBOIT layer"] = fps * counts[1] / _transferSceneFrames;
            }
            exchange("WBOIT Exact", owner, depthRequired ? depth : 0, layerRequired ? hdr : 0, true,
                JointPacket::WboitDepth, JointPacket::WboitLayer);
            if (!depthRequired && (!_transferSceneFrames || possible[0])) optionalFlow(-1, owner, depth);
            if (!layerRequired && (!_transferSceneFrames || possible[1])) optionalFlow(owner, -1, hdr);
            if (!_transferSceneFrames || possible[0] || possible[1]) unknown("WBOIT mesh visibility and scene inputs at candidate settings");
        }
        else if (role == Post)
        {
            const bool temporal = config.Provider != int(GDX12UpscalerProvider::Native) &&
                config.Provider != int(GDX12UpscalerProvider::NIS);
            const bool motion = temporal || enabled(TechniqueId::MotionBlur);
            const bool needsDepth = motion || (enabled(TechniqueId::DepthOfField) && render.first >= 16 && render.second >= 16);
            const auto input = hdr + (needsDepth ? depth : 0) + (motion ? tex(DXGI_FORMAT_R16G16_FLOAT, render) : 0);
            if (!depth) unknown("Post internal size");
            if (motion && enabled(TechniqueId::Particles)) unknown("Post feature motion availability");
            if (!present) unknown("Post presentation path");
            const auto output = present && *present == -1 ? tex(OffscreenFormat, _output) : 0;
            exchange("Post Exact", owner, input, output, true);
        }
        else if (role == HUD && enabled(TechniqueId::Hud))
        {
            if (!present) unknown("HUD consumer adapter");
            else if (owner != *present)
            {
                const uint64_t bytes = tex(OffscreenFormat, _output);
                add(owner, *present, bytes, fps, bytes);
                traffic.Exact.push_back({"HUD Exact", {{{owner, *present}, bytes}}});
            }
        }
        else if (role == Atrium || role == Terrace)
        {
            const auto canvas = Engine::UI::GetCanvasProfile(BistroUICanvases::Posters[role - Atrium].Size,
                Engine::UI::CanvasQuality(quality(TechniqueId::Canvas))).RasterSize;
            exchange(_placements[role].Owner, owner, 0, tex(OffscreenFormat, {canvas.Width, canvas.Height}), mode(role) == 1);
        }
        else if (role == Picture && enabled(TechniqueId::CloudPicture))
        {
            const auto picture = quality(TechniqueId::CloudPicture);
            Size size = _customCloudPicture;
            if (picture >= 0 && size_t(picture) < CloudPictureSizes.size()) size = CloudPictureSizes[picture];
            if (mode(role) == int(CloudPictureMode::Independent))
                unknown("independent cloud picture publication frequency");
            else
                exchange("cloud picture", owner, 0, tex(DXGI_FORMAT_R8G8B8A8_UNORM, size), mode(role) == 1);
        }
        else if (role == Clouds && enabled(TechniqueId::VolumetricClouds))
        {
            const int level = quality(TechniqueId::VolumetricClouds);
            if (!depth || level < 1 || level > 4) unknown("volumetric clouds shape");
            else exchange("volumetric clouds", owner, 0, payload(SceneEnvironment::CloudTransferShape(
                render.first, render.second, level)), true);
        }
        else if (role == Particles && enabled(TechniqueId::Particles))
        {
            if (!_particleTransferPopulation || ParticlePopulation(config.Levels[size_t(TechniqueId::Particles)]) != _particleTransferPopulation)
            {
                unknown("particle transfer at the requested quality has not been observed");
                continue;
            }
            const bool remoteWboit = config.Owners[Wboit] >= 0;
            const bool mayOwn = remoteWboit && (!_transferSceneFrames || _wboitMayOwnParticles);
            const bool alwaysOwn = remoteWboit && _transferSceneFrames && _wboitAlwaysOwnsParticles;
            const int tier = quality(TechniqueId::Particles);
            constexpr std::array groups{"Frame", "Interaction", "DepthCamera"};
            const auto incoming = [&](const ParticleTransfer& observed) {
                return std::array<uint64_t, groups.size()>{0, observed.Interaction,
                    observed.DepthCamera && depth ? depth + sizeof(GDX12CameraConstants) : 0};
            };
            const auto& least = _minParticleTransfer[mayOwn];
            const auto& most = _minParticleTransfer[alwaysOwn];
            const auto input = incoming(least), possibleInput = incoming(most);
            const auto snapshot = [&](const ParticleTransfer& observed, size_t group) {
                const auto& sizes = observed.Snapshots[group];
                return tier >= 1 && size_t(tier) <= sizes.size() ? sizes[tier - 1] : uint64_t{0};
            };
            const auto sync = mode(role);
            bool available = false;
            for (size_t group = 0; group < groups.size(); ++group)
            {
                const auto output = snapshot(least, group);
                const auto extraInput = (std::max)(possibleInput[group], input[group]) - input[group];
                const auto extraOutput = (std::max)(snapshot(most, group), output) - output;
                available |= input[group] || output || extraInput || extraOutput;
                const auto name = std::string("particles ") + groups[group];
                if (sync != 2)
                {
                    exchange(name, owner, input[group], sync <= 1 ? output : 0, sync != 3);
                    optionalFlow(-1, owner, extraInput);
                    optionalFlow(owner, -1, extraOutput + (sync == 3 ? output : 0));
                }
                else
                {
                    const auto prefix = std::string("IndependentParticles.") + groups[group];
                    if (input[group]) traffic.PayloadBytes[prefix + ".Inputs"] = input[group];
                    if (extraInput) traffic.PayloadBytes[prefix + ".PossibleInputs"] = input[group] + extraInput;
                    if (output) traffic.PayloadBytes[prefix + ".Snapshot"] = output;
                    if (extraOutput) traffic.PayloadBytes[prefix + ".PossibleSnapshot"] = output + extraOutput;
                }
            }
            if (mayOwn != alwaysOwn) unknown("effective WBOIT owner for particle transfer groups");
            if (sync >= 2 || !available || (most.DepthCamera && !depth))
                unknown("particle input availability or snapshot publication cadence");
        }
        else if (role == SunShadow && enabled(TechniqueId::SunShadows))
        {
            const auto resolution = quality(TechniqueId::SunShadows);
            if (resolution > 0 && _maxRemoteSunCascades)
            {
                const auto slice = ShadowDepthTransfer::SlicePayloadBytes(resolution);
                const auto observedResolution = _transferSceneSource ? _transferSceneSource->SunResolution : 0;
                const auto required = mode(role) == 1 && observedResolution == resolution
                    ? _minDirtySunCascades.value_or(0) : 0;
                exchange("Sun shadow Exact", owner, 0, slice * required, true);
                optionalFlow(owner, -1, slice * (_maxRemoteSunCascades - required));
            }
            if (!_minDirtySunCascades || _maxRemoteSunCascades)
                unknown("sun shadow dirty cascade frequency and caster input updates");
        }
        else if (role >= _firstLocalShadow && enabled(TechniqueId::LocalShadows))
            traffic.Unknown.insert(_placements[role].Owner + " dirty shadow regions and caster input updates");
    }
    const auto probeCount = size_t(config.Levels[ProbeQuality]);
    const auto firstProbe = config.Owners.begin() + FirstProbe;
    traffic.RemoteProbes = unsigned(std::count_if(firstProbe, firstProbe + probeCount, [](int owner) { return owner >= 0; }));
    using namespace GDX12ReflectionSchedule;
    const auto frequency = CanonicalFrequency(config.ProbeFrequency, probeCount);
    const auto face = traffic.RemoteProbes ? ProbeTransfer::FacePayloadBytes(BistroReflections::Side(unsigned(probeCount))) : 0;
    traffic.SetupBytes += 6 * face * traffic.RemoteProbes;
    if (traffic.RemoteProbes && frequency == Frequency::Off)
    {
        for (auto probe = firstProbe; probe != firstProbe + probeCount; ++probe)
            if (*probe >= 0)
            {
                const TransferPath path{*probe, -1};
                traffic.ReflectionForecastMBps[path] = 0;
                traffic.AdditionalPossibleMBps.try_emplace(path);
            }
    }
    else if (traffic.RemoteProbes)
    {
        const int policy = ActiveDeliveryMode(config.ProbeDelivery, frequency, false);
        SceneBudget schedule;
        std::vector<uint64_t> ids(probeCount);
        std::iota(ids.begin(), ids.end(), uint64_t(1));
        std::array<std::array<size_t, 6>, Epic> due{};
        std::array<unsigned, Epic> pending{}, demand{};
        std::map<int, unsigned> delivered, peak, publicationPeak;
        size_t cursor = 0;
        const auto period = 42 * probeCount * probeCount;
        for (size_t frame = 1; frame <= 2 * period; ++frame)
        {
            const auto masks = schedule.Select(ids, frequency);
            struct Capture { size_t Stamp, Probe; unsigned Mask; };
            std::vector<Capture> captures;
            size_t captureBudget = 0;
            unsigned remoteFaces = 0, remoteProbes = 0;
            for (size_t i = 0; i < probeCount; ++i)
            {
                captureBudget += masks[i] != 0;
                if (config.Owners[FirstProbe + i] >= 0 && frame > period)
                {
                    const auto count = FaceCount(masks[i]);
                    demand[i] += count;
                    remoteFaces += count;
                    remoteProbes += count != 0;
                }
                for (unsigned bit = 0; bit < 6; ++bit)
                    if ((masks[i] & (1u << bit)) && !due[i][bit]) due[i][bit] = frame;
                if (pending[i]) continue;
                for (unsigned bit = 0; bit < 6; ++bit)
                    if (due[i][bit])
                    {
                        const bool low = frequency == Frequency::Low;
                        captures.push_back({due[i][bit], i, low ? 1u << bit : 63u});
                        if (!low) break;
                    }
            }
            if (remoteFaces)
            {
                // A capture can first be copied in the following frame, before considering any actual GPU delay.
                const auto frames = policy == 2 ? remoteFaces : policy == 1 ? remoteProbes : 1u;
                traffic.ProbeScheduleMinimumFrames = (std::max)(traffic.ProbeScheduleMinimumFrames, frames);
            }
            std::map<int, unsigned> packetFaces;
            for (size_t offset = 0; offset < probeCount; ++offset)
            {
                const auto i = (cursor + offset) % probeCount;
                if (!pending[i]) continue;
                const auto mask = DeliveryMask(pending[i], policy);
                const auto owner = config.Owners[FirstProbe + i];
                const auto faces = FaceCount(mask);
                packetFaces[owner] += faces;
                if (frame > period) publicationPeak[owner] = (std::max)(publicationPeak[owner], faces);
                pending[i] &= ~mask;
                if (policy)
                {
                    cursor = pending[i] ? i : (i + 1) % probeCount;
                    break;
                }
            }
            if (frame > period)
                for (const auto& [owner, n] : packetFaces)
                {
                    delivered[owner] += n;
                    peak[owner] = (std::max)(peak[owner], n);
                }
            // Capture admission happens before imports. Captured generations become available next frame.
            std::stable_sort(captures.begin(), captures.end(), [](const auto& a, const auto& b) { return a.Stamp < b.Stamp; });
            for (size_t i = 0; i < (std::min)(captureBudget, captures.size()); ++i)
            {
                const auto [stamp, probe, capture] = captures[i];
                for (unsigned bit = 0; bit < 6; ++bit)
                    if (capture & (1u << bit)) due[probe][bit] = 0;
                if (config.Owners[FirstProbe + probe] >= 0) pending[probe] = capture;
            }
        }
        const unsigned facesPerCapture = frequency == Frequency::Low ? 1 : 6;
        // Each remote version occupies one capture frame plus its publication frames.
        const double perProbeCeiling = double(facesPerCapture) / (policy == 2 ? 1 + facesPerCapture : 2);
        for (size_t i = 0; i < probeCount; ++i)
        {
            const auto owner = config.Owners[FirstProbe + i];
            if (owner < 0) continue;
            const double duePerFrame = double(demand[i]) / period;
            traffic.ProbeFacesDuePerFrame += duePerFrame;
            traffic.ProbeScheduleCeilingPerFrame += perProbeCeiling;
            traffic.ProbeScheduleDeficit |= duePerFrame > perProbeCeiling + 1e-9;
        }
        if (policy)
            traffic.ProbeScheduleCeilingPerFrame = (std::min)(traffic.ProbeScheduleCeilingPerFrame, policy == 2 ? 1. : 6.);
        traffic.ProbeScheduleDeficit |= traffic.ProbeFacesDuePerFrame > traffic.ProbeScheduleCeilingPerFrame + 1e-9;
        for (const auto& [owner, total] : delivered)
        {
            const auto hz = fps * total / period;
            traffic.ReflectionForecastMBps[{owner, -1}] = face * hz / BytesPerMB;
            add(owner, -1, face, hz, face * publicationPeak[owner]);
            traffic.ProbeFacesPublishedPerSecond += hz;
            traffic.ProbeFacesPerPublication = (std::max)(traffic.ProbeFacesPerPublication, peak[owner]);
            traffic.PayloadBytes["Reflection." + GpuName(owner, _adapters)] = face * publicationPeak[owner];
            traffic.Exact.push_back({"reflection freshness transport " + GpuName(owner, _adapters),
                {{{owner, -1}, face * publicationPeak[owner]}}, ProbeFreshness::ToleranceMs[_profile], true});
        }
        std::map<int, unsigned> probesPerOwner;
        for (size_t i = 0; i < probeCount; ++i)
            if (const auto owner = config.Owners[FirstProbe + i]; owner >= 0) ++probesPerOwner[owner];
        for (const auto& [owner, count] : probesPerOwner)
        {
            const double globalCeiling = fps * (policy == 2 ? 1u : policy == 1 ? facesPerCapture : facesPerCapture * count);
            const auto path = TransferPath{owner, -1};
            const auto maximum = face * (std::min)(globalCeiling, count * perProbeCeiling * fps) / BytesPerMB;
            traffic.AdditionalPossibleMBps[path] += (std::max)(0., maximum - traffic.ReflectionForecastMBps[path]);
        }
        unknown("reflection capture readiness and input updates");
    }
    const auto find = [&](std::string_view name) {
        return std::find_if(traffic.Exact.begin(), traffic.Exact.end(), [&](const auto& chain) { return chain.Name == name; });
    };
    const auto wboit = find("WBOIT Exact"), post = find("Post Exact");
    if (wboit != traffic.Exact.end() && post != traffic.Exact.end())
    {
        auto packets = wboit->Packets;
        packets.insert(packets.end(), post->Packets.begin(), post->Packets.end());
        traffic.Exact.push_back({"WBOIT then Post Exact", std::move(packets), {}});
    }
    return traffic;
}

double SearchStrategy::TransferCost(const Config& config) const
{
    if (!_transferSubmissions) return 0.;
    const int post = config.Owners[Post];
    const auto mode = _imageModes.find({post, config.Provider, config.Preset});
    const auto render = mode == _imageModes.end() ? _output : mode->second;
    const auto traffic = DescribeTraffic(config, render, post);
    double cost = 0.;
    for (const auto& [path, flow] : traffic.Flows)
    {
        const auto calibrated = _transferPaths.find(path);
        if (calibrated == _transferPaths.end() || calibrated->second.empty()) continue;
        const auto& samples = calibrated->second;
        const auto packet = SampleFor(samples, flow.PacketBytes);
        const auto& sample = packet != samples.end() ? *packet : samples.back();
        if (sample.MBps > 0) cost += 1000. * flow.MBps / (sample.MBps * TargetFps[Performance]);
    }
    return cost;
}

void SearchStrategy::EstimateTransfers(Trial& trial)
{
    if (_transferAsyncQueues) EstimateTransfers(trial, _transferAsyncQueues->GetBool());
}

void SearchStrategy::EstimateTransfers(Trial& trial, bool asyncQueues)
{
    if (!_transferAnchor || !_transferJournal) return;
    trial.HasTransferEstimate = true;
    auto& journal = *_transferJournal;
    const auto report = [&](std::string_view name, std::string value) {
        journal.TrialField(trial.Id, "TransferBudget." + std::string(name), value);
    };
    report("Outcome", "probe not reached");
    journal.TrialField(trial.Id, "Source", trial.Source);
    journal.TrialField(trial.Id, "RequestedImageMode", ImageModeName(trial.Settings.Mode()));
    const auto fps = TargetFps[_profile];
    std::set<int> destinations;
    for (size_t role = 0; role < trial.Settings.Owners.size(); ++role)
    {
        const auto owner = trial.Settings.Owners[role];
        if (owner >= 0 && owner != _transferAnchor->Settings.Owners[role]) destinations.insert(owner);
    }
    std::string added;
    for (const int owner : destinations)
    {
        if (!added.empty()) added += ", ";
        added += GpuName(owner, _adapters);
    }
    report("AddedGpu", added.empty() ? "no new destination" : std::move(added));
    report("Profile", ProfileName[_profile]);
    report("TargetFps", RunJournal::Number(fps));
    report("AnchorTrial", std::to_string(_transferAnchor->Id));
    const auto layout = [&](const Config& config) {
        std::ostringstream result;
        for (size_t i = 0; i < config.Owners.size(); ++i)
        {
            if (config.Owners[i] < 0) continue;
            if (result.tellp() > 0) result << ", ";
            result << _placements[i].Owner << " " << GpuName(config.Owners[i], _adapters);
            if (config.Sync[i] >= 0) result << " sync " << config.Sync[i];
        }
        return result.tellp() > 0 ? result.str() : std::string("GPU0");
    };
    report("MainGraphQueueMode", asyncQueues ? "async" : "single DIRECT");
    report("AnchorLayout", layout(_transferAnchor->Settings));
    report("CandidateLayout", layout(trial.Settings));
    if (!_transferSubmissions)
    {
        report("Decision", "estimate unavailable: no measured transfer paths");
        return;
    }
    const auto& config = trial.Settings;
    Size render = _output;
    if (config.Upscaled())
    {
        const auto found = _transferRenderSizes.find({config.Owners[Post], config.Provider, config.Preset});
        render = trial.ExpectedRender;
        if (!render.first && found != _transferRenderSizes.end()) render = found->second.value_or(Size{});
    }
    const auto display = [&](const Config& layout) -> std::optional<int> {
        const int post = layout.Owners[Post];
        if (post < 0) return -1;
        if (const auto found = _presentLayouts.find({layout, render}); found != _presentLayouts.end()) return found->second;
        const auto found = _presentModes.find({PostMode{post, layout.Provider, layout.Preset}, render});
        return found == _presentModes.end() ? std::nullopt : found->second;
    };
    auto baseline = _transferAnchor->Settings;
    baseline.Provider = config.Provider;
    baseline.Preset = config.Preset;
    if (_stagePeer != _adapters.front())
    {
        baseline.Levels = config.Levels;
        baseline.ProbeFrequency = config.ProbeFrequency;
        baseline.ProbeCapture = config.ProbeCapture;
        baseline.ProbeDelivery = config.ProbeDelivery;
        baseline = Canonical(std::move(baseline));
    }
    const auto anchorPresent = baseline.Owners[Post] == _transferAnchor->Settings.Owners[Post] &&
        baseline.Provider == _transferAnchor->Settings.Provider && baseline.Preset == _transferAnchor->Settings.Preset &&
        render == _transferAnchor->Render ? std::optional{_transferAnchor->PresentOwner} : display(baseline);
    const auto base = DescribeTraffic(baseline, render, anchorPresent);
    const auto present = trial.ExpectedPresentOwner ? trial.ExpectedPresentOwner : display(config);
    auto candidate = DescribeTraffic(config, render, present);
    report("EstimatedInternalSize", render.first ? std::to_string(render.first) + "x" + std::to_string(render.second) : "unknown");
    report("OutputSize", std::to_string(_output.first) + "x" + std::to_string(_output.second));
    report("KnownSetupMB", RunJournal::Number(candidate.SetupBytes / BytesPerMB));
    if (present)
        report("PresentationOwner", GpuName(*present, _adapters));
    const double reflectionMinimumMsAtTarget = candidate.ProbeScheduleMinimumFrames * 1000. / fps;
    const bool reflectionLateAtTarget = reflectionMinimumMsAtTarget > ProbeFreshness::ToleranceMs[_profile] + 1e-9;
    if (candidate.RemoteProbes)
    {
        report("ReflectionCaptureDueFacesPerFrame", RunJournal::Number(candidate.ProbeFacesDuePerFrame));
        report("ReflectionCaptureDueFacesPerSecond", RunJournal::Number(candidate.ProbeFacesDuePerFrame * fps));
        report("ReflectionEstimatedDeliveryFacesPerSecond", RunJournal::Number(candidate.ProbeFacesPublishedPerSecond));
        report("ReflectionEstimatedFreshnessShortfallFacesPerSecond",
            RunJournal::Number((std::max)(0., candidate.ProbeFacesDuePerFrame * fps - candidate.ProbeFacesPublishedPerSecond)));
        report("ReflectionScheduleDeliveryCeilingFacesPerFrame", RunJournal::Number(candidate.ProbeScheduleCeilingPerFrame));
        report("ReflectionScheduleFacesPerFrameDeficit", candidate.ProbeScheduleDeficit ? "yes" : "no");
        report("ReflectionScheduleMinimumCompletionFrames", std::to_string(candidate.ProbeScheduleMinimumFrames));
        report("ReflectionScheduleMinimumCompletionMsAtTargetFps", RunJournal::Number(reflectionMinimumMsAtTarget));
        report("ReflectionScheduleForecastLateAtTargetFps", reflectionLateAtTarget ? "yes" : "no");
        report("ReflectionPeakFacesPerPathPublication", std::to_string(candidate.ProbeFacesPerPublication));
        report("ReflectionDeliveryMode", std::to_string(config.ProbeDelivery));
        report("ReflectionFreshnessMs", RunJournal::Number(ProbeFreshness::ToleranceMs[_profile]));
    }
    candidate.Unknown.insert(base.Unknown.begin(), base.Unknown.end());
    std::optional<TransferLimit> limit, advisoryLimit;
    const auto check = [&](std::string path, double capacity, double occupied, double demand, bool confirmed = true) {
        const double addition = demand - occupied;
        if (addition <= 0) return;
        TransferLimit lane{std::move(path), capacity, occupied, addition};
        auto& result = confirmed ? limit : advisoryLimit;
        if (!result || std::pair{lane.Excess(), lane.Addition - lane.Remaining()} >
                       std::pair{result->Excess(), result->Addition - result->Remaining()}) result = std::move(lane);
    };
    const auto flow = [](const TransferTraffic& traffic, TransferPath path) -> const TransferTraffic::Flow& {
        static const TransferTraffic::Flow empty;
        const auto it = traffic.Flows.find(path);
        return it == traffic.Flows.end() ? empty : it->second;
    };
    const auto nativeRate = [](const TransferTraffic::Flow& flow, JointPacket packet) {
        const auto it = flow.Native.find(packet);
        return it == flow.Native.end() ? 0. : it->second.MBps;
    };
    const bool retainsTraffic = std::all_of(base.Flows.begin(), base.Flows.end(), [&](const auto& entry) {
        return flow(candidate, entry.first).MBps >= entry.second.MBps;
    });
    const bool sameQueueMode = asyncQueues == _calibratedAsyncQueues;
    const auto nativeSample = [&](TransferPath path, JointPacket packet, uint64_t bytes) -> const TransferSample* {
        if (!sameQueueMode || render != _output) return nullptr;
        const auto measured = _nativeTransferPaths.find({path, packet});
        return measured != _nativeTransferPaths.end() && measured->second.Bytes == bytes ? &measured->second : nullptr;
    };
    for (const auto& [path, optional] : candidate.AdditionalPossibleMBps)
        report(PathName(path, _adapters) + ".EstimatedMaximumMBps", RunJournal::Number(flow(candidate, path).MBps + optional));
    for (const auto& [name, hz] : candidate.ObservedPublicationHz)
        report(name + ".EstimatedRequestsPerSecond", RunJournal::Number(hz));
    if (!candidate.ObservedPublicationHz.empty() && _transferSceneSource)
    {
        const auto& observed = *_transferSceneSource;
        report("PublicationObservationSource", "full route trial " + std::to_string(observed.TrialId) +
            ", provider " + std::to_string(observed.Provider) +
            ", preset " + std::to_string(observed.Preset) + ", internal " + std::to_string(observed.Render.first) +
            "x" + std::to_string(observed.Render.second) + "; cadence is a forecast for changed settings");
    }
    for (const auto& [name, bytes] : candidate.PayloadBytes)
        report(name + ".BytesPerPublication", std::to_string(bytes));
    for (const auto& [path, mbps] : candidate.ReflectionForecastMBps)
    {
        const auto name = PathName(path, _adapters);
        report(name + ".ReflectionForecastMBps", RunJournal::Number(mbps));
        report(name + ".EstimatedWithReflectionForecastMBps", RunJournal::Number(flow(candidate, path).MBps));
    }
    const auto classes = PacketClasses(_output);
    const auto measuredCapacity = [&](const auto& samples, uint64_t bytes, const std::string& name) -> std::optional<double> {
        const auto packetClass = std::lower_bound(classes.begin(), classes.end(), bytes);
        if (packetClass != classes.end())
        {
            const auto sample = SampleFor(samples, *packetClass);
            if (sample != samples.end() && sample->Bytes == *packetClass)
            {
                report(name + ".CapacitySampleBytes", std::to_string(sample->Bytes));
                return sample->MBps;
            }
        }
        candidate.Unknown.insert("appropriate calibration packet class for " + name + " (" +
            std::to_string(bytes) + " bytes)");
        return {};
    };
    for (const auto& [path, demand] : base.Flows)
        candidate.Flows.try_emplace(path);
    for (const auto& [path, demand] : candidate.Flows)
    {
        const auto name = PathName(path, _adapters);
        const auto occupied = flow(base, path).MBps;
        report(name + ".EstimatedMBps", RunJournal::Number(demand.MBps));
        report(name + ".EstimatedDeltaMBps", RunJournal::Number(demand.MBps - occupied));
        if (!demand.MBps) continue;
        bool entirePathMatched = false;
        for (const auto& [packet, stream] : demand.Native)
        {
            const auto sample = nativeSample(path, packet, stream.PacketBytes);
            if (!sample) continue;
            const auto& anchored = flow(base, path);
            const double nativeOccupied = nativeRate(anchored, packet);
            const auto nativePath = name + " / " + std::to_string(sample->Bytes) + " byte native packet";
            report(nativePath + ".CapacityMBps", RunJournal::Number(sample->MBps));
            report(nativePath + ".EstimatedAvailableMBps", RunJournal::Number((std::max)(0., sample->MBps - nativeOccupied)));
            check(nativePath, sample->MBps, nativeOccupied, stream.MBps);
            entirePathMatched |= demand.MBps == stream.MBps && occupied == nativeOccupied;
        }
        if (entirePathMatched) continue;
        candidate.Unknown.insert("native directional capacity for " + name);
        const auto measured = _transferPaths.find(path);
        if (measured == _transferPaths.end()) continue;
        if (const auto capacity = measuredCapacity(measured->second, demand.PacketBytes, name))
        {
            report(name + ".EstimatedAvailableMBps", RunJournal::Number((std::max)(0., *capacity - occupied)));
            report(name + ".CapacityModel", "advisory COPY/COPY size class, native packet or queues unconfirmed");
            check(name, *capacity, occupied, demand.MBps, false);
        }
    }
    const auto checkJoint = [&](TransferPath a, TransferPath b)
    {
        const auto& x = flow(candidate, a);
        const auto& y = flow(candidate, b);
        if (!x.MBps || !y.MBps) return;
        const auto name = PathName(a, _adapters) + " + " + PathName(b, _adapters);
        if (!asyncQueues || !sameQueueMode)
        {
            report(name + ".CapacityModel", "uncovered joint capacity for the effective main graph queues");
            candidate.Unknown.insert("joint queue configuration for " + name);
            return;
        }
        bool entireMixMatched = false;
        for (const auto& [firstPacket, firstStream] : x.Native)
            for (const auto& [secondPacket, secondStream] : y.Native)
            {
                const auto measured = _jointTransfers.find({a, b, firstPacket, secondPacket});
                const bool sameCadence = std::abs(firstStream.MBps / firstStream.PacketBytes -
                    secondStream.MBps / secondStream.PacketBytes) <= 1e-9 * fps / BytesPerMB;
                if (measured == _jointTransfers.end() || render != _output || !sameCadence ||
                    measured->second.Bytes != std::array{firstStream.PacketBytes, secondStream.PacketBytes})
                    continue;
                const auto& baseFirst = flow(base, a);
                const auto& baseSecond = flow(base, b);
                const auto occupiedFirst = nativeRate(baseFirst, firstPacket);
                const auto occupiedSecond = nativeRate(baseSecond, secondPacket);
                const double occupied = occupiedFirst + occupiedSecond;
                const double demand = firstStream.MBps + secondStream.MBps;
                const double capacity = measured->second.MBps;
                const auto streams = name + " / " + std::to_string(firstStream.PacketBytes) + "+" +
                    std::to_string(secondStream.PacketBytes) + " byte native packets";
                const TransferLimit joint{streams, capacity, occupied, demand - occupied};
                report(streams + ".CapacityModel", "two-stream native AO/WBOIT sample at one publication per flow per round");
                report(streams + ".JointCalibrationMBps", RunJournal::Number(capacity));
                report(streams + ".EstimatedJointAnchorMBps", RunJournal::Number(occupied));
                report(streams + ".EstimatedJointAdditionMBps", RunJournal::Number(joint.Addition));
                report(streams + ".EstimatedJointAvailableMBps", RunJournal::Number(joint.Remaining()));
                report(streams + ".EstimatedJointExcessMBps", RunJournal::Number(joint.Excess()));
                check(streams, capacity, occupied, demand);
                const bool complete = x.MBps == firstStream.MBps && y.MBps == secondStream.MBps;
                entireMixMatched |= complete;
                const auto* isolatedFirst = nativeSample(a, firstPacket, firstStream.PacketBytes);
                const auto* isolatedSecond = nativeSample(b, secondPacket, secondStream.PacketBytes);
                // Compare equal work to the slower isolated stream. Small timing differences leave the path unproven.
                const bool contention = capacity > 0 && isolatedFirst && isolatedSecond &&
                    isolatedFirst->MBps > 0 && isolatedSecond->MBps > 0 &&
                    (double(firstStream.PacketBytes) + secondStream.PacketBytes) / capacity > 1.05 * (std::max)(
                        double(firstStream.PacketBytes) / isolatedFirst->MBps,
                        double(secondStream.PacketBytes) / isolatedSecond->MBps);
                if (complete && retainsTraffic && baseline == _transferAnchor->Settings && render == _transferAnchor->Render &&
                    anchorPresent == _transferAnchor->PresentOwner &&
                    baseFirst.MBps == occupiedFirst && baseSecond.MBps == occupiedSecond &&
                    firstStream.MBps >= occupiedFirst && secondStream.MBps >= occupiedSecond &&
                    demand > occupied && contention &&
                    occupied * (std::min)(fps, _transferAnchor->Fps) / fps >= capacity)
                {
                    trial.SharedBandwidthSaturated = true;
                    report("SaturatedSharedPath", streams);
                }
            }
        if (!entireMixMatched)
        {
            report(name + ".CapacityModel", "joint calibration does not cover the whole publication mix");
            candidate.Unknown.insert("complete joint calibration for " + name);
        }
    };
    std::vector<int> activePeers;
    size_t activeLegs = 0;
    for (const int peer : _adapters)
    {
        const auto count = int(flow(candidate, {-1, peer}).MBps > 0) + int(flow(candidate, {peer, -1}).MBps > 0);
        if (!count) continue;
        activePeers.push_back(peer);
        activeLegs += count;
    }
    if (activePeers.size() > 1 && activeLegs > 2)
        candidate.Unknown.insert("aggregate contention across more than two simultaneous legs");
    for (size_t i = 0; i < activePeers.size(); ++i)
        for (size_t j = i + 1; j < activePeers.size(); ++j)
            for (auto a : {TransferPath{-1, activePeers[i]}, TransferPath{activePeers[i], -1}})
                for (auto b : {TransferPath{-1, activePeers[j]}, TransferPath{activePeers[j], -1}})
                    checkJoint(a, b);
    const bool overBandwidth = limit && limit->Excess() > 0;
    if (const auto& reportedLimit = limit ? limit : advisoryLimit)
    {
        report("LimitingPath", reportedLimit->Path);
        report("LimitingPathEvidence", limit ? "matched transport" : "advisory COPY/COPY size class");
        const auto amounts = [&](std::string name, double mbps) {
            report(name + "MBps", RunJournal::Number(mbps));
            report(name + "MBPerTargetFrame", RunJournal::Number(mbps / fps));
        };
        amounts("EstimatedCapacity", reportedLimit->Capacity);
        amounts("EstimatedAnchor", reportedLimit->Occupied);
        amounts("EstimatedAvailable", reportedLimit->Remaining());
        amounts("EstimatedAddition", reportedLimit->Addition);
        amounts("EstimatedExcess", reportedLimit->Excess());
    }
    else if (candidate.Unknown.empty())
        report("EstimatedAdditionMBps", "0");

    struct Delivery { double Estimate, MeasuredFloor; };
    const auto delivery = [&](TransferPath path, uint64_t bytes, JointPacket packet) -> std::optional<Delivery> {
        if (const auto sample = nativeSample(path, packet, bytes)) return Delivery{sample->DeliveryMs, sample->DeliveryMs};
        const auto found = _transferPaths.find(path);
        if (found == _transferPaths.end()) return {};
        const auto& samples = found->second;
        const auto packetClass = std::lower_bound(classes.begin(), classes.end(), bytes);
        if (packetClass == classes.end()) return {};
        const auto classSample = SampleFor(samples, *packetClass);
        if (classSample == samples.end() || classSample->Bytes != *packetClass) return {};
        const auto sample = SampleFor(samples, bytes);
        if (sample == samples.end()) return {};
        if (bytes == sample->Bytes) return Delivery{sample->DeliveryMs, 0.};
        if (sample == samples.begin()) return Delivery{sample->DeliveryMs * bytes / sample->Bytes, 0.};
        const auto& lower = *std::prev(sample);
        const double weight = double(bytes - lower.Bytes) / (sample->Bytes - lower.Bytes);
        return Delivery{lower.DeliveryMs + weight * (sample->DeliveryMs - lower.DeliveryMs), 0.};
    };
    bool overExact = false;
    for (const auto& chain : candidate.Exact)
    {
        if (std::any_of(base.Exact.begin(), base.Exact.end(), [&](const auto& previous) {
            return previous.Name == chain.Name && previous.Packets == chain.Packets && previous.DeadlineMs == chain.DeadlineMs;
        })) continue;
        double ms = 0, floor = 0;
        bool complete = true;
        uint64_t bytes = 0;
        for (const auto& [path, payload, packet] : chain.Packets)
        {
            bytes += payload;
            if (const auto cost = delivery(path, payload, packet))
            {
                ms += cost->Estimate;
                floor += cost->MeasuredFloor;
            }
            else
            {
                complete = false;
                candidate.Unknown.insert("delivery " + PathName(path, _adapters));
            }
        }
        const auto prefix = chain.Name + ".";
        report(prefix + "DeliveryModel", chain.Reflection
            ? "advisory: COPY/COPY packed texture sample; reflection exports and imports mipped faces on DIRECT"
            : "matching native packet where measured; generic COPY/COPY delivery is advisory");
        report(prefix + "PayloadMB", RunJournal::Number(bytes / BytesPerMB));
        if (ms > 0) report(prefix + (complete ? "EstimatedDeliveryMs" : "EstimatedKnownDeliveryMs"), RunJournal::Number(ms));
        report(prefix + "AvailableMs", chain.DeadlineMs ? RunJournal::Number(*chain.DeadlineMs) :
            "unavailable: no measured source-to-first-consumer window for this transport");
        if (chain.DeadlineMs && floor > *chain.DeadlineMs)
        {
            report(prefix + "EstimatedDeadlineOverrunMs", RunJournal::Number(floor - *chain.DeadlineMs));
            overExact = true;
        }
    }
    if (!candidate.Unknown.empty())
    {
        std::ostringstream unknown;
        for (const auto& reason : candidate.Unknown) unknown << (unknown.tellp() > 0 ? "; " : "") << reason;
        report("Unavailable", unknown.str());
    }
    trial.TransferDeferred = overBandwidth || overExact || candidate.ProbeScheduleDeficit || reflectionLateAtTarget;
    std::string decision;
    const auto reason = [&](std::string_view value) {
        if (!decision.empty()) decision += " and ";
        decision += value;
    };
    if (overBandwidth) reason("bandwidth");
    if (overExact) reason("Exact delivery deadline");
    if (candidate.ProbeScheduleDeficit) reason("reflection publication capacity per frame");
    if (reflectionLateAtTarget) reason("reflection freshness forecast at target FPS");
    report("Decision", trial.SharedBandwidthSaturated ? "skipped: matched shared transport at capacity" :
        trial.TransferDeferred ? "deferred: " + decision :
        candidate.Unknown.empty() ? "within estimated budget" : "estimate unavailable or partial; normal order");
}
}
