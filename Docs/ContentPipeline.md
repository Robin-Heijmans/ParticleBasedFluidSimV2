# Content pipeline: building maps and assets with headless editor Python

Written for the `fluid-content` agent from the work on `Content/DemoGym.umap` (B-041 / B-052, Dec 2026).
Everything here was run and worked unless it is listed under "What failed". Keep this file up to date.

Scripts (all in `Plugins/ParticleBasedFluidSimulation/Scripts/`):

| File | What it does |
|---|---|
| `BuildDemoGym.py` | Builds `/Game/DemoGym` (map) and `/Game/DemoGym/*` (materials, volcano mesh) from scratch. Re-runnable: it deletes the map and rebuilds it. |
| `DemoGymBuild.ps1` | Runs `BuildDemoGym.py` headless (UnrealEditor-Cmd, `-nullrhi`) and greps the log. |
| `DemoGymShots.py` + `DemoGymShots.json` | Runs inside the game: moves cameras, takes screenshots, logs particle counts, on given frames. |
| `DemoGymShots.ps1` | Starts `/Game/DemoGym` in `-game -RenderOffscreen` with `DemoGymShots.py`, collects screenshots and log. `-Shots <list.json>` uses another shot list (keep test lists in the scratchpad). |
| `DemoGymMontage.py` | Tiles screenshots into one labelled PNG (Pillow). |
| `DemoGymKeep.py` | In a running game, destroys every fluid volume except the given labels (to time one area, used by `AtlasBench.ps1`). |
| `AtlasBench.ps1` scenes `demogym`, `demogym:<label>[+<label>]` | GPU timings of the whole DemoGym or of one area (see section 6). |

## 1. Command lines

Only one Unreal process at a time (editor, commandlet, game or build). All scripts abort if one is running.
Build the editor first if C++ changed: `Set-Location '<repo>'; & '.\build_editor.bat' *> <log>` in PowerShell
(`cmd /c` does not work from the agent shell).

Build the map (about 30 s):
```powershell
Set-Location 'D:\.CMGT\Year3\2526-Y3A-PR-ParticleBasedFluidSimulation'
.\Plugins\ParticleBasedFluidSimulation\Scripts\DemoGymBuild.ps1          # look for "DEMOGYM saved True"
```
Under the hood:
```
"C:\Program Files\Epic Games\UE_5.5\Engine\Binaries\Win64\UnrealEditor-Cmd.exe" "<repo>\fluid_simulation.uproject"
  -run=pythonscript -script="<repo>\Plugins\ParticleBasedFluidSimulation\Scripts\BuildDemoGym.py"
  -EnablePlugins=PythonScriptPlugin,EditorScriptingUtilities,GeometryScripting -unattended -nosplash -nullrhi -abslog=<log>
```
- `-EnablePlugins` turns plugins on for this run only (the .uproject is not changed). GeometryScripting is only
  needed to generate meshes (the volcano); the saved map does not depend on it.
- Run it with `Start-Process -Wait -WindowStyle Hidden` and read the `-abslog` file. Grep case-sensitively for
  `DEMOGYM |Error|Traceback|Exception|line [0-9]` (a Python exception shows as `Error:` + `line N`).

Screenshots in the game (about 35 s for 2030 frames):
```powershell
.\Plugins\ParticleBasedFluidSimulation\Scripts\DemoGymShots.ps1 -Name r1 -Out C:\...\scratchpad\shots -Res 1600x900
python .\Plugins\ParticleBasedFluidSimulation\Scripts\DemoGymMontage.py C:\...\montage.png C:\...\shots\r1_1.png C:\...\shots\r1_2.png --cols 3 --labels "Volcano,River"
```
Under the hood:
```
UnrealEditor.exe "<repo>\fluid_simulation.uproject" /Game/DemoGym -game -RenderOffscreen -unattended -nosplash -nosound
  -ResX=1600 -ResY=900 -windowed -benchmark -fps=60 -EnablePlugins=PythonScriptPlugin -abslog=<log>
  -ExecCmds="py D:/.../Scripts/DemoGymShots.py"
```
- `-benchmark -fps=60` = fixed 1/60 s steps: frame N is exactly N/60 s of simulation, whatever the real frame rate.
  So "settled" is a frame number (the river needs about 900 frames, the lava 1500+).
- Screenshots go to `<repo>\Saved\Screenshots\WindowsEditor\` (the script empties it first and copies them out in time
  order as `<Name>_<i>.png`).
- `HighResShot 1600x900` = clean picture without UI. `shot showui` = includes on-screen messages, use it with
  `Atlas.Debug 1` to see the per-volume line: particles, colliders, emitters, sinks, open faces, memory, and
  "N unsupported collider(s) ignored (static mesh?)". That line is the quickest collider check.
- Edit `DemoGymShots.json` to change the shot list: `[[frame, "cmd"], ...]`, `"quit": frame`. Commands:
  `view:Camera_River`, `cam:x,y,z,pitch,yaw`, `stats` (alive / cap / sleeping / preset / shading model per volume),
  `diag` (world location, **rotation, scaled box extent** of every emitter / sink / collider: the quickest way to see
  whether a collider is where and as big as you think), or any console command.
- **See fluid that scenery hides:** `ShowFlag.StaticMeshes 0` before a shot draws only the fluid (and sky). That is how the
  lava hidden under the ramp was found (section 4). `Atlas.Rendering 0` / `1` around two shots shows what is fluid and
  what is only its glow light.
- Before a timing run, check `nvidia-smi` (the script prints GPU utilisation and warns about Wow.exe).

## 2. Python API that works (UE 5.5)

Map and actors:
```python
EAL = unreal.EditorAssetLibrary
if EAL.does_asset_exist("/Game/DemoGym"): EAL.delete_asset("/Game/DemoGym")
world = unreal.EditorLoadingAndSavingUtils.new_blank_map(False)          # False = no default sky/floor; not World Partition
sub = unreal.get_editor_subsystem(unreal.EditorActorSubsystem)
a = sub.spawn_actor_from_class(unreal.StaticMeshActor, loc, rot)
a.set_actor_label("Lake_Pier"); a.set_folder_path("DemoGym/3_Lake")      # folders show in the Outliner
unreal.EditorLoadingAndSavingUtils.save_map(world, "/Game/DemoGym")     # returns True
```
- `new_blank_map(False)` gives a classic (non World Partition) level: everything is saved inside the `.umap`, no
  `__ExternalActors__` files. Robin's other maps are not touched. If you ever open a World Partition map, its actors are
  separate files under `Content/__ExternalActors__/<Map>/` and belong to the map.
- `unreal.Rotator(roll=, pitch=, yaw=)`: always use keywords (positional order is roll, pitch, yaw).
  Sign checks: positive pitch turns +X **up**, positive roll turns +Y **down** (BuildDemoGym computes `PD`/`RU` from
  `get_forward_vector()` / `get_right_vector()` so the tables do not depend on it).
- Placing things in a fluid volume's local frame: `unreal.MathLibrary.transform_location(unreal.Transform(loc, rot, scale), V(x,y,z))`
  and `unreal.MathLibrary.compose_rotators(local_rot, volume_rot)` (see `class Frame` in BuildDemoGym.py).

Materials (one master + instances):
```python
tools = unreal.AssetToolsHelpers.get_asset_tools(); MEL = unreal.MaterialEditingLibrary
mat = tools.create_asset("M_DemoGym_Surface", "/Game/DemoGym", unreal.Material, unreal.MaterialFactoryNew())
e = MEL.create_material_expression(mat, unreal.MaterialExpressionVectorParameter, -500, 0)
e.set_editor_property("parameter_name", "ColorA")
MEL.connect_material_expressions(src, "", dst, "A")                       # "" = default output
MEL.connect_material_property(lerp, "", unreal.MaterialProperty.MP_BASE_COLOR)
MEL.recompile_material(mat); EAL.save_loaded_asset(mat)
mi = tools.create_asset("MI_DemoGym_Sand", "/Game/DemoGym", unreal.MaterialInstanceConstant, unreal.MaterialInstanceConstantFactoryNew())
MEL.set_material_instance_parent(mi, mat)
MEL.set_material_instance_vector_parameter_value(mi, "ColorA", unreal.LinearColor(0.5, 0.42, 0.29, 1))
MEL.update_material_instance(mi); EAL.save_loaded_asset(mi)
```
World-position `MaterialExpressionNoise` lerping two colours gives cheap, non-tiling variation on basic shapes.

Custom HLSL node (used for the tile / brick / slab grid of `M_DemoGym_Surface`, parameter `GridSize` > 0):
```python
c = MEL.create_material_expression(mat, unreal.MaterialExpressionCustom, x, y)
c.set_editor_property("code", "if (Size <= 0) return Base; ... return lerp(Base, Grout, m);")
c.set_editor_property("output_type", unreal.CustomMaterialOutputType.CMOT_FLOAT3)
ci = unreal.CustomInput(); ci.set_editor_property("input_name", "Base")   # CustomInput(input_name=...) raises TypeError
c.set_editor_property("inputs", [ci, ...])
MEL.connect_material_expressions(src, "", c, "Base")                     # inputs are connected by their name
```
The grid uses `VertexNormalWS` to pick the two world axes in the surface, so tiles stay square on any box without UVs.

Generated mesh (GeometryScripting; class names matter):
```python
dm = unreal.DynamicMesh()
unreal.GeometryScript_Primitives.append_revolve_path(dm, unreal.GeometryScriptPrimitiveOptions(), unreal.Transform(),
    [unreal.Vector2D(r, z) for r, z in profile], unreal.GeometryScriptRevolveOptions(), 64, False)
unreal.GeometryScript_Normals.compute_split_normals(dm, unreal.GeometryScriptSplitNormalsOptions(), unreal.GeometryScriptCalculateNormalsOptions())
opts = unreal.GeometryScriptCreateNewStaticMeshAssetOptions(); opts.set_editor_property("enable_collision", False)
sm, outcome = unreal.GeometryScript_NewAssetUtils.create_new_static_mesh_asset_from_mesh(dm, "/Game/DemoGym/Meshes/SM_X", opts)
```
(Not `GeometryScript_MeshNormals`, not `GeometryScript_AssetUtils`.)

Rocks and a rough volcano (Perlin displacement along the normals; BuildDemoGym `rock_asset`, `perlin`, `densify`):
```python
unreal.GeometryScript_Primitives.append_sphere_lat_long(dm, unreal.GeometryScriptPrimitiveOptions(), unreal.Transform(), radius=50.0, steps_phi=14, steps_theta=20)
o = unreal.GeometryScriptPerlinNoiseOptions(); l = o.get_editor_property("base_layer")
l.set_editor_property("magnitude", 13.0); l.set_editor_property("frequency", 0.018); l.set_editor_property("random_seed", 3)
o.set_editor_property("base_layer", l); o.set_editor_property("apply_along_normal", True)
unreal.GeometryScript_MeshDeformers.apply_perlin_noise_to_mesh(dm, unreal.GeometryScriptMeshSelection(), o)
```
Frequency is per world unit (0.004 = ~250 cm bumps on the volcano). A revolved profile needs extra points along it
(`densify`) or the noise has nothing to move. Keep generated rocks 100 units across like the engine sphere, so the
scale maths stays the same. Do not use Python `hash()` to pick variants: it is randomised per process (builds would
differ); use `sum(map(ord, label))`.

Text signs: `TextRenderActor` -> `.text_render`: `set_text(unreal.Text(...))`, `world_size`,
`horizontal_alignment = unreal.HorizTextAligment.EHTA_CENTER` (sic, engine typo), `text_render_color`.

Lighting that looks right with fixed exposure (afternoon):
- `SkyAtmosphere`; `DirectionalLight` (Movable, intensity 9 lux, `atmosphere_sun_light=True`, pitch -32);
  `SkyLight` (Movable, `real_time_capture=True`, intensity 1); `ExponentialHeightFog` (density 0.012, falloff 0.15);
  `VolumetricCloud`.
- `PostProcessVolume` `unbound=True`, settings struct: get it, set `override_<name>=True` and `<name>`, set it back.
  Used: AEM_HISTOGRAM with min = max brightness 1.0 (fixed exposure, comparable shots), bloom 0.4, Lumen GI + reflections.
- "LIGHTING NEEDS TO BE REBUILT" appears in `-game` because the blank map has static-capable objects; harmless with
  movable lights.

## 3. Fluid components from Python

Use the plugin Blueprint so the volume is set up like a user's:
```python
unreal.AssetRegistryHelpers.get_asset_registry().scan_paths_synchronous(["/ParticleBasedFluidSimulation", "/Game/DemoGym"], True)
BP_VOLUME = unreal.load_asset("/ParticleBasedFluidSimulation/BP_FluidVolume").generated_class()   # registry lookup alone fails in the commandlet
a = sub.spawn_actor_from_class(BP_VOLUME, loc, rot); a.set_actor_scale3d(V(s, s, s))
c = a.get_component_by_class(unreal.FluidBoundingVolumeComponent)
NEVER = unreal.PropertyAccessChangeNotifyMode.NEVER
c.set_editor_property("scale_mode", unreal.FluidScaleMode.SCALE_EVERYTHING, NEVER)
c.set_editor_property("preset_asset", None, NEVER)
c.set_editor_property("preset", unreal.FluidPresetType.LAVA, NEVER); c.apply_preset()
c.set_editor_property("box_extents", V(95, 18, 45), NEVER)              # local units, scaled by the actor scale
c.set_editor_property("spawn_box_sizing", unreal.FluidSpawnBoxSizing.MANUAL, NEVER)
# spawn_box_extents, spawn_box_offset, num_particles_x/y/z, start_empty, max_particles (0 = spawn count)
```
Presets: `FluidPresetType` WATER, BLUE_WATER, LAVA, MOLTEN_GOLD, ... CUSTOM. **PostLoad re-applies a non-Custom
preset**, so if you change the Look (waves, colours) set `preset = CUSTOM` last, or the edit is lost on load.

Nested structs: get, change, set back.
```python
of = c.get_editor_property("open_faces"); of.set_editor_property("pos_x", True); c.set_editor_property("open_faces", of)
wm = c.get_editor_property("wave_maker")      # enabled, face (FluidVolumeFace.POS_X), stroke, period, irregularity, start_up_time
look = c.get_editor_property("look"); wv = look.get_editor_property("waves")   # enabled, amplitude, wavelength, speed, direction, choppiness
wv.set_editor_property("enabled", True); look.set_editor_property("waves", wv); c.set_editor_property("look", look)
rq = c.get_editor_property("render_quality"); rq.set_editor_property("density_map_resolution", 192); c.set_editor_property("render_quality", rq)
```

Adding emitters, sinks and colliders to a placed actor (instance components):
```python
SDS = unreal.get_engine_subsystem(unreal.SubobjectDataSubsystem); SDL = unreal.SubobjectDataBlueprintFunctionLibrary
handles = SDS.k2_gather_subobject_data_for_instance(a)
parent = [h for h in handles if isinstance(SDL.get_object(SDL.get_data(h)), unreal.FluidBoundingVolumeComponent)][0]
h, fail = SDS.add_new_subobject(unreal.AddNewSubobjectParams(parent_handle=parent, new_class=unreal.FluidSinkComponent, blueprint_context=None))
SDS.rename_subobject(h, unreal.Text("Sink_Drain"))
sink = SDL.get_object(SDL.get_data(h))
```
**Gotcha: adding a component re-runs the Blueprint construction script and replaces the actor's components.** A
volume component reference taken before the add points to a discarded object; properties set on it are silently lost.
Always re-fetch (`a.get_component_by_class(...)`) after each add (BuildDemoGym's `vc(a)`). Compare handles with
`isinstance` on the object, not `==` on handles.

Units (cost a full iteration):
- **Emitter and sink components use absolute scale (world scale 1).** `radius`, `box_extent` of sinks and the nozzle
  `radius` are **world units**, not the volume's local units. In a volume scaled x5 a sink of extent 13 is 2.6 local
  units: far too small, nothing drains. BuildDemoGym's `nozzle()` / `sink()` multiply by the actor scale.
  `relative_location` of these components is in the parent's (volume's) local space, so positions are local units.
- Emitter `speed` is local units/s. The actual exit speed is at least what `rate` needs through the nozzle area
  (about rate x 5 / (pi r^2) at Target Density 0.2, r local): a small nozzle with a high rate is a fire hose.
- Rest spacing is 1.71 local units at Target Density 0.2 (1 particle ~ 5 cubic local units). Gravity 98.1 local/s^2.

Emitter (`unreal.FluidEmitterComponent`): `placement` NOZZLE (+ `shape` DISC, `radius`, `rate`, `speed`, `spread_angle`,
`speed_jitter`, `fade_in_time`, arrow = component +X) or VOLUME_FACE (`face`, `face_size` Vector2D fraction,
`face_offset`, `speed`; a river inflow). Placing a face inflow exactly (FluidBoundingVolume.cpp): half size =
extent x `face_size`, centre = `face_offset` x (extent - half size) per face axis (side faces: X = across, Y = up). So a
vent 6 high whose bottom sits on a ramp at local z = T in a box of half height BZ: `face_size.y = 3 / BZ`,
`face_offset.y = (T + 3) / (BZ - 3)`. Rate = (width / 1.71) x (height / 1.71) x speed / 1.71 particles/s. A face inflow
pushes a block of fluid at its speed (good for thick lava streams); a fast nozzle makes a thin jet.
Sink (`unreal.FluidSinkComponent`): `shape` BOX (`box_extent`) / SPHERE (`radius`), `max_rate` (0 = everything inside
is removed each step).

**Colliders do not inherit the volume's scale either (cost most of a day).** A Box / Sphere / Capsule component added under
the volume of a scaled actor has world scale 1, like emitters and sinks: `box_extent`, `sphere_radius`,
`capsule_radius`, `capsule_half_height` are **world units**, while `relative_location` is in the volume's local (scaled)
space. BuildDemoGym's `box_collider` / `sphere_collider` / `capsule_collider` multiply the sizes by the actor scale. With
local-unit sizes in a x5 volume the lava ramp was a fifth of its size: the lava fell past it and filled the space
under the ramp, hidden by the ramp meshes; in the x4 river the water spread under the bank meshes (that was the
"stair-stepped waterline"), and the x4 lake rocks were a quarter of their size (the "glass ball" look). Check every new
collider with `diag` (prints the scaled extent).

Colliders: the volume finds colliders with an overlap query on the **PhysicsBody** channel against its Bounds box.
Only Box / Sphere / Capsule components are used; anything else that blocks/overlaps PhysicsBody (static meshes) is
counted as "unsupported collider ignored". So:
- fluid colliders = Box/Sphere/CapsuleComponents added to the volume actor, profile `OverlapAllDynamic`;
- scenery meshes = `set_collision_profile_name("NoCollision")` (a per-channel `set_collision_response_to_channel`
  override does **not** survive save/load, the profile wins); only the ground keeps `BlockAll` and must not overlap a
  volume (keep a gap of a few cm: touching counts);
- fluid volumes must not overlap each other (one volume's Bounds box acts as a collider in the other).
- Make visual rocks/piles ~15 % bigger than their sphere/capsule collider (the density field reaches a little into the
  collider), and let rocks stand well out of the water: a rock top just under the surface reads as a glass dome.

## 4. What failed and why

| Tried | Result | Fix |
|---|---|---|
| Collider extents in local units on a scaled volume | colliders 2.5-5x too small: lava under the ramp, river water under the banks, "glass" rocks | multiply by the actor scale (section 3) |
| Point lights near the fluid (vent light 3000, foundry lamp 1500) with fixed exposure | white washed-out areas | no extra lights; the Lava / metal volumes make their own glow light |
| Lava pool sink that only the far end of the pool reaches, with Max Particles as the regulator | at the cap the vent stops (it only emits what is removed), the whole stream rests and crusts over | rate-limited box sink under the whole pool floor (80 % of the inflow): it always has lava on it |
| River density map 192 against stair-steps | 27.5 MB instead of 10.5 MB, steps stayed | the steps came from the collider scale bug; 128 is clean |
| `CustomInput(input_name=...)` | TypeError | `set_editor_property("input_name", ...)` |
| Asset registry lookup of `BP_FluidVolume` in the commandlet | class not found | `scan_paths_synchronous` + `load_asset(...).generated_class()` |
| Setting volume properties, then adding components | properties lost | re-fetch the component after each add |
| `set_collision_response_to_channel(PhysicsBody, Ignore)` on scenery | lost on load, 6-19 "unsupported colliders" per volume | `NoCollision` profile |
| Sinks/nozzles sized in local units | nothing drained, shower/basin full to the cap, lava pool a brick | multiply by actor scale |
| Lava on a ramp, nozzle vent (several angles / radii) | lumps / invisible stream | (all of this was the collider scale bug) now: Volume Face vent + 25 deg ramp, see section 5 |
| Flat shower tray with a small sphere drain | water never reaches the drain, pool fills to Max Particles, then the stream stops (at the cap the emitter only emits what is removed) | box sink over the whole tray floor (1 local thick) |
| Long Bash heredoc for the build script | shell limit | write files with the Write tool |
| `begin_deferred_actor_spawn`, `k2_set_actor_location_and_rotation` in the game | do not exist in Python | move an existing CameraActor with `set_actor_location_and_rotation` |
| `view:` after `cam:` on Camera_Foundry | `view:Camera_Foundry` shows the moved camera | use `cam:` for every shot, or a separate camera |

Rule of thumb: if a volume sits at `alive == cap` with an emitter, the drain is too weak; the stream visibly stops.

## 5. DemoGym layout and particle budgets (run "f2", 2500 frames = 42 s)

World units cm, player looks +X. Local units per area = volume box units (x actor scale).

| Area (actor) | Preset | Scale | Box (local) | Start / cap | Alive at f2481 | Notes |
|---|---|---|---|---|---|---|
| Volcano (`Lava_Volcano`) | Lava | 5 | 110x24x40, yaw 180 | pool 3 deep / 9000 | ~3220, +52/s (pool filling, ~2 min to the cap) | Volume Face vent -X (6 high, ~257/s, speed 10), 25 deg ramp + levees (7 high) with box colliders, pool 3 deep, rate-limited floor sink 0.8x inflow + overflow sink in the tube, revolved noisy cone mesh |
| Foundry (`MoltenGold_Pour`) | Molten Gold | 2.5 | 30x13x12 | empty (2x2x2 grid) / 5000 | ~235 | nozzle r2.4 150/s from the tipped crucible, mould tray sink, brick hall |
| River (`River_BlueWater`) | Blue Water | 4 | 100x30x14, pitch -0.75 | 0 / 40000 | ~9880, +40/s (inside the banks) | face emitter -X (0.38x0.35, speed 10), weir 4 high, bank-top boxes, 3 stream rocks; density map 128 (10.5 MB) |
| Lake (`Lake_Waves`) | Custom (Blue Water + waves) | 4 | 90x60x12 | 26082 / 26082 | 26082 | Wave Maker +X, Gerstner waves, beach box, 6 capsule piles, 2 rocks |
| Shower (`Shower_Water`) | Water | 2.5 | 16x16x40 | 0 / 1100 | ~207 | nozzle 320/s spread 9, sphere drain + tray-floor box sink |
| Basin (`Basin_Water`) | Water | 2 | 12x8x8 | 117 / 480 | ~283 | tap 90/s, plughole sphere |

Density map resolution: 128 for lava / river / lake, 96 for gold and shower, 64 for the basin (`set_dmap`, constants
`*_DMAP`). GPU memory (bench): 48.9 MB in total (68.6 MB when all were 128). Gold could use a lower cap (alive ~235 of 5000).

## 6. Timings

Bench the whole map and single areas (one UE process per run, about 25 s each, check `nvidia-smi` first; the script
waits while the GPU is busier than `-BusyPercent`):
```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File .\Plugins\ParticleBasedFluidSimulation\Scripts\AtlasBench.ps1 `
  -Project <repo>\fluid_simulation.uproject -Editor 'C:\Program Files\Epic Games\UE_5.5\Engine\Binaries\Win64\UnrealEditor-Cmd.exe' `
  -Scenes 'demogym,demogym:Lava_Volcano,demogym:Shower_Water+Basin_Water' -Runs 2 -Out <scratch>\bench -Label 'DemoGym' -BusyPercent 15
```
- `demogym` = bench scene `showcase` on `/Game/DemoGym` (FluidBenchmark measures every volume of the loaded map and frames
  the camera on them after the warm-up; warm-up 900 frames so the streams have settled).
- `demogym:<label>[+<label>]` also runs `DemoGymKeep.py <labels>`: at frame 20 it destroys every other fluid volume
  (log `ATLASKEEP kept [...]`), so the numbers are that area alone (scenery stays).
- Output: `report.md` (median and p10 per scene, per-pass table), `<scene>_rN_volumes.csv` (alive, memory, max/mean speed).

Results 2026-12-18 (1920x1080 Epic, RTX 3090, 7-9 % background load, median of 2 runs, ms):

| Scene | Particles | Sim | Render | Fluid | GPU total | Memory |
|---|---|---|---|---|---|---|
| whole map (6 volumes) | 36.6k | 1.33 | 3.78 | 5.11 | 10.0 | 48.9 MB |
| Lava_Volcano | 2.1k | 0.20 | 0.80 | 1.00 | 5.9 | 16.1 MB |
| MoltenGold_Pour (dmap 96) | 0.24k | 0.23 | 0.49 | 0.72 | 5.4 | 8.5 MB |
| River_BlueWater | 7.7k | 0.15 | 1.09 | 1.24 | 5.8 | 10.5 MB |
| Lake_Waves | 26.1k | 0.18 | 1.85 | 2.03 | 6.8 | 8.2 MB |
| Shower + Basin (dmap 96 / 64) | 0.5k | 0.54 | 1.00 | 1.54 | 6.2 | 5.6 MB |

Lesson: **the density map pass costs per texel (resolution cubed), not per particle.** With every volume at 128 the
density map was 4.05 of the 5.16 ms render time, and the shower + basin (500 particles) cost 1.54 ms of it, more than
the lake. Lowering the small volumes to 96 / 64 cut the whole-map render to 3.78 ms with no visible change. Sim time is
mostly a fixed cost per volume (sort, dispatches): two tiny volumes cost 0.54 ms. Fewer, larger volumes are cheaper than
many small ones. See `Docs/Performance.md`.
