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
		// B-034 (M5): thick, slow and sticky. The viscosity is solved implicitly (FluidViscosityIterations), so it is stable at
		// any value. Stiffness per step A = ViscosityStrength * TargetDensity * dt = 1200 * 0.2 / 60 (water 0.067), and
		// WallFriction 1 makes it stick to the ground (floors and collider tops; walls do not grip, so it does not climb or
		// coat them), so it piles up and creeps down a slope instead of sliding.
		// No yield: honey always flows, just slowly.
		OutSimulation.ViscosityStrength = 1200.f;
		OutSimulation.WallFriction = 1.f;
		OutSimulation.CollisionDampening = 0.1f; // barely bounces
		// Amber: absorbs blue strongly, green moderately, red little. Honey IOR is about 1.49.
		OutLook.ExtinctionCoeff = FVector3f(0.08f, 0.3f, 1.2f); // B-036: lower, so a thick body stays translucent amber
		OutLook.DensityMultiplier = 3.f;
		OutLook.IndexOfRefraction = 1.49f;
		OutLook.SurfaceSmoothing = 3.0f; // smoother, blobby surface
		// B-036 (M6): translucent amber body that glows when lit (in-scattering), a softer highlight than water.
		OutLook.ShadingModel = EFluidShadingModel::Scattering;
		OutLook.Roughness = 0.35f;
		OutLook.ScatteringColor = FLinearColor(0.3f, 0.13f, 0.01f);
		return true;

	case EFluidPresetType::Lava:
		// B-034: real lava is a Bingham material: it only flows where it is pushed harder than its yield stress, so it holds
		// its shape, keeps a thick, steep front, stops on gentle slopes and glides as one rigid mass over a thin sheared base
		// when the slope is steep. Viscosity 3000 (A = 10) is already past the point where the implicit viscosity gets any
		// thicker (6000 did nothing extra); the yield does the rest: 35 local units/s^2 holds it on slopes below about
		// 21 degrees (gravity 98.1 * sin(angle) < 35) and lets it slide on steeper ones. No wall friction: through the high
		// viscosity even 0.01 glued the layer touching a wall or the floor (lava hung on walls, the back of a sliding mass
		// stuck to the slope); the yield alone stops it on gentle slopes. No bounce.
		OutSimulation.ViscosityStrength = 3000.f;
		OutSimulation.YieldStrength = 35.f;
		OutSimulation.WallFriction = 0.f;
		OutSimulation.CollisionDampening = 0.05f; // no bounce
		// B-036 (M6): opaque and glowing (Emissive shading: no refraction, ExtinctionCoeff / DensityMultiplier / IOR unused).
		// Rough, matte, dark basalt crust broken by orange-yellow glowing cracks; thin streams stay molten. The point light
		// lets it light its surroundings (also through Lumen GI).
		OutLook.ExtinctionCoeff = FVector3f(1.2f, 3.0f, 5.0f);
		OutLook.DensityMultiplier = 4.f;
		OutLook.IndexOfRefraction = 1.6f;
		OutLook.SurfaceSmoothing = 3.0f;
		OutLook.ShadingModel = EFluidShadingModel::Emissive;
		OutLook.Roughness = 0.8f;
		OutLook.EmissiveColor = FLinearColor(1.f, 0.3f, 0.04f);
		OutLook.EmissiveIntensity = 8.f;
		OutLook.CrustAmount = 0.7f;
		OutLook.CrustScale = 6.f;
		OutLook.CrustColor = FLinearColor(0.035f, 0.03f, 0.028f);
		OutLook.FlowSpeed = 1.f;
		OutLook.GlowLightStrength = 1.5f;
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
