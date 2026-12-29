@echo off
rem headless network test, needs a configured Debug build (SDL3) and an x64 developer command prompt
pushd "%~dp0.."
if not exist Build\NetTest mkdir Build\NetTest
cl /nologo /std:c11 /arch:AVX2 /Zi /I. /IExtern\SDL3\include Tests\NetTests.c Source\Network\Net.c Source\Network\NetSocket.c Source\Network\Sha256Dispatch.c Extern\SHA-Intrinsics\sha256.c Extern\SHA-Intrinsics\sha256-x86.c /Fo:Build\NetTest\ /Fd:Build\NetTest\ /Fe:Build\NetTest\NetTests.exe /link Debug\Extern\SDL3\SDL3.lib ws2_32.lib || goto :fail
copy /y Debug\Debug\SDL3.dll Build\NetTest\ >nul
Build\NetTest\NetTests.exe %* || goto :fail
popd
exit /b 0
:fail
popd
exit /b 1
