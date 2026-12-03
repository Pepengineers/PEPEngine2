#pragma once

#include "BistroBenchmarkLaunch.h"
#include "BistroComparePanel.h"
#include <array>
#include <chrono>
#include <functional>
#include <map>
#include <vector>
#include <optional>
#include <string>
#include <utility>
#include <windef.h>

class BistroBenchmark;
class RenderModule;
struct ImFont;
namespace BistroRender { class QueueSubmission; }

class BistroInfoPanel
{
public:
    void InitializeFont();
    BistroRun::Launch SelectedLaunch() const { return _launch; }
    std::optional<BistroRun::Launch> TakeOpenMap() { return std::exchange(_requestedOpenMap, std::nullopt); }
#if defined(_DEBUG) || defined(DEBUG)
    const BistroRun::Map* TakeDebugMap() { return std::exchange(_requestedDebugMap, nullptr); }
#endif
    void SetLaunchMemoryCheck(std::function<std::string(BistroPlacement::Size, const ConsoleVariablePatch&)> check);
    void DrawSettings(RenderModule&, BistroBenchmark&);
    void DrawFrameTimings(RECT visibleClient, const BistroBenchmark* benchmark) const;
    void ResetMeasurementSeries();
    void RecordPresent(std::chrono::steady_clock::time_point begin, std::chrono::steady_clock::time_point end,
                       BistroRender::QueueSubmission&, bool manualGpuTimings);
    void ShowSettings(bool openResults, const std::string& error = {});

private:
    enum class Tab { Setup, Results };
    std::map<int, int> _backgrounds;
    void DrawLaunchControls(BistroBenchmark& benchmark);
    void DrawPresentChart(float height) const;
    void ApplyPreset(const BistroComparePanel::PresetSelection& preset);

    BistroRun::Launch _launch;
    std::function<std::string(BistroPlacement::Size, const ConsoleVariablePatch&)> _launchMemoryCheck;
    std::optional<BistroRun::Launch> _requestedOpenMap;
#if defined(_DEBUG) || defined(DEBUG)
    const BistroRun::Map* _requestedDebugMap = nullptr;
#endif
    BistroComparePanel _compare;
    ImFont* _fullFont = nullptr;
    ImFont* _headingFont = nullptr;
    Tab _tab = Tab::Setup;
    std::string _displayError;
    bool _initializedSize = false;
    struct GpuWork
    {
        std::string Adapter;
        std::vector<std::pair<double, double>> Intervals;
    };
    std::map<unsigned, GpuWork> _gpuWork;
    uint64_t _timingEpoch = 0;
    size_t _packetCursor = 0;
    std::array<double, 180> _presentBeginMs{};
    std::array<float, 180> _presentMs{};
    size_t _count = 0, _next = 0;
    float _hudMeanMs = 0.f, _hudP95Ms = 0.f;
    std::chrono::steady_clock::time_point _hudStatsDue{};
    double _measurementBeginMs = 0;
};
