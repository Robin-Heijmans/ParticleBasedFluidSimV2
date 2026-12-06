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

class FFluidExtention : public FSceneViewExtensionBase 
{
public:
	FFluidExtention(const FAutoRegister& AutoRegister);

	virtual int32 GetPriority() const { return 1 << 16; };
	virtual void SetupViewFamily(FSceneViewFamily& InViewFamily) override {};
	virtual void SetupView(FSceneViewFamily& InViewFamily, FSceneView& InView) override {};

	/* Setup before rendering happens in here. */
	virtual void BeginRenderViewFamily(FSceneViewFamily& InViewFamily) override;
	
	/* All the rendering happens in here. */
	virtual void PreRenderView_RenderThread(FRDGBuilder& GraphBuilder, FSceneView& InViewy) override;
	virtual void PrePostProcessPass_RenderThread(FRDGBuilder& GraphBuilder, const FSceneView& InView, const FPostProcessingInputs& Inputs) override;

private:

	void ReleaseBufferComponents(UFluidBoundingVolumeComponent* FluidComp);
	void GenerateBufferComponents(UFluidBoundingVolumeComponent* FluidComp);
	// Game thread: copy the volume's FFluidGPUSettings to its UParticleBuffers (render thread).
	void PushGPUSettings(UFluidBoundingVolumeComponent* FluidComp, float StepDeltaTime);

	// Game thread: fixed-step accumulator per world (editor world, PIE worlds, ...).
	struct FSimClock
	{
		float TotalTime = 0.0f;
		uint64 LastFrame = MAX_uint64;
	};
	TMap<TObjectKey<UWorld>, FSimClock> SimClocks;
    const float FixedTimeStep = 1.f / 60.f;
	bool bIsReleasing = false;
};