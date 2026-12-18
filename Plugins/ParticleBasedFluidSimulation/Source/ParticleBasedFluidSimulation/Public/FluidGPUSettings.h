#pragma once

#include "CoreMinimal.h"
#include <atomic>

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

/** Upper bound of MaxSubsteps (the volume's property is clamped to 1..this). Size of the per-step emitter schedule. */
static constexpr uint32 FluidMaxSubstepsLimit = 8;

/** At most this many emitters feed one volume (the first found win). */
static constexpr int32 FluidMaxEmittersPerVolume = 32;

// ---------
// Particle pool and emitters (B-039).
//
// Both solvers keep the particles in a pool of ParticleCapacity slots; the alive particles always occupy slots
// [0, AliveCount). Emitters append new particles at the end (slot AliveCount + i) until the pool is full; extra
// particles are dropped, so an emitter stops by itself once the volume is full. The GPU keeps AliveCount in a buffer
// (FParticleBuffers::ParticleCount) and dispatches every particle pass indirectly from it, so the CPU never waits for
// the GPU. B-040 (sinks): killed particles go to a "dead" key at the end of the counting sort and AliveCount becomes the
// start of that key, so the reorder pass that runs every step compacts them out for free.
// ---------

/** Lattice of an emitter's cross-section (B-039). */
enum class EFluidEmitterShapeGPU : uint8
{
	Disc = 0,       // sunflower (Vogel) spiral in the unit disc; shrinks to its centre when fading
	Rectangle = 1,  // GridX x GridY grid in the unit square; shrinks to its centre when fading
	FaceBottom = 2, // grid on a side face of the volume; shrinks from the top (the inflow's water level drops) when fading
};

/**
 * One emitter (UFluidEmitterComponent) feeding the volume, already in the volume's unscaled local simulation space.
 * Gathered on the game thread by UFluidBoundingVolumeComponent::GetLocalEmitters. FluidScheduleEmitters turns it into the
 * new particles of every fixed step of a frame (per solver: the GPU and the CPU reference solver run their own clocks).
 *
 * Continuous emission (B-039 follow-up): the cross-section (OriginLocal + x * AxisU + y * AxisV, (x, y) in the unit disc
 * or square) carries a lattice of PointCount points about one rest spacing (Target Density^(-1/3)) apart. Every point
 * emits one particle per Period seconds, each at its own phase (a low-discrepancy number per point), and every new
 * particle is placed where it has travelled to since its exact emission time within the step. So the stream leaves the
 * nozzle as one continuous body: no layers or pulses, and no two particles closer than the lattice spacing. Rate =
 * PointCount / Period. While fading in or out (Fade In / Fade Out Time, stop, pool nearly full) only the inner part of
 * the lattice emits (FaceBottom: the lower rows), so the rate and the stream's cross-section taper together at the same
 * exit speed, and the stream thins out instead of breaking off.
 */
struct FFluidEmitterGPU
{
	uint32 Id = 0;                                     // UObject unique id of the emitter component (key of the per-solver state)
	EFluidEmitterShapeGPU Shape = EFluidEmitterShapeGPU::Disc;
	FVector3f OriginLocal = FVector3f::ZeroVector;     // centre of the nozzle
	FVector3f AxisU = FVector3f(0.f, 1.f, 0.f);        // half size of the nozzle cross-section (disc: radius vectors)
	FVector3f AxisV = FVector3f(0.f, 0.f, 1.f);
	FVector3f Direction = FVector3f(1.f, 0.f, 0.f);    // unit stream direction
	float ExitSpeed = 0.f;                             // local units/s, along Direction
	float Period = 0.f;                                // seconds between two particles of the same lattice point (0 = off)
	uint32 PointCount = 0;                             // lattice points (disc: spiral points; grid: GridX * GridY)
	uint32 GridX = 0;                                  // grid columns along AxisU (grid shapes)
	uint32 GridY = 0;                                  // grid rows along AxisV (grid shapes)
	float SpreadTan = 0.f;                             // tan(spread half angle): random sideways velocity, fraction of ExitSpeed
	float SpeedJitter = 0.f;                           // random +- fraction of ExitSpeed
	float FadeInTime = 0.f;                            // seconds from nothing to full flow (0 = at once)
	float FadeOutTime = 0.f;                           // seconds from full flow to nothing (0 = at once)
	uint64 MaxCount = 0;                               // stop after this many particles (0 = never)
	uint32 RestartCounter = 0;                         // UFluidEmitterComponent::Restart bumps it: resets the per-solver count
	bool bEmitting = false;                            // enabled, active and within its duration

	float Rate() const { return Period > 0.f ? float(PointCount) / Period : 0.f; }
};

/** Per-solver state of one emitter. */
struct FFluidEmitterState
{
	double Cycle = 0.0;           // emitter clock in periods (each lattice point emits when it crosses its phase)
	float Level = 0.f;            // flow level 0..1 (fade in / out): fraction of the lattice that emits
	uint64 Emitted = 0;           // particles spawned since Play / Restart (Stop After Particles)
	uint32 RestartCounter = 0;
};

/** One new particle (local space), as both solvers and the EmitParticles kernel read it (FFluidSpawnData in FluidMath.usf). */
struct FFluidSpawnParticle
{
	FVector3f Position = FVector3f::ZeroVector;
	float Pad0 = 0.f;
	FVector3f Velocity = FVector3f::ZeroVector;
	float Pad1 = 0.f;
};
static_assert(sizeof(FFluidSpawnParticle) == 32, "Must match FFluidSpawnData in FluidMath.usf");

/** The new particles of all emitters of a volume for the fixed steps of one frame: step s spawns [StepStart[s], StepStart[s + 1]). */
struct FFluidSpawnBatch
{
	TArray<FFluidSpawnParticle> Particles;
	uint32 StepStart[FluidMaxSubstepsLimit + 1] = {};

	uint32 StepCount(uint32 Step) const { return Step < FluidMaxSubstepsLimit ? StepStart[Step + 1] - StepStart[Step] : 0u; }
	void Reset() { Particles.Reset(); FMemory::Memzero(StepStart); }
};

/**
 * Plans the new particles of every emitter for the NumSteps fixed steps of this frame (positions and velocities, clamped
 * into the box [-LocalExtent, LocalExtent] with Inset) and advances the emitters' States. Shared by the GPU path
 * (FFluidExtention) and the CPU reference solver (component tick), so both spawn exactly the same particles.
 * FreeRoom = how many particles still fit in the pool (estimate): when the room left is about what the emitters spawn while
 * fading out, they fade out (and back in when a sink makes room again), so a full pool is reached smoothly.
 * MaxPerStep caps the particles of one step (the pool size; more could never fit).
 */
PARTICLEBASEDFLUIDSIMULATION_API void FluidScheduleEmitters(const TArray<FFluidEmitterGPU>& Emitters, TMap<uint32, FFluidEmitterState>& States,
	uint32 NumSteps, uint32 MaxPerStep, int64 FreeRoom, const FVector3f& LocalExtent, float Inset, FFluidSpawnBatch& Out);

// ---------
// Sinks and open faces (B-040).
//
// A particle is removed ("killed") when, at the start of a fixed step, its position is inside a sink region or beyond an
// open face of the volume's box. GPU: CountCells (FluidMath.usf UpdateSpatialLookup) gives it the "dead" key (index =
// ParticleCapacity) of the counting sort, the reorder packs the alive particles first, and CompactParticleCount sets the
// alive count to the start of the dead key's range (SpatialOffsets[ParticleCapacity]). The emitters then append from
// there, so freed slots are refilled automatically. CPU reference solver: remove-swap (FFluidSimulationSystem::RemoveDeadParticles).
// ---------

/** Bits of FFluidGPUSettings::OpenFaces: a face of the box (local axes) that does not bounce particles but removes them. */
enum EFluidOpenFace : uint32
{
	FluidOpenFace_PosX = 1u << 0,
	FluidOpenFace_NegX = 1u << 1,
	FluidOpenFace_PosY = 1u << 2,
	FluidOpenFace_NegY = 1u << 3,
	FluidOpenFace_PosZ = 1u << 4,
	FluidOpenFace_NegZ = 1u << 5,
};

/** Kill region shape of a sink (UFluidSinkComponent::Shape). Same values in FluidMath.usf (SinkContains). */
enum class EFluidSinkShapeGPU : uint8
{
	Box = 0,     // unit box [-1, 1]^3 in region space
	Sphere = 1,  // unit sphere in region space
};

/** At most this many sinks act on one volume (the first found win). */
static constexpr int32 FluidMaxSinksPerVolume = 32;

/**
 * One sink (UFluidSinkComponent) overlapping the volume, already in the volume's unscaled local simulation space.
 * Gathered on the game thread by UFluidBoundingVolumeComponent::GetLocalSinks. LocalToRegion maps a local position into
 * the region's unit space (inside = unit box or unit sphere), so moved, rotated and (non-uniformly) scaled volumes and
 * sinks all work. Rate > 0 limits how many particles it removes per second: StepBudgets is filled per frame and per solver
 * by FluidScheduleSink (like the emitters' StepCounts).
 */
struct FFluidSinkGPU
{
	uint32 Id = 0;                                     // UObject unique id of the sink component (key of the per-solver state)
	EFluidSinkShapeGPU Shape = EFluidSinkShapeGPU::Box;
	FMatrix44f LocalToRegion = FMatrix44f::Identity;
	float Rate = 0.f;                                  // most particles removed per second, 0 = no limit
	// Filled per frame by FluidScheduleSink: most particles to remove in each fixed step (MAX_uint32 = no limit).
	uint32 StepBudgets[FluidMaxSubstepsLimit] = { MAX_uint32, MAX_uint32, MAX_uint32, MAX_uint32, MAX_uint32, MAX_uint32, MAX_uint32, MAX_uint32 };

	bool IsLimited() const { return Rate > 0.f; }
};

/** Per-solver state of a rate-limited sink (fractional particles of budget carried to the next step). */
struct FFluidSinkState
{
	double Accumulator = 0.0;
};

/** Fills Sink.StepBudgets for the NumSteps fixed steps of this frame from its Rate, and advances State. */
inline void FluidScheduleSink(FFluidSinkGPU& Sink, FFluidSinkState& State, uint32 NumSteps)
{
	for (uint32& Budget : Sink.StepBudgets) Budget = MAX_uint32;
	if (!Sink.IsLimited())
	{
		State.Accumulator = 0.0;
		return;
	}
	const uint32 Steps = FMath::Min(NumSteps, FluidMaxSubstepsLimit);
	for (uint32 Step = 0; Step < Steps; Step++)
	{
		// Only the fraction below one particle is carried over: a sink that removed less than its budget does not save
		// up the rest for a burst later.
		State.Accumulator += double(Sink.Rate) * FluidFixedTimeStep;
		const double Count = FMath::FloorToDouble(State.Accumulator);
		State.Accumulator -= Count;
		Sink.StepBudgets[Step] = static_cast<uint32>(FMath::Min(Count, double(MAX_uint32 - 1)));
	}
}

/** True if the local position P is inside the sink's region. Mirrors SinkContains in FluidMath.usf. */
inline bool FluidSinkContains(const FFluidSinkGPU& Sink, const FVector3f& P)
{
	const FVector3f Q = Sink.LocalToRegion.TransformPosition(P);
	return Sink.Shape == EFluidSinkShapeGPU::Box
		? (FMath::Abs(Q.X) <= 1.f && FMath::Abs(Q.Y) <= 1.f && FMath::Abs(Q.Z) <= 1.f)
		: (Q.SizeSquared() <= 1.f);
}

/** True if P is beyond an open face of the box [MinBounds, MaxBounds] (OpenFaces = EFluidOpenFace bits). Mirrors OutsideOpenFace in FluidMath.usf. */
inline bool FluidOutsideOpenFace(uint32 OpenFaces, const FVector3f& P, const FVector3f& MinBounds, const FVector3f& MaxBounds)
{
	if (OpenFaces == 0) return false;
	return ((OpenFaces & FluidOpenFace_PosX) && P.X > MaxBounds.X) || ((OpenFaces & FluidOpenFace_NegX) && P.X < MinBounds.X)
		|| ((OpenFaces & FluidOpenFace_PosY) && P.Y > MaxBounds.Y) || ((OpenFaces & FluidOpenFace_NegY) && P.Y < MinBounds.Y)
		|| ((OpenFaces & FluidOpenFace_PosZ) && P.Z > MaxBounds.Z) || ((OpenFaces & FluidOpenFace_NegZ) && P.Z < MinBounds.Z);
}

// ---------
// Wave maker (B-057): a paddle (piston) that moves one face of the box in and out, like the wave paddle of a test basin.
// It pushes real waves into the fluid: they travel across the volume, reflect off the closed walls, run up slopes and
// colliders, break when they get steep and wash out through open faces. The paddle face is a moving wall: both solvers use
// WallMin / WallMax (the box with the paddle face moved in by the current stroke) instead of the box for the wall clamp,
// the B-045 wall mirror, the wall friction ghosts and the wall limit of the viscosity, and the wall's velocity for the
// bounce. Open faces and the kill test keep the box. Off (Face = FluidWaveFaceNone) the walls are exactly the box.
// ---------

/** FFluidWaveMakerGPU::Face when there is no wave maker. Other values: EFluidVolumeFace (0 +X, 1 -X, 2 +Y, 3 -Y, 4 +Z, 5 -Z). */
static constexpr uint32 FluidWaveFaceNone = 0xFFu;

/** Wave maker of a volume (UFluidBoundingVolumeComponent::WaveMaker), in the volume's unscaled local units. */
struct FFluidWaveMakerGPU
{
	uint32 Face = FluidWaveFaceNone;  // paddle face (EFluidVolumeFace index; also its EFluidOpenFace bit: 1 << Face)
	float Stroke = 0.f;               // peak-to-peak paddle travel (local units); the paddle moves between the face and Stroke inside it
	float Period = 2.f;               // seconds per wave
	float Irregularity = 0.f;         // 0 = one regular wave train, 1 = a mix of three periods (irregular sea)
	float StartUpTime = 2.f;          // seconds over which the stroke grows from 0 (no shock at the start)

	bool IsActive() const { return Face < 6u && Stroke > 0.f && Period > 0.f; }
};

/** Per-solver state of the wave maker: its clock and the paddle position of the last step. */
struct FFluidWaveMakerState
{
	double Time = 0.0;
	float Offset = 0.f;   // paddle position: distance from the face into the box (local units)
};

/**
 * The box walls as the simulation sees them in one step: WallMin = -LocalExtent + MinShift, WallMax = LocalExtent + MaxShift
 * (a paddle on a Neg face moves MinShift up, on a Pos face MaxShift down), and the velocity of the min / max wall of each
 * axis along that axis (local units/s). All zero without a wave maker.
 */
struct FFluidWallMotion
{
	FVector3f MinShift = FVector3f::ZeroVector;
	FVector3f MaxShift = FVector3f::ZeroVector;
	FVector3f MinVelocity = FVector3f::ZeroVector;
	FVector3f MaxVelocity = FVector3f::ZeroVector;
};

/**
 * Paddle position (distance into the box) at Time seconds after the wave maker started. Regular: Stroke * (1 - cos(wt)) / 2,
 * so it starts at the face at rest. Irregular: a weighted mix of three such motions (periods x1, x0.707, x1.382, weights
 * summing to 1), never outside [0, Stroke]. Times the start-up ramp (smoothstep over StartUpTime).
 */
inline float FluidWaveMakerOffset(const FFluidWaveMakerGPU& W, double Time)
{
	if (!W.IsActive() || Time <= 0.0) return 0.f;
	const double I = FMath::Clamp(double(W.Irregularity), 0.0, 1.0);
	const double Ratios[3] = { 1.0, 0.7071, 1.382 };
	const double Weights[3] = { 1.0 - 0.55 * I, 0.3 * I, 0.25 * I };
	double Sum = 0.0;
	for (int32 i = 0; i < 3; i++)
	{
		if (Weights[i] > 0.0)
		{
			Sum += Weights[i] * 0.5 * (1.0 - FMath::Cos(UE_DOUBLE_TWO_PI * Time / (double(W.Period) * Ratios[i])));
		}
	}
	const double X = W.StartUpTime > 0.f ? FMath::Clamp(Time / double(W.StartUpTime), 0.0, 1.0) : 1.0;
	const double Ramp = X * X * (3.0 - 2.0 * X);
	return float(double(W.Stroke) * Ramp * Sum);
}

/**
 * Advances the wave maker by one step (or speed-substep part) of Dt seconds and returns the walls for it: the paddle
 * position at the end of the step and its mean velocity over the step. The paddle never moves faster than 1.5x the fastest
 * the motion needs, so a setting changed while playing (stroke, period, face, on/off) moves it there smoothly instead of
 * jumping into the fluid. Shared by the GPU path (FParticleBuffers, render thread) and the CPU reference solver.
 */
inline FFluidWallMotion FluidAdvanceWaveMaker(const FFluidWaveMakerGPU& W, uint32& LastFace, FFluidWaveMakerState& State, float Dt)
{
	FFluidWallMotion Motion;
	if (!W.IsActive())
	{
		// Off: the paddle snaps back to the face (moving away from the fluid is always safe).
		State = FFluidWaveMakerState();
		LastFace = FluidWaveFaceNone;
		return Motion;
	}
	if (LastFace != W.Face)
	{
		State = FFluidWaveMakerState(); // another face: start there from the face
		LastFace = W.Face;
	}
	if (Dt <= 0.f) return Motion;
	State.Time += Dt;
	const float Target = FluidWaveMakerOffset(W, State.Time);
	const float MaxStep = 1.5f * UE_PI * W.Stroke / (0.7071f * W.Period) * Dt + (W.StartUpTime > 0.f ? 1.5f * W.Stroke / W.StartUpTime * Dt : 0.f);
	const float Offset = FMath::Clamp(Target, State.Offset - MaxStep, State.Offset + MaxStep);
	const float Speed = (Offset - State.Offset) / Dt;
	State.Offset = Offset;
	const int32 Axis = int32(W.Face / 2u);
	if (W.Face % 2u == 0u)
	{
		Motion.MaxShift[Axis] = -Offset;
		Motion.MaxVelocity[Axis] = -Speed;
	}
	else
	{
		Motion.MinShift[Axis] = Offset;
		Motion.MinVelocity[Axis] = Speed;
	}
	return Motion;
}

/** Integer hash (lowbias32). Same as FluidHash in FluidMath.usf and FluidSimulationSystem.cpp. */
inline uint32 FluidHashU32(uint32 X)
{
	X ^= X >> 16; X *= 0x7feb352du;
	X ^= X >> 15; X *= 0x846ca68bu;
	X ^= X >> 16;
	return X;
}

/**
 * GPU particle count of one volume, read back from the GPU a few frames late (B-039: shown with Atlas.Debug and by
 * UFluidBoundingVolumeComponent::GetGPUAliveParticleCount). Shared between the component (game thread) and its
 * FParticleBuffers (render thread); a new one is made for every generation of GPU buffers.
 */
struct FFluidGPUStats
{
	std::atomic<int32> AliveParticles { -1 }; // -1 = not read back yet
	std::atomic<int32> Capacity { 0 };
	std::atomic<float> MaxSpeed { 0.f };       // fastest particle of a recent frame (local units/s), for the speed substeps
	// B-061: mean particle speed of a recent frame (local units/s), the "settled" test of Sleep When Settled. -1 = not read back.
	// Settled fluid keeps a few jittering surface particles (MaxSpeed stays around 3 smoothing radii/s), the mean drops low.
	std::atomic<float> MeanSpeed { -1.f };
	// B-060: GPU memory of the volume's persistent resources (particle buffers, lookup, density / heat / flow maps), bytes.
	// Written by the render thread whenever a resource is (re)created. Excludes per-frame transient buffers.
	std::atomic<int64> GPUMemoryBytes { 0 };
	// B-061: true while the volume sleeps (settled, simulation skipped). Written by the game thread (FFluidExtention).
	std::atomic<bool> bSleeping { false };
};

// ---------
// Speed substeps (B-039 follow-up: fast jets and impacts). Explicit SPH only stays stable while no particle travels more
// than a fraction of the smoothing radius per step (Courant condition); a jet falling into a pool at 150+ units/s moves
// most of a smoothing radius per 1/60 s step, the pressure then over-reacts and the fluid bounces like a trampoline. Both
// solvers split each fixed step into SpeedSubsteps equal parts when the fastest particle (and the fastest emitter) would
// travel more than FluidCourantNumber * SmoothingRadius in one step. Calm fluid keeps 1 (no extra cost).
// ---------
static constexpr uint32 FluidMaxSpeedSubsteps = 4;
static constexpr float FluidCourantNumber = 0.4f;

/** Number of equal parts to split each fixed step into, for particles moving at up to MaxSpeed (local units/s). */
inline uint32 FluidSpeedSubsteps(float MaxSpeed, float SmoothingRadius)
{
	const float Travel = FMath::Max(MaxSpeed, 0.f) * FluidFixedTimeStep / FMath::Max(FluidCourantNumber * SmoothingRadius, 1e-6f);
	return static_cast<uint32>(FMath::Clamp(FMath::CeilToInt32(Travel - 1e-3f), 1, int32(FluidMaxSpeedSubsteps)));
}

/** Safety cap on particle speed (local units/s): what the most speed substeps can still handle, with some margin. */
inline float FluidSpeedLimit(float SmoothingRadius)
{
	return 1.25f * FluidCourantNumber * SmoothingRadius * float(FluidMaxSpeedSubsteps) / FluidFixedTimeStep;
}

/**
 * Pressure stability (B-056). The pressure waves of the fluid travel at c = sqrt(Pressure Amplifier) (local units/s, with
 * pressure = PressureAmplifier * (density - TargetDensity) and acceleration = grad(pressure) / density), whatever the
 * Target Density. An explicit step stays stable while a pressure wave crosses less than a fixed fraction of the smoothing
 * radius per step, so the stiffest usable Pressure Amplifier grows with SmoothingRadius^2 at the fixed 1/60 s step: the
 * default 20000 is fine at radius 4 but exploded at radius 1 (water and honey); 1250 (= 20000 / 4^2) was calm there. Both
 * solvers use min(PressureAmplifier, FluidMaxPressurePerRadiusSq * SmoothingRadius^2): no change at radius 4 and above for
 * the presets, calm at small radii.
 */
static constexpr float FluidMaxPressurePerRadiusSq = 1875.f;

/** Pressure Amplifier both solvers use: the setting, capped at what the fixed step can carry at this smoothing radius. */
inline float FluidStablePressureAmplifier(float PressureAmplifier, float SmoothingRadius)
{
	return FMath::Min(FMath::Max(PressureAmplifier, 0.f), FluidMaxPressurePerRadiusSq * SmoothingRadius * SmoothingRadius);
}

/**
 * Surface tension stability (B-077). The surface tension makes capillary waves at the particle scale: with the pull
 * SurfaceTension acting over a surface layer about a third of a smoothing radius deep, sigma / rho ~ 0.3 * SurfaceTension * h
 * and the shortest wave (wavelength 2h) has omega^2 ~ 9 * SurfaceTension / h^2. The explicit 1/60 s step only carries it
 * while omega * dt stays below about 1, so the stiffest usable value grows with SmoothingRadius^2, like the pressure (B-056).
 * Both solvers use min(SurfaceTension, FluidMaxSurfaceTensionPerRadiusSq * SmoothingRadius^2). Measured headless (h = 3,
 * 4096 particles dropped as a block): clean single body up to 2500 (~280 h^2); from 3000 the surface keeps throwing off
 * small droplets (10-20 particle clusters flying up to 30 units high), so the cap is 275 h^2 (2475 at h = 3).
 */
static constexpr float FluidMaxSurfaceTensionPerRadiusSq = 275.f;

/** Surface Tension both solvers use: the setting, capped at what the fixed step can carry at this smoothing radius. */
inline float FluidStableSurfaceTension(float SurfaceTension, float SmoothingRadius)
{
	return FMath::Min(FMath::Max(SurfaceTension, 0.f), FluidMaxSurfaceTensionPerRadiusSq * SmoothingRadius * SmoothingRadius);
}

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
	// Settings.SurfaceTension (B-077) after FluidStableSurfaceTension: local units/s^2, 0 = off (no extra work).
	float SurfaceTension = 0.f;
	// B-039: size of the particle pool (GPU buffers, hash table). Alive particles live in [0, AliveCount) of it; the
	// alive count itself is GPU-side only. Fixed at allocation (FParticleBuffers forces it to the allocated size).
	uint32 ParticleCapacity = 0;
	// Simulation step for this frame. Not set by MakeGPUSettings: FFluidExtention fills it in
	// (FluidFixedTimeStep when steps are due, 0 when the simulation is paused / not stepping).
	float DeltaTime = 0.f;
	// Number of DeltaTime steps to run this frame (B-030). Filled in by FFluidExtention together with DeltaTime.
	uint32 NumSubsteps = 0;
	// Component's MaxSubsteps (clamped >= 1). FFluidExtention uses it to compute NumSubsteps.
	uint32 MaxSubsteps = 3;
	// Each fixed step is split into this many equal parts for fast particles (FluidSpeedSubsteps). Filled in by FFluidExtention.
	uint32 SpeedSubsteps = 1;

	// --- Rendering ---
	// B-035: Look.Absorption, per world metre at rest density.
	FVector3f ExtinctionCoeff = FVector3f(0.45f, 0.06f, 0.02f);
	float MarchStepSize = 0.25f;
	float LightStepSize = 0.25f;
	float DensityStepSize = 0.25f;
	// B-035: 1 / TargetDensity: density field -> fill fraction (~1 inside the liquid).
	float DensityMultiplier = 5.f;
	float IndexOfRefraction = 1.33f;
	uint32 NumRefractions = 4;
	// Density map texels per axis (cube). Changing it recreates the texture on the render thread.
	uint32 DensityMapResolution = 128;
	// Gaussian blur of the density map (sigma, local units). 0 = off.
	float SurfaceSmoothing = 1.5f;
	// B-036 material look (FFluidLookSettings). ShadingModel: 0 = Transparent, 1 = Scattering, 2 = Emissive, 3 = Metal (B-053)
	// (EFluidShadingModel; FluidMarch.usf SHADING_* constants).
	uint32 ShadingModel = 0;
	float Roughness = 0.07f;
	FVector3f ScatteringColor = FVector3f::ZeroVector;
	FVector3f EmissiveColor = FVector3f(1.f, 0.32f, 0.05f);   // normalised so its largest channel is 1
	float EmissiveIntensity = 0.f;                            // nits of the hottest glow
	float EmissiveExposureIndependence = 0.f;                 // 0 = physical nits, 1 = same on-screen brightness at any exposure
	float CrustAmount = 0.f;
	float CrustScale = 8.f;                                   // local units
	FVector3f CrustColor = FVector3f(0.035f, 0.03f, 0.028f);
	float FlowSpeed = 1.f;
	// B-053 Metal: specular colour (F0) and thin-film oxide strength. Metal also uses the Emissive and Crust values above.
	FVector3f MetalReflectance = FVector3f(0.6f, 0.58f, 0.55f);
	float Iridescence = 0.f;

	// --- B-038 surface waves / B-058 flow ripples (render only, FFluidLookSettings::Waves / FlowRipples) ---
	// Waves: lengths in local units, Direction in radians (from local X towards local Y, around the up axis). FlowRipples 0 = off
	// (no flow map is built). Ignored by the Emissive shading model.
	bool bWaves = false;
	float WaveAmplitude = 0.4f;
	float WaveLength = 24.f;
	float WaveSpeed = 1.f;
	float WaveDirection = 0.f;
	float WaveChoppiness = 0.4f;
	float FlowRipples = 0.f;
	float FlowRippleSize = 3.f;

	// --- Collisions (B-022) ---
	// Colliders overlapping the volume this frame, in local simulation space (gathered on the game thread).
	TArray<FFluidColliderGPU> Colliders;
	// Overlapping components that are not box/sphere/capsule (e.g. static meshes): ignored by the fluid.
	// Only reported on screen with Atlas.Debug 1.
	int32 NumUnsupportedColliders = 0;

	// --- External forces (B-006) ---
	// UExternalForceComponents whose region overlaps the volume this frame, in local simulation space.
	TArray<FFluidForceGPU> Forces;

	// --- Emitters (B-039) ---
	// UFluidEmitterComponents feeding the volume, in local simulation space.
	TArray<FFluidEmitterGPU> Emitters;
	// This frame's new particles per fixed step, planned by FFluidExtention (GPU clock) after MakeGPUSettings.
	FFluidSpawnBatch Spawns;

	// --- Sinks and open faces (B-040) ---
	// EFluidOpenFace bits: faces of the box that remove particles crossing them instead of bouncing them.
	uint32 OpenFaces = 0;
	// UFluidSinkComponents whose region overlaps the volume, in local simulation space. StepBudgets are filled in by
	// FFluidExtention (GPU clock) after MakeGPUSettings.
	TArray<FFluidSinkGPU> Sinks;

	// --- Wave maker (B-057) --- the paddle's clock runs per solver (FParticleBuffers on the render thread).
	FFluidWaveMakerGPU WaveMaker;

	/** True when particles can be removed (open faces or sinks): the counting sort then compacts the pool every step. */
	bool CanKillParticles() const { return OpenFaces != 0 || Sinks.Num() > 0; }
};
