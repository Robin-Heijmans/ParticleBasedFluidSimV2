#pragma once

#include "CoreMinimal.h"
#include "Components/SceneComponent.h"

#include "ExternalForceObject.generated.h"

/** Shape of the region an external force acts in (B-006). */
UENUM(BlueprintType)
enum class EFluidForceMode : uint8
{
	Radial      UMETA(ToolTip = "Pushes particles away from the centre (negative Strength pulls them in) inside a sphere of Radius."),
	Directional UMETA(ToolTip = "Pushes particles along the component's forward (X) axis inside a box of Box Extent. Use it to make a river or current flow."),
};

/**
 * Pushes or pulls the fluid of every Atlas Bounding Volume its region overlaps (GPU fluid and CPU debug spheres, B-006).
 * The region (sphere or box) is in this component's space: it moves, rotates and scales with the component. The push is
 * an acceleration in the volume's unscaled local units (like Gravity), so a scaled volume reacts the same as an unscaled one.
 * Deactivate the component (Set Active false / Auto Activate off) to switch the force off.
 */
UCLASS(ClassGroup=(Custom), meta=(BlueprintSpawnableComponent, DisplayName="Atlas External Force Object"))
class PARTICLEBASEDFLUIDSIMULATION_API UExternalForceComponent : public USceneComponent
{
    GENERATED_BODY()

public:
    UExternalForceComponent();

	/** Every registered force component (all worlds). Game thread only. Used by the volumes to gather their forces. */
	static const TArray<TWeakObjectPtr<UExternalForceComponent>>& GetRegisteredForces();

protected:
	virtual void OnRegister() override;
	virtual void OnUnregister() override;
	virtual void TickComponent(float DeltaTime, ELevelTick TickType, FActorComponentTickFunction* ThisTickFunction) override;
#if WITH_EDITOR
	virtual void PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent) override;
#endif

public:
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Atlas/External Force", meta = (
		ToolTip = "Radial: push away from / pull towards the centre inside a sphere. Directional: constant push along the forward (red arrow, X) axis inside a box, e.g. to make a river flow."))
	EFluidForceMode Mode = EFluidForceMode::Radial;

	// Property name kept from before B-006 so saved levels and Blueprints keep their value.
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Atlas/External Force", meta = (DisplayName = "Strength", UIMin = "-2000", UIMax = "2000",
		ToolTip = "Acceleration given to the fluid, in the volume's local units per second squared (gravity is 98.1). Radial: positive pushes particles away from the centre, negative pulls them in. Directional: pushes along the forward (X) axis; negative pushes backwards. Like Gravity it is not changed by the volume's scale (unless the volume's Scale Gravity With Volume is on)."))
	float ForceAmplifier = 0.0f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Atlas/External Force", meta = (ClampMin = "0.0", UIMin = "1.0", UIMax = "500.0", EditCondition = "Mode == EFluidForceMode::Radial", EditConditionHides,
		ToolTip = "Radial mode: radius of the sphere the force acts in, in this component's space (world units when the component is not scaled). Particles farther away are not affected. Shown as a wire sphere in the editor."))
	float Radius = 30.0f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Atlas/External Force", meta = (ClampMin = "0.0", UIMin = "1.0", UIMax = "500.0", EditCondition = "Mode == EFluidForceMode::Directional", EditConditionHides,
		ToolTip = "Directional mode: half size of the box the force acts in, in this component's space (world units when the component is not scaled). Rotate the component to change the push direction (forward / X axis). Shown as a wire box in the editor."))
	FVector BoxExtent = FVector(50.f, 25.f, 25.f);

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Atlas/External Force", meta = (ClampMin = "0.0", ClampMax = "1.0", UIMin = "0.0", UIMax = "1.0",
		ToolTip = "How the force fades towards the edge of its region. 0 = full strength everywhere inside (hard edge), 1 = full strength at the centre fading to 0 at the edge (smooth, fewer splashes at the edge)."))
	float Falloff = 0.0f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Atlas/External Force", meta = (ClampMin = "0.0", UIMin = "0.0", UIMax = "500.0",
		ToolTip = "Particles are only accelerated until they move this fast along the push direction (volume local units per second); 0 = no limit. Use it for rivers and currents: the fluid keeps flowing at this speed instead of speeding up forever."))
	float TargetSpeed = 0.0f;

private:
	/** Sizes and shows the editor wire shapes (sphere or box + arrow) for the current Mode. */
	void UpdateVisualization();
	void FixSubobjectAttachment(USceneComponent* Child);

	UPROPERTY() // keep the mesh referenced for GC
	TObjectPtr<UStaticMesh> DefaultCubeMesh;
	// Must be a UPROPERTY (hidden): without it, Blueprint/level instances keep the mesh attached to the Blueprint
	// TEMPLATE component instead of the instance ("Template Mismatch during attachment"). See UFluidBoundingVolumeComponent::Bounds.
	UPROPERTY()
	TObjectPtr<class UInstancedStaticMeshComponent> ExternalForceMesh;
	// Editor-only wire shapes of the force region (no collision, hidden in game). Same UPROPERTY rule as above.
	UPROPERTY()
	TObjectPtr<class USphereComponent> RadialShape;
	UPROPERTY()
	TObjectPtr<class UBoxComponent> DirectionalShape;
	UPROPERTY()
	TObjectPtr<class UArrowComponent> DirectionArrow;
};
