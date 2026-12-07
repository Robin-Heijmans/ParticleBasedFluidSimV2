#pragma once

#include "CoreMinimal.h"
#include "Components/SceneComponent.h"

#include "ExternalForceObject.generated.h"

UCLASS(ClassGroup=(Custom), meta=(BlueprintSpawnableComponent, DisplayName="Atlas External Force Object"))
class PARTICLEBASEDFLUIDSIMULATION_API UExternalForceComponent : public USceneComponent
{
    GENERATED_BODY()

public:
    UExternalForceComponent();

protected:
	// Called when the game starts or when spawned
	virtual void BeginPlay() override;
	virtual void OnRegister() override;

	// Called every frame
	virtual void TickComponent(float DeltaTime, ELevelTick TickType, FActorComponentTickFunction* ThisTickFunction) override;

public:
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Atlas/External Force", meta = (UIMin = "-2000", UIMax = "2000",
		ToolTip = "Strength of the radial force on fluid particles within Radius. Positive pushes particles away, negative pulls them in. Currently affects the CPU debug simulation only (GPU support: B-006, M5)."))
	float ForceAmplifier = 0.0f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Atlas/External Force", meta = (ClampMin = "0.0", ClampMax = "3.0",
		ToolTip = "Radius of the force in world units. Particles farther away are not affected."))
	float Radius = 3.0f;

private:

	UPROPERTY() // keep the mesh referenced for GC
	TObjectPtr<UStaticMesh> DefaultCubeMesh;
	// Must be a UPROPERTY (hidden): without it, Blueprint/level instances keep the mesh attached to the Blueprint
	// TEMPLATE component instead of the instance ("Template Mismatch during attachment"). See UFluidBoundingVolumeComponent::Bounds.
	UPROPERTY()
	TObjectPtr<class UInstancedStaticMeshComponent> ExternalForceMesh;

};