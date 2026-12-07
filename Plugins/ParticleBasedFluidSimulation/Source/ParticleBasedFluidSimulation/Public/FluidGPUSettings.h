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

// Fixed simulation step (seconds) of both solvers. All tuning (pressure, viscosity, collisions) assumes it.
static constexpr float FluidFixedTimeStep = 1.f / 60.f;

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

	// --- Collisions (B-022) ---
	// Colliders overlapping the volume this frame, in local simulation space (gathered on the game thread).
	TArray<FFluidColliderGPU> Colliders;
	// Overlapping components that are not box/sphere/capsule (e.g. static meshes): ignored by the fluid.
	// Only reported on screen with Atlas.Debug 1.
	int32 NumUnsupportedColliders = 0;
};
