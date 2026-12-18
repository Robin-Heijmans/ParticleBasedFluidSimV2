#pragma once

#include "CoreMinimal.h"
#include "RenderGraphUtils.h"
#include "SceneViewExtension.h"
#include "SceneRendererInterface.h"
#include "DataDrivenShaderPlatformInfo.h"
#include "PostProcess/PostProcessMaterial.h"
#include "SceneView.h"
#include "UObject/ObjectKey.h"

#include "ParticleLibrary.h"
#include "Shaders.h"
#include "FluidRenderQuality.h"

class UFluidBoundingVolumeComponent;

// GPU state of every fluid volume, keyed by a volume id. RENDER THREAD ONLY: the game thread never touches
// the map; it adds, updates and removes entries with ENQUEUE_RENDER_COMMAND (lambdas hold a shared ref, so
// the registry outlives the extension while commands are in flight).
struct FFluidRenderRegistry
{
	TMap<uint32, TUniquePtr<FParticleBuffers>> Volumes;
	// B-064: render quality in effect (set by the game thread when Atlas.Quality / sg.EffectsQuality changes).
	FAtlasRenderQuality Quality;
};

class FFluidExtention : public FSceneViewExtensionBase
{
public:
	FFluidExtention(const FAutoRegister& AutoRegister);
	virtual ~FFluidExtention() override;

	virtual int32 GetPriority() const { return 1 << 16; };
	virtual void SetupViewFamily(FSceneViewFamily& InViewFamily) override {};
	virtual void SetupView(FSceneViewFamily& InViewFamily, FSceneView& InView) override {};

	/* Setup before rendering happens in here. */
	virtual void BeginRenderViewFamily(FSceneViewFamily& InViewFamily) override;

	/* All the rendering happens in here. */
	virtual void PreRenderView_RenderThread(FRDGBuilder& GraphBuilder, FSceneView& InViewy) override;
	virtual void PrePostProcessPass_RenderThread(FRDGBuilder& GraphBuilder, const FSceneView& InView, const FPostProcessingInputs& Inputs) override;

	// Game thread: release the GPU buffers of every volume of this world (world cleanup: PIE end, level unload).
	void OnWorldCleanup(UWorld* World, bool bSessionEnded, bool bCleanupResources);
	// Game thread: release every volume (subsystem shutdown).
	void ReleaseAll_GameThread();

private:
	// Game-thread bookkeeping of one volume that has GPU buffers on the render thread.
	struct FVolumeEntry
	{
		uint32 Id = 0;                     // key into FFluidRenderRegistry::Volumes
		uint32 Generation = 0;             // UFluidBoundingVolumeComponent::GPUResourceGeneration at creation
		TObjectKey<UWorld> World;          // world the buffers were made for
		int32 NumParticles = 0;            // particles uploaded at creation (Atlas.Debug only)
		int32 Capacity = 0;                // particle pool size of the buffers (B-039)
		TMap<uint32, FFluidEmitterState> EmitterStates; // B-039: GPU-solver schedule state per emitter (key: emitter id)
		TMap<uint32, FFluidSinkState> SinkStates;       // B-040: GPU-solver rate-limit state per sink (key: sink id)
		float Accumulator = 0.f;           // own fixed-step clock (seconds not yet simulated)
		uint64 LastUpdateFrame = MAX_uint64; // GFrameCounter of the last clock advance / settings push
		// B-061 sleep (UpdateSleep): simulated seconds the fluid has been calm with nothing active, whether it sleeps, and a
		// hash of everything that can stir it (last frame's), so any change wakes it.
		float CalmTime = 0.f;
		bool bSleeping = false;
		uint32 SleepFingerprint = 0;
	};

	// Game thread, B-061: decide whether this volume sleeps this frame (settled and nothing can stir it, see
	// UFluidBoundingVolumeComponent::bSleepWhenSettled). Returns true when its simulation steps must be skipped.
	bool UpdateSleep(FVolumeEntry& Entry, const UFluidBoundingVolumeComponent& FluidComp, const FFluidGPUSettings& Settings);

	// Game thread: drop entries whose volume is gone, unregistered, released, regenerated or moved worlds.
	void SweepStaleVolumes();
	// Game thread: create / release / update the GPU state of one volume of the world being rendered.
	void UpdateVolume(UFluidBoundingVolumeComponent* FluidComp, UWorld* World);
	FVolumeEntry* CreateRenderVolume(UFluidBoundingVolumeComponent* FluidComp, UWorld* World);
	void RemoveRenderVolume(const TObjectKey<UFluidBoundingVolumeComponent>& Key);
	// Game thread: advance the volume's fixed-step clock by this frame; returns the number of FluidFixedTimeStep
	// steps to simulate this frame (0 = none, at most MaxSubsteps).
	uint32 AdvanceClock(FVolumeEntry& Entry, const UWorld* World, uint32 MaxSubsteps) const;

	// Game thread only.
	TMap<TObjectKey<UFluidBoundingVolumeComponent>, FVolumeEntry> Volumes;
	uint32 NextVolumeId = 1;
	uint64 LastSweepFrame = MAX_uint64;
	// B-064: render quality of this frame (game thread copy; the render thread has its own in RenderRegistry).
	FAtlasRenderQuality Quality;
	int32 PushedQualityLevel = -1; // level last sent to the render thread (-1: none yet)
	int32 PushedDownsampleOverride = 0; // Atlas.Quality.MarchDownsample last sent
	// B-064: once per engine frame, read Atlas.Quality / sg.EffectsQuality and pass a change on to the render thread.
	void UpdateRenderQuality();

	// Render thread only (see FFluidRenderRegistry).
	TSharedRef<FFluidRenderRegistry, ESPMode::ThreadSafe> RenderRegistry;

};
