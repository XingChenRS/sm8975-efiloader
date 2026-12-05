@echo off
setlocal
REM Usage:
REM   build_loader.bat <PRODUCT_NAME> <SFB_MINIMAL_BUILD:0|1> <ENABLE_PMIC_WDOG_DISABLE:0|1> <ENABLE_NVRAM_PERSIST:0|1> <OUT_EFI_PATH>

set PRODUCT_NAME=%~1
set SFB_MINIMAL_BUILD=%~2
set ENABLE_PMIC_WDOG_DISABLE=%~3
set ENABLE_NVRAM_PERSIST=%~4
set OUT_EFI_PATH=%~5

if "%PRODUCT_NAME%"=="" set PRODUCT_NAME=sm8975
if "%SFB_MINIMAL_BUILD%"=="" set SFB_MINIMAL_BUILD=0
if "%ENABLE_PMIC_WDOG_DISABLE%"=="" set ENABLE_PMIC_WDOG_DISABLE=0
if "%ENABLE_NVRAM_PERSIST%"=="" set ENABLE_NVRAM_PERSIST=0

set SCRIPT_DIR=%~dp0
for %%I in ("%SCRIPT_DIR%..") do set REPO_ROOT=%%~fI
set UEFI_DIR=%REPO_ROOT%\vendor\gbl_root_canoe\submodules\uefi
set WORKSPACE=%UEFI_DIR%\edk2

if not exist "%WORKSPACE%\BaseTools\Bin\Win32\GenFw.exe" (
  echo [INFO] EDK2 BaseTools not found, building once...
  call "%SCRIPT_DIR%build_basetools.bat"
  if errorlevel 1 exit /b 1
)

xcopy "%UEFI_DIR%\Conf" "%WORKSPACE%\Conf\" /E /I /Y >nul

set EDK_TOOLS_PATH=%WORKSPACE%\BaseTools
set BASE_TOOLS_PATH=%WORKSPACE%\BaseTools
set CONF_PATH=%WORKSPACE%\Conf
set PYTHON_COMMAND=python
set PYTHONPATH=%WORKSPACE%\BaseTools\Source\Python;%SCRIPT_DIR%pyshim
set PYTHONWARNINGS=ignore::SyntaxWarning

if not defined ANDROID_NDK_ROOT set ANDROID_NDK_ROOT=%LOCALAPPDATA%\Android\Sdk\ndk\30.0.16248370
set CLANG35_BIN=%ANDROID_NDK_ROOT%\toolchains\llvm\prebuilt\windows-x86_64\bin\
REM tools_def parses *_CLANG35_*_*_DLL = ENV(CLANG35_DLL). If it is empty, BaseTools
REM prepends an empty entry to PATH (leading ';') and cmd then fails to resolve
REM extensionless tools such as Trim by name on Windows 11.
if not defined CLANG35_DLL set CLANG35_DLL=%CLANG35_BIN%
set MAKEPATH=%ANDROID_NDK_ROOT%\prebuilt\windows-x86_64\bin\
set FUSE_LD=lld
set CLANG_EXTRA_DLINK_FLAGS=-Wl,--no-relax -Wl,--apply-dynamic-relocs
set PATH=%WORKSPACE%\BaseTools\Bin\Win32;%WORKSPACE%\BaseTools\BinWrappers\WindowsLike;%CLANG35_BIN%;%MAKEPATH%;%PATH%

cd /d "%WORKSPACE%"
if exist Build\RELEASE_CLANG35 rmdir /s /q Build\RELEASE_CLANG35

python "%WORKSPACE%\BaseTools\Source\Python\build\build.py" ^
  -p "%WORKSPACE%\QcomModulePkg\QcomModulePkg.dsc" ^
  -a AARCH64 ^
  -t CLANG35 ^
  -b RELEASE ^
  -n 8 ^
  -D ABL_OUT_DIR=Build ^
  -D BOARD_BOOTLOADER_PRODUCT_NAME=%PRODUCT_NAME% ^
  -D SFB_MINIMAL_BUILD=%SFB_MINIMAL_BUILD% ^
  -D ENABLE_PMIC_WDOG_DISABLE=%ENABLE_PMIC_WDOG_DISABLE% ^
  -D ENABLE_NVRAM_PERSIST=%ENABLE_NVRAM_PERSIST% ^
  -D VERIFIED_BOOT_LE=0 ^
  -D TEST_ADAPTER=1 ^
  -D VERIFIED_BOOT_ENABLED=1 ^
  -D ROOT_PARTLABEL_SUPPORT=0 ^
  -D USE_DUMMY_BCC=0 ^
  -D EARLY_ETH_ENABLED=0 ^
  -D AUTO_LVGVM_ABL=0 ^
  -D HIBERNATION_SUPPORT_NO_AES=0 ^
  -D HIBERNATION_SUPPORT_AES=0 ^
  -D HIBERNATION_TZ_ENCRYPTION=0 ^
  -D APPEND_RAM_PARTITIONS_TO_MEM_NODE=0 ^
  -D EARLY_ETH_AS_DLKM=0 ^
  -D BOOTIMAGE_LOAD_VERIFY_IN_PARALLEL=0 ^
  -D AB_RETRYCOUNT_DISABLE=0 ^
  -D TARGET_BOARD_TYPE_AUTO=0 ^
  -D VERITY_LE=0 ^
  -D USER_BUILD_VARIANT=0 ^
  -D DISABLE_PARALLEL_DOWNLOAD_FLASH=0 ^
  -D ENABLE_LE_VARIANT=0 ^
  -D AUTO_PATCH_ABL=0 ^
  -D DISABLE_PRINT=0 ^
  -D WEAR_OS=0 ^
  -D ENABLE_LV_ATOMIC_AB=0 ^
  -D BUILD_USES_RECOVERY_AS_BOOT=0 ^
  -D INIT_BIN=/init ^
  -D NAND_SQUASHFS_SUPPORT=0 ^
  -D BASE_ADDRESS=0x80000000 ^
  -D LINUX_BOOT_CPU_SELECTION_ENABLED=0 ^
  -D TARGET_LINUX_BOOT_CPU_ID=0 ^
  -D DISABLE_DTBO_PARTITION=0 ^
  -D SUPPORT_AB_BOOT_LXC=0 ^
  -D TARGET_SUPPORTS_EARLY_USB_INIT=0 ^
  -D TARGET_AUDIO_FRAEMEWORK=unknown ^
  -D ENABLE_EARLY_SERVICES=0 ^
  -D KERNEL_LOAD_ADDRESS=0 ^
  -D KERNEL_SIZE_RESERVED=0 ^
  -D DISABLE_KERNEL_PROTOCOL=0 ^
  -D NAND_UBI_VOLUME_FLASHING_ENABLED=0 ^
  -D REMOVE_CARVEOUT_REGION=1 ^
  -D QSPA_BOOTCONFIG_ENABLE=1 ^
  -D AUTO_VIRT_ABL=0 ^
  -D DDR_SUPPORTS_SCT_CONFIG=0 ^
  -D CLANG_EXTRA_DLINK_FLAGS="-Wl,--no-relax -Wl,--apply-dynamic-relocs"

if errorlevel 1 exit /b 1

set BUILT_EFI=%WORKSPACE%\Build\RELEASE_CLANG35\AARCH64\LinuxLoader.efi
if not exist "%BUILT_EFI%" (
  echo [ERROR] Build did not produce %BUILT_EFI%
  exit /b 1
)

if not "%OUT_EFI_PATH%"=="" (
  for %%D in ("%OUT_EFI_PATH%") do if not exist "%%~dpD" mkdir "%%~dpD"
  copy /y "%BUILT_EFI%" "%OUT_EFI_PATH%" >nul
  echo [OK] Unified loader copied to %OUT_EFI_PATH%
)
