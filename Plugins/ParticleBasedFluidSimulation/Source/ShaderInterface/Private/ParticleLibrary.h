// Example from: https://unreal.shadeup.dev/docs/compute (08.09.2025)

#pragma once

#include "CoreMinimal.h"
#include "Shader.h"
#include "RHI.h"
#include "GlobalShader.h"
#include "RenderGraphUtils.h"

#include "Shaders.h"
#include "FluidGPUSettings.h"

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
};

// GPU state of ONE fluid volume: persistent particle buffers, density map, settings copy.
// Plain render-thread object (not a UObject): created, used and destroyed only on the render thread, inside
// FFluidRenderRegistry (FluidExtention.h). The game thread talks to it only through ENQUEUE_RENDER_COMMAND.
class FParticleBuffers
{
public:
	// Render thread: allocate the buffers, upload the initial particles and build the first spatial lookup.
	// Returns false (nothing allocated) when there are no particles.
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
	void DispatchFluidRender(FRDGBuilder& GraphBuilder, FGlobalShaderMap* GlobalShaderMap, FRDGTexture* SceneColor, FRDGTexture* SceneDepth,
		FRDGTexture* FluidDepthIn, FRDGTexture* FluidDepthOut, const FSceneView& InView, const FIntRect& PixelRect);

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

	bool IsInitialized() const { return bInitialized; }
	bool IsInScene(const FSceneInterface* Scene) const { return OwnerScene == nullptr || OwnerScene == Scene; }
	const FFluidGPUSettings& GetGPUSettings() const { return GPUSettings; }

private:
	// Render thread: register the density map and its fluid region with this graph, (re)building them when the particles
	// or the density settings changed since the last build (B-031). Recreates the texture when the resolution changed.
	void UpdateDensityMap(FRDGBuilder& GraphBuilder, FGlobalShaderMap* GlobalShaderMap, FRDGTextureRef& OutDensityMap, FRDGBufferRef& OutFluidRegion);

	// Render thread: counting sort of the particles by hash key (B-029): clear + count, prefix sum, reorder every
	// particle buffer into key order. Needs the transient buffers in FluidMath (created by DispatchFluidMath).
	void BuildSpatialLookup(FRDGBuilder& GraphBuilder, FGlobalShaderMap* GlobalShaderMap, const FFluidMathParams& FluidMath,
		FRDGBufferRef ParticleCellsRef, FRDGBufferRef SortedPositionsRef, FRDGBufferRef SortedPredictedPositionsRef, FRDGBufferRef SortedVelocitiesRef);

	// Render thread: (re)create the uniform buffers from GPUSettings.
	void UpdateUniformBuffers(EUniformBufferUsage Usage);

	// Render-thread copy of the volume settings.
	FFluidGPUSettings GPUSettings;
	bool bInitialized = false;
	const FSceneInterface* OwnerScene = nullptr;

	// Particle count the buffers were allocated with. Settings pushed later cannot change it.
	uint32 NumAllocatedParticles = 0;
	// Smoothing radius the current spatial lookup was built with (< 0: no lookup yet).
	float LookupSmoothingRadius = -1.f;

	// Graph the *Ref members below belong to (Register). Builder address + render frame, because builders live
	// on the stack and can reuse the same address in a later frame.
	const FRDGBuilder* RegisteredBuilder = nullptr;
	uint64 RegisteredFrame = MAX_uint64;

	// Persistent through frames
	TRefCountPtr<FRDGPooledBuffer> Positions;
	TRefCountPtr<FRDGPooledBuffer> PredictedPositions;
	TRefCountPtr<FRDGPooledBuffer> Velocities;
	TRefCountPtr<FRDGPooledBuffer> Densities;
	TRefCountPtr<FRDGPooledBuffer> NearDensities;
	TRefCountPtr<FRDGPooledBuffer> SpatialIndices;
	TRefCountPtr<FRDGPooledBuffer> SpatialOffsets;

	TRefCountPtr<IPooledRenderTarget> DensityMap;
	// Bricks of DensityMap that can hold fluid, 6 uints (RenderPrep.usf BuildFluidRegion): FluidMarch clips its rays to
	// them (empty-space skipping, B-031).
	TRefCountPtr<FRDGPooledBuffer> FluidRegion;
	// Size the density map was (re)created with by UpdateDensityMap (0 = not yet).
	uint32 DensityMapResolution = 0;

	// B-031: bumped every time DispatchFluidMath changes the particle buffers (simulation step or lookup rebuild).
	uint64 SimulationVersion = 0;
	// Everything the density map depends on. UpdateDensityMap rebuilds it only when this changes, so frames without a
	// simulation step, and extra views / view families in the same frame, reuse it. Robust to several graphs per
	// frame: it is not keyed on the graph builder or the frame number.
	struct FDensityMapKey
	{
		uint64 SimulationVersion = MAX_uint64;
		uint32 Resolution = 0;
		uint32 NumParticles = 0;
		float SmoothingRadius = 0.f;
		float SurfaceSmoothing = 0.f;
		FVector3f LocalExtent = FVector3f::ZeroVector;
		bool operator==(const FDensityMapKey& Other) const
		{
			return SimulationVersion == Other.SimulationVersion && Resolution == Other.Resolution && NumParticles == Other.NumParticles
				&& SmoothingRadius == Other.SmoothingRadius && SurfaceSmoothing == Other.SurfaceSmoothing && LocalExtent == Other.LocalExtent;
		}
	};
	FDensityMapKey DensityMapKey;

	// Uniform Buffers
	TUniformBufferRef<FFluidEnvironment> UBFluidEnvironment;
	TUniformBufferRef<FFluidVolumeLocal> UBFluidBounds;
	TUniformBufferRef<FFluidVolume> UBFluidVolume;

	// These are local to a single graph (see RegisteredBuilder)
	FRDGBufferRef PositionsRef = nullptr;
	FRDGBufferRef PredictedPositionsRef = nullptr;
	FRDGBufferRef VelocitiesRef = nullptr;
	FRDGBufferRef DensitiesRef = nullptr;
	FRDGBufferRef NearDensitiesRef = nullptr;
	FRDGBufferRef SpatialIndicesRef = nullptr;
	FRDGBufferRef SpatialOffsetsRef = nullptr;
};
