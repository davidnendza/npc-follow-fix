@echo off
rem Builds npc_follow.dll with Ninja and the MSVC x64 tools (same setup as ladder_grab).
if "%SWML_SDK_DIR%"=="" set "SWML_SDK_DIR=C:/code/Stormworks/vendor/swml/sdk"
if "%VCVARS%"=="" set "VCVARS=C:\Program Files (x86)\Microsoft Visual Studio\2019\BuildTools\VC\Auxiliary\Build\vcvars64.bat"
call "%VCVARS%" >nul || exit /b 1
cd /d "%~dp0"
if not exist build\build.ninja python -m cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_MAKE_PROGRAM=ninja -DSWML_SDK_DIR="%SWML_SDK_DIR%" || exit /b 1
python -m cmake --build build || exit /b 1
