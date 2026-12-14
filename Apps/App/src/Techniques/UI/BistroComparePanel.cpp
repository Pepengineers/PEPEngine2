#include "BistroComparePanel.h"
#include "BistroReportValues.h"
#include "BistroIniMigration.h"
#include "BistroPlot.h"
#include "BistroBenchmarkLaunch.h"
#include "BistroPlacementSearch.h"
#include "Techniques/CloudPictureQuality.h"
#include "Common/RuntimePaths.h"
#include "Engine.Core/BenchmarkEngine.h"
#include "Engine.Core/Logging/Logger.h"
#include "Engine.RendererDX12/GDX12LocalLights.h"
#include <imgui/imgui.h>
#include <chrono>
#include <ctime>
#include <algorithm>
#include <cfloat>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <numeric>
#include <optional>
#include <shellapi.h>
#include <tuple>

namespace fs = std::filesystem;
namespace BistroReport
{

std::optional<double> Number(const std::string &s)
{
    double v;
    auto r = std::from_chars(s.data(), s.data() + s.size(), v);
    if (r.ec != std::errc{} || r.ptr != s.data() + s.size() || !std::isfinite(v)) return {};
    return v;
}

// Use the same setting names for captured values and presets.
std::string ReportSettingName(const std::string& name)
{
    if (name == "OutputResolution") return "Render.Display.OutputResolution";
    if (name == "RenderResolution") return "Render.Display.InternalResolution";
    if (name == "EffectiveUpscaler") return "Render.Upscaler.EffectiveProvider";
    if (name == "EffectiveFrameGeneration") return "Render.FrameGeneration.EffectiveProvider";
    if (name.rfind("App.", 0) != 0 && name.rfind("Render.", 0) != 0) return name;
    auto key = fs::u8path(name).wstring();
    MigrateBistroIniKey(key);
    return key.empty() ? name : fs::path(key).u8string();
}

void ReadSetting(Settings &settings, const std::string &field, const std::string &value)
{
    const auto name = ReportSettingName(field);
    static const std::array keys{"PaintingHoldSeconds", "RouteSeconds", "WarmupSeconds", "RouteVersion", "MeasurementVersion",
        "PacketTimingRequested"};
    if (name.rfind("Render.", 0) == 0 || name.rfind("App.", 0) == 0 || name.rfind("Jobs.", 0) == 0 ||
        std::find(keys.begin(), keys.end(), name) != keys.end())
        settings[name] = value;
}
const std::string& Value(const Settings& settings, const std::string& key)
{
    static const std::string empty;
    const auto it = settings.find(key);
    return it == settings.end() ? empty : it->second;
}

// Historic presets retain overrides in the database. Display the measured population once, with the technique.
void OmitMeasuredParticleOverrides(Settings& displaySettings, const Settings& fields)
{
    if (Value(fields, "ParticlePopulation").empty()) return;
    displaySettings.erase("Render.Particles.Count");
    displaySettings.erase("Render.Particles.CountScale");
}

std::string DisplayValue(const std::string& key, const std::string& value)
{
    if (value.empty()) return "--";
    if (key == "Render.Particles.Count" && value == "-1") return "Automatic (uses count scale)";
    if (value == "local") return "Local";
    if (value == "true") return "On";
    if (value == "false") return "Off";
    if (key == "Render.Upscaler.EffectiveProvider" && value == "0") return "No AA";
    auto name = key == "Render.Upscaler.EffectiveProvider" ? "Render.Upscaler.Provider" :
        key == "Render.Upscaler.EffectiveQuality" ? "Render.Upscaler.Quality" :
        key == "Render.FrameGeneration.EffectiveProvider" ? "Render.FrameGeneration.Provider" : key;
    IConsoleVariable* variable{};
    int id{};
    const auto parsed = std::from_chars(value.data(), value.data() + value.size(), id);
    if (parsed.ec != std::errc{} || parsed.ptr != value.data() + value.size()) return value;
    const auto leaf = std::string_view(key).substr(key.rfind('.') + 1);
    if ((leaf == "Adapter" || leaf == "EffectiveOwner" || leaf == "RequestedOwner") && id >= -1)
        return id == -1 ? "Scene GPU" : "GPU [" + value + "]";
    if (leaf == "EffectiveSync" || leaf == "RequestedSync")
    {
        const auto adapter = key.rfind(".Adapter.");
        if (adapter != key.npos) return DisplayValue(key.substr(0, adapter) + ".CrossSync", value);
    }
    if (key == "Render.ReflectionProbes.UpdateFrequency")
    {
        constexpr const char* budgets[]{"Snapshot only", "One face", "One probe", "Half the probes", "All probes"};
        if (id >= 0 && size_t(id) < std::size(budgets)) return budgets[id];
    }
    if (BenchmarkEngine::GetLocator().GetModule<ConsoleModule>()->TryFindConsoleVariable(fs::u8path(name).wstring(), variable))
    {
        if (variable->GetType() == EConsoleVariableType::Boolean && (id == 0 || id == 1))
            return id ? "On" : "Off";
        const auto label = variable->GetEnumValueName(id);
        if (key == "Render.CloudPicture.Quality" && id >= 0 && size_t(id) < BistroRender::CloudPictureSizes.size())
        {
            const auto [width, height] = BistroRender::CloudPictureSizes[id];
            return std::string(label) + " (" + std::to_string(width) + "x" + std::to_string(height) + ")";
        }
        if (!label.empty()) return std::string(label);
    }
    // These techniques expose integer CVars with technique-specific publication modes.
    if (key == "Render.Shadows.Sun.CrossSync" ||
        (key.rfind("Render.Shadows.Local.Page", 0) == 0 && key.size() >= 10 && key.compare(key.size() - 10, 10, ".CrossSync") == 0))
    {
        if (id == 1) return "Exact";
        if (id == 3) return "Latest completed";
    }
    if (key == "Render.AO.CrossSync" || key == "Render.Wind.CrossSync" ||
        key == "Render.Particles.CrossSync" || key == "Render.Water.CrossSync" ||
        key == "Render.Sky.SkyView.CrossSync" || key == "Render.WorldCanvas.Atrium.CrossSync" ||
        key == "Render.WorldCanvas.Terrace.CrossSync")
    {
        if (id == 0) return "Previous frame";
        if (id == 1) return "Current frame";
        if (id == 2 && (key == "Render.Water.CrossSync" || key == "Render.Particles.CrossSync")) return "Independent";
        if (id == 3 && key == "Render.Sky.SkyView.CrossSync") return "Latest completed";
        if (id == 3 && key == "Render.Particles.CrossSync") return "Latest completed (frame-driven)";
    }
    if (key == "Render.Sky.AerialPerspective.CrossSync" && id == 1) return "Current frame";
    return value;
}

std::string SettingGroup(std::string_view key)
{
    const auto root = key.find('.');
    if (root == key.npos) return "Benchmark";
    const auto end = key.rfind('.');
    if (root == end) return std::string(key.substr(0, root));
    return std::string(key.substr(root + 1, end - root - 1));
}

std::string SettingLabel(std::string_view key)
{
    if (key == "Render.Particles.Count") return "Particles / Configured count";
    if (key == "Render.Particles.CountScale") return "Particles / Automatic count scale";
    if (key == "Provider") return "Requested provider";
    if (key == "CrossSync") return "Cross-GPU synchronization";
    if (key == "Render.Display.OutputResolution") return "Output resolution";
    if (key == "Render.Display.InternalResolution") return "Internal render resolution";
    if (key == "Render.Upscaler.EffectiveProvider") return "Effective upscaler";
    if (key == "Render.FrameGeneration.EffectiveProvider") return "Effective frame generation";
    if (key == "Render.ReflectionProbes.UpdateFrequency") return "Probe update budget";
    if (key == "Render.ReflectionProbes.ShowSpheres") return "Probe debug spheres";
    for (const std::string_view prefix : {"Render.", "App."})
        if (key.substr(0, prefix.size()) == prefix) { key.remove_prefix(prefix.size()); break; }
    const auto lower = [](char c) { return c >= 'a' && c <= 'z'; };
    const auto upper = [](char c) { return c >= 'A' && c <= 'Z'; };
    std::string label;
    for (size_t i = 0; i < key.size(); ++i)
    {
        const char c = key[i];
        if (c == '.') { label += " / "; continue; }
        if (i && upper(c) && (lower(key[i - 1]) ||
            (upper(key[i - 1]) && i + 1 < key.size() && lower(key[i + 1])))) label += ' ';
        label += c;
    }
    return label;
}

static const char* Description(std::string_view label)
{
    if (label == "Average FPS" || label == "FPS")
        return "Число кадров за секунду в среднем за весь замер. Чем выше, тем чаще обновляется изображение.";
    if (label == "Mean frame time")
        return "Среднее время между кадрами. Для 60 кадров в секунду на кадр есть около 16,67 мс.";
    if (label == "P95 frame interval (ms)" || label == "P95 frame time" || label == "P95 (ms)" || label == "P95 interval (ms)")
        return "У 95% кадров интервал не превышает это значение. Помогает заметить просадки, которые скрывает средний FPS. Меньше лучше.";
    if (label.substr(0, 12) == "Frames over ")
        return "Доля кадров, которые заняли больше указанного времени. Чем она ниже, тем чаще выдерживается целевая частота кадров.";
    if (label == "CPU scope mean" || label == "CPU scope P95")
        return "Время работы процессора на измеряемом участке кадра. Среднее показывает обычную нагрузку, P95 помогает оценить задержки.";
    if (label == "Multi-GPU gain at full Low")
        return "Прирост FPS от нескольких видеокарт при всех эффектах на Low. Сравнение с одной картой при той же нагрузке отделяет ускорение от отключения эффектов.";
    if (label == "Multi-GPU gain at equal settings" || label == "FPS gain at equal quality")
        return "Изменение FPS после переноса работы при одинаковом качестве. Положительное значение показывает выигрыш от распределения работы.";
    if (label == "FPS change vs Single GPU Native")
        return "Изменение FPS относительно одной карты в исходном разрешении. На результат влияют и апскейл, и настройки эффектов.";
    if (label == "FPS change vs Single GPU Upscaled")
        return "Изменение FPS относительно одной карты с апскейлом. Различия в качестве эффектов тоже влияют на результат.";
    if (label == "Output resolution") return "Размер готового кадра на экране. Нужен для сравнения результатов при одинаковом выводе.";
    if (label == "Internal render resolution" || label == "Internal resolution")
        return "Размер кадра до апскейла. Меньше пикселей снижает нагрузку на GPU, но мелкие детали могут теряться.";
    if (label == "Reconstruction" || label == "Effective upscaler")
        return "Метод сглаживания или восстановления кадра, который реально использовался. Определяет баланс чёткости и скорости.";
    if (label == "Requested upscaler" || label == "Requested provider")
        return "Запрошенный метод восстановления кадра. Сравните с фактическим, чтобы заметить переход на запасной вариант.";
    if (label == "Dynamic props") return "Число подвижных объектов физической сцены. Помогает сравнить нагрузку на симуляцию.";
    if (label == "Particle population") return "Число частиц в эффекте. Чем их больше, тем выше нагрузка на расчёт движения и отрисовку.";
    if (label == "Status" || label == "Final confirmation" || label == "Stage status")
        return "Показывает, подтверждён ли результат и удалось ли выполнить требования выбранного режима.";
    if (label == "Technique quality") return "Уровни графических эффектов. Здесь показаны различия между сравниваемыми вариантами.";
    if (label == "GPU placement" || label == "Work by adapter")
        return "Распределение работы между видеокартами. Показывает, какие расчёты удалось перенести с основной карты.";
    if (label == "Active techniques and levels") return "Эффекты, реально работавшие в замере, и их уровни. Помогают проверить сопоставимость картинки.";
    if (label == "Post GPU" || label == "Post device") return "Карта, которая выполняет финальную обработку кадра. От неё зависит доступность методов апскейла.";
    if (label == "Present GPU") return "Карта, которая выводит готовый кадр. Если кадр собран на другой карте, его нужно передать.";
    if (label == "Trial" || label == "Anchor trial") return "Номер пробы в этом прогоне. По нему можно найти исходный замер в журнале.";
    if (label == "Previous leader") return "Лучший подтверждённый вариант перед добавлением карты. С ним сравнивают новый результат.";
    if (label == "Stage leader") return "Лучший подтверждённый вариант после проверки новой карты. Он может совпадать с предыдущим.";
    if (label == "Best measured transfer") return "Лучшее измеренное распределение работы с добавленной картой. Оно могло пройти только короткие пробы.";
    if (label == "Best confirmed transfer") return "Лучший перенос, проверенный полным маршрутом. Итоговый выбор зависит также от качества и цели режима.";
    if (label == "Final leader FPS change" || label == "Change in measured FPS from anchor")
        return "Изменение FPS относительно исходного варианта этапа. Проверьте, изменились ли вместе с ним настройки графики.";
    if (label == "Quality change") return "Какие эффекты и уровни качества изменились после добавления карты. Объясняет часть разницы в FPS.";
    if (label == "Ranking criterion" || label == "Selection" || label == "Comparison status")
        return "Основание для выбора варианта. Помогает понять, почему самый высокий FPS не всегда побеждает.";
    if (label == "Stage time" || label == "Budget remaining") return "Время поиска на этом этапе. От остатка зависит, сколько вариантов ещё можно проверить.";
    if (label == "Probe update budget") return "Как часто обновляются данные отражений. Более редкие обновления экономят время, но отражения могут запаздывать.";
    if (label == "Result") return "Итог поиска или отдельной пробы. Сравнивайте скорость вместе с качеством и статусом подтверждения.";
    if (label.substr(0, 11) == "Single GPU " || label.substr(0, 10) == "Multi-GPU ")
    {
        if (label.find(" / Low") != label.npos) return "Контрольный замер со всеми эффектами на минимальном рабочем уровне. Нужен для сравнения при одинаковых настройках.";
        if (label.find("Native") != label.npos) return "Рендер в разрешении вывода. Показывает производительность без увеличения изображения.";
        return "Кадр строится в меньшем разрешении и восстанавливается до выходного. Это уменьшает число обрабатываемых пикселей.";
    }

    // Both technique names and detailed setting paths appear in the report.
    const auto name = label.substr(0, label.find(" / "));
    if (name == "AO") return "Затенение в углах и местах соприкосновения поверхностей. Помогает увидеть глубину и контакт предметов с землёй.";
    if (name == "grass" || name == "Grass") return "Отрисовка травы. Добавляет мелкие детали на земле и влияет на нагрузку при большом числе травинок.";
    if (name == "wind" || name == "Wind") return "Расчёт ветра для движения растительности. Позволяет траве и кронам качаться согласованно.";
    if (name == "particle" || name == "Particles") return "Расчёт и отрисовка множества мелких частиц. Нужны для движущихся эффектов вроде пыли и брызг.";
    if (name == "water" || name == "Water") return "Расчёт и отрисовка водной поверхности. Передаёт движение волн и изменение бликов.";
    if (name == "volumetric clouds" || label.find("Sky / Clouds") == 0) return "Объёмные облака учитывают освещение внутри облачного слоя. Это придаёт облакам глубину.";
    if (name == "reflection probes" || name == "Reflection Probes") return "Карты окружения из нескольких точек сцены. Позволяют отражать даже объекты за пределами экрана.";
    if (name == "SSR") return "Отражения по видимой части кадра. Добавляют детали на блестящих поверхностях, пока отражаемый объект виден на экране.";
    if (name == "DoF" || name == "DOF") return "Глубина резкости размывает объекты вне фокуса камеры. Помогает выделить главный объект.";
    if (name == "motion blur" || name == "Motion Blur") return "Размытие вдоль движения объектов и камеры. Делает быстрое перемещение визуально плавнее.";
    if (name == "atmosphere" || label.find("Sky / Atmosphere") == 0) return "Рассеяние света в атмосфере. Определяет цвет неба и освещение вдали.";
    if (label.find("Sky / Aerial Perspective") == 0) return "Воздушная перспектива меняет цвет и контраст дальних объектов, чтобы передать расстояние.";
    if (name == "sky" || name == "Sky") return "Фон неба и распределение его яркости по направлениям взгляда. Формирует вид неба за объектами сцены.";
    if (name == "skin deformation" || name == "Skinning") return "Деформация модели по движению костей скелета. Нужна для анимации персонажей.";
    if (name == "HUD" || name == "Game HUD") return "Игровой интерфейс поверх кадра. Показывает информацию, которая остаётся на экране при движении камеры.";
    if (name == "canvas" || name == "World Canvas") return "Отрисовка содержимого панелей внутри трёхмерной сцены. Панели видны с учётом положения камеры.";
    if (name == "Linden" || name == "Tree") return "Детализация лип в сцене. Влияет на вид крон и стоимость отрисовки деревьев.";
    if (name == "cloud picture" || name == "Cloud Picture") return "Отдельное изображение облаков на картине внутри сцены. Его можно обновлять независимо от неба.";
    if (name == "sun shadow" || label.find("Shadows / Sun") == 0) return "Тени от солнечного света. Чем выше разрешение карты теней, тем лучше видны мелкие детали контура.";
    if (name == "local shadow" || label.find("Shadows / Local") == 0) return "Тени от локальных источников света, например фонарей. Показывают, где предметы перекрывают свет.";
    if (name == "Light Grid") return "Сетка распределяет источники света по участкам кадра, чтобы не проверять каждый источник для каждого пикселя.";
    if (name == "WBOIT") return "Смешивание прозрачных слоёв без сортировки по глубине. Упрощает отрисовку нескольких перекрывающихся поверхностей.";
    if (name == "Post") return "Финальная обработка изображения перед выводом. Объединяет эффекты и подготовку готового кадра.";
    if (name == "Upscaler") return "Восстановление изображения до размера экрана. Позволяет снизить нагрузку, сохраняя разрешение вывода.";
    return "";
}

std::string ReportHint(std::string_view label, std::string_view key)
{
    std::string text = Description(label);
    const auto field = label.substr(label.rfind('/') + 1);
    if (field == " Adapter") text += " Здесь указана видеокарта, выполняющая эту работу.";
    if (field == " Cross Sync") text += " Режим синхронизации определяет, ждёт ли одна карта свежие данные другой или использует уже готовые.";
    if (!key.empty())
    {
        if (!text.empty()) text += '\n';
        text += key;
    }
    return text;
}

std::optional<double> SettingNumber(const std::string& raw)
{
    if (raw == "true") return 1.;
    if (raw == "false") return 0.;
    return Number(raw);
}

Change SettingChange(const std::string& key, const std::string& before, const std::string& after,
                     const std::string& beforeLabel, const std::string& afterLabel)
{
    if (before.empty() || after.empty() || before == after) return Change::None;
    if (key == "Render.Particles.Count" && (before == "-1" || after == "-1")) return Change::Switched;
    if (const auto a = SettingNumber(before); a && a == SettingNumber(after)) return Change::None;
    if ((beforeLabel == "On" || beforeLabel == "Off") && (afterLabel == "On" || afterLabel == "Off"))
    {
        return afterLabel == "On" ? Change::Enabled : Change::Disabled;
    }
    const auto direction = [](double oldValue, double newValue) {
        if (oldValue == newValue) return Change::Switched;
        return oldValue < newValue ? Change::Higher : Change::Lower;
    };
    if (key == "Render.Display.OutputResolution" || key == "Render.Display.InternalResolution")
    {
        const auto pixels = [](const std::string& s) -> std::optional<double> {
            const auto split = s.find('x');
            if (split == s.npos) return {};
            const auto width = Number(s.substr(0, split)), height = Number(s.substr(split + 1));
            if (!width || !height) return {};
            return *width * *height;
        };
        const auto a = pixels(before), b = pixels(after);
        if (a && b) return direction(*a, *b);
    }
    const std::string_view name(key);
    const auto leaf = name.substr(name.rfind('.') + 1);
    if (leaf == "EffectiveOwner" || leaf == "ObservedOwner") return Change::Moved;
    if (leaf == "Quality" && key != "Render.Upscaler.Quality")
    {
        const auto rank = [](std::string_view label) {
            const auto tier = label.substr(0, label.find(' '));
            if (tier == "Off") return 0;
            if (tier == "Low") return 1;
            if (tier == "Mid" || tier == "Medium") return 2;
            if (tier == "High") return 3;
            if (tier == "Epic" || tier == "Ultra") return 4;
            return -1;
        };
        const auto a = rank(beforeLabel), b = rank(afterLabel);
        if (a >= 0 && b >= 0) return direction(a, b);
    }
    const auto endsWith = [&](std::string_view suffix) {
        return leaf.size() >= suffix.size() && leaf.substr(leaf.size() - suffix.size()) == suffix;
    };
    if (leaf == "Resolution" || leaf == "Width" || leaf == "Height" || endsWith("Count") ||
        endsWith("Samples") || endsWith("Seconds") || key == "Render.ReflectionProbes.UpdateFrequency")
    {
        const auto a = Number(before), b = Number(after);
        if (a && b) return direction(*a, *b);
    }
    return Change::Switched;
}

const char* ChangeLabel(Change change)
{
    constexpr const char* names[]{"", "Raised", "Reduced", "Enabled", "Disabled", "Moved", "Switched"};
    return names[size_t(change)];
}

bool IsPlacementDevice(std::string_view key)
{
    return key == "Render.Post.Adapter" || key == "PresentDevice";
}

ComparedField CompareField(const std::string& key, const std::string& before, const std::string& after,
    FieldKind kind, bool bothRecorded)
{
    ComparedField row{key, kind == FieldKind::Technique ? key : SettingLabel(key), {}, {}, Change::None};
    if (kind == FieldKind::Placement && IsPlacementDevice(key))
        row.Label = key == "PresentDevice" ? "Present GPU" : "Post GPU";
    if (kind == FieldKind::Technique)
        for (const auto& entry : BistroPlacement::Techniques)
            if (key == entry.Pass && entry.Quality) { row.Key = fs::path(entry.Quality).u8string(); break; }
    const auto display = [&](const std::string& raw) -> std::string {
        if (raw.empty()) return kind == FieldKind::Technique && bothRecorded ? "Inactive" : "";
        return kind == FieldKind::Metric ? raw : DisplayValue(row.Key, raw);
    };
    row.Before = display(before);
    row.After = display(after);
    if (kind != FieldKind::Metric)
        row.Delta = SettingChange(row.Key, before, after, row.Before, row.After);
    if (kind == FieldKind::Placement && row.Delta != Change::None &&
        (IsPlacementDevice(key) || key.substr(key.rfind('.') + 1) == "Adapter" || (before.front() == '[' && after.front() == '[')))
        row.Delta = Change::Moved;
    if (kind == FieldKind::Technique && bothRecorded && (before.empty() || after.empty()))
        row.Delta = before.empty() ? Change::Enabled : Change::Disabled;
    return row;
}

SettingGroups GroupSettings(const Settings& before, const Settings& after, bool compared, bool all)
{
    SettingGroups groups;
    const auto custom = std::to_string(int(BistroRender::CloudPictureQuality::Custom));
    const auto add = [&](const std::string& key) {
        if (!compared && (key == "RouteSeconds" || key == "WarmupSeconds" || key == "PaintingHoldSeconds")) return;
        if (key == "Render.CloudPicture.Width" || key == "Render.CloudPicture.Height")
        {
            const auto& a = Value(before, "Render.CloudPicture.Quality");
            const auto& b = Value(after, "Render.CloudPicture.Quality");
            if ((!a.empty() || !b.empty()) && a != custom && b != custom) return;
        }
        if (!all)
        {
            const auto& a = Value(before, key);
            const auto& b = Value(after, key);
            if (a.empty() || b.empty() || a == b) return;
            if (const auto n = SettingNumber(a); n && n == SettingNumber(b)) return;
        }
        groups[SettingGroup(key)].push_back(&key);
    };
    for (const auto& [key, value] : after) add(key);
    if (compared && all)
        for (const auto& [key, value] : before) if (!after.count(key)) add(key);
    return groups;
}

ComparedField SettingRow(const std::string& key, const Settings& before, const Settings& after)
{
    auto row = CompareField(key, Value(before, key), Value(after, key), FieldKind::Setting, true);
    if (key.size() >= 10 && key.compare(key.size() - 10, 10, ".CrossSync") == 0)
    {
        const auto adapter = key.substr(0, key.size() - 10) + ".Adapter";
        if (!row.Before.empty() && Value(before, adapter) == "-1") row.Before += " (unused locally)";
        if (!row.After.empty() && Value(after, adapter) == "-1") row.After += " (unused locally)";
    }
    return row;
}
}

using namespace BistroReport;

bool BistroComparePanel::PlacementResult::HasTechniqueDetails() const
{
    return !Techniques.empty() || !GpuSettings.empty() || !Value(Fields, "ParticlePopulation").empty();
}

bool BistroComparePanel::PlacementResult::CanCompareTechniques(const PlacementResult& other) const
{
    return (!Techniques.empty() && !other.Techniques.empty()) || (!GpuSettings.empty() && !other.GpuSettings.empty()) ||
        (!Value(Fields, "ParticlePopulation").empty() && !Value(other.Fields, "ParticlePopulation").empty());
}

std::vector<ComparedField> BistroComparePanel::PlacementResult::CompareTechniques(const PlacementResult& other, bool all) const
{
    std::vector<ComparedField> rows;
    const auto group = [&](const Values& before, const Values& after, FieldKind kind) {
        const bool both = !before.empty() && !after.empty();
        const auto add = [&](const std::string& key, const std::string& a, const std::string& b) {
            auto field = CompareField(key, a, b, kind, both);
            if (field.Delta != Change::None || (all && (kind != FieldKind::Placement || !IsPlacementDevice(key))))
                rows.push_back(std::move(field));
        };
        for (const auto& [key, value] : before) add(key, value, Value(after, key));
        for (const auto& [key, value] : after) if (!before.count(key)) add(key, {}, value);
    };
    group(GpuSettings, other.GpuSettings, FieldKind::Placement);
    group(Techniques, other.Techniques, FieldKind::Technique);
    const auto& before = Value(Fields, "ParticlePopulation");
    const auto& after = Value(other.Fields, "ParticlePopulation");
    ComparedField count{"ParticlePopulation", "Particle population", before, after, Change::None};
    const auto left = Number(before), right = Number(after);
    if (left && right && *left != *right) count.Delta = *right > *left ? Change::Higher : Change::Lower;
    if (count.Delta != Change::None || (all && (!before.empty() || !after.empty())))
        rows.push_back(std::move(count));
    return rows;
}

namespace
{
// Keep the middle column in the same place for preset, placement and history comparisons.
constexpr std::array<ImU32, 2> ComparisonColors{IM_COL32(102, 219, 178, 255), IM_COL32(248, 195, 110, 255)};

void CenterInCell(const char* text)
{
    const float spare = ImGui::GetContentRegionAvail().x - ImGui::CalcTextSize(text).x;
    if (spare > 0) ImGui::SetCursorPosX(ImGui::GetCursorPosX() + spare * .5f);
}

bool BeginComparisonTable(const char* id, const char* left, const char* middle, const char* right, bool historyColors = false)
{
    if (!ImGui::BeginTable(id, left ? 3 : 2, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH |
        ImGuiTableFlags_SizingStretchProp)) return false;
    if (left) ImGui::TableSetupColumn(left, ImGuiTableColumnFlags_WidthStretch, 1.f);
    ImGui::TableSetupColumn(middle, ImGuiTableColumnFlags_WidthStretch, 1.15f);
    ImGui::TableSetupColumn(right, ImGuiTableColumnFlags_WidthStretch, 1.25f);
    ImGui::TableNextRow(ImGuiTableRowFlags_Headers);
    if (left)
    {
        ImGui::TableNextColumn();
        if (historyColors) ImGui::PushStyleColor(ImGuiCol_Text, ComparisonColors[0]);
        ImGui::TextWrapped("%s", left);
        if (historyColors) ImGui::PopStyleColor();
    }
    ImGui::TableNextColumn();
    if (left) CenterInCell(middle);
    ImGui::TextWrapped("%s", middle);
    ImGui::TableNextColumn();
    if (historyColors) ImGui::PushStyleColor(ImGuiCol_Text, ComparisonColors[1]);
    ImGui::TextWrapped("%s", right);
    if (historyColors) ImGui::PopStyleColor();
    return true;
}

void ShowReportHint(std::string_view label, std::string_view key = {})
{
    if (!ImGui::IsItemHovered()) return;
    const auto text = ReportHint(label, key);
    if (text.empty() || !ImGui::BeginTooltip()) return;
    ImGui::PushTextWrapPos(ImGui::GetFontSize() * 24.f);
    ImGui::TextUnformatted(text.c_str());
    ImGui::PopTextWrapPos();
    ImGui::EndTooltip();
}

void ComparisonRow(const std::string& label, const std::string& before, const std::string& after,
                   Change change, std::string_view key)
{
    ImGui::TableNextRow();
    ImGui::TableNextColumn();
    if (ImGui::TableGetColumnCount() == 3)
    {
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4{.73f, .78f, .82f, 1.f});
        ImGui::TextWrapped("%s", before.empty() ? "Not recorded" : before.c_str());
        ImGui::PopStyleColor();
        ImGui::TableNextColumn();
        ImGui::TableSetBgColor(ImGuiTableBgTarget_CellBg, IM_COL32(100, 133, 147, 27));
        CenterInCell(label.c_str());
    }
    ImGui::TextWrapped("%s", label.c_str());
    ShowReportHint(label, key);
    ImGui::TableNextColumn();
    ImGui::TextWrapped("%s", after.empty() ? "Not recorded" : after.c_str());
    if (change == Change::None) return;

    struct Marker { ImWchar Glyph; const char* Arrow; };
    static constexpr Marker markers[]{
        {0, ""}, {0x2191, "\xE2\x86\x91"}, {0x2193, "\xE2\x86\x93"}, {0, ""}, {0, ""},
        {0x2192, "\xE2\x86\x92"}, {0x2194, "\xE2\x86\x94"}};
    const auto& marker = markers[size_t(change)];
    const char* arrow = marker.Glyph && ImGui::GetFont()->IsGlyphInFont(marker.Glyph) ? marker.Arrow : "";
    const auto color = change == Change::Higher ? ImVec4{.44f,.88f,.77f,1.f} :
        change == Change::Lower ? ImVec4{1.f,.78f,.47f,1.f} : ImVec4{.66f,.81f,.92f,1.f};
    BistroPlot::ContinueRowIfFits(ImGui::CalcTextSize(arrow).x + ImGui::CalcTextSize(ChangeLabel(change)).x + ImGui::GetFontSize() * .3f);
    ImGui::TextColored(color, "%s%s%s", arrow, *arrow ? " " : "", ChangeLabel(change));
}

bool BeginTimingTable(const char* id, const char* left, const char* right)
{
    if (!ImGui::BeginTable(id, 4, ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp))
        return false;
    const char* labels[]{"Metric", left, right, "Delta (B - A)"};
    for (int i = 0; i < 4; ++i)
        ImGui::TableSetupColumn(labels[i], ImGuiTableColumnFlags_WidthStretch, i == 0 ? 1.4f : 1.f);
    ImGui::TableNextRow(ImGuiTableRowFlags_Headers);
    for (int i = 0; i < 4; ++i)
    {
        ImGui::TableNextColumn();
        if (i == 1 || i == 2) ImGui::PushStyleColor(ImGuiCol_Text, ComparisonColors[i-1]);
        ImGui::TextWrapped("%s", labels[i]);
        if (i == 1 || i == 2) ImGui::PopStyleColor();
    }
    return true;
}

void MetricComparisonRow(const char* label, double before, double after, bool comparable, bool fps = false)
{
    const char* unit = fps ? "FPS" : "ms";
    char left[48]{}, right[48]{};
    if (before > 0) std::snprintf(left, sizeof(left), "%.2f %s", before, unit);
    if (after > 0) std::snprintf(right, sizeof(right), "%.2f %s", after, unit);
    ImGui::TableNextRow();
    ImGui::TableNextColumn();
    ImGui::TextWrapped("%s", label);
    ShowReportHint(label);
    ImGui::TableNextColumn();
    ImGui::TextUnformatted(*left ? left : "--");
    ImGui::TableNextColumn();
    ImGui::TextUnformatted(*right ? right : "--");
    ImGui::TableNextColumn();
    if (!comparable || before <= 0 || after <= 0)
    {
        ImGui::TextDisabled("--");
        return;
    }

    const double difference = after - before;
    char delta[96];
    std::snprintf(delta, sizeof(delta), "%+.2f %s", difference, unit);
    const bool improved = fps ? difference > 0 : difference < 0;
    const auto color = std::abs(difference) < .005 ? ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled) :
        improved ? ImVec4{.44f,.88f,.77f,1} : ImVec4{1.f,.78f,.47f,1};
    ImGui::TextColored(color, "%s", delta);
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("%+.1f%% относительно первого замера", 100. * difference / before);
}

bool ShowAllSettings(const char* title, bool canCompare)
{
    ImGui::Separator();
    const float available = ImGui::GetContentRegionAvail().x;
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(title);
    if (!canCompare) return true;
    const auto id = ImGui::GetID("all");
    auto* storage = ImGui::GetStateStorage();
    const bool all = storage->GetBool(id);
    const float filterWidth = ImGui::CalcTextSize("Changes only").x + ImGui::CalcTextSize("All settings").x +
        4.f * ImGui::GetStyle().FramePadding.x + 2.f;
    const float gap = available - ImGui::GetItemRectSize().x - filterWidth;
    if (gap >= ImGui::GetStyle().ItemSpacing.x) ImGui::SameLine(0.f, gap);
    const bool selected = BistroPlot::Choice("", "Changes only", "All settings", all);
    if (all != selected) storage->SetBool(id, selected);
    return selected;
}

void DrawSettings(const Settings& values, const Settings& before, const char* title = "Pass settings",
                  const char* resultColumn = "Measured pass", const char* leftColumn = nullptr)
{
    ImGui::PushID(title);
    const bool all = ShowAllSettings(title, leftColumn && !before.empty() && !values.empty());
    const auto groups = GroupSettings(before, values, leftColumn != nullptr, all);
    if (groups.empty()) ImGui::TextDisabled("%s", all ? "No settings recorded." : "No recorded differences.");
    else if (BeginComparisonTable(all ? "All" : "Changes", leftColumn, "Setting", resultColumn, leftColumn != nullptr))
    {
        for (const auto& [group, rows] : groups)
        {
            const auto title = SettingLabel(group);
            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);
            ImGui::TableSetBgColor(ImGuiTableBgTarget_RowBg0, IM_COL32(46, 62, 72, 255));
            if (!ImGui::TreeNodeEx(title.c_str(), ImGuiTreeNodeFlags_NoTreePushOnOpen |
                ImGuiTreeNodeFlags_SpanAllColumns | (!all || group == "Display" ? ImGuiTreeNodeFlags_DefaultOpen : 0),
                "%s (%zu)", title.c_str(), rows.size())) continue;
            for (const auto* key : rows)
            {
                const auto row = SettingRow(*key, before, values);
                ComparisonRow(row.Label, row.Before, row.After, row.Delta, row.Key);
            }
        }
        ImGui::EndTable();
    }
    ImGui::PopID();
}

std::string RunMode(const std::string &mode)
{
    if (mode == "manual_placement" || mode == "manual_run") return "Manual";
    if (mode == "multi_gpu_profiles") return "MGPU";
    if (mode == "single_gpu_profiles") return "Single GPU";
    if (mode.find("search") != mode.npos) return "Async";
    return "Unknown";
}

const char* PassModeName(BistroBenchmarkData::RunMode mode)
{
    using Mode = BistroBenchmarkData::RunMode;
    switch (mode)
    {
    case Mode::Manual: return "Manual";
    case Mode::Async: return "Async";
    case Mode::SingleGPU: return "Single GPU";
    case Mode::MultiGPU: return "MGPU";
    }
    return "Unknown";
}

using ResultsClock = std::chrono::steady_clock;

const fs::path& ResultsRoot()
{
    static const auto root = Engine::Core::GetExecutableDirectory() / "BenchmarkResults";
    return root;
}

double MillisecondsSince(ResultsClock::time_point start)
{
    return std::chrono::duration<double, std::milli>(ResultsClock::now() - start).count();
}

}

std::string BistroReport::QueueAssignments(unsigned mask, const Settings& bits)
{
    std::string text;
    for (const auto& [index, key] : bits)
    {
        unsigned bit{};
        const auto parsed = std::from_chars(index.data(), index.data() + index.size(), bit);
        if (parsed.ec != std::errc{} || parsed.ptr != index.data() + index.size() || bit >= 32) continue;
        if (!text.empty()) text += "  /  ";
        constexpr std::string_view suffix = ".AsyncCompute";
        auto name = std::string_view(key);
        if (name.size() >= suffix.size() && name.substr(name.size() - suffix.size()) == suffix)
            name.remove_suffix(suffix.size());
        text += SettingLabel(name) + (mask & (1u << bit) ? " on COMPUTE" : " on DIRECT");
    }
    return text;
}

int BistroComparePanel::Run::DisplayPass() const
{
    for (int index = int(Passes.size()) - 1; index >= 0; --index)
        if (Passes[index].Status == "completed" && Passes[index].Frames) return index;
    return int(Passes.size()) - 1;
}

BistroComparePanel::Values BistroComparePanel::Run::FinalQueueSettings() const
{
    Values queues;
    unsigned mask{};
    if (std::from_chars(FinalMask.data(), FinalMask.data() + FinalMask.size(), mask).ec == std::errc{})
        for (unsigned bit = 0; bit < 32; ++bit)
            if (const auto& name = Value(MaskBits, std::to_string(bit)); !name.empty())
                queues[name] = mask & (1u << bit) ? "true" : "false";
    return queues;
}

void BistroComparePanel::ReadRunFields(Run& run, const BistroBenchmarkData::RunSummary& data)
{
    const auto previousFps = run.SummaryFps;
    run.PlacementStages.clear();
    run.ReconstructionOwners.clear();
    run.ReconstructionTrials.clear();
    run.TransferCalibration.clear();
    run.ReconstructionTimes.clear();
    run.ReconstructionDiscovery.clear();
    run.Reconstructions.clear();
    run.Winners = {};
    run.MeasuredPeers.clear();
    run.IntegratedProcessors.clear();
    Values adapterLabels;
    for (const auto& [key, value] : data.Fields)
    {
        if (key == "Mode")
        {
            run.Mode = RunMode(value);
            if (value == "manual_search") run.DisplayMode = "Manual queue search";
            if (value == "automatic_search") run.DisplayMode = "Automatic queue search";
            if (value == "exhaustive_search") run.DisplayMode = "Exhaustive queue search";
        }
        else if (key == "Profile")
            run.Profile = value;
        else if (key == "MapId") run.MapId = value;
        else if (key == "RunDate") run.RunDate = value;
        else if (key == "MeasuredPeer" && !value.empty()) run.MeasuredPeers.insert(value);
        else if (constexpr std::string_view prefix = "IntegratedAdapter."; key.rfind(prefix, 0) == 0)
            run.IntegratedProcessors[key.substr(prefix.size())] = value;
        else if (key == "RequestedOutput") run.Output = value;
        else if (key == "ProcessorModel" || key == "MemoryMiB") run.Settings[key] = value;
        else if (key == "PrimaryAdapter")
        {
            adapterLabels["-1"] = value;
            run.Settings[key] = value;
        }
        else if (key == "EligiblePeer")
        {
            // The report labels each GPU as "[DXGI hardware index] model".
            const auto end = value.find(']');
            if (!value.empty() && value.front() == '[' && end != value.npos)
                adapterLabels[value.substr(1, end - 1)] = value;
        }
        else if (key.rfind("TransferCalibration.", 0) == 0)
            run.TransferCalibration.push_back({key.substr(std::string_view("TransferCalibration.").size()), value});
        else if (key == "BaseBudgetSeconds") run.BaseBudget = Number(value);
        else if (key == "AddedFullRouteSeconds") run.AddedRoutes = Number(value);
        else if (key == "ReconstructionBudgetSeconds") run.ReconstructionBudget = Number(value);
        else if (key.rfind("ReconstructionOwner.", 0) == 0)
        {
            constexpr auto start = std::string_view("ReconstructionOwner.").size();
            const auto dot = key.find('.', start);
            if (dot != key.npos) run.ReconstructionOwners[key.substr(start, dot - start)][key.substr(dot + 1)] = value;
        }
        else if (key == "BudgetSeconds") run.Budget = Number(value);
        else if (key.rfind("PlacementStage.", 0) == 0)
        {
            constexpr auto start = std::string_view("PlacementStage.").size();
            const auto dot = key.find('.', start);
            if (dot == key.npos) continue;
            unsigned index{};
            const auto parsed = std::from_chars(key.data() + start, key.data() + dot, index);
            if (parsed.ec == std::errc{} && parsed.ptr == key.data() + dot)
                run.PlacementStages[index][key.substr(dot + 1)] = value;
        }
        else if (key.size() > 14 && key.rfind("SearchPhase.", 0) == 0 && key[12] >= '0' && key[12] <= '3' && key[13] == '.')
        {
            auto& budget = run.Phases[key[12] - '0'];
            const auto field = key.substr(14);
            if (field == "BaseSeconds") budget.Base = Number(value);
            else if (field == "AddedFullRouteSeconds") budget.Added = Number(value);
            else if (field == "BudgetSeconds") budget.Total = Number(value);
        }
        else if (key.rfind("ReconstructionComparison.", 0) == 0)
        {
            constexpr auto start = std::string_view("ReconstructionComparison.").size();
            const auto dot = key.find('.', start);
            if (dot == key.npos) continue;
            const auto id = Number(key.substr(start, dot - start));
            if (!id || *id < 1 || *id > UINT32_MAX || *id != std::floor(*id)) continue;
            auto& group = run.Reconstructions[unsigned(*id)];
            const auto name = key.substr(dot + 1);
            if (name == "Mode") group.Mode = value;
            else if (name == "Status") group.Status = value;
            else if (name == "Owner") group.Owner = value;
            else if (name == "SkippedBudget" || name == "UnavailablePreset")
            {
                const auto split = value.find(' ');
                group.Skipped.push_back(DisplayValue("Render.Upscaler.Provider", value.substr(0, split)) +
                    (split == value.npos ? std::string{} : value.substr(split)) +
                    (name == "SkippedBudget" ? " / budget" : " / unavailable"));
            }
            else if (name == "Participant")
            {
                const auto split = value.find(' ');
                const auto trial = value.substr(0, split);
                group.Participants.push_back(trial);
                if (split != value.npos) run.ReconstructionTrials[trial]["Render.Upscaler.Provider"] = value.substr(split + 1);
            }
            else if (name == "WinningTrial") group.Winner = value;
        }
        else if (key == "MinimumFps") run.MinimumFps = Number(value);
        else if (key == "MaximumP95ms") run.MaximumP95 = Number(value);
        else if (key == "TargetFps") run.TargetFps = Number(value);
        else if (key == "RouteId") run.RouteId = value;
        else if (key == "FinalStatus") run.FinalStatus = value;
        else if (key == "SelectedImage") run.SelectedImage = value;
        else if (key == "StopReason") run.StopReason = value;
        else if (key == "FailureReason") run.FailureReason = value;
        else if (key == "PresetSaveSeconds") run.PresetSaveSeconds = Number(value);
        else if (key == "FinalMask" || key == "FastestMask")
        {
            const auto mask = Number(value);
            if (mask && *mask >= 0 && *mask <= UINT32_MAX && *mask == std::floor(*mask))
                (key == "FinalMask" ? run.FinalMask : run.FastestMask) = std::to_string(uint32_t(*mask));
        }
        else if (key == "MultiGPU.Reason") run.NoMultiGPUReason = value;
        else if (key.rfind("MaskBit", 0) == 0) run.MaskBits[key.substr(7)] = ReportSettingName(value);
        else if (key.rfind("Native.", 0) == 0 || key.rfind("Upscaled.", 0) == 0)
        {
            const bool upscaled = key.front() == 'U';
            const auto prefix = (upscaled ? "Upscaled." : "Native.") + run.Profile + ".";
            if (key.rfind(prefix, 0) != 0) continue;
            const auto field = key.substr(prefix.size());
            auto& winner = run.Winners[upscaled];
            const bool splitPlacement = field.rfind("SingleGPU.", 0) == 0 || field.rfind("MultiGPU.", 0) == 0;
            const bool low = field.rfind("LowSingle.", 0) == 0 || field.rfind("LowMulti.", 0) == 0;
            auto& placement = low ? winner.Low[field[3] == 'M'] :
                splitPlacement ? winner.Placements[field.front() == 'M'] : static_cast<PlacementResult&>(winner);
            const auto key = splitPlacement || low ? field.substr(field.find('.') + 1) : field;
            if (key.rfind("Preset.", 0) == 0) placement.Settings[ReportSettingName(key.substr(7))] = value;
            else if (key == "Technique")
            {
                const auto split = value.find('=');
                if (split != value.npos) placement.Techniques[value.substr(0, split)] = value.substr(split + 1);
            }
            else if (const auto dot = key.rfind('.'); dot != key.npos && key.compare(dot, key.npos, ".EffectiveOwner") == 0)
            {
                const auto& label = Value(adapterLabels, value);
                placement.GpuSettings[ReportSettingName(key.substr(0, dot))] = label.empty() ? value : label;
            }
            else if (dot != key.npos && key.compare(dot, key.npos, ".Effective") == 0)
                placement.GpuSettings[ReportSettingName(key.substr(0, dot))] = value;
            else if (key.find('.') == key.npos || key.rfind("CPU.", 0) == 0) placement.Fields[key] = value;
        }
        else ReadSetting(run.Settings, key, value);
    }
    for (auto& winner : run.Winners)
    {
        for (auto* result : {static_cast<PlacementResult*>(&winner), &winner.Placements[0], &winner.Placements[1],
            &winner.Low[0], &winner.Low[1]})
        {
            OmitMeasuredParticleOverrides(result->Settings, result->Fields);
            if (const auto& post = Value(result->Fields, "PostDevice"); !post.empty())
                result->GpuSettings["Render.Post.Adapter"] = post;
            if (const auto& present = Value(result->Fields, "PresentDevice"); !present.empty())
                result->GpuSettings["PresentDevice"] = present;
        }
    }
    for (const auto& trial : data.Trials)
    {
        const auto id = std::to_string(trial.Id);
        if (trial.Timing) run.ReconstructionTimes.emplace(id, *trial.Timing);
        auto& fields = run.ReconstructionTrials[id];
        for (const auto& [key, value] : trial.Fields) fields[key] = value;
        if (run.Mode == "Manual" && !Value(fields, "ReconstructionFallback").empty())
            run.ManualReconstructionFallback = Value(fields, "ReconstructionFallback");
        if (Value(fields, "Scope") != "image mode discovery") continue;
        constexpr auto quality = "Render.Upscaler.Quality";
        const auto& device = Value(fields, "RequestedPostDevice");
        const auto& preset = Value(fields, quality);
        auto& group = run.ReconstructionDiscovery[{device, preset}];
        group.Mode = (device.empty() ? "Post device unavailable" : device) + " / " +
            (preset.empty() ? "Mode unavailable" : DisplayValue(quality, preset));
        group.Participants.push_back(id);
    }
    for (auto& entry : run.ReconstructionDiscovery)
    {
        auto& group = entry.second;
        const auto verified = std::count_if(group.Participants.begin(), group.Participants.end(), [&](const auto& id) {
            const auto& fields = run.ReconstructionTrials.at(id);
            if (const auto flag = fields.find("ReconstructionFrameVerified"); flag != fields.end())
                return flag->second == "true";
            const auto& status = Value(fields, "Status");
            return status == "available" || status == "working frame";
        });
        group.Status = std::to_string(verified) + " of " + std::to_string(group.Participants.size()) + " verified";
    }
    if (run.DisplayMode.empty()) run.DisplayMode = run.Profile.empty() ? run.Mode : run.Profile + " search";
    const auto& native = run.Winners[0].Fields;
    const auto& upscaled = run.Winners[1].Fields;
    const Settings* selected = nullptr;
    if (run.SelectedImage == "Native" || (run.SelectedImage.empty() && Value(upscaled, "Trial").empty()))
        selected = &native;
    else if (run.SelectedImage == "Upscaled" || (run.SelectedImage.empty() && Value(native, "Trial").empty()))
        selected = &upscaled;
    if (selected && !Value(*selected, "Trial").empty())
    {
        run.SummaryFps = Number(Value(*selected, "FPS"));
        if (run.Output.empty()) run.Output = Value(*selected, "Output");
    }
    if (!run.SummaryFps) run.SummaryFps = previousFps;
    if (run.Output.empty()) run.Output = Value(run.Settings, "Render.Display.OutputResolution");
}

void BistroComparePanel::LinkWinners(Run& run) const
{
    for (auto& winner : run.Winners)
    {
        for (auto* result : {static_cast<PlacementResult*>(&winner), &winner.Placements[0], &winner.Placements[1],
            &winner.Low[0], &winner.Low[1]})
        {
            if (!result->Confirmed()) continue;
            std::int64_t id{};
            const auto& value = Value(result->Fields, "PassId");
            const auto parsed = std::from_chars(value.data(), value.data() + value.size(), id);
            if (parsed.ec != std::errc{} || parsed.ptr != value.data() + value.size()) continue;
            const auto pass = _passLocations.find(id);
            if (pass != _passLocations.end())
                std::tie(result->RunIndex, result->PassIndex) = pass->second;
        }
    }
}

void BistroComparePanel::LoadRunDetails(Run& run)
{
    if (run.DetailsLoaded) return;
    run.DetailsLoaded = true;
    try
    {
        BistroBenchmarkData::RunSummary data{};
        data.Id = run.Id;
        BistroBenchmarkData::LoadRunDetails(ResultsRoot(), data);
        run.ReusedWindows = std::move(data.ReusedWindows);
        ReadRunFields(run, data);
        LinkWinners(run);
    }
    catch (const std::exception& e) { run.DetailsError = e.what(); }
}

int BistroComparePanel::Run::QueuePass(std::string& queueSummary) const
{
    const bool applied = !FinalMask.empty();
    const auto& field = applied ? FinalMask : FastestMask;
    unsigned mask{};
    std::from_chars(field.data(), field.data() + field.size(), mask);
    int matching = -1;
    if (StopReason != "cancelled" && StopReason != "error")
        for (int i = 0; i < int(Passes.size()); ++i)
            if (Passes[i].Status == "completed" && Passes[i].Range.Section == "Full route" && Passes[i].Mask == mask)
                matching = i;
    const auto queues = QueueAssignments(mask, MaskBits);
    if (!queues.empty())
    {
        queueSummary = (applied ? "Final queues   " : "Fastest measured queues   ") + queues;
    }
    return matching;
}

// Use a fresh panel restricted to the just-committed run. Cached source passes
// from other runs must never cause another participant's traces to be exported.
std::string BistroComparePanel::ExportCompleted(std::string_view runId)
{
    if (runId.empty()) return {};
    Refresh(runId);
    if (_runs.size() != 1) throw std::runtime_error("Missing completed run");
    auto& run = _runs.front();
    LoadRunDetails(run);
    if (!run.Elapsed || run.FinalStatus == "invalid measurement" || !run.FailureReason.empty()) return {};

    const Winner* placement = nullptr;
    int pass = run.DisplayPass();
    std::string queues;
    if (!run.Profile.empty())
    {
        const int chosen = run.SelectedImage == "Upscaled" ? 1 : 0;
        placement = &run.Winners[run.Winners[chosen].Available() ? chosen : 1 - chosen];
        pass = placement->Confirmed() ? placement->PassIndex : -1;
    }
    else if (!run.FinalMask.empty() || !run.FastestMask.empty())
    {
        const int matched = run.QueuePass(queues);
        if (matched >= 0) pass = matched;
    }
    Selection selected;
    Select(selected, 0, pass);
    LoadPassDetails(selected);
    std::string page;
    ExportHtml(ResultsRoot() / "Exports", 0, placement, selected, false, queues, &page);
    return page;
}

void BistroComparePanel::Refresh(std::string_view onlyRun)
{
    const auto started = ResultsClock::now();
    std::vector<BistroBenchmarkData::RunSummary> history;
    _notice.clear();
    try { history = BistroBenchmarkData::LoadHistory(ResultsRoot(), onlyRun); }
    catch (const std::exception& e)
    {
        _notice = e.what();
        return;
    }
    _runs.clear();
    _passLocations.clear();
    _filterOptions = {};
    _placementPasses = {};
    _lastPass = {};
    _drawnCard.clear();
    for (const auto& data : history)
    {
        Run run;
        run.Id = data.Id;
        run.PresetAnchor = fs::u8path(data.PresetAnchor);
        run.SaveSeconds = data.SaveSeconds;
        run.Elapsed = data.ElapsedSeconds;
        ReadRunFields(run, data);
        const auto map = std::find_if(std::begin(BistroRun::Maps), std::end(BistroRun::Maps),
            [&](const auto& entry) { return run.MapId == entry.Id; });
        run.MapName = map == std::end(BistroRun::Maps) ? run.MapId : map->Name;
        run.Timestamp = run.Id;
        const auto dash = run.Id.find('-');
        long long ticks{};
        if (dash != run.Id.npos && std::from_chars(run.Id.data(), run.Id.data() + dash, ticks).ec == std::errc{})
        {
            const auto time = std::chrono::system_clock::to_time_t(
                std::chrono::system_clock::time_point(std::chrono::system_clock::duration(ticks)));
            std::tm local{};
            char date[32];
            if (localtime_s(&local, &time) == 0 && std::strftime(date, sizeof(date), "%Y-%m-%d %H:%M:%S", &local))
                run.Timestamp = date;
        }
        run.Label = run.MapName + " / " + run.DisplayMode + "  |  " + run.Timestamp;
        if (!run.FinalStatus.empty()) run.Label += "  |  " + run.FinalStatus;
        run.Passes.reserve(data.Passes.size());
        for (const auto& source : data.Passes)
        {
            Pass pass{};
            pass.Id = source.Id;
            pass.Status = source.Status;
            pass.Mode = PassModeName(source.Mode);
            pass.Label = "Pass " + std::to_string(run.Passes.size() + 1);
            for (const auto& [key, value] : source.Fields)
            {
                ReadSetting(pass.Settings, key, value);
                if (key == "PrimaryAdapter" || key == "Source")
                    pass.Settings[key] = value;
            }
            auto purpose = Value(pass.Settings, "Source");
            if (purpose.empty()) purpose = source.Stage;
            if (!purpose.empty()) pass.Label += " / " + purpose;
            if (!source.Section.empty() && source.Section != purpose) pass.Label += " / " + source.Section;
            const auto& provider = Value(pass.Settings, "Render.Upscaler.EffectiveProvider");
            if (!provider.empty())
                pass.Label += " / " + DisplayValue("Render.Upscaler.EffectiveProvider", provider);
            const auto& imageMode = Value(pass.Settings, "Render.Display.ImageMode");
            if (imageMode == "Native AA") pass.Label += " / Native AA";
            const auto& primary = Value(pass.Settings, "PrimaryAdapter");
            const auto& adapter = primary.empty() ? Value(run.Settings, "PrimaryAdapter") : primary;
            if (!adapter.empty()) pass.Label += " / " + adapter;
            if (source.Partial) pass.Label += " / partial";
            if (source.Status != "completed") pass.Label += " / " + source.Status;
            pass.Range = {source.Begin, source.End, source.Section};
            pass.Frames = source.Present.Count;
            if (source.Present.Mean > 0) pass.Timing = {1000. / source.Present.Mean, source.Present.P95};
            pass.CpuMeanMs = source.Cpu.Count ? source.Cpu.Mean : -1;
            pass.CpuP95Ms = source.Cpu.Count ? source.Cpu.P95 : -1;
            pass.Mask = source.Mask;
            pass.AfterRender = source.Mode == BistroBenchmarkData::RunMode::Async;
            pass.Partial = source.Partial;
            run.Passes.push_back(std::move(pass));
        }
        if (run.Mode == "Manual" && !run.Passes.empty())
        {
            const auto& pass = run.Passes[run.DisplayPass()];
            if (pass.Status == "completed" && pass.Timing.Fps > 0) run.SummaryFps = pass.Timing.Fps;
        }
        _runs.push_back(std::move(run));
    }
    for (int r = 0; r < int(_runs.size()); ++r)
    {
        const auto& run = _runs[r];
        _filterOptions[0].push_back(run.MapName);
        _filterOptions[1].push_back(run.DisplayMode);
        if (!run.Output.empty()) _filterOptions[2].push_back(run.Output);
        for (int p = 0; p < int(run.Passes.size()); ++p)
            _passLocations.emplace(run.Passes[p].Id, std::pair{r, p});
    }
    for (auto& options : _filterOptions)
    {
        std::sort(options.begin(), options.end());
        options.erase(std::unique(options.begin(), options.end()), options.end());
    }
    for (auto& run : _runs) LinkWinners(run);
    for (auto& selection : _selected)
    {
        const auto id = selection.PassId;
        const auto runId = selection.RunId;
        const auto pass = _passLocations.find(id);
        if (pass != _passLocations.end())
            Select(selection, pass->second.first, pass->second.second);
        else
        {
            const auto run = std::find_if(_runs.begin(), _runs.end(), [&](const Run& entry) { return entry.Id == runId; });
            Select(selection, run == _runs.end() ? -1 : int(run - _runs.begin()), -1);
            selection.PassId = id;
            selection.RunId = runId;
            if (id) selection.Error = "The selected pass is no longer in the benchmark history.";
        }
    }
    _historyReadMs = MillisecondsSince(started);
    _historyDrawPending = true;
}

namespace
{
template<class Iterator, class Bucket, class Emit>
void ForEachBucketExtrema(Iterator first, Iterator last, Bucket bucket, Emit emit)
{
    while (first != last)
    {
        auto lo = first, hi = first;
        const int column = bucket(*first++);
        for (; first != last && bucket(*first) == column; ++first)
        {
            if (first->IntervalMs < lo->IntervalMs) lo = first;
            if (first->IntervalMs > hi->IntervalMs) hi = first;
        }
        emit(std::min(lo, hi));
        if (lo != hi) emit(std::max(lo, hi));
    }
}
}

void BistroComparePanel::Select(Selection& selection, int run, int pass)
{
    selection = {};
    selection.RunIndex = run;
    selection.PassIndex = pass;
    if (run < 0)
    {
        selection.Error = "Choose a recorded run.";
        return;
    }
    const auto& r = _runs[run];
    selection.RunId = r.Id;
    if (pass < 0)
    {
        selection.Error = "This result has no recorded pass.";
        return;
    }
    const auto& measured = r.Passes[pass];
    selection.PassId = measured.Id;
    selection.Mode = measured.Mode;
    selection.Status = measured.Status;
    selection.Range = measured.Range;
    selection.AfterRender = measured.AfterRender;
    selection.FrameCount = measured.Frames;
    selection.Timing = measured.Timing;
    selection.ScopeMeanMs = measured.CpuMeanMs;
    selection.ScopeP95Ms = measured.CpuP95Ms;
    for (const auto* key : {"RouteVersion", "RouteSeconds", "PaintingHoldSeconds", "WarmupSeconds", "MeasurementVersion"})
        if (const auto& value = Value(r.Settings, key); !value.empty())
            selection.Settings[key] = value;
    selection.Settings["MapId"] = r.MapId;
    selection.Settings["RouteId"] = r.RouteId;
    if (!measured.Frames)
        selection.Error = "No frame trace was recorded for this pass (" + measured.Status + ").";
    for (const auto& [name, value] : measured.Settings)
        if (name != "RouteSeconds" && name != "WarmupSeconds") ReadSetting(selection.Settings, name, value);
}

void BistroComparePanel::LoadPassDetails(Selection& selection)
{
    if (selection.DetailsLoaded || !selection.PassId || selection.PassIndex < 0) return;
    selection.DetailsLoaded = true;
    try
    {
        for (const auto& [name, value] : BistroBenchmarkData::LoadPassDetails(ResultsRoot(), selection.PassId))
        {
            if (name == "PreparationSeconds") selection.PreparationSeconds = Number(value);
            else if (name == "WarmupSeconds") selection.WarmupSeconds = Number(value);
            else if (name == "RouteSeconds") selection.RouteSeconds = Number(value);
            else if (name == "ReplayScene") selection.ReplayScene = value;
            else ReadSetting(selection.Settings, name, value);
            if (name == "ActiveTechniqueLevel")
            {
                const auto split = value.find('=');
                if (split != value.npos) selection.Observed.Techniques[value.substr(0, split)] = value.substr(split + 1);
            }
            else if (name == "ParticlePopulation") selection.Observed.Fields[name] = value;
            else if ((name.size() >= 7 && name.compare(name.size() - 7, 7, "Adapter") == 0) ||
                name == "Skinning" || name.rfind("Probe ", 0) == 0 || name.rfind("Local shadow page ", 0) == 0 ||
                name.rfind("CSM ", 0) == 0)
            {
                if (value.empty() || value.front() != '[') continue;
                auto& owners = selection.Observed.GpuSettings[name];
                if (!owners.empty()) owners += ", ";
                owners += value;
            }
        }
        OmitMeasuredParticleOverrides(selection.Settings, selection.Observed.Fields);
        if (selection.Mode == "Async")
        {
            const auto& run = _runs[selection.RunIndex];
            const auto mask = run.Passes[selection.PassIndex].Mask;
            for (unsigned bit = 0; bit < 32; ++bit)
                if (const auto& name = Value(run.MaskBits, std::to_string(bit)); !name.empty())
                    selection.Settings[name] = mask & (1u << bit) ? "true" : "false";
        }
    }
    catch (const std::exception& e) { selection.DetailsError = e.what(); }
}

void BistroComparePanel::LoadTrace(Selection& s)
{
    if (s.TraceLoaded || !s.FrameCount || !s.Error.empty()) return;
    s.TraceLoaded = true;
    try
    {
        auto frames = BistroBenchmarkData::LoadTrace(ResultsRoot(), s.PassId);
        _traceRowsRead += frames.size();
        if (frames.size() != s.FrameCount)
        {
            s.Error = "The stored trace is missing frames for pass " + std::to_string(s.PassId) + ".";
            return;
        }
        s.Samples.reserve(frames.size());
        for (auto& frame : frames)
        {
            if (!std::isfinite(frame.RouteSeconds) || !std::isfinite(frame.IntervalMs) || frame.IntervalMs <= 0 ||
                (!s.Samples.empty() && frame.RouteSeconds < s.Samples.back().RouteSeconds))
            {
                s.Samples.clear();
                s.Error = "Invalid frame timing in pass " + std::to_string(s.PassId) + ".";
                return;
            }
            s.MaxMs = std::max(s.MaxMs, frame.IntervalMs);
            s.MaxFps = std::max(s.MaxFps, 1000 / frame.IntervalMs);
            s.Samples.push_back({frame.RouteSeconds, frame.IntervalMs, frame.CpuMs, frame.Number, std::move(frame.Section)});
        }
        const double start = s.Samples.front().RouteSeconds;
        const double span = std::max(.001, s.Samples.back().RouteSeconds - start);
        const auto bin = [&](const auto& sample) { return int(512 * (sample.RouteSeconds - start) / span); };
        ForEachBucketExtrema(s.Samples.begin(), s.Samples.end(), bin,
            [&](auto it) { s.Trace.push_back(size_t(it - s.Samples.begin())); });
    }
    catch (const std::exception& e)
    {
        s.Samples.clear();
        s.Error = e.what();
    }
}

namespace
{
constexpr float LineSampleWidthEm = 1.65f;

enum class ChartIcon { Expand, ZoomIn, ZoomOut, Reset, Help, Close };

bool ChartButton(const char* label, ChartIcon icon, float size = 0.f)
{
    if (size == 0.f) size = ImGui::GetFrameHeight();
    ImGui::PushID(static_cast<int>(icon));
    const bool pressed = ImGui::Button("##chart tool", {size, size});
    const auto min = ImGui::GetItemRectMin();
    const ImVec2 center{min.x + .5f * size, min.y + .5f * size};
    const auto color = ImGui::GetColorU32(ImGuiCol_CheckMark);
    const float stroke = std::max(1.f, .055f * size);
    auto* draw = ImGui::GetWindowDrawList();
    if (icon == ChartIcon::Expand)
    {
        const float radius = .23f * size, arm = .17f * size;
        for (float dx : {-1.f, 1.f})
            for (float dy : {-1.f, 1.f})
            {
                const ImVec2 corner{center.x + dx * radius, center.y + dy * radius};
                const ImVec2 path[]{{corner.x - dx * arm, corner.y}, corner, {corner.x, corner.y - dy * arm}};
                draw->AddPolyline(path, 3, color, ImDrawFlags_None, stroke);
            }
    }
    else if (icon == ChartIcon::ZoomIn || icon == ChartIcon::ZoomOut)
    {
        const ImVec2 lens{center.x - .05f * size, center.y - .05f * size};
        const float arm = .075f * size;
        draw->AddCircle(lens, .16f * size, color, 0, stroke);
        draw->AddLine({lens.x + .12f * size, lens.y + .12f * size}, {center.x + .23f * size, center.y + .23f * size}, color, stroke);
        draw->AddLine({lens.x - arm, lens.y}, {lens.x + arm, lens.y}, color, stroke);
        if (icon == ChartIcon::ZoomIn)
            draw->AddLine({lens.x, lens.y - arm}, {lens.x, lens.y + arm}, color, stroke);
    }
    else if (icon == ChartIcon::Reset)
    {
        const float r = .19f * size;
        draw->PathArcTo(center, r, -.7f, 4.43f);
        draw->PathStroke(color, 0, stroke);
        const ImVec2 tip{center.x + r * std::cos(4.43f), center.y + r * std::sin(4.43f)};
        const ImVec2 arrow[]{{tip.x - .11f * size, tip.y - .07f * size}, tip, {tip.x - .025f * size, tip.y + .12f * size}};
        draw->AddPolyline(arrow, 3, color, 0, stroke);
    }
    else if (icon == ChartIcon::Help)
    {
        draw->AddCircle(center, .23f * size, color, 0, stroke);
        const ImVec2 hook{center.x, center.y - .08f * size};
        draw->PathArcTo(hook, .075f * size, 3.3f, 7.85f, 12);
        draw->PathStroke(color, 0, stroke);
        draw->AddCircleFilled({center.x, center.y + .115f * size}, .028f * size, color);
    }
    else if (icon == ChartIcon::Close)
    {
        const float radius = .15f * size;
        draw->AddLine({center.x - radius, center.y - radius}, {center.x + radius, center.y + radius}, color, stroke);
        draw->AddLine({center.x - radius, center.y + radius}, {center.x + radius, center.y - radius}, color, stroke);
    }
    if (ImGui::IsItemFocused() && ImGui::GetIO().NavVisible) ImGui::SetTooltip("%s", label);
    else ImGui::SetItemTooltip("%s", label);
    ImGui::PopID();
    return pressed;
}

void RightAlignAfterItem(float width)
{
    const float right = ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x;
    BistroPlot::ContinueRowIfFits(width);
    const auto pos = ImGui::GetCursorScreenPos();
    ImGui::SetCursorScreenPos({std::max(pos.x, right - width), pos.y});
}

void DrawLineSample(ImU32 color, bool dashed, float height)
{
    const float em = ImGui::GetFontSize();
    const float width = LineSampleWidthEm * em;
    const ImVec2 origin = ImGui::GetCursorScreenPos();
    const float y = origin.y + height * .5f;
    auto* draw = ImGui::GetWindowDrawList();
    if (dashed)
    {
        draw->AddLine({origin.x, y}, {origin.x + .65f * em, y}, color, .16f * em);
        draw->AddLine({origin.x + em, y}, {origin.x + width, y}, color, .16f * em);
    }
    else
        draw->AddLine({origin.x, y}, {origin.x + width, y}, color, .16f * em);
    ImGui::Dummy({width, height});
    ImGui::SameLine();
}

void DrawSeriesLabel(size_t index, const char* label)
{
    const auto color = ComparisonColors[index];
    DrawLineSample(color, index == 1, ImGui::GetFrameHeight());
    ImGui::AlignTextToFramePadding();
    ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(color), "%c   %s", index ? 'B' : 'A', label);
}
}

void BistroComparePanel::DrawSelection(Selection &s, size_t index)
{
    const auto previous = std::pair{s.RunIndex, s.PassIndex};
    ImGui::PushID(int(index));
    DrawSeriesLabel(index, index ? "Comparison" : "Reference");
    if (s.PassIndex >= 0)
    {
        RightAlignAfterItem(ImGui::CalcTextSize("Details").x + 2.f * ImGui::GetStyle().FramePadding.x);
        if (ImGui::Button("Details")) ImGui::OpenPopup("Pass details");
    }
    int r = s.RunIndex;
    ImGui::SetNextItemWidth(-1);
    if (ImGui::BeginCombo("##run", r >= 0 ? _runs[r].Label.c_str() : index ? "Choose comparison run" : "Choose reference run"))
    {
        for (int i = 0; i < int(_runs.size()); ++i)
        {
            ImGui::PushID(i);
            if (ImGui::Selectable(_runs[i].Label.c_str(), r == i) && r != i)
                Select(s, i, _runs[i].DisplayPass());
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", _runs[i].Id.c_str());
            ImGui::PopID();
        }
        ImGui::EndCombo();
    }
    r = s.RunIndex;
    if (r >= 0)
    {
        const auto &passes = _runs[r].Passes;
        ImGui::SetNextItemWidth(-1);
        if (ImGui::BeginCombo("##pass", s.PassIndex < 0 ? "Choose a pass" : passes[s.PassIndex].Label.c_str()))
        {
            for (int i = int(passes.size()) - 1; i >= 0; --i)
                {
                ImGui::PushID(i);
                if (ImGui::Selectable(passes[i].Label.c_str(), s.PassIndex == i) && s.PassIndex != i) Select(s, r, i);
                ImGui::PopID();
            }
            ImGui::EndCombo();
        }
        if (s.PassIndex >= 0 && ImGui::IsItemHovered())
            ImGui::SetTooltip("%s", passes[s.PassIndex].Label.c_str());
        if (ImGui::BeginPopup("Pass details"))
        {
            LoadPassDetails(s);
            ImGui::Text("Pass %lld  |  %zu frames", static_cast<long long>(s.PassId), s.FrameCount);
            const auto& output = Value(s.Settings, "Render.Display.OutputResolution");
            const auto& provider = Value(s.Settings, "Render.Upscaler.EffectiveProvider");
            if (!output.empty() || !provider.empty())
                ImGui::Text("Output %s   |   Upscaler %s", output.empty() ? "--" : output.c_str(),
                    DisplayValue("Render.Upscaler.EffectiveProvider", provider).c_str());
            if (s.Range.Begin >= 0 && s.Range.End >= s.Range.Begin)
                ImGui::TextDisabled("%.2f - %.2f s  |  %s", s.Range.Begin, s.Range.End,
                    s.AfterRender ? "after Render / Present" : "before Present");
            for (int i = 0; i < 2; ++i)
            {
                const auto& winner = _runs[r].Winners[i];
                if (winner.RunIndex == r && winner.PassIndex == s.PassIndex && !Value(winner.Fields, "Trial").empty())
                    ImGui::Text("%s  |  %s", i ? "Upscaled" : "Native", Value(winner.Fields, "Status").c_str());
            }
            ImGui::EndPopup();
        }
    }
    if (!s.Error.empty()) ImGui::TextWrapped("%s", s.Error.c_str());
    if (previous != std::pair{s.RunIndex, s.PassIndex})
    {
        if (index == 1) _comparisonBChosen = true;
        else if (!_comparisonBChosen) _loadComparison = true;
    }
    ImGui::PopID();
}

BistroComparePanel::PlotLines BistroComparePanel::RunLines(const Winner* placement, Selection& current)
{
    PlotLines lines{};
    if (!placement || (placement->Placements[0].Fields.empty() && placement->Placements[1].Fields.empty()))
    {
        LoadTrace(current);
        if (!current.Samples.empty()) lines[0] = {&current, current.Mode};
        else lines[0].Label = current.Error;
        return lines;
    }
    for (size_t i = 0; i < lines.size(); ++i)
    {
        const auto& result = placement->Placements[i];
        auto& line = lines[i];
        line.Label = i == 0 ? "Single GPU" : "Multi-GPU";
        if (!result.Confirmed())
        {
            line.Label += " / no confirmed full-route pass";
            continue;
        }
        Selection* data = &current;
        if (current.RunIndex != result.RunIndex || current.PassIndex != result.PassIndex)
        {
            auto& saved = _placementPasses[i];
            if (saved.RunIndex != result.RunIndex || saved.PassIndex != result.PassIndex)
                Select(saved, result.RunIndex, result.PassIndex);
            data = &saved;
        }
        if (result.PassIndex < 0)
        {
            line.Label += " / confirmed pass unavailable";
            continue;
        }
        LoadTrace(*data);
        if (data->Samples.empty())
            line.Label += " / " + (data->Error.empty() ? std::string("frame trace unavailable") : data->Error);
        else
            line.Data = data;
    }
    return lines;
}

std::string BistroComparePanel::PlotLine::Caption(bool fps) const
{
    if (!Data) return Label;
    char value[48];
    std::snprintf(value, sizeof(value), fps ? "%.1f FPS average" : "%.1f ms mean", fps ? Data->Timing.Fps : Data->Timing.MeanMs());
    return Label.empty() ? std::string(value) : Label + " / " + value;
}

void BistroComparePanel::PlotView::Axis::Set(double min, double max)
{
    const double span = std::clamp(max - min, .000001, 1.);
    Min = std::clamp(min, 0., 1. - span);
    Max = Min + span;
}

void BistroComparePanel::PlotView::Axis::Zoom(double anchor, double factor)
{
    const double span = std::clamp(Span() * factor, .000001, 1.);
    const double min = Min + anchor * (Span() - span);
    Set(min, min + span);
}

void BistroComparePanel::PlotView::Zoom(double x, double y, double factor)
{
    X.Zoom(x, factor);
    Y.Zoom(y, factor);
}

void BistroComparePanel::PlotView::ZoomTime(double factor)
{
    X.Zoom(.5, factor);
    FitY = true;
}

bool BistroComparePanel::ComparableFrames(const Selection& a, const Selection& b)
{
    const auto matches = [&](const char* key) {
        const auto& value = Value(a.Settings, key);
        return !value.empty() && value == Value(b.Settings, key);
    };
    const auto packetTiming = [](const Selection& pass) -> std::string_view {
        const auto& value = Value(pass.Settings, "PacketTimingRequested");
        return value.empty() && pass.Range.Section == "Full route" ? "false" : std::string_view(value);
    };
    return matches("MapId") && matches("RouteId") && matches("RouteVersion") &&
        matches("RouteSeconds") && matches("PaintingHoldSeconds") && matches("MeasurementVersion") &&
        packetTiming(a) == packetTiming(b) &&
        !a.Range.Section.empty() && a.Range.Section == b.Range.Section &&
        a.Range.Begin >= 0 && a.Range.End > a.Range.Begin && a.Range.Begin == b.Range.Begin && a.Range.End == b.Range.End &&
        a.AfterRender == b.AfterRender;
}

bool BistroComparePanel::EquivalentWorkload(const Selection& a, const Selection& b)
{
    if (!ComparableFrames(a, b) || a.Status != "completed" || b.Status != "completed" ||
        !a.DetailsLoaded || !b.DetailsLoaded || !a.DetailsError.empty() || !b.DetailsError.empty() ||
        a.Observed.Techniques != b.Observed.Techniques || a.RunId != b.RunId ||
        a.ReplayScene.empty() || a.ReplayScene != b.ReplayScene) return false;
    const auto localShadowsOff = [](const Selection& pass) {
        constexpr auto faceOff = GetLocalShadowProfile(GDX12LocalShadowLevel::Off).Face;
        const auto& technique = BistroPlacement::Techniques[BistroPlacement::LocalShadowQuality];
        const auto resolution = Number(Value(pass.Settings, "Render.Shadows.Local.Resolution"));
        return resolution && *resolution == faceOff && pass.Observed.Techniques.count(technique.Pass) == 0;
    };
    if (!localShadowsOff(a) || !localShadowsOff(b)) return false;
    for (const auto* key : {"Render.Display.OutputResolution", "Render.Display.InternalResolution",
        "Render.Upscaler.EffectiveProvider", "Render.Upscaler.EffectiveQuality", "Render.FrameGeneration.EffectiveProvider"})
        if (Value(a.Settings, key).empty() || Value(a.Settings, key) != Value(b.Settings, key)) return false;
    const auto workload = [](std::string_view key) {
        constexpr std::string_view queue = ".AsyncCompute";
        return key.rfind("App.Benchmark.", 0) != 0 &&
            (key.size() < queue.size() || key.substr(key.size() - queue.size()) != queue);
    };
    const auto matches = [&](const Values& left, const Values& right) {
        for (const auto& [key, value] : left)
            if (workload(key) && (!right.count(key) || Value(right, key) != value)) return false;
        return true;
    };
    return matches(a.Settings, b.Settings) && matches(b.Settings, a.Settings);
}

BistroComparePanel::Selection BistroComparePanel::SuggestComparison(const Selection& reference)
{
    if (reference.RunIndex < 0 || !reference.PassId || !reference.FrameCount || !reference.Error.empty()) return {};
    for (int offset = 0; offset < int(_runs.size()); ++offset)
    {
        const int index = (reference.RunIndex + offset) % int(_runs.size());
        const auto& run = _runs[index];
        if (run.MapId != Value(reference.Settings, "MapId") || run.RouteId != Value(reference.Settings, "RouteId")) continue;
        for (int pass = int(run.Passes.size()) - 1; pass >= 0; --pass)
        {
            const auto& entry = run.Passes[pass];
            if (entry.Id == reference.PassId || !entry.Frames || entry.Status != "completed") continue;
            Selection other;
            Select(other, index, pass);
            if (ComparableFrames(reference, other)) return other;
        }
    }
    return {};
}

void BistroComparePanel::DrawPlots(const PlotLines& lines, bool& fps, double target)
{
    const bool pair = lines[0].Data && lines[1].Data;
    if (!pair || ComparableFrames(*lines[0].Data, *lines[1].Data))
    {
        DrawPlot(lines, fps, target);
        return;
    }
    ImGui::TextWrapped("A shared chart requires matching routes, windows and timing protocols.");
    for (size_t i = 0; i < lines.size(); ++i)
    {
        ImGui::PushID(int(i));
        DrawPlot({PlotLine{lines[i].Data, (i == 0 ? "A / " : "B / ") + lines[i].Label}, {}}, fps, target);
        ImGui::PopID();
    }
}

void BistroComparePanel::DrawPlot(const PlotLines& lines, bool& fps, double target)
{
    const bool hasTrace = lines[0].Data || lines[1].Data;
    if (!hasTrace)
    {
        DrawPlotLegend(lines, fps, target);
        return;
    }

    constexpr auto title = "Frame timing##expanded chart";
    RightAlignAfterItem(ImGui::GetFrameHeight());
    if (ChartButton("Expand chart", ChartIcon::Expand))
    {
        _plotView = {};
        ImGui::OpenPopup(title);
    }
    DrawFrameTraces(lines, fps, target);
    DrawPlotLegend(lines, fps, target);

    const auto* viewport = ImGui::GetMainViewport();
    const float margin = ImGui::GetFontSize();
    ImGui::SetNextWindowPos(viewport->GetWorkCenter(), ImGuiCond_Always, {.5f, .5f});
    ImGui::SetNextWindowSize({viewport->WorkSize.x - margin, viewport->WorkSize.y - margin});
    if (ImGui::BeginPopupModal(title, nullptr, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
        ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoScrollWithMouse))
    {
        constexpr auto timeUnit = "Frame time (ms)", rateUnit = "FPS", caption = "Frame timing";
        const auto& style = ImGui::GetStyle();
        const float size = ImGui::GetFrameHeight();
        const float toolsWidth = 4.f * size + 3.f * style.ItemSpacing.x;
        const float unitsWidth = ImGui::CalcTextSize(timeUnit).x + ImGui::CalcTextSize(rateUnit).x + 4.f * style.FramePadding.x + 1.f;
        const bool singleRow = ImGui::GetContentRegionAvail().x >= ImGui::CalcTextSize(caption).x + unitsWidth +
            toolsWidth + size + 3.f * style.ItemSpacing.x;
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(caption);
        bool close = false;
        if (singleRow) ImGui::SameLine();
        else
        {
            RightAlignAfterItem(size);
            close = ChartButton("Close chart", ChartIcon::Close);
        }
        const bool nextFps = BistroPlot::Choice("", timeUnit, rateUnit, fps);
        if (nextFps != fps)
        {
            _plotView.FitY = true;
            _plotView.DragButton = -1;
        }
        fps = nextFps;
        BistroPlot::ContinueRowIfFits(toolsWidth);
        ImGui::BeginGroup();
        if (ChartButton("Zoom in", ChartIcon::ZoomIn)) _plotView.ZoomTime(.8);
        ImGui::SameLine();
        if (ChartButton("Zoom out", ChartIcon::ZoomOut)) _plotView.ZoomTime(1.25);
        ImGui::SameLine();
        if (ChartButton("Reset view", ChartIcon::Reset)) _plotView = {};
        ImGui::SameLine();
        if (ChartButton("Chart help", ChartIcon::Help)) ImGui::OpenPopup("Chart gestures");
        if (ImGui::BeginPopup("Chart gestures"))
        {
            ImGui::TextUnformatted("Drag a box to zoom");
            ImGui::TextUnformatted("Click a point to pin its frames");
            ImGui::TextUnformatted("Wheel to zoom at the pointer");
            ImGui::TextUnformatted("Right-drag to pan");
            ImGui::TextUnformatted("Double-click to reset");
            ImGui::EndPopup();
        }
        ImGui::EndGroup();
        if (singleRow)
        {
            RightAlignAfterItem(size);
            close = ChartButton("Close chart", ChartIcon::Close);
        }
        ImGui::Separator();
        const bool subPopup = ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId);
        if (ImGui::BeginChild("Expanded chart"))
        {
            const bool pair = lines[0].Data && lines[1].Data;
            const bool narrow = ImGui::GetContentRegionAvail().x < 30.f * margin;
            const int columns = pair && !narrow ? 4 : 2;
            const float reserve = (narrow ? 11.f : 9.f) * margin;
            const auto samples = DrawFrameTraces(lines, fps, target, &_plotView, reserve);
            DrawPlotInspector(lines, samples, _plotView, fps, columns);
            DrawPlotLegend(lines, fps, target);
        }
        ImGui::EndChild();
        if (close || (!subPopup && ImGui::IsKeyPressed(ImGuiKey_Escape, false))) ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }
}

void BistroComparePanel::DrawPlotLegend(const PlotLines& lines, bool fps, double target)
{
    const float em = ImGui::GetFontSize();
    const bool pair = lines[0].Data && lines[1].Data;
    bool first = true;
    const auto legendItem = [&](const char* label, std::optional<ImU32> color, bool dashed) {
        const float sampleWidth = color ? LineSampleWidthEm * em + ImGui::GetStyle().ItemSpacing.x : 0.f;
        if (!first) BistroPlot::ContinueRowIfFits(sampleWidth + ImGui::CalcTextSize(label).x, em);
        first = false;
        ImGui::BeginGroup();
        if (color) DrawLineSample(*color, dashed, ImGui::GetTextLineHeight());
        ImGui::PushTextWrapPos(0.f);
        ImGui::TextDisabled("%s", label);
        ImGui::PopTextWrapPos();
        ImGui::EndGroup();
    };
    for (size_t i = 0; i < lines.size(); ++i)
    {
        const auto& line = lines[i];
        const auto caption = (pair ? (i == 0 ? "A / " : "B / ") : "") + line.Caption(fps);
        if (caption.empty()) continue;
        legendItem(caption.c_str(), line.Data ? std::optional{ComparisonColors[i]} : std::nullopt, i == 1);
    }
    if ((lines[0].Data || lines[1].Data) && target > 0)
    {
        char label[48];
        std::snprintf(label, sizeof(label), fps ? "Target %.0f FPS" : "Target %.1f ms", fps ? target : 1000. / target);
        legendItem(label, ImGui::GetColorU32(ImGuiCol_TextDisabled), true);
    }
}

BistroComparePanel::PlotSamples BistroComparePanel::DrawFrameTraces(
    const PlotLines& lines, bool fps, double target, PlotView* view, float reservedHeight)
{
    const auto& a = *(lines[0].Data ? lines[0].Data : lines[1].Data);
    const auto& b = lines[1].Data ? *lines[1].Data : a;
    const double start = std::min(a.Samples.front().RouteSeconds, b.Samples.front().RouteSeconds);
    const double end = std::max(a.Samples.back().RouteSeconds, b.Samples.back().RouteSeconds);
    const double duration = std::max(.001, end - start);
    const double targetValue = target > 0 ? (fps ? target : 1000. / target) : 0.;
    const double peak = std::max(targetValue, fps ? std::max(a.MaxFps, b.MaxFps) : std::max(a.MaxMs, b.MaxMs));
    const auto format = [](double value, double span, const char* suffix) {
        const int digits = std::clamp(int(std::ceil(-std::log10(span / 4.))) + 1, 1, 5);
        char buf[64];
        std::snprintf(buf, sizeof(buf), "%.*f%s", digits, value, suffix);
        return std::string(buf);
    };
    const ImVec2 origin = ImGui::GetCursorScreenPos();
    const float em = ImGui::GetFontSize();
    const ImVec2 available = ImGui::GetContentRegionAvail();
    // Reserve room before handling mouse input so the axis does not shift while dragging.
    const float yLabelWidth = ImGui::CalcTextSize(format(peak, peak * (view ? .000001 : 1.), "").c_str()).x;
    const float timeLabelWidth = ImGui::CalcTextSize(format(end, duration * (view ? .000001 : 1.), "s").c_str()).x;
    const float left = std::max(yLabelWidth + .75f * em, .5f * timeLabelWidth);
    const float width = std::max(1.f, available.x - left - .5f * timeLabelWidth);
    // Keep the three A/B metrics visible below the plot at typical window sizes.
    const float height = view ? std::max(3.5f * em, available.y - reservedHeight) :
        lines[0].Data && lines[1].Data ? std::clamp(available.y - 10.f * em, 5.5f * em, 19.f * em)
                                    : std::clamp(available.y * .65f, 7.f * em, 19.f * em);
    const ImVec2 top{origin.x + left, origin.y + .6f * em};
    const ImVec2 bottom{top.x + width, top.y + height};
    ImGui::SetCursorScreenPos(top);
    ImGui::InvisibleButton("##compare cursor", {width, height},
        view ? ImGuiButtonFlags_MouseButtonLeft | ImGuiButtonFlags_MouseButtonRight : ImGuiButtonFlags_MouseButtonLeft);
    const bool hovered = ImGui::IsItemHovered();
    const auto mouse = ImGui::GetMousePos();
    const auto fractionX = [&](float x) { return std::clamp(double((x - top.x) / width), 0., 1.); };
    const auto fractionY = [&](float y) { return std::clamp(double((bottom.y - y) / height), 0., 1.); };
    if (view)
    {
        auto& x = view->X;
        auto& y = view->Y;
        auto& dragStart = view->DragStart;
        auto& dragLast = view->DragLast;
        auto& button = view->DragButton;
        const bool mouseValid = ImGui::IsMousePosValid(&mouse);
        if (hovered && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) *view = {};
        else if (hovered && ImGui::IsMouseClicked(ImGuiMouseButton_Left))
        {
            button = ImGuiMouseButton_Left;
            dragStart = dragLast = mouse;
        }
        else if (hovered && ImGui::IsMouseClicked(ImGuiMouseButton_Right))
        {
            button = ImGuiMouseButton_Right;
            dragLast = mouse;
        }
        if (button == ImGuiMouseButton_Right && mouseValid)
        {
            const double dx = (dragLast.x - mouse.x) / width * x.Span();
            const double dy = (mouse.y - dragLast.y) / height * y.Span();
            x.Set(x.Min + dx, x.Max + dx);
            y.Set(y.Min + dy, y.Max + dy);
        }
        if (button != -1 && mouseValid) dragLast = mouse;
        if (button != -1 && !ImGui::IsMouseDown(button))
        {
            if (button == ImGuiMouseButton_Left)
            {
                const auto select = [](PlotView::Axis& axis, double a, double b) {
                    const auto [min, max] = std::minmax(a, b);
                    axis.Set(axis.Min + min * axis.Span(), axis.Min + max * axis.Span());
                };
                const bool zoomX = std::abs(dragLast.x - dragStart.x) > 5;
                const bool zoomY = std::abs(dragLast.y - dragStart.y) > 5;
                if (zoomX) select(x, fractionX(dragStart.x), fractionX(dragLast.x));
                if (zoomY) select(y, fractionY(dragStart.y), fractionY(dragLast.y));
                if (!zoomX && !zoomY)
                {
                    view->CursorTime = start + (x.Min + fractionX(dragLast.x) * x.Span()) * duration;
                    view->Pinned = true;
                }
            }
            button = -1;
        }
        if (hovered && button == -1 && ImGui::SetItemKeyOwner(ImGuiKey_MouseWheelY))
        {
            const float wheel = ImGui::GetIO().MouseWheel;
            if (wheel) view->Zoom(fractionX(mouse.x), fractionY(mouse.y), std::pow(.8, wheel));
        }
    }
    const double begin = start + (view ? view->X.Min * duration : 0.);
    const double span = duration * (view ? view->X.Span() : 1.);
    const auto sampleValue = [fps](const Selection::Sample& sample) { return fps ? 1000. / sample.IntervalMs : sample.IntervalMs; };
    if (view && std::exchange(view->FitY, false))
    {
        view->Y = {};
        if (view->X.Span() < 1.)
        {
            double min = peak, max = 0.;
            for (const auto& line : lines)
            {
                if (!line.Data) continue;
                const auto& samples = line.Data->Samples;
                const auto first = std::lower_bound(samples.begin(), samples.end(), begin,
                    [](const auto& sample, double t) { return sample.RouteSeconds < t; });
                for (auto it = first; it != samples.end() && it->RouteSeconds <= begin + span; ++it)
                {
                    const double value = sampleValue(*it);
                    min = std::min(min, value);
                    max = std::max(max, value);
                }
            }
            if (max > 0.)
            {
                const double padding = std::max(.05 * (max - min), .03 * max);
                view->Y.Set(std::max(0., (min - padding) / peak), std::min(1., (max + padding) / peak));
            }
        }
    }
    const double low = view ? view->Y.Min * peak : 0.;
    const double range = peak * (view ? view->Y.Span() : 1.);
    const auto valueY = [&](double value) { return bottom.y - height * float((value - low) / range); };
    const float stroke = std::max(1.f, .12f * em);
    const float dashLength = std::round(.5f * em);
    const float dashPeriod = dashLength + std::max(1.f, std::round(.3f * em));
    auto *draw = ImGui::GetWindowDrawList();
    const auto muted = ImGui::GetColorU32(ImGuiCol_TextDisabled);
    const int ticks = view && width >= 8.f * (timeLabelWidth + .5f * em) ? 8 : 4;
    for (int i = 0; i <= ticks; ++i)
    {
        const float f = float(i) / ticks, y = top.y + height * (1 - f);
        draw->AddLine({top.x, y}, {top.x + width, y}, ImGui::GetColorU32(ImGuiCol_Border));
        draw->AddLine({top.x + width * f, top.y}, {top.x + width * f, top.y + height}, ImGui::GetColorU32(ImGuiCol_Border));
        draw->AddText({origin.x, y - .5f * em}, muted, format(low + range * f, range, "").c_str());
        const auto tick = format(begin + f * span, span, "s");
        if (i == 0 || i == ticks || width >= ticks * (timeLabelWidth + .5f * em))
            draw->AddText({top.x + width * f - ImGui::CalcTextSize(tick.c_str()).x / 2, top.y + height + .25f * em},
                          muted, tick.c_str());
    }
    draw->PushClipRect(top, bottom, true);
    if (targetValue > 0 && targetValue >= low && targetValue <= low + range)
    {
        const float y = valueY(targetValue);
        for (float x = 0; x < width; x += dashPeriod)
            draw->AddLine({top.x + x, y}, {top.x + std::min(x + dashLength, width), y}, muted, stroke);
    }
    const auto point = [&](const Selection::Sample &sample) {
        return ImVec2{top.x + width * float((sample.RouteSeconds - begin) / span),
                      valueY(sampleValue(sample))};
    };
    // Draw B's dashes over A so identical traces still expose both series.
    for (size_t iSeries = 0; iSeries < lines.size(); ++iSeries)
    {
        if (!lines[iSeries].Data) continue;
        const auto& s = *lines[iSeries].Data;
        const auto color = ComparisonColors[iSeries];
        std::optional<ImVec2> previous;
        float phase = 0;
        const auto drawSample = [&](const Selection::Sample& sample) {
            const auto p = point(sample);
            const auto last = std::exchange(previous, p);
            if (!last)
            {
                draw->AddCircleFilled(p, .15f * em, color);
                return;
            }
            if (iSeries == 1)
            {
                // Clip before expanding dashes. A segment outside a deep zoom can span millions of pixels.
                float first = 0, end = 1;
                const auto clip = [&](float a, float b, float min, float max) {
                    if (a == b) return a >= min && a <= max;
                    const auto [lo, hi] = std::minmax({(min - a) / (b - a), (max - a) / (b - a)});
                    first = std::max(first, lo);
                    end = std::min(end, hi);
                    return first < end;
                };
                if (!clip(last->x, p.x, top.x, bottom.x) || !clip(last->y, p.y, top.y, bottom.y)) return;
                const auto at = [&](float t) {
                    return ImVec2{last->x + (p.x - last->x) * t, last->y + (p.y - last->y) * t};
                };
                const ImVec2 from = at(first), to = at(end);
                const float dx = to.x - from.x, dy = to.y - from.y, length = std::hypot(dx, dy);
                for (float d = 0; d < length;)
                {
                    const float step = std::min(length - d, (phase < dashLength ? dashLength : dashPeriod) - phase);
                    if (phase < dashLength)
                        draw->AddLine({from.x + dx * d / length, from.y + dy * d / length},
                                      {from.x + dx * (d + step) / length, from.y + dy * (d + step) / length},
                                      color, stroke);
                    d += step;
                    phase = std::fmod(phase + step, dashPeriod);
                }
            }
            else
                draw->AddLine(*last, p, color, stroke);
        };
        if (!view)
        {
            for (const auto index : s.Trace) drawSample(s.Samples[index]);
            continue;
        }
        const auto first = std::lower_bound(s.Samples.begin(), s.Samples.end(), begin,
            [](const auto& sample, double t) { return sample.RouteSeconds < t; });
        const auto last = std::upper_bound(first, s.Samples.end(), begin + span,
            [](double t, const auto& sample) { return t < sample.RouteSeconds; });
        if (first != s.Samples.begin()) drawSample(*(first - 1));
        const auto column = [&](const auto& sample) { return int((sample.RouteSeconds - begin) / span * width); };
        ForEachBucketExtrema(first, last, column, [&](auto it) { drawSample(*it); });
        if (last != s.Samples.end()) drawSample(*last);
    }
    PlotSamples samples{};
    if (view && !view->Pinned)
    {
        const double time = hovered && view->DragButton == -1 ? begin + fractionX(mouse.x) * span :
            view->CursorTime.value_or(begin + .5 * span);
        view->CursorTime = std::clamp(time, begin, begin + span);
    }
    if (view && view->DragButton == ImGuiMouseButton_Left)
    {
        const ImVec2 min{std::min(view->DragStart.x, view->DragLast.x), std::min(view->DragStart.y, view->DragLast.y)};
        const ImVec2 max{std::max(view->DragStart.x, view->DragLast.x), std::max(view->DragStart.y, view->DragLast.y)};
        draw->AddRectFilled(min, max, ImGui::GetColorU32(ImGuiCol_Button, .55f));
        draw->AddRect(min, max, muted);
    }
    if (view || hovered)
    {
        const double time = view ? *view->CursorTime : begin + fractionX(mouse.x) * span;
        const float x = top.x + width * float((time - begin) / span);
        const bool markers = !view || (view->DragButton == -1 && time >= begin && time <= begin + span);
        if (markers) draw->AddLine({x, top.y}, {x, top.y + height}, muted, stroke);
        if (!view)
        {
            ImGui::BeginTooltip();
            ImGui::Text("Route %.3f s", time);
        }
        const bool pair = lines[0].Data && lines[1].Data;
        for (size_t iSeries = 0; iSeries < lines.size(); ++iSeries)
        {
            if (!lines[iSeries].Data) continue;
            const auto& s = *lines[iSeries].Data;
            const char id = iSeries == 0 ? 'A' : 'B';
            const auto color = ComparisonColors[iSeries];
            if (time < s.Samples.front().RouteSeconds || time > s.Samples.back().RouteSeconds)
            {
                if (!view)
                {
                    ImGui::Separator();
                    if (pair) ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(color), "%c   --", id);
                    ImGui::TextDisabled("Outside measured interval");
                }
                continue;
            }
            const auto& sample = s.Samples[BistroPlot::NearestFrame(s.Samples, time)];
            samples[iSeries] = &sample;
            const auto pos = point(sample);
            if (markers)
            {
                draw->AddCircleFilled(pos, .3f * em, color);
                draw->AddCircle(pos, .3f * em, muted);
            }
            if (!view)
            {
                ImGui::Separator();
                if (pair) ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(color), "%c", id);
                BistroPlot::DrawFrameDetails(sample.Number, sample.RouteSeconds, sample.Section.c_str(), sample.FrameMs,
                                             sample.IntervalMs, fps);
            }
        }
        if (!view) ImGui::EndTooltip();
    }
    draw->PopClipRect();
    ImGui::Dummy({0, 1.4f * em});
    return samples;
}

void BistroComparePanel::DrawPlotInspector(const PlotLines& lines, const PlotSamples& samples, PlotView& view,
    bool fps, int columns)
{
    const bool pair = lines[0].Data && lines[1].Data;
    const auto value = [fps](const Selection::Sample& sample) { return fps ? 1000. / sample.IntervalMs : sample.IntervalMs; };
    const char* unit = fps ? "FPS" : "ms";
    ImGui::Separator();
    if (ImGui::BeginTable("Frame readout", columns, ImGuiTableFlags_SizingStretchSame | ImGuiTableFlags_NoSavedSettings))
    {
        ImGui::TableNextColumn();
        ImGui::Text("%s   %.3f s", view.Pinned ? "Pinned" : "Route", *view.CursorTime);
        for (size_t i = 0; i < lines.size(); ++i)
        {
            if (!lines[i].Data) continue;
            ImGui::TableNextColumn();
            const auto color = ImGui::ColorConvertU32ToFloat4(ComparisonColors[i]);
            const char* label = pair ? (i == 0 ? "A" : "B") : (fps ? "Rate" : "Interval");
            if (samples[i]) ImGui::TextColored(color, "%s   %.3f %s", label, value(*samples[i]), unit);
            else ImGui::TextColored(color, "%s   --", label);
        }
        if (pair)
        {
            ImGui::TableNextColumn();
            if (samples[0] && samples[1])
                ImGui::Text("B - A   %+.3f %s", value(*samples[1]) - value(*samples[0]), unit);
            else ImGui::TextDisabled("B - A   --");
        }
        ImGui::EndTable();
    }
    if (ImGui::Button("Frame details"))
    {
        view.Pinned = true;
        ImGui::OpenPopup("Frame samples");
    }
    if (ImGui::BeginPopup("Frame samples"))
    {
        const bool samePass = pair && lines[0].Data->RunIndex == lines[1].Data->RunIndex &&
            lines[0].Data->PassIndex == lines[1].Data->PassIndex;
        for (size_t i = 0; i < (samePass ? 1 : lines.size()); ++i)
        {
            if (!lines[i].Data) continue;
            if (pair) ImGui::SeparatorText(samePass ? "A / B" : i == 0 ? "A" : "B");
            if (const auto* sample = samples[i])
                BistroPlot::DrawFrameDetails(sample->Number, sample->RouteSeconds, sample->Section.c_str(),
                                             sample->FrameMs, sample->IntervalMs, false);
            else ImGui::TextUnformatted("Outside measured interval");
        }
        ImGui::EndPopup();
    }
    BistroPlot::ContinueRowIfFits(ImGui::CalcTextSize("Follow pointer").x + 2.f * ImGui::GetStyle().FramePadding.x);
    ImGui::BeginDisabled(!view.Pinned);
    if (ImGui::Button("Follow pointer")) view.Pinned = false;
    ImGui::EndDisabled();
}

void BistroComparePanel::UpdateHistory(const fs::path& latestCompleted)
{
    if (_indexed && latestCompleted == _latestCompleted) return;
    Refresh();
    _indexed = true;
    if (!latestCompleted.empty())
    {
        const auto run = std::find_if(_runs.begin(), _runs.end(), [&](const Run& entry) {
            return entry.PresetAnchor == latestCompleted;
        });
        if (run != _runs.end())
            _filters = {};
    }
    _latestCompleted = latestCompleted;
}

void BistroComparePanel::DrawComparedTimings(const FrameTiming& a, const FrameTiming& b, const char* left,
    const char* right, bool comparable)
{
    if (BeginTimingTable("Frame timings", left, right))
    {
        MetricComparisonRow("Mean frame time", a.MeanMs(), b.MeanMs(), comparable);
        MetricComparisonRow("Average FPS", a.Fps, b.Fps, comparable, true);
        MetricComparisonRow("P95 frame time", a.P95, b.P95, comparable);
        ImGui::EndTable();
    }
}

void BistroComparePanel::DrawRouteMetrics(const FrameTiming& timing, ImFont* headingFont)
{
    const float em = ImGui::GetFontSize();
    const int columns = ImGui::GetContentRegionAvail().x >= 25.f * em ? 3 : 1;
    if (!ImGui::BeginTable("Route metrics", columns, ImGuiTableFlags_SizingStretchSame | ImGuiTableFlags_NoPadOuterX)) return;
    const auto metric = [&](const char* label, double number, const char* unit)
    {
        char value[32] = "--";
        if (number > 0) std::snprintf(value, sizeof(value), "%.1f", number);
        ImGui::TableNextColumn();
        const float height = 4.65f * em + 2.f * ImGui::GetStyle().WindowPadding.y;
        if (ImGui::BeginChild(label, {0, height}, ImGuiChildFlags_Borders,
            ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse))
        {
            ImGui::TextWrapped("%s", label);
            ShowReportHint(label);
            const float width = ImGui::GetContentRegionAvail().x;
            const float unitWidth = *unit ? ImGui::CalcTextSize(unit).x + .22f * em : 0.f;
            ImGui::PushFont(headingFont, 0.f);
            const float scale = std::clamp((width - unitWidth) / std::max(1.f, ImGui::CalcTextSize(value).x), .8f, 2.85f);
            ImGui::PushFont(headingFont, ImGui::GetStyle().FontSizeBase * scale);
            ImGui::TextColored(ImGui::GetStyleColorVec4(ImGuiCol_NavCursor), "%s", value);
            ImGui::PopFont();
            ImGui::PopFont();
            if (*unit && number > 0)
            {
                const float bottom = ImGui::GetItemRectMax().y;
                ImGui::SameLine(0.f, .22f * em);
                ImGui::SetCursorScreenPos({ImGui::GetCursorScreenPos().x, bottom - 1.15f * em});
                ImGui::TextDisabled("%s", unit);
            }
        }
        ImGui::EndChild();
    };
    metric("Mean frame time", timing.MeanMs(), "ms");
    metric("Average FPS", timing.Fps, "");
    metric("P95 frame time", timing.P95, "ms");
    ImGui::EndTable();
}

std::string BistroReport::ImageSummary(const Settings& settings)
{
    const auto& output = Value(settings, "Render.Display.OutputResolution");
    const auto& render = Value(settings, "Render.Display.InternalResolution");
    const auto& provider = Value(settings, "Render.Upscaler.EffectiveProvider");
    const auto& quality = Value(settings, "Render.Upscaler.Quality");
    const auto& requested = Value(settings, "Render.Upscaler.Provider");
    std::string summary;
    const auto append = [&](const std::string& part)
    {
        if (!summary.empty()) summary += "   |   ";
        summary += part;
    };
    if (!requested.empty() && !provider.empty() && requested != provider)
    {
        auto mode = DisplayValue("Render.Upscaler.Provider", requested);
        if (requested != "0" && !quality.empty()) mode += " / " + DisplayValue("Render.Upscaler.Quality", quality);
        append("Requested " + mode);
    }
    if (!provider.empty()) append(DisplayValue("Render.Upscaler.EffectiveProvider", provider));
    const auto& effectiveQuality = Value(settings, "Render.Upscaler.EffectiveQuality");
    if (!provider.empty() && provider != "0")
    {
        const auto& activeQuality = effectiveQuality.empty() && (requested.empty() || requested == provider) ? quality : effectiveQuality;
        if (!activeQuality.empty()) append(DisplayValue("Render.Upscaler.Quality", activeQuality));
    }
    if (!output.empty()) append(output + " output");
    if (!render.empty())
    {
        std::string dimensions = render + " internal";
        unsigned rw{}, rh{}, ow{}, oh{};
        if (sscanf_s(render.c_str(), "%ux%u", &rw, &rh) == 2 && sscanf_s(output.c_str(), "%ux%u", &ow, &oh) == 2 && ow && oh)
        {
            char scale[64];
            std::snprintf(scale, sizeof(scale), " (%.1f%% x %.1f%%)", 100. * rw / ow, 100. * rh / oh);
            dimensions += scale;
        }
        append(dimensions);
    }
    return summary;
}

std::array<std::string, 8> BistroComparePanel::ReconstructionRow(const Run& run, const ReconstructionComparison& group,
    const std::string& id)
{
    const auto it = run.ReconstructionTrials.find(id);
    if (it == run.ReconstructionTrials.end()) return {id, {}, {}, {}, {}, {}, {}, "pending"};
    const auto& fields = it->second;
    const auto device = Value(fields, "EffectivePostDevice");
    const auto requested = Value(fields, "RequestedPostDevice");
    auto status = id == group.Winner ? std::string("Winner") : Value(fields, "Status");
    if (status.empty()) status = "pending";
    if (const auto& eligibility = Value(fields, "ComparisonEligibility"); !eligibility.empty()) status = eligibility;
    if (const auto& role = Value(fields, "ComparisonRole"); !role.empty()) status = role + " / " + status;
    if (const auto& fallback = Value(fields, "ReconstructionFallback"); !fallback.empty()) status += " / " + fallback;
    const auto seconds = [](double value) {
        char text[32];
        std::snprintf(text, sizeof(text), "%.2f s", value);
        return std::string(text);
    };
    if (const auto check = Number(Value(fields, "SdkCheckSeconds"))) status += " / SDK check " + seconds(*check);
    else if (const auto wall = Number(Value(fields, "WallSeconds"))) status += " / " + seconds(*wall);
    if (const auto timing = run.ReconstructionTimes.find(id); timing != run.ReconstructionTimes.end())
    {
        const auto& [preparation, warmup, route] = timing->second;
        status += " / Preparation " + seconds(preparation) + " / Warmup " + seconds(warmup) + " / Route " + seconds(route);
    }
    const auto provider = [&](const char* key) {
        const auto& value = Value(fields, key);
        return value.empty() ? std::string{} : DisplayValue("Render.Upscaler.EffectiveProvider", value);
    };
    auto resolution = Value(fields, "Render.Display.InternalResolution");
    if (const auto& scale = Value(fields, "InternalScale"); !scale.empty()) resolution += " (" + scale + ")";
    const auto& applied = Value(fields, "ReconstructionApplied");
    auto requestedMode = provider("Render.Upscaler.Provider");
    if (const auto& preset = Value(fields, "Render.Upscaler.Quality"); !preset.empty())
        requestedMode += " " + DisplayValue("Render.Upscaler.Quality", preset);
    auto actualMode = applied.empty() ? provider("Render.Upscaler.EffectiveProvider") : applied;
    const auto& effectivePreset = Value(fields, "Render.Upscaler.EffectiveQuality");
    if (applied.empty() && !effectivePreset.empty() && effectivePreset != "n/a")
        actualMode += " " + DisplayValue("Render.Upscaler.EffectiveQuality", effectivePreset);
    return {id, std::move(requestedMode),
        std::move(actualMode),
        device.empty() || device == requested ? requested : requested + " -> " + device,
        std::move(resolution), Value(fields, "FPS"), Value(fields, "P95ms"), std::move(status)};
}

BistroComparePanel::PlacementComparison BistroComparePanel::Run::ComparePlacement(const Winner& winner) const
{
    const auto& recordedWinner = Value(winner.Fields, "Winner");
    const auto& single = winner.Placements[0].Confirmed() || (Mode != "Single GPU" && recordedWinner != "Single GPU")
        ? winner.Placements[0] : static_cast<const PlacementResult&>(winner);
    const auto& multi = winner.Placements[1].Confirmed() || recordedWinner != "Multi-GPU"
        ? winner.Placements[1] : static_cast<const PlacementResult&>(winner);
    const auto& explanation = Value(winner.Fields, "Comparison");
    const bool hasSingle = single.Confirmed();
    const bool hasMulti = multi.Confirmed();
    PlacementComparison result{single, multi, Value(single.Fields, "Status"), Value(multi.Fields, "Status"),
        hasSingle && hasMulti ? recordedWinner : std::string{}, {}};
    if (!hasSingle)
    {
        result.SingleStatus = Value(winner.Fields, "Reason");
        if (result.SingleStatus.empty()) result.SingleStatus = explanation;
        if (result.SingleStatus.empty()) result.SingleStatus = FailureReason;
        if (result.SingleStatus.empty()) result.SingleStatus = "No confirmed full-route result on one GPU.";
    }
    if (!hasMulti)
    {
        result.MultiStatus = NoMultiGPUReason;
        if (result.MultiStatus.empty() && Mode == "Single GPU") result.MultiStatus = "This search used one GPU.";
        if (result.MultiStatus.empty() && (FinalStatus == "cancelled" || StopReason == "cancelled"))
            result.MultiStatus = "Search cancelled before a multi-GPU result was confirmed.";
        if (result.MultiStatus.empty() && hasSingle) result.MultiStatus = explanation;
        if (result.MultiStatus.empty()) result.MultiStatus = FailureReason;
        if (result.MultiStatus.empty()) result.MultiStatus = "No confirmed full-route result with work on an additional GPU.";
    }
    const auto& baseline = Value(winner.Fields, "SameImageBaselinePassId");
    if (hasSingle && hasMulti && !baseline.empty() && baseline == Value(single.Fields, "PassId"))
        result.EqualQualityGain = Number(Value(winner.Fields, "SameImageFpsGainPct"));
    return result;
}

std::vector<std::vector<std::string>> BistroComparePanel::Run::PlacementRows(const Winner& winner) const
{
    const bool upscaled = &winner == &Winners[1];
    const auto native = ComparePlacement(Winners[0]);
    const auto mode = ComparePlacement(winner);
    std::vector<const PlacementResult*> columns{&native.Single};
    std::vector<std::vector<std::string>> rows{{"Result", "Single GPU Native"}};
    std::vector<std::string> status{"Status", native.SingleStatus};
    const auto addLow = [&](const PlacementResult& result, const char* label) {
        if (!result.Confirmed()) return;
        columns.push_back(&result);
        rows.front().push_back(label);
        status.push_back(Value(result.Fields, "Status"));
    };
    addLow(Winners[0].Low[0], "Single GPU Native / Low");
    if (upscaled) addLow(winner.Low[0], "Single GPU Upscaled / Low");
    addLow(winner.Low[1], upscaled ? "Multi-GPU Upscaled / Low" : "Multi-GPU Native / Low");
    if (upscaled)
    {
        columns.push_back(&mode.Single);
        rows.front().push_back("Single GPU Upscaled");
        status.push_back(mode.SingleStatus);
    }
    columns.push_back(&mode.Multi);
    rows.front().push_back(upscaled ? "Multi-GPU Upscaled" : "Multi-GPU Native");
    status.push_back(mode.MultiStatus);
    rows.push_back(std::move(status));
    const auto add = [&](std::string label, const auto& cell) {
        std::vector<std::string> row{std::move(label)};
        bool recorded = false;
        for (const auto* result : columns)
        {
            auto value = cell(*result);
            recorded |= !value.empty();
            row.push_back(std::move(value));
        }
        if (recorded) rows.push_back(std::move(row));
    };
    const auto timing = [&](const char* label, const char* key) {
        add(label, [&](const PlacementResult& result) -> std::string {
            const auto value = Number(Value(result.Fields, key));
            if (!value) return {};
            char text[32];
            std::snprintf(text, sizeof(text), "%.2f", *value);
            return text;
        });
    };
    const auto reconstruction = [](const PlacementResult& result) {
        const auto& provider = Value(result.Fields, "Provider");
        if (provider.empty()) return Value(result.Fields, "ImageMode");
        auto value = DisplayValue("Render.Upscaler.EffectiveProvider", provider);
        const auto& preset = Value(result.Fields, "Preset");
        if (provider != "0" && !preset.empty())
            value += " / " + DisplayValue("Render.Upscaler.EffectiveQuality", preset);
        return value;
    };
    timing("Average FPS", "FPS");
    const auto gains = [&](const char* label, const PlacementResult& baseline) {
        const auto fps = Number(Value(baseline.Fields, "FPS"));
        if (!baseline.Confirmed() || !fps || *fps <= 0) return;
        add(label, [&](const PlacementResult& result) -> std::string {
            if (&result == &baseline) return "Baseline";
            if (&result == &native.Single || !result.Confirmed()) return {};
            const auto measured = Number(Value(result.Fields, "FPS"));
            if (!measured || *measured <= 0) return {};
            char text[32];
            std::snprintf(text, sizeof(text), "%+.1f%%", 100. * (*measured / *fps - 1.));
            return text;
        });
    };
    if (Profile == "Performance")
    {
        const auto speedup = [&](const char* label, const PlacementResult& baseline, const PlacementResult& candidate,
            std::optional<double> gain) {
            if (!gain) return;
            add(label, [&](const PlacementResult& result) -> std::string {
                if (&result == &baseline) return "Baseline";
                if (&result != &candidate) return {};
                char text[32];
                std::snprintf(text, sizeof(text), "%+.2f%%", *gain);
                return text;
            });
        };
        speedup("Multi-GPU gain at full Low", winner.Low[0], winner.Low[1], Number(Value(winner.Fields, "LowFpsGainPct")));
        speedup("Multi-GPU gain at equal settings", mode.Single, mode.Multi, mode.EqualQualityGain);
    }
    else
    {
        gains("FPS change vs Single GPU Native", native.Single);
        if (upscaled) gains("FPS change vs Single GPU Upscaled", mode.Single);
    }
    timing("P95 frame interval (ms)", "P95ms");
    if (Target() > 0)
    {
        char label[64];
        std::snprintf(label, sizeof(label), "Frames over %.2f ms (%%)", 1000. / Target());
        timing(label, "OverTargetPct");
    }
    for (const auto& [key, label] : {std::pair{"Output", "Output resolution"}, {"Render", "Internal render resolution"},
        {"CPU.DynamicBodies", "Dynamic props"}})
        add(label, [&](const PlacementResult& r) { return Value(r.Fields, key); });
    add("Reconstruction", reconstruction);
    const auto differences = [&](const char* section, Values PlacementResult::*fields, FieldKind kind) {
        std::set<std::string> keys;
        for (const auto* result : columns)
            for (const auto& [key, value] : result->*fields) keys.insert(key);
        bool heading = false;
        for (const auto& key : keys)
        {
            std::set<std::string> distinct;
            std::vector<std::string> row;
            for (const auto* result : columns)
            {
                const auto& values = result->*fields;
                const auto& value = Value(values, key);
                auto cell = CompareField(key, value, value, kind, !values.empty());
                if (row.empty()) row.push_back(cell.Label);
                if (!cell.After.empty()) distinct.insert(cell.After);
                row.push_back(std::move(cell.After));
            }
            if (distinct.size() < 2) continue;
            if (!heading) rows.push_back({section});
            heading = true;
            rows.push_back(std::move(row));
        }
    };
    differences("Technique quality", &PlacementResult::Techniques, FieldKind::Technique);
    differences("GPU placement", &PlacementResult::GpuSettings, FieldKind::Placement);
    return rows;
}

std::string BistroComparePanel::PlacementComparison::EqualQualityConclusion() const
{
    if (!EqualQualityGain) return {};
    char text[128];
    std::snprintf(text, sizeof(text), "%+.1f%% Multi-GPU FPS at equal quality", *EqualQualityGain);
    return text;
}

std::vector<std::pair<std::string, std::string>> BistroComparePanel::Run::PlacementStageRows(
    const Values& fields, const char* mode) const
{
    std::vector<std::pair<std::string, std::string>> rows;
    const auto value = [&](const std::string& key) -> const std::string& { return Value(fields, std::string(mode) + "." + key); };
    const auto add = [&](const char* label, const std::string& text) {
        if (!text.empty()) rows.emplace_back(label, text);
    };
    add("Stage status", value("Status"));
    add("Comparison status", value("ComparisonStatus"));
    add("Final confirmation", value("FinalStatus"));
    add("Selection", value("Selection"));
    add("Anchor trial", value("AnchorTrial"));
    add("Ranking criterion", value("RankingCriterion"));
    const auto summary = [&](const std::string& prefix) {
        const auto& trial = value(prefix + ".Trial");
        if (trial.empty()) return value(prefix + ".Status");
        const auto fps = Number(value(prefix + ".FPS"));
        const auto p95 = Number(value(prefix + ".P95ms"));
        const auto slower = Number(value(prefix + ".OverTargetPct"));
        std::string text = "Trial " + trial;
        if (fps && p95)
        {
            char timing[80];
            std::snprintf(timing, sizeof(timing), " / %.2f FPS / p95 %.2f ms", *fps, *p95);
            text += timing;
        }
        if (slower && Target() > 0)
        {
            char timing[80];
            std::snprintf(timing, sizeof(timing), " / %.1f%% of frames over %.2f ms", *slower, 1000. / Target());
            text += timing;
        }
        const auto& provider = value(prefix + ".Provider");
        if (!provider.empty())
        {
            text += " / " + DisplayValue("Render.Upscaler.EffectiveProvider", provider);
            const auto& preset = value(prefix + ".Preset");
            if (provider != "0" && !preset.empty())
                text += " " + DisplayValue("Render.Upscaler.EffectiveQuality", preset);
        }
        if (const auto& size = value(prefix + ".Render"); !size.empty())
            text += " / " + size + " internal";
        if (const auto& size = value(prefix + ".Output"); !size.empty())
            text += " / " + size + " output";
        return text;
    };
    add("Previous leader", value("Anchor.Trial").empty() ? std::string{} : summary("Anchor"));
    add("Stage leader", summary("Leader"));
    add("Best measured transfer", value("BestMeasuredTransfer.Trial").empty() ? std::string{} : summary("BestMeasuredTransfer"));
    add(Profile == "Performance" ? "Best confirmed transfer" : "Best measured transfer", summary("BestTransfer"));
    if (const auto gain = Number(value("EqualQualityGainPct")))
    {
        char text[32];
        std::snprintf(text, sizeof(text), "%+.2f%%", *gain);
        add("FPS gain at equal quality", std::string(text) + " / " + value("EqualQualityScope"));
    }
    if (const auto change = Number(value("FinalFpsChangePct")))
    {
        char text[32];
        std::snprintf(text, sizeof(text), "%+.2f%%", *change);
        add("Final leader FPS change", text);
    }
    add("Quality change", value("QualityChange"));
    add("Dynamic props", value("Leader.CPU.DynamicBodies"));
    if (const auto seconds = Number(value("BudgetSeconds")))
    {
        char text[80];
        auto spent = Number(value("SpentSeconds"));
        if (!spent) spent = Number(Value(fields, std::string(mode) + "SpentSeconds"));
        if (spent) std::snprintf(text, sizeof(text), "%.1f s used of %.1f s", *spent, *seconds);
        else std::snprintf(text, sizeof(text), "%.1f s allocated", *seconds);
        add("Stage time", text);
    }
    if (const auto gain = Number(value("BestTransfer.FpsGainPct")))
    {
        char text[32];
        std::snprintf(text, sizeof(text), "%+.1f%%", *gain);
        add("Change in measured FPS from anchor", text);
    }
    add("Work by adapter", value("BestTransfer.Work"));
    add("Active techniques and levels", value("BestTransfer.ActiveLevels"));
    if (const auto seconds = Number(value("RemainingSeconds")))
    {
        char text[32];
        std::snprintf(text, sizeof(text), "%.1f s", *seconds);
        add("Budget remaining", text);
    }
    return rows;
}

void BistroComparePanel::DrawPlacementComparison(const Run& run, const Winner& winner)
{
    const auto result = run.ComparePlacement(winner);
    constexpr auto left = PlacementComparison::SingleLabel;
    constexpr auto right = PlacementComparison::MultiLabel;
    const auto* heading = &winner == &run.Winners[0] ? "Native / Single GPU vs Multi-GPU" : "Upscaled / Single GPU vs Multi-GPU";
    ImGui::PushID(heading);
    ImGui::SeparatorText(heading);
    if (!result.Winner.empty())
    {
        ImGui::TextColored(ImGui::GetStyleColorVec4(ImGuiCol_CheckMark), "%s wins", result.Winner.c_str());
        if (const auto& criterion = Value(winner.Fields, "RankingCriterion"); !criterion.empty())
        {
            BistroPlot::ContinueRowIfFits(ImGui::CalcTextSize(criterion.c_str()).x);
            ImGui::TextDisabled("%s", criterion.c_str());
        }
    }
    if (const auto delta = result.EqualQualityConclusion(); !delta.empty())
    {
        if (!result.Winner.empty()) BistroPlot::ContinueRowIfFits(ImGui::CalcTextSize(delta.c_str()).x);
        ImGui::TextUnformatted(delta.c_str());
    }
    const auto rows = run.PlacementRows(winner);
    if (ImGui::BeginTable("Placement results", int(rows.front().size()),
        ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_SizingStretchProp))
    {
        for (size_t i = 0; i < rows.front().size(); ++i)
            ImGui::TableSetupColumn(rows.front()[i].c_str(), ImGuiTableColumnFlags_WidthStretch,
                i == 0 ? 0.31f : 0.69f / float(rows.front().size() - 1));
        ImGui::TableNextRow(ImGuiTableRowFlags_Headers);
        for (size_t i = 0; i < rows.front().size(); ++i)
        {
            ImGui::TableSetColumnIndex(int(i));
            if (i) ImGui::PushStyleColor(ImGuiCol_Text, i == 1 ? ComparisonColors[0] :
                i + 1 == rows.front().size() ? ComparisonColors[1] : IM_COL32(167, 206, 240, 255));
            ImGui::TableHeader(rows.front()[i].c_str());
            ShowReportHint(rows.front()[i]);
            if (i) ImGui::PopStyleColor();
        }
        for (size_t i = 1; i < rows.size(); ++i)
        {
            ImGui::TableNextRow(rows[i].size() == 1 ? ImGuiTableRowFlags_Headers : ImGuiTableRowFlags_None);
            for (const auto& cell : rows[i])
            {
                ImGui::TableNextColumn();
                ImGui::TextWrapped("%s", cell.empty() ? "\xE2\x80\x94" : cell.c_str());
                ShowReportHint(rows[i].front());
            }
        }
        ImGui::EndTable();
    }
    const auto* mode = &winner == &run.Winners[0] ? "Native" : "Upscaled";
    for (const auto& [index, fields] : run.PlacementStages)
    {
        if (index == 0) continue;
        const auto rows = run.PlacementStageRows(fields, mode);
        if (rows.empty()) continue;
        const auto& adapter = Value(fields, "AddedAdapter");
        ImGui::PushID(int(index));
        if (ImGui::TreeNode("Stage", "%s", adapter.c_str()))
        {
            for (const auto& [label, value] : rows)
            {
                ImGui::TextWrapped("%s  /  %s", label.c_str(), value.c_str());
                ShowReportHint(label);
            }
            ImGui::TreePop();
        }
        ImGui::PopID();
    }
    if (!result.Single.Settings.empty() || !result.Multi.Settings.empty())
        DrawSettings(result.Multi.Settings, result.Single.Settings, "Preset settings", right, left);
    if ((result.Single.HasTechniqueDetails() || result.Multi.HasTechniqueDetails()) &&
        ImGui::TreeNode("GPU placement and techniques"))
    {
        DrawTechniques(result.Single, result.Multi, "Measured placement", left, right);
        ImGui::TreePop();
    }
    ImGui::PopID();
}

void BistroComparePanel::DrawTechniques(const PlacementResult& single, const PlacementResult& multi,
    const char* title, const char* left, const char* right)
{
    ImGui::PushID(title);
    const bool all = ShowAllSettings(title, single.CanCompareTechniques(multi));
    if (BeginComparisonTable("Placement details", left, "Technique or setting", right))
    {
        const auto rows = single.CompareTechniques(multi, all);
        for (const auto& row : rows)
            ComparisonRow(row.Label, row.Before, row.After, row.Delta, row.Key);
        ImGui::EndTable();
        if (rows.empty()) ImGui::TextDisabled("%s", all ? "No placement details recorded." : "No recorded placement or technique changes.");
    }
    ImGui::PopID();
}

bool BistroComparePanel::PlacementResult::Confirmed() const
{
    return !Value(Fields, "Trial").empty() && Number(Value(Fields, "FPS")).has_value();
}

bool BistroComparePanel::Winner::Available() const
{
    return Confirmed() || Number(Value(Placements[0].Fields, "FPS")).has_value() ||
        Number(Value(Placements[1].Fields, "FPS")).has_value();
}

BistroComparePanel::FrameTiming BistroComparePanel::SummaryTiming(const Winner* winner, const Selection& selection)
{
    if (winner && !selection.PassId)
        return {Number(Value(winner->Fields, "FPS")).value_or(-1.), Number(Value(winner->Fields, "P95ms")).value_or(-1.)};
    return selection.Timing;
}

const char* BistroComparePanel::Run::TargetStatus(FrameTiming timing, const Winner* winner) const
{
    if (MaximumP95)
        return timing.Fps >= Target() && timing.P95 > 0 && timing.P95 <= *MaximumP95 ? "Met" : "Below target";
    if (timing.Fps >= Target()) return "Met";
    const bool within = MinimumFps ? timing.Fps >= *MinimumFps :
        winner && Value(winner->Fields, "Status") == "confirmed within tolerance";
    return within ? "Within tolerance" : "Below target";
}

void BistroComparePanel::DrawReusedWindows(const Run& run)
{
    if (run.ReusedWindows.empty() || !ImGui::CollapsingHeader("Reused measurements")) return;
    for (const auto& window : run.ReusedWindows)
    {
        const auto label = "Trial " + std::to_string(window.TrialId) + " / window " +
            std::to_string(window.Index + 1) + " / " + window.Section;
        ImGui::PushID(label.c_str());
        ImGui::TextWrapped("%s", label.c_str());
        const auto source = _passLocations.find(window.Source);
        if (source != _passLocations.end())
        {
            const auto& sourceRun = _runs[source->second.first];
            const auto caption = "Open source pass " + std::to_string(window.Source);
            BistroPlot::ContinueRowIfFits(ImGui::CalcTextSize(caption.c_str()).x + 2.f * ImGui::GetStyle().FramePadding.x);
            if (ImGui::Button(caption.c_str()))
            {
                _historyRun = sourceRun.Id;
                _historyPass = window.Source;
                _filters = {};
            }
        }
        else ImGui::TextDisabled("Source pass %lld is unavailable.", static_cast<long long>(window.Source));
        ImGui::PopID();
    }
}

std::vector<std::string> BistroComparePanel::Run::SearchPhaseDetails() const
{
    std::vector<std::string> lines;
    if (!BaseBudget) return lines;
    const auto add = [&](const char* format, auto... values) {
        const auto size = std::snprintf(nullptr, 0, format, values...);
        if (size <= 0) return;
        std::string line(size + 1, '\0');
        std::snprintf(line.data(), line.size(), format, values...);
        line.pop_back();
        lines.push_back(std::move(line));
    };
    if (ReconstructionBudget && Budget)
    {
        add("Search budget %.1f s  /  base %.1f s  +  GPU comparisons %.1f s", *Budget, *BaseBudget, *ReconstructionBudget);
        for (const auto& [owner, fields] : ReconstructionOwners)
        {
            const auto& provider = Value(fields, "ReferenceProvider");
            const auto& status = Value(fields, "Status");
            const auto& unused = Value(fields, "UnusedSeconds");
            const auto& released = Value(fields, "ReleasedSeconds");
            add("%s  /  %s s allocated  /  %s s spent  /  %s s %s", Value(fields, "Device").c_str(),
                Value(fields, "AllocatedSeconds").c_str(), Value(fields, "SpentSeconds").c_str(),
                released.empty() ? (unused.empty() ? "0" : unused.c_str()) : released.c_str(),
                released.empty() ? "unused" : "released for placement");
            if (!provider.empty()) add("Reference SDK %s", DisplayValue("Render.Upscaler.Provider", provider).c_str());
            if (!status.empty()) lines.push_back(status);
        }
    }
    else if (AddedRoutes && Budget)
        add("Search budget %.1f s  /  base %.1f s  +  full reconstruction routes %.1f s", *Budget, *BaseBudget, *AddedRoutes);
    for (const auto& [index, fields] : PlacementStages)
    {
        add("Stage %u / %s", index + 1, Value(fields, "AddedAdapter").c_str());
        const auto seconds = [&](const char* key) { return Number(Value(fields, key)).value_or(0.); };
        add("Base %.1f s, carry-in %.1f s, carry-out %.1f s", seconds("BaseSeconds"), seconds("CarryInSeconds"), seconds("CarryOutSeconds"));
        add("Native %.1f s, Upscaled %.1f s, SDK comparison %.1f s",
            Number(Value(fields, "Native.SpentSeconds")).value_or(seconds("NativeSpentSeconds")),
            Number(Value(fields, "Upscaled.SpentSeconds")).value_or(seconds("UpscaledSpentSeconds")),
            Number(Value(fields, "Upscaled.ComparisonSeconds")).value_or(seconds("UpscaledComparisonSeconds")));
        const auto nativeExtra = Number(Value(fields, "Native.ExtraPlacementSpentSeconds")).value_or(seconds("NativeExtraPlacementSpentSeconds"));
        const auto upscaledExtra = Number(Value(fields, "Upscaled.ExtraPlacementSpentSeconds")).value_or(seconds("UpscaledExtraPlacementSpentSeconds"));
        if (nativeExtra > 0. || upscaledExtra > 0.)
            add("Released reserve used: Native %.1f s, Upscaled %.1f s", nativeExtra, upscaledExtra);
    }
    for (size_t i = 0; i < Phases.size(); ++i)
    {
        const auto& phase = Phases[i];
        if (phase.Base && ReconstructionBudget)
            add("%s   %.1f s base allocation", SearchPhaseLabels[i], *phase.Base);
        else if (phase.Base && phase.Total)
            add("%s   %.1f s total  /  %.1f s base + %.1f s full routes", SearchPhaseLabels[i], *phase.Total, *phase.Base, phase.Added.value_or(0.));
    }
    return lines;
}

bool BistroComparePanel::Run::HasTransferBudget() const
{
    return !TransferCalibration.empty() || std::any_of(ReconstructionTrials.begin(), ReconstructionTrials.end(), [](const auto& trial) {
        return !Value(trial.second, "TransferBudget.Decision").empty();
    });
}

std::string BistroComparePanel::Run::TransferTrialTitle(const std::string& id, const Values& fields)
{
    const auto& decision = Value(fields, "TransferBudget.Decision");
    if (decision.empty()) return {};
    return "#" + id + "  " + Value(fields, "Source") + "  /  " + decision + "  /  " + Value(fields, "TransferBudget.Outcome");
}

std::vector<std::pair<std::string, std::string>> BistroComparePanel::Run::TransferTrialRows(const Values& fields)
{
    std::vector<std::pair<std::string, std::string>> rows;
    constexpr std::string_view prefix = "TransferBudget.";
    for (const auto& [key, value] : fields)
        if (key.rfind(prefix, 0) == 0 && key != "TransferBudget.Decision" && key != "TransferBudget.Outcome" && !value.empty())
            rows.emplace_back(key.substr(prefix.size()), value);
    for (const auto* key : {"BudgetSource", "PlacementPriority", "MatchedTransfer", "MeanLocalShadowTexels"})
        if (const auto& value = Value(fields, key); !value.empty()) rows.emplace_back("", value);
    if (const auto& population = Value(fields, "ParticlePopulation"); !population.empty())
        rows.emplace_back("Particle population", population);
    if (const auto& fps = Value(fields, "FPS"); !fps.empty())
        rows.emplace_back("", fps + " FPS  /  p95 " + Value(fields, "P95ms") + " ms");
    return rows;
}

void BistroComparePanel::DrawSearchDetails(const Run& run)
{
    if (run.BaseBudget && ImGui::TreeNode("Search phases"))
    {
        for (const auto& line : run.SearchPhaseDetails()) ImGui::TextWrapped("%s", line.c_str());
        ImGui::TreePop();
    }

    const auto drawReconstruction = [&](const auto& groups, const auto& columns, const char* heading)
    {
        if (groups.empty() || !ImGui::TreeNode(heading)) return;
        ImGui::PushID(heading);
        int index = 0;
        for (const auto& entry : groups)
        {
            const auto& group = entry.second;
            const auto owner = run.ReconstructionOwners.find(group.Owner);
            const auto device = owner == run.ReconstructionOwners.end() ? std::string{} : Value(owner->second, "Device") + " / ";
            const auto title = device + group.Mode + " / " + group.Status + "##Reconstruction" + std::to_string(index++);
            if (!ImGui::TreeNode(title.c_str())) continue;
            if (ImGui::BeginTable("Participants", int(columns.size()), ImGuiTableFlags_BordersInnerH |
                ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp))
            {
                for (size_t col : columns) ImGui::TableSetupColumn(ReconstructionColumns[col]);
                ImGui::TableNextRow(ImGuiTableRowFlags_Headers);
                for (size_t col : columns)
                {
                    ImGui::TableNextColumn();
                    ImGui::TableHeader(ReconstructionColumns[col]);
                    ShowReportHint(ReconstructionColumns[col]);
                }
                for (const auto& trial : group.Participants)
                {
                    ImGui::TableNextRow();
                    const auto row = ReconstructionRow(run, group, trial);
                    for (size_t col : columns)
                    {
                        ImGui::TableNextColumn();
                        ImGui::TextWrapped("%s", row[col].c_str());
                    }
                }
                ImGui::EndTable();
            }
            for (const auto& skipped : group.Skipped)
                ImGui::TextWrapped("%s", skipped.c_str());
            ImGui::TreePop();
        }
        ImGui::PopID();
        ImGui::TreePop();
    };
    drawReconstruction(run.ReconstructionDiscovery, DiscoveryColumns, "Reconstruction availability");
    drawReconstruction(run.Reconstructions, ComparisonColumns, "Reconstruction comparisons");

    if (run.HasTransferBudget() && ImGui::TreeNode("Inter-adapter transfer budget"))
    {
        if (ImGui::TreeNode("Calibration"))
        {
            for (const auto& [key, value] : run.TransferCalibration)
                ImGui::TextWrapped("%s  %s", key.c_str(), value.c_str());
            ImGui::TreePop();
        }
        ImGui::TextWrapped("%s", Run::TransferBudgetNote);
        for (const auto& [id, fields] : run.ReconstructionTrials)
        {
            const auto title = Run::TransferTrialTitle(id, fields);
            if (title.empty()) continue;
            ImGui::PushID(id.c_str());
            if (ImGui::TreeNode("TransferTrial", "%s", title.c_str()))
            {
                for (const auto& [label, value] : Run::TransferTrialRows(fields))
                    if (label.empty()) ImGui::TextWrapped("%s", value.c_str());
                    else
                    {
                        ImGui::TextWrapped("%s  %s", label.c_str(), value.c_str());
                        ShowReportHint(label);
                    }
                ImGui::TreePop();
            }
            ImGui::PopID();
        }
        ImGui::TreePop();
    }
}

void BistroComparePanel::DrawRun(int index, PresetSelection& pendingPreset)
{
    Run& run = _runs[index];
    LoadRunDetails(run);
    ImGui::PushID(run.Id.c_str());
    const float em = ImGui::GetFontSize();
    const auto source = _passLocations.find(_historyPass);
    const bool showingSource = source != _passLocations.end() && source->second.first == index;
    const bool native = !showingSource && run.Winners[0].Available();
    const bool upscaled = !showingSource && run.Winners[1].Available();
    if (_imageRun != run.Id)
    {
        _upscaled = run.SelectedImage == "Upscaled";
        _imageRun = run.Id;
    }
    const auto activePlacement = [&]() -> const Winner* {
        return native || upscaled ? &run.Winners[!native || (upscaled && _upscaled)] : nullptr;
    };
    const auto preset = [&]() -> fs::path {
        const auto* candidate = activePlacement();
        if (!candidate || !candidate->Confirmed()) return {};
        const auto file = fs::u8path(Value(candidate->Fields, "PresetFile"));
        const auto expected = run.PresetAnchor.stem().wstring() + (candidate == &run.Winners[0] ? L"-native.ini" : L"-upscaled.ini");
        return file == expected ? run.PresetAnchor.parent_path() / file : fs::path{};
    }();
    const auto& style = ImGui::GetStyle();
    const auto buttonWidth = [&](const char* label) { return ImGui::CalcTextSize(label).x + 2.f * style.FramePadding.x; };
    const float closeSize = ImGui::GetFrameHeight();
    ImGui::PushFont(_headingFont, style.FontSizeBase * 1.5f);
    ImGui::AlignTextToFramePadding();
    ImGui::TextWrapped("%s", run.MapName.c_str());
    ImGui::PopFont();
    BistroPlot::ContinueRowIfFits(buttonWidth("Export HTML"));
    const bool exportHtml = ImGui::Button("Export HTML");
    if (!preset.empty())
    {
        BistroPlot::ContinueRowIfFits(buttonWidth("Apply preset"));
        if (ImGui::Button("Apply preset"))
        {
            const auto& candidate = *activePlacement();
            const auto& output = Value(candidate.Fields, "Output");
            const auto pass = candidate.PassIndex < 0 ? 0 : _runs[candidate.RunIndex].Passes[candidate.PassIndex].Id;
            pendingPreset = {preset, output.empty() ? run.Output : output, pass};
        }
    }
    BistroPlot::ContinueRowIfFits(buttonWidth("Compare passes") + style.ItemSpacing.x + closeSize);
    const bool compare = ImGui::Button("Compare passes");
    BistroPlot::ContinueRowIfFits(closeSize);
    if (ChartButton("Close run and return to history", ChartIcon::Close))
    {
        ShowRunList();
        ImGui::PopID();
        return;
    }
    int measuredRun = index;
    int pass = showingSource ? source->second.second : run.DisplayPass();
    const Winner* winner = nullptr;
    std::string queueSummary;
    bool lastCompleted = false;
    if (native && upscaled)
        _upscaled = BistroPlot::Choice("Image mode", "Native", "Upscaled", _upscaled, false, true);
    const Winner* placement = activePlacement();
    const bool showSearchResult = !showingSource && !run.Profile.empty();
    if (showingSource)
    {
        ImGui::TextDisabled("Reused source pass %lld", static_cast<long long>(_historyPass));
        ImGui::SameLine();
        if (ImGui::Button("Run summary")) _historyPass = 0;
    }
    else if (placement)
    {
        if (placement->Confirmed())
        {
            winner = placement;
            measuredRun = winner->RunIndex;
            pass = winner->PassIndex;
        }
        else pass = -1;
    }
    else if (!run.FinalMask.empty() || !run.FastestMask.empty())
    {
        const int matching = run.QueuePass(queueSummary);
        if (matching >= 0) pass = matching;
        else if (pass >= 0)
        {
            lastCompleted = true;
            ImGui::TextDisabled("Showing the last completed pass.");
        }
        if (!queueSummary.empty()) ImGui::TextWrapped("%s", queueSummary.c_str());
    }
    auto& selection = _lastPass;
    if (selection.RunIndex != measuredRun || selection.PassIndex != pass)
        Select(selection, measuredRun, pass);

    const double target = showingSource ? 0. : run.Target();
    const bool hasTrace = selection.FrameCount > 0;
    if (pass >= 0) LoadPassDetails(selection);
    const auto& measuredOutput = winner ? Value(winner->Fields, "Output") : Value(selection.Settings, "Render.Display.OutputResolution");
    const auto& output = measuredOutput.empty() ? run.Output : measuredOutput;
    if (exportHtml)
    {
        _exportRun = run.Id;
        _exportPath.clear();
        _exportError.clear();
        try
        {
            // Results and the next launch run on the same thread, so export finishes before warmup.
            _exportPath = ExportHtml(ResultsRoot() / "Exports", index, placement, selection, showingSource,
                (lastCompleted ? "Showing the last completed pass.\n" : "") + queueSummary);
        }
        catch (const std::exception& e) { _exportError = e.what(); }
    }
    if (_exportRun == run.Id)
    {
        if (!_exportPath.empty())
        {
            ImGui::TextWrapped("Exported to %s", _exportPath.u8string().c_str());
            if (ImGui::Button("Open export folder"))
                if (reinterpret_cast<INT_PTR>(ShellExecuteW(nullptr, L"open", _exportPath.parent_path().c_str(),
                    nullptr, nullptr, SW_SHOWNORMAL)) <= 32)
                    _exportError = "Could not open the export folder.";
        }
        if (!_exportError.empty()) ImGui::TextWrapped("Export HTML: %s", _exportError.c_str());
    }
    if (compare)
    {
        Select(_selected[0], measuredRun >= 0 ? measuredRun : index, pass);
        if (winner && pass < 0) _selected[0].Error = "The confirmed pass is unavailable.";
        _loadComparison = true;
        _showComparison = true;
    }
    const auto& outcome = run.FinalStatus.empty() ? run.StopReason : run.FinalStatus;
    bool first = true;
    const auto metadata = [&](const std::string& text, ImGuiCol color = ImGuiCol_TextDisabled) {
        if (text.empty()) return;
        if (!first) BistroPlot::ContinueRowIfFits(ImGui::CalcTextSize(text.c_str()).x, em);
        first = false;
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(color));
        ImGui::TextWrapped("%s", text.c_str());
        ImGui::PopStyleColor();
    };
    metadata(run.DisplayMode + (output.empty() ? "" : " / " + output), ImGuiCol_Text);
    if (!outcome.empty())
        metadata(outcome == "completed" ? "Completed" : outcome, outcome == "completed" ? ImGuiCol_NavCursor : ImGuiCol_Text);
    metadata(run.Timestamp);
    if (!selection.Status.empty() && selection.Status != "completed") metadata("Pass / " + selection.Status, ImGuiCol_Text);
    if (run.Mode == "Manual" && run.FinalStatus == "invalid measurement")
    {
        ImGui::TextWrapped("%s", run.StopReason.c_str());
        if (!run.ManualReconstructionFallback.empty())
            ImGui::TextWrapped("%s", run.ManualReconstructionFallback.c_str());
    }
    if (!run.FailureReason.empty()) ImGui::TextWrapped("%s", run.FailureReason.c_str());
    if (!run.DetailsError.empty()) ImGui::TextWrapped("%s", run.DetailsError.c_str());
    if (winner && preset.empty())
        if (const auto& error = Value(winner->Fields, "PresetError"); !error.empty())
            ImGui::TextWrapped("Could not save preset: %s", error.c_str());
    if (!run.RouteId.empty() && !hasTrace) ImGui::TextDisabled("Route   %s", run.RouteId.c_str());
    if (showSearchResult)
        DrawPlacementComparison(run, placement ? *placement : run.Winners[0]);
    else
    {
        const auto timing = SummaryTiming(winner, selection);
        if (timing.Fps > 0 || timing.P95 > 0) DrawRouteMetrics(timing, _headingFont);
        if (target > 0 && timing.Fps > 0)
        {
            if (run.MaximumP95)
                ImGui::Text("Target   %.0f FPS / p95 <= %.0f ms   /   %s", target, *run.MaximumP95, run.TargetStatus(timing, winner));
            else ImGui::Text("Target   %.0f FPS   /   %s", target, run.TargetStatus(timing, winner));
        }
    }
    if (hasTrace || (placement && (!placement->Placements[0].Fields.empty() || !placement->Placements[1].Fields.empty())))
    {
        if (showingSource) ImGui::PushID(std::to_string(source->first).c_str());
        if (ImGui::CollapsingHeader("Frame timing"))
        {
            if (showSearchResult && !placement) ImGui::TextDisabled("Last recorded measurement");
            const auto started = ResultsClock::now();
            const auto alreadyRead = _traceRowsRead;
            _runFps = BistroPlot::Choice("", "Frame time (ms)", "FPS", _runFps);
            const auto lines = RunLines(placement, selection);
            DrawPlots(lines, _runFps, target);
            if (_traceRowsRead != alreadyRead)
            {
                const auto frameCount = [](const PlotLine& line) { return line.Data ? line.Data->FrameCount : 0; };
                Log::Info("BistroResults", "view=graph elapsed_ms=", MillisecondsSince(started),
                    " runs=", _runs.size(), " passes=", PassCount(), " pass_id=", selection.PassId,
                    " frames_a=", frameCount(lines[0]), " frames_b=", frameCount(lines[1]),
                    " frame_rows=", _traceRowsRead - alreadyRead, " trace_cache=cold");
            }
        }
        if (showingSource) ImGui::PopID();
    }
    else if (!placement || winner)
        ImGui::TextWrapped("%s", selection.Error.empty() ? "Frame trace unavailable." : selection.Error.c_str());

    if (!showSearchResult && hasTrace)
    {
        if (const auto image = ImageSummary(selection.Settings); !image.empty()) ImGui::TextWrapped("%s", image.c_str());
        if (selection.Observed.HasTechniqueDetails())
            DrawTechniques({}, selection.Observed, "Measured techniques and owners", nullptr, "Measured value");
        DrawSettings(selection.Settings, {}, "Settings used for this pass");
    }
    else if (!showSearchResult && !run.FinalMask.empty())
        DrawSettings(run.FinalQueueSettings(), {}, "Final queue settings", "Final queues");
    if (hasTrace && ImGui::TreeNode("Run details"))
    {
        const auto& measured = _runs[measuredRun].Passes[pass];
        ImGui::TextWrapped("%s", measured.Label.c_str());
        if (!run.Profile.empty()) ImGui::TextWrapped("Search scope   %s", run.Mode.c_str());
        if (!run.RouteId.empty()) ImGui::TextWrapped("Route   %s", run.RouteId.c_str());
        ImGui::TextDisabled("Interval measured %s", selection.AfterRender ? "after Render / Present" : "before Present");
        if (selection.ScopeMeanMs > 0 && selection.ScopeP95Ms > 0)
            ImGui::Text("Timed CPU scope  %.2f ms mean  |  %.2f ms P95", selection.ScopeMeanMs, selection.ScopeP95Ms);
        if (selection.PreparationSeconds) ImGui::Text("Preparation   %.3f s", *selection.PreparationSeconds);
        if (selection.WarmupSeconds) ImGui::Text("Warmup   %.3f s", *selection.WarmupSeconds);
        if (selection.RouteSeconds) ImGui::Text("Measured route   %.3f s", *selection.RouteSeconds);
        if (selection.Mode == "Async")
        {
            const auto assignments = QueueAssignments(measured.Mask, _runs[measuredRun].MaskBits);
            if (!assignments.empty()) ImGui::TextWrapped("%s", assignments.c_str());
        }
        if (!selection.DetailsError.empty()) ImGui::TextWrapped("%s", selection.DetailsError.c_str());
        if (winner && ImGui::TreeNode("Measured pass settings"))
        {
            DrawSettings(selection.Settings, {});
            ImGui::TreePop();
        }
        ImGui::TreePop();
    }
    if (showSearchResult && ImGui::TreeNode("Advanced details"))
    {
        DrawSearchDetails(run);
        DrawReusedWindows(run);
        ImGui::TreePop();
    }
    ImGui::PopID();
}

bool BistroComparePanel::MatchesHistoryFilters(const Run& run) const
{
    return (_filters[0].empty() || _filters[0] == run.MapName) &&
        (_filters[1].empty() || _filters[1] == run.DisplayMode) &&
        (_filters[2].empty() || _filters[2] == run.Output);
}

void BistroComparePanel::ShowRunList()
{
    _historyRun.clear();
    _historyPass = 0;
    _drawnCard.clear();
    _showComparison = false;
}

void BistroComparePanel::DrawRunList()
{
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("Saved runs");
    const auto buttonWidth = [](const char* label) {
        return ImGui::CalcTextSize(label).x + 2.f * ImGui::GetStyle().FramePadding.x;
    };
    BistroPlot::ContinueRowIfFits(buttonWidth("Refresh"));
    if (ImGui::Button("Refresh")) Refresh();
    if (!_runs.empty())
    {
        BistroPlot::ContinueRowIfFits(buttonWidth("Filters"));
        if (ImGui::Button("Filters")) ImGui::OpenPopup("History filters");
    }
    if (ImGui::BeginPopup("History filters"))
    {
        constexpr const char* labels[]{"All maps", "All modes", "All resolutions"};
        for (size_t i = 0; i < _filters.size(); ++i)
        {
            ImGui::PushID(labels[i]);
            ImGui::SetNextItemWidth(14.f * ImGui::GetFontSize());
            if (ImGui::BeginCombo("##filter", _filters[i].empty() ? labels[i] : _filters[i].c_str()))
            {
                if (ImGui::Selectable(labels[i], _filters[i].empty())) _filters[i].clear();
                for (const auto& option : _filterOptions[i])
                    if (ImGui::Selectable(option.c_str(), option == _filters[i])) _filters[i] = option;
                ImGui::EndCombo();
            }
            ImGui::PopID();
        }
        ImGui::EndPopup();
    }
    if (!_notice.empty()) ImGui::TextWrapped("%s", _notice.c_str());
    if (_runs.empty())
    {
        if (_notice.empty()) ImGui::TextUnformatted("No saved runs. Start a benchmark from Setup.");
        return;
    }

    std::vector<const Run*> visible;
    for (const auto& run : _runs)
        if (MatchesHistoryFilters(run)) visible.push_back(&run);
    if (visible.empty())
    {
        ImGui::TextUnformatted("No runs match these filters.");
        if (ImGui::Button("Clear filters")) _filters = {};
        return;
    }
    if (std::any_of(_filters.begin(), _filters.end(), [](const auto& value) { return !value.empty(); }))
    {
        BistroPlot::ContinueRowIfFits(buttonWidth("Clear filters"));
        if (ImGui::Button("Clear filters")) _filters = {};
    }

    const float em = ImGui::GetFontSize();
    const float width = ImGui::GetContentRegionAvail().x;
    const bool compact = width < 42.f * em;
    const bool dateOnly = width < 19.f * em;
    if (!compact) ImGui::PushStyleVarX(ImGuiStyleVar_CellPadding, ImGui::GetStyle().FramePadding.x);
    const bool showTable = ImGui::BeginTable("Recorded runs", compact ? 3 : 6,
        ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_SizingFixedFit |
        ImGuiTableFlags_PadOuterX | ImGuiTableFlags_ScrollY);
    if (!compact) ImGui::PopStyleVar();
    if (!showTable) return;
    ImGui::TableSetupColumn("Run");
    if (!compact)
        for (const char* label : {"Mode", "Output", "Status"}) ImGui::TableSetupColumn(label);
    ImGui::TableSetupColumn("Recorded");
    ImGui::TableSetupColumn("FPS");
    ImGui::TableSetupScrollFreeze(0, 1);
    ImGui::TableHeadersRow();
    auto padding = ImGui::GetStyle().CellPadding;
    padding.y = std::ceil(2.f * padding.y + .5f * ImGui::GetTextLineHeight());
    ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, padding);
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, {ImGui::GetStyle().ItemSpacing.x, 2.f * padding.y});
    ImGuiListClipper clipper;
    clipper.Begin(int(visible.size()));
    while (clipper.Step())
        for (int row = clipper.DisplayStart; row < clipper.DisplayEnd; ++row)
        {
            const auto& run = *visible[row];
            const auto& status = run.FinalStatus.empty() ? run.StopReason : run.FinalStatus;
            ImGui::PushID(run.Id.c_str());
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            if (ImGui::Selectable(run.MapName.c_str(), false, ImGuiSelectableFlags_SpanAllColumns))
                _historyRun = run.Id;
            ImGui::SetItemTooltip("%s%s%s", run.Label.c_str(), run.Output.empty() ? "" : "  |  ", run.Output.c_str());
            if (!compact)
            {
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(run.DisplayMode.c_str());
                ImGui::TableNextColumn();
                ImGui::TextDisabled("%s", run.Output.c_str());
                ImGui::TableNextColumn();
                const auto color = status == "error" || status == "cancelled" || status == "invalid measurement"
                    ? ImGui::ColorConvertU32ToFloat4(ComparisonColors[1]) : ImGui::GetStyleColorVec4(ImGuiCol_Text);
                ImGui::TextColored(color, "%s", status.c_str());
            }
            ImGui::TableNextColumn();
            const auto timeStart = dateOnly ? run.Timestamp.find(' ') : std::string::npos;
            ImGui::TextDisabled("%.*s", int(std::min(timeStart, run.Timestamp.size())), run.Timestamp.c_str());
            ImGui::TableNextColumn();
            if (run.SummaryFps && (run.FinalStatus.empty() || run.FinalStatus == "completed" ||
                run.FinalStatus == "target reached" || run.FinalStatus == "confirmed within tolerance" ||
                run.FinalStatus.rfind("reserve", 0) == 0))
                ImGui::TextColored(ImGui::GetStyleColorVec4(ImGuiCol_CheckMark), "%.1f", *run.SummaryFps);
            ImGui::PopID();
        }
    ImGui::PopStyleVar(2);
    ImGui::EndTable();
}

size_t BistroComparePanel::PassCount() const
{
    return std::accumulate(_runs.begin(), _runs.end(), size_t{}, [](size_t count, const Run& run) {
        return count + run.Passes.size();
    });
}

void BistroComparePanel::DrawHistory(const fs::path& latestCompleted, PresetSelection& pendingPreset, ImFont* headingFont)
{
    _headingFont = headingFont;
    UpdateHistory(latestCompleted);
    if (_showComparison)
    {
        if (ImGui::Button("Back to results")) { _showComparison = false; _drawnCard.clear(); }
        const float buttonTop = ImGui::GetItemRectMin().y;
        const float buttonHeight = ImGui::GetItemRectSize().y;
        constexpr auto heading = "Compare passes";
        ImGui::PushFont(_headingFont, ImGui::GetStyle().FontSizeBase * 1.5f);
        const auto label = ImGui::CalcTextSize(heading);
        BistroPlot::ContinueRowIfFits(label.x);
        const auto pos = ImGui::GetCursorScreenPos();
        if (pos.y == buttonTop)
        {
            ImGui::GetWindowDrawList()->AddText({pos.x, pos.y + .5f * (buttonHeight - label.y)}, ImGui::GetColorU32(ImGuiCol_Text), heading);
            ImGui::Dummy({label.x, std::max(label.y, buttonHeight)});
        }
        else ImGui::TextUnformatted(heading);
        ImGui::PopFont();
        ImGui::Spacing();
        if (ImGui::BeginChild("Pass comparison", {}, ImGuiChildFlags_Borders))
            DrawComparison();
        ImGui::EndChild();
        return;
    }
    const auto selected = std::find_if(_runs.begin(), _runs.end(), [&](const Run& run) { return run.Id == _historyRun; });
    if (selected == _runs.end())
    {
        const auto started = ResultsClock::now();
        DrawRunList();
        if (_historyDrawPending)
        {
            Log::Info("BistroResults", "view=history elapsed_ms=", _historyReadMs + MillisecondsSince(started),
                " runs=", _runs.size(), " passes=", PassCount(), " frame_rows=0 summary_cache=cold");
            _historyDrawPending = false;
        }
        return;
    }

    const int index = int(selected - _runs.begin());
    const auto source = _passLocations.find(_historyPass);
    if (source == _passLocations.end() || source->second.first != index) _historyPass = 0;
    const bool firstDraw = _drawnCard != selected->Id;
    if (firstDraw) ImGui::SetNextWindowScroll({0.f, 0.f});
    if (ImGui::BeginChild("Run summary", {}, ImGuiChildFlags_Borders))
    {
        const auto started = ResultsClock::now();
        const auto alreadyRead = _traceRowsRead;
        const bool cached = selected->DetailsLoaded;
        DrawRun(index, pendingPreset);
        if (firstDraw && _historyRun == selected->Id)
        {
            Log::Info("BistroResults", "view=card elapsed_ms=", MillisecondsSince(started),
                " runs=", _runs.size(), " passes=", PassCount(), " pass_id=", _lastPass.PassId,
                " frames=", _lastPass.FrameCount, " fps=", _lastPass.Timing.Fps, " p95_ms=", _lastPass.Timing.P95,
                " frame_rows=", _traceRowsRead - alreadyRead, " detail_cache=", cached ? "warm" : "cold");
            _drawnCard = selected->Id;
        }
    }
    ImGui::EndChild();
}

void BistroComparePanel::DrawComparison()
{
    if (_loadComparison)
    {
        const auto& reference = _selected[0];
        if (!_comparisonBChosen || (reference.PassId && _selected[1].PassId == reference.PassId))
        {
            _selected[1] = SuggestComparison(reference);
            if (!_selected[1].PassId) _selected[1].Error = "No compatible comparison pass found.";
            _comparisonBChosen = false;
        }
        _loadComparison = false;
    }
    const int columns = ImGui::GetContentRegionAvail().x >= 36.f * ImGui::GetFontSize() ? 2 : 1;
    if (ImGui::BeginTable("Recorded passes", columns, ImGuiTableFlags_SizingStretchSame | ImGuiTableFlags_BordersInnerV))
    {
        for (size_t i = 0; i < _selected.size(); ++i)
        {
            ImGui::TableNextColumn();
            DrawSelection(_selected[i], i);
        }
        ImGui::EndTable();
    }
    for (auto& selection : _selected)
    {
        LoadPassDetails(selection);
        LoadTrace(selection);
    }
    const auto& a = _selected[0];
    const auto& b = _selected[1];
    if (a.Samples.empty() && b.Samples.empty()) return;
    ImGui::Spacing();
    _fps = BistroPlot::Choice("", "Frame time (ms)", "FPS", _fps);
    const PlotLines lines{PlotLine{a.Samples.empty() ? nullptr : &a, a.Mode}, PlotLine{b.Samples.empty() ? nullptr : &b, b.Mode}};
    DrawPlots(lines, _fps, 0.);
    if (a.Samples.empty() || b.Samples.empty()) return;
    ImGui::SeparatorText("Run differences");
    const bool comparable = EquivalentWorkload(a, b);
    if (!comparable)
        ImGui::TextWrapped("Speed deltas require matching replay state, image settings and render workload.");
    const auto reference = "A / " + a.Mode, comparison = "B / " + b.Mode;
    DrawComparedTimings(a.Timing, b.Timing, reference.c_str(), comparison.c_str(), comparable);
    if ((a.ScopeMeanMs > 0 || b.ScopeMeanMs > 0) && ImGui::TreeNode("Timed CPU scope"))
    {
        if (BeginTimingTable("CPU scope metrics", reference.c_str(), comparison.c_str()))
        {
            MetricComparisonRow("CPU scope mean", a.ScopeMeanMs, b.ScopeMeanMs, comparable);
            MetricComparisonRow("CPU scope P95", a.ScopeP95Ms, b.ScopeP95Ms, comparable);
            ImGui::EndTable();
        }
        ImGui::TreePop();
    }
    if (a.Observed.HasTechniqueDetails() || b.Observed.HasTechniqueDetails())
        DrawTechniques(a.Observed, b.Observed, "Measured GPU placement and techniques", reference.c_str(), comparison.c_str());
    DrawSettings(b.Settings, a.Settings, "Recorded pass settings", comparison.c_str(), reference.c_str());
}
