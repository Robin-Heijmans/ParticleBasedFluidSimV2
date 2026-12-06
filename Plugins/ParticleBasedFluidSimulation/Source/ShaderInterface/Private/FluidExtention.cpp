#include "FluidExtention.h"

#include "CoreMinimal.h"
#include "Engine/TextureRenderTarget2D.h"
#include "EngineUtils.h"
#include "SceneView.h"
#include "PostProcess/PostProcessInputs.h"
#include "Misc/Optional.h"
#include "GameFramework/Actor.h"
#include "RHICommandList.h"

#include "Kismet/GameplayStatics.h"
#include "Kismet/KismetRenderingLibrary.h"
#include "UnifiedBuffer.h"	
#include "GameFramework/Actor.h"
#include "UObject/UObjectGlobals.h"
#include "Components/BoxComponent.h"

#include "FluidBoundingVolume.h"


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
}

FFluidExtention::FFluidExtention(const FAutoRegister& AutoRegister) : FSceneViewExtensionBase(AutoRegister) 
{
	UE_LOG(LogTemp, Warning, TEXT("Atlas: Custom SceneViewExtension registered"));
}

void FFluidExtention::BeginRenderViewFamily(FSceneViewFamily& InViewFamily)
{
    bIsReleasing = false;

    // Check for new volumes, that need particles
    UWorld* World = InViewFamily.Scene->GetWorld(); 
    if(World == nullptr) return;

    // Advance simulation (game thread). Decide once per engine frame and world whether a fixed step
    // is due, even if several view families render the same world this frame.
    float StepDeltaTime = 0.f;
    FSimClock& Clock = SimClocks.FindOrAdd(TObjectKey<UWorld>(World));
    if (Clock.LastFrame != GFrameCounter)
    {
        Clock.LastFrame = GFrameCounter;
        if( CVarSimulation.GetValueOnGameThread() == 1 &&
            (World->WorldType == EWorldType::Game || World->WorldType == EWorldType::PIE) &&
            !World->IsPaused())
        {
            Clock.TotalTime += World->GetDeltaSeconds();
        }
        // Keep the remainder instead of resetting to 0: otherwise at ~60 fps every other frame is skipped and
        // the simulation speed depends on the frame rate (e.g. on how much screen a large volume covers).
        // Carry at most one step (one GPU step per frame).
        if (Clock.TotalTime >= FixedTimeStep)
        {
            StepDeltaTime = FixedTimeStep;
            Clock.TotalTime = FMath::Min(Clock.TotalTime - FixedTimeStep, FixedTimeStep);
        }
    }

    for (TActorIterator<AActor> ActorItr(World); ActorItr; ++ActorItr)
    {
        AActor* Actor = *ActorItr;
        if (!Actor) continue;

        TArray<UFluidBoundingVolumeComponent*> FluidComponents;
        Actor->GetComponents<UFluidBoundingVolumeComponent>(FluidComponents);
        

        // Setup or Remove particle buffers
        for (UFluidBoundingVolumeComponent* FluidComp : FluidComponents)
        {
            if(!FluidComp) continue;
            switch (FluidComp->State)
            {
            case EAtlasVolumeState::RELEASE:
                ReleaseBufferComponents(FluidComp);
                bIsReleasing = true;
                break;

            case EAtlasVolumeState::GENERATE:
                GenerateBufferComponents(FluidComp);
                break;
                
            default:
                break;
            }

            // Push this frame's settings (B-009 contract) to the volume's GPU buffers.
            // Render-thread code reads only this copy, never the component.
            if (FluidComp->State == EAtlasVolumeState::SIMULATE)
            {
                PushGPUSettings(FluidComp, StepDeltaTime);
            }
        }
    }
}

void FFluidExtention::PushGPUSettings(UFluidBoundingVolumeComponent* FluidComp, float StepDeltaTime)
{
    TArray<USceneComponent*> Children;
    FluidComp->GetChildrenComponents(false, Children);
    for (USceneComponent* Child : Children)
    {
        UParticleBuffers* ParticleBuffers = Cast<UParticleBuffers>(Child);
        if (!ParticleBuffers || !ParticleBuffers->IsRegistered()) continue;

        FFluidGPUSettings Settings = FluidComp->MakeGPUSettings();
        Settings.DeltaTime = StepDeltaTime;
        ParticleBuffers->SetGPUSettings_GameThread(MoveTemp(Settings));
    }
}

void FFluidExtention::PreRenderView_RenderThread(FRDGBuilder& GraphBuilder, FSceneView& InView) 
{  
    if(bIsReleasing) return;

    // Simulate
    FGlobalShaderMap* GlobalShaderMap = GetGlobalShaderMap(GMaxRHIFeatureLevel);
    for (TObjectIterator<UParticleBuffers> ParticleBuffers; ParticleBuffers; ++ParticleBuffers)
    {
        if(!ParticleBuffers->bInitialized) continue;
        // Only the volumes of the world this view renders (editor world and PIE worlds share this extension).
        if (ParticleBuffers->OwnerScene && ParticleBuffers->OwnerScene != InView.Family->Scene) continue;

        // Note: Rendering assumes this is called here (registers buffers and builds this frame's uniform buffers)
        // NEED call this for ANY dispatch...
        ParticleBuffers->Register(GraphBuilder);

        // Particle Simulation: only when a fixed step is due (DeltaTime pushed by BeginRenderViewFamily),
        // or when the density map needs a (re)built spatial lookup (first frame, smoothing radius changed).
        // Otherwise the persistent buffers from the last step are rendered as they are.
        if (ParticleBuffers->NeedsSimulationDispatch())
        {
            ParticleBuffers->DispatchFluidMath(GraphBuilder, GlobalShaderMap);
            ParticleBuffers->OnSimulationDispatched();
        }
    }
}

void FFluidExtention::PrePostProcessPass_RenderThread(FRDGBuilder& GraphBuilder, const FSceneView& InView, const FPostProcessingInputs& Inputs) 
{
    if(bIsReleasing) return;
    
    // Rendering
    if (CVarRendering.GetValueOnRenderThread() == 0) return;
    
    FGlobalShaderMap* GlobalShaderMap = GetGlobalShaderMap(InView.Family->GetFeatureLevel());

    // Only volumes of the world this view renders (the editor world and PIE worlds share this extension),
    // composited back to front: each volume is drawn over the scene colour that already contains the
    // volumes behind it.
    TArray<UParticleBuffers*, TInlineAllocator<4>> Visible;
    for (TObjectIterator<UParticleBuffers> ParticleBuffers; ParticleBuffers; ++ParticleBuffers)
    {
        if (!ParticleBuffers->bInitialized) continue;
        if (ParticleBuffers->OwnerScene && ParticleBuffers->OwnerScene != InView.Family->Scene) continue;
        Visible.Add(*ParticleBuffers);
    }
    const FVector3f ViewOrigin(InView.ViewMatrices.GetViewOrigin());
    Visible.Sort([&ViewOrigin](const UParticleBuffers& A, const UParticleBuffers& B)
    {
        return FVector3f::DistSquared(A.GPUSettings.LocalToWorld.GetOrigin(), ViewOrigin)
             > FVector3f::DistSquared(B.GPUSettings.LocalToWorld.GetOrigin(), ViewOrigin);
    });

    FRDGTexture* SceneColor = Inputs.SceneTextures->GetContents()->SceneColorTexture;
    FRDGTexture* SceneDepth = Inputs.SceneTextures->GetContents()->SceneDepthTexture;
    for (UParticleBuffers* ParticleBuffers : Visible)
    {
        // Note: ParticleBuffers->Register() called in the simulation step already :)
        ParticleBuffers->DispatchFluidRender(GraphBuilder, GlobalShaderMap, SceneColor, SceneDepth, InView);
    }
}

void FFluidExtention::ReleaseBufferComponents(UFluidBoundingVolumeComponent* FluidComp)
{
    // Remove existing buffer
    TArray<USceneComponent*> Children;
    FluidComp->GetChildrenComponents(true, Children);
    for(USceneComponent* Child : Children)
    {
        UParticleBuffers* ParticleBuffers = nullptr;
        ParticleBuffers = dynamic_cast<UParticleBuffers*>(Child);
        if(ParticleBuffers && ParticleBuffers->IsRegistered())
        {
            // No Modify(): these are runtime-only objects, touching the volume would mark the level dirty.
            ParticleBuffers->UnregisterComponent(); // releases the GPU resources (UParticleBuffers::OnUnregister)
        }
    }

    FluidComp->State = EAtlasVolumeState::EMPTY;

    UE_LOG(LogTemp, Warning, TEXT("Atlas: Released Particle Buffers"));
}

void FFluidExtention::GenerateBufferComponents(UFluidBoundingVolumeComponent* FluidComp)
{
    // The GPU buffers are filled from the particles the volume generated, so check that count.
    const int32 NumParticles = FluidComp->Simulation ? FluidComp->Simulation->GetParticles().Num() : 0;
    if(NumParticles > UFluidBoundingVolumeComponent::MaxGPUParticles || NumParticles <= 0)
    {
        // Normally caught earlier by UFluidBoundingVolumeComponent::RequestGPUBuffers (with a clearer message).
        UE_LOG(LogTemp, Warning, TEXT("Atlas: %s: cannot create GPU buffers for %d particles (allowed 1 - %d)"),
            FluidComp->GetOwner() ? *FluidComp->GetOwner()->GetActorNameOrLabel() : *FluidComp->GetName(),
            NumParticles, UFluidBoundingVolumeComponent::MaxGPUParticles);
        // Do not retry every frame.
        FluidComp->State = EAtlasVolumeState::EMPTY;
        return;
    }

    // Transient: buffers are now also generated in the level editor (B-003); they must never be saved with the
    // level, and creating them must not mark the level dirty (no Modify()).
    UParticleBuffers* NewParticleBuffers = NewObject<UParticleBuffers>(FluidComp, NAME_None, RF_Transient);
    NewParticleBuffers->SetupAttachment(FluidComp);
    NewParticleBuffers->RegisterComponent();

    // Render only into views of this volume's world.
    NewParticleBuffers->OwnerScene = FluidComp->GetWorld() ? FluidComp->GetWorld()->Scene : nullptr;

    // Allocate Particle Buffer
    NewParticleBuffers->Initialize(FluidComp);

    FluidComp->State = EAtlasVolumeState::SIMULATE;
    
    UE_LOG(LogTemp, Warning, TEXT("Atlas: Generated Particle Buffers"));
}

