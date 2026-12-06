// Fill out your copyright notice in the Description page of Project Settings.

#pragma once

#include "CoreMinimal.h"
#include "Components/SceneComponent.h"
#include "FluidSimulationSystem.h"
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

	/** Radius of one particle in unscaled volume units: the spawn grid spacing is 2.1x this and the CPU debug spheres use it. Scales with the volume visually only. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Particles", meta = (ClampMin = "0.01", UIMin = "0.1", ToolTip = "Radius of one particle in unscaled volume units. Spawn spacing is 2.1x this; also the size of the CPU debug spheres."))
	float ParticleSize = 1.0f;

	/** Maximum number of particles the GPU solver accepts (NumParticlesX * Y * Z). */
	static constexpr int32 MaxGPUParticles = 262144;

    UPROPERTY(EditAnywhere, Category = "Particles")
	FVector3f ExtinctionCoeff = FVector3f(1.f,0.55f,0.35f);
    UPROPERTY(EditAnywhere, Category = "Particles")
	float MarchStepSize = 0.02f;
    UPROPERTY(EditAnywhere, Category = "Particles")
	float LightStepSize = 0.2f;
    UPROPERTY(EditAnywhere, Category = "Particles")
	float DensityStepSize = 0.25f;
    UPROPERTY(EditAnywhere, Category = "Particles")
	float DensityMultiplier = 2.f;
    UPROPERTY(EditAnywhere, Category = "Particles")
	float indexOfRefraction = 1.33f;
    UPROPERTY(EditAnywhere, Category = "Particles")
	int32 NumRefraction = 4;
    UPROPERTY(EditAnywhere, Category = "Particles")
	float SmoothingRadius = 3.0;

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
	EAtlasVolumeState State = EAtlasVolumeState::EMPTY;

public:
	uint32 GetNumParticles();
	/** Min/max corner of the simulation box in the unscaled local space of Bounds (= -/+ unscaled box extent). */
	TArray<FVector> GetVolumeBounds();
	TArray<FOverlapResult> GetCollisionOverlaps();
	/** Overlapping box/sphere/capsule colliders, transformed into the unscaled local simulation space. */
	TArray<FFluidCollider> GetLocalColliders();
private:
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

	UStaticMesh* DefaultSphereMesh;
	class UInstancedStaticMeshComponent* ParticleMesh;

	const float FixedTimeStep = 1.f/60.f;
	float TotalTime = 0.0f;
	bool IsInitialized = false;
};
