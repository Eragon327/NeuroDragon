@echo off
rem L0 harness for src/neurodragon/fg/MotionSanitize.cpp (D3D12 debug layer + GPU-based validation).
rem Usage: tests\fg_sanitize\build.bat [outdir]   -> builds and runs sanitize_test.exe, exit code = result
setlocal
set HERE=%~dp0
set OUT=%~1
if "%OUT%"=="" set OUT=%HERE%..\..\build\fg_sanitize_test
if not exist "%OUT%" mkdir "%OUT%"
call "C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 10
cl /nologo /std:c++20 /EHsc /O2 /W3 /utf-8 /I"%HERE%stub" /I"%HERE%..\..\src" "%HERE%sanitize_test.cpp" /Fo"%OUT%\\" /Fe"%OUT%\sanitize_test.exe" /link d3d12.lib dxgi.lib || exit /b 11
"%OUT%\sanitize_test.exe"
exit /b %ERRORLEVEL%
