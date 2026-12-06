# Backlog

Owned by the `fluid-lead` agent. Other agents tick items and add notes; only the lead reorders.
IDs never change. Format: `- [ ] ID Title — owner — files — done when`.

## Status (2026-12-06)
Both streams and phase 2 are merged on branch `feat/fluid-overhaul` (Robin tested: looks good). Agents now work only in the main project folder, one at a time, no extra worktrees.

### Space decision (binding for both streams)
The simulation runs in the **unscaled local space of `Bounds`**: particles live in
`[-BoxExtents, +BoxExtents]`, every simulation parameter (smoothing radius, spacing, gravity
magnitude, target density, collider shapes) is in these local units. The `Bounds` component
transform (location, rotation, scale) is applied only when drawing (ISM spheres, density map
lookup, raymarch). Gravity direction is rotated into local space; its magnitude is not scaled.
Result: scaling the actor scales the fluid visually without changing its behaviour.

### Game thread → render thread contract
New plain struct `FFluidGPUSettings` in `Source/ParticleBasedFluidSimulation/Public/FluidGPUSettings.h`
(no UObject pointers). Built on the game thread by `UFluidBoundingVolumeComponent::MakeGPUSettings() const`
(implemented in new file `Private/FluidGPUSettings.cpp`), called from
`FFluidExtention::BeginRenderViewFamily` (game thread) and copied into `UParticleBuffers` with
`ENQUEUE_RENDER_COMMAND`. Render-thread code reads only that copy, never `ParentVolume`.
Fields: `FMatrix44f LocalToWorld, WorldToLocal` (Bounds transform incl. scale), `FVector3f LocalExtent`
(unscaled `BoxExtents`), `FVector3f GravityLocal`, `PressureAmplifier, TargetDensity, ViscosityStrength,
CollisionDampening, SmoothingRadius`, `uint32 NumParticles`, render fields (`ExtinctionCoeff`,
`MarchStepSize`, `LightStepSize`, `DensityStepSize`, `DensityMultiplier`, `IndexOfRefraction`,
`NumRefractions`, plus whatever rendering adds), and `TArray<FFluidColliderGPU> Colliders` (added by B-022).
Stream B lands this header + empty `MakeGPUSettings` as its **first commit**; Stream A merges that commit early.

## P0 (broken / blocking)
- [ ] B-001 Merge `feat/fluid-overhaul` into `main` — owner: lead/user — contains `feat/plugin-usability` plus all stream work — done when: PR merged on `origin` (Robin-Heijmans/ParticleBasedFluidSimV2).

## P1 (important)
- [ ] B-025 Scaled volume does not look like the same fluid — owner: gpu-sim (+ rendering) — Robin's observation (PhysicsTestGym, actor scale 1 vs 4, screenshots of 2026-12-06): at scale 4 the particles look much more spread out inside the bigger box; the space grows but the particles behave as before instead of like a scaled-up copy. By the space decision the local-space sim should be identical at any scale, so find what still differs (spawn, time step, collisions with fixed-size world props, CPU vs GPU path, density-map/blob look) — done when: scale 1 and 4 side by side look like the same fluid, or the remaining difference is explained and accepted by Robin. Finding (c46546c): the sim is identical at scale 1 and 4 (measured); the spread-out look is a thin layer of few particles over a big floor, plus gravity magnitude being unscaled by design. Fixed a frame-rate dependent step on the way. Open option for Robin: a "scale gravity with volume" toggle.
- [ ] B-006 External force component does nothing on the GPU — owner: gpu-sim — `ExternalForces` kernel only applies gravity — done when: `UExternalForceComponent` pushes the GPU fluid.
- [ ] B-008 Buffer release / regenerate is unreliable — owner: gpu-sim — `FluidExtention.cpp` (`ReleaseBufferComponents`), `ParticleLibrary.cpp` (`OnUnregister`) — done when: Generate → Remove → Generate and repeated PIE start/stop work without leaks or crashes; two volumes work.
- [ ] B-007 Debug drawing and on-screen messages in hot paths — owner: gpu-sim — `FluidSimulationSystem.cpp`, "RIP: Static mesh detected" — done when: behind an `Atlas.Debug` cvar, off by default.
- [ ] B-011 README — owner: usability — done when: install, "add fluid in 5 steps", property overview, known limits, credits.

## P2 (polish)
- [ ] B-012 Property cleanup — owner: usability — do after both streams merge (touches the whole header) — done when: categories Simulation / Spawning / Rendering / Debug, tooltips and clamps everywhere, saved levels still load.
- [ ] B-013 Live update when editing properties — owner: usability — `PostEditChangeProperty` — done when: changing a setting updates the running fluid without regenerating.
- [ ] B-017 Example content — owner: usability — done when: one clean demo map + `BP_FluidVolume` preset (user creates assets; agent writes steps).

## Done
- [x] B-027 "Black hole" collapse of the fluid into one point — owner: gpu-sim — pressure acceleration had the wrong sign (compressed particles attracted); fixed in both solvers with Lague-style near pressure, non-negative pressure, density floor, coincident-pair direction, wall inset; defaults retuned (PressureAmplifier 20000, TargetDensity 0.2, NearPressureMultiplier 300, ViscosityStrength 20) — saved BP_FluidVolume / PhysicsTestGym still have TargetDensity 5 + SmoothingRadius 3: Robin must reset TargetDensity to 0.2. Note for rendering: rest density is now ~0.2 (was ~0.04), DensityMultiplier may need a look. (commits ba69825, 380c530)
- [x] B-026 Particle count / BoxExtents / spawn / Settings edits did not reach PIE — owner: usability — component registered twice for BP instances and skipped respawn — respawns whenever spawn values differ. (commit 5ded21d)
- [x] B-009 Render thread reads game-thread UObjects; add the settings contract — owner: rendering — `FluidGPUSettings.h/.cpp` (new), `FluidExtention.cpp` (`BeginRenderViewFamily` push), `ParticleLibrary.h/.cpp` (replace `FSimulationSettings`, UB fill blocks in `DispatchFluidMath`/`DispatchFluidRender`, remove `ParentVolume` lookup in `Register`) — done when: no `ParentVolume->` access in render-thread code except collisions/initial upload (B-022); contract above implemented. (commits ef2b541)
- [x] B-002 GPU solver ignores the editor's simulation settings — owner: rendering (was gpu-sim) — `FluidGPUSettings.cpp`, `ParticleLibrary.cpp` — gravity, pressure, target density, viscosity, dampening, smoothing radius come from `Settings` via B-009 — done when: changing `Settings` on the volume changes the GPU fluid, in editor and during PIE. (commits ef2b541)
- [x] B-019 Scale-invariant simulation in unscaled local space — owner: gpu-sim — `FluidBoundingVolume.cpp` (`InitializeParticles`, `UpdateVolumeBounds`, `GetVolumeBounds`), `FluidSimulationSystem.cpp`, `ParticleLibrary.cpp` (`Initialize` buffer/bounds part), `FluidMath.usf` (bounds/collision resolve) — use `GetUnscaledBoxExtent` everywhere, spawn box in the same space, rotate gravity only — done when: a volume with 500 particles behaves the same at actor scale 1 and 4 (CPU and GPU), and collisions still work with a scaled volume. (commits 7943257, a3934d9)
- [x] B-021 CPU debug spheres offset when the volume is not at the origin — owner: gpu-sim — `FluidBoundingVolume.cpp` (`UpdateInstances`, `UpdateMaterials` custom-data WPO offset, `ParticleMesh->SetAbsolute`), `M_ParticleColor` (user, binary) — done when: spheres sit inside the box for any location, rotation and non-uniform scale of the actor. (commits 7943257, 3d76c89)
- [x] B-003 GPU is the default path, CPU spheres are a debug option — owner: usability — `FluidBoundingVolume.h/.cpp` (`RunCPU` default false, hide `ParticleMesh` when off, generate GPU buffers on register in the editor, not only `BeginPlay`) — note: GPU initial positions still come from `InitializeParticles`, keep that independent of `RunCPU` — done when: dragging `BP_FluidVolume` into a level shows raymarched fluid with no spheres; ticking `RunCPU` shows spheres. (commits d20f123)
- [x] B-005 Pressure-force divisor `min(density, ...)` — owner: gpu-sim — `FluidMath.usf:160`, `FluidSimulationSystem.cpp:179`; almost certainly `max` — done when: both solvers match, fluid is stable in `PhysicsTestGym`. (commits a3934d9)
- [x] B-020 Large particle counts work and stay stable — owner: gpu-sim — `FluidExtention.cpp` (`GenerateBufferComponents` 5000 cap → named constant), `ParticleLibrary.cpp` (`Initialize` sizes), `BitonicMergeSort.usf` + sort dispatch in `Shaders.cpp` (non-power-of-two counts), `SpatialHash3D.ush` / `FluidMath.usf` (hash table size, currently `NumParticles`), group counts — if the table size changes, also update the one `GetKeyFromHash` call in `RenderPrep.usf` and `FRenderPrepParams` (agreed exception) — done when: 50k+ particles run at interactive frame rate without explosions or NaNs; `stat gpu` cost noted. (commits 7420ddb)
- [x] B-022 Colliders and initial positions copied on the game thread — owner: gpu-sim (split from B-009) — `ParticleLibrary.cpp` (`DispatchPOCollisionResolution` calls `GetCollisionOverlaps` on the render thread; `Initialize` reads `Simulation->GetParticles()` inside the render command), `FluidGPUSettings.h/.cpp` (`Colliders` field) — done when: no world queries or UObject reads on the render thread; box/sphere/capsule collisions work with a moved, rotated, scaled volume. (commits 11082a9)
- [x] B-004 Two smoothing radius properties — owner: rendering (was usability + gpu-sim) — remove component `SmoothingRadius`, use `Settings.SmoothingRadius` for sim and density map — done when: one property drives CPU, GPU and render; `BP_FluidVolume` re-checked. (commits b2cc0f8)
- [x] B-010 Rendering correctness pass — owner: rendering — `ParticleLibrary.cpp` (render UBs; `BoundsSize` is extent in `Initialize` but 2×extent per frame; `CubeLocalToWorld` uses actor scale in one place, Bounds scale in the other), `RenderPrep.usf`, `FluidMarch.usf` — done when: fluid renders in the right place for moved/rotated/scaled volume, hidden behind geometry, camera inside volume, two volumes, all in `RenderTestGym`. (commits 34af037, aaf8f7f)
- [x] B-016 Density map quality/performance — owner: rendering — fixed 128³ `PF_R8` (UNORM clamps density to 0–1), `MaxSteps = 1500` — done when: format/normalisation fixed, resolution and quality exposed with sane defaults, cost measured with `stat gpu`. (commits aaf8f7f)
- [x] B-023 Good-looking water with default parameters — owner: rendering — `FluidBoundingVolume.h` render property defaults, `FluidMarch.usf` — done when: a freshly placed volume looks like clear water without tweaking. (commits aaf8f7f)
- [x] B-024 Water look — owner: rendering — `FluidMarch.usf`, `RenderPrep.usf`, render params — Fresnel reflection, refraction, absorption tint, surface normals/specular — done when: Robin judges it reads as water in `RenderTestGym`. (commits 0d2464a)
- [x] B-014 Particle count UX — owner: usability — uses B-020's constant; clamp or editor message instead of a log line — done when: the limit is visible in the editor. (commits d20f123, 5ded21d)
- [x] B-015 CPU cell coordinates use truncation, GPU uses floor — owner: gpu-sim — `FFluidSimulationSystem::PositionToCellCoords` — done when: CPU matches GPU. (commits 7943257)
- [x] B-018 `RenderTestGym` has no working fluid volume — owner: user + rendering — broken actor replaced with `BP_FluidVolume`. (commit 2939499)
