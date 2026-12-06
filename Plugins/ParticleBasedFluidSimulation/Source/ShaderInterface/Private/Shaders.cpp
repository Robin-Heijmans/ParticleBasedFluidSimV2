#include "Shaders.h"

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



// ---------
// This file contains
// IMPLEMENT_GLOBAL_SHADER()/BUFFER() implementations for shader classes from Shaders.h
//
// Dispatch functions from DispatchShaderParams from Shader.h
// (these functions are being called on by the compute library)
// ---------

namespace Shaders
{
    // Implementations ... 
    IMPLEMENT_GLOBAL_SHADER(FRenderPrepShader,                          "/Shaders/Compute/RenderPrep.usf", "Compute", SF_Compute);
    IMPLEMENT_GLOBAL_SHADER(FFluidMarchShader,                          "/Shaders/Compute/FluidMarch.usf", "Compute", SF_Compute);
    IMPLEMENT_GLOBAL_SHADER(FDensityBlurShader,                         "/Shaders/Compute/RenderPrep.usf", "Blur", SF_Compute);

    // Fluid Math Kernels
    IMPLEMENT_GLOBAL_SHADER(FFluidMathExternalForces,                   "/Shaders/Compute/FluidMath.usf", "ExternalForces", SF_Compute);
    IMPLEMENT_GLOBAL_SHADER(FFluidMathUpdateSpatialLookup,              "/Shaders/Compute/FluidMath.usf", "UpdateSpatialLookup", SF_Compute);
    IMPLEMENT_GLOBAL_SHADER(FFluidMathSortSpatialLookup,                "/Shaders/Compute/BitonicMergeSort.usf", "Sort", SF_Compute);
    IMPLEMENT_GLOBAL_SHADER(FFluidMathCalculateOffsets,                 "/Shaders/Compute/BitonicMergeSort.usf", "CalculateOffsets", SF_Compute);
    IMPLEMENT_GLOBAL_SHADER(FFluidMathCalculateDensity,                 "/Shaders/Compute/FluidMath.usf", "CalculateDensity", SF_Compute);
    IMPLEMENT_GLOBAL_SHADER(FFluidMathCalculatePressureForce,           "/Shaders/Compute/FluidMath.usf", "CalculatePressureForce", SF_Compute);
    IMPLEMENT_GLOBAL_SHADER(FFluidMathCalculateViscosityForce,          "/Shaders/Compute/FluidMath.usf", "CalculateViscosityForce", SF_Compute);
    IMPLEMENT_GLOBAL_SHADER(FFluidMathUpdatePositions,                  "/Shaders/Compute/FluidMath.usf", "UpdatePositions", SF_Compute);
    IMPLEMENT_GLOBAL_SHADER(FFluidMathResolveBoxCollision,              "/Shaders/Compute/FluidMath.usf", "ResolveBoxCollisions", SF_Compute);
    IMPLEMENT_GLOBAL_SHADER(FFluidMathResolveSphereCollision,           "/Shaders/Compute/FluidMath.usf", "ResolveSphereCollisions", SF_Compute);
    IMPLEMENT_GLOBAL_SHADER(FFluidMathResolveCapsuleCollision,          "/Shaders/Compute/FluidMath.usf", "ResolveCapsuleCollisions", SF_Compute);

    // ... add new implemenations here
}

// Global Shader Buffers
//IMPLEMENT_STATIC_AND_SHADER_UNIFORM_BUFFER_STRUCT()
IMPLEMENT_UNIFORM_BUFFER_STRUCT(FFluidVolume, "FluidVolume");
IMPLEMENT_UNIFORM_BUFFER_STRUCT(FFluidVolumeLocal, "Bounds");
IMPLEMENT_UNIFORM_BUFFER_STRUCT(FFluidEnvironment, "Environment");

namespace RenderDispatch
{
    FRDGPassRef GenerateDensityMap(FRDGBuilder& GraphBuilder, FGlobalShaderMap* GlobalShaderMap, FRenderPrepParams Params)
    {
        RDG_EVENT_SCOPE(GraphBuilder, "Atlas RenderPrep");
    
        using ShaderType = Shaders::FRenderPrepShader;
        ShaderType::FParameters* PassParameters = GraphBuilder.AllocParameters<ShaderType::FParameters>();
        *PassParameters = Params;

        const FIntVector DispatchCount = FComputeShaderUtils::GetGroupCount(FIntVector(Params.DensityMapSize), 8);
        TShaderMapRef<ShaderType> ComputeShader(GlobalShaderMap);

        return FComputeShaderUtils::AddPass(
            GraphBuilder,
            RDG_EVENT_NAME("Execute Atlas RenderPrep"),
            ERDGPassFlags::Compute,
            ComputeShader,
            PassParameters,
            DispatchCount);
    }

    FRDGPassRef BlurDensityMap(FRDGBuilder& GraphBuilder, FGlobalShaderMap* GlobalShaderMap, FDensityBlurParams Params)
    {
        using ShaderType = Shaders::FDensityBlurShader;
        ShaderType::FParameters* PassParameters = GraphBuilder.AllocParameters<ShaderType::FParameters>();
        *PassParameters = Params;

        const FIntVector DispatchCount = FComputeShaderUtils::GetGroupCount(FIntVector(Params.DensityMapSize), 8);
        TShaderMapRef<ShaderType> ComputeShader(GlobalShaderMap);

        return FComputeShaderUtils::AddPass(
            GraphBuilder,
            RDG_EVENT_NAME("Atlas DensityBlur axis %d,%d,%d r=%d", Params.BlurAxis.X, Params.BlurAxis.Y, Params.BlurAxis.Z, Params.BlurRadius),
            ERDGPassFlags::Compute,
            ComputeShader,
            PassParameters,
            DispatchCount);
    }

    FRDGPassRef Raymarch(
        FRDGBuilder& GraphBuilder, 
        FGlobalShaderMap* GlobalShaderMap, 
        FFluidMarchParams Params)  
    {
        RDG_EVENT_SCOPE(GraphBuilder, "Atlas FluidMarch");
    
        using ShaderType = Shaders::FFluidMarchShader;
        ShaderType::FParameters* PassParameters = GraphBuilder.AllocParameters<ShaderType::FParameters>();

        //DensityMap Input
        *PassParameters = Params;

        const FIntPoint ViewSize = PassParameters->SceneColor->Desc.Extent;
        const FIntVector DispatchCount = FComputeShaderUtils::GetGroupCount(ViewSize, 8);
        TShaderMapRef<ShaderType> ComputeShader(GlobalShaderMap);

        return FComputeShaderUtils::AddPass(
            GraphBuilder,
            RDG_EVENT_NAME("Execute Atlas FluidMarch %dx%d", ViewSize.X, ViewSize.Y),
            ERDGPassFlags::Compute,
            ComputeShader,
            PassParameters,
            DispatchCount);
    }
}

namespace FluidMathDispatch
{
    FRDGPassRef ExternalForces(FRDGBuilder& GraphBuilder, FGlobalShaderMap* GlobalShaderMap, FFluidMathParams Params) 
    {
        RDG_EVENT_SCOPE(GraphBuilder, "ParticleSimulation ExternalForces");

        using ShaderType = Shaders::FFluidMathExternalForces;
        ShaderType::FParameters* PassParameters = GraphBuilder.AllocParameters<Shaders::FFluidMathExternalForces::FParameters>();
        *PassParameters = Params;
        
        const FIntVector DispatchCount(FMath::DivideAndRoundUp(Params.NumParticles, uint32(32)), 1, 1);
        TShaderMapRef<ShaderType> ComputeShader(GlobalShaderMap);

        return FComputeShaderUtils::AddPass(
            GraphBuilder,
            RDG_EVENT_NAME("Execute ExternalForces"), 
            ERDGPassFlags::Compute,
            ComputeShader,
            PassParameters,
            DispatchCount);
    }
    FRDGPassRef UpdateSpatialLookup(FRDGBuilder& GraphBuilder, FGlobalShaderMap* GlobalShaderMap, FFluidMathParams Params)
    {
        RDG_EVENT_SCOPE(GraphBuilder, "ParticleSimulation UpdateSpatialLookup");

        using ShaderType = Shaders::FFluidMathUpdateSpatialLookup;
        ShaderType::FParameters* PassParameters = GraphBuilder.AllocParameters<Shaders::FFluidMathUpdateSpatialLookup::FParameters>();
        *PassParameters = Params;

        const FIntVector DispatchCount(FMath::DivideAndRoundUp(Params.NumParticles, uint32(32)), 1, 1);
        TShaderMapRef<ShaderType> ComputeShader(GlobalShaderMap);
        
        return FComputeShaderUtils::AddPass(
            GraphBuilder,
            RDG_EVENT_NAME("Execute UpdateSpatialLookup"), 
            ERDGPassFlags::Compute,
            ComputeShader,
            PassParameters,
            DispatchCount);
    }
    FRDGPassRef SortAndCalculateOffsets(FRDGBuilder& GraphBuilder, FGlobalShaderMap* GlobalShaderMap, FFluidMathParams Params)
    {
        RDG_EVENT_SCOPE(GraphBuilder, "ParticleSimulation UpdateSpatialLookup");

        using SorthaderType = Shaders::FFluidMathSortSpatialLookup;
        
        const uint32 bufferCount = Params.NumParticles;

        // CalculateOffsets runs one thread per entry, BitonicMergeSort.usf uses 128 threads per group.
        const FIntVector DispatchCount(FMath::DivideAndRoundUp(bufferCount, uint32(128)), 1, 1);
        TShaderMapRef<SorthaderType> SortComputeShader(GlobalShaderMap);

        // Bitonic sort over the next power of two. Entries past bufferCount are treated as +infinity padding:
        // the Sort kernel skips every compare whose right index is out of range (see BitonicMergeSort.usf).
        // Each step compares PaddedCount / 2 pairs, one thread per pair (at least one group, also for < 256 entries).
        const uint32 PaddedCount = FMath::RoundUpToPowerOfTwo(FMath::Max(bufferCount, 2u));
        const int numStages = static_cast<int>(FMath::FloorLog2(PaddedCount));
        const FIntVector SortDispatchCount(FMath::DivideAndRoundUp(PaddedCount / 2, uint32(128)), 1, 1);
        FRDGPassRef oldPassRef = nullptr;
        FRDGPassRef currentPassRef;

        for (int stageIndex = 0; stageIndex < numStages; stageIndex++)
        {
            for (int stepIndex = 0; stepIndex < stageIndex + 1; stepIndex++)
            {
                SorthaderType::FParameters* PassParametersSort = GraphBuilder.AllocParameters<Shaders::FFluidMathSortSpatialLookup::FParameters>();
                PassParametersSort->Entries = Params.SpatialIndices;
                PassParametersSort->Offsets = Params.SpatialOffsets;
                PassParametersSort->numEntries = bufferCount;

                // Calculate some pattern stuff
                int groupWidth = 1 << (stageIndex - stepIndex);
                int groupHeight = 2 * groupWidth - 1;
                PassParametersSort->groupWidth = groupWidth;
                PassParametersSort->groupHeight = groupHeight;
                PassParametersSort->stepIndex = stepIndex;
                // Run the sorting step on the GPU
                currentPassRef = FComputeShaderUtils::AddPass(
                    GraphBuilder,
                    RDG_EVENT_NAME("Sort spatial lookup table"), 
                    SortComputeShader,
                    PassParametersSort,
                    SortDispatchCount);
                if (oldPassRef) {
                    GraphBuilder.AddPassDependency(oldPassRef, currentPassRef);
                }
                oldPassRef = currentPassRef;
                //ComputeHelper.Dispatch(sortCompute, FMath::RoundUpToPowerOfTwo(bufferCount) / 2);
            }
        }
        using OffsetShaderType = Shaders::FFluidMathCalculateOffsets;
        TShaderMapRef<OffsetShaderType> OffsetComputeShader(GlobalShaderMap);
        OffsetShaderType::FParameters* PassParametersOffset = GraphBuilder.AllocParameters<Shaders::FFluidMathSortSpatialLookup::FParameters>();
        PassParametersOffset->Entries = Params.SpatialIndices;
        PassParametersOffset->Offsets = Params.SpatialOffsets;
        PassParametersOffset->numEntries = bufferCount;
        PassParametersOffset->groupWidth = 0;
        PassParametersOffset->groupHeight = 0;
        PassParametersOffset->stepIndex = 0;

        return FComputeShaderUtils::AddPass(
            GraphBuilder,
            RDG_EVENT_NAME("Execute UpdateSpatialLookup"), 
            ERDGPassFlags::Compute,
            OffsetComputeShader,
            PassParametersOffset,
            DispatchCount);
    }
    FRDGPassRef CalculateDensity(FRDGBuilder& GraphBuilder, FGlobalShaderMap* GlobalShaderMap, FFluidMathParams Params)
    {
        RDG_EVENT_SCOPE(GraphBuilder, "ParticleSimulation CalculateDensity");

        using ShaderType = Shaders::FFluidMathCalculateDensity;
        ShaderType::FParameters* PassParameters = GraphBuilder.AllocParameters<Shaders::FFluidMathExternalForces::FParameters>();
        *PassParameters = Params;
        
        const FIntVector DispatchCount(FMath::DivideAndRoundUp(Params.NumParticles, uint32(32)), 1, 1);
        TShaderMapRef<ShaderType> ComputeShader(GlobalShaderMap);

        return FComputeShaderUtils::AddPass(
            GraphBuilder,
            RDG_EVENT_NAME("Execute CalculateDensity"), 
            ERDGPassFlags::Compute,
            ComputeShader,
            PassParameters,
            DispatchCount);
    }
    FRDGPassRef CalculatePressureForce(FRDGBuilder& GraphBuilder, FGlobalShaderMap* GlobalShaderMap, FFluidMathParams Params) 
    {
        RDG_EVENT_SCOPE(GraphBuilder, "ParticleSimulation CalculatePressureForce");

        using ShaderType = Shaders::FFluidMathCalculatePressureForce;
        ShaderType::FParameters* PassParameters = GraphBuilder.AllocParameters<Shaders::FFluidMathExternalForces::FParameters>();
        *PassParameters = Params;
        
        const FIntVector DispatchCount(FMath::DivideAndRoundUp(Params.NumParticles, uint32(32)), 1, 1);
        TShaderMapRef<ShaderType> ComputeShader(GlobalShaderMap);

        return FComputeShaderUtils::AddPass(
            GraphBuilder,
            RDG_EVENT_NAME("Execute CalculatePressureForce"), 
            ERDGPassFlags::Compute,
            ComputeShader,
            PassParameters,
            DispatchCount);
    }
    FRDGPassRef CalculateViscosityForce(FRDGBuilder& GraphBuilder, FGlobalShaderMap* GlobalShaderMap, FFluidMathParams Params) 
    {
        RDG_EVENT_SCOPE(GraphBuilder, "ParticleSimulation CalculateViscosityForce");

        using ShaderType = Shaders::FFluidMathCalculateViscosityForce;
        ShaderType::FParameters* PassParameters = GraphBuilder.AllocParameters<Shaders::FFluidMathExternalForces::FParameters>();
        *PassParameters = Params;
        
        const FIntVector DispatchCount(FMath::DivideAndRoundUp(Params.NumParticles, uint32(32)), 1, 1);
        TShaderMapRef<ShaderType> ComputeShader(GlobalShaderMap);

        return FComputeShaderUtils::AddPass(
            GraphBuilder,
            RDG_EVENT_NAME("Execute CalculateViscosityForce"), 
            ERDGPassFlags::Compute,
            ComputeShader,
            PassParameters,
            DispatchCount);
    }
    FRDGPassRef UpdatePositions(FRDGBuilder& GraphBuilder, FGlobalShaderMap* GlobalShaderMap, FFluidMathParams Params) 
    {
        RDG_EVENT_SCOPE(GraphBuilder, "ParticleSimulation UpdatePositions");

        using ShaderType = Shaders::FFluidMathUpdatePositions;
        ShaderType::FParameters* PassParameters = GraphBuilder.AllocParameters<Shaders::FFluidMathExternalForces::FParameters>();
        *PassParameters = Params;

        const FIntVector DispatchCount(FMath::DivideAndRoundUp(Params.NumParticles, uint32(32)), 1, 1);
        TShaderMapRef<ShaderType> ComputeShader(GlobalShaderMap);

        return FComputeShaderUtils::AddPass(
            GraphBuilder,
            RDG_EVENT_NAME("Execute UpdatePositions"), 
            ERDGPassFlags::Compute,
            ComputeShader,
            PassParameters,
            DispatchCount);
    }
    FRDGPassRef ResolveBoxCollision(FRDGBuilder& GraphBuilder, FGlobalShaderMap* GlobalShaderMap, FFluidMathParams Params) 
    {
        RDG_EVENT_SCOPE(GraphBuilder, "ParticleSimulation Resolve box collision");

        using ShaderType = Shaders::FFluidMathResolveBoxCollision;
        ShaderType::FParameters* PassParameters = GraphBuilder.AllocParameters<Shaders::FFluidMathExternalForces::FParameters>();
        *PassParameters = Params;

        const FIntVector DispatchCount(FMath::DivideAndRoundUp(Params.NumParticles, uint32(32)), 1, 1);
        TShaderMapRef<ShaderType> ComputeShader(GlobalShaderMap);

        return FComputeShaderUtils::AddPass(
            GraphBuilder,
            RDG_EVENT_NAME("Execute Box collision resolution"), 
            ERDGPassFlags::Compute,
            ComputeShader,
            PassParameters,
            DispatchCount);
    }

    FRDGPassRef ResolveSphereCollision(FRDGBuilder& GraphBuilder, FGlobalShaderMap* GlobalShaderMap, FFluidMathParams Params) 
    {
        RDG_EVENT_SCOPE(GraphBuilder, "ParticleSimulation Resolve sphere collision");

        using ShaderType = Shaders::FFluidMathResolveSphereCollision;
        ShaderType::FParameters* PassParameters = GraphBuilder.AllocParameters<Shaders::FFluidMathExternalForces::FParameters>();
        *PassParameters = Params;

        const FIntVector DispatchCount(FMath::DivideAndRoundUp(Params.NumParticles, uint32(32)), 1, 1);
        TShaderMapRef<ShaderType> ComputeShader(GlobalShaderMap);

        return FComputeShaderUtils::AddPass(
            GraphBuilder,
            RDG_EVENT_NAME("Execute Sphere collision resolution"), 
            ERDGPassFlags::Compute,
            ComputeShader,
            PassParameters,
            DispatchCount);
    }

    FRDGPassRef ResolveCapsuleCollision(FRDGBuilder& GraphBuilder, FGlobalShaderMap* GlobalShaderMap, FFluidMathParams Params) 
    {
        RDG_EVENT_SCOPE(GraphBuilder, "ParticleSimulation Resolve capsule collision");

        using ShaderType = Shaders::FFluidMathResolveCapsuleCollision;
        ShaderType::FParameters* PassParameters = GraphBuilder.AllocParameters<Shaders::FFluidMathExternalForces::FParameters>();
        *PassParameters = Params;

        const FIntVector DispatchCount(FMath::DivideAndRoundUp(Params.NumParticles, uint32(32)), 1, 1);
        TShaderMapRef<ShaderType> ComputeShader(GlobalShaderMap);

        return FComputeShaderUtils::AddPass(
            GraphBuilder,
            RDG_EVENT_NAME("Execute Capsule collision resolution"), 
            ERDGPassFlags::Compute,
            ComputeShader,
            PassParameters,
            DispatchCount);
    }
}

