# CVar и стартовая конфигурация

## Перебор и метаданные

`ConsoleModule{}.GetConsoleVariables()` возвращает отсортированный по имени снимок
всех зарегистрированных CVar. Необязательный префикс фильтруется без учёта регистра:

```cpp
for (auto* variable : ConsoleModule{}.GetConsoleVariables(L"Render."))
{
    const auto name = variable->GetName();
    const auto description = variable->GetDescription();
    const auto type = variable->GetType();
    const auto flags = variable->GetFlags();
    const auto value = variable->GetString();
    const auto enumCount = variable->GetEnumCount();
    // SetFromString(...) applies the same validation as configuration loading.
}
```

`GetType()` различает bool, знаковые/беззнаковые целые, floating point и enum.
`GetString()` возвращает значение без потери точности, пригодное для `SetFromString()`.
Снимок содержит невладеющие указатели: владельцы CVar должны жить до конца обхода;
их уничтожение нужно синхронизировать с обходом. Новая регистрация видна следующему
вызову, удалённые CVar в новые снимки не попадают. Чтение и запись значений защищены
существующим mutex каждой переменной.

Как в [CVar API Unreal](https://dev.epicgames.com/documentation/en-us/unreal-engine/console-variables-cplusplus-in-unreal-engine),
имя, default, описание и флаги задаются при регистрации. Существующие int/float/bool
CVar сохраняют свои типы. Для новых перечислений поддерживается `enum class`:

```cpp
enum class ExampleMode : std::uint8_t { Off, Low, High, Count };
static AutoConsoleVariable<ExampleMode> Mode(L"Render.Example.Mode", ExampleMode::Low,
    L"Example mode: 0 Off, 1 Low, 2 High");
```

`Count` завершает непрерывное перечисление с нуля. Если диапазон начинается
с другого числа, объявите `First` как псевдоним первого значения (например,
`Inherit = -1, Low, High, Count, First = Inherit`); UI сохраняет эти числа в INI.
`GetEnumFirstValue()` возвращает начало диапазона. `GetEnumCount()` возвращает
число значений; `Count` и выходящие за объявленный диапазон значения
автоматически отклоняются. Дополнительный валидатор по-прежнему может сузить диапазон.
Это работает и для `AutoConsoleVariableRef`. Enum без `Count` сохраняет прежнее
числовое поведение, а `GetEnumCount()` возвращает 0.

ImGui выбирает флажок для bool, числовое поле для int/float, выпадающий список названий
для enum с `Count`. `GetEnumValueName(value)` возвращает название значения,
а `GetString()`/INI по-прежнему используют число. Диапазон — `First..Count-1`
(по умолчанию `First=0`); `Count` и псевдоним `First` не добавляют пункты списка.
Имена обычных enum, включая локальные, автоматически извлекаются из сигнатур
шаблонов MSVC при компиляции. Для читаемых подписей объявите метаданные рядом
с enum, в том же namespace:

```cpp
enum class ExampleQuality : std::uint8_t { Off, Low, Mid, High, Count };
PEP_ENUM_METADATA(ExampleQuality,
    PEP_DISPLAY_NAME(Mid, "Medium")
)
```

Варианты без `PEP_DISPLAY_NAME` показывают C++-идентификатор (`Off`, `Low`, `High`).
`PEP_ENUM_METADATA` доступен через `Common/EnumMetadata.h` и `ConsoleVariables.h`.
Отдельный список для каждого CVar не нужен. Такой подход к display-name metadata
взят из [UENUM/UMETA Unreal](https://dev.epicgames.com/documentation/en-us/unreal-engine/metadata-specifiers-in-unreal-engine).
Подписи не участвуют в парсинге и сохранении значений.

Описания и допустимые диапазоны доступны при наведении. Группы
получаются из всего имени до последней точки: `Render.UI.Count` и `Render.UI.Size`
попадают в `Render.UI`, `Render.AO.SSAO.Samples` — в `Render.AO.SSAO`.
Уровни качества эффектов, провайдеры SR/FG, реализация AO и точка его выполнения —
типизированные enum, поэтому показываются выпадающими списками. Радиусы,
количества и лимиты остаются числовыми. Отдельного списка переменных или вариантов
в UI нет; реестр перечитывается каждый кадр.
**F1** скрывает/открывает окно. По умолчанию виден весь реестр; поиск фильтрует
его по имени. Изменения сразу записываются в `Config/EngineOverride.ini` рядом с exe
и автоматически загружаются при следующем запуске. Параметры **readonly** можно
сохранить в UI; активное значение меняется только после перезапуска.

`App.Particles.CountScale` — runtime-CVar **Bistro App**, default **1**.
Домножает авторские количества частиц восьми эффектов: **1** = 250000,
**4** = 1000000, **1.25** = 312500, **0.6** = 150000, **0.5** = 125000.
Любые положительные дробные множители сохраняются. Только при **<=0** используется default **1**.
Нефинитные значения и множители выше **4194304/250000** отклоняются.
Доступна через INI рядом с App.exe, `-App.Particles.CountScale=4` и C++ `SetFromString`.
Изменение пересоздаёт пулы и сбрасывает симуляцию; переходный кадр не включать
в бенчмарк. Эту CVar не добавлять в общий INI программ, которые не подключают
настройку Bistro. [Эффекты, доли и команды измерения](rendering/scene-techniques.md).

`App.RenderInBackground` (`bool`, по умолчанию `true`) оставляет рендер, таймер и генерацию кадров работающими после Alt+Tab. `false` возвращает паузу при потере фокуса. Настройка доступна в INI и во время работы через `SetFromString("0")` / `SetFromString("1")`; применяется даже когда приложение уже на паузе. В фоне управление камерой с клавиатуры отключено. Сворачивание и перетаскивание/изменение размера окна по-прежнему ставят приложение на паузу.

`Render.Graph.ReuseTextures` (`bool`, по умолчанию `true`) включает переиспользование совместимых временных текстур render graph. Изменение во время работы дожидается GPU и пересобирает граф; `false` оставляет отдельные ресурсы для сравнения изображения и памяти. Подробности: [render graph](rendering/render-graph.md).

Параметры AMD SSSR/Reflections Denoiser: [defaults, ranges, presets и runtime-поведение](sssr.md#runtime-controls).
Runtime-параметры `Render.MotionBlur.*`, их единицы, ranges и независимость ручных
overrides от Off/Low/Mid/High описаны в [motion-blur.md](motion-blur.md#runtime-cvars).

`BenchmarkEngine` применяет конфигурацию в своём конструкторе, до создания членов производного приложения (включая Jobs), окна и модулей. Все статические CVar к этому моменту зарегистрированы. Настройки, объявленные позднее, не участвуют в загрузке INI.

Bistro применяет INI ещё раньше, до разбора аргументов запуска: `-Loading.TransientBudgetMiB=...` переопределяет значение из INI. Повторная инициализация конфигурации в конструкторе ядра не перечитывает файл.

Приложение ищет `Config/Engine.ini` относительно своего exe, независимо от текущей рабочей папки. Для Bistro сборка копирует туда [дефолты проекта](../Apps/App/Config/Engine.ini). При запуске Bistro читает базовый файл, затем при наличии `Config/BistroQueueDefaults.ini` и последним `Config/EngineOverride.ini`. Значения отсутствующих ключей наследуются из предыдущего слоя или из C++.

```ini
[ConsoleVariables]
Render.NumFrames = 3
Jobs.ThreadCount = 0
Jobs.BatchSize = 64
```

Любая ошибка синтаксиса, неизвестная секция/CVar, недопустимое значение или ошибка чтения прекращает загрузку. Путь, номер строки и причина дописываются в `Logs/Engine.log` рядом с exe, после чего выбрасывается `ConsoleConfigError`. Все три приложения завершаются с ненулевым кодом без создания окна или диалога. Если лог невозможно записать, запуск всё равно прерывается, а сообщение также выводится в stderr/отладчик.

INI разбирает [inih r62](https://github.com/benhoyt/inih/tree/r62), подключённый как submodule. После клонирования проекта выполните `git submodule update --init --recursive`. Поддерживаются UTF-8 с BOM или без него, секция `[ConsoleVariables]`, комментарии `;` и `#` в начале строки и `;` после значения. Многострочные значения отключены; максимальная длина строки — 4093 байта без перевода строки. Повторная запись имени переопределяет предыдущую, регистр имени CVar не учитывается.

## Флаги и запись

| Флаг | Во время стартовой настройки | После её завершения |
| --- | --- | --- |
| `Default` | Чтение и запись | Чтение и запись |
| `ReadOnly` | Чтение и запись | Только чтение |

`ReadOnly` не означает константу из C++: INI может переопределить начальное значение. Фаза записи закрывается после успешной загрузки конфигурации, до создания ресурсов приложения. Повторный `Initialize()` не открывает её снова; повторная загрузка INI после запуска запрещена.

```cpp
static AutoConsoleVariable<float> Exposure(
    L"Render.Exposure", 1.0f, L"Positive exposure multiplier",
    EConsoleVariableFlags::Default,
    [](float value) { return value > 0; });

const bool changed = Exposure.SetValue(1.25f);
const bool parsed = console.FindConsoleVariable(L"Render.Exposure").SetFromString("1.5");
```

`SetValue()` и `SetFromString()` после завершения стартовой настройки сразу
сохраняют изменения в INI. `SetConfigFromString()` дополнительно разрешает
сохранить будущее значение `ReadOnly`, не меняя активное. `GetConfigString()`
показывает это будущее значение, а `GetString()` и типизированные getters — активное.
Все setters возвращают `false` при недопустимом значении или ошибке сохранения
и оставляют активное/будущее значение и исходный файл нетронутыми. Ошибка записи
попадает в лог. INI заменяется атомарно; существующие комментарии, порядок, BOM
и форматирование строк сохраняются, отсутствующие ключи дописываются.
Изменения до завершения стартовой настройки не записываются обратно при чтении INI.

Поддерживаются арифметические типы и enum (числовое значение underlying type); строки пока не поддерживаются. Целые числа — десятичные, bool — `true`, `false`, `1`, `0`. Переполнение, лишние символы, NaN и бесконечность отклоняются. Допустимые значения enum ограничивает переданный валидатор.

`Render.NumFrames` имеет флаг `ReadOnly` и принимает положительные значения, представимые как `int`, поскольку часть потребителей использует `GetInt()`. После создания GPU-ресурсов менять число кадров нельзя.

`Jobs.ThreadCount` имеет флаг `ReadOnly`, тип `int` и значение по умолчанию `0`. При значении `<= 0` общий пул приложения использует число логических потоков оборудования (минимум один); при положительном значении — ровно указанное число, включая вызывающий поток. Например, `4` означает три worker-потока и вызывающий поток. Настройка применяется до загрузки сцены к общему пулу ECS/подготовки объектов и загрузчика. Для изменения количества потоков требуется перезапуск приложения.

`Jobs.BatchSize` имеет флаг `ReadOnly`, тип `int`, значение по умолчанию `64` и принимает только положительные числа. Определяет минимальное число элементов диапазона enkiTS для вызовов Schedule без явного размера пакета; последний остаток может быть меньше, а планировщик может объединять больше элементов в диапазон. Явный аргумент размера пакета перед dependency переопределяет настройку для конкретного вызова. Цепочка систем приложения и начальное заполнение indirect-шаблонов используют общий дефолт; импорт и декодирование текстур явно используют один элемент. Для подбора значения достаточно изменить INI рядом с exe и перезапустить приложение, пересборка не требуется.

Размер пакета измеряется в элементах и не задаёт выравнивание кэш-линии. Для устранения false sharing нужно также учитывать адреса массивов, размеры/шаги элементов и фактические записи; enkiTS не гарантирует границы диапазонов на кэш-линиях. Автоматическое выравнивание или padding данных не выполняется.

`Loading.TransientBudgetMiB` использует `Default` и принимает только положительные целые значения; неверный бюджет в INI отклоняется до начала загрузки сцены.

Дубликат зарегистрированного имени и пустое имя отклоняются исключением и в Debug, и в Release. `TryFindConsoleVariable()` возвращает `false`/`nullptr` для отсутствующей переменной; `FindConsoleVariable()` выбрасывает исключение для обязательной настройки.

## Потоки и время жизни

Прикладные CVar объявляются как `static AutoConsoleVariable` в `.cpp`, чтобы регистрироваться до чтения INI. Общие настройки не определяются как `static` в заголовках: это создаёт отдельный экземпляр на каждую единицу компиляции. Для бюджета загрузки используются функции из `LoadingSettings.h`, а сам объект скрыт в `LoadingSettings.cpp`. Локальные CVar в тестах намеренно проверяют регистрацию и уничтожение объектов.

Чтение и запись значения через CVar сериализованы; `GetValue()` возвращает копию. Регистрацию, уничтожение и загрузку INI выполняйте без параллельных читателей: найденные указатели не продлевают жизнь объекта. Для `AutoConsoleVariableRef` внешнее значение должно жить дольше CVar; прямой доступ к нему обходит флаги, проверку и блокировку. Для новых настроек предпочтителен владеющий `AutoConsoleVariable`.

## Проверка

### Общие CVar

Из Developer PowerShell Visual Studio, в корне репозитория:

```powershell
New-Item -ItemType Directory -Force Build/CVarTests/Manual | Out-Null
cl /nologo /utf-8 /std:c++17 /EHsc /W4 /Z7 /DFMT_HEADER_ONLY /IEngine/Engine.Core/Include /IExternal/External.Libraries/inih /IExternal/External.Libraries/spdlog/include /DINI_STOP_ON_FIRST_ERROR=1 /DINI_ALLOW_MULTILINE=0 /DINI_CALL_HANDLER_ON_NEW_SECTION=1 /DINI_MAX_LINE=4096 Engine/Engine.Core/tests/ConsoleVariableTests.cpp Engine/Engine.Core/src/ConsoleModule.cpp Engine/Engine.Core/src/Logger.cpp Engine/Engine.Core/src/RuntimePaths.cpp Engine/Engine.Core/src/BenchmarkEngine.cpp Engine/Engine.Core/src/GameTimer.cpp External/External.Libraries/inih/ini.c /FoBuild/CVarTests/Manual/ /FeBuild/CVarTests/Manual/ConsoleVariableTests.exe /link kernel32.lib
Build/CVarTests/Manual/ConsoleVariableTests.exe
```

Для проверки Release добавьте `/DNDEBUG /O2`. Тест намеренно вызывает ошибку запуска и проверяет её запись в лог. Он использует свой `Config/Engine.ini` рядом с тестовым exe и отказывается перезаписывать существующий файл.

## Frustum light grid

`Render.Lighting.Cluster.TileSize` (64 pixels, 8..1024),
`Render.Lighting.Cluster.DepthSlices` (32, 1..128) and
`Render.Lighting.Cluster.FarDepthCm` (100000 cm, finite 1..1e9) are statically
registered `ReadOnly` variables: set them in the executable INI and restart.
The last slice covers farther visible geometry. CPU filling uses the shared
`Jobs.ThreadCount` pool, with `Jobs.BatchSize` as its maximum batch size.
See [CPU frustum grid and benchmarks](rendering/clustered-lighting.md).

## Ambient occlusion

`Render.AO.*` settings are runtime writable. Algorithms, preset inheritance, units,
defaults and ranges are listed in [ambient-occlusion.md](ambient-occlusion.md).
## Локальные отражения

`Render.Reflection.Enabled` и `Render.Reflection.Quality` — глобальные runtime Default CVar. Остальные параметры принадлежат `ReflectionProbeComponent` и изменяются из C++; единицы, диапазоны, пресеты и наследование описаны в [reflection-probes.md](reflection-probes.md). Регистрация находится в `GDX12ReflectionProbes.cpp`. `ReflectionProbeTests.exe --cpu` содержит проверки глобальных CVar и сохранения авторских параметров при смене качества. После переноса параметров в компонент проверки не запускались по новому указанию.

## GPU particles

`Render.Particles.Enabled=true` и `Render.Particles.Quality=2` — единственные
глобальные controls техники, оба runtime `Default`. Quality принимает 0 Off,
1 Low, 2 Mid, 3 High. Параметры отдельных эмиттеров задаются через
`ParticleEmitterComponent::SetSettings`, без CVar-дублей. API, единицы, значения,
наследование и ограничения описаны в [gpu-particles.md](rendering/gpu-particles.md).
Регистрация — `GDX12Particles.cpp`; проверки реализации пока не запускались.
## Depth of field

`Render.DOF.*` uses runtime-writable Default variables for enable, Off/Low/Mid/High,
focus distance in cm, f-number, vertical sensor size, CoC limit, SDK ring budget and
ring merging. Manual overrides survive quality changes; zero restores preset
inheritance. Defaults, units, ranges, HDR/XeSS contracts and checks are documented
in [depth-of-field.md](rendering/depth-of-field.md).

## SkyBox / SkyAtmosphere

`Render.SkyBox.Enabled/Quality` (defaults true/3) and
`Render.SkyAtmosphere.Enabled/Quality` (true/2) are the only global controls for
these component techniques. Quality is 0 Off, 1 Low, 2 Mid, 3 High. All four use
runtime `Default`; startup `Engine.ini` and ConsoleModule writes are supported.
Source selection belongs to World; every asset/optical/LUT parameter belongs to a
component. [API, defaults, units, ranges and integration](sky.md).
Implementation delivery is **unverified**; the author ran no builds/tests/GPU checks.
## Grass и wind

`Render.Grass.Enabled`, `Render.Grass.Quality`, `Render.Wind.Enabled` и
`Render.Wind.Quality` — единственные глобальные controls этих техник, runtime
`Default`. Enabled по умолчанию `true`; Quality `2`, допустимо `0..3`
(Off/Low/Mid/High). Все остальные настройки принадлежат `GrassRenderComponent`
или `WindFieldComponent`. [API, units, ranges, budgets и seams](grass-wind.md).
Реализация автора **НЕПРОВЕРЕНА**: сборки, тесты и GPU-проверки не запускались
по прямому указанию пользователя.
## Fluid / water

Render.Fluid.Enabled (true) and Render.Fluid.Quality (2; 0 Off, 1 Low, 2 Mid, 3 High) are the only global controls, both runtime Default. Solver, source, reset and optics belong to FluidRenderComponent. See [fluid.md](rendering/fluid.md) for its API, ranges, presets and integration contract. Implementation is unverified; no builds or checks were run by the author.
## Skeletal rendering

Only `Render.Skinning.Enabled` (default true) and `Render.Skinning.Quality` (default 2,
0 Off / 1 Low / 2 Mid / 3 High) are global runtime Default CVar. Quality selects
15/30/60 Hz pose evaluation and compute-deformation updates; a component's explicit
update rate survives preset changes. Component API, units, asset ownership and
pass integration are described in [skinning.md](rendering/skinning.md).
Implementation has not been built or tested in the author chat.
## Procedural 2D clouds

`Render.Clouds.Enabled` (bool, default true) and `Render.Clouds.Quality`
(0 Off / 1 Low / 2 Mid default / 3 High) are runtime Default controls.
Noise, colors and animation belong to each `GDX12CloudComponent`; see
[component API and integration](rendering/clouds.md). No clouds are attached to Bistro.

Текущий статус обеих групп: код интегрирован в корневую ветку; центральные проверки и ограничения второй группы — в [отчёте интеграции](rendering/second-group-integration.md). Фразы о непроверенной авторской реализации выше относятся к исходной передаче агентами.

## Апскейлеры и генерация кадров

Все настройки ниже — runtime `Default`, доступны из стартового INI и через `SetValue`/`SetFromString` существующего ConsoleModule. INI после запуска не перечитывается.

| CVar | Default | Значения |
| --- | --- | --- |
| `Render.Upscaler.Provider` | `1` | `0` Native, `1` XeSS, `2` FSR, `3` DLSS, `4` NIS |
| `Render.Upscaler.Quality` | `0` | `0` SDK default, `1` NativeAA, `2` Quality, `3` Balanced, `4` Performance, `5` UltraPerformance, `6` UltraQuality, `7` UltraQualityPlus |
| `Render.FrameGeneration.Provider` | `0` | `0` Off, `1` AMD, `2` NVIDIA, `3` Intel |
| `Render.Reconstruction.Restart` | `0` | Беззнаковая 64-битная ревизия; изменение значения принудительно пересоздаёт текущие SR/FG contexts на следующей границе кадра |

XeSS default — Ultra Quality Plus; FSR/DLSS/NIS default — Quality. XeSS принимает все перечисленные качества; FSR — Default/NativeAA/Quality/Balanced/Performance/UltraPerformance; DLSS — также UltraQuality при доступности в SDK; NIS — Default/Quality/Balanced/Performance. Запрос отсутствующего качества или недоступного SDK даёт native fallback с причиной, а не скрытую смену производителя. FG независимо ограничивается совместимостью GPU/driver/SDK; при отказе остаётся Off. Поддерживается один промежуточный кадр (2x).

```ini
[ConsoleVariables]
Render.Upscaler.Provider = 1
Render.Upscaler.Quality = 0
Render.FrameGeneration.Provider = 0
```

```cpp
auto console = BenchmarkEngine::GetLocator().GetModule<ConsoleModule>();
console->FindConsoleVariable(L"Render.Upscaler.Provider").SetFromString("2");
console->FindConsoleVariable(L"Render.FrameGeneration.Provider").SetFromString("3");
console->FindConsoleVariable(L"Render.Reconstruction.Restart").SetFromString("1");
// Следующий принудительный restart: новая ревизия, например 2.
```

Requested/effective режимы, причина fallback и поколения контекстов доступны через `RenderModule::GetReconstructionStatus()` и `GetFrameGenerationStatus()` на потоке рендера. Смена настроек допускает ожидание GPU и пересоздание presentation; сцена/ассеты сохраняются. Pause/minimize/resize приостанавливают FG. Счётчик `GeneratedFrames` относится к текущему поколению FG: AMD учитывает успешные generation dispatches, Intel/NVIDIA — дополнительные presented frames из SDK status.

Вывод остаётся SDR с существующим Reinhard/sRGB: `scene-linear HDR → SR → Reinhard/sRGB → FG presentation → Present`. Native и NIS не включают temporal jitter; temporal SR включает его. [Текущий граф](rendering/current-render-graph.md), [пакеты SDK](../External/ReconstructionSDKs.md).
