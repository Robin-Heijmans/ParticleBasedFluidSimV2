#include "FluidGPUSettings.h"

#include "FluidBoundingVolume.h"
#include "Components/BoxComponent.h"

FFluidGPUSettings UFluidBoundingVolumeComponent::MakeGPUSettings() const
{
	check(IsInGameThread());

	FFluidGPUSettings Out;

	// --- Space ---
	// Scale Mode Extend Area (B-044): Bounds has absolute scale 1 and the actor scale is folded into its extent
	// (ApplyScaleModeToBoxes), so LocalExtent is the bigger box and LocalToWorld carries no scale. Nothing special here.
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
	// B-056: capped at what the fixed step can carry at this smoothing radius (same in the CPU solver's ApplySettings).
	Out.PressureAmplifier  = FluidStablePressureAmplifier(Settings.PressureAmplifier, FMath::Max(Settings.SmoothingRadius, UE_KINDA_SMALL_NUMBER));
	Out.TargetDensity      = Settings.TargetDensity;
	Out.NearPressureMultiplier = Settings.NearPressureMultiplier;
	Out.ViscosityStrength  = Settings.ViscosityStrength;
	Out.CollisionDampening = Settings.CollisionDampening;
	Out.SmoothingRadius    = FMath::Max(Settings.SmoothingRadius, UE_KINDA_SMALL_NUMBER);
	Out.PenetrationStrength = Settings.PenetrationStrength;
	Out.WallFriction       = FMath::Clamp(Settings.WallFriction, 0.f, 1.f);
	Out.YieldStrength      = FMath::Max(Settings.YieldStrength, 0.f);
	// B-077: capped at what the fixed step can carry at this smoothing radius (same in the CPU solver's ApplySettings).
	Out.SurfaceTension     = FluidStableSurfaceTension(Settings.SurfaceTension, Out.SmoothingRadius);
	Out.ParticleCapacity   = static_cast<uint32>(GetParticleCapacity()); // B-039 pool size
	Out.DeltaTime          = 0.f; // filled in by FFluidExtention
	Out.NumSubsteps        = 0;   // filled in by FFluidExtention
	Out.MaxSubsteps        = static_cast<uint32>(FMath::Clamp(MaxSubsteps, 1, 8));

	// --- Rendering --- (Look = preset part, RenderQuality = cost; B-012)
	// B-035: Absorption is per world metre at rest density. The shader multiplies the density by DensityMultiplier =
	// 1 / TargetDensity (fill fraction ~1 inside the liquid at any particle spacing) and converts local distances to
	// metres through the Bounds transform.
	Out.ExtinctionCoeff   = Look.Absorption.ComponentMax(FVector3f::ZeroVector);
	Out.DensityMultiplier = 1.f / FMath::Max(Settings.TargetDensity, 1e-6f);
	Out.IndexOfRefraction = Look.IndexOfRefraction;
	Out.SurfaceSmoothing  = FMath::Max(Look.SurfaceSmoothing, 0.f);
	// B-036 material look.
	Out.ShadingModel      = static_cast<uint32>(Look.ShadingModel);
	Out.Roughness         = FMath::Clamp(Look.Roughness, 0.02f, 1.f);
	Out.ScatteringColor   = FVector3f(Look.ScatteringColor.R, Look.ScatteringColor.G, Look.ScatteringColor.B).ComponentMax(FVector3f::ZeroVector);
	{
		// The shader builds the heat ramp from the hue (largest channel 1); the brightness is EmissiveIntensity.
		const FVector3f Emissive = FVector3f(Look.EmissiveColor.R, Look.EmissiveColor.G, Look.EmissiveColor.B).ComponentMax(FVector3f::ZeroVector);
		const float MaxChannel = Emissive.GetMax();
		Out.EmissiveColor = MaxChannel > UE_KINDA_SMALL_NUMBER ? Emissive / MaxChannel : FVector3f::ZeroVector;
	}
	Out.EmissiveIntensity = FMath::Max(Look.EmissiveIntensity, 0.f);
	Out.EmissiveExposureIndependence = FMath::Clamp(Look.EmissiveExposureIndependence, 0.f, 1.f);
	Out.CrustAmount       = FMath::Clamp(Look.CrustAmount, 0.f, 1.f);
	Out.CrustScale        = FMath::Max(Look.CrustScale, 0.1f);
	Out.CrustColor        = FVector3f(Look.CrustColor.R, Look.CrustColor.G, Look.CrustColor.B).ComponentMax(FVector3f::ZeroVector);
	Out.FlowSpeed         = FMath::Max(Look.FlowSpeed, 0.f);
	// B-053 molten metal.
	Out.MetalReflectance  = FVector3f(FMath::Clamp(Look.MetalReflectance.R, 0.f, 1.f), FMath::Clamp(Look.MetalReflectance.G, 0.f, 1.f), FMath::Clamp(Look.MetalReflectance.B, 0.f, 1.f));
	Out.Iridescence       = FMath::Clamp(Look.Iridescence, 0.f, 1.f);
	// B-038 surface waves / B-058 flow ripples.
	Out.bWaves            = Look.Waves.bEnabled && Look.Waves.Amplitude > 0.f;
	Out.WaveAmplitude     = FMath::Max(Look.Waves.Amplitude, 0.f);
	Out.WaveLength        = FMath::Max(Look.Waves.Wavelength, 1.f);
	Out.WaveSpeed         = FMath::Max(Look.Waves.Speed, 0.f);
	Out.WaveDirection     = FMath::DegreesToRadians(Look.Waves.Direction);
	Out.WaveChoppiness    = FMath::Clamp(Look.Waves.Choppiness, 0.f, 1.f);
	Out.FlowRipples       = FMath::Max(Look.FlowRipples, 0.f);
	Out.FlowRippleSize    = FMath::Max(Look.FlowRippleSize, 0.1f);
	Out.MarchStepSize     = FMath::Max(RenderQuality.MarchStepSize, UE_KINDA_SMALL_NUMBER);
	Out.LightStepSize     = FMath::Max(RenderQuality.LightStepSize, UE_KINDA_SMALL_NUMBER);
	Out.DensityStepSize   = FMath::Max(RenderQuality.DensityStepSize, UE_KINDA_SMALL_NUMBER);
	Out.NumRefractions    = static_cast<uint32>(FMath::Max(0, RenderQuality.NumRefractions));
	Out.DensityMapResolution = static_cast<uint32>(FMath::Clamp(RenderQuality.DensityMapResolution, 16, 256));

	// --- Collisions ---
	// World overlap query + transform into local space happen here, on the game thread.
	Out.Colliders = GetLocalColliders(&Out.NumUnsupportedColliders);

	// --- External forces (B-006) --- same gather as the CPU reference solver (component tick).
	Out.Forces = GetLocalForces();

	// --- Emitters (B-039) --- the spawn schedule is filled in by FFluidExtention (GPU clock).
	Out.Emitters = GetLocalEmitters();

	// --- Sinks and open faces (B-040) --- the sink rate budgets are filled in by FFluidExtention (GPU clock).
	Out.OpenFaces = OpenFaces.ToMask();
	Out.Sinks = GetLocalSinks();

	// --- Wave maker (B-057) --- the paddle face is always a wall. Its clock runs on the render thread (FParticleBuffers).
	Out.WaveMaker = GetLocalWaveMaker();
	if (Out.WaveMaker.IsActive())
	{
		Out.OpenFaces &= ~(1u << Out.WaveMaker.Face);
	}

	return Out;
}
