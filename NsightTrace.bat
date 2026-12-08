@echo off
rem Starts the Release build under Nsight Graphics GPU Trace. Press F11 in the engine to trace
rem a few frames, the metrics are exported to the nsight folder. Quit the engine when done.
setlocal
set "NGFX="
for /d %%D in ("%ProgramFiles%\NVIDIA Corporation\Nsight Graphics *") do set "NGFX=%%D\host\windows-desktop-nomad-x64\ngfx.exe"
if not defined NGFX (
    echo Nsight Graphics is not installed
    pause
    exit /b 1
)
if not exist "%~dp0nsight" mkdir "%~dp0nsight"

"%NGFX%" --activity "GPU Trace Profiler" --exe "%~dp0Release\Release\CEngine.exe" --dir "%~dp0." --output-dir "%~dp0nsight" --start-after-hotkey --limit-to-frames 5 --auto-export
if errorlevel 1 pause
