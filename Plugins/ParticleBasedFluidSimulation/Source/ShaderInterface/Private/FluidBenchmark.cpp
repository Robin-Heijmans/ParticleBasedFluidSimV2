// B-060: Atlas.Bench, the fixed benchmark scenes behind bench.bat.
//
// A benchmark run sets up one scene in the running game world (spawns fluid volumes, or uses the volumes of the loaded map),
// frames the volumes with a camera, lets the fluid run for a number of warm-up frames and then records a CSV profile
// (FCsvProfiler with the GPU stats of every Atlas pass, see the DECLARE_GPU_STATs in ParticleLibrary.cpp) for a fixed number
// of frames. Next to the CSV it writes <tag>_volumes.csv (particles, pool, GPU memory and sleep state per volume) and
// <tag>_meta.txt (GPU, RHI, resolution, frames). bench.bat / AtlasBench.ps1 run every scene a few times in separate
// processes and turn the files into a report.
//
// Two ways to start it:
//  - Command line (what bench.bat does): -AtlasBench=<scene> [-AtlasBenchOut=<dir>] [-AtlasBenchTag=<file name>]
//    [-AtlasBenchWarmup=<frames>] [-AtlasBenchFrames=<frames>] [-AtlasBenchNoSleep] [-AtlasBenchQuality=<0..3, -1>]. The
//    process exits when the run is done. The fluid render quality (Atlas.Quality) is fixed at 3 (Epic) unless
//    -AtlasBenchQuality says otherwise (-1 = leave it to the saved scalability settings), so the numbers do not depend on them.
//    Use it with -game and a fixed time step (-benchmark -fps=60), so every frame advances the fluid by exactly one step.
//  - Console, in a game / PIE world: Atlas.Bench <scene> [frames]. Writes to Saved/AtlasBench/Console_<time>/ and keeps
//    running. Atlas.Bench without a scene lists the scenes.
//
// Scenes that spawn their own volumes remove the volumes already in the map first; use an empty map (bench.bat uses
// /Engine/Maps/Templates/Template_Default). "showcase" measures the volumes of the loaded map as they are.

#include "CoreMinimal.h"
#include "Containers/Ticker.h"
#include "HAL/IConsoleManager.h"
#include "HAL/FileManager.h"
#include "HAL/PlatformTime.h"
#include "Misc/CommandLine.h"
#include "Misc/DateTime.h"
#include "Misc/DelayedAutoRegister.h"
#include "Misc/FileHelper.h"
#include "Misc/Parse.h"
#include "Misc/Paths.h"
#include "ProfilingDebugging/CsvProfiler.h"
#include "Engine/Engine.h"
#include "Engine/GameViewportClient.h"
#include "Engine/World.h"
#include "GameFramework/Actor.h"
#include "GameFramework/PlayerController.h"
#include "Camera/CameraActor.h"
#include "Camera/CameraComponent.h"
#include "Components/BoxComponent.h"
#include "UnrealClient.h"
#include "UObject/UObjectIterator.h"
#include "RHI.h"
#include "DynamicRHI.h"
#if WITH_EDITOR
#include "ShaderCompiler.h"
#endif

#include "FluidBoundingVolume.h"
#include "FluidEmitterComponent.h"
#include "FluidSinkComponent.h"
#include "FluidGPUSettings.h"

namespace AtlasBench
{
	enum class ESceneSetup : uint8
	{
		Pool64,    // one 64^3 = 262144 particle pool (the largest GPU pool), left to settle
		DamBreak,  // a block of water released in one end of a long box (the dynamic phase)
		River,     // empty channel fed by a face emitter, drained by a sink at the far end
		Small10,   // ten small pools side by side
		Existing,  // the volumes of the loaded map (RenderTestGym showcase)
	};

	enum class ESleepMode : uint8
	{
		Off,     // spawned volumes never sleep (measures the solver every frame)
		Default, // spawned volumes keep the component default (Sleep When Settled on)
	};

	struct FScene
	{
		const TCHAR* Name;
		const TCHAR* Description;
		ESceneSetup Setup;
		ESleepMode Sleep;
		int32 WarmupFrames;   // frames (fixed 1/60 s steps with -benchmark -fps=60) before the capture starts
		int32 CaptureFrames;  // frames in the CSV profile
	};

	// Keep in sync with the scene list in Scripts/AtlasBench.ps1 (map per scene) and Docs/Performance.md.
	static const FScene GScenes[] =
	{
		{ TEXT("pool64"),       TEXT("64^3 = 262144 particle water pool, settled (sleep off: solver cost every frame)"), ESceneSetup::Pool64,   ESleepMode::Off,     600, 300 },
		{ TEXT("dambreak"),     TEXT("132480 particle water block released in a 240 x 80 x 120 box (frames 30-330 of the collapse)"), ESceneSetup::DamBreak, ESleepMode::Off, 30, 300 },
		{ TEXT("river"),        TEXT("320 x 60 x 40 channel: face emitter at -X, sink at +X, filled for 10 s first"), ESceneSetup::River,  ESleepMode::Default, 600, 300 },
		{ TEXT("small10"),      TEXT("10 small water pools (3072 particles each), settled, Sleep When Settled on (default)"), ESceneSetup::Small10, ESleepMode::Default, 600, 300 },
		{ TEXT("small10awake"), TEXT("same 10 small pools with Sleep When Settled off"), ESceneSetup::Small10, ESleepMode::Off, 600, 300 },
		{ TEXT("showcase"),     TEXT("the volumes of the loaded map as they are (bench.bat loads RenderTestGym)"), ESceneSetup::Existing, ESleepMode::Default, 300, 300 },
	};

	static const FScene* FindScene(const FString& Name)
	{
		for (const FScene& Scene : GScenes)
		{
			if (Name.Equals(Scene.Name, ESearchCase::IgnoreCase)) return &Scene;
		}
		return nullptr;
	}

	static FString SceneList()
	{
		FString List;
		for (const FScene& Scene : GScenes)
		{
			List += FString::Printf(TEXT("\n  %-13s %s"), Scene.Name, Scene.Description);
		}
		return List;
	}

	// One benchmark run, driven by the core ticker (game thread, once per engine frame).
	class FRun
	{
	public:
		FRun(const FScene& InScene, TWeakObjectPtr<UWorld> InWorld, const FString& InOutDir, const FString& InTag, int32 InWarmup, int32 InFrames, bool bInForceNoSleep, bool bInExitWhenDone)
			: Scene(InScene), RequestedWorld(InWorld), OutDir(InOutDir), Tag(InTag), WarmupFrames(InWarmup), CaptureFrames(InFrames),
			  bForceNoSleep(bInForceNoSleep), bExitWhenDone(bInExitWhenDone)
		{
			TickerHandle = FTSTicker::GetCoreTicker().AddTicker(FTickerDelegate::CreateRaw(this, &FRun::Tick));
			UE_LOG(LogTemp, Display, TEXT("Atlas: Bench: scene %s (%s), warm-up %d frames, capture %d frames, output %s"),
				Scene.Name, Scene.Description, WarmupFrames, CaptureFrames, *OutDir);
		}

		~FRun()
		{
			// A finished run has already left the ticker (Tick returned false): the weak handle is then stale and this is a no-op.
			FTSTicker::RemoveTicker(TickerHandle);
		}

		bool IsDone() const { return Stage == EStage::Done; }

	private:
		enum class EStage : uint8 { WaitForWorld, Warmup, Capture, WaitForCsv, Done };

		bool Tick(float DeltaSeconds)
		{
			UWorld* World = FindWorld();
			if (!World && Stage != EStage::WaitForWorld && Stage != EStage::Done)
			{
				Fail(TEXT("the game world went away"));
				return false;
			}

			switch (Stage)
			{
			case EStage::WaitForWorld:
				// A game world that has begun play, and no shader compiles left (the first launch after a shader change
				// compiles the Atlas shaders; frames during that are not representative).
				if (!World || !World->HasBegunPlay() || IsCompilingShaders())
				{
					return true;
				}
				if (++ReadyFrames < 10) return true; // let streaming and the first frames settle
				SetupScene(*World);
				FrameInStage = 0;
				Stage = EStage::Warmup;
				return true;

			case EStage::Warmup:
				if (++FrameInStage % 60 == 0) LogProgress(*World);
				if (FrameInStage < WarmupFrames) return true;
				FrameCamera(*World); // again: some game modes re-target the camera on possession
				BeginCapture();
				FrameInStage = 0;
				CaptureStartTime = FPlatformTime::Seconds();
				Stage = EStage::Capture;
				return true;

			case EStage::Capture:
				if (++FrameInStage % 60 == 0) LogProgress(*World);
				if (FrameInStage < CaptureFrames) return true;
				CaptureSeconds = FPlatformTime::Seconds() - CaptureStartTime;
				EndCapture();
				WriteVolumes(*World);
				WriteMeta(*World);
				Stage = EStage::WaitForCsv;
				return true;

			case EStage::WaitForCsv:
#if CSV_PROFILER
				if (CsvFile.IsValid() && !CsvFile.IsReady()) return true;
				if (CsvFile.IsValid())
				{
					UE_LOG(LogTemp, Display, TEXT("Atlas: Bench: wrote %s"), *CsvFile.Get());
				}
#endif
				Finish();
				return false;

			case EStage::Done:
			default:
				return false;
			}
		}

		UWorld* FindWorld() const
		{
			if (UWorld* World = RequestedWorld.Get()) return World;
			if (!GEngine) return nullptr;
			for (const FWorldContext& Context : GEngine->GetWorldContexts())
			{
				if ((Context.WorldType == EWorldType::Game || Context.WorldType == EWorldType::PIE) && Context.World())
				{
					return Context.World();
				}
			}
			return nullptr;
		}

		static bool IsCompilingShaders()
		{
#if WITH_EDITOR
			return GShaderCompilingManager && GShaderCompilingManager->IsCompiling();
#else
			return false;
#endif
		}

		static TArray<UFluidBoundingVolumeComponent*> GetVolumes(const UWorld& World)
		{
			TArray<UFluidBoundingVolumeComponent*> Volumes;
			for (TObjectIterator<UFluidBoundingVolumeComponent> It(RF_ClassDefaultObject | RF_ArchetypeObject, true, EInternalObjectFlags::Garbage); It; ++It)
			{
				if (IsValid(*It) && It->IsRegistered() && It->GetWorld() == &World) Volumes.Add(*It);
			}
			Volumes.Sort([](const UFluidBoundingVolumeComponent& A, const UFluidBoundingVolumeComponent& B) { return A.GetPathName() < B.GetPathName(); });
			return Volumes;
		}

		// A volume on its own actor. Counts: spawn grid; Place: where the block sits in the box per axis (-1 = against the low
		// wall, 0 = centred, 1 = against the high wall). The spawn block is at rest density (Manual sizing, one rest spacing).
		UFluidBoundingVolumeComponent* SpawnVolume(UWorld& World, const FVector& Location, const FVector& BoxExtents, const FIntVector& Counts, const FVector& Place)
		{
			FActorSpawnParameters Params;
			Params.SpawnCollisionHandlingOverride = ESpawnActorCollisionHandlingMethod::AlwaysSpawn;
			AActor* Actor = World.SpawnActor<AActor>(AActor::StaticClass(), FTransform(Location), Params);
			if (!Actor) return nullptr;
			UFluidBoundingVolumeComponent* Volume = NewObject<UFluidBoundingVolumeComponent>(Actor, TEXT("AtlasBenchVolume"));
			Volume->BoxExtents = BoxExtents;
			Volume->SpawnBoxSizing = EFluidSpawnBoxSizing::Manual;
			Volume->NumParticlesX = Counts.X;
			Volume->NumParticlesY = Counts.Y;
			Volume->NumParticlesZ = Counts.Z;
			const FVector Spawn = (FVector(Counts) * (0.5 * Volume->GetRestSpacing())).ComponentMin(BoxExtents);
			Volume->SpawnBoxExtents = Spawn;
			Volume->SpawnBoxOffset = Place * (BoxExtents - Spawn);
			if (Scene.Sleep == ESleepMode::Off) Volume->bSleepWhenSettled = false;
			Volume->SetWorldLocation(Location);
			Actor->SetRootComponent(Volume);
			return Volume; // registered by the caller, after any further changes
		}

		void SetupScene(UWorld& World)
		{
			// -ResX / -ResY are not always applied to an off-screen game viewport: set the resolution explicitly.
			int32 ResX = 0, ResY = 0;
			if (GEngine && FParse::Value(FCommandLine::Get(), TEXT("ResX="), ResX) && FParse::Value(FCommandLine::Get(), TEXT("ResY="), ResY) && ResX > 0 && ResY > 0)
			{
				GEngine->Exec(&World, *FString::Printf(TEXT("r.SetRes %dx%dw"), ResX, ResY));
			}
			// Fixed fluid render quality (B-064 Atlas.Quality), unless asked otherwise: by default it follows the user's saved
			// effects scalability, which would make the render numbers depend on the machine's settings.
			Quality = -1;
			if (bExitWhenDone)
			{
				Quality = 3;
				FParse::Value(FCommandLine::Get(), TEXT("AtlasBenchQuality="), Quality);
				if (Quality >= 0)
				{
					if (IConsoleVariable* QualityVar = IConsoleManager::Get().FindConsoleVariable(TEXT("Atlas.Quality")))
					{
						QualityVar->Set(Quality, ECVF_SetByCode);
					}
				}
			}

			const FVector Origin(0.0, 0.0, 300.0);
			if (Scene.Setup != ESceneSetup::Existing)
			{
				for (UFluidBoundingVolumeComponent* Existing : GetVolumes(World))
				{
					UE_LOG(LogTemp, Display, TEXT("Atlas: Bench: removing volume %s of the loaded map"), *Existing->GetPathName());
					if (AActor* Owner = Existing->GetOwner()) Owner->Destroy();
					else Existing->DestroyComponent();
				}
			}

			switch (Scene.Setup)
			{
			case ESceneSetup::Pool64:
				if (UFluidBoundingVolumeComponent* Volume = SpawnVolume(World, Origin, FVector(87.0), FIntVector(64), FVector(0.0, 0.0, -1.0)))
				{
					Volume->RegisterComponent();
				}
				break;

			case ESceneSetup::DamBreak:
				if (UFluidBoundingVolumeComponent* Volume = SpawnVolume(World, Origin, FVector(120.0, 40.0, 60.0), FIntVector(48, 46, 60), FVector(-1.0, 0.0, -1.0)))
				{
					Volume->RegisterComponent();
				}
				break;

			case ESceneSetup::River:
				if (UFluidBoundingVolumeComponent* Volume = SpawnVolume(World, Origin, FVector(160.0, 30.0, 20.0), FIntVector(1), FVector::ZeroVector))
				{
					Volume->bStartEmpty = true;
					Volume->MaxParticles = 120000;
					Volume->RegisterComponent();
					AActor* Actor = Volume->GetOwner();
					UFluidEmitterComponent* Emitter = NewObject<UFluidEmitterComponent>(Actor, TEXT("AtlasBenchInflow"));
					Emitter->Placement = EFluidEmitterPlacement::VolumeFace;
					Emitter->Face = EFluidVolumeFace::NegX;
					Emitter->FaceSize = FVector2D(1.0, 0.6);
					Emitter->FaceOffset = FVector2D(0.0, -1.0);
					Emitter->Speed = 40.f;
					Emitter->SetupAttachment(Volume);
					Emitter->RegisterComponent();
					UFluidSinkComponent* Sink = NewObject<UFluidSinkComponent>(Actor, TEXT("AtlasBenchOutflow"));
					Sink->Shape = EFluidSinkShape::Box;
					Sink->BoxExtent = FVector(10.0, 30.0, 20.0);
					Sink->SetupAttachment(Volume);
					Sink->SetRelativeLocation(FVector(150.0, 0.0, 0.0));
					Sink->RegisterComponent();
				}
				break;

			case ESceneSetup::Small10:
				for (int32 Index = 0; Index < 10; Index++)
				{
					const FVector Location = Origin + FVector((Index % 5 - 2) * 70.0, (Index / 5 - 0.5) * 70.0, 0.0);
					if (UFluidBoundingVolumeComponent* Volume = SpawnVolume(World, Location, FVector(24.0), FIntVector(16, 16, 12), FVector(0.0, 0.0, -1.0)))
					{
						Volume->RegisterComponent();
					}
				}
				break;

			case ESceneSetup::Existing:
			default:
				break;
			}

			if (bForceNoSleep)
			{
				for (UFluidBoundingVolumeComponent* Volume : GetVolumes(World))
				{
					Volume->bSleepWhenSettled = false;
				}
			}
			FrameCamera(World);
		}

		// A camera that sees every volume, from the same direction in every scene, so the raymarch covers a comparable
		// part of the screen.
		void FrameCamera(UWorld& World)
		{
			FBox Box(ForceInit);
			for (const UFluidBoundingVolumeComponent* Volume : GetVolumes(World))
			{
				if (Volume->Bounds) Box += Volume->Bounds->CalcBounds(Volume->Bounds->GetComponentTransform()).GetBox();
			}
			if (!Box.IsValid) return;

			const FVector Centre = Box.GetCenter();
			const double Radius = FMath::Max(Box.GetExtent().Size(), 50.0);
			const FVector Direction = FVector(-1.0, -0.7, 0.55).GetSafeNormal();
			const FVector Location = Centre + Direction * (Radius * 1.25);
			if (!Camera.IsValid())
			{
				FActorSpawnParameters Params;
				Params.SpawnCollisionHandlingOverride = ESpawnActorCollisionHandlingMethod::AlwaysSpawn;
				Camera = World.SpawnActor<ACameraActor>(ACameraActor::StaticClass(), FTransform(Location), Params);
			}
			if (ACameraActor* CameraActor = Camera.Get())
			{
				CameraActor->SetActorLocationAndRotation(Location, (Centre - Location).Rotation());
				CameraActor->GetCameraComponent()->SetFieldOfView(90.f);
				CameraActor->GetCameraComponent()->bConstrainAspectRatio = false;
				if (APlayerController* Controller = World.GetFirstPlayerController())
				{
					Controller->SetViewTarget(CameraActor);
				}
			}
		}

		void BeginCapture()
		{
			// Per-pass GPU times in the CSV (GPU/Atlas* columns).
			if (IConsoleVariable* GpuCsvStats = IConsoleManager::Get().FindConsoleVariable(TEXT("r.GPUCsvStatsEnabled")))
			{
				GpuCsvStats->Set(1, ECVF_SetByCode);
			}
#if CSV_PROFILER
			if (FCsvProfiler* Csv = FCsvProfiler::Get())
			{
				Csv->BeginCapture(-1, OutDir, Tag + TEXT(".csv"));
			}
#else
			UE_LOG(LogTemp, Warning, TEXT("Atlas: Bench: this build has no CSV profiler, no GPU timings are written."));
#endif
		}

		void EndCapture()
		{
#if CSV_PROFILER
			if (FCsvProfiler* Csv = FCsvProfiler::Get())
			{
				CsvFile = Csv->EndCapture();
			}
#endif
		}

		void WriteVolumes(const UWorld& World) const
		{
			FString Text = TEXT("scene,volume,alive_particles,pool,gpu_memory_mb,sleeping,max_speed,mean_speed,smoothing_radius\n");
			for (const UFluidBoundingVolumeComponent* Volume : GetVolumes(World))
			{
				const FString Name = Volume->GetOwner() ? Volume->GetOwner()->GetActorNameOrLabel() : Volume->GetName();
				const TSharedPtr<FFluidGPUStats, ESPMode::ThreadSafe>& Stats = Volume->GPUStats;
				Text += FString::Printf(TEXT("%s,%s,%d,%d,%.3f,%d,%.3f,%.3f,%.3f\n"), Scene.Name, *Name.Replace(TEXT(","), TEXT(" ")),
					Volume->GetGPUAliveParticleCount(), Volume->GetParticleCapacity(),
					Stats ? double(Stats->GPUMemoryBytes.load()) / (1024.0 * 1024.0) : 0.0,
					Volume->IsFluidSleeping() ? 1 : 0,
					Stats ? Stats->MaxSpeed.load() : 0.f, Stats ? Stats->MeanSpeed.load() : -1.f, Volume->Settings.SmoothingRadius);
			}
			FFileHelper::SaveStringToFile(Text, *FPaths::Combine(OutDir, Tag + TEXT("_volumes.csv")));
		}

		void WriteMeta(const UWorld& World) const
		{
			FIntPoint Resolution(0, 0);
			if (GEngine && GEngine->GameViewport && GEngine->GameViewport->Viewport)
			{
				Resolution = GEngine->GameViewport->Viewport->GetSizeXY();
			}
			FString Text;
			Text += FString::Printf(TEXT("scene=%s\n"), Scene.Name);
			Text += FString::Printf(TEXT("description=%s\n"), Scene.Description);
			Text += FString::Printf(TEXT("map=%s\n"), *World.GetMapName());
			Text += FString::Printf(TEXT("gpu=%s\n"), *GRHIAdapterName);
			Text += FString::Printf(TEXT("rhi=%s\n"), GDynamicRHI ? GDynamicRHI->GetName() : TEXT("?"));
			Text += FString::Printf(TEXT("resolution=%dx%d\n"), Resolution.X, Resolution.Y);
			Text += FString::Printf(TEXT("warmup_frames=%d\n"), WarmupFrames);
			Text += FString::Printf(TEXT("capture_frames=%d\n"), CaptureFrames);
			Text += FString::Printf(TEXT("capture_seconds=%.3f\n"), CaptureSeconds);
			Text += FString::Printf(TEXT("force_no_sleep=%d\n"), bForceNoSleep ? 1 : 0);
			Text += FString::Printf(TEXT("atlas_quality=%d\n"), Quality);
			Text += FString::Printf(TEXT("time=%s\n"), *FDateTime::Now().ToString());
			FFileHelper::SaveStringToFile(Text, *FPaths::Combine(OutDir, Tag + TEXT("_meta.txt")));
		}

		// Once a second (60 frames) in the log: particles, fastest particle, mean speed and sleep state, to see how the scene evolves.
		void LogProgress(const UWorld& World) const
		{
			int32 Alive = 0, Sleeping = 0, Count = 0;
			float FastestRadii = 0.f, MeanRadii = 0.f;
			for (const UFluidBoundingVolumeComponent* Volume : GetVolumes(World))
			{
				Count++;
				Alive += FMath::Max(Volume->GetGPUAliveParticleCount(), 0);
				Sleeping += Volume->IsFluidSleeping() ? 1 : 0;
				if (Volume->GPUStats) FastestRadii = FMath::Max(FastestRadii, Volume->GPUStats->MaxSpeed.load() / FMath::Max(Volume->Settings.SmoothingRadius, 1e-3f));
				if (Volume->GPUStats) MeanRadii = FMath::Max(MeanRadii, Volume->GPUStats->MeanSpeed.load() / FMath::Max(Volume->Settings.SmoothingRadius, 1e-3f));
			}
			UE_LOG(LogTemp, Log, TEXT("Atlas: Bench: %s %s frame %d: %d volume(s), %d particles, fastest particle %.2f, highest mean speed %.3f smoothing radii/s, %d sleeping"),
				Scene.Name, Stage == EStage::Warmup ? TEXT("warm-up") : TEXT("capture"), FrameInStage, Count, Alive, FastestRadii, MeanRadii, Sleeping);
		}

		void Fail(const TCHAR* Reason)
		{
			UE_LOG(LogTemp, Error, TEXT("Atlas: Bench: %s failed: %s"), Scene.Name, Reason);
			Finish();
		}

		void Finish()
		{
			Stage = EStage::Done;
			UE_LOG(LogTemp, Display, TEXT("Atlas: Bench: %s done"), Scene.Name);
			if (bExitWhenDone)
			{
				FPlatformMisc::RequestExit(false, TEXT("Atlas.Bench"));
			}
		}

		const FScene& Scene;
		TWeakObjectPtr<UWorld> RequestedWorld;
		FString OutDir;
		FString Tag;
		int32 WarmupFrames = 0;
		int32 CaptureFrames = 0;
		bool bForceNoSleep = false;
		int32 Quality = -1; // Atlas.Quality set by the bench (command line runs: 3 by default), -1 = not set
		bool bExitWhenDone = false;

		EStage Stage = EStage::WaitForWorld;
		int32 ReadyFrames = 0;
		int32 FrameInStage = 0;
		double CaptureStartTime = 0.0;
		double CaptureSeconds = 0.0;
		TWeakObjectPtr<ACameraActor> Camera;
		FTSTicker::FDelegateHandle TickerHandle;
#if CSV_PROFILER
		TSharedFuture<FString> CsvFile;
#endif
	};

	// The run in progress (one at a time). Deleted when the next one starts or at shutdown.
	static TUniquePtr<FRun> GCurrentRun;

	static void StartRun(const FScene& Scene, TWeakObjectPtr<UWorld> World, const FString& OutDir, const FString& Tag, int32 Warmup, int32 Frames, bool bForceNoSleep, bool bExitWhenDone)
	{
		if (GCurrentRun && !GCurrentRun->IsDone())
		{
			UE_LOG(LogTemp, Warning, TEXT("Atlas: Bench: a run is still in progress, wait for it to finish."));
			return;
		}
		IFileManager::Get().MakeDirectory(*OutDir, true);
		GCurrentRun = MakeUnique<FRun>(Scene, World, OutDir, Tag, FMath::Max(Warmup, 1), FMath::Max(Frames, 1), bForceNoSleep, bExitWhenDone);
	}

	// Command line: -AtlasBench=<scene> (see the top of this file).
	static void StartFromCommandLine()
	{
		const TCHAR* CommandLine = FCommandLine::Get();
		FString SceneName;
		if (!FParse::Value(CommandLine, TEXT("AtlasBench="), SceneName)) return;
		const FScene* Scene = FindScene(SceneName);
		if (!Scene)
		{
			UE_LOG(LogTemp, Error, TEXT("Atlas: Bench: unknown scene '%s'. Scenes:%s"), *SceneName, *SceneList());
			FPlatformMisc::RequestExit(false, TEXT("Atlas.Bench"));
			return;
		}
		FString OutDir = FPaths::Combine(FPaths::ProjectSavedDir(), TEXT("AtlasBench"), FDateTime::Now().ToString(TEXT("%Y%m%d-%H%M%S")));
		FParse::Value(CommandLine, TEXT("AtlasBenchOut="), OutDir);
		FString Tag = Scene->Name;
		FParse::Value(CommandLine, TEXT("AtlasBenchTag="), Tag);
		int32 Warmup = Scene->WarmupFrames;
		int32 Frames = Scene->CaptureFrames;
		FParse::Value(CommandLine, TEXT("AtlasBenchWarmup="), Warmup);
		FParse::Value(CommandLine, TEXT("AtlasBenchFrames="), Frames);
		const bool bForceNoSleep = FParse::Param(CommandLine, TEXT("AtlasBenchNoSleep"));
		StartRun(*Scene, nullptr, FPaths::ConvertRelativePathToFull(OutDir), Tag, Warmup, Frames, bForceNoSleep, /*bExitWhenDone*/ true);
	}

	static FDelayedAutoRegisterHelper GRegisterCommandLineRun(EDelayedRegisterRunPhase::EndOfEngineInit, &StartFromCommandLine);

	static void RunFromConsole(const TArray<FString>& Args, UWorld* World)
	{
		const FScene* Scene = Args.Num() > 0 ? FindScene(Args[0]) : nullptr;
		if (!Scene)
		{
			UE_LOG(LogTemp, Display, TEXT("Atlas: Bench: usage: Atlas.Bench <scene> [frames]. Scenes:%s"), *SceneList());
			return;
		}
		if (!World || !World->IsGameWorld())
		{
			UE_LOG(LogTemp, Warning, TEXT("Atlas: Bench: run it in a game or Play In Editor world."));
			return;
		}
		const int32 Frames = Args.Num() > 1 ? FCString::Atoi(*Args[1]) : Scene->CaptureFrames;
		const FString OutDir = FPaths::ConvertRelativePathToFull(FPaths::Combine(FPaths::ProjectSavedDir(), TEXT("AtlasBench"),
			FString::Printf(TEXT("Console_%s"), *FDateTime::Now().ToString(TEXT("%Y%m%d-%H%M%S")))));
		StartRun(*Scene, World, OutDir, Scene->Name, Scene->WarmupFrames, Frames, /*bForceNoSleep*/ false, /*bExitWhenDone*/ false);
	}

	static FAutoConsoleCommandWithWorldAndArgs GBenchCommand(
		TEXT("Atlas.Bench"),
		TEXT("B-060: run one Atlas benchmark scene in this game world and write a CSV profile with the GPU time of every Atlas pass, ")
		TEXT("plus particles and GPU memory per volume, to Saved/AtlasBench/. Usage: Atlas.Bench <scene> [frames]. Scenes that spawn ")
		TEXT("their own volumes remove the map's volumes first. Without arguments: lists the scenes. bench.bat runs all scenes headless."),
		FConsoleCommandWithWorldAndArgsDelegate::CreateStatic(&RunFromConsole));
}
