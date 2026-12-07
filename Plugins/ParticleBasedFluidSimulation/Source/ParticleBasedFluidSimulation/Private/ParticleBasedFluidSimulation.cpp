// Copyright Epic Games, Inc. All Rights Reserved.

#include "ParticleBasedFluidSimulation.h"

#include "Misc/Paths.h"
#include "Misc/FileHelper.h"
#include "RHI.h"
#include "GlobalShader.h"
#include "RHICommandList.h"
#include "RenderGraphBuilder.h"
#include "RenderTargetPool.h"
#include "Runtime/Core/Public/Modules/ModuleManager.h"
#include "Interfaces/IPluginManager.h"

#include "AtlasDebug.h"
#include "HAL/IConsoleManager.h"

#define LOCTEXT_NAMESPACE "FParticleBasedFluidSimulationModule"

namespace
{
	TAutoConsoleVariable<int32> CVarAtlasDebug(
		TEXT("Atlas.Debug"),
		0,
		TEXT("Fluid plugin debug output (on-screen volume stats, unsupported collider notices).\n")
		TEXT(" 0: OFF (default);")
		TEXT(" 1: ON."),
		ECVF_Default);
}

bool AtlasDebug::IsEnabled()
{
	// GetInt reads the shadow value: fine from any thread for a debug toggle.
	return CVarAtlasDebug->GetInt() != 0;
}

void FParticleBasedFluidSimulationModule::StartupModule()
{
	// This code will execute after your module is loaded into memory; the exact timing is specified in the .uplugin file per-module
}

void FParticleBasedFluidSimulationModule::ShutdownModule()
{
	// This function may be called during shutdown to clean up your module.  For modules that support dynamic reloading,
	// we call this function before unloading the module.
}

#undef LOCTEXT_NAMESPACE
	
IMPLEMENT_MODULE(FParticleBasedFluidSimulationModule, ParticleBasedFluidSimulation)