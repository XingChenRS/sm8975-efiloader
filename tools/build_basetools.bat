@echo off
setlocal
set SCRIPT_DIR=%~dp0
for %%I in ("%SCRIPT_DIR%..") do set REPO_ROOT=%%~fI
set WORKSPACE=%REPO_ROOT%\vendor\gbl_root_canoe\submodules\uefi\edk2

call "C:\Program Files\Microsoft Visual Studio\18\Professional\VC\Auxiliary\Build\vcvars32.bat"
if errorlevel 1 exit /b 1

set EDK_TOOLS_PATH=%WORKSPACE%\BaseTools
set BASE_TOOLS_PATH=%WORKSPACE%\BaseTools
set PYTHON_COMMAND=python
set _CL_=/wd5294 /WX-

cd /d "%WORKSPACE%\BaseTools\Source\C"
nmake /nologo HOST_ARCH=IA32 "APPLICATIONS=BrotliCompress EfiRom GenCrc32 GenFfs GenFv GenFw GenSec LzmaCompress Split TianoCompress VolInfo DevicePath"
