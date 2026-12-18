# B-060: Atlas benchmark. Runs the Atlas.Bench scenes headless (one editor process per scene and run), then writes a
# report (report.md + report.csv) with the median (and 10th percentile) GPU time of every Atlas pass, particles and GPU
# memory per scene.
# Normally started through bench.bat at the repo root. See Docs/Performance.md.
#
#   powershell -ExecutionPolicy Bypass -File AtlasBench.ps1 -Project <path\fluid_simulation.uproject> -Editor <UnrealEditor-Cmd.exe>
#       [-Scenes pool64,river] [-Runs 3] [-Out <dir>] [-ResX 1920 -ResY 1080] [-Label "before B-062"] [-NoGpuCheck]
#       [-Extra '-ExecCmds="Atlas.Quality 0"']   (extra command line arguments for every run)
#
# Clean numbers need an idle GPU: before every run the script samples the GPU load of other processes (Windows GPU
# counters, plus nvidia-smi when present). A run that started while another program kept the GPU busy is marked BUSY in
# the report; do not trust those numbers (a game in the background inflated them 10x once).

param(
    [string]$Project = '',
    [string]$Editor = '',
    [string[]]$Scenes = @('pool64', 'dambreak', 'river', 'small10', 'small10awake', 'showcase'),
    [int]$Runs = 3,
    [string]$Out = '',
    [int]$ResX = 1920,
    [int]$ResY = 1080,
    [string]$Label = '',
    [double]$BusyPercent = 10.0,
    [int]$TimeoutSec = 900,
    [string]$Extra = '',
    [switch]$NoGpuCheck
)

$ErrorActionPreference = 'Stop'
# "-Scenes a,b" through bench.bat (powershell -File) arrives as one string.
$Scenes = @($Scenes | ForEach-Object { $_ -split ',' } | ForEach-Object { $_.Trim() } | Where-Object { $_ })

# Map per scene (the scenes themselves are defined in FluidBenchmark.cpp).
$SceneMaps = @{
    'pool64'       = '/Engine/Maps/Templates/Template_Default'
    'dambreak'     = '/Engine/Maps/Templates/Template_Default'
    'river'        = '/Engine/Maps/Templates/Template_Default'
    'small10'      = '/Engine/Maps/Templates/Template_Default'
    'small10awake' = '/Engine/Maps/Templates/Template_Default'
    'showcase'     = '/Game/RenderTestGym'
    'demogym'      = '/Game/DemoGym'
}
# DemoGym (B-041): the volumes of /Game/DemoGym as placed ("showcase" scene in FluidBenchmark.cpp), with a longer warm-up so
# the river and the lava pool have filled. "demogym:<label>[+<label>]" keeps only those volume actors (one area), see
# DemoGymKeep.py, e.g. -Scenes demogym,demogym:Lava_Volcano,demogym:River_BlueWater
$DemoGymWarmup = 900
foreach ($Scene in @($Scenes | Where-Object { $_ -like 'demogym:*' })) { $SceneMaps[$Scene] = '/Game/DemoGym' }

# Pass groups (GPU stats, ParticleLibrary.cpp / FluidExtention.cpp). AtlasSimulation / AtlasRendering are exclusive: what is
# not in one of the groups below them (clears, copies).
$SimStats = @('AtlasSimEmit', 'AtlasSimForces', 'AtlasSimSort', 'AtlasSimDensity', 'AtlasSimPressure', 'AtlasSimViscosity', 'AtlasSimIntegrate', 'AtlasSimulation')
$RenderStats = @('AtlasRenderDensityMap', 'AtlasRenderMarch', 'AtlasRendering')

if (-not $Project -or -not (Test-Path $Project)) { throw "Project not found: '$Project' (pass -Project <path to .uproject>)" }
if (-not $Editor -or -not (Test-Path $Editor)) { throw "Editor not found: '$Editor' (pass -Editor <path to UnrealEditor-Cmd.exe>)" }
$ProjectDir = Split-Path -Parent (Resolve-Path $Project)
if (-not $Out) { $Out = Join-Path $ProjectDir ('Saved\AtlasBench\' + (Get-Date -Format 'yyyyMMdd-HHmmss')) }
New-Item -ItemType Directory -Force -Path $Out | Out-Null
$Out = (Resolve-Path $Out).Path

function Get-Median([double[]]$Values) {
    if (-not $Values -or $Values.Count -eq 0) { return [double]::NaN }
    $Sorted = $Values | Sort-Object
    $Mid = [int][math]::Floor($Sorted.Count / 2)
    if ($Sorted.Count % 2 -eq 1) { return [double]$Sorted[$Mid] }
    return ([double]$Sorted[$Mid - 1] + [double]$Sorted[$Mid]) / 2.0
}

# 10th percentile ("fast frames"): another program on the GPU only ever adds time, so this stays comparable between builds
# when a perfectly idle GPU cannot be had. The median is the main number on an idle GPU.
function Get-P10([double[]]$Values) {
    if (-not $Values -or $Values.Count -eq 0) { return [double]::NaN }
    $Sorted = $Values | Sort-Object
    return [double]$Sorted[[int][math]::Max([math]::Ceiling($Sorted.Count * 0.1) - 1, 0)]
}

function Format-Ms([double]$Value) {
    if ([double]::IsNaN($Value)) { return '-' }
    return $Value.ToString('0.000', [Globalization.CultureInfo]::InvariantCulture)
}

# GPU load of other processes right now: per process 3D engine utilisation (Windows counters) and the total from nvidia-smi.
function Get-GpuLoad {
    $Result = [ordered]@{ TotalPercent = 0.0; Top = ''; Source = '' }
    try {
        $Samples = (Get-Counter '\GPU Engine(*engtype_3D)\Utilization Percentage' -SampleInterval 1 -MaxSamples 3 -ErrorAction Stop).CounterSamples
        $ByPid = @{}
        foreach ($S in $Samples) {
            if ($S.InstanceName -match 'pid_(\d+)_') {
                $ProcId = [int]$Matches[1]
                if (-not $ByPid.ContainsKey($ProcId)) { $ByPid[$ProcId] = 0.0 }
                $ByPid[$ProcId] += $S.CookedValue / 3.0
            }
        }
        $Busy = @()
        foreach ($ProcId in $ByPid.Keys) {
            if ($ByPid[$ProcId] -ge 1.0) {
                $Name = (Get-Process -Id $ProcId -ErrorAction SilentlyContinue).ProcessName
                if (-not $Name) { $Name = "pid $ProcId" }
                $Busy += [pscustomobject]@{ Name = $Name; Percent = $ByPid[$ProcId] }
            }
        }
        $Busy = $Busy | Sort-Object Percent -Descending
        $Result.TotalPercent = ($Busy | Measure-Object -Property Percent -Sum).Sum
        if (-not $Result.TotalPercent) { $Result.TotalPercent = 0.0 }
        $Result.Top = (($Busy | Select-Object -First 4) | ForEach-Object { '{0} {1:0}%' -f $_.Name, $_.Percent }) -join ', '
        $Result.Source = 'counters'
    } catch {
        $Result.Source = 'no counters'
    }
    $Smi = Get-Command nvidia-smi -ErrorAction SilentlyContinue
    if ($Smi) {
        try {
            $Util = 0.0
            for ($i = 0; $i -lt 3; $i++) {
                $Util += [double](& nvidia-smi --query-gpu=utilization.gpu --format=csv,noheader,nounits | Select-Object -First 1) / 3.0
                Start-Sleep -Milliseconds 300
            }
            $Result.Source += (', nvidia-smi {0:0}%' -f $Util)
            $Result.TotalPercent = [math]::Max($Result.TotalPercent, $Util)
        } catch { }
    }
    return $Result
}

# Reads an Unreal CSV profile. Returns a hashtable column name -> double[] (one value per frame) for the wanted columns.
function Read-CsvProfile([string]$Path, [string[]]$Columns) {
    $Lines = [IO.File]::ReadAllLines($Path)
    # The header is the first line; when stats appeared during the capture Unreal repeats a complete header at the end.
    $HeaderLine = $Lines[0]
    for ($i = $Lines.Count - 1; $i -gt 0; $i--) { if ($Lines[$i].StartsWith('EVENTS,')) { $HeaderLine = $Lines[$i]; break } }
    $Header = $HeaderLine.Split(',')
    $Index = @{}
    for ($c = 0; $c -lt $Header.Count; $c++) { if ($Columns -contains $Header[$c] -and -not $Index.ContainsKey($Header[$c])) { $Index[$Header[$c]] = $c } }
    $Data = @{}
    foreach ($Name in $Columns) { $Data[$Name] = New-Object System.Collections.Generic.List[double] }
    $Inv = [Globalization.CultureInfo]::InvariantCulture
    for ($i = 1; $i -lt $Lines.Count; $i++) {
        $Line = $Lines[$i]
        if ($Line.StartsWith('EVENTS,') -or $Line.StartsWith('[')) { continue }
        $Fields = $Line.Split(',')
        foreach ($Name in $Columns) {
            $Value = 0.0
            if ($Index.ContainsKey($Name) -and $Index[$Name] -lt $Fields.Count) {
                [double]::TryParse($Fields[$Index[$Name]], [Globalization.NumberStyles]::Float, $Inv, [ref]$Value) | Out-Null
            }
            $Data[$Name].Add($Value)
        }
    }
    $Data['__present'] = @($Index.Keys)
    return $Data
}

$GpuStatColumns = @($SimStats + $RenderStats | ForEach-Object { "GPU/$_" })
$Columns = $GpuStatColumns + @('GPU/Total', 'GPUTime', 'FrameTime')

$Commit = ''
try { $Commit = (& git -C $ProjectDir rev-parse --short HEAD 2>$null); if ((& git -C $ProjectDir status --porcelain 2>$null)) { $Commit += ' (uncommitted changes)' } } catch { }

if (Get-Process -Name 'UnrealEditor*' -ErrorAction SilentlyContinue) {
    Write-Warning 'An Unreal Editor is running. Close it for clean numbers (it renders too).'
}

$Results = @()
foreach ($Scene in $Scenes) {
    if (-not $SceneMaps.ContainsKey($Scene)) { Write-Warning "Unknown scene '$Scene', skipped."; continue }
    for ($Run = 1; $Run -le $Runs; $Run++) {
        $Tag = '{0}_r{1}' -f ($Scene -replace '[:+]', '-'), $Run
        $BenchScene = $Scene; $SceneExtra = ''
        if ($Scene -like 'demogym*') {
            $BenchScene = 'showcase'; $SceneExtra = "-AtlasBenchWarmup=$DemoGymWarmup"
            if ($Scene -like 'demogym:*') {
                $Keep = ($PSScriptRoot -replace '\\', '/') + '/DemoGymKeep.py'
                $SceneExtra += " -EnablePlugins=PythonScriptPlugin -ExecCmds=`"py $Keep $($Scene.Substring(8))`""
            }
        }
        $Load = [ordered]@{ TotalPercent = 0.0; Top = ''; Source = 'not checked' }
        if (-not $NoGpuCheck) {
            $Load = Get-GpuLoad
            $Waited = 0
            while ($Load.TotalPercent -gt $BusyPercent -and $Waited -lt 60) {
                Write-Host ("  GPU busy ({0:0}%: {1}), waiting..." -f $Load.TotalPercent, $Load.Top)
                Start-Sleep -Seconds 10; $Waited += 10
                $Load = Get-GpuLoad
            }
        }
        $Busy = $Load.TotalPercent -gt $BusyPercent
        Write-Host ("[{0}] {1} run {2}/{3}{4}" -f (Get-Date -Format 'HH:mm:ss'), $Scene, $Run, $Runs, $(if ($Busy) { '  (GPU BUSY: ' + $Load.Top + ')' } else { '' }))

        $Log = Join-Path $Out "$Tag.log"
        $ArgList = "`"$Project`" $($SceneMaps[$Scene]) -game -RenderOffscreen -windowed -ResX=$ResX -ResY=$ResY -nosound -unattended -nosplash " +
                   "-benchmark -fps=60 -AtlasBench=$BenchScene -AtlasBenchOut=`"$Out`" -AtlasBenchTag=$Tag -abslog=`"$Log`" $SceneExtra $Extra"
        $Start = Get-Date
        $Process = Start-Process -FilePath $Editor -ArgumentList $ArgList -PassThru -WindowStyle Hidden
        $TimedOut = -not $Process.WaitForExit($TimeoutSec * 1000)
        if ($TimedOut) { $Process | Stop-Process -Force; Write-Warning "$Tag timed out after $TimeoutSec s" }

        $Csv = Join-Path $Out "$Tag.csv"
        $Row = [ordered]@{ Scene = $Scene; Run = $Run; Busy = $Busy; Load = ('{0:0}% {1}' -f $Load.TotalPercent, $Load.Top); Ok = $false; Seconds = [int]((Get-Date) - $Start).TotalSeconds }
        if (Test-Path $Csv) {
            $Data = Read-CsvProfile $Csv $Columns
            $Frames = $Data['FrameTime'].Count
            $Skip = [math]::Min(5, [math]::Max($Frames - 1, 0)) # GPU stats arrive a few frames late
            $Sim = @(); $Render = @()
            for ($f = $Skip; $f -lt $Frames; $f++) {
                $s = 0.0; foreach ($Name in $SimStats) { $s += $Data["GPU/$Name"][$f] }; $Sim += $s
                $r = 0.0; foreach ($Name in $RenderStats) { $r += $Data["GPU/$Name"][$f] }; $Render += $r
            }
            foreach ($Name in $Columns) {
                $Values = [double[]]($Data[$Name] | Select-Object -Skip $Skip)
                $Row[$Name] = Get-Median $Values
                $Row["P10 $Name"] = Get-P10 $Values
            }
            $Row['SimMs'] = Get-Median $Sim
            $Row['RenderMs'] = Get-Median $Render
            $Row['P10 SimMs'] = Get-P10 $Sim
            $Row['P10 RenderMs'] = Get-P10 $Render
            $Row['Frames'] = $Frames - $Skip
            $Row['Ok'] = $Frames -gt $Skip
        } else {
            Write-Warning "$Tag wrote no CSV, see $Log"
        }
        $VolumesCsv = Join-Path $Out "${Tag}_volumes.csv"
        if (Test-Path $VolumesCsv) {
            $Volumes = @(Import-Csv $VolumesCsv)
            $Row['Volumes'] = $Volumes.Count
            $Row['Particles'] = ($Volumes | ForEach-Object { [int]$_.alive_particles } | Measure-Object -Sum).Sum
            $Row['Pool'] = ($Volumes | ForEach-Object { [int]$_.pool } | Measure-Object -Sum).Sum
            $Row['MemoryMB'] = ($Volumes | ForEach-Object { [double]::Parse($_.gpu_memory_mb, [Globalization.CultureInfo]::InvariantCulture) } | Measure-Object -Sum).Sum
            $Row['Sleeping'] = ($Volumes | Where-Object { $_.sleeping -eq '1' }).Count
        }
        $MetaFile = Join-Path $Out "${Tag}_meta.txt"
        if (Test-Path $MetaFile) {
            foreach ($Line in [IO.File]::ReadAllLines($MetaFile)) { if ($Line -match '^(gpu|rhi|resolution)=(.*)$') { $Row["meta_$($Matches[1])"] = $Matches[2] } }
        }
        $Results += [pscustomobject]$Row
    }
}

# ---- Report ----
function Get-SceneMedian($Rows, [string]$Name) {
    $Values = @($Rows | Where-Object { $_.Ok -and $_.PSObject.Properties[$Name] -and -not [double]::IsNaN([double]$_.$Name) } | ForEach-Object { [double]$_.$Name })
    return Get-Median $Values
}

$Inv = [Globalization.CultureInfo]::InvariantCulture
$Gpu = ($Results | Where-Object { $_.PSObject.Properties['meta_gpu'] } | Select-Object -First 1).meta_gpu
$Rhi = ($Results | Where-Object { $_.PSObject.Properties['meta_rhi'] } | Select-Object -First 1).meta_rhi
$Res = ($Results | Where-Object { $_.PSObject.Properties['meta_resolution'] } | Select-Object -First 1).meta_resolution

$Md = New-Object System.Text.StringBuilder
[void]$Md.AppendLine("# Atlas benchmark $(Get-Date -Format 'yyyy-MM-dd HH:mm')")
[void]$Md.AppendLine('')
if ($Label) { [void]$Md.AppendLine("Label: **$Label**  ") }
if ($Extra) { [void]$Md.AppendLine("Extra arguments: ``$Extra``  ") }
[void]$Md.AppendLine("Commit: $Commit  ")
[void]$Md.AppendLine("GPU: $Gpu ($Rhi), $Res, $Runs run(s) per scene, values are the median over frames, then over runs (ms).  ")
$BusyRuns = @($Results | Where-Object { $_.Busy })
if ($BusyRuns.Count -gt 0) {
    [void]$Md.AppendLine('')
    [void]$Md.AppendLine("**WARNING: $($BusyRuns.Count) run(s) started while another program used the GPU; do not trust those numbers:** " + (($BusyRuns | ForEach-Object { "$($_.Scene) r$($_.Run) ($($_.Load))" }) -join '; '))
}
[void]$Md.AppendLine('')
[void]$Md.AppendLine('| Scene | Volumes | Particles | Pool | GPU mem (MB) | Sleeping | Sim (ms) | Render (ms) | GPU total (ms) | Frame (ms) | Sim min-max over runs | Sim p10 | Render p10 |')
[void]$Md.AppendLine('|---|---|---|---|---|---|---|---|---|---|---|---|---|')
foreach ($Scene in $Scenes) {
    $Rows = @($Results | Where-Object { $_.Scene -eq $Scene })
    if ($Rows.Count -eq 0) { continue }
    $SimRuns = @($Rows | Where-Object { $_.Ok } | ForEach-Object { [double]$_.SimMs })
    $Spread = if ($SimRuns.Count -gt 0) { '{0}-{1}' -f (Format-Ms ($SimRuns | Measure-Object -Minimum).Minimum), (Format-Ms ($SimRuns | Measure-Object -Maximum).Maximum) } else { '-' }
    $Last = $Rows | Select-Object -Last 1
    $Flag = if (@($Rows | Where-Object { $_.Busy }).Count -gt 0) { ' (BUSY)' } else { '' }
    [void]$Md.AppendLine(('| {0}{1} | {2} | {3} | {4} | {5} | {6} | {7} | {8} | {9} | {10} | {11} | {12} | {13} |' -f $Scene, $Flag, $Last.Volumes, $Last.Particles, $Last.Pool,
        $(if ($Last.MemoryMB -ne $null) { ([double]$Last.MemoryMB).ToString('0.0', $Inv) } else { '-' }), $Last.Sleeping,
        (Format-Ms (Get-SceneMedian $Rows 'SimMs')), (Format-Ms (Get-SceneMedian $Rows 'RenderMs')), (Format-Ms (Get-SceneMedian $Rows 'GPU/Total')),
        (Format-Ms (Get-SceneMedian $Rows 'FrameTime')), $Spread, (Format-Ms (Get-SceneMedian $Rows 'P10 SimMs')), (Format-Ms (Get-SceneMedian $Rows 'P10 RenderMs'))))
}
[void]$Md.AppendLine('')
[void]$Md.AppendLine('Per pass (ms, GPU stats; AtlasSimulation / AtlasRendering = the rest of the sim / render scope: clears, copies):')
[void]$Md.AppendLine('')
$Short = @($SimStats + $RenderStats | ForEach-Object { $_ -replace '^Atlas', '' })
[void]$Md.AppendLine('| Scene | ' + ($Short -join ' | ') + ' |')
[void]$Md.AppendLine('|---|' + (($Short | ForEach-Object { '---' }) -join '|') + '|')
foreach ($Scene in $Scenes) {
    $Rows = @($Results | Where-Object { $_.Scene -eq $Scene })
    if ($Rows.Count -eq 0) { continue }
    $Cells = @($SimStats + $RenderStats | ForEach-Object { Format-Ms (Get-SceneMedian $Rows "GPU/$_") })
    [void]$Md.AppendLine("| $Scene | " + ($Cells -join ' | ') + ' |')
}
[void]$Md.AppendLine('')
[void]$Md.AppendLine('Per pass, 10th percentile over frames ("fast frames", ms; compare these when the GPU was not idle):')
[void]$Md.AppendLine('')
[void]$Md.AppendLine('| Scene | ' + ($Short -join ' | ') + ' |')
[void]$Md.AppendLine('|---|' + (($Short | ForEach-Object { '---' }) -join '|') + '|')
foreach ($Scene in $Scenes) {
    $Rows = @($Results | Where-Object { $_.Scene -eq $Scene })
    if ($Rows.Count -eq 0) { continue }
    $Cells = @($SimStats + $RenderStats | ForEach-Object { Format-Ms (Get-SceneMedian $Rows "P10 GPU/$_") })
    [void]$Md.AppendLine("| $Scene | " + ($Cells -join ' | ') + ' |')
}
[void]$Md.AppendLine('')
[void]$Md.AppendLine('Runs:')
[void]$Md.AppendLine('')
foreach ($R in $Results) {
    [void]$Md.AppendLine(('- {0} r{1}: {2}, sim {3} ms, render {4} ms, {5} frames, {6} s, GPU load before the run: {7}' -f $R.Scene, $R.Run,
        $(if ($R.Ok) { 'ok' } else { 'FAILED' }), (Format-Ms $R.SimMs), (Format-Ms $R.RenderMs), $R.Frames, $R.Seconds, $R.Load))
}
[IO.File]::WriteAllText((Join-Path $Out 'report.md'), $Md.ToString())

# report.csv: one line per scene and statistic (median over runs, min / max of the per-run medians).
$CsvLines = New-Object System.Collections.Generic.List[string]
$CsvLines.Add('scene,stat,median_ms,min_ms,max_ms,runs,busy_runs,particles,pool,gpu_memory_mb,volumes,sleeping') # "P10 <stat>" lines: 10th percentile
foreach ($Scene in $Scenes) {
    $Rows = @($Results | Where-Object { $_.Scene -eq $Scene })
    if ($Rows.Count -eq 0) { continue }
    $Last = $Rows | Select-Object -Last 1
    $BusyCount = @($Rows | Where-Object { $_.Busy }).Count
    foreach ($Name in @('SimMs', 'RenderMs', 'P10 SimMs', 'P10 RenderMs') + $Columns + @($Columns | ForEach-Object { "P10 $_" })) {
        $Values = @($Rows | Where-Object { $_.Ok -and $_.PSObject.Properties[$Name] } | ForEach-Object { [double]$_.$Name })
        if ($Values.Count -eq 0) { continue }
        $CsvLines.Add(('{0},{1},{2},{3},{4},{5},{6},{7},{8},{9},{10},{11}' -f $Scene, $Name, (Format-Ms (Get-Median $Values)),
            (Format-Ms ($Values | Measure-Object -Minimum).Minimum), (Format-Ms ($Values | Measure-Object -Maximum).Maximum), $Values.Count, $BusyCount,
            $Last.Particles, $Last.Pool, $(if ($Last.MemoryMB -ne $null) { ([double]$Last.MemoryMB).ToString('0.0', $Inv) } else { '' }), $Last.Volumes, $Last.Sleeping))
    }
}
[IO.File]::WriteAllLines((Join-Path $Out 'report.csv'), $CsvLines)

Write-Host ''
Write-Host "Report: $(Join-Path $Out 'report.md')"
Get-Content (Join-Path $Out 'report.md') | Select-Object -First 30
