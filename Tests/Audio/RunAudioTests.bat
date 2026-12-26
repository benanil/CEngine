@echo off
rem Headless audio tests, physics geometry events are stubbed. needs a Release build (SDL3, box3d libs)
rem and Extern/steamaudio (downloaded by CMake). run from anywhere: RunAudioTests.bat [test name]
rem   AudioBusTest    outdoor bus routing, low pass filter, peak meters
rem   AudioSteamTest  room + wall occlusion through physics events, reflections, burst
rem   AudioMapTest    runtime events, 30000 body geometry tables, op coalescing, mesh free / clear
rem   AudioShapeTest  hull/sphere/capsule shapes, dedupe, churn, loader stall, forest benchmark
rem                   (AudioShapeTest 1..4 runs one shape in isolation)
setlocal
set ROOT=%~dp0..\..
set OUT=%~dp0bin
set VCVARS=%ProgramFiles%\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvarsall.bat
if not exist "%VCVARS%" set VCVARS=%ProgramFiles%\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvarsall.bat
if not exist "%VCVARS%" ( echo vcvarsall.bat not found & exit /b 1 )
call "%VCVARS%" x64 >nul || exit /b 1
if not exist "%OUT%" mkdir "%OUT%"
copy /y "%ROOT%\Release\Release\SDL3.dll" "%OUT%" >nul
copy /y "%ROOT%\Release\Release\box3d.dll" "%OUT%" >nul
copy /y "%ROOT%\Extern\steamaudio\lib\windows-x64\phonon.dll" "%OUT%" >nul

set SRC="%ROOT%\Source\Audio\Audio.c" "%ROOT%\Source\Audio\AudioMixer.c" "%ROOT%\Source\Audio\AudioClip.c" "%ROOT%\Source\Audio\AudioVorbis.c" "%ROOT%\Source\Audio\AudioSteam.c" "%ROOT%\Source\CTex.c" "%ROOT%\Source\Memory.c" "%ROOT%\Source\Algorithm.c" "%ROOT%\Source\Platform.c" "%ROOT%\Source\FileSystem.c" "%ROOT%\Source\DataStructures\Array.c" "%ROOT%\Extern\tlsf.c" "%~dp0HMImpl.c"
set INC=/I"%ROOT%" /I"%ROOT%\Release\Extern\SDL3\include-revision" /I"%ROOT%\Extern\SDL3\include" /I"%ROOT%\Extern\box3d\include" /I"%ROOT%\Release\Extern\box3d\src"
set LIBS="%ROOT%\Release\Extern\SDL3\SDL3.lib" "%ROOT%\Release\Extern\box3d\src\box3d.lib" "%ROOT%\Extern\steamaudio\lib\windows-x64\phonon.lib" Dbghelp.lib dwmapi.lib
set FLAGS=/nologo /W3 /DWIN32 /D_WINDOWS /DNDEBUG /DAX_ENABLE_LOGGING /DAX_STEAM_AUDIO=1 /DAX_AUDIO_BAKE=1 /O2 -MD /arch:AVX2

set TESTS=AudioBusTest AudioSteamTest AudioMapTest AudioShapeTest
if not "%~1"=="" set TESTS=%~1
set FAILED=0
rem the tests load Assets/Audio relative to the working directory
pushd "%ROOT%"
for %%T in (%TESTS%) do (
    echo ==== %%T
    cl %FLAGS% %INC% "%~dp0%%T.c" %SRC% /Fo"%OUT%\\" /Fe"%OUT%\%%T.exe" /link %LIBS% >"%OUT%\%%T.build.log" || ( echo build failed, see %OUT%\%%T.build.log & set FAILED=1 )
    if exist "%OUT%\%%T.exe" ( "%OUT%\%%T.exe" %2 || set FAILED=1 )
)
popd
exit /b %FAILED%
