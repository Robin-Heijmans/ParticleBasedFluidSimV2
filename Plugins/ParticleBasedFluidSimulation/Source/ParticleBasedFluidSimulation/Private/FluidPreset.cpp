#include "FluidPreset.h"

#include "FluidBoundingVolume.h"
#include "UObject/UObjectIterator.h"

bool UFluidPreset::GetBuiltIn(EFluidPresetType Type, FFluidSimSettings& OutSimulation, FFluidLookSettings& OutLook)
{
	// Start from the plugin defaults (= water) so fields a preset does not mention keep sensible values.
	OutSimulation = FFluidSimSettings();
	OutLook = FFluidLookSettings();

	switch (Type)
	{
	case EFluidPresetType::Water:
		// The tuned defaults (B-027 / B-010). B-035 (M6) retunes the water look here AND in FFluidLookSettings.
		return true;

	case EFluidPresetType::Honey:
		// FIRST GUESS, tuned in M5 (B-034) and M6 (B-036).
		// Viscous: damping rate ~ ViscosityStrength * TargetDensity = 16 /s (water 4 /s). The explicit viscosity of the
		// current solver becomes unstable around ViscosityStrength * TargetDensity * dt ~ 1 (300 at TargetDensity 0.2),
		// so this stays at ~0.27 (also safe where the fluid is compressed to twice the rest density). M5 makes much
		// higher viscosity stable; then honey can be far thicker.
		OutSimulation.ViscosityStrength = 80.f;
		OutSimulation.CollisionDampening = 0.15f; // barely bounces
		// Amber: absorbs blue strongly, green moderately, red little. Honey IOR is about 1.49.
		OutLook.ExtinctionCoeff = FVector3f(0.25f, 0.9f, 3.0f);
		OutLook.DensityMultiplier = 3.f;
		OutLook.IndexOfRefraction = 1.49f;
		OutLook.SurfaceSmoothing = 3.0f; // smoother, blobby surface
		return true;

	case EFluidPresetType::Lava:
		// FIRST GUESS, tuned in M5 (B-034) and M6 (B-036: emissive glow, no refraction).
		// More viscous than honey, but kept moderate for the current explicit solver (~0.4 of the stability limit).
		OutSimulation.ViscosityStrength = 120.f;
		OutSimulation.CollisionDampening = 0.05f; // no bounce
		// Dark, nearly opaque, red-orange where thin. The glow comes with the emissive shading model in M6.
		OutLook.ExtinctionCoeff = FVector3f(1.2f, 3.0f, 5.0f);
		OutLook.DensityMultiplier = 4.f;
		OutLook.IndexOfRefraction = 1.6f;
		OutLook.SurfaceSmoothing = 3.0f;
		return true;

	case EFluidPresetType::Custom:
	default:
		return false;
	}
}

void UFluidPreset::CopyFromBuiltIn()
{
	FFluidSimSettings NewSimulation;
	FFluidLookSettings NewLook;
	if (!GetBuiltIn(BuiltInSource, NewSimulation, NewLook))
	{
		UE_LOG(LogTemp, Warning, TEXT("Atlas: %s: Custom has no built-in values. Pick Water, Honey or Lava in Built-In To Copy."), *GetName());
		return;
	}
	Modify();
	Simulation = NewSimulation;
	Look = NewLook;
#if WITH_EDITOR
	// Same path as an edit in the details panel: volumes using this asset update right away.
	FPropertyChangedEvent Event(nullptr, EPropertyChangeType::ValueSet);
	PostEditChangeProperty(Event);
#endif
}

#if WITH_EDITOR
void UFluidPreset::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
	Super::PostEditChangeProperty(PropertyChangedEvent);

	// Volumes (level instances, PIE copies and Blueprint templates) that use this asset re-apply it. They are not
	// marked dirty: a volume with a preset asset re-applies it whenever it is loaded anyway.
	for (TObjectIterator<UFluidBoundingVolumeComponent> It; It; ++It)
	{
		UFluidBoundingVolumeComponent* Volume = *It;
		if (!IsValid(Volume) || Volume->HasAnyFlags(RF_ClassDefaultObject) || Volume->PresetAsset != this) continue;
		Volume->RefreshFromPreset();
	}
}
#endif
