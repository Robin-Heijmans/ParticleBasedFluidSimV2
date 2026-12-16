#include "ExternalForceObject.h"
#include "FluidBoundingVolume.h"
#include "Components/InstancedStaticMeshComponent.h"
#include "Components/SphereComponent.h"
#include "Components/BoxComponent.h"
#include "Components/ArrowComponent.h"
#include "GameFramework/Actor.h"
#include "UObject/UObjectIterator.h"

namespace
{
	// Registered force components (game thread). Weak: a component that is destroyed without unregistering is skipped.
	TArray<TWeakObjectPtr<UExternalForceComponent>> GRegisteredForces;

	// Editor-only helper shape: no collision (the fluid volumes would otherwise treat it as a collider), hidden in game.
	void SetupHelperShape(UPrimitiveComponent* Shape)
	{
		Shape->SetCollisionEnabled(ECollisionEnabled::NoCollision);
		Shape->SetCollisionProfileName(UCollisionProfile::NoCollision_ProfileName);
		Shape->SetGenerateOverlapEvents(false);
		Shape->SetCanEverAffectNavigation(false);
		Shape->SetHiddenInGame(true);
		Shape->bIsEditorOnly = true;
	}

	// A volume that can be fitted: registered, in this world, with its Bounds box.
	bool IsUsableVolume(const UFluidBoundingVolumeComponent* Volume, const UWorld* World)
	{
		return IsValid(Volume) && !Volume->IsTemplate() && Volume->IsRegistered() && Volume->GetWorld() == World && Volume->Bounds;
	}

	// World distance from Point to the volume's Bounds box (0 inside).
	double DistanceToVolume(const UFluidBoundingVolumeComponent* Volume, const FVector& Point)
	{
		const FTransform& BoundsTransform = Volume->Bounds->GetComponentTransform();
		const FVector Extent = Volume->Bounds->GetUnscaledBoxExtent();
		const FVector Local = BoundsTransform.InverseTransformPosition(Point);
		const FVector Clamped = Local.BoundToBox(-Extent, Extent);
		if (Clamped.Equals(Local, 1.e-4)) return 0.0;
		return FVector::Dist(BoundsTransform.TransformPosition(Clamped), Point);
	}

	// The volume the component itself belongs to: an attach parent, or a volume on the same actor.
	UFluidBoundingVolumeComponent* FindOwnVolume(const USceneComponent* Comp)
	{
		for (USceneComponent* Parent = Comp->GetAttachParent(); Parent; Parent = Parent->GetAttachParent())
		{
			if (UFluidBoundingVolumeComponent* Volume = Cast<UFluidBoundingVolumeComponent>(Parent))
			{
				return Volume;
			}
		}
		const AActor* Owner = Comp->GetOwner();
		return Owner ? Owner->FindComponentByClass<UFluidBoundingVolumeComponent>() : nullptr;
	}
}

const TArray<TWeakObjectPtr<UExternalForceComponent>>& UExternalForceComponent::GetRegisteredForces()
{
	check(IsInGameThread());
	return GRegisteredForces;
}

UExternalForceComponent::UExternalForceComponent() {
    PrimaryComponentTick.bCanEverTick = true;
	// Ticks in the editor too, so a fitted Directional box follows its volume while it is moved/scaled (no PIE needed).
	bTickInEditor = true;
	bAutoActivate = true;

    ExternalForceMesh = CreateDefaultSubobject<UInstancedStaticMeshComponent>(TEXT("ExternalForceMesh"));
	RadialShape = CreateDefaultSubobject<USphereComponent>(TEXT("RadialShape"));
	DirectionalShape = CreateDefaultSubobject<UBoxComponent>(TEXT("DirectionalShape"));
	DirectionArrow = CreateDefaultSubobject<UArrowComponent>(TEXT("DirectionArrow"));
	ConfigureHelpers();

	static ConstructorHelpers::FObjectFinder<UStaticMesh> CubeMeshObj(TEXT("/Engine/BasicShapes/Cube.Cube"));
    if (CubeMeshObj.Succeeded())
    {
        DefaultCubeMesh = CubeMeshObj.Object;
        ExternalForceMesh->SetStaticMesh(DefaultCubeMesh);
        ExternalForceMesh->NumCustomDataFloats = 6;
        static ConstructorHelpers::FObjectFinder<UMaterialInterface> CubeMat(TEXT("/ParticleBasedFluidSimulation/Materials/M_ParticleColor.M_ParticleColor"));
        if (CubeMat.Succeeded())
        {
            ExternalForceMesh->SetMaterial(0, CubeMat.Object);
        }
    }
}

void UExternalForceComponent::FixSubobjectAttachment(USceneComponent* Child)
{
	// B-046: Blueprint instances (SCS components, e.g. BP_ExternalForce) get the helper subobjects' AttachParent copied
	// from the Blueprint TEMPLATE component, and levels saved like that load it back. If such a child registers before
	// this component, USceneComponent::OnRegister tries to attach it to the template and the engine ensures
	// ("Template Mismatch during attachment"). So this runs before registration too (PostInitProperties, PostLoad).
	// B-059: only ever re-attach our OWN helpers. A pointer can still lead to the class default object's helper (see
	// RelinkHelper); attaching that to this instance makes the CDO (a GC root) keep the whole level alive -> "World
	// Memory Leaks" fatal error when the editor switches maps.
	if (IsTemplate() || !Child || Child->GetOuter() != this || Child->IsTemplate() || Child->GetAttachParent() == this) return;
	if (Child->IsRegistered())
	{
		Child->AttachToComponent(this, FAttachmentTransformRules::KeepRelativeTransform);
	}
	else
	{
		// SetupAttachment refuses a child that is already in its parent's child list; then OnRegister fixes it.
		const USceneComponent* OldParent = Child->GetAttachParent();
		if (!OldParent || !OldParent->GetAttachChildren().Contains(Child))
		{
			Child->SetupAttachment(this);
		}
	}
}

void UExternalForceComponent::ConfigureHelpers()
{
	ExternalForceMesh->SetupAttachment(this);
	ExternalForceMesh->SetCollisionEnabled(ECollisionEnabled::NoCollision);

	RadialShape->SetupAttachment(this);
	SetupHelperShape(RadialShape);
	RadialShape->ShapeColor = FColor(0, 160, 255);

	DirectionalShape->SetupAttachment(this);
	SetupHelperShape(DirectionalShape);
	DirectionalShape->ShapeColor = FColor(0, 160, 255);

	DirectionArrow->SetupAttachment(this);
	DirectionArrow->SetHiddenInGame(true);
	DirectionArrow->bIsEditorOnly = true;
	DirectionArrow->ArrowColor = FColor(0, 160, 255);
}

namespace
{
	// B-046: find a helper subobject by name when the saved pointer is None.
	// B-059: also when the pointer leads to a helper that is not ours. Subobject instancing only replaces references to
	// subobjects OWNED by the archetype; a Blueprint template whose pointer leads to the class default object's helper
	// passes that CDO helper on to every instance. Our own default subobject with the same name always exists.
	template <class T>
	void RelinkHelper(UObject* Outer, TObjectPtr<T>& Ptr, const TCHAR* Name)
	{
		if (!Ptr || Ptr->GetOuter() != Outer)
		{
			Ptr = FindObjectFast<T>(Outer, FName(Name));
		}
	}
}

void UExternalForceComponent::RelinkHelpers(bool bCreateMissing)
{
	if (IsTemplate()) return;
	// Some saved instances (e.g. BP_ExternalForce in PhysicsTestGym) store None for these pointers while the old
	// subobjects are still in the level, attached to the Blueprint template: relink them by name so they can be fixed.
	RelinkHelper(this, ExternalForceMesh, TEXT("ExternalForceMesh"));
	RelinkHelper(this, RadialShape, TEXT("RadialShape"));
	RelinkHelper(this, DirectionalShape, TEXT("DirectionalShape"));
	RelinkHelper(this, DirectionArrow, TEXT("DirectionArrow"));
	if (!bCreateMissing || (ExternalForceMesh && RadialShape && DirectionalShape && DirectionArrow)) return;

	// Not there at all: create them, so the force still shows its region in the editor.
	if (!ExternalForceMesh)
	{
		ExternalForceMesh = NewObject<UInstancedStaticMeshComponent>(this, TEXT("ExternalForceMesh"));
		if (DefaultCubeMesh)
		{
			ExternalForceMesh->NumCustomDataFloats = 6;
			ExternalForceMesh->SetStaticMesh(DefaultCubeMesh);
			if (const UExternalForceComponent* CDO = GetDefault<UExternalForceComponent>(); CDO && CDO->ExternalForceMesh)
			{
				ExternalForceMesh->SetMaterial(0, CDO->ExternalForceMesh->GetMaterial(0));
			}
		}
	}
	if (!RadialShape) RadialShape = NewObject<USphereComponent>(this, TEXT("RadialShape"));
	if (!DirectionalShape) DirectionalShape = NewObject<UBoxComponent>(this, TEXT("DirectionalShape"));
	if (!DirectionArrow) DirectionArrow = NewObject<UArrowComponent>(this, TEXT("DirectionArrow"));
	for (USceneComponent* Child : { static_cast<USceneComponent*>(ExternalForceMesh), static_cast<USceneComponent*>(RadialShape), static_cast<USceneComponent*>(DirectionalShape), static_cast<USceneComponent*>(DirectionArrow) })
	{
		if (!Child->GetAttachParent()) Child->SetupAttachment(this);
	}
	SetupHelperShape(RadialShape);
	SetupHelperShape(DirectionalShape);
	DirectionArrow->SetHiddenInGame(true);
	DirectionArrow->bIsEditorOnly = true;
	RadialShape->ShapeColor = DirectionalShape->ShapeColor = DirectionArrow->ArrowColor = FColor(0, 160, 255);
	ExternalForceMesh->SetCollisionEnabled(ECollisionEnabled::NoCollision);
	bHelpersCreatedAtRuntime = true;
}

void UExternalForceComponent::FixSubobjectAttachments()
{
	FixSubobjectAttachment(ExternalForceMesh);
	FixSubobjectAttachment(RadialShape);
	FixSubobjectAttachment(DirectionalShape);
	FixSubobjectAttachment(DirectionArrow);
}

void UExternalForceComponent::PostInitProperties()
{
	Super::PostInitProperties();
	// New instances (Blueprint construction, SpawnActor): the subobjects' properties were just copied from the template.
	if (!HasAnyFlags(RF_NeedLoad))
	{
		RelinkHelpers(/*bCreateMissing*/ false); // B-059: drop pointers to the template's / CDO's helpers first
		FixSubobjectAttachments();
	}
}

void UExternalForceComponent::PostLoad()
{
	Super::PostLoad();
	// Loaded instances: the saved AttachParent may be the template (B-046). Before any of them registers.
	RelinkHelpers(/*bCreateMissing*/ false);
	FixSubobjectAttachments();
}

void UExternalForceComponent::OnRegister()
{
	RelinkHelpers(/*bCreateMissing*/ GetWorld() != nullptr);
	FixSubobjectAttachments();
    Super::OnRegister();

	// Helpers created above are not registered by the actor (it registers its components before this one runs).
	if (bHelpersCreatedAtRuntime)
	{
		bHelpersCreatedAtRuntime = false;
		for (USceneComponent* Child : { static_cast<USceneComponent*>(ExternalForceMesh), static_cast<USceneComponent*>(RadialShape), static_cast<USceneComponent*>(DirectionalShape), static_cast<USceneComponent*>(DirectionArrow) })
		{
			if (Child && !Child->IsRegistered()) Child->RegisterComponentWithWorld(GetWorld());
		}
	}

	if (!IsTemplate())
	{
		GRegisteredForces.AddUnique(this);
	}

    if (ExternalForceMesh && ExternalForceMesh->GetStaticMesh())
    {
        ExternalForceMesh->ClearInstances();

        FTransform InstanceTransform(FRotator::ZeroRotator, FVector::ZeroVector, FVector(1/50.f));
        ExternalForceMesh->AddInstance(InstanceTransform);
        FLinearColor Color = FLinearColor::Red;
        ExternalForceMesh->SetCustomDataValue(0, 0, Color.R, true);
        ExternalForceMesh->SetCustomDataValue(0, 1, Color.G, true);
        ExternalForceMesh->SetCustomDataValue(0, 2, Color.B, true);
    }
	UpdateVisualization();
}

void UExternalForceComponent::OnUnregister()
{
	GRegisteredForces.RemoveAll([this](const TWeakObjectPtr<UExternalForceComponent>& Ptr) { return !Ptr.IsValid() || Ptr.Get() == this; });
	Super::OnUnregister();
}

UFluidBoundingVolumeComponent* UExternalForceComponent::GetFitVolume() const
{
	if (Mode != EFluidForceMode::Directional || !bFitToVolume || IsTemplate()) return nullptr;
	const UWorld* World = GetWorld();
	if (!World) return nullptr;

	// 1. Fit Target (an actor picked in the level).
	if (FitTarget)
	{
		UFluidBoundingVolumeComponent* Cached = CachedFitVolume.Get();
		if (IsUsableVolume(Cached, World) && Cached->GetOwner() == FitTarget) return Cached;
		UFluidBoundingVolumeComponent* Volume = FitTarget->FindComponentByClass<UFluidBoundingVolumeComponent>();
		if (IsUsableVolume(Volume, World))
		{
			CachedFitVolume = Volume;
			return Volume;
		}
		// The picked actor has no (registered) volume: find one automatically below.
	}

	// 2. The volume this component belongs to (attached to it, or on the same actor).
	UFluidBoundingVolumeComponent* OwnVolume = FindOwnVolume(this);
	if (IsUsableVolume(OwnVolume, World))
	{
		CachedFitVolume = OwnVolume;
		return OwnVolume;
	}

	// 3. / 4. The volume whose box contains this component, else the nearest. Keep the last one while this component
	// is still inside it (overlapping volumes do not flip), otherwise search again (few volumes, cheap).
	const FVector Location = GetComponentLocation();
	UFluidBoundingVolumeComponent* Cached = CachedFitVolume.Get();
	if (IsUsableVolume(Cached, World) && DistanceToVolume(Cached, Location) == 0.0) return Cached;

	UFluidBoundingVolumeComponent* Best = nullptr;
	double BestDistance = TNumericLimits<double>::Max();
	for (TObjectIterator<UFluidBoundingVolumeComponent> It; It; ++It)
	{
		UFluidBoundingVolumeComponent* Volume = *It;
		if (!IsUsableVolume(Volume, World)) continue;
		const double Distance = DistanceToVolume(Volume, Location);
		if (Distance < BestDistance)
		{
			BestDistance = Distance;
			Best = Volume;
		}
	}
	CachedFitVolume = Best;
	return Best;
}

void UExternalForceComponent::GetRegion(FTransform& OutRegionToWorld, FVector& OutHalfSize) const
{
	if (Mode == EFluidForceMode::Radial)
	{
		OutRegionToWorld = GetComponentTransform();
		OutHalfSize = FVector(FMath::Max(Radius, 0.f));
		return;
	}
	if (const UFluidBoundingVolumeComponent* Volume = GetFitVolume())
	{
		// The volume's simulation box exactly: Bounds' world transform (actor scale in Scale Everything, scale 1 with
		// the scale folded into the extent in Extend Area) and its unscaled extent.
		OutRegionToWorld = Volume->Bounds->GetComponentTransform();
		OutHalfSize = Volume->Bounds->GetUnscaledBoxExtent();
		return;
	}
	OutRegionToWorld = GetComponentTransform();
	OutHalfSize = BoxExtent.ComponentMax(FVector::ZeroVector);
}

void UExternalForceComponent::AlignToFitVolume()
{
	const UFluidBoundingVolumeComponent* Volume = GetFitVolume();
	if (!Volume) return;
	const FQuat VolumeRotation = Volume->Bounds->GetComponentQuat();
	if (!GetComponentQuat().Equals(VolumeRotation, 1.e-4))
	{
		Modify();
		SetWorldRotation(VolumeRotation);
	}
}

void UExternalForceComponent::UpdateVisualization()
{
	const bool bRadial = Mode == EFluidForceMode::Radial;
	if (RadialShape)
	{
		if (RadialShape->GetUnscaledSphereRadius() != FMath::Max(Radius, 0.f))
		{
			RadialShape->SetSphereRadius(FMath::Max(Radius, 0.f), false);
		}
		if (RadialShape->GetVisibleFlag() != bRadial)
		{
			RadialShape->SetVisibility(bRadial);
		}
	}
	if (bRadial)
	{
		if (DirectionalShape && DirectionalShape->GetVisibleFlag()) DirectionalShape->SetVisibility(false);
		if (DirectionArrow && DirectionArrow->GetVisibleFlag()) DirectionArrow->SetVisibility(false);
		return;
	}

	// Directional: the wire box shows the region (the fitted volume's box, or Box Extent around this component).
	const UFluidBoundingVolumeComponent* Volume = GetFitVolume();
	FTransform RegionToWorld;
	FVector HalfSize;
	GetRegion(RegionToWorld, HalfSize);
	if (DirectionalShape)
	{
		const bool bAbsolute = Volume != nullptr;
		if (DirectionalShape->IsUsingAbsoluteLocation() != bAbsolute || DirectionalShape->IsUsingAbsoluteRotation() != bAbsolute || DirectionalShape->IsUsingAbsoluteScale() != bAbsolute)
		{
			DirectionalShape->SetAbsolute(bAbsolute, bAbsolute, bAbsolute);
		}
		if (bAbsolute)
		{
			if (!DirectionalShape->GetComponentTransform().Equals(RegionToWorld, 1.e-3))
			{
				DirectionalShape->SetWorldTransform(RegionToWorld);
			}
		}
		else if (!DirectionalShape->GetRelativeTransform().Equals(FTransform::Identity, 1.e-4))
		{
			DirectionalShape->SetRelativeTransform(FTransform::Identity);
		}
		if (!DirectionalShape->GetUnscaledBoxExtent().Equals(HalfSize, 1.e-3))
		{
			DirectionalShape->SetBoxExtent(HalfSize, false);
		}
		if (!DirectionalShape->GetVisibleFlag()) DirectionalShape->SetVisibility(true);
	}
	if (DirectionArrow)
	{
		// Arrow from the region centre along the push direction, reaching the edge of the box.
		const FVector Forward = GetComponentTransform().GetUnitAxis(EAxis::X);
		double HalfLength = 0.0;
		for (int32 Axis = 0; Axis < 3; ++Axis)
		{
			FVector Unit = FVector::ZeroVector;
			Unit[Axis] = 1.0;
			const FVector BoxAxis = RegionToWorld.TransformVectorNoScale(Unit) * (RegionToWorld.GetScale3D()[Axis] * HalfSize[Axis]);
			HalfLength += FMath::Abs(FVector::DotProduct(BoxAxis, Forward));
		}
		const double ComponentScaleX = FMath::Max(FMath::Abs(GetComponentTransform().GetScale3D().X), UE_KINDA_SMALL_NUMBER);
		const float ArrowLength = float(FMath::Max(HalfLength / ComponentScaleX, 10.0)); // 80 = default arrow length
		const bool bArrowAtRegion = Volume != nullptr;
		if (DirectionArrow->IsUsingAbsoluteLocation() != bArrowAtRegion)
		{
			DirectionArrow->SetAbsolute(bArrowAtRegion, false, false);
		}
		const FRotator ArrowRotation = ForceAmplifier < 0.f ? FRotator(0.f, 180.f, 0.f) : FRotator::ZeroRotator;
		bool bDirty = false;
		if (bArrowAtRegion && !DirectionArrow->GetComponentLocation().Equals(RegionToWorld.GetLocation(), 1.e-2))
		{
			DirectionArrow->SetWorldLocation(RegionToWorld.GetLocation());
		}
		else if (!bArrowAtRegion && !DirectionArrow->GetRelativeLocation().IsNearlyZero(1.e-3))
		{
			DirectionArrow->SetRelativeLocation(FVector::ZeroVector);
		}
		if (!DirectionArrow->GetRelativeRotation().Equals(ArrowRotation, 1.e-2))
		{
			DirectionArrow->SetRelativeRotation(ArrowRotation);
		}
		if (!FMath::IsNearlyEqual(DirectionArrow->ArrowLength, ArrowLength, 1.e-2f))
		{
			DirectionArrow->ArrowLength = ArrowLength;
			bDirty = true;
		}
		if (!DirectionArrow->GetVisibleFlag())
		{
			DirectionArrow->SetVisibility(true);
		}
		if (bDirty)
		{
			DirectionArrow->MarkRenderStateDirty();
		}
	}
}

void UExternalForceComponent::TickComponent(float DeltaTime, ELevelTick TickType, FActorComponentTickFunction* ThisTickFunction) {
    Super::TickComponent(DeltaTime, TickType, ThisTickFunction);
#if WITH_EDITOR
	// Keeps the editor shapes in sync with values changed at runtime (Blueprint) and with a fitted volume that moves,
	// rotates or is resized. Cheap: UpdateVisualization only touches a shape when something differs.
	UpdateVisualization();
#endif
}

#if WITH_EDITOR
void UExternalForceComponent::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
	Super::PostEditChangeProperty(PropertyChangedEvent);
	const FName PropertyName = PropertyChangedEvent.GetMemberPropertyName();
	CachedFitVolume.Reset();
	// Switching to a fitted Directional force: the arrow starts along the volume's forward (+X) axis. Rotate the
	// component afterwards to push in another direction (it is not turned back again).
	if ((PropertyName == GET_MEMBER_NAME_CHECKED(UExternalForceComponent, Mode) || PropertyName == GET_MEMBER_NAME_CHECKED(UExternalForceComponent, bFitToVolume)
		|| PropertyName == GET_MEMBER_NAME_CHECKED(UExternalForceComponent, FitTarget))
		&& Mode == EFluidForceMode::Directional && bFitToVolume && !IsTemplate())
	{
		AlignToFitVolume();
	}
	if (FitTarget && !FitTarget->FindComponentByClass<UFluidBoundingVolumeComponent>())
	{
		UE_LOG(LogTemp, Warning, TEXT("Atlas: %s: Fit Target %s has no Atlas Bounding Volume; the force fits the nearest volume instead."), *GetPathName(), *FitTarget->GetActorNameOrLabel());
	}
	UpdateVisualization();
}

void UExternalForceComponent::PostEditUndo()
{
	Super::PostEditUndo();
	CachedFitVolume.Reset();
	UpdateVisualization();
}
#endif
