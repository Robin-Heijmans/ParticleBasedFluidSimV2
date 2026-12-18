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
#include "FluidGPUSettings.h"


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


// One sink as the shaders read it (struct FFluidSinkData in FluidMath.usf, 112 bytes). Built from FFluidSinkGPU
// (FluidGPUSettings.h, B-040). The matrix is stored row by row and declared row_major in HLSL.
struct FFluidSinkShaderData
{
    FMatrix44f LocalToRegion = FMatrix44f::Identity;
    uint32 Shape = 0;            // EFluidSinkShapeGPU
    uint32 Limited = 0;          // 1 = rate limited: at most Budgets[step] particles per fixed step
    uint32 Pad0 = 0;
    uint32 Pad1 = 0;
    uint32 Budgets[8] = {};      // per fixed step of this frame (FluidMaxSubstepsLimit)
};
static_assert(sizeof(FFluidSinkShaderData) == 112, "Must match FFluidSinkData in FluidMath.usf");

// -- .usf files --
// FluidMath
BEGIN_SHADER_PARAMETER_STRUCT(FFluidMathParams, )
    SHADER_PARAMETER_STRUCT_REF(FFluidVolumeLocal, FluidBounds)

    SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float3>, Positions)
    SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float3>, PredictedPositions)
    SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float3>, Velocities)
    SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float>, Densities)
    SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float>, NearDensities)
    // B-062: no SpatialIndices buffer any more (it was written by the reorder and never read): after the reorder the
    // particles of key K are [SpatialOffsets[K], SpatialOffsets[K + 1]).
    SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, SpatialOffsets)
    // Counting sort / reorder (B-029), transient per graph. See FParticleBuffers::BuildSpatialLookup.
    SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint2>, ParticleCells) //uint2(key, rank)

    SHADER_PARAMETER(float, PressureAmplifier)
    SHADER_PARAMETER(float, TargetDensity)
    SHADER_PARAMETER(float, NearPressureMultiplier)
    SHADER_PARAMETER(float, CollisionDampening)
    SHADER_PARAMETER(float, SmoothingRadius)
    SHADER_PARAMETER(float, ViscosityStrength)
    SHADER_PARAMETER(float, DeltaTime)
    SHADER_PARAMETER(FVector3f, Gravity)
    // B-039 particle pool: buffer size and hash table size. The alive count is GPU-side (ParticleCount[0]); every pass is
    // dispatched indirectly from IndirectArgs (one thread per alive particle, rounded up to groups of 32).
    SHADER_PARAMETER(uint32, ParticleCapacity)
    SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, ParticleCount)
    RDG_BUFFER_ACCESS(IndirectArgs, ERHIAccess::IndirectArgs)

    // All colliders of the volume, resolved in one pass (UpdatePositions). Never empty: a dummy element is bound
    // when NumColliders is 0.
    SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<FFluidColliderShaderData>, Colliders)
    SHADER_PARAMETER(uint32, NumColliders)
    SHADER_PARAMETER(float, PenetrationStrength)

    // External forces (B-006), applied in ExternalForces. Never empty: a dummy element is bound when NumForces is 0.
    SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<FFluidForceShaderData>, Forces)
    SHADER_PARAMETER(uint32, NumForces)

    // Sinks and open faces (B-040): CountCells gives removed particles the dead key; UpdatePositions does not bounce off
    // open faces. Sinks is never empty (dummy element when NumSinks is 0); SinkKillCounts has one counter per sink.
    SHADER_PARAMETER(uint32, OpenFaces)
    SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<FFluidSinkShaderData>, Sinks)
    SHADER_PARAMETER(uint32, NumSinks)
    SHADER_PARAMETER(uint32, SinkStep)
    SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, SinkKillCounts)

    // Wave maker (B-057): the box walls of this step (FluidBounds, except the paddle face moved in by its stroke) and the
    // velocity of the min / max wall of each axis along it (FFluidWallMotion). Used by every wall rule; the open faces and
    // the kill test keep FluidBounds.
    SHADER_PARAMETER(FVector3f, WallMin)
    SHADER_PARAMETER(FVector3f, WallMax)
    SHADER_PARAMETER(FVector3f, WallMinVelocity)
    SHADER_PARAMETER(FVector3f, WallMaxVelocity)

    // Speed substeps (FluidSpeedSubsteps): UpdatePositions caps the speed at SpeedLimit and keeps the largest squared speed
    // of the frame in MaxSpeedSq[0] (float bits), read back for the next frames' substep count.
    SHADER_PARAMETER(float, SpeedLimit)
    SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, MaxSpeedSq) // 2 uints: [0] max speed^2, [1] B-061 quantised speed sum
    // B-061: in the last step part of the frame (SpeedSumEnabled 1) UpdatePositions adds min(speed * SpeedSumScale, 4095) of
    // every particle to MaxSpeedSq[1] (read back for the mean speed, the "settled" test of Sleep When Settled).
    SHADER_PARAMETER(float, SpeedSumScale)
    SHADER_PARAMETER(uint32, SpeedSumEnabled)

    // Surface tension (B-077, ATLAS_SURFACE_TENSION permutation of CalculatePressureForce only): FFluidGPUSettings::SurfaceTension
    // (after FluidStableSurfaceTension), local units/s^2.
    SHADER_PARAMETER(float, SurfaceTension)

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
    SHADER_PARAMETER(uint32, ParticleCapacity)  // B-039: pool / hash table size
    SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, ParticleCount)
    RDG_BUFFER_ACCESS(IndirectArgs, ERHIAccess::IndirectArgs)
    SHADER_PARAMETER(uint32, ViscosityExplicit) // 1 = explicit pass (FluidViscosityIterations == 0), 0 = implicit iteration
    SHADER_PARAMETER(uint32, ViscosityApplyYield) // 1 in the last implicit iteration when YieldStrength > 0
    SHADER_PARAMETER(uint32, ViscosityPrepare)  // 1 = implicit prepare pass: wall-admissible velocities + ViscosityExcess
    SHADER_PARAMETER(uint32, ViscosityLastPass) // 1 in the last pass of the step (implicit: adds ViscosityExcess back)
    SHADER_PARAMETER(uint32, OpenFaces)         // B-040: open faces are no walls (no ghosts, no wall limit)
    SHADER_PARAMETER(FVector3f, WallMin)        // B-057: box walls of this step (wave maker paddle moved in), see FFluidMathParams
    SHADER_PARAMETER(FVector3f, WallMax)
END_SHADER_PARAMETER_STRUCT()

// FluidMath.usf ReorderParticles (B-029): particle i -> sorted slot. Inputs are SRVs: with them as UAVs the
// pass would need 9 UAVs, SM5 allows 8.
BEGIN_SHADER_PARAMETER_STRUCT(FFluidReorderParams, )
    SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float3>, SrcPositions)
    SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float3>, SrcPredictedPositions)
    SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float3>, SrcVelocities)
    SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint2>, SrcParticleCells) //uint2(key, rank)
    SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, SrcSpatialOffsets) // start index per key
    SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float3>, SortedPositions)
    SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float3>, SortedPredictedPositions)
    SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float3>, SortedVelocities)
    SHADER_PARAMETER(uint32, ParticleCapacity)
    SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, ParticleCount)
    RDG_BUFFER_ACCESS(IndirectArgs, ERHIAccess::IndirectArgs)
END_SHADER_PARAMETER_STRUCT()

// FluidMath.usf EmitParticles (B-039): one thread per new particle of this step, Spawns[SpawnOffset + j] (FFluidSpawnParticle,
// planned on the game thread by FluidScheduleEmitters) goes to slot AliveCount + j; slots beyond ParticleCapacity are dropped
// (the pool is full). Reads the alive count from RWParticleCount (FinalizeParticleCount updates it afterwards).
BEGIN_SHADER_PARAMETER_STRUCT(FFluidEmitParams, )
    SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float3>, Positions)
    SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float3>, PredictedPositions)
    SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float3>, Velocities)
    SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, RWParticleCount)
    SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<FFluidSpawnParticle>, Spawns)
    SHADER_PARAMETER(uint32, SpawnOffset)
    SHADER_PARAMETER(uint32, NumToEmit)
    SHADER_PARAMETER(uint32, ParticleCapacity)
END_SHADER_PARAMETER_STRUCT()

// FluidMath.usf FinalizeParticleCount (B-039): one thread. AliveCount = min(AliveCount + NumToEmit, ParticleCapacity), and
// the indirect dispatch arguments of the particle passes (groups of 32) from it.
BEGIN_SHADER_PARAMETER_STRUCT(FFluidFinalizeCountParams, )
    SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, RWParticleCount)
    SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<uint>, RWIndirectArgs)
    SHADER_PARAMETER(uint32, NumToEmit)
    SHADER_PARAMETER(uint32, ParticleCapacity)
END_SHADER_PARAMETER_STRUCT()

// FluidMath.usf CompactParticleCount (B-040): one thread, after the reorder of a step that can remove particles.
// AliveCount = SrcSpatialOffsets[ParticleCapacity] (start of the dead key's range), and the indirect arguments from it.
BEGIN_SHADER_PARAMETER_STRUCT(FFluidCompactCountParams, )
    SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, SrcSpatialOffsets)
    SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, RWParticleCount)
    SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<uint>, RWIndirectArgs)
    SHADER_PARAMETER(uint32, ParticleCapacity)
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
    // B-039: only the alive particles (ParticleCount[0]), dispatched indirectly (groups of 32, same arguments as the simulation).
    SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, ParticleCount)
    RDG_BUFFER_ACCESS(IndirectArgs, ERHIAccess::IndirectArgs)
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
    SHADER_PARAMETER(uint32, ParticleCapacity)                                    // B-039: hash table size (key ranges cover only alive particles)
    SHADER_PARAMETER(float, SmoothingRadius)                                      // hash grid cell size (= the simulation's)
    SHADER_PARAMETER(float, RenderRadius)                                         // B-049: kernel radius of the density map, <= SmoothingRadius
    SHADER_PARAMETER(FUintVector3, BrickCount)

    SHADER_PARAMETER_RDG_TEXTURE_UAV(RWTexture3D<float>, DensityMap)
    SHADER_PARAMETER(FUintVector3, DensityMapSize)

    // B-048 (ATLAS_RENDERPREP_HEAT permutation, Emissive shading only): persistent "heat" per texel (R32F, read-modify-write):
    // rises towards the density-weighted mean particle speed (mapped to [0, 1] by HeatSpeedRange, local units/s) within
    // HeatRiseTime and falls back within HeatCoolTime (seconds) once the fluid rests. HeatDeltaTime = time since the last
    // update (0: unchanged). Velocities: the current half, same order as PredictedPositions.
    SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float3>, Velocities)
    SHADER_PARAMETER_RDG_TEXTURE_UAV(RWTexture3D<float>, HeatMap)
    SHADER_PARAMETER(FVector2f, HeatSpeedRange)
    SHADER_PARAMETER(float, HeatDeltaTime)
    SHADER_PARAMETER(float, HeatRiseTime)
    SHADER_PARAMETER(float, HeatCoolTime)

    // B-055: EFluidOpenFace bits. The density is divided by the part of the kernel inside the closed walls (as the
    // simulation does since B-045), so the drawn surface does not droop at walls and corners.
    SHADER_PARAMETER(uint32, OpenFaces)
END_SHADER_PARAMETER_STRUCT()

// RenderPrep.usf "ComputeFlow" (B-058, Flow Ripples > 0 and not Emissive): density-weighted mean particle velocity
// (local units/s in xyz) at every texel of the flow map, a half-resolution companion of the density map (RGBA16F). The
// velocity field is smooth, so half resolution is plenty and costs about 1/8 of the density gather. Texels whose density
// map brick no particle reaches are written 0 (BrickOccupancy from MarkBricks).
BEGIN_SHADER_PARAMETER_STRUCT(FRenderFlowParams, )
    SHADER_PARAMETER_STRUCT_REF(FFluidVolumeLocal, FluidBounds)
    SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float3>, PredictedPositions) // sorted by hash key
    SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float3>, Velocities)         // same order
    SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, SpatialOffsets)
    SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, BrickOccupancy)
    SHADER_PARAMETER(uint32, ParticleCapacity)
    SHADER_PARAMETER(float, SmoothingRadius)
    SHADER_PARAMETER(float, RenderRadius)
    SHADER_PARAMETER(FUintVector3, BrickCount)
    SHADER_PARAMETER(FUintVector3, DensityMapSize)
    SHADER_PARAMETER_RDG_TEXTURE_UAV(RWTexture3D<float4>, FlowMap)
    SHADER_PARAMETER(FUintVector3, FlowMapSize)
    // The density map before the blur and the surface level: texels deep inside the fluid skip the gather (never read).
    SHADER_PARAMETER_RDG_TEXTURE_SRV(Texture3D<float>, FlowDensity)
    SHADER_PARAMETER(float, FlowSurfaceThreshold)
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
    SHADER_PARAMETER(float, SurfaceThreshold) // raw density at the surface, = FFluidMarchParams::SurfaceThreshold (B-049)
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
    // B-049: raw density at the fluid surface (iso level), a fraction of the target density.
    SHADER_PARAMETER(float, SurfaceThreshold)
    // B-048: per-texel heat in [0, 1] (RenderPrep.usf, Emissive and Metal only; a black dummy otherwise): 1 = the lava moves, molten.
    SHADER_PARAMETER_RDG_TEXTURE_SRV(Texture3D<float>, HeatMap)

    // B-036 material look (FFluidLookSettings via FFluidGPUSettings). ShadingModel: 0 Transparent, 1 Scattering, 2 Emissive, 3 Metal.
    SHADER_PARAMETER(uint32, ShadingModel)
    SHADER_PARAMETER(float, Roughness)
    SHADER_PARAMETER(FVector3f, ScatteringColor)
    SHADER_PARAMETER(FVector3f, EmissiveColor)
    SHADER_PARAMETER(float, EmissiveIntensity)
    SHADER_PARAMETER(float, EmissiveExposureIndependence)
    SHADER_PARAMETER(float, CrustAmount)
    SHADER_PARAMETER(float, CrustScale)
    SHADER_PARAMETER(FVector3f, CrustColor)
    SHADER_PARAMETER(float, FlowSpeed)
    // B-053 Metal (ShadingModel 3): specular colour F0 and thin-film oxide strength. Also uses the Emissive / Crust values.
    SHADER_PARAMETER(FVector3f, MetalReflectance)
    SHADER_PARAMETER(float, Iridescence)

    // B-038 surface waves (render only, FFluidLookSettings::Waves). Gerstner waves in the plane at right angles to gravity
    // (WaveTangent, WaveBitangent, WaveUp: unit vectors in local space). Lengths in local units, WaveGravity = |gravity|
    // in local units/s^2 (deep-water dispersion), WaveDirection = unit direction in (WaveTangent, WaveBitangent).
    SHADER_PARAMETER(uint32, WavesEnabled)
    SHADER_PARAMETER(float, WaveAmplitude)
    SHADER_PARAMETER(float, WaveLength)
    SHADER_PARAMETER(float, WaveSpeed)
    SHADER_PARAMETER(FVector2f, WaveDirection)
    SHADER_PARAMETER(float, WaveChoppiness)
    SHADER_PARAMETER(float, WaveGravity)
    SHADER_PARAMETER(FVector3f, WaveUp)
    SHADER_PARAMETER(FVector3f, WaveTangent)
    SHADER_PARAMETER(FVector3f, WaveBitangent)
    SHADER_PARAMETER(uint32, OpenFaces) // EFluidOpenFace bits: waves are not faded out at open faces
    // B-058 flow ripples: strength (0 = off), feature size (local units), speed range (local units/s) over which they
    // fade in, and the flow map (mean velocity per texel; a black dummy when off).
    SHADER_PARAMETER(float, FlowRipples)
    SHADER_PARAMETER(float, FlowRippleSize)
    SHADER_PARAMETER(FVector2f, FlowSpeedRange)
    SHADER_PARAMETER_RDG_TEXTURE_SRV(Texture3D<float4>, FlowMap)

    // B-064 render quality. MaxMarchSteps: density samples per pixel (all segments). PixelStepScale: the march step is at
    // least this many pixel footprints at the ray's distance (0 = off); PixelAngle: radians per marched pixel.
    SHADER_PARAMETER(uint32, MaxMarchSteps)
    SHADER_PARAMETER(float, PixelStepScale)
    SHADER_PARAMETER(float, PixelAngle)
    // Low-resolution march (ATLAS_LOW_RES permutation): one pixel per Downsample x Downsample block of the dispatch rect, the
    // pixel at SampleOffset inside the block. Writes LowColor (rgb, a = fluid seen) and LowDepth (x = depth in, y = fluid
    // front surface, device Z) for the depth-aware upsample (FFluidUpsampleParams) instead of Target / FluidDepthOut.
    SHADER_PARAMETER(int32, Downsample)
    SHADER_PARAMETER(FIntPoint, SampleOffset)
    SHADER_PARAMETER(FUintVector2, LowResSize)
    SHADER_PARAMETER_RDG_TEXTURE_UAV(RWTexture2D<float4>, LowColor)
    SHADER_PARAMETER_RDG_TEXTURE_UAV(RWTexture2D<float2>, LowDepth)
END_SHADER_PARAMETER_STRUCT()

// FluidMarch.usf "Upsample" (B-064): low-resolution march result -> full resolution inside the dispatch rect. Each pixel
// blends the 4 nearest low-resolution samples, weighted by distance and by how close their scene depth is to its own; a
// sample whose fluid is behind this pixel's own geometry (or that saw no fluid) counts as this pixel's scene colour, so
// edges against scene geometry stay sharp.
BEGIN_SHADER_PARAMETER_STRUCT(FFluidUpsampleParams, )
    SHADER_PARAMETER_STRUCT_REF(FViewUniformShaderParameters, View)
    SHADER_PARAMETER_RDG_TEXTURE(Texture2D, SceneColor)
    SHADER_PARAMETER_RDG_TEXTURE(Texture2D, FluidDepthIn)
    SHADER_PARAMETER_RDG_TEXTURE(Texture2D<float4>, LowColorIn)
    SHADER_PARAMETER_RDG_TEXTURE(Texture2D<float2>, LowDepthIn)
    SHADER_PARAMETER_RDG_TEXTURE_UAV(RWTexture2D<float3>, Target)
    SHADER_PARAMETER_RDG_TEXTURE_UAV(RWTexture2D<float>, FluidDepthOut)
    SHADER_PARAMETER(FIntPoint, DispatchMin)
    SHADER_PARAMETER(FIntPoint, DispatchMax)
    SHADER_PARAMETER(int32, Downsample)
    SHADER_PARAMETER(FIntPoint, SampleOffset)
    SHADER_PARAMETER(FUintVector2, LowResSize)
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
    // bHeat: ATLAS_RENDERPREP_HEAT (B-048); Velocities and HeatMap must be bound.
    FRDGPassRef GenerateDensityMap(FRDGBuilder& GraphBuilder, FGlobalShaderMap* GlobalShaderMap, FRenderPrepParams Params, bool bHeat = false);
    // B-058: the half-resolution flow map (mean particle velocity per texel).
    FRDGPassRef GenerateFlowMap(FRDGBuilder& GraphBuilder, FGlobalShaderMap* GlobalShaderMap, const FRenderFlowParams& Params);
    FRDGPassRef BlurDensityMap(FRDGBuilder& GraphBuilder, FGlobalShaderMap* GlobalShaderMap, FDensityBlurParams Params);
    FRDGPassRef BuildFluidRegion(FRDGBuilder& GraphBuilder, FGlobalShaderMap* GlobalShaderMap, const FFluidRegionParams& Params);
    // bWriteFluidDepth: write FluidDepthOut (another volume is drawn after this one). bLowRes (B-064): march LowResSize pixels
    // into LowColor / LowDepth (bWriteFluidDepth must be false; the upsample writes the depth chain).
    FRDGPassRef Raymarch(FRDGBuilder& GraphBuilder, FGlobalShaderMap* GlobalShaderMap, FFluidMarchParams Params, bool bWriteFluidDepth, bool bLowRes = false);
    // B-064: depth-aware upsample of a low-resolution march into Target (and FluidDepthOut when bWriteFluidDepth).
    FRDGPassRef Upsample(FRDGBuilder& GraphBuilder, FGlobalShaderMap* GlobalShaderMap, const FFluidUpsampleParams& Params, bool bWriteFluidDepth);
    FRDGPassRef CopyDepth(FRDGBuilder& GraphBuilder, FGlobalShaderMap* GlobalShaderMap, const FFluidCopyDepthParams& Params);
}

namespace FluidMathDispatch
{
    // B-039: append this step's new particles (one thread each), then update the alive count and the indirect arguments.
    FRDGPassRef EmitParticles(FRDGBuilder& GraphBuilder, FGlobalShaderMap* GlobalShaderMap, const FFluidEmitParams& Params);
    FRDGPassRef FinalizeParticleCount(FRDGBuilder& GraphBuilder, FGlobalShaderMap* GlobalShaderMap, const FFluidFinalizeCountParams& Params);
    // B-040: after the reorder, the alive count = start of the dead key (removed particles) + the indirect arguments.
    FRDGPassRef CompactParticleCount(FRDGBuilder& GraphBuilder, FGlobalShaderMap* GlobalShaderMap, const FFluidCompactCountParams& Params);
    FRDGPassRef ExternalForces(FRDGBuilder& GraphBuilder, FGlobalShaderMap* GlobalShaderMap, FFluidMathParams Params);
    // Counting sort (B-029): count per key (SpatialOffsets must be cleared to 0 first) ...
    FRDGPassRef UpdateSpatialLookup(FRDGBuilder& GraphBuilder, FGlobalShaderMap* GlobalShaderMap, FFluidMathParams Params);
    // ... exclusive prefix sum of Count uint elements of Data, in place (counts -> start indices) ...
    void ScanExclusive(FRDGBuilder& GraphBuilder, FGlobalShaderMap* GlobalShaderMap, FRDGBufferRef Data, uint32 Count);
    // ... move every particle to its sorted slot (into the Sorted* buffers).
    FRDGPassRef ReorderParticles(FRDGBuilder& GraphBuilder, FGlobalShaderMap* GlobalShaderMap, const FFluidReorderParams& Params);
    FRDGPassRef CalculateDensity(FRDGBuilder& GraphBuilder, FGlobalShaderMap* GlobalShaderMap, FFluidMathParams Params);
    // bSurfaceTension (B-077): the ATLAS_SURFACE_TENSION permutation (+ the cohesion force).
    FRDGPassRef CalculatePressureForce(FRDGBuilder& GraphBuilder, FGlobalShaderMap* GlobalShaderMap, FFluidMathParams Params, bool bSurfaceTension = false);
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

    	// B-077: add the surface tension (cohesion) force.
    	class FSurfaceTension : SHADER_PERMUTATION_BOOL("ATLAS_SURFACE_TENSION");
    	using FPermutationDomain = TShaderPermutationDomain<FSurfaceTension>;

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

    class FFluidMathEmitParticles : public FGlobalShader
    {
    public:
    	DECLARE_GLOBAL_SHADER(FFluidMathEmitParticles);
    	SHADER_USE_PARAMETER_STRUCT(FFluidMathEmitParticles, FGlobalShader);

    	using FParameters = FFluidEmitParams;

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

    class FFluidMathFinalizeParticleCount : public FGlobalShader
    {
    public:
    	DECLARE_GLOBAL_SHADER(FFluidMathFinalizeParticleCount);
    	SHADER_USE_PARAMETER_STRUCT(FFluidMathFinalizeParticleCount, FGlobalShader);

    	using FParameters = FFluidFinalizeCountParams;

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

    class FFluidMathCompactParticleCount : public FGlobalShader
    {
    public:
    	DECLARE_GLOBAL_SHADER(FFluidMathCompactParticleCount);
    	SHADER_USE_PARAMETER_STRUCT(FFluidMathCompactParticleCount, FGlobalShader);

    	using FParameters = FFluidCompactCountParams;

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

    	// B-048: also gather the particle speed and update the heat map (Emissive shading only).
    	class FHeat : SHADER_PERMUTATION_BOOL("ATLAS_RENDERPREP_HEAT");
    	using FPermutationDomain = TShaderPermutationDomain<FHeat>;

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

    // B-058: RenderPrep.usf "ComputeFlow" (ATLAS_RENDERPREP_FLOW = 1).
    class FRenderFlowShader : public FGlobalShader
    {
    public:
    	DECLARE_GLOBAL_SHADER(FRenderFlowShader);
    	SHADER_USE_PARAMETER_STRUCT(FRenderFlowShader, FGlobalShader);

    	using FParameters = FRenderFlowParams;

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
    		OutEnvironment.SetDefine(TEXT("ATLAS_RENDERPREP_FLOW"), 1);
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
    	// B-064: low-resolution march into LowColor / LowDepth (the upsample pass writes the depth chain).
    	class FLowRes : SHADER_PERMUTATION_BOOL("ATLAS_LOW_RES");
    	using FPermutationDomain = TShaderPermutationDomain<FWriteFluidDepth, FLowRes>;

        // Basic shader initialization
        static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters) {
            const FPermutationDomain PermutationVector(Parameters.PermutationId);
            if (PermutationVector.Get<FWriteFluidDepth>() && PermutationVector.Get<FLowRes>()) return false;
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

    // B-064: depth-aware upsample of the low-resolution march (FluidMarch.usf "Upsample").
    class FFluidUpsampleShader : public FGlobalShader
    {
    public:
    	DECLARE_GLOBAL_SHADER(FFluidUpsampleShader);
    	SHADER_USE_PARAMETER_STRUCT(FFluidUpsampleShader, FGlobalShader);

    	using FParameters = FFluidUpsampleParams;

    	class FWriteFluidDepth : SHADER_PERMUTATION_BOOL("ATLAS_WRITE_FLUID_DEPTH");
    	using FPermutationDomain = TShaderPermutationDomain<FWriteFluidDepth>;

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
    		OutEnvironment.SetDefine(TEXT("THREADS_X"), 32); // B-039: same indirect arguments as the particle passes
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