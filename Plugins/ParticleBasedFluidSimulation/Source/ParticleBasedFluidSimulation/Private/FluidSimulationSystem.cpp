#include "FluidSimulationSystem.h"

FFluidSimulationSystem::FFluidSimulationSystem() {

}

void FFluidSimulationSystem::InitializeParticles(TArray<FParticle>& InParticles, FVector& MinB, FVector& MaxB) {
    Particles = InParticles;
    TableSize = Particles.Num();
    SpatialLookup.SetNum(TableSize);
    StartIndices.SetNum(TableSize);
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
        Particles[i].Density = CalculateDensity(Particles[i].PredictedPosition, i);
    }

    for (int i = 0; i < Particles.Num(); i++) {
        FVector PressureForce = CalculatePressureForce(Particles[i].PredictedPosition, i);
        FVector PressureAcceleration = -PressureForce / FMath::Max(Particles[i].Density, FluidMinDensity);
        Particles[i].Velocity += PressureAcceleration * DeltaTime;
    }

    for (int i = 0; i < Particles.Num(); i++) {
        FVector ViscosityForce = CalculateViscosityForce(Particles[i].PredictedPosition, i);
        Particles[i].Velocity += ViscosityForce * DeltaTime;
    }

    for (auto& particle : Particles) {
        particle.Position += particle.Velocity * DeltaTime;
        ResolveCollisions(particle);
    }
}

void FFluidSimulationSystem::ApplySettings(FFluidSimSettings& settings) {
    Gravity = settings.Gravity;
    PressureAmplifier = settings.PressureAmplifier;
    TargetDensity = settings.TargetDensity;
    CollisionDampening = settings.CollisionDampening;
    SmoothingRadius = settings.SmoothingRadius;
    ViscosityStrength = settings.ViscosityStrength;
    PenetrationStrength = settings.PenetrationStrength;
}

void FFluidSimulationSystem::ResolveCollisions(FParticle& particle) {
    // Same as ResolveCollisions in FluidMath.usf: clamp into the box and only bounce velocity that points out
    // of the box, so a particle resting on a wall is not flipped back into it every step.
    for (int Axis = 0; Axis < 3; Axis++) {
        if (particle.Position[Axis] < MinBounds[Axis]) {
            particle.Position[Axis] = MinBounds[Axis];
            particle.Velocity[Axis] = FMath::Abs(particle.Velocity[Axis]) * CollisionDampening;
        }
        else if (particle.Position[Axis] > MaxBounds[Axis]) {
            particle.Position[Axis] = MaxBounds[Axis];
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

float FFluidSimulationSystem::ConvertDensityToPressure(const float& Density) {
    float DensityError = Density - TargetDensity;
    return DensityError * PressureAmplifier;
}

float FFluidSimulationSystem::CalculateSharedPressure(const float& DensityA, const float& DensityB) {
    float PressureA = ConvertDensityToPressure(DensityA);
    float PressureB = ConvertDensityToPressure(DensityB);
    return (PressureA + PressureB) *0.5f;
}

float FFluidSimulationSystem::SmoothingKernel(const float& Distance, const float& Radius) {
    float Volume =  15 / (2 * PI * FMath::Pow(Radius, 5));
    float Value = Radius-Distance;
    return Value * Value * Volume;
}

float FFluidSimulationSystem::SmoothingKernelDerivative(const float& Distance, const float& Radius) {
    float Volume = 15 / (FMath::Pow(Radius, 5) * PI);
    float Value = Radius - Distance;
    return -Value * Volume;
}

float FFluidSimulationSystem::SmoothingKernelViscosity(const float& Distance, const float& Radius) {
    float Volume = 315 / (64 * PI * FMath::Pow(Radius, 9));
    float Value = Radius * Radius - Distance * Distance;
    return Value * Value * Value * Volume;
}

float FFluidSimulationSystem::CalculateDensity(const FVector& Position, const int Index) {
    float Density = 0.0f;

    FIntVector CentreCoords = PositionToCellCoords(Position, SmoothingRadius);
    for (const auto& cellOffset : Offsets3D) {
        uint32 Key = GetKeyFromHash(HashCell(CentreCoords + cellOffset));
        uint32 StartIndex = StartIndices[Key];
        for (uint32 i = StartIndex; i < TableSize; i++) {
            if (SpatialLookup[i].Key != Key) break;
            int ParticleIndex = SpatialLookup[i].ParticleIndex;
            //if (ParticleIndex == Index) continue;
            FVector Offset = Particles[ParticleIndex].PredictedPosition - Position;
            float SqrDistance = FVector::DotProduct(Offset, Offset);
            if (SqrDistance <= (SmoothingRadius * SmoothingRadius)) {
                float Distance = FMath::Sqrt(SqrDistance);
                float Influence = SmoothingKernel(Distance, SmoothingRadius);
                Density += Influence * Particles[ParticleIndex].Mass;
            }
        }
    }
    return Density;
}

FVector FFluidSimulationSystem::CalculatePressureForce(const FVector& Position, const int Index) {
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
                FVector Direction = Distance == 0 ? FVector::UpVector : Offset / Distance;
                float Slope = SmoothingKernelDerivative(Distance, SmoothingRadius);
                float Density = Particles[ParticleIndex].Density;
                float SharedPressure = CalculateSharedPressure(Density, Particles[Index].Density);
                // Divide by the neighbour's density (SPH pressure term); the clamp only prevents a division by zero.
                PressureForce += SharedPressure * Direction * Slope * Particles[ParticleIndex].Mass / FMath::Max(Density, FluidMinDensity);
            }
        }
    }

    return PressureForce;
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
