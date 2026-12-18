#pragma once

#include "CoreMinimal.h"
#include "FluidParticle.h"
#include "SpatialLookup.h"
#include "FluidGPUSettings.h"
#include "FluidSurfaceWaves.h" // B-038 FFluidWaveSettings

#include "FluidSimulationSystem.generated.h"

// Simulation space (shared by the CPU and GPU solver):
// particles live in the UNSCALED local space of the volume's Bounds box, i.e. in [-BoxExtent, +BoxExtent]
// (UBoxComponent::GetUnscaledBoxExtent). All settings below are in those local units. The Bounds world
// transform (location, rotation, scale) is only applied when drawing and when transforming colliders into
// this space, so scaling the actor scales the fluid visually without changing its behaviour.

USTRUCT(BlueprintType)
struct PARTICLEBASEDFLUIDSIMULATION_API FFluidSimSettings
{
    GENERATED_BODY()

    /** Gravity acceleration. The direction is in world space and is rotated into the volume; the magnitude is not scaled by the volume's scale (unless Scale Gravity With Volume is on). */
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Fluid", meta=(ToolTip="Gravity acceleration (local units/s^2). Direction in world space, rotated into the volume. Not affected by the volume's scale unless Scale Gravity With Volume is on. Presets never change it."))
    FVector Gravity = FVector(0.0f, 0.0f, -98.1f);

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Fluid", meta=(ClampMin="0", UIMin="0", UIMax="50000",
        ToolTip="Stiffness (local units^2/s^2): how strongly particles push apart when the density is above Target Density (it never pulls them together). Higher = less squashed at the bottom of deep water, but too high makes the fluid jitter at the fixed 60 Hz step, especially with a small Smoothing Radius."))
    float PressureAmplifier = 20000.f;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Fluid", meta=(ClampMin="0.0001", UIMin="0.01", UIMax="1",
        ToolTip="Rest density (particles per cubic local unit, each particle has mass 1). Roughly 1 / (particle spacing^3) of the fluid at rest: 0.2 means about 1.7 units between particles. Keep it between about 5 / Smoothing Radius^3 and 15 / Smoothing Radius^3 (20 to 60 neighbours per particle). If it is much higher than the particles can reach, only the near pressure holds the fluid up and it ends up flatter and denser; much lower and a densely spawned fluid bursts apart at the start. Presets never change it (it depends on your particle spacing)."))
    float TargetDensity = 0.2f;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Fluid", meta=(ClampMin="0", UIMin="0", UIMax="2000",
        ToolTip="Near-pressure stiffness (local units^2/s^2). A short-range force that only ever pushes particles apart, so they cannot clump together or collapse into one point. Raise it if particles bunch up; too high makes the surface grainy."))
    float NearPressureMultiplier = 300.f;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Fluid", meta=(ClampMin="0", ClampMax="1", UIMin="0", UIMax="1",
        ToolTip="Fraction of the normal velocity kept when a particle bounces off a wall or collider (0 = no bounce, 1 = full bounce). Thick liquids bounce less."))
    float CollisionDampening = 0.6f;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Fluid", meta=(ClampMin="0.01", UIMin="0.5", UIMax="20",
        ToolTip="SPH smoothing radius in unscaled volume units (the volume's scale does not change it): how far a particle feels its neighbours. Also used to build the rendered surface. About 2 to 3 times the particle spacing works well. Presets never change it (it depends on your particle spacing)."))
    float SmoothingRadius = 4.f;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Fluid", meta=(ClampMin="0", UIMin="0", UIMax="200",
        ToolTip="How strongly neighbouring particles drag each other's velocity along: thick, slow liquids such as honey and lava have a high value (water 20). Stable at any value: above about 0.1 / (Target Density * time step) (30 at the default Target Density 0.2) an implicit solver takes over that cannot explode, and costs one more pass over the neighbours per doubling of the viscosity, up to 3 passes (about 0.45 ms each at 262144 particles). Above about 1200 (at Target Density 0.2) it hardly gets thicker: use Yield Strength to make a liquid hold its shape."))
    float ViscosityStrength = 20.f;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Fluid", meta=(ClampMin="0", ClampMax="1", UIMin="0", UIMax="1",
        ToolTip="How much the liquid grips the ground: the floor of the volume and the tops of colliders (0 = slides freely, like water and lava; 1 = no slip, like honey, which sticks and piles up). Only surfaces that carry the liquid's weight grip (fully for a floor, less the more it is tilted); vertical walls and ceilings never do, so a sticky liquid does not climb, coat or hang on walls. Acts only on the thin layer of particles touching the surface (within half a Smoothing Radius) and only along it. Works through the viscosity: for very thick liquids small values (0.01 to 0.05) already grip noticeably."))
    float WallFriction = 0.f;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Fluid", meta=(ClampMin="0", UIMin="0", UIMax="100",
        ToolTip="Yield strength (local units/s^2, compare with gravity 98.1), 0 = off (water, honey). Like real lava (a Bingham material), the liquid stays put until it is pushed harder than this: it holds its shape, keeps a thick, steep front and stops on gentle slopes, but slides as one mass when a slope or push is strong enough. Only resting or supported liquid is held (a free fall is hardly slowed). On a slope it flows when gravity * sin(slope angle) is above this value: 35 flows on slopes steeper than about 21 degrees. Costs nothing extra."))
    float YieldStrength = 0.f;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Fluid", meta=(ClampMin="0", UIMin="0", UIMax="50",
        ToolTip="Extra push-out velocity per unit of penetration depth when a particle ends up inside a collider (physics objects pushing into the fluid)."))
    float PenetrationStrength = 10.f;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Fluid", meta=(ClampMin="0", UIMin="0", UIMax="2500",
        ToolTip="Surface tension (local units/s^2, compare with gravity 98.1), 0 = off (water, honey, lava; costs nothing). How hard the surface pulls the liquid together, for molten metals (Molten presets: 1000 to 2000): a pour gathers into one round puddle with a thick, rounded edge, a stream on a floor stays a narrow rivulet with a rounded front, splashes fly as round blobs. Below about 800 the liquid still spreads thin. Beads are a few Smoothing Radii across (it follows the particle size, not real-world values). Walls and colliders do not attract the liquid: it does not wet them. Capped at 275 x Smoothing Radius^2 (2475 at radius 3) for the fixed 60 Hz step. The extra maths is almost free; a compact body has more neighbours per particle, which costs some time with very many particles."))
    float SurfaceTension = 0.f;

    /**
     * Copies the liquid values (what a preset sets) from Source. Keeps the values that belong to the scene or to the
     * particle spacing: Gravity, TargetDensity and SmoothingRadius.
     */
    void CopyLiquidValuesFrom(const FFluidSimSettings& Source)
    {
        PressureAmplifier = Source.PressureAmplifier;
        NearPressureMultiplier = Source.NearPressureMultiplier;
        CollisionDampening = Source.CollisionDampening;
        ViscosityStrength = Source.ViscosityStrength;
        WallFriction = Source.WallFriction;
        YieldStrength = Source.YieldStrength;
        PenetrationStrength = Source.PenetrationStrength;
        SurfaceTension = Source.SurfaceTension;
    }
    /** True if the liquid values (see CopyLiquidValuesFrom) equal Other's. */
    bool LiquidValuesEqual(const FFluidSimSettings& Other) const
    {
        return PressureAmplifier == Other.PressureAmplifier && NearPressureMultiplier == Other.NearPressureMultiplier
            && CollisionDampening == Other.CollisionDampening && ViscosityStrength == Other.ViscosityStrength
            && WallFriction == Other.WallFriction && YieldStrength == Other.YieldStrength
            && PenetrationStrength == Other.PenetrationStrength && SurfaceTension == Other.SurfaceTension;
    }
};

/** How the fluid surface and body are shaded (B-036). */
UENUM(BlueprintType)
enum class EFluidShadingModel : uint8
{
    Transparent UMETA(ToolTip="Clear liquid such as water: refraction through the body, coloured by Absorption, glossy surface."),
    Scattering  UMETA(ToolTip="Translucent, cloudy liquid such as honey: like Transparent, plus light scattered inside the body (Scattering Color) and a rougher surface."),
    Emissive    UMETA(ToolTip="Opaque, glowing liquid such as lava: no refraction or see-through, a rough, mostly matte surface, a dark cooled crust (Crust Amount) with glowing cracks (Emissive Color / Intensity)."),
    Metal       UMETA(ToolTip="Molten metal (B-053): opaque and mirror-like with a coloured reflection (Metal Reflectance), glowing by its temperature (Emissive Color / Intensity, weaker at grazing angles where the reflection takes over), a dull oxide skin where it rests (Crust Amount / Color) and an optional rainbow oxide film (Oxide Iridescence, bismuth)."),
};

/** "Not loaded" marker of the deprecated look properties (no real value can be this). */
static constexpr float FluidLookUnsetMarker = -1.0e30f;

/**
 * How the fluid looks (B-012). Part of a liquid preset (UFluidPreset). Defaults = water.
 * B-036 (M6): Shading Model picks transparent water, scattering honey or opaque glowing lava.
 * B-035 (M6): absorption is physical: per metre of liquid in the world, independent of the particle spacing.
 */
USTRUCT(BlueprintType)
struct PARTICLEBASEDFLUIDSIMULATION_API FFluidLookSettings
{
    GENERATED_BODY()

    // B-035: Absorption is per WORLD metre of liquid at rest density. The renderer divides the density field by the
    // volume's Target Density (fill fraction ~1 inside the liquid, whatever the particle spacing) and converts local
    // distances to world metres through the Bounds transform (1 local unit = scale centimetres). So the same depth of
    // water in the world gets the same tint in both Scale Modes; a volume scaled up in Scale Everything is a deeper
    // pool in the world and looks deeper.
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Look", meta=(DisplayName="Absorption (per metre)", ClampMin="0", UIMin="0", UIMax="100",
        ToolTip="How much light the liquid absorbs per metre (in the world) of liquid it passes through, per colour channel (R, G, B). Light that passes through d metres keeps exp(-Absorption * d) of each channel, so the liquid takes the colour of its LOWEST channels. Real water: about (0.45, 0.06, 0.02): glass clear in a glass, a light cyan-blue only metres deep. Honey absorbs blue most (amber, dark when thick). Independent of the volume's scale and particle spacing: the same depth in the world looks the same."))
    FVector3f Absorption = FVector3f(0.45f, 0.06f, 0.02f);

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Look", meta=(ClampMin="1.0", ClampMax="3.0", UIMin="1.0", UIMax="2.0",
        ToolTip="Index of refraction: how much the fluid bends the view through it. Water 1.33, honey about 1.49, 1 = no bending."))
    float IndexOfRefraction = 1.33f;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Look", meta=(ClampMin="0.0", UIMin="0.0", UIMax="4.0",
        ToolTip="How much the surface is smoothed, in the same local units as the smoothing radius. 0 shows every particle as its own bump; higher values merge them into one smooth body of fluid (too high rounds off splashes)."))
    float SurfaceSmoothing = 2.5f;

    // ---- B-036: shading model ----
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Look", meta=(
        ToolTip="How the fluid is shaded. Transparent: clear liquid (water). Scattering: translucent, cloudy liquid (honey). Emissive: opaque, glowing liquid with a cooled crust (lava). Metal: opaque, mirror-like molten metal that glows by its temperature (iron, gold, bronze, bismuth)."))
    EFluidShadingModel ShadingModel = EFluidShadingModel::Transparent;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Look", meta=(ClampMin="0.02", ClampMax="1.0", UIMin="0.02", UIMax="1.0",
        ToolTip="Surface roughness. Low (water 0.07) = small, sharp sun highlight and a mirror-like sky reflection. High (lava 0.8) = broad, weak highlight and almost no reflection (matte)."))
    float Roughness = 0.07f;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Look", meta=(EditCondition="ShadingModel == EFluidShadingModel::Scattering", EditConditionHides,
        ToolTip="Scattering only. Colour of the light scattered inside the liquid (its 'body colour' when lit, e.g. amber for honey). Black = no scattering (same as Transparent). Brighter = cloudier."))
    FLinearColor ScatteringColor = FLinearColor(0.f, 0.f, 0.f);

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Look", meta=(EditCondition="ShadingModel == EFluidShadingModel::Emissive || ShadingModel == EFluidShadingModel::Metal", EditConditionHides,
        ToolTip="Emissive and Metal. Colour of the glow at medium heat (orange for lava; the blackbody colour of its temperature for a molten metal). Cooler parts get deeper red, the hottest cracks and thin streams go towards yellow-white, like a glowing (blackbody) material."))
    FLinearColor EmissiveColor = FLinearColor(1.f, 0.32f, 0.05f);

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Look", meta=(EditCondition="ShadingModel == EFluidShadingModel::Emissive || ShadingModel == EFluidShadingModel::Metal", EditConditionHides, ClampMin="0", UIMin="0", UIMax="200",
        ToolTip="Emissive and Metal. Brightness of the hottest glow, in nits (cd/m2, like a material's Emissive input with 'Extend default luminance range'). Also sets the strength of the glow light. How bright it looks on screen depends on Emissive Exposure Independence: at 0 it is physical (auto exposure makes it look much brighter in a dark scene than in daylight), at 1 it looks the same in every scene, as bright as these nits look in a dimly lit room."))
    float EmissiveIntensity = 0.f;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Look", meta=(EditCondition="ShadingModel == EFluidShadingModel::Emissive || ShadingModel == EFluidShadingModel::Metal", EditConditionHides, ClampMin="0", ClampMax="1", UIMin="0", UIMax="1",
        ToolTip="Emissive and Metal. How much the glow ignores the camera's exposure. 0 = physical nits: after auto exposure the glow looks blinding in a dark scene and is barely visible in sunlight. 1 = the glow looks equally bright on screen in a dark cave and in full daylight (it no longer follows the scene's brightness). In between, a dark scene still makes it glow a bit more. Lava preset 0.9. Does not change the glow light (that stays physical)."))
    float EmissiveExposureIndependence = 0.f;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Look", meta=(EditCondition="ShadingModel == EFluidShadingModel::Emissive || ShadingModel == EFluidShadingModel::Metal", EditConditionHides, ClampMin="0", ClampMax="1", UIMin="0", UIMax="1",
        ToolTip="Emissive and Metal. How much of the surface is covered by dark, cooled crust. 0 = all molten and glowing; 1 = mostly solid crust with thin glowing cracks. Thin streams and the sides of the flow stay hotter than the top. Metal: the dull oxide skin / dross that forms on resting metal (moving metal stays bright)."))
    float CrustAmount = 0.f;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Look", meta=(EditCondition="ShadingModel == EFluidShadingModel::Emissive || ShadingModel == EFluidShadingModel::Metal", EditConditionHides, ClampMin="0.1", UIMin="1", UIMax="50",
        ToolTip="Emissive and Metal. Size of the crust plates, in unscaled local units of the volume (scales with the actor, like the fluid)."))
    float CrustScale = 8.f;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Look", meta=(EditCondition="ShadingModel == EFluidShadingModel::Emissive || ShadingModel == EFluidShadingModel::Metal", EditConditionHides,
        ToolTip="Emissive and Metal. Colour (albedo) of the cooled crust, lit by the sun and sky. Dark grey-brown for basalt. Metal: colour of the oxide skin / dross."))
    FLinearColor CrustColor = FLinearColor(0.035f, 0.03f, 0.028f);

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Look", meta=(EditCondition="ShadingModel == EFluidShadingModel::Emissive || ShadingModel == EFluidShadingModel::Metal", EditConditionHides, ClampMin="0", UIMin="0", UIMax="2",
        ToolTip="Emissive and Metal. How fast the crust pattern and the glow slowly churn and drift (1 = default, 0 = frozen)."))
    float FlowSpeed = 1.f;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Look", meta=(EditCondition="ShadingModel == EFluidShadingModel::Emissive || ShadingModel == EFluidShadingModel::Metal", EditConditionHides, ClampMin="0", UIMin="0", UIMax="10",
        ToolTip="Emissive and Metal. Strength of a point light the volume adds so the glowing fluid lights its surroundings (also through Lumen global illumination). 1 = about as much light as a pool of this glow covering the volume's floor gives off; it follows Emissive Intensity and the volume size. Coloured by Emissive Color. 0 = no light. The light sits in the lower half of the volume."))
    float GlowLightStrength = 0.f;

    // ---- B-053: molten metal ----
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Look", meta=(EditCondition="ShadingModel == EFluidShadingModel::Metal", EditConditionHides,
        ToolTip="Metal only. Colour of the mirror reflection looking straight at the surface (the metal's specular colour, F0); towards grazing angles every metal reflects white. Liquid iron grey (about 0.6), gold yellow, bronze warm copper, bismuth silvery-pink."))
    FLinearColor MetalReflectance = FLinearColor(0.6f, 0.58f, 0.55f);

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Look", meta=(EditCondition="ShadingModel == EFluidShadingModel::Metal", EditConditionHides, ClampMin="0", ClampMax="1", UIMin="0", UIMax="1",
        ToolTip="Metal only. Rainbow colours of a thin, clear oxide film that grows on resting metal (thin-film interference, like bismuth crystals or tempered steel): gold, magenta, blue and green bands where the film is thicker. Moving metal stays clean. 0 = off."))
    float Iridescence = 0.f;

    // ---- B-038 / B-058 (M7): surface motion detail (render only) ----
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Look", meta=(
        ToolTip="Animated waves on the top surface (sea, lake, pool). Visual only: the particles do not move. Off by default; no cost when off."))
    FFluidWaveSettings Waves;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Look", meta=(EditCondition="ShadingModel != EFluidShadingModel::Emissive", ClampMin="0", UIMin="0", UIMax="2",
        ToolTip="Transparent, Scattering and Metal (not Emissive). Small ripples and streaks on the surface of MOVING fluid, stretched along and carried by the local flow, so a river, a jet or a stirred pool reads as flowing instead of as still glass. Still fluid stays smooth. 0 = off (saves a little GPU time); 1 = water; lower for thick liquids."))
    float FlowRipples = 1.f;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Look", meta=(EditCondition="ShadingModel != EFluidShadingModel::Emissive && FlowRipples > 0", ClampMin="0.1", UIMin="0.5", UIMax="20",
        ToolTip="Size of the flow ripples across the flow, in the volume's local units (they are about 3 times longer along the flow). Scales with the actor, like the fluid."))
    float FlowRippleSize = 3.f;

    // ---- Deprecated (B-035) ----
    // Before M6 the absorption was per LOCAL unit of raw density (ExtinctionCoeff * DensityMultiplier * density * local
    // distance). Values saved under those names load here (UHT strips "_DEPRECATED"); MigrateLegacyAbsorption converts
    // them into Absorption and resets the "not loaded" marker. Never saved again.
    UPROPERTY()
    FVector3f ExtinctionCoeff_DEPRECATED = FVector3f(FluidLookUnsetMarker);
    UPROPERTY()
    float DensityMultiplier_DEPRECATED = FluidLookUnsetMarker;

    /**
     * B-035: converts pre-M6 ExtinctionCoeff / DensityMultiplier (if any were loaded) into Absorption so the liquid
     * keeps its look: Absorption = ExtinctionCoeff * DensityMultiplier * RestDensity * 100 / WorldScale (per metre).
     * RestDensity = the volume's Target Density, WorldScale = world centimetres per local unit of the volume (its
     * scale; 1 in Extend Area). A value that was not saved is the old default (0.9, 0.32, 0.14) / 3. The old default
     * water (both at their defaults) becomes the new clear water. Idempotent. Returns true if it converted something.
     */
    bool MigrateLegacyAbsorption(float RestDensity, float WorldScale);

    bool operator==(const FFluidLookSettings& Other) const
    {
        return Absorption == Other.Absorption
            && IndexOfRefraction == Other.IndexOfRefraction && SurfaceSmoothing == Other.SurfaceSmoothing
            && ShadingModel == Other.ShadingModel && Roughness == Other.Roughness && ScatteringColor == Other.ScatteringColor
            && EmissiveColor == Other.EmissiveColor && EmissiveIntensity == Other.EmissiveIntensity
            && EmissiveExposureIndependence == Other.EmissiveExposureIndependence && CrustAmount == Other.CrustAmount
            && CrustScale == Other.CrustScale && CrustColor == Other.CrustColor && FlowSpeed == Other.FlowSpeed
            && GlowLightStrength == Other.GlowLightStrength
            && MetalReflectance == Other.MetalReflectance && Iridescence == Other.Iridescence // B-053
            && Waves == Other.Waves && FlowRipples == Other.FlowRipples && FlowRippleSize == Other.FlowRippleSize; // B-038 / B-058
    }
    bool operator!=(const FFluidLookSettings& Other) const { return !(*this == Other); }
};

/**
 * Raymarch quality and cost of the rendered fluid (B-012). Not part of a preset: picking a liquid does not change how
 * much GPU time the fluid costs.
 */
USTRUCT(BlueprintType)
struct PARTICLEBASEDFLUIDSIMULATION_API FFluidRenderQualitySettings
{
    GENERATED_BODY()

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Quality", meta=(ClampMin="16", ClampMax="256", UIMin="32", UIMax="192",
        ToolTip="Resolution (texels per axis) of the 3D density texture the surface is raymarched through. Higher gives finer detail but costs GPU time and memory (cost grows with the cube of this value). 128 is a good default."))
    int32 DensityMapResolution = 128;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Quality", meta=(DisplayName="Max Refractions", ClampMin="0", ClampMax="16", UIMin="0", UIMax="8",
        ToolTip="Maximum number of surface refractions/reflections followed per pixel. Higher is more realistic but slower."))
    int32 NumRefractions = 4;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Quality", meta=(ClampMin="0.001", UIMin="0.05", UIMax="2",
        ToolTip="Raymarch step size (local units) when searching for the fluid surface. Smaller finds thin splashes more reliably but is slower. Never smaller than half a density map texel (that is used instead)."))
    float MarchStepSize = 0.25f;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Quality", meta=(ClampMin="0.001", UIMin="0.05", UIMax="2",
        ToolTip="Step size (local units) for the final light/absorption ray after the last refraction. Smaller is more accurate but slower. Never smaller than half a density map texel."))
    float LightStepSize = 0.25f;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Quality", meta=(ClampMin="0.001", UIMin="0.05", UIMax="2",
        ToolTip="Step size (local units) used to measure fluid thickness along refracted/reflected rays. Smaller is more accurate but slower. Never smaller than half a density map texel."))
    float DensityStepSize = 0.25f;
};

/**
 * Densities are clamped to at least this fraction of TargetDensity before the pressure force divides by them
 * (CPU and GPU, see FluidMath.usf MIN_DENSITY_FRACTION). Every particle counts itself, so a density is never 0;
 * the floor only keeps the 1/density^2 factor of a lonely splashing particle from turning into a huge kick.
 */
static constexpr float FluidMinDensityFraction = 0.25f;
/** Absolute floor for the divisions above (also used for near densities), in case TargetDensity is 0. */
static constexpr float FluidMinDensityAbsolute = 1e-6f;
/** Neighbours closer than this fraction of the smoothing radius count as coincident (pseudo-random push direction, see FluidMath.usf COINCIDENT_DISTANCE). */
static constexpr float FluidCoincidentDistance = 1e-4f;
/** Particles clamped to a wall of the volume end up 1-2x this fraction of the smoothing radius inside it, different per particle (see FluidMath.usf WALL_INSET). */
static constexpr float FluidWallInset = 1e-3f;
/** Look-ahead time (s) of the predicted positions used for the neighbour search, density and pressure (FluidMath.usf LOOK_AHEAD_TIME). */
static constexpr float FluidLookAheadTime = 1.f / 120.f;
/**
 * Wall friction (B-034) acts on the particles within this fraction of the smoothing radius of a wall or collider (the
 * layer touching it), see FluidMath.usf WALL_FRICTION_LAYER.
 */
static constexpr float FluidWallFrictionLayer = 0.5f;
// Impact damping (alpha of Monaghan's artificial viscosity between approaching neighbours, B-039 follow-up). IMPACT_DAMPING
// in FluidMath.usf. Takes the bounce out of fast impacts and does nothing to fluid at rest or moving apart.
static constexpr float FluidImpactDamping = 0.08f;

// Colliders are defined in FluidGPUSettings.h (FFluidColliderGPU); the CPU solver uses the same struct.
using FFluidCollider = FFluidColliderGPU;

class FFluidSimulationSystem
{
public:
    FFluidSimulationSystem();
    /** InCapacity (B-039): size of the particle pool (spawned + emitted particles), at least InParticles.Num(). */
    void InitializeParticles(TArray<FParticle>& InParticles, FVector& MinB, FVector& MaxB, int32 InCapacity);
    /**
     * B-039: appends the particles the emitters spawn in fixed step Step of this frame (planned by FluidScheduleEmitters)
     * at the end of the pool, until it is full. Call before StepSimulation. Mirrors EmitParticles in FluidMath.usf.
     */
    void EmitParticles(const FFluidSpawnBatch& Spawns, uint32 Step);
    int32 GetCapacity() const { return Capacity; }
    void SetVolumeBounds(FVector& MinB, FVector& MaxB);
    /**
     * Advances the simulation. LocalGravity = gravity in the unscaled local space of Bounds (UFluidBoundingVolumeComponent::GetLocalGravity).
     * Step = index of this fixed step within the frame (selects the sinks' StepBudgets, B-040). DeltaTime may be a part of
     * the fixed step (speed substeps, FluidSpeedSubsteps): bFirstPart = the first part, the only one where sinks remove
     * particles (open faces remove in every part), like the GPU.
     */
    void StepSimulation(float DeltaTime, const FVector& LocalGravity, uint32 Step = 0, bool bFirstPart = true);
    /** Speed of the fastest particle (local units/s), for the speed substeps. */
    float ComputeMaxSpeed() const;
    void ApplySettings(FFluidSimSettings& settings);
    /**
     * Colliders and external forces of this frame (local space, gathered by the volume), used by the following
     * StepSimulation calls: forces in the external-force step, colliders for the wall friction of the viscosity (B-034).
     */
    void SetFrameInputs(const TArray<FFluidCollider>& InColliders, const TArray<FFluidForceGPU>& InForces, const TArray<FFluidSinkGPU>& InSinks = TArray<FFluidSinkGPU>());
    /** B-040: open faces of the box (EFluidOpenFace bits): no bounce, no wall friction / wall limit, crossing particles are removed. */
    void SetOpenFaces(uint32 InOpenFaces) { OpenFaces = InOpenFaces; }
    /** B-057: walls of the next step (wave maker paddle): MinBounds / MaxBounds = the volume bounds moved by Motion's shifts, and the walls' velocities for the bounce. */
    void SetWallMotion(const FFluidWallMotion& Motion);
    /** Pushes particles out of the given colliders (local space, see FFluidCollider). Same maths as ResolveCollider in FluidMath.usf. */
    void ResolveColliders(const TArray<FFluidCollider>& Colliders);

    const TArray<FParticle>& GetParticles() const { return Particles; }
private:
    void ResolveCollisions(FParticle& particle, const int Index);
    /**
     * B-040: removes (remove-swap) the particles inside a frame sink (within its budget of fixed step Step) or beyond an
     * open face. Mirrors the dead key of UpdateSpatialLookup in FluidMath.usf; called at the same point of the step.
     */
    void RemoveDeadParticles(uint32 Step, bool bApplySinks = true);
    void UpdateSpatialLookup(const float& Radius);
    float ConvertDensityToPressure(const float& Density) const;
    float ConvertNearDensityToNearPressure(const float& NearDensity) const;
    // Kernels: same formulas as SmoothingKernels.ush.
    static float SmoothingKernel(const float& Distance, const float& Radius);
    static float SmoothingKernelDerivative(const float& Distance, const float& Radius);
    static float NearDensityKernel(const float& Distance, const float& Radius);
    static float NearDensityKernelDerivative(const float& Distance, const float& Radius);
    static float SmoothingKernelViscosity(const float& Distance, const float& Radius);
    /** Fills Particles[Index].Density and NearDensities[Index] (incl. the mirrored liquid behind the box walls, B-045). */
    void CalculateDensity(const FVector& Position, const int Index);
    /** Pressure + near-pressure acceleration of particle Index. */
    FVector CalculatePressureForce(const FVector& Position, const int Index);
    /**
     * Viscosity, wall friction and yield of one step (B-034): explicit pass or implicit Jacobi iterations, see
     * FluidViscosityIterations. Mirrors ViscosityIteration in FluidMath.usf. LocalGravity: only its length is used (yield).
     */
    void ApplyViscosity(float DeltaTime, const FVector& LocalGravity);
    /**
     * Velocity limited so a particle at Predicted cannot move into a box wall or a frame collider further than it can travel
     * this step (FluidMath.usf WallAdmissibleVelocity).
     */
    FVector WallAdmissibleVelocity(const FVector& Predicted, const FVector& Velocity, float DeltaTime) const;
    /**
     * Distance (local units, 0 on or inside the shape) and outward unit normal of Collider's surface as seen from Position
     * (FluidMath.usf ColliderSurface).
     */
    static void ColliderSurface(const FFluidCollider& Collider, const FVector& Position, float& OutDistance, FVector& OutNormal);
    /** B-057: this frame's colliders within the smoothing radius of Position as flat mirror walls (xyz = outward normal, w = distance), for the B-045 wall boundary. */
    void GatherColliderWalls(const FVector& Position, TArray<FVector4f, TInlineAllocator<8>>& OutWalls) const;
    /**
     * Ghost wall particles of the box walls and colliders near Position (wall friction, FluidMath.usf AddBoundaryGhosts):
     * adds their weight (scaled by how much the surface faces up against LocalGravity) to Weight and their weighted
     * velocity (the normal part of Velocity, so only motion along the wall is braked) to Ghost.
     */
    void AddBoundaryGhosts(const FVector& Position, const FVector& Velocity, const FVector& LocalGravity, float& Weight, FVector& Ghost) const;
    /** Acceleration of all external forces at Position with velocity Velocity (FluidMath.usf ExternalForceAcceleration). */
    FVector ExternalForceAcceleration(const FVector& Position, const FVector& Velocity, float DeltaTime) const;
    FIntVector PositionToCellCoords(const FVector& Position, const float& Radius);
    uint32 HashCell(const FIntVector& CellCoords);
    uint32 GetKeyFromHash(const uint32& Hash);

    bool ResolveCollider(const FFluidCollider& Collider, FVector& Position, FVector& Velocity) const;
    FVector ReflectVelocity(const FVector& Vel, const FVector& Normal) const;

    TArray<FParticle> Particles;
    TArray<FFluidCollider> FrameColliders;
    TArray<FFluidForceGPU> FrameForces;
    TArray<FFluidSinkGPU> FrameSinks;
    uint32 OpenFaces = 0;
    // Viscosity scratch (B-034): velocities after the pressure step (implicit: wall-admissible), the Jacobi ping-pong
    // buffers, and the part of the velocities that walls / colliders cancel (implicit only).
    TArray<FVector> ViscosityStart;
    TArray<FVector> ViscosityIn;
    TArray<FVector> ViscosityOut;
    TArray<FVector> ViscosityExcess;
    TArray<float> NearDensities;
    TArray<FSpatialLookupEntry> SpatialLookup;
    TArray<uint32> StartIndices;
    FVector MinBounds = FVector::ZeroVector;
    FVector MaxBounds = FVector::ZeroVector;
    // B-057: the volume bounds without the wave maker (MinBounds / MaxBounds = these moved by SetWallMotion), and the velocity
    // of the min / max wall of each axis along it (0 = resting walls).
    FVector BaseMinBounds = FVector::ZeroVector;
    FVector BaseMaxBounds = FVector::ZeroVector;
    FVector WallMinVelocity = FVector::ZeroVector;
    FVector WallMaxVelocity = FVector::ZeroVector;

    // Simulation Settings
    FVector Gravity = FVector(0.0f, 0.0f, -98.1f);
    float PressureAmplifier = 0.f;
    float TargetDensity = 0.f;
    float NearPressureMultiplier = 0.f;
    float CollisionDampening = 0.6f;
    float SmoothingRadius = 4.f;
    float ViscosityStrength = 0.f;
    float WallFriction = 0.f;
    float YieldStrength = 0.f;
    float PenetrationStrength = 10.f;
    float SurfaceTension = 0.f; // B-077, after FluidStableSurfaceTension

    uint32 TableSize = 0;
    int32 Capacity = 0; // B-039: particle pool size (Particles never grows beyond it)
    // B-063: 1 keeps x-neighbour cells on consecutive keys (row walk in FluidMath.usf); same constants as SpatialHash3D.ush.
    const uint32 HashKey1 = 1;
    const uint32 HashKey2 = 1997;
    const uint32 HashKey3 = 57847;
};
