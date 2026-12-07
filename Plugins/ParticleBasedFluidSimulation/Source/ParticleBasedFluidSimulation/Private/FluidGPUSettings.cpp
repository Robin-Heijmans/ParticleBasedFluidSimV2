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
	}
	// Rotated into local space; magnitude unscaled (space decision in BACKLOG.md) unless bScaleGravityWithVolume (B-025).
	Out.GravityLocal = FVector3f(GetLocalGravity());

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

	// --- Rendering --- (Look = preset part, RenderQuality = cost; B-012)
	Out.ExtinctionCoeff   = Look.ExtinctionCoeff;
	Out.DensityMultiplier = Look.DensityMultiplier;
	Out.IndexOfRefraction = Look.IndexOfRefraction;
	Out.SurfaceSmoothing  = FMath::Max(Look.SurfaceSmoothing, 0.f);
	Out.MarchStepSize     = FMath::Max(RenderQuality.MarchStepSize, UE_KINDA_SMALL_NUMBER);
	Out.LightStepSize     = FMath::Max(RenderQuality.LightStepSize, UE_KINDA_SMALL_NUMBER);
	Out.DensityStepSize   = FMath::Max(RenderQuality.DensityStepSize, UE_KINDA_SMALL_NUMBER);
	Out.NumRefractions    = static_cast<uint32>(FMath::Max(0, RenderQuality.NumRefractions));
	Out.DensityMapResolution = static_cast<uint32>(FMath::Clamp(RenderQuality.DensityMapResolution, 16, 256));

	// --- Collisions ---
	// World overlap query + transform into local space happen here, on the game thread.
	Out.Colliders = GetLocalColliders(&Out.NumUnsupportedColliders);

	return Out;
}
