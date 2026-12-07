#pragma once

#include "CoreMinimal.h"

// ---------
// Game thread -> render thread contract (see BACKLOG.md, "Game thread -> render thread contract").
//
// Built on the game thread by UFluidBoundingVolumeComponent::MakeGPUSettings(), copied into
// the volume's FParticleBuffers (ShaderInterface) with ENQUEUE_RENDER_COMMAND every frame. Render-thread code reads only this copy,
// never the UObject. Keep this struct plain: no UObject pointers, no references to game-thread data.
//
// Space: the simulation runs in the UNSCALED local space of the volume's Bounds box. Particles live in
// [-LocalExtent, +LocalExtent]; all simulation parameters are in those local units. LocalToWorld
// (incl. scale) is only applied when drawing.
// Scale Mode Extend Area (B-044): the actor scale is folded into LocalExtent instead, and LocalToWorld has scale 1.
// ---------

enum class EFluidColliderShape : uint8
{
	Box = 0,
	Sphere = 1,
	Capsule = 2,
};

/**
 * One collider overlapping the volume, already expressed in the volume's unscaled local simulation space.
 * Used by both solvers (FFluidCollider in FluidSimulationSystem.h is an alias). Matrices use the UE
 * row-vector convention (P' = P * M), the same convention the shaders use with mul(float4(P, 1), M).
 *  - Box:     shape space = the box component's local space (incl. its scale); Extent = unscaled box extent.
 *  - Sphere:  shape space = unit sphere (radius 1) at the sphere's centre; Extent unused.
 *  - Capsule: shape space = capsule frame scaled by its radius (radius 1, axis = Z); Extent.X = half height
 *             of the cylinder part in that space.
 */
struct FFluidColliderGPU
{
	EFluidColliderShape Shape = EFluidColliderShape::Box;
	FMatrix44f ShapeToLocal = FMatrix44f::Identity;
	FMatrix44f LocalToShape = FMatrix44f::Identity;
	FVector3f Extent = FVector3f::ZeroVector;
};

enum class EFluidForceShape : uint8
{
	Radial = 0,       // push away from / pull towards the centre of a sphere (ellipsoid in a non-uniformly scaled volume)
	Directional = 1,  // constant push along one direction inside a box
};

/**
 * One external force (UExternalForceComponent, B-006) overlapping the volume, already expressed in the volume's
 * unscaled local simulation space. Used by both solvers (FluidMath.usf ExternalForces and
 * FFluidSimulationSystem::StepSimulation). Gathered on the game thread by UFluidBoundingVolumeComponent::GetLocalForces.
 *  - LocalToRegion maps a local position into the force region's unit space: inside = unit sphere (Radial) or unit
 *    box [-1, 1]^3 (Directional). Works for moved, rotated and (non-uniformly) scaled volumes and forces.
 *  - Radial: acceleration = Strength * normalize(P - CentreLocal) (Strength < 0 pulls).
 *  - Directional: acceleration = AccelerationLocal (constant).
 *  - Both are multiplied by lerp(1, 1 - q, Falloff), q = how far towards the region edge the particle is (0 centre, 1 edge).
 *  - TargetSpeed > 0: the force only accelerates a particle until its speed along the push direction reaches TargetSpeed
 *    (a river keeps flowing at that speed instead of speeding up forever). 0 = no limit.
 */
struct FFluidForceGPU
{
	EFluidForceShape Shape = EFluidForceShape::Radial;
	FMatrix44f LocalToRegion = FMatrix44f::Identity;
	FVector3f CentreLocal = FVector3f::ZeroVector;
	FVector3f AccelerationLocal = FVector3f::ZeroVector; // Directional only (local units/s^2)
	float Strength = 0.f;                                // Radial only (local units/s^2)
	float Falloff = 0.f;
	float TargetSpeed = 0.f;                             // local units/s, 0 = unlimited
};

/** At most this many external forces act on one volume (the nearest ones are not picked; the first found win). */
static constexpr int32 FluidMaxForcesPerVolume = 64;

// Fixed simulation step (seconds) of both solvers. All tuning (pressure, viscosity, collisions) assumes it.
static constexpr float FluidFixedTimeStep = 1.f / 60.f;

/**
 * Viscosity solver (B-034), shared by the GPU (FluidMath.usf ViscosityIteration) and the CPU reference solver.
 * Stiffness of one step: A = ViscosityStrength * TargetDensity * dt (roughly the fraction of the velocity difference to
 * the neighbours that is removed per step).
 *  - A <= FluidViscosityExplicitLimit (water: 20 * 0.2 / 60 = 0.067): one explicit pass, the same maths as before M5.
 *  - Above: implicit (backward Euler) viscosity solved with Jacobi iterations. Every iteration is a weighted average of
 *    the particle's own velocity and its neighbours' with positive weights, so it can never overshoot or explode, at any
 *    viscosity. More iterations spread the drag further per step (thicker), up to FluidMaxViscosityIterations.
 *    The implicit path also does the wall-friction ghosts and the yield (B-034 lava): a liquid with a Yield Strength
 *    always runs at least one implicit iteration.
 * Capped at 3 iterations (was 4 in M5): beyond A ~ 4 (honey) the drag hardly spreads further per step, and the yield
 * holds thick liquids together instead; lava looked the same with 3 and 4 and saves about 0.45 ms at 262144 particles.
 */
static constexpr float FluidViscosityExplicitLimit = 0.1f;
static constexpr uint32 FluidMaxViscosityIterations = 3;

/** Number of viscosity passes per step: 0 = explicit (one pass), else the number of implicit Jacobi iterations. */
inline uint32 FluidViscosityIterations(float ViscosityStrength, float TargetDensity, float DeltaTime, float YieldStrength = 0.f)
{
	const float A = FMath::Max(ViscosityStrength, 0.f) * FMath::Max(TargetDensity, 0.f) * DeltaTime;
	if (A <= FluidViscosityExplicitLimit) return YieldStrength > 0.f ? 1u : 0u;
	// One iteration up to A = 1, then one more per doubling of A (2, 4, ...). The small tolerance keeps A = 4 (honey,
	// also after the preset's Target Density rescale) at the same count whatever the float rounding.
	const uint32 Iterations = 1u + static_cast<uint32>(FMath::Max(0, FMath::CeilToInt32(FMath::Log2(FMath::Max(A, 1.f)) - 1e-3f)));
	return FMath::Min(Iterations, FluidMaxViscosityIterations);
}

/**
 * Fixed-step clock shared by the GPU solver (FFluidExtention) and the CPU reference solver (component tick), B-030.
 * Adds FrameDeltaSeconds to Accumulator and returns how many FluidFixedTimeStep steps to run now (0..MaxSubsteps).
 * When the frame was so long that more than MaxSubsteps steps are due, the extra time is dropped (the fluid slows
 * down instead of spending ever more GPU time catching up). The remainder below one step is kept, so the
 * simulation speed matches real time at any frame rate that needs at most MaxSubsteps steps per frame
 * (default 3: down to 20 fps; above 60 fps some frames run no step).
 */
inline uint32 FluidAdvanceFixedStepClock(float& Accumulator, float FrameDeltaSeconds, uint32 MaxSubsteps)
{
	Accumulator += FMath::Max(FrameDeltaSeconds, 0.f);
	const uint32 MaxSteps = FMath::Max(MaxSubsteps, 1u);
	// Small tolerance so 2 * (1/60) accumulated in floats still counts as 2 steps.
	const uint32 Due = static_cast<uint32>(FMath::FloorToInt32((Accumulator + 1e-6f) / FluidFixedTimeStep));
	const uint32 Steps = FMath::Min(Due, MaxSteps);
	Accumulator = FMath::Max(Accumulator - Steps * FluidFixedTimeStep, 0.f);
	if (Due > MaxSteps)
	{
		// Drop the time we could not simulate; keep only the part below one step.
		Accumulator = FMath::Fmod(Accumulator, FluidFixedTimeStep);
	}
	return Steps;
}

struct FFluidGPUSettings
{
	// --- Space ---
	// Bounds component transform, including scale. Local (simulation) space -> world space.
	FMatrix44f LocalToWorld = FMatrix44f::Identity;
	// Inverse of LocalToWorld. World space -> local (simulation) space.
	FMatrix44f WorldToLocal = FMatrix44f::Identity;
	// Unscaled half size of the Bounds box (UBoxComponent::GetUnscaledBoxExtent). Simulation domain is [-LocalExtent, +LocalExtent].
	FVector3f LocalExtent = FVector3f(100.f);

	// --- Simulation (local units) ---
	// Settings.Gravity rotated into local space (rotation only, magnitude not scaled).
	FVector3f GravityLocal = FVector3f(0.f, 0.f, -98.1f);
	// Defaults below only matter before MakeGPUSettings runs; the real values come from FFluidSimSettings.
	float PressureAmplifier = 0.f;
	float TargetDensity = 0.f;
	// Settings.NearPressureMultiplier (always-repulsive short-range pressure).
	float NearPressureMultiplier = 0.f;
	float ViscosityStrength = 0.f;
	float CollisionDampening = 0.6f;
	float SmoothingRadius = 4.f;
	// How hard particles are pushed out of colliders (Settings.PenetrationStrength).
	float PenetrationStrength = 10.f;
	// Settings.WallFriction (B-034): 0 = walls/colliders are slippery, 1 = the liquid sticks to them (no-slip).
	float WallFriction = 0.f;
	// Settings.YieldStrength (B-034 lava): local units/s^2, 0 = off.
	float YieldStrength = 0.f;
	uint32 NumParticles = 0;
	// Simulation step for this frame. Not set by MakeGPUSettings: FFluidExtention fills it in
	// (FluidFixedTimeStep when steps are due, 0 when the simulation is paused / not stepping).
	float DeltaTime = 0.f;
	// Number of DeltaTime steps to run this frame (B-030). Filled in by FFluidExtention together with DeltaTime.
	uint32 NumSubsteps = 0;
	// Component's MaxSubsteps (clamped >= 1). FFluidExtention uses it to compute NumSubsteps.
	uint32 MaxSubsteps = 3;

	// --- Rendering ---
	FVector3f ExtinctionCoeff = FVector3f(0.9f, 0.32f, 0.14f);
	float MarchStepSize = 0.25f;
	float LightStepSize = 0.25f;
	float DensityStepSize = 0.25f;
	float DensityMultiplier = 3.f;
	float IndexOfRefraction = 1.33f;
	uint32 NumRefractions = 4;
	// Density map texels per axis (cube). Changing it recreates the texture on the render thread.
	uint32 DensityMapResolution = 128;
	// Gaussian blur of the density map (sigma, local units). 0 = off.
	float SurfaceSmoothing = 1.5f;
	// B-036 material look (FFluidLookSettings). ShadingModel: 0 = Transparent, 1 = Scattering, 2 = Emissive
	// (EFluidShadingModel; FluidMarch.usf SHADING_* constants).
	uint32 ShadingModel = 0;
	float Roughness = 0.07f;
	FVector3f ScatteringColor = FVector3f::ZeroVector;
	FVector3f EmissiveColor = FVector3f(1.f, 0.32f, 0.05f);   // normalised so its largest channel is 1
	float EmissiveIntensity = 0.f;                            // nits of the hottest glow
	float CrustAmount = 0.f;
	float CrustScale = 8.f;                                   // local units
	FVector3f CrustColor = FVector3f(0.035f, 0.03f, 0.028f);
	float FlowSpeed = 1.f;

	// --- Collisions (B-022) ---
	// Colliders overlapping the volume this frame, in local simulation space (gathered on the game thread).
	TArray<FFluidColliderGPU> Colliders;
	// Overlapping components that are not box/sphere/capsule (e.g. static meshes): ignored by the fluid.
	// Only reported on screen with Atlas.Debug 1.
	int32 NumUnsupportedColliders = 0;

	// --- External forces (B-006) ---
	// UExternalForceComponents whose region overlaps the volume this frame, in local simulation space.
	TArray<FFluidForceGPU> Forces;
};
