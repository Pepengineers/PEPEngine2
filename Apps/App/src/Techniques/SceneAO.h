#pragma once
#include "NativeWork.h"
#include "../Graph/RenderGraphExecutor.h"
#include <optional>
#include "Engine.RendererDX12/RenderPasses/GDX12AmbientOcclusionPass.h"
namespace BistroRender
{
class SceneAO
{
    struct Remote;

  public:
    struct History
    {
        std::shared_ptr<Remote> Last;
        uint64_t CameraRevision = 0;
        GDX12AOSettings Settings{};
    };
    SceneAO(GDX12DeviceResources&, RenderPipelineCommonData&, const GDX12AmbientOcclusionPass::Pipelines&,
            GDX12Texture* depth, GDX12Texture* normals);
    ~SceneAO();
    static bool SupportsRemote(const GDX12AOSettings&, bool depthNormals);
    static const char* UnsupportedReason(GDX12Device&, const GDX12AOSettings&);
    static Queue RemoteInputExportQueue(const GDX12AOSettings& settings)
    {
        return settings.Implementation == 1 ? Queue::Direct : Queue::Copy;
    }
    void Freeze(GDX12Texture* depth, GDX12Texture* normals, GDX12Texture* motion, UINT& temporalIndex,
                const std::shared_ptr<QueueSubmission>& submit, Id remoteDevice, bool allowEarlyNormals, bool asyncQueues, History&);
    bool NeedsEarlyNormals() const;
    void AppendEarly(Graph&, std::vector<ID3D12Resource*>&, Id ready, GDX12Texture* earlyNormals);
    void Append(Graph&, std::vector<ID3D12Resource*>&);
    std::optional<Executor::PacketExchange> Exchange(const Schedule&, History&);
    void Submitted(const std::vector<CompletionToken>&);
    void Presented(uint64_t frame, const std::vector<CompletionToken>&);
    bool Record(Id id, ID3D12GraphicsCommandList* cmd) const
    {
        return _work.Record(id, cmd);
    }
    Id ExecutionDevice() const;
    bool UsesHistory() const { return _offload && _import != _remote; }
    GDX12Texture* Output()
    {
        return &_pass._output;
    }

  private:
    struct Plan;
    struct PreparedInputs
    {
        GDX12Texture* Depth;
        GDX12Texture* Normals;
    };
    PreparedInputs AppendPreparation(Plan&, GDX12Texture* depth, GDX12Texture* normals);
    void AppendRemoteDepth(Graph&, std::vector<ID3D12Resource*>&, Id ready);
    PreparedInputs AppendCacaoPadding(Plan&, const PreparedInputs&);
    void AppendXeImport(Plan&, GDX12Texture& terms, GDX12Texture& edges);
    void AppendVisibilityImport(Plan&, GDX12Texture&);
    void AppendRawVisibility(Plan&, const PreparedInputs&, GDX12Texture&);
    void AppendReprojection(Plan&, const PreparedInputs&, GDX12Texture& source, GDX12Texture& target,
                            float scale = 1.f, bool terms = false);
    GDX12Texture* AppendVisibility(Plan&, const PreparedInputs&);
    static UINT GridResources(const GDX12AOSettings&, UINT width, UINT height,
                              bool remote, bool delayed, bool secondaryBlur, bool earlyLocal);
    bool UsesNeutralOutput() const { return !_settings.IsActive() || (_width == 1 && _height == 1); }

    GDX12DeviceResources& _resources;
    RenderPipelineCommonData& _common;
    const GDX12AmbientOcclusionPass::Pipelines& _pipelines;
    GDX12AmbientOcclusionPass _pass;
    bool _outputIsNeutral = false;
    GDX12AOSettings _settings{};
    Matrix _projection;
    NativeWork _work;
    std::shared_ptr<Remote> _remote, _spare, _import;
    GDX12Texture* _motion = nullptr;
    Queue _queue = Queue::Direct;
    bool _earlyLocal = false;
    uint64_t _version = 0;
    Id _attemptedDevice = 0;
    bool _attemptedHalf = false, _attemptedDelayed = false, _attemptedSecondary = false;
    int _attemptedImplementation = -1, _attemptedBlur = 0;
    UINT _attemptedWidth = 0, _attemptedHeight = 0;
    Id _depthExport = Invalid, _visibilityImport = Invalid, _reproject = Invalid;
    Id _importPacket = Invalid, _reprojectPacket = Invalid;
    bool _offload = false;
    UINT _width = 0, _height = 0;
    bool _half = false;
};
} // namespace BistroRender
