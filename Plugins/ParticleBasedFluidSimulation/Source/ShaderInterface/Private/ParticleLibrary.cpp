#include "ParticleLibrary.h"
#include "Shaders.h"

#include "CoreMinimal.h"
#include "RHI.h"
#include "GlobalShader.h"
#include "RenderGraphUtils.h"
#include "RenderGraphResources.h"
#include "RenderTargetPool.h"
#include "SceneRendering.h" // FViewInfo (Renderer/Private include path is set in the Build.cs)
#include "ProfilingDebugging/RealtimeGPUProfiler.h"

// Shows up in "stat gpu" (and CSV profiles) as AtlasSimulation: all simulation passes of all volumes, all substeps.
DECLARE_GPU_STAT(AtlasSimulation);

bool FParticleBuffers::Initialize_RenderThread(FRHICommandListImmediate& RHICmdList, FParticleBuffersInitData&& InitData)
{
    check(IsInRenderingThread());
    if (InitData.Positions.IsEmpty())
    {
        UE_LOG(LogTemp, Warning, TEXT("Atlas: No particles to upload, GPU buffers not created"));
        return false;
    }
    const TArray<FVector3f>& InitialPositions = InitData.Positions;
    TArray<FVector3f>& InitialVelocities = InitData.Velocities;
    InitialVelocities.SetNumZeroed(InitialPositions.Num()); // same size as the positions in any case

    OwnerScene = InitData.OwnerScene;
    // Size from the uploaded particles (not NumParticlesX*Y*Z, which can change after the particles were made).
    NumAllocatedParticles = InitialPositions.Num();
    GPUSettings = MoveTemp(InitData.Settings);
    GPUSettings.NumParticles = NumAllocatedParticles;
    GPUSettings.DeltaTime = 0.f;
    GPUSettings.NumSubsteps = 0;
    LookupSmoothingRadius = -1.f;

    FRDGBuilder GraphBuilder(RHICmdList);

    // Create External Particle Buffers | make them persistent :3
    // (The density map is created on first use by GetOrCreateDensityMap.)
    // Note: RDG names must be string literals (they are stored as pointers, not copied).
    const FRDGBufferDesc Float3Desc  = FRDGBufferDesc::CreateStructuredDesc(sizeof(FVector3f),    NumAllocatedParticles);
    const FRDGBufferDesc FloatDesc   = FRDGBufferDesc::CreateStructuredDesc(sizeof(float),        NumAllocatedParticles);
    const FRDGBufferDesc IndicesDesc = FRDGBufferDesc::CreateStructuredDesc(sizeof(FUintVector3), NumAllocatedParticles);
    const FRDGBufferDesc OffsetsDesc = FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32),       NumAllocatedParticles);

    PositionsRef            = GraphBuilder.CreateBuffer(Float3Desc,  TEXT("Atlas Positions"));
    PredictedPositionsRef   = GraphBuilder.CreateBuffer(Float3Desc,  TEXT("Atlas PredictedPositions"));
    VelocitiesRef           = GraphBuilder.CreateBuffer(Float3Desc,  TEXT("Atlas Velocities"));
    DensitiesRef            = GraphBuilder.CreateBuffer(FloatDesc,   TEXT("Atlas Densities"));
    NearDensitiesRef        = GraphBuilder.CreateBuffer(FloatDesc,   TEXT("Atlas NearDensities"));
    SpatialIndicesRef       = GraphBuilder.CreateBuffer(IndicesDesc, TEXT("Atlas SpatialIndices"));
    SpatialOffsetsRef       = GraphBuilder.CreateBuffer(OffsetsDesc, TEXT("Atlas SpatialOffsets"));

    Positions             = GraphBuilder.ConvertToExternalBuffer(PositionsRef);
    PredictedPositions    = GraphBuilder.ConvertToExternalBuffer(PredictedPositionsRef);
    Velocities            = GraphBuilder.ConvertToExternalBuffer(VelocitiesRef);
    Densities             = GraphBuilder.ConvertToExternalBuffer(DensitiesRef);
    NearDensities         = GraphBuilder.ConvertToExternalBuffer(NearDensitiesRef);
    SpatialIndices        = GraphBuilder.ConvertToExternalBuffer(SpatialIndicesRef);
    SpatialOffsets        = GraphBuilder.ConvertToExternalBuffer(SpatialOffsetsRef);

    // Upload Initial Values (QueueBufferUpload copies the data by default)
    TArray<float> _densities;
    TArray<FUintVector3> _spatialindicies;
    TArray<uint32> _spatialoffsets;
    _densities.SetNumZeroed(NumAllocatedParticles);
    _spatialindicies.Init(FUintVector3(uint32(-1)), NumAllocatedParticles);
    _spatialoffsets.Init(uint32(-1), NumAllocatedParticles);

    GraphBuilder.QueueBufferUpload(PositionsRef, InitialPositions.GetData(), InitialPositions.NumBytes());
    GraphBuilder.QueueBufferUpload(PredictedPositionsRef, InitialPositions.GetData(), InitialPositions.NumBytes());
    GraphBuilder.QueueBufferUpload(VelocitiesRef, InitialVelocities.GetData(), InitialVelocities.NumBytes());
    GraphBuilder.QueueBufferUpload(DensitiesRef,_densities.GetData(), _densities.NumBytes());
    GraphBuilder.QueueBufferUpload(NearDensitiesRef,_densities.GetData(), _densities.NumBytes());
    GraphBuilder.QueueBufferUpload(SpatialIndicesRef,_spatialindicies.GetData(), _spatialindicies.NumBytes());
    GraphBuilder.QueueBufferUpload(SpatialOffsetsRef,_spatialoffsets.GetData(), _spatialoffsets.NumBytes());

    // Create UBs (from the settings snapshot, never from the UObject)
    UpdateUniformBuffers(EUniformBufferUsage::UniformBuffer_MultiFrame);
    UE_LOG(LogTemp, Log, TEXT("Atlas: Volume local extent %s, %u particles"), *GPUSettings.LocalExtent.ToString(), NumAllocatedParticles);

    // Generate Spatial indices and offsets
    bInitialized = true;
    FGlobalShaderMap* GlobalShaderMap = GetGlobalShaderMap(GMaxRHIFeatureLevel);
    DispatchFluidMath(GraphBuilder, GlobalShaderMap);
    OnSimulationDispatched();

    GraphBuilder.Execute();

    // The *Ref members belonged to that graph.
    RegisteredBuilder = nullptr;
    RegisteredFrame = MAX_uint64;
    return true;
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

    PositionsRef            = GraphBuilder.RegisterExternalBuffer(Positions, TEXT("Atlas Positions"));
    PredictedPositionsRef   = GraphBuilder.RegisterExternalBuffer(PredictedPositions, TEXT("Atlas PredictedPositions"));
    VelocitiesRef           = GraphBuilder.RegisterExternalBuffer(Velocities, TEXT("Atlas Velocities"));
    DensitiesRef            = GraphBuilder.RegisterExternalBuffer(Densities, TEXT("Atlas Densities"));
    NearDensitiesRef        = GraphBuilder.RegisterExternalBuffer(NearDensities, TEXT("Atlas NearDensities"));
    SpatialIndicesRef       = GraphBuilder.RegisterExternalBuffer(SpatialIndices, TEXT("Atlas SpatialIndices"));
    SpatialOffsetsRef       = GraphBuilder.RegisterExternalBuffer(SpatialOffsets, TEXT("Atlas SpatialOffsets"));

    // This frame's uniform buffers, from the settings pushed by the game thread.
    UpdateUniformBuffers(EUniformBufferUsage::UniformBuffer_SingleFrame);
}

void FParticleBuffers::SetGPUSettings(FFluidGPUSettings&& InSettings)
{
    check(IsInRenderingThread());
    GPUSettings = MoveTemp(InSettings);
    // Buffers are sized at allocation: never dispatch more particles than were allocated.
    // Changing the particle count needs Remove + Generate.
    if (NumAllocatedParticles > 0)
    {
        GPUSettings.NumParticles = NumAllocatedParticles;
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

void FParticleBuffers::DispatchFluidMath(FRDGBuilder& GraphBuilder, FGlobalShaderMap* GlobalShaderMap)
{
    if(!bInitialized) return;

    const uint32 NumParticles = GPUSettings.NumParticles;
    if (NumParticles == 0) return;

    RDG_EVENT_SCOPE(GraphBuilder, "Atlas Simulation");
    RDG_GPU_STAT_SCOPE(GraphBuilder, AtlasSimulation);

    // Transient buffers of the counting sort / reorder (B-029). Created once per graph, shared by all substeps.
    const FRDGBufferDesc Float3Desc = FRDGBufferDesc::CreateStructuredDesc(sizeof(FVector3f), NumParticles);
    FRDGBufferRef ParticleCellsRef            = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(FUintVector3), NumParticles), TEXT("Atlas ParticleCells"));
    FRDGBufferRef SortedPositionsRef          = GraphBuilder.CreateBuffer(Float3Desc, TEXT("Atlas SortedPositions"));
    FRDGBufferRef SortedPredictedPositionsRef = GraphBuilder.CreateBuffer(Float3Desc, TEXT("Atlas SortedPredictedPositions"));
    FRDGBufferRef SortedVelocitiesRef         = GraphBuilder.CreateBuffer(Float3Desc, TEXT("Atlas SortedVelocities"));

    // Fluid Math
    FFluidMathParams FluidMath;
    FluidMath.Positions = GraphBuilder.CreateUAV(PositionsRef);
    FluidMath.PredictedPositions = GraphBuilder.CreateUAV(PredictedPositionsRef);
    FluidMath.Velocities = GraphBuilder.CreateUAV(VelocitiesRef);
    FluidMath.Densities = GraphBuilder.CreateUAV(DensitiesRef);
    FluidMath.NearDensities = GraphBuilder.CreateUAV(NearDensitiesRef);
    FluidMath.SpatialIndices = GraphBuilder.CreateUAV(SpatialIndicesRef);
    FluidMath.SpatialOffsets = GraphBuilder.CreateUAV(SpatialOffsetsRef);
    FluidMath.ParticleCells = GraphBuilder.CreateUAV(ParticleCellsRef);

    // All values come from the volume's Settings via FFluidGPUSettings (local simulation space).
    FluidMath.CollisionDampening    = GPUSettings.CollisionDampening;
    FluidMath.DeltaTime             = GPUSettings.DeltaTime;
    FluidMath.Gravity               = GPUSettings.GravityLocal;
    FluidMath.NumParticles          = NumParticles;
    FluidMath.PressureAmplifier     = GPUSettings.PressureAmplifier;
    FluidMath.SmoothingRadius       = GPUSettings.SmoothingRadius;
    FluidMath.TargetDensity         = GPUSettings.TargetDensity;
    FluidMath.NearPressureMultiplier = GPUSettings.NearPressureMultiplier;
    FluidMath.ViscosityStrength     = GPUSettings.ViscosityStrength;
    FluidMath.PenetrationStrength   = GPUSettings.PenetrationStrength;
    FluidMath.FluidBounds           = UBFluidBounds;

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
            BuildSpatialLookup(GraphBuilder, GlobalShaderMap, FluidMath, ParticleCellsRef, SortedPositionsRef, SortedPredictedPositionsRef, SortedVelocitiesRef);
        }
        return;
    }

    // B-034 viscosity: explicit pass (water) or implicit Jacobi iterations (thick liquids, wall friction ghosts, yield),
    // ping-pong between the persistent velocities (= after the pressure step) and two transient buffers, then copied back.
    // Implicit: a prepare pass first limits every velocity to what the walls and colliders allow (into Start, the
    // velocities the iterations start from) and keeps the cut-off part (Excess) for the last iteration to add back.
    const uint32 ViscosityIterations = FluidViscosityIterations(GPUSettings.ViscosityStrength, GPUSettings.TargetDensity, GPUSettings.DeltaTime, GPUSettings.YieldStrength);
    const uint32 NumViscosityPasses = (GPUSettings.ViscosityStrength > 0.f || GPUSettings.YieldStrength > 0.f) ? FMath::Max(ViscosityIterations, 1u) : 0u;
    const bool bImplicitViscosity = NumViscosityPasses > 0 && ViscosityIterations > 0;
    FRDGBufferRef ViscosityPingRef = NumViscosityPasses > 0 ? GraphBuilder.CreateBuffer(Float3Desc, TEXT("Atlas ViscosityVelocities A")) : nullptr;
    FRDGBufferRef ViscosityPongRef = NumViscosityPasses > 1 ? GraphBuilder.CreateBuffer(Float3Desc, TEXT("Atlas ViscosityVelocities B")) : nullptr;
    FRDGBufferRef ViscosityStartRef = bImplicitViscosity ? GraphBuilder.CreateBuffer(Float3Desc, TEXT("Atlas ViscosityVelocities Start")) : nullptr;
    // The explicit pass never touches Excess, but the shader declares it: bind a one-element buffer then.
    FRDGBufferRef ViscosityExcessRef = NumViscosityPasses > 0
        ? GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(FVector3f), bImplicitViscosity ? NumParticles : 1u), TEXT("Atlas ViscosityExcess"))
        : nullptr;
    FFluidViscosityParams Viscosity;
    Viscosity.FluidBounds = UBFluidBounds;
    Viscosity.Positions = FluidMath.Positions;
    Viscosity.PredictedPositions = FluidMath.PredictedPositions;
    Viscosity.SpatialOffsets = FluidMath.SpatialOffsets;
    Viscosity.Colliders = FluidMath.Colliders;
    Viscosity.NumColliders = FluidMath.NumColliders;
    Viscosity.SmoothingRadius = GPUSettings.SmoothingRadius;
    Viscosity.ViscosityStrength = GPUSettings.ViscosityStrength;
    Viscosity.TargetDensity = GPUSettings.TargetDensity;
    Viscosity.WallFriction = GPUSettings.WallFriction;
    Viscosity.YieldStrength = GPUSettings.YieldStrength;
    Viscosity.Gravity = GPUSettings.GravityLocal;
    Viscosity.DeltaTime = GPUSettings.DeltaTime;
    Viscosity.NumParticles = NumParticles;
    Viscosity.ViscosityExplicit = ViscosityIterations == 0 ? 1u : 0u;
    Viscosity.ViscosityApplyYield = 0u;
    Viscosity.ViscosityPrepare = 0u;
    Viscosity.ViscosityLastPass = 0u;

    // B-030: several fixed steps per frame when the frame took longer than one step (FFluidExtention::AdvanceClock).
    const uint32 NumSteps = FMath::Max<uint32>(GPUSettings.NumSubsteps, 1u);
    ++SimulationVersion; // the particles move: the density map has to be rebuilt (B-031)
    for (uint32 Step = 0; Step < NumSteps; Step++)
    {
        RDG_EVENT_SCOPE(GraphBuilder, "Atlas Step %u/%u", Step + 1, NumSteps);
        FluidMathDispatch::ExternalForces(GraphBuilder, GlobalShaderMap, FluidMath);
        BuildSpatialLookup(GraphBuilder, GlobalShaderMap, FluidMath, ParticleCellsRef, SortedPositionsRef, SortedPredictedPositionsRef, SortedVelocitiesRef);
        FluidMathDispatch::CalculateDensity(GraphBuilder, GlobalShaderMap, FluidMath);
        FluidMathDispatch::CalculatePressureForce(GraphBuilder, GlobalShaderMap, FluidMath);
        if (NumViscosityPasses > 0)
        {
            RDG_EVENT_SCOPE(GraphBuilder, "Atlas Viscosity");
            Viscosity.ViscosityExcess = GraphBuilder.CreateUAV(ViscosityExcessRef);
            Viscosity.ViscosityVelocitiesStart = GraphBuilder.CreateSRV(VelocitiesRef);
            FRDGBufferRef InRef = VelocitiesRef;
            if (bImplicitViscosity)
            {
                // Prepare pass (shown as "implicit 0/N"): Start = wall-admissible velocities, Excess = the cut-off part.
                Viscosity.ViscosityVelocitiesIn = GraphBuilder.CreateSRV(VelocitiesRef);
                Viscosity.ViscosityVelocitiesOut = GraphBuilder.CreateUAV(ViscosityStartRef);
                Viscosity.ViscosityPrepare = 1u;
                FluidMathDispatch::ViscosityIteration(GraphBuilder, GlobalShaderMap, Viscosity, ~0u, NumViscosityPasses);
                Viscosity.ViscosityPrepare = 0u;
                Viscosity.ViscosityVelocitiesStart = GraphBuilder.CreateSRV(ViscosityStartRef);
                InRef = ViscosityStartRef;
            }
            FRDGBufferRef OutRef = ViscosityPingRef;
            for (uint32 Pass = 0; Pass < NumViscosityPasses; Pass++)
            {
                Viscosity.ViscosityVelocitiesIn = GraphBuilder.CreateSRV(InRef);
                Viscosity.ViscosityVelocitiesOut = GraphBuilder.CreateUAV(OutRef);
                Viscosity.ViscosityLastPass = Pass + 1 == NumViscosityPasses ? 1u : 0u;
                // The yield is applied once per step, in the last iteration (applied in every iteration it would add up).
                Viscosity.ViscosityApplyYield = (GPUSettings.YieldStrength > 0.f && ViscosityIterations > 0 && Pass + 1 == NumViscosityPasses) ? 1u : 0u;
                FluidMathDispatch::ViscosityIteration(GraphBuilder, GlobalShaderMap, Viscosity, Pass, NumViscosityPasses);
                InRef = OutRef;
                OutRef = OutRef == ViscosityPingRef ? ViscosityPongRef : ViscosityPingRef;
            }
            AddCopyBufferPass(GraphBuilder, VelocitiesRef, InRef);
        }
        FluidMathDispatch::UpdatePositions(GraphBuilder, GlobalShaderMap, FluidMath); // + box walls + all colliders
    }
}

void FParticleBuffers::BuildSpatialLookup(FRDGBuilder& GraphBuilder, FGlobalShaderMap* GlobalShaderMap, const FFluidMathParams& FluidMath,
    FRDGBufferRef ParticleCellsRef, FRDGBufferRef SortedPositionsRef, FRDGBufferRef SortedPredictedPositionsRef, FRDGBufferRef SortedVelocitiesRef)
{
    // Counting sort on the fixed-size key table (NumParticles keys, same hash + key as before). Replaces the
    // bitonic merge sort (171 dispatches at 262144 particles). See CountingSort.usf.
    RDG_EVENT_SCOPE(GraphBuilder, "Atlas SpatialLookup");

    // 1. Count particles per key (SpatialOffsets doubles as the counter table).
    AddClearUAVPass(GraphBuilder, FluidMath.SpatialOffsets, 0u);
    FluidMathDispatch::UpdateSpatialLookup(GraphBuilder, GlobalShaderMap, FluidMath);
    // 2. Counts -> start index of every key.
    FluidMathDispatch::ScanExclusive(GraphBuilder, GlobalShaderMap, SpatialOffsetsRef, FluidMath.NumParticles);
    // 3. Particles -> key order (Sorted* buffers + SpatialIndices), then copy back so every other pass and the
    //    renderer keep using the persistent buffers. All per-particle state moves together.
    FFluidReorderParams Reorder;
    Reorder.SrcPositions = GraphBuilder.CreateSRV(PositionsRef);
    Reorder.SrcPredictedPositions = GraphBuilder.CreateSRV(PredictedPositionsRef);
    Reorder.SrcVelocities = GraphBuilder.CreateSRV(VelocitiesRef);
    Reorder.SrcParticleCells = GraphBuilder.CreateSRV(ParticleCellsRef);
    Reorder.SrcSpatialOffsets = GraphBuilder.CreateSRV(SpatialOffsetsRef);
    Reorder.SortedPositions = GraphBuilder.CreateUAV(SortedPositionsRef);
    Reorder.SortedPredictedPositions = GraphBuilder.CreateUAV(SortedPredictedPositionsRef);
    Reorder.SortedVelocities = GraphBuilder.CreateUAV(SortedVelocitiesRef);
    Reorder.SpatialIndices = FluidMath.SpatialIndices;
    Reorder.NumParticles = FluidMath.NumParticles;
    FluidMathDispatch::ReorderParticles(GraphBuilder, GlobalShaderMap, Reorder);
    AddCopyBufferPass(GraphBuilder, PositionsRef, SortedPositionsRef);
    AddCopyBufferPass(GraphBuilder, PredictedPositionsRef, SortedPredictedPositionsRef);
    AddCopyBufferPass(GraphBuilder, VelocitiesRef, SortedVelocitiesRef);
}

void FParticleBuffers::UpdateDensityMap(FRDGBuilder& GraphBuilder, FGlobalShaderMap* GlobalShaderMap, FRDGTextureRef& OutDensityMap, FRDGBufferRef& OutFluidRegion)
{
    const uint32 Resolution = FMath::Clamp<uint32>(GPUSettings.DensityMapResolution, 16, 256);
    const uint32 NumRegionBricks = FMath::DivideAndRoundUp(Resolution, AtlasRegionBrickSize);

    FDensityMapKey Key;
    Key.SimulationVersion = SimulationVersion;
    Key.Resolution = Resolution;
    Key.NumParticles = GPUSettings.NumParticles;
    Key.SmoothingRadius = GPUSettings.SmoothingRadius;
    Key.SurfaceSmoothing = GPUSettings.SurfaceSmoothing;
    Key.LocalExtent = GPUSettings.LocalExtent;

    bool bRebuild = !(Key == DensityMapKey);
    if (!DensityMap.IsValid() || !FluidRegion.IsValid() || DensityMapResolution != Resolution)
    {
        // Half float: the SPH density is unbounded and small (often < 0.1), an 8-bit UNORM texture
        // quantises it into visible terraces and clamps it at 1.
        const FRDGTextureDesc Desc = FRDGTextureDesc::Create3D(
            FIntVector(Resolution), PF_R16F, FClearValueBinding::Black,
            TexCreate_ShaderResource | TexCreate_UAV);
        OutDensityMap = GraphBuilder.CreateTexture(Desc, TEXT("Atlas DensityMap"));
        DensityMap = GraphBuilder.ConvertToExternalTexture(OutDensityMap);

        OutFluidRegion = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), 6), TEXT("Atlas FluidRegion"));
        FluidRegion = GraphBuilder.ConvertToExternalBuffer(OutFluidRegion);

        DensityMapResolution = Resolution;
        bRebuild = true;
    }
    else
    {
        // Persistent resources: registered with every graph that uses them (RDG dedupes within one graph).
        OutDensityMap = GraphBuilder.RegisterExternalTexture(DensityMap);
        OutFluidRegion = GraphBuilder.RegisterExternalBuffer(FluidRegion);
    }

    // B-031: the particles have not moved since the last build (no simulation step, or another view of this frame).
    if (!bRebuild) return;
    DensityMapKey = Key;

    RDG_EVENT_SCOPE(GraphBuilder, "Atlas DensityMap %u^3", Resolution);
    const FUintVector3 MapSize(Resolution, Resolution, Resolution);
    const uint32 NumPrepBricks = FMath::DivideAndRoundUp(Resolution, AtlasRenderPrepBrickSize);
    const FUintVector3 PrepBrickCount(NumPrepBricks, NumPrepBricks, NumPrepBricks);

    // 1. Flag the RenderPrep bricks some particle reaches.
    FRDGBufferRef OccupancyRef = GraphBuilder.CreateBuffer(
        FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), NumPrepBricks * NumPrepBricks * NumPrepBricks), TEXT("Atlas DensityBrickOccupancy"));
    FRDGBufferUAVRef OccupancyUAV = GraphBuilder.CreateUAV(OccupancyRef);
    AddClearUAVPass(GraphBuilder, OccupancyUAV, 0u);
    {
        FRenderBrickMarkParams Mark;
        Mark.FluidBounds = UBFluidBounds;
        Mark.PredictedPositions = GraphBuilder.CreateSRV(PredictedPositionsRef);
        Mark.NumParticles = GPUSettings.NumParticles;
        Mark.SmoothingRadius = GPUSettings.SmoothingRadius;
        Mark.DensityMapSize = MapSize;
        Mark.BrickCount = PrepBrickCount;
        Mark.RWBrickOccupancy = OccupancyUAV;
        RenderDispatch::MarkDensityBricks(GraphBuilder, GlobalShaderMap, Mark);
    }

    // Gaussian blur of the density field (separable, X -> Y -> Z). SurfaceSmoothing is in local units.
    const FVector3f BoxSize = GPUSettings.LocalExtent * 2.f;
    const float TexelSize = FMath::Max(BoxSize.GetMax() / float(Resolution), UE_KINDA_SMALL_NUMBER);
    const float SigmaTexels = GPUSettings.SurfaceSmoothing / TexelSize;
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
        RenderPrep.NumParticles = GPUSettings.NumParticles;
        // Same radius as the simulation's spatial grid (Settings.SmoothingRadius), so the hash lookup matches.
        RenderPrep.SmoothingRadius = GPUSettings.SmoothingRadius;
        RenderPrep.BrickCount = PrepBrickCount;
        RenderPrep.FluidBounds = UBFluidBounds;
        RenderPrep.FluidVolume = UBFluidVolume;
        RenderPrep.DensityMap = GraphBuilder.CreateUAV(FRDGTextureUAVDesc(Raw));
        RenderPrep.DensityMapSize = MapSize;
        RenderDispatch::GenerateDensityMap(GraphBuilder, GlobalShaderMap, RenderPrep);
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
        Region.RegionBrickCount = FUintVector3(NumRegionBricks, NumRegionBricks, NumRegionBricks);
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
    FVector2D NdcMin(UE_BIG_NUMBER, UE_BIG_NUMBER);
    FVector2D NdcMax(-UE_BIG_NUMBER, -UE_BIG_NUMBER);
    for (int32 Corner = 0; Corner < 8; Corner++)
    {
        const FVector Local((Corner & 1) ? E.X : -E.X, (Corner & 2) ? E.Y : -E.Y, (Corner & 4) ? E.Z : -E.Z);
        const FVector4 Clip = ViewProj.TransformFVector4(FVector4(LocalToWorld.TransformPosition(Local), 1.0));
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
    FRDGTexture* FluidDepthIn, FRDGTexture* FluidDepthOut, const FSceneView& InView, const FIntRect& PixelRect)
{
    if(!bInitialized) return;
    if (PixelRect.Width() <= 0 || PixelRect.Height() <= 0) return;

    // Normally already done by the simulation step of this graph (no-op then); uniform buffers come from it.
    Register(GraphBuilder);

    RDG_EVENT_SCOPE(GraphBuilder, "Atlas Volume (%u particles)", GPUSettings.NumParticles);

    // Density map + fluid region (rebuilt only when the particles moved, B-031).
    FRDGTextureRef DensityMapRef = nullptr;
    FRDGBufferRef FluidRegionRef = nullptr;
    UpdateDensityMap(GraphBuilder, GlobalShaderMap, DensityMapRef, FluidRegionRef);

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
    const uint32 NumRegionBricks = FMath::DivideAndRoundUp(uint32(DensityMapRef->Desc.GetSize().X), AtlasRegionBrickSize);
    FluidParams.FluidRegion = GraphBuilder.CreateSRV(FluidRegionRef);
    FluidParams.RegionBrickCount = FUintVector3(NumRegionBricks, NumRegionBricks, NumRegionBricks);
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
    FluidParams.CrustAmount = GPUSettings.CrustAmount;
    FluidParams.CrustScale = GPUSettings.CrustScale;
    FluidParams.CrustColor = GPUSettings.CrustColor;
    FluidParams.FlowSpeed = GPUSettings.FlowSpeed;

    RenderDispatch::Raymarch(GraphBuilder, GlobalShaderMap, FluidParams, FluidDepthOut != nullptr);
    // Copy back only the pixels the raymarch wrote (the volume's screen rectangle, inside this view's rect): other
    // views (split screen, several editor viewports sharing the scene textures) must not be overwritten.
    FRHICopyTextureInfo CopyInfo;
    CopyInfo.SourcePosition = FIntVector(PixelRect.Min.X, PixelRect.Min.Y, 0);
    CopyInfo.DestPosition = CopyInfo.SourcePosition;
    CopyInfo.Size = FIntVector(PixelRect.Width(), PixelRect.Height(), 1);
    AddCopyTexturePass(GraphBuilder, OutputTexture, SceneColor, CopyInfo);
}
