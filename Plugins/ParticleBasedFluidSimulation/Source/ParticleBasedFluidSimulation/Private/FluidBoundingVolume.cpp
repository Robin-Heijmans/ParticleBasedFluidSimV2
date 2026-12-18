// Fill out your copyright notice in the Description page of Project Settings.


#include "FluidBoundingVolume.h"
#include "Components/BoxComponent.h"
#include "Components/SphereComponent.h"
#include "Components/CapsuleComponent.h"
#include "Components/InstancedStaticMeshComponent.h"
#include "Components/PointLightComponent.h"

#include "PhysicsEngine/BodyInstance.h"

#include "Engine/TextureRenderTarget2D.h"
#include "Kismet/KismetRenderingLibrary.h"
#include "Kismet/GameplayStatics.h"
#include "SceneView.h"
#include "Engine/World.h"
#include "ExternalForceObject.h"
#include "FluidEmitterComponent.h"
#include "FluidSinkComponent.h"
#include "Engine/OverlapResult.h"
#include "Engine/Engine.h"
#include "Serialization/CustomVersion.h"
#include "TimerManager.h"

#if WITH_EDITOR
#include "Editor.h"
#include "Framework/Application/SlateApplication.h"
#include "Framework/Notifications/NotificationManager.h"
#include "Widgets/Notifications/SNotificationList.h"
#endif

// Version of the saved data of UFluidBoundingVolumeComponent. Lets PostLoad tell volumes saved before the preset system
// (M4) from newer ones: an old volume has no stored Preset, so it would otherwise get the new default (Water) and
// have its hand-tuned values overwritten.
struct FFluidVolumeCustomVersion
{
	enum Type
	{
		BeforeCustomVersion = 0,
		// M4 (B-012/B-033): FFluidLookSettings / FFluidRenderQualitySettings, Preset + PresetAsset.
		LookSettingsAndPresets = 1,
		// B-050: Spawn Box Sizing. Volumes saved before it keep Manual (the new class default Auto Size is for new volumes).
		SpawnBoxSizingOption = 2,

		VersionPlusOne,
		LatestVersion = VersionPlusOne - 1
	};
	static const FGuid GUID;
};
const FGuid FFluidVolumeCustomVersion::GUID(0x6A1C2E4B, 0x3F8D4A57, 0x9B0E71C2, 0xD45A8F13);
static FCustomVersionRegistration GRegisterFluidVolumeCustomVersion(FFluidVolumeCustomVersion::GUID, FFluidVolumeCustomVersion::LatestVersion, TEXT("AtlasFluidVolumeVer"));

// Sets default values
UFluidBoundingVolumeComponent::UFluidBoundingVolumeComponent()
{
 	// Set this actor to call Tick() every frame.  You can turn this off to improve performance if you don't need it.
	PrimaryComponentTick.bCanEverTick = true;
	// B-044: OnUpdateTransform follows actor scale changes (Scale Mode Extend Area), also in the editor world (no tick there).
	bWantsOnUpdateTransform = true;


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
    if (GEditor && ScaleRespawnTimer.IsValid())
    {
        GEditor->GetTimerManager()->ClearTimer(ScaleRespawnTimer);
    }
#endif

    // Only release when this component really goes away (actor deleted, Blueprint construction script rerun on
    // a property edit). A plain re-register (native property edit) keeps the running fluid; PostEditChangeProperty
    // regenerates when a setting that needs new particles changed. FFluidExtention also releases the buffers of
    // unregistered / destroyed volumes and of worlds that are cleaned up, so this is only the fast path.
    const AActor* Owner = GetOwner();
    if (IsBeingDestroyed() || (Owner && Owner->IsActorBeingDestroyed()))
    {
        ReleaseGPUBuffersNow();
    }
    // B-036: the glow light is a transient helper; OnRegister makes a new one.
    DestroyGlowLight();
    Super::OnUnregister();
}

void UFluidBoundingVolumeComponent::OnRegister()
{
    // Before Super: our subobjects register after us and attach to whatever AttachParent says.
    FixSubobjectAttachment();
    Super::OnRegister();
    // B-047: a volume added at runtime registers its own child components (the actor only does that for components it
    // registers itself, at load / spawn / construction).
    RegisterOwnedChildren();
    UpdateVolumeBounds();
    UpdateTotalParticles();

    if (IsTemplate()) return;

    // (If the GPU buffers were dropped while we were unregistered, FFluidExtention recreates them for a volume
    // that is still in SIMULATE.)
    // Blueprint actors register this component TWICE when they are constructed (editor property edit, World
    // Partition load, PIE of a World Partition map): first with the Blueprint defaults, then again after the
    // per-instance values were applied. Respawn whenever the values differ from the ones the particles were made
    // with, otherwise the GPU buffers keep the Blueprint default particle count.
    SyncParticlesWithProperties();
    // GPU fluid is the default: create the buffers right away, also in the level editor, so a freshly placed
    // volume shows raymarched fluid without pressing "Regenerate Fluid".
    RequestGPUBuffers();
    UpdateGlowLight();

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
    // B-059: a Blueprint template can pass on pointers to the class default object's helpers (subobject instancing only
    // replaces references the template owns). Use our own subobjects, and never attach one we do not own: the CDO would
    // keep the whole level alive ("World Memory Leaks" fatal error on map switch).
    if (Bounds && Bounds->GetOuter() != this) Bounds = FindObjectFast<UBoxComponent>(this, TEXT("Bounds"));
    if (SpawnParticlesBounds && SpawnParticlesBounds->GetOuter() != this) SpawnParticlesBounds = FindObjectFast<UBoxComponent>(this, TEXT("SpawnParticleBounds"));
    if (ParticleMesh && ParticleMesh->GetOuter() != this) ParticleMesh = FindObjectFast<UInstancedStaticMeshComponent>(this, TEXT("ParticleMesh"));
    for (USceneComponent* Child : { static_cast<USceneComponent*>(Bounds), static_cast<USceneComponent*>(SpawnParticlesBounds), static_cast<USceneComponent*>(ParticleMesh) })
    {
        if (!Child || Child->GetOuter() != this || Child->IsTemplate() || Child->GetAttachParent() == this) continue;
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

void UFluidBoundingVolumeComponent::RegisterOwnedChildren()
{
    if (IsTemplate()) return;
    UWorld* World = GetWorld();
    if (!World) return;
    // While the actor registers all its components (level load, spawn, construction script) it registers these as well,
    // right after us. Only a volume added later (Blueprint "Add Component" during play, NewObject + RegisterComponent)
    // is registered on its own: then Bounds would stay unregistered, keep an identity world transform (the world origin)
    // and every emitter / sink / force / collider would be matched against the wrong box.
    const AActor* Owner = GetOwner();
    if (Owner && !Owner->HasActorRegisteredAllComponents()) return;
    for (USceneComponent* Child : { static_cast<USceneComponent*>(Bounds), static_cast<USceneComponent*>(SpawnParticlesBounds), static_cast<USceneComponent*>(ParticleMesh) })
    {
        if (!IsValid(Child) || Child->IsRegistered() || !Child->bAutoRegister || Child->GetOwner() != Owner) continue;
        Child->RegisterComponentWithWorld(World);
        UE_LOG(LogTemp, Verbose, TEXT("Atlas: %s: registered child component %s (volume added at runtime)."), *GetPathName(), *Child->GetName());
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
    Params.SimScale = GetSimulationScale();
    Params.PoolSize = MaxParticles;
    Params.bEmpty = bStartEmpty;
    return Params;
}

bool UFluidBoundingVolumeComponent::GetPresetResult(FFluidSimSettings& OutSettings, FFluidLookSettings& OutLook) const
{
    FFluidSimSettings PresetSettings;
    FFluidLookSettings PresetLook;
    if (PresetAsset)
    {
        PresetSettings = PresetAsset->Simulation;
        PresetLook = PresetAsset->Look;
    }
    else if (!UFluidPreset::GetBuiltIn(Preset, PresetSettings, PresetLook))
    {
        return false; // Custom
    }

    OutSettings = Settings;
    OutSettings.CopyLiquidValuesFrom(PresetSettings);
    // The viscous damping rate is about ViscosityStrength * TargetDensity per second. The preset's viscosity is meant
    // for the preset's Target Density; scale it so the liquid is just as thick at this volume's Target Density (which a
    // preset does not change). Same Target Density = unchanged value.
    if (Settings.TargetDensity != PresetSettings.TargetDensity)
    {
        OutSettings.ViscosityStrength = PresetSettings.ViscosityStrength * PresetSettings.TargetDensity
            / FMath::Max(Settings.TargetDensity, UE_KINDA_SMALL_NUMBER);
    }
    OutLook = PresetLook;
    return true;
}

bool UFluidBoundingVolumeComponent::ApplyPresetValues()
{
    FFluidSimSettings NewSettings;
    FFluidLookSettings NewLook;
    if (!GetPresetResult(NewSettings, NewLook)) return false;
    Settings = NewSettings;
    Look = NewLook;
    return true;
}

bool UFluidBoundingVolumeComponent::MatchesPreset() const
{
    FFluidSimSettings PresetSettings;
    FFluidLookSettings PresetLook;
    if (!GetPresetResult(PresetSettings, PresetLook)) return true; // Custom matches anything
    return Settings.LiquidValuesEqual(PresetSettings) && Look == PresetLook;
}

void UFluidBoundingVolumeComponent::OnFluidValuesChanged()
{
    // GPU: MakeGPUSettings reads Settings/Look every frame (a Surface Smoothing change rebuilds the density map).
    // CPU debug solver: copy the settings.
    if (Simulation) Simulation->ApplySettings(Settings);
    // B-036: the glow light follows Look (Glow Light Intensity, Emissive Color).
    UpdateGlowLight();
}

void UFluidBoundingVolumeComponent::UpdateGlowLight()
{
    UWorld* World = GetWorld();
    const bool bGlows = (Look.ShadingModel == EFluidShadingModel::Emissive || Look.ShadingModel == EFluidShadingModel::Metal) && Look.GlowLightStrength > 0.f && Look.EmissiveIntensity > 0.f;
    if (IsTemplate() || !IsRegistered() || !World || !Bounds || !bGlows)
    {
        DestroyGlowLight();
        return;
    }

    if (!IsValid(GlowLight))
    {
        // Transient: never saved or duplicated (PIE makes its own in OnRegister), not listed in the details panel.
        // Deliberately NOT owned by our actor (outer = the level): fluid volume actors are usually Hidden In Game, and an
        // owned light would be hidden with them. It is attached to Bounds, so it still moves with the volume, and this
        // component destroys it in OnUnregister.
        UObject* Outer = GetComponentLevel() ? static_cast<UObject*>(GetComponentLevel()) : static_cast<UObject*>(World);
        GlowLight = NewObject<UPointLightComponent>(Outer, NAME_None, RF_Transient | RF_TextExportTransient | RF_DuplicateTransient);
        GlowLight->SetMobility(EComponentMobility::Movable);
        GlowLight->SetupAttachment(Bounds);
        GlowLight->SetIntensityUnits(ELightUnits::Candelas);
        GlowLight->SetCastShadows(true);
        GlowLight->RegisterComponentWithWorld(World);
        UE_LOG(LogTemp, Log, TEXT("Atlas: %s: glow light created."), *GetPathName());
    }

    // In the lower half of the box (where the fluid settles), not on the floor (no hot spot under it). Bounds' space is
    // the unscaled local space, so the offset scales with the actor.
    const FVector Extent = Bounds->GetUnscaledBoxExtent();
    GlowLight->SetRelativeLocation(FVector(0.0, 0.0, -0.5 * Extent.Z));
    const FVector WorldExtent = Extent * Bounds->GetComponentScale().GetAbs();
    GlowLight->SetAttenuationRadius(static_cast<float>(FMath::Max(WorldExtent.GetMax() * 4.0, 100.0)));
    GlowLight->SetSourceRadius(static_cast<float>(WorldExtent.GetMin() * 0.5));
    // Luminous intensity of a glowing patch ~ luminance (nits) * area (m^2). Strength 1 = the volume's floor covered with
    // this glow, where crust and cooler lava average about a quarter of the hottest glow. Scales with the actor size, so a
    // small test volume does not flood the scene with light and a big lava lake lights a whole valley.
    constexpr double AverageGlowFraction = 0.25;
    const double FloorAreaM2 = 4.0 * WorldExtent.X * WorldExtent.Y * 1e-4; // cm^2 -> m^2
    GlowLight->SetIntensity(static_cast<float>(Look.GlowLightStrength * Look.EmissiveIntensity * AverageGlowFraction * FloorAreaM2));
    FLinearColor Color = Look.EmissiveColor;
    Color.A = 1.f;
    const float MaxChannel = FMath::Max3(Color.R, Color.G, Color.B);
    GlowLight->SetLightColor(MaxChannel > UE_KINDA_SMALL_NUMBER ? Color / MaxChannel : FLinearColor::White, /*bSRGB*/ false);
}

void UFluidBoundingVolumeComponent::DestroyGlowLight()
{
    if (IsValid(GlowLight))
    {
        GlowLight->DestroyComponent();
    }
    GlowLight = nullptr;
}

void UFluidBoundingVolumeComponent::ApplyPreset()
{
    if (Preset == EFluidPresetType::Custom && !PresetAsset)
    {
        UE_LOG(LogTemp, Log, TEXT("Atlas: %s: Preset is Custom, nothing to apply. Pick Water, Honey or Lava, or set a Preset Asset."), *GetPathName());
        return;
    }
    Modify();
    ApplyPresetValues();
    OnFluidValuesChanged();
}

void UFluidBoundingVolumeComponent::SetPreset(EFluidPresetType NewPreset)
{
    Modify();
    Preset = NewPreset;
    PresetAsset = nullptr;
    ApplyPresetValues(); // Custom: keeps the values
    OnFluidValuesChanged();
}

void UFluidBoundingVolumeComponent::SetPresetAsset(UFluidPreset* NewPresetAsset)
{
    Modify();
    PresetAsset = NewPresetAsset;
    ApplyPresetValues(); // None: back to the built-in Preset (Custom keeps the values)
    OnFluidValuesChanged();
}

void UFluidBoundingVolumeComponent::RefreshFromPreset()
{
    if (ApplyPresetValues())
    {
        OnFluidValuesChanged();
    }
}

FVector UFluidBoundingVolumeComponent::GetLocalGravity() const
{
    return WorldToLocalAcceleration(Settings.Gravity);
}

FVector UFluidBoundingVolumeComponent::WorldToLocalAcceleration(const FVector& WorldAcceleration) const
{
    if (!Bounds) return WorldAcceleration;
    const FTransform& BoundsTransform = Bounds->GetComponentTransform();
    if (bScaleGravityWithVolume && BoundsTransform.GetScale3D().GetAbsMin() > UE_KINDA_SMALL_NUMBER)
    {
        // B-025: a world-space acceleration. Into the unscaled local space: un-rotate and divide by the
        // scale per axis (exact for non-uniform scale).
        return BoundsTransform.InverseTransformVector(WorldAcceleration);
    }
    // Default (space decision in BACKLOG.md): rotate into local space, do not scale the magnitude.
    return BoundsTransform.GetRotation().UnrotateVector(WorldAcceleration);
}

FVector UFluidBoundingVolumeComponent::GetSimulationScale() const
{
    if (ScaleMode != EFluidScaleMode::ExtendArea || IsTemplate())
    {
        return FVector::OneVector;
    }
    // Absolute per-axis world scale of this component (actor scale and any parent / own scale). Mirroring does not
    // change the box size. Kept above zero so a zero scale cannot make an empty box.
    return GetComponentTransform().GetScale3D().GetAbs().ComponentMax(FVector(1.e-3));
}

float UFluidBoundingVolumeComponent::GetRestSpacing() const
{
    return FMath::Pow(FMath::Max(Settings.TargetDensity, 1.e-6f), -1.f / 3.f);
}

bool UFluidBoundingVolumeComponent::ApplySpawnBoxSizing()
{
    if (SpawnBoxSizing == EFluidSpawnBoxSizing::Manual) return false;

    // Spawn Box Extents are in the units the simulation runs in, in both Scale Modes: unscaled local units in Scale
    // Everything, world units in Extend Area (where the simulation space has scale 1). The rest spacing is in the same
    // units, so the block is at rest density in both modes. The volume box in these units = Box Extents x the folded scale.
    const double Spacing = GetRestSpacing();
    const FVector VolumeHalf = (BoxExtents * GetSimulationScale()).ComponentMax(FVector(0.01));
    bool bChanged = false;

    if (SpawnBoxSizing == EFluidSpawnBoxSizing::AutoSize)
    {
        // Relative place of the spawn box in the room it can move in along an axis (-1 = against the low wall, 0 = centred,
        // 1 = against the high wall), with the same rule ApplyScaleModeToBoxes uses to place it (B-044): relative to the room
        // at scale 1 (Box Extents - spawn extent) when there is any, else to the room in the (scaled) box.
        const auto RelativePlace = [this, &VolumeHalf](int32 Axis, double Extent, double Offset)
        {
            const double RoomAtScale1 = BoxExtents[Axis] - Extent;
            const double Room = VolumeHalf[Axis] - Extent;
            double Place = RoomAtScale1 > UE_KINDA_SMALL_NUMBER ? Offset / RoomAtScale1
                : (Room > UE_KINDA_SMALL_NUMBER ? Offset / Room : (FMath::Abs(Offset) > UE_KINDA_SMALL_NUMBER ? FMath::Sign(Offset) : 0.0));
            return FMath::Clamp(Place, -1.0, 1.0);
        };
        const auto OffsetForPlace = [this, &VolumeHalf](int32 Axis, double Extent, double Place)
        {
            const double RoomAtScale1 = BoxExtents[Axis] - Extent;
            // No room at scale 1 (spawn box bigger than Box Extents, Extend Area scaled up): ApplyScaleModeToBoxes then
            // takes the offset in world units as it is.
            return RoomAtScale1 > UE_KINDA_SMALL_NUMBER ? Place * RoomAtScale1 : Place * FMath::Max(VolumeHalf[Axis] - Extent, 0.0);
        };

        const FIntVector Counts(NumParticlesX, NumParticlesY, NumParticlesZ);
        FVector NewExtent = SpawnBoxExtents;
        FVector NewOffset = SpawnBoxOffset;
        bool bClampedToVolume = false;
        for (int32 Axis = 0; Axis < 3; ++Axis)
        {
            // Spawn grid: Count cells of 2 * Extent / Count each, so Extent = Count * Spacing / 2 is exactly one rest spacing apart.
            const double Wanted = 0.5 * double(FMath::Max(Counts[Axis], 1)) * Spacing;
            double Extent = FMath::Min(Wanted, VolumeHalf[Axis]);
            bClampedToVolume |= Wanted > VolumeHalf[Axis] + 1.e-3;
            Extent = FMath::Max(Extent, 0.01);
            if (FMath::Abs(Extent - SpawnBoxExtents[Axis]) > 1.e-4)
            {
                NewOffset[Axis] = OffsetForPlace(Axis, Extent, RelativePlace(Axis, SpawnBoxExtents[Axis], SpawnBoxOffset[Axis]));
                NewExtent[Axis] = Extent;
            }
        }
        if (!NewExtent.Equals(SpawnBoxExtents, 1.e-4) || !NewOffset.Equals(SpawnBoxOffset, 1.e-4))
        {
            SpawnBoxExtents = NewExtent;
            SpawnBoxOffset = NewOffset;
            bChanged = true;
            if (bClampedToVolume && !IsTemplate())
            {
                UE_LOG(LogTemp, Warning, TEXT("Atlas: %s: Auto Size Spawn Box: %d x %d x %d particles at rest spacing %.2f do not fit in the volume box, the spawn box is clamped to the box (the block starts denser than at rest). Lower Num Particles X/Y/Z or make the box bigger."),
                    *GetPathName(), Counts.X, Counts.Y, Counts.Z, Spacing);
            }
        }
    }
    else // FillSpawnBox
    {
        // Fill the part of the spawn box that is inside the volume at rest density.
        FIntVector Counts;
        for (int32 Axis = 0; Axis < 3; ++Axis)
        {
            const double Inside = FMath::Min(double(SpawnBoxExtents[Axis]), VolumeHalf[Axis]);
            Counts[Axis] = FMath::Clamp(FMath::RoundToInt(2.0 * Inside / Spacing), 1, MaxGPUParticles);
        }
        int64 Total = int64(Counts.X) * Counts.Y * Counts.Z;
        if (Total > MaxGPUParticles)
        {
            // Too many for the GPU: fewer particles on every axis (the block is then sparser than at rest).
            const double Factor = FMath::Pow(double(MaxGPUParticles) / double(Total), 1.0 / 3.0);
            for (int32 Axis = 0; Axis < 3; ++Axis) Counts[Axis] = FMath::Max(1, FMath::FloorToInt(Counts[Axis] * Factor));
            while ((Total = int64(Counts.X) * Counts.Y * Counts.Z) > MaxGPUParticles)
            {
                const int32 Largest = Counts.X >= Counts.Y && Counts.X >= Counts.Z ? 0 : (Counts.Y >= Counts.Z ? 1 : 2);
                Counts[Largest] = FMath::Max(1, Counts[Largest] - 1);
            }
            if (!IsTemplate())
            {
                UE_LOG(LogTemp, Warning, TEXT("Atlas: %s: Fill Spawn Box: the spawn box needs more than %d particles at rest density, using %d x %d x %d (sparser than at rest). Make the spawn box smaller or lower Target Density."),
                    *GetPathName(), MaxGPUParticles, Counts.X, Counts.Y, Counts.Z);
            }
        }
        if (Counts != FIntVector(NumParticlesX, NumParticlesY, NumParticlesZ))
        {
            NumParticlesX = Counts.X;
            NumParticlesY = Counts.Y;
            NumParticlesZ = Counts.Z;
            UpdateTotalParticles();
            bChanged = true;
        }
    }
    return bChanged;
}

bool UFluidBoundingVolumeComponent::ApplyScaleModeToBoxes()
{
    if (!Bounds || !SpawnParticlesBounds) return false;
    // B-050: Spawn Box Sizing first (the spawn box extents / particle counts may depend on the box size and the scale).
    bool bChanged = ApplySpawnBoxSizing();

    // B-044 Extend Area: both boxes ignore the parent's scale (absolute scale; their location still follows it), and
    // the scale is folded into their extents instead. So the simulation space (= Bounds' space) stays unscaled in the
    // world: particle size, smoothing radius, gravity, colliders, forces and the renderer all work in world units, and
    // everything that reads Bounds (MakeGPUSettings, CPU solver, colliders, forces, glow light) needs no special case.
    const bool bExtend = ScaleMode == EFluidScaleMode::ExtendArea;
    for (UBoxComponent* Box : { Bounds.Get(), SpawnParticlesBounds.Get() })
    {
        if (Box->IsUsingAbsoluteScale() != bExtend)
        {
            Box->SetAbsolute(Box->IsUsingAbsoluteLocation(), Box->IsUsingAbsoluteRotation(), bExtend);
            bChanged = true;
        }
    }

    const FVector SimScale = GetSimulationScale();
    const FVector SimExtent = BoxExtents * SimScale;
    if (!Bounds->GetUnscaledBoxExtent().Equals(SimExtent, 1.e-3))
    {
        Bounds->SetBoxExtent(SimExtent, false);
        bChanged = true;
    }
    // Spawn box. Scale Everything: SpawnBoxOffset is a relative location and the extent is unscaled; the parent's scale
    // applies to both, like to the whole fluid.
    // Extend Area: the spawn box keeps its world size (Spawn Box Extents in world units; the box has absolute scale) so
    // scaling the volume only adds room, not fluid. Its position keeps the same RELATIVE place in the room it can move in
    // along each axis (box extent minus spawn extent): a centred spawn box stays centred, one resting on the floor or
    // against a wall stays there, one halfway between centre and floor stays halfway. At scale 1 this is Spawn Box Offset.
    FVector SpawnLocation = SpawnBoxOffset;
    if (bExtend && !IsTemplate())
    {
        const FVector WorldScale = GetComponentTransform().GetScale3D();
        for (int32 Axis = 0; Axis < 3; ++Axis)
        {
            const double RoomAtScale1 = BoxExtents[Axis] - SpawnBoxExtents[Axis];
            const double Room = FMath::Max(SimExtent[Axis] - SpawnBoxExtents[Axis], 0.0);
            // A spawn box as big as the volume (no room) keeps its offset in world units.
            const double WorldOffset = RoomAtScale1 > UE_KINDA_SMALL_NUMBER ? SpawnBoxOffset[Axis] * Room / RoomAtScale1 : SpawnBoxOffset[Axis];
            // The relative location is still multiplied by this component's (signed) world scale; undo that.
            const double ParentScale = FMath::Abs(WorldScale[Axis]) > UE_KINDA_SMALL_NUMBER ? WorldScale[Axis] : 1.0;
            SpawnLocation[Axis] = WorldOffset / ParentScale;
        }
    }
    if (!SpawnParticlesBounds->GetRelativeLocation().Equals(SpawnLocation, 1.e-3))
    {
        SpawnParticlesBounds->SetRelativeLocation(SpawnLocation);
        bChanged = true;
    }
    const FVector SpawnExtent = SpawnBoxExtents;
    if (!SpawnParticlesBounds->GetUnscaledBoxExtent().Equals(SpawnExtent, 1.e-3))
    {
        SpawnParticlesBounds->SetBoxExtent(SpawnExtent, false);
        bChanged = true;
    }
    return bChanged;
}

FTransform UFluidBoundingVolumeComponent::GetSimRelativeTransform(const USceneComponent* Child) const
{
    FTransform Relative = Child->GetRelativeTransform();
    if (Child->IsUsingAbsoluteScale() && !IsTemplate())
    {
        // Absolute scale: the child's scale is its relative scale, but its relative location is still scaled by this
        // component's world scale. Express both in this component's unscaled space.
        Relative.SetTranslation(Relative.GetTranslation() * GetComponentTransform().GetScale3D());
    }
    return Relative;
}

void UFluidBoundingVolumeComponent::OnUpdateTransform(EUpdateTransformFlags UpdateTransformFlags, ETeleportType Teleport)
{
    Super::OnUpdateTransform(UpdateTransformFlags, Teleport);

    // B-044: only Extend Area depends on the scale. Moving/rotating changes nothing here (ApplyScaleModeToBoxes
    // returns false), so this is cheap.
    if (ScaleMode != EFluidScaleMode::ExtendArea || IsTemplate() || !IsRegistered()) return;
    if (!ApplyScaleModeToBoxes()) return;

    // The box follows the scale right away (GPU: LocalExtent is read every frame; CPU: the solver's walls).
    if (Simulation)
    {
        FVector LocalMax = Bounds->GetUnscaledBoxExtent();
        FVector LocalMin = -LocalMax;
        Simulation->SetVolumeBounds(LocalMin, LocalMax);
    }
    UpdateGlowLight();

    // Respawn like an edit of Box/Spawn Box Extents does (M4). Game / PIE: TickComponent respawns on its next tick.
    // Editor world (no tick): shortly after the last scale change, so dragging the scale gizmo does not respawn on
    // every mouse move.
#if WITH_EDITOR
    UWorld* World = GetWorld();
    if (IsInitialized && GEditor && World && World->WorldType == EWorldType::Editor && !(SpawnedWith == GetSpawnParams()))
    {
        GEditor->GetTimerManager()->SetTimer(ScaleRespawnTimer, FTimerDelegate::CreateWeakLambda(this, [this]()
        {
            if (IsRegistered() && !IsTemplate())
            {
                SyncParticlesWithProperties();
            }
        }), 0.25f, false);
    }
#endif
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
    // The GPU buffers live on the render thread, owned by FFluidExtention (ShaderInterface module), keyed by this
    // component. A new generation tells the extension that the buffers it holds for us are stale: it releases
    // them (render thread, after their last use) on its next pass, before anything of this frame is rendered.
    // Volumes that are destroyed, unregistered or whose world goes away are released by the extension as well.
    ++GPUResourceGeneration;
    State = EAtlasVolumeState::EMPTY;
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

    // B-039: the spawn grid must be valid unless the volume starts empty (then it only sizes an automatic pool).
    if (!bStartEmpty && !CheckParticleCount(/*bReport*/ true)) return;
    if (GetParticleCapacity() <= 0)
    {
        UE_LOG(LogTemp, Warning, TEXT("Atlas: %s: Start Empty is on but the particle pool is empty. Set Max Particles (or a valid Num Particles X/Y/Z grid) so emitters have room."), *GetPathName());
        return;
    }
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
    // Box sizes, Scale Mode and Spawn Box Sizing (B-050) first: they may change the values recorded in SpawnedWith below.
    UpdateVolumeBounds();
    Particles.Empty();
    UpdateTotalParticles();
    IsInitialized = true;
    SpawnedWith = GetSpawnParams();
    CPUEmitterStates.Reset(); // B-039: the CPU emitters start over with the new particles
    CPUSinkStates.Reset();    // B-040
    CPUWaveState = FFluidWaveMakerState(); // B-057
    CPUWaveFace = FluidWaveFaceNone;
    // Too many particles: spawn none (the GPU buffers are refused too, with a warning in RequestGPUBuffers).
    // B-039 Start Empty: no spawn box particles, only emitters fill the pool.
    const bool bValidCount = !bStartEmpty && CheckParticleCount(/*bReport*/ false);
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
    // the result cannot depend on the actor transform or on world transforms that are not updated yet. In Scale Mode
    // Extend Area (B-044) the boxes ignore the parent's scale, which GetSimRelativeTransform accounts for.
    const FMatrix SpawnToLocal = GetSimRelativeTransform(SpawnParticlesBounds).ToMatrixWithScale()
        * GetSimRelativeTransform(Bounds).ToInverseMatrixWithScale();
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
	Simulation->InitializeParticles(Particles, LocalMin, LocalMax, GetParticleCapacity());
	NumSpawnedParticles = Particles.Num();

    // Target Density is absolute (particles per cubic unit). Far above what the spawned particles have, the pressure
    // never pushes back and the fluid is squeezed into a flat, clumpy layer. Warn once per spawn.
    const double SpawnVolume = 8.0 * SpawnExtent.X * SpawnExtent.Y * SpawnExtent.Z;
    if (Particles.Num() > 0 && SpawnVolume > UE_SMALL_NUMBER)
    {
        const double SpawnDensity = Particles.Num() / SpawnVolume;
        if (Settings.TargetDensity > 4.0 * SpawnDensity)
        {
            // (Extend Area no longer scales the spawn box, so the actor scale cannot cause this warning.)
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

    // Scale Everything: BoxExtents is the unscaled extent of the simulation box; the actor scale is applied on top
    // visually. Extend Area (B-044): the scale is folded into the extents and removed from the boxes' transforms.
    if (!IsTemplate())
    {
        ConditionalUpdateComponentToWorld(); // GetSimulationScale reads our world scale
    }
    ApplyScaleModeToBoxes();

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

    // B-044: Scale Mode can be changed at runtime (Blueprint, details panel during PIE) without an edit event.
    if (ApplyScaleModeToBoxes())
    {
        UpdateVolumeBounds();
    }

    // B-036: Look can be changed at runtime without an edit event (Blueprint writes to Look).
    UpdateGlowLight();

    // B-013: spawn values changed at runtime (Blueprint, details panel during PIE on a native component) respawn the
    // fluid, like an edit in the editor does. No-op while they match the spawned particles.
    if (IsInitialized && !(SpawnedWith == GetSpawnParams()))
    {
        SyncParticlesWithProperties();
    }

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

    if (Simulation)
    {
        // Settings can be changed at runtime (Blueprint, preset); the GPU path reads them every frame, so does the CPU one.
        Simulation->ApplySettings(Settings);
        const FVector LocalGravity = GetLocalGravity();
        // Same fixed-step clock as the GPU solver (FFluidExtention::AdvanceClock, B-030): up to MaxSubsteps
        // steps of FluidFixedTimeStep per frame, the remainder carried over, excess time dropped.
        const uint32 NumSteps = FluidAdvanceFixedStepClock(TotalTime, DeltaTime, static_cast<uint32>(FMath::Clamp(MaxSubsteps, 1, 8)));
        // Colliders and external forces are gathered once per frame (world queries), like the GPU path.
        const TArray<FFluidCollider> Colliders = NumSteps > 0 ? GetLocalColliders() : TArray<FFluidCollider>();
        // B-040: sinks (rate budgets on the CPU solver's own clock) and open faces, like the GPU path.
        TArray<FFluidSinkGPU> Sinks = NumSteps > 0 ? GetLocalSinks() : TArray<FFluidSinkGPU>();
        for (FFluidSinkGPU& Sink : Sinks)
        {
            FluidScheduleSink(Sink, CPUSinkStates.FindOrAdd(Sink.Id), NumSteps);
        }
        // B-057: the wave maker's paddle face is always a wall (same as MakeGPUSettings).
        const FFluidWaveMakerGPU LocalWaveMaker = GetLocalWaveMaker();
        Simulation->SetOpenFaces(OpenFaces.ToMask() & (LocalWaveMaker.IsActive() ? ~(1u << LocalWaveMaker.Face) : ~0u));
        if (NumSteps > 0)
        {
            Simulation->SetFrameInputs(Colliders, GetLocalForces(), Sinks);
        }
        // B-039: emitters, scheduled on the CPU solver's own clock (same rule as the GPU path in FFluidExtention).
        FFluidSpawnBatch Spawns;
        if (NumSteps > 0 && Bounds)
        {
            const int32 Capacity = FMath::Max(GetParticleCapacity(), 0);
            FluidScheduleEmitters(GetLocalEmitters(), CPUEmitterStates, NumSteps, static_cast<uint32>(FMath::Min(Capacity, 65536)),
                int64(Capacity) - Simulation->GetParticles().Num(), FVector3f(Bounds->GetUnscaledBoxExtent()),
                FMath::Max(Settings.SmoothingRadius, UE_KINDA_SMALL_NUMBER) * FluidWallInset, Spawns);
        }
        // Speed substeps (FluidSpeedSubsteps), like the GPU path: from the fastest particle of the last step and the
        // fastest emitter.
        float EmitterSpeed = 0.f;
        for (const FFluidSpawnParticle& Spawn : Spawns.Particles)
        {
            EmitterSpeed = FMath::Max(EmitterSpeed, Spawn.Velocity.Size());
        }
        for (uint32 Step = 0; Step < NumSteps; Step++)
        {
            Simulation->EmitParticles(Spawns, Step);
            const uint32 Parts = FluidSpeedSubsteps(FMath::Max(Simulation->ComputeMaxSpeed(), EmitterSpeed) * 1.15f, Settings.SmoothingRadius);
            for (uint32 Part = 0; Part < Parts; Part++)
            {
                // B-057: the box walls of this part (wave maker paddle), same clock rule as FParticleBuffers.
                Simulation->SetWallMotion(FluidAdvanceWaveMaker(LocalWaveMaker, CPUWaveFace, CPUWaveState, FluidFixedTimeStep / float(Parts)));
                Simulation->StepSimulation(FluidFixedTimeStep / float(Parts), LocalGravity, Step, Part == 0);
                Simulation->ResolveColliders(Colliders);
            }
        }
        if (NumSteps > 0)
        {
            Particles = Simulation->GetParticles();
            UpdateInstances();
            UpdateMaterials();
        }
    }
}

void UFluidBoundingVolumeComponent::Serialize(FArchive& Ar)
{
    Ar.UsingCustomVersion(FFluidVolumeCustomVersion::GUID);
    Super::Serialize(Ar);
}

void UFluidBoundingVolumeComponent::MigrateDeprecatedProperties()
{
    // B-012: values saved under the old top-level names were loaded into the *_DEPRECATED properties (UHT strips the
    // suffix from their names). A property still holding the marker was not in the saved data: keep the value that came
    // from the archetype (Blueprint template / class defaults), which is migrated the same way in its own PostLoad.
    // Resetting to the marker afterwards makes this idempotent (PostLoad can run on objects copied from this one).
    // B-035: the pre-M4 absorption values go into Look's own deprecated fields (old units) and are converted below.
    if (ExtinctionCoeff_DEPRECATED.X != UnsetMarker)
    {
        Look.ExtinctionCoeff_DEPRECATED = ExtinctionCoeff_DEPRECATED;
        ExtinctionCoeff_DEPRECATED = FVector3f(UnsetMarker);
    }
    auto MoveFloat = [](float& Deprecated, float& Target)
    {
        if (Deprecated != UnsetMarker)
        {
            Target = Deprecated;
            Deprecated = UnsetMarker;
        }
    };
    auto MoveInt = [](int32& Deprecated, int32& Target)
    {
        if (Deprecated != UnsetIntMarker)
        {
            Target = Deprecated;
            Deprecated = UnsetIntMarker;
        }
    };
    MoveFloat(DensityMultiplier_DEPRECATED, Look.DensityMultiplier_DEPRECATED);
    MoveFloat(indexOfRefraction_DEPRECATED, Look.IndexOfRefraction);
    MoveFloat(SurfaceSmoothing_DEPRECATED, Look.SurfaceSmoothing);
    MoveFloat(MarchStepSize_DEPRECATED, RenderQuality.MarchStepSize);
    MoveFloat(LightStepSize_DEPRECATED, RenderQuality.LightStepSize);
    MoveFloat(DensityStepSize_DEPRECATED, RenderQuality.DensityStepSize);
    MoveInt(NumRefraction_DEPRECATED, RenderQuality.NumRefractions);
    MoveInt(DensityMapResolution_DEPRECATED, RenderQuality.DensityMapResolution);

    // B-035 (M6): Extinction Coeff * Density Multiplier (per local unit of raw density) -> Absorption per world metre at
    // rest density, keeping the look this volume had (the old default water becomes the new clear water). Only values
    // this object saved itself are converted (the rest comes from the archetype, which converts its own).
    if (Look.MigrateLegacyAbsorption(Settings.TargetDensity, GetSavedRenderScale()))
    {
        UE_LOG(LogTemp, Log, TEXT("Atlas: %s: converted the old Extinction Coeff / Density Multiplier into Absorption %s per metre (B-035)."), *GetPathName(), *Look.Absorption.ToString());
    }
}

float UFluidBoundingVolumeComponent::GetSavedRenderScale() const
{
    // Extend Area renders in world units (Bounds has absolute scale 1).
    if (ScaleMode == EFluidScaleMode::ExtendArea) return 1.f;
    // Product of the relative scales from Bounds up the attachment chain (component transforms are not computed yet
    // in PostLoad). Non-uniform scale: the mean of the axes.
    FVector Scale = FVector::OneVector;
    for (const USceneComponent* Component = Bounds ? static_cast<const USceneComponent*>(Bounds) : this; Component; Component = Component->GetAttachParent())
    {
        Scale *= Component->GetRelativeScale3D();
        if (Component->IsUsingAbsoluteScale()) break;
    }
    const float Mean = static_cast<float>((FMath::Abs(Scale.X) + FMath::Abs(Scale.Y) + FMath::Abs(Scale.Z)) / 3.0);
    return Mean > UE_KINDA_SMALL_NUMBER ? Mean : 1.f;
}

void UFluidBoundingVolumeComponent::PostLoad() {
    Super::PostLoad();

    MigrateDeprecatedProperties();

    // B-050: Auto Size Spawn Box is the default for NEW volumes only. A volume saved before Spawn Box Sizing existed keeps
    // its hand-set Spawn Box Extents / Offset and Num Particles (Manual). (Objects not loaded from a package, e.g. new or
    // duplicated for PIE, report the latest version and keep their value.)
    if (GetLinkerCustomVersion(FFluidVolumeCustomVersion::GUID) < FFluidVolumeCustomVersion::SpawnBoxSizingOption)
    {
        SpawnBoxSizing = EFluidSpawnBoxSizing::Manual;
    }

    // B-033. GetLinkerCustomVersion is the current version for objects that were not loaded from a package (new,
    // duplicated for PIE), and -1 for packages saved before M4.
    if (GetLinkerCustomVersion(FFluidVolumeCustomVersion::GUID) < FFluidVolumeCustomVersion::LookSettingsAndPresets)
    {
        // Saved before presets existed (Preset holds the default, Water, or what the archetype got): keep every value
        // exactly as saved. Keep the preset only if the values are that preset's, otherwise call it Custom. Never
        // apply anything here.
        if (!MatchesPreset())
        {
            Preset = EFluidPresetType::Custom;
            PresetAsset = nullptr;
        }
    }
    else if (Preset != EFluidPresetType::Custom || PresetAsset)
    {
        // A volume with a preset always shows that preset's values (editing one by hand switches to Custom). Re-apply
        // so later tuning of the built-in liquids (M5/M6) or edits to the preset asset reach saved volumes.
        if (PresetAsset)
        {
            PresetAsset->ConditionalPostLoad();
        }
        ApplyPresetValues();
    }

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

    // B-033 presets. Also BEFORE Super, so a Blueprint instance's replacement component gets the new values.
    static const FName NAME_Preset = GET_MEMBER_NAME_CHECKED(UFluidBoundingVolumeComponent, Preset);
    static const FName NAME_PresetAsset = GET_MEMBER_NAME_CHECKED(UFluidBoundingVolumeComponent, PresetAsset);
    static const FName NAME_Settings = GET_MEMBER_NAME_CHECKED(UFluidBoundingVolumeComponent, Settings);
    static const FName NAME_Look = GET_MEMBER_NAME_CHECKED(UFluidBoundingVolumeComponent, Look);
    const bool bFluidValuesEdited = MemberName == NAME_Preset || MemberName == NAME_PresetAsset || MemberName == NAME_Settings || MemberName == NAME_Look;
    if (MemberName == NAME_Preset || MemberName == NAME_PresetAsset)
    {
        // Picked a liquid (or set/cleared the asset): copy its values. Custom (and clearing the asset while Preset is
        // Custom) keeps the current values.
        ApplyPresetValues();
    }
    else if (MemberName == NAME_Settings && PropertyName == GET_MEMBER_NAME_CHECKED(FFluidSimSettings, TargetDensity))
    {
        // Target Density is not a preset value, but the preset's viscosity is rescaled to it: keep the preset and
        // rescale (no-op for Custom).
        ApplyPresetValues();
    }
    else if ((MemberName == NAME_Settings || MemberName == NAME_Look) && !MatchesPreset())
    {
        // A liquid value was edited by hand: this is no longer the preset. (Gravity, Target Density and Smoothing
        // Radius are not preset values, so editing them keeps the preset.)
        UE_LOG(LogTemp, Log, TEXT("Atlas: %s: %s edited by hand, preset switched to Custom."), *GetPathName(), *PropertyName.ToString());
        Preset = EFluidPresetType::Custom;
        PresetAsset = nullptr;
    }

    // B-050: spawn box size / particle counts in step with Spawn Box Sizing. BEFORE Super too (Blueprint instance: the
    // replacement component gets these values). Uses Target Density, so after the preset handling above.
    ApplySpawnBoxSizing();

    // Native component: Super re-registers it (OnRegister respawns if the spawn values changed).
    // Blueprint instance: Super replaces this component by a new one, whose OnRegister does the same.
    Super::PostEditChangeProperty(PropertyChangedEvent);

    // This component was replaced (construction script rerun): nothing more to do here.
    if (!IsValid(this) || !IsRegistered()) return;

    if (bFluidValuesEdited)
    {
        // Sim and look reach the GPU every frame (MakeGPUSettings); the CPU debug solver needs the settings copied.
        // Also while dragging a slider.
        OnFluidValuesChanged();
    }

    if (bInteractive) return; // wait until the slider is released before respawning

    if (EditedAxis ||
        MemberName == GET_MEMBER_NAME_CHECKED(UFluidBoundingVolumeComponent, BoxExtents) ||
        MemberName == GET_MEMBER_NAME_CHECKED(UFluidBoundingVolumeComponent, SpawnBoxExtents) ||
        MemberName == GET_MEMBER_NAME_CHECKED(UFluidBoundingVolumeComponent, SpawnBoxOffset) ||
        MemberName == GET_MEMBER_NAME_CHECKED(UFluidBoundingVolumeComponent, ScaleMode) ||
        MemberName == GET_MEMBER_NAME_CHECKED(UFluidBoundingVolumeComponent, MaxParticles) ||
        MemberName == GET_MEMBER_NAME_CHECKED(UFluidBoundingVolumeComponent, bStartEmpty) ||
        MemberName == GET_MEMBER_NAME_CHECKED(UFluidBoundingVolumeComponent, SpawnBoxSizing) ||
        // B-050: the rest spacing changes the auto-sized spawn box / the fill counts.
        (MemberName == NAME_Settings && PropertyName == GET_MEMBER_NAME_CHECKED(FFluidSimSettings, TargetDensity) && SpawnBoxSizing != EFluidSpawnBoxSizing::Manual))
    {
        // B-044: the box size/transform follows Scale Mode even when the particles need no respawn (scale 1).
        UpdateVolumeBounds();
        UpdateGlowLight();
        // Particle count/positions depend on these (no-op if OnRegister already respawned).
        SyncParticlesWithProperties();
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

int32 UFluidBoundingVolumeComponent::GetParticleCapacity() const
{
    // B-039: the pool holds the spawned particles plus room for emitters. Max Particles 0 = the spawn grid count (the
    // old behaviour: buffers exactly as big as the spawned fluid).
    const int32 Grid = CheckParticleCount(/*bReport*/ false) ? NumParticlesX * NumParticlesY * NumParticlesZ : 0;
    const int32 Spawned = bStartEmpty ? 0 : Grid;
    const int32 Capacity = MaxParticles > 0 ? FMath::Max(MaxParticles, Spawned) : Grid;
    return FMath::Clamp(Capacity, 0, MaxGPUParticles);
}

int32 UFluidBoundingVolumeComponent::GetGPUAliveParticleCount() const
{
    return GPUStats.IsValid() && State == EAtlasVolumeState::SIMULATE ? GPUStats->AliveParticles.load(std::memory_order_relaxed) : -1;
}

bool UFluidBoundingVolumeComponent::IsFluidSleeping() const
{
    return GPUStats.IsValid() && State == EAtlasVolumeState::SIMULATE && GPUStats->bSleeping.load(std::memory_order_relaxed);
}

int32 UFluidBoundingVolumeComponent::GetCPUParticleCount() const
{
    return Simulation ? Simulation->GetParticles().Num() : 0;
}

bool UFluidBoundingVolumeComponent::GetLocalNozzle(const UFluidEmitterComponent* EmitterComp, FFluidLocalNozzle& Out) const
{
    Out = FFluidLocalNozzle();
    if (!EmitterComp || !Bounds) return false;
    const FTransform& BoundsTransform = Bounds->GetComponentTransform();
    const FTransform& EmitterTransform = EmitterComp->GetComponentTransform();
    if (BoundsTransform.GetScale3D().GetAbsMin() < UE_KINDA_SMALL_NUMBER || EmitterTransform.GetScale3D().GetAbsMin() < UE_KINDA_SMALL_NUMBER) return false;
    const bool bDisc = EmitterComp->Shape == EFluidEmitterShape::Disc;
    const FVector2D HalfSize = bDisc ? FVector2D(EmitterComp->Radius, EmitterComp->Radius) : EmitterComp->NozzleExtent;
    if (HalfSize.GetMin() <= UE_KINDA_SMALL_NUMBER) return false;

    // Nozzle space (X = stream, Y/Z = unit half size of the cross-section) -> local simulation space (exact for rotation
    // and non-uniform scale of both; Scale Mode Extend Area: Bounds has absolute scale 1 and the bigger extent).
    const FMatrix WorldToLocal = BoundsTransform.ToInverseMatrixWithScale();
    const FMatrix NozzleToLocal = FScaleMatrix(FVector(1.0, HalfSize.X, HalfSize.Y)) * EmitterTransform.ToMatrixWithScale() * WorldToLocal;
    Out.Origin = NozzleToLocal.GetOrigin();
    Out.AxisU = NozzleToLocal.TransformVector(FVector(0.0, 1.0, 0.0));
    Out.AxisV = NozzleToLocal.TransformVector(FVector(0.0, 0.0, 1.0));
    // Stream direction and speed: like the volume's gravity and the external forces, rotated into the volume and not
    // scaled by it (unless bScaleGravityWithVolume).
    const FVector Forward = EmitterTransform.GetUnitAxis(EAxis::X);
    Out.Speed = static_cast<float>(WorldToLocalAcceleration(Forward * FMath::Max(EmitterComp->Speed, 0.f)).Size());
    Out.Direction = WorldToLocalAcceleration(Forward).GetSafeNormal();
    if (Out.Direction.IsNearlyZero()) Out.Direction = FVector::ForwardVector;
    if (!EmitterComp->bClampToVolume) return true;

    // B-051 Clamp To Volume: the whole nozzle (centre + cross-section) stays half a rest spacing inside the box (like the
    // Volume Face inflow), so its particles are never placed on or outside a wall.
    const FVector LocalExtent = Bounds->GetUnscaledBoxExtent();
    const double Spacing = GetRestSpacing();
    FVector Room, Half;
    for (int32 Axis = 0; Axis < 3; ++Axis)
    {
        const double Margin = FMath::Min(0.5 * Spacing, 0.5 * LocalExtent[Axis]);
        Room[Axis] = FMath::Max(LocalExtent[Axis] - Margin, 0.0);
        // Half size of the nozzle's local bounding box along the axis (disc: exact ellipse extent; rectangle: corners).
        Half[Axis] = bDisc ? FMath::Sqrt(FMath::Square(Out.AxisU[Axis]) + FMath::Square(Out.AxisV[Axis]))
            : FMath::Abs(Out.AxisU[Axis]) + FMath::Abs(Out.AxisV[Axis]);
    }
    // A nozzle wider than the box: shrink it (both axes) until it fits.
    for (int32 Axis = 0; Axis < 3; ++Axis)
    {
        if (Half[Axis] > Room[Axis] && Half[Axis] > UE_KINDA_SMALL_NUMBER)
        {
            Out.Shrink = FMath::Min(Out.Shrink, Room[Axis] / Half[Axis]);
        }
    }
    if (Out.Shrink < 1.0 - 1.e-6)
    {
        Out.AxisU *= Out.Shrink;
        Out.AxisV *= Out.Shrink;
        Half *= Out.Shrink;
        Out.bClamped = true;
    }
    for (int32 Axis = 0; Axis < 3; ++Axis)
    {
        const double Limit = FMath::Max(Room[Axis] - Half[Axis], 0.0);
        const double Clamped = FMath::Clamp(Out.Origin[Axis], -Limit, Limit);
        if (FMath::Abs(Out.Origin[Axis]) > LocalExtent[Axis])
        {
            // The nozzle is outside this wall: it emits from the nearest place inside, and inward (a stream pointing out
            // through the wall is mirrored at it; one along the wall or inward is kept).
            Out.bWasOutside = true;
            if (Out.Direction[Axis] * Out.Origin[Axis] > 0.0)
            {
                Out.Direction[Axis] = -Out.Direction[Axis];
            }
        }
        if (FMath::Abs(Clamped - Out.Origin[Axis]) > 1.e-3)
        {
            Out.bClamped = true;
        }
        Out.Origin[Axis] = Clamped;
    }
    return true;
}

TArray<FFluidEmitterGPU> UFluidBoundingVolumeComponent::GetLocalEmitters() const
{
    TArray<FFluidEmitterGPU> Emitters;
    UWorld* World = GetWorld();
    if (!World || !Bounds) return Emitters;

    const FTransform& BoundsTransform = Bounds->GetComponentTransform();
    if (BoundsTransform.GetScale3D().GetAbsMin() < UE_KINDA_SMALL_NUMBER) return Emitters;
    // World -> unscaled local simulation space (exact for non-uniform scale + rotation), as for colliders and forces.
    // Scale Mode Extend Area: Bounds has absolute scale 1 and the bigger extent, nothing special here.
    const FMatrix WorldToLocal = BoundsTransform.ToInverseMatrixWithScale();
    const FVector LocalExtent = Bounds->GetUnscaledBoxExtent();
    const float TargetDensity = FMath::Max(Settings.TargetDensity, 1e-6f);
    // Lattice spacing of new particles: one rest spacing (TargetDensity particles per cubic local unit).
    const float Spacing = FMath::Pow(TargetDensity, -1.f / 3.f);
    const auto IsInside = [&LocalExtent](const FVector& P)
    {
        return FMath::Abs(P.X) <= LocalExtent.X && FMath::Abs(P.Y) <= LocalExtent.Y && FMath::Abs(P.Z) <= LocalExtent.Z;
    };

    for (const TWeakObjectPtr<UFluidEmitterComponent>& Ptr : UFluidEmitterComponent::GetRegisteredEmitters())
    {
        const UFluidEmitterComponent* EmitterComp = Ptr.Get();
        if (!EmitterComp || EmitterComp->GetWorld() != World) continue;

        const FTransform& EmitterTransform = EmitterComp->GetComponentTransform();
        if (EmitterTransform.GetScale3D().GetAbsMin() < UE_KINDA_SMALL_NUMBER) continue;
        const bool bFace = EmitterComp->Placement == EFluidEmitterPlacement::VolumeFace;

        FFluidEmitterGPU E;
        E.Id = EmitterComp->GetUniqueID();
        float Rate = 0.f;
        if (bFace)
        {
            // Volume Face: feeds the volume it is inside of, or the volume on its own actor.
            const FVector ComponentLocal = WorldToLocal.TransformPosition(EmitterTransform.GetLocation());
            if (!IsInside(ComponentLocal) && EmitterComp->GetOwner() != GetOwner()) continue;
            // Face frame in local space: inward normal N, across-axis U, second axis V (up on side faces).
            const int32 FaceIndex = static_cast<int32>(EmitterComp->Face);
            const int32 NormalAxis = FaceIndex / 2;                    // 0 X, 1 Y, 2 Z
            const float Outward = (FaceIndex % 2 == 0) ? 1.f : -1.f;   // Pos faces point along +axis
            const int32 UAxis = NormalAxis == 0 ? 1 : 0;
            const int32 VAxis = NormalAxis == 2 ? 1 : 2;
            const FVector2D Size(FMath::Clamp(EmitterComp->FaceSize.X, 0.01, 1.0), FMath::Clamp(EmitterComp->FaceSize.Y, 0.01, 1.0));
            const FVector2D Offset(FMath::Clamp(EmitterComp->FaceOffset.X, -1.0, 1.0), FMath::Clamp(EmitterComp->FaceOffset.Y, -1.0, 1.0));
            const float HalfU = float(LocalExtent[UAxis] * Size.X);
            const float HalfV = float(LocalExtent[VAxis] * Size.Y);
            FVector3f Origin = FVector3f::ZeroVector;
            Origin[NormalAxis] = Outward * float(LocalExtent[NormalAxis]);
            Origin[UAxis] = float(Offset.X) * (float(LocalExtent[UAxis]) - HalfU);
            Origin[VAxis] = float(Offset.Y) * (float(LocalExtent[VAxis]) - HalfV);
            FVector3f Inward = FVector3f::ZeroVector;
            Inward[NormalAxis] = -Outward;
            // Start half a spacing inside, so the new particles are not clamped onto the wall.
            Origin += Inward * FMath::Min(0.5f * Spacing, float(LocalExtent[NormalAxis]));
            E.OriginLocal = Origin;
            E.AxisU = FVector3f::ZeroVector;
            E.AxisU[UAxis] = HalfU;
            E.AxisV = FVector3f::ZeroVector;
            E.AxisV[VAxis] = HalfV;
            E.Direction = Inward;
            E.Shape = NormalAxis == 2 ? EFluidEmitterShapeGPU::Rectangle : EFluidEmitterShapeGPU::FaceBottom;
            E.GridX = static_cast<uint32>(FMath::Clamp(FMath::RoundToInt(2.f * HalfU / Spacing), 1, 1024));
            E.GridY = static_cast<uint32>(FMath::Clamp(FMath::RoundToInt(2.f * HalfV / Spacing), 1, 1024));
            E.PointCount = E.GridX * E.GridY;
            // The fluid enters at rest density: one lattice layer per spacing travelled.
            E.ExitSpeed = FMath::Max(EmitterComp->Speed, 1.f);
            E.Period = Spacing / E.ExitSpeed;
        }
        else
        {
            const bool bDisc = EmitterComp->Shape == EFluidEmitterShape::Disc;
            // B-051 Clamp To Volume (default): the emitter feeds exactly one volume (the one its nozzle is in, else its own
            // volume, else the nearest one within reach; UFluidEmitterComponent::GetTargetVolume), with the nozzle clamped
            // into the box. Off: the old rule, every volume whose box contains the nozzle centre, nozzle as placed.
            if (EmitterComp->bClampToVolume && EmitterComp->GetTargetVolume() != this) continue;
            FFluidLocalNozzle Nozzle;
            if (!GetLocalNozzle(EmitterComp, Nozzle)) continue;
            // Without clamping only emitters whose nozzle centre is inside feed it (a nozzle outside would pile particles onto the wall).
            if (!EmitterComp->bClampToVolume && !IsInside(Nozzle.Origin)) continue;

            E.Shape = bDisc ? EFluidEmitterShapeGPU::Disc : EFluidEmitterShapeGPU::Rectangle;
            E.OriginLocal = FVector3f(Nozzle.Origin);
            E.AxisU = FVector3f(Nozzle.AxisU);
            E.AxisV = FVector3f(Nozzle.AxisV);
            E.Direction = FVector3f(Nozzle.Direction);
            // Lattice of the cross-section (see FFluidEmitterGPU): points about one rest spacing apart.
            const FVector3f Normal = FVector3f::CrossProduct(E.AxisU, E.AxisV);
            const float NormalLength = Normal.Size();
            if (bDisc)
            {
                const float CrossArea = UE_PI * NormalLength;
                E.PointCount = static_cast<uint32>(FMath::Clamp(FMath::RoundToInt(CrossArea / (Spacing * Spacing)), 1, 65536));
            }
            else
            {
                E.GridX = static_cast<uint32>(FMath::Clamp(FMath::RoundToInt(2.f * E.AxisU.Size() / Spacing), 1, 256));
                E.GridY = static_cast<uint32>(FMath::Clamp(FMath::RoundToInt(2.f * E.AxisV.Size() / Spacing), 1, 256));
                E.PointCount = E.GridX * E.GridY;
            }
            // Every point emits once per Period = PointCount / Rate. Exit speed: at least fast enough that a point's
            // particles are one spacing apart (measured across the nozzle plane), so the stream is never packed denser than
            // the fluid at rest (garden-hose effect: a high rate through a small nozzle makes a faster jet).
            Rate = FMath::Max(EmitterComp->Rate, 0.f);
            const float CosAngle = FMath::Max(NormalLength > UE_KINDA_SMALL_NUMBER ? FMath::Abs(FVector3f::DotProduct(Normal / NormalLength, E.Direction)) : 1.f, 0.1f);
            const float MinSpeed = Spacing * Rate / (float(E.PointCount) * CosAngle);
            E.ExitSpeed = FMath::Max(Nozzle.Speed, MinSpeed);
            E.Period = Rate > 0.f ? float(E.PointCount) / Rate : 0.f;
        }

        if (Emitters.Num() >= FluidMaxEmittersPerVolume)
        {
            UE_LOG(LogTemp, Warning, TEXT("Atlas: %s: more than %d emitters feed the volume, the rest are ignored."), *GetPathName(), FluidMaxEmittersPerVolume);
            break;
        }
        E.SpreadTan = FMath::Tan(FMath::DegreesToRadians(FMath::Clamp(EmitterComp->SpreadAngle, 0.f, 60.f)));
        E.SpeedJitter = FMath::Clamp(EmitterComp->SpeedJitter, 0.f, 1.f);
        E.FadeInTime = FMath::Max(EmitterComp->FadeInTime, 0.f);
        E.FadeOutTime = FMath::Max(EmitterComp->FadeOutTime, 0.f);
        E.MaxCount = static_cast<uint64>(FMath::Max(EmitterComp->MaxParticleCount, 0));
        E.RestartCounter = EmitterComp->GetRestartCounter();
        E.bEmitting = EmitterComp->IsEmitting();
        Emitters.Add(E);
    }
    return Emitters;
}

FFluidWaveMakerGPU UFluidBoundingVolumeComponent::GetLocalWaveMaker() const
{
    FFluidWaveMakerGPU Out;
    if (!WaveMaker.bEnabled || !Bounds) return Out;
    const uint32 Face = static_cast<uint32>(WaveMaker.Face);
    if (Face >= 6u) return Out;
    // Local units already (like every simulation length). The paddle may travel at most 40% of the box along its axis.
    const float AxisSize = 2.f * float(Bounds->GetUnscaledBoxExtent()[Face / 2u]);
    Out.Face = Face;
    Out.Stroke = FMath::Clamp(WaveMaker.Stroke, 0.f, 0.4f * AxisSize);
    Out.Period = FMath::Max(WaveMaker.Period, 0.1f);
    Out.Irregularity = FMath::Clamp(WaveMaker.Irregularity, 0.f, 1.f);
    Out.StartUpTime = FMath::Max(WaveMaker.StartUpTime, 0.f);
    if (!Out.IsActive()) Out.Face = FluidWaveFaceNone;
    return Out;
}

TArray<FFluidSinkGPU> UFluidBoundingVolumeComponent::GetLocalSinks() const
{
    TArray<FFluidSinkGPU> Sinks;
    UWorld* World = GetWorld();
    if (!World || !Bounds) return Sinks;

    const FTransform& BoundsTransform = Bounds->GetComponentTransform();
    if (BoundsTransform.GetScale3D().GetAbsMin() < UE_KINDA_SMALL_NUMBER) return Sinks;
    // World -> unscaled local simulation space (exact for non-uniform scale + rotation), as for forces and emitters.
    // Scale Mode Extend Area: Bounds has absolute scale 1 and the bigger extent, nothing special here.
    const FMatrix WorldToLocal = BoundsTransform.ToInverseMatrixWithScale();
    const FVector LocalExtent = Bounds->GetUnscaledBoxExtent();
    const FBox LocalBox(-LocalExtent, LocalExtent);

    for (const TWeakObjectPtr<UFluidSinkComponent>& Ptr : UFluidSinkComponent::GetRegisteredSinks())
    {
        const UFluidSinkComponent* SinkComp = Ptr.Get();
        if (!SinkComp || SinkComp->GetWorld() != World || !SinkComp->IsDraining()) continue;

        const bool bBox = SinkComp->Shape == EFluidSinkShape::Box;
        const FTransform& SinkTransform = SinkComp->GetComponentTransform();
        const FVector RegionSize = bBox ? SinkComp->BoxExtent : FVector(SinkComp->Radius);
        if (RegionSize.GetMin() <= UE_KINDA_SMALL_NUMBER || SinkTransform.GetScale3D().GetAbsMin() < UE_KINDA_SMALL_NUMBER) continue;
        // Region space (unit box / unit sphere) -> local simulation space.
        const FMatrix RegionToLocal = FScaleMatrix(RegionSize) * SinkTransform.ToMatrixWithScale() * WorldToLocal;

        // Skip sinks whose region does not reach the box (local AABB of the region's 8 corners).
        const FBox RegionBox = FBox(FVector(-1.0), FVector(1.0)).TransformBy(RegionToLocal);
        if (!RegionBox.Intersect(LocalBox)) continue;

        if (Sinks.Num() >= FluidMaxSinksPerVolume)
        {
            UE_LOG(LogTemp, Warning, TEXT("Atlas: %s: more than %d sinks overlap the volume, the rest are ignored."), *GetPathName(), FluidMaxSinksPerVolume);
            break;
        }

        FFluidSinkGPU& Sink = Sinks.AddDefaulted_GetRef();
        Sink.Id = SinkComp->GetUniqueID();
        Sink.Shape = bBox ? EFluidSinkShapeGPU::Box : EFluidSinkShapeGPU::Sphere;
        Sink.LocalToRegion = FMatrix44f(RegionToLocal.Inverse());
        Sink.Rate = FMath::Max(SinkComp->MaxRate, 0.f);
    }
    return Sinks;
}

TArray<FVector> UFluidBoundingVolumeComponent::GetVolumeBounds() {
    const FVector LocalMax = Bounds->GetUnscaledBoxExtent();
    TArray<FVector> bounds = {-LocalMax, LocalMax};
    return bounds;
}

TArray<FFluidForceGPU> UFluidBoundingVolumeComponent::GetLocalForces() const
{
    TArray<FFluidForceGPU> Forces;
    UWorld* World = GetWorld();
    if (!World || !Bounds) return Forces;

    const FTransform& BoundsTransform = Bounds->GetComponentTransform();
    if (BoundsTransform.GetScale3D().GetAbsMin() < UE_KINDA_SMALL_NUMBER) return Forces;
    // World -> unscaled local simulation space (exact for non-uniform scale + rotation).
    const FMatrix WorldToLocal = BoundsTransform.ToInverseMatrixWithScale();
    const FVector LocalExtent = Bounds->GetUnscaledBoxExtent();
    const FBox LocalBox(-LocalExtent, LocalExtent);

    for (const TWeakObjectPtr<UExternalForceComponent>& Ptr : UExternalForceComponent::GetRegisteredForces())
    {
        const UExternalForceComponent* ForceComp = Ptr.Get();
        if (!ForceComp || ForceComp->GetWorld() != World || !ForceComp->IsActive() || ForceComp->ForceAmplifier == 0.f) continue;

        const bool bRadial = ForceComp->Mode == EFluidForceMode::Radial;
        // Region shape space (unit sphere / unit box) -> world: the component transform (incl. its scale) with the
        // sphere radius or box extent folded in, or the fitted volume's Bounds box (Directional + Fit To Volume).
        const FTransform& ForceTransform = ForceComp->GetComponentTransform();
        FTransform RegionTransform;
        FVector RegionSize;
        ForceComp->GetRegion(RegionTransform, RegionSize);
        if (RegionSize.GetMin() <= UE_KINDA_SMALL_NUMBER || RegionTransform.GetScale3D().GetAbsMin() < UE_KINDA_SMALL_NUMBER) continue;
        const FMatrix RegionToLocal = FScaleMatrix(RegionSize) * RegionTransform.ToMatrixWithScale() * WorldToLocal;

        // Skip forces whose region does not reach the box (local AABB of the region's 8 corners).
        const FBox RegionBox = FBox(FVector(-1.0), FVector(1.0)).TransformBy(RegionToLocal);
        if (!RegionBox.Intersect(LocalBox)) continue;

        if (Forces.Num() >= FluidMaxForcesPerVolume)
        {
            UE_LOG(LogTemp, Warning, TEXT("Atlas: %s: more than %d external forces overlap the volume, the rest are ignored."), *GetPathName(), FluidMaxForcesPerVolume);
            break;
        }

        FFluidForceGPU& Force = Forces.AddDefaulted_GetRef();
        Force.Shape = bRadial ? EFluidForceShape::Radial : EFluidForceShape::Directional;
        Force.LocalToRegion = FMatrix44f(RegionToLocal.Inverse());
        Force.CentreLocal = FVector3f(RegionToLocal.GetOrigin());
        Force.Falloff = FMath::Clamp(ForceComp->Falloff, 0.f, 1.f);
        Force.TargetSpeed = FMath::Max(ForceComp->TargetSpeed, 0.f);
        if (bRadial)
        {
            // Direction comes from the particle's offset (local space). Magnitude like gravity: unscaled, unless
            // bScaleGravityWithVolume (then divided by the volume's mean scale).
            float Strength = ForceComp->ForceAmplifier;
            if (bScaleGravityWithVolume)
            {
                const FVector Scale = BoundsTransform.GetScale3D().GetAbs();
                Strength /= FMath::Max(FMath::Pow(Scale.X * Scale.Y * Scale.Z, 1.0 / 3.0), UE_KINDA_SMALL_NUMBER);
            }
            Force.Strength = Strength;
        }
        else
        {
            // Push along the component's forward (X) axis, as a world acceleration into local space (like gravity).
            Force.AccelerationLocal = FVector3f(WorldToLocalAcceleration(ForceTransform.GetUnitAxis(EAxis::X) * ForceComp->ForceAmplifier));
        }
    }
    return Forces;
}

TArray<FFluidCollider> UFluidBoundingVolumeComponent::GetLocalColliders(int32* OutNumUnsupported) const
{
    TArray<FFluidCollider> Colliders;
    if (OutNumUnsupported) *OutNumUnsupported = 0;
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
            // Complex shapes (static meshes) are not supported yet (counted for Atlas.Debug).
            if (OutNumUnsupported) ++*OutNumUnsupported;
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
