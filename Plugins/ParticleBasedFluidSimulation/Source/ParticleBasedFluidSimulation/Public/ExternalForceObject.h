#pragma once

#include "CoreMinimal.h"
#include "Components/SceneComponent.h"

#include "ExternalForceObject.generated.h"

class UFluidBoundingVolumeComponent;

/** Shape of the region an external force acts in (B-006). */
UENUM(BlueprintType)
enum class EFluidForceMode : uint8
{
	Radial      UMETA(ToolTip = "Pushes particles away from the centre (negative Strength pulls them in) inside a sphere of Radius."),
	Directional UMETA(ToolTip = "Pushes particles along the component's forward (X) axis inside a box: by default the whole box of the fluid volume (Fit To Volume), otherwise a box of Box Extent. Use it to make a river or current flow."),
};

/**
 * Pushes or pulls the fluid of every Atlas Bounding Volume its region overlaps (GPU fluid and CPU debug spheres, B-006).
 * The region (sphere or box) is in this component's space: it moves, rotates and scales with the component. The push is
 * an acceleration in the volume's unscaled local units (like Gravity), so a scaled volume reacts the same as an unscaled one.
 * Directional mode with Fit To Volume (default) uses the box of a fluid volume as its region instead, and follows it live.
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

	/**
	 * The fluid volume whose box this force uses as its region (Directional + Fit To Volume), or nullptr (then the region
	 * is Box Extent / Radius in this component's space). Picked in this order: Fit Target; a volume this component is
	 * attached to or that is on the same actor; a volume whose box contains this component; the nearest volume.
	 */
	UFUNCTION(BlueprintPure, Category="Atlas/External Force", meta = (
		ToolTip = "The fluid volume whose box this force uses as its region (Directional mode with Fit To Volume on), or None when the force uses its own Box Extent / Radius."))
	UFluidBoundingVolumeComponent* GetFitVolume() const;

	/** Region of the force in the world: unit sphere / unit box scaled by OutHalfSize, then OutRegionToWorld (with scale). */
	void GetRegion(FTransform& OutRegionToWorld, FVector& OutHalfSize) const;

protected:
	virtual void PostInitProperties() override;
	virtual void PostLoad() override;
	virtual void OnRegister() override;
	virtual void OnUnregister() override;
	virtual void TickComponent(float DeltaTime, ELevelTick TickType, FActorComponentTickFunction* ThisTickFunction) override;
#if WITH_EDITOR
	virtual void PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent) override;
	virtual void PostEditUndo() override;
#endif

public:
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Atlas/External Force", meta = (
		ToolTip = "Radial: push away from / pull towards the centre inside a sphere. Directional: constant push along the forward (red arrow, X) axis inside a box, e.g. to make a river flow. By default (Fit To Volume) the box is the whole fluid volume and switching to Directional turns the arrow to the volume's forward (+X) axis."))
	EFluidForceMode Mode = EFluidForceMode::Radial;

	// Property name kept from before B-006 so saved levels and Blueprints keep their value.
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Atlas/External Force", meta = (DisplayName = "Strength", UIMin = "-2000", UIMax = "2000",
		ToolTip = "Acceleration given to the fluid, in the volume's local units per second squared (gravity is 98.1). Radial: positive pushes particles away from the centre, negative pulls them in. Directional: pushes along the forward (X) axis; negative pushes backwards. Like Gravity it is not changed by the volume's scale (unless the volume's Scale Gravity With Volume is on)."))
	float ForceAmplifier = 0.0f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Atlas/External Force", meta = (ClampMin = "0.0", UIMin = "1.0", UIMax = "500.0", EditCondition = "Mode == EFluidForceMode::Radial", EditConditionHides,
		ToolTip = "Radial mode: radius of the sphere the force acts in, in this component's space (world units when the component is not scaled). Particles farther away are not affected. Shown as a wire sphere in the editor."))
	float Radius = 30.0f;

	/** B-006 follow-up: Directional region = the box of a fluid volume, kept in sync with it. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Atlas/External Force", meta = (DisplayName = "Fit To Volume", EditCondition = "Mode == EFluidForceMode::Directional", EditConditionHides,
		ToolTip = "Directional mode: the push region is the whole box of a fluid volume (its location, rotation, size, actor scale and Scale Mode), and follows it live when the volume is moved, rotated, scaled or resized, in the editor and while playing. The volume is Fit Target if set, otherwise the volume this component is attached to or that is on the same actor (add this component to the fluid volume's actor for the simplest setup), otherwise the volume the component is inside, otherwise the nearest one. The push direction is still this component's forward (red arrow) axis. Off: the region is Box Extent around this component."))
	bool bFitToVolume = true;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Atlas/External Force", meta = (DisplayName = "Fit Target", EditCondition = "Mode == EFluidForceMode::Directional && bFitToVolume", EditConditionHides,
		ToolTip = "Optional: the actor with the Atlas Bounding Volume to fit (pick it in the level). Empty: found automatically (the volume this component is attached to or on the same actor, else the one it is inside, else the nearest)."))
	TObjectPtr<AActor> FitTarget;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Atlas/External Force", meta = (ClampMin = "0.0", UIMin = "1.0", UIMax = "500.0", EditCondition = "Mode == EFluidForceMode::Directional && !bFitToVolume",
		ToolTip = "Directional mode with Fit To Volume off (or no fluid volume found): half size of the box the force acts in, in this component's space (world units when the component is not scaled). Rotate the component to change the push direction (forward / X axis). Shown as a wire box in the editor. Greyed out while the box is fitted to a volume."))
	FVector BoxExtent = FVector(50.f, 25.f, 25.f);

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Atlas/External Force", meta = (ClampMin = "0.0", ClampMax = "1.0", UIMin = "0.0", UIMax = "1.0",
		ToolTip = "How the force fades towards the edge of its region. 0 = full strength everywhere inside (hard edge), 1 = full strength at the centre fading to 0 at the edge (smooth, fewer splashes at the edge)."))
	float Falloff = 0.0f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Atlas/External Force", meta = (ClampMin = "0.0", UIMin = "0.0", UIMax = "500.0",
		ToolTip = "Particles are only accelerated until they move this fast along the push direction (volume local units per second); 0 = no limit. Use it for rivers and currents: the fluid keeps flowing at this speed instead of speeding up forever."))
	float TargetSpeed = 0.0f;

private:
	/** Sizes and shows the editor wire shapes (sphere or box + arrow) for the current Mode and region. */
	void UpdateVisualization();
	/** B-046: attach the helper subobjects to this instance (not to the Blueprint template component). */
	void FixSubobjectAttachments();
	void FixSubobjectAttachment(USceneComponent* Child);
	/** Constructor setup of the helper subobjects (attachment, no collision, editor only, colour). */
	void ConfigureHelpers();
	/** B-046: find helper subobjects whose saved pointer is None by name; with bCreateMissing, create the ones that do not exist. */
	void RelinkHelpers(bool bCreateMissing);
	bool bHelpersCreatedAtRuntime = false;
	/** Turn this component so its forward axis is the fit volume's forward (+X) axis (when switching to a fitted Directional force). */
	void AlignToFitVolume();

	/** Last volume GetFitVolume found (sticky while it still qualifies). Game thread only. */
	mutable TWeakObjectPtr<UFluidBoundingVolumeComponent> CachedFitVolume;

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
