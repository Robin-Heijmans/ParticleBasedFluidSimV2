#include "ExternalForceObject.h"
#include "Components/InstancedStaticMeshComponent.h"
#include "Components/SphereComponent.h"
#include "Components/BoxComponent.h"
#include "Components/ArrowComponent.h"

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
}

const TArray<TWeakObjectPtr<UExternalForceComponent>>& UExternalForceComponent::GetRegisteredForces()
{
	check(IsInGameThread());
	return GRegisteredForces;
}

UExternalForceComponent::UExternalForceComponent() {
    PrimaryComponentTick.bCanEverTick = true;
	bAutoActivate = true;

    ExternalForceMesh = CreateDefaultSubobject<UInstancedStaticMeshComponent>(TEXT("ExternalForceMesh"));
    ExternalForceMesh->SetupAttachment(this);
	ExternalForceMesh->SetCollisionEnabled(ECollisionEnabled::NoCollision);

	RadialShape = CreateDefaultSubobject<USphereComponent>(TEXT("RadialShape"));
	RadialShape->SetupAttachment(this);
	SetupHelperShape(RadialShape);
	RadialShape->ShapeColor = FColor(0, 160, 255);

	DirectionalShape = CreateDefaultSubobject<UBoxComponent>(TEXT("DirectionalShape"));
	DirectionalShape->SetupAttachment(this);
	SetupHelperShape(DirectionalShape);
	DirectionalShape->ShapeColor = FColor(0, 160, 255);

	DirectionArrow = CreateDefaultSubobject<UArrowComponent>(TEXT("DirectionArrow"));
	DirectionArrow->SetupAttachment(this);
	DirectionArrow->SetHiddenInGame(true);
	DirectionArrow->bIsEditorOnly = true;
	DirectionArrow->ArrowColor = FColor(0, 160, 255);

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
	// Levels saved while a subobject was not a UPROPERTY have it attached to the Blueprint template component.
	// Re-attach it to this instance before it registers (same fix as UFluidBoundingVolumeComponent).
	if (IsTemplate() || !Child || Child->GetAttachParent() == this) return;
	if (Child->IsRegistered())
	{
		Child->AttachToComponent(this, FAttachmentTransformRules::KeepRelativeTransform);
	}
	else
	{
		Child->SetupAttachment(this);
	}
}

void UExternalForceComponent::OnRegister()
{
	FixSubobjectAttachment(ExternalForceMesh);
	FixSubobjectAttachment(RadialShape);
	FixSubobjectAttachment(DirectionalShape);
	FixSubobjectAttachment(DirectionArrow);
    Super::OnRegister();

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

void UExternalForceComponent::UpdateVisualization()
{
	const bool bRadial = Mode == EFluidForceMode::Radial;
	if (RadialShape)
	{
		RadialShape->SetSphereRadius(FMath::Max(Radius, 0.f), false);
		RadialShape->SetVisibility(bRadial);
	}
	if (DirectionalShape)
	{
		DirectionalShape->SetBoxExtent(BoxExtent.ComponentMax(FVector::ZeroVector), false);
		DirectionalShape->SetVisibility(!bRadial);
	}
	if (DirectionArrow)
	{
		// Arrow from the centre along the push direction, as long as the box (80 = default arrow length).
		DirectionArrow->ArrowLength = FMath::Max(BoxExtent.X, 10.f);
		DirectionArrow->SetRelativeRotation(ForceAmplifier < 0.f ? FRotator(0.f, 180.f, 0.f) : FRotator::ZeroRotator);
		DirectionArrow->SetVisibility(!bRadial);
		DirectionArrow->MarkRenderStateDirty();
	}
}

void UExternalForceComponent::TickComponent(float DeltaTime, ELevelTick TickType, FActorComponentTickFunction* ThisTickFunction) {
    Super::TickComponent(DeltaTime, TickType, ThisTickFunction);
#if WITH_EDITOR
	// Values changed at runtime (Blueprint) also update the editor shapes. Cheap: only when something differs.
	if (RadialShape && (RadialShape->GetUnscaledSphereRadius() != FMath::Max(Radius, 0.f) || RadialShape->IsVisible() != (Mode == EFluidForceMode::Radial)))
	{
		UpdateVisualization();
	}
	else if (DirectionalShape && DirectionalShape->GetUnscaledBoxExtent() != BoxExtent.ComponentMax(FVector::ZeroVector))
	{
		UpdateVisualization();
	}
#endif
}

#if WITH_EDITOR
void UExternalForceComponent::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
	Super::PostEditChangeProperty(PropertyChangedEvent);
	UpdateVisualization();
}
#endif
