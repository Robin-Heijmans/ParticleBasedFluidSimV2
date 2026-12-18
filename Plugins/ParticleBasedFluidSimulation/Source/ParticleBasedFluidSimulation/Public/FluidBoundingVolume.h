// Fill out your copyright notice in the Description page of Project Settings.

#pragma once

#include "CoreMinimal.h"
#include "Components/SceneComponent.h"
#include "FluidSimulationSystem.h"
#include "FluidGPUSettings.h"
#include "FluidPreset.h"
#include "FluidEmitterComponent.h" // EFluidVolumeFace (B-057 wave maker face)
#include "Templates/UniquePtr.h"
#include "Engine/TimerHandle.h"

// Has to be last include in header
#include "FluidBoundingVolume.generated.h"

enum class EAtlasVolumeState
{
	EMPTY = 0,
	RELEASE = 1,
	GENERATE = 2,
	SIMULATE = 3,
};

/** What scaling the actor (or the volume component) does to the fluid (B-044). */
UENUM(BlueprintType)
enum class EFluidScaleMode : uint8
{
	/** Scaling the actor scales the whole fluid like a model: box, particles, splashes. The simulation itself is identical at any scale. */
	ScaleEverything UMETA(DisplayName = "Scale Everything"),
	/** Scaling the actor makes the box bigger in the world (per axis), while particle size, smoothing radius, particle count, gravity, look and the spawn box size stay the same in world units: the same fluid gets more room. */
	ExtendArea UMETA(DisplayName = "Extend Area"),
};

/** How the spawn box size and the spawn grid (Num Particles X/Y/Z) relate (B-050). */
UENUM(BlueprintType)
enum class EFluidSpawnBoxSizing : uint8
{
	/** Spawn Box Extents and Num Particles X/Y/Z are set separately (the behaviour before B-050). The grid can be denser or sparser than the fluid at rest. */
	Manual UMETA(DisplayName = "Manual"),
	/** The spawn box is sized from Num Particles X/Y/Z: each axis = particles on that axis x the rest spacing (1 / Target Density^(1/3)), clamped to the volume box. The block starts at rest density. */
	AutoSize UMETA(DisplayName = "Auto Size Spawn Box"),
	/** Num Particles X/Y/Z follow from Spawn Box Extents: the spawn box (the part inside the volume) is filled at rest density. Resize the box and the particle count follows. */
	FillSpawnBox UMETA(DisplayName = "Fill Spawn Box"),
};

/** B-051: an emitter's nozzle in a volume's unscaled local simulation space, after Clamp To Volume. */
struct FFluidLocalNozzle
{
	FVector Origin = FVector::ZeroVector;     // centre of the nozzle
	FVector AxisU = FVector(0.0, 1.0, 0.0);   // half-size vectors of the cross-section (disc: radius vectors)
	FVector AxisV = FVector(0.0, 0.0, 1.0);
	FVector Direction = FVector::ForwardVector; // unit stream direction (local)
	float Speed = 0.f;                        // Speed of the emitter in local units/s (before the Rate minimum)
	double Shrink = 1.0;                      // factor the nozzle size was scaled by to fit (1 = not shrunk)
	bool bClamped = false;                    // moved, shrunk or turned to fit inside the box
	bool bWasOutside = false;                 // the nozzle centre was outside the box
};

/**
 * Open faces of the simulation box (B-040). The axes are the volume's local axes (they rotate with the actor): +X is the
 * forward (red) axis, +Z is up. A closed face is a wall that bounces the fluid; an open face lets it flow out: particles
 * that cross it are removed (their pool slots are refilled by emitters), and it is not a wall for the fluid near it
 * (no bounce, no wall friction, no wall limit in the viscosity).
 */
USTRUCT(BlueprintType)
struct PARTICLEBASEDFLUIDSIMULATION_API FFluidOpenFaces
{
	GENERATED_BODY()

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Open Faces", meta=(DisplayName="+X (front)",
		ToolTip="Open the +X face (the volume's forward / red axis side): fluid that reaches it flows out and is removed. E.g. the downstream end of a river whose flow (directional force) points along +X."))
	bool bPosX = false;
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Open Faces", meta=(DisplayName="-X (back)",
		ToolTip="Open the -X face (back side): fluid that reaches it flows out and is removed."))
	bool bNegX = false;
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Open Faces", meta=(DisplayName="+Y (right)",
		ToolTip="Open the +Y face (right side, green axis): fluid that reaches it flows out and is removed."))
	bool bPosY = false;
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Open Faces", meta=(DisplayName="-Y (left)",
		ToolTip="Open the -Y face (left side): fluid that reaches it flows out and is removed."))
	bool bNegY = false;
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Open Faces", meta=(DisplayName="+Z (top)",
		ToolTip="Open the +Z face (top, blue axis): splashes that leave through the top are removed instead of bouncing off an invisible lid."))
	bool bPosZ = false;
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Open Faces", meta=(DisplayName="-Z (bottom)",
		ToolTip="Open the -Z face (bottom): the fluid falls out through the floor and is removed (with gravity pointing down)."))
	bool bNegZ = false;

	/** EFluidOpenFace bits (FluidGPUSettings.h). */
	uint32 ToMask() const
	{
		return (bPosX ? FluidOpenFace_PosX : 0u) | (bNegX ? FluidOpenFace_NegX : 0u)
			| (bPosY ? FluidOpenFace_PosY : 0u) | (bNegY ? FluidOpenFace_NegY : 0u)
			| (bPosZ ? FluidOpenFace_PosZ : 0u) | (bNegZ ? FluidOpenFace_NegZ : 0u);
	}
};

/**
 * Wave maker (B-057): a paddle that moves one face of the simulation box in and out, like the wave paddle of a test basin,
 * so the simulation makes real waves (the particles move, unlike the render-only surface waves of the Look). The waves
 * travel across the volume, reflect off closed walls, run up slopes and colliders, break when they get steep and wash out
 * through open faces. Off by default; costs nothing when off.
 */
USTRUCT(BlueprintType)
struct PARTICLEBASEDFLUIDSIMULATION_API FFluidWaveMakerSettings
{
	GENERATED_BODY()

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Wave Maker", meta=(DisplayName="Enabled",
		ToolTip="Turn the wave maker on: the Face moves in and out (Stroke, Period) and pushes waves into the fluid. Works while playing (switching it off moves the paddle back to the face at once). Costs nothing when off."))
	bool bEnabled = false;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Wave Maker", meta=(EditCondition="bEnabled",
		ToolTip="Face of the volume box that acts as the paddle (in the volume's local axes, same names as the Open Faces). The waves travel away from it: -X sends them along +X. This face is always a wall (an Open Faces tick on it is ignored). Put the opposite face open, or a slope / beach collider in front of it, to let the waves wash out instead of reflecting."))
	EFluidVolumeFace Face = EFluidVolumeFace::NegX;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Wave Maker", meta=(EditCondition="bEnabled", ClampMin="0", UIMin="0", UIMax="40",
		ToolTip="How far the paddle travels (peak to peak) in unscaled local units (world units in Scale Mode = Extend Area): it moves between the face and this distance into the box. In shallow water the waves are about Stroke x 2 pi x depth / wave length high (smaller than the stroke); in deep water about as high as the stroke. Long strokes with short periods make steep waves that break. At most 40% of the box along the paddle's axis."))
	float Stroke = 6.f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Wave Maker", meta=(EditCondition="bEnabled", ClampMin="0.1", UIMin="0.3", UIMax="10", Units="s",
		ToolTip="Seconds per wave. Long periods make long, gentle swells (in shallow water about sqrt(gravity x depth) x Period long); short periods make short, choppy waves. Waves only look right when several fit in the volume."))
	float Period = 2.f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Wave Maker", meta=(EditCondition="bEnabled", ClampMin="0", ClampMax="1", UIMin="0", UIMax="1",
		ToolTip="0 = one regular train of equal waves. Higher values mix in two other periods (0.7x and 1.4x Period), so wave heights vary like a natural sea: groups of bigger waves with calmer moments between them. The stroke never exceeds Stroke."))
	float Irregularity = 0.f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Wave Maker", meta=(EditCondition="bEnabled", ClampMin="0", UIMin="0", UIMax="10", Units="s",
		ToolTip="Seconds over which the stroke grows from nothing to Stroke after the wave maker starts, so the fluid is not hit by a sudden push."))
	float StartUpTime = 2.f;
};

// Details panel layout (B-012): the "Atlas" category is shown first, with the sub-categories Preset, Simulation,
// Spawning, Rendering, Debug in the order of their first property below.
UCLASS(ClassGroup=(Custom), meta=(BlueprintSpawnableComponent, DisplayName="Atlas Bounding Volume"), PrioritizeCategories=("Atlas"))
class PARTICLEBASEDFLUIDSIMULATION_API UFluidBoundingVolumeComponent  : public USceneComponent
{
	GENERATED_BODY()

public:
	// Sets default values for this actor's properties
	UFluidBoundingVolumeComponent();
	~UFluidBoundingVolumeComponent();

protected:
	// Called when the game starts or when spawned
	virtual void BeginPlay() override;

	virtual void OnRegister() override;
	virtual void OnUnregister() override;

	// Called every frame
	virtual void TickComponent(float DeltaTime, ELevelTick TickType, FActorComponentTickFunction* ThisTickFunction) override;

	virtual void Serialize(FArchive& Ar) override;
	// B-044: follows actor scale changes in Scale Mode = Extend Area (box size live, respawn after the change).
	virtual void OnUpdateTransform(EUpdateTransformFlags UpdateTransformFlags, ETeleportType Teleport) override;
	virtual void PostLoad() override;

public:
	// ---------------- Preset (B-033) ----------------

	/** Built-in liquid. Picking one copies its values into Fluid Settings and Look; Custom keeps the current values. */
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Atlas/Preset", meta = (EditCondition = "PresetAsset == nullptr",
		ToolTip = "Liquid of this volume. Picking Water, Honey or Lava copies its values into Fluid Settings and Look (also while playing). Custom keeps the current values. Editing a liquid value by hand switches to Custom. Greyed out while a Preset Asset is set (the asset wins). Gravity, Target Density and Smoothing Radius are never changed by a preset."))
	EFluidPresetType Preset = EFluidPresetType::Water;

	/** Optional preset asset (UFluidPreset). Overrides Preset while set. */
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Atlas/Preset", meta = (
		ToolTip = "Optional Atlas Fluid Preset asset (your own liquid). While set it is used instead of Preset, and edits to the asset show up on this volume right away. Editing a liquid value on the volume by hand clears it (switches to Custom)."))
	TObjectPtr<UFluidPreset> PresetAsset;

	/** Copy the values of the current preset (Preset Asset if set, else Preset) into Fluid Settings and Look. */
	UFUNCTION(CallInEditor, BlueprintCallable, Category = "Atlas/Preset", meta = (DisplayName = "Apply Preset",
		ToolTip = "Copy the values of the current preset (Preset Asset if set, otherwise Preset) into Fluid Settings and Look again. Not needed normally: picking a preset applies it."))
	void ApplyPreset();

	/** Pick a built-in liquid at runtime (clears Preset Asset). Custom keeps the current values. */
	UFUNCTION(BlueprintCallable, Category = "Atlas/Preset", meta = (ToolTip = "Switch to a built-in liquid (clears Preset Asset). Changes the running fluid right away. Custom keeps the current values."))
	void SetPreset(EFluidPresetType NewPreset);

	/** Use a preset asset at runtime. nullptr goes back to the built-in Preset. */
	UFUNCTION(BlueprintCallable, Category = "Atlas/Preset", meta = (ToolTip = "Use an Atlas Fluid Preset asset. Changes the running fluid right away. None goes back to the built-in Preset."))
	void SetPresetAsset(UFluidPreset* NewPresetAsset);

	/** Re-apply the current preset if there is one (used when a preset asset is edited). No-op for Custom. */
	void RefreshFromPreset();

	// ---------------- Simulation ----------------

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Atlas/Simulation", meta = (DisplayName = "Fluid Settings",
		ToolTip = "SPH simulation settings, shared by the GPU fluid and the CPU debug spheres. All lengths are in unscaled local units of the volume (world units in Scale Mode = Extend Area). Edits apply to the running fluid right away."))
	FFluidSimSettings Settings;

	/** Half size of the simulation box in unscaled local units (applied to Bounds). Actor scale scales the fluid visually only. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Atlas/Simulation", meta = (ClampMin = "0.1", UIMin = "1", UIMax = "500",
		ToolTip = "Half size of the simulation box in unscaled local units. Scale Mode = Scale Everything: scaling the actor scales the fluid visually without changing its behaviour (unless Scale Gravity With Volume is on). Scale Mode = Extend Area: the box in the world is Box Extents times the actor scale, the fluid keeps its size. Changing it respawns the fluid."))
	FVector BoxExtents = FVector(32.0f);

	/** B-040: faces of the box the fluid flows out through (removed instead of bounced). */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Atlas/Simulation", meta = (DisplayName = "Open Faces",
		ToolTip = "Faces of the simulation box that are open instead of walls (in the volume's local axes: +X = forward, +Z = up). Fluid that crosses an open face flows out and is removed, freeing room in the particle pool for Atlas Fluid Emitters to refill (e.g. a river: emitter at the upstream end, a Directional external force along the box, the downstream face open). The fluid near an open face is not slowed by it (no bounce, no wall friction). Edits apply to the running fluid right away. For a smaller drain inside the volume use an Atlas Fluid Sink."))
	FFluidOpenFaces OpenFaces;

	/** B-057: a moving face of the box that makes real (simulated) waves. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Atlas/Waves", meta = (DisplayName = "Wave Maker",
		ToolTip = "Simulated waves: one face of the box moves in and out like a wave paddle and pushes real waves through the fluid (they travel, reflect off closed walls, run up slopes and colliders, break when steep, and wash out through open faces). For a sea or lake: a wide, shallow volume, the paddle on one end, a beach (a tilted box collider) or an open face on the other. Off by default, costs nothing when off. Edits apply to the running fluid right away. The render-only surface waves of the Look are separate and can be combined with it."))
	FFluidWaveMakerSettings WaveMaker;

	/** B-044: what scaling the actor does. Scale Everything (default) = scaled copy; Extend Area = bigger box, same fluid. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Atlas/Simulation", meta = (DisplayName = "Scale Mode",
		ToolTip = "What scaling the actor (or this component) does.\nScale Everything (default): the whole fluid is scaled like a model: box, particles, splashes. The simulation is identical at any scale.\nExtend Area: only the box gets bigger in the world (Box Extents times the scale, per axis), while particle size, Smoothing Radius, Num Particles, Gravity, the look and the spawn box size stay the same in world units: the same fluid gets more room. The spawn box keeps its relative place in the box (centred stays centred, on the floor stays on the floor). Scale Gravity With Volume has no effect here (the simulation already runs in world units).\nChanging the mode, or the scale in Extend Area, respawns the fluid."))
	EFluidScaleMode ScaleMode = EFluidScaleMode::ScaleEverything;

	/** B-044: per-axis scale folded into the simulation box: the component's world scale in Extend Area, else (1,1,1). */
	UFUNCTION(BlueprintPure, Category = "Atlas/Simulation", meta = (ToolTip = "Scale that is folded into the simulation box: the component's world scale (absolute, per axis) in Extend Area, otherwise 1. The simulation box is Box Extents times this."))
	FVector GetSimulationScale() const;

	/** Most fixed 1/60 s simulation steps per frame (GPU and CPU). Keeps the fluid at real-time speed when the frame rate drops below 60 fps. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Atlas/Simulation", meta = (ClampMin = "1", ClampMax = "8", UIMin = "1", UIMax = "8",
		ToolTip = "Most simulation steps (of 1/60 s each) per frame. The fluid moves at real-time speed down to 60 / MaxSubsteps fps (3 = 20 fps); below that it slows down instead of costing ever more GPU time. Each extra step costs about one more simulation's worth of GPU time in that frame. 1 = old behaviour (slow motion below 60 fps)."))
	int32 MaxSubsteps = 3;

	/** B-061: skip the GPU simulation of fluid that has come to rest, and wake it up on any change. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Atlas/Simulation", meta = (DisplayName = "Sleep When Settled",
		ToolTip = "On (default): once the fluid has come to rest (no particle faster than a small fraction of the smoothing radius per second for about a second) and nothing can stir it (no emitter emitting, no sink, no external force, no wave maker, no collider moving inside the box), the GPU simulation of this volume is skipped and the fluid keeps being drawn as it is, at almost no GPU cost. It wakes up by itself, with no jump, as soon as anything changes: a collider or force moves in, an emitter starts, the volume moves or rotates, or a Fluid Setting changes. Off: the volume is simulated every frame (needed only if you want the tiny resting motion of the particles to keep going)."))
	bool bSleepWhenSettled = true;

	/** B-061: true while the GPU simulation of this volume sleeps (settled, see Sleep When Settled). */
	UFUNCTION(BlueprintPure, Category = "Atlas/Simulation", meta = (ToolTip = "True while the fluid has settled and its GPU simulation is skipped (Sleep When Settled). It wakes up by itself when anything changes."))
	bool IsFluidSleeping() const;

	/** B-025: apply Gravity in world units instead of the volume's local units (off = the fluid behaves the same at any scale). */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Atlas/Simulation", meta = (DisplayName = "Scale Gravity With Volume", EditCondition = "ScaleMode == EFluidScaleMode::ScaleEverything",
		ToolTip = "Off (default): the fluid behaves exactly the same at any actor scale, like a scaled copy (Gravity is in the volume's local units, so in the world it looks Scale times stronger). On: Gravity is in world units, so inside the volume it is divided by the actor scale: a volume scaled 4x falls and sloshes like a 4x bigger body of liquid (slower relative to its size, as in real life). Non-uniform scale divides each axis by its own scale. Only used with Scale Mode = Scale Everything (in Extend Area the simulation runs in world units already)."))
	bool bScaleGravityWithVolume = false;

	// ---------------- Spawning ----------------

	/** B-050: how the spawn box size and the spawn grid are kept in step. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Atlas/Spawning", meta = (DisplayName = "Spawn Box Sizing",
		ToolTip = "How the spawn box and the particle grid relate.\nAuto Size Spawn Box (default for new volumes): set Num Particles X/Y/Z and the spawn box sizes itself so the block starts at rest density (each axis = particles on that axis x 1 / Target Density^(1/3)), clamped to the volume box. The spawn box keeps its place: centred stays centred, on the floor stays on the floor. Spawn Box Extents is greyed out (it shows the computed size).\nFill Spawn Box: set Spawn Box Extents (resize the box) and Num Particles X/Y/Z follow, so the box is filled at rest density.\nManual: both are set separately (volumes saved before this option keep Manual); a mismatch gives a Target Density warning in the Output Log.\nWorks the same in both Scale Modes. Changing it respawns the fluid."))
	EFluidSpawnBoxSizing SpawnBoxSizing = EFluidSpawnBoxSizing::AutoSize;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Atlas/Spawning", meta = (ClampMin = "0.01", UIMin = "1", UIMax = "500", EditCondition = "SpawnBoxSizing != EFluidSpawnBoxSizing::AutoSize",
		ToolTip = "Half size of the box the particles spawn in. Greyed out with Spawn Box Sizing = Auto Size Spawn Box (then it shows the size computed from Num Particles X/Y/Z). With Fill Spawn Box, Num Particles X/Y/Z follow from it. Scale Mode = Scale Everything: unscaled local units like Box Extents (scaled with the actor). Scale Mode = Extend Area: world units, not changed by the actor scale (scaling the volume gives the same fluid more room). Particles are spread evenly over it. Changing it respawns the fluid."))
	FVector SpawnBoxExtents = FVector(10.f);
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Atlas/Spawning", meta = (
		ToolTip = "Offset of the spawn box from the centre of the volume, in unscaled local units (at actor scale 1: world units). Scale Mode = Scale Everything: scales with the actor. Scale Mode = Extend Area: the spawn box keeps its relative place in the room it has along each axis (Box Extents minus Spawn Box Extents): centred stays centred, resting on the floor or against a wall stays there, halfway stays halfway. Changing it respawns the fluid."))
	FVector SpawnBoxOffset = FVector::ZeroVector;

	/** Number of particles along X of the spawn grid. Total particles = X * Y * Z, at most MaxGPUParticles. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Atlas/Spawning", meta = (DisplayName = "Num Particles X", ClampMin = "1", ClampMax = "262144", UIMin = "1", UIMax = "64", EditCondition = "SpawnBoxSizing != EFluidSpawnBoxSizing::FillSpawnBox",
		ToolTip = "Particles along X of the spawn grid. Total = X * Y * Z and may not exceed the GPU limit of 262144 (the editor lowers the value you edit if it would). With Spawn Box Sizing = Auto Size Spawn Box the spawn box follows (rest density); greyed out with Fill Spawn Box (then it follows from Spawn Box Extents). Changing it respawns the fluid."))
    int NumParticlesX = 5;
	/** Number of particles along Y of the spawn grid. */
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Atlas/Spawning", meta = (DisplayName = "Num Particles Y", ClampMin = "1", ClampMax = "262144", UIMin = "1", UIMax = "64", EditCondition = "SpawnBoxSizing != EFluidSpawnBoxSizing::FillSpawnBox",
		ToolTip = "Particles along Y of the spawn grid. Total = X * Y * Z and may not exceed the GPU limit of 262144 (the editor lowers the value you edit if it would). With Spawn Box Sizing = Auto Size Spawn Box the spawn box follows (rest density); greyed out with Fill Spawn Box (then it follows from Spawn Box Extents). Changing it respawns the fluid."))
    int NumParticlesY = 5;
	/** Number of particles along Z of the spawn grid. */
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Atlas/Spawning", meta = (DisplayName = "Num Particles Z", ClampMin = "1", ClampMax = "262144", UIMin = "1", UIMax = "64", EditCondition = "SpawnBoxSizing != EFluidSpawnBoxSizing::FillSpawnBox",
		ToolTip = "Particles along Z of the spawn grid. Total = X * Y * Z and may not exceed the GPU limit of 262144 (the editor lowers the value you edit if it would). With Spawn Box Sizing = Auto Size Spawn Box the spawn box follows (rest density); greyed out with Fill Spawn Box (then it follows from Spawn Box Extents). Changing it respawns the fluid."))
    int NumParticlesZ = 5;
	/** Read-only: NumParticlesX * Y * Z. */
	UPROPERTY(VisibleAnywhere, Transient, Category = "Atlas/Spawning", meta = (DisplayName = "Total Particles", ToolTip = "Total number of particles of the spawn grid (Num Particles X * Y * Z). Read only."))
	int32 TotalParticles = 125;

	/** B-039: start with no particles (only emitters fill the volume) instead of filling the spawn box. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Atlas/Spawning", meta = (DisplayName = "Start Empty",
		ToolTip = "Off (default): the fluid starts as the spawn box filled with Num Particles X * Y * Z particles. On: the volume starts empty and only Atlas Fluid Emitters fill it, up to Max Particles. Changing it respawns the fluid."))
	bool bStartEmpty = false;

	/** B-039: size of the particle pool (spawn box + everything emitters add). 0 = the spawn grid count. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Atlas/Spawning", meta = (ClampMin = "0", ClampMax = "262144", UIMin = "0", UIMax = "262144",
		ToolTip = "Most particles this volume can hold: the spawned fluid plus everything Atlas Fluid Emitters add. Emitters stop by themselves when it is full. 0 (default) = the spawn grid count (Num Particles X * Y * Z): no room for emitters unless Start Empty is on (then the emitters may fill up to that count). Never less than the spawned particles. GPU memory grows with it (about 100 bytes per particle); the simulation cost only grows with the particles that are alive. At most 262144. Changing it respawns the fluid."))
	int32 MaxParticles = 0;

	/** Read-only: the GPU particle limit (MaxGPUParticles), shown so the limit is visible in the editor. */
	UPROPERTY(VisibleAnywhere, Transient, Category = "Atlas/Spawning", meta = (DisplayName = "GPU Particle Limit", ToolTip = "Largest particle pool (Max Particles or Total Particles) the GPU simulation accepts. Volumes above it are not generated; a warning starting with 'Atlas:' appears in the Output Log and on screen."))
	int32 GPUParticleLimit = MaxGPUParticles;

	/** Maximum number of particles the GPU solver accepts (pool size). */
	static constexpr int32 MaxGPUParticles = 262144;

	/** B-039: pool size the particle buffers are made with. */
	UFUNCTION(BlueprintPure, Category = "Atlas/Spawning", meta = (ToolTip = "Size of the particle pool (GPU and CPU): Max Particles, but never less than the spawned particles; with Max Particles 0 the spawn grid count. 0 when nothing can be generated."))
	int32 GetParticleCapacity() const;

	/** B-039: GPU particles alive, read back from the GPU a few frames late (-1 = not known yet / no GPU buffers). */
	UFUNCTION(BlueprintPure, Category = "Atlas/Spawning", meta = (ToolTip = "Number of particles alive in the GPU fluid, read back from the GPU a few frames late (no stall). -1 while it is not known yet (no GPU buffers, first frames)."))
	int32 GetGPUAliveParticleCount() const;

	/** B-039: particles of the CPU reference solver (debug spheres). */
	UFUNCTION(BlueprintPure, Category = "Atlas/Spawning", meta = (ToolTip = "Number of particles in the CPU reference simulation (Show CPU Debug Spheres)."))
	int32 GetCPUParticleCount() const;

	/** Number of particles the spawn box made at the last spawn (0 with Start Empty). The GPU buffers start with these only,
	 *  even when the CPU reference solver has already appended emitted particles. */
	int32 GetSpawnedParticleCount() const { return NumSpawnedParticles; }

	/** Respawn the particles and recreate the GPU buffers (release + generate). The fluid is generated automatically
	 *  when the volume is placed / the level is loaded / Play starts, so this is only needed to reset the fluid. */
	UFUNCTION(CallInEditor, BlueprintCallable, Category = "Atlas/Spawning", meta = (DisplayName = "Regenerate Fluid", ToolTip = "Respawn the particles and recreate the GPU buffers (start the fluid over). Not needed after edits: the fluid is generated automatically when the volume is placed, loaded or Play starts, and respawns when a spawn value changes."))
    void GenerateParticleBuffers();

	/** Release the GPU buffers of this volume (the fluid disappears until the next Regenerate, property change or Play). */
    UFUNCTION(CallInEditor, BlueprintCallable, Category = "Atlas/Spawning", meta = (DisplayName = "Remove Fluid", ToolTip = "Release the GPU buffers of this volume. The fluid comes back on Regenerate Fluid, on the next spawn value change or when Play starts."))
    void RemoveParticleBuffers();

	// ---------------- Rendering ----------------

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Atlas/Rendering", meta = (
		ToolTip = "How the fluid looks: colour/absorption, refraction and surface smoothing. Part of the preset. Edits apply to the running fluid right away."))
	FFluidLookSettings Look;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, AdvancedDisplay, Category = "Atlas/Rendering", meta = (DisplayName = "Render Quality",
		ToolTip = "Raymarch quality versus GPU cost (density map resolution, refraction count, step sizes). Not part of the preset."))
	FFluidRenderQualitySettings RenderQuality;

	// ---------------- Debug ----------------

	/** Debug only: also run the CPU reference solver and draw every particle as a sphere. The GPU fluid always runs. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Atlas/Debug", meta = (DisplayName = "Show CPU Debug Spheres (slow)",
		ToolTip = "Debug option. Runs the CPU reference simulation next to the GPU fluid and draws every particle as a sphere coloured by speed. Slow with many particles. Off by default; the raymarched GPU fluid does not need it."))
	bool RunCPU = false;
	/** Scale of the CPU debug sphere mesh (0.02 = radius 1 unscaled unit). Visual only; scales with the volume. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Atlas/Debug", meta = (ClampMin = "0.0", UIMax = "0.2", EditCondition = "RunCPU", ToolTip = "Size of the CPU debug spheres (0.02 = radius 1 local unit). Visual only; the spheres scale with the volume. Only used when Show CPU Debug Spheres is on."))
	float ParticleSize = 0.02f;
	/** Colour scale of the CPU debug spheres: speed (local units/s) that is drawn fully red. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Atlas/Debug", meta = (ClampMin = "0.001", UIMax = "200", EditCondition = "RunCPU", ToolTip = "Speed (local units per second) at which a CPU debug sphere is drawn red. Slower spheres go green, then blue. Only used when Show CPU Debug Spheres is on."))
    float MaxSpeedGradient = 30.f;

	// ---------------- Deprecated (B-012) ----------------
	// Pre-M4 top-level render properties. UHT strips "_DEPRECATED" from the property name, so values saved under the
	// old names load into these; PostLoad moves them into Look / RenderQuality (MigrateDeprecatedProperties) and resets
	// them to the "not loaded" marker. Deprecated properties are never saved again. Do not use them in code.
	UPROPERTY()
	FVector3f ExtinctionCoeff_DEPRECATED = FVector3f(UnsetMarker);
	UPROPERTY()
	float MarchStepSize_DEPRECATED = UnsetMarker;
	UPROPERTY()
	float LightStepSize_DEPRECATED = UnsetMarker;
	UPROPERTY()
	float DensityStepSize_DEPRECATED = UnsetMarker;
	UPROPERTY()
	float DensityMultiplier_DEPRECATED = UnsetMarker;
	UPROPERTY()
	float indexOfRefraction_DEPRECATED = UnsetMarker;
	UPROPERTY()
	int32 NumRefraction_DEPRECATED = UnsetIntMarker;
	UPROPERTY()
	int32 DensityMapResolution_DEPRECATED = UnsetIntMarker;
	UPROPERTY()
	float SurfaceSmoothing_DEPRECATED = UnsetMarker;
	// Deprecated (B-004): the density map now uses Settings.SmoothingRadius, the same radius as the simulation.
	// Kept only so saved levels / Blueprints that still store "SmoothingRadius" load without warnings. Not used.
    UPROPERTY(meta = (DeprecatedProperty, DeprecationMessage = "Use Settings.SmoothingRadius. One smoothing radius now drives the CPU and GPU simulation and the density map."))
	float SmoothingRadius_DEPRECATED = 3.0f;

	//UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Atlas/Fluid system")
	TUniquePtr<FFluidSimulationSystem> Simulation;

	TArray<FParticle> Particles;
	TArray<FVector3f> InitialPositions;
	EAtlasVolumeState State = EAtlasVolumeState::EMPTY;
	// Bumped by ReleaseGPUBuffersNow. FFluidExtention drops GPU buffers made for an older generation.
	uint32 GPUResourceGeneration = 0;
	// B-039: GPU particle count read back by this volume's FParticleBuffers. Replaced by FFluidExtention for every new
	// generation of GPU buffers (game thread); written by the render thread.
	TSharedPtr<FFluidGPUStats, ESPMode::ThreadSafe> GPUStats;

public:
	uint32 GetNumParticles();
	/** Respawn the particles and (re)create the GPU buffers: synchronous release, then GENERATE for the render thread. */
	void RegenerateFluid();
	/** Mark this volume's GPU buffers stale (FFluidExtention releases them on the render thread) and go back to EMPTY. */
	void ReleaseGPUBuffersNow();
	/** Min/max corner of the simulation box in the unscaled local space of Bounds (= -/+ unscaled box extent). */
	TArray<FVector> GetVolumeBounds();
	TArray<FOverlapResult> GetCollisionOverlaps() const;
	/** Overlapping box/sphere/capsule colliders, transformed into the unscaled local simulation space. */
	TArray<FFluidCollider> GetLocalColliders(int32* OutNumUnsupported = nullptr) const;
	/** Active UExternalForceComponents of this world whose region overlaps the volume, in the unscaled local simulation space (B-006). */
	TArray<FFluidForceGPU> GetLocalForces() const;
	/** B-039: active UFluidEmitterComponents of this world that feed this volume (nozzle inside, or B-051 Clamp To Volume target), in the unscaled local simulation space (schedule not filled in). */
	TArray<FFluidEmitterGPU> GetLocalEmitters() const;
	/** B-051: the emitter's nozzle (Nozzle placement) in this volume's unscaled local space, clamped into the box when the emitter's Clamp To Volume is on. False if it has no size. */
	bool GetLocalNozzle(const class UFluidEmitterComponent* Emitter, FFluidLocalNozzle& Out) const;
	/** B-050: rest spacing of the particles (1 / Target Density^(1/3)), in unscaled local units. */
	UFUNCTION(BlueprintPure, Category = "Atlas/Spawning", meta = (ToolTip = "Distance between neighbouring particles of the fluid at rest: 1 / Target Density^(1/3), in the volume's unscaled local units (world units in Extend Area). Spawn Box Sizing uses it."))
	float GetRestSpacing() const;
	/** B-040: enabled UFluidSinkComponents of this world whose region overlaps the volume, in the unscaled local simulation space (budgets not filled in). */
	TArray<FFluidSinkGPU> GetLocalSinks() const;
	/** B-057: WaveMaker in the unscaled local simulation space (Face = FluidWaveFaceNone when off), shared by the GPU and CPU solvers. */
	FFluidWaveMakerGPU GetLocalWaveMaker() const;
	/** A world-space acceleration in the unscaled local simulation space: rotated, and divided by the scale when bScaleGravityWithVolume (same rule as GetLocalGravity). */
	FVector WorldToLocalAcceleration(const FVector& WorldAcceleration) const;
	/** Settings.Gravity in the unscaled local simulation space: rotated into the volume, and divided by the scale when bScaleGravityWithVolume (B-025). */
	UFUNCTION(BlueprintPure, Category = "Atlas/Simulation", meta = (ToolTip = "Gravity the simulation actually uses, in the volume's unscaled local units: Fluid Settings > Gravity rotated into the volume, and divided by the actor scale when Scale Gravity With Volume is on."))
	FVector GetLocalGravity() const;
	// Game thread only. Snapshot of everything the GPU simulation and renderer need this frame
	// (transform, unscaled extent, Settings, Look, RenderQuality). Implemented in FluidGPUSettings.cpp.
	FFluidGPUSettings MakeGPUSettings() const;
private:
	// "Not loaded" markers of the deprecated properties (no real value can be this).
	static constexpr float UnsetMarker = -1.0e30f;
	static constexpr int32 UnsetIntMarker = MIN_int32;

	void FixSubobjectAttachment();
	/** B-047: register our own child components (Bounds, spawn box, debug spheres) when this volume was added at runtime. */
	void RegisterOwnedChildren();
	/** B-050: keep Spawn Box Extents / Offset (Auto Size) or Num Particles (Fill Spawn Box) in step with Spawn Box Sizing. True if anything changed. */
	bool ApplySpawnBoxSizing();
	/** True if 1 <= X*Y*Z <= MaxGPUParticles. With bReport, a warning goes to the Output Log, the screen and (editor) a notification. */
	bool CheckParticleCount(bool bReport) const;
	void UpdateTotalParticles();
	/** Ask the render thread to create GPU buffers if this world shows fluid (Game, PIE, level editor when not playing). */
	void RequestGPUBuffers(bool bIgnorePlayingInEditor = false);
	/** Respawn particles (and regenerate GPU buffers) if the spawn values changed since the last spawn. */
	void SyncParticlesWithProperties();
	/** B-012: move values loaded into the *_DEPRECATED properties into Look / RenderQuality. B-035: convert the old absorption into Absorption per metre. */
	void MigrateDeprecatedProperties();
	/** B-035: world centimetres per local unit of the rendered fluid, from the saved relative scales (usable in PostLoad, before registration). 1 in Extend Area. */
	float GetSavedRenderScale() const;
	/**
	 * B-033: the Settings and Look this volume gets from the current preset (PresetAsset if set, else Preset). Scene and
	 * spacing values (Gravity, TargetDensity, SmoothingRadius) are kept; ViscosityStrength is rescaled to this volume's
	 * TargetDensity. False for Custom without an asset.
	 */
	bool GetPresetResult(FFluidSimSettings& OutSettings, FFluidLookSettings& OutLook) const;
	/** Copy the preset result into Settings/Look (no side effects). False if there is no preset (Custom). */
	bool ApplyPresetValues();
	/** True if Settings/Look equal the current preset's result (always true for Custom). */
	bool MatchesPreset() const;
	/** Push Settings to the CPU debug solver (the GPU path reads the component every frame) and update the glow light. */
	void OnFluidValuesChanged();
	/** B-036: create / update / remove the glow point light from Look.GlowLightStrength, EmissiveIntensity and EmissiveColor. */
	void UpdateGlowLight();
	void DestroyGlowLight();
	void UpdateDebugSpheres();
	void InitializeParticles();
	void UpdateVolumeBounds();
	/** B-044: Bounds / SpawnParticlesBounds absolute-scale flag and (scale-folded) extents up to date with ScaleMode and the scale. True if anything changed. */
	bool ApplyScaleModeToBoxes();
	/** B-044: relative transform of a box child in the unscaled space of this component, as the simulation sees it (handles absolute scale). */
	FTransform GetSimRelativeTransform(const class USceneComponent* Child) const;
	void UpdateMaterials();
	void UpdateInstances();
	FTransform GetInstanceWorldTransform(const FVector& LocalPosition) const;
	FLinearColor VelocityToColor(const float& Speed);

	#if WITH_EDITOR
	virtual void PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent) override;
	virtual void PostEditUndo() override;
	// The editor world's fluid is released while Play In Editor runs (it is only drawn in editor views, but would keep
	// using GPU memory and time while nobody sees it).
	void OnBeginPIE(const bool bIsSimulating);
	void OnEndPIE(const bool bIsSimulating);
	FDelegateHandle BeginPIEHandle;
	FDelegateHandle EndPIEHandle;
	// B-044: editor-world respawn after an Extend Area scale change (debounced: the editor world does not tick this component).
	FTimerHandle ScaleRespawnTimer;
	#endif

	UPROPERTY() // keep the mesh referenced for GC
	TObjectPtr<UStaticMesh> DefaultSphereMesh;
	// Must be a UPROPERTY (hidden, no edit flags): without it, Blueprint/level instances of this component keep
	// the subobject attached to the Blueprint TEMPLATE component instead of the instance, so Bounds ignores the
	// actor transform (location/rotation/scale) and the fluid does not scale with the actor.
public:
	UPROPERTY()
	TObjectPtr<class UBoxComponent> Bounds;
	UPROPERTY() // see Bounds
	TObjectPtr<class UBoxComponent> SpawnParticlesBounds;
private:
	UPROPERTY() // see Bounds
	TObjectPtr<class UInstancedStaticMeshComponent> ParticleMesh;
	// B-036: point light that lets a glowing fluid (lava) light its surroundings. Created at runtime, never saved.
	UPROPERTY(Transient)
	TObjectPtr<class UPointLightComponent> GlowLight;

	// Seconds not yet simulated by the CPU reference solver (FluidAdvanceFixedStepClock).
	float TotalTime = 0.0f;
	bool IsInitialized = false;
	// B-039: emitter state of the CPU reference solver (its own clock), keyed by FFluidEmitterGPU::Id. Reset on respawn.
	TMap<uint32, FFluidEmitterState> CPUEmitterStates;
	// B-040: rate-limit state of the sinks for the CPU reference solver, keyed by FFluidSinkGPU::Id.
	TMap<uint32, FFluidSinkState> CPUSinkStates;
	// B-057: wave maker paddle of the CPU reference solver (its own clock). Reset on respawn.
	FFluidWaveMakerState CPUWaveState;
	uint32 CPUWaveFace = FluidWaveFaceNone;
	// Particles the spawn box made at the last spawn (the CPU solver appends emitted particles after them).
	int32 NumSpawnedParticles = 0;
	/** Property values the current particles were spawned with (see SyncParticlesWithProperties). */
	struct FSpawnParams
	{
		FIntVector Counts = FIntVector::ZeroValue;
		FVector BoxExtents = FVector::ZeroVector;
		FVector SpawnBoxExtents = FVector::ZeroVector;
		FVector SpawnBoxOffset = FVector::ZeroVector;
		FVector SimScale = FVector::OneVector; // B-044: GetSimulationScale()
		int32 PoolSize = 0;                    // B-039: MaxParticles
		bool bEmpty = false;                   // B-039: bStartEmpty
		bool operator==(const FSpawnParams& Other) const
		{
			return Counts == Other.Counts && BoxExtents == Other.BoxExtents && SpawnBoxExtents == Other.SpawnBoxExtents && SpawnBoxOffset == Other.SpawnBoxOffset
				&& SimScale.Equals(Other.SimScale, 1.e-4) && PoolSize == Other.PoolSize && bEmpty == Other.bEmpty;
		}
	};
	FSpawnParams GetSpawnParams() const;
	FSpawnParams SpawnedWith;
};
