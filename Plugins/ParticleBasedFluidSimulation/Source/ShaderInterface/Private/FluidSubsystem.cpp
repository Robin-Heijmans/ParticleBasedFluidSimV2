#include "FluidSubsystem.h"
#include "FluidExtention.h"
#include "SceneViewExtension.h"
#include "Engine/World.h"
#include "Misc/Optional.h"

void UFluidSubsystem::Initialize(FSubsystemCollectionBase& Collection) {
	FluidExtention = FSceneViewExtensions::NewExtension<FFluidExtention>();
	// Release the GPU buffers of a world's volumes as soon as the world is cleaned up (PIE end, level change).
	// Weak binding: never calls into a destroyed extension.
	WorldCleanupHandle = FWorldDelegates::OnWorldCleanup.AddSP(FluidExtention.ToSharedRef(), &FFluidExtention::OnWorldCleanup);
	UE_LOG(LogTemp, Log, TEXT("Fluid: Subsystem initialized & SceneViewExtension created"));
}

void UFluidSubsystem::Deinitialize() {
	FWorldDelegates::OnWorldCleanup.Remove(WorldCleanupHandle);
	WorldCleanupHandle.Reset();

	if (FluidExtention.IsValid())
	{
		// GPU buffers are freed on the render thread, after their last use.
		FluidExtention->ReleaseAll_GameThread();

		FluidExtention->IsActiveThisFrameFunctions.Empty();

		FSceneViewExtensionIsActiveFunctor IsActiveFunctor;

		IsActiveFunctor.IsActiveFunction = [](const ISceneViewExtension* SceneViewExtension, const FSceneViewExtensionContext& Context)
		{
			return TOptional<bool>(false);
		};

		FluidExtention->IsActiveThisFrameFunctions.Add(IsActiveFunctor);
	}

	FluidExtention.Reset();
	FluidExtention = nullptr;
}