#pragma once

#include "CoreMinimal.h"
#include "Components/SceneComponent.h"

#include "FluidSinkComponent.generated.h"

/** Shape of a sink's kill region (B-040). */
UENUM(BlueprintType)
enum class EFluidSinkShape : uint8
{
	Box    UMETA(ToolTip = "Removes the particles inside a box of Box Extent (a drain along a floor, the end of a river, an overflow)."),
	Sphere UMETA(ToolTip = "Removes the particles inside a sphere of Radius (a plughole, a whirlpool centre)."),
};

/**
 * Atlas Fluid Sink (B-040): removes the particles of every Atlas Bounding Volume that enter its region, so their slots in the
 * volume's particle pool are free again and Atlas Fluid Emitters refill them. With an emitter feeding the volume and a sink
 * draining it, the particle count settles at a steady state (a fountain into a basin with a drain, a river).
 * The region (box or sphere) is in this component's space: it moves, rotates and scales with the component; the part
 * outside the volume does nothing. Works with the GPU fluid and the CPU debug spheres. Costs almost nothing.
 * For fluid that should leave through a whole side of the volume, the volume's Open Faces are simpler.
 */
UCLASS(ClassGroup=(Custom), meta=(BlueprintSpawnableComponent, DisplayName="Atlas Fluid Sink"))
class PARTICLEBASEDFLUIDSIMULATION_API UFluidSinkComponent : public USceneComponent
{
	GENERATED_BODY()

public:
	UFluidSinkComponent();

	/** Every registered sink component (all worlds). Game thread only. Used by the volumes to gather their sinks. */
	static const TArray<TWeakObjectPtr<UFluidSinkComponent>>& GetRegisteredSinks();

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Atlas/Sink", meta = (DisplayName = "Enabled",
		ToolTip = "Remove particles that enter the region. Switch off to pause the sink (Set Sink Enabled from Blueprint). Deactivating the component also stops it."))
	bool bEnabled = true;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Atlas/Sink", meta = (
		ToolTip = "Shape of the kill region: a Box (Box Extent) or a Sphere (Radius), shown in red in the editor."))
	EFluidSinkShape Shape = EFluidSinkShape::Box;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Atlas/Sink", meta = (ClampMin = "0.01", UIMin = "0.5", UIMax = "500", EditCondition = "Shape == EFluidSinkShape::Box", EditConditionHides,
		ToolTip = "Half size of the kill box, in this component's space (world units when it is not scaled). Make it at least a few particle spacings thick, so fast particles cannot jump over it in one step."))
	FVector BoxExtent = FVector(20.f, 20.f, 5.f);

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Atlas/Sink", meta = (ClampMin = "0.01", UIMin = "0.5", UIMax = "500", EditCondition = "Shape == EFluidSinkShape::Sphere", EditConditionHides,
		ToolTip = "Radius of the kill sphere, in this component's space (world units when it is not scaled)."))
	float Radius = 10.f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Atlas/Sink", meta = (DisplayName = "Max Rate", ClampMin = "0", UIMin = "0", UIMax = "20000",
		ToolTip = "Most particles removed per second (simulation time, at the fixed 60 Hz step), per volume; 0 = no limit (everything that enters is removed). A limited sink drains slowly, like a small plughole: fluid collects around it when more arrives than it can take."))
	float MaxRate = 0.f;

	UFUNCTION(BlueprintCallable, Category="Atlas/Sink", meta = (ToolTip = "Switch the sink on or off (same as Enabled)."))
	void SetSinkEnabled(bool bNewEnabled);

	/** True while this sink removes particles: Enabled and the component is active. */
	UFUNCTION(BlueprintPure, Category="Atlas/Sink", meta = (ToolTip = "True while the sink removes particles: Enabled and the component is active."))
	bool IsDraining() const;

protected:
	virtual void OnRegister() override;
	virtual void OnUnregister() override;
	virtual void TickComponent(float DeltaTime, ELevelTick TickType, FActorComponentTickFunction* ThisTickFunction) override;
#if WITH_EDITOR
	virtual void PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent) override;
#endif

private:
	/** Sizes and shows the editor helper shape (box or sphere) for the current Shape. */
	void UpdateVisualization();
	void FixSubobjectAttachment(USceneComponent* Child);

	// Editor-only helper shapes (no collision, hidden in game). Must be UPROPERTYs, see UFluidBoundingVolumeComponent::Bounds.
	UPROPERTY()
	TObjectPtr<class UBoxComponent> KillBoxShape;
	UPROPERTY()
	TObjectPtr<class USphereComponent> KillSphereShape;
};
