#include "BistroComparePanel.h"
#include "BistroReportValues.h"
#include "../../../Resources/Resource.h"
#include <windows.h>
#include <algorithm>
#include <chrono>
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

void TextField(std::ostream& html, const char* label, std::string_view value)
{
    if (!value.empty()) html << "<p><strong>" << Escape(label) << "</strong> &nbsp; " << Escape(value) << "</p>";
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
<div class="plot-controls">
  <div class="plot-tools">
    <strong class="plot-title">Frame timing</strong>
    <div class="switch"><button aria-pressed="true">Frame time (ms)</button><button aria-pressed="false">FPS</button></div>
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

fs::path BistroComparePanel::ExportHtml(const fs::path& directory, const Run& run, const Winner* winner,
    const Selection& selected, const std::string& output, double target)
{
    if (!run.DetailsError.empty()) throw std::runtime_error(run.DetailsError);
    if (!selected.DetailsError.empty()) throw std::runtime_error(selected.DetailsError);

    // Snapshot the card selection and read only that pass from SQLite.
    Selection trace;
    Select(trace, selected.RunIndex, selected.PassIndex);
    LoadTrace(trace);
    if (trace.FrameCount && trace.Samples.empty()) throw std::runtime_error(trace.Error);
    const Pass* pass = trace.PassId ? &_runs[trace.RunIndex].Passes[trace.PassIndex] : nullptr;
    const auto outcome = run.FinalStatus.empty() ? run.StopReason : run.FinalStatus;
    const auto& measuredGpu = Value(selected.Settings, "PrimaryAdapter");

    std::ostringstream html;
    html.imbue(std::locale::classic());
    html << std::fixed << std::setprecision(1);
    html << "<header><div><h1>" << Escape(run.MapName) << "</h1><p class=\"muted\">" << Escape(run.Timestamp)
         << "</p></div></header>";
    TextField(html, "Run ID", run.Id);
    TextField(html, "Route", run.RouteId);
    TextField(html, "Mode", run.DisplayMode);
    TextField(html, "Scene GPU", measuredGpu.empty() ? Value(run.Settings, "PrimaryAdapter") : measuredGpu);
    TextField(html, "Output resolution", output);
    TextField(html, "Run status", outcome.empty() ? "Unknown" : outcome);
    if (run.StopReason != outcome) TextField(html, "Stop reason", run.StopReason);
    TextField(html, "Failure reason", run.FailureReason);
    TextField(html, "Reconstruction fallback", run.ManualReconstructionFallback);
    html << "<p class=\"muted\">";
    if (run.Elapsed) html << *run.Elapsed << " s elapsed &nbsp; / &nbsp; ";
    if (run.Budget) html << *run.Budget << " s budget &nbsp; / &nbsp; ";
    html << std::setprecision(3) << run.SaveSeconds << " s saving SQLite";
    if (run.PresetSaveSeconds) html << " &nbsp; / &nbsp; " << *run.PresetSaveSeconds << " s saving presets";
    html << "</p>" << std::setprecision(1);

    if (!run.Profile.empty())
    {
        html << "<h2>Single GPU vs Multi-GPU</h2>";
        const auto heading = [&](const char* title) {
            html << "<div class=\"scroll\" tabindex=\"0\" role=\"region\" aria-label=\"" << Escape(title)
                 << "\"><table class=\"settings-table\"><thead><tr><th scope=\"col\">" << PlacementComparison::SingleLabel
                 << "</th><th scope=\"col\">" << Escape(title) << "</th><th scope=\"col\">"
                 << PlacementComparison::MultiLabel << "</th></tr></thead><tbody>";
        };
        const auto row = [&](const std::string& label, const std::string& single, const std::string& multi) {
            html << "<tr><td>" << (single.empty() ? "&mdash;" : Escape(single)) << "</td><th scope=\"row\">"
                 << Escape(label) << "</th><td>" << (multi.empty() ? "&mdash;" : Escape(multi)) << "</td></tr>";
        };
        const auto writeSettings = [&](const char* title, const Values& single, const Values& multi, FieldKind kind) {
            if (single.empty() && multi.empty()) return;
            html << "<details><summary>" << Escape(title) << "</summary>";
            heading(title);
            const auto write = [&](const std::string& key, const std::string& a, const std::string& b) {
                const auto field = CompareField(key, a, b, kind, !single.empty() && !multi.empty());
                if (kind == FieldKind::Placement && IsPlacementDevice(key) && field.Delta == Change::None) return;
                row(field.Label, field.Before, field.After);
            };
            for (const auto& [key, value] : single) write(key, value, Value(multi, key));
            for (const auto& [key, value] : multi) if (!single.count(key)) write(key, {}, value);
            html << "</tbody></table></div></details>";
        };
        for (size_t i = 0; i < run.Winners.size(); ++i)
        {
            const auto& candidate = run.Winners[i];
            if (i == 1 && candidate.Fields.empty() &&
                candidate.Placements[0].Fields.empty() && candidate.Placements[1].Fields.empty()) continue;
            const char* mode = i == 0 ? "Native" : "Upscaled";
            const bool open = winner ? winner == &candidate : run.SelectedImage.empty() ? i == 0 : run.SelectedImage == mode;
            const auto result = run.ComparePlacement(candidate);
            html << "<details" << (open ? " open" : "") << "><summary>" << mode << "</summary>";
            TextField(html, "Winner", result.Winner);
            TextField(html, "Ranking criterion", Value(candidate.Fields, "RankingCriterion"));
            if (result.EqualQualityGain)
                html << "<p>Multi-GPU FPS at equal quality: " << std::showpos << *result.EqualQualityGain
                     << std::noshowpos << "%</p>";
            heading("Result");
            for (const auto& [label, single, multi] : result.Rows(run.Target())) row(label, single, multi);
            html << "</tbody></table></div>";
            for (const auto& [index, fields] : run.PlacementStages)
            {
                if (index == 0) continue;
                const auto rows = run.PlacementStageRows(fields, mode);
                if (rows.empty()) continue;
                html << "<details><summary>" << Escape(Value(fields, "AddedAdapter")) << "</summary>";
                for (const auto& [label, value] : rows)
                    TextField(html, label.c_str(), value);
                html << "</details>";
            }
            writeSettings("Preset settings", result.Single.Settings, result.Multi.Settings, FieldKind::Setting);
            writeSettings("Measured techniques", result.Single.Techniques, result.Multi.Techniques, FieldKind::Technique);
            writeSettings("GPU placement", result.Single.GpuSettings, result.Multi.GpuSettings, FieldKind::Placement);
            TextField(html, "Preset save error", Value(candidate.Fields, "PresetError"));
            html << "</details>";
        }
    }

    const auto writeMetrics = [&](const Pass& measured) {
        html << "<td class=\"number\">" << measured.Frames << "</td><td class=\"number\">";
        if (measured.Timing.Fps > 0) html << measured.Timing.Fps;
        else html << "&mdash;";
        html << "</td><td class=\"number\">";
        if (measured.Timing.P95 > 0) html << measured.Timing.P95;
        else html << "&mdash;";
        html << "</td>";
    };
    html << "<h2>Selected pass</h2>";
    if (pass)
    {
        html << "<p><strong>ID " << pass->Id << "</strong> &nbsp; " << Escape(pass->Label) << "</p>";
        if (trace.RunId != run.Id) TextField(html, "Source run", trace.RunId);
    }
    else if (winner)
        html << "<p>The confirmed pass is unavailable.</p>";
    else if (!run.Profile.empty())
        html << "<p>" << (run.SelectedImage.empty() ? "No confirmed preset for the selected image mode."
            : "No recorded pass is available for the selected image mode.") << "</p>";
    else TextField(html, "Result", trace.Error);

    const auto timing = SummaryTiming(winner, selected);
    if (run.Profile.empty() && (timing.Fps > 0 || timing.P95 > 0))
    {
        const auto metric = [&](const char* label, double value, const char* unit) {
            html << "<div class=\"metric\"><dt>" << label << "</dt><dd>";
            if (value > 0) html << value << "<small>" << unit << "</small>";
            else html << "&mdash;";
            html << "</dd></div>";
        };
        html << "<dl class=\"metrics\">";
        metric("Mean frame interval", timing.MeanMs(), "ms");
        metric("Average FPS", timing.Fps, "FPS");
        metric("P95 frame interval", timing.P95, "ms");
        html << "</dl>";
    }

    html << "<h2>Pass summary</h2>";
    if (run.Passes.empty())
        html << "<p class=\"muted\">No passes recorded for this run.</p>";
    if (!run.Passes.empty() || pass)
    {
        html << "<div class=\"scroll\" tabindex=\"0\" role=\"region\" aria-label=\"Pass summary\">"
             << "<table class=\"passes\"><thead><tr><th scope=\"col\">ID</th><th scope=\"col\">Purpose</th>"
             << "<th scope=\"col\">Status</th><th scope=\"col\" class=\"number\">Frames</th>"
             << "<th scope=\"col\" class=\"number\">Average FPS</th><th scope=\"col\" class=\"number\">P95 interval (ms)</th>"
             << "</tr></thead><tbody>";
        const auto row = [&](const Pass& measured) {
            const bool active = measured.Id == trace.PassId;
            html << "<tr" << (active ? " class=\"selected\"" : "") << "><th scope=\"row\">" << measured.Id
                 << "</th><td>" << Escape(measured.Label)
                 << "</td><td>" << Escape(measured.Status);
            if (measured.Partial) html << " &middot; Partial";
            if (active) html << "<br><strong>Selected" << (trace.RunId != run.Id ? " source" : "") << "</strong>";
            html << "</td>";
            writeMetrics(measured);
            html << "</tr>";
        };
        for (const auto& measured : run.Passes) row(measured);
        if (pass && trace.RunId != run.Id) row(*pass);
        html << "</tbody></table></div>";
    }

    html << "<h2>Frame timing</h2>";
    if (trace.Samples.empty())
        html << "<p class=\"muted\">" << Escape(pass ? trace.Error : "Frame trace unavailable.") << "</p>";
    else
    {
        html << "<p class=\"muted\">Frame interval measured " << (trace.AfterRender ? "after Render / Present" : "before Present")
             << ". CPU scope is the separately timed CPU section.</p>";
        html << std::defaultfloat << std::setprecision(std::numeric_limits<double>::max_digits10)
             << "<figure data-target=\"" << target << "\">" << ChartControls
             << "<figcaption><div class=\"plot-legend\"><div class=\"series first\" data-trace=\"";
        for (auto index : trace.Trace) html << index << ' ';
        html << "\" data-frames=\"";
        std::map<std::string, size_t> sections;
        for (const auto& frame : trace.Samples)
        {
            const auto section = sections.try_emplace(frame.Section, sections.size()).first->second;
            const auto cpu = std::isfinite(frame.FrameMs) ? frame.FrameMs : -1.;
            html << frame.RouteSeconds << ',' << frame.IntervalMs << ',' << cpu << ',' << frame.Number << ',' << section << ' ';
        }
        const PlotLine line{&trace, {}};
        html << "\"><span class=\"series-label\" data-fps=\"" << Escape(line.Caption(true)) << "\">"
             << Escape(line.Caption(false)) << "</span>";
        for (const auto& [name, index] : sections)
            html << "<span hidden data-section=\"" << index << "\">" << Escape(name) << "</span>";
        html << "</div>";
        if (target > 0) html << "<span class=\"target-key\"></span>";
        html << R"html(</div><div class="frame-readout"><dl class="frame-values"></dl><div class="frame-actions">
          <details class="frame-details"><summary>Frame details</summary><div class="frame-samples"></div></details>
          <button class="frame-unpin" disabled>Follow pointer</button>
        </div></div></figcaption></figure>)html";
    }

    if (!run.Profile.empty())
    {
        html << "<details><summary>Advanced details</summary>";
        if (!run.PlacementStages.empty())
        {
            html << "<details><summary>Placement budget by GPU</summary>";
            for (const auto& [index, fields] : run.PlacementStages)
            {
                html << "<h3>Stage " << index + 1 << " / " << Escape(Value(fields, "AddedAdapter")) << "</h3>";
                TextField(html, "Base allocation (s)", Value(fields, "BaseSeconds"));
                TextField(html, "Carry-in (s)", Value(fields, "CarryInSeconds"));
                const auto seconds = [&](const char* key, const char* old) {
                    const auto& current = Value(fields, key);
                    return current.empty() ? Value(fields, old) : current;
                };
                TextField(html, "Native (s)", seconds("Native.SpentSeconds", "NativeSpentSeconds"));
                TextField(html, "Upscaled (s)", seconds("Upscaled.SpentSeconds", "UpscaledSpentSeconds"));
                TextField(html, "SDK comparison (s)", seconds("Upscaled.ComparisonSeconds", "UpscaledComparisonSeconds"));
                TextField(html, "Carry-out (s)", Value(fields, "CarryOutSeconds"));
            }
            html << "</details>";
        }
        const auto writeReconstruction = [&](const auto& groups, const auto& columns, const char* title) {
            if (groups.empty()) return;
            html << "<details><summary>" << Escape(title) << "</summary>";
            for (const auto& [key, group] : groups)
            {
                const auto owner = run.ReconstructionOwners.find(group.Owner);
                const auto device = owner == run.ReconstructionOwners.end() ? std::string{} : Value(owner->second, "Device") + " / ";
                html << "<h3>" << Escape(device + group.Mode + " / " + group.Status) << "</h3>"
                     << "<div class=\"scroll\"><table><thead><tr>";
                for (const auto column : columns) html << "<th scope=\"col\">" << ReconstructionColumns[column] << "</th>";
                html << "</tr></thead><tbody>";
                for (const auto& trial : group.Participants)
                {
                    html << "<tr>";
                    const auto row = ReconstructionRow(run, group, trial);
                    for (const auto column : columns) html << "<td>" << Escape(row[column]) << "</td>";
                    html << "</tr>";
                }
                html << "</tbody></table></div>";
                for (const auto& skipped : group.Skipped) html << "<p>" << Escape(skipped) << "</p>";
            }
            html << "</details>";
        };
        writeReconstruction(run.ReconstructionDiscovery, DiscoveryColumns, "Reconstruction availability");
        writeReconstruction(run.Reconstructions, ComparisonColumns, "Reconstruction comparisons");
        const bool hasTransfers = !run.TransferCalibration.empty() ||
            std::any_of(run.ReconstructionTrials.begin(), run.ReconstructionTrials.end(), [](const auto& trial) {
                return !Value(trial.second, "TransferBudget.Decision").empty();
            });
        if (hasTransfers)
        {
            html << "<details><summary>Inter-adapter transfer budget</summary>"
                 << "<p>Estimates use decimal MB and the profile's target frame rate.</p>"
                 << "<details><summary>Calibration</summary>";
            for (const auto& [key, value] : run.TransferCalibration) TextField(html, key.c_str(), value);
            html << "</details>";
            for (const auto& [id, fields] : run.ReconstructionTrials)
            {
                const auto& decision = Value(fields, "TransferBudget.Decision");
                if (decision.empty()) continue;
                html << "<details><summary>#" << Escape(id) << " " << Escape(Value(fields, "Source"))
                     << " / " << Escape(decision) << " / " << Escape(Value(fields, "TransferBudget.Outcome")) << "</summary>";
                constexpr auto prefix = std::string_view("TransferBudget.");
                for (const auto& [key, value] : fields)
                    if (key.rfind(prefix, 0) == 0 && key != "TransferBudget.Decision" && key != "TransferBudget.Outcome")
                        TextField(html, key.c_str() + prefix.size(), value);
                TextField(html, "FPS", Value(fields, "FPS"));
                TextField(html, "p95 (ms)", Value(fields, "P95ms"));
                TextField(html, "Queue decision", Value(fields, "PlacementPriority"));
                TextField(html, "Matched transfer", Value(fields, "MatchedTransfer"));
                TextField(html, "Mean local shadow texels", Value(fields, "MeanLocalShadowTexels"));
                html << "</details>";
            }
            html << "</details>";
        }
        html << "</details>";
    }
    else if (!run.FinalMask.empty() || !run.FastestMask.empty())
    {
        html << "<h2>Queue search result</h2>";
        TextField(html, "Final queue mask", run.FinalMask);
        TextField(html, "Fastest measured queue mask", run.FastestMask);
    }

    const auto module = GetModuleHandleW(nullptr);
    const auto resource = FindResourceW(module, MAKEINTRESOURCEW(IDR_BISTRO_REPORT), RT_RCDATA);
    const auto bytes = resource ? static_cast<const char*>(LockResource(LoadResource(module, resource))) : nullptr;
    if (!bytes) throw std::runtime_error("Could not load the HTML report template.");
    std::string page(bytes, SizeofResource(module, resource));
    constexpr std::string_view marker = "<!--BENCHMARK-->";
    const auto body = page.find(marker);
    if (body == std::string::npos) throw std::runtime_error("The HTML report template has no body marker.");
    page.replace(body, marker.size(), html.str());
    const auto stamp = std::chrono::system_clock::now().time_since_epoch().count();
    const auto name = L"bistro-" + std::to_wstring(stamp) + (pass ? L"-pass-" + std::to_wstring(pass->Id) : L"");
    return SaveReport(directory, name, page);
}
