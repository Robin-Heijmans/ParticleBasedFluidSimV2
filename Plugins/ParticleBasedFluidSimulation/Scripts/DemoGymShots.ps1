# Runs /Game/DemoGym in -game -RenderOffscreen with DemoGymShots.py driving cameras/screenshots from DemoGymShots.json.
# Usage: .\Plugins\ParticleBasedFluidSimulation\Scripts\DemoGymShots.ps1 -Name r1 -Out <folder> [-Res 1280x720] [-Extra "-dx12"] [-Shots <list.json>]
# Copies the screenshots to <Out>\<Name>_<i>.png (in time order) and the log to <Out>\<Name>.log, then greps the log.
param([Parameter(Mandatory)][string]$Name, [Parameter(Mandatory)][string]$Out, [string]$Res = "1280x720", [string]$Extra = "", [string]$Shots = "")
$repo = (Resolve-Path "$PSScriptRoot\..\..\..").Path
New-Item -ItemType Directory -Force $Out | Out-Null
if (Get-Process UnrealEditor*, UnrealBuildTool* -ErrorAction SilentlyContinue) { 'UNREAL RUNNING - abort'; exit 1 }
# other GPU users make timings meaningless: report them
& nvidia-smi --query-gpu=utilization.gpu --format=csv,noheader
Get-Process Wow*, *Overwatch* -ErrorAction SilentlyContinue | ForEach-Object { "GPU APP RUNNING: $($_.Name)" }
$exe = 'C:\Program Files\Epic Games\UE_5.5\Engine\Binaries\Win64\UnrealEditor.exe'
$rx, $ry = $Res.Split('x')
$ss = "$repo\Saved\Screenshots\WindowsEditor"
if (Test-Path $ss) { Remove-Item "$ss\*" -Force -ErrorAction SilentlyContinue }
$shot = "$PSScriptRoot\DemoGymShots.py" -replace '\\', '/'
$a = @("`"$repo\fluid_simulation.uproject`"", '/Game/DemoGym', '-game', '-RenderOffscreen', '-unattended', '-nosplash', '-nosound',
       "-ResX=$rx", "-ResY=$ry", '-windowed', "-abslog=`"$Out\$Name.log`"", '-benchmark', '-fps=60', '-EnablePlugins=PythonScriptPlugin',
       "-ExecCmds=`"py $shot $($Shots -replace '\\', '/')`"")
if ($Extra) { $a += $Extra.Split(' ', [System.StringSplitOptions]::RemoveEmptyEntries) }
$sw = [Diagnostics.Stopwatch]::StartNew()
$p = Start-Process -FilePath $exe -ArgumentList $a -PassThru
if (-not $p.WaitForExit(900000)) { $p | Stop-Process -Force; "TIMEOUT" }
$i = 0
Get-ChildItem $ss -Filter *.png -ErrorAction SilentlyContinue | Sort-Object LastWriteTime | ForEach-Object { Copy-Item $_.FullName "$Out\${Name}_$i.png"; $i++ }
"$Name exit $($p.ExitCode) in $([int]$sw.Elapsed.TotalSeconds)s, $i shots"
Select-String -Path "$Out\$Name.log" -Pattern 'ATLASSHOT f|Atlas:|Error|Ensure|leak' | Where-Object { $_.Line -notmatch 'aqProf|Vtune|WinPix' } |
    Select-Object -First 80 | ForEach-Object { $_.Line.Substring([Math]::Min(30, $_.Line.Length)) }
