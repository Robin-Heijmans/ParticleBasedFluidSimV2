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

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Atlas/Particles", meta = (ClampMin = "1"))
    int NumParticlesX = 5;
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Atlas/Particles", meta = (ClampMin = "1"))
    int NumParticlesY = 5;
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Atlas/Particles", meta = (ClampMin = "1"))
    int NumParticlesZ = 5;
	/** Scale of the CPU debug sphere mesh (0.02 = radius 1 unscaled unit). Visual only; scales with the volume. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Atlas/Particles", meta = (ClampMin = "0.0", ToolTip = "Scale of the CPU debug spheres (0.02 = radius 1 local unit). Visual only; the spheres scale with the volume."))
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

	UFUNCTION(CallInEditor, Category = "Atlas/Particles")
    void GenerateParticleBuffers();

    UFUNCTION(CallInEditor, Category = "Atlas/Particles")
    void RemoveParticleBuffers();

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Atlas/Fluid system")
    float MaxSpeedGradient = 30.f;
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Atlas/Fluid system")
	bool RunCPU = true;
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Atlas/Fluid system")
	FFluidSimSettings Settings;
	//UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Atlas/Fluid system")
	TUniquePtr<FFluidSimulationSystem> Simulation;

	TArray<FParticle> Particles;
	TArray<FVector3f> InitialPositions;
	EAtlasVolumeState State = EAtlasVolumeState::EMPTY;

public:
	uint32 GetNumParticles();
	/** Min/max corner of the simulation box in the unscaled local space of Bounds (= -/+ unscaled box extent). */
	TArray<FVector> GetVolumeBounds();
	TArray<FOverlapResult> GetCollisionOverlaps();
	/** Overlapping box/sphere/capsule colliders, transformed into the unscaled local simulation space. */
	TArray<FFluidCollider> GetLocalColliders();
	// Game thread only. Snapshot of everything the GPU simulation and renderer need this frame
	// (transform, unscaled extent, Settings, render settings). Implemented in FluidGPUSettings.cpp.
	FFluidGPUSettings MakeGPUSettings() const;
private:
	void FixSubobjectAttachment();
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
	#endif

	UPROPERTY() // keep the mesh referenced for GC
	TObjectPtr<UStaticMesh> DefaultSphereMesh;
	UPROPERTY() // see Bounds
	TObjectPtr<class UInstancedStaticMeshComponent> ParticleMesh;

	const float FixedTimeStep = 1.f/60.f;
	float TotalTime = 0.0f;
	bool IsInitialized = false;
};