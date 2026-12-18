# Performance (Atlas fluid)

How to measure the fluid's GPU cost, and the numbers the M13 work (B-060 to B-063) was measured with.

## How to run the benchmark

```
bench.bat                                   all scenes, 3 runs each (about 30 min)
bench.bat -Scenes pool64,dambreak -Runs 2   only some scenes
bench.bat -Label "before my change"         label shown in the report
bench.bat -Extra '-ExecCmds="Atlas.Sleep 0"'   extra command line arguments for every run
```

- Build the editor first (`build_editor.bat`) and close the editor: every run starts its own headless game process
  (`UnrealEditor-Cmd -game -RenderOffscreen -benchmark -fps=60`, 1920x1080), so every frame advances the fluid by exactly
  one 1/60 s step.
- The report goes to `Saved/AtlasBench/<date-time>/report.md` (and `report.csv`, plus the raw CSV profile, log, particle
  counts and GPU memory per volume of every run). Compare two reports to compare two builds.
- The fluid render quality is fixed at `Atlas.Quality 3` (Epic) for the runs, so your saved scalability settings do not
  change the numbers. `-Extra '-AtlasBenchQuality=1'` measures another level.
- **Use an idle GPU.** Before every run the script checks the GPU load of other programs (Windows GPU counters and
  `nvidia-smi`), waits up to a minute, and marks the run BUSY in the report if the GPU stays busy. A game in the
  background (World of Warcraft at ~50 % GPU during M13) inflates the median frame times 2-10x. The report therefore also
  has a 10th-percentile ("fast frames") table: background load only ever adds time, so p10 stays comparable between
  builds when an idle GPU cannot be had. On an idle GPU, quote the medians.
- In PIE or a game the same scenes run from the console: `Atlas.Bench <scene> [frames]` (writes
  `Saved/AtlasBench/Console_<time>/`, does not exit). `Atlas.Bench` without a scene lists them.

### Scenes

| Scene | What | Sleep |
|---|---|---|
| `pool64` | 64x64x64 = 262144 particle water pool, settled 600 frames before the capture | off (solver cost every frame) |
| `dambreak` | 132480 particle water column released in one corner of a long box, captured right away | off |
| `river` | volume-face emitter into a long box with a sink at the far end (about 70000 alive particles) | default |
| `small10` | 10 small settled pools (3072 particles each) | default: they fall asleep during the warm-up |
| `small10awake` | the same 10 pools with sleep off: what they cost without B-061 | off |
| `showcase` | `RenderTestGym` as it is | as placed in the map |

### What the numbers mean

GPU stats (exclusive time, ms per frame) per Atlas pass: `SimEmit` (emitters), `SimForces` (gravity + external forces),
`SimSort` (spatial hash counting sort + reorder), `SimDensity`, `SimPressure` (incl. surface tension), `SimViscosity`,
`SimIntegrate` (positions, walls, colliders), `Simulation` (the rest of the sim scope: clears, readbacks),
`RenderDensityMap` (particles -> 3D density texture), `RenderMarch` (raymarch + upsample), `Rendering` (the rest).
"Sim" / "Render" are the per-frame sums. With several steps per frame (speed substeps, catch-up steps) one frame contains
several sim chains, so the sim sum of a splashing scene varies from frame to frame.

GPU memory per volume = the persistent resources (particle buffers, spatial lookup, density / heat / flow maps); the
transient per-frame buffers are not included.

## M13 results (RTX 3090, D3D12, 1920x1080)

All M13 measurements were taken while World of Warcraft kept the GPU at 40-60 % (it could not be closed from here), so
the medians are not trustworthy. The tables below use the 10th percentile over frames, per run, then the median over
runs (2-4 runs per variant, A and B interleaved with the same binaries, only the shaders swapped). The run-to-run spread
of these p10 values was 1-3 %.

### B-063: neighbour search walks 9 rows instead of 27 cells

`HashKey1` = 1 (was 467) gives the three cells x-1, x, x+1 of a row consecutive hash keys, so their particles are one
contiguous range of the sorted buffers. Density, pressure and viscosity walk 9 such ranges instead of 27 per-cell
ranges (with a per-cell fallback where the keys wrap around the table). Same neighbours, same maths; only the summation
order changes.

| Scene | Pass | Before (ms) | After (ms) | Change |
|---|---|---|---|---|
| pool64 (262144) | SimDensity | 0.345 | 0.250 | -28 % |
| | SimPressure | 1.341 | 1.140 | -15 % |
| | SimViscosity | 0.695 | 0.555 | -20 % |
| | **Sim total** | **2.533** | **2.072** | **-18 %** |
| | RenderDensityMap | 0.602 | 0.577 | -4 % |
| dambreak (132480) | SimDensity | 0.368 | 0.248 | -33 % |
| | SimPressure | 1.327 | 1.079 | -19 % |
| | SimViscosity | 0.712 | 0.544 | -24 % |
| | **Sim total** | **2.591** | **2.015** | **-22 %** |
| | RenderDensityMap | 0.704 | 0.667 | -5 % |
| river (~69500) | SimDensity | 0.101 | 0.070 | -31 % |
| | SimPressure | 0.353 | 0.296 | -16 % |
| | SimViscosity | 0.189 | 0.150 | -21 % |
| | **Sim total** | **0.714** | **0.588** | **-18 %** |

Behaviour check (same runs): alive particles identical (pool64 262144, dambreak 132480, river 69536-69569 in both), mean
particle speed at the end of the capture equal within run-to-run noise (pool64 5.1-5.3, dambreak 30.0-30.2, river
48.3 units/s in both variants).

### B-062: particle data

- `SpatialIndices` (12 bytes per particle, written by the reorder, never read) removed, and the transient per-particle
  cell record shrunk from 12 to 8 bytes: pool64 30.0 -> 27.0 MB GPU memory. No measurable time change (the reorder write
  was a small part of `SimSort`, 0.065 ms at 262144 particles).
- Tried and reverted: density + near density packed into one float2 buffer (one load per neighbour in the pressure pass
  instead of two). No measurable change (pressure 1.140 -> 1.135 ms at pool64, within noise), so the code stayed as it
  was.

### B-061: sleep

`small10` (10 settled pools, 3072 particles each): all 10 fall asleep after about 8.5 s of warm-up (mean particle speed
below 0.3 smoothing radii per second); after that their simulation costs 0 ms (no sim passes are dispatched) and only the
rendering remains (1.4 ms for 10 volumes at Epic). Without sleep (`small10awake`) the same scene costs the full solver
every frame; see the full report below.

### Where the time goes now (pool64, p10)

Pressure 55 %, viscosity 27 %, density 12 %, sort 3 %, forces + integrate 2 %. Everything that is left is the
neighbour loops; the next big step would be fewer neighbour passes (see B-063 in `BACKLOG.md`).

## Idle-GPU baseline (2026-12-18, after M13 incl. B-064)

`bench.bat -Label "idle baseline 2026-12-18"`, all 18 runs on an idle GPU (0-5 % load before each run), `Atlas.Quality 3`
(Epic), RTX 3090, 1920x1080. Report: `Saved/AtlasBench/20261218-163608/report.md` on Robin's machine. **This is the
reference table: compare later builds against it.**

| Scene | Particles | GPU mem (MB) | Sleeping | Sim median (ms) | Render median (ms) | Sim p10 | Render p10 | GPU total median (ms) |
|---|---|---|---|---|---|---|---|---|
| pool64 | 262144 | 27.0 | 0 | 1.87 | 0.99 | 1.82 | 0.93 | 7.28 |
| dambreak | 132480 | 18.6 | 0 | 1.98 | 1.71 | 1.82 | 1.14 | 8.43 |
| river | 69553 / 120000 | 16.6 | 0 | 0.55 | 1.34 | 0.52 | 1.31 | 6.38 |
| small10 | 10 x 3072 | 62.5 | 10 | 0 | 1.30 | 0 | 1.29 | 5.73 |
| small10awake | 10 x 3072 | 62.5 | 0 | 2.16 | 8.18 | 1.89 | 8.10 | 14.88 |
| showcase (RenderTestGym) | 75448 in 5 volumes | 58.5 | 3 | 0.43 | 2.47 | 0.37 | 2.42 | 6.58 |

Per pass, pool64 median: density 0.23, pressure 1.03, viscosity 0.50, sort 0.06, render density map 0.52, march 0.47 ms.
The biggest remaining cost is the density map of many small awake volumes (small10awake: 6.8 ms for 10 volumes).

## Full report after M13 (BUSY GPU, superseded by the idle baseline above)

See `Saved/AtlasBench/m13_after/report.md` on Robin's machine (not committed). Summary:

`bench.bat -Runs 3`, 2026-12-17 22:58, after B-061/B-062/B-063, `Atlas.Quality 3`. 10 of 18 runs were BUSY
(World of Warcraft at 20-66 % GPU), worst for pool64 and dambreak (92-97 % total load): their medians are 5-10x too high
and even their p10 is inflated (use the B-063 table above for those two). small10awake and showcase ran on an idle GPU.

| Scene | Particles | GPU mem (MB) | Sleeping | Sim median (ms) | Render median (ms) | Sim p10 | Render p10 | GPU total median (ms) |
|---|---|---|---|---|---|---|---|---|
| pool64 (BUSY) | 262144 | 27.0 | 0 | (17.0) | (11.0) | 7.28 | 1.47 | (64.1) |
| dambreak (BUSY) | 132480 | 18.6 | 0 | (20.5) | (17.7) | 4.15 | 4.41 | (79.4) |
| river (BUSY, light) | 69558 / 120000 | 16.6 | 0 | 0.61 | 1.49 | 0.58 | 1.45 | 13.4 |
| small10 (BUSY, light) | 10 x 3072 | 62.5 | 10 | 0 | 1.38 | 0 | 1.36 | 6.0 |
| small10awake | 10 x 3072 | 62.5 | 0 | 2.29 | 8.64 | 2.00 | 8.51 | 15.6 |
| showcase (RenderTestGym) | 75448 in 5 volumes | 58.5 | 3 | 0.46 | 2.61 | 0.39 | 2.55 | 6.5 |

Sleep (B-061), small10 vs small10awake: 10 settled pools cost 2.29 ms sim + 8.64 ms render awake and 0 ms sim + 1.38 ms
render asleep (the density maps are not rebuilt while a volume sleeps: RenderDensityMap 7.1 ms -> 0). GPU total
15.6 -> 6.0 ms. Remaining cost of a sleeping volume: its raymarch (~0.12 ms each at Epic).

Observation for rendering: an awake small volume's density map costs ~0.7 ms at Epic (small10awake RenderDensityMap
7.1 ms for 10 volumes of 3072 particles), more than its whole simulation (0.23 ms).
