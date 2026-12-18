#include "ParticleLibrary.h"
#include "Shaders.h"

#include "CoreMinimal.h"
#include "RHI.h"
#include "GlobalShader.h"
#include "RenderGraphUtils.h"
#include "RenderGraphResources.h"
#include "RenderTargetPool.h"
#include "SceneRendering.h" // FViewInfo (Renderer/Private include path is set in the Build.cs)
#include "SystemTextures.h"
#include "ProfilingDebugging/RealtimeGPUProfiler.h"

// Shows up in "stat gpu" (and CSV profiles) as AtlasSimulation: all simulation passes of all volumes, all substeps.
DECLARE_GPU_STAT(AtlasSimulation);
// B-060: one GPU stat per group of passes, so "stat gpu", CSV profiles and bench.bat show where the time goes. GPU stats are
// exclusive (r.GPUStatsChildTimesIncluded 0): AtlasSimulation / AtlasRendering keep only what is not in one of these.
DECLARE_GPU_STAT(AtlasSimEmit);       // emitters: append new particles, alive count
DECLARE_GPU_STAT(AtlasSimForces);     // gravity + external forces, predicted positions
DECLARE_GPU_STAT(AtlasSimSort);       // spatial lookup: count cells, prefix sum, reorder, compact
DECLARE_GPU_STAT(AtlasSimDensity);    // density + near density
DECLARE_GPU_STAT(AtlasSimPressure);   // pressure (+ surface tension) forces
DECLARE_GPU_STAT(AtlasSimViscosity);  // viscosity (explicit pass or implicit iterations)
DECLARE_GPU_STAT(AtlasSimIntegrate);  // integrate, walls, colliders, max speed
DECLARE_GPU_STAT(AtlasRenderDensityMap); // density map rebuild (bricks, gather, heat / flow maps, blur, fluid region)
DECLARE_GPU_STAT(AtlasRenderMarch);      // raymarch + copy into scene colour

// One thread per particle in the FluidMath kernels (THREADS_X): the indirect args hold groups of this size.
constexpr uint32 FluidParticleGroupSize = 32;

namespace AtlasRenderLook
{
    // B-049: the fluid surface (iso level of the density map) is at this fraction of the target (rest) density. It used to
    // be a fixed raw density of 0.01 (5% of the default Target Density 0.2, and a different fraction for every particle
    // spacing): together with a smoothing-radius kernel that put the surface about one smoothing radius outside the
    // particles, so a thin jet or inflow rendered as a fat, soft tube with a shallow density slope (blurry normals).
    // 8% with the smaller render kernel (RenderRadiusSpacings) puts it about half a particle spacing outside the outer
    // particles; much higher (30%+) and thin jets and shallow pools break up. Relative to the target density it is the same
    // for every Scale Mode / spacing.
    constexpr float SurfaceFill = 0.08f;
    // B-049: radius of the density map's kernel in rest particle spacings (TargetDensity^-1/3), at most the smoothing radius.
    constexpr float RenderRadiusSpacings = 1.4f;

    // B-048 lava heat: speed (local units per second, in smoothing radii) at which the lava starts to look molten / is fully
    // molten, and how fast the heat follows: it rises within ~HeatRiseTime once the lava moves and the crust re-forms
    // within ~HeatCoolTime once it rests.
    constexpr float HeatSlowSpeed = 0.25f; // x SmoothingRadius per second
    constexpr float HeatFastSpeed = 2.5f;  // x SmoothingRadius per second
    constexpr float HeatRiseTime = 0.15f;
    constexpr float HeatCoolTime = 1.5f;
    // Longest time step of one heat update (the volume was off screen, a hitch): the heat moves at most this far at once.
    constexpr double HeatMaxDeltaTime = 0.25;

    // B-058 flow ripples: tangential flow speed (local units/s, in smoothing radii per second) at which they start to show /
    // reach full strength. Settled fluid jitters and a gently sloshing pool moves below the lower end, so they stay smooth.
    constexpr float FlowSlowSpeed = 1.5f;  // x SmoothingRadius per second
    constexpr float FlowFastSpeed = 6.0f;  // x SmoothingRadius per second
}

// B-049: kernel radius of the density map (RenderPrep.usf RenderRadius): RenderRadiusSpacings rest particle spacings, but at
// least one texel (the density is only evaluated at the texel centres: a smaller kernel would drop particles between them)
// and at most the smoothing radius (the hash grid's cell size).
static float AtlasRenderRadius(const FFluidGPUSettings& Settings, float TexelSize)
{
    const float Spacing = FMath::Pow(FMath::Max(Settings.DensityMultiplier, 1e-6f), 1.f / 3.f); // DensityMultiplier = 1 / TargetDensity
    return FMath::Min(FMath::Max(AtlasRenderLook::RenderRadiusSpacings * Spacing, TexelSize), Settings.SmoothingRadius);
}

// B-049: size of the density map. The volume's Density Map Resolution is the texel count along each axis of a cube-shaped
// box; any box gets the same total number of texels (same memory and cost), spread so the texels are cubes. Before, every
// axis had Resolution texels, so a long river or a tall jet box had texels of several units along its long axis (a 540 unit
// long river at 128: 4.2 units, ~2.5 particle spacings), and thin streams were smeared into blurry blobs along it.
static FIntVector AtlasDensityMapDims(uint32 Resolution, const FVector3f& LocalExtent)
{
    const FVector3f Box = (LocalExtent * 2.f).ComponentMax(FVector3f(1e-3f));
    const double Budget = double(Resolution) * Resolution * Resolution;
    const double Texel = FMath::Pow(double(Box.X) * Box.Y * Box.Z / Budget, 1.0 / 3.0);
    // At least 8 texels (one RenderPrep brick) per axis, at most 1024 (3D textures allow 2048).
    auto Axis = [Texel](float Size) { return FMath::Clamp(int32(FMath::RoundToDouble(Size / Texel)), 8, 1024); };
    return FIntVector(Axis(Box.X), Axis(Box.Y), Axis(Box.Z));
}

FParticleBuffers::~FParticleBuffers() = default;

bool FParticleBuffers::Initialize_RenderThread(FRHICommandListImmediate& RHICmdList, FParticleBuffersInitData&& InitData)
{
    check(IsInRenderingThread());
    const TArray<FVector3f>& InitialPositions = InitData.Positions;
    TArray<FVector3f>& InitialVelocities = InitData.Velocities;
    InitialVelocities.SetNumZeroed(InitialPositions.Num()); // same size as the positions in any case

    // B-039: buffers are sized to the particle pool (spawned particles + room for emitters), never smaller than the
    // particles uploaded now. The alive particles are [0, AliveCount) of it; AliveCount lives on the GPU.
    const uint32 NumInitial = static_cast<uint32>(InitialPositions.Num());
    const uint32 Capacity = FMath::Max(InitData.Settings.ParticleCapacity, NumInitial);
    if (Capacity == 0)
    {
        UE_LOG(LogTemp, Warning, TEXT("Atlas: Empty particle pool, GPU buffers not created"));
        return false;
    }

    OwnerScene = InitData.OwnerScene;
    Stats = InitData.Stats;
    NumAllocatedParticles = Capacity;
    GPUSettings = MoveTemp(InitData.Settings);
    GPUSettings.ParticleCapacity = Capacity;
    GPUSettings.DeltaTime = 0.f;
    GPUSettings.NumSubsteps = 0;
    GPUSettings.Emitters.Reset();
    GPUSettings.Spawns.Reset();
    LookupSmoothingRadius = -1.f;
    if (Stats)
    {
        Stats->Capacity = static_cast<int32>(Capacity);
        Stats->AliveParticles = static_cast<int32>(NumInitial);
    }

    FRDGBuilder GraphBuilder(RHICmdList);

    // Create External Particle Buffers | make them persistent :3
    // (The density map is created on first use by GetOrCreateDensityMap.)
    // Note: RDG names must be string literals (they are stored as pointers, not copied).
    const FRDGBufferDesc Float3Desc  = FRDGBufferDesc::CreateStructuredDesc(sizeof(FVector3f),    Capacity);
    const FRDGBufferDesc FloatDesc   = FRDGBufferDesc::CreateStructuredDesc(sizeof(float),        Capacity);
    // One start index per hash key (Capacity keys), the dead key of removed particles (B-040, start = alive count) and the
    // end entry, see FluidMath.usf GetKeyRange.
    const FRDGBufferDesc OffsetsDesc = FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32),       Capacity + 2);

    // Particle state, double-buffered (B-039): the counting-sort reorder and the explicit viscosity write the other half
    // and swap, instead of copying the whole pool back every step.
    PositionsRefs[0]          = GraphBuilder.CreateBuffer(Float3Desc, TEXT("Atlas Positions A"));
    PositionsRefs[1]          = GraphBuilder.CreateBuffer(Float3Desc, TEXT("Atlas Positions B"));
    PredictedPositionsRefs[0] = GraphBuilder.CreateBuffer(Float3Desc, TEXT("Atlas PredictedPositions A"));
    PredictedPositionsRefs[1] = GraphBuilder.CreateBuffer(Float3Desc, TEXT("Atlas PredictedPositions B"));
    VelocitiesRefs[0]         = GraphBuilder.CreateBuffer(Float3Desc, TEXT("Atlas Velocities A"));
    VelocitiesRefs[1]         = GraphBuilder.CreateBuffer(Float3Desc, TEXT("Atlas Velocities B"));
    DensitiesRef            = GraphBuilder.CreateBuffer(FloatDesc,   TEXT("Atlas Densities"));
    NearDensitiesRef        = GraphBuilder.CreateBuffer(FloatDesc,   TEXT("Atlas NearDensities"));
    SpatialOffsetsRef       = GraphBuilder.CreateBuffer(OffsetsDesc, TEXT("Atlas SpatialOffsets"));
    ParticleCountRef        = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), 4), TEXT("Atlas ParticleCount"));
    IndirectArgsRef         = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateIndirectDesc(4), TEXT("Atlas ParticleIndirectArgs"));

    for (int32 Half = 0; Half < 2; Half++)
    {
        PooledPositions[Half]          = GraphBuilder.ConvertToExternalBuffer(PositionsRefs[Half]);
        PooledPredictedPositions[Half] = GraphBuilder.ConvertToExternalBuffer(PredictedPositionsRefs[Half]);
        PooledVelocities[Half]         = GraphBuilder.ConvertToExternalBuffer(VelocitiesRefs[Half]);
    }
    CurrentPositions = CurrentPredictedPositions = CurrentVelocities = 0;
    UpdateCurrentParticleRefs();
    Densities             = GraphBuilder.ConvertToExternalBuffer(DensitiesRef);
    NearDensities         = GraphBuilder.ConvertToExternalBuffer(NearDensitiesRef);
    SpatialOffsets        = GraphBuilder.ConvertToExternalBuffer(SpatialOffsetsRef);
    ParticleCount         = GraphBuilder.ConvertToExternalBuffer(ParticleCountRef);
    IndirectArgs          = GraphBuilder.ConvertToExternalBuffer(IndirectArgsRef);

    // Upload Initial Values (QueueBufferUpload copies the data by default). Only the alive part [0, NumInitial) of the
    // particle buffers matters; at least one element is uploaded so every buffer has defined content.
    const uint32 NumUpload = FMath::Max(NumInitial, 1u);
    TArray<FVector3f> UploadPositions = InitialPositions;
    TArray<FVector3f> UploadVelocities = InitialVelocities;
    UploadPositions.SetNumZeroed(NumUpload);
    UploadVelocities.SetNumZeroed(NumUpload);
    TArray<float> _densities;
    TArray<uint32> _spatialoffsets;
    _densities.SetNumZeroed(Capacity);
    _spatialoffsets.Init(0u, Capacity + 2);
    const uint32 InitialCount[4] = { NumInitial, 0u, 0u, 0u };
    const uint32 InitialArgs[4] = { FMath::DivideAndRoundUp(NumInitial, FluidParticleGroupSize), 1u, 1u, 0u };

    GraphBuilder.QueueBufferUpload(PositionsRef, UploadPositions.GetData(), UploadPositions.NumBytes());
    GraphBuilder.QueueBufferUpload(PredictedPositionsRef, UploadPositions.GetData(), UploadPositions.NumBytes());
    GraphBuilder.QueueBufferUpload(VelocitiesRef, UploadVelocities.GetData(), UploadVelocities.NumBytes());
    GraphBuilder.QueueBufferUpload(DensitiesRef,_densities.GetData(), _densities.NumBytes());
    GraphBuilder.QueueBufferUpload(NearDensitiesRef,_densities.GetData(), _densities.NumBytes());
    GraphBuilder.QueueBufferUpload(SpatialOffsetsRef,_spatialoffsets.GetData(), _spatialoffsets.NumBytes());
    GraphBuilder.QueueBufferUpload(ParticleCountRef, InitialCount, sizeof(InitialCount));
    GraphBuilder.QueueBufferUpload(IndirectArgsRef, InitialArgs, sizeof(InitialArgs));

    // Create UBs (from the settings snapshot, never from the UObject)
    UpdateUniformBuffers(EUniformBufferUsage::UniformBuffer_MultiFrame);
    UE_LOG(LogTemp, Log, TEXT("Atlas: Volume local extent %s, %u particles, pool %u"), *GPUSettings.LocalExtent.ToString(), NumInitial, Capacity);

    // Generate Spatial indices and offsets
    bInitialized = true;
    FGlobalShaderMap* GlobalShaderMap = GetGlobalShaderMap(GMaxRHIFeatureLevel);
    DispatchFluidMath(GraphBuilder, GlobalShaderMap);
    OnSimulationDispatched();

    GraphBuilder.Execute();

    // The *Ref members belonged to that graph.
    RegisteredBuilder = nullptr;
    RegisteredFrame = MAX_uint64;
    PublishGPUMemory();
    return true;
}

void FParticleBuffers::PublishGPUMemory() const
{
    if (!Stats) return;
    int64 Bytes = 0;
    const auto AddBuffer = [&Bytes](const TRefCountPtr<FRDGPooledBuffer>& Buffer)
    {
        if (Buffer.IsValid()) Bytes += int64(Buffer->GetSize());
    };
    const auto AddTexture = [&Bytes](const TRefCountPtr<IPooledRenderTarget>& Texture)
    {
        if (Texture.IsValid()) Bytes += int64(Texture->ComputeMemorySize());
    };
    for (int32 Half = 0; Half < 2; Half++)
    {
        AddBuffer(PooledPositions[Half]);
        AddBuffer(PooledPredictedPositions[Half]);
        AddBuffer(PooledVelocities[Half]);
    }
    AddBuffer(Densities);
    AddBuffer(NearDensities);
    AddBuffer(SpatialOffsets);
    AddBuffer(ParticleCount);
    AddBuffer(IndirectArgs);
    AddBuffer(FluidRegion);
    AddTexture(DensityMap);
    AddTexture(HeatMap);
    AddTexture(FlowMap);
    Stats->GPUMemoryBytes = Bytes;
}

void FParticleBuffers::UpdateCurrentParticleRefs()
{
    PositionsRef = PositionsRefs[CurrentPositions];
    PredictedPositionsRef = PredictedPositionsRefs[CurrentPredictedPositions];
    VelocitiesRef = VelocitiesRefs[CurrentVelocities];
}

void FParticleBuffers::SwapParticleBuffers(bool bPositions, bool bPredictedPositions, bool bVelocities)
{
    // The persistent pair and the graph refs swap together, so the next graph registers the up-to-date half as current.
    if (bPositions) CurrentPositions ^= 1u;
    if (bPredictedPositions) CurrentPredictedPositions ^= 1u;
    if (bVelocities) CurrentVelocities ^= 1u;
    UpdateCurrentParticleRefs();
}

void FParticleBuffers::Register(FRDGBuilder& GraphBuilder)
{
    if (!bInitialized) return;
    // Always register: RDG returns the same ref when a buffer is registered twice in one builder, so
    // this is cheap. Caching on (builder address, frame) was unsafe: the editor renders extra view
    // families in the same frame (e.g. on a viewport click), and a new FRDGBuilder can sit at the same
    // stack address as the previous one, so stale refs from a finished graph were used -> crash.
    RegisteredBuilder = &GraphBuilder;
    RegisteredFrame = GFrameCounterRenderThread;

    PositionsRefs[0]          = GraphBuilder.RegisterExternalBuffer(PooledPositions[0], TEXT("Atlas Positions A"));
    PositionsRefs[1]          = GraphBuilder.RegisterExternalBuffer(PooledPositions[1], TEXT("Atlas Positions B"));
    PredictedPositionsRefs[0] = GraphBuilder.RegisterExternalBuffer(PooledPredictedPositions[0], TEXT("Atlas PredictedPositions A"));
    PredictedPositionsRefs[1] = GraphBuilder.RegisterExternalBuffer(PooledPredictedPositions[1], TEXT("Atlas PredictedPositions B"));
    VelocitiesRefs[0]         = GraphBuilder.RegisterExternalBuffer(PooledVelocities[0], TEXT("Atlas Velocities A"));
    VelocitiesRefs[1]         = GraphBuilder.RegisterExternalBuffer(PooledVelocities[1], TEXT("Atlas Velocities B"));
    UpdateCurrentParticleRefs();
    DensitiesRef            = GraphBuilder.RegisterExternalBuffer(Densities, TEXT("Atlas Densities"));
    NearDensitiesRef        = GraphBuilder.RegisterExternalBuffer(NearDensities, TEXT("Atlas NearDensities"));
    SpatialOffsetsRef       = GraphBuilder.RegisterExternalBuffer(SpatialOffsets, TEXT("Atlas SpatialOffsets"));
    ParticleCountRef        = GraphBuilder.RegisterExternalBuffer(ParticleCount, TEXT("Atlas ParticleCount"));
    IndirectArgsRef         = GraphBuilder.RegisterExternalBuffer(IndirectArgs, TEXT("Atlas ParticleIndirectArgs"));

    // This frame's uniform buffers, from the settings pushed by the game thread.
    UpdateUniformBuffers(EUniformBufferUsage::UniformBuffer_SingleFrame);
}

void FParticleBuffers::SetGPUSettings(FFluidGPUSettings&& InSettings)
{
    check(IsInRenderingThread());
    GPUSettings = MoveTemp(InSettings);
    // Buffers are sized at allocation: never use a bigger pool than was allocated.
    // Changing the pool size (Max Particles) needs Remove + Generate (the volume respawns).
    if (NumAllocatedParticles > 0)
    {
        GPUSettings.ParticleCapacity = NumAllocatedParticles;
    }
}
bool FParticleBuffers::NeedsSimulationDispatch() const
{
    return GPUSettings.DeltaTime > 0.f || LookupSmoothingRadius != GPUSettings.SmoothingRadius;
}

void FParticleBuffers::OnSimulationDispatched()
{
    LookupSmoothingRadius = GPUSettings.SmoothingRadius;
    // This frame's steps run once, even when several views render this frame. The next settings push sets them again.
    GPUSettings.DeltaTime = 0.f;
    GPUSettings.NumSubsteps = 0;
    // The emitter schedule belongs to these steps (FFluidExtention fills it again with the next settings push).
    GPUSettings.Emitters.Reset();
    GPUSettings.Spawns.Reset();
}

void FParticleBuffers::UpdateStats(FRDGBuilder& GraphBuilder)
{
    // B-039: the alive count is read back with a delay (no stall): copy it into a staging buffer, read it once the GPU is
    // done with it (a few frames later), then copy again. Once per frame, whatever the number of views.
    if (!bInitialized || !Stats) return;
    if (LastStatsFrame == GFrameCounterRenderThread) return;
    LastStatsFrame = GFrameCounterRenderThread;

    if (!CountReadback)
    {
        CountReadback = MakeUnique<FRHIGPUBufferReadback>(TEXT("Atlas ParticleCountReadback"));
    }
    if (bCountReadbackPending && CountReadback->IsReady())
    {
        const uint32* Data = static_cast<const uint32*>(CountReadback->Lock(sizeof(uint32)));
        if (Data)
        {
            Stats->AliveParticles = static_cast<int32>(Data[0]);
        }
        CountReadback->Unlock();
        bCountReadbackPending = false;
    }
    if (!bCountReadbackPending)
    {
        AddEnqueueCopyPass(GraphBuilder, CountReadback.Get(), ParticleCountRef, sizeof(uint32));
        bCountReadbackPending = true;
    }
}

void FParticleBuffers::UpdateUniformBuffers(EUniformBufferUsage Usage)
{
    const FVector3f LocalExtent = GPUSettings.LocalExtent;

    // Simulation domain: unscaled local space of the Bounds box.
    FFluidVolumeLocal FluidVolumeLocal;
    FluidVolumeLocal.MinBounds = -LocalExtent;
    FluidVolumeLocal.MaxBounds = LocalExtent;

    // World-space centre and (scaled, unrotated) size of the box. Informational: the shaders map world
    // positions to the density map through FluidEnvironment.CubeWorldToLocal (incl. rotation and scale).
    FFluidVolume FluidVolume;
    FluidVolume.BoundsPosition = GPUSettings.LocalToWorld.GetOrigin();
    FluidVolume.BoundsSize = LocalExtent * 2.f * GPUSettings.LocalToWorld.GetScaleVector();

    FFluidEnvironment FluidEnvironment;
    FluidEnvironment.CubeLocalToWorld = GPUSettings.LocalToWorld;
    FluidEnvironment.CubeWorldToLocal = GPUSettings.WorldToLocal;
    FluidEnvironment.ExtinctionCoeff = GPUSettings.ExtinctionCoeff;
    FluidEnvironment.MarchStepSize = GPUSettings.MarchStepSize;
    FluidEnvironment.LightStepSize = GPUSettings.LightStepSize;
    FluidEnvironment.DensityStepSize = GPUSettings.DensityStepSize;
    FluidEnvironment.DensityMultiplier = GPUSettings.DensityMultiplier;
    FluidEnvironment.indexOfRefraction = GPUSettings.IndexOfRefraction;
    FluidEnvironment.NumRefractions = GPUSettings.NumRefractions;

    UBFluidBounds = TUniformBufferRef<FFluidVolumeLocal>::CreateUniformBufferImmediate(FluidVolumeLocal, Usage);
    UBFluidVolume = TUniformBufferRef<FFluidVolume>::CreateUniformBufferImmediate(FluidVolume, Usage);
    UBFluidEnvironment = TUniformBufferRef<FFluidEnvironment>::CreateUniformBufferImmediate(FluidEnvironment, Usage);
}

void FParticleBuffers::EmitParticlesForStep(FRDGBuilder& GraphBuilder, FGlobalShaderMap* GlobalShaderMap, uint32 Step, FRDGBufferSRVRef SpawnsSRV)
{
    // B-039: this step's new particles of every emitter (planned on the game thread by FluidScheduleEmitters, the same
    // particles the CPU reference solver spawns), as one dispatch that appends them to the pool.
    const uint32 Capacity = GPUSettings.ParticleCapacity;
    const uint32 Count = FMath::Min(GPUSettings.Spawns.StepCount(Step), Capacity);
    if (Count == 0 || !SpawnsSRV) return;
    RDG_GPU_STAT_SCOPE(GraphBuilder, AtlasSimEmit);

    FFluidEmitParams Emit;
    Emit.Positions = GraphBuilder.CreateUAV(PositionsRef);
    Emit.PredictedPositions = GraphBuilder.CreateUAV(PredictedPositionsRef);
    Emit.Velocities = GraphBuilder.CreateUAV(VelocitiesRef);
    Emit.RWParticleCount = GraphBuilder.CreateUAV(ParticleCountRef);
    Emit.Spawns = SpawnsSRV;
    Emit.SpawnOffset = GPUSettings.Spawns.StepStart[Step];
    Emit.NumToEmit = Count;
    Emit.ParticleCapacity = Capacity;
    FluidMathDispatch::EmitParticles(GraphBuilder, GlobalShaderMap, Emit);

    FFluidFinalizeCountParams Finalize;
    Finalize.RWParticleCount = Emit.RWParticleCount;
    Finalize.RWIndirectArgs = GraphBuilder.CreateUAV(IndirectArgsRef, PF_R32_UINT);
    Finalize.NumToEmit = Count;
    Finalize.ParticleCapacity = Capacity;
    FluidMathDispatch::FinalizeParticleCount(GraphBuilder, GlobalShaderMap, Finalize);
}

void FParticleBuffers::DispatchFluidMath(FRDGBuilder& GraphBuilder, FGlobalShaderMap* GlobalShaderMap)
{
    if(!bInitialized) return;

    // B-039: everything is sized to the pool; the particle passes only run over the alive particles (indirect dispatch).
    const uint32 Capacity = GPUSettings.ParticleCapacity;
    if (Capacity == 0) return;

    RDG_EVENT_SCOPE(GraphBuilder, "Atlas Simulation");
    RDG_GPU_STAT_SCOPE(GraphBuilder, AtlasSimulation);

    // Transient buffer of the counting sort (B-029). Created once per graph, shared by all substeps.
    const FRDGBufferDesc Float3Desc = FRDGBufferDesc::CreateStructuredDesc(sizeof(FVector3f), Capacity);
    // B-062: uint2(key, rank) per particle (the hash is not needed after the count).
    FRDGBufferRef ParticleCellsRef = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(FUintVector2), Capacity), TEXT("Atlas ParticleCells"));

    // Fluid Math
    FFluidMathParams FluidMath;
    FluidMath.Densities = GraphBuilder.CreateUAV(DensitiesRef);
    FluidMath.NearDensities = GraphBuilder.CreateUAV(NearDensitiesRef);
    FluidMath.SpatialOffsets = GraphBuilder.CreateUAV(SpatialOffsetsRef);
    FluidMath.ParticleCells = GraphBuilder.CreateUAV(ParticleCellsRef);
    FluidMath.ParticleCapacity = Capacity;
    FluidMath.ParticleCount = GraphBuilder.CreateSRV(ParticleCountRef);
    FluidMath.IndirectArgs = IndirectArgsRef;
    // The particle state is double-buffered (reorder, explicit viscosity): re-bind the current halves after every swap.
    auto BindParticleState = [this, &GraphBuilder, &FluidMath]()
    {
        FluidMath.Positions = GraphBuilder.CreateUAV(PositionsRef);
        FluidMath.PredictedPositions = GraphBuilder.CreateUAV(PredictedPositionsRef);
        FluidMath.Velocities = GraphBuilder.CreateUAV(VelocitiesRef);
    };
    BindParticleState();

    // All values come from the volume's Settings via FFluidGPUSettings (local simulation space).
    FluidMath.CollisionDampening    = GPUSettings.CollisionDampening;
    FluidMath.DeltaTime             = GPUSettings.DeltaTime;
    FluidMath.Gravity               = GPUSettings.GravityLocal;
    FluidMath.PressureAmplifier     = GPUSettings.PressureAmplifier;
    FluidMath.SmoothingRadius       = GPUSettings.SmoothingRadius;
    FluidMath.TargetDensity         = GPUSettings.TargetDensity;
    FluidMath.NearPressureMultiplier = GPUSettings.NearPressureMultiplier;
    FluidMath.ViscosityStrength     = GPUSettings.ViscosityStrength;
    FluidMath.PenetrationStrength   = GPUSettings.PenetrationStrength;
    FluidMath.SurfaceTension        = GPUSettings.SurfaceTension; // B-077 (already capped by FluidStableSurfaceTension)
    FluidMath.FluidBounds           = UBFluidBounds;
    // B-057: resting walls = the box; the wave maker moves its paddle face per step part below.
    FluidMath.WallMin               = -GPUSettings.LocalExtent;
    FluidMath.WallMax               = GPUSettings.LocalExtent;
    FluidMath.WallMinVelocity       = FVector3f::ZeroVector;
    FluidMath.WallMaxVelocity       = FVector3f::ZeroVector;

    // Colliders were gathered and transformed into the unscaled local simulation space on the game thread
    // (MakeGPUSettings -> GetLocalColliders, same data the CPU solver uses). No world/UObject access here.
    // All of them are resolved in one pass (UpdatePositions) instead of one full-particle dispatch each (B-029).
    TArray<FFluidColliderShaderData, TInlineAllocator<8>> ColliderData;
    ColliderData.Reserve(GPUSettings.Colliders.Num());
    for (const FFluidColliderGPU& Collider : GPUSettings.Colliders)
    {
        FFluidColliderShaderData& Data = ColliderData.AddDefaulted_GetRef();
        Data.ShapeToLocal = Collider.ShapeToLocal;
        Data.LocalToShape = Collider.LocalToShape;
        Data.Extent = Collider.Extent;
        Data.Shape = static_cast<uint32>(Collider.Shape);
    }
    FluidMath.NumColliders = static_cast<uint32>(ColliderData.Num());
    // Copies the data (ERDGInitialDataFlags::None); an empty array gets one dummy element.
    FluidMath.Colliders = GraphBuilder.CreateSRV(CreateStructuredBuffer(GraphBuilder, TEXT("Atlas Colliders"), ColliderData));

    // External forces (B-006), gathered and transformed into local space on the game thread (MakeGPUSettings ->
    // GetLocalForces, the same data the CPU solver uses).
    TArray<FFluidForceShaderData, TInlineAllocator<8>> ForceData;
    ForceData.Reserve(GPUSettings.Forces.Num());
    for (const FFluidForceGPU& Force : GPUSettings.Forces)
    {
        FFluidForceShaderData& Data = ForceData.AddDefaulted_GetRef();
        Data.LocalToRegion = Force.LocalToRegion;
        Data.CentreLocal = Force.CentreLocal;
        Data.Shape = static_cast<uint32>(Force.Shape);
        Data.AccelerationLocal = Force.AccelerationLocal;
        Data.Strength = Force.Strength;
        Data.Falloff = Force.Falloff;
        Data.TargetSpeed = Force.TargetSpeed;
    }
    FluidMath.NumForces = static_cast<uint32>(ForceData.Num());
    FluidMath.Forces = GraphBuilder.CreateSRV(CreateStructuredBuffer(GraphBuilder, TEXT("Atlas Forces"), ForceData));

    // Sinks and open faces (B-040), gathered in local space on the game thread (MakeGPUSettings -> GetLocalSinks); the rate
    // budgets per step come from FFluidExtention's schedule. Removed particles get the dead key in CountCells.
    TArray<FFluidSinkShaderData, TInlineAllocator<4>> SinkData;
    bool bAnyLimitedSink = false;
    for (const FFluidSinkGPU& Sink : GPUSettings.Sinks)
    {
        FFluidSinkShaderData& Data = SinkData.AddDefaulted_GetRef();
        Data.LocalToRegion = Sink.LocalToRegion;
        Data.Shape = static_cast<uint32>(Sink.Shape);
        Data.Limited = Sink.IsLimited() ? 1u : 0u;
        for (uint32 Step = 0; Step < FluidMaxSubstepsLimit; Step++)
        {
            Data.Budgets[Step] = Sink.StepBudgets[Step];
        }
        bAnyLimitedSink |= Sink.IsLimited();
    }
    FluidMath.OpenFaces = GPUSettings.OpenFaces;
    FluidMath.NumSinks = static_cast<uint32>(SinkData.Num());
    FluidMath.SinkStep = 0;
    FluidMath.Sinks = GraphBuilder.CreateSRV(CreateStructuredBuffer(GraphBuilder, TEXT("Atlas Sinks"), SinkData));
    // One kill counter per rate-limited sink, cleared before every step that uses them.
    FRDGBufferRef SinkKillCountsRef = GraphBuilder.CreateBuffer(
        FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), FMath::Max(SinkData.Num(), 1)), TEXT("Atlas SinkKillCounts"));
    FluidMath.SinkKillCounts = GraphBuilder.CreateUAV(SinkKillCountsRef);
    const bool bCanKill = GPUSettings.CanKillParticles();

    // Render-only frame (no fixed step due): keep the particle state as is. Running the passes with DeltaTime 0
    // would still bounce/damp the velocity of particles touching walls or colliders every frame.
    // The spatial lookup from the last step stays valid for RenderPrep.
    // Exception: when the lookup is missing (first frame, also in the editor without PIE) or was built with a
    // different smoothing radius, rebuild only the lookup so the density map can use it. Positions do not move
    // (the reorder only changes the order of the particles in the buffers).
    if (GPUSettings.DeltaTime <= 0.f)
    {
        if (LookupSmoothingRadius != GPUSettings.SmoothingRadius)
        {
            ++SimulationVersion; // particle order and lookup change: the density map has to be rebuilt (B-031)
            // Nothing is removed outside a simulation step (B-040).
            FFluidMathParams LookupOnly = FluidMath;
            LookupOnly.OpenFaces = 0;
            LookupOnly.NumSinks = 0;
            BuildSpatialLookup(GraphBuilder, GlobalShaderMap, LookupOnly, ParticleCellsRef, false);
        }
        return;
    }

    // Speed substeps (B-039 follow-up, FluidSpeedSubsteps): with fast particles each fixed step runs as SpeedSubsteps equal
    // parts, so no particle travels more than about FluidCourantNumber * SmoothingRadius per part. Emission and the sinks'
    // budgets belong to the fixed step (first part only); open faces remove in every part.
    const uint32 SpeedSubsteps = FMath::Clamp(GPUSettings.SpeedSubsteps, 1u, FluidMaxSpeedSubsteps);
    const float SubstepTime = GPUSettings.DeltaTime / float(SpeedSubsteps);
    FluidMath.DeltaTime = SubstepTime;
    FluidMath.SpeedLimit = FluidSpeedLimit(GPUSettings.SmoothingRadius);
    // [0] max speed^2, [1] B-061 quantised speed sum of the last part (mean speed for Sleep When Settled).
    FRDGBufferRef MaxSpeedRef = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), 2), TEXT("Atlas MaxSpeedSq"));
    FluidMath.MaxSpeedSq = GraphBuilder.CreateUAV(MaxSpeedRef);
    AddClearUAVPass(GraphBuilder, FluidMath.MaxSpeedSq, 0u);
    // 16 steps per smoothing radius/s: the 4095 cap (256 radii/s) is far above any calm speed, 262144 * 4095 fits a uint.
    const float SpeedSumScale = 16.f / FMath::Max(GPUSettings.SmoothingRadius, 1e-3f);
    FluidMath.SpeedSumScale = SpeedSumScale;
    FluidMath.SpeedSumEnabled = 0u;
    const uint32 NumSinks = FluidMath.NumSinks;

    // B-077 surface tension: the cohesion permutation of the pressure pass (no extra pass or buffer).
    const bool bSurfaceTension = GPUSettings.SurfaceTension > 0.f;

    // B-034 viscosity: explicit pass (water) or implicit Jacobi iterations (thick liquids, wall friction ghosts, yield).
    // Explicit: reads the current velocities, writes the other half of the persistent pair, then swaps (B-039: no copy).
    // Implicit: a prepare pass first limits every velocity to what the walls and colliders allow (into Start, the
    // velocities the iterations start from) and keeps the cut-off part (Excess) for the last iteration to add back; the
    // iterations ping-pong between transient buffers and the last one writes the current velocities directly.
    const uint32 ViscosityIterations = FluidViscosityIterations(GPUSettings.ViscosityStrength, GPUSettings.TargetDensity, SubstepTime, GPUSettings.YieldStrength);
    const uint32 NumViscosityPasses = (GPUSettings.ViscosityStrength > 0.f || GPUSettings.YieldStrength > 0.f) ? FMath::Max(ViscosityIterations, 1u) : 0u;
    const bool bImplicitViscosity = NumViscosityPasses > 0 && ViscosityIterations > 0;
    FRDGBufferRef ViscosityPingRef = bImplicitViscosity && NumViscosityPasses > 1 ? GraphBuilder.CreateBuffer(Float3Desc, TEXT("Atlas ViscosityVelocities A")) : nullptr;
    FRDGBufferRef ViscosityPongRef = bImplicitViscosity && NumViscosityPasses > 2 ? GraphBuilder.CreateBuffer(Float3Desc, TEXT("Atlas ViscosityVelocities B")) : nullptr;
    FRDGBufferRef ViscosityStartRef = bImplicitViscosity ? GraphBuilder.CreateBuffer(Float3Desc, TEXT("Atlas ViscosityVelocities Start")) : nullptr;
    // The explicit pass never touches Excess, but the shader declares it: bind a one-element buffer then.
    FRDGBufferRef ViscosityExcessRef = NumViscosityPasses > 0
        ? GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(FVector3f), bImplicitViscosity ? Capacity : 1u), TEXT("Atlas ViscosityExcess"))
        : nullptr;
    FFluidViscosityParams Viscosity;
    Viscosity.FluidBounds = UBFluidBounds;
    Viscosity.SpatialOffsets = FluidMath.SpatialOffsets;
    Viscosity.Colliders = FluidMath.Colliders;
    Viscosity.NumColliders = FluidMath.NumColliders;
    Viscosity.SmoothingRadius = GPUSettings.SmoothingRadius;
    Viscosity.ViscosityStrength = GPUSettings.ViscosityStrength;
    Viscosity.TargetDensity = GPUSettings.TargetDensity;
    Viscosity.WallFriction = GPUSettings.WallFriction;
    Viscosity.YieldStrength = GPUSettings.YieldStrength;
    Viscosity.Gravity = GPUSettings.GravityLocal;
    Viscosity.DeltaTime = SubstepTime;
    Viscosity.ParticleCapacity = Capacity;
    Viscosity.ParticleCount = FluidMath.ParticleCount;
    Viscosity.IndirectArgs = IndirectArgsRef;
    Viscosity.ViscosityExplicit = ViscosityIterations == 0 ? 1u : 0u;
    Viscosity.ViscosityApplyYield = 0u;
    Viscosity.ViscosityPrepare = 0u;
    Viscosity.ViscosityLastPass = 0u;
    Viscosity.OpenFaces = GPUSettings.OpenFaces;
    Viscosity.WallMin = FluidMath.WallMin;
    Viscosity.WallMax = FluidMath.WallMax;

    // B-030: several fixed steps per frame when the frame took longer than one step (FFluidExtention::AdvanceClock).
    const uint32 NumSteps = FMath::Max<uint32>(GPUSettings.NumSubsteps, 1u);
    ++SimulationVersion; // the particles move: the density map has to be rebuilt (B-031)
    // B-039: this frame's new particles of all steps, uploaded once (each step reads its own range).
    FRDGBufferSRVRef SpawnsSRV = GPUSettings.Spawns.Particles.Num() > 0
        ? GraphBuilder.CreateSRV(CreateStructuredBuffer(GraphBuilder, TEXT("Atlas Spawns"), GPUSettings.Spawns.Particles))
        : nullptr;
    const uint32 NumParts = NumSteps * SpeedSubsteps;
    for (uint32 Part = 0; Part < NumParts; Part++)
    {
        const uint32 Step = Part / SpeedSubsteps;
        const bool bFirstPart = Part % SpeedSubsteps == 0;
        RDG_EVENT_SCOPE(GraphBuilder, "Atlas Step %u/%u", Part + 1, NumParts);
        // B-039: new particles from the emitters first (appended to the pool), then the step runs over all alive ones.
        if (bFirstPart)
        {
            EmitParticlesForStep(GraphBuilder, GlobalShaderMap, Step, SpawnsSRV);
        }
        // B-057: the walls of this part (wave maker paddle). Without a wave maker: the box, unchanged.
        if (GPUSettings.WaveMaker.IsActive() || WaveFace != FluidWaveFaceNone)
        {
            const FFluidWallMotion Walls = FluidAdvanceWaveMaker(GPUSettings.WaveMaker, WaveFace, WaveState, SubstepTime);
            FluidMath.WallMin = -GPUSettings.LocalExtent + Walls.MinShift;
            FluidMath.WallMax = GPUSettings.LocalExtent + Walls.MaxShift;
            FluidMath.WallMinVelocity = Walls.MinVelocity;
            FluidMath.WallMaxVelocity = Walls.MaxVelocity;
            Viscosity.WallMin = FluidMath.WallMin;
            Viscosity.WallMax = FluidMath.WallMax;
        }
        {
            RDG_GPU_STAT_SCOPE(GraphBuilder, AtlasSimForces);
            FluidMathDispatch::ExternalForces(GraphBuilder, GlobalShaderMap, FluidMath);
        }
        // B-040: sinks / open faces remove particles in CountCells (dead key), the reorder compacts the pool.
        FluidMath.SinkStep = FMath::Min(Step, FluidMaxSubstepsLimit - 1);
        FluidMath.NumSinks = bFirstPart ? NumSinks : 0u;
        if (bAnyLimitedSink && bFirstPart)
        {
            AddClearUAVPass(GraphBuilder, FluidMath.SinkKillCounts, 0u);
        }
        BuildSpatialLookup(GraphBuilder, GlobalShaderMap, FluidMath, ParticleCellsRef, bCanKill && (bFirstPart || GPUSettings.OpenFaces != 0)); // swaps the particle state
        BindParticleState();
        {
            RDG_GPU_STAT_SCOPE(GraphBuilder, AtlasSimDensity);
            FluidMathDispatch::CalculateDensity(GraphBuilder, GlobalShaderMap, FluidMath);
        }
        {
            RDG_GPU_STAT_SCOPE(GraphBuilder, AtlasSimPressure);
            FluidMathDispatch::CalculatePressureForce(GraphBuilder, GlobalShaderMap, FluidMath, bSurfaceTension);
        }
        if (NumViscosityPasses > 0)
        {
            RDG_EVENT_SCOPE(GraphBuilder, "Atlas Viscosity");
            RDG_GPU_STAT_SCOPE(GraphBuilder, AtlasSimViscosity);
            Viscosity.Positions = FluidMath.Positions;
            Viscosity.PredictedPositions = FluidMath.PredictedPositions;
            Viscosity.ViscosityExcess = GraphBuilder.CreateUAV(ViscosityExcessRef);
            if (!bImplicitViscosity)
            {
                // Explicit: current velocities -> the other half, then swap.
                Viscosity.ViscosityVelocitiesStart = GraphBuilder.CreateSRV(VelocitiesRef);
                Viscosity.ViscosityVelocitiesIn = GraphBuilder.CreateSRV(VelocitiesRef);
                Viscosity.ViscosityVelocitiesOut = GraphBuilder.CreateUAV(VelocitiesRefs[CurrentVelocities ^ 1u]);
                Viscosity.ViscosityLastPass = 1u;
                FluidMathDispatch::ViscosityIteration(GraphBuilder, GlobalShaderMap, Viscosity, 0, 1);
                SwapParticleBuffers(false, false, true);
            }
            else
            {
                // Prepare pass (shown as "implicit 0/N"): Start = wall-admissible velocities, Excess = the cut-off part.
                Viscosity.ViscosityVelocitiesStart = GraphBuilder.CreateSRV(VelocitiesRef);
                Viscosity.ViscosityVelocitiesIn = GraphBuilder.CreateSRV(VelocitiesRef);
                Viscosity.ViscosityVelocitiesOut = GraphBuilder.CreateUAV(ViscosityStartRef);
                Viscosity.ViscosityPrepare = 1u;
                FluidMathDispatch::ViscosityIteration(GraphBuilder, GlobalShaderMap, Viscosity, ~0u, NumViscosityPasses);
                Viscosity.ViscosityPrepare = 0u;
                Viscosity.ViscosityVelocitiesStart = GraphBuilder.CreateSRV(ViscosityStartRef);
                FRDGBufferRef InRef = ViscosityStartRef;
                for (uint32 Pass = 0; Pass < NumViscosityPasses; Pass++)
                {
                    const bool bLast = Pass + 1 == NumViscosityPasses;
                    // The last pass writes the current velocities (not read by it: it reads Start, In and Excess).
                    FRDGBufferRef OutRef = bLast ? VelocitiesRef : (Pass == 0 ? ViscosityPingRef : (InRef == ViscosityPingRef ? ViscosityPongRef : ViscosityPingRef));
                    Viscosity.ViscosityVelocitiesIn = GraphBuilder.CreateSRV(InRef);
                    Viscosity.ViscosityVelocitiesOut = GraphBuilder.CreateUAV(OutRef);
                    Viscosity.ViscosityLastPass = bLast ? 1u : 0u;
                    // The yield is applied once per step, in the last iteration (applied in every iteration it would add up).
                    Viscosity.ViscosityApplyYield = (GPUSettings.YieldStrength > 0.f && bLast) ? 1u : 0u;
                    FluidMathDispatch::ViscosityIteration(GraphBuilder, GlobalShaderMap, Viscosity, Pass, NumViscosityPasses);
                    InRef = OutRef;
                }
            }
            BindParticleState();
        }
        {
            RDG_GPU_STAT_SCOPE(GraphBuilder, AtlasSimIntegrate);
            FluidMath.SpeedSumEnabled = (Part + 1 == NumParts) ? 1u : 0u;
            FluidMathDispatch::UpdatePositions(GraphBuilder, GlobalShaderMap, FluidMath); // + box walls + all colliders
        }
    }

    // Fastest particle of this frame, read back a few frames late (no stall) for the speed substeps of the next frames.
    if (Stats)
    {
        if (!SpeedReadback)
        {
            SpeedReadback = MakeUnique<FRHIGPUBufferReadback>(TEXT("Atlas MaxSpeedReadback"));
        }
        if (bSpeedReadbackPending && SpeedReadback->IsReady())
        {
            if (const uint32* Data = static_cast<const uint32*>(SpeedReadback->Lock(2 * sizeof(uint32))))
            {
                float SpeedSq = 0.f;
                FMemory::Memcpy(&SpeedSq, Data, sizeof(float));
                Stats->MaxSpeed = FMath::Sqrt(FMath::Max(SpeedSq, 0.f));
                // B-061: mean speed = speed sum / alive count (the alive count of a nearby frame is close enough).
                const int32 Alive = Stats->AliveParticles.load(std::memory_order_relaxed);
                if (Alive > 0)
                {
                    Stats->MeanSpeed = float(double(Data[1]) / (double(SpeedSumScale) * double(Alive)));
                }
                else if (Alive == 0)
                {
                    Stats->MeanSpeed = 0.f;
                }
            }
            SpeedReadback->Unlock();
            bSpeedReadbackPending = false;
        }
        if (!bSpeedReadbackPending)
        {
            AddEnqueueCopyPass(GraphBuilder, SpeedReadback.Get(), MaxSpeedRef, 2 * sizeof(uint32));
            bSpeedReadbackPending = true;
        }
    }
}

void FParticleBuffers::BuildSpatialLookup(FRDGBuilder& GraphBuilder, FGlobalShaderMap* GlobalShaderMap, const FFluidMathParams& FluidMath, FRDGBufferRef ParticleCellsRef, bool bCompact)
{
    // Counting sort on the fixed-size key table (one key per pool slot, same hash + key as before). Replaces the
    // bitonic merge sort (171 dispatches at 262144 particles). See CountingSort.usf.
    RDG_EVENT_SCOPE(GraphBuilder, "Atlas SpatialLookup");
    RDG_GPU_STAT_SCOPE(GraphBuilder, AtlasSimSort);

    // 1. Count particles per key (SpatialOffsets doubles as the counter table; its end entry stays 0). B-040: removed
    //    particles (sink / open face) are counted under the dead key = ParticleCapacity.
    AddClearUAVPass(GraphBuilder, FluidMath.SpatialOffsets, 0u);
    FluidMathDispatch::UpdateSpatialLookup(GraphBuilder, GlobalShaderMap, FluidMath);
    // 2. Counts -> start index of every key. The dead key's start (entry ParticleCapacity) becomes the number of alive
    //    particles, the end entry the number before the removal (B-039/B-040).
    FluidMathDispatch::ScanExclusive(GraphBuilder, GlobalShaderMap, SpatialOffsetsRef, FluidMath.ParticleCapacity + 2);
    // 3. Particles -> key order, into the other half of the double-buffered particle state, then swap
    //    the halves (B-039: no copy back). All per-particle state moves together. Only alive particles are touched; the
    //    removed ones are dropped (B-040), so the alive particles are packed into [0, new alive count).
    FFluidReorderParams Reorder;
    Reorder.SrcPositions = GraphBuilder.CreateSRV(PositionsRef);
    Reorder.SrcPredictedPositions = GraphBuilder.CreateSRV(PredictedPositionsRef);
    Reorder.SrcVelocities = GraphBuilder.CreateSRV(VelocitiesRef);
    Reorder.SrcParticleCells = GraphBuilder.CreateSRV(ParticleCellsRef);
    Reorder.SrcSpatialOffsets = GraphBuilder.CreateSRV(SpatialOffsetsRef);
    Reorder.SortedPositions = GraphBuilder.CreateUAV(PositionsRefs[CurrentPositions ^ 1u]);
    Reorder.SortedPredictedPositions = GraphBuilder.CreateUAV(PredictedPositionsRefs[CurrentPredictedPositions ^ 1u]);
    Reorder.SortedVelocities = GraphBuilder.CreateUAV(VelocitiesRefs[CurrentVelocities ^ 1u]);
    Reorder.ParticleCapacity = FluidMath.ParticleCapacity;
    Reorder.ParticleCount = FluidMath.ParticleCount;
    Reorder.IndirectArgs = FluidMath.IndirectArgs;
    FluidMathDispatch::ReorderParticles(GraphBuilder, GlobalShaderMap, Reorder);
    SwapParticleBuffers(true, true, true);

    // 4. B-040: the alive count (and the indirect arguments of every later pass) = start of the dead key. Only when this
    //    step can remove particles; otherwise it equals the current count anyway.
    if (bCompact)
    {
        FFluidCompactCountParams Compact;
        Compact.SrcSpatialOffsets = Reorder.SrcSpatialOffsets;
        Compact.RWParticleCount = GraphBuilder.CreateUAV(ParticleCountRef);
        Compact.RWIndirectArgs = GraphBuilder.CreateUAV(IndirectArgsRef, PF_R32_UINT);
        Compact.ParticleCapacity = FluidMath.ParticleCapacity;
        FluidMathDispatch::CompactParticleCount(GraphBuilder, GlobalShaderMap, Compact);
    }
}

void FParticleBuffers::UpdateDensityMap(FRDGBuilder& GraphBuilder, FGlobalShaderMap* GlobalShaderMap, double WorldTimeSeconds, FRDGTextureRef& OutDensityMap,
    FRDGBufferRef& OutFluidRegion, FRDGTextureRef& OutHeatMap, FRDGTextureRef& OutFlowMap)
{
    const uint32 Resolution = FMath::Clamp<uint32>(GPUSettings.DensityMapResolution, 16, 256);
    const FIntVector Dims = AtlasDensityMapDims(Resolution, GPUSettings.LocalExtent);
    const FUintVector3 MapSize(Dims.X, Dims.Y, Dims.Z);
    // Local units per texel (the largest axis; the texels are (nearly) cubes).
    const FVector3f BoxSize = GPUSettings.LocalExtent * 2.f;
    const float TexelSize = FMath::Max3(BoxSize.X / Dims.X, BoxSize.Y / Dims.Y, BoxSize.Z / Dims.Z);

    FDensityMapKey Key;
    Key.SimulationVersion = SimulationVersion;
    Key.Resolution = Resolution;
    Key.ParticleCapacity = GPUSettings.ParticleCapacity;
    Key.SmoothingRadius = GPUSettings.SmoothingRadius;
    Key.SurfaceSmoothing = GPUSettings.SurfaceSmoothing;
    Key.LocalExtent = GPUSettings.LocalExtent;
    // B-048: only the Emissive (lava) and Metal (B-053: oxide skin on resting metal) shading models use the heat map.
    Key.bHeat = GPUSettings.ShadingModel == 2u || GPUSettings.ShadingModel == 3u;
    // B-058: the flow map, for Flow Ripples on the non-Emissive shading models.
    Key.bFlow = GPUSettings.ShadingModel != 2u && GPUSettings.FlowRipples > 0.f;
    Key.OpenFaces = GPUSettings.OpenFaces; // B-055: the wall correction depends on it
    Key.SurfaceThreshold = AtlasRenderLook::SurfaceFill / FMath::Max(GPUSettings.DensityMultiplier, 1e-6f);
    Key.RenderRadius = AtlasRenderRadius(GPUSettings, TexelSize);

    bool bRebuild = !(Key == DensityMapKey);
    if (!DensityMap.IsValid() || !FluidRegion.IsValid() || DensityMapDims != Dims)
    {
        // Half float: the SPH density is unbounded and small (often < 0.1), an 8-bit UNORM texture
        // quantises it into visible terraces and clamps it at 1.
        const FRDGTextureDesc Desc = FRDGTextureDesc::Create3D(
            Dims, PF_R16F, FClearValueBinding::Black,
            TexCreate_ShaderResource | TexCreate_UAV);
        OutDensityMap = GraphBuilder.CreateTexture(Desc, TEXT("Atlas DensityMap"));
        DensityMap = GraphBuilder.ConvertToExternalTexture(OutDensityMap);

        OutFluidRegion = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), 6), TEXT("Atlas FluidRegion"));
        FluidRegion = GraphBuilder.ConvertToExternalBuffer(OutFluidRegion);

        DensityMapDims = Dims;
        bRebuild = true;
    }
    else
    {
        // Persistent resources: registered with every graph that uses them (RDG dedupes within one graph).
        OutDensityMap = GraphBuilder.RegisterExternalTexture(DensityMap);
        OutFluidRegion = GraphBuilder.RegisterExternalBuffer(FluidRegion);
    }

    // B-048 heat map: same size as the density map, persistent, starts cold (crust). Released when not Emissive / Metal.
    bool bClearHeat = false;
    if (!Key.bHeat)
    {
        HeatMap.SafeRelease();
        LastHeatTime = -1.0;
        OutHeatMap = GSystemTextures.GetVolumetricBlackDummy(GraphBuilder);
    }
    else if (!HeatMap.IsValid() || HeatMap->GetDesc().GetSize() != Dims)
    {
        // R32F: read-modify-write in one pass (typed UAV loads of R32_FLOAT are supported everywhere).
        const FRDGTextureDesc Desc = FRDGTextureDesc::Create3D(Dims, PF_R32_FLOAT, FClearValueBinding::Black,
            TexCreate_ShaderResource | TexCreate_UAV);
        OutHeatMap = GraphBuilder.CreateTexture(Desc, TEXT("Atlas HeatMap"));
        HeatMap = GraphBuilder.ConvertToExternalTexture(OutHeatMap);
        LastHeatTime = -1.0;
        bClearHeat = true;
        bRebuild = true;
    }
    else
    {
        OutHeatMap = GraphBuilder.RegisterExternalTexture(HeatMap);
    }
    if (bClearHeat)
    {
        AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(FRDGTextureUAVDesc(OutHeatMap)), 0.f);
    }

    // B-058 flow map: half the density map's resolution per axis (the velocity field is smooth), written completely by
    // every rebuild. Released when not used.
    const FIntVector FlowDims((Dims.X + 1) / 2, (Dims.Y + 1) / 2, (Dims.Z + 1) / 2);
    if (!Key.bFlow)
    {
        FlowMap.SafeRelease();
        OutFlowMap = GSystemTextures.GetVolumetricBlackDummy(GraphBuilder);
    }
    else if (!FlowMap.IsValid() || FlowMap->GetDesc().GetSize() != FlowDims)
    {
        const FRDGTextureDesc Desc = FRDGTextureDesc::Create3D(FlowDims, PF_FloatRGBA, FClearValueBinding::Black,
            TexCreate_ShaderResource | TexCreate_UAV);
        OutFlowMap = GraphBuilder.CreateTexture(Desc, TEXT("Atlas FlowMap"));
        FlowMap = GraphBuilder.ConvertToExternalTexture(OutFlowMap);
        bRebuild = true;
    }
    else
    {
        OutFlowMap = GraphBuilder.RegisterExternalTexture(FlowMap);
    }

    // B-031: the particles have not moved since the last build (no simulation step, or another view of this frame).
    if (!bRebuild) return;
    DensityMapKey = Key;
    PublishGPUMemory(); // B-060: the maps may have been (re)created above

    // B-048: time since the last heat update. The heat only changes when the particles moved (a rebuild), so a paused
    // simulation keeps its crust as it is.
    float HeatDeltaTime = 0.f;
    if (Key.bHeat)
    {
        HeatDeltaTime = LastHeatTime >= 0.0 ? float(FMath::Clamp(WorldTimeSeconds - LastHeatTime, 0.0, AtlasRenderLook::HeatMaxDeltaTime)) : 0.f;
        LastHeatTime = WorldTimeSeconds;
    }

    RDG_EVENT_SCOPE(GraphBuilder, "Atlas DensityMap %dx%dx%d", Dims.X, Dims.Y, Dims.Z);
    RDG_GPU_STAT_SCOPE(GraphBuilder, AtlasRenderDensityMap); // B-060
    const FUintVector3 PrepBrickCount(FMath::DivideAndRoundUp(MapSize.X, AtlasRenderPrepBrickSize), FMath::DivideAndRoundUp(MapSize.Y, AtlasRenderPrepBrickSize),
        FMath::DivideAndRoundUp(MapSize.Z, AtlasRenderPrepBrickSize));
    const FUintVector3 RegionBrickCount(FMath::DivideAndRoundUp(MapSize.X, AtlasRegionBrickSize), FMath::DivideAndRoundUp(MapSize.Y, AtlasRegionBrickSize),
        FMath::DivideAndRoundUp(MapSize.Z, AtlasRegionBrickSize));

    const float RenderRadius = Key.RenderRadius;

    // 1. Flag the RenderPrep bricks some particle reaches.
    FRDGBufferRef OccupancyRef = GraphBuilder.CreateBuffer(
        FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), PrepBrickCount.X * PrepBrickCount.Y * PrepBrickCount.Z), TEXT("Atlas DensityBrickOccupancy"));
    FRDGBufferUAVRef OccupancyUAV = GraphBuilder.CreateUAV(OccupancyRef);
    AddClearUAVPass(GraphBuilder, OccupancyUAV, 0u);
    {
        FRenderBrickMarkParams Mark;
        Mark.FluidBounds = UBFluidBounds;
        Mark.PredictedPositions = GraphBuilder.CreateSRV(PredictedPositionsRef);
        Mark.ParticleCount = GraphBuilder.CreateSRV(ParticleCountRef);
        Mark.IndirectArgs = IndirectArgsRef;
        Mark.SmoothingRadius = RenderRadius; // reach of one particle into the density map
        Mark.DensityMapSize = MapSize;
        Mark.BrickCount = PrepBrickCount;
        Mark.RWBrickOccupancy = OccupancyUAV;
        RenderDispatch::MarkDensityBricks(GraphBuilder, GlobalShaderMap, Mark);
    }

    // Gaussian blur of the density field (separable, X -> Y -> Z). SurfaceSmoothing is in local units.
    const float SigmaTexels = GPUSettings.SurfaceSmoothing / FMath::Max(TexelSize, UE_KINDA_SMALL_NUMBER);
    const int32 BlurRadius = FMath::Min(FMath::CeilToInt(SigmaTexels * 2.f), 12);
    const bool bBlur = SigmaTexels > 0.25f && BlurRadius > 0;

    // 2. Gather the density at every texel. With the blur, into a temporary texture: the blur passes ping-pong so the
    //    last one (Z) writes the persistent density map.
    FRDGTextureRef Raw = bBlur ? GraphBuilder.CreateTexture(OutDensityMap->Desc, TEXT("Atlas DensityMap Raw")) : OutDensityMap;
    {
        FRenderPrepParams RenderPrep;
        RenderPrep.PredictedPositions = GraphBuilder.CreateSRV(PredictedPositionsRef);
        RenderPrep.SpatialOffsets = GraphBuilder.CreateSRV(SpatialOffsetsRef);
        RenderPrep.BrickOccupancy = GraphBuilder.CreateSRV(OccupancyRef);
        RenderPrep.ParticleCapacity = GPUSettings.ParticleCapacity;
        // Same radius as the simulation's spatial grid (Settings.SmoothingRadius), so the hash lookup matches.
        RenderPrep.SmoothingRadius = GPUSettings.SmoothingRadius;
        RenderPrep.RenderRadius = RenderRadius;
        RenderPrep.BrickCount = PrepBrickCount;
        RenderPrep.FluidBounds = UBFluidBounds;
        RenderPrep.FluidVolume = UBFluidVolume;
        RenderPrep.DensityMap = GraphBuilder.CreateUAV(FRDGTextureUAVDesc(Raw));
        RenderPrep.DensityMapSize = MapSize;
        RenderPrep.OpenFaces = GPUSettings.OpenFaces; // B-055: closed walls mirror the liquid, open faces do not
        if (Key.bHeat)
        {
            // B-048: the current velocity half is in the same (sorted) order as PredictedPositions.
            RenderPrep.Velocities = GraphBuilder.CreateSRV(VelocitiesRef);
            RenderPrep.HeatMap = GraphBuilder.CreateUAV(FRDGTextureUAVDesc(OutHeatMap));
            const float H = GPUSettings.SmoothingRadius;
            RenderPrep.HeatSpeedRange = FVector2f(AtlasRenderLook::HeatSlowSpeed * H, AtlasRenderLook::HeatFastSpeed * H);
            RenderPrep.HeatDeltaTime = HeatDeltaTime;
            RenderPrep.HeatRiseTime = AtlasRenderLook::HeatRiseTime;
            RenderPrep.HeatCoolTime = AtlasRenderLook::HeatCoolTime;
        }
        RenderDispatch::GenerateDensityMap(GraphBuilder, GlobalShaderMap, RenderPrep, Key.bHeat);
    }

    // 2b. B-058: the flow map (mean particle velocity, half resolution) for the flow ripples.
    if (Key.bFlow)
    {
        FRenderFlowParams Flow;
        Flow.FluidBounds = UBFluidBounds;
        Flow.PredictedPositions = GraphBuilder.CreateSRV(PredictedPositionsRef);
        Flow.Velocities = GraphBuilder.CreateSRV(VelocitiesRef); // same (sorted) order as PredictedPositions
        Flow.SpatialOffsets = GraphBuilder.CreateSRV(SpatialOffsetsRef);
        Flow.BrickOccupancy = GraphBuilder.CreateSRV(OccupancyRef);
        Flow.ParticleCapacity = GPUSettings.ParticleCapacity;
        Flow.SmoothingRadius = GPUSettings.SmoothingRadius;
        Flow.RenderRadius = RenderRadius;
        Flow.BrickCount = PrepBrickCount;
        Flow.DensityMapSize = MapSize;
        Flow.FlowMap = GraphBuilder.CreateUAV(FRDGTextureUAVDesc(OutFlowMap));
        Flow.FlowMapSize = FUintVector3(OutFlowMap->Desc.GetSize());
        Flow.FlowDensity = GraphBuilder.CreateSRV(FRDGTextureSRVDesc(Raw));
        Flow.FlowSurfaceThreshold = Key.SurfaceThreshold;
        RenderDispatch::GenerateFlowMap(GraphBuilder, GlobalShaderMap, Flow);
    }

    // 3. Smooth: Raw -> DensityMap -> Raw -> DensityMap.
    if (bBlur)
    {
        const FIntVector Axes[3] = { FIntVector(1, 0, 0), FIntVector(0, 1, 0), FIntVector(0, 0, 1) };
        FRDGTextureRef Src = Raw;
        FRDGTextureRef Dst = OutDensityMap;
        for (const FIntVector& Axis : Axes)
        {
            FDensityBlurParams Blur;
            Blur.SourceDensity = GraphBuilder.CreateSRV(FRDGTextureSRVDesc(Src));
            Blur.DensityMap = GraphBuilder.CreateUAV(FRDGTextureUAVDesc(Dst));
            Blur.DensityMapSize = MapSize;
            Blur.BlurAxis = Axis;
            Blur.BlurRadius = BlurRadius;
            Blur.BlurSigma = SigmaTexels;
            RenderDispatch::BlurDensityMap(GraphBuilder, GlobalShaderMap, Blur);
            Swap(Src, Dst);
        }
        check(Src == OutDensityMap); // odd number of passes: the result is in the persistent texture
    }

    // 4. The part of the box that holds fluid, for the raymarch's empty-space skipping.
    {
        FRDGBufferUAVRef RegionUAV = GraphBuilder.CreateUAV(OutFluidRegion);
        AddClearUAVPass(GraphBuilder, RegionUAV, 0u);
        FFluidRegionParams Region;
        Region.SourceDensity = GraphBuilder.CreateSRV(FRDGTextureSRVDesc(OutDensityMap));
        Region.RWFluidRegion = RegionUAV;
        Region.DensityMapSize = MapSize;
        Region.RegionBrickCount = RegionBrickCount;
        Region.SurfaceThreshold = Key.SurfaceThreshold;
        RenderDispatch::BuildFluidRegion(GraphBuilder, GlobalShaderMap, Region);
    }
}

bool FParticleBuffers::GetScreenRect(const FViewInfo& View, FIntRect& OutRect) const
{
    const FIntRect ViewRect = View.ViewRect;
    OutRect = ViewRect;
    if (ViewRect.Area() <= 0) return false;

    const FMatrix ViewProj = View.ViewMatrices.GetViewProjectionMatrix();
    const FMatrix LocalToWorld(GPUSettings.LocalToWorld);
    const FVector E(GPUSettings.LocalExtent);

    // B-061: frustum culling of the (rotated, scaled) box by its world bounding box, also for boxes behind the camera or
    // beside the view (the projected rectangle below cannot tell those when a corner is behind the camera plane). A culled
    // volume costs nothing on the GPU: no density map rebuild, no raymarch.
    FVector Corners[8];
    FBox WorldBox(ForceInit);
    for (int32 Corner = 0; Corner < 8; Corner++)
    {
        const FVector Local((Corner & 1) ? E.X : -E.X, (Corner & 2) ? E.Y : -E.Y, (Corner & 4) ? E.Z : -E.Z);
        Corners[Corner] = LocalToWorld.TransformPosition(Local);
        WorldBox += Corners[Corner];
    }
    if (!View.ViewFrustum.IntersectBox(WorldBox.GetCenter(), WorldBox.GetExtent())) return false;

    FVector2D NdcMin(UE_BIG_NUMBER, UE_BIG_NUMBER);
    FVector2D NdcMax(-UE_BIG_NUMBER, -UE_BIG_NUMBER);
    for (int32 Corner = 0; Corner < 8; Corner++)
    {
        const FVector4 Clip = ViewProj.TransformFVector4(FVector4(Corners[Corner], 1.0));
        // A corner behind (or at) the camera plane: the camera is inside or right next to the box. Use the whole view.
        if (Clip.W <= UE_KINDA_SMALL_NUMBER) return true;
        const FVector2D Ndc(Clip.X / Clip.W, Clip.Y / Clip.W);
        NdcMin = FVector2D(FMath::Min(NdcMin.X, Ndc.X), FMath::Min(NdcMin.Y, Ndc.Y));
        NdcMax = FVector2D(FMath::Max(NdcMax.X, Ndc.X), FMath::Max(NdcMax.Y, Ndc.Y));
    }
    if (NdcMax.X < -1.0 || NdcMin.X > 1.0 || NdcMax.Y < -1.0 || NdcMin.Y > 1.0) return false;

    // NDC -> buffer pixels (Y down). 2 pixels margin for TAA jitter and rounding.
    const int32 Margin = 2;
    const int32 X0 = ViewRect.Min.X + FMath::FloorToInt32((NdcMin.X * 0.5 + 0.5) * ViewRect.Width()) - Margin;
    const int32 X1 = ViewRect.Min.X + FMath::CeilToInt32((NdcMax.X * 0.5 + 0.5) * ViewRect.Width()) + Margin;
    const int32 Y0 = ViewRect.Min.Y + FMath::FloorToInt32((0.5 - NdcMax.Y * 0.5) * ViewRect.Height()) - Margin;
    const int32 Y1 = ViewRect.Min.Y + FMath::CeilToInt32((0.5 - NdcMin.Y * 0.5) * ViewRect.Height()) + Margin;
    OutRect = FIntRect(
        FMath::Clamp(X0, ViewRect.Min.X, ViewRect.Max.X), FMath::Clamp(Y0, ViewRect.Min.Y, ViewRect.Max.Y),
        FMath::Clamp(X1, ViewRect.Min.X, ViewRect.Max.X), FMath::Clamp(Y1, ViewRect.Min.Y, ViewRect.Max.Y));
    return OutRect.Width() > 0 && OutRect.Height() > 0;
}

double FParticleBuffers::GetViewDistance(const FVector& ViewOrigin) const
{
    const FVector E(GPUSettings.LocalExtent);
    const FVector Local = FMatrix(GPUSettings.WorldToLocal).TransformPosition(ViewOrigin);
    const FVector Nearest = Local.BoundToBox(-E, E);
    return FVector::Dist(FMatrix(GPUSettings.LocalToWorld).TransformPosition(Nearest), ViewOrigin);
}

void FParticleBuffers::DispatchFluidRender(FRDGBuilder& GraphBuilder, FGlobalShaderMap* GlobalShaderMap, FRDGTexture* SceneColor, FRDGTexture* SceneDepth,
    FRDGTexture* FluidDepthIn, FRDGTexture* FluidDepthOut, const FSceneView& InView, const FIntRect& PixelRect, const FAtlasRenderQuality& Quality)
{
    if(!bInitialized) return;
    if (PixelRect.Width() <= 0 || PixelRect.Height() <= 0) return;

    // Normally already done by the simulation step of this graph (no-op then); uniform buffers come from it.
    Register(GraphBuilder);

    RDG_EVENT_SCOPE(GraphBuilder, "Atlas Volume (pool %u)", GPUSettings.ParticleCapacity);

    // Density map + fluid region (rebuilt only when the particles moved, B-031).
    FRDGTextureRef DensityMapRef = nullptr;
    FRDGBufferRef FluidRegionRef = nullptr;
    FRDGTextureRef HeatMapRef = nullptr;
    FRDGTextureRef FlowMapRef = nullptr;
    const double WorldTime = InView.Family ? double(InView.Family->Time.GetWorldTimeSeconds()) : 0.0;
    UpdateDensityMap(GraphBuilder, GlobalShaderMap, WorldTime, DensityMapRef, FluidRegionRef, HeatMapRef, FlowMapRef);

    // Render
    FFluidMarchParams FluidParams;
    FRDGTextureDesc OutputDesc {};
    OutputDesc = SceneColor->Desc;
    OutputDesc.Reset();
    OutputDesc.Flags |= TexCreate_UAV;
    OutputDesc.Flags &= ~(TexCreate_RenderTargetable | TexCreate_FastVRAM);
    const FLinearColor ClearColor(0., 0., 0., 0.);
    OutputDesc.ClearValue = FClearValueBinding(ClearColor);
    const FRDGTextureRef OutputTexture = GraphBuilder.CreateTexture(OutputDesc, TEXT("Atlas Output"));
    FluidParams.Target = GraphBuilder.CreateUAV(FRDGTextureUAVDesc(OutputTexture));

    FluidParams.DensityMap = GraphBuilder.CreateSRV(FRDGTextureSRVDesc(DensityMapRef));
    FluidParams.DensityMapSize = FUintVector3(DensityMapRef->Desc.GetSize());
    FluidParams.FluidRegion = GraphBuilder.CreateSRV(FluidRegionRef);
    FluidParams.RegionBrickCount = FUintVector3(FMath::DivideAndRoundUp(FluidParams.DensityMapSize.X, AtlasRegionBrickSize),
        FMath::DivideAndRoundUp(FluidParams.DensityMapSize.Y, AtlasRegionBrickSize), FMath::DivideAndRoundUp(FluidParams.DensityMapSize.Z, AtlasRegionBrickSize));
    FluidParams.SurfaceThreshold = AtlasRenderLook::SurfaceFill / FMath::Max(GPUSettings.DensityMultiplier, 1e-6f);
    FluidParams.HeatMap = GraphBuilder.CreateSRV(FRDGTextureSRVDesc(HeatMapRef));
    FluidParams.FluidVolume = UBFluidVolume;
    FluidParams.FluidBounds = UBFluidBounds;
    FluidParams.Enviroment = UBFluidEnvironment;
    FluidParams.SceneColor = SceneColor;
    FluidParams.InputSceneDepth = SceneDepth;
    FluidParams.FluidDepthIn = FluidDepthIn ? FluidDepthIn : SceneDepth;
    FluidParams.FluidDepthOut = FluidDepthOut ? GraphBuilder.CreateUAV(FRDGTextureUAVDesc(FluidDepthOut)) : nullptr;
    FluidParams.DispatchMin = PixelRect.Min;
    FluidParams.DispatchMax = PixelRect.Max;
    FluidParams.View = InView.ViewUniformBuffer;
    // B-036 material look.
    FluidParams.ShadingModel = GPUSettings.ShadingModel;
    FluidParams.Roughness = GPUSettings.Roughness;
    FluidParams.ScatteringColor = GPUSettings.ScatteringColor;
    FluidParams.EmissiveColor = GPUSettings.EmissiveColor;
    FluidParams.EmissiveIntensity = GPUSettings.EmissiveIntensity;
    FluidParams.EmissiveExposureIndependence = GPUSettings.EmissiveExposureIndependence;
    FluidParams.CrustAmount = GPUSettings.CrustAmount;
    FluidParams.CrustScale = GPUSettings.CrustScale;
    FluidParams.CrustColor = GPUSettings.CrustColor;
    FluidParams.FlowSpeed = GPUSettings.FlowSpeed;
    FluidParams.MetalReflectance = GPUSettings.MetalReflectance; // B-053
    FluidParams.Iridescence = GPUSettings.Iridescence;
    // B-038 surface waves: in the plane at right angles to gravity (local space), so a rotated volume still gets level
    // waves. Tangent = local X projected onto that plane (local Y if X is nearly vertical). Dispersion uses |gravity|.
    {
        const float GravitySize = GPUSettings.GravityLocal.Size();
        const FVector3f Up = GravitySize > UE_KINDA_SMALL_NUMBER ? -GPUSettings.GravityLocal / GravitySize : FVector3f(0.f, 0.f, 1.f);
        FVector3f Tangent = FVector3f(1.f, 0.f, 0.f) - Up * Up.X;
        if (Tangent.SizeSquared() < 0.01f) Tangent = FVector3f(0.f, 1.f, 0.f) - Up * Up.Y;
        Tangent.Normalize();
        FluidParams.WavesEnabled = GPUSettings.bWaves && GPUSettings.ShadingModel != 2u ? 1u : 0u;
        FluidParams.WaveAmplitude = GPUSettings.WaveAmplitude;
        FluidParams.WaveLength = GPUSettings.WaveLength;
        FluidParams.WaveSpeed = GPUSettings.WaveSpeed;
        FluidParams.WaveDirection = FVector2f(FMath::Cos(GPUSettings.WaveDirection), FMath::Sin(GPUSettings.WaveDirection));
        FluidParams.WaveChoppiness = GPUSettings.WaveChoppiness;
        FluidParams.WaveGravity = GravitySize > UE_KINDA_SMALL_NUMBER ? GravitySize : 98.1f;
        FluidParams.WaveUp = Up;
        FluidParams.WaveTangent = Tangent;
        FluidParams.WaveBitangent = FVector3f::CrossProduct(Up, Tangent);
        FluidParams.OpenFaces = GPUSettings.OpenFaces;
    }
    // B-058 flow ripples (the flow map is a black dummy when they are off: FlowRipples is 0 then).
    {
        const bool bFlow = GPUSettings.ShadingModel != 2u && GPUSettings.FlowRipples > 0.f;
        const float H = GPUSettings.SmoothingRadius;
        FluidParams.FlowRipples = bFlow ? GPUSettings.FlowRipples : 0.f;
        FluidParams.FlowRippleSize = GPUSettings.FlowRippleSize;
        FluidParams.FlowSpeedRange = FVector2f(AtlasRenderLook::FlowSlowSpeed * H, AtlasRenderLook::FlowFastSpeed * H);
        FluidParams.FlowMap = GraphBuilder.CreateSRV(FRDGTextureSRVDesc(FlowMapRef));
    }

    // B-064 render quality: step budget, adaptive step (pixel footprint), march resolution.
    const int32 Downsample = FMath::Clamp(Quality.Downsample, 1, 4);
    FluidParams.MaxMarchSteps = FMath::Max<uint32>(Quality.MaxSteps, 16u);
    FluidParams.PixelStepScale = InView.IsPerspectiveProjection() ? Quality.PixelStepScale : 0.f;
    {
        // Radians per marched pixel: 2 tan(fov_y / 2) / view height (tan(fov_y / 2) = 1 / Projection[1][1]).
        const FIntRect ViewRect = static_cast<const FViewInfo&>(InView).ViewRect;
        const double ProjY = FMath::Abs(InView.ViewMatrices.GetProjectionMatrix().M[1][1]);
        FluidParams.PixelAngle = ProjY > UE_SMALL_NUMBER && ViewRect.Height() > 0 ? float(2.0 / (ProjY * ViewRect.Height())) * Downsample : 0.f;
    }
    FluidParams.Downsample = Downsample;
    // Jitter the marched pixel inside its block only when a temporal AA accumulates it (else it would flicker).
    const bool bTemporalAA = InView.AntiAliasingMethod == AAM_TemporalAA || InView.AntiAliasingMethod == AAM_TSR;
    FluidParams.SampleOffset = AtlasRenderQuality::GetSampleOffset(Downsample, Quality.bTemporalJitter && bTemporalAA, InView.Family ? InView.Family->FrameNumber : 0u);
    const FIntPoint LowResSize(FMath::DivideAndRoundUp(PixelRect.Width(), Downsample), FMath::DivideAndRoundUp(PixelRect.Height(), Downsample));
    FluidParams.LowResSize = FUintVector2(LowResSize.X, LowResSize.Y);

    RDG_GPU_STAT_SCOPE(GraphBuilder, AtlasRenderMarch); // B-060: raymarch + copy back
    if (Downsample > 1)
    {
        // B-064: march one pixel per block into small textures, then upsample into OutputTexture (and the depth chain).
        FRDGTextureRef LowColor = GraphBuilder.CreateTexture(FRDGTextureDesc::Create2D(LowResSize, PF_FloatRGBA, FClearValueBinding::None,
            TexCreate_ShaderResource | TexCreate_UAV), TEXT("Atlas LowResColor"));
        FRDGTextureRef LowDepth = GraphBuilder.CreateTexture(FRDGTextureDesc::Create2D(LowResSize, PF_G32R32F, FClearValueBinding::None,
            TexCreate_ShaderResource | TexCreate_UAV), TEXT("Atlas LowResDepth"));
        FluidParams.Target = nullptr;
        FluidParams.FluidDepthOut = nullptr;
        FluidParams.LowColor = GraphBuilder.CreateUAV(FRDGTextureUAVDesc(LowColor));
        FluidParams.LowDepth = GraphBuilder.CreateUAV(FRDGTextureUAVDesc(LowDepth));
        RenderDispatch::Raymarch(GraphBuilder, GlobalShaderMap, FluidParams, false, true);

        FFluidUpsampleParams Upsample;
        Upsample.View = InView.ViewUniformBuffer;
        Upsample.SceneColor = SceneColor;
        Upsample.FluidDepthIn = FluidParams.FluidDepthIn;
        Upsample.LowColorIn = LowColor;
        Upsample.LowDepthIn = LowDepth;
        Upsample.Target = GraphBuilder.CreateUAV(FRDGTextureUAVDesc(OutputTexture));
        Upsample.FluidDepthOut = FluidDepthOut ? GraphBuilder.CreateUAV(FRDGTextureUAVDesc(FluidDepthOut)) : nullptr;
        Upsample.DispatchMin = PixelRect.Min;
        Upsample.DispatchMax = PixelRect.Max;
        Upsample.Downsample = Downsample;
        Upsample.SampleOffset = FluidParams.SampleOffset;
        Upsample.LowResSize = FluidParams.LowResSize;
        RenderDispatch::Upsample(GraphBuilder, GlobalShaderMap, Upsample, FluidDepthOut != nullptr);
    }
    else
    {
        RenderDispatch::Raymarch(GraphBuilder, GlobalShaderMap, FluidParams, FluidDepthOut != nullptr);
    }
    // Copy back only the pixels the raymarch wrote (the volume's screen rectangle, inside this view's rect): other
    // views (split screen, several editor viewports sharing the scene textures) must not be overwritten.
    FRHICopyTextureInfo CopyInfo;
    CopyInfo.SourcePosition = FIntVector(PixelRect.Min.X, PixelRect.Min.Y, 0);
    CopyInfo.DestPosition = CopyInfo.SourcePosition;
    CopyInfo.Size = FIntVector(PixelRect.Width(), PixelRect.Height(), 1);
    AddCopyTexturePass(GraphBuilder, OutputTexture, SceneColor, CopyInfo);
}
