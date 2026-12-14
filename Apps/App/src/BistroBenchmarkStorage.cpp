#include "BistroBenchmarkStorage.h"
#include "BistroPlacementSearch.h"
#include <winsqlite/winsqlite3.h>
#include <chrono>
#include <type_traits>
#include <set>

namespace BistroBenchmarkData
{
namespace
{
using Clock = std::chrono::steady_clock;
constexpr auto DatabaseName = "Bistro.sqlite3";
constexpr int SchemaVersion = 1;

double Elapsed(Clock::time_point start)
{
    return std::chrono::duration<double>(Clock::now() - start).count();
}

void Check(sqlite3* db, int result)
{
    if (result != SQLITE_OK) throw std::runtime_error(std::string("Bistro SQLite: ") + sqlite3_errmsg(db));
}

class Database
{
public:
    Database(const std::filesystem::path& root, int flags)
    {
        sqlite3* db = nullptr;
        const int result = sqlite3_open_v2((root / DatabaseName).u8string().c_str(), &db, flags, nullptr);
        _db.reset(db);
        if (!db) throw std::runtime_error("Cannot allocate Bistro SQLite connection");
        Check(db, result);
        Check(db, sqlite3_busy_timeout(db, 1000));
    }

    sqlite3* Get() const { return _db.get(); }
    void Exec(const char* sql) const
    {
        Check(Get(), sqlite3_exec(Get(), sql, nullptr, nullptr, nullptr));
    }

private:
    std::unique_ptr<sqlite3, decltype(&sqlite3_close)> _db{nullptr, sqlite3_close};
};

class Statement
{
public:
    Statement(const Database& db, const char* sql) : _db(db.Get())
    {
        sqlite3_stmt* stmt = nullptr;
        const int result = sqlite3_prepare_v2(_db, sql, -1, &stmt, nullptr);
        _stmt.reset(stmt);
        Check(_db, result);
    }

    template<class... Values>
    void Bind(const Values&... values)
    {
        int column = 0;
        (BindValue(++column, values), ...);
    }

    bool Next()
    {
        const int result = sqlite3_step(_stmt.get());
        if (result == SQLITE_ROW) return true;
        if (result != SQLITE_DONE) Check(_db, result);
        return false;
    }

    template<class... Values>
    void Insert(const Values&... values)
    {
        Bind(values...);
        Next();
        Reset();
    }

    void Reset()
    {
        Check(_db, sqlite3_reset(_stmt.get()));
        Check(_db, sqlite3_clear_bindings(_stmt.get()));
    }

    PassId Int(int column) const { return sqlite3_column_int64(_stmt.get(), column); }
    double Real(int column) const { return sqlite3_column_double(_stmt.get(), column); }
    bool IsNull(int column) const { return sqlite3_column_type(_stmt.get(), column) == SQLITE_NULL; }
    std::string Text(int column) const
    {
        const auto* value = sqlite3_column_text(_stmt.get(), column);
        return value ? std::string(reinterpret_cast<const char*>(value), sqlite3_column_bytes(_stmt.get(), column)) : std::string{};
    }

private:
    void BindValue(int column, std::string_view value)
    {
        Check(_db, sqlite3_bind_text(_stmt.get(), column, value.empty() ? "" : value.data(), int(value.size()), SQLITE_TRANSIENT));
    }
    void BindValue(int column, double value)
    {
        Check(_db, sqlite3_bind_double(_stmt.get(), column, value));
    }
    template<class T, std::enable_if_t<std::is_integral_v<T>, int> = 0>
    void BindValue(int column, T value)
    {
        Check(_db, sqlite3_bind_int64(_stmt.get(), column, sqlite3_int64(value)));
    }
    template<class T>
    void BindValue(int column, const std::optional<T>& value)
    {
        if (value) BindValue(column, *value);
        else BindValue(column, nullptr);
    }
    void BindValue(int column, std::nullptr_t)
    {
        Check(_db, sqlite3_bind_null(_stmt.get(), column));
    }

    sqlite3* _db;
    std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> _stmt{nullptr, sqlite3_finalize};
};

class Transaction
{
public:
    explicit Transaction(const Database& db) : _db(db) { _db.Exec("BEGIN IMMEDIATE"); }
    ~Transaction()
    {
        if (!_committed) sqlite3_exec(_db.Get(), "ROLLBACK", nullptr, nullptr, nullptr);
    }
    void Commit()
    {
        _db.Exec("COMMIT");
        _committed = true;
    }
private:
    const Database& _db;
    bool _committed = false;
};

int Version(const Database& db)
{
    Statement version(db, "PRAGMA user_version");
    return version.Next() ? int(version.Int(0)) : 0;
}

void CheckVersion(const Database& db)
{
    if (Version(db) != SchemaVersion) throw std::runtime_error("Unsupported Bistro benchmark database schema");
}

void Initialize(const Database& db)
{
    db.Exec("PRAGMA foreign_keys=ON");
    if (Version(db) == SchemaVersion) return;
    Transaction transaction(db);
    if (Version(db) == 0)
        db.Exec(R"sql(
            CREATE TABLE run(id TEXT PRIMARY KEY, preset_anchor TEXT NOT NULL, save_seconds REAL NOT NULL DEFAULT 0,
                elapsed_seconds REAL);
            CREATE TABLE run_field(run_id TEXT NOT NULL REFERENCES run, name TEXT NOT NULL, value TEXT NOT NULL);
            CREATE INDEX run_fields ON run_field(run_id);
            CREATE TABLE trial(run_id TEXT NOT NULL REFERENCES run, id INTEGER NOT NULL, PRIMARY KEY(run_id,id));
            CREATE TABLE trial_field(run_id TEXT NOT NULL, trial_id INTEGER NOT NULL, name TEXT NOT NULL, value TEXT NOT NULL,
                FOREIGN KEY(run_id,trial_id) REFERENCES trial);
            CREATE INDEX trial_fields ON trial_field(run_id,trial_id);
            CREATE TABLE pass(id INTEGER PRIMARY KEY, run_id TEXT NOT NULL REFERENCES run, trial_id INTEGER,
                round INTEGER NOT NULL, mask INTEGER NOT NULL, mode INTEGER NOT NULL, stage TEXT NOT NULL,
                status TEXT NOT NULL, section TEXT NOT NULL, window_begin REAL NOT NULL, window_end REAL NOT NULL,
                elapsed_seconds REAL NOT NULL, frame_count INTEGER NOT NULL, present_mean_ms REAL NOT NULL,
                present_p95_ms REAL NOT NULL, cpu_sample_count INTEGER NOT NULL, cpu_scope_mean_ms REAL NOT NULL,
                cpu_scope_p95_ms REAL NOT NULL, window_role INTEGER NOT NULL, partial INTEGER NOT NULL,
                FOREIGN KEY(run_id,trial_id) REFERENCES trial);
            CREATE INDEX run_passes ON pass(run_id,id);
            CREATE TABLE trial_window(run_id TEXT NOT NULL, trial_id INTEGER NOT NULL, window_index INTEGER NOT NULL,
                role INTEGER NOT NULL, window_begin REAL NOT NULL, window_end REAL NOT NULL, weight REAL NOT NULL,
                preparation_seconds REAL NOT NULL, warmup_seconds REAL NOT NULL, route_seconds REAL NOT NULL,
                section TEXT NOT NULL, pass_id INTEGER NOT NULL REFERENCES pass,
                PRIMARY KEY(run_id,trial_id,window_index), FOREIGN KEY(run_id,trial_id) REFERENCES trial);
            CREATE TABLE frame(pass_id INTEGER NOT NULL REFERENCES pass, frame_index INTEGER NOT NULL,
                route_seconds REAL NOT NULL, section TEXT NOT NULL, present_ms REAL NOT NULL, cpu_scope_ms REAL NOT NULL,
                PRIMARY KEY(pass_id,frame_index)) WITHOUT ROWID;
            CREATE TABLE pass_field(pass_id INTEGER NOT NULL REFERENCES pass, name TEXT NOT NULL, value TEXT NOT NULL);
            CREATE INDEX pass_fields ON pass_field(pass_id,name);
            CREATE TABLE decision(run_id TEXT NOT NULL REFERENCES run, round INTEGER NOT NULL, mask INTEGER NOT NULL,
                name TEXT NOT NULL, value TEXT NOT NULL);
            CREATE TABLE window_cache(pass_id INTEGER PRIMARY KEY REFERENCES pass, conditions TEXT NOT NULL,
                requested_key TEXT NOT NULL, measured_key TEXT NOT NULL, evidence TEXT NOT NULL);
            CREATE INDEX window_compatibility ON window_cache(conditions,requested_key,measured_key,pass_id);
            CREATE TABLE reference(id INTEGER PRIMARY KEY, run_id TEXT NOT NULL REFERENCES run, conditions TEXT NOT NULL,
                profile INTEGER NOT NULL, selected INTEGER NOT NULL, pass_id INTEGER NOT NULL REFERENCES pass,
                trial_id INTEGER NOT NULL, provider INTEGER NOT NULL, preset INTEGER NOT NULL,
                output_width INTEGER NOT NULL, output_height INTEGER NOT NULL, render_width INTEGER NOT NULL,
                render_height INTEGER NOT NULL, fps REAL NOT NULL, p95_ms REAL NOT NULL, probe_frequency INTEGER NOT NULL,
                probe_capture INTEGER NOT NULL, probe_delivery INTEGER NOT NULL, shadow_texels REAL,
                shadow_section_0 REAL, shadow_section_1 REAL, shadow_section_2 REAL, shadow_section_3 REAL,
                shadow_section_4 REAL, shadow_section_5 REAL, shadow_section_6 REAL);
            CREATE TABLE reference_technique(reference_id INTEGER NOT NULL REFERENCES reference ON DELETE CASCADE,
                technique_id INTEGER NOT NULL, level INTEGER NOT NULL, active INTEGER NOT NULL,
                PRIMARY KEY(reference_id,technique_id)) WITHOUT ROWID;
            CREATE INDEX reference_compatibility ON reference(conditions,profile,run_id);
            PRAGMA user_version=1;
        )sql");
    CheckVersion(db);
    transaction.Commit();
}

void WriteJournal(const Database& db, std::string_view run, const RunJournal& journal)
{
    if (!journal.RunFields.empty())
    {
        Statement fields(db, "INSERT INTO run_field VALUES(?,?,?)");
        for (const auto& field : journal.RunFields) fields.Insert(run, field.Name, field.Value);
    }
    if (!journal.Trials.empty())
    {
        Statement trials(db, "INSERT OR IGNORE INTO trial VALUES(?,?)");
        Statement fields(db, "INSERT INTO trial_field VALUES(?,?,?,?)");
        for (const auto& trial : journal.Trials)
        {
            trials.Insert(run, trial.Id);
            for (const auto& field : trial.Fields) fields.Insert(run, trial.Id, field.Name, field.Value);
        }
    }
    if (!journal.Decisions.empty())
    {
        Statement decisions(db, "INSERT INTO decision VALUES(?,?,?,?,?)");
        for (const auto& decision : journal.Decisions)
            decisions.Insert(run, decision.Round, decision.Mask, decision.Decision.Name, decision.Decision.Value);
    }
}

void WriteWindow(const Database& db, std::string_view run, const TrialWindow& window, PassId source)
{
    Statement insert(db, "INSERT INTO trial_window VALUES(?,?,?,?,?,?,?,?,?,?,?,?)");
    insert.Insert(run, window.TrialId, window.Index, unsigned(window.Role), window.Begin, window.End,
        window.Weight, window.Preparation, window.Warmup, window.Route, window.Section, source);
    if (!window.TrialStatus.empty())
    {
        Statement status(db, "INSERT INTO trial_field VALUES(?,?,?,?)");
        status.Insert(run, window.TrialId, "Status", window.TrialStatus);
    }
}

std::vector<Field> ReadFields(Statement& query)
{
    std::vector<Field> fields;
    while (query.Next()) fields.push_back({query.Text(0), query.Text(1)});
    return fields;
}

constexpr auto CatalogFields = R"sql(
    SELECT name,value FROM run_field WHERE run_id=? AND (
        name IN ('Mode','Profile','MapId','RouteId','RouteVersion','RouteSeconds','PaintingHoldSeconds',
            'MeasurementVersion','WarmupSeconds','RequestedOutput','Render.Display.OutputResolution','FinalStatus','StopReason','FailureReason',
            'SelectedImage','RunId','RunDate','PrimaryAdapter','MeasuredPeer','FinalMask','MinimumFps','MaximumP95ms') OR
        name LIKE 'MaskBit%' OR ((name LIKE 'Native.%' OR name LIKE 'Upscaled.%') AND
            (name LIKE '%.FPS' OR name LIKE '%.Trial' OR name LIKE '%.PassId' OR name LIKE '%.Status' OR name LIKE '%.Output'))
    ) ORDER BY rowid
)sql";
constexpr auto PassFields = R"sql(
    SELECT name,value FROM (
        SELECT name,value,rowid FROM pass_field WHERE pass_id=?1 AND name IN (
            'Render.Display.OutputResolution','Render.Display.InternalResolution','Render.Upscaler.EffectiveProvider',
            'Render.Upscaler.EffectiveQuality','Render.Display.ImageMode','EffectivePostDevice','PrimaryAdapter','Source')
        UNION ALL
        SELECT t.name,t.value,t.rowid FROM pass p
        JOIN trial_field t ON t.run_id=p.run_id AND t.trial_id=p.trial_id
        WHERE p.id=?1 AND t.name='PacketTimingRequested'
    ) ORDER BY rowid
)sql";

void WriteSaveTime(const Database& db, std::string_view run, double seconds)
{
    Statement update(db, "UPDATE run SET save_seconds=? WHERE id=?");
    update.Insert(seconds, run);
}
}

struct RunStore::Connection : Database
{
    using Database::Database;
    std::string ReferenceConditions;
    unsigned ReferenceProfile = 0;
    std::vector<BistroPlacement::ReferenceSeed> References;
};

RunStore::RunStore() = default;
RunStore::~RunStore() = default;

void RunStore::CheckBoundary() const
{
    if (_measuring) throw std::logic_error("Bistro benchmark storage accessed during a measurement");
    if (!_connection) throw std::logic_error("Bistro benchmark database is closed");
}

void RunStore::Open(const std::filesystem::path& root, std::string_view runId, const std::filesystem::path& presetAnchor)
{
    const auto start = Clock::now();
    Close();
    std::filesystem::create_directories(root);
    auto db = std::make_unique<Connection>(root, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE);
    Initialize(*db);
    Statement add(*db, "INSERT INTO run(id,preset_anchor) VALUES(?,?)");
    add.Insert(runId, presetAnchor.u8string());
    _runId = runId;
    _connection = std::move(db);
    _saveSeconds = Elapsed(start);
}

void RunStore::Close() noexcept
{
    _connection.reset();
    _measuring = false;
}

PassId RunStore::Publish(RunJournal& journal, const PassSummary& pass, const std::vector<Frame>& frames,
    SectionName sectionName, const TrialWindow* window, std::string_view conditions,
    std::string_view requestedKey, const CachedWindow* cache, Clock::time_point start)
{
    CheckBoundary();
    const auto& db = *_connection;
    Transaction transaction(db);
    WriteJournal(db, _runId, journal);
    if (window)
    {
        Statement trial(db, "INSERT OR IGNORE INTO trial VALUES(?,?)");
        trial.Insert(_runId, window->TrialId);
    }
    Statement insert(db, "INSERT INTO pass(run_id,trial_id,round,mask,mode,stage,status,section,window_begin,window_end,"
        "elapsed_seconds,frame_count,present_mean_ms,present_p95_ms,cpu_sample_count,cpu_scope_mean_ms,cpu_scope_p95_ms,window_role,partial)"
        " VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)");
    const auto write = [&](auto trial)
    {
        insert.Insert(_runId, trial, pass.Round, pass.Mask, unsigned(pass.Mode), pass.Stage, pass.Status, pass.Section,
            pass.Begin, pass.End, pass.Elapsed, pass.Present.Count, pass.Present.Mean, pass.Present.P95,
            pass.Cpu.Count, pass.Cpu.Mean, pass.Cpu.P95, unsigned(pass.Role), pass.Status != "completed" && !frames.empty());
    };
    if (window) write(window->TrialId);
    else write(nullptr);
    const PassId id = sqlite3_last_insert_rowid(db.Get());
    if (window) WriteWindow(db, _runId, *window, id);
    Statement metadata(db, "INSERT INTO pass_field VALUES(?,?,?)");
    for (const auto& field : pass.Fields) metadata.Insert(id, field.Name, field.Value);
    Statement frame(db, "INSERT INTO frame VALUES(?,?,?,?,?,?)");
    for (size_t i = 0; i < frames.size(); ++i)
    {
        const auto& sample = frames[i];
        frame.Insert(id, i + 1, sample.RouteSeconds, sectionName(sample.Section), sample.PresentIntervalMs, sample.CpuScopeMs);
    }
    if (cache)
    {
        Statement add(db, "INSERT INTO window_cache VALUES(?,?,?,?,?)");
        add.Insert(id, conditions, requestedKey, cache->Key, cache->Data);
    }
    WriteSaveTime(db, _runId, _saveSeconds + Elapsed(start));
    transaction.Commit();
    _saveSeconds += Elapsed(start);
    journal = {};
    return id;
}

void RunStore::Publish(RunJournal& journal, const TrialWindow* reused)
{
    PublishMetadata(journal, reused, std::nullopt);
}

void RunStore::PublishMetadata(RunJournal& journal, const TrialWindow* reused, std::optional<Clock::time_point> runStarted)
{
    CheckBoundary();
    const auto start = Clock::now();
    const auto& db = *_connection;
    Transaction transaction(db);
    WriteJournal(db, _runId, journal);
    if (reused) WriteWindow(db, _runId, *reused, reused->Source);
    if (!db.References.empty())
    {
        Statement remove(db, "DELETE FROM reference WHERE run_id=?");
        remove.Insert(_runId);
        Statement add(db, "INSERT INTO reference(run_id,conditions,profile,selected,pass_id,trial_id,provider,preset,"
            "output_width,output_height,render_width,render_height,fps,p95_ms,probe_frequency,probe_capture,probe_delivery,"
            "shadow_texels,shadow_section_0,shadow_section_1,shadow_section_2,shadow_section_3,shadow_section_4,shadow_section_5,shadow_section_6)"
            " VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)");
        Statement technique(db, "INSERT INTO reference_technique VALUES(?,?,?,?)");
        for (const auto& ref : db.References)
        {
            const auto& section = ref.SectionShadowTexels;
            add.Insert(_runId, db.ReferenceConditions, db.ReferenceProfile, ref.Selected, ref.PassId, ref.TrialId,
                ref.Provider, ref.Preset, ref.Output.first, ref.Output.second, ref.Render.first, ref.Render.second,
                ref.Fps, ref.P95, int(ref.ProbeFrequency), ref.ProbeCapture, ref.ProbeDelivery, ref.ShadowTexels,
                section[0], section[1], section[2], section[3], section[4], section[5], section[6]);
            const auto id = sqlite3_last_insert_rowid(db.Get());
            for (size_t i = 0; i < ref.Levels.size(); ++i)
                technique.Insert(id, i, unsigned(ref.Levels[i]), ref.Activity[i]);
        }
    }
    if (runStarted)
    {
        Statement finish(db, "UPDATE run SET save_seconds=?,elapsed_seconds=? WHERE id=?");
        // Persist the time before this commit. The in-process total also includes this commit once it returns.
        finish.Insert(_saveSeconds + Elapsed(start), Elapsed(*runStarted), _runId);
    }
    else WriteSaveTime(db, _runId, _saveSeconds + Elapsed(start));
    transaction.Commit();
    _saveSeconds += Elapsed(start);
    journal = {};
    _connection->References.clear();
}

void RunStore::Finish(RunJournal& journal, Clock::time_point runStarted)
{
    PublishMetadata(journal, nullptr, runStarted);
}

std::vector<CachedWindow> RunStore::LoadWindows(std::string_view conditions, std::string_view requestedKey)
{
    CheckBoundary();
    const auto& db = *_connection;
    Statement query(db, R"sql(
        SELECT cache.pass_id,cache.measured_key FROM window_cache cache
        JOIN pass p ON p.id=cache.pass_id
        WHERE cache.conditions=? AND cache.requested_key=? AND p.run_id<>?
        ORDER BY p.run_id DESC, cache.pass_id DESC
    )sql");
    query.Bind(conditions, requestedKey, _runId);
    Statement evidence(db, "SELECT evidence FROM window_cache WHERE pass_id=?");
    std::vector<CachedWindow> windows;
    std::set<std::string> seen;
    while (query.Next())
    {
        auto key = query.Text(1);
        if (!seen.insert(key).second) continue;
        const auto id = query.Int(0);
        evidence.Bind(id);
        if (evidence.Next()) windows.push_back({id, std::move(key), evidence.Text(0)});
        evidence.Reset();
    }
    return windows;
}

std::vector<BistroPlacement::ReferenceSeed> RunStore::LoadReferences(std::string_view conditions, unsigned profile)
{
    CheckBoundary();
    const auto& db = *_connection;
    Statement query(db, R"sql(
        SELECT id,selected,pass_id,trial_id,provider,preset,output_width,output_height,render_width,render_height,
            fps,p95_ms,probe_frequency,probe_capture,probe_delivery,shadow_texels,shadow_section_0,shadow_section_1,
            shadow_section_2,shadow_section_3,shadow_section_4,shadow_section_5,shadow_section_6,
            (SELECT value FROM pass_field WHERE pass_id=reference.pass_id AND name='Render.Wind.Algorithm' ORDER BY rowid DESC LIMIT 1)
        FROM reference WHERE conditions=? AND profile=? AND run_id<>? ORDER BY run_id,id
    )sql");
    query.Bind(conditions, profile, _runId);
    Statement techniques(db, "SELECT technique_id,level,active FROM reference_technique WHERE reference_id=? ORDER BY technique_id");
    std::vector<BistroPlacement::ReferenceSeed> result;
    while (query.Next())
    {
        auto ref = BistroPlacement::ReferenceSeed{};
        ref.Selected = query.Int(1) != 0;
        ref.PassId = query.Int(2);
        ref.TrialId = size_t(query.Int(3));
        ref.Provider = int(query.Int(4));
        ref.Preset = int(query.Int(5));
        ref.Output = {unsigned(query.Int(6)), unsigned(query.Int(7))};
        ref.Render = {unsigned(query.Int(8)), unsigned(query.Int(9))};
        ref.Fps = query.Real(10);
        ref.P95 = query.Real(11);
        const auto frequency = query.Int(12);
        if (frequency < 0 || frequency > int(BistroPlacement::Frequency::Epic)) continue;
        ref.ProbeFrequency = BistroPlacement::Frequency(frequency);
        ref.ProbeCapture = int(query.Int(13));
        ref.ProbeDelivery = int(query.Int(14));
        ref.ProjectedWind = query.Int(23) == 1;
        if (!query.IsNull(15)) ref.ShadowTexels = query.Real(15);
        for (size_t i = 0; i < ref.SectionShadowTexels.size(); ++i)
            ref.SectionShadowTexels[i] = query.Real(int(16 + i));
        techniques.Bind(query.Int(0));
        size_t count = 0;
        while (techniques.Next())
        {
            const auto level = techniques.Int(1);
            if (count >= ref.Levels.size() || techniques.Int(0) != PassId(count) ||
                level < BistroPlacement::Off || level > BistroPlacement::Epic) break;
            ref.Levels[count] = BistroPlacement::Level(level);
            ref.Activity[count++] = techniques.Int(2) != 0;
        }
        techniques.Reset();
        if (count == ref.Levels.size()) result.push_back(std::move(ref));
    }
    return result;
}

void RunStore::SaveReferences(std::string_view conditions, unsigned profile, std::vector<BistroPlacement::ReferenceSeed> refs)
{
    CheckBoundary();
    _connection->ReferenceConditions = conditions;
    _connection->ReferenceProfile = profile;
    _connection->References = std::move(refs);
}

std::vector<RunSummary> LoadHistory(const std::filesystem::path& root, std::string_view onlyRun)
{
    std::vector<RunSummary> runs;
    if (!std::filesystem::exists(root / DatabaseName)) return runs;
    Database db(root, SQLITE_OPEN_READONLY);
    CheckVersion(db);
    Statement catalog(db, "SELECT id,preset_anchor,save_seconds,COALESCE(elapsed_seconds,-1) FROM run WHERE ?='' OR id=? ORDER BY id DESC");
    catalog.Bind(onlyRun, onlyRun);
    Statement fields(db, CatalogFields);
    Statement passes(db, "SELECT id,COALESCE(trial_id,0),round,mask,mode,stage,status,section,window_begin,window_end,"
        "elapsed_seconds,frame_count,present_mean_ms,present_p95_ms,cpu_sample_count,cpu_scope_mean_ms,cpu_scope_p95_ms,window_role,partial"
        " FROM pass WHERE run_id=? ORDER BY id");
    Statement metadata(db, PassFields);
    while (catalog.Next())
    {
        RunSummary run{catalog.Text(0), catalog.Text(1), catalog.Real(2)};
        if (const double seconds = catalog.Real(3); seconds >= 0) run.ElapsedSeconds = seconds;
        fields.Bind(run.Id);
        run.Fields = ReadFields(fields);
        fields.Reset();
        passes.Bind(run.Id);
        while (passes.Next())
        {
            PassSummary pass{passes.Int(0), size_t(passes.Int(1)), unsigned(passes.Int(2)), unsigned(passes.Int(3)),
                RunMode(passes.Int(4)), passes.Text(5), passes.Text(6), passes.Text(7), passes.Real(8), passes.Real(9),
                passes.Real(10), {size_t(passes.Int(11)), passes.Real(12), passes.Real(13)},
                {size_t(passes.Int(14)), passes.Real(15), passes.Real(16)}, WindowRole(passes.Int(17)), passes.Int(18) != 0};
            metadata.Bind(pass.Id);
            pass.Fields = ReadFields(metadata);
            metadata.Reset();
            run.Passes.push_back(std::move(pass));
        }
        passes.Reset();
        runs.push_back(std::move(run));
    }
    return runs;
}

void LoadRunDetails(const std::filesystem::path& root, RunSummary& run)
{
    Database db(root, SQLITE_OPEN_READONLY);
    CheckVersion(db);
    Statement fields(db, "SELECT name,value FROM run_field WHERE run_id=? ORDER BY rowid");
    fields.Bind(run.Id);
    run.Fields = ReadFields(fields);
    if (std::none_of(run.Fields.begin(), run.Fields.end(), [](const auto& field) {
        return field.Name == "TransferCalibration.Status";
    })) run.Fields.push_back({"TransferCalibration.Status", "no calibration data recorded"});
    Statement trials(db, R"sql(
        SELECT trial_id,name,value FROM trial_field WHERE run_id=? AND (name IN (
            'Scope','Source','SourceTrial','ReconstructionFallback','ReconstructionComparison','RequestedPostDevice','EffectivePostDevice',
            'EffectivePresentDevice','PlacementPriority','MatchedTransfer','FullRouteCredit','MeanLocalShadowTexels','ParticlePopulation','OverTargetPct',
            'ComparisonRole','ComparisonEligibility','RequestedImageMode','Render.Display.ImageMode',
            'Render.Upscaler.Provider','Render.Upscaler.Quality','Render.Upscaler.EffectiveProvider',
            'Render.Upscaler.EffectiveQuality','Render.Display.OutputResolution','Render.Display.InternalResolution',
            'ReconstructionApplied','ReconstructionFrameVerified','Status','FPS','P95ms','InternalScale','SdkCheckSeconds',
            'WallSeconds','BudgetSource','LastPassId','PublicationError','CombinedFPS','CombinedP95ms','PerformanceConfirmation')
            OR name GLOB 'TransferBudget.*' OR name GLOB 'CPU.*')
        ORDER BY trial_id,rowid
    )sql");
    trials.Bind(run.Id);
    run.Trials.clear();
    while (trials.Next())
    {
        const size_t id = size_t(trials.Int(0));
        if (run.Trials.empty() || run.Trials.back().Id != id) run.Trials.push_back({id, {}});
        run.Trials.back().Fields.push_back({trials.Text(1), trials.Text(2)});
    }
    Statement times(db, "SELECT trial_id,SUM(preparation_seconds),SUM(warmup_seconds),SUM(route_seconds)"
        " FROM trial_window WHERE run_id=? GROUP BY trial_id ORDER BY trial_id");
    times.Bind(run.Id);
    auto trial = run.Trials.begin();
    while (times.Next())
    {
        const size_t id = size_t(times.Int(0));
        while (trial != run.Trials.end() && trial->Id < id) ++trial;
        if (trial != run.Trials.end() && trial->Id == id)
            trial->Timing = TrialTiming{times.Real(1), times.Real(2), times.Real(3)};
    }
    Statement reuse(db, R"sql(
        SELECT w.trial_id,w.window_index,w.pass_id,w.section FROM trial_window w
        JOIN pass p ON p.id=w.pass_id
        WHERE w.run_id=? AND p.run_id<>w.run_id ORDER BY w.trial_id,w.window_index
    )sql");
    reuse.Bind(run.Id);
    run.ReusedWindows.clear();
    while (reuse.Next())
        run.ReusedWindows.push_back({size_t(reuse.Int(0)), size_t(reuse.Int(1)), reuse.Int(2), reuse.Text(3)});
}

std::vector<Field> LoadPassDetails(const std::filesystem::path& root, PassId passId)
{
    Database db(root, SQLITE_OPEN_READONLY);
    CheckVersion(db);
    Statement query(db, "SELECT name,value FROM pass_field WHERE pass_id=? ORDER BY rowid");
    query.Bind(passId);
    return ReadFields(query);
}

std::vector<TraceFrame> LoadTrace(const std::filesystem::path& root, PassId passId)
{
    Database db(root, SQLITE_OPEN_READONLY);
    CheckVersion(db);
    Statement query(db, "SELECT route_seconds,present_ms,cpu_scope_ms,frame_index,section FROM frame"
        " WHERE pass_id=? ORDER BY frame_index");
    query.Bind(passId);
    std::vector<TraceFrame> frames;
    while (query.Next()) frames.push_back({query.Real(0), query.Real(1), query.Real(2), size_t(query.Int(3)), query.Text(4)});
    return frames;
}
}
