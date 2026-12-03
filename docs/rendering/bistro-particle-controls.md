# Bistro particle controls

Set `Render.Particles.Quality` in Setup or in the Bistro `[ConsoleVariables]` section.
Each preset sets the total simulation budget across the eight emitters.

| Quality | INI value | Particles |
|---|---:|---:|
| Off | 0 | 0 |
| Low | 1 | 250 000 |
| Mid (default) | 2 | 500 000 |
| High | 3 | 1 000 000 |
| Epic | 4 | 2 000 000 |

The same budget drives the emitters, the benchmark and its VRAM estimate.
The emitters share it in proportions of 4, 3, 2, 2, 2, 1, 1 and 1.
`Render.Particles.Enabled=false` disables the effect for any preset.

When loading an older INI, Bistro uses its saved quality level, or the current quality
if the file only specifies `Count` or `CountScale`. To carry forward a configuration
that used `Count=0` to disable particles, select Off. Historical results retain
the population recorded during the original pass.

| Other particle controls | Default | Meaning |
|---|---:|---|
| `Render.Particles.Integrator` | 1 | 0 for analytic drag, 1 for semi-implicit Euler |
| `Render.Particles.Volume.Enabled` (Debug) | false | Override the spawn box for emitters without a map-authored volume |
| `Render.Particles.Volume.HalfExtentX/Y/Z` (Debug) | 100 | Emitter-local box half-size per axis, in cm |

With the volume override off, every effect retains its authored spawn shape and
dimensions. Turning it on fills the selected box at spawn and confines particle
centres to that box for their whole life. The box follows the emitter transform,
including rotation/scale. A boundary clamps the centre and reflects its incoming
local velocity using the emitter's existing collision restitution. This is a
simulation domain, not just spawn dimensions; sprite/mesh size can extend beyond
the centre bounds. A boundary hit discards the remaining travel in that substep;
very small boxes/high speeds need more substeps or a future swept multi-hit
solver for accurate bounce timing. Existing screen-depth collision remains independent.

Count/spawn/domain changes reset the affected live pools and histories; exclude
that frame from timing. Integrator changes preserve live particles and velocities.
Unchanged controls do not reset pools. Disabling the volume restores each authored
shape/dimensions. The existing firefly geometry, atlas, colors, depth collision and
pause/world time-scale path remain in use.

The algorithm selection is literal. The original MGPU
`MGPU-Particles/Shaders/ComputeParticle.hlsl` advances velocity with force and then
advances position with the new velocity (semi-implicit Euler). Its shared shader
uses the same algorithm; no vortex/curl algorithm family was found. Mode 1 uses
that integrator with PEPEngine's existing acceleration and wind/drag forces. Mode 0
preserves the existing analytic drag velocity update and trapezoidal position.
Blending and spawn shape are not presented as simulation algorithms.

`BistroParticleControlsChecks.h` checks budget/default compatibility, invalid
input, runtime propagation and stable pool revisions. The GPU fixture in
`ParticleSimulationControlsChecks.h` compares actual particle motion readback to
independent .5 cm/1 cm displacement oracles and to a rotated one-centimetre volume
with reflected velocity and pause. Build/run these through the coordinator's
existing App and SecondGroup test projects; no additional engine is needed.

The green mesh swarm (`BistroPlanterFireflies`) fills the building_02 arch,
centred at `(1399.6, 300, 1369)` cm with a 69-degree yaw. Its layout half-extents
are `(200, 220, 530)` cm: bottom 80 cm, top 520 cm (about 75% of the 688 cm crown
above the paving). Spawn and lifetime confinement inset the box by the largest
mesh radius so the insects clear the road and walls. This authored volume remains
active when the generic volume override is off, and its `App.Bounds` controls are
linked to the emitter just like Dust/Steam. Grass covers the same footprint below.
