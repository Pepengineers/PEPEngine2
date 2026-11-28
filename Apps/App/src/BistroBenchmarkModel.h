#pragma once

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace BistroBenchmarkData
{
inline constexpr char MeasurementVersion[] = "2";

enum class RunMode { Manual, Async, SingleGPU, MultiGPU };
enum class WindowRole { FullRoute, Primary, ThresholdRecheck, Supplemental };
using PassId = std::int64_t;

struct Frame { double RouteSeconds, CpuScopeMs, PresentIntervalMs; size_t Section; unsigned Groups = 0; };
struct Stats { size_t Count = 0; double Mean = 0, P95 = 0; };
struct Field { std::string Name, Value; };

inline bool CoversWindow(const std::vector<Frame>& frames, double begin, double end)
{
    if (frames.size() < 3) return false;
    constexpr double MaxGap = 1;
    for (const auto& frame : frames)
    {
        if (frame.RouteSeconds - begin > MaxGap) return false;
        begin = frame.RouteSeconds;
    }
    return end - begin <= MaxGap;
}

inline double MeasureP95(std::vector<double>& samples)
{
    if (samples.empty()) return 0;
    const auto p95 = samples.begin() + (samples.size() * 95 - 1) / 100;
    std::nth_element(samples.begin(), p95, samples.end());
    return *p95;
}

inline Stats Summarize(std::vector<double>& samples, double sum)
{
    if (samples.empty()) return {};
    return {samples.size(), sum / samples.size(), MeasureP95(samples)};
}

inline Stats Measure(const std::vector<Frame>& frames, double begin, double end)
{
    std::vector<double> samples;
    double sum = 0;
    for (const auto& frame : frames)
        if (begin <= frame.RouteSeconds && frame.RouteSeconds < end)
        {
            samples.push_back(frame.CpuScopeMs);
            sum += frame.CpuScopeMs;
        }
    return Summarize(samples, sum);
}

inline Stats MeasurePresent(const std::vector<Frame>& frames)
{
    std::vector<double> samples;
    samples.reserve(frames.size());
    double sum = 0;
    for (const auto& frame : frames)
    {
        samples.push_back(frame.PresentIntervalMs);
        sum += frame.PresentIntervalMs;
    }
    return Summarize(samples, sum);
}

struct TrialTiming { double Preparation, Warmup, Route; };
struct TrialSummary
{
    size_t Id;
    std::vector<Field> Fields;
    std::optional<TrialTiming> Timing;
};

struct SearchDecision
{
    unsigned Round, Mask;
    Field Decision;
};

class RunJournal
{
public:
    void Config(std::string_view name, std::string_view value) { RunFields.push_back({std::string(name), std::string(value)}); }
    void TrialField(size_t id, std::string_view name, std::string_view value)
    {
        const auto item = std::find_if(Trials.begin(), Trials.end(), [id](const auto& trial) { return trial.Id == id; });
        Field field{std::string(name), std::string(value)};
        if (item != Trials.end()) item->Fields.push_back(std::move(field));
        else Trials.push_back({id, {std::move(field)}});
    }
    void Decision(unsigned round, unsigned mask, std::string_view name, std::string_view value)
    {
        Decisions.push_back({round, mask, {std::string(name), std::string(value)}});
    }
    static std::string Number(double value)
    {
        char buffer[64];
        const auto [end, error] = std::to_chars(buffer, buffer + sizeof(buffer), value, std::chars_format::fixed, 6);
        if (error != std::errc{}) throw std::runtime_error("Cannot format Bistro benchmark metric");
        return {buffer, end};
    }
    std::vector<Field> RunFields;
    std::vector<TrialSummary> Trials;
    std::vector<SearchDecision> Decisions;
};
}
