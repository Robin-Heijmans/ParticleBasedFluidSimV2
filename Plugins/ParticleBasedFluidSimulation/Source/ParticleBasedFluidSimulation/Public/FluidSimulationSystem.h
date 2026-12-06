#pragma once

#include "CoreMinimal.h"
#include "FluidParticle.h"
#include "SpatialLookup.h"
#include "FluidGPUSettings.h"

#include "FluidSimulationSystem.generated.h"

// Simulation space (shared by the CPU and GPU solver):
// particles live in the UNSCALED local space of the volume's Bounds box, i.e. in [-BoxExtent, +BoxExtent]
// (UBoxComponent::GetUnscaledBoxExtent). All settings below are in those local units. The Bounds world
// transform (location, rotation, scale) is only applied when drawing and when transforming colliders into
// this space, so scaling the actor scales the fluid visually without changing its behaviour.

USTRUCT(BlueprintType)
struct FFluidSimSettings
{
    GENERATED_BODY()

    /** Gravity acceleration (cm/s^2). The direction is in world space and is rotated into the volume; the magnitude is not scaled by the volume's scale. */
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Fluid", meta=(ToolTip="Gravity acceleration (cm/s^2). Direction in world space, rotated into the volume. Not affected by the volume's scale."))
    FVector Gravity = FVector(0.0f, 0.0f, -98.1f);

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Fluid", meta=(ClampMin="0", UIMin="0", UIMax="50000",
        ToolTip="Stiffness (local units^2/s^2): how strongly particles push apart when the density is above Target Density (it never pulls them together). Higher = less squashed at the bottom of deep water, but too high makes the fluid jitter at the fixed 60 Hz step, especially with a small Smoothing Radius."))
    float PressureAmplifier = 20000.f;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Fluid", meta=(ClampMin="0.0001", UIMin="0.01", UIMax="1",
        ToolTip="Rest density (particles per cubic local unit, each particle has mass 1). Roughly 1 / (particle spacing^3) of the fluid at rest: 0.2 means about 1.7 units between particles. Keep it between about 5 / Smoothing Radius^3 and 15 / Smoothing Radius^3 (20 to 60 neighbours per particle). If it is much higher than the particles can reach, only the near pressure holds the fluid up and it ends up flatter and denser; much lower and a densely spawned fluid bursts apart at the start."))
    float TargetDensity = 0.2f;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Fluid", meta=(ClampMin="0", UIMin="0", UIMax="2000",
        ToolTip="Near-pressure stiffness (local units^2/s^2). A short-range force that only ever pushes particles apart, so they cannot clump together or collapse into one point. Raise it if particles bunch up; too high makes the surface grainy."))
    float NearPressureMultiplier = 300.f;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Fluid", meta=(ToolTip="Fraction of the normal velocity kept when a particle bounces off a wall or collider (0 = no bounce, 1 = full bounce)."))
    float CollisionDampening = 0.6f;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Fluid", meta=(ToolTip="SPH smoothing radius in unscaled volume units (the volume's scale does not change it)."))
    float SmoothingRadius = 4.f;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Fluid", meta=(ClampMin="0", UIMin="0", UIMax="200",
        ToolTip="How strongly neighbouring particles drag each other's velocity along (calms sloshing). Damping rate is roughly Viscosity Strength * Target Density per second; above about 1 / (Target Density * time step) it becomes unstable."))
    float ViscosityStrength = 20.f;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Fluid", meta=(ToolTip="Extra push-out velocity per unit of penetration depth when a particle ends up inside a collider (physics objects pushing into the fluid)."))
    float PenetrationStrength = 10.f;
};

/**
 * Densities are clamped to at least this fraction of TargetDensity before the pressure force divides by them
 * (CPU and GPU, see FluidMath.usf MIN_DENSITY_FRACTION). Every particle counts itself, so a density is never 0;
 * the floor only keeps the 1/density^2 factor of a lonely splashing particle from turning into a huge kick.
 */
static constexpr float FluidMinDensityFraction = 0.25f;
/** Absolute floor for the divisions above (also used for near densities), in case TargetDensity is 0. */
static constexpr float FluidMinDensityAbsolute = 1e-6f;
/** Neighbours closer than this fraction of the smoothing radius count as coincident (pseudo-random push direction, see FluidMath.usf COINCIDENT_DISTANCE). */
static constexpr float FluidCoincidentDistance = 1e-4f;
/** Particles clamped to a wall of the volume end up 1-2x this fraction of the smoothing radius inside it, different per particle (see FluidMath.usf WALL_INSET). */
static constexpr float FluidWallInset = 1e-3f;

// Colliders are defined in FluidGPUSettings.h (FFluidColliderGPU); the CPU solver uses the same struct.
using FFluidCollider = FFluidColliderGPU;

class FFluidSimulationSystem
{
public:
    FFluidSimulationSystem();
    void InitializeParticles(TArray<FParticle>& InParticles, FVector& MinB, FVector& MaxB);
    void SetVolumeBounds(FVector& MinB, FVector& MaxB);
    /** Advances the simulation. BoundsRotation is the world rotation of the Bounds box; only used to rotate gravity into local space. */
    void StepSimulation(float DeltaTime, const FQuat& BoundsRotation);
    void ApplySettings(FFluidSimSettings& settings);
    void ApplyExternalForce(const FVector& Location, const float& ForceAmplifier, const float& radius);
    /** Pushes particles out of the given colliders (local space, see FFluidCollider). Same maths as the Resolve*Collisions kernels in FluidMath.usf. */
    void ResolveColliders(const TArray<FFluidCollider>& Colliders);

    const TArray<FParticle>& GetParticles() const { return Particles; }
private:
    void ResolveCollisions(FParticle& particle, const int Index);
    void UpdateSpatialLookup(const float& Radius);
    float ConvertDensityToPressure(const float& Density) const;
    float ConvertNearDensityToNearPressure(const float& NearDensity) const;
    // Kernels: same formulas as SmoothingKernels.ush.
    static float SmoothingKernel(const float& Distance, const float& Radius);
    static float SmoothingKernelDerivative(const float& Distance, const float& Radius);
    static float NearDensityKernel(const float& Distance, const float& Radius);
    static float NearDensityKernelDerivative(const float& Distance, const float& Radius);
    static float SmoothingKernelViscosity(const float& Distance, const float& Radius);
    /** Fills Particles[Index].Density and NearDensities[Index]. */
    void CalculateDensity(const FVector& Position, const int Index);
    /** Pressure + near-pressure acceleration of particle Index. */
    FVector CalculatePressureForce(const FVector& Position, const int Index);
    FVector CalculateViscosityForce(const FVector& Position, const int Index);
    FIntVector PositionToCellCoords(const FVector& Position, const float& Radius);
    uint32 HashCell(const FIntVector& CellCoords);
    uint32 GetKeyFromHash(const uint32& Hash);

    bool ResolveCollider(const FFluidCollider& Collider, FVector& Position, FVector& Velocity) const;
    FVector ReflectVelocity(const FVector& Vel, const FVector& Normal) const;

    TArray<FParticle> Particles;
    TArray<FVector> ExternalForces;
    TArray<float> NearDensities;
    TArray<FSpatialLookupEntry> SpatialLookup;
    TArray<uint32> StartIndices;
    FVector MinBounds = FVector::ZeroVector;
    FVector MaxBounds = FVector::ZeroVector;

    // Simulation Settings
    FVector Gravity = FVector(0.0f, 0.0f, -98.1f);
    float PressureAmplifier = 0.f;
    float TargetDensity = 0.f;
    float NearPressureMultiplier = 0.f;
    float CollisionDampening = 0.6f;
    float SmoothingRadius = 4.f;
    float ViscosityStrength = 0.f;
    float PenetrationStrength = 10.f;

    uint32 TableSize = 0;
    const uint32 HashKey1 = 467;
    const uint32 HashKey2 = 1997;
    const uint32 HashKey3 = 57847;
};
