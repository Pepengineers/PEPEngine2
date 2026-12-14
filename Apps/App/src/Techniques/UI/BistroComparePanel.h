#pragma once

#include "../../BistroBenchmarkStorage.h"
#include "BistroReportValues.h"

#include <array>
#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>
#include <imgui/imgui.h>

struct ImFont;

class BistroComparePanel
{
  public:
    struct PresetSelection
    {
        std::filesystem::path Path;
        std::string Output;
        BistroBenchmarkData::PassId PassId = 0;
    };
    void DrawHistory(const std::filesystem::path& latestCompleted, PresetSelection& pendingPreset, ImFont* headingFont);
    void ShowRunList();
    std::string ExportCompleted(std::string_view runId);

  private:
    struct Window
    {
        double Begin = -1, End = -1;
        std::string Section;
    };
    struct FrameTiming
    {
        double Fps = -1, P95 = -1;
        // Reports store aggregate FPS as sample count divided by total present-interval time.
        double MeanMs() const { return Fps > 0 ? 1000. / Fps : -1.; }
    };
    using Values = std::map<std::string, std::string>;
    struct Pass
    {
        std::int64_t Id;
        std::string Label, Status, Mode;
        Window Range;
        FrameTiming Timing;
        size_t Frames;
        unsigned Mask;
        double CpuMeanMs, CpuP95Ms;
        Values Settings;
        bool AfterRender, Partial;
    };
    struct PlacementResult
    {
        Values Fields, Settings, Techniques, GpuSettings;
        bool Confirmed() const;
        bool HasTechniqueDetails() const;
        bool CanCompareTechniques(const PlacementResult& other) const;
        std::vector<BistroReport::ComparedField> CompareTechniques(const PlacementResult& other, bool all) const;
        int RunIndex = -1, PassIndex = -1;
    };
    struct Winner : PlacementResult
    {
        bool Available() const;
        std::array<PlacementResult, 2> Placements;
        std::array<PlacementResult, 2> Low;
    };
    struct PlacementComparison
    {
        static constexpr const char* SingleLabel = "Single GPU";
        static constexpr const char* MultiLabel = "Multi-GPU";
        const PlacementResult& Single;
        const PlacementResult& Multi;
        std::string SingleStatus, MultiStatus, Winner;
        std::optional<double> EqualQualityGain;
        std::string EqualQualityConclusion() const;
    };
    struct ReconstructionComparison
    {
        std::vector<std::string> Participants;
        std::string Mode, Status, Winner, Owner;
        std::vector<std::string> Skipped;
    };
    struct Run
    {
        std::filesystem::path PresetAnchor;
        std::string Id, Label, Mode, Profile, MapId, RouteId, FinalStatus, SelectedImage;
        std::string MapName, DisplayMode, Output, Timestamp, RunDate, DetailsError;
        std::set<std::string> MeasuredPeers;
        Values IntegratedProcessors;
        double SaveSeconds = 0;
        std::optional<double> PresetSaveSeconds;
        std::optional<double> SummaryFps, MinimumFps, TargetFps, MaximumP95;
        std::optional<double> BaseBudget, AddedRoutes, ReconstructionBudget, Budget, Elapsed;
        std::map<unsigned, Values> PlacementStages;
        std::vector<std::pair<std::string, std::string>> PlacementStageRows(const Values& fields, const char* mode) const;
        std::map<std::string, Values> ReconstructionOwners;
        struct PhaseBudget
        {
            std::optional<double> Base, Added, Total;
        };
        std::array<PhaseBudget, 4> Phases;
        std::map<unsigned, ReconstructionComparison> Reconstructions;
        std::map<std::pair<std::string, std::string>, ReconstructionComparison> ReconstructionDiscovery;
        std::map<std::string, Values> ReconstructionTrials;
        std::vector<BistroBenchmarkData::Field> TransferCalibration;
        static constexpr auto TransferBudgetNote = "Estimates use decimal MB and the profile's target frame rate.";
        bool HasTransferBudget() const;
        static std::string TransferTrialTitle(const std::string& id, const Values& fields);
        static std::vector<std::pair<std::string, std::string>> TransferTrialRows(const Values& fields);
        std::map<std::string, BistroBenchmarkData::TrialTiming> ReconstructionTimes;
        double Target() const { return TargetFps.value_or(0.); }
        const char* TargetStatus(FrameTiming timing, const Winner* winner) const;
        std::vector<std::vector<std::string>> PlacementRows(const Winner& winner) const;
        PlacementComparison ComparePlacement(const Winner& winner) const;
        std::vector<std::string> SearchPhaseDetails() const;
        Values FinalQueueSettings() const;
        bool DetailsLoaded = false;
        Values Settings, MaskBits;
        std::array<Winner, 2> Winners;
        std::string FinalMask, FastestMask, StopReason, FailureReason, NoMultiGPUReason, ManualReconstructionFallback;
        std::vector<Pass> Passes;
        std::vector<BistroBenchmarkData::ReusedWindow> ReusedWindows;
        int DisplayPass() const;
        int QueuePass(std::string& summary) const;
    };
    struct Selection
    {
        int RunIndex = -1, PassIndex = -1;
        std::int64_t PassId = 0;
        std::string RunId, Mode, Status, Error, DetailsError, ReplayScene;
        size_t FrameCount = 0;
        Window Range;
        bool AfterRender = false, DetailsLoaded = false, TraceLoaded = false;
        PlacementResult Observed;
        Values Settings;
        struct Sample
        {
            double RouteSeconds, IntervalMs, FrameMs;
            size_t Number;
            std::string Section;
        };
        std::vector<Sample> Samples;
        std::vector<size_t> Trace;
        FrameTiming Timing;
        double MaxMs = 0, MaxFps = 0;
        double ScopeMeanMs = -1, ScopeP95Ms = -1;
        std::optional<double> PreparationSeconds, WarmupSeconds, RouteSeconds;
    };
    struct PlotLine
    {
        const Selection* Data = nullptr;
        std::string Label;
        std::string Caption(bool fps) const;
    };
    using PlotLines = std::array<PlotLine, 2>;
    using PlotSamples = std::array<const Selection::Sample*, 2>;
    static bool ComparableFrames(const Selection& a, const Selection& b);
    static bool EquivalentWorkload(const Selection& a, const Selection& b);
    PlotLines RunLines(const Winner* placement, Selection& current);
    static FrameTiming SummaryTiming(const Winner* winner, const Selection& selection);
    void UpdateHistory(const std::filesystem::path& latestCompleted);
    void Refresh(std::string_view onlyRun = {});
    void ReadRunFields(Run& run, const BistroBenchmarkData::RunSummary& data);
    void LinkWinners(Run& run) const;
    void LoadRunDetails(Run& run);
    size_t PassCount() const;
    bool _upscaled = false;
    ImFont* _headingFont = nullptr;
    void Select(Selection &, int run, int pass);
    void LoadPassDetails(Selection& selection);
    void LoadTrace(Selection& selection);
    void DrawSelection(Selection &, size_t index);
    Selection SuggestComparison(const Selection& reference);
    struct PlotView
    {
        struct Axis
        {
            double Min = 0, Max = 1;
            double Span() const { return Max - Min; }
            void Set(double min, double max);
            void Zoom(double anchor, double factor);
        };
        Axis X, Y;
        ImVec2 DragStart, DragLast;
        int DragButton = -1;
        bool FitY = false, Pinned = false;
        std::optional<double> CursorTime;
        void Zoom(double x, double y, double factor);
        void ZoomTime(double factor);
    };
    PlotView _plotView;
    void DrawPlots(const PlotLines& lines, bool& fps, double target);
    void DrawPlot(const PlotLines& lines, bool& fps, double target);
    static void DrawPlotLegend(const PlotLines& lines, bool fps, double target);
    static PlotSamples DrawFrameTraces(const PlotLines& lines, bool fps, double target, PlotView* view = nullptr, float reservedHeight = 0);
    static void DrawPlotInspector(const PlotLines& lines, const PlotSamples& samples, PlotView& view, bool fps, int columns);
    static void DrawRouteMetrics(const FrameTiming& timing, ImFont* headingFont);
    static void DrawComparedTimings(const FrameTiming& a, const FrameTiming& b, const char* left, const char* right, bool comparable);
    static std::array<std::string, 8> ReconstructionRow(const Run&, const ReconstructionComparison&, const std::string&);
    static constexpr std::array SearchPhaseLabels{"Single GPU / Native", "Single GPU / Upscaled",
        "Multi-GPU / Native", "Multi-GPU / Upscaled"};
    static constexpr std::array<size_t, 6> DiscoveryColumns{0, 1, 2, 3, 4, 7};
    static constexpr std::array<size_t, 8> ComparisonColumns{0, 1, 2, 3, 4, 5, 6, 7};
    static constexpr std::array ReconstructionColumns{"Trial", "Requested upscaler", "Effective upscaler", "Post device",
        "Internal resolution", "FPS", "P95 (ms)", "Result"};
    static void DrawPlacementComparison(const Run& run, const Winner& winner);
    static void DrawSearchDetails(const Run& run);
    static void DrawTechniques(const PlacementResult& before, const PlacementResult& after,
        const char* title, const char* left, const char* right);
    void DrawRun(int index, PresetSelection& pendingPreset);
    std::filesystem::path ExportHtml(const std::filesystem::path& directory, int runIndex,
        const Winner* placement, Selection& selected, bool showingSource, const std::string& queueSummary,
        std::string* savedPage = nullptr);
    void DrawReusedWindows(const Run& run);
    bool MatchesHistoryFilters(const Run& run) const;
    void DrawRunList();
    void DrawComparison();
    Selection _lastPass;
    std::array<Selection, 2> _placementPasses;
    std::string _historyRun, _imageRun, _drawnCard;
    BistroBenchmarkData::PassId _historyPass = 0;
    bool _showComparison = false, _runFps = false;
    bool _loadComparison = false, _comparisonBChosen = false;
    std::vector<Run> _runs;
    std::map<std::int64_t, std::pair<int, int>> _passLocations;
    std::array<std::vector<std::string>, 3> _filterOptions;
    std::array<std::string, 3> _filters;
    std::array<Selection, 2> _selected;
    bool _fps = false, _indexed = false;
    double _historyReadMs = 0;
    bool _historyDrawPending = false;
    size_t _traceRowsRead = 0;
    std::filesystem::path _latestCompleted;
    std::string _notice;
    std::filesystem::path _exportPath;
    std::string _exportRun, _exportError;
};
