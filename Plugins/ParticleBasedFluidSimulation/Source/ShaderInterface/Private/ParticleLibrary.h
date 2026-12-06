// Example from: https://unreal.shadeup.dev/docs/compute (08.09.2025)

#pragma once

#include "CoreMinimal.h"
#include "Shader.h"
#include "RHI.h"
#include "GlobalShader.h"
#include "RenderGraphUtils.h"
#include "Components/SceneComponent.h"

#include "Shaders.h"
#include "FluidGPUSettings.h"
#include "ParticleLibrary.generated.h"


UCLASS()
class SHADERINTERFACE_API UParticleBuffers : public USceneComponent
{
GENERATED_BODY()
public:
	UParticleBuffers() = default;

	void Initialize(class UFluidBoundingVolumeComponent* Volume);
	
	// Call this at the beginning of the frame
	void Register(FRDGBuilder& GraphBuilder);

	virtual void OnUnregister() override;

	void DispatchFluidMath(FRDGBuilder& GraphBuilder, FGlobalShaderMap* GlobalShaderMap);
	void DispatchPOCollisionResolution(FRDGBuilder& GraphBuilder, FGlobalShaderMap* GlobalShaderMap, FFluidMathParams& FluidMath);
	void DispatchFluidRender(FRDGBuilder& GraphBuilder, FGlobalShaderMap* GlobalShaderMap, FRDGTexture* SceneColor, FRDGTexture* SceneDepth, const FSceneView& InView);

	// Game thread: queue a copy of the volume's settings for the render thread (built by
	// UFluidBoundingVolumeComponent::MakeGPUSettings). Called every frame by FFluidExtention.
	void SetGPUSettings_GameThread(FFluidGPUSettings InSettings);

	// Render thread: true when DispatchFluidMath has to run this frame (a simulation step is due, or the
	// spatial lookup is missing / was built with a different smoothing radius and the density map needs it).
	bool NeedsSimulationDispatch() const;
	// Render thread: call after DispatchFluidMath, so further views in the same frame don't step again.
	void OnSimulationDispatched();

	// Render-thread copy of the volume settings. Only read/written on the render thread.
	FFluidGPUSettings GPUSettings;
	bool bInitialized = false;
	// Scene of the world that owns this volume (set on the game thread before Initialize). Only compared against
	// FSceneView::Family->Scene on the render thread, never dereferenced.
	const class FSceneInterface* OwnerScene = nullptr;
private:
	// Render thread: (re)create the density map when the requested resolution changed (or on first use).
	FRDGTextureRef GetOrCreateDensityMap(FRDGBuilder& GraphBuilder);

	// Render thread: (re)create the uniform buffers from GPUSettings.
	void UpdateUniformBuffers(EUniformBufferUsage Usage);

	// Particle count the buffers were allocated with. Settings pushed later cannot change it.
	uint32 NumAllocatedParticles = 0;
	// Smoothing radius the current spatial lookup was built with (< 0: no lookup yet).
	float LookupSmoothingRadius = -1.f;


	// Persistent through frames
	TRefCountPtr<FRDGPooledBuffer> Positions;
	TRefCountPtr<FRDGPooledBuffer> PredictedPositions;
	TRefCountPtr<FRDGPooledBuffer> Velocities;
	TRefCountPtr<FRDGPooledBuffer> Densities;
	TRefCountPtr<FRDGPooledBuffer> NearDensities;
	TRefCountPtr<FRDGPooledBuffer> SpatialIndices;
	TRefCountPtr<FRDGPooledBuffer> SpatialOffsets;
	
	const FUintVector3 DensityMapSize = FUintVector3(128, 128, 128); // initial allocation only, see GetOrCreateDensityMap
	TRefCountPtr<IPooledRenderTarget> DensityMap;
	// Size the density map was (re)created with by GetOrCreateDensityMap (0 = not yet).
	uint32 DensityMapResolution = 0;

	// Uniform Buffers
	TUniformBufferRef<FFluidEnvironment> UBFluidEnvironment;
	TUniformBufferRef<FFluidVolumeLocal> UBFluidBounds;
	TUniformBufferRef<FFluidVolume> UBFluidVolume;

	// These are local to a single frame
	FRDGBufferRef PositionsRef = nullptr;
	FRDGBufferRef PredictedPositionsRef = nullptr;
	FRDGBufferRef VelocitiesRef = nullptr;
	FRDGBufferRef DensitiesRef = nullptr;
	FRDGBufferRef NearDensitiesRef = nullptr;
	FRDGBufferRef SpatialIndicesRef = nullptr;
	FRDGBufferRef SpatialOffsetsRef = nullptr;
	
	// Only used by the initial particle upload and collision queries (B-022 moves those to the game thread).
	class UFluidBoundingVolumeComponent* ParentVolume = nullptr;
};