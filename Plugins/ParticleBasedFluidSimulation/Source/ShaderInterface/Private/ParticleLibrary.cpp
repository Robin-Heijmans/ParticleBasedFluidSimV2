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
            BuildSpatialLookup(GraphBuilder, GlobalShaderMap, FluidMath, ParticleCellsRef, SortedPositionsRef, SortedPredictedPositionsRef, SortedVelocitiesRef);
        }
        return;
    }

    // B-030: several fixed steps per frame when the frame took longer than one step (FFluidExtention::AdvanceClock).
    const uint32 NumSteps = FMath::Max<uint32>(GPUSettings.NumSubsteps, 1u);
    for (uint32 Step = 0; Step < NumSteps; Step++)
    {
        RDG_EVENT_SCOPE(GraphBuilder, "Atlas Step %u/%u", Step + 1, NumSteps);
        FluidMathDispatch::ExternalForces(GraphBuilder, GlobalShaderMap, FluidMath);
        BuildSpatialLookup(GraphBuilder, GlobalShaderMap, FluidMath, ParticleCellsRef, SortedPositionsRef, SortedPredictedPositionsRef, SortedVelocitiesRef);
        FluidMathDispatch::CalculateDensity(GraphBuilder, GlobalShaderMap, FluidMath);
        FluidMathDispatch::CalculatePressureForce(GraphBuilder, GlobalShaderMap, FluidMath);
        FluidMathDispatch::CalculateViscosityForce(GraphBuilder, GlobalShaderMap, FluidMath);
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

FRDGTextureRef FParticleBuffers::GetOrCreateDensityMap(FRDGBuilder& GraphBuilder)
{
    const uint32 Resolution = FMath::Clamp<uint32>(GPUSettings.DensityMapResolution, 16, 256);
    if (!DensityMap.IsValid() || DensityMapResolution != Resolution)
    {
        // Half float: the SPH density is unbounded and small (often < 0.1), an 8-bit UNORM texture
        // quantises it into visible terraces and clamps it at 1.
        const FRDGTextureDesc Desc = FRDGTextureDesc::Create3D(
            FIntVector(Resolution), PF_R16F, FClearValueBinding::Black,
            TexCreate_ShaderResource | TexCreate_UAV);
        FRDGTextureRef Texture = GraphBuilder.CreateTexture(Desc, TEXT("Atlas DensityMap"));
        DensityMap = GraphBuilder.ConvertToExternalTexture(Texture);
        DensityMapResolution = Resolution;
        return Texture;
    }
    return GraphBuilder.RegisterExternalTexture(DensityMap);
}

void FParticleBuffers::DispatchFluidRender(FRDGBuilder& GraphBuilder, FGlobalShaderMap* GlobalShaderMap, FRDGTexture* SceneColor, FRDGTexture* SceneDepth, const FSceneView& InView)
{
    if(!bInitialized) return;

    // Normally already done by the simulation step of this graph (no-op then); uniform buffers come from it.
    Register(GraphBuilder);

    // Render Prep
    FRenderPrepParams RenderPrep;
    RenderPrep.Positions = GraphBuilder.CreateSRV(PositionsRef);
    RenderPrep.PredictedPositions = GraphBuilder.CreateSRV(PredictedPositionsRef);
    RenderPrep.SpatialIndices = GraphBuilder.CreateSRV(SpatialIndicesRef);
    RenderPrep.SpatialOffsets = GraphBuilder.CreateSRV(SpatialOffsetsRef);
    RenderPrep.NumParticles = GPUSettings.NumParticles;
    // Same radius as the simulation's spatial grid (Settings.SmoothingRadius), so the hash lookup matches.
    RenderPrep.SmoothingRadius = GPUSettings.SmoothingRadius;
    
    RenderPrep.FluidBounds = UBFluidBounds;
    RenderPrep.FluidVolume = UBFluidVolume;

    FRDGTextureRef DensityMapRef = GetOrCreateDensityMap(GraphBuilder);
    RenderPrep.DensityMap = GraphBuilder.CreateUAV(FRDGTextureUAVDesc(DensityMapRef));
    RenderPrep.DensityMapSize = FUintVector3(DensityMap->GetDesc().GetSize());

    RenderDispatch::GenerateDensityMap(GraphBuilder, GlobalShaderMap, RenderPrep);

    // Smooth the density field (separable Gaussian, X -> Y -> Z). SurfaceSmoothing is in local units.
    {
        const FVector3f BoxSize = GPUSettings.LocalExtent * 2.f;
        const float TexelSize = FMath::Max(BoxSize.GetMax() / float(DensityMapResolution), UE_KINDA_SMALL_NUMBER);
        const float SigmaTexels = GPUSettings.SurfaceSmoothing / TexelSize;
        const int32 Radius = FMath::Min(FMath::CeilToInt(SigmaTexels * 2.f), 12);
        if (SigmaTexels > 0.25f && Radius > 0)
        {
            FRDGTextureRef Temp = GraphBuilder.CreateTexture(DensityMapRef->Desc, TEXT("Atlas DensityMap Blur"));
            const FIntVector Axes[3] = { FIntVector(1, 0, 0), FIntVector(0, 1, 0), FIntVector(0, 0, 1) };
            FRDGTextureRef Src = DensityMapRef;
            FRDGTextureRef Dst = Temp;
            for (const FIntVector& Axis : Axes)
            {
                FDensityBlurParams Blur;
                Blur.SourceDensity = GraphBuilder.CreateSRV(FRDGTextureSRVDesc(Src));
                Blur.DensityMap = GraphBuilder.CreateUAV(FRDGTextureUAVDesc(Dst));
                Blur.DensityMapSize = RenderPrep.DensityMapSize;
                Blur.BlurAxis = Axis;
                Blur.BlurRadius = Radius;
                Blur.BlurSigma = SigmaTexels;
                RenderDispatch::BlurDensityMap(GraphBuilder, GlobalShaderMap, Blur);
                Swap(Src, Dst);
            }
            DensityMapRef = Src; // result of the last pass
        }
    }

    // Render
    FFluidMarchParams FluidParams;
    FRDGTextureDesc OutputDesc {};
    OutputDesc = SceneColor->Desc;
    //OutputDesc.Extent /= 4.0;
    OutputDesc.Reset();
    OutputDesc.Flags |= TexCreate_UAV;
    OutputDesc.Flags &= ~(TexCreate_RenderTargetable | TexCreate_FastVRAM);
    const FLinearColor ClearColor(0., 0., 0., 0.);
    OutputDesc.ClearValue = FClearValueBinding(ClearColor);
    const FRDGTextureRef OutputTexture = GraphBuilder.CreateTexture(OutputDesc, TEXT("Atlas Output"));
    FluidParams.Target = GraphBuilder.CreateUAV(FRDGTextureUAVDesc(OutputTexture));

    FluidParams.DensityMap = GraphBuilder.CreateSRV(FRDGTextureSRVDesc(DensityMapRef));
    FluidParams.DensityMapSize = FUintVector3(DensityMap->GetDesc().GetSize());
    FluidParams.FluidVolume = UBFluidVolume;
    FluidParams.FluidBounds = UBFluidBounds;
    FluidParams.Enviroment = UBFluidEnvironment;
    FluidParams.SceneColor = SceneColor;
    FluidParams.InputSceneDepth = SceneDepth;
    FluidParams.View = InView.ViewUniformBuffer;
    
    RenderDispatch::Raymarch(GraphBuilder, GlobalShaderMap, FluidParams);
    // Copy back only this view's rect: the raymarch writes only there, and other views (split screen,
    // several editor viewports sharing the scene textures) must not be overwritten.
    const FIntRect ViewRect = static_cast<const FViewInfo&>(InView).ViewRect;
    FRHICopyTextureInfo CopyInfo;
    CopyInfo.SourcePosition = FIntVector(ViewRect.Min.X, ViewRect.Min.Y, 0);
    CopyInfo.DestPosition = CopyInfo.SourcePosition;
    CopyInfo.Size = FIntVector(ViewRect.Width(), ViewRect.Height(), 1);
    AddCopyTexturePass(GraphBuilder, OutputTexture, SceneColor, CopyInfo);

}
