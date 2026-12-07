#include "FluidExtention.h"

#include "CoreMinimal.h"
#include "SceneView.h"
#include "PostProcess/PostProcessInputs.h"
#include "GameFramework/Actor.h"
#include "RHICommandList.h"
#include "UObject/UObjectIterator.h"
#include "Engine/Engine.h"
#include "Engine/World.h"

#include "FluidBoundingVolume.h"
#include "AtlasDebug.h"


namespace
{
	TAutoConsoleVariable<int32> CVarRendering(
		TEXT("Atlas.Rendering"),
		1,
		TEXT("Enable Fluid Rendering \n")
		TEXT(" 0: OFF;")
		TEXT(" 1: ON."),
		ECVF_RenderThreadSafe);

	TAutoConsoleVariable<int32> CVarSimulation(
		TEXT("Atlas.Simulation"),
		1,
		TEXT("Enable Fluid Simulation \n")
		TEXT(" 0: OFF;")
		TEXT(" 1: ON."),
		ECVF_RenderThreadSafe);

	FString GetVolumeName(const UFluidBoundingVolumeComponent* FluidComp)
	{
		return FluidComp->GetOwner() ? FluidComp->GetOwner()->GetActorNameOrLabel() : FluidComp->GetName();
	}
}

FFluidExtention::FFluidExtention(const FAutoRegister& AutoRegister)
	: FSceneViewExtensionBase(AutoRegister)
	, RenderRegistry(MakeShared<FFluidRenderRegistry, ESPMode::ThreadSafe>())
{
	UE_LOG(LogTemp, Log, TEXT("Atlas: Custom SceneViewExtension registered"));
}

FFluidExtention::~FFluidExtention()
{
	// GPU buffers are released by ReleaseAll_GameThread (UFluidSubsystem::Deinitialize). Render commands still
	// in flight hold their own reference to RenderRegistry.
}

// ---------------------------------------------------------------------------------------------------------------
// Game thread
// ---------------------------------------------------------------------------------------------------------------

void FFluidExtention::BeginRenderViewFamily(FSceneViewFamily& InViewFamily)
{
	check(IsInGameThread());
	UWorld* World = InViewFamily.Scene ? InViewFamily.Scene->GetWorld() : nullptr;
	if (World == nullptr) return;

	// Once per engine frame (several view families / worlds can render per frame): release the GPU buffers of
	// volumes that were deleted, unregistered, released or regenerated, before anything of this frame renders.
	if (LastSweepFrame != GFrameCounter)
	{
		LastSweepFrame = GFrameCounter;
		SweepStaleVolumes();
	}

	// Volumes of the world this family renders. Every volume has its own GPU buffers, clock and settings.
	for (TObjectIterator<UFluidBoundingVolumeComponent> It(RF_ClassDefaultObject | RF_ArchetypeObject, true, EInternalObjectFlags::Garbage); It; ++It)
	{
		UFluidBoundingVolumeComponent* FluidComp = *It;
		if (!IsValid(FluidComp) || !FluidComp->IsRegistered() || FluidComp->GetWorld() != World) continue;
		UpdateVolume(FluidComp, World);
	}
}

void FFluidExtention::UpdateVolume(UFluidBoundingVolumeComponent* FluidComp, UWorld* World)
{
	const TObjectKey<UFluidBoundingVolumeComponent> Key(FluidComp);
	FVolumeEntry* Entry = Volumes.Find(Key);

	// Buffers made for an older generation (Remove / Regenerate / respawn) or a volume that asks for new ones.
	if (Entry && (Entry->Generation != FluidComp->GPUResourceGeneration || FluidComp->State != EAtlasVolumeState::SIMULATE))
	{
		RemoveRenderVolume(Key);
		Entry = nullptr;
	}

	switch (FluidComp->State)
	{
	case EAtlasVolumeState::RELEASE:
		FluidComp->State = EAtlasVolumeState::EMPTY;
		return;

	case EAtlasVolumeState::EMPTY:
		return;

	case EAtlasVolumeState::GENERATE:
	case EAtlasVolumeState::SIMULATE:
		// SIMULATE without an entry: the buffers were dropped while the volume was unregistered (level
		// streaming, world cleanup, undo of a delete). Recreate them from the volume's particles.
		if (!Entry)
		{
			Entry = CreateRenderVolume(FluidComp, World);
		}
		FluidComp->State = Entry ? EAtlasVolumeState::SIMULATE : EAtlasVolumeState::EMPTY; // EMPTY: do not retry every frame
		break;
	}
	if (!Entry) return;

	// Once per engine frame per volume, even if several view families render this world (several editor viewports).
	if (Entry->LastUpdateFrame == GFrameCounter) return;
	Entry->LastUpdateFrame = GFrameCounter;

	// Push this frame's settings (B-009 contract). Render-thread code reads only this copy, never the component.
	FFluidGPUSettings Settings = FluidComp->MakeGPUSettings();
	Settings.NumSubsteps = AdvanceClock(*Entry, World, Settings.MaxSubsteps);
	Settings.DeltaTime = Settings.NumSubsteps > 0 ? FluidFixedTimeStep : 0.f;

	if (AtlasDebug::IsEnabled() && GEngine)
	{
		const FString Unsupported = Settings.NumUnsupportedColliders > 0
			? FString::Printf(TEXT(", %d unsupported collider(s) ignored (static mesh?)"), Settings.NumUnsupportedColliders)
			: FString();
		GEngine->AddOnScreenDebugMessage(static_cast<uint64>(0x41544C4100000000ull | Entry->Id), 0.5f,
			Settings.NumUnsupportedColliders > 0 ? FColor::Orange : FColor::Cyan,
			FString::Printf(TEXT("Atlas: %s (%s): %d particles, %d collider(s)%s"),
				*GetVolumeName(FluidComp), World->IsGameWorld() ? TEXT("game") : TEXT("editor"),
				Entry->NumParticles, Settings.Colliders.Num(), *Unsupported));
	}

	ENQUEUE_RENDER_COMMAND(AtlasUpdateGPUSettings)(
	[Registry = RenderRegistry, Id = Entry->Id, Settings = MoveTemp(Settings)](FRHICommandListImmediate& RHICmdList) mutable
	{
		if (TUniquePtr<FParticleBuffers>* Buffers = Registry->Volumes.Find(Id))
		{
			(*Buffers)->SetGPUSettings(MoveTemp(Settings));
		}
	});
}

uint32 FFluidExtention::AdvanceClock(FVolumeEntry& Entry, const UWorld* World, uint32 MaxSubsteps) const
{
	float FrameSeconds = 0.f;
	if (CVarSimulation.GetValueOnGameThread() == 1 &&
		(World->WorldType == EWorldType::Game || World->WorldType == EWorldType::PIE) &&
		!World->IsPaused())
	{
		FrameSeconds = World->GetDeltaSeconds();
	}
	// B-030: up to MaxSubsteps fixed steps per frame, so the fluid runs in real time at 30 fps as well as at 120 fps.
	// The remainder below one step is carried to the next frame; time beyond MaxSubsteps steps is dropped.
	// Same clock as the CPU reference solver (UFluidBoundingVolumeComponent::TickComponent).
	return FluidAdvanceFixedStepClock(Entry.Accumulator, FrameSeconds, MaxSubsteps);
}

FFluidExtention::FVolumeEntry* FFluidExtention::CreateRenderVolume(UFluidBoundingVolumeComponent* FluidComp, UWorld* World)
{
	// The GPU buffers are filled from the particles the volume generated, so check that count.
	const int32 NumParticles = FluidComp->Simulation ? FluidComp->Simulation->GetParticles().Num() : 0;
	if (NumParticles > UFluidBoundingVolumeComponent::MaxGPUParticles || NumParticles <= 0)
	{
		// Normally caught earlier by UFluidBoundingVolumeComponent::RequestGPUBuffers (with a clearer message).
		UE_LOG(LogTemp, Warning, TEXT("Atlas: %s: cannot create GPU buffers for %d particles (allowed 1 - %d)"),
			*GetVolumeName(FluidComp), NumParticles, UFluidBoundingVolumeComponent::MaxGPUParticles);
		return nullptr;
	}

	// Copy everything the render thread needs now, on the game thread (positions in unscaled local space of Bounds).
	FParticleBuffersInitData InitData;
	InitData.Positions.Reserve(NumParticles);
	InitData.Velocities.Reserve(NumParticles);
	for (const FParticle& Particle : FluidComp->Simulation->GetParticles())
	{
		InitData.Positions.Add(FVector3f(Particle.Position));
		InitData.Velocities.Add(FVector3f(Particle.Velocity));
	}
	InitData.Settings = FluidComp->MakeGPUSettings();
	// Render only into views of this volume's world.
	InitData.OwnerScene = World->Scene;

	FVolumeEntry& Entry = Volumes.Add(TObjectKey<UFluidBoundingVolumeComponent>(FluidComp));
	Entry.Id = NextVolumeId++;
	Entry.Generation = FluidComp->GPUResourceGeneration;
	Entry.World = TObjectKey<UWorld>(World);
	Entry.NumParticles = NumParticles;

	ENQUEUE_RENDER_COMMAND(AtlasCreateVolume)(
	[Registry = RenderRegistry, Id = Entry.Id, InitData = MoveTemp(InitData)](FRHICommandListImmediate& RHICmdList) mutable
	{
		TUniquePtr<FParticleBuffers> Buffers = MakeUnique<FParticleBuffers>();
		if (Buffers->Initialize_RenderThread(RHICmdList, MoveTemp(InitData)))
		{
			Registry->Volumes.Add(Id, MoveTemp(Buffers));
		}
	});

	UE_LOG(LogTemp, Log, TEXT("Atlas: %s: generated GPU buffers (volume %u, %d particles)"), *GetVolumeName(FluidComp), Entry.Id, NumParticles);
	return &Entry;
}

void FFluidExtention::RemoveRenderVolume(const TObjectKey<UFluidBoundingVolumeComponent>& Key)
{
	FVolumeEntry Entry;
	if (!Volumes.RemoveAndCopyValue(Key, Entry)) return;

	// Runs after every render command queued before it, i.e. after the last frame that used these buffers.
	// Dropping the last references hands the RHI resources to the RHI's deferred deletion (GPU may still read them).
	ENQUEUE_RENDER_COMMAND(AtlasReleaseVolume)(
	[Registry = RenderRegistry, Id = Entry.Id](FRHICommandListImmediate& RHICmdList)
	{
		Registry->Volumes.Remove(Id);
	});

	UE_LOG(LogTemp, Log, TEXT("Atlas: released GPU buffers (volume %u)"), Entry.Id);
}

void FFluidExtention::SweepStaleVolumes()
{
	TArray<TObjectKey<UFluidBoundingVolumeComponent>, TInlineAllocator<8>> Stale;
	for (const TPair<TObjectKey<UFluidBoundingVolumeComponent>, FVolumeEntry>& Pair : Volumes)
	{
		const UFluidBoundingVolumeComponent* FluidComp = Pair.Key.ResolveObjectPtr();
		const bool bStale = !IsValid(FluidComp)
			|| !FluidComp->IsRegistered()
			|| TObjectKey<UWorld>(FluidComp->GetWorld()) != Pair.Value.World
			|| FluidComp->GPUResourceGeneration != Pair.Value.Generation
			|| FluidComp->State != EAtlasVolumeState::SIMULATE;
		if (bStale)
		{
			Stale.Add(Pair.Key);
		}
	}
	for (const TObjectKey<UFluidBoundingVolumeComponent>& Key : Stale)
	{
		RemoveRenderVolume(Key);
	}
}

void FFluidExtention::OnWorldCleanup(UWorld* World, bool bSessionEnded, bool bCleanupResources)
{
	check(IsInGameThread());
	const TObjectKey<UWorld> WorldKey(World);
	TArray<TObjectKey<UFluidBoundingVolumeComponent>, TInlineAllocator<8>> InWorld;
	for (const TPair<TObjectKey<UFluidBoundingVolumeComponent>, FVolumeEntry>& Pair : Volumes)
	{
		if (Pair.Value.World == WorldKey)
		{
			InWorld.Add(Pair.Key);
		}
	}
	for (const TObjectKey<UFluidBoundingVolumeComponent>& Key : InWorld)
	{
		RemoveRenderVolume(Key);
	}
}

void FFluidExtention::ReleaseAll_GameThread()
{
	check(IsInGameThread());
	Volumes.Empty();
	ENQUEUE_RENDER_COMMAND(AtlasReleaseAllVolumes)(
	[Registry = RenderRegistry](FRHICommandListImmediate& RHICmdList)
	{
		Registry->Volumes.Empty();
	});
}

// ---------------------------------------------------------------------------------------------------------------
// Render thread: only FFluidRenderRegistry, never UObjects.
// ---------------------------------------------------------------------------------------------------------------

void FFluidExtention::PreRenderView_RenderThread(FRDGBuilder& GraphBuilder, FSceneView& InView)
{
	// Simulate
	FGlobalShaderMap* GlobalShaderMap = GetGlobalShaderMap(GMaxRHIFeatureLevel);
	for (TPair<uint32, TUniquePtr<FParticleBuffers>>& Pair : RenderRegistry->Volumes)
	{
		FParticleBuffers& ParticleBuffers = *Pair.Value;
		if (!ParticleBuffers.IsInitialized()) continue;
		// Only the volumes of the world this view renders (editor world and PIE worlds share this extension).
		if (!ParticleBuffers.IsInScene(InView.Family->Scene)) continue;

		// Registers the buffers with this graph and builds this frame's uniform buffers (also used by rendering).
		ParticleBuffers.Register(GraphBuilder);

		// Particle Simulation: only when a fixed step is due (DeltaTime pushed by BeginRenderViewFamily),
		// or when the density map needs a (re)built spatial lookup (first frame, smoothing radius changed).
		// Otherwise the persistent buffers from the last step are rendered as they are.
		if (ParticleBuffers.NeedsSimulationDispatch())
		{
			ParticleBuffers.DispatchFluidMath(GraphBuilder, GlobalShaderMap);
			ParticleBuffers.OnSimulationDispatched();
		}
	}
}

void FFluidExtention::PrePostProcessPass_RenderThread(FRDGBuilder& GraphBuilder, const FSceneView& InView, const FPostProcessingInputs& Inputs)
{
	// Rendering
	if (CVarRendering.GetValueOnRenderThread() == 0) return;

	FGlobalShaderMap* GlobalShaderMap = GetGlobalShaderMap(InView.Family->GetFeatureLevel());

	// Only volumes of the world this view renders (the editor world and PIE worlds share this extension),
	// composited back to front: each volume is drawn over the scene colour that already contains the
	// volumes behind it.
	TArray<FParticleBuffers*, TInlineAllocator<4>> Visible;
	for (TPair<uint32, TUniquePtr<FParticleBuffers>>& Pair : RenderRegistry->Volumes)
	{
		if (!Pair.Value->IsInitialized() || !Pair.Value->IsInScene(InView.Family->Scene)) continue;
		Visible.Add(Pair.Value.Get());
	}
	const FVector3f ViewOrigin(InView.ViewMatrices.GetViewOrigin());
	Visible.Sort([&ViewOrigin](const FParticleBuffers& A, const FParticleBuffers& B)
	{
		return FVector3f::DistSquared(A.GetGPUSettings().LocalToWorld.GetOrigin(), ViewOrigin)
		     > FVector3f::DistSquared(B.GetGPUSettings().LocalToWorld.GetOrigin(), ViewOrigin);
	});

	FRDGTexture* SceneColor = Inputs.SceneTextures->GetContents()->SceneColorTexture;
	FRDGTexture* SceneDepth = Inputs.SceneTextures->GetContents()->SceneDepthTexture;
	for (FParticleBuffers* ParticleBuffers : Visible)
	{
		ParticleBuffers->DispatchFluidRender(GraphBuilder, GlobalShaderMap, SceneColor, SceneDepth, InView);
	}
}
