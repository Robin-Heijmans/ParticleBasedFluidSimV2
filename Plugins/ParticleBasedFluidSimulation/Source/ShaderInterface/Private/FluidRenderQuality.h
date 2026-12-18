#pragma once

#include "CoreMinimal.h"

struct FFluidGPUSettings;

// B-064: render quality level of the fluid, from the console variable Atlas.Quality (0 Low .. 3 Epic) or, while that is -1
// (default), from the engine scalability group sg.EffectsQuality (Settings > Scalability > Effects; Cinematic counts as Epic).
// Epic is the volume's own settings, unchanged. Lower levels trade detail for GPU time; every shading model works at every
// level. Switching only changes per-frame values and, for the density map size, recreates that texture (no simulation
// state is touched, so it can happen at any time in game).
struct FAtlasRenderQuality
{
	int32 Level = 3;                 // 0 Low, 1 Medium, 2 High, 3 Epic
	float DensityMapScale = 1.f;     // x the volume's Density Map Resolution (texels per axis)
	float StepScale = 1.f;           // x March / Light / Density Step Size
	int32 MaxRefractions = MAX_int32;// cap on Num Refractions
	bool bWaves = true;              // B-038 surface waves
	bool bFlowRipples = true;        // B-058 flow ripples (also skips building the flow map)
	int32 Downsample = 1;            // raymarch resolution divisor: 1 full, 2 half, 4 quarter (depth-aware upsample)
	bool bTemporalJitter = false;    // with Downsample > 1 and TAA/TSR: rotate the sample inside each block every frame
	float PixelStepScale = 0.f;      // adaptive march step: at least this many pixel footprints at the ray's distance (0 off)
	uint32 MaxSteps = 1500;          // density samples per pixel, all refraction segments together

	static FAtlasRenderQuality ForLevel(int32 Level);
	static const TCHAR* LevelName(int32 Level);
	bool operator==(const FAtlasRenderQuality& Other) const { return Level == Other.Level; }
};

namespace AtlasRenderQuality
{
	// Game thread: the level in effect (Atlas.Quality, or sg.EffectsQuality while Atlas.Quality is -1), 0..3.
	// OutFromScalability: true when it comes from sg.EffectsQuality.
	int32 GetLevel_GameThread(bool* OutFromScalability = nullptr);

	// Game thread: Atlas.Quality.MarchDownsample (0 = none, else 1, 2 or 4): replaces the level's Downsample.
	int32 GetDownsampleOverride_GameThread();

	// Game thread: fold the level into the render-only fields of the settings pushed to the render thread (density map
	// resolution, step sizes, refraction count, waves, flow ripples). Epic leaves them as they are.
	void ApplyToSettings(FFluidGPUSettings& Settings, const FAtlasRenderQuality& Quality);

	// Render thread: offset of the marched pixel inside its Downsample x Downsample block for this frame (B-064 temporal
	// jitter: every pixel of the block is marched once per Downsample^2 frames, TAA/TSR accumulates them).
	FIntPoint GetSampleOffset(int32 Downsample, bool bJitter, uint32 FrameNumber);
}
