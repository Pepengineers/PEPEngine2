# Bistro App

`App.vcxproj` is the only application target in `PEPEngine2.sln`. It runs the
Bistro renderer. App.Base, Engine.Core,
Engine.RendererDX12, Engine.UI and External.Libraries remain shared libraries.

Build `Apps/App/App.vcxproj` with Visual Studio 2026/v145, `Release|x64`, then run
`Build/bin/x64/Release/App/App.exe` without arguments. Direct3D 12 and Shader
Model 6.0 or newer are required. DXC follows the adapter up to SM6.8.

## Rendering

`src/BistroApplication.cpp` owns scene setup. `src/Rendering/BistroRenderPipeline`
connects the sole packet graph in `src/Graph` with the techniques in
`src/Techniques`. Engine.RendererDX12 supplies resource management, shader kernels
and SDK integrations. The old default graph, duplicate pass recording and
procedural diagnostic renderer have been removed.

The scene retains the original interior/exterior, point and sun shadows,
reflection probes, grass, the SPH particle basin in `src/Techniques/Water`, particles, walking NPCs/foxes, physics,
offscreen UI canvases and screen UI. The cloud picture retains its secondary
adapter transport. Retired experimental particle/water transports and the old
Editor/Benchmark application targets are not part of this renderer.

### Finding settings in F1 and Engine.ini

Rendering settings are grouped by technique under `Render`. For example, `Render.AO` contains quality, algorithm, adapter, synchronization and queue settings. `Adapter` selects the GPU, `CrossSync` selects which remote publication the primary uses, and `AsyncCompute` requests local COMPUTE work. `Render.Queues.AsyncEnabled=false` forces local work onto DIRECT. Cloud picture, world canvas and game HUD use the same technique hierarchy (`Render.CloudPicture`, `Render.WorldCanvas`, `Render.GameHUD`). Scene population, physics and benchmark controls are under `App`.

Use `Render.Water` for the SPH simulation, `Render.ReflectionProbes` for local probes, and `Render.Sky` for sky and environment lighting. Each local shadow fixture has its own group. Bistro accepts the previous key names when loading startup INIs and benchmark overlays.

### Skeletal deformation placement

In Debug, `Render.Skinning.NPC.Adapter` and `Render.Skinning.Fox.Adapter` select a DXGI hardware
index in Engine.ini. Both default to `-1` (GPU0). Each skeletal component can
also change its own owner with `SetSkinningAdapter`. Instancing batches draws
while each independently animated pose keeps its own deformation order.

A remote owner computes the current frame's pose, including previous positions
for motion vectors. GPU0 imports only the changed vertex ranges before drawing.
Shadows on the same owner can copy those ranges from the owner-local result.

### Shadow placement

Bistro renders shadows on the primary adapter by default. `Render.Shadows.Sun.Adapter`
selects the DXGI hardware index for the far CSM cascades (`-1` keeps all cascades
local). `Render.Shadows.Sun.NearCascades` gives the number of active cascades kept on
GPU0, starting at the camera. Use `0` for an entirely remote CSM or the active
cascade count for an entirely local CSM.

Set the owner and synchronization for each local atlas page in F1 under
**Render → Shadows → Local**, or use `Render.Shadows.Local.Page0.Adapter` and
`Render.Shadows.Local.Page0.CrossSync` in `Config/Engine.ini`. Numbering
starts at zero. Pages without an explicit assignment and pages assigned to
unavailable adapters use the primary GPU. Each face follows the settings of
the page where the packer places it. All pages default to Exact. Startup
ignores legacy fixture `.Adapter` and `.CrossSync` settings.
The Sun uses `Render.Shadows.Sun.CrossSync`.
`1` (Exact) waits on the owner GPU export for the current frame. `3` (Latest)
uses the last compatible depth already in the primary atlas until a newer
export completes. The first publication and changes to the shadow projection,
identity or atlas layout use Exact so that the sampled depth matches its metadata.

For primary hardware index `0` and secondary index `1`, this configuration
places the first two sun cascades on GPU0 and the remaining cascades and local
atlas page 0 on GPU1. Page 0 uses Latest.

```ini
Render.Shadows.Sun.Adapter = 1
Render.Shadows.Sun.NearCascades = 2
Render.Shadows.Sun.CrossSync = 1
Render.Shadows.Local.Page0.Adapter = 1
Render.Shadows.Local.Page0.CrossSync = 3
```

### Early camera DepthNormals

With `Render.DepthNormals.PrepassEnabled = true` (default), an early AO consumer
or a selected inspector preview/readback can request a world-space normal target.
The opaque prepass can also publish complete depth by itself. Opaque particles
in a complete prepass share one set of culled draws with the G-buffer. Their
prepass draw follows particle simulation that reads the mesh and vegetation depth.
World canvases overlay the G-buffer after the prepass and can affect late AO.

Use `--read-texture=Scene.DepthNormals.Normals` or
`--read-texture=Scene.DepthNormals.Depth` to read at the early graph boundary.

### World-space billboards

In F1, open **Render → CloudPicture** to configure the CLOUDS poster. Its material samples the generated texture directly. A remote producer transfers the selected image once to the primary GPU, where both the surface and reflections sample it. `Adapter` selects the producer (`-1` follows the primary GPU). `CrossSync` selects the publication as described below. `Quality` selects the generated texture size: Low 512x254, Medium 1024x512 (startup), High 2048x1024, or Epic 4096x2048. Performance and Quality searches vary this setting. Custom uses `Width` and `Height`. `SpeedScale`, `Enabled` and `AsyncCompute` are in the same group. `AsyncCompute` controls local generation.

NEON DISTRICT and ASTRA have their own UI rendering. Open `Render.WorldCanvas.Atrium` or `Render.WorldCanvas.Terrace` to set the corresponding poster’s `Adapter` and `CrossSync`. Remote mode `1` (default) shows the current frame. Mode `0` shows the previous frame after a current-frame bootstrap. Both use the current frame on the primary GPU.

### Two-adapter synchronization

`Render.Sky.SkyView.Adapter` selects the GPU for the camera-visible SkyAtmosphere
SkyView LUT. The default `-1` keeps it local. Remote `Render.Sky.SkyView.CrossSync=1`
(default) imports the current requested view and reuses it while its key stays
unchanged. Mode `0` displays the exact request of the previous frame, including
frames with unchanged keys. A new history begins with the current request.
Mode `3` displays the newest completed compatible view and repeats the current
image while a newer request is pending. It starts with a local view. If the
secondary ring is busy, subsequent frames retry the latest desired view.
The displayed LUT carries its observer position and planet radius, while the
screen ray and remaining atmosphere parameters use the current frame.
The secondary GPU caches matching transmittance and multiple scattering
tables. Capture sky and IBL continue to run on GPU0.

`Render.Sky.AerialPerspective.Adapter` independently selects the GPU for the active
camera's aerial radiance and transmittance volumes. Its default `-1` runs on GPU0.
`Render.Sky.AerialPerspective.CrossSync=1` imports the current camera's matching pair
before the first draw that samples it. Unchanged inputs reuse the current pair.
SkyView and Aerial Perspective share the input tables when assigned to the same
secondary GPU. Both adapter selectors show GPU names in F1.

In F1, each technique can select its GPU by name. `Render.CloudPicture.Adapter`,
`Render.AO.Adapter`, `Render.Particles.Adapter`, `Render.Water.Adapter` and `Render.Wind.Adapter` use absolute
indices in the same hardware list as the startup-only `Render.Device.PrimaryAdapter`.
The default `-1` and the current primary index both run locally. Techniques can
share a remote GPU or use different ones. Changing a selection takes effect
during the run. In the table, GPU0 means the primary and GPU1 means the selected
remote GPU for that technique.

Use the technique's `CrossSync` setting to choose how GPU0 consumes GPU1 publications. N is
the current frame's order in the publication history. Fence waits run on the
GPU0 import queue. A wait for an already completed export incurs no GPU stall.

| Mode | Who starts GPU1 work | Version used by GPU0 | Wait and first frame | Available techniques |
| --- | --- | --- | --- | --- |
| `0` | Bistro orders N | Exactly Nв€’1 | Wait for Nв€’1 if pending. First uses N, so the first pairs are 1/1, 2/1, 3/2. | Cloud Picture **(default)**, AO, particles, water **(default)**, ProjectedGrid wind |
| `1` | Bistro orders N | Exactly N | Wait for N if pending, including the first frame. | Cloud Picture, AO **(default)**, particles **(default)**, water, ProjectedGrid wind **(default)** |
| `2` | GPU1 advances independently | Newest completed publication | Cloud Picture and water can wait for the first issued export token, then wait on that fence at import. Particles start empty until a snapshot completes. After bootstrap each technique uses completed exports. | Cloud Picture, particles, water |
| `3` | Bistro orders N | Newest completed publication | Starts empty until the first export completes. No wait for pending results at import. | Particles |

For AO, mode `0` reprojects the previous result into the current frame.

### Two-adapter ProjectedGrid wind

Set `Render.Wind.Algorithm = 1` and select a secondary GPU with
`Render.Wind.Adapter`. Its default `-1` runs wind on GPU0. An unavailable
adapter falls back to GPU0. Analytic wind also runs on GPU0.

GPU1 solves each active grass field and the Linden crown field separately.
`Render.Wind.CrossSync = 1` (default) imports that frame's publication.
Mode `0` imports exactly the preceding publication, with ordered/imported
pairs `1/1 в†’ 2/1 в†’ 3/2` at startup. A new or reset field starts with its
current publication. GPU0 waits on the selected export at import.

Grass uses the selected publication's current and previous velocity grids.
When a field repeats, grass uses the repeated grid for both velocity samples.
Linden evaluates its next pose from the selected current grid with its area,
time and resolution, and displays poses in the existing order.

`Render.Wind.LindenResponseOnSecondary = true` evaluates Linden's crown
fragments on the same GPU as its remote ProjectedGrid. The default is `false`.
The selected publication carries one 28-byte response per fragment for Linden
in place of its velocity grids. GPU0 imports the response for vertex deformation
and keeps the existing neutral first pose and displayed pose history. Grass still
imports its velocity grids. Local and Analytic wind keep evaluation on GPU0.

### Remote ambient occlusion

For a local early/late A/B comparison, fix `Render.AO.Implementation`,
`Render.AO.Resolution` and `Render.AO.Quality`, then use these settings in
`Config/EngineOverride.ini` or the CVar editor.

```ini
Render.AO.Adapter = -1
Render.Queues.AsyncEnabled = true
Render.AO.AsyncCompute = true
Render.DepthNormals.PrepassEnabled = true
Render.AO.ExecutionPoint = 2
```

`ExecutionPoint = 2` (Auto) selects early AO when both Async switches are on.
Otherwise Auto selects the late DIRECT path. Set `ExecutionPoint = 1` with
both switches on to run late AO on COMPUTE. `ExecutionPoint = 0` explicitly
requests early AO and uses the selected queue. Disabling the normal prepass
makes local AO use the late path. Early Half AO uses the final G-buffer normals
for its full-resolution upsample.

Set `Render.AO.Adapter` to a secondary DXGI index from the same list as
`Render.Device.PrimaryAdapter`. The default `-1` runs AO locally. An unavailable
adapter, an unsupported grid, or a missing required prepass falls back to local AO.

| `Render.AO.Implementation` | Remote grids (`Render.AO.Resolution`) | GPU0 в†’ GPU1 | Filter |
| --- | --- | --- | --- |
| `0` SSAO | Full (`0`), Half (`1`) | Early depth and material normals | Bilateral on GPU0 or GPU1 |
| `1` HBAO | Half (`1`) | Early half-depth | Bilateral on GPU0 or GPU1 |
| `2` XeGTAO | Full (`0`) | Early depth and material normals | XeGTAO denoise on GPU0 or GPU1 |
| `3` CACAO | Full (`0`), Half (`1`) | Early depth and material normals | CACAO SDK on GPU1 |

SSAO, XeGTAO and CACAO require `Render.DepthNormals.PrepassEnabled = true`. GPU0 prepares
and exports their inputs at the DepthNormals boundary, before the G-buffer.
HBAO Half exports the nearest reversed-Z sample per 2×2 block at the opaque
depth boundary. Its local filter and upsample get the representative pixel's
material normal from the completed G-buffer.
Half-resolution preparation preserves the representative pixel used by SSAO
and by the GPU0 depth/normal-aware upsample. CACAO retains its SDK settings
and the existing padding for small grids.

All four paths support `Render.AO.CrossSync = 1` (current frame, default) and
`0` (exactly the previous frame). The first frame and the first after a history
reset import their own output. GPU0 reprojects delayed AO using G-buffer motion,
both frames' jitter, and the source depth. Invalid pixels use visibility 1.
Resolve and any upsample run on GPU0.

- SSAO and HBAO export one visibility texture. With `Render.AO.BlurOnSecondary = 0`
  (default), GPU0 reprojects before bilateral blur and uses current depth and
  material normals. With `1`, GPU1 filters the source grid before export. SSAO
  uses the exported normals and HBAO reconstructs normals from half-depth.
- XeGTAO keeps the depth pyramid on GPU1. With `BlurOnSecondary = 0`, GPU1
  returns raw R8_UINT terms and R8_UNORM edges when denoise is enabled. GPU0
  denoises on the source grid with that frame's parameters before reprojection.
  With `1`, GPU1 denoises and returns only terms. Zero passes export only raw
  terms and use the raw-terms scale once.
- CACAO returns the SDK's final visibility. Its configured blur passes run in
  the SDK context on GPU1. `Render.AO.BlurOnSecondary` has no effect on CACAO.

Use `--read-texture=Scene.AO.Reprojected` to capture the final `Scene.AO` once
a delayed frame has consumed history.

### Remote SPH water

`Render.Water.Adapter = -1` (default) keeps the local SPH path and
`Render.Water.AsyncCompute` queue selection. Set it to a secondary DXGI index to run SPH
on GPU1. An unavailable adapter falls back to local SPH.

`Render.Water.CrossSync = 0` defaults to exact Nв€’1 when a secondary adapter is
selected. Mode `1` imports exact N. Mode `2` advances SPH on GPU1 with a
monotonic clock scaled by game time and the instance's time scale. GPU0
imports the newest completed display snapshot each visible frame, including
repeats. The first import can use a seed or frozen state while paused. The
producer sleeps on control or fence events when it cannot advance. Changing
mode starts a new publication history and keeps the GPU1 pool and wave phase.
GPU1 sends position and speed.
GPU0 draws with its current camera, HDR and depth. Pausing or hiding water
keeps its pool, and changing GPU owners resets it from the authored seed.

### Remote particles

Set `Render.Particles.Adapter` to a secondary DXGI index from the same list as
`Render.Device.PrimaryAdapter`. The default `-1` runs simulation on GPU0. Marked
transparent emitters with frame-only inputs can use GPU1. Bistro enables this
for Terrace Embers, Interior Dust and Table Steam. These emitters share one
publication. Planter Fireflies use a separate publication and import the
agent interaction field on GPU1. GPU0 imports their result before the opaque
cull and draws both DepthNormals and G-buffer from that choice. GPU0 keeps
frustum culling, sorting, soft-particle depth and all drawing.
Entrance Fountain, Blue Fountain, Street Firebursts and Spark Rain share a
separate publication. GPU1 receives the scene prepass depth and matching camera
constants at the collision point. GPU0 imports their result before transparent
cull. Depth collision and analytic colliders run in the existing particle solver.
An unavailable adapter falls back to local simulation.
Changing the owner resets the pool and preserves the already consumed burst
total for the same emitter revision.

`Render.Particles.CrossSync = 1` (default) imports the exact step ordered by
the current frame. With `0`, the same frame orders step N and imports Nв€’1.
The first frame of each history shows its own step. Changing between these
policies starts fresh publication history and keeps the live GPU1 pool.
With `3`, Bistro orders one step per frame and displays the newest completed
snapshot. The source stays empty until a snapshot completes. Repeated frames
reuse the GPU0 copy. Busy output slots can skip publication while the solver
continues advancing. The bounded input upload ring may wait for prior use
to retire. This is separate from the import, which selects completed exports.
With `2`, GPU1 advances independently using a monotonic clock scaled by
game time. Pause freezes the solver and resume excludes paused time. The
producer sleeps on fences or control events when it cannot publish. GPU0
uses the same completed-snapshot selection and import cache as mode `3`.
Frame-driven modes use the input of the ordered frame. In mode `2`, input-dependent
producers start when the first external input completes and use the newest
complete input at each step.
Repeats and gaps reset particle position, age and rotation history when
there is no immediately preceding displayed step. Camera motion remains.
In Debug, `Render.Particles.LogSnapshots = true` enables a short readback
of remote draw elements that passed the GPU0 particle cull.

### Read back a scene texture by name

Run `App.exe --read-texture=Scene.AO` for a one-shot readback without opening the
inspector. Use an exact name from the scene texture catalog, for example
`Scene.Depth` or `GBuffer.NormalRoughness`. Future techniques can register a
stable name with `SceneTextureInspector::Name`. The source must be a
single-sample texture bound to the GPU0 graph.

After the captured frame slot retires, Bistro writes tightly packed bytes for
subresource 0 to `Logs/SceneTexture.bin` (replacing the previous dump).
`Logs/Engine.log` provides the DXGI footprint format, width, height, depth,
row bytes, and row count. For R32_FLOAT it also reports the finite range,
non-finite count, and visibility counts for values below 0.999 and outside [0,1].

## Startup and controls

The build copies `Apps/App/Config/Engine.ini` to `Config/Engine.ini` beside the executable.
Bistro loads that file, then optional benchmark defaults from `Config/BistroQueueDefaults.ini`,
then user edits from `Config/EngineOverride.ini`. Setup creates the override on the first edit.
Remove an override entry to inherit the project or benchmark setting on the next launch.
If a configured GPU is missing, Bistro falls back to the primary GPU for that run.
Bistro starts at Medium quality with Balanced TAAU (provider 5, quality 3).
With provider 5, quality 0 or 1 selects native TAA. Presets
`2` (Quality), `3` (Balanced), and `4` (Performance) enable TAAU at roughly
67%, 59%, and 50% of output width and height, respectively.
Frame generation defaults to Off (`Render.FrameGeneration.Provider=0`); FSR FG
and XeFG remain available through the same presentation integration.

Use WASD/QE to move, Shift to accelerate and right mouse drag to look. F1 toggles the
settings UI. Debug builds expose the scene bounds controls under `App.Bounds`.

At the default Medium reflection quality, two mirror spheres sit on the terrace
tables. Low starts with one sphere, and each higher level adds a sphere on the
next table. Off removes them all. Both preset searches use this layout.

The scene also starts with one grass patch, one water basin, ten NPCs and five
foxes. Debug builds can override those counts at startup. The default
physics count scale is 1, preserving the original props without tableware copies.

Independent allocator, physics, content and GPU-kernel checks remain standalone.
Fixtures that instantiated the deleted renderer or diagnostic graph were retired;
MotionBlur/DoF kernel fixtures use the same preparation/recording API as App.
Historical reports under `docs/` describe their original binaries and paths.
