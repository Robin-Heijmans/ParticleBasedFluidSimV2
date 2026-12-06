# Backlog

Owned by the `fluid-lead` agent. Other agents tick items and add notes; only the lead reorders.
IDs never change. Format: `- [ ] ID Title — owner — files — done when`.

## P0 (broken / blocking)
- [ ] B-001 Finish and merge `feat/plugin-usability` — owner: lead (+ gpu-sim for the collision part) — branch is 16 commits ahead and 7 behind `main`, last commit `wip: scale issues in collision resolution` — done when: main merged into the branch, scale issue fixed or split into its own item, PR merged.
- [ ] B-002 GPU solver ignores the editor's simulation settings — owner: gpu-sim — `ParticleLibrary.cpp/.h` (`UParticleBuffers::FSimulationSettings` uses hard-coded gravity, pressure, target density, viscosity, dampening; only `SmoothingRadius` is copied) — done when: changing `Settings` on the volume changes the GPU fluid, also during PIE.
- [ ] B-003 Decide one main simulation path — owner: lead → gpu-sim + usability — today the CPU solver (`RunCPU` defaults to true, drawn as spheres) and the GPU solver (raymarched) both run on the same volume independently — done when: GPU is the default, CPU is an explicit "debug/reference" toggle off by default, and the docs say so.
- [ ] B-004 Two different smoothing radius properties — owner: usability + gpu-sim — `SmoothingRadius` on the component (3.0, used by GPU + render) vs `Settings.SmoothingRadius` (4.0, used by CPU) — done when: there is one property used by both.

## P1 (important)
- [ ] B-005 Check pressure-force divisor `min(density, ...)` — owner: gpu-sim — `FluidMath.usf:160` (`min(density, 0.2f)`) and `FluidSimulationSystem.cpp` (`FMath::Min(Density, Sven)`); probably meant `max` to avoid dividing by ~0 — done when: decided, both solvers match, fluid is stable in `PhysicsTestGym`.
- [ ] B-006 External force component does nothing on the GPU — owner: gpu-sim — `ExternalForces` kernel only applies gravity — done when: `UExternalForceComponent` pushes the GPU fluid (support at least N forces via a small buffer).
- [ ] B-007 Debug drawing and on-screen messages in hot paths — owner: gpu-sim — `DrawDebugBox/Line` + `AddOnScreenDebugMessage` inside collision loops (`FluidSimulationSystem.cpp`), "RIP: Static mesh detected" message — done when: behind an `Atlas.Debug` cvar, off by default.
- [ ] B-008 Buffer release / regenerate is unreliable — owner: gpu-sim — `FluidExtention.cpp` ("doesnt working" on `UnregisterComponent`), recent commit about crashes/leaks with multiple buffers — done when: Generate → Remove → Generate in editor and repeated PIE start/stop work without leaks or crashes; two volumes in one level work.
- [ ] B-009 Render-thread code reads game-thread UObjects directly — owner: gpu-sim + rendering — `UParticleBuffers::DispatchFluidMath/DispatchFluidRender` read `ParentVolume->...` on the render thread — done when: settings are copied on the game thread and passed to the render thread.
- [ ] B-010 Rendering correctness pass — owner: rendering — check fluid is hidden behind scene geometry (depth), camera inside the volume, rotated/scaled volume, two volumes — done when: each case checked in `RenderTestGym` and fixed or logged as its own item.
- [ ] B-011 README: what the plugin is and how to use it — owner: usability — `README.md` is only a title — done when: install, "add fluid to a level in 5 steps", property overview, known limits, credits.

## P2 (polish)
- [ ] B-012 Property cleanup — owner: usability — typo "Atlas External Froce Object"; render settings live under `Atlas/Particles`; `indexOfRefraction` naming; no tooltips — done when: categories Simulation / Spawning / Rendering / Debug, every property has a tooltip and clamps, saved levels still load.
- [ ] B-013 Live update when editing properties — owner: usability — `PostEditChangeProperty` body is commented out — done when: changing a setting updates the running fluid without regenerating.
- [ ] B-014 Particle count UX — owner: usability — 5000 hard cap only logs a warning; count set as X×Y×Z — done when: clear limit shown in the editor (clamp or message), cap is a named constant (and raised if gpu-sim says it's safe).
- [ ] B-015 CPU cell coordinates use truncation, GPU uses floor — owner: gpu-sim — `FFluidSimulationSystem::PositionToCellCoords` — done when: CPU matches GPU.
- [ ] B-016 Rendering quality/performance settings — owner: rendering — fixed 128³ R8 density map, `MaxSteps = 1500` — done when: resolution and quality exposed with sane defaults, cost measured with `stat gpu`.
- [ ] B-017 Example content — owner: usability — one clean demo map + `BP_FluidVolume` preset that looks good out of the box (user creates the assets; agent writes the steps).

## Done
- [x] B-018 `RenderTestGym` has no working fluid volume — owner: user (binary map) + rendering — map was saved before the actor→component change (fb883e3), so it references the removed `FluidBoundingVolume` actor class ("CreateExport: Failed to load Outer for resource 'Bounds' / 'ParticleMesh'") — done when: broken actor deleted, `BP_FluidVolume` placed and render settings re-tuned, map loads without errors and saved. Blocks rendering checks (B-010). (commit 2939499)
