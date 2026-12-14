#pragma once

#include "BistroBenchmarkModel.h"
#include <chrono>
#include <filesystem>
#include <memory>

namespace BistroPlacement { struct ReferenceSeed; }

namespace BistroBenchmarkData
{
struct PassSummary
{
    PassId Id = 0;
    size_t TrialId = 0;
    unsigned Round = 0, Mask = 0;
    RunMode Mode = RunMode::Manual;
    std::string Stage, Status, Section;
    double Begin = 0, End = 0, Elapsed = 0;
    Stats Present, Cpu;
    WindowRole Role = WindowRole::FullRoute;
    bool Partial = false;
    std::vector<Field> Fields;
};

struct ReusedWindow { size_t TrialId, Index; PassId Source; std::string Section; };

struct RunSummary
{
    std::string Id, PresetAnchor;
    double SaveSeconds = 0;
    std::optional<double> ElapsedSeconds;
    std::vector<Field> Fields;
    std::vector<PassSummary> Passes;
    std::vector<TrialSummary> Trials;
    std::vector<ReusedWindow> ReusedWindows;
};

struct TraceFrame { double RouteSeconds, IntervalMs, CpuMs; size_t Number; std::string Section; };
struct CachedWindow { PassId Source; std::string Key, Data; };
struct TrialWindow
{
    size_t TrialId, Index;
    WindowRole Role;
    double Begin, End, Weight, Preparation, Warmup, Route;
    PassId Source = 0;
    std::string Section;
    std::string TrialStatus;
};

std::vector<RunSummary> LoadHistory(const std::filesystem::path& root, std::string_view onlyRun = {});
void LoadRunDetails(const std::filesystem::path& root, RunSummary& run);
std::vector<Field> LoadPassDetails(const std::filesystem::path& root, PassId passId);
std::vector<TraceFrame> LoadTrace(const std::filesystem::path& root, PassId passId);

class RunStore
{
public:
    RunStore();
    ~RunStore();
    void Open(const std::filesystem::path& root, std::string_view runId, const std::filesystem::path& presetAnchor);
    bool IsOpen() const { return bool(_connection); }
    void Close() noexcept;
    void SetMeasuring(bool measuring) { _measuring = measuring; }
    const std::string& RunId() const { return _runId; }
    double SaveSeconds() const { return _saveSeconds; }

    using SectionName = const char* (*)(size_t);
    PassId Publish(RunJournal& journal, const PassSummary& pass, const std::vector<Frame>& frames,
        SectionName sectionName, const TrialWindow* window, std::string_view conditions,
        std::string_view requestedKey, const CachedWindow* cache, std::chrono::steady_clock::time_point saveStarted);
    void Publish(RunJournal& journal, const TrialWindow* reused = nullptr);
    void Finish(RunJournal& journal, std::chrono::steady_clock::time_point runStarted);
    std::vector<CachedWindow> LoadWindows(std::string_view conditions, std::string_view requestedKey);
    std::vector<BistroPlacement::ReferenceSeed> LoadReferences(std::string_view conditions, unsigned profile);
    void SaveReferences(std::string_view conditions, unsigned profile, std::vector<BistroPlacement::ReferenceSeed> refs);

private:
    struct Connection;
    std::unique_ptr<Connection> _connection;
    std::string _runId;
    double _saveSeconds = 0;
    bool _measuring = false;
    void CheckBoundary() const;
    void PublishMetadata(RunJournal& journal, const TrialWindow* reused,
        std::optional<std::chrono::steady_clock::time_point> runStarted);
};
}
