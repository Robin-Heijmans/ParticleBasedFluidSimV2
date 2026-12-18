#pragma once

#include "CoreMinimal.h"
#include "Engine/DataAsset.h"
#include "FluidSimulationSystem.h"

#include "FluidPreset.generated.h"

/** Built-in liquids (B-033). Their values live in C++ (UFluidPreset::GetBuiltIn), so no asset is needed. B-053: the molten metals use the Metal shading model. */
UENUM(BlueprintType)
enum class EFluidPresetType : uint8
{
	Custom UMETA(ToolTip = "Your own values. Picking Custom keeps the current values; editing a liquid value of a preset switches to Custom."),
	Water  UMETA(ToolTip = "Clear water (the plugin defaults)."),
	Honey  UMETA(ToolTip = "Thick, sticky, amber honey: flows slowly and piles up; translucent with a soft highlight."),
	Lava   UMETA(ToolTip = "Very thick lava: even slower than honey; opaque, a dark crust with glowing cracks, lights its surroundings."),
	BlueWater UMETA(DisplayName = "Blue Water", ToolTip = "Water with a clearly blue tint, like a pool or tropical sea: same flow as Water, about 10x the colour of real water so even a shallow pool reads blue."),
	MoltenIron    UMETA(DisplayName = "Molten Iron", ToolTip = "Molten iron / steel as poured at about 1600 C: runny like water, a blinding yellow-white glow with a grey mirror sheen, dark slag specks that gather into a dull skin where it rests. Lights its surroundings."),
	MoltenGold    UMETA(DisplayName = "Molten Gold", ToolTip = "Molten gold as poured at about 1100-1200 C: runny like water, an orange glow under a strongly gold-tinted mirror reflection. Gold does not oxidise, so it stays a clean mirror when it rests."),
	MoltenBronze  UMETA(DisplayName = "Molten Bronze", ToolTip = "Molten bronze (copper + tin) as poured at about 1100-1150 C: runny like water, a deep orange glow with a warm copper-coloured reflection, and a thick dull dross skin that forms quickly where it rests."),
	MoltenBismuth UMETA(DisplayName = "Molten Bismuth", ToolTip = "Molten bismuth just above its low melting point (271 C, too cool to glow): a bright silvery-pink mirror like mercury, with rainbow oxide colours (gold, magenta, blue) spreading over the surface where it rests."),
};

/**
 * A liquid as data (B-033): simulation + look values that a fluid volume copies when the preset is picked.
 * Create one with Content Browser > Add > Miscellaneous > Data Asset > Atlas Fluid Preset, press "Copy From Built-In"
 * to start from water/honey/lava, tweak, and assign it to a volume's Preset Asset.
 *
 * Applying a preset copies the liquid values only. Gravity, Target Density and Smoothing Radius stay as set on the
 * volume (they belong to the scene and to the particle spacing); Viscosity Strength is rescaled to the volume's
 * Target Density so the liquid is just as thick at any particle spacing.
 */
UCLASS(BlueprintType, meta = (DisplayName = "Atlas Fluid Preset"))
class PARTICLEBASEDFLUIDSIMULATION_API UFluidPreset : public UPrimaryDataAsset
{
	GENERATED_BODY()

public:
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Atlas/Simulation", meta = (DisplayName = "Fluid Settings",
		ToolTip = "Simulation values of this liquid. Gravity, Target Density and Smoothing Radius are NOT copied to the volume (they depend on the scene and the particle spacing); Viscosity Strength is meant for the Target Density stored here and is rescaled to the volume's Target Density."))
	FFluidSimSettings Simulation;

	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Atlas/Rendering", meta = (ToolTip = "How this liquid looks (colour/absorption, refraction, surface smoothing)."))
	FFluidLookSettings Look;

	/** Built-in liquid that "Copy From Built-In" copies into this asset. */
	UPROPERTY(EditAnywhere, Category = "Atlas/Preset", meta = (DisplayName = "Built-In To Copy",
		ToolTip = "Built-in liquid that Copy From Built-In copies into this asset (overwrites Fluid Settings and Look)."))
	EFluidPresetType BuiltInSource = EFluidPresetType::Water;

	/** Overwrite Simulation and Look with the values of BuiltInSource. */
	UFUNCTION(CallInEditor, Category = "Atlas/Preset", meta = (DisplayName = "Copy From Built-In",
		ToolTip = "Overwrite Fluid Settings and Look with the values of the built-in liquid chosen in Built-In To Copy."))
	void CopyFromBuiltIn();

	/**
	 * Values of a built-in liquid. Returns false for Custom (no values).
	 * Water = the struct defaults (the tuned plugin defaults). Honey/Lava simulation values tuned in M5 (B-034); look values in M6.
	 * Molten metals (B-053): Metal shading model, look values from the B-053 research (BACKLOG.md).
	 */
	static bool GetBuiltIn(EFluidPresetType Type, FFluidSimSettings& OutSimulation, FFluidLookSettings& OutLook);

	/** B-035: converts a pre-M6 Look (ExtinctionCoeff / DensityMultiplier) into Absorption per metre. */
	virtual void PostLoad() override;

#if WITH_EDITOR
	/** Volumes that use this asset pick up the edit right away. */
	virtual void PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent) override;
#endif
};
