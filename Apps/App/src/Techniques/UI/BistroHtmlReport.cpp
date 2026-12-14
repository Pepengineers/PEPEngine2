#include "BistroComparePanel.h"
#include "BistroReportValues.h"
#include "../../../Resources/Resource.h"
#include <windows.h>
#include <algorithm>
#include <cmath>
#include <fstream>
#include <iomanip>
#include <limits>
#include <locale>
#include <sstream>
#include <stdexcept>
#include <system_error>

using namespace BistroReport;
namespace fs = std::filesystem;

namespace
{
std::string Escape(std::string_view value)
{
    std::string escaped;
    for (char ch : value)
        switch (ch)
        {
        case '&': escaped += "&amp;"; break;
        case '<': escaped += "&lt;"; break;
        case '>': escaped += "&gt;"; break;
        case '"': escaped += "&quot;"; break;
        case '\'': escaped += "&#39;"; break;
        default: escaped += ch; break;
        }
    return escaped;
}

std::string Hint(std::string_view label, std::string_view key = {})
{
    const auto text = ReportHint(label, key);
    return text.empty() ? std::string{} : " title=\"" + Escape(text) + "\"";
}

void TextField(std::ostream& html, const char* label, std::string_view value)
{
    if (!value.empty()) html << "<p" << Hint(label) << "><strong>" << Escape(label) << "</strong> &nbsp; " << Escape(value) << "</p>";
}

void Text(std::ostream& html, std::string_view value)
{
    if (!value.empty()) html << "<p>" << Escape(value) << "</p>";
}

void ComparisonTable(std::ostream& html, const char* left, const char* middle, const char* right,
    std::string_view winner = {})
{
    html << "<div class=\"scroll\" tabindex=\"0\" role=\"region\" aria-label=\"" << Escape(middle)
         << "\"><table class=\"settings-table" << (left ? " compared" : "") << "\"><thead><tr>";
    if (left) html << "<th scope=\"col\" class=\"single" << (winner == left ? " winner" : "") << "\">" << Escape(left) << "</th>";
    html << "<th scope=\"col\">" << Escape(middle) << "</th><th scope=\"col\" class=\"multi"
         << (winner == right ? " winner" : "") << "\">" << Escape(right) << "</th></tr></thead><tbody>";
}

void ComparisonRow(std::ostream& html, const ComparedField& row, bool compared)
{
    html << "<tr>";
    if (compared) html << "<td>" << (row.Before.empty() ? "Not recorded" : Escape(row.Before)) << "</td>";
    html << "<th scope=\"row\"" << Hint(row.Label, row.Key) << '>' << Escape(row.Label)
         << "</th><td>" << (row.After.empty() ? "Not recorded" : Escape(row.After));
    if (row.Delta != Change::None)
    {
        constexpr const char* arrows[]{"", "&uarr; ", "&darr; ", "", "", "&rarr; ", "&harr; "};
        const char* tone = row.Delta == Change::Higher ? " raised" : row.Delta == Change::Lower ? " reduced" : "";
        html << " <span class=\"change" << tone << "\">" << arrows[size_t(row.Delta)] << ChangeLabel(row.Delta) << "</span>";
    }
    html << "</td></tr>";
}

constexpr auto EndTable = "</tbody></table></div>";

template<class Write>
void SettingsFilter(std::ostream& html, const char* title, bool compare, const Write& write)
{
    html << "<section data-settings-filter><div class=\"settings-heading\"><h3>" << Escape(title) << "</h3>";
    if (compare)
        html << "<div class=\"switch\"><button aria-pressed=\"true\">Changes only</button>"
                "<button aria-pressed=\"false\">All settings</button></div>";
    html << "</div>";
    if (compare)
    {
        html << "<div data-changes>";
        write(false);
        html << "</div><div data-all hidden>";
        write(true);
        html << "</div>";
    }
    else write(true);
    html << "</section>";
}

void WriteSettings(std::ostream& html, const Settings& before, const Settings& after, const char* title,
    const char* left, const char* right)
{
    SettingsFilter(html, title, left && !before.empty() && !after.empty(), [&](bool all) {
        const auto groups = GroupSettings(before, after, left != nullptr, all);
        if (groups.empty()) Text(html, all ? "No settings recorded." : "No recorded differences.");
        for (const auto& [group, keys] : groups)
        {
            html << "<details" << (!all || group == "Display" ? " open" : "") << "><summary>"
                 << Escape(SettingLabel(group)) << " <small>" << keys.size() << "</small></summary>";
            ComparisonTable(html, left, "Setting", right);
            for (const auto* key : keys) ComparisonRow(html, SettingRow(*key, before, after), left != nullptr);
            html << EndTable << "</details>";
        }
    });
}

constexpr auto TimingUnits = R"html(<div class="switch timing-units" aria-label="Frame timing units" role="group">
  <button aria-pressed="true">Frame time (ms)</button><button aria-pressed="false">FPS</button>
</div>)html";

std::string CompactName(std::string_view name)
{
    std::string compact;
    for (unsigned char c : name)
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c >= 0x80)
            compact += char(c);
    return compact;
}

std::string CompactHardwareName(std::string label)
{
    if (const auto end = label.find("] "); !label.empty() && label.front() == '[' && end != label.npos)
        label.erase(0, end + 2);
    for (const std::string_view mark : {"(TM)", "(R)"})
        if (const auto pos = label.find(mark); pos != label.npos) label.erase(pos, mark.size());
    if (const auto pos = label.find("Radeon RX "); pos != label.npos) label.erase(pos, 7);

    std::istringstream words(label);
    std::string result;
    for (std::string word; words >> word; )
        if (word != "NVIDIA" && word != "GeForce" && word != "AMD" && word != "ATI" &&
            word != "Intel" && word != "Qualcomm" && word != "GPU")
            result += CompactName(word);
    return result;
}

std::string ReportGpuName(const std::string& label, const std::string& processor)
{
    if (processor == "AMD Ryzen 7 5700G" && label.find("] AMD Radeon") != label.npos)
        return "Vega8-5700G";

    auto gpu = CompactHardwareName(label);
    if (gpu.empty()) gpu = "GPU";
    if (const auto cpu = CompactHardwareName(processor); !cpu.empty()) gpu += "-" + cpu;
    return gpu;
}

fs::path SaveReport(const fs::path& directory, const std::wstring& name, const std::string& page)
{
    fs::create_directories(directory);
    wchar_t temp[MAX_PATH];
    if (!GetTempFileNameW(directory.c_str(), L"bhr", 0, temp))
        throw std::system_error(GetLastError(), std::system_category(), "Could not create the report file");
    try
    {
        std::ofstream file;
        file.exceptions(std::ios::failbit | std::ios::badbit);
        file.open(fs::path(temp), std::ios::binary | std::ios::trunc);
        file.write(page.data(), static_cast<std::streamsize>(page.size()));
        file.close();
        for (unsigned version = 1; ; ++version)
        {
            const auto path = directory / (name + (version == 1 ? L"" : L"-" + std::to_wstring(version)) + L".html");
            if (MoveFileW(temp, path.c_str())) return path;
            const auto error = GetLastError();
            if (error != ERROR_ALREADY_EXISTS && error != ERROR_FILE_EXISTS)
                throw std::system_error(error, std::system_category(), "Could not publish the HTML report");
        }
    }
    catch (...)
    {
        DeleteFileW(temp);
        throw;
    }
}

constexpr auto ChartControls = R"html(
    <div class="plot-zoom" role="group" aria-label="Chart tools" hidden>
      <button class="chart-icon zoom-button plus" data-scale="0.8" aria-label="Zoom in"><span aria-hidden="true"></span></button>
      <button class="chart-icon zoom-button" data-scale="1.25" aria-label="Zoom out"><span aria-hidden="true"></span></button>
      <button class="chart-icon reset-chart" data-scale="1" aria-label="Reset view"><span aria-hidden="true"></span></button>
      <button class="chart-icon help-chart" aria-label="Chart help" aria-expanded="false"><span aria-hidden="true">?</span></button>
    </div>
    <div class="plot-pan" role="group" aria-label="Move time window" hidden>
      <button class="chart-icon pan-earlier" data-pan="-0.5" aria-label="Pan earlier"></button>
      <button class="chart-icon pan-later" data-pan="0.5" aria-label="Pan later"></button>
    </div>
  </div>
  <button class="chart-icon expand-chart" aria-label="Expand chart" aria-haspopup="dialog" aria-expanded="false"></button>
  <div class="plot-help" hidden><strong>Chart gestures</strong><ul>
    <li>Click a point to pin the frame</li><li>Use the arrow keys to step through frames</li>
    <li>In expanded view, drag a box or use the wheel to zoom</li>
    <li>Right-drag or Shift-drag to pan</li><li>Double-click to reset</li>
  </ul></div>
</div>
<svg tabindex="0" role="group" aria-label="Frame timing along the route. Use arrow keys to inspect frames."></svg>
<div class="route-axis">Route time (s)</div>
)html";
}

fs::path BistroComparePanel::ExportHtml(const fs::path& directory, int runIndex, const Winner* placement,
    Selection& selected, bool showingSource, const std::string& queueSummary, std::string* savedPage)
{
    const auto& run = _runs[runIndex];
    if (!run.DetailsError.empty()) throw std::runtime_error(run.DetailsError);

    const bool search = !showingSource && !run.Profile.empty();
    const bool bothModes = search && run.Winners[0].Available() && run.Winners[1].Available();
    const bool upscaled = placement == &run.Winners[1];
    const auto outcome = run.FinalStatus.empty() ? run.StopReason : run.FinalStatus;
    const double target = showingSource ? 0. : run.Target();
    constexpr auto single = PlacementComparison::SingleLabel;
    constexpr auto multi = PlacementComparison::MultiLabel;

    std::ostringstream html;
    html.imbue(std::locale::classic());
    html << std::fixed << std::setprecision(1);
    html << "<header><h1>" << Escape(run.MapName) << "</h1></header>";
    // Use the recorded machine even when exporting history on another PC.
    {
        html << "<div id=\"bistro-v1\" data-mode-name=\"" << Escape(run.Mode) << "\" data-profile=\""
             << Escape(run.Profile) << "\" data-output=\"" << Escape(run.Output) << "\" data-protocol=\""
             << Escape(Value(run.Settings, "MeasurementVersion")) << "\" data-gpu=\""
             << Escape(Value(run.Settings, "PrimaryAdapter")) << "\">";
        TextField(html, "CPU", Value(run.Settings, "ProcessorModel"));
        TextField(html, "RAM (MiB)", Value(run.Settings, "MemoryMiB"));
        for (const auto& peer : run.MeasuredPeers) TextField(html, "Measured GPU", peer);
        html << "</div>";
    }
    html << "<div class=\"report-card\" data-fps=\"" << (_runFps ? "true" : "false") << "\">";
    if (bothModes)
    {
        html << "<div class=\"switch image-mode\" role=\"group\" aria-label=\"Image mode\">"
             << "<button aria-pressed=\"" << (upscaled ? "false" : "true") << "\" data-mode=\"native\">Native</button>"
             << "<button aria-pressed=\"" << (upscaled ? "true" : "false") << "\" data-mode=\"upscaled\">Upscaled</button></div>";
    }

    const auto writeTechniques = [&](const PlacementResult& a, const PlacementResult& b, const char* title,
                                     const char* left, const char* right) {
        SettingsFilter(html, title, a.CanCompareTechniques(b), [&](bool all) {
            const auto rows = a.CompareTechniques(b, all);
            if (rows.empty())
                Text(html, all ? "No placement details recorded." : "No recorded placement or technique changes.");
            else
            {
                ComparisonTable(html, left, "Technique or setting", right);
                for (const auto& row : rows) ComparisonRow(html, row, left != nullptr);
                html << EndTable;
            }
        });
    };

    const auto writePlacement = [&](const Winner& candidate, const char* mode) {
        const auto result = run.ComparePlacement(candidate);
        html << "<h2>" << mode << " / Single GPU vs Multi-GPU</h2>";
        const auto equalQuality = result.EqualQualityConclusion();
        if (!result.Winner.empty() || !equalQuality.empty())
        {
            html << "<p class=\"conclusion\">";
            if (!result.Winner.empty())
            {
                html << "<strong class=\"winner\">" << Escape(result.Winner) << " wins</strong>";
                if (const auto& criterion = Value(candidate.Fields, "RankingCriterion"); !criterion.empty())
                    html << "<span class=\"muted\">" << Escape(criterion) << "</span>";
            }
            if (!equalQuality.empty()) html << "<span>" << Escape(equalQuality) << "</span>";
            html << "</p>";
        }
        const auto rows = run.PlacementRows(candidate);
        html << "<div class=\"scroll\" tabindex=\"0\"><table class=\"placement-results\"><thead><tr>";
        for (size_t i = 0; i < rows.front().size(); ++i)
        {
            const char* color = i == 1 ? "single" : i + 1 == rows.front().size() ? "multi" : i ? "upscaled" : "";
            html << "<th scope=\"col\" class=\"" << color << "\"" << Hint(rows.front()[i]) << '>' << Escape(rows.front()[i]) << "</th>";
        }
        html << "</tr></thead><tbody>";
        for (size_t i = 1; i < rows.size(); ++i)
        {
            const auto& row = rows[i];
            html << "<tr" << Hint(row.front()) << "><th scope=\"row\" colspan=\"" << (row.size() == 1 ? rows.front().size() : 1)
                 << "\">" << Escape(row.front()) << "</th>";
            for (size_t col = 1; col < row.size(); ++col)
                html << "<td>" << (row[col].empty() ? "\xE2\x80\x94" : Escape(row[col])) << "</td>";
            html << "</tr>";
        }
        html << EndTable;
        for (const auto& [index, fields] : run.PlacementStages)
        {
            if (index == 0) continue;
            const auto rows = run.PlacementStageRows(fields, mode);
            if (rows.empty()) continue;
            html << "<details><summary>" << Escape(Value(fields, "AddedAdapter")) << "</summary>";
            for (const auto& [label, value] : rows) TextField(html, label.c_str(), value);
            html << "</details>";
        }
        if (!result.Single.Settings.empty() || !result.Multi.Settings.empty())
            WriteSettings(html, result.Single.Settings, result.Multi.Settings, "Preset settings", single, multi);
        if (result.Single.HasTechniqueDetails() || result.Multi.HasTechniqueDetails())
        {
            html << "<details><summary>GPU placement and techniques</summary>";
            writeTechniques(result.Single, result.Multi, "Measured placement", single, multi);
            html << "</details>";
        }
    };

    const auto writeChart = [&](const PlotLines& lines, bool comparable, const std::string& title) {
        if (!lines[0].Data && !lines[1].Data)
        {
            for (const auto& line : lines) Text(html, line.Label);
            return;
        }
        html << std::defaultfloat << std::setprecision(std::numeric_limits<double>::max_digits10)
             << "<figure data-target=\"" << target << "\" data-comparable=\"" << (comparable ? "true" : "false")
             << "\"><div class=\"plot-controls\"><div class=\"plot-tools\"><strong class=\"plot-title\">"
             << Escape(title) << "</strong>" << TimingUnits << ChartControls
             << "<figcaption><div class=\"plot-legend\">";
        const bool pair = lines[0].Data && lines[1].Data;
        for (size_t i = 0; i < lines.size(); ++i)
        {
            const auto& line = lines[i];
            const auto* trace = line.Data;
            if (!trace)
            {
                if (!line.Label.empty()) html << "<span>" << Escape(line.Label) << "</span>";
                continue;
            }
            const char* prefix = !pair ? "" : i == 0 ? "A / " : "B / ";
            html << "<div class=\"series " << (i == 0 ? "first" : "second") << "\" data-trace=\"";
            for (const auto index : trace->Trace) html << index << ' ';
            html << "\" data-frames=\"";
            std::map<std::string, size_t> sections;
            for (const auto& frame : trace->Samples)
            {
                const auto section = sections.try_emplace(frame.Section, sections.size()).first->second;
                const auto cpu = std::isfinite(frame.FrameMs) ? frame.FrameMs : -1.;
                html << frame.RouteSeconds << ',' << frame.IntervalMs << ',' << cpu << ',' << frame.Number << ',' << section << ' ';
            }
            html << "\"><span class=\"series-label\" data-fps=\"" << prefix << Escape(line.Caption(true)) << "\">"
                 << prefix << Escape(line.Caption(false)) << "</span>";
            for (const auto& [name, index] : sections)
                html << "<span hidden data-section=\"" << index << "\">" << Escape(name) << "</span>";
            html << "</div>";
        }
        if (target > 0) html << "<span class=\"target-key\"></span>";
        html << R"html(</div><div class="frame-readout"><dl class="frame-values"></dl><div class="frame-actions">
          <details class="frame-details"><summary>Frame details</summary><div class="frame-samples"></div></details>
          <button class="frame-unpin" disabled>Follow pointer</button>
        </div></div></figcaption></figure>)html";
        html << std::fixed << std::setprecision(1);
    };

    const auto passFor = [&](const Selection& current) -> const Pass* {
        return current.PassId ? &_runs[current.RunIndex].Passes[current.PassIndex] : nullptr;
    };
    const auto writeView = [&](Selection& current, const Winner* candidate, bool active) {
        const bool isUpscaled = candidate == &run.Winners[1];
        const auto* winner = candidate && candidate->Confirmed() ? candidate : nullptr;
        const auto* pass = passFor(current);
        const auto& resolution = winner ? Value(winner->Fields, "Output") : Value(current.Settings, "Render.Display.OutputResolution");
        const auto& measuredGpu = pass ? Value(pass->Settings, "PrimaryAdapter") : Value(run.Settings, "PrimaryAdapter");
        const auto& output = resolution.empty() ? run.Output : resolution;
        const bool hasTrace = current.FrameCount > 0;
        html << "<section class=\"card-view\" data-card-view=\"" << (isUpscaled ? "upscaled" : "native")
             << "\" data-pass-id=\"" << current.PassId << '"' << (active ? "" : " hidden") << '>';
        if (showingSource)
            Text(html, "Reused source pass " + std::to_string(current.PassId));
        else if (!queueSummary.empty())
            html << "<p class=\"queue-summary\">" << Escape(queueSummary) << "</p>";
        html << "<div class=\"card-meta\"><span>" << Escape(run.DisplayMode);
        if (!output.empty()) html << " / " << Escape(output);
        html << "</span>";
        if (outcome == "completed") html << "<span class=\"winner\">Completed</span>";
        else if (!outcome.empty()) html << "<span>" << Escape(outcome) << "</span>";
        if (!run.Timestamp.empty()) html << "<span class=\"muted\">" << Escape(run.Timestamp) << "</span>";
        if (!current.Status.empty() && current.Status != "completed")
            html << "<span>Pass / " << Escape(current.Status) << "</span>";
        html << "</div><div class=\"card-meta muted\"><span>Run " << Escape(run.Id) << "</span>";
        if (!run.RouteId.empty()) html << "<span>Route " << Escape(run.RouteId) << "</span>";
        const auto& gpu = measuredGpu.empty() ? Value(run.Settings, "PrimaryAdapter") : measuredGpu;
        if (!gpu.empty()) html << "<span>Scene GPU " << Escape(gpu) << "</span>";
        if (run.Elapsed) html << "<span>" << *run.Elapsed << " s elapsed</span>";
        if (run.Budget) html << "<span>" << *run.Budget << " s budget</span>";
        html << std::setprecision(3) << "<span>" << run.SaveSeconds << " s saving SQLite</span>";
        if (run.PresetSaveSeconds) html << "<span>" << *run.PresetSaveSeconds << " s saving presets</span>";
        html << std::setprecision(1) << "</div>";
        if (run.StopReason != outcome) Text(html, run.StopReason);
        if (run.Mode == "Manual" && run.FinalStatus == "invalid measurement")
            Text(html, run.ManualReconstructionFallback);
        Text(html, run.FailureReason);
        Text(html, current.DetailsError);
        if (winner)
            if (const auto& error = Value(winner->Fields, "PresetError"); !error.empty())
                TextField(html, "Could not save preset", error);

        if (search)
            writePlacement(candidate ? *candidate : run.Winners[0], isUpscaled ? "Upscaled" : "Native");
        else
        {
            const auto timing = SummaryTiming(winner, current);
            if (timing.Fps > 0 || timing.P95 > 0)
            {
                const auto metric = [&](const char* label, double value, const char* unit) {
                    html << "<div class=\"metric\"" << Hint(label) << "><dt>" << label << "</dt><dd>";
                    if (value > 0) html << value << "<small>" << unit << "</small>";
                    else html << "&mdash;";
                    html << "</dd></div>";
                };
                html << "<dl class=\"metrics\">";
                metric("Mean frame time", timing.MeanMs(), "ms");
                metric("Average FPS", timing.Fps, "");
                metric("P95 frame time", timing.P95, "ms");
                html << "</dl>";
            }
            if (target > 0 && timing.Fps > 0)
                html << "<p><strong>Target</strong> " << std::setprecision(0) << target << std::setprecision(1)
                     << " FPS / " << run.TargetStatus(timing, winner) << "</p>";
        }

        if (hasTrace || (candidate && (!candidate->Placements[0].Fields.empty() || !candidate->Placements[1].Fields.empty())))
        {
            html << "<details class=\"frame-timing\"><summary>Frame timing</summary>";
            if (search && !candidate) Text(html, "Last recorded measurement");
            const auto lines = RunLines(candidate, current);
            if (lines[0].Data || lines[1].Data) html << TimingUnits;
            const bool pair = lines[0].Data && lines[1].Data;
            const bool comparable = pair && ComparableFrames(*lines[0].Data, *lines[1].Data);
            if (pair && !comparable)
            {
                Text(html, "A shared chart requires matching routes, windows and timing protocols.");
                for (size_t i = 0; i < lines.size(); ++i)
                {
                    const auto label = (i == 0 ? "A / " : "B / ") + lines[i].Label;
                    html << "<h3>" << Escape(label) << "</h3>";
                    writeChart({PlotLine{lines[i].Data, label}, {}}, false, label);
                }
            }
            else writeChart(lines, comparable, "Frame timing");
            html << "</details>";
        }
        else if (!candidate || winner)
            Text(html, current.Error.empty() ? "Frame trace unavailable." : current.Error);
        if (!search && hasTrace)
        {
            Text(html, ImageSummary(current.Settings));
            if (current.Observed.HasTechniqueDetails())
                writeTechniques({}, current.Observed, "Measured techniques and owners", nullptr, "Measured value");
            WriteSettings(html, {}, current.Settings, "Settings used for this pass", nullptr, "Measured pass");
        }
        else if (!search && !run.FinalMask.empty())
            WriteSettings(html, {}, run.FinalQueueSettings(), "Final queue settings", nullptr, "Final queues");

        if (pass)
        {
            html << "<details><summary>Run details</summary>";
            Text(html, pass->Label);
            TextField(html, "Pass ID", std::to_string(pass->Id));
            if (current.RunId != run.Id) TextField(html, "Source run", current.RunId);
            if (!run.Profile.empty()) TextField(html, "Search scope", run.Mode);
            TextField(html, "Route", run.RouteId);
            if (hasTrace)
            {
                TextField(html, "Interval measured", current.AfterRender ? "after Render / Present" : "before Present");
                if (current.ScopeMeanMs > 0 && current.ScopeP95Ms > 0)
                    html << std::setprecision(2) << "<p>Timed CPU scope " << current.ScopeMeanMs << " ms mean  |  "
                         << current.ScopeP95Ms << " ms P95</p>" << std::setprecision(1);
            }
            const auto seconds = [&](const char* label, const std::optional<double>& value) {
                if (value) html << "<p><strong>" << label << "</strong> " << *value << " s</p>";
            };
            html << std::setprecision(3);
            seconds("Preparation", current.PreparationSeconds);
            seconds("Warmup", current.WarmupSeconds);
            seconds("Measured route", current.RouteSeconds);
            html << std::setprecision(1);
            if (current.Mode == "Async")
                Text(html, QueueAssignments(pass->Mask, _runs[current.RunIndex].MaskBits));
            if (winner)
            {
                html << "<details><summary>Measured pass settings</summary>";
                WriteSettings(html, {}, current.Settings, "Pass settings", nullptr, "Measured pass");
                html << "</details>";
            }
            html << "</details>";
        }
        html << "</section>";
    };

    std::array<const Pass*, 2> selections{};
    Selection other;
    if (bothModes)
    {
        const auto& alternative = run.Winners[upscaled ? 0 : 1];
        if (alternative.Confirmed()) Select(other, alternative.RunIndex, alternative.PassIndex);
        else Select(other, runIndex, -1);
        LoadPassDetails(other);
        selections[1] = passFor(other);
        // Keep the mode tabs in Native / Upscaled order regardless of the starting mode.
        if (upscaled) writeView(other, &alternative, false);
        writeView(selected, placement, true);
        if (!upscaled) writeView(other, &alternative, false);
    }
    else writeView(selected, placement, true);
    selections[0] = passFor(selected);


    html << "<details class=\"advanced\"><summary>Advanced details</summary>";
    if (search)
    {
        if (const auto phases = run.SearchPhaseDetails(); !phases.empty())
        {
            html << "<details><summary>Search phases</summary>";
            for (const auto& line : phases) Text(html, line);
            html << "</details>";
        }
        const auto writeReconstruction = [&](const auto& groups, const auto& columns, const char* title) {
            if (groups.empty()) return;
            html << "<details><summary>" << Escape(title) << "</summary>";
            for (const auto& [key, group] : groups)
            {
                const auto owner = run.ReconstructionOwners.find(group.Owner);
                const auto device = owner == run.ReconstructionOwners.end() ? std::string{} : Value(owner->second, "Device") + " / ";
                html << "<details><summary>" << Escape(device + group.Mode + " / " + group.Status) << "</summary>"
                     << "<div class=\"scroll\" tabindex=\"0\" role=\"region\" aria-label=\"" << Escape(title)
                     << "\"><table><thead><tr>";
                for (const auto column : columns)
                    html << "<th scope=\"col\"" << Hint(ReconstructionColumns[column]) << '>' << ReconstructionColumns[column] << "</th>";
                html << "</tr></thead><tbody>";
                for (const auto& trial : group.Participants)
                {
                    const auto row = ReconstructionRow(run, group, trial);
                    html << "<tr" << (trial == group.Winner ? " class=\"winning-trial\"" : "") << '>';
                    for (const auto column : columns) html << "<td>" << Escape(row[column]) << "</td>";
                    html << "</tr>";
                }
                html << EndTable;
                for (const auto& skipped : group.Skipped) Text(html, skipped);
                html << "</details>";
            }
            html << "</details>";
        };
        writeReconstruction(run.ReconstructionDiscovery, DiscoveryColumns, "Reconstruction availability");
        writeReconstruction(run.Reconstructions, ComparisonColumns, "Reconstruction comparisons");
        if (run.HasTransferBudget())
        {
            html << "<details><summary>Inter-adapter transfer budget</summary><details><summary>Calibration</summary>";
            for (const auto& [key, value] : run.TransferCalibration) TextField(html, key.c_str(), value);
            html << "</details>";
            Text(html, Run::TransferBudgetNote);
            for (const auto& [id, fields] : run.ReconstructionTrials)
            {
                const auto title = Run::TransferTrialTitle(id, fields);
                if (title.empty()) continue;
                html << "<details><summary>" << Escape(title) << "</summary>";
                for (const auto& [label, value] : Run::TransferTrialRows(fields))
                    if (label.empty()) Text(html, value);
                    else TextField(html, label.c_str(), value);
                html << "</details>";
            }
            html << "</details>";
        }
        if (!run.ReusedWindows.empty())
        {
            html << "<details><summary>Reused measurements</summary>";
            for (const auto& window : run.ReusedWindows)
            {
                html << "<p>Trial " << window.TrialId << " / window " << window.Index + 1 << " / " << Escape(window.Section) << " / ";
                const auto source = _passLocations.find(window.Source);
                if (source != _passLocations.end())
                {
                    const auto& sourceRun = _runs[source->second.first];
                    const bool included = sourceRun.Id == run.Id || std::any_of(selections.begin(), selections.end(), [&](const Pass* pass) {
                        return pass && pass->Id == window.Source;
                    });
                    if (included) html << "<a data-pass-link href=\"#pass-" << window.Source << "\">Source pass " << window.Source << "</a>";
                    else html << "Source pass " << window.Source << " / run " << Escape(sourceRun.Id);
                }
                else html << "Source pass " << window.Source << " is unavailable.";
                html << "</p>";
            }
            html << "</details>";
        }
    }

    html << "<details><summary>Pass summary</summary>";
    if (run.Passes.empty() && !selections[0] && !selections[1])
        Text(html, "No passes recorded for this run.");
    else
    {
        html << "<div class=\"scroll\" tabindex=\"0\" role=\"region\" aria-label=\"Pass summary\">"
             << "<table class=\"passes\"><thead><tr><th scope=\"col\">ID</th><th scope=\"col\">Purpose</th>"
             << "<th scope=\"col\">Status</th><th scope=\"col\" class=\"number\">Frames</th>"
             << "<th scope=\"col\" class=\"number\"" << Hint("Average FPS") << ">Average FPS</th>"
             << "<th scope=\"col\" class=\"number\"" << Hint("P95 interval (ms)") << ">P95 interval (ms)</th>"
             << "</tr></thead><tbody>";
        const auto row = [&](const Pass& measured, bool source) {
            const bool active = measured.Id == selected.PassId;
            html << "<tr id=\"pass-" << measured.Id << '"' << (active ? " class=\"selected\"" : "") << "><th scope=\"row\">"
                 << measured.Id << "</th><td>" << Escape(measured.Label) << "</td><td>" << Escape(measured.Status);
            if (measured.Partial) html << " &middot; Partial";
            html << "<br data-selected" << (active ? "" : " hidden") << "><strong data-selected" << (active ? "" : " hidden")
                 << ">Selected" << (source ? " source" : "") << "</strong></td><td class=\"number\">" << measured.Frames
                 << "</td><td class=\"number\">";
            if (measured.Timing.Fps > 0) html << measured.Timing.Fps;
            else html << "&mdash;";
            html << "</td><td class=\"number\">";
            if (measured.Timing.P95 > 0) html << measured.Timing.P95;
            else html << "&mdash;";
            html << "</td></tr>";
        };
        for (const auto& measured : run.Passes) row(measured, false);
        for (size_t i = 0; i < selections.size(); ++i)
            if (const auto* source = selections[i]; source && (i == 0 || source != selections[0]) &&
                std::none_of(run.Passes.begin(), run.Passes.end(), [&](const auto& pass) { return pass.Id == source->Id; }))
                row(*source, true);
        html << EndTable;
    }
    html << "</details></details></div>";

    const auto module = GetModuleHandleW(nullptr);
    const auto resource = FindResourceW(module, MAKEINTRESOURCEW(IDR_BISTRO_REPORT), RT_RCDATA);
    const auto bytes = resource ? static_cast<const char*>(LockResource(LoadResource(module, resource))) : nullptr;
    if (!bytes) throw std::runtime_error("Could not load the HTML report template.");
    std::string page(bytes, SizeofResource(module, resource));
    constexpr std::string_view marker = "<!--BENCHMARK-->";
    const auto body = page.find(marker);
    if (body == std::string::npos) throw std::runtime_error("The HTML report template has no body marker.");
    page.replace(body, marker.size(), html.str());
    const auto mode = run.Mode == "Manual" ? "M" : run.Profile == "Performance" ? "P" :
        run.Profile == "Quality" ? "Q" : CompactName(run.Mode);
    const auto map = CompactName(run.MapName);
    const auto& date = run.RunDate;
    const bool hasDate = date.size() == 10 && date.find_first_not_of("0123456789-") == date.npos;
    auto name = mode + "-" + (map.empty() ? "UnknownMap" : map) + "-" + (hasDate ? date : "UnknownDate") + "-";
    const auto gpuName = [&run](const std::string& label) {
        return ReportGpuName(label, Value(run.IntegratedProcessors, label));
    };
    name += run.Passes.empty() ? "NoGPU" : gpuName(Value(run.Settings, "PrimaryAdapter"));
    for (const auto& peer : run.MeasuredPeers) name += "_" + gpuName(peer);
    if (savedPage)
    {
        const auto title = page.find("<title>");
        const auto end = page.find("</title>", title);
        if (end != page.npos)
            page.replace(title + 7, end - title - 7, Escape("Bistro / " + run.DisplayMode + " / " +
                run.Output + " / " + Value(run.Settings, "PrimaryAdapter") + " / " + run.Id));
    }
    const auto path = SaveReport(directory, fs::u8path(name).native(), page);
    if (savedPage) *savedPage = std::move(page);
    return path;
}
