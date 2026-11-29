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
#include <numeric>
#include <sstream>

namespace BistroPlacement
{
namespace
{
using BistroBenchmarkData::RunJournal;
using BistroRender::Id;
using Clock = std::chrono::steady_clock;
constexpr double BytesPerMB = 1'000'000;
constexpr unsigned MaskSide = 128, MediumSide = 1024;
constexpr uint64_t MaskBytes = uint64_t(MaskSide) * MaskSide * 4;
constexpr uint64_t MediumBytes = uint64_t(MediumSide) * MediumSide * 4;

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

template<class Samples>
auto SampleFor(const Samples& sorted, uint64_t bytes)
{
    return std::lower_bound(sorted.begin(), sorted.end(), bytes,
        [](const auto& s, uint64_t size) { return s.Bytes < size; });
}
}

void Search::CalibrateTransfers(BistroRender::QueueSubmission& submissions, Clock::time_point deadline)
{
    if (_transferSubmissions) return;
    auto& journal = *_transferJournal;
    if (!_remote || _adapters.empty())
    {
        journal.Config("TransferCalibration.Status", "skipped: fewer than two GPUs selected for search");
        return;
    }
    _transferSubmissions = &submissions;
    const auto start = Clock::now();
    const auto device = [](int index) { return index < 0 ? Id(0) : Id(index + 1); };
    std::vector<int> gpu{-1};
    gpu.insert(gpu.end(), _adapters.begin(), _adapters.begin() + (std::min)(size_t(2), _adapters.size()));
    for (size_t i = 0; i < gpu.size(); ++i)
    {
        const auto id = device(gpu[i]);
        const auto luid = submissions.AdapterLuid(id);
        journal.Config("TransferCalibration.GPU" + std::to_string(i), submissions.AdapterLabel(id) +
            " LUID " + std::to_string(luid.HighPart) + ":" + std::to_string(luid.LowPart));
    }
    const std::array shapes{
        CD3DX12_RESOURCE_DESC::Tex2D(DXGI_FORMAT_R32_FLOAT, MaskSide, MaskSide, 1, 1),
        CD3DX12_RESOURCE_DESC::Tex2D(DXGI_FORMAT_R32_FLOAT, MediumSide, MediumSide, 1, 1),
        CD3DX12_RESOURCE_DESC::Tex2D(DXGI_FORMAT_R16G16B16A16_FLOAT, _output.first, _output.second, 1, 1)};
    const auto measure = [&](TransferPath first, std::optional<TransferPath> second)
    {
        const auto label = PathName(first, _adapters) + (second ? " + " + PathName(*second, _adapters) : "");
        const BistroRender::QueueSubmission::TransferPath a{device(first.first), device(first.second)};
        const auto b = second ? std::optional{BistroRender::QueueSubmission::TransferPath{
            device(second->first), device(second->second)}} : std::nullopt;
        for (const auto& shape : shapes)
        {
            const auto prefix = "TransferCalibration." + label + " / " +
                std::to_string(shape.Width) + "x" + std::to_string(shape.Height) + " / ";
            if (Clock::now() >= deadline)
            {
                journal.Config(prefix + "Status", "unavailable: first warmup time budget expired");
                continue;
            }
            const auto unavailable = [&](const std::string& reason) {
                journal.Config(prefix + "Status", "unavailable: " + reason);
                submissions.CheckHealth();
            };
            try
            {
                const auto sample = submissions.MeasureTransfer(shape, a, b, deadline);
                journal.Config(prefix + "PayloadBytes", std::to_string(sample.Bytes));
                journal.Config(prefix + "FirstMBps", RunJournal::Number(sample.MBps[0]));
                if (second)
                {
                    journal.Config(prefix + "SecondMBps", RunJournal::Number(sample.MBps[1]));
                    journal.Config(prefix + "TotalMBps", RunJournal::Number(sample.TotalMBps));
                    _jointTransfers[{first, *second}].push_back({sample.Bytes, 0, sample.TotalMBps});
                }
                else
                {
                    journal.Config(prefix + "DeliveryMs", RunJournal::Number(sample.DeliveryMs));
                    _transferPaths[first].push_back({sample.Bytes, sample.DeliveryMs, sample.MBps[0]});
                }
            }
            catch (const DxException& e) { unavailable(WStringToString(e.ToString())); }
            catch (const std::exception& e) { unavailable(e.what()); }
        }
    };
    for (int from : gpu)
        for (int to : gpu)
            if (from != to) measure({from, to}, {});
    if (gpu.size() == 3)
        for (auto a : {TransferPath{-1, gpu[1]}, TransferPath{gpu[1], -1}})
            for (auto b : {TransferPath{-1, gpu[2]}, TransferPath{gpu[2], -1}})
                measure(a, b);
    for (auto& [path, samples] : _transferPaths)
        std::sort(samples.begin(), samples.end(), [](const auto& a, const auto& b) { return a.Bytes < b.Bytes; });
    for (auto& [paths, samples] : _jointTransfers)
        std::sort(samples.begin(), samples.end(), [](const auto& a, const auto& b) { return a.Bytes < b.Bytes; });
    journal.Config("TransferCalibration.Seconds", RunJournal::Number(std::chrono::duration<double>(Clock::now() - start).count()));
    journal.Config("TransferCalibration.Units", "payload MB = 1,000,000 bytes, source release to completed destination import");
    journal.Config("TransferCalibration.Queues",
        "Directional COPY/COPY. Joint first path COPY/COPY, second DIRECT/DIRECT. Joint capacity models this queue pairing; render queue placement can change overlap.");
    journal.Config("TransferCalibration.Status", _transferPaths.empty() ? "unavailable" : "see paths and samples");
}

void Search::ObserveTransferLayout(const Trial& trial, Size render, int presentOwner)
{
    if (!_transferSubmissions || render.first == 0 || render.second == 0) return;
    const int post = trial.Settings.Owners[Post];
    _presentOwners[post] = presentOwner;
    _transferRenderSizes[{post, trial.Settings.Provider, trial.Settings.Preset}] = render;
}

void Search::ObserveTransferScene(unsigned lights, uint64_t waterPayload,
    const std::array<std::array<bool, 2>, 2>& transparency, const std::array<std::array<uint64_t, 4>, 2>& wind,
    bool windCadenceUnknown, const std::array<bool, 2>& atmosphereUpdates, const std::array<unsigned, 2>& sunCascades)
{
    _minTransferLights = (std::min)(_minTransferLights.value_or(lights), lights);
    _minWaterPayload = (std::min)(_minWaterPayload.value_or(waterPayload), waterPayload);
    if (!_transferSceneFrames) _minWindPayload = wind;
    for (size_t variant = 0; variant < transparency.size(); ++variant)
    {
        for (size_t leg = 0; leg < transparency[variant].size(); ++leg)
            _wboitTransferFrames[variant][leg] += transparency[variant][leg];
        for (size_t tier = 0; tier < wind[variant].size(); ++tier)
            _minWindPayload[variant][tier] = (std::min)(_minWindPayload[variant][tier], wind[variant][tier]);
    }
    _windCadenceUnknown |= windCadenceUnknown;
    for (size_t lut = 0; lut < atmosphereUpdates.size(); ++lut)
        _atmosphereUpdateFrames[lut] += atmosphereUpdates[lut];
    _minDirtySunCascades = (std::min)(_minDirtySunCascades.value_or(sunCascades[0]), sunCascades[0]);
    _maxRemoteSunCascades = (std::max)(_maxRemoteSunCascades, sunCascades[1]);
    ++_transferSceneFrames;
}

void Search::ObserveParticleTransfer(bool ownerDraw, const std::array<uint64_t, 4>& snapshots, uint64_t interaction, bool depth)
{
    auto& observed = _minParticleTransfer[ownerDraw];
    if (!_transferSceneFrames) observed = {snapshots, interaction, depth};
    else
    {
        for (size_t i = 0; i < snapshots.size(); ++i)
            observed.Snapshots[i] = (std::min)(observed.Snapshots[i], snapshots[i]);
        observed.Interaction = (std::min)(observed.Interaction, interaction);
        observed.DepthCamera &= depth;
    }
}

struct Search::TransferTraffic
{
    struct Flow { double MBps = 0; uint64_t PacketBytes = 0; };
    using Packet = std::pair<TransferPath, uint64_t>;
    struct Chain
    {
        std::string Name;
        std::vector<Packet> Packets;
        std::optional<double> DeadlineMs;
    };
    std::map<TransferPath, Flow> Flows;
    std::map<TransferPath, double> AdditionalPossibleMBps;
    std::map<std::string, double> ObservedPublicationHz;
    std::vector<Chain> Exact;
    std::set<std::string> Unknown;
    uint64_t SetupBytes = 0;
    unsigned ProbeFacesPerPublication = 0;
    double ProbeFacesDuePerSecond = 0, ProbeFacesPublishedPerSecond = 0;
};

Search::TransferTraffic Search::DescribeTraffic(const Config& config, Size render, std::optional<int> present) const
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
    const auto add = [&](int from, int to, uint64_t bytes, double hz, uint64_t packetBytes) {
        if (from == to || !bytes || hz <= 0) return;
        auto& flow = traffic.Flows[{from, to}];
        flow.MBps += bytes * hz / BytesPerMB;
        flow.PacketBytes = (std::max)(flow.PacketBytes, packetBytes);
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
    const auto exchange = [&](std::string name, int owner, uint64_t input, uint64_t output, bool exact) {
        add(-1, owner, input, fps, input);
        add(owner, -1, output, fps, output);
        if (exact && (input || output))
        {
            auto& chain = traffic.Exact.emplace_back(TransferTraffic::Chain{std::move(name), {}});
            if (input) chain.Packets.push_back({{-1, owner}, input});
            if (output) chain.Packets.push_back({{owner, -1}, output});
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
            auto grid = render;
            if (ao.Resolution == GDX12AOResolution::Half)
                grid = {(render.first + 1) / 2, (render.second + 1) / 2};
            if (ao.Implementation == 3 && (std::max)(grid.first, grid.second) < 16) grid.first = 16;
            const uint64_t input = tex(DXGI_FORMAT_R32_FLOAT, grid) +
                (ao.Implementation == 1 ? 0 : tex(DXGI_FORMAT_R16G16B16A16_FLOAT, grid));
            const uint64_t output = ao.Implementation == 2
                ? tex(DXGI_FORMAT_R8_UINT, grid) * (1 + (!config.RemoteAOFilter && ao.DenoisePasses > 0))
                : tex(DXGI_FORMAT_R32_FLOAT, grid);
            exchange("AO", owner, input, output, mode(role) == 1);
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
            if (!bytes) unknown("active ProjectedGrid wind fields at candidate quality");
            if (_windCadenceUnknown) unknown("Linden fragment publication cadence");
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
            if (_transferSceneFrames && _atmosphereUpdateFrames[lut] == _transferSceneFrames && mode(role) != 3)
                exchange(_placements[role].Owner, owner, 0, bytes, true);
            else
            {
                optionalFlow(owner, -1, bytes);
                unknown(role == Aerial ? "AerialPerspective camera update cadence" : "SkyView key change or latest publication cadence");
            }
        }
        else if (role == Wboit)
        {
            if (!depth) unknown("WBOIT internal size");
            const auto& counts = _wboitTransferFrames[enabled(TechniqueId::Particles)];
            const bool depthRequired = _transferSceneFrames && counts[0] == _transferSceneFrames;
            const bool layerRequired = _transferSceneFrames && counts[1] == _transferSceneFrames;
            if (_transferSceneFrames)
            {
                traffic.ObservedPublicationHz["WBOIT depth"] = fps * counts[0] / _transferSceneFrames;
                traffic.ObservedPublicationHz["WBOIT layer"] = fps * counts[1] / _transferSceneFrames;
            }
            exchange("WBOIT Exact", owner, depthRequired ? depth : 0, layerRequired ? hdr : 0, true);
            if (!depthRequired && (!_transferSceneFrames || counts[0])) optionalFlow(-1, owner, depth);
            if (!layerRequired && (!_transferSceneFrames || counts[1])) optionalFlow(owner, -1, hdr);
            if (!_transferSceneFrames || counts[0] || counts[1]) unknown("WBOIT draw-dependent transfers and scene inputs");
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
            const auto& observed = _minParticleTransfer[config.Owners[Wboit] >= 0];
            const int tier = quality(TechniqueId::Particles);
            const auto outgoing = tier >= 1 && size_t(tier) <= observed.Snapshots.size() ? observed.Snapshots[tier - 1] : 0;
            const auto incoming = observed.Interaction +
                (observed.DepthCamera && depth ? depth + sizeof(GDX12CameraConstants) : 0);
            if (mode(role) != 2) exchange("particle inputs", owner, incoming, 0, mode(role) != 3);
            if (mode(role) <= 1) exchange("particle snapshot", owner, 0, outgoing, true);
            else if (mode(role) == 3) optionalFlow(owner, -1, outgoing);
            if (mode(role) >= 2 || !(incoming || outgoing) || (observed.DepthCamera && !depth))
                unknown("particle input availability or snapshot publication cadence");
        }
        else if (role == SunShadow && enabled(TechniqueId::SunShadows))
        {
            const auto resolution = quality(TechniqueId::SunShadows);
            if (resolution > 0 && _maxRemoteSunCascades)
            {
                const auto slice = ShadowDepthTransfer::SlicePayloadBytes(resolution);
                const auto observedResolution = _calibration ? QualityValue(SunShadowQuality,
                    _calibration->Settings.Levels[SunShadowQuality]) : 0;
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
    if (probeCount && std::any_of(config.Owners.begin() + FirstProbe, config.Owners.begin() + FirstProbe + probeCount,
        [](int owner) { return owner >= 0; }))
    {
        using namespace GDX12ReflectionSchedule;
        const auto face = ProbeTransfer::FacePayloadBytes(BistroReflections::Side(unsigned(probeCount)));
        const int policy = ActiveDeliveryMode(config.ProbeDelivery, config.ProbeFrequency, false);
        SceneBudget schedule;
        std::vector<uint64_t> ids(probeCount);
        std::iota(ids.begin(), ids.end(), uint64_t(1));
        std::vector<unsigned> due(probeCount), pending(probeCount);
        std::map<int, unsigned> delivered, peak, publicationPeak;
        size_t cursor = 0;
        const auto period = 6 * probeCount * probeCount;
        for (size_t frame = 0; frame < 2 * period; ++frame)
        {
            const auto masks = schedule.Select(ids, config.ProbeFrequency);
            for (size_t i = 0; i < probeCount; ++i)
            {
                if (config.Owners[FirstProbe + i] < 0) continue;
                if (frame >= period) traffic.ProbeFacesDuePerSecond += FaceCount(masks[i]) * fps / period;
                due[i] |= masks[i];
                // A new generation cannot replace a partially delivered cube.
                if (!pending[i]) pending[i] = std::exchange(due[i], 0);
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
                if (frame >= period) publicationPeak[owner] = (std::max)(publicationPeak[owner], faces);
                pending[i] &= ~mask;
                if (policy)
                {
                    cursor = pending[i] ? i : (i + 1) % probeCount;
                    break;
                }
            }
            if (frame >= period)
                for (const auto& [owner, n] : packetFaces)
                {
                    delivered[owner] += n;
                    peak[owner] = (std::max)(peak[owner], n);
                }
        }
        for (const auto& [owner, total] : delivered)
        {
            const auto hz = fps * total / period;
            add(owner, -1, face, hz, face * publicationPeak[owner]);
            traffic.ProbeFacesPublishedPerSecond += hz;
            traffic.ProbeFacesPerPublication = (std::max)(traffic.ProbeFacesPerPublication, peak[owner]);
            traffic.Exact.push_back({"reflection freshness " + GpuName(owner, _adapters),
                {{{owner, -1}, face * publicationPeak[owner]}}, ProbeFreshness::ToleranceMs[_profile]});
        }
        traffic.SetupBytes += 6 * face * std::count_if(config.Owners.begin() + FirstProbe,
            config.Owners.begin() + FirstProbe + probeCount, [](int owner) { return owner >= 0; });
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

void Search::EstimateTransfers(Trial& trial)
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
    report("AddedGpu", GpuName(_stagePeer, _adapters));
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
    report("AnchorLayout", layout(_transferAnchor->Settings));
    report("CandidateLayout", layout(trial.Settings));
    if (!_transferSubmissions || _transferPaths.empty())
    {
        report("Decision", "estimate unavailable: no measured transfer paths");
        return;
    }
    const auto& config = trial.Settings;
    Size render = _output;
    if (config.Upscaled())
    {
        const auto found = _transferRenderSizes.find({config.Owners[Post], config.Provider, config.Preset});
        render = found == _transferRenderSizes.end() ? trial.ExpectedRender : found->second;
    }
    const auto display = [&](int post) -> std::optional<int> {
        if (post < 0) return -1;
        const auto found = _presentOwners.find(post);
        return found == _presentOwners.end() ? std::nullopt : std::optional{found->second};
    };
    auto baseline = _transferAnchor->Settings;
    baseline.Provider = config.Provider;
    baseline.Preset = config.Preset;
    if (_stagePeer != _adapters.front()) baseline.Levels = config.Levels;
    const auto base = DescribeTraffic(baseline, render, display(baseline.Owners[Post]));
    auto candidate = DescribeTraffic(config, render, display(config.Owners[Post]));
    report("EstimatedInternalSize", render.first ? std::to_string(render.first) + "x" + std::to_string(render.second) : "unknown");
    report("OutputSize", std::to_string(_output.first) + "x" + std::to_string(_output.second));
    report("KnownSetupMB", RunJournal::Number(candidate.SetupBytes / BytesPerMB));
    if (const auto present = display(config.Owners[Post]))
        report("PresentationOwner", GpuName(*present, _adapters));
    if (candidate.ProbeFacesDuePerSecond > 0)
    {
        report("ReflectionCaptureDueFacesPerSecond", RunJournal::Number(candidate.ProbeFacesDuePerSecond));
        report("ReflectionEstimatedDeliveryFacesPerSecond", RunJournal::Number(candidate.ProbeFacesPublishedPerSecond));
        report("ReflectionEstimatedFreshnessShortfallFacesPerSecond",
            RunJournal::Number((std::max)(0., candidate.ProbeFacesDuePerSecond - candidate.ProbeFacesPublishedPerSecond)));
        report("ReflectionPeakFacesPerPathPublication", std::to_string(candidate.ProbeFacesPerPublication));
        report("ReflectionDeliveryMode", std::to_string(config.ProbeDelivery));
        report("ReflectionFreshnessMs", RunJournal::Number(ProbeFreshness::ToleranceMs[_profile]));
    }
    candidate.Unknown.insert(base.Unknown.begin(), base.Unknown.end());
    struct Limit
    {
        std::string Path;
        double Capacity = 0, Occupied = 0, Addition = 0;
        double Remaining() const { return (std::max)(0., Capacity - Occupied); }
        double Excess() const { return (std::max)(0., Addition - Remaining()); }
    };
    std::optional<Limit> limit;
    const auto check = [&](std::string path, double capacity, double occupied, double demand) {
        const double addition = demand - occupied;
        if (addition <= 0) return;
        Limit lane{std::move(path), capacity, occupied, addition};
        if (!limit || std::pair{lane.Excess(), lane.Addition - lane.Remaining()} >
                      std::pair{limit->Excess(), limit->Addition - limit->Remaining()}) limit = std::move(lane);
    };
    const auto flow = [](const TransferTraffic& traffic, TransferPath path) {
        const auto it = traffic.Flows.find(path);
        return it == traffic.Flows.end() ? TransferTraffic::Flow{} : it->second;
    };
    for (const auto& [path, optional] : candidate.AdditionalPossibleMBps)
        report(PathName(path, _adapters) + ".EstimatedMaximumMBps", RunJournal::Number(flow(candidate, path).MBps + optional));
    for (const auto& [name, hz] : candidate.ObservedPublicationHz)
        report(name + ".EstimatedRequestsPerSecond", RunJournal::Number(hz));
    std::array<uint64_t, 3> classes{MaskBytes, MediumBytes, uint64_t(_output.first) * _output.second * 8};
    std::sort(classes.begin(), classes.end());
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
    bool hasKnownFlow = false;
    for (const auto& [path, demand] : candidate.Flows)
    {
        const auto name = PathName(path, _adapters);
        const auto occupied = flow(base, path).MBps;
        report(name + ".EstimatedMBps", RunJournal::Number(demand.MBps));
        report(name + ".EstimatedDeltaMBps", RunJournal::Number(demand.MBps - occupied));
        if (!demand.MBps) continue;
        const auto measured = _transferPaths.find(path);
        if (measured == _transferPaths.end()) { candidate.Unknown.insert("calibration " + name); continue; }
        if (const auto capacity = measuredCapacity(measured->second, demand.PacketBytes, name))
        {
            hasKnownFlow = true;
            check(name, *capacity, occupied, demand.MBps);
        }
    }
    if (_adapters.size() > 1)
        for (auto a : {TransferPath{-1, _adapters[0]}, TransferPath{_adapters[0], -1}})
            for (auto b : {TransferPath{-1, _adapters[1]}, TransferPath{_adapters[1], -1}})
            {
                const auto x = flow(candidate, a), y = flow(candidate, b);
                if (!x.MBps || !y.MBps) continue;
                const auto name = PathName(a, _adapters) + " + " + PathName(b, _adapters);
                const auto measured = _jointTransfers.find({a, b});
                if (measured == _jointTransfers.end()) { candidate.Unknown.insert("joint calibration " + name); continue; }
                const auto classA = std::lower_bound(classes.begin(), classes.end(), x.PacketBytes);
                const auto classB = std::lower_bound(classes.begin(), classes.end(), y.PacketBytes);
                if (classA == classes.end() || classB == classes.end())
                {
                    candidate.Unknown.insert("joint calibration packet class for " + name);
                    continue;
                }
                if (*classA == *classB)
                {
                    if (const auto capacity = measuredCapacity(measured->second, *classA, name))
                        check(name, *capacity, flow(base, a).MBps + flow(base, b).MBps, x.MBps + y.MBps);
                }
                else
                {
                    const auto smaller = measuredCapacity(measured->second, (std::min)(*classA, *classB), name + ".Smaller");
                    const auto larger = measuredCapacity(measured->second, (std::max)(*classA, *classB), name + ".Larger");
                    if (!smaller || !larger) continue;
                    report(name + ".CapacityModel", "higher of the two equal-packet samples for asymmetric traffic");
                    check(name, (std::max)(*smaller, *larger), flow(base, a).MBps + flow(base, b).MBps, x.MBps + y.MBps);
                }
            }
    const bool overBandwidth = limit && limit->Excess() > 0;
    if (limit)
    {
        report("LimitingPath", limit->Path);
        const auto amounts = [&](std::string name, double mbps) {
            report(name + "MBps", RunJournal::Number(mbps));
            report(name + "MBPerTargetFrame", RunJournal::Number(mbps / fps));
        };
        amounts("EstimatedCapacity", limit->Capacity);
        amounts("EstimatedAnchor", limit->Occupied);
        amounts("EstimatedAvailable", limit->Remaining());
        amounts("EstimatedAddition", limit->Addition);
        amounts("EstimatedExcess", limit->Excess());
    }
    else if (hasKnownFlow || candidate.Unknown.empty())
        report("EstimatedAdditionMBps", "0");

    struct Delivery { double Estimate, MeasuredFloor; };
    const auto delivery = [&](TransferPath path, uint64_t bytes) -> std::optional<Delivery> {
        const auto found = _transferPaths.find(path);
        if (found == _transferPaths.end()) return {};
        const auto& samples = found->second;
        const auto sample = SampleFor(samples, bytes);
        if (sample == samples.end()) return {};
        if (bytes == sample->Bytes) return Delivery{sample->DeliveryMs, sample->DeliveryMs};
        if (sample == samples.begin()) return Delivery{sample->DeliveryMs * bytes / sample->Bytes, 0.};
        const auto& lower = *std::prev(sample);
        const double weight = double(bytes - lower.Bytes) / (sample->Bytes - lower.Bytes);
        return Delivery{lower.DeliveryMs + weight * (sample->DeliveryMs - lower.DeliveryMs),
            (std::min)(lower.DeliveryMs, sample->DeliveryMs)};
    };
    bool overExact = false, overFreshness = false;
    for (const auto& chain : candidate.Exact)
    {
        if (std::any_of(base.Exact.begin(), base.Exact.end(), [&](const auto& previous) {
            return previous.Name == chain.Name && previous.Packets == chain.Packets && previous.DeadlineMs == chain.DeadlineMs;
        })) continue;
        double ms = 0, floor = 0;
        bool complete = true;
        uint64_t bytes = 0;
        for (const auto& [path, payload] : chain.Packets)
        {
            bytes += payload;
            if (const auto cost = delivery(path, payload))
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
        report(prefix + "PayloadMB", RunJournal::Number(bytes / BytesPerMB));
        if (ms > 0) report(prefix + (complete ? "EstimatedDeliveryMs" : "EstimatedKnownDeliveryMs"), RunJournal::Number(ms));
        report(prefix + "AvailableMs", chain.DeadlineMs ? RunJournal::Number(*chain.DeadlineMs) : "source-to-consumer window unknown");
        if (chain.DeadlineMs && floor > *chain.DeadlineMs)
        {
            report(prefix + "EstimatedDeadlineOverrunMs", RunJournal::Number(floor - *chain.DeadlineMs));
            if (chain.Name.find("freshness") != std::string::npos) overFreshness = true;
            else overExact = true;
        }
    }
    if (!candidate.Unknown.empty())
    {
        std::ostringstream unknown;
        for (const auto& reason : candidate.Unknown) unknown << (unknown.tellp() > 0 ? "; " : "") << reason;
        report("Unavailable", unknown.str());
    }
    trial.TransferDeferred = overBandwidth || overExact || overFreshness;
    std::string decision;
    if (overBandwidth) decision = "bandwidth";
    if (overExact) decision += decision.empty() ? "Exact delivery deadline" : " and Exact delivery deadline";
    if (overFreshness) decision += decision.empty() ? "reflection freshness deadline" : " and reflection freshness deadline";
    report("Decision", trial.TransferDeferred ? "deferred: " + decision :
        candidate.Unknown.empty() ? "within estimated budget" : "estimate unavailable or partial; normal order");
}
}
