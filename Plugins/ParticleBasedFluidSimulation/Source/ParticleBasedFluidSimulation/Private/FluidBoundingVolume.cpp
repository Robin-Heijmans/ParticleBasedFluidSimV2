// Fill out your copyright notice in the Description page of Project Settings.


#include "FluidBoundingVolume.h"
#include "Components/BoxComponent.h"
#include "Components/SphereComponent.h"
#include "Components/CapsuleComponent.h"
#include "Components/InstancedStaticMeshComponent.h"

#include "PhysicsEngine/BodyInstance.h"

#include "Engine/TextureRenderTarget2D.h"
#include "Kismet/KismetRenderingLibrary.h"
#include "Kismet/GameplayStatics.h"
#include "SceneView.h"
#include "Engine/World.h"
#include "ExternalForceObject.h"
#include "Engine/OverlapResult.h"

// Sets default values
UFluidBoundingVolumeComponent::UFluidBoundingVolumeComponent()
{
 	// Set this actor to call Tick() every frame.  You can turn this off to improve performance if you don't need it.
	PrimaryComponentTick.bCanEverTick = true;


	Bounds = CreateDefaultSubobject<UBoxComponent>(TEXT("Bounds"));
    Bounds->SetupAttachment(this);
    Bounds->SetCollisionEnabled(ECollisionEnabled::QueryOnly);
    Bounds->SetCollisionObjectType(ECC_WorldDynamic);
    Bounds->SetCollisionResponseToAllChannels(ECR_Ignore);
    Bounds->SetCollisionResponseToChannel(ECC_PhysicsBody, ECR_Overlap);
    Bounds->SetGenerateOverlapEvents(true);
    Bounds->SetBoxExtent(BoxExtents, false);

    // Visual helper for where particles spawn; extent/offset come from SpawnBoxExtents/SpawnBoxOffset.
    SpawnParticlesBounds = CreateDefaultSubobject<UBoxComponent>(TEXT("SpawnParticleBounds"));
    SpawnParticlesBounds->SetBoxExtent(SpawnBoxExtents, false);
    SpawnParticlesBounds->SetupAttachment(this);
    SpawnParticlesBounds->SetCollisionEnabled(ECollisionEnabled::NoCollision);
    SpawnParticlesBounds->SetGenerateOverlapEvents(false);

	ParticleMesh = CreateDefaultSubobject<UInstancedStaticMeshComponent>(TEXT("ParticleMesh"));
    ParticleMesh->SetupAttachment(this);
    // Debug spheres only: no physics bodies per instance (expensive with many particles, and they would show up
    // in the volume's own collider overlap query).
    ParticleMesh->SetCollisionEnabled(ECollisionEnabled::NoCollision);
    ParticleMesh->SetGenerateOverlapEvents(false);
    ParticleMesh->SetCanEverAffectNavigation(false);

	static ConstructorHelpers::FObjectFinder<UStaticMesh> SphereMeshObj(TEXT("/Engine/BasicShapes/Sphere.Sphere"));
    if (SphereMeshObj.Succeeded())
    {
        DefaultSphereMesh = SphereMeshObj.Object;
        ParticleMesh->SetStaticMesh(DefaultSphereMesh);
        ParticleMesh->NumCustomDataFloats = 6;
        static ConstructorHelpers::FObjectFinder<UMaterialInterface> ParticleMat(TEXT("/ParticleBasedFluidSimulation/Materials/M_ParticleColor.M_ParticleColor"));
        if (ParticleMat.Succeeded())
        {
            ParticleMesh->SetMaterial(0, ParticleMat.Object);
        }
    }

    //GenerateParticleBuffers();
}
UFluidBoundingVolumeComponent::~UFluidBoundingVolumeComponent()
{
    RemoveParticleBuffers();
}

void UFluidBoundingVolumeComponent::OnUnregister()
{
    RemoveParticleBuffers();
    Super::OnUnregister();
}

void UFluidBoundingVolumeComponent::OnRegister()
{
    // Before Super: our subobjects register after us and attach to whatever AttachParent says.
    FixSubobjectAttachment();
    Super::OnRegister();
    UpdateVolumeBounds();

    if (!IsInitialized) {
        InitializeParticles();
        UpdateMaterials();
    }
}

void UFluidBoundingVolumeComponent::FixSubobjectAttachment()
{
    // Levels/Blueprints saved while Bounds/SpawnParticlesBounds/ParticleMesh were not UPROPERTYs have these subobjects attached
    // to the Blueprint template component instead of this instance. Then they ignore the actor transform (the
    // fluid does not move/rotate/scale with the actor). Re-attach them to this instance.
    if (IsTemplate()) return;
    for (USceneComponent* Child : { static_cast<USceneComponent*>(Bounds), static_cast<USceneComponent*>(SpawnParticlesBounds), static_cast<USceneComponent*>(ParticleMesh) })
    {
        if (!Child || Child->GetAttachParent() == this) continue;
        if (Child->IsRegistered())
        {
            Child->AttachToComponent(this, FAttachmentTransformRules::KeepRelativeTransform);
        }
        else
        {
            Child->SetupAttachment(this);
        }
    }
}

void UFluidBoundingVolumeComponent::GenerateParticleBuffers()
{
    if(State == EAtlasVolumeState::EMPTY)
        State = EAtlasVolumeState::GENERATE;
}

void UFluidBoundingVolumeComponent::RemoveParticleBuffers()
{
    if(State == EAtlasVolumeState::SIMULATE)
        State = EAtlasVolumeState::RELEASE;
}

void UFluidBoundingVolumeComponent::InitializeParticles()
{
    Particles.Empty();
    const int TotalNumParticles = FMath::Max(NumParticlesX, 0) * FMath::Max(NumParticlesY, 0) * FMath::Max(NumParticlesZ, 0);
    Particles.Reserve(TotalNumParticles);

    // Everything here is in the UNSCALED local space of Bounds (see FluidSimulationSystem.h).
    // The Bounds world transform is only applied when drawing / transforming colliders.
    UpdateVolumeBounds();
    FVector LocalMax = Bounds->GetUnscaledBoxExtent();
    FVector LocalMin = -LocalMax;

    // Spread the particles evenly over the spawn box (centred cells + 10% jitter to break symmetry).
    // The grid is built in the spawn box's own space and mapped into the simulation space with matrices,
    // so it is exact for any relative transform/scale between the spawn box and Bounds.
    // Both boxes are attached to this component (FixSubobjectAttachment), so use their RELATIVE transforms:
    // the result cannot depend on the actor transform/scale or on world transforms that are not updated yet.
    const FMatrix SpawnToLocal = SpawnParticlesBounds->GetRelativeTransform().ToMatrixWithScale()
        * Bounds->GetRelativeTransform().ToInverseMatrixWithScale();
    const FVector SpawnExtent = SpawnParticlesBounds->GetUnscaledBoxExtent();
    const FIntVector Count(FMath::Max(NumParticlesX, 1), FMath::Max(NumParticlesY, 1), FMath::Max(NumParticlesZ, 1));
    const FVector Spacing = (SpawnExtent * 2.0) / FVector(Count.X, Count.Y, Count.Z);
    const FVector Jitter = Spacing * 0.1;

    for (int x = 0; x < NumParticlesX; x++)
    {
        for (int y = 0; y < NumParticlesY; y++)
        {
            for (int z = 0; z < NumParticlesZ; z++)
            {
                const FVector Cell(x + 0.5, y + 0.5, z + 0.5);
                const FVector RandomOffset(FMath::FRandRange(-Jitter.X, Jitter.X), FMath::FRandRange(-Jitter.Y, Jitter.Y), FMath::FRandRange(-Jitter.Z, Jitter.Z));
                const FVector SpawnPos = -SpawnExtent + Cell * Spacing + RandomOffset;
                // Keep particles inside the simulation box even if the spawn box pokes out of it.
                const FVector LocalPos = FVector(SpawnToLocal.TransformPosition(SpawnPos)).BoundToBox(LocalMin, LocalMax);
                Particles.Add(FParticle{LocalPos});
            }
        }
    }

    if (!Simulation) {
	    Simulation = MakeUnique<FFluidSimulationSystem>();
    }
	Simulation->InitializeParticles(Particles, LocalMin, LocalMax);

    // Debug spheres are only built for the CPU solver (thousands of instances are slow to create in the editor).
    if (RunCPU)
    {
        UpdateInstances();
    }
    else if (ParticleMesh)
    {
        ParticleMesh->ClearInstances();
    }
}

void UFluidBoundingVolumeComponent::UpdateVolumeBounds() {
    if (!Simulation) Simulation = MakeUnique<FFluidSimulationSystem>();

    // BoxExtents is the unscaled extent of the simulation box; the actor scale is applied on top visually.
    Bounds->SetBoxExtent(BoxExtents, false);
    SpawnParticlesBounds->SetRelativeLocation(SpawnBoxOffset);
    SpawnParticlesBounds->SetBoxExtent(SpawnBoxExtents, false);

    FVector LocalMax = Bounds->GetUnscaledBoxExtent();
    FVector LocalMin = -LocalMax;
    Simulation->SetVolumeBounds(LocalMin, LocalMax);
}

// Called when the game starts or when spawned
void UFluidBoundingVolumeComponent::BeginPlay()
{
	Super::BeginPlay();

    if (!IsInitialized) {
        IsInitialized = true;
        InitializeParticles();
        UpdateMaterials();
    }

    if (Simulation){
        Simulation->ApplySettings(Settings);
    }
    GenerateParticleBuffers();
}

// Called every frame
void UFluidBoundingVolumeComponent::TickComponent(float DeltaTime, ELevelTick TickType, FActorComponentTickFunction* ThisTickFunction)
{
    Super::TickComponent(DeltaTime, TickType, ThisTickFunction);
	TotalTime += DeltaTime;

    if (RunCPU && Simulation)
    {
        // Fixed step; keep the remainder (resetting to 0 made the step rate depend on the frame rate) but
        // never carry more than one step, so a slow frame does not cause a burst of catch-up steps.
        if (TotalTime >= FixedTimeStep)
        {
            GetExternalForce();
            Simulation->StepSimulation(FixedTimeStep, Bounds->GetComponentQuat());
            CollisionsCheck();
            Particles = Simulation->GetParticles();
            TotalTime = FMath::Min(TotalTime - FixedTimeStep, FixedTimeStep);
            UpdateInstances();
            UpdateMaterials();
        }
    }
}

void UFluidBoundingVolumeComponent::PostLoad() {
    Super::PostLoad();

    if (!Simulation) {
	    Simulation = MakeUnique<FFluidSimulationSystem>();
    }
    Simulation->ApplySettings(Settings);
}

FTransform UFluidBoundingVolumeComponent::GetInstanceWorldTransform(const FVector& LocalPosition) const
{
    // ParticleSize is the sphere mesh scale (mesh radius 50, so 0.02 = radius 1 local unit). Compose with the full Bounds transform (location, rotation, scale), so the
    // spheres follow the box for any actor transform; the instance is then stored in world space.
    const FTransform LocalInstance(FQuat::Identity, LocalPosition, FVector(ParticleSize));
    return LocalInstance * Bounds->GetComponentTransform();
}

void UFluidBoundingVolumeComponent::UpdateMaterials()
{
    if (!DefaultSphereMesh || !ParticleMesh || Particles.Num() == 0) return;
    if (ParticleMesh->GetInstanceCount() != Particles.Num()) return;

    // Custom data: 0-2 = colour, 3-5 = world position offset. Instance transforms are now updated every step
    // (UpdateInstances), so the offset is always zero; it is still written so M_ParticleColor gets a defined value.
    TArray<float> CustomData;
    CustomData.SetNumZeroed(6);
    for (int32 i = 0; i < Particles.Num(); i++) {
        const FLinearColor Color = VelocityToColor(Particles[i].Velocity.Length());
        CustomData[0] = Color.R;
        CustomData[1] = Color.G;
        CustomData[2] = Color.B;
        ParticleMesh->SetCustomData(i, CustomData, false);
    }
    ParticleMesh->MarkRenderStateDirty();
}

void UFluidBoundingVolumeComponent::UpdateInstances() {
    if (!DefaultSphereMesh || !ParticleMesh || !Bounds) return;

    // During OnRegister the child components may not have their world transform yet.
    Bounds->ConditionalUpdateComponentToWorld();
    ParticleMesh->ConditionalUpdateComponentToWorld();

    TArray<FTransform> Transforms;
    Transforms.Reserve(Particles.Num());
    for (const FParticle& Particle : Particles) {
        Transforms.Add(GetInstanceWorldTransform(Particle.Position));
    }

    if (ParticleMesh->GetInstanceCount() != Particles.Num())
    {
        ParticleMesh->ClearInstances();
        ParticleMesh->AddInstances(Transforms, false, true /*bWorldSpace*/, false /*bUpdateNavigation*/);
    }
    else if (Transforms.Num() > 0)
    {
        ParticleMesh->BatchUpdateInstancesTransforms(0, Transforms, true /*bWorldSpace*/, true /*bMarkRenderStateDirty*/, true /*bTeleport*/);
    }
}

FLinearColor UFluidBoundingVolumeComponent::VelocityToColor(const float& Speed) {
    float Alpha = FMath::Clamp(Speed / MaxSpeedGradient, 0.0f, 1.0f);

    if (Alpha < 0.5f) // interpolate from blue to green
    {
        float LocalAlpha = Alpha / 0.5f;
        FLinearColor StartColor(0.f, 0.f, 0.5f);
        FLinearColor MidColor(0.f, 1.f, 0.f);
        return FLinearColor::LerpUsingHSV(StartColor, MidColor, LocalAlpha);
    }
    else // interpolate from green to red
    {
        float LocalAlpha = (Alpha - 0.5f) / 0.5f;
        FLinearColor MidColor(0.f, 1.f, 0.f);
        FLinearColor EndColor(1.f, 0.f, 0.f);
        return FLinearColor::LerpUsingHSV(MidColor, EndColor, LocalAlpha);
    }
}

#if WITH_EDITOR
void UFluidBoundingVolumeComponent::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
    Super::PostEditChangeProperty(PropertyChangedEvent);

    const FName PropertyName = PropertyChangedEvent.GetPropertyName();
    if (PropertyName == GET_MEMBER_NAME_CHECKED(UFluidBoundingVolumeComponent, NumParticlesX) ||
        PropertyName == GET_MEMBER_NAME_CHECKED(UFluidBoundingVolumeComponent, NumParticlesY) ||
        PropertyName == GET_MEMBER_NAME_CHECKED(UFluidBoundingVolumeComponent, NumParticlesZ))
    {
        //InitializeParticles();
        //UpdateInstances();
        //UpdateMaterials();
    }
    // Update simulation only when values are changed in editor
    //Simulation->ApplySettings(Settings);
}
#endif


uint32 UFluidBoundingVolumeComponent::GetNumParticles()
{
    return NumParticlesX * NumParticlesY * NumParticlesZ;
}

TArray<FVector> UFluidBoundingVolumeComponent::GetVolumeBounds() {
    const FVector LocalMax = Bounds->GetUnscaledBoxExtent();
    TArray<FVector> bounds = {-LocalMax, LocalMax};
    return bounds;
}

void UFluidBoundingVolumeComponent::GetExternalForce() {
    UWorld* World = GetWorld();
    if (!World || !Simulation) return;

    const FTransform& BoundsTransform = Bounds->GetComponentTransform();
    const double MaxScale = FMath::Max(BoundsTransform.GetScale3D().GetAbsMax(), UE_KINDA_SMALL_NUMBER);

    for (TObjectIterator<UExternalForceComponent> It; It; ++It)
    {
        UExternalForceComponent* ForceComp = *It;
        if (!ForceComp || !ForceComp->GetWorld() || ForceComp->GetWorld() != World)
            continue;

        // Force object lives in the world: bring its position and radius into the unscaled local space.
        const FVector LocalPos = BoundsTransform.InverseTransformPosition(ForceComp->GetComponentLocation());
        Simulation->ApplyExternalForce(LocalPos, ForceComp->ForceAmplifier, ForceComp->Radius / MaxScale);
    }
}

void UFluidBoundingVolumeComponent::CollisionsCheck() {
    if (!Simulation) return;
    Simulation->ResolveColliders(GetLocalColliders());
}

TArray<FFluidCollider> UFluidBoundingVolumeComponent::GetLocalColliders() const
{
    TArray<FFluidCollider> Colliders;
    if (!Bounds || !GetWorld()) return Colliders;

    const FTransform& BoundsTransform = Bounds->GetComponentTransform();
    if (BoundsTransform.GetScale3D().GetAbsMin() < UE_KINDA_SMALL_NUMBER) return Colliders;
    // World -> unscaled local simulation space (exact for non-uniform scale + rotation).
    const FMatrix WorldToLocal = BoundsTransform.ToInverseMatrixWithScale();

    for (const FOverlapResult& Overlap : GetCollisionOverlaps())
    {
        UPrimitiveComponent* Comp = Overlap.GetComponent();
        if (!Comp) continue;

        FFluidCollider Collider;
        FMatrix ShapeToWorld;
        if (UBoxComponent* Box = Cast<UBoxComponent>(Comp))
        {
            if (Box->GetComponentScale().GetAbsMin() < UE_KINDA_SMALL_NUMBER) continue;
            Collider.Shape = EFluidColliderShape::Box;
            ShapeToWorld = Box->GetComponentTransform().ToMatrixWithScale();
            Collider.Extent = FVector3f(Box->GetUnscaledBoxExtent());
        }
        else if (USphereComponent* Sphere = Cast<USphereComponent>(Comp))
        {
            // Physics spheres are uniformly scaled (min axis scale), so build a unit sphere frame in world space.
            const float Radius = Sphere->GetScaledSphereRadius();
            if (Radius < UE_KINDA_SMALL_NUMBER) continue;
            Collider.Shape = EFluidColliderShape::Sphere;
            ShapeToWorld = FTransform(FQuat::Identity, Sphere->GetComponentLocation(), FVector(Radius)).ToMatrixWithScale();
        }
        else if (UCapsuleComponent* Capsule = Cast<UCapsuleComponent>(Comp))
        {
            // Capsule frame scaled by its world radius: radius 1, axis = local Z.
            const float Radius = Capsule->GetScaledCapsuleRadius();
            if (Radius < UE_KINDA_SMALL_NUMBER) continue;
            Collider.Shape = EFluidColliderShape::Capsule;
            ShapeToWorld = FTransform(Capsule->GetComponentQuat(), Capsule->GetComponentLocation(), FVector(Radius)).ToMatrixWithScale();
            Collider.Extent = FVector3f(Capsule->GetScaledCapsuleHalfHeight_WithoutHemisphere() / Radius, 0.f, 0.f);
        }
        else
        {
            // Complex shapes (static meshes) are not supported yet.
            continue;
        }

        const FMatrix ShapeToLocal = ShapeToWorld * WorldToLocal;
        Collider.ShapeToLocal = FMatrix44f(ShapeToLocal);
        Collider.LocalToShape = FMatrix44f(ShapeToLocal.Inverse());
        Colliders.Add(Collider);
    }
    return Colliders;
}

TArray<FOverlapResult> UFluidBoundingVolumeComponent::GetCollisionOverlaps() const {
    TArray<FOverlapResult> Overlaps;
    UWorld* World = GetWorld();
    if (!World || !Bounds) return Overlaps;

    FCollisionQueryParams Params;
    Params.AddIgnoredComponent(Bounds.Get());

    World->OverlapMultiByChannel(
        Overlaps,
        Bounds->GetComponentLocation(),
        Bounds->GetComponentQuat(),
        ECC_PhysicsBody,
        FCollisionShape::MakeBox(Bounds->GetScaledBoxExtent().GetAbs()),
        Params
    );
    return Overlaps;
}
