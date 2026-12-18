@echo off
REM B-060: Atlas benchmark. Runs the benchmark scenes headless (no editor window) and writes a report to
REM Saved\AtlasBench\<date-time>\report.md (+ report.csv, one CSV profile per run). Takes about 10-15 minutes.
REM Close the editor and any game first: other programs on the GPU make the numbers worthless (the report warns).
REM Build the editor first (build_editor.bat). See Docs\Performance.md.
REM
REM   bench.bat                                  all scenes, 3 runs each
REM   bench.bat -Scenes pool64,river -Runs 5     some scenes
REM   bench.bat -Label "before my change"        label shown in the report

call "%~dp0\vars.bat"
powershell -NoProfile -ExecutionPolicy Bypass -File "%ROOTDIR%\Plugins\ParticleBasedFluidSimulation\Scripts\AtlasBench.ps1" -Project "%UPROJECT_PATH%" -Editor "%UE5_EDITOR_CMD_EXE%" %*
