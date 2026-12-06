
@echo off
setlocal
python Build/Compile.py "%1"
exit

call Shaders\ShaderCompile.bat || exit /b %ERRORLEVEL%

REM --- MSVC env ---
call "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvarsall.bat" x64 || exit /b

echo Compiling project...

if "%1"=="Debug" (
    mkdir Debug
    rem cmake -S . -B Debug -G Ninja -DCMAKE_BUILD_TYPE=Debug
    rem cmake -S . -B NoSteam -G Ninja -DCMAKE_BUILD_TYPE=Debug -DCENGINE_STEAM_AUDIO=OFF
    cmake --build Debug
    start Debug/Debug/CEngine.exe
) else (
    mkdir Release
    rem cmake -S . -B Release -G Ninja -DCMAKE_BUILD_TYPE=Release
    rem cmake -S . -B NoSteam -G Ninja -DCMAKE_BUILD_TYPE=Release -DCENGINE_STEAM_AUDIO=OFF
    cmake --build Release
    start Release/Release/CEngine.exe
)   

exit

echo Build complete.
