#include "FluidPreset.h"

#include "FluidBoundingVolume.h"
#include "UObject/UObjectIterator.h"

bool FFluidLookSettings::MigrateLegacyAbsorption(float RestDensity, float WorldScale)
{
	const bool bHasExtinction = ExtinctionCoeff_DEPRECATED.X != FluidLookUnsetMarker;
	const bool bHasMultiplier = DensityMultiplier_DEPRECATED != FluidLookUnsetMarker;
	if (!bHasExtinction && !bHasMultiplier) return false;

	// Pre-M6 defaults: a value that was not saved had the old class default.
	const FVector3f LegacyExtinction(0.9f, 0.32f, 0.14f);
	constexpr float LegacyMultiplier = 3.f;
	const FVector3f OldExtinction = bHasExtinction ? ExtinctionCoeff_DEPRECATED : LegacyExtinction;
	const float OldMultiplier = bHasMultiplier ? DensityMultiplier_DEPRECATED : LegacyMultiplier;
	ExtinctionCoeff_DEPRECATED = FVector3f(FluidLookUnsetMarker);
	DensityMultiplier_DEPRECATED = FluidLookUnsetMarker;

	if (OldExtinction.Equals(LegacyExtinction, 1e-4f) && FMath::IsNearlyEqual(OldMultiplier, LegacyMultiplier, 1e-4f))
	{
		// The old default water: becomes the new default (clear) water instead of keeping its murky old tint.
		Absorption = FFluidLookSettings().Absorption;
		return true;
	}
	// Old optical depth per local unit: density * DensityMultiplier * ExtinctionCoeff. New: density / RestDensity *
	// Absorption * metres per local unit (WorldScale / 100). Equal when:
	const float Factor = OldMultiplier * FMath::Max(RestDensity, 1e-6f) * 100.f / FMath::Max(WorldScale, 1e-6f);
	Absorption = OldExtinction * Factor;
	return true;
}

void UFluidPreset::PostLoad()
{
	Super::PostLoad();
	// A preset asset has no volume: use its own Target Density and scale 1 (exact for volumes at scale 1 with that
	// Target Density, which is what the asset was tuned on).
	if (Look.MigrateLegacyAbsorption(Simulation.TargetDensity, 1.f))
	{
		UE_LOG(LogTemp, Log, TEXT("Atlas: %s: converted the old Extinction Coeff / Density Multiplier into Absorption %s per metre (B-035). Save the asset to keep it."), *GetPathName(), *Look.Absorption.ToString());
	}
}

bool UFluidPreset::GetBuiltIn(EFluidPresetType Type, FFluidSimSettings& OutSimulation, FFluidLookSettings& OutLook)
{
	// Start from the plugin defaults (= water) so fields a preset does not mention keep sensible values.
	OutSimulation = FFluidSimSettings();
	OutLook = FFluidLookSettings();

	switch (Type)
	{
	case EFluidPresetType::Water:
		// The plugin defaults (B-027 / B-010 simulation). B-035 (M6): clear water = the FFluidLookSettings defaults:
		// physical absorption of pure water (per metre: red 0.45, green 0.06, blue 0.02), so it is glass clear in shallow
		// parts, the floor shows through a metre with only a faint cyan, and it turns blue only metres deep.
		return true;

	case EFluidPresetType::BlueWater:
		// Robin: clear water is a bit too clear for a showcase. Same simulation as Water; stylised absorption with the
		// same red > green > blue order as real water but ~9x stronger and bluer: at 0.5 m red keeps ~13%, green ~64%,
		// blue ~84% (cyan-blue); at 2 m it is a deep blue and the floor fades. Still refracts and stays see-through.
		OutLook.Absorption = FVector3f(4.0f, 0.9f, 0.35f);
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
		// Amber: absorbs blue strongly, green moderately, red little (per metre). A 10 cm layer keeps ~82% red, ~55% green,
		// ~5% blue (golden amber), half a metre ~37% red and ~5% green (deep red-brown): darker where it is thick, light
		// shining through thin parts. Honey IOR is about 1.49.
		OutLook.Absorption = FVector3f(2.f, 6.f, 30.f);
		OutLook.IndexOfRefraction = 1.49f;
		OutLook.SurfaceSmoothing = 3.0f; // smoother, blobby surface
		// B-036 (M6): translucent amber body, a little cloudy (in-scattering), a softer highlight than water.
		OutLook.ShadingModel = EFluidShadingModel::Scattering;
		OutLook.Roughness = 0.3f;
		OutLook.ScatteringColor = FLinearColor(0.05f, 0.016f, 0.0015f);
		// B-058: honey flows in smooth, broad folds, not in the fine ripples of water.
		OutLook.FlowRipples = 0.5f;
		OutLook.FlowRippleSize = 5.f;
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
		// B-036 (M6): opaque and glowing (Emissive shading: no refraction; Absorption and IOR unused).
		// Rough, matte, nearly black basalt crust covering most of the surface, broken by narrow orange-yellow glowing
		// cracks; thin streams stay molten. The glow keeps its on-screen brightness in dark and sunny scenes (exposure
		// independence 0.9). The point light lets it light its surroundings (also through Lumen GI).
		OutLook.Absorption = FVector3f(50.f, 150.f, 250.f);
		OutLook.IndexOfRefraction = 1.6f;
		OutLook.SurfaceSmoothing = 3.0f;
		OutLook.ShadingModel = EFluidShadingModel::Emissive;
		OutLook.Roughness = 0.8f;
		OutLook.EmissiveColor = FLinearColor(1.f, 0.3f, 0.04f);
		OutLook.EmissiveIntensity = 8.f;
		OutLook.EmissiveExposureIndependence = 0.9f;
		OutLook.CrustAmount = 0.85f;
		OutLook.CrustScale = 6.f;
		OutLook.CrustColor = FLinearColor(0.02f, 0.018f, 0.017f);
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
