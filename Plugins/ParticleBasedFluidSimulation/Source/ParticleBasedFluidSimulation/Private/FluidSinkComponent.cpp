#include "FluidSinkComponent.h"

#include "Components/BoxComponent.h"
#include "Components/SphereComponent.h"

namespace
{
	// Registered sink components (game thread). Weak: a component destroyed without unregistering is skipped.
	TArray<TWeakObjectPtr<UFluidSinkComponent>> GRegisteredSinks;

	const FColor SinkHelperColor(230, 50, 40);

	void SetupSinkHelperShape(UShapeComponent* Shape)
	{
		Shape->SetCollisionEnabled(ECollisionEnabled::NoCollision);
		Shape->SetCollisionProfileName(UCollisionProfile::NoCollision_ProfileName);
		Shape->SetGenerateOverlapEvents(false);
		Shape->SetCanEverAffectNavigation(false);
		Shape->SetHiddenInGame(true);
		Shape->bIsEditorOnly = true;
		Shape->ShapeColor = SinkHelperColor;
	}
}

const TArray<TWeakObjectPtr<UFluidSinkComponent>>& UFluidSinkComponent::GetRegisteredSinks()
{
	check(IsInGameThread());
	return GRegisteredSinks;
}

UFluidSinkComponent::UFluidSinkComponent()
{
	// Only ticks to keep the editor helper shape in sync with Blueprint changes (cheap compare).
	PrimaryComponentTick.bCanEverTick = true;
	bAutoActivate = true;

	KillBoxShape = CreateDefaultSubobject<UBoxComponent>(TEXT("KillBoxShape"));
	KillBoxShape->SetupAttachment(this);
	SetupSinkHelperShape(KillBoxShape);

	KillSphereShape = CreateDefaultSubobject<USphereComponent>(TEXT("KillSphereShape"));
	KillSphereShape->SetupAttachment(this);
	SetupSinkHelperShape(KillSphereShape);
}

void UFluidSinkComponent::FixSubobjectAttachment(USceneComponent* Child)
{
	// Same fix as UFluidEmitterComponent: keep the helpers attached to this instance, not a Blueprint template.
	// B-059: never attach a helper we do not own (e.g. the class default object's): the CDO would keep the level alive.
	if (IsTemplate() || !Child || Child->GetOuter() != this || Child->IsTemplate() || Child->GetAttachParent() == this) return;
	if (Child->IsRegistered())
	{
		Child->AttachToComponent(this, FAttachmentTransformRules::KeepRelativeTransform);
	}
	else
	{
		Child->SetupAttachment(this);
	}
}

void UFluidSinkComponent::OnRegister()
{
	// B-059: a Blueprint template can pass on pointers to the CDO's helpers; use our own subobjects.
	if (KillBoxShape && KillBoxShape->GetOuter() != this) KillBoxShape = FindObjectFast<UBoxComponent>(this, TEXT("KillBoxShape"));
	if (KillSphereShape && KillSphereShape->GetOuter() != this) KillSphereShape = FindObjectFast<USphereComponent>(this, TEXT("KillSphereShape"));
	FixSubobjectAttachment(KillBoxShape);
	FixSubobjectAttachment(KillSphereShape);
	Super::OnRegister();
	if (!IsTemplate())
	{
		GRegisteredSinks.AddUnique(this);
	}
	UpdateVisualization();
}

void UFluidSinkComponent::OnUnregister()
{
	GRegisteredSinks.RemoveAll([this](const TWeakObjectPtr<UFluidSinkComponent>& Ptr) { return !Ptr.IsValid() || Ptr.Get() == this; });
	Super::OnUnregister();
}

void UFluidSinkComponent::SetSinkEnabled(bool bNewEnabled)
{
	bEnabled = bNewEnabled;
}

bool UFluidSinkComponent::IsDraining() const
{
	return bEnabled && IsActive();
}

void UFluidSinkComponent::UpdateVisualization()
{
	const bool bBox = Shape == EFluidSinkShape::Box;
	if (KillBoxShape)
	{
		KillBoxShape->SetBoxExtent(BoxExtent.ComponentMax(FVector(0.01)), false);
		KillBoxShape->SetVisibility(bBox);
	}
	if (KillSphereShape)
	{
		KillSphereShape->SetSphereRadius(FMath::Max(Radius, 0.01f), false);
		KillSphereShape->SetVisibility(!bBox);
	}
}

void UFluidSinkComponent::TickComponent(float DeltaTime, ELevelTick TickType, FActorComponentTickFunction* ThisTickFunction)
{
	Super::TickComponent(DeltaTime, TickType, ThisTickFunction);
#if WITH_EDITOR
	// Blueprint / runtime changes of the shape values have no edit event.
	const bool bBox = Shape == EFluidSinkShape::Box;
	if ((KillBoxShape && (KillBoxShape->IsVisible() != bBox || !KillBoxShape->GetUnscaledBoxExtent().Equals(BoxExtent.ComponentMax(FVector(0.01)), 1e-3)))
		|| (KillSphereShape && (KillSphereShape->IsVisible() == bBox || !FMath::IsNearlyEqual(KillSphereShape->GetUnscaledSphereRadius(), FMath::Max(Radius, 0.01f), 1e-3f))))
	{
		UpdateVisualization();
	}
#endif
}

#if WITH_EDITOR
void UFluidSinkComponent::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
	Super::PostEditChangeProperty(PropertyChangedEvent);
	UpdateVisualization();
}
#endif
