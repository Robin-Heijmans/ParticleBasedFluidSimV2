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

#include "SceneRendering.h" // FViewInfo (Renderer/Private include path is set in the Build.cs)
#include "ProfilingDebugging/RealtimeGPUProfiler.h"

// Shows up in "stat gpu" (and CSV profiles) as AtlasRendering: density maps, raymarch and compositing of all volumes
// in all views of the frame. Counterpart of AtlasSimulation (ParticleLibrary.cpp).
DECLARE_GPU_STAT(AtlasRendering);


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
			FString::Printf(TEXT("Atlas: %s (%s): %d particles, %d collider(s), %d force(s)%s"),
				*GetVolumeName(FluidComp), World->IsGameWorld() ? TEXT("game") : TEXT("editor"),
				Entry->NumParticles, Settings.Colliders.Num(), Settings.Forces.Num(), *Unsupported));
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
	const FViewInfo& View = static_cast<const FViewInfo&>(InView);

	// Only volumes of the world this view renders (the editor world and PIE worlds share this extension) whose box
	// is on screen. Each one is raymarched only inside the screen rectangle of its box (B-031).
	struct FVisibleVolume
	{
		FParticleBuffers* Buffers = nullptr;
		FIntRect PixelRect;
		double Distance = 0.0;        // camera -> nearest point of the box (0 inside)
		double CentreDistance = 0.0;  // tie-break (camera inside several boxes)
	};
	TArray<FVisibleVolume, TInlineAllocator<4>> Visible;
	const FVector ViewOrigin = InView.ViewMatrices.GetViewOrigin();
	for (TPair<uint32, TUniquePtr<FParticleBuffers>>& Pair : RenderRegistry->Volumes)
	{
		FParticleBuffers* Buffers = Pair.Value.Get();
		if (!Buffers->IsInitialized() || !Buffers->IsInScene(InView.Family->Scene)) continue;
		FVisibleVolume Entry;
		if (!Buffers->GetScreenRect(View, Entry.PixelRect)) continue;
		Entry.Buffers = Buffers;
		Entry.Distance = Buffers->GetViewDistance(ViewOrigin);
		Entry.CentreDistance = FVector::Dist(FVector(Buffers->GetGPUSettings().LocalToWorld.GetOrigin()), ViewOrigin);
		Visible.Add(Entry);
	}
	if (Visible.IsEmpty()) return;

	// B-032: composite back to front. Each volume is drawn over the scene colour that already contains the volumes
	// behind it, so those are seen through (and refracted by) it. Sorted by the distance to the nearest point of each
	// box rather than its centre, so a small volume next to a big one is ordered right.
	Visible.Sort([](const FVisibleVolume& A, const FVisibleVolume& B)
	{
		if (A.Distance != B.Distance) return A.Distance > B.Distance;
		return A.CentreDistance > B.CentreDistance;
	});

	RDG_EVENT_SCOPE(GraphBuilder, "Atlas Rendering");
	RDG_GPU_STAT_SCOPE(GraphBuilder, AtlasRendering);

	FRDGTexture* SceneColor = Inputs.SceneTextures->GetContents()->SceneColorTexture;
	FRDGTexture* SceneDepth = Inputs.SceneTextures->GetContents()->SceneDepthTexture;

	// B-032: with several volumes, a depth chain (R32F, device Z) carries the front water surface of every volume drawn
	// so far, so a later volume is clipped against an earlier one where that one is in front of it (overlapping boxes,
	// or where back-to-front by box is not right for every pixel). One volume: plain scene depth, no extra passes.
	FRDGTextureRef DepthA = nullptr;
	FRDGTextureRef DepthB = nullptr;
	FRHICopyTextureInfo ViewRectCopy;
	if (Visible.Num() > 1)
	{
		const FRDGTextureDesc DepthDesc = FRDGTextureDesc::Create2D(SceneColor->Desc.Extent, PF_R32_FLOAT, FClearValueBinding::None,
			TexCreate_ShaderResource | TexCreate_UAV);
		DepthA = GraphBuilder.CreateTexture(DepthDesc, TEXT("Atlas FluidDepth A"));
		DepthB = GraphBuilder.CreateTexture(DepthDesc, TEXT("Atlas FluidDepth B"));

		FFluidCopyDepthParams CopyDepth;
		CopyDepth.InputSceneDepth = SceneDepth;
		CopyDepth.FluidDepthOut = GraphBuilder.CreateUAV(FRDGTextureUAVDesc(DepthA));
		CopyDepth.DispatchMin = View.ViewRect.Min;
		CopyDepth.DispatchMax = View.ViewRect.Max;
		RenderDispatch::CopyDepth(GraphBuilder, GlobalShaderMap, CopyDepth);

		ViewRectCopy.SourcePosition = FIntVector(View.ViewRect.Min.X, View.ViewRect.Min.Y, 0);
		ViewRectCopy.DestPosition = ViewRectCopy.SourcePosition;
		ViewRectCopy.Size = FIntVector(View.ViewRect.Width(), View.ViewRect.Height(), 1);
	}

	for (int32 Index = 0; Index < Visible.Num(); Index++)
	{
		const bool bLast = Index == Visible.Num() - 1;
		FRDGTextureRef DepthOut = nullptr;
		if (!bLast)
		{
			// The volume writes only inside its own screen rectangle: start from a copy of the chain so far.
			AddCopyTexturePass(GraphBuilder, DepthA, DepthB, ViewRectCopy);
			DepthOut = DepthB;
		}
		Visible[Index].Buffers->DispatchFluidRender(GraphBuilder, GlobalShaderMap, SceneColor, SceneDepth, DepthA, DepthOut, InView, Visible[Index].PixelRect);
		if (!bLast)
		{
			Swap(DepthA, DepthB);
		}
	}
}
