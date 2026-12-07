@echo off
setlocal EnableExtensions EnableDelayedExpansion

set "ROOT=%~dp0"
set "SOURCE_DIR=%ROOT:~0,-1%"
set "VCVARS=D:\CODING\SDKs\EWDK\Program Files\Microsoft Visual Studio\18\BuildTools\VC\Auxiliary\Build\vcvars64.bat"
set "BUILD_DIR=%ROOT%Build\Release"

if not exist "%VCVARS%" (
    echo ERROR: vcvars64.bat not found:
    echo   %VCVARS%
    set "ERR=1"
    goto :fail
)

call "%VCVARS%"
if errorlevel 1 (
    set "ERR=!ERRORLEVEL!"
    echo ERROR: vcvars64.bat failed. Exit code: !ERR!
    goto :fail
)

where cl.exe >nul 2>nul || (echo ERROR: cl.exe not found after vcvars64.bat & set "ERR=1" & goto :fail)
where cmake.exe >nul 2>nul || (echo ERROR: cmake.exe not found & set "ERR=1" & goto :fail)
where ninja.exe >nul 2>nul || (echo ERROR: ninja.exe not found & set "ERR=1" & goto :fail)

cd /d "%ROOT%"
if errorlevel 1 (
    set "ERR=!ERRORLEVEL!"
    goto :fail
)

cmake -S "%SOURCE_DIR%" -B "%BUILD_DIR%" -G Ninja -DCMAKE_BUILD_TYPE=Release
if errorlevel 1 (
    set "ERR=!ERRORLEVEL!"
    echo ERROR: CMake configure failed. Exit code: !ERR!
    goto :fail
)

cmake --build "%BUILD_DIR%" --parallel
if errorlevel 1 (
    set "ERR=!ERRORLEVEL!"
    echo ERROR: build failed. Exit code: !ERR!
    goto :fail
)

ctest --test-dir "%BUILD_DIR%" --output-on-failure
if errorlevel 1 (
    set "ERR=!ERRORLEVEL!"
    echo ERROR: tests failed. Exit code: !ERR!
    goto :fail
)

"%BUILD_DIR%\gowtex.exe" --help >nul
if errorlevel 1 (
    set "ERR=!ERRORLEVEL!"
    echo ERROR: gowtex.exe --help failed. Exit code: !ERR!
    goto :fail
)

echo.
echo Build completed successfully:
echo   %BUILD_DIR%\gowtex.exe
echo   %BUILD_DIR%\GOW Texture Viewer.exe
pause
exit /b 0

:fail
if not defined ERR set "ERR=1"
echo.
echo ============================================================
echo BUILD SCRIPT FAILED
echo Exit code: !ERR!
echo ============================================================
pause
exit /b !ERR!
