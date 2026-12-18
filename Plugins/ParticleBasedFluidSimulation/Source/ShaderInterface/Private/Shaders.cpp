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
    IMPLEMENT_GLOBAL_SHADER(FRenderFlowShader,                          "/Shaders/Compute/RenderPrep.usf", "ComputeFlow", SF_Compute); // B-058
    IMPLEMENT_GLOBAL_SHADER(FDensityBlurShader,                         "/Shaders/Compute/RenderPrep.usf", "Blur", SF_Compute);
    IMPLEMENT_GLOBAL_SHADER(FRenderBrickMarkShader,                     "/Shaders/Compute/RenderPrep.usf", "MarkBricks", SF_Compute);
    IMPLEMENT_GLOBAL_SHADER(FFluidRegionShader,                         "/Shaders/Compute/RenderPrep.usf", "BuildFluidRegion", SF_Compute);
    IMPLEMENT_GLOBAL_SHADER(FFluidCopyDepthShader,                      "/Shaders/Compute/FluidMarch.usf", "CopyDepth", SF_Compute);
    IMPLEMENT_GLOBAL_SHADER(FFluidUpsampleShader,                       "/Shaders/Compute/FluidMarch.usf", "Upsample", SF_Compute); // B-064

    // Fluid Math Kernels
    IMPLEMENT_GLOBAL_SHADER(FFluidMathEmitParticles,                    "/Shaders/Compute/FluidMath.usf", "EmitParticles", SF_Compute);
    IMPLEMENT_GLOBAL_SHADER(FFluidMathFinalizeParticleCount,            "/Shaders/Compute/FluidMath.usf", "FinalizeParticleCount", SF_Compute);
    IMPLEMENT_GLOBAL_SHADER(FFluidMathCompactParticleCount,             "/Shaders/Compute/FluidMath.usf", "CompactParticleCount", SF_Compute);
    IMPLEMENT_GLOBAL_SHADER(FFluidMathExternalForces,                   "/Shaders/Compute/FluidMath.usf", "ExternalForces", SF_Compute);
    IMPLEMENT_GLOBAL_SHADER(FFluidMathUpdateSpatialLookup,              "/Shaders/Compute/FluidMath.usf", "UpdateSpatialLookup", SF_Compute);
    IMPLEMENT_GLOBAL_SHADER(FFluidMathReorderParticles,                 "/Shaders/Compute/FluidMath.usf", "ReorderParticles", SF_Compute);
    IMPLEMENT_GLOBAL_SHADER(FFluidScanBlocks,                           "/Shaders/Compute/CountingSort.usf", "ScanBlocks", SF_Compute);
    IMPLEMENT_GLOBAL_SHADER(FFluidScanAddBlockOffsets,                  "/Shaders/Compute/CountingSort.usf", "AddBlockOffsets", SF_Compute);
    IMPLEMENT_GLOBAL_SHADER(FFluidMathCalculateDensity,                 "/Shaders/Compute/FluidMath.usf", "CalculateDensity", SF_Compute);
    IMPLEMENT_GLOBAL_SHADER(FFluidMathCalculatePressureForce,           "/Shaders/Compute/FluidMath.usf", "CalculatePressureForce", SF_Compute);
    IMPLEMENT_GLOBAL_SHADER(FFluidMathViscosityIteration,               "/Shaders/Compute/FluidMath.usf", "ViscosityIteration", SF_Compute);
    IMPLEMENT_GLOBAL_SHADER(FFluidMathUpdatePositions,                  "/Shaders/Compute/FluidMath.usf", "UpdatePositions", SF_Compute);

    // ... add new implemenations here
}

// Global Shader Buffers
//IMPLEMENT_STATIC_AND_SHADER_UNIFORM_BUFFER_STRUCT()
IMPLEMENT_UNIFORM_BUFFER_STRUCT(FFluidVolume, "FluidVolume");
IMPLEMENT_UNIFORM_BUFFER_STRUCT(FFluidVolumeLocal, "Bounds");
IMPLEMENT_UNIFORM_BUFFER_STRUCT(FFluidEnvironment, "Environment");

namespace RenderDispatch
{
    FRDGPassRef MarkDensityBricks(FRDGBuilder& GraphBuilder, FGlobalShaderMap* GlobalShaderMap, const FRenderBrickMarkParams& Params)
    {
        using ShaderType = Shaders::FRenderBrickMarkShader;
        ShaderType::FParameters* PassParameters = GraphBuilder.AllocParameters<ShaderType::FParameters>();
        *PassParameters = Params;
        TShaderMapRef<ShaderType> ComputeShader(GlobalShaderMap);
        // B-039: one thread per alive particle, from the simulation's indirect arguments (groups of 32).
        return FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("Atlas MarkDensityBricks"), ERDGPassFlags::Compute,
            ComputeShader, PassParameters, Params.IndirectArgs.GetBuffer(), 0);
    }

    FRDGPassRef GenerateFlowMap(FRDGBuilder& GraphBuilder, FGlobalShaderMap* GlobalShaderMap, const FRenderFlowParams& Params)
    {
        using ShaderType = Shaders::FRenderFlowShader;
        ShaderType::FParameters* PassParameters = GraphBuilder.AllocParameters<ShaderType::FParameters>();
        *PassParameters = Params;
        TShaderMapRef<ShaderType> ComputeShader(GlobalShaderMap);
        return FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("Atlas FlowMap %ux%ux%u", Params.FlowMapSize.X, Params.FlowMapSize.Y, Params.FlowMapSize.Z),
            ERDGPassFlags::Compute, ComputeShader, PassParameters, FComputeShaderUtils::GetGroupCount(FIntVector(Params.FlowMapSize), 8));
    }

    FRDGPassRef BuildFluidRegion(FRDGBuilder& GraphBuilder, FGlobalShaderMap* GlobalShaderMap, const FFluidRegionParams& Params)
    {
        using ShaderType = Shaders::FFluidRegionShader;
        ShaderType::FParameters* PassParameters = GraphBuilder.AllocParameters<ShaderType::FParameters>();
        *PassParameters = Params;
        TShaderMapRef<ShaderType> ComputeShader(GlobalShaderMap);
        return FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("Atlas FluidRegion %ux%ux%u", Params.RegionBrickCount.X, Params.RegionBrickCount.Y, Params.RegionBrickCount.Z),
            ERDGPassFlags::Compute, ComputeShader, PassParameters, FComputeShaderUtils::GetGroupCount(FIntVector(Params.RegionBrickCount), 4));
    }

    FRDGPassRef Upsample(FRDGBuilder& GraphBuilder, FGlobalShaderMap* GlobalShaderMap, const FFluidUpsampleParams& Params, bool bWriteFluidDepth)
    {
        using ShaderType = Shaders::FFluidUpsampleShader;
        ShaderType::FParameters* PassParameters = GraphBuilder.AllocParameters<ShaderType::FParameters>();
        *PassParameters = Params;
        ShaderType::FPermutationDomain Permutation;
        Permutation.Set<ShaderType::FWriteFluidDepth>(bWriteFluidDepth);
        TShaderMapRef<ShaderType> ComputeShader(GlobalShaderMap, Permutation);
        const FIntPoint DispatchSize = Params.DispatchMax - Params.DispatchMin;
        return FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("Atlas Upsample x%d %dx%d", Params.Downsample, DispatchSize.X, DispatchSize.Y),
            ERDGPassFlags::Compute, ComputeShader, PassParameters, FComputeShaderUtils::GetGroupCount(DispatchSize, 8));
    }
    FRDGPassRef CopyDepth(FRDGBuilder& GraphBuilder, FGlobalShaderMap* GlobalShaderMap, const FFluidCopyDepthParams& Params)
    {
        using ShaderType = Shaders::FFluidCopyDepthShader;
        ShaderType::FParameters* PassParameters = GraphBuilder.AllocParameters<ShaderType::FParameters>();
        *PassParameters = Params;
        TShaderMapRef<ShaderType> ComputeShader(GlobalShaderMap);
        return FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("Atlas CopyDepth"), ERDGPassFlags::Compute,
            ComputeShader, PassParameters, FComputeShaderUtils::GetGroupCount(Params.DispatchMax - Params.DispatchMin, 8));
    }

    FRDGPassRef GenerateDensityMap(FRDGBuilder& GraphBuilder, FGlobalShaderMap* GlobalShaderMap, FRenderPrepParams Params, bool bHeat)
    {
        RDG_EVENT_SCOPE(GraphBuilder, "Atlas RenderPrep");
    
        using ShaderType = Shaders::FRenderPrepShader;
        ShaderType::FParameters* PassParameters = GraphBuilder.AllocParameters<ShaderType::FParameters>();
        *PassParameters = Params;

        const FIntVector DispatchCount = FComputeShaderUtils::GetGroupCount(FIntVector(Params.DensityMapSize), 8);
        ShaderType::FPermutationDomain Permutation;
        Permutation.Set<ShaderType::FHeat>(bHeat);
        TShaderMapRef<ShaderType> ComputeShader(GlobalShaderMap, Permutation);

        return FComputeShaderUtils::AddPass(
            GraphBuilder,
            RDG_EVENT_NAME("Execute Atlas RenderPrep%s", bHeat ? TEXT(" + heat") : TEXT("")),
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
        FFluidMarchParams Params,
        bool bWriteFluidDepth,
        bool bLowRes)
    {
        RDG_EVENT_SCOPE(GraphBuilder, "Atlas FluidMarch");
    
        using ShaderType = Shaders::FFluidMarchShader;
        ShaderType::FParameters* PassParameters = GraphBuilder.AllocParameters<ShaderType::FParameters>();

        //DensityMap Input
        *PassParameters = Params;

        // Only the pixels the volume's box can cover (B-031), not the whole scene colour texture. B-064 low resolution: one
        // thread per Downsample x Downsample block.
        const FIntPoint DispatchSize = bLowRes ? FIntPoint(Params.LowResSize.X, Params.LowResSize.Y) : Params.DispatchMax - Params.DispatchMin;
        const FIntVector DispatchCount = FComputeShaderUtils::GetGroupCount(DispatchSize, 8);
        ShaderType::FPermutationDomain Permutation;
        Permutation.Set<ShaderType::FWriteFluidDepth>(bWriteFluidDepth && !bLowRes);
        Permutation.Set<ShaderType::FLowRes>(bLowRes);
        TShaderMapRef<ShaderType> ComputeShader(GlobalShaderMap, Permutation);

        return FComputeShaderUtils::AddPass(
            GraphBuilder,
            RDG_EVENT_NAME("Execute Atlas FluidMarch %dx%d%s%s", DispatchSize.X, DispatchSize.Y, bWriteFluidDepth ? TEXT(" +depth") : TEXT(""), bLowRes ? TEXT(" (low res)") : TEXT("")),
            ERDGPassFlags::Compute,
            ComputeShader,
            PassParameters,
            DispatchCount);
    }
}

namespace FluidMathDispatch
{
    namespace
    {
        // THREADS_X of the FluidMath kernels (one thread per particle).
        constexpr uint32 ParticleGroupSize = 32;
        // SCAN_BLOCK_SIZE in CountingSort.usf (512 threads, 2 elements each).
        constexpr uint32 ScanBlockSize = 1024;

        // One thread per ALIVE particle (B-039): indirect dispatch, the group count (ParticleGroupSize threads each) comes
        // from the GPU-side alive count (FinalizeParticleCount), so nothing waits for the GPU and an empty pool costs nothing.
        template <typename ShaderType>
        FRDGPassRef AddParticlePass(FRDGBuilder& GraphBuilder, FGlobalShaderMap* GlobalShaderMap, const typename ShaderType::FParameters& Params, FRDGEventName&& PassName,
            const typename ShaderType::FPermutationDomain& Permutation = typename ShaderType::FPermutationDomain())
        {
            typename ShaderType::FParameters* PassParameters = GraphBuilder.AllocParameters<typename ShaderType::FParameters>();
            *PassParameters = Params;
            TShaderMapRef<ShaderType> ComputeShader(GlobalShaderMap, Permutation);

            return FComputeShaderUtils::AddPass(
                GraphBuilder,
                MoveTemp(PassName),
                ERDGPassFlags::Compute,
                ComputeShader,
                PassParameters,
                Params.IndirectArgs.GetBuffer(),
                0);
        }
    }

    FRDGPassRef EmitParticles(FRDGBuilder& GraphBuilder, FGlobalShaderMap* GlobalShaderMap, const FFluidEmitParams& Params)
    {
        using ShaderType = Shaders::FFluidMathEmitParticles;
        ShaderType::FParameters* PassParameters = GraphBuilder.AllocParameters<ShaderType::FParameters>();
        *PassParameters = Params;
        TShaderMapRef<ShaderType> ComputeShader(GlobalShaderMap);
        return FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("Atlas EmitParticles (%u)", Params.NumToEmit),
            ERDGPassFlags::Compute, ComputeShader, PassParameters,
            FIntVector(FMath::DivideAndRoundUp(FMath::Max(Params.NumToEmit, 1u), ParticleGroupSize), 1, 1));
    }

    FRDGPassRef FinalizeParticleCount(FRDGBuilder& GraphBuilder, FGlobalShaderMap* GlobalShaderMap, const FFluidFinalizeCountParams& Params)
    {
        using ShaderType = Shaders::FFluidMathFinalizeParticleCount;
        ShaderType::FParameters* PassParameters = GraphBuilder.AllocParameters<ShaderType::FParameters>();
        *PassParameters = Params;
        TShaderMapRef<ShaderType> ComputeShader(GlobalShaderMap);
        return FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("Atlas FinalizeParticleCount"),
            ERDGPassFlags::Compute, ComputeShader, PassParameters, FIntVector(1, 1, 1));
    }

    FRDGPassRef CompactParticleCount(FRDGBuilder& GraphBuilder, FGlobalShaderMap* GlobalShaderMap, const FFluidCompactCountParams& Params)
    {
        using ShaderType = Shaders::FFluidMathCompactParticleCount;
        ShaderType::FParameters* PassParameters = GraphBuilder.AllocParameters<ShaderType::FParameters>();
        *PassParameters = Params;
        TShaderMapRef<ShaderType> ComputeShader(GlobalShaderMap);
        return FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("Atlas CompactParticleCount"),
            ERDGPassFlags::Compute, ComputeShader, PassParameters, FIntVector(1, 1, 1));
    }

    FRDGPassRef ExternalForces(FRDGBuilder& GraphBuilder, FGlobalShaderMap* GlobalShaderMap, FFluidMathParams Params)
    {
        return AddParticlePass<Shaders::FFluidMathExternalForces>(GraphBuilder, GlobalShaderMap, Params, RDG_EVENT_NAME("Atlas ExternalForces"));
    }

    FRDGPassRef UpdateSpatialLookup(FRDGBuilder& GraphBuilder, FGlobalShaderMap* GlobalShaderMap, FFluidMathParams Params)
    {
        return AddParticlePass<Shaders::FFluidMathUpdateSpatialLookup>(GraphBuilder, GlobalShaderMap, Params, RDG_EVENT_NAME("Atlas CountCells"));
    }

    void ScanExclusive(FRDGBuilder& GraphBuilder, FGlobalShaderMap* GlobalShaderMap, FRDGBufferRef Data, uint32 Count)
    {
        if (Count == 0) return;

        // Level 0: scan every block of ScanBlockSize elements in place, write each block's total to BlockSums.
        // If there is more than one block, scan the block totals (recursively, 262144 -> 256 -> 1) and add them back.
        const uint32 NumBlocks = FMath::DivideAndRoundUp(Count, ScanBlockSize);
        FRDGBufferRef BlockSums = GraphBuilder.CreateBuffer(
            FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), NumBlocks), TEXT("Atlas ScanBlockSums"));

        FRDGBufferUAVRef DataUAV = GraphBuilder.CreateUAV(Data);
        FRDGBufferUAVRef BlockSumsUAV = GraphBuilder.CreateUAV(BlockSums);
        {
            Shaders::FFluidScanBlocks::FParameters* PassParameters = GraphBuilder.AllocParameters<Shaders::FFluidScanBlocks::FParameters>();
            PassParameters->ScanData = DataUAV;
            PassParameters->ScanBlockSums = BlockSumsUAV;
            PassParameters->ScanCount = Count;
            TShaderMapRef<Shaders::FFluidScanBlocks> ComputeShader(GlobalShaderMap);
            FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("Atlas ScanBlocks %u", Count), ERDGPassFlags::Compute,
                ComputeShader, PassParameters, FIntVector(NumBlocks, 1, 1));
        }

        if (NumBlocks > 1)
        {
            ScanExclusive(GraphBuilder, GlobalShaderMap, BlockSums, NumBlocks);

            Shaders::FFluidScanAddBlockOffsets::FParameters* PassParameters = GraphBuilder.AllocParameters<Shaders::FFluidScanAddBlockOffsets::FParameters>();
            PassParameters->ScanData = DataUAV;
            PassParameters->ScanBlockSums = BlockSumsUAV;
            PassParameters->ScanCount = Count;
            TShaderMapRef<Shaders::FFluidScanAddBlockOffsets> ComputeShader(GlobalShaderMap);
            FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("Atlas ScanAddBlockOffsets %u", Count), ERDGPassFlags::Compute,
                ComputeShader, PassParameters, FIntVector(NumBlocks, 1, 1));
        }
    }

    FRDGPassRef ReorderParticles(FRDGBuilder& GraphBuilder, FGlobalShaderMap* GlobalShaderMap, const FFluidReorderParams& Params)
    {
        return AddParticlePass<Shaders::FFluidMathReorderParticles>(GraphBuilder, GlobalShaderMap, Params, RDG_EVENT_NAME("Atlas ReorderParticles"));
    }

    FRDGPassRef CalculateDensity(FRDGBuilder& GraphBuilder, FGlobalShaderMap* GlobalShaderMap, FFluidMathParams Params)
    {
        return AddParticlePass<Shaders::FFluidMathCalculateDensity>(GraphBuilder, GlobalShaderMap, Params, RDG_EVENT_NAME("Atlas CalculateDensity"));
    }

    FRDGPassRef CalculatePressureForce(FRDGBuilder& GraphBuilder, FGlobalShaderMap* GlobalShaderMap, FFluidMathParams Params, bool bSurfaceTension)
    {
        using ShaderType = Shaders::FFluidMathCalculatePressureForce;
        ShaderType::FPermutationDomain Permutation;
        Permutation.Set<ShaderType::FSurfaceTension>(bSurfaceTension);
        return AddParticlePass<ShaderType>(GraphBuilder, GlobalShaderMap, Params,
            RDG_EVENT_NAME("Atlas CalculatePressureForce%s", bSurfaceTension ? TEXT(" + surface tension") : TEXT("")), Permutation);
    }

    FRDGPassRef ViscosityIteration(FRDGBuilder& GraphBuilder, FGlobalShaderMap* GlobalShaderMap, const FFluidViscosityParams& Params, uint32 Iteration, uint32 NumIterations)
    {
        return AddParticlePass<Shaders::FFluidMathViscosityIteration>(GraphBuilder, GlobalShaderMap, Params,
            Params.ViscosityExplicit ? RDG_EVENT_NAME("Atlas Viscosity (explicit)") : RDG_EVENT_NAME("Atlas Viscosity (implicit %u/%u)", Iteration + 1, NumIterations));
    }

    FRDGPassRef UpdatePositions(FRDGBuilder& GraphBuilder, FGlobalShaderMap* GlobalShaderMap, FFluidMathParams Params)
    {
        return AddParticlePass<Shaders::FFluidMathUpdatePositions>(GraphBuilder, GlobalShaderMap, Params, RDG_EVENT_NAME("Atlas UpdatePositions (%u colliders)", Params.NumColliders));
    }
}
