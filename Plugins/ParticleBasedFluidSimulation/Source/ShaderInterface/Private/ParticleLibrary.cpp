#include "ParticleLibrary.h"
#include "Shaders.h"

#include "PixelShaderUtils.h"
#include "MeshPassProcessor.inl"
#include "StaticMeshResources.h"
#include "DynamicMeshBuilder.h"
#include "RenderGraphResources.h"
#include "GlobalShader.h"
#include "UnifiedBuffer.h"
#include "CanvasTypes.h"
#include "MeshDrawShaderBindings.h"
#include "RHIGPUReadback.h"
#include "MeshPassUtils.h"
#include "MaterialShader.h"
#include "CoreMinimal.h"
#include "Shader.h"
#include "RHI.h"
#include "GlobalShader.h"
#include "RenderGraphUtils.h"
#include "Components/BoxComponent.h"
#include "Components/SphereComponent.h"
#include "Components/CapsuleComponent.h"
#include "Engine/OverlapResult.h"

#include "FluidBoundingVolume.h"
#include "Engine/TextureRenderTarget2D.h"

#include "RenderTargetPool.h"
#include "SceneRendering.h" // FViewInfo (Renderer/Private include path is set in the Build.cs)
int buffer_count = 0;

void UParticleBuffers::Initialize(UFluidBoundingVolumeComponent* Volume)
{
    ParentVolume = Volume;

    // Copy everything the simulation buffers need on the game thread; the render command below must not read
    // the simulation's particle array. Positions/velocities are in the unscaled local space of Bounds.
    TArray<FVector3f> InitialPositions;
    TArray<FVector3f> InitialVelocities;
    if (Volume && Volume->Simulation)
    {
        const TArray<FParticle>& SimParticles = Volume->Simulation->GetParticles();
        InitialPositions.Reserve(SimParticles.Num());
        InitialVelocities.Reserve(SimParticles.Num());
        for (const FParticle& Particle : SimParticles)
        {
            InitialPositions.Add(FVector3f(Particle.Position));
            InitialVelocities.Add(FVector3f(Particle.Velocity));
        }
    }
    if (InitialPositions.IsEmpty())
    {
        UE_LOG(LogTemp, Warning, TEXT("Atlas: No particles to upload, GPU buffers not created"));
        return;
    }
    // Snapshot the settings on the game thread; the render command below only reads this copy.
    FFluidGPUSettings InitialSettings = Volume->MakeGPUSettings();

    ENQUEUE_RENDER_COMMAND(ParticleBufferInit)(
    [this, InitialPositions = MoveTemp(InitialPositions), InitialVelocities = MoveTemp(InitialVelocities), InitialSettings = MoveTemp(InitialSettings)](FRHICommandListImmediate& RHICmdList) {
        // Size from the uploaded particles (not NumParticlesX*Y*Z, which can change after the particles were made).
        NumAllocatedParticles = InitialPositions.Num();
        GPUSettings = InitialSettings;
        GPUSettings.NumParticles = NumAllocatedParticles;
        LookupSmoothingRadius = -1.f;

        FRDGBuilder GraphBuilder(RHICmdList);

        // Creating Density Map
        FRHITextureCreateDesc DensityMapDesc = FRHITextureCreateDesc::Create3D(TEXT("Atlas DensityMap " + (++buffer_count)))
            .SetExtent(DensityMapSize.X, DensityMapSize.Y)
            .SetDepth(DensityMapSize.Z)
            .SetFormat(EPixelFormat::PF_R8)
            .SetFlags(ETextureCreateFlags::UAV | ETextureCreateFlags::ShaderResource)
            .SetInitialState(ERHIAccess::SRVCompute);
        FTextureRHIRef DensityMapRHI = RHICreateTexture(DensityMapDesc);
        DensityMap = CreateRenderTarget(DensityMapRHI, TEXT("Atlas DensityMap " + (buffer_count)));

        // Create External Particle Buffers | make them persistent :3
        
        FRDGBufferDesc PositionsDesc            = FRDGBufferDesc::CreateStructuredDesc(sizeof(FVector3f),       NumAllocatedParticles);
        FRDGBufferDesc PredictedPositionsDesc   = FRDGBufferDesc::CreateStructuredDesc(sizeof(FVector3f),       NumAllocatedParticles);
        FRDGBufferDesc VelocitiesDesc           = FRDGBufferDesc::CreateStructuredDesc(sizeof(FVector3f),       NumAllocatedParticles);
        FRDGBufferDesc DensitiesDesc            = FRDGBufferDesc::CreateStructuredDesc(sizeof(float),           NumAllocatedParticles);
        FRDGBufferDesc SpatialIndicesDesc       = FRDGBufferDesc::CreateStructuredDesc(sizeof(FUintVector3),    NumAllocatedParticles);
        FRDGBufferDesc SpatialOffsetsDesc       = FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32),          NumAllocatedParticles);

        FRDGBufferRef TmpPositionsRef            = GraphBuilder.CreateBuffer(PositionsDesc,             TEXT("Atlas Positions " + (buffer_count)));
        FRDGBufferRef TmpPredictedPositionsRef   = GraphBuilder.CreateBuffer(PredictedPositionsDesc,    TEXT("Atlas PredictedPositions " + (buffer_count)));
        FRDGBufferRef TmpVelocitiesRef           = GraphBuilder.CreateBuffer(VelocitiesDesc,            TEXT("Atlas Velocities " + (buffer_count)));
        FRDGBufferRef TmpDensitiesRef            = GraphBuilder.CreateBuffer(DensitiesDesc,             TEXT("Atlas Densities " + (buffer_count)));
        FRDGBufferRef TmpNearDensitiesRef        = GraphBuilder.CreateBuffer(DensitiesDesc,             TEXT("Atlas NearDensities " + (buffer_count)));
        FRDGBufferRef TmpSpatialIndicesRef       = GraphBuilder.CreateBuffer(SpatialIndicesDesc,        TEXT("Atlas SpatialIndices " + (buffer_count)));
        FRDGBufferRef TmpSpatialOffsetsRef       = GraphBuilder.CreateBuffer(SpatialOffsetsDesc,        TEXT("Atlas SpatialOffsets " + (buffer_count)));

        Positions             = GraphBuilder.ConvertToExternalBuffer(TmpPositionsRef         );
        PredictedPositions    = GraphBuilder.ConvertToExternalBuffer(TmpPredictedPositionsRef);
        Velocities            = GraphBuilder.ConvertToExternalBuffer(TmpVelocitiesRef        );
        Densities             = GraphBuilder.ConvertToExternalBuffer(TmpDensitiesRef         );
        NearDensities         = GraphBuilder.ConvertToExternalBuffer(TmpNearDensitiesRef     );
        SpatialIndices        = GraphBuilder.ConvertToExternalBuffer(TmpSpatialIndicesRef    );
        SpatialOffsets        = GraphBuilder.ConvertToExternalBuffer(TmpSpatialOffsetsRef    );

        PositionsRef            = GraphBuilder.RegisterExternalBuffer(Positions         ,   TEXT("Atlas Positions " + (buffer_count)));
        PredictedPositionsRef   = GraphBuilder.RegisterExternalBuffer(PredictedPositions,   TEXT("Atlas PredictedPositions " + (buffer_count)));
        VelocitiesRef           = GraphBuilder.RegisterExternalBuffer(Velocities        ,   TEXT("Atlas Velocities " + (buffer_count)));
        DensitiesRef            = GraphBuilder.RegisterExternalBuffer(Densities         ,   TEXT("Atlas Densities " + (buffer_count)));
        NearDensitiesRef        = GraphBuilder.RegisterExternalBuffer(NearDensities     ,   TEXT("Atlas NearDensities " + (buffer_count)));
        SpatialIndicesRef       = GraphBuilder.RegisterExternalBuffer(SpatialIndices    ,   TEXT("Atlas SpatialIndices " + (buffer_count)));
        SpatialOffsetsRef       = GraphBuilder.RegisterExternalBuffer(SpatialOffsets    ,   TEXT("Atlas SpatialOffsets " + (buffer_count)));
        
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
        FGlobalShaderMap* GlobalShaderMap = GetGlobalShaderMap(GMaxRHIFeatureLevel);
        DispatchFluidMath(GraphBuilder, GlobalShaderMap);

        GraphBuilder.Execute();

        bInitialized = true;
    });

}

void UParticleBuffers::OnUnregister()
{

    ENQUEUE_RENDER_COMMAND(DeleteResource)([this](FRHICommandListImmediate& RHICmdList)
    {
        if(Positions.IsValid())
        {
            Positions.SafeRelease();
            PredictedPositions.SafeRelease();
            Velocities.SafeRelease();
            Densities.SafeRelease();
            NearDensities.SafeRelease();
            SpatialIndices.SafeRelease();
            SpatialOffsets.SafeRelease();
        }
        else
        {
            UE_LOG(LogTemp, Warning, TEXT("Atlas: Num Positions Refs in pipeline: %d. Buffers cannot be released"), Positions.GetRefCount());
        }

        if(DensityMap.IsValid())
        {
            DensityMap.SafeRelease();
        }
        else
        {
            UE_LOG(LogTemp, Warning, TEXT("Atlas: Num DensityMap Refs in pipeline: %d. Texture cannot be released"), DensityMap.GetRefCount());
        }
    });

    ParentVolume = nullptr;
    bInitialized = false;

    Super::OnUnregister();
}

void UParticleBuffers::Register(FRDGBuilder& GraphBuilder)
{   
    if(bInitialized)
    {
        PositionsRef            = GraphBuilder.RegisterExternalBuffer(Positions, TEXT("Atlas Positions " + (buffer_count)));
        PredictedPositionsRef   = GraphBuilder.RegisterExternalBuffer(PredictedPositions, TEXT("Atlas PredictedPositions " + (buffer_count)));
        VelocitiesRef           = GraphBuilder.RegisterExternalBuffer(Velocities, TEXT("Atlas Velocities " + (buffer_count)));
        DensitiesRef            = GraphBuilder.RegisterExternalBuffer(Densities, TEXT("Atlas Densities " + (buffer_count)));
        NearDensitiesRef        = GraphBuilder.RegisterExternalBuffer(NearDensities, TEXT("Atlas NearDensities " + (buffer_count)));
        SpatialIndicesRef       = GraphBuilder.RegisterExternalBuffer(SpatialIndices, TEXT("Atlas SpatialIndices " + (buffer_count)));
        SpatialOffsetsRef       = GraphBuilder.RegisterExternalBuffer(SpatialOffsets, TEXT("Atlas SpatialOffsets " + (buffer_count)));

        // This frame's uniform buffers, from the settings pushed by the game thread.
        UpdateUniformBuffers(EUniformBufferUsage::UniformBuffer_SingleFrame);
    }
}

void UParticleBuffers::SetGPUSettings_GameThread(FFluidGPUSettings InSettings)
{
    check(IsInGameThread());

    ENQUEUE_RENDER_COMMAND(AtlasUpdateGPUSettings)(
    [this, NewSettings = MoveTemp(InSettings)](FRHICommandListImmediate& RHICmdList) mutable
    {
        GPUSettings = MoveTemp(NewSettings);
        // Buffers are sized at allocation: never dispatch more particles than were allocated.
        // Changing the particle count needs Remove + Generate.
        if (NumAllocatedParticles > 0)
        {
            GPUSettings.NumParticles = NumAllocatedParticles;
        }
    });
}

bool UParticleBuffers::NeedsSimulationDispatch() const
{
    return GPUSettings.DeltaTime > 0.f || LookupSmoothingRadius != GPUSettings.SmoothingRadius;
}

void UParticleBuffers::OnSimulationDispatched()
{
    LookupSmoothingRadius = GPUSettings.SmoothingRadius;
    // One step per frame, even when several views render this frame. The next settings push sets it again.
    GPUSettings.DeltaTime = 0.f;
}

void UParticleBuffers::UpdateUniformBuffers(EUniformBufferUsage Usage)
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

void UParticleBuffers::DispatchFluidMath(FRDGBuilder& GraphBuilder, FGlobalShaderMap* GlobalShaderMap)
{
    if(!bInitialized) return;

    // Fluid Math
    FFluidMathParams FluidMath;
    FluidMath.Positions = GraphBuilder.CreateUAV(PositionsRef);
    FluidMath.PredictedPositions = GraphBuilder.CreateUAV(PredictedPositionsRef);
    FluidMath.Velocities = GraphBuilder.CreateUAV(VelocitiesRef);
    FluidMath.Densities = GraphBuilder.CreateUAV(DensitiesRef);
    FluidMath.NearDensities = GraphBuilder.CreateUAV(NearDensitiesRef);
    FluidMath.SpatialIndices = GraphBuilder.CreateUAV(SpatialIndicesRef);
    FluidMath.SpatialOffsets = GraphBuilder.CreateUAV(SpatialOffsetsRef);

    // All values come from the volume's Settings via FFluidGPUSettings (local simulation space).
    FluidMath.CollisionDampening    = GPUSettings.CollisionDampening;
    FluidMath.DeltaTime             = GPUSettings.DeltaTime;
    FluidMath.Gravity               = GPUSettings.GravityLocal;
    FluidMath.NumParticles          = GPUSettings.NumParticles;
    FluidMath.PressureAmplifier     = GPUSettings.PressureAmplifier;
    FluidMath.SmoothingRadius       = GPUSettings.SmoothingRadius;
    FluidMath.TargetDensity         = GPUSettings.TargetDensity;
    FluidMath.NearPressureMultiplier = GPUSettings.NearPressureMultiplier;
    FluidMath.ViscosityStrength     = GPUSettings.ViscosityStrength;
    FluidMath.PenetrationStrength   = GPUSettings.PenetrationStrength;
    FluidMath.FluidBounds           = UBFluidBounds;

    // Render-only frame (no fixed step due): keep the particle state as is. Running the passes with DeltaTime 0
    // would still bounce/damp the velocity of particles touching walls or colliders every frame.
    // The spatial lookup from the last step stays valid for RenderPrep.
    // Exception: when the lookup is missing (first frame, also in the editor without PIE) or was built with a
    // different smoothing radius, rebuild only the lookup so the density map can use it. Positions do not move.
    if (GPUSettings.DeltaTime <= 0.f)
    {
        if (LookupSmoothingRadius != GPUSettings.SmoothingRadius)
        {
            FluidMathDispatch::UpdateSpatialLookup(GraphBuilder, GlobalShaderMap, FluidMath);
            FluidMathDispatch::SortAndCalculateOffsets(GraphBuilder, GlobalShaderMap, FluidMath);
        }
        return;
    }

    FluidMathDispatch::ExternalForces(GraphBuilder, GlobalShaderMap, FluidMath);
    FluidMathDispatch::UpdateSpatialLookup(GraphBuilder, GlobalShaderMap, FluidMath);
    FluidMathDispatch::SortAndCalculateOffsets(GraphBuilder, GlobalShaderMap, FluidMath);
    FluidMathDispatch::CalculateDensity(GraphBuilder, GlobalShaderMap, FluidMath);
    FluidMathDispatch::CalculatePressureForce(GraphBuilder, GlobalShaderMap, FluidMath);
    FluidMathDispatch::CalculateViscosityForce(GraphBuilder, GlobalShaderMap, FluidMath);
    FluidMathDispatch::UpdatePositions(GraphBuilder, GlobalShaderMap, FluidMath);
    DispatchPOCollisionResolution(GraphBuilder, GlobalShaderMap, FluidMath);
}

void UParticleBuffers::DispatchPOCollisionResolution(FRDGBuilder& GraphBuilder, FGlobalShaderMap* GlobalShaderMap, FFluidMathParams& FluidMath) {
    // Colliders were gathered and transformed into the unscaled local simulation space on the game thread
    // (MakeGPUSettings -> GetLocalColliders, same data the CPU solver uses). No world/UObject access here.
    // FluidMath.PenetrationStrength is filled from the settings copy in DispatchFluidMath.
    for (const FFluidColliderGPU& Collider : GPUSettings.Colliders)
    {
        FluidMath.OtherLocalTransform = Collider.ShapeToLocal;
        FluidMath.OtherLocalTransformInverse = Collider.LocalToShape;
        FluidMath.OtherLocalExtent = Collider.Extent;

        switch (Collider.Shape)
        {
        case EFluidColliderShape::Box:
            FluidMathDispatch::ResolveBoxCollision(GraphBuilder, GlobalShaderMap, FluidMath);
            break;
        case EFluidColliderShape::Sphere:
            FluidMathDispatch::ResolveSphereCollision(GraphBuilder, GlobalShaderMap, FluidMath);
            break;
        case EFluidColliderShape::Capsule:
            FluidMathDispatch::ResolveCapsuleCollision(GraphBuilder, GlobalShaderMap, FluidMath);
            break;
        }
    }
}

FRDGTextureRef UParticleBuffers::GetOrCreateDensityMap(FRDGBuilder& GraphBuilder)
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

void UParticleBuffers::DispatchFluidRender(FRDGBuilder& GraphBuilder, FGlobalShaderMap* GlobalShaderMap, FRDGTexture* SceneColor, FRDGTexture* SceneDepth, const FSceneView& InView)
{
    if(!bInitialized) return;

    // Uniform buffers were built from GPUSettings in Register() this frame.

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