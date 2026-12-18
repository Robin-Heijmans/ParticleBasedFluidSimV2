# Rebuilds Content/DemoGym.umap and /Game/DemoGym/* headless with BuildDemoGym.py (see Docs/ContentPipeline.md).
# Usage (repo root, PowerShell): .\Plugins\ParticleBasedFluidSimulation\Scripts\DemoGymBuild.ps1 [-Log <path>]
# Close the editor first: only one Unreal process at a time. Look for "DEMOGYM saved True".
param([string]$Log = "$PSScriptRoot\..\..\..\Saved\Logs\DemoGymBuild.log")
$repo = (Resolve-Path "$PSScriptRoot\..\..\..").Path
if (Get-Process UnrealEditor*, UnrealBuildTool*, ShaderCompileWorker* -ErrorAction SilentlyContinue) { 'UNREAL RUNNING - abort'; exit 1 }
$exe = 'C:\Program Files\Epic Games\UE_5.5\Engine\Binaries\Win64\UnrealEditor-Cmd.exe'
$a = @("`"$repo\fluid_simulation.uproject`"", '-run=pythonscript', "-script=`"$PSScriptRoot\BuildDemoGym.py`"",
       '-EnablePlugins=PythonScriptPlugin,EditorScriptingUtilities,GeometryScripting', '-unattended', '-nosplash', '-nullrhi', "-abslog=`"$Log`"")
$p = Start-Process -FilePath $exe -ArgumentList $a -PassThru -Wait -WindowStyle Hidden
"exit $($p.ExitCode)"
Select-String -CaseSensitive -Path $Log -Pattern "DEMOGYM |Error|Traceback|Exception|line [0-9]" |
    Where-Object { $_.Line -notmatch 'aqProf|Vtune|WinPix' } | Select-Object -First 60 | ForEach-Object { $_.Line }
