#pragma once

#include "CoreMinimal.h"
#include "FluidParticle.h"
#include "SpatialLookup.h"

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

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Fluid", meta=(ToolTip="Stiffness: how strongly particles push apart when the density is above the target density."))
    float PressureAmplifier = 100.f;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Fluid", meta=(ToolTip="Rest density the pressure force drives the fluid towards (in unscaled volume units)."))
    float TargetDensity = 3.f;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Fluid", meta=(ToolTip="Fraction of the normal velocity kept when a particle bounces off a wall or collider (0 = no bounce, 1 = full bounce)."))
    float CollisionDampening = 0.6f;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Fluid", meta=(ToolTip="SPH smoothing radius in unscaled volume units (the volume's scale does not change it)."))
    float SmoothingRadius = 4.f;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Fluid", meta=(ToolTip="How strongly neighbouring particles drag each other's velocity along."))
    float ViscosityStrength = 1.f;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Fluid", meta=(ToolTip="Extra push-out velocity per unit of penetration depth when a particle ends up inside a collider (physics objects pushing into the fluid)."))
    float PenetrationStrength = 10.f;
};

/** Densities are clamped to at least this value before dividing by them (CPU and GPU, see FluidMath.usf MIN_DENSITY). */
static constexpr float FluidMinDensity = 1e-6f;

enum class EFluidColliderShape : uint8
{
    Box = 0,
    Sphere = 1,
    Capsule = 2,
};

/**
 * A collider expressed in the simulation's unscaled local space. Matrices use the UE row-vector convention
 * (P' = P * M), the same convention the shaders use with mul(float4(P, 1), M).
 *  - Box:     shape space = the box component's local space (incl. its scale); Extent = unscaled box extent.
 *  - Sphere:  shape space = unit sphere (radius 1) at the sphere's centre; Extent unused.
 *  - Capsule: shape space = capsule frame scaled by its radius (radius 1, axis = Z); Extent.X = half height
 *             of the cylinder part in that space.
 */
struct FFluidCollider
{
    EFluidColliderShape Shape = EFluidColliderShape::Box;
    FMatrix44f ShapeToLocal = FMatrix44f::Identity;
    FMatrix44f LocalToShape = FMatrix44f::Identity;
    FVector3f Extent = FVector3f::ZeroVector;
};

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
    void ResolveCollisions(FParticle& particle);
    void UpdateSpatialLookup(const float& Radius);
    float ConvertDensityToPressure(const float& Density);
    float CalculateSharedPressure(const float& DensityA, const float& DensityB);
    float SmoothingKernel(const float& Distance, const float& Radius);
    float SmoothingKernelDerivative(const float& Distance, const float& Radius);
    float SmoothingKernelViscosity(const float& Distance, const float& Radius);
    float CalculateDensity(const FVector& Position, const int Index);
    FVector CalculatePressureForce(const FVector& Position, const int Index);
    FVector CalculateViscosityForce(const FVector& Position, const int Index);
    FIntVector PositionToCellCoords(const FVector& Position, const float& Radius);
    uint32 HashCell(const FIntVector& CellCoords);
    uint32 GetKeyFromHash(const uint32& Hash);

    bool ResolveCollider(const FFluidCollider& Collider, FVector& Position, FVector& Velocity) const;
    FVector ReflectVelocity(const FVector& Vel, const FVector& Normal) const;

    TArray<FParticle> Particles;
    TArray<FVector> ExternalForces;
    TArray<FSpatialLookupEntry> SpatialLookup;
    TArray<uint32> StartIndices;
    FVector MinBounds = FVector::ZeroVector;
    FVector MaxBounds = FVector::ZeroVector;

    // Simulation Settings
    FVector Gravity = FVector(0.0f, 0.0f, -98.1f);
    float PressureAmplifier = 100.f;
    float TargetDensity = 3.f;
    float CollisionDampening = 0.6f;
    float SmoothingRadius = 4.f;
    float ViscosityStrength = 1.f;
    float PenetrationStrength = 10.f;

    uint32 TableSize = 0;
    const uint32 HashKey1 = 467;
    const uint32 HashKey2 = 1997;
    const uint32 HashKey3 = 57847;
};
