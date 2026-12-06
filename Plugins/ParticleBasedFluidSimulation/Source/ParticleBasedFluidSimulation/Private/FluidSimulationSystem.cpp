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

void FFluidSimulationSystem::InitializeParticles(TArray<FParticle>& InParticles, FVector& MinB, FVector& MaxB) {
    Particles = InParticles;
    TableSize = Particles.Num();
    SpatialLookup.SetNum(TableSize);
    StartIndices.SetNum(TableSize);
    NearDensities.Init(0.f, TableSize);
    ExternalForces.Init(FVector::ZeroVector, TableSize);

    MinBounds = MinB;
    MaxBounds = MaxB;

    UpdateSpatialLookup(SmoothingRadius);
}

void FFluidSimulationSystem::SetVolumeBounds(FVector& MinB, FVector& MaxB) {
    MinBounds = MinB;
    MaxBounds = MaxB;
}

void FFluidSimulationSystem::StepSimulation(float DeltaTime, const FQuat& BoundsRotation) {
    if (Particles.IsEmpty()) return;
    const float LookAheadTimeStep = 1.f / 120.f;

    // Only rotate gravity into the unscaled local space: its magnitude must not depend on the volume's scale.
    const FVector LocalGravity = BoundsRotation.UnrotateVector(Gravity);
    for (int i = 0; i < Particles.Num(); i++) {
        Particles[i].Velocity += (ExternalForces[i] + LocalGravity) * DeltaTime;
        Particles[i].PredictedPosition = Particles[i].Position + Particles[i].Velocity * LookAheadTimeStep;
    }
    // Reset external forces
    ExternalForces.Init(FVector::ZeroVector, TableSize);
    UpdateSpatialLookup(SmoothingRadius);

    for (int i = 0; i < Particles.Num(); i++) {
        CalculateDensity(Particles[i].PredictedPosition, i);
    }

    for (int i = 0; i < Particles.Num(); i++) {
        // CalculatePressureForce already returns the acceleration (divided by this particle's density).
        Particles[i].Velocity += CalculatePressureForce(Particles[i].PredictedPosition, i) * DeltaTime;
    }

    for (int i = 0; i < Particles.Num(); i++) {
        FVector ViscosityForce = CalculateViscosityForce(Particles[i].PredictedPosition, i);
        Particles[i].Velocity += ViscosityForce * DeltaTime;
    }

    for (int i = 0; i < Particles.Num(); i++) {
        Particles[i].Position += Particles[i].Velocity * DeltaTime;
        ResolveCollisions(Particles[i], i);
    }
}

void FFluidSimulationSystem::ApplySettings(FFluidSimSettings& settings) {
    Gravity = settings.Gravity;
    PressureAmplifier = settings.PressureAmplifier;
    TargetDensity = settings.TargetDensity;
    NearPressureMultiplier = settings.NearPressureMultiplier;
    CollisionDampening = settings.CollisionDampening;
    SmoothingRadius = settings.SmoothingRadius;
    ViscosityStrength = settings.ViscosityStrength;
    PenetrationStrength = settings.PenetrationStrength;
}

void FFluidSimulationSystem::ResolveCollisions(FParticle& particle, const int Index) {
    // Same as ResolveCollisions in FluidMath.usf: clamp into the box and only bounce velocity that points out
    // of the box, so a particle resting on a wall is not flipped back into it every step.
    // Particles are clamped a tiny, per-particle distance inside the wall: two particles pushed into the same
    // corner would otherwise land on exactly the same point every step and never separate.
    const float Inset = SmoothingRadius * FluidWallInset * (1.f + float(FluidHash(uint32(Index)) & 1023u) / 1023.f);
    for (int Axis = 0; Axis < 3; Axis++) {
        if (particle.Position[Axis] < MinBounds[Axis]) {
            particle.Position[Axis] = MinBounds[Axis] + Inset;
            particle.Velocity[Axis] = FMath::Abs(particle.Velocity[Axis]) * CollisionDampening;
        }
        else if (particle.Position[Axis] > MaxBounds[Axis]) {
            particle.Position[Axis] = MaxBounds[Axis] - Inset;
            particle.Velocity[Axis] = -FMath::Abs(particle.Velocity[Axis]) * CollisionDampening;
        }
    }
}

void FFluidSimulationSystem::UpdateSpatialLookup(const float& Radius) {
    for (int i = 0; i < Particles.Num(); i++) {
        FIntVector CellCoords = PositionToCellCoords(Particles[i].PredictedPosition, Radius);
        uint32 CellKey = GetKeyFromHash(HashCell(CellCoords));
        SpatialLookup[i] = {CellKey, i};
        StartIndices[i] = -1;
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
        for (uint32 i = StartIndex; i < TableSize; i++) {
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
    Particles[Index].Density = Density;
    NearDensities[Index] = NearDensity;
}

FVector FFluidSimulationSystem::CalculatePressureForce(const FVector& Position, const int Index) {
    const float MinDensity = FMath::Max(TargetDensity * FluidMinDensityFraction, FluidMinDensityAbsolute);
    const float Density = Particles[Index].Density;
    const float Pressure = ConvertDensityToPressure(Density);
    const float NearPressure = ConvertNearDensityToNearPressure(NearDensities[Index]);

    FVector PressureForce = FVector::ZeroVector;
    FIntVector CentreCoords = PositionToCellCoords(Position, SmoothingRadius);
    for (const auto& cellOffset : Offsets3D) {
        uint32 Key = GetKeyFromHash(HashCell(CentreCoords + cellOffset));
        uint32 StartIndex = StartIndices[Key];
        for (uint32 i = StartIndex; i < TableSize; i++) {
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
            }
        }
    }

    // Acceleration (force per unit density).
    return PressureForce / FMath::Max(Density, MinDensity);
}

FVector FFluidSimulationSystem::CalculateViscosityForce(const FVector& Position, const int Index) {
    FVector ViscosityForce = FVector::ZeroVector; 
    FIntVector CentreCoords = PositionToCellCoords(Position, SmoothingRadius);
    for (const auto& cellOffset : Offsets3D) {
        uint32 Key = GetKeyFromHash(HashCell(CentreCoords + cellOffset));
        uint32 StartIndex = StartIndices[Key];
        for (uint32 i = StartIndex; i < TableSize; i++) {
            if (SpatialLookup[i].Key != Key) break;
            int ParticleIndex = SpatialLookup[i].ParticleIndex;
            if (ParticleIndex == Index) continue;
            FVector Offset = Particles[ParticleIndex].PredictedPosition - Position;
            float SqrDistance = FVector::DotProduct(Offset, Offset);
            if (SqrDistance <= (SmoothingRadius * SmoothingRadius)) {
                float Distance = FMath::Sqrt(SqrDistance);
                float Influence = SmoothingKernelViscosity(Distance, SmoothingRadius);
                ViscosityForce += (Particles[ParticleIndex].Velocity - Particles[Index].Velocity) * Influence;
            }
        }
    }
    return ViscosityForce * ViscosityStrength;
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

void FFluidSimulationSystem::ApplyExternalForce(const FVector& Location, const float& ForceAmplifier, const float& radius) {
    FIntVector CentreCoords = PositionToCellCoords(Location, SmoothingRadius);
    
    for (const auto& cellOffset : Offsets3D) {
        uint32 Key = GetKeyFromHash(HashCell(CentreCoords + cellOffset));
        uint32 StartIndex = StartIndices[Key];
        for (uint32 i = StartIndex; i < TableSize; i++) {
            if (SpatialLookup[i].Key != Key) break;
            int ParticleIndex = SpatialLookup[i].ParticleIndex;
            FVector Offset = Particles[ParticleIndex].PredictedPosition - Location;
            float SqrDistance = FVector::DotProduct(Offset, Offset);
            if (SqrDistance <= (radius * radius)) {
                float Distance = FMath::Sqrt(SqrDistance);
                FVector Direction = Distance == 0 ? FVector::UpVector : Offset / Distance;
                ExternalForces[ParticleIndex] += ForceAmplifier * Direction;
            }
        }
    }
}


void FFluidSimulationSystem::ResolveColliders(const TArray<FFluidCollider>& Colliders) {
    for (const FFluidCollider& Collider : Colliders) {
        for (FParticle& Particle : Particles) {
            ResolveCollider(Collider, Particle.Position, Particle.Velocity);
        }
    }
}

// Mirrors ResolveBoxCollisions / ResolveSphereCollisions / ResolveCapsuleCollisions in FluidMath.usf.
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
