#pragma once

#include "PixelShaderUtils.h"
#include "MeshPassProcessor.inl"
#include "StaticMeshResources.h"
#include "DynamicMeshBuilder.h"
#include "RenderGraphResources.h"
#include "GlobalShader.h"
#include "UnifiedBuffer.h"
#include "CanvasTypes.h"
#include "MeshDrawShaderBindings.h"
#include "RHIGPUReadback.h"
#include "MeshPassUtils.h"
#include "MaterialShader.h"


/// look at these comments for naming conventions pls

// ---------
// This file contains:
//
// DispatchParams for thread groups and C++ side implementation for ShaderParameters
//
// Start with ShaderParameters, for HLSL declerations for shader structss
//
// GlobalShader implementation 
// ---------


// ---------
// Begin(F*ShaderName*Params later used in global shader for using FParameters = F*ShaderName*Params)
// Shader_Params() ... 
// End()
// ---------

// -- Common.ush --
// These should be owned by the scene view extention, not the DispatchParams themselves as they are shared across shaders
// Fluid Volume UB
BEGIN_UNIFORM_BUFFER_STRUCT(FFluidVolume, )
    SHADER_PARAMETER(FVector3f, BoundsPosition)
    SHADER_PARAMETER(FVector3f, BoundsSize)
END_UNIFORM_BUFFER_STRUCT()

BEGIN_UNIFORM_BUFFER_STRUCT(FFluidVolumeLocal, )
    SHADER_PARAMETER(FVector3f, MinBounds)
    SHADER_PARAMETER(FVector3f, MaxBounds)
END_UNIFORM_BUFFER_STRUCT()

BEGIN_UNIFORM_BUFFER_STRUCT(FFluidEnvironment, )

    SHADER_PARAMETER(FMatrix44f, CubeLocalToWorld)
    SHADER_PARAMETER(FMatrix44f, CubeWorldToLocal)
    SHADER_PARAMETER(FVector3f, ExtinctionCoeff)
    SHADER_PARAMETER(float, MarchStepSize)
    SHADER_PARAMETER(float, LightStepSize)
    SHADER_PARAMETER(float, DensityStepSize)
    SHADER_PARAMETER(float, DensityMultiplier)
    SHADER_PARAMETER(float, indexOfRefraction)
    SHADER_PARAMETER(uint32, NumRefractions)

END_UNIFORM_BUFFER_STRUCT()

// One collider as the shaders read it (struct FFluidColliderData in FluidMath.usf, 144 bytes). Built from
// FFluidColliderGPU (FluidGPUSettings.h). Matrices are stored row by row and declared row_major in HLSL.
struct FFluidColliderShaderData
{
    FMatrix44f ShapeToLocal = FMatrix44f::Identity;
    FMatrix44f LocalToShape = FMatrix44f::Identity;
    FVector3f Extent = FVector3f::ZeroVector;
    uint32 Shape = 0; // EFluidColliderShape
};
static_assert(sizeof(FFluidColliderShaderData) == 144, "Must match FFluidColliderData in FluidMath.usf");

// One external force as the shaders read it (struct FFluidForceData in FluidMath.usf, 112 bytes). Built from
// FFluidForceGPU (FluidGPUSettings.h, B-006). The matrix is stored row by row and declared row_major in HLSL.
struct FFluidForceShaderData
{
    FMatrix44f LocalToRegion = FMatrix44f::Identity;
    FVector3f CentreLocal = FVector3f::ZeroVector;
    uint32 Shape = 0; // EFluidForceShape
    FVector3f AccelerationLocal = FVector3f::ZeroVector;
    float Strength = 0.f;
    float Falloff = 0.f;
    float TargetSpeed = 0.f;
    float Pad0 = 0.f;
    float Pad1 = 0.f;
};
static_assert(sizeof(FFluidForceShaderData) == 112, "Must match FFluidForceData in FluidMath.usf");

// -- .usf files --
// FluidMath
BEGIN_SHADER_PARAMETER_STRUCT(FFluidMathParams, )
    SHADER_PARAMETER_STRUCT_REF(FFluidVolumeLocal, FluidBounds)

    SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float3>, Positions)
    SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float3>, PredictedPositions)
    SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float3>, Velocities)
    SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float>, Densities)
    SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float>, NearDensities)
    SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint3>, SpatialIndices) //uint3(index, hash, key)
    SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, SpatialOffsets)
    // Counting sort / reorder (B-029), transient per graph. See FParticleBuffers::BuildSpatialLookup.
    SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint3>, ParticleCells) //uint3(hash, key, rank)

    SHADER_PARAMETER(float, PressureAmplifier)
    SHADER_PARAMETER(float, TargetDensity)
    SHADER_PARAMETER(float, NearPressureMultiplier)
    SHADER_PARAMETER(float, CollisionDampening)
    SHADER_PARAMETER(float, SmoothingRadius)
    SHADER_PARAMETER(float, ViscosityStrength)
    SHADER_PARAMETER(float, DeltaTime)
    SHADER_PARAMETER(FVector3f, Gravity)
    SHADER_PARAMETER(uint32, NumParticles)

    // All colliders of the volume, resolved in one pass (UpdatePositions). Never empty: a dummy element is bound
    // when NumColliders is 0.
    SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<FFluidColliderShaderData>, Colliders)
    SHADER_PARAMETER(uint32, NumColliders)
    SHADER_PARAMETER(float, PenetrationStrength)

    // External forces (B-006), applied in ExternalForces. Never empty: a dummy element is bound when NumForces is 0.
    SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<FFluidForceShaderData>, Forces)
    SHADER_PARAMETER(uint32, NumForces)

END_SHADER_PARAMETER_STRUCT()

// FluidMath.usf ViscosityIteration (B-034): one explicit pass or one implicit Jacobi iteration of the viscosity.
// Reads the velocities after the pressure step (ViscosityVelocitiesStart) and the previous iteration
// (ViscosityVelocitiesIn), writes ViscosityVelocitiesOut (ping-pong, so neighbours never race).
// PredictedPositions / SpatialOffsets / Positions are only read (UAVs because FluidMath.usf declares them RW).
// Positions: only read by the yield (to tell supported from free-falling particles), in the last iteration.
BEGIN_SHADER_PARAMETER_STRUCT(FFluidViscosityParams, )
    SHADER_PARAMETER_STRUCT_REF(FFluidVolumeLocal, FluidBounds)
    SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float3>, Positions)
    SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float3>, PredictedPositions)
    SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, SpatialOffsets)
    SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float3>, ViscosityVelocitiesStart)
    SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float3>, ViscosityVelocitiesIn)
    SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float3>, ViscosityVelocitiesOut)
    // Implicit path: velocity part that walls / colliders cancel. Written by the prepare pass, read by the last iteration.
    SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float3>, ViscosityExcess)
    SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<FFluidColliderShaderData>, Colliders)
    SHADER_PARAMETER(uint32, NumColliders)
    SHADER_PARAMETER(float, SmoothingRadius)
    SHADER_PARAMETER(float, ViscosityStrength)
    SHADER_PARAMETER(float, TargetDensity)
    SHADER_PARAMETER(float, WallFriction)
    SHADER_PARAMETER(float, YieldStrength)
    SHADER_PARAMETER(FVector3f, Gravity)        // local gravity: its length (yield support) and direction (wall grip)
    SHADER_PARAMETER(float, DeltaTime)
    SHADER_PARAMETER(uint32, NumParticles)
    SHADER_PARAMETER(uint32, ViscosityExplicit) // 1 = explicit pass (FluidViscosityIterations == 0), 0 = implicit iteration
    SHADER_PARAMETER(uint32, ViscosityApplyYield) // 1 in the last implicit iteration when YieldStrength > 0
    SHADER_PARAMETER(uint32, ViscosityPrepare)  // 1 = implicit prepare pass: wall-admissible velocities + ViscosityExcess
    SHADER_PARAMETER(uint32, ViscosityLastPass) // 1 in the last pass of the step (implicit: adds ViscosityExcess back)
END_SHADER_PARAMETER_STRUCT()

// FluidMath.usf ReorderParticles (B-029): particle i -> sorted slot. Inputs are SRVs: with them as UAVs the
// pass would need 9 UAVs, SM5 allows 8.
BEGIN_SHADER_PARAMETER_STRUCT(FFluidReorderParams, )
    SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float3>, SrcPositions)
    SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float3>, SrcPredictedPositions)
    SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float3>, SrcVelocities)
    SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint3>, SrcParticleCells) //uint3(hash, key, rank)
    SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, SrcSpatialOffsets) // start index per key
    SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float3>, SortedPositions)
    SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float3>, SortedPredictedPositions)
    SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float3>, SortedVelocities)
    SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint3>, SpatialIndices) //uint3(index, hash, key)
    SHADER_PARAMETER(uint32, NumParticles)
END_SHADER_PARAMETER_STRUCT()

// CountingSort.usf: exclusive prefix sum, in place, SCAN_BLOCK_SIZE elements per group.
BEGIN_SHADER_PARAMETER_STRUCT(FFluidScanParams, )
    SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, ScanData)
    SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, ScanBlockSums)
    SHADER_PARAMETER(uint32, ScanCount)
END_SHADER_PARAMETER_STRUCT()

// -- .usf files --

// RenderPrep.usf: density map texels per side of one RenderPrep brick (= one 8x8x8 thread group) and of one
// fluid region brick (FluidMarch empty-space skipping). Must match RENDERPREP_BRICK / REGION_BRICK in the shaders.
static constexpr uint32 AtlasRenderPrepBrickSize = 8;
static constexpr uint32 AtlasRegionBrickSize = 4;

// RenderPrep.usf "MarkBricks" (B-031): one thread per particle marks the RenderPrep bricks its kernel reaches, so
// the density gather can skip empty bricks (most of the box above the water) with one read per thread group.
BEGIN_SHADER_PARAMETER_STRUCT(FRenderBrickMarkParams, )
    SHADER_PARAMETER_STRUCT_REF(FFluidVolumeLocal, FluidBounds)
    SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float3>, PredictedPositions)
    SHADER_PARAMETER(uint32, NumParticles)
    SHADER_PARAMETER(float, SmoothingRadius)
    SHADER_PARAMETER(FUintVector3, DensityMapSize)
    SHADER_PARAMETER(FUintVector3, BrickCount)
    SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, RWBrickOccupancy) // 1 = some particle reaches the brick
END_SHADER_PARAMETER_STRUCT()

// RenderPrep: gather the SPH density at every density map texel from the sorted particles (B-029 cell ranges).
BEGIN_SHADER_PARAMETER_STRUCT(FRenderPrepParams, )
    SHADER_PARAMETER_STRUCT_REF(FFluidVolume, FluidVolume)
    SHADER_PARAMETER_STRUCT_REF(FFluidVolumeLocal, FluidBounds)

    SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float3>, PredictedPositions) // sorted by hash key
    SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, SpatialOffsets)       // start index per key
    SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, BrickOccupancy)       // from MarkBricks
    SHADER_PARAMETER(uint32, NumParticles)
    SHADER_PARAMETER(float, SmoothingRadius)
    SHADER_PARAMETER(FUintVector3, BrickCount)

    SHADER_PARAMETER_RDG_TEXTURE_UAV(RWTexture3D<float>, DensityMap)
    SHADER_PARAMETER(FUintVector3, DensityMapSize)

END_SHADER_PARAMETER_STRUCT()

// RenderPrep.usf "BuildFluidRegion" (B-031): one thread per AtlasRegionBrickSize^3 texels of the final (blurred)
// density map. Bricks that can hold fluid (max density incl. the trilinear border above the surface threshold) grow the
// occupied region, 6 uints (see FluidMarch.usf LoadFluidRegion). FluidMarch clips every ray to that region, so the
// empty part of the box (usually most of it) costs nothing. Cleared to 0 (= no fluid) first.
BEGIN_SHADER_PARAMETER_STRUCT(FFluidRegionParams, )
    SHADER_PARAMETER_RDG_TEXTURE_SRV(Texture3D<float>, SourceDensity)
    SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, RWFluidRegion)
    SHADER_PARAMETER(FUintVector3, DensityMapSize)
    SHADER_PARAMETER(FUintVector3, RegionBrickCount)
END_SHADER_PARAMETER_STRUCT()

// RenderPrep.usf "Blur": one axis of a separable Gaussian blur of the density map (render only, smooths
// the per-particle bumps of the surface). SourceDensity -> DensityMap.
BEGIN_SHADER_PARAMETER_STRUCT(FDensityBlurParams, )
    SHADER_PARAMETER_RDG_TEXTURE_SRV(Texture3D<float>, SourceDensity)
    SHADER_PARAMETER_RDG_TEXTURE_UAV(RWTexture3D<float>, DensityMap)
    SHADER_PARAMETER(FUintVector3, DensityMapSize)
    SHADER_PARAMETER(FIntVector, BlurAxis)
    SHADER_PARAMETER(int32, BlurRadius)
    SHADER_PARAMETER(float, BlurSigma)
END_SHADER_PARAMETER_STRUCT()

// FluidMarch
BEGIN_SHADER_PARAMETER_STRUCT(FFluidMarchParams, )
    SHADER_PARAMETER_STRUCT_REF(FFluidVolume, FluidVolume)
    SHADER_PARAMETER_STRUCT_REF(FFluidVolumeLocal, FluidBounds)
    SHADER_PARAMETER_STRUCT_REF(FFluidEnvironment, Enviroment)
    SHADER_PARAMETER_STRUCT_REF(FViewUniformShaderParameters, View)
    
    SHADER_PARAMETER_RDG_TEXTURE_UAV(RWTexture2D<float3>, Target)
    SHADER_PARAMETER_RDG_TEXTURE(Texture2D, SceneColor)
    // Opaque scene depth (device Z), so fluid behind opaque geometry is hidden
    SHADER_PARAMETER_RDG_TEXTURE(Texture2D, InputSceneDepth)
    // B-032: opaque depth combined with the front surfaces of the fluid volumes drawn before this one (device Z).
    // Same texture as InputSceneDepth for the first volume of a view.
    SHADER_PARAMETER_RDG_TEXTURE(Texture2D, FluidDepthIn)
    // FluidDepthIn plus this volume's front fluid surface. Only with the ATLAS_WRITE_FLUID_DEPTH permutation (more volumes follow).
    SHADER_PARAMETER_RDG_TEXTURE_UAV(RWTexture2D<float>, FluidDepthOut)
    // Pixels this volume can cover (projected box, buffer coordinates, Max exclusive); the dispatch covers only these.
    SHADER_PARAMETER(FIntPoint, DispatchMin)
    SHADER_PARAMETER(FIntPoint, DispatchMax)

    SHADER_PARAMETER_RDG_TEXTURE_SRV(Texture3D<float>, DensityMap)
    SHADER_PARAMETER(FUintVector3, DensityMapSize)
    // B-031: bricks that hold fluid (RenderPrep.usf BuildFluidRegion). Rays are clipped to them.
    SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, FluidRegion)
    SHADER_PARAMETER(FUintVector3, RegionBrickCount)

    // B-036 material look (FFluidLookSettings via FFluidGPUSettings). ShadingModel: 0 Transparent, 1 Scattering, 2 Emissive.
    SHADER_PARAMETER(uint32, ShadingModel)
    SHADER_PARAMETER(float, Roughness)
    SHADER_PARAMETER(FVector3f, ScatteringColor)
    SHADER_PARAMETER(FVector3f, EmissiveColor)
    SHADER_PARAMETER(float, EmissiveIntensity)
    SHADER_PARAMETER(float, CrustAmount)
    SHADER_PARAMETER(float, CrustScale)
    SHADER_PARAMETER(FVector3f, CrustColor)
    SHADER_PARAMETER(float, FlowSpeed)
END_SHADER_PARAMETER_STRUCT()

// FluidMarch.usf "CopyDepth" (B-032): opaque scene depth -> R32F fluid depth texture (view rect), the start of the
// fluid depth chain when several volumes are visible.
BEGIN_SHADER_PARAMETER_STRUCT(FFluidCopyDepthParams, )
    SHADER_PARAMETER_RDG_TEXTURE(Texture2D, InputSceneDepth)
    SHADER_PARAMETER_RDG_TEXTURE_UAV(RWTexture2D<float>, FluidDepthOut)
    SHADER_PARAMETER(FIntPoint, DispatchMin)
    SHADER_PARAMETER(FIntPoint, DispatchMax)
END_SHADER_PARAMETER_STRUCT()



namespace RenderDispatch
{
    FRDGPassRef MarkDensityBricks(FRDGBuilder& GraphBuilder, FGlobalShaderMap* GlobalShaderMap, const FRenderBrickMarkParams& Params);
    FRDGPassRef GenerateDensityMap(FRDGBuilder& GraphBuilder, FGlobalShaderMap* GlobalShaderMap, FRenderPrepParams Params);
    FRDGPassRef BlurDensityMap(FRDGBuilder& GraphBuilder, FGlobalShaderMap* GlobalShaderMap, FDensityBlurParams Params);
    FRDGPassRef BuildFluidRegion(FRDGBuilder& GraphBuilder, FGlobalShaderMap* GlobalShaderMap, const FFluidRegionParams& Params);
    // bWriteFluidDepth: write FluidDepthOut (another volume is drawn after this one).
    FRDGPassRef Raymarch(FRDGBuilder& GraphBuilder, FGlobalShaderMap* GlobalShaderMap, FFluidMarchParams Params, bool bWriteFluidDepth);
    FRDGPassRef CopyDepth(FRDGBuilder& GraphBuilder, FGlobalShaderMap* GlobalShaderMap, const FFluidCopyDepthParams& Params);
}

namespace FluidMathDispatch
{
    FRDGPassRef ExternalForces(FRDGBuilder& GraphBuilder, FGlobalShaderMap* GlobalShaderMap, FFluidMathParams Params);
    // Counting sort (B-029): count per key (SpatialOffsets must be cleared to 0 first) ...
    FRDGPassRef UpdateSpatialLookup(FRDGBuilder& GraphBuilder, FGlobalShaderMap* GlobalShaderMap, FFluidMathParams Params);
    // ... exclusive prefix sum of Count uint elements of Data, in place (counts -> start indices) ...
    void ScanExclusive(FRDGBuilder& GraphBuilder, FGlobalShaderMap* GlobalShaderMap, FRDGBufferRef Data, uint32 Count);
    // ... move every particle to its sorted slot (into the Sorted* buffers).
    FRDGPassRef ReorderParticles(FRDGBuilder& GraphBuilder, FGlobalShaderMap* GlobalShaderMap, const FFluidReorderParams& Params);
    FRDGPassRef CalculateDensity(FRDGBuilder& GraphBuilder, FGlobalShaderMap* GlobalShaderMap, FFluidMathParams Params);
    FRDGPassRef CalculatePressureForce(FRDGBuilder& GraphBuilder, FGlobalShaderMap* GlobalShaderMap, FFluidMathParams Params);
    // One viscosity pass (B-034): explicit, or one implicit Jacobi iteration. See FluidViscosityIterations.
    FRDGPassRef ViscosityIteration(FRDGBuilder& GraphBuilder, FGlobalShaderMap* GlobalShaderMap, const FFluidViscosityParams& Params, uint32 Iteration, uint32 NumIterations);
    // Integrate, box walls and every collider (one pass, B-029).
    FRDGPassRef UpdatePositions(FRDGBuilder& GraphBuilder, FGlobalShaderMap* GlobalShaderMap, FFluidMathParams Params);
}


namespace Shaders
{
    /// Shader Classes

    // ---------
    // F*ShaderName*Shader
    // ... using FParameters = F*ShaderName*ShaderParams
    // ---------

    class FFluidMathExternalForces : public FGlobalShader
    {
    public:
    	DECLARE_GLOBAL_SHADER(FFluidMathExternalForces);
    	SHADER_USE_PARAMETER_STRUCT(FFluidMathExternalForces, FGlobalShader);

    	using FParameters = FFluidMathParams;

        // Basic shader initialization
        static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters) {
            return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5);
        }

    	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
    	{
    		OutEnvironment.SetDefine(TEXT("THREADS_X"), 32);
    		OutEnvironment.SetDefine(TEXT("THREADS_Y"), 1);
    		OutEnvironment.SetDefine(TEXT("THREADS_Z"), 1);
    	}
    };

    class FFluidMathCalculateDensity : public FGlobalShader
    {
    public:
    	DECLARE_GLOBAL_SHADER(FFluidMathCalculateDensity);
    	SHADER_USE_PARAMETER_STRUCT(FFluidMathCalculateDensity, FGlobalShader);

    	using FParameters = FFluidMathParams;

        // Basic shader initialization
        static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters) {
            return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5);
        }

    	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
    	{
    		OutEnvironment.SetDefine(TEXT("THREADS_X"), 32);
    		OutEnvironment.SetDefine(TEXT("THREADS_Y"), 1);
    		OutEnvironment.SetDefine(TEXT("THREADS_Z"), 1);
    	}
    };

    class FFluidMathCalculatePressureForce : public FGlobalShader
    {
    public:
    	DECLARE_GLOBAL_SHADER(FFluidMathCalculatePressureForce);
    	SHADER_USE_PARAMETER_STRUCT(FFluidMathCalculatePressureForce, FGlobalShader);

    	using FParameters = FFluidMathParams;

        // Basic shader initialization
        static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters) {
            return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5);
        }

    	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
    	{
    		OutEnvironment.SetDefine(TEXT("THREADS_X"), 32);
    		OutEnvironment.SetDefine(TEXT("THREADS_Y"), 1);
    		OutEnvironment.SetDefine(TEXT("THREADS_Z"), 1);
    	}
    };

    class FFluidMathViscosityIteration : public FGlobalShader
    {
    public:
    	DECLARE_GLOBAL_SHADER(FFluidMathViscosityIteration);
    	SHADER_USE_PARAMETER_STRUCT(FFluidMathViscosityIteration, FGlobalShader);

    	using FParameters = FFluidViscosityParams;

        // Basic shader initialization
        static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters) {
            return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5);
        }

    	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
    	{
    		OutEnvironment.SetDefine(TEXT("THREADS_X"), 32);
    		OutEnvironment.SetDefine(TEXT("THREADS_Y"), 1);
    		OutEnvironment.SetDefine(TEXT("THREADS_Z"), 1);
    	}
    };
    
    class FFluidMathUpdateSpatialLookup : public FGlobalShader
    {
    public:
    	DECLARE_GLOBAL_SHADER(FFluidMathUpdateSpatialLookup);
    	SHADER_USE_PARAMETER_STRUCT(FFluidMathUpdateSpatialLookup, FGlobalShader);

    	using FParameters = FFluidMathParams;

        // Basic shader initialization
        static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters) {
            return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5);
        }

    	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
    	{
    		OutEnvironment.SetDefine(TEXT("THREADS_X"), 32);
    		OutEnvironment.SetDefine(TEXT("THREADS_Y"), 1);
    		OutEnvironment.SetDefine(TEXT("THREADS_Z"), 1);
    	}
    };

    class FFluidMathUpdatePositions : public FGlobalShader
    {
    public:
    	DECLARE_GLOBAL_SHADER(FFluidMathUpdatePositions);
    	SHADER_USE_PARAMETER_STRUCT(FFluidMathUpdatePositions, FGlobalShader);

    	using FParameters = FFluidMathParams;

        // Basic shader initialization
        static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters) {
            return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5);
        }

    	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
    	{
    		OutEnvironment.SetDefine(TEXT("THREADS_X"), 32);
    		OutEnvironment.SetDefine(TEXT("THREADS_Y"), 1);
    		OutEnvironment.SetDefine(TEXT("THREADS_Z"), 1);
    	}
    };

    class FFluidMathReorderParticles : public FGlobalShader
    {
    public:
    	DECLARE_GLOBAL_SHADER(FFluidMathReorderParticles);
    	SHADER_USE_PARAMETER_STRUCT(FFluidMathReorderParticles, FGlobalShader);

    	using FParameters = FFluidReorderParams;

        // Basic shader initialization
        static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters) {
            return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5);
        }

    	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
    	{
    		OutEnvironment.SetDefine(TEXT("THREADS_X"), 32);
    		OutEnvironment.SetDefine(TEXT("THREADS_Y"), 1);
    		OutEnvironment.SetDefine(TEXT("THREADS_Z"), 1);
    	}
    };

    // CountingSort.usf (numthreads fixed in the shader: SCAN_THREADS = 512)
    class FFluidScanBlocks : public FGlobalShader
    {
    public:
    	DECLARE_GLOBAL_SHADER(FFluidScanBlocks);
    	SHADER_USE_PARAMETER_STRUCT(FFluidScanBlocks, FGlobalShader);

    	using FParameters = FFluidScanParams;

        // Basic shader initialization
        static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters) {
            return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5);
        }

    };

    class FFluidScanAddBlockOffsets : public FGlobalShader
    {
    public:
    	DECLARE_GLOBAL_SHADER(FFluidScanAddBlockOffsets);
    	SHADER_USE_PARAMETER_STRUCT(FFluidScanAddBlockOffsets, FGlobalShader);

    	using FParameters = FFluidScanParams;

        // Basic shader initialization
        static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters) {
            return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5);
        }

    };

    class FRenderPrepShader : public FGlobalShader
    {
    public:
    	DECLARE_GLOBAL_SHADER(FRenderPrepShader);
    	SHADER_USE_PARAMETER_STRUCT(FRenderPrepShader, FGlobalShader);

    	using FParameters = FRenderPrepParams;

        // Basic shader initialization
        static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters) {
            return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5);
        }

    	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
    	{
    		OutEnvironment.SetDefine(TEXT("THREADS_X"), 8);
    		OutEnvironment.SetDefine(TEXT("THREADS_Y"), 8);
    		OutEnvironment.SetDefine(TEXT("THREADS_Z"), 8);
    		OutEnvironment.SetDefine(TEXT("RENDERPREP_BRICK"), AtlasRenderPrepBrickSize);
    		OutEnvironment.SetDefine(TEXT("REGION_BRICK"), AtlasRegionBrickSize);
    	}
    };

    class FDensityBlurShader : public FGlobalShader
    {
    public:
    	DECLARE_GLOBAL_SHADER(FDensityBlurShader);
    	SHADER_USE_PARAMETER_STRUCT(FDensityBlurShader, FGlobalShader);

    	using FParameters = FDensityBlurParams;

        static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters) {
            return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5);
        }

    	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
    	{
    		OutEnvironment.SetDefine(TEXT("THREADS_X"), 8);
    		OutEnvironment.SetDefine(TEXT("THREADS_Y"), 8);
    		OutEnvironment.SetDefine(TEXT("THREADS_Z"), 8);
    		OutEnvironment.SetDefine(TEXT("RENDERPREP_BRICK"), AtlasRenderPrepBrickSize);
    		OutEnvironment.SetDefine(TEXT("REGION_BRICK"), AtlasRegionBrickSize);
    	}
    };

    class FFluidMarchShader : public FGlobalShader
    {
    public:
    	DECLARE_GLOBAL_SHADER(FFluidMarchShader);
    	SHADER_USE_PARAMETER_STRUCT(FFluidMarchShader, FGlobalShader);

    	using FParameters = FFluidMarchParams;

    	// B-032: also write the fluid depth chain (only when another volume is drawn after this one).
    	class FWriteFluidDepth : SHADER_PERMUTATION_BOOL("ATLAS_WRITE_FLUID_DEPTH");
    	using FPermutationDomain = TShaderPermutationDomain<FWriteFluidDepth>;

        // Basic shader initialization
        static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters) {
            return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5);
        }

    	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
    	{
    		OutEnvironment.SetDefine(TEXT("THREADS_X"), 8);
    		OutEnvironment.SetDefine(TEXT("THREADS_Y"), 8);
    		OutEnvironment.SetDefine(TEXT("THREADS_Z"), 1);
    		OutEnvironment.SetDefine(TEXT("REGION_BRICK"), AtlasRegionBrickSize);
    	}
    };

    class FFluidCopyDepthShader : public FGlobalShader
    {
    public:
    	DECLARE_GLOBAL_SHADER(FFluidCopyDepthShader);
    	SHADER_USE_PARAMETER_STRUCT(FFluidCopyDepthShader, FGlobalShader);

    	using FParameters = FFluidCopyDepthParams;

        static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters) {
            return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5);
        }

    	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
    	{
    		OutEnvironment.SetDefine(TEXT("THREADS_X"), 8);
    		OutEnvironment.SetDefine(TEXT("THREADS_Y"), 8);
    		OutEnvironment.SetDefine(TEXT("THREADS_Z"), 1);
    		OutEnvironment.SetDefine(TEXT("REGION_BRICK"), AtlasRegionBrickSize);
    	}
    };

    class FRenderBrickMarkShader : public FGlobalShader
    {
    public:
    	DECLARE_GLOBAL_SHADER(FRenderBrickMarkShader);
    	SHADER_USE_PARAMETER_STRUCT(FRenderBrickMarkShader, FGlobalShader);

    	using FParameters = FRenderBrickMarkParams;

        static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters) {
            return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5);
        }

    	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
    	{
    		OutEnvironment.SetDefine(TEXT("THREADS_X"), 64);
    		OutEnvironment.SetDefine(TEXT("THREADS_Y"), 1);
    		OutEnvironment.SetDefine(TEXT("THREADS_Z"), 1);
    		OutEnvironment.SetDefine(TEXT("RENDERPREP_BRICK"), AtlasRenderPrepBrickSize);
    		OutEnvironment.SetDefine(TEXT("REGION_BRICK"), AtlasRegionBrickSize);
    	}
    };

    class FFluidRegionShader : public FGlobalShader
    {
    public:
    	DECLARE_GLOBAL_SHADER(FFluidRegionShader);
    	SHADER_USE_PARAMETER_STRUCT(FFluidRegionShader, FGlobalShader);

    	using FParameters = FFluidRegionParams;

        static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters) {
            return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5);
        }

    	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
    	{
    		OutEnvironment.SetDefine(TEXT("THREADS_X"), 4);
    		OutEnvironment.SetDefine(TEXT("THREADS_Y"), 4);
    		OutEnvironment.SetDefine(TEXT("THREADS_Z"), 4);
    		OutEnvironment.SetDefine(TEXT("RENDERPREP_BRICK"), AtlasRenderPrepBrickSize);
    		OutEnvironment.SetDefine(TEXT("REGION_BRICK"), AtlasRegionBrickSize);
    	}
    };

} // namespace Shaders