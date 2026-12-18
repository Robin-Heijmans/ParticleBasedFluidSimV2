#include "FluidRenderQuality.h"

#include "HAL/IConsoleManager.h"
#include "FluidGPUSettings.h"

namespace
{
	TAutoConsoleVariable<int32> CVarAtlasRenderQuality(
		TEXT("Atlas.Quality"),
		-1,
		TEXT("Render quality of the Atlas fluid (B-064).\n")
		TEXT(" -1: follow the engine scalability, sg.EffectsQuality (default);\n")
		TEXT("  0: Low: half-resolution raymarch, half-size density map, coarser steps, 2 refractions, no waves / flow ripples;\n")
		TEXT("  1: Medium: half-resolution raymarch, 3/4-size density map, 2 refractions, waves but no flow ripples;\n")
		TEXT("  2: High: full resolution, slightly coarser steps, at most 3 refractions;\n")
		TEXT("  3: Epic: the volumes' own render settings, unchanged."),
		ECVF_Default);

	TAutoConsoleVariable<int32> CVarAtlasMarchDownsample(
		TEXT("Atlas.Quality.MarchDownsample"),
		0,
		TEXT("Resolution of the Atlas fluid raymarch, overriding the quality level (B-064).\n")
		TEXT(" 0: from Atlas.Quality (default: Low and Medium half, High and Epic full);\n")
		TEXT(" 1: full resolution; 2: half resolution; 4: quarter resolution (depth-aware upsample, for very high resolutions or weak GPUs)."),
		ECVF_Default);
}

FAtlasRenderQuality FAtlasRenderQuality::ForLevel(int32 InLevel)
{
	FAtlasRenderQuality Q;
	Q.Level = FMath::Clamp(InLevel, 0, 3);
	switch (Q.Level)
	{
	case 0: // Low
		Q.DensityMapScale = 0.5f;
		Q.StepScale = 2.f;
		Q.MaxRefractions = 2;
		Q.bWaves = false;
		Q.bFlowRipples = false;
		Q.Downsample = 2;
		Q.bTemporalJitter = true;
		Q.PixelStepScale = 1.f;
		Q.MaxSteps = 256;
		break;
	case 1: // Medium
		Q.DensityMapScale = 0.75f;
		Q.StepScale = 1.5f;
		Q.MaxRefractions = 2;
		Q.bWaves = true;
		Q.bFlowRipples = false;
		Q.Downsample = 2;
		Q.bTemporalJitter = true;
		Q.PixelStepScale = 0.75f;
		Q.MaxSteps = 384;
		break;
	case 2: // High
		Q.DensityMapScale = 1.f;
		Q.StepScale = 1.25f;
		Q.MaxRefractions = 3;
		Q.Downsample = 1;
		Q.PixelStepScale = 0.5f;
		Q.MaxSteps = 768;
		break;
	default: // Epic: as set on the volume
		break;
	}
	return Q;
}

const TCHAR* FAtlasRenderQuality::LevelName(int32 InLevel)
{
	switch (InLevel)
	{
	case 0: return TEXT("Low");
	case 1: return TEXT("Medium");
	case 2: return TEXT("High");
	default: return TEXT("Epic");
	}
}

namespace AtlasRenderQuality
{
	int32 GetLevel_GameThread(bool* OutFromScalability)
	{
		int32 Level = CVarAtlasRenderQuality.GetValueOnGameThread();
		const bool bFromScalability = Level < 0;
		if (bFromScalability)
		{
			static IConsoleVariable* const EffectsQuality = IConsoleManager::Get().FindConsoleVariable(TEXT("sg.EffectsQuality"));
			Level = EffectsQuality ? EffectsQuality->GetInt() : 3; // 4 = Cinematic -> Epic
		}
		if (OutFromScalability) *OutFromScalability = bFromScalability;
		return FMath::Clamp(Level, 0, 3);
	}

	int32 GetDownsampleOverride_GameThread()
	{
		const int32 Value = CVarAtlasMarchDownsample.GetValueOnGameThread();
		return Value >= 4 ? 4 : (Value >= 2 ? 2 : (Value == 1 ? 1 : 0));
	}

	void ApplyToSettings(FFluidGPUSettings& Settings, const FAtlasRenderQuality& Quality)
	{
		if (Quality.Level >= 3) return; // Epic: exactly the volume's settings
		Settings.DensityMapResolution = static_cast<uint32>(FMath::Clamp(FMath::RoundToInt32(float(Settings.DensityMapResolution) * Quality.DensityMapScale), 16, 256));
		Settings.MarchStepSize *= Quality.StepScale;
		Settings.LightStepSize *= Quality.StepScale;
		Settings.DensityStepSize *= Quality.StepScale;
		Settings.NumRefractions = FMath::Min<uint32>(Settings.NumRefractions, static_cast<uint32>(FMath::Max(Quality.MaxRefractions, 1)));
		if (!Quality.bWaves) Settings.bWaves = false;
		if (!Quality.bFlowRipples) Settings.FlowRipples = 0.f;
	}

	FIntPoint GetSampleOffset(int32 Downsample, bool bJitter, uint32 FrameNumber)
	{
		if (Downsample <= 1) return FIntPoint::ZeroValue;
		if (!bJitter) return FIntPoint(Downsample / 2, Downsample / 2);
		// Ordered (Bayer) sequence: consecutive frames land far apart inside the block.
		static const uint8 Bayer2[4][2] = { {0, 0}, {1, 1}, {1, 0}, {0, 1} };
		if (Downsample == 2)
		{
			const uint8* O = Bayer2[FrameNumber & 3u];
			return FIntPoint(O[0], O[1]);
		}
		// 4x4: nest the 2x2 sequence twice.
		const uint8* Coarse = Bayer2[FrameNumber & 3u];
		const uint8* Fine = Bayer2[(FrameNumber >> 2) & 3u];
		return FIntPoint(Coarse[0] * 2 + Fine[0], Coarse[1] * 2 + Fine[1]) * (Downsample / 4);
	}
}
