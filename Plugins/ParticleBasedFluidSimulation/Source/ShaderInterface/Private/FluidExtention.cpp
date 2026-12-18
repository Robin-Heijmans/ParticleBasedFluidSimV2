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

	TAutoConsoleVariable<int32> CVarSleep(
		TEXT("Atlas.Sleep"),
		1,
		TEXT("B-061: let settled fluid volumes sleep (skip their GPU simulation until something changes), for volumes with ")
		TEXT("Sleep When Settled on.\n")
		TEXT(" 0: never sleep (every volume is simulated every frame);")
		TEXT(" 1: sleep (default)."),
		ECVF_Default);

	FString GetVolumeName(const UFluidBoundingVolumeComponent* FluidComp)
	{
		return FluidComp->GetOwner() ? FluidComp->GetOwner()->GetActorNameOrLabel() : FluidComp->GetName();
	}

	// B-061: the fluid counts as calm while its mean particle speed (GPU readback) is below AtlasSleepMeanRadii smoothing
	// radii per second and no particle is faster than AtlasSleepMaxRadii radii/s. A settled pool keeps a few jittering
	// surface particles (B-060: the fastest stays around 3 radii/s forever), so the mean is the main test; the max only
	// stops a volume from sleeping in the middle of a splash. See Docs/Performance.md.
	constexpr float AtlasSleepMeanRadii = 0.3f;
	constexpr float AtlasSleepMaxRadii = 8.0f;
	// Simulated seconds the fluid has to stay calm (with nothing active) before it sleeps.
	constexpr float AtlasSleepDelay = 1.0f;

	// B-061: hash of everything in the settings that can stir the fluid: the volume's transform and box, the fluid settings,
	// open faces and every collider in the box (order independent: the overlap query does not keep the order).
	uint32 AtlasSleepFingerprint(const FFluidGPUSettings& Settings)
	{
		struct FSimKey
		{
			FMatrix44f LocalToWorld;
			FVector3f LocalExtent;
			FVector3f GravityLocal;
			float Values[11];
			uint32 ParticleCapacity;
			uint32 OpenFaces;
		};
		FSimKey Key;
		FMemory::Memzero(Key);
		Key.LocalToWorld = Settings.LocalToWorld;
		Key.LocalExtent = Settings.LocalExtent;
		Key.GravityLocal = Settings.GravityLocal;
		const float Values[11] = { Settings.PressureAmplifier, Settings.TargetDensity, Settings.NearPressureMultiplier, Settings.ViscosityStrength,
			Settings.CollisionDampening, Settings.SmoothingRadius, Settings.PenetrationStrength, Settings.WallFriction, Settings.YieldStrength,
			Settings.SurfaceTension, float(Settings.MaxSubsteps) };
		FMemory::Memcpy(Key.Values, Values, sizeof(Values));
		Key.ParticleCapacity = Settings.ParticleCapacity;
		Key.OpenFaces = Settings.OpenFaces;
		uint32 Hash = FCrc::MemCrc32(&Key, sizeof(Key));
		for (const FFluidColliderGPU& Collider : Settings.Colliders)
		{
			struct FColliderKey { FMatrix44f ShapeToLocal; FVector3f Extent; uint32 Shape; } ColliderKey;
			FMemory::Memzero(ColliderKey);
			ColliderKey.ShapeToLocal = Collider.ShapeToLocal;
			ColliderKey.Extent = Collider.Extent;
			ColliderKey.Shape = static_cast<uint32>(Collider.Shape);
			Hash += FCrc::MemCrc32(&ColliderKey, sizeof(ColliderKey)) * 2654435761u; // sum: the same for any order
		}
		return Hash;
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
		UpdateRenderQuality();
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
	AtlasRenderQuality::ApplyToSettings(Settings, Quality); // B-064: render-only fields
	Settings.NumSubsteps = AdvanceClock(*Entry, World, Settings.MaxSubsteps);
	// B-061: a settled volume skips its steps (its clock keeps running, so no time piles up for the wake-up). The persistent
	// buffers stay as they are, so the density map is not rebuilt and the fluid is drawn exactly as it came to rest.
	if (UpdateSleep(*Entry, *FluidComp, Settings))
	{
		Settings.NumSubsteps = 0;
	}
	Settings.DeltaTime = Settings.NumSubsteps > 0 ? FluidFixedTimeStep : 0.f;
	// B-039: this frame's new particles on the GPU solver's own clock (the CPU reference solver keeps its own). More than
	// the pool can never be spawned in one step; particles that do not fit any more are dropped on the GPU. The free room
	// (for the fade-out before the pool is full) uses the alive count read back from the GPU a few frames ago.
	if (Settings.NumSubsteps > 0 && Settings.Emitters.Num() > 0)
	{
		const int64 Alive = FMath::Max(FluidComp->GetGPUAliveParticleCount(), 0);
		FluidScheduleEmitters(Settings.Emitters, Entry->EmitterStates, Settings.NumSubsteps, static_cast<uint32>(FMath::Clamp(Entry->Capacity, 0, 65536)),
			int64(Entry->Capacity) - Alive, Settings.LocalExtent, Settings.SmoothingRadius * FluidWallInset, Settings.Spawns);
		// B-061: an emitter still fading out (no longer "emitting") keeps the volume awake until its last particle is out.
		if (Settings.Spawns.Particles.Num() > 0)
		{
			Entry->CalmTime = 0.f;
		}
	}
	// Speed substeps: from the fastest particle read back from the GPU a few frames ago and the fastest emitter (whose
	// particles start at their exit speed right away).
	{
		float MaxSpeed = FluidComp->GPUStats ? FluidComp->GPUStats->MaxSpeed.load() : 0.f;
		for (const FFluidEmitterGPU& Emitter : Settings.Emitters)
		{
			MaxSpeed = FMath::Max(MaxSpeed, Emitter.ExitSpeed);
		}
		// Margin: the readback is a few frames old and a falling jet keeps speeding up.
		Settings.SpeedSubsteps = FluidSpeedSubsteps(MaxSpeed * 1.15f, Settings.SmoothingRadius);
	}
	// B-040: rate budgets of the sinks per step, on the same clock.
	for (FFluidSinkGPU& Sink : Settings.Sinks)
	{
		FluidScheduleSink(Sink, Entry->SinkStates.FindOrAdd(Sink.Id), Settings.NumSubsteps);
	}

	if (AtlasDebug::IsEnabled() && GEngine)
	{
		const FString Unsupported = Settings.NumUnsupportedColliders > 0
			? FString::Printf(TEXT(", %d unsupported collider(s) ignored (static mesh?)"), Settings.NumUnsupportedColliders)
			: FString();
		GEngine->AddOnScreenDebugMessage(static_cast<uint64>(0x41544C4100000000ull | Entry->Id), 0.5f,
			Settings.NumUnsupportedColliders > 0 ? FColor::Orange : FColor::Cyan,
			FString::Printf(TEXT("Atlas: %s (%s): %d / %d particles, %d collider(s), %d force(s), %d emitter(s), %d sink(s), open faces 0x%02x, %.1f MB%s%s"),
				*GetVolumeName(FluidComp), World->IsGameWorld() ? TEXT("game") : TEXT("editor"),
				FluidComp->GetGPUAliveParticleCount(), Entry->Capacity, Settings.Colliders.Num(), Settings.Forces.Num(),
				Settings.Emitters.Num(), Settings.Sinks.Num(), Settings.OpenFaces,
				FluidComp->GPUStats ? double(FluidComp->GPUStats->GPUMemoryBytes.load()) / (1024.0 * 1024.0) : 0.0,
				Entry->bSleeping ? TEXT(", SLEEPING") : TEXT(""), *Unsupported));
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

bool FFluidExtention::UpdateSleep(FVolumeEntry& Entry, const UFluidBoundingVolumeComponent& FluidComp, const FFluidGPUSettings& Settings)
{
	// Any change to the box, the fluid settings or a collider since last frame wakes the volume (and restarts the calm time).
	const uint32 Fingerprint = AtlasSleepFingerprint(Settings);
	const bool bChanged = Fingerprint != Entry.SleepFingerprint;
	Entry.SleepFingerprint = Fingerprint;

	// Things that keep stirring the fluid while they exist: the volume never sleeps with them.
	const TCHAR* Active = nullptr;
	if (Settings.Forces.Num() > 0) Active = TEXT("external force");
	else if (Settings.Sinks.Num() > 0) Active = TEXT("sink");
	else if (Settings.WaveMaker.IsActive()) Active = TEXT("wave maker");
	for (const FFluidEmitterGPU& Emitter : Settings.Emitters)
	{
		if (Emitter.bEmitting) Active = TEXT("emitter");
	}

	const bool bAllowed = FluidComp.bSleepWhenSettled && CVarSleep.GetValueOnGameThread() != 0;
	const TCHAR* WakeReason = !bAllowed ? TEXT("sleep switched off") : (Active ? Active : (bChanged ? TEXT("volume, setting or collider changed") : nullptr));
	if (WakeReason)
	{
		if (Entry.bSleeping)
		{
			UE_LOG(LogTemp, Log, TEXT("Atlas: %s: woke up (%s)"), *GetVolumeName(&FluidComp), WakeReason);
		}
		Entry.bSleeping = false;
		Entry.CalmTime = 0.f;
	}
	else if (!Entry.bSleeping)
	{
		// Calm: the mean and fastest speed of a recent step (read back a few frames late) are low. Only simulated time counts.
		const float MaxSpeed = FluidComp.GPUStats ? FluidComp.GPUStats->MaxSpeed.load() : TNumericLimits<float>::Max();
		const float MeanSpeed = FluidComp.GPUStats ? FluidComp.GPUStats->MeanSpeed.load() : -1.f;
		const bool bCalm = FluidComp.GetGPUAliveParticleCount() >= 0 && MeanSpeed >= 0.f
			&& MeanSpeed < AtlasSleepMeanRadii * Settings.SmoothingRadius && MaxSpeed < AtlasSleepMaxRadii * Settings.SmoothingRadius;
		Entry.CalmTime = bCalm ? Entry.CalmTime + float(Settings.NumSubsteps) * FluidFixedTimeStep : 0.f;
		if (Entry.CalmTime >= AtlasSleepDelay)
		{
			Entry.bSleeping = true;
			UE_LOG(LogTemp, Log, TEXT("Atlas: %s: settled, simulation sleeps (mean speed %.2f, fastest particle %.2f units/s)"), *GetVolumeName(&FluidComp), MeanSpeed, MaxSpeed);
		}
	}
	if (FluidComp.GPUStats)
	{
		FluidComp.GPUStats->bSleeping = Entry.bSleeping;
	}
	return Entry.bSleeping;
}

void FFluidExtention::UpdateRenderQuality()
{
	// B-064: Atlas.Quality, or the engine's Effects scalability while it is -1. A change only alters per-frame values (and
	// the density map size, which UpdateDensityMap recreates on its own): no GPU buffers are released or recreated.
	bool bFromScalability = false;
	const int32 Level = AtlasRenderQuality::GetLevel_GameThread(&bFromScalability);
	const int32 DownsampleOverride = AtlasRenderQuality::GetDownsampleOverride_GameThread();
	if (Level == PushedQualityLevel && DownsampleOverride == PushedDownsampleOverride) return;
	PushedQualityLevel = Level;
	PushedDownsampleOverride = DownsampleOverride;
	Quality = FAtlasRenderQuality::ForLevel(Level);
	if (DownsampleOverride > 0) Quality.Downsample = DownsampleOverride;
	UE_LOG(LogTemp, Log, TEXT("Atlas: render quality %s (%d, %s), raymarch at 1/%d resolution"), FAtlasRenderQuality::LevelName(Level), Level,
		bFromScalability ? TEXT("from sg.EffectsQuality") : TEXT("Atlas.Quality"), Quality.Downsample);
	ENQUEUE_RENDER_COMMAND(AtlasSetRenderQuality)(
	[Registry = RenderRegistry, NewQuality = Quality](FRHICommandListImmediate& RHICmdList)
	{
		Registry->Quality = NewQuality;
	});
}

FFluidExtention::FVolumeEntry* FFluidExtention::CreateRenderVolume(UFluidBoundingVolumeComponent* FluidComp, UWorld* World)
{
	// The GPU buffers are filled from the particles the volume generated (none when it starts empty) and sized to the
	// particle pool (B-039: room for the emitters).
	// Only the spawned ones: with the CPU reference solver on, Simulation may already hold particles its own emitters
	// added (appended after the spawned ones); the GPU emitters make their own.
	const int32 NumParticles = FluidComp->Simulation ? FMath::Min(FluidComp->Simulation->GetParticles().Num(), FluidComp->GetSpawnedParticleCount()) : 0;
	const int32 Capacity = FMath::Max(FluidComp->GetParticleCapacity(), NumParticles);
	if (Capacity > UFluidBoundingVolumeComponent::MaxGPUParticles || Capacity <= 0)
	{
		// Normally caught earlier by UFluidBoundingVolumeComponent::RequestGPUBuffers (with a clearer message).
		UE_LOG(LogTemp, Warning, TEXT("Atlas: %s: cannot create GPU buffers for a pool of %d particles (allowed 1 - %d)"),
			*GetVolumeName(FluidComp), Capacity, UFluidBoundingVolumeComponent::MaxGPUParticles);
		return nullptr;
	}

	// Copy everything the render thread needs now, on the game thread (positions in unscaled local space of Bounds).
	FParticleBuffersInitData InitData;
	InitData.Positions.Reserve(NumParticles);
	InitData.Velocities.Reserve(NumParticles);
	if (NumParticles > 0)
	{
		const TArray<FParticle>& SourceParticles = FluidComp->Simulation->GetParticles();
		for (int32 Index = 0; Index < NumParticles; Index++)
		{
			InitData.Positions.Add(FVector3f(SourceParticles[Index].Position));
			InitData.Velocities.Add(FVector3f(SourceParticles[Index].Velocity));
		}
	}
	InitData.Settings = FluidComp->MakeGPUSettings();
	AtlasRenderQuality::ApplyToSettings(InitData.Settings, Quality); // B-064
	InitData.Settings.ParticleCapacity = static_cast<uint32>(Capacity);
	// B-039: fresh stats object per GPU generation, so a late readback of old buffers never reaches the new ones.
	FluidComp->GPUStats = MakeShared<FFluidGPUStats, ESPMode::ThreadSafe>();
	FluidComp->GPUStats->Capacity = Capacity;
	FluidComp->GPUStats->AliveParticles = NumParticles;
	InitData.Stats = FluidComp->GPUStats;
	// Render only into views of this volume's world.
	InitData.OwnerScene = World->Scene;

	FVolumeEntry& Entry = Volumes.Add(TObjectKey<UFluidBoundingVolumeComponent>(FluidComp));
	Entry.Id = NextVolumeId++;
	Entry.Generation = FluidComp->GPUResourceGeneration;
	Entry.World = TObjectKey<UWorld>(World);
	Entry.NumParticles = NumParticles;
	Entry.Capacity = Capacity;

	ENQUEUE_RENDER_COMMAND(AtlasCreateVolume)(
	[Registry = RenderRegistry, Id = Entry.Id, InitData = MoveTemp(InitData)](FRHICommandListImmediate& RHICmdList) mutable
	{
		TUniquePtr<FParticleBuffers> Buffers = MakeUnique<FParticleBuffers>();
		if (Buffers->Initialize_RenderThread(RHICmdList, MoveTemp(InitData)))
		{
			Registry->Volumes.Add(Id, MoveTemp(Buffers));
		}
	});

	UE_LOG(LogTemp, Log, TEXT("Atlas: %s: generated GPU buffers (volume %u, %d particles, pool %d)"), *GetVolumeName(FluidComp), Entry.Id, NumParticles, Capacity);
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
		// B-039: delayed alive-count readback (once per frame, no stall).
		ParticleBuffers.UpdateStats(GraphBuilder);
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
		Visible[Index].Buffers->DispatchFluidRender(GraphBuilder, GlobalShaderMap, SceneColor, SceneDepth, DepthA, DepthOut, InView, Visible[Index].PixelRect,
			RenderRegistry->Quality);
		if (!bLast)
		{
			Swap(DepthA, DepthB);
		}
	}
}
