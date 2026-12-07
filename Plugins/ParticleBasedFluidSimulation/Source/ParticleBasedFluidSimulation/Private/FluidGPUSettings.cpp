#include "FluidGPUSettings.h"

#include "FluidBoundingVolume.h"
#include "Components/BoxComponent.h"

FFluidGPUSettings UFluidBoundingVolumeComponent::MakeGPUSettings() const
{
	check(IsInGameThread());

	FFluidGPUSettings Out;

	// --- Space ---
	if (Bounds)
	{
		const FTransform BoundsTransform = Bounds->GetComponentTransform();
		Out.LocalToWorld = FMatrix44f(BoundsTransform.ToMatrixWithScale());
		Out.WorldToLocal = FMatrix44f(BoundsTransform.ToInverseMatrixWithScale());
		Out.LocalExtent  = FVector3f(Bounds->GetUnscaledBoxExtent());

		// Rotate gravity into local space; do not scale its magnitude (space decision in BACKLOG.md).
		Out.GravityLocal = FVector3f(BoundsTransform.GetRotation().UnrotateVector(Settings.Gravity));
	}
	else
	{
		Out.GravityLocal = FVector3f(Settings.Gravity);
	}

	// --- Simulation ---
	Out.PressureAmplifier  = Settings.PressureAmplifier;
	Out.TargetDensity      = Settings.TargetDensity;
	Out.NearPressureMultiplier = Settings.NearPressureMultiplier;
	Out.ViscosityStrength  = Settings.ViscosityStrength;
	Out.CollisionDampening = Settings.CollisionDampening;
	Out.SmoothingRadius    = FMath::Max(Settings.SmoothingRadius, UE_KINDA_SMALL_NUMBER);
	Out.PenetrationStrength = Settings.PenetrationStrength;
	Out.NumParticles       = static_cast<uint32>(FMath::Max(0, NumParticlesX * NumParticlesY * NumParticlesZ));
	Out.DeltaTime          = 0.f; // filled in by FFluidExtention
	Out.NumSubsteps        = 0;   // filled in by FFluidExtention
	Out.MaxSubsteps        = static_cast<uint32>(FMath::Clamp(MaxSubsteps, 1, 8));

	// --- Rendering ---
	Out.ExtinctionCoeff   = ExtinctionCoeff;
	Out.MarchStepSize     = FMath::Max(MarchStepSize, UE_KINDA_SMALL_NUMBER);
	Out.LightStepSize     = FMath::Max(LightStepSize, UE_KINDA_SMALL_NUMBER);
	Out.DensityStepSize   = FMath::Max(DensityStepSize, UE_KINDA_SMALL_NUMBER);
	Out.DensityMultiplier = DensityMultiplier;
	Out.IndexOfRefraction = indexOfRefraction;
	Out.NumRefractions    = static_cast<uint32>(FMath::Max(0, NumRefraction));
	Out.DensityMapResolution = static_cast<uint32>(FMath::Clamp(DensityMapResolution, 16, 256));
	Out.SurfaceSmoothing  = FMath::Max(SurfaceSmoothing, 0.f);

	// --- Collisions ---
	// World overlap query + transform into local space happen here, on the game thread.
	Out.Colliders = GetLocalColliders(&Out.NumUnsupportedColliders);

	return Out;
}
