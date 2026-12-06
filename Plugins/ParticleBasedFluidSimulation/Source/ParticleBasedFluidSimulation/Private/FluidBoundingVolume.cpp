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
#include "Engine/Engine.h"

#if WITH_EDITOR
#include "Editor.h"
#include "Framework/Application/SlateApplication.h"
#include "Framework/Notifications/NotificationManager.h"
#include "Widgets/Notifications/SNotificationList.h"
#endif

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
}

void UFluidBoundingVolumeComponent::OnUnregister()
{
#if WITH_EDITOR
    FEditorDelegates::BeginPIE.Remove(BeginPIEHandle);
    FEditorDelegates::EndPIE.Remove(EndPIEHandle);
    BeginPIEHandle.Reset();
    EndPIEHandle.Reset();
#endif

    // Only release when this component really goes away (actor deleted, Blueprint construction script rerun on
    // a property edit). The GPU buffer component would otherwise outlive us and keep rendering stale fluid.
    // A plain re-register (native property edit) keeps the running fluid; PostEditChangeProperty regenerates
    // when a setting that needs new particles changed. World teardown unregisters the buffers by itself.
    const AActor* Owner = GetOwner();
    if (IsBeingDestroyed() || (Owner && Owner->IsActorBeingDestroyed()))
    {
        ReleaseGPUBuffersNow();
    }
    Super::OnUnregister();
}

void UFluidBoundingVolumeComponent::OnRegister()
{
    // Before Super: our subobjects register after us and attach to whatever AttachParent says.
    FixSubobjectAttachment();
    Super::OnRegister();
    UpdateVolumeBounds();
    UpdateTotalParticles();

    if (IsTemplate()) return;

    // Buffers were unregistered behind our back (level streaming, world cleanup): start again.
    if (State == EAtlasVolumeState::SIMULATE && !HasRegisteredGPUBuffers())
    {
        State = EAtlasVolumeState::EMPTY;
    }
    // Blueprint actors register this component TWICE when they are constructed (editor property edit, World
    // Partition load, PIE of a World Partition map): first with the Blueprint defaults, then again after the
    // per-instance values were applied. Respawn whenever the values differ from the ones the particles were made
    // with, otherwise the GPU buffers keep the Blueprint default particle count.
    SyncParticlesWithProperties();
    // GPU fluid is the default: create the buffers right away, also in the level editor, so a freshly placed
    // volume shows raymarched fluid without pressing "Regenerate Fluid".
    RequestGPUBuffers();

#if WITH_EDITOR
    UWorld* World = GetWorld();
    if (World && World->WorldType == EWorldType::Editor && !BeginPIEHandle.IsValid())
    {
        BeginPIEHandle = FEditorDelegates::BeginPIE.AddUObject(this, &UFluidBoundingVolumeComponent::OnBeginPIE);
        EndPIEHandle = FEditorDelegates::EndPIE.AddUObject(this, &UFluidBoundingVolumeComponent::OnEndPIE);
    }
#endif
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
    RegenerateFluid();
}

void UFluidBoundingVolumeComponent::RemoveParticleBuffers()
{
    ReleaseGPUBuffersNow();
}

void UFluidBoundingVolumeComponent::RegenerateFluid()
{
    ReleaseGPUBuffersNow();
    UpdateVolumeBounds();
    InitializeParticles();
    RequestGPUBuffers();
}

UFluidBoundingVolumeComponent::FSpawnParams UFluidBoundingVolumeComponent::GetSpawnParams() const
{
    FSpawnParams Params;
    Params.Counts = FIntVector(NumParticlesX, NumParticlesY, NumParticlesZ);
    Params.BoxExtents = BoxExtents;
    Params.SpawnBoxExtents = SpawnBoxExtents;
    Params.SpawnBoxOffset = SpawnBoxOffset;
    return Params;
}

void UFluidBoundingVolumeComponent::SyncParticlesWithProperties()
{
    if (Simulation) Simulation->ApplySettings(Settings);
    if (IsInitialized && SpawnedWith == GetSpawnParams()) return;

    // Buffers made from the old particles must go: GPU buffers are sized and filled once, at generation.
    if (State == EAtlasVolumeState::SIMULATE)
    {
        ReleaseGPUBuffersNow();
    }
    UpdateVolumeBounds();
    InitializeParticles(); // a pending GENERATE picks up these particles
    RequestGPUBuffers();
}

void UFluidBoundingVolumeComponent::ReleaseGPUBuffersNow()
{
    // The GPU buffer components (UParticleBuffers, ShaderInterface module) are created by FFluidExtention with this
    // component as Outer and attached to it. This module cannot name that class, so find them by Outer.
    // Unregistering releases their GPU resources on the render thread and stops them from rendering.
    TArray<USceneComponent*> Children(GetAttachChildren());
    for (USceneComponent* Child : Children)
    {
        if (!Child || Child->GetOuter() != this || Child->IsDefaultSubobject()) continue;
        if (Child->IsRegistered())
        {
            Child->UnregisterComponent();
        }
        // No Modify: runtime-only objects must not mark the level dirty.
        Child->DetachFromComponent(FDetachmentTransformRules(EDetachmentRule::KeepRelative, /*bInCallModify*/ false));
    }
    State = EAtlasVolumeState::EMPTY;
}

bool UFluidBoundingVolumeComponent::HasRegisteredGPUBuffers() const
{
    for (const USceneComponent* Child : GetAttachChildren())
    {
        if (Child && Child->GetOuter() == this && !Child->IsDefaultSubobject() && Child->IsRegistered()) return true;
    }
    return false;
}

void UFluidBoundingVolumeComponent::RequestGPUBuffers(bool bIgnorePlayingInEditor)
{
    if (IsTemplate() || !IsRegistered() || State != EAtlasVolumeState::EMPTY) return;
    UWorld* World = GetWorld();
    if (!World) return;

    // Only worlds that are actually shown: not Blueprint editor previews, thumbnails, etc.
    const bool bGameWorld = World->WorldType == EWorldType::Game || World->WorldType == EWorldType::PIE;
    bool bEditorWorld = World->WorldType == EWorldType::Editor;
#if WITH_EDITOR
    // While playing in the editor only the PIE world shows fluid (see OnBeginPIE).
    if (bEditorWorld && !bIgnorePlayingInEditor && GEditor && GEditor->PlayWorld)
    {
        bEditorWorld = false;
    }
#endif
    if (!bGameWorld && !bEditorWorld) return;

    if (!CheckParticleCount(/*bReport*/ true)) return;
    State = EAtlasVolumeState::GENERATE;
}

bool UFluidBoundingVolumeComponent::CheckParticleCount(bool bReport) const
{
    const int64 Total = int64(NumParticlesX) * int64(NumParticlesY) * int64(NumParticlesZ);
    if (NumParticlesX >= 1 && NumParticlesY >= 1 && NumParticlesZ >= 1 && Total <= MaxGPUParticles)
    {
        return true;
    }
    if (bReport)
    {
        const FString Name = GetOwner() ? GetOwner()->GetActorNameOrLabel() : GetName();
        const FString Message = FString::Printf(
            TEXT("Atlas: %s has %lld particles (%d x %d x %d), allowed is 1 - %d. Fluid not generated: lower Num Particles X/Y/Z."),
            *Name, Total, NumParticlesX, NumParticlesY, NumParticlesZ, MaxGPUParticles);
        UE_LOG(LogTemp, Warning, TEXT("%s"), *Message);
        if (GEngine)
        {
            GEngine->AddOnScreenDebugMessage(-1, 10.f, FColor::Orange, Message);
        }
#if WITH_EDITOR
        if (GIsEditor && FSlateApplication::IsInitialized())
        {
            FNotificationInfo Info(FText::FromString(Message));
            Info.ExpireDuration = 8.f;
            FSlateNotificationManager::Get().AddNotification(Info);
        }
#endif
    }
    return false;
}

void UFluidBoundingVolumeComponent::UpdateTotalParticles()
{
    const int64 Total = int64(FMath::Max(NumParticlesX, 0)) * int64(FMath::Max(NumParticlesY, 0)) * int64(FMath::Max(NumParticlesZ, 0));
    TotalParticles = static_cast<int32>(FMath::Min<int64>(Total, MAX_int32));
}

void UFluidBoundingVolumeComponent::UpdateDebugSpheres()
{
    if (RunCPU)
    {
        UpdateInstances();
        UpdateMaterials();
    }
    else if (ParticleMesh && ParticleMesh->GetInstanceCount() > 0)
    {
        ParticleMesh->ClearInstances();
    }
}

#if WITH_EDITOR
void UFluidBoundingVolumeComponent::OnBeginPIE(const bool bIsSimulating)
{
    ReleaseGPUBuffersNow();
}

void UFluidBoundingVolumeComponent::OnEndPIE(const bool bIsSimulating)
{
    RequestGPUBuffers(/*bIgnorePlayingInEditor*/ true);
}
#endif

void UFluidBoundingVolumeComponent::InitializeParticles()
{
    Particles.Empty();
    UpdateTotalParticles();
    IsInitialized = true;
    SpawnedWith = GetSpawnParams();
    // Too many particles: spawn none (the GPU buffers are refused too, with a warning in RequestGPUBuffers).
    const bool bValidCount = CheckParticleCount(/*bReport*/ false);
    if (bValidCount)
    {
        Particles.Reserve(TotalParticles);
    }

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

    for (int x = 0; bValidCount && x < NumParticlesX; x++)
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
    Simulation->ApplySettings(Settings);
	Simulation->InitializeParticles(Particles, LocalMin, LocalMax);

    // Target Density is absolute (particles per cubic unit). Far above what the spawned particles have, the pressure
    // never pushes back and the fluid is squeezed into a flat, clumpy layer. Warn once per spawn.
    const double SpawnVolume = 8.0 * SpawnExtent.X * SpawnExtent.Y * SpawnExtent.Z;
    if (Particles.Num() > 0 && SpawnVolume > UE_SMALL_NUMBER)
    {
        const double SpawnDensity = Particles.Num() / SpawnVolume;
        if (Settings.TargetDensity > 4.0 * SpawnDensity)
        {
            UE_LOG(LogTemp, Warning, TEXT("Atlas: %s: Target Density %.3f is %.0fx the density of the spawned particles (%.3f per cubic unit). The fluid will be squeezed into a dense, clumpy layer. Lower Target Density (about %.2f) or spawn the particles closer together."),
                *GetPathName(), Settings.TargetDensity, Settings.TargetDensity / SpawnDensity, SpawnDensity, SpawnDensity);
        }
    }

    // Debug spheres only when the CPU debug option is on (thousands of instances are slow to create in the editor).
    // The GPU fluid takes its initial positions from Simulation, independent of RunCPU.
    UpdateDebugSpheres();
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

    // Values may have been changed after registration (construction script, spawn parameters).
    SyncParticlesWithProperties();
    if (Simulation){
        Simulation->ApplySettings(Settings);
    }
    RequestGPUBuffers();
}

// Called every frame
void UFluidBoundingVolumeComponent::TickComponent(float DeltaTime, ELevelTick TickType, FActorComponentTickFunction* ThisTickFunction)
{
    Super::TickComponent(DeltaTime, TickType, ThisTickFunction);

    if (!RunCPU)
    {
        // Debug option switched off at runtime (details panel during PIE, Blueprint): remove the spheres.
        if (ParticleMesh && ParticleMesh->GetInstanceCount() > 0)
        {
            ParticleMesh->ClearInstances();
        }
        TotalTime = 0.f;
        return;
    }

	TotalTime += DeltaTime;
    if (Simulation)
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
    UpdateTotalParticles();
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
    const FName PropertyName = PropertyChangedEvent.GetPropertyName();
    const FName MemberName = PropertyChangedEvent.GetMemberPropertyName();
    const bool bInteractive = PropertyChangedEvent.ChangeType == EPropertyChangeType::Interactive;

    int32* EditedAxis = nullptr;
    if (MemberName == GET_MEMBER_NAME_CHECKED(UFluidBoundingVolumeComponent, NumParticlesX)) EditedAxis = &NumParticlesX;
    if (MemberName == GET_MEMBER_NAME_CHECKED(UFluidBoundingVolumeComponent, NumParticlesY)) EditedAxis = &NumParticlesY;
    if (MemberName == GET_MEMBER_NAME_CHECKED(UFluidBoundingVolumeComponent, NumParticlesZ)) EditedAxis = &NumParticlesZ;

    // Clamp BEFORE Super: for a Blueprint actor instance, Super reruns the construction script, which copies
    // this component's values into a brand-new component and destroys this one.
    if (EditedAxis)
    {
        // Keep X * Y * Z within the GPU limit: lower the axis that was just edited.
        const int64 Total = int64(NumParticlesX) * int64(NumParticlesY) * int64(NumParticlesZ);
        if (Total > MaxGPUParticles)
        {
            const int32 Requested = *EditedAxis;
            const int64 Others = FMath::Max<int64>(1, Total / FMath::Max(Requested, 1));
            *EditedAxis = static_cast<int32>(FMath::Max<int64>(1, MaxGPUParticles / Others));

            const FString Message = FString::Printf(
                TEXT("Atlas: %lld particles is above the GPU limit of %d. %s lowered from %d to %d (total now %lld)."),
                Total, MaxGPUParticles, *MemberName.ToString(), Requested, *EditedAxis,
                int64(NumParticlesX) * int64(NumParticlesY) * int64(NumParticlesZ));
            UE_LOG(LogTemp, Warning, TEXT("%s"), *Message);
            if (!bInteractive)
            {
                FNotificationInfo Info(FText::FromString(Message));
                Info.ExpireDuration = 6.f;
                FSlateNotificationManager::Get().AddNotification(Info);
            }
        }
        UpdateTotalParticles();
    }

    // Native component: Super re-registers it (OnRegister respawns if the spawn values changed).
    // Blueprint instance: Super replaces this component by a new one, whose OnRegister does the same.
    Super::PostEditChangeProperty(PropertyChangedEvent);

    // This component was replaced (construction script rerun): nothing more to do here.
    if (!IsValid(this) || !IsRegistered()) return;

    if (bInteractive) return; // wait until the slider is released before respawning

    if (EditedAxis ||
        MemberName == GET_MEMBER_NAME_CHECKED(UFluidBoundingVolumeComponent, BoxExtents) ||
        MemberName == GET_MEMBER_NAME_CHECKED(UFluidBoundingVolumeComponent, SpawnBoxExtents) ||
        MemberName == GET_MEMBER_NAME_CHECKED(UFluidBoundingVolumeComponent, SpawnBoxOffset))
    {
        // Particle count/positions depend on these (no-op if OnRegister already respawned).
        SyncParticlesWithProperties();
    }
    else if (MemberName == GET_MEMBER_NAME_CHECKED(UFluidBoundingVolumeComponent, Settings))
    {
        // GPU settings are pushed every frame (MakeGPUSettings); the CPU debug solver needs them copied.
        if (Simulation) Simulation->ApplySettings(Settings);
    }
    else if (PropertyName == GET_MEMBER_NAME_CHECKED(UFluidBoundingVolumeComponent, RunCPU) ||
             PropertyName == GET_MEMBER_NAME_CHECKED(UFluidBoundingVolumeComponent, ParticleSize))
    {
        // Show/hide the CPU debug spheres right away (also during PIE).
        if (Simulation) Simulation->ApplySettings(Settings);
        UpdateDebugSpheres();
    }
}

void UFluidBoundingVolumeComponent::PostEditUndo()
{
    Super::PostEditUndo();
    if (IsValid(this) && IsRegistered() && !IsTemplate())
    {
        UpdateTotalParticles();
        RegenerateFluid();
    }
}
#endif


uint32 UFluidBoundingVolumeComponent::GetNumParticles()
{
    return CheckParticleCount(false) ? static_cast<uint32>(NumParticlesX * NumParticlesY * NumParticlesZ) : 0u;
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
