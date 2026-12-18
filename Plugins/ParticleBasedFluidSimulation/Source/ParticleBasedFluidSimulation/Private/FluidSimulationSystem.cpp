#include "FluidSimulationSystem.h"

FFluidSimulationSystem::FFluidSimulationSystem() {
    FFluidSimSettings Defaults;
    ApplySettings(Defaults);
}

// Pressure model (same as FluidMath.usf, based on Sebastian Lague's fluid simulation):
//  - Density uses the spiky (R-r)^2 kernel, near density the sharper spiky (R-r)^3 kernel. Both include the
//    particle itself, so they are never 0.
//  - Pressure = max(Density - TargetDensity, 0) * PressureAmplifier only pushes: it resists compression above the
//    rest density. It is not allowed to go negative: a negative pressure attracts neighbours, and when
//    TargetDensity is higher than the particles can reach (it depends on the spawn spacing), that attraction
//    pulls the particles into tight clumps (tensile instability), even with the near pressure below.
//  - NearPressure = NearDensity * NearPressureMultiplier (also >= 0) is a sharper short-range repulsion that keeps
//    particles from clumping or collapsing into a single point when they are squeezed together.
//  - Acceleration of particle i (Dir = unit vector from i to neighbour j; the kernel derivatives are negative,
//    so a positive pressure pushes i away from j):
//      a_i = sum_j [ Dir * W'(r) * (P_i + P_j) / 2 / rho_j + Dir * Wnear'(r) * (Pn_i + Pn_j) / 2 / rhoNear_j ] / rho_i
//  - Density divisors are floored at FluidMinDensityFraction * TargetDensity.
//  - Coincident particles (r ~ 0) get a deterministic pseudo-random direction that is opposite for i and j,
//    so the pair is pushed apart instead of both moving the same way.

namespace
{
    // Integer hash (lowbias32). Must match FluidHash in FluidMath.usf bit for bit.
    uint32 FluidHash(uint32 X)
    {
        X ^= X >> 16; X *= 0x7feb352du;
        X ^= X >> 15; X *= 0x846ca68bu;
        X ^= X >> 16;
        return X;
    }

    // Fraction of a full neighbourhood (Poly6 kernel, integrated over the half space behind a flat wall) that lies
    // behind a wall at Distance from the particle, for a kernel of radius Radius (B-034 wall friction). 0.5 at the wall,
    // 0 from Radius away.
    // Mirrors WallKernelFraction in FluidMath.usf.
    float WallKernelFraction(float Distance, float Radius)
    {
        const float X = FMath::Clamp(Distance / Radius, 0.f, 1.f);
        const float X2 = X * X;
        // Antiderivative of (1 - x^2)^4, F(1) = 128/315.
        const float F = X * (1.f + X2 * (-4.f / 3.f + X2 * (6.f / 5.f + X2 * (-4.f / 7.f + X2 * (1.f / 9.f)))));
        return FMath::Max(0.5f - (315.f / 256.f) * F, 0.f);
    }

    // How much a wall or collider surface with outward unit Normal grips (wall friction, B-034): only surfaces that carry
    // the liquid's weight. 1 for a floor, cos(tilt) for a tilted floor, 0 for vertical walls and ceilings, so a sticky
    // liquid sticks and piles up on the ground but never climbs, coats or hangs on walls. Without gravity every surface
    // grips. Mirrors WallGrip in FluidMath.usf.
    float WallGrip(const FVector& Normal, const FVector& Gravity)
    {
        const double GravityLength = Gravity.Size();
        return GravityLength > 1e-3 ? FMath::Clamp(float(FVector::DotProduct(Normal, -Gravity / GravityLength)), 0.f, 1.f) : 1.f;
    }

    // Box wall boundary (B-045), mirrors FBoxWallBoundary / BoxWallBoundary / BoxWallPressureForce in FluidMath.usf (see the
    // comment there): every closed wall of the box is a mirror; the liquid behind it continues the liquid in front of it,
    // integrated analytically over the kernels.
    // Largest factor between the pressure gradient force of the mirrored and of the real neighbours (WALL_GRADIENT_RATIO_MAX).
    constexpr float FluidWallGradientRatioMax = 3.f;
    // Strength of the pressure gradient part of the mirrored liquid for the density pressure (WALL_GRADIENT_SUPPORT).
    constexpr float FluidWallGradientSupport = 1.3f;

    struct FBoxWallBoundary
    {
        float InsideDensity = 1.f;                         // fraction of the density kernel inside the box
        float InsideNear = 1.f;                            // same for the near-density kernel
        FVector3f PushDensity = FVector3f::ZeroVector;     // gradient of InsideDensity (points away from the walls)
        FVector3f PushNear = FVector3f::ZeroVector;
        FVector3f MomentDensity = FVector3f::ZeroVector;   // per axis: sum over that axis' walls of Distance * slope / keep
        FVector3f MomentNear = FVector3f::ZeroVector;
    };

    // ColliderWalls (B-057 flow behaviour): the colliders within the smoothing radius as flat walls, xyz = outward unit normal,
    // w = distance (FFluidSimulationSystem::GatherColliderWalls). Same as the collider loop in BoxWallBoundary in FluidMath.usf.
    FBoxWallBoundary BoxWallBoundary(const FVector& Position, const FVector& MinBounds, const FVector& MaxBounds, uint32 OpenFaces, float SmoothingRadius,
        TConstArrayView<FVector4f> ColliderWalls = TConstArrayView<FVector4f>())
    {
        static constexpr uint32 PosFace[3] = { FluidOpenFace_PosX, FluidOpenFace_PosY, FluidOpenFace_PosZ };
        static constexpr uint32 NegFace[3] = { FluidOpenFace_NegX, FluidOpenFace_NegY, FluidOpenFace_NegZ };
        FBoxWallBoundary W;
        // One wall at Distance (Sign = +1: the wall is at the min side, its normal points along +Axis into the box). Kernel
        // fraction behind a flat wall (x = Distance / h, s = 1 - x): density 1.25 s^4 - 0.75 s^5, near 1.5 s^5 - s^6; slopes =
        // minus d/dDistance. Same order of operations as AddBoxWall in FluidMath.usf.
        auto AddBoxWall = [&](float Distance, int32 Axis, float Sign) {
            const float D = FMath::Max(Distance, 0.f);
            const float S = FMath::Clamp(1.f - D / SmoothingRadius, 0.f, 1.f);
            const float S2 = S * S;
            const float S4 = S2 * S2;
            const float KeepDensity = 1.f - S4 * (1.25f - 0.75f * S); // >= 0.5
            const float KeepNear = 1.f - S4 * S * (1.5f - S);
            const float SlopeDensity = S2 * S * (5.f - 3.75f * S) / SmoothingRadius;
            const float SlopeNear = S4 * (7.5f - 6.f * S) / SmoothingRadius;
            W.InsideDensity *= KeepDensity;
            W.InsideNear *= KeepNear;
            W.PushDensity[Axis] += Sign * (SlopeDensity / KeepDensity);
            W.PushNear[Axis] += Sign * (SlopeNear / KeepNear);
            W.MomentDensity[Axis] += D * SlopeDensity / KeepDensity;
            W.MomentNear[Axis] += D * SlopeNear / KeepNear;
        };
        const FVector3f P(Position);
        const FVector3f Min(MinBounds), Max(MaxBounds);
        for (int32 Axis = 0; Axis < 3; Axis++) {
            if (!(OpenFaces & NegFace[Axis])) AddBoxWall(P[Axis] - Min[Axis], Axis, 1.f);
            if (!(OpenFaces & PosFace[Axis])) AddBoxWall(Max[Axis] - P[Axis], Axis, -1.f);
        }
        // Collider walls along any normal (AddBoxWall in FluidMath.usf with an arbitrary normal; moment only on axis-aligned faces).
        for (const FVector4f& Wall : ColliderWalls) {
            const FVector3f Normal(Wall.X, Wall.Y, Wall.Z);
            const float D = FMath::Max(Wall.W, 0.f);
            const float S = FMath::Clamp(1.f - D / SmoothingRadius, 0.f, 1.f);
            const float S2 = S * S;
            const float S4 = S2 * S2;
            const float KeepDensity = 1.f - S4 * (1.25f - 0.75f * S);
            const float KeepNear = 1.f - S4 * S * (1.5f - S);
            const float SlopeDensity = S2 * S * (5.f - 3.75f * S) / SmoothingRadius;
            const float SlopeNear = S4 * (7.5f - 6.f * S) / SmoothingRadius;
            W.InsideDensity *= KeepDensity;
            W.InsideNear *= KeepNear;
            W.PushDensity += Normal * (SlopeDensity / KeepDensity);
            W.PushNear += Normal * (SlopeNear / KeepNear);
            // Moment (the pressure gradient part) only for faces along the box axes, see AddBoxWall in FluidMath.usf.
            const float Aligned = FMath::Clamp((Normal.GetAbs().GetMax() - 0.95f) / 0.05f, 0.f, 1.f);
            W.MomentDensity += Normal * Normal * (Aligned * D * SlopeDensity / KeepDensity);
            W.MomentNear += Normal * Normal * (Aligned * D * SlopeNear / KeepNear);
        }
        W.PushDensity *= W.InsideDensity;
        W.PushNear *= W.InsideNear;
        return W;
    }

    // Force (before the division by the particle's density) of the mirrored liquid behind the walls on a particle with (near)
    // pressure Pressure; GradientSum = sum_j Dir * W'(r) * (P_j - P_i) / rho_j. Mirrors BoxWallPressureForce in FluidMath.usf.
    FVector3f BoxWallPressureForce(float Pressure, const FVector3f& GradientSum, float Inside, const FVector3f& Push, const FVector3f& Moment, float GradientScale)
    {
        FVector3f Result = Push * Pressure;
        for (int32 Axis = 0; Axis < 3; Axis++) {
            const float QBehind = (1.f - Inside) + Inside * Moment[Axis];
            const float QInside = Inside * FMath::Max(1.f - Moment[Axis], 0.25f);
            Result[Axis] += 0.5f * GradientScale * FMath::Min(QBehind / QInside, FluidWallGradientRatioMax) * GradientSum[Axis];
        }
        return Result;
    }

    // Surface tension (B-077), mirrors the "Surface tension" section of FluidMath.usf (pairwise cohesion that only attracts
    // beyond the rest spacing, K_ij weighting, no adhesion to walls and colliders; see the comment there).
    // COHESION_K_MAX: cap of K_ij = 2 rho0 / (rho_i + rho_j).
    constexpr float FluidCohesionKMax = 2.f;

    // x0 = rest spacing / h, where the cohesion starts (CohesionStart in FluidMath.usf).
    float FluidCohesionStart(float TargetDensity, float SmoothingRadius)
    {
        return FMath::Clamp(FMath::Pow(FMath::Max(TargetDensity, FluidMinDensityAbsolute), -1.f / 3.f) / SmoothingRadius, 0.2f, 0.8f);
    }

    // Cohesion kernel shape, X = r / h (CohesionShape in FluidMath.usf).
    float FluidCohesionShape(float X, float X0)
    {
        const float S = 1.f - X;
        return X > X0 && X < 1.f ? (X - X0) * S * S : 0.f;
    }

    // G0 = integral from X0 to 1 of f(r) r^2 dr (CohesionFlatPull in FluidMath.usf).
    float FluidCohesionFlatPull(float X0)
    {
        const float F1 = -X0 / 3.f + (1.f + 2.f * X0) / 4.f - (2.f + X0) / 5.f + 1.f / 6.f;
        const float F0 = X0 * X0 * X0 * (-X0 / 3.f + X0 * ((1.f + 2.f * X0) / 4.f + X0 * (-(2.f + X0) / 5.f + X0 / 6.f)));
        return FMath::Max(F1 - F0, 1e-8f);
    }

    // Unit direction from particle A to particle B when they sit on top of each other.
    // Same pair -> same axis; swapping A and B flips the sign. Mirrors CoincidentDirection in FluidMath.usf.
    FVector CoincidentDirection(uint32 A, uint32 B)
    {
        const uint32 Lo = FMath::Min(A, B), Hi = FMath::Max(A, B);
        const uint32 Seed = FluidHash(Lo ^ FluidHash(Hi));
        FVector3f Dir(
            float(FluidHash(Seed)      & 0xFFFFu) / 32767.5f - 1.f,
            float(FluidHash(Seed + 1u) & 0xFFFFu) / 32767.5f - 1.f,
            float(FluidHash(Seed + 2u) & 0xFFFFu) / 32767.5f - 1.f);
        const float Len = Dir.Size();
        Dir = Len > 1e-3f ? Dir / Len : FVector3f(0.f, 0.f, 1.f);
        return FVector(A < B ? Dir : -Dir);
    }
}

void FFluidSimulationSystem::InitializeParticles(TArray<FParticle>& InParticles, FVector& MinB, FVector& MaxB, int32 InCapacity) {
    Particles = InParticles;
    // B-039: particle pool. The hash table has one key per pool slot (like the GPU, FParticleBuffers), so with the
    // default pool (= the spawned particles) the keys are the same as before.
    Capacity = FMath::Max(InCapacity, Particles.Num());
    TableSize = static_cast<uint32>(FMath::Max(Capacity, 1));

    MinBounds = BaseMinBounds = MinB;
    MaxBounds = BaseMaxBounds = MaxB;
    WallMinVelocity = WallMaxVelocity = FVector::ZeroVector;

    UpdateSpatialLookup(SmoothingRadius);
}

void FFluidSimulationSystem::SetVolumeBounds(FVector& MinB, FVector& MaxB) {
    MinBounds = BaseMinBounds = MinB;
    MaxBounds = BaseMaxBounds = MaxB;
    WallMinVelocity = WallMaxVelocity = FVector::ZeroVector;
}

void FFluidSimulationSystem::SetWallMotion(const FFluidWallMotion& Motion) {
    // B-057: mirrors WallMin / WallMax / WallMinVelocity / WallMaxVelocity in FluidMath.usf. Every wall rule (clamp, B-045
    // mirror, wall friction ghosts, viscosity wall limit) reads MinBounds / MaxBounds; the paddle face is never open, so the
    // open-face kill test (which also reads them) is not affected.
    MinBounds = BaseMinBounds + FVector(Motion.MinShift);
    MaxBounds = BaseMaxBounds + FVector(Motion.MaxShift);
    WallMinVelocity = FVector(Motion.MinVelocity);
    WallMaxVelocity = FVector(Motion.MaxVelocity);
}

void FFluidSimulationSystem::StepSimulation(float DeltaTime, const FVector& LocalGravity, uint32 Step, bool bFirstPart) {
    if (Particles.IsEmpty()) return;
    const float LookAheadTimeStep = FluidLookAheadTime; // the yield (ApplyViscosity) relies on it

    // Gravity (already in local space) + external forces (B-006, same as the ExternalForces kernel in FluidMath.usf).
    for (int i = 0; i < Particles.Num(); i++) {
        const FVector Acceleration = LocalGravity + ExternalForceAcceleration(Particles[i].Position, Particles[i].Velocity, DeltaTime);
        Particles[i].Velocity += Acceleration * DeltaTime;
        Particles[i].PredictedPosition = Particles[i].Position + Particles[i].Velocity * LookAheadTimeStep;
    }
    // B-040: same point as the GPU's dead key (CountCells runs after ExternalForces, on the positions of the last step).
    RemoveDeadParticles(Step, bFirstPart);
    if (Particles.IsEmpty()) return;
    UpdateSpatialLookup(SmoothingRadius);

    for (int i = 0; i < Particles.Num(); i++) {
        CalculateDensity(Particles[i].PredictedPosition, i);
    }

    for (int i = 0; i < Particles.Num(); i++) {
        // CalculatePressureForce already returns the acceleration (divided by this particle's density).
        Particles[i].Velocity += CalculatePressureForce(Particles[i].PredictedPosition, i) * DeltaTime;
    }

    ApplyViscosity(DeltaTime, LocalGravity);

    // Safety cap on the speed (speed substeps, same as UpdatePositions in FluidMath.usf).
    const float SpeedLimit = FluidSpeedLimit(SmoothingRadius);
    for (int i = 0; i < Particles.Num(); i++) {
        const double SpeedSq = Particles[i].Velocity.SizeSquared();
        if (!(SpeedSq < 1.0e30)) {
            Particles[i].Velocity = FVector::ZeroVector; // overflowed (inf / NaN) in an unstable setup (same as the GPU)
        }
        else if (SpeedSq > double(SpeedLimit) * SpeedLimit) {
            Particles[i].Velocity *= SpeedLimit / FMath::Sqrt(SpeedSq);
        }
        Particles[i].Position += Particles[i].Velocity * DeltaTime;
        ResolveCollisions(Particles[i], i);
    }
}

void FFluidSimulationSystem::ApplySettings(FFluidSimSettings& settings) {
    Gravity = settings.Gravity;
    // B-056: capped at what the fixed step can carry at this smoothing radius (same as MakeGPUSettings for the GPU).
    PressureAmplifier = FluidStablePressureAmplifier(settings.PressureAmplifier, FMath::Max(settings.SmoothingRadius, UE_KINDA_SMALL_NUMBER));
    TargetDensity = settings.TargetDensity;
    NearPressureMultiplier = settings.NearPressureMultiplier;
    CollisionDampening = settings.CollisionDampening;
    SmoothingRadius = settings.SmoothingRadius;
    ViscosityStrength = settings.ViscosityStrength;
    WallFriction = settings.WallFriction;
    YieldStrength = settings.YieldStrength;
    PenetrationStrength = settings.PenetrationStrength;
    // B-077: capped at what the fixed step can carry at this smoothing radius (same as MakeGPUSettings for the GPU).
    SurfaceTension = FluidStableSurfaceTension(settings.SurfaceTension, FMath::Max(settings.SmoothingRadius, UE_KINDA_SMALL_NUMBER));
}

void FFluidSimulationSystem::EmitParticles(const FFluidSpawnBatch& Spawns, uint32 Step) {
    // B-039: mirrors EmitParticles in FluidMath.usf. This step's new particles (planned by FluidScheduleEmitters, already
    // inside the box) are appended at the end of the pool; whatever does not fit is dropped (the pool is full).
    if (Step >= FluidMaxSubstepsLimit) return;
    for (uint32 i = Spawns.StepStart[Step]; i < Spawns.StepStart[Step + 1]; i++) {
        if (Particles.Num() >= Capacity) return;
        const FFluidSpawnParticle& Spawn = Spawns.Particles[i];
        FParticle& Particle = Particles.AddDefaulted_GetRef();
        Particle.Position = FVector(Spawn.Position);
        Particle.PredictedPosition = Particle.Position;
        Particle.Velocity = FVector(Spawn.Velocity);
    }
}

void FFluidSimulationSystem::SetFrameInputs(const TArray<FFluidCollider>& InColliders, const TArray<FFluidForceGPU>& InForces, const TArray<FFluidSinkGPU>& InSinks) {
    FrameColliders = InColliders;
    FrameForces = InForces;
    FrameSinks = InSinks;
}

float FFluidSimulationSystem::ComputeMaxSpeed() const {
    double MaxSq = 0.0;
    for (const FParticle& Particle : Particles) {
        MaxSq = FMath::Max(MaxSq, Particle.Velocity.SizeSquared());
    }
    return float(FMath::Sqrt(MaxSq));
}

void FFluidSimulationSystem::RemoveDeadParticles(uint32 Step, bool bApplySinks) {
    // B-040: mirrors IsKilled in FluidMath.usf: beyond an open face, or inside the first sink that still has budget in this
    // step (a rate-limited sink removes at most StepBudgets[Step]). The GPU picks which particles a limited sink takes in
    // atomic order, the CPU in index order; the counts agree.
    const int32 NumSinks = bApplySinks ? FrameSinks.Num() : 0;
    if (OpenFaces == 0 && NumSinks == 0) return;
    TArray<uint32, TInlineAllocator<FluidMaxSinksPerVolume>> Removed;
    Removed.SetNumZeroed(FrameSinks.Num());
    const FVector3f Min(MinBounds), Max(MaxBounds);
    const uint32 BudgetStep = FMath::Min(Step, FluidMaxSubstepsLimit - 1);
    for (int32 i = 0; i < Particles.Num();) {
        const FVector3f P(Particles[i].Position);
        bool bKilled = FluidOutsideOpenFace(OpenFaces, P, Min, Max);
        for (int32 s = 0; !bKilled && s < NumSinks; s++) {
            if (!FluidSinkContains(FrameSinks[s], P)) continue;
            const uint32 Budget = FrameSinks[s].StepBudgets[BudgetStep];
            if (Removed[s] < Budget) {
                Removed[s]++;
                bKilled = true;
            }
        }
        if (bKilled) {
            Particles.RemoveAtSwap(i, EAllowShrinking::No);
        }
        else {
            i++;
        }
    }
}

void FFluidSimulationSystem::ResolveCollisions(FParticle& particle, const int Index) {
    // Same as ResolveCollisions in FluidMath.usf: clamp into the box and only bounce velocity that points out
    // of the box, so a particle resting on a wall is not flipped back into it every step.
    // Particles are clamped a tiny, per-particle distance inside the wall: two particles pushed into the same
    // corner would otherwise land on exactly the same point every step and never separate.
    const float Inset = SmoothingRadius * FluidWallInset * (1.f + float(FluidHash(uint32(Index)) & 1023u) / 1023.f);
    // B-040: an open face does not bounce (the particle is removed at the start of the next step, RemoveDeadParticles).
    static constexpr uint32 PosFace[3] = { FluidOpenFace_PosX, FluidOpenFace_PosY, FluidOpenFace_PosZ };
    static constexpr uint32 NegFace[3] = { FluidOpenFace_NegX, FluidOpenFace_NegY, FluidOpenFace_NegZ };
    for (int Axis = 0; Axis < 3; Axis++) {
        if (particle.Position[Axis] < MinBounds[Axis]) {
            if (OpenFaces & NegFace[Axis]) continue;
            particle.Position[Axis] = MinBounds[Axis] + Inset;
            // B-057: bounce relative to the wall (a wave maker paddle moves; resting walls: the old rule).
            particle.Velocity[Axis] = WallMinVelocity[Axis] + FMath::Abs(particle.Velocity[Axis] - WallMinVelocity[Axis]) * CollisionDampening;
        }
        else if (particle.Position[Axis] > MaxBounds[Axis]) {
            if (OpenFaces & PosFace[Axis]) continue;
            particle.Position[Axis] = MaxBounds[Axis] - Inset;
            particle.Velocity[Axis] = WallMaxVelocity[Axis] - FMath::Abs(particle.Velocity[Axis] - WallMaxVelocity[Axis]) * CollisionDampening;
        }
    }
}

void FFluidSimulationSystem::UpdateSpatialLookup(const float& Radius) {
    // B-039: the particle count changes (emitters), the table size (pool) does not.
    SpatialLookup.SetNum(Particles.Num());
    NearDensities.SetNumZeroed(Particles.Num());
    StartIndices.Init(MAX_uint32, TableSize);
    for (int i = 0; i < Particles.Num(); i++) {
        FIntVector CellCoords = PositionToCellCoords(Particles[i].PredictedPosition, Radius);
        uint32 CellKey = GetKeyFromHash(HashCell(CellCoords));
        SpatialLookup[i] = {CellKey, i};
    }
    SpatialLookup.Sort();

    for (int i = 0; i < Particles.Num(); i++) {
        uint32 Key = SpatialLookup[i].Key;
        uint32 KeyPrevious = i == 0 ? -1 : SpatialLookup[i-1].Key;
        if (Key != KeyPrevious) {
            StartIndices[Key] = i;
        }
    }
}

float FFluidSimulationSystem::ConvertDensityToPressure(const float& Density) const {
    // Never negative: below the target density particles do not pull each other in (see the comment at the top).
    return FMath::Max(Density - TargetDensity, 0.f) * PressureAmplifier;
}

float FFluidSimulationSystem::ConvertNearDensityToNearPressure(const float& NearDensity) const {
    return NearDensity * NearPressureMultiplier;
}

// Spiky (R-r)^2, normalised over a 3D sphere: integral of 4*pi*r^2*(R-r)^2 dr = 2*pi*R^5/15.
float FFluidSimulationSystem::SmoothingKernel(const float& Distance, const float& Radius) {
    if (Distance >= Radius) return 0.f;
    const float Volume = 15.f / (2.f * PI * FMath::Pow(Radius, 5.f));
    const float Value = Radius - Distance;
    return Value * Value * Volume;
}

// d/dr of SmoothingKernel (negative inside the radius).
float FFluidSimulationSystem::SmoothingKernelDerivative(const float& Distance, const float& Radius) {
    if (Distance >= Radius) return 0.f;
    const float Volume = 15.f / (PI * FMath::Pow(Radius, 5.f));
    return -(Radius - Distance) * Volume;
}

// Spiky (R-r)^3, normalised over a 3D sphere: integral of 4*pi*r^2*(R-r)^3 dr = pi*R^6/15.
float FFluidSimulationSystem::NearDensityKernel(const float& Distance, const float& Radius) {
    if (Distance >= Radius) return 0.f;
    const float Volume = 15.f / (PI * FMath::Pow(Radius, 6.f));
    const float Value = Radius - Distance;
    return Value * Value * Value * Volume;
}

// d/dr of NearDensityKernel (negative inside the radius).
float FFluidSimulationSystem::NearDensityKernelDerivative(const float& Distance, const float& Radius) {
    if (Distance >= Radius) return 0.f;
    const float Volume = 45.f / (PI * FMath::Pow(Radius, 6.f));
    const float Value = Radius - Distance;
    return -Value * Value * Volume;
}

// Poly6, normalised over a 3D sphere.
float FFluidSimulationSystem::SmoothingKernelViscosity(const float& Distance, const float& Radius) {
    if (Distance >= Radius) return 0.f;
    const float Volume = 315.f / (64.f * PI * FMath::Pow(Radius, 9.f));
    const float Value = Radius * Radius - Distance * Distance;
    return Value * Value * Value * Volume;
}

void FFluidSimulationSystem::CalculateDensity(const FVector& Position, const int Index) {
    float Density = 0.0f;
    float NearDensity = 0.0f;

    // Includes the particle itself (distance 0), so both densities are > 0.
    FIntVector CentreCoords = PositionToCellCoords(Position, SmoothingRadius);
    for (const auto& cellOffset : Offsets3D) {
        uint32 Key = GetKeyFromHash(HashCell(CentreCoords + cellOffset));
        uint32 StartIndex = StartIndices[Key];
        for (uint32 i = StartIndex; i < uint32(SpatialLookup.Num()); i++) {
            if (SpatialLookup[i].Key != Key) break;
            int ParticleIndex = SpatialLookup[i].ParticleIndex;
            FVector Offset = Particles[ParticleIndex].PredictedPosition - Position;
            float SqrDistance = FVector::DotProduct(Offset, Offset);
            if (SqrDistance <= (SmoothingRadius * SmoothingRadius)) {
                float Distance = FMath::Sqrt(SqrDistance);
                Density += SmoothingKernel(Distance, SmoothingRadius) * Particles[ParticleIndex].Mass;
                NearDensity += NearDensityKernel(Distance, SmoothingRadius) * Particles[ParticleIndex].Mass;
            }
        }
    }
    // B-045: mirrored liquid behind the closed walls (BoxWallBoundary), and behind the colliders (B-057).
    TArray<FVector4f, TInlineAllocator<8>> ColliderWalls;
    GatherColliderWalls(Position, ColliderWalls);
    const FBoxWallBoundary Wall = BoxWallBoundary(Position, MinBounds, MaxBounds, OpenFaces, SmoothingRadius, ColliderWalls);
    Particles[Index].Density = Density / Wall.InsideDensity;
    NearDensities[Index] = NearDensity / Wall.InsideNear;
}

FVector FFluidSimulationSystem::CalculatePressureForce(const FVector& Position, const int Index) {
    const float MinDensity = FMath::Max(TargetDensity * FluidMinDensityFraction, FluidMinDensityAbsolute);
    const float Density = Particles[Index].Density;
    const float Pressure = ConvertDensityToPressure(Density);
    const float NearPressure = ConvertNearDensityToNearPressure(NearDensities[Index]);

    FVector PressureForce = FVector::ZeroVector;
    // Impact damping (B-039 follow-up): Monaghan's artificial viscosity, only between neighbours that close in on each
    // other. It takes the energy out of fast impacts (a falling jet hitting the pool or the floor), which the stiff,
    // explicit pressure would otherwise give back as a bounce, and does nothing to fluid at rest or moving apart.
    // a_i += sum_j (alpha * c * h * mu_ij / rho_mean) * |W'(r)| * (-Dir), mu_ij = h * (v_j - v_i).Dir * r / (r^2 + 0.01 h^2) < 0,
    // c = sqrt(PressureAmplifier) (speed of sound of the pressure model). The velocities are the ones before the pressure
    // step, taken from the look-ahead (Predicted = Position + Velocity * FluidLookAheadTime), so the result does not depend
    // on the order the particles are updated in (same on the GPU).
    const FVector Velocity = (Position - Particles[Index].Position) / FluidLookAheadTime;
    const float ImpactScale = FluidImpactDamping * FMath::Sqrt(FMath::Max(PressureAmplifier, 0.f)) * SmoothingRadius;
    FVector ImpactAcceleration = FVector::ZeroVector;
    // B-045: pressure gradient sums for the mirrored liquid behind the walls (BoxWallPressureForce).
    FVector3f PressureGradientSum = FVector3f::ZeroVector;
    FVector3f NearPressureGradientSum = FVector3f::ZeroVector;
    // B-077 surface tension: sum of K_ij f(r / h) Dir over the neighbours (FluidMath.usf "Surface tension").
    const bool bSurfaceTension = SurfaceTension > 0.f;
    const float CohesionStart = FluidCohesionStart(TargetDensity, SmoothingRadius);
    FVector3f CohesionSum = FVector3f::ZeroVector;
    FIntVector CentreCoords = PositionToCellCoords(Position, SmoothingRadius);
    for (const auto& cellOffset : Offsets3D) {
        uint32 Key = GetKeyFromHash(HashCell(CentreCoords + cellOffset));
        uint32 StartIndex = StartIndices[Key];
        for (uint32 i = StartIndex; i < uint32(SpatialLookup.Num()); i++) {
            if (SpatialLookup[i].Key != Key) break;
            int ParticleIndex = SpatialLookup[i].ParticleIndex;
            if (ParticleIndex == Index) continue;
            FVector Offset = Particles[ParticleIndex].PredictedPosition - Position;
            float SqrDistance = FVector::DotProduct(Offset, Offset);
            if (SqrDistance <= (SmoothingRadius * SmoothingRadius)) {
                float Distance = FMath::Sqrt(SqrDistance);
                // Unit vector towards the neighbour; the kernel slopes are negative, so positive pressure pushes away.
                FVector Direction = Distance > FluidCoincidentDistance * SmoothingRadius
                    ? Offset / Distance
                    : CoincidentDirection(uint32(Index), uint32(ParticleIndex));
                float NeighbourDensity = Particles[ParticleIndex].Density;
                float NeighbourNearDensity = NearDensities[ParticleIndex];
                float SharedPressure = (Pressure + ConvertDensityToPressure(NeighbourDensity)) * 0.5f;
                float SharedNearPressure = (NearPressure + ConvertNearDensityToNearPressure(NeighbourNearDensity)) * 0.5f;
                float Mass = Particles[ParticleIndex].Mass;
                PressureForce += Direction * (SmoothingKernelDerivative(Distance, SmoothingRadius) * SharedPressure * Mass / FMath::Max(NeighbourDensity, MinDensity));
                PressureForce += Direction * (NearDensityKernelDerivative(Distance, SmoothingRadius) * SharedNearPressure * Mass / FMath::Max(NeighbourNearDensity, FluidMinDensityAbsolute));
                PressureGradientSum += FVector3f(Direction) * (SmoothingKernelDerivative(Distance, SmoothingRadius) * (ConvertDensityToPressure(NeighbourDensity) - Pressure) * Mass / FMath::Max(NeighbourDensity, MinDensity));
                NearPressureGradientSum += FVector3f(Direction) * (NearDensityKernelDerivative(Distance, SmoothingRadius) * (ConvertNearDensityToNearPressure(NeighbourNearDensity) - NearPressure) * Mass / FMath::Max(NeighbourNearDensity, FluidMinDensityAbsolute));
                const FVector NeighbourVelocity = (Particles[ParticleIndex].PredictedPosition - Particles[ParticleIndex].Position) / FluidLookAheadTime;
                const float Approach = float(FVector::DotProduct(NeighbourVelocity - Velocity, Direction));
                if (Approach < 0.f) {
                    const float Mu = SmoothingRadius * Approach * Distance / (SqrDistance + 0.01f * SmoothingRadius * SmoothingRadius);
                    const float MeanDensity = FMath::Max(0.5f * (Density + NeighbourDensity), MinDensity);
                    ImpactAcceleration -= Direction * (ImpactScale * Mu / MeanDensity * SmoothingKernelDerivative(Distance, SmoothingRadius) * Mass);
                }
                if (bSurfaceTension) {
                    const float K = FMath::Min(2.f * TargetDensity / FMath::Max(Density + NeighbourDensity, FluidMinDensityAbsolute), FluidCohesionKMax) * Mass;
                    CohesionSum += FVector3f(Direction) * (K * FluidCohesionShape(Distance / SmoothingRadius, CohesionStart));
                }
            }
        }
    }

    // B-045: the mirrored liquid behind the closed walls (and, B-057, the colliders) pushes back (BoxWallPressureForce).
    TArray<FVector4f, TInlineAllocator<8>> ColliderWalls;
    GatherColliderWalls(Position, ColliderWalls);
    const FBoxWallBoundary Wall = BoxWallBoundary(Position, MinBounds, MaxBounds, OpenFaces, SmoothingRadius, ColliderWalls);
    PressureForce += FVector(BoxWallPressureForce(Pressure, PressureGradientSum, Wall.InsideDensity, Wall.PushDensity, Wall.MomentDensity, FluidWallGradientSupport));
    PressureForce += FVector(BoxWallPressureForce(NearPressure, NearPressureGradientSum, Wall.InsideNear, Wall.PushNear, Wall.MomentNear, 1.f));

    // Acceleration (force per unit density) + impact damping.
    FVector Acceleration = PressureForce / FMath::Max(Density, MinDensity) + ImpactAcceleration;
    if (bSurfaceTension) {
        const float H3 = SmoothingRadius * SmoothingRadius * SmoothingRadius;
        Acceleration += FVector(CohesionSum) * (SurfaceTension / (PI * H3 * FMath::Max(TargetDensity, FluidMinDensityAbsolute) * FluidCohesionFlatPull(CohesionStart)));
    }
    return Acceleration;
}

// Viscosity, wall friction and yield (B-034), mirrors ViscosityIteration in FluidMath.usf. With W = sum of the Poly6
// weights of the neighbours, S = sum_j W_ij * v_j, Mu = ViscosityStrength * dt and the ghost walls (weight Wg, weighted
// velocity G = the normal part of the particle's own velocity, see AddBoundaryGhosts):
//  - explicit (FluidViscosityIterations == 0, e.g. water): v' = (v + Mu (S - W v + G)) / (1 + Mu Wg). Without ghosts this
//    is exactly the pre-M5 viscosity v += dt * ViscosityStrength * sum_j W_ij * (v_j - v_i).
//  - implicit: backward Euler v' = v + Mu sum_j W_ij (v'_j - v'_i) - (ghost drag), solved with Jacobi iterations
//    v'_(k+1) = (v + Mu (S(v'_k) + G(v'_k))) / (1 + Mu (W + Wg)). Each iteration is a weighted average with positive weights
//    of the velocity before the viscosity, the neighbours' velocities and the ghosts, so it cannot overshoot or blow up
//    however high the viscosity is. It works on wall-admissible velocities (WallAdmissibleVelocity, box walls and
//    colliders): the part of a velocity that goes into a wall or collider further than the particle can travel this step
//    is cancelled there in the collision step anyway, and spreading it to the neighbours made thick liquids climb up the
//    walls and corners and squashed them flat on colliders. A prepare step limits the velocities and keeps the cut-off part
//    (Excess); every iteration but the last limits its result again; the last adds Excess back, so the collision bounces
//    exactly as before.
//  - yield (last implicit iteration, YieldStrength > 0): the speed is reduced by up to YieldStrength * dt * Support and
//    set to 0 below that: the soft threshold that is the implicit step of a yield stress (Bingham), so resting liquid stays
//    at rest until pushed harder than YieldStrength, and moving liquid stops in finite time instead of creeping forever.
//    Support (0..1) = (|pressure acceleration this step| + |push from a wall|) / |gravity|: how firmly the particle is held
//    up, so free-falling liquid is hardly slowed. Only applied once per step (in every iteration it would add up).
// All particles read the velocities of the previous iteration (Jacobi, like the GPU).
void FFluidSimulationSystem::ApplyViscosity(float DeltaTime, const FVector& LocalGravity) {
    if (ViscosityStrength <= 0.f && YieldStrength <= 0.f) return;
    const int32 Num = Particles.Num();
    const uint32 Iterations = FluidViscosityIterations(ViscosityStrength, TargetDensity, DeltaTime, YieldStrength);
    const bool bImplicit = Iterations > 0;
    const float Mu = ViscosityStrength * DeltaTime;
    const float GravityLength = FMath::Max(float(LocalGravity.Size()), 1.f);

    ViscosityStart.SetNumUninitialized(Num);
    ViscosityIn.SetNumUninitialized(Num);
    ViscosityOut.SetNumUninitialized(Num);
    ViscosityExcess.SetNumUninitialized(Num);
    for (int32 i = 0; i < Num; i++) {
        // Implicit: the prepare pass of the GPU (ViscosityPrepare).
        const FVector Raw = Particles[i].Velocity;
        const FVector Admissible = bImplicit ? WallAdmissibleVelocity(Particles[i].PredictedPosition, Raw, DeltaTime) : Raw;
        ViscosityStart[i] = Admissible;
        ViscosityIn[i] = Admissible;
        ViscosityExcess[i] = Raw - Admissible;
    }

    const float SqrRadius = SmoothingRadius * SmoothingRadius;
    const uint32 NumPasses = FMath::Max(Iterations, 1u);
    for (uint32 Pass = 0; Pass < NumPasses; Pass++) {
        const bool bLastPass = Pass + 1 == NumPasses;
        const bool bApplyYield = bImplicit && YieldStrength > 0.f && bLastPass;
        for (int32 Index = 0; Index < Num; Index++) {
            const FVector Position = Particles[Index].PredictedPosition;
            FVector WeightedVelocity = FVector::ZeroVector;
            float WeightSum = 0.f;
            FIntVector CentreCoords = PositionToCellCoords(Position, SmoothingRadius);
            for (const auto& cellOffset : Offsets3D) {
                uint32 Key = GetKeyFromHash(HashCell(CentreCoords + cellOffset));
                uint32 StartIndex = StartIndices[Key];
                for (uint32 i = StartIndex; i < uint32(SpatialLookup.Num()); i++) {
                    if (SpatialLookup[i].Key != Key) break;
                    int ParticleIndex = SpatialLookup[i].ParticleIndex;
                    if (ParticleIndex == Index) continue;
                    FVector Offset = Particles[ParticleIndex].PredictedPosition - Position;
                    float SqrDistance = FVector::DotProduct(Offset, Offset);
                    if (SqrDistance <= SqrRadius) {
                        const float Influence = SmoothingKernelViscosity(FMath::Sqrt(SqrDistance), SmoothingRadius);
                        WeightedVelocity += ViscosityIn[ParticleIndex] * Influence; // implicit: already wall-admissible
                        WeightSum += Influence;
                    }
                }
            }

            const FVector V0 = ViscosityStart[Index];

            float GhostWeight = 0.f;
            FVector Ghost = FVector::ZeroVector;
            if (WallFriction > 0.f) {
                AddBoundaryGhosts(Position, ViscosityIn[Index], LocalGravity, GhostWeight, Ghost);
            }

            if (!bImplicit) {
                ViscosityOut[Index] = (V0 + WeightedVelocity * Mu - V0 * (Mu * WeightSum) + Ghost * Mu) / (1.f + Mu * GhostWeight);
                continue;
            }

            FVector V = (V0 + (WeightedVelocity + Ghost) * Mu) / (1.f + Mu * (WeightSum + GhostWeight));
            if (!bLastPass) {
                ViscosityOut[Index] = WallAdmissibleVelocity(Position, V, DeltaTime);
                continue;
            }

            const FVector Excess = ViscosityExcess[Index]; // into a wall or collider, cancelled there in ResolveCollisions / ResolveColliders
            if (bApplyYield) {
                // Pressure acceleration of this step: velocity after the pressure step minus the velocity the predicted
                // position was made with (StepSimulation: Predicted = Position + Velocity * FluidLookAheadTime).
                const FVector VelocityBeforePressure = (Position - Particles[Index].Position) / FluidLookAheadTime;
                const FVector PressureAcceleration = (V0 + Excess - VelocityBeforePressure) / DeltaTime;
                const float Support = FMath::Clamp(float(PressureAcceleration.Size() + Excess.Size() / DeltaTime) / GravityLength, 0.f, 1.f);
                const float Limit = YieldStrength * DeltaTime * Support;
                const float Speed = float(V.Size());
                V *= Speed > Limit ? 1.f - Limit / Speed : 0.f;
            }

            ViscosityOut[Index] = V + Excess;
        }
        Swap(ViscosityIn, ViscosityOut);
    }
    for (int32 i = 0; i < Num; i++) {
        Particles[i].Velocity = ViscosityIn[i];
    }
}

void FFluidSimulationSystem::ColliderSurface(const FFluidCollider& Collider, const FVector& Position, float& OutDistance, FVector& OutNormal) {
    // Mirrors ColliderSurface in FluidMath.usf.
    const FVector3f Q = FVector3f(Collider.LocalToShape.TransformPosition(FVector3f(Position)));
    FVector3f DeltaShape = FVector3f::ZeroVector;           // outside: from the closest surface point to Q
    FVector3f NormalShape = FVector3f(0.f, 0.f, 1.f);       // inside: outward normal
    bool bInside;
    if (Collider.Shape == EFluidColliderShape::Box) {
        const FVector3f E = Collider.Extent;
        bInside = FMath::Abs(Q.X) <= E.X && FMath::Abs(Q.Y) <= E.Y && FMath::Abs(Q.Z) <= E.Z;
        if (bInside) {
            // Leave through the face with the smallest penetration, measured in local units (same as ResolveCollider).
            int BestAxis = 0;
            float BestDepth = TNumericLimits<float>::Max();
            for (int Axis = 0; Axis < 3; Axis++) {
                FVector3f AxisVec = FVector3f::ZeroVector;
                AxisVec[Axis] = 1.f;
                const float Depth = (E[Axis] - FMath::Abs(Q[Axis])) * FVector3f(Collider.ShapeToLocal.TransformVector(AxisVec)).Size();
                if (Depth < BestDepth) { BestDepth = Depth; BestAxis = Axis; }
            }
            NormalShape = FVector3f::ZeroVector;
            NormalShape[BestAxis] = Q[BestAxis] < 0.f ? -1.f : 1.f;
        }
        else {
            DeltaShape = Q - FVector3f(FMath::Clamp(Q.X, -E.X, E.X), FMath::Clamp(Q.Y, -E.Y, E.Y), FMath::Clamp(Q.Z, -E.Z, E.Z));
        }
    }
    else {
        FVector3f Closest = FVector3f::ZeroVector;
        if (Collider.Shape == EFluidColliderShape::Capsule) {
            Closest.Z = FMath::Clamp(Q.Z, -Collider.Extent.X, Collider.Extent.X);
        }
        const FVector3f Offset = Q - Closest;
        const float OffsetLength = Offset.Size();
        bInside = OffsetLength <= 1.f;
        if (bInside) NormalShape = OffsetLength > 1e-6f ? Offset / OffsetLength : FVector3f(0.f, 0.f, 1.f);
        else DeltaShape = Offset * (1.f - 1.f / OffsetLength);
    }
    // Normals transform with the inverse transpose of ShapeToLocal (as in ResolveCollider).
    const FMatrix44f NormalMatrix = Collider.LocalToShape.GetTransposed();
    if (bInside) {
        OutDistance = 0.f;
        OutNormal = FVector(FVector3f(NormalMatrix.TransformVector(NormalShape)).GetSafeNormal());
    }
    else {
        OutDistance = FVector3f(Collider.ShapeToLocal.TransformVector(DeltaShape)).Size();
        OutNormal = FVector(FVector3f(NormalMatrix.TransformVector(DeltaShape)).GetSafeNormal());
    }
}

void FFluidSimulationSystem::GatherColliderWalls(const FVector& Position, TArray<FVector4f, TInlineAllocator<8>>& OutWalls) const {
    // B-057: the colliders within the smoothing radius of Position as flat walls (see BoxWallBoundary). Mirrors the collider
    // loop of BoxWallBoundary in FluidMath.usf.
    OutWalls.Reset();
    for (const FFluidCollider& Collider : FrameColliders) {
        float Distance;
        FVector Normal;
        ColliderSurface(Collider, Position, Distance, Normal);
        if (Distance < SmoothingRadius) {
            OutWalls.Add(FVector4f(float(Normal.X), float(Normal.Y), float(Normal.Z), Distance));
        }
    }
}

FVector FFluidSimulationSystem::WallAdmissibleVelocity(const FVector& Predicted, const FVector& Velocity, float DeltaTime) const {
    // Mirrors WallAdmissibleVelocity in FluidMath.usf: box walls (not the open faces, B-040), then every collider.
    static constexpr uint32 PosFace[3] = { FluidOpenFace_PosX, FluidOpenFace_PosY, FluidOpenFace_PosZ };
    static constexpr uint32 NegFace[3] = { FluidOpenFace_NegX, FluidOpenFace_NegY, FluidOpenFace_NegZ };
    FVector Result;
    for (int Axis = 0; Axis < 3; Axis++) {
        const double Lo = (OpenFaces & NegFace[Axis]) ? -UE_BIG_NUMBER : FMath::Min(MinBounds[Axis] - Predicted[Axis], 0.0) / DeltaTime;
        const double Hi = (OpenFaces & PosFace[Axis]) ? UE_BIG_NUMBER : FMath::Max(MaxBounds[Axis] - Predicted[Axis], 0.0) / DeltaTime;
        Result[Axis] = FMath::Clamp(Velocity[Axis], Lo, Hi);
    }
    for (const FFluidCollider& Collider : FrameColliders) {
        float Distance;
        FVector Normal;
        ColliderSurface(Collider, Predicted, Distance, Normal);
        const double NormalSpeed = FVector::DotProduct(Result, Normal);
        const double MinNormalSpeed = -Distance / DeltaTime;
        if (NormalSpeed < MinNormalSpeed) Result += Normal * (MinNormalSpeed - NormalSpeed);
    }
    return Result;
}

void FFluidSimulationSystem::AddBoundaryGhosts(const FVector& Position, const FVector& Velocity, const FVector& LocalGravity, float& Weight, FVector& Ghost) const {
    // Mirrors AddBoundaryGhosts / AddWallGhost in FluidMath.usf: one ghost wall per wall or collider within the friction
    // layer, weight of ghost particles at rest density (divided by the layer fraction) times WallGrip, moving with the
    // particle's normal velocity so only motion along the wall is braked.
    const float LayerRadius = FluidWallFrictionLayer * SmoothingRadius;
    auto AddWallGhost = [&](float Distance, const FVector& Normal) {
        const float Fraction = WallKernelFraction(Distance, LayerRadius);
        if (Fraction <= 0.f) return;
        const float W = TargetDensity * WallFriction * Fraction / FluidWallFrictionLayer * WallGrip(Normal, LocalGravity);
        Weight += W;
        Ghost += Normal * (FVector::DotProduct(Normal, Velocity) * W);
    };
    // Box walls of the volume (an open face is not a wall, B-040).
    static constexpr uint32 PosFace[3] = { FluidOpenFace_PosX, FluidOpenFace_PosY, FluidOpenFace_PosZ };
    static constexpr uint32 NegFace[3] = { FluidOpenFace_NegX, FluidOpenFace_NegY, FluidOpenFace_NegZ };
    for (int Axis = 0; Axis < 3; Axis++) {
        FVector Normal = FVector::ZeroVector;
        Normal[Axis] = 1.0;
        if (!(OpenFaces & NegFace[Axis])) AddWallGhost(float(Position[Axis] - MinBounds[Axis]), Normal);
        if (!(OpenFaces & PosFace[Axis])) AddWallGhost(float(MaxBounds[Axis] - Position[Axis]), -Normal);
    }
    // Colliders: distance (local units) from the surface, 0 inside (the particle is pushed out this step).
    for (const FFluidCollider& Collider : FrameColliders) {
        float Distance;
        FVector Normal;
        ColliderSurface(Collider, Position, Distance, Normal);
        AddWallGhost(Distance, Normal);
    }
}

FVector FFluidSimulationSystem::ExternalForceAcceleration(const FVector& Position, const FVector& Velocity, float DeltaTime) const {
    // Mirrors ExternalForceAcceleration in FluidMath.usf (see FFluidForceGPU).
    FVector3f Total = FVector3f::ZeroVector;
    const FVector3f P(Position);
    const FVector3f V(Velocity);
    for (const FFluidForceGPU& Force : FrameForces) {
        const FVector3f Q = Force.LocalToRegion.TransformPosition(P);
        FVector3f Acceleration;
        float EdgeFraction;
        if (Force.Shape == EFluidForceShape::Radial) {
            EdgeFraction = Q.Size();
            if (EdgeFraction >= 1.f) continue;
            const FVector3f Offset = P - Force.CentreLocal;
            const float Length = Offset.Size();
            Acceleration = (Length > 1e-6f ? Offset / Length : FVector3f(0.f, 0.f, 1.f)) * Force.Strength;
        }
        else {
            EdgeFraction = Q.GetAbsMax();
            if (EdgeFraction > 1.f) continue;
            Acceleration = Force.AccelerationLocal;
        }
        Acceleration *= FMath::Lerp(1.f, 1.f - EdgeFraction, Force.Falloff);
        if (Force.TargetSpeed > 0.f) {
            const float Magnitude = Acceleration.Size();
            if (Magnitude <= 1e-6f) continue;
            const FVector3f Push = Acceleration / Magnitude;
            const float Room = Force.TargetSpeed - FVector3f::DotProduct(V, Push);
            if (Room <= 0.f) continue;
            Acceleration = Push * FMath::Min(Magnitude, Room / FMath::Max(DeltaTime, 1e-6f));
        }
        Total += Acceleration;
    }
    return FVector(Total);
}

FIntVector FFluidSimulationSystem::PositionToCellCoords(const FVector& Position, const float& Radius) {
    // floor (not truncation to uint) so negative local positions map to the same cells as on the GPU
    return FIntVector(
        FMath::FloorToInt32(Position.X / Radius),
        FMath::FloorToInt32(Position.Y / Radius),
        FMath::FloorToInt32(Position.Z / Radius));
}

uint32 FFluidSimulationSystem::HashCell(const FIntVector& CellCoords) {
    // Multiply with 3 prime numbers, wrapping uint arithmetic (same as HashCell in SpatialHash3D.ush)
    return uint32(CellCoords.X) * HashKey1 + uint32(CellCoords.Y) * HashKey2 + uint32(CellCoords.Z) * HashKey3;
}

uint32 FFluidSimulationSystem::GetKeyFromHash(const uint32& Hash) {
    return Hash % TableSize;
}

void FFluidSimulationSystem::ResolveColliders(const TArray<FFluidCollider>& Colliders) {
    for (const FFluidCollider& Collider : Colliders) {
        for (FParticle& Particle : Particles) {
            ResolveCollider(Collider, Particle.Position, Particle.Velocity);
        }
    }
}

// Mirrors ResolveCollider in FluidMath.usf.
bool FFluidSimulationSystem::ResolveCollider(const FFluidCollider& Collider, FVector& Position, FVector& Velocity) const {
    const FVector3f Q = FVector3f(Collider.LocalToShape.TransformPosition(FVector3f(Position)));
    FVector3f DeltaShape;   // push-out in shape space
    FVector3f NormalShape;  // outward normal in shape space

    if (Collider.Shape == EFluidColliderShape::Box) {
        const FVector3f E = Collider.Extent;
        if (FMath::Abs(Q.X) > E.X || FMath::Abs(Q.Y) > E.Y || FMath::Abs(Q.Z) > E.Z) return false;

        // Leave through the face with the smallest penetration, measured in local units.
        int BestAxis = 0;
        float BestDepth = TNumericLimits<float>::Max();
        for (int Axis = 0; Axis < 3; Axis++) {
            FVector3f AxisVec = FVector3f::ZeroVector;
            AxisVec[Axis] = 1.f;
            const float Depth = (E[Axis] - FMath::Abs(Q[Axis])) * FVector3f(Collider.ShapeToLocal.TransformVector(AxisVec)).Size();
            if (Depth < BestDepth) { BestDepth = Depth; BestAxis = Axis; }
        }
        const float Sign = Q[BestAxis] < 0.f ? -1.f : 1.f;
        NormalShape = FVector3f::ZeroVector;
        NormalShape[BestAxis] = Sign;
        DeltaShape = NormalShape * (E[BestAxis] - FMath::Abs(Q[BestAxis]));
    }
    else {
        // Sphere: unit sphere around the origin. Capsule: unit-radius capsule along Z with half height Extent.X.
        FVector3f Closest = FVector3f::ZeroVector;
        if (Collider.Shape == EFluidColliderShape::Capsule) {
            Closest.Z = FMath::Clamp(Q.Z, -Collider.Extent.X, Collider.Extent.X);
        }
        const FVector3f Offset = Q - Closest;
        const float Distance = Offset.Size();
        if (Distance > 1.f) return false;
        NormalShape = Distance > 1e-6f ? Offset / Distance : FVector3f(0.f, 0.f, 1.f);
        DeltaShape = NormalShape * (1.f - Distance);
    }

    // Positions transform with ShapeToLocal, normals with its inverse transpose.
    const FVector3f DeltaLocal = FVector3f(Collider.ShapeToLocal.TransformVector(DeltaShape));
    const FVector3f NormalLocal = FVector3f(Collider.LocalToShape.GetTransposed().TransformVector(NormalShape)).GetSafeNormal();
    Position += FVector(DeltaLocal);
    // Bounce, then add momentum proportional to the penetration depth (in local units) along the normal.
    Velocity = ReflectVelocity(Velocity, FVector(NormalLocal)) + FVector(NormalLocal) * (PenetrationStrength * DeltaLocal.Size());
    return true;
}

FVector FFluidSimulationSystem::ReflectVelocity(const FVector& Vel, const FVector& Normal) const {
    // Only bounce the velocity component that moves into the collider; keep CollisionDampening of it
    // (same rule as the walls of the volume).
    const double NormalSpeed = FVector::DotProduct(Vel, Normal);
    if (NormalSpeed >= 0.0) return Vel;
    return Vel - (1.0 + CollisionDampening) * NormalSpeed * Normal;
}
