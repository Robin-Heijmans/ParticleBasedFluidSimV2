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
    const FVector3f LocalExtent = FVector3f(Volume->Bounds->GetUnscaledBoxExtent());

    ENQUEUE_RENDER_COMMAND(ParticleBufferInit)(
    [this, InitialPositions = MoveTemp(InitialPositions), InitialVelocities = MoveTemp(InitialVelocities), LocalExtent](FRHICommandListImmediate& RHICmdList) {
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
        
        // Size from the uploaded particles (not NumParticlesX*Y*Z, which can change after the particles were made).
        SimulationSettings.NumParticles = InitialPositions.Num();
        FRDGBufferDesc PositionsDesc            = FRDGBufferDesc::CreateStructuredDesc(sizeof(FVector3f),       SimulationSettings.NumParticles);
        FRDGBufferDesc PredictedPositionsDesc   = FRDGBufferDesc::CreateStructuredDesc(sizeof(FVector3f),       SimulationSettings.NumParticles);
        FRDGBufferDesc VelocitiesDesc           = FRDGBufferDesc::CreateStructuredDesc(sizeof(FVector3f),       SimulationSettings.NumParticles);
        FRDGBufferDesc DensitiesDesc            = FRDGBufferDesc::CreateStructuredDesc(sizeof(float),           SimulationSettings.NumParticles);
        FRDGBufferDesc SpatialIndicesDesc       = FRDGBufferDesc::CreateStructuredDesc(sizeof(FUintVector3),    SimulationSettings.NumParticles);
        FRDGBufferDesc SpatialOffsetsDesc       = FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32),          SimulationSettings.NumParticles);

        FRDGBufferRef TmpPositionsRef            = GraphBuilder.CreateBuffer(PositionsDesc,             TEXT("Atlas Positions " + (buffer_count)));
        FRDGBufferRef TmpPredictedPositionsRef   = GraphBuilder.CreateBuffer(PredictedPositionsDesc,    TEXT("Atlas PredictedPositions " + (buffer_count)));
        FRDGBufferRef TmpVelocitiesRef           = GraphBuilder.CreateBuffer(VelocitiesDesc,            TEXT("Atlas Velocities " + (buffer_count)));
        FRDGBufferRef TmpDensitiesRef            = GraphBuilder.CreateBuffer(DensitiesDesc,             TEXT("Atlas Densities " + (buffer_count)));
        FRDGBufferRef TmpSpatialIndicesRef       = GraphBuilder.CreateBuffer(SpatialIndicesDesc,        TEXT("Atlas SpatialIndices " + (buffer_count)));
        FRDGBufferRef TmpSpatialOffsetsRef       = GraphBuilder.CreateBuffer(SpatialOffsetsDesc,        TEXT("Atlas SpatialOffsets " + (buffer_count)));

        Positions             = GraphBuilder.ConvertToExternalBuffer(TmpPositionsRef         );
        PredictedPositions    = GraphBuilder.ConvertToExternalBuffer(TmpPredictedPositionsRef);
        Velocities            = GraphBuilder.ConvertToExternalBuffer(TmpVelocitiesRef        );
        Densities             = GraphBuilder.ConvertToExternalBuffer(TmpDensitiesRef         );
        SpatialIndices        = GraphBuilder.ConvertToExternalBuffer(TmpSpatialIndicesRef    );
        SpatialOffsets        = GraphBuilder.ConvertToExternalBuffer(TmpSpatialOffsetsRef    );

        PositionsRef            = GraphBuilder.RegisterExternalBuffer(Positions         ,   TEXT("Atlas Positions " + (buffer_count)));
        PredictedPositionsRef   = GraphBuilder.RegisterExternalBuffer(PredictedPositions,   TEXT("Atlas PredictedPositions " + (buffer_count)));
        VelocitiesRef           = GraphBuilder.RegisterExternalBuffer(Velocities        ,   TEXT("Atlas Velocities " + (buffer_count)));
        DensitiesRef            = GraphBuilder.RegisterExternalBuffer(Densities         ,   TEXT("Atlas Densities " + (buffer_count)));
        SpatialIndicesRef       = GraphBuilder.RegisterExternalBuffer(SpatialIndices    ,   TEXT("Atlas SpatialIndices " + (buffer_count)));
        SpatialOffsetsRef       = GraphBuilder.RegisterExternalBuffer(SpatialOffsets    ,   TEXT("Atlas SpatialOffsets " + (buffer_count)));
        
        // Upload Initial Values (QueueBufferUpload copies the data by default)
        TArray<float> _densities;
        TArray<FUintVector3> _spatialindicies;
        TArray<uint32> _spatialoffsets;
        _densities.SetNumZeroed(SimulationSettings.NumParticles);
        _spatialindicies.Init(FUintVector3(uint32(-1)), SimulationSettings.NumParticles);
        _spatialoffsets.Init(uint32(-1), SimulationSettings.NumParticles);

        GraphBuilder.QueueBufferUpload(PositionsRef, InitialPositions.GetData(), InitialPositions.NumBytes());
        GraphBuilder.QueueBufferUpload(PredictedPositionsRef, InitialPositions.GetData(), InitialPositions.NumBytes());
        GraphBuilder.QueueBufferUpload(VelocitiesRef, InitialVelocities.GetData(), InitialVelocities.NumBytes());
        GraphBuilder.QueueBufferUpload(DensitiesRef,_densities.GetData(), _densities.NumBytes());
        GraphBuilder.QueueBufferUpload(SpatialIndicesRef,_spatialindicies.GetData(), _spatialindicies.NumBytes());
        GraphBuilder.QueueBufferUpload(SpatialOffsetsRef,_spatialoffsets.GetData(), _spatialoffsets.NumBytes());

        //Create UBs
        FFluidEnvironment FluidEnvironment;
        FFluidVolumeLocal FluidVolumeLocal;
        FFluidVolume FluidVolume;
        
	    FVector WorldScale = ParentVolume->GetOwner()->GetActorScale();

        // Simulation box in the unscaled local space of Bounds (copied on the game thread above).
        FluidVolumeLocal.MinBounds = -LocalExtent;
        FluidVolumeLocal.MaxBounds = LocalExtent;
        UE_LOG(LogTemp, Warning, TEXT("LocalMin: %s"), *FluidVolumeLocal.MinBounds.ToString());
        UE_LOG(LogTemp, Warning, TEXT("LocalMax: %s"), *FluidVolumeLocal.MaxBounds.ToString());
        UE_LOG(LogTemp, Warning, TEXT("OwnerScale: %s"), *WorldScale.ToString());
        
        FluidVolume.BoundsPosition = FVector3f(ParentVolume->Bounds->GetComponentLocation());
        FluidVolume.BoundsSize = FVector3f(ParentVolume->Bounds->GetScaledBoxExtent());
        
        FTransform Cube(ParentVolume->Bounds->GetComponentRotation(), ParentVolume->Bounds->GetComponentLocation(), ParentVolume->GetOwner()->GetActorScale());

        FluidEnvironment.CubeLocalToWorld = FMatrix44f(Cube.ToMatrixWithScale());
        FluidEnvironment.CubeWorldToLocal = FMatrix44f(Cube.ToMatrixWithScale().Inverse());

        FluidEnvironment.ExtinctionCoeff = FVector3f(ParentVolume->ExtinctionCoeff);
        FluidEnvironment.MarchStepSize = ParentVolume->MarchStepSize;
        FluidEnvironment.LightStepSize = ParentVolume->LightStepSize;
        FluidEnvironment.DensityStepSize = ParentVolume->DensityStepSize;
        FluidEnvironment.DensityMultiplier = ParentVolume->DensityMultiplier;
        FluidEnvironment.indexOfRefraction = ParentVolume->indexOfRefraction;
        FluidEnvironment.NumRefractions = ParentVolume->NumRefraction;

        UBFluidEnvironment = TUniformBufferRef<FFluidEnvironment>::CreateUniformBufferImmediate(FluidEnvironment, EUniformBufferUsage::UniformBuffer_MultiFrame);  
        UBFluidBounds = TUniformBufferRef<FFluidVolumeLocal>::CreateUniformBufferImmediate(FluidVolumeLocal, EUniformBufferUsage::UniformBuffer_MultiFrame);  
        UBFluidVolume = TUniformBufferRef<FFluidVolume>::CreateUniformBufferImmediate(FluidVolume, EUniformBufferUsage::UniformBuffer_MultiFrame);  
        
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
        SpatialIndicesRef       = GraphBuilder.RegisterExternalBuffer(SpatialIndices, TEXT("Atlas SpatialIndices " + (buffer_count)));
        SpatialOffsetsRef       = GraphBuilder.RegisterExternalBuffer(SpatialOffsets, TEXT("Atlas SpatialOffsets " + (buffer_count)));  
        
        TArray<USceneComponent*> Components;
        GetParentComponents(Components);
        for (USceneComponent* Comp : Components)
        {
            ParentVolume = dynamic_cast<UFluidBoundingVolumeComponent*>(Comp);
            if(ParentVolume) break;
        }
        if(!ParentVolume)
        {
	        UE_LOG(LogTemp, Warning, TEXT("Atlas: No parent volume found"));
        }
    }
}

void UParticleBuffers::DispatchFluidMath(FRDGBuilder& GraphBuilder, FGlobalShaderMap* GlobalShaderMap)
{
    if(!bInitialized) return;

    //Update UBs
    if(ParentVolume)
    {
        
        FVector Extent = ParentVolume->Bounds->GetScaledBoxExtent();
        FluidVolumeLocal.MinBounds = FVector3f(-Extent);
        FluidVolumeLocal.MaxBounds = FVector3f(Extent);

        FluidVolume.BoundsPosition = FVector3f(ParentVolume->Bounds->GetComponentLocation());
        FluidVolume.BoundsSize = FVector3f(Extent * 2);


        FTransform WorldTransform = ParentVolume->Bounds->GetComponentTransform().Inverse();
        WorldGravity = static_cast<FVector3f>(WorldTransform.TransformVectorNoScale(SimulationSettings.Gravity));
    }

    UBFluidBounds = TUniformBufferRef<FFluidVolumeLocal>::CreateUniformBufferImmediate(FluidVolumeLocal, EUniformBufferUsage::UniformBuffer_SingleFrame);  
    UBFluidVolume = TUniformBufferRef<FFluidVolume>::CreateUniformBufferImmediate(FluidVolume, EUniformBufferUsage::UniformBuffer_SingleFrame);  
    

    // Fluid Math
    FFluidMathParams FluidMath;
    FluidMath.Positions = GraphBuilder.CreateUAV(PositionsRef);
    FluidMath.PredictedPositions = GraphBuilder.CreateUAV(PredictedPositionsRef);
    FluidMath.Velocities = GraphBuilder.CreateUAV(VelocitiesRef);
    FluidMath.Densities = GraphBuilder.CreateUAV(DensitiesRef);
    FluidMath.SpatialIndices = GraphBuilder.CreateUAV(SpatialIndicesRef);
    FluidMath.SpatialOffsets = GraphBuilder.CreateUAV(SpatialOffsetsRef);

    FluidMath.CollisionDampening    = SimulationSettings.CollisionDampening;
    FluidMath.DeltaTime             = SimulationSettings.DeltaTime;
    FluidMath.Gravity               = WorldGravity;
    FluidMath.NumParticles          = SimulationSettings.NumParticles;
    FluidMath.PressureAmplifier     = SimulationSettings.PressureAmplifier;
    FluidMath.SmoothingRadius       = SimulationSettings.SmoothingRadius;
    FluidMath.TargetDensity         = SimulationSettings.TargetDensity;
    FluidMath.ViscosityStrength     = SimulationSettings.ViscosityStrength;
    FluidMath.FluidBounds           = UBFluidBounds;

    // Render-only frame (no fixed step due): keep the particle state as is. Running the passes with DeltaTime 0
    // would still bounce/damp the velocity of particles touching walls or colliders every frame.
    // The spatial lookup from the last step stays valid for RenderPrep.
    if (SimulationSettings.DeltaTime <= 0.f) return;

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
    if(!ParentVolume) return;

    // Colliders already transformed into the unscaled local simulation space (same data the CPU solver uses).
    // TODO(B-022): gather these on the game thread and pass them in via the settings copy.
    const TArray<FFluidCollider> Colliders = ParentVolume->GetLocalColliders();
    // TODO(B-002/B-022): take this from the game-thread settings copy instead of the UObject.
    FluidMath.PenetrationStrength = ParentVolume->Settings.PenetrationStrength;

    for (const FFluidCollider& Collider : Colliders)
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

void UParticleBuffers::DispatchFluidRender(FRDGBuilder& GraphBuilder, FGlobalShaderMap* GlobalShaderMap, FRDGTexture* SceneColor, const FSceneView& InView)
{
    if(!bInitialized) return;

    //Update UBs
    if(ParentVolume)
    {
        FluidEnvironment.ExtinctionCoeff = FVector3f(ParentVolume->ExtinctionCoeff);
        FluidEnvironment.MarchStepSize = ParentVolume->MarchStepSize;
        FluidEnvironment.LightStepSize = ParentVolume->LightStepSize;
        FluidEnvironment.DensityStepSize = ParentVolume->DensityStepSize;
        FluidEnvironment.DensityMultiplier = ParentVolume->DensityMultiplier;
        FluidEnvironment.indexOfRefraction = ParentVolume->indexOfRefraction;
        FluidEnvironment.NumRefractions = ParentVolume->NumRefraction;
        SimulationSettings.SmoothingRadius = ParentVolume->SmoothingRadius;

        FTransform Cube(ParentVolume->Bounds->GetComponentRotation(), ParentVolume->Bounds->GetComponentLocation(), ParentVolume->Bounds->GetComponentScale());
        FluidEnvironment.CubeLocalToWorld = FMatrix44f(Cube.ToMatrixWithScale());
        FluidEnvironment.CubeWorldToLocal = FMatrix44f(Cube.ToMatrixWithScale().Inverse());
    }

    UBFluidEnvironment = TUniformBufferRef<FFluidEnvironment>::CreateUniformBufferImmediate(FluidEnvironment, EUniformBufferUsage::UniformBuffer_SingleFrame);  
        
    // Render Prep
    FRenderPrepParams RenderPrep;
    RenderPrep.Positions = GraphBuilder.CreateSRV(PositionsRef);
    RenderPrep.PredictedPositions = GraphBuilder.CreateSRV(PredictedPositionsRef);
    RenderPrep.SpatialIndices = GraphBuilder.CreateSRV(SpatialIndicesRef);
    RenderPrep.SpatialOffsets = GraphBuilder.CreateSRV(SpatialOffsetsRef);
    RenderPrep.NumParticles = SimulationSettings.NumParticles;
    RenderPrep.SmoothingRadius = SimulationSettings.SmoothingRadius;
    
    RenderPrep.FluidBounds = UBFluidBounds;
    RenderPrep.FluidVolume = UBFluidVolume;

    FRDGTextureRef DensityMapRef = GraphBuilder.RegisterExternalTexture(DensityMap);
    RenderPrep.DensityMap = GraphBuilder.CreateUAV(FRDGTextureUAVDesc(DensityMapRef));
    RenderPrep.DensityMapSize = FUintVector3(DensityMap->GetDesc().GetSize());

    RenderDispatch::GenerateDensityMap(GraphBuilder, GlobalShaderMap, RenderPrep);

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
    FluidParams.View = InView.ViewUniformBuffer;
    
    RenderDispatch::Raymarch(GraphBuilder, GlobalShaderMap, FluidParams);
    AddCopyTexturePass(GraphBuilder, OutputTexture, SceneColor);

}