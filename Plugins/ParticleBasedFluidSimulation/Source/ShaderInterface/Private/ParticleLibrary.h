// Example from: https://unreal.shadeup.dev/docs/compute (08.09.2025)

#pragma once

#include "CoreMinimal.h"
#include "Shader.h"
#include "RHI.h"
#include "GlobalShader.h"
#include "RenderGraphUtils.h"
#include "RHIGPUReadback.h"

#include "Shaders.h"
#include "FluidGPUSettings.h"
#include "FluidRenderQuality.h"

class FSceneInterface;
class FViewInfo;

// Everything the render thread needs to create the GPU buffers of one volume. Built on the game thread
// (FFluidExtention::CreateRenderVolume) and moved into the render command: no UObject pointers.
struct FParticleBuffersInitData
{
	TArray<FVector3f> Positions;   // unscaled local space of Bounds
	TArray<FVector3f> Velocities;
	FFluidGPUSettings Settings;
	// Scene of the world that owns the volume. Only compared against FSceneView::Family->Scene, never dereferenced.
	const FSceneInterface* OwnerScene = nullptr;
	// B-039: where the delayed alive-count readback is published for the game thread (stats, Atlas.Debug). May be null.
	TSharedPtr<FFluidGPUStats, ESPMode::ThreadSafe> Stats;
};

// GPU state of ONE fluid volume: persistent particle buffers, density map, settings copy.
// Plain render-thread object (not a UObject): created, used and destroyed only on the render thread, inside
// FFluidRenderRegistry (FluidExtention.h). The game thread talks to it only through ENQUEUE_RENDER_COMMAND.
class FParticleBuffers
{
public:
	~FParticleBuffers();

	// Render thread: allocate the buffers, upload the initial particles and build the first spatial lookup.
	// The buffers are sized to InitData.Settings.ParticleCapacity (the pool, B-039); the initial particles may be none.
	// Returns false (nothing allocated) when the pool is empty.
	bool Initialize_RenderThread(FRHICommandListImmediate& RHICmdList, FParticleBuffersInitData&& InitData);

	// Render thread: register the persistent buffers with this graph and build this frame's uniform buffers.
	// Safe to call several times per graph (later calls reuse the registration).
	void Register(FRDGBuilder& GraphBuilder);

	// Render thread: GPUSettings.NumSubsteps fixed steps of GPUSettings.DeltaTime (B-030), or only a spatial lookup
	// rebuild when no step is due but the lookup is stale.
	void DispatchFluidMath(FRDGBuilder& GraphBuilder, FGlobalShaderMap* GlobalShaderMap);
	// Render thread: raymarch this volume into SceneColor, only inside PixelRect (GetScreenRect). Rebuilds the density
	// map first when the particles moved since it was last built (B-031: shared by all views and frames until then).
	// FluidDepthIn: opaque depth + front surfaces of the volumes drawn before this one (B-032), nullptr = SceneDepth.
	// FluidDepthOut: when not nullptr, receives FluidDepthIn + this volume's front surface inside PixelRect (the caller
	// fills the rest of the view rect).
	// Quality (B-064): march resolution (Downsample > 1: low-resolution march + depth-aware upsample), adaptive step, step
	// budget. The other quality values are already folded into GPUSettings by the game thread.
	void DispatchFluidRender(FRDGBuilder& GraphBuilder, FGlobalShaderMap* GlobalShaderMap, FRDGTexture* SceneColor, FRDGTexture* SceneDepth,
		FRDGTexture* FluidDepthIn, FRDGTexture* FluidDepthOut, const FSceneView& InView, const FIntRect& PixelRect, const FAtlasRenderQuality& Quality);

	// Render thread: screen rectangle (buffer pixels, inside the view rect) the volume's box can cover in this view.
	// The whole view rect when the camera is inside or close to the box. False when the box is off screen.
	bool GetScreenRect(const FViewInfo& View, FIntRect& OutRect) const;
	// Render thread: world distance from ViewOrigin to the nearest point of the volume's box (0 inside). Sort key for
	// back-to-front compositing of several volumes (B-032).
	double GetViewDistance(const FVector& ViewOrigin) const;

	// Render thread: take the settings the game thread pushed this frame.
	void SetGPUSettings(FFluidGPUSettings&& InSettings);

	// Render thread: true when DispatchFluidMath has to run this frame (a simulation step is due, or the
	// spatial lookup is missing / was built with a different smoothing radius and the density map needs it).
	bool NeedsSimulationDispatch() const;
	// Render thread: call after DispatchFluidMath, so further views in the same frame don't step again.
	void OnSimulationDispatched();
	// Render thread: once per frame, start / finish the delayed readback of the alive particle count (B-039, no stall).
	void UpdateStats(FRDGBuilder& GraphBuilder);

	bool IsInitialized() const { return bInitialized; }
	bool IsInScene(const FSceneInterface* Scene) const { return OwnerScene == nullptr || OwnerScene == Scene; }
	const FFluidGPUSettings& GetGPUSettings() const { return GPUSettings; }

private:
	// Render thread: register the density map and its fluid region with this graph, (re)building them when the particles
	// or the density settings changed since the last build (B-031). Recreates the texture when the resolution changed.
	// B-048: for the Emissive shading model also updates the heat map (OutHeatMap, else a black dummy); WorldTimeSeconds
	// (the view family's world time) gives the time since the last update.
	// B-058: with Flow Ripples (not Emissive) also the flow map (OutFlowMap: mean velocity per texel, else a black dummy).
	void UpdateDensityMap(FRDGBuilder& GraphBuilder, FGlobalShaderMap* GlobalShaderMap, double WorldTimeSeconds, FRDGTextureRef& OutDensityMap,
		FRDGBufferRef& OutFluidRegion, FRDGTextureRef& OutHeatMap, FRDGTextureRef& OutFlowMap);

	// Render thread: counting sort of the particles by hash key (B-029): clear + count, prefix sum, reorder every
	// particle buffer into key order. Needs the transient buffers in FluidMath (created by DispatchFluidMath).
	// The reorder writes the other half of the double-buffered particle state and swaps the halves (B-039).
	// bCompact (B-040): the step can remove particles (sinks / open faces): afterwards set the alive count to the start of
	// the dead key (CompactParticleCount).
	void BuildSpatialLookup(FRDGBuilder& GraphBuilder, FGlobalShaderMap* GlobalShaderMap, const FFluidMathParams& FluidMath, FRDGBufferRef ParticleCellsRef, bool bCompact);

	// Render thread: append this step's particles of every emitter to the pool and update the alive count + indirect
	// args on the GPU (B-039). No-op when no emitter emits in this step.
	void EmitParticlesForStep(FRDGBuilder& GraphBuilder, FGlobalShaderMap* GlobalShaderMap, uint32 Step, FRDGBufferSRVRef SpawnsSRV);

	// Double-buffered particle state (B-039): PositionsRef etc. always point at the current half.
	void UpdateCurrentParticleRefs();
	void SwapParticleBuffers(bool bPositions, bool bPredictedPositions, bool bVelocities);

	// Render thread: (re)create the uniform buffers from GPUSettings.
	void UpdateUniformBuffers(EUniformBufferUsage Usage);

	// B-060: add up the size of every persistent GPU resource of this volume and publish it in Stats->GPUMemoryBytes.
	void PublishGPUMemory() const;

	// Render-thread copy of the volume settings.
	FFluidGPUSettings GPUSettings;
	bool bInitialized = false;
	const FSceneInterface* OwnerScene = nullptr;

	// Pool size (particle capacity) the buffers were allocated with. Settings pushed later cannot change it.
	uint32 NumAllocatedParticles = 0;
	// Smoothing radius the current spatial lookup was built with (< 0: no lookup yet).
	float LookupSmoothingRadius = -1.f;
	// B-057: wave maker paddle of the GPU solver (its own clock, advanced per simulated step part; FluidAdvanceWaveMaker).
	FFluidWaveMakerState WaveState;
	uint32 WaveFace = FluidWaveFaceNone;

	// Graph the *Ref members below belong to (Register). Builder address + render frame, because builders live
	// on the stack and can reuse the same address in a later frame.
	const FRDGBuilder* RegisteredBuilder = nullptr;
	uint64 RegisteredFrame = MAX_uint64;

	// Persistent through frames
	// Particle state, two halves each; Current* says which half holds the up-to-date data.
	TRefCountPtr<FRDGPooledBuffer> PooledPositions[2];
	TRefCountPtr<FRDGPooledBuffer> PooledPredictedPositions[2];
	TRefCountPtr<FRDGPooledBuffer> PooledVelocities[2];
	uint32 CurrentPositions = 0;
	uint32 CurrentPredictedPositions = 0;
	uint32 CurrentVelocities = 0;
	TRefCountPtr<FRDGPooledBuffer> Densities;
	TRefCountPtr<FRDGPooledBuffer> NearDensities;
	TRefCountPtr<FRDGPooledBuffer> SpatialOffsets; // Capacity + 2 entries: start per key, dead key (start = alive count, B-040), end
	// B-039: alive particle count on the GPU (uint x4, [0] = alive) and the matching indirect dispatch arguments.
	TRefCountPtr<FRDGPooledBuffer> ParticleCount;
	TRefCountPtr<FRDGPooledBuffer> IndirectArgs;

	// Delayed readback of ParticleCount[0] for Stats (UpdateStats).
	TSharedPtr<FFluidGPUStats, ESPMode::ThreadSafe> Stats;
	TUniquePtr<FRHIGPUBufferReadback> CountReadback;
	bool bCountReadbackPending = false;
	// Fastest particle (speed substeps), read back like the alive count.
	TUniquePtr<FRHIGPUBufferReadback> SpeedReadback;
	bool bSpeedReadbackPending = false;
	uint64 LastStatsFrame = MAX_uint64;

	TRefCountPtr<IPooledRenderTarget> DensityMap;
	// Bricks of DensityMap that can hold fluid, 6 uints (RenderPrep.usf BuildFluidRegion): FluidMarch clips its rays to
	// them (empty-space skipping, B-031).
	TRefCountPtr<FRDGPooledBuffer> FluidRegion;
	// Size the density map was (re)created with by UpdateDensityMap (0 = not yet). B-049: texels spread by the box's aspect
	// ratio (cubic texels), Density Map Resolution^3 in total.
	FIntVector DensityMapDims = FIntVector::ZeroValue;
	// B-048: per-texel "heat" of the Emissive shading model (lava), same size as DensityMap, R32F, persistent: high where the
	// particles move, decaying where they rest. Only allocated while the shading model is Emissive.
	TRefCountPtr<IPooledRenderTarget> HeatMap;
	// World time of the last heat update (< 0: none yet).
	double LastHeatTime = -1.0;
	// B-058: mean particle velocity per texel (RGBA16F, local units/s), half the size of DensityMap, rewritten with it. Only
	// allocated while Flow Ripples is on (not Emissive).
	TRefCountPtr<IPooledRenderTarget> FlowMap;

	// B-031: bumped every time DispatchFluidMath changes the particle buffers (simulation step or lookup rebuild).
	uint64 SimulationVersion = 0;
	// Everything the density map depends on. UpdateDensityMap rebuilds it only when this changes, so frames without a
	// simulation step, and extra views / view families in the same frame, reuse it. Robust to several graphs per
	// frame: it is not keyed on the graph builder or the frame number.
	struct FDensityMapKey
	{
		uint64 SimulationVersion = MAX_uint64;
		uint32 Resolution = 0;
		uint32 ParticleCapacity = 0;
		float SmoothingRadius = 0.f;
		float SurfaceSmoothing = 0.f;
		FVector3f LocalExtent = FVector3f::ZeroVector;
		bool bHeat = false; // B-048
		bool bFlow = false; // B-058
		uint32 OpenFaces = 0; // B-055: the wall correction depends on it
		float SurfaceThreshold = 0.f; // B-049: the fluid region depends on it
		float RenderRadius = 0.f;     // B-049: density map kernel radius (follows Target Density)
		bool operator==(const FDensityMapKey& Other) const
		{
			return SimulationVersion == Other.SimulationVersion && Resolution == Other.Resolution && ParticleCapacity == Other.ParticleCapacity
				&& SmoothingRadius == Other.SmoothingRadius && SurfaceSmoothing == Other.SurfaceSmoothing && LocalExtent == Other.LocalExtent
				&& bHeat == Other.bHeat && bFlow == Other.bFlow && OpenFaces == Other.OpenFaces && SurfaceThreshold == Other.SurfaceThreshold && RenderRadius == Other.RenderRadius;
		}
	};
	FDensityMapKey DensityMapKey;

	// Uniform Buffers
	TUniformBufferRef<FFluidEnvironment> UBFluidEnvironment;
	TUniformBufferRef<FFluidVolumeLocal> UBFluidBounds;
	TUniformBufferRef<FFluidVolume> UBFluidVolume;

	// These are local to a single graph (see RegisteredBuilder)
	FRDGBufferRef PositionsRefs[2] = { nullptr, nullptr };
	FRDGBufferRef PredictedPositionsRefs[2] = { nullptr, nullptr };
	FRDGBufferRef VelocitiesRefs[2] = { nullptr, nullptr };
	FRDGBufferRef PositionsRef = nullptr; // = PositionsRefs[CurrentPositions], same for the next two
	FRDGBufferRef PredictedPositionsRef = nullptr;
	FRDGBufferRef VelocitiesRef = nullptr;
	FRDGBufferRef DensitiesRef = nullptr;
	FRDGBufferRef NearDensitiesRef = nullptr;
	FRDGBufferRef SpatialOffsetsRef = nullptr;
	FRDGBufferRef ParticleCountRef = nullptr;
	FRDGBufferRef IndirectArgsRef = nullptr;
};
