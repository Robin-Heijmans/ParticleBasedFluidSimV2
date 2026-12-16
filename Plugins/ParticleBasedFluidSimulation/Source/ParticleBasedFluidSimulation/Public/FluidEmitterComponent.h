#pragma once

#include "CoreMinimal.h"
#include "Components/SceneComponent.h"

#include "FluidEmitterComponent.generated.h"

class UFluidBoundingVolumeComponent;

/** Where an emitter spawns its particles (B-039). */
UENUM(BlueprintType)
enum class EFluidEmitterPlacement : uint8
{
	Nozzle     UMETA(ToolTip = "A nozzle (Disc or Rectangle) at this component, spraying along its arrow (forward, X axis). For hoses, fountains, taps, waterfalls."),
	VolumeFace UMETA(DisplayName = "Volume Face", ToolTip = "One face of the fluid volume (like the Open Faces): the fluid flows in through the whole face or a part of it (Face Size, Face Offset), straight into the volume. Follows the volume's size, rotation and Scale Mode. For a river inflow: Face -X, Fill Height e.g. 0.5, and Open Faces +X on the volume."),
};

/** A face of the fluid volume's box, in the volume's local axes (B-039). Same naming as the volume's Open Faces. */
UENUM(BlueprintType)
enum class EFluidVolumeFace : uint8
{
	PosX UMETA(DisplayName = "+X (front)"),
	NegX UMETA(DisplayName = "-X (back)"),
	PosY UMETA(DisplayName = "+Y (right)"),
	NegY UMETA(DisplayName = "-Y (left)"),
	PosZ UMETA(DisplayName = "+Z (top)"),
	NegZ UMETA(DisplayName = "-Z (bottom)"),
};

/** Shape of an emitter's nozzle (B-039). */
UENUM(BlueprintType)
enum class EFluidEmitterShape : uint8
{
	Disc      UMETA(ToolTip = "Round nozzle of Radius (a hose, a fountain jet, a pipe)."),
	Rectangle UMETA(ToolTip = "Rectangular nozzle of Nozzle Extent (a spillway, the top of a waterfall, the start of a river)."),
};

/**
 * Atlas Fluid Emitter (B-039): spawns particles into the Atlas Bounding Volume its nozzle is in, over time.
 * Nozzle placement: the stream leaves the nozzle along the component's forward (X, the arrow) axis. Place it inside a
 * volume, as a child of the volume's actor or as its own actor. Volume Face placement: the fluid flows in through a face of
 * the volume this component is inside of (or that is on the same actor). Works with the GPU fluid and the CPU debug spheres.
 * The stream is continuous (every particle starts at its exact time and place) and fades in and out (Fade In / Fade Out
 * Time) instead of starting and stopping at once.
 * The volume needs free room in its particle pool: set the volume's Max Particles (and Start Empty for a volume that
 * only fills from emitters). When the pool is full the emitter stops by itself.
 * Particles are only emitted while the simulation runs (Play / PIE), not in the editor viewport.
 */
UCLASS(ClassGroup=(Custom), meta=(BlueprintSpawnableComponent, DisplayName="Atlas Fluid Emitter"))
class PARTICLEBASEDFLUIDSIMULATION_API UFluidEmitterComponent : public USceneComponent
{
	GENERATED_BODY()

public:
	UFluidEmitterComponent();

	/** Every registered emitter component (all worlds). Game thread only. Used by the volumes to gather their emitters. */
	static const TArray<TWeakObjectPtr<UFluidEmitterComponent>>& GetRegisteredEmitters();

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Atlas/Emitter", meta = (DisplayName = "Enabled",
		ToolTip = "Emit particles. Switch off to pause the emitter (Set Emitter Enabled from Blueprint). Deactivating the component also stops it."))
	bool bEnabled = true;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Atlas/Emitter", meta = (
		ToolTip = "Nozzle: a Disc or Rectangle nozzle at this component, spraying along the arrow. Volume Face: the fluid flows in through a face of the volume (river inflow, filling from the floor, rain from the top)."))
	EFluidEmitterPlacement Placement = EFluidEmitterPlacement::Nozzle;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Atlas/Emitter", meta = (EditCondition = "Placement == EFluidEmitterPlacement::VolumeFace", EditConditionHides,
		ToolTip = "Face of the volume the fluid flows in through, in the volume's local axes (same names as the volume's Open Faces). The fluid enters straight into the volume at Speed. The emitter must be inside the volume or on the same actor."))
	EFluidVolumeFace Face = EFluidVolumeFace::NegX;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Atlas/Emitter", meta = (DisplayName = "Face Size (Width, Fill Height)", ClampMin = "0.01", ClampMax = "1", UIMin = "0.01", UIMax = "1", EditCondition = "Placement == EFluidEmitterPlacement::VolumeFace", EditConditionHides,
		ToolTip = "Part of the face the fluid flows in through, as a fraction of the face. X = width. Y = fill height on a side face (0.5 = the lower half, with Face Offset Y = -1), or the depth along the volume's Y axis on the top or bottom face. 1, 1 = the whole face."))
	FVector2D FaceSize = FVector2D(1.0, 0.5);

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Atlas/Emitter", meta = (ClampMin = "-1", ClampMax = "1", UIMin = "-1", UIMax = "1", EditCondition = "Placement == EFluidEmitterPlacement::VolumeFace", EditConditionHides,
		ToolTip = "Where the inflow sits on the face when Face Size is below 1: -1 = at the low edge, 0 = centred, 1 = at the high edge. X across the face; Y up a side face (-1 = on the floor, like a river inflow) or along the volume's Y axis on the top or bottom face."))
	FVector2D FaceOffset = FVector2D(0.0, -1.0);

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Atlas/Emitter", meta = (ClampMin = "0", UIMin = "0", UIMax = "20000", EditCondition = "Placement == EFluidEmitterPlacement::Nozzle", EditConditionHides,
		ToolTip = "Particles spawned per second (simulation time, at the fixed 60 Hz step). The stream leaves the nozzle at least as fast as needed to carry this many particles through it at the volume's Target Density, so a high rate through a small nozzle makes a faster jet (like a garden hose) instead of squeezing the particles together. Spawning stops while the volume's particle pool (Max Particles) is full."))
	float Rate = 2000.f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Atlas/Emitter", meta = (ClampMin = "0", UIMin = "0", UIMax = "500",
		ToolTip = "Speed of the stream when it leaves the nozzle, along the arrow (forward, X axis), in the volume's local units per second (like Gravity, not changed by the volume's scale unless Scale Gravity With Volume is on). The actual exit speed is at least the speed needed for Rate (see Rate). 0 = as slow as the rate allows. Volume Face: the inflow speed into the volume (the fluid enters at its rest density, so the particles per second follow from the speed and the size of the face part; at least 1)."))
	float Speed = 50.f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Atlas/Emitter", meta = (ClampMin = "0", ClampMax = "60", UIMin = "0", UIMax = "45",
		ToolTip = "Half angle (degrees) of the cone the particles leave the nozzle in. 0 = a straight, glassy jet; 5 to 15 = a spray that widens."))
	float SpreadAngle = 0.f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Atlas/Emitter", meta = (ClampMin = "0", ClampMax = "1", UIMin = "0", UIMax = "0.5",
		ToolTip = "Random variation of the exit speed per particle, as a fraction (0.1 = +-10%). 0 = a smooth, glassy stream; a little breaks it up into a rougher spray."))
	float SpeedJitter = 0.f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Atlas/Emitter", meta = (EditCondition = "Placement == EFluidEmitterPlacement::Nozzle", EditConditionHides,
		ToolTip = "Shape of the nozzle: a round Disc (Radius) or a Rectangle (Nozzle Extent). The nozzle lies across the arrow, shown as a box in the editor."))
	EFluidEmitterShape Shape = EFluidEmitterShape::Disc;

	/** B-051: keep the nozzle inside the volume box. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Atlas/Emitter", meta = (DisplayName = "Clamp To Volume", EditCondition = "Placement == EFluidEmitterPlacement::Nozzle", EditConditionHides,
		ToolTip = "On (default): the nozzle always stays inside its volume's box, half a particle spacing from the walls, so no particle is ever spawned on or outside a wall. Moved outside the box (dragged, by Blueprint, or attached to a moving actor), it keeps emitting from the nearest place inside the wall, pointing inward; a nozzle wider than the box is made smaller. The helper turns orange where the nozzle is clamped (grey: no volume to feed). It feeds one volume: the one its centre is in, else the volume on its own actor / its attach parent, else the nearest volume within half that volume's size.\nOff: the old behaviour: it feeds every volume its centre is inside, exactly as placed (a nozzle poking through a wall piles particles onto the wall)."))
	bool bClampToVolume = true;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Atlas/Emitter", meta = (ClampMin = "0.01", UIMin = "0.5", UIMax = "100", EditCondition = "Placement == EFluidEmitterPlacement::Nozzle && Shape == EFluidEmitterShape::Disc", EditConditionHides,
		ToolTip = "Disc nozzle radius, in this component's space (world units when it is not scaled). Should be at least about one particle spacing (1 / Target Density^(1/3) local units, 1.7 at the default 0.2), better 2 to 3."))
	float Radius = 5.f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Atlas/Emitter", meta = (ClampMin = "0.01", UIMin = "0.5", UIMax = "200", EditCondition = "Placement == EFluidEmitterPlacement::Nozzle && Shape == EFluidEmitterShape::Rectangle", EditConditionHides,
		ToolTip = "Rectangle nozzle half size across the arrow (X = along the component's Y axis, Y = along its Z axis), in this component's space (world units when it is not scaled)."))
	FVector2D NozzleExtent = FVector2D(10.f, 2.f);

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Atlas/Emitter", meta = (ClampMin = "0", UIMin = "0", UIMax = "3", Units = "s",
		ToolTip = "Seconds the stream takes to start: the flow (particles per second and the width of the stream) grows from nothing to full, at full speed. 0 = starts at once."))
	float FadeInTime = 0.25f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Atlas/Emitter", meta = (ClampMin = "0", UIMin = "0", UIMax = "3", Units = "s",
		ToolTip = "Seconds the stream takes to stop when the emitter stops (Enabled off, deactivated, Duration over, Stop After Particles reached, or the volume's pool nearly full): the flow and the width of the stream taper to nothing at the same speed, so it thins out naturally instead of the column breaking off and falling down at once. Stop After Particles and a filling pool start the fade early enough to end at the count / the pool size. 0 = stops at once."))
	float FadeOutTime = 0.75f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Atlas/Emitter", meta = (DisplayName = "Stop After Particles", ClampMin = "0", UIMin = "0", UIMax = "262144",
		ToolTip = "Stop after this many particles were spawned (0 = keep going). Counted per volume and per solver from Play, the last Restart or the last respawn of the volume. Particles that did not fit because the pool was full still count."))
	int32 MaxParticleCount = 0;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Atlas/Emitter", meta = (ClampMin = "0", UIMin = "0", UIMax = "60", Units = "s",
		ToolTip = "Emit for this many seconds after Play (or the last Restart), then stop (0 = keep going). The stream then fades out over Fade Out Time."))
	float Duration = 0.f;

	/** Start emitting again from zero: resets Stop After Particles and Duration. */
	UFUNCTION(BlueprintCallable, Category="Atlas/Emitter", meta = (ToolTip = "Start over: the Stop After Particles count and the Duration timer restart from zero, and the emitter is enabled."))
	void Restart();

	UFUNCTION(BlueprintCallable, Category="Atlas/Emitter", meta = (ToolTip = "Switch the emitter on or off (same as Enabled)."))
	void SetEmitterEnabled(bool bNewEnabled);

	/** True while this emitter spawns particles: Enabled, active, and within Duration. */
	UFUNCTION(BlueprintPure, Category="Atlas/Emitter", meta = (ToolTip = "True while the emitter spawns particles: Enabled, the component is active and the Duration has not run out. (It still stops on its own while the volume's pool is full.)"))
	bool IsEmitting() const;

	/** B-051: the volume this emitter feeds with Clamp To Volume on (Nozzle placement). None when there is none within reach or Clamp To Volume is off. */
	UFUNCTION(BlueprintPure, Category="Atlas/Emitter", meta = (ToolTip = "With Clamp To Volume on: the fluid volume this emitter feeds (the one its nozzle is in, else the one on its own actor, else the nearest within reach). None when Clamp To Volume is off, with Volume Face placement, or when no volume is near."))
	UFluidBoundingVolumeComponent* GetTargetVolume() const;

	/** B-051: true while Clamp To Volume moves, shrinks or turns the nozzle to keep it inside its volume. */
	UFUNCTION(BlueprintPure, Category="Atlas/Emitter", meta = (ToolTip = "True while Clamp To Volume moves, shrinks or turns the nozzle to keep it inside its volume's box (the editor helper is orange then)."))
	bool IsNozzleClamped() const;

	/** Bumped by Restart; the volumes reset their count of this emitter when it changes. */
	uint32 GetRestartCounter() const { return RestartCounter; }

protected:
	virtual void OnRegister() override;
	virtual void OnUnregister() override;
	virtual void BeginPlay() override;
	virtual void TickComponent(float DeltaTime, ELevelTick TickType, FActorComponentTickFunction* ThisTickFunction) override;
#if WITH_EDITOR
	virtual void PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent) override;
#endif

private:
	/** Sizes the editor helper shapes (nozzle box + arrow). */
	void UpdateVisualization();
	void FixSubobjectAttachment(USceneComponent* Child);

	/** B-051: picks the target volume (no caching). */
	UFluidBoundingVolumeComponent* FindTargetVolume() const;

	// B-051: target volume of the last search and the frame it was made in (GetTargetVolume searches once per frame).
	mutable TWeakObjectPtr<UFluidBoundingVolumeComponent> CachedTargetVolume;
	mutable uint64 CachedTargetFrame = MAX_uint64;

	// World time (seconds) when emitting started (BeginPlay / Restart), for Duration.
	double StartTime = 0.0;
	uint32 RestartCounter = 0;

	// Editor-only helper shapes (no collision, hidden in game). Must be UPROPERTYs, see UFluidBoundingVolumeComponent::Bounds.
	UPROPERTY()
	TObjectPtr<class UBoxComponent> NozzleShape;
	UPROPERTY()
	TObjectPtr<class UArrowComponent> DirectionArrow;
};
