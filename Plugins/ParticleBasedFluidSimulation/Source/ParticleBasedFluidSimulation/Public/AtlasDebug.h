#pragma once

#include "CoreMinimal.h"

namespace AtlasDebug
{
	/** Console variable Atlas.Debug (0 = off, default). Debug drawing, on-screen messages and per-frame
	 *  diagnostics of the fluid plugin must check this first. Game thread or render thread. */
	PARTICLEBASEDFLUIDSIMULATION_API bool IsEnabled();
}
