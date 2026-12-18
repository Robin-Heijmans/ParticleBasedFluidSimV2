# ParticleBasedFluidSimulation (UE5 plugin)

Particle-based (SPH) fluid simulation plugin for Unreal Engine, with a GPU compute solver and a
raymarched volumetric renderer. Personal/school project by Robin Heijmans & Tanya Helmers
(BUas Y3). The plugin lives in `Plugins/ParticleBasedFluidSimulation/`; the rest of the repo is a
small host project (`fluid_simulation.uproject`) used for testing.

## Engine and platform
- Unreal Engine **5.5** (`EngineAssociation: 5.5`), installed at `C:\Program Files\Epic Games\UE_5.5`.
- Win64 only. Shaders are HLSL `.usf/.ush`, compiled by UE (DX12 / SM5+).

## Build and run
- First time on a machine: run `gen_vars.bat` to create `vars.bat` (local paths, gitignored).
- Build editor: `build_editor.bat` (calls UE `Build.bat fluid_simulationEditor Win64 Development`).
  A build takes minutes: run it in the background and read the log for `error`.
- Open the editor: `run_editor.bat`. Test maps: `Content/PhysicsTestGym.umap`
  (collisions/physics) and `Content/RenderTestGym.umap` (rendering).
- Regenerate project files after adding/removing source files: `generate.bat`.
- Claude cannot see the editor viewport. Anything visual or interactive (how the fluid looks,
  whether a property shows up nicely, whether it crashes in PIE) must be checked by the user in the
  editor. Say exactly what to look at.

## Architecture (plugin)
Two runtime modules (see `ParticleBasedFluidSimulation.uplugin`):
- **ParticleBasedFluidSimulation** (`Source/ParticleBasedFluidSimulation/`): game-thread side.
  - `UFluidBoundingVolumeComponent` ("Atlas Bounding Volume", `FluidBoundingVolume.*`): the
    component users place. Owns bounds box, spawn box, particle grid settings, render settings,
    `FFluidSimSettings`, and a state machine (`EAtlasVolumeState`: EMPTY/GENERATE/SIMULATE/RELEASE)
    that tells the render thread to create/release GPU buffers.
  - `FFluidSimulationSystem` (`FluidSimulationSystem.*`): **CPU** SPH solver (reference/debug),
    drawn with instanced sphere meshes when `RunCPU` is on.
  - `UExternalForceComponent` (`ExternalForceObject.*`): radial push/pull force (CPU only today).
- **ShaderInterface** (`Source/ShaderInterface/`, loads at PostConfigInit): render-thread side.
  - `UFluidSubsystem` (engine subsystem) registers `FFluidExtention`, a `FSceneViewExtension`.
  - `FFluidExtention` scans volumes each frame, creates/releases `UParticleBuffers`, runs the
    simulation in `PreRenderView_RenderThread` and rendering in `PrePostProcessPass_RenderThread`.
  - `UParticleBuffers` (`ParticleLibrary.*`): persistent RDG buffers + dispatch of all passes.
  - `Shaders.h/.cpp`: global shader classes and parameter structs, `FluidMathDispatch` /
    `RenderDispatch` helpers.
- **Shaders** (`Shaders/Compute/`):
  - `FluidMath.usf`: SPH passes (ExternalForces, UpdateSpatialLookup, CalculateDensity,
    CalculatePressureForce, CalculateViscosityForce, UpdatePositions, Resolve*Collisions).
  - `BitonicMergeSort.usf`: spatial hash sort + offsets.
  - `RenderPrep.usf`: splats particles into a 128³ R8 density texture.
  - `FluidMarch.usf`: raymarch through the density texture (refraction, transmittance).
  - Based on Sebastian Lague's fluid simulation; keep the credit comments.
- Console variables: `Atlas.Simulation 0/1`, `Atlas.Rendering 0/1`.
- "Atlas" is the internal name: log prefix `Atlas:`, editor categories `Atlas/...`.

## Git remotes
- `origin` = `Robin-Heijmans/ParticleBasedFluidSimV2` (this continuation, Robin + Claude). Push here.
- `school` = `BredaUniversityGames/2526-Y3A-PR-ParticleBasedFluidSimulation` (original Y3 project
  with Tanya). Read-only reference: never push to it.

## Conventions
- Branches: `feat/<name>`, `fix/<name>`; merge to `main` via PR using `.github/PULL_REQUEST_TEMPLATE.md`.
- Commit messages: `feat: ...`, `fix: ...`, `wip: ...` (lowercase prefix, short summary).
- UE C++ style: `U`/`F`/`E` prefixes, `UPROPERTY` with a `Category="Atlas/..."`, tabs or 4 spaces
  matching the file you are in. Add `ToolTip`/doc comments to every user-facing property.
- Never edit or commit `Binaries/`, `Intermediate/`, `Saved/`, `DerivedDataCache/`, `.vs/`, `vars.bat`.
- `.uasset`/`.umap` are binary: never edit them by hand. New content (demo maps, showcase
  Blueprints) is built by the `fluid-content` agent with headless editor Python scripts kept in
  `Plugins/ParticleBasedFluidSimulation/Scripts/`. Don't change Robin's existing maps without asking;
  otherwise describe the change for the user.
- Do not commit, push, or open PRs unless the user asks for it in this conversation.

## Team of agents
Project subagents live in `.claude/agents/`:
- `fluid-lead`: priorities, integration, owns `BACKLOG.md`.
- `fluid-usability`: editor UX, defaults, docs, workflow.
- `fluid-gpu-sim`: SPH solver (GPU compute + CPU reference), collisions, buffers.
- `fluid-rendering`: density map, raymarching, look and performance of the fluid on screen.
- `fluid-content`: creates and edits `.umap`/`.uasset` through headless editor Python: demo and
  showcase maps, Blueprint actors built from the plugin components, scenery.
The prioritised task list is `BACKLOG.md` at the repo root. Check it before starting work, and
update the item's status when you finish (the lead re-prioritises).
