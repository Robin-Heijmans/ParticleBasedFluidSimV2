#pragma once

#include "CoreMinimal.h"

#include "FluidSurfaceWaves.generated.h"

/**
 * B-038 (M7): render-only surface waves, part of FFluidLookSettings (and so of a liquid preset).
 * The raymarcher (FluidMarch.usf ApplySurfaceWaves) tilts the normal of the fluid's top surface with a sum of four Gerstner
 * waves and shifts the point where they are looked up as if the surface were raised by the wave height (parallax), so the
 * waves have depth without moving any particle. They only appear on surfaces that face up (against gravity), and fade out
 * near closed walls and where the fluid is thin, so they do not look painted on. Costs nothing when off.
 * (Simulated waves that move the particles are a separate feature of the simulation.)
 * Lengths are in the volume's unscaled local units (like Crust Scale): the waves scale with the actor, like the fluid.
 */
USTRUCT(BlueprintType)
struct PARTICLEBASEDFLUIDSIMULATION_API FFluidWaveSettings
{
	GENERATED_BODY()

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Look", meta=(DisplayName="Enable Waves",
		ToolTip="Draw animated waves on the top surface of the fluid (sea, lake, pool). Visual only: the particles do not move, so the waves do not push anything and the fluid's outline does not change. Only on surfaces facing up; they fade out near the box walls and where the fluid is thin. Transparent and Scattering shading only (not on lava). No cost when off."))
	bool bEnabled = false;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Look", meta=(EditCondition="bEnabled", ClampMin="0", UIMin="0", UIMax="4",
		ToolTip="Height of the largest wave (crest above the mean surface), in the volume's local units. Keep it well below the depth of the water. 0.4 = gentle ripples on the default 64 unit box; 1-2 = a choppy lake."))
	float Amplitude = 0.4f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Look", meta=(EditCondition="bEnabled", ClampMin="1", UIMin="2", UIMax="200",
		ToolTip="Distance from crest to crest of the largest wave, in local units. Three smaller waves (about 0.6x, 0.33x and 0.2x as long) are added for detail. Steepness = Amplitude / Wavelength: above ~0.05 the waves look rough."))
	float Wavelength = 24.f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Look", meta=(EditCondition="bEnabled", ClampMin="0", UIMin="0", UIMax="4",
		ToolTip="How fast the waves travel. 1 = the real speed of deep-water waves of this length under the volume's gravity (long waves travel faster than short ones). 0 = frozen."))
	float Speed = 1.f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Look", meta=(EditCondition="bEnabled", UIMin="-180", UIMax="180", Units="Degrees",
		ToolTip="Direction the waves travel in, in degrees around the up axis (against gravity), measured from the volume's local X axis (the red arrow) towards its Y axis. The smaller waves spread around it."))
	float Direction = 0.f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Look", meta=(EditCondition="bEnabled", ClampMin="0", ClampMax="1", UIMin="0", UIMax="1",
		ToolTip="Shape of the waves. 0 = round, sine-shaped waves; 1 = sharp crests and wide, flat troughs (like wind-driven sea waves)."))
	float Choppiness = 0.4f;

	bool operator==(const FFluidWaveSettings& Other) const
	{
		return bEnabled == Other.bEnabled && Amplitude == Other.Amplitude && Wavelength == Other.Wavelength && Speed == Other.Speed
			&& Direction == Other.Direction && Choppiness == Other.Choppiness;
	}
	bool operator!=(const FFluidWaveSettings& Other) const { return !(*this == Other); }
};
