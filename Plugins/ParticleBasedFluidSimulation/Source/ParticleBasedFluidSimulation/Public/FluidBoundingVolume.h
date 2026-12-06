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

public:	
	UPROPERTY(EditAnywhere, Category = "Bounds")
	class UBoxComponent* Bounds;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Particles")
    int NumParticlesX = 5;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Particles")
    int NumParticlesY = 5;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Particles")
    int NumParticlesZ = 5;

    UPROPERTY(EditAnywhere, Category = "Particles", meta = (ToolTip = "Light absorption per colour channel (R, G, B). Higher values absorb that colour faster; the default absorbs red most, giving a blue tint."))
	FVector3f ExtinctionCoeff = FVector3f(1.f,0.55f,0.35f);
    UPROPERTY(EditAnywhere, Category = "Particles", meta = (ClampMin = "0.001", ToolTip = "Raymarch step size when searching for the fluid surface. Smaller is sharper but slower."))
	float MarchStepSize = 0.02f;
    UPROPERTY(EditAnywhere, Category = "Particles", meta = (ClampMin = "0.001", ToolTip = "Step size for the final light/absorption ray after the last refraction. Smaller is more accurate but slower."))
	float LightStepSize = 0.2f;
    UPROPERTY(EditAnywhere, Category = "Particles", meta = (ClampMin = "0.001", ToolTip = "Step size used to measure fluid thickness along refracted/reflected rays. Smaller is more accurate but slower."))
	float DensityStepSize = 0.25f;
    UPROPERTY(EditAnywhere, Category = "Particles", meta = (ToolTip = "Scales the density map before absorption is applied. Higher values make the fluid look thicker/darker."))
	float DensityMultiplier = 2.f;
    UPROPERTY(EditAnywhere, Category = "Particles", meta = (ClampMin = "1.0", ToolTip = "Index of refraction of the fluid (water is 1.33)."))
	float indexOfRefraction = 1.33f;
    UPROPERTY(EditAnywhere, Category = "Particles", meta = (ClampMin = "0", ClampMax = "16", ToolTip = "Maximum number of surface refractions/reflections followed per pixel. Higher is more realistic but slower."))
	int32 NumRefraction = 4;
	// Deprecated (B-004): the density map now uses Settings.SmoothingRadius, the same radius as the simulation.
	// Kept only so saved levels / Blueprints that still store "SmoothingRadius" load without warnings. Not used.
    UPROPERTY(meta = (DeprecatedProperty, DeprecationMessage = "Use Settings.SmoothingRadius. One smoothing radius now drives the CPU and GPU simulation and the density map."))
	float SmoothingRadius_DEPRECATED = 3.0f;

    UFUNCTION(CallInEditor, Category = "Particles")
    void GenerateParticleBuffers();
	
    UFUNCTION(CallInEditor, Category = "Particles")
    void RemoveParticleBuffers();

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Fluid system")
    float MaxSpeedGradient = 30.f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Fluid system")
	FFluidSimSettings Settings;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Fluid system")
	bool RunCPU = true;

	TUniquePtr<FFluidSimulationSystem> Simulation;
	TArray<FParticle> Particles;
	TArray<FVector3f> InitialPositions;
	TArray<FVector> MeshPositions;
	EAtlasVolumeState State = EAtlasVolumeState::EMPTY;

public:
	uint32 GetNumParticles();
	TArray<FVector> GetVolumeBounds();
	TArray<FOverlapResult> GetCollisionOverlaps();

	// Game thread only. Snapshot of everything the GPU simulation and renderer need this frame
	// (transform, unscaled extent, Settings, render settings). Implemented in FluidGPUSettings.cpp.
	FFluidGPUSettings MakeGPUSettings() const;
private:
	void InitializeParticles();
	void UpdateVolumeBounds();
	void UpdateMaterials();
	void UpdateInstances(const bool AllInstances);
	FLinearColor VelocityToColor(const float& Speed);
	void GetExternalForce();
	void CollisionsCheck();

	#if WITH_EDITOR
	virtual void PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent) override;
	#endif

	UStaticMesh* DefaultSphereMesh;
	class UInstancedStaticMeshComponent* ParticleMesh;

	const float SphereRadius = 1.0f;
	const float FixedTimeStep = 1.f/60.f;
	const int SetPositionsCount = 60;
	float TotalTime = 0.0f;
	int FrameCount = 0;
	bool IsInitialized = false;
};
