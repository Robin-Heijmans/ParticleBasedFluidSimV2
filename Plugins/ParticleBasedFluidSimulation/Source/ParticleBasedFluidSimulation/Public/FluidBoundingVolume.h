// Fill out your copyright notice in the Description page of Project Settings.

#pragma once

#include "CoreMinimal.h"
#include "Components/SceneComponent.h"
#include "FluidSimulationSystem.h"
#include "FluidGPUSettings.h"
#include "Templates/UniquePtr.h"

// Has to be last include in header
#include "FluidBoundingVolume.generated.h"

enum class EAtlasVolumeState
{
	EMPTY = 0,
	RELEASE = 1,
	GENERATE = 2,
	SIMULATE = 3,
};

UCLASS(ClassGroup=(Custom), meta=(BlueprintSpawnableComponent, DisplayName="Atlas Bounding Volume"))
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

	virtual void PostLoad() override;

public:
	// Must be a UPROPERTY (hidden, no edit flags): without it, Blueprint/level instances of this component keep
	// the subobject attached to the Blueprint TEMPLATE component instead of the instance, so Bounds ignores the
	// actor transform (location/rotation/scale) and the fluid does not scale with the actor.
	UPROPERTY()
	TObjectPtr<class UBoxComponent> Bounds;
	/** Half size of the simulation box in unscaled local units (applied to Bounds). Actor scale scales the fluid visually only. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Atlas/Bounds", meta = (ToolTip = "Half size of the simulation box in unscaled local units. Scaling the actor scales the fluid visually without changing its behaviour."))
	FVector BoxExtents = FVector(32.0f);

	UPROPERTY() // see Bounds
	TObjectPtr<class UBoxComponent> SpawnParticlesBounds;
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Atlas/Bounds", meta = (ToolTip = "Half size of the box the particles spawn in (same unscaled local units as BoxExtents). Particles are spread evenly over it."))
	FVector SpawnBoxExtents = FVector(10.f);
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Atlas/Bounds", meta = (ToolTip = "Offset of the spawn box from the centre of the volume, in unscaled local units."))
	FVector SpawnBoxOffset = FVector::ZeroVector;

	/** Number of particles along X of the spawn grid. Total particles = X * Y * Z, at most MaxGPUParticles. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Atlas/Particles", meta = (DisplayName = "Num Particles X", ClampMin = "1", ClampMax = "262144", UIMin = "1", UIMax = "64",
		ToolTip = "Particles along X of the spawn grid. Total = X * Y * Z and may not exceed Max Particles (the editor lowers the value you edit if it would). Changing it respawns the fluid."))
    int NumParticlesX = 5;
	/** Number of particles along Y of the spawn grid. */
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Atlas/Particles", meta = (DisplayName = "Num Particles Y", ClampMin = "1", ClampMax = "262144", UIMin = "1", UIMax = "64",
		ToolTip = "Particles along Y of the spawn grid. Total = X * Y * Z and may not exceed Max Particles (the editor lowers the value you edit if it would). Changing it respawns the fluid."))
    int NumParticlesY = 5;
	/** Number of particles along Z of the spawn grid. */
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Atlas/Particles", meta = (DisplayName = "Num Particles Z", ClampMin = "1", ClampMax = "262144", UIMin = "1", UIMax = "64",
		ToolTip = "Particles along Z of the spawn grid. Total = X * Y * Z and may not exceed Max Particles (the editor lowers the value you edit if it would). Changing it respawns the fluid."))
    int NumParticlesZ = 5;
	/** Read-only: NumParticlesX * Y * Z. */
	UPROPERTY(VisibleAnywhere, Transient, Category = "Atlas/Particles", meta = (DisplayName = "Total Particles", ToolTip = "Total number of particles (Num Particles X * Y * Z). Read only."))
	int32 TotalParticles = 125;
	/** Read-only: the GPU particle limit (MaxGPUParticles), shown so the limit is visible in the editor. */
	UPROPERTY(VisibleAnywhere, Transient, Category = "Atlas/Particles", meta = (DisplayName = "Max Particles (GPU limit)", ToolTip = "Largest Total Particles the GPU simulation accepts. Volumes above it are not generated; a warning starting with 'Atlas:' appears in the Output Log and on screen."))
	int32 MaxParticles = MaxGPUParticles;
	/** Scale of the CPU debug sphere mesh (0.02 = radius 1 unscaled unit). Visual only; scales with the volume. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Atlas/Debug", meta = (ClampMin = "0.0", EditCondition = "RunCPU", ToolTip = "Size of the CPU debug spheres (0.02 = radius 1 local unit). Visual only; the spheres scale with the volume. Only used when Show CPU Debug Spheres is on."))
	float ParticleSize = 0.02f;

	/** Maximum number of particles the GPU solver accepts (NumParticlesX * Y * Z). */
	static constexpr int32 MaxGPUParticles = 262144;
    UPROPERTY(EditAnywhere, Category = "Atlas/Rendering", meta = (ToolTip = "Light absorption per colour channel (R, G, B), per unit of fluid thickness. Higher values absorb that colour faster. The default absorbs red most and blue least, like real water: shallow water looks clear, deep water turns cyan to blue."))
	FVector3f ExtinctionCoeff = FVector3f(0.9f, 0.32f, 0.14f);
    UPROPERTY(EditAnywhere, Category = "Atlas/Rendering", meta = (ClampMin = "0.001", ToolTip = "Raymarch step size (local units) when searching for the fluid surface. Smaller finds thin splashes more reliably but is slower. Never smaller than half a density map texel (that is used instead)."))
	float MarchStepSize = 0.25f;
    UPROPERTY(EditAnywhere, Category = "Atlas/Rendering", meta = (ClampMin = "0.001", ToolTip = "Step size (local units) for the final light/absorption ray after the last refraction. Smaller is more accurate but slower. Never smaller than half a density map texel."))
	float LightStepSize = 0.25f;
    UPROPERTY(EditAnywhere, Category = "Atlas/Rendering", meta = (ClampMin = "0.001", ToolTip = "Step size (local units) used to measure fluid thickness along refracted/reflected rays. Smaller is more accurate but slower. Never smaller than half a density map texel."))
	float DensityStepSize = 0.25f;
    UPROPERTY(EditAnywhere, Category = "Atlas/Rendering", meta = (ClampMin = "0.0", ToolTip = "Scales the fluid density before absorption (ExtinctionCoeff) is applied. Higher values make the water look deeper and more coloured, lower values clearer."))
	float DensityMultiplier = 3.f;
    UPROPERTY(EditAnywhere, Category = "Atlas/Rendering", meta = (ClampMin = "1.0", ToolTip = "Index of refraction of the fluid (water is 1.33)."))
	float indexOfRefraction = 1.33f;
    UPROPERTY(EditAnywhere, Category = "Atlas/Rendering", meta = (ClampMin = "0", ClampMax = "16", ToolTip = "Maximum number of surface refractions/reflections followed per pixel. Higher is more realistic but slower."))
	int32 NumRefraction = 4;
    UPROPERTY(EditAnywhere, Category = "Atlas/Rendering", meta = (ClampMin = "16", ClampMax = "256", UIMin = "32", UIMax = "192", ToolTip = "Resolution (texels per axis) of the 3D density texture the water surface is raymarched through. Higher gives finer detail but costs GPU time and memory (cost grows with the cube of this value). 128 is a good default."))
	int32 DensityMapResolution = 128;
    UPROPERTY(EditAnywhere, Category = "Atlas/Rendering", meta = (ClampMin = "0.0", UIMax = "4.0", ToolTip = "How much the water surface is smoothed, in the same local units as the smoothing radius. 0 shows every particle as its own bump; higher values merge them into one smooth body of water (too high rounds off splashes)."))
	float SurfaceSmoothing = 2.5f;
	// Deprecated (B-004): the density map now uses Settings.SmoothingRadius, the same radius as the simulation.
	// Kept only so saved levels / Blueprints that still store "SmoothingRadius" load without warnings. Not used.
    UPROPERTY(meta = (DeprecatedProperty, DeprecationMessage = "Use Settings.SmoothingRadius. One smoothing radius now drives the CPU and GPU simulation and the density map."))
	float SmoothingRadius_DEPRECATED = 3.0f;

	/** Respawn the particles and recreate the GPU buffers (release + generate). The fluid is generated automatically
	 *  when the volume is placed / the level is loaded / Play starts, so this is only needed to reset the fluid. */
	UFUNCTION(CallInEditor, BlueprintCallable, Category = "Atlas/Particles", meta = (DisplayName = "Regenerate Fluid", ToolTip = "Respawn the particles and recreate the GPU buffers. Not needed normally: the fluid is generated automatically when the volume is placed, loaded or Play starts."))
    void GenerateParticleBuffers();

	/** Release the GPU buffers of this volume (the fluid disappears until the next Regenerate, property change or Play). */
    UFUNCTION(CallInEditor, BlueprintCallable, Category = "Atlas/Particles", meta = (DisplayName = "Remove Fluid", ToolTip = "Release the GPU buffers of this volume. The fluid comes back on Regenerate Fluid, on the next property change or when Play starts."))
    void RemoveParticleBuffers();

	/** Colour scale of the CPU debug spheres: speed (local units/s) that is drawn fully red. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Atlas/Debug", meta = (ClampMin = "0.001", EditCondition = "RunCPU", ToolTip = "Speed (local units per second) at which a CPU debug sphere is drawn red. Slower spheres go green, then blue. Only used when Show CPU Debug Spheres is on."))
    float MaxSpeedGradient = 30.f;
	/** Debug only: also run the CPU reference solver and draw every particle as a sphere. The GPU fluid always runs. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Atlas/Debug", meta = (DisplayName = "Show CPU Debug Spheres (slow)",
		ToolTip = "Debug option. Runs the CPU reference simulation next to the GPU fluid and draws every particle as a sphere coloured by speed. Slow with many particles. Off by default; the raymarched GPU fluid does not need it."))
	bool RunCPU = false;
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Atlas/Fluid system", meta = (ToolTip = "SPH simulation settings, shared by the GPU fluid and the CPU debug spheres. All lengths are in unscaled local units of the volume."))
	FFluidSimSettings Settings;
	/** Most fixed 1/60 s simulation steps per frame (GPU and CPU). Keeps the fluid at real-time speed when the frame rate drops below 60 fps. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Atlas/Fluid system", meta = (ClampMin = "1", ClampMax = "8", UIMin = "1", UIMax = "8",
		ToolTip = "Most simulation steps (of 1/60 s each) per frame. The fluid moves at real-time speed down to 60 / MaxSubsteps fps (3 = 20 fps); below that it slows down instead of costing ever more GPU time. Each extra step costs about one more simulation's worth of GPU time in that frame. 1 = old behaviour (slow motion below 60 fps)."))
	int32 MaxSubsteps = 3;
	//UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Atlas/Fluid system")
	TUniquePtr<FFluidSimulationSystem> Simulation;

	TArray<FParticle> Particles;
	TArray<FVector3f> InitialPositions;
	EAtlasVolumeState State = EAtlasVolumeState::EMPTY;
	// Bumped by ReleaseGPUBuffersNow. FFluidExtention drops GPU buffers made for an older generation.
	uint32 GPUResourceGeneration = 0;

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
	// Game thread only. Snapshot of everything the GPU simulation and renderer need this frame
	// (transform, unscaled extent, Settings, render settings). Implemented in FluidGPUSettings.cpp.
	FFluidGPUSettings MakeGPUSettings() const;
private:
	void FixSubobjectAttachment();
	/** True if 1 <= X*Y*Z <= MaxGPUParticles. With bReport, a warning goes to the Output Log, the screen and (editor) a notification. */
	bool CheckParticleCount(bool bReport) const;
	void UpdateTotalParticles();
	/** Ask the render thread to create GPU buffers if this world shows fluid (Game, PIE, level editor when not playing). */
	void RequestGPUBuffers(bool bIgnorePlayingInEditor = false);
	/** Respawn particles (and regenerate GPU buffers) if the spawn values changed since the last spawn. */
	void SyncParticlesWithProperties();
	void UpdateDebugSpheres();
	void InitializeParticles();
	void UpdateVolumeBounds();
	void UpdateMaterials();
	void UpdateInstances();
	FTransform GetInstanceWorldTransform(const FVector& LocalPosition) const;
	FLinearColor VelocityToColor(const float& Speed);
	void GetExternalForce();
	void CollisionsCheck();

	#if WITH_EDITOR
	virtual void PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent) override;
	virtual void PostEditUndo() override;
	// The editor world's fluid is released while Play In Editor runs (it is only drawn in editor views, but would keep
	// using GPU memory and time while nobody sees it).
	void OnBeginPIE(const bool bIsSimulating);
	void OnEndPIE(const bool bIsSimulating);
	FDelegateHandle BeginPIEHandle;
	FDelegateHandle EndPIEHandle;
	#endif

	UPROPERTY() // keep the mesh referenced for GC
	TObjectPtr<UStaticMesh> DefaultSphereMesh;
	UPROPERTY() // see Bounds
	TObjectPtr<class UInstancedStaticMeshComponent> ParticleMesh;

	// Seconds not yet simulated by the CPU reference solver (FluidAdvanceFixedStepClock).
	float TotalTime = 0.0f;
	bool IsInitialized = false;
	/** Property values the current particles were spawned with (see SyncParticlesWithProperties). */
	struct FSpawnParams
	{
		FIntVector Counts = FIntVector::ZeroValue;
		FVector BoxExtents = FVector::ZeroVector;
		FVector SpawnBoxExtents = FVector::ZeroVector;
		FVector SpawnBoxOffset = FVector::ZeroVector;
		bool operator==(const FSpawnParams& Other) const
		{
			return Counts == Other.Counts && BoxExtents == Other.BoxExtents && SpawnBoxExtents == Other.SpawnBoxExtents && SpawnBoxOffset == Other.SpawnBoxOffset;
		}
	};
	FSpawnParams GetSpawnParams() const;
	FSpawnParams SpawnedWith;
};