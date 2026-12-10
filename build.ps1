<#
.SYNOPSIS
  Unified build and packaging entry for SM8975/Qcom EFI Loader (mistyluna&sd nw group).

.DESCRIPTION
  Builds the single-image unified EDK2 BootMenu.efi, the per-target Rust resident
  driver (MemPatchDrv.efi), stages them into dist/<target>/<profile>/qmcs_root,
  and packs a verified 30 MiB 4K-sector FAT12 qmcs image.

.EXAMPLE
  .\build.ps1 -Target redmagic-sm8975 -Profile full
  .\build.ps1 -Target redmagic-sm8975 -Profile minimal
  .\build.ps1 -Target vivo-pd2606 -Profile full
  .\build.ps1 -Target xiaomi-madrid -Profile full
#>
param(
    [Parameter(Mandatory = $false)]
    [ValidateSet("redmagic-sm8975", "vivo-pd2606", "xiaomi-madrid")]
    [string]$Target = "redmagic-sm8975",

    [Parameter(Mandatory = $false)]
    [ValidateSet("full", "minimal")]
    [string]$Profile = "full",

    [Parameter(Mandatory = $false)]
    [int]$PmicWdog = -1,

    [Parameter(Mandatory = $false)]
    [int]$NvramPersist = -1,

    [Parameter(Mandatory = $false)]
    [string]$SignPfx = "",

    [switch]$SkipSign,
    [switch]$SkipDriver,
    [switch]$SkipPack
)

function Find-SignTool {
    $cmd = Get-Command signtool.exe -ErrorAction SilentlyContinue
    if ($cmd) { return $cmd.Source }
    $kits = Get-ChildItem "C:\Program Files (x86)\Windows Kits\10\bin\*\x64\signtool.exe" -ErrorAction SilentlyContinue |
        Sort-Object FullName -Descending | Select-Object -First 1
    if ($kits) { return $kits.FullName }
    return $null
}

function Invoke-AuthenticodeSign([string]$SignToolPath, [string]$PfxPath, [string]$FilePath) {
    & $SignToolPath sign /fd SHA256 /f $PfxPath /v $FilePath | Out-Null
    if ($LASTEXITCODE -ne 0) {
        throw "Authenticode signing failed for $FilePath (exit $LASTEXITCODE)"
    }
    Write-Host "  [SIGN] Authenticode SHA-256 OK -> $FilePath"
}

$ErrorActionPreference = "Stop"
$RepoRoot = Split-Path -Parent $MyInvocation.MyCommand.Path
$TargetCfgPath = Join-Path $RepoRoot "targets\$Target\target.json"
if (-not (Test-Path $TargetCfgPath)) {
    throw "Target config not found: $TargetCfgPath"
}

$Cfg = Get-Content $TargetCfgPath -Raw | ConvertFrom-Json
$MinimalFlag = if ($Profile -eq "minimal") { 1 } else { 0 }
$WdogFlag = if ($PmicWdog -ge 0) { $PmicWdog } else { [int]([bool]$Cfg.loader_options.enable_pmic_wdog_disable) }
$PersistFlag = if ($NvramPersist -ge 0) { $NvramPersist } else { [int]([bool]$Cfg.loader_options.enable_nvram_persist) }
$PatchVariants = @()
if ($Cfg.driver.PSObject.Properties.Name -contains "patch_variants") {
    $PatchVariants = @($Cfg.driver.patch_variants | Where-Object { $_ })
}
$DriverFeatures = (@($Cfg.driver.feature) + $PatchVariants | Where-Object { $_ }) -join ","

$OutDir = Join-Path $RepoRoot "dist\$Target\$Profile"
$StageRoot = Join-Path $OutDir "qmcs_root"
$LoaderOut = Join-Path $OutDir "BootMenu.efi"
$DrvOut = Join-Path $OutDir "MemPatchDrv.efi"
$ImgOut = Join-Path $OutDir "qmcs-$Target-$Profile.img"

$ResolvedPfx = $null
$SignToolExe = $null
if (-not $SkipSign) {
    $CandidatePfx = if ($SignPfx) { $SignPfx } else { Join-Path $RepoRoot "keys\mistyluna_uefi_db.pfx" }
    if (Test-Path $CandidatePfx) {
        $SignToolExe = Find-SignTool
        if (-not $SignToolExe) {
            throw "Signing PFX present ($CandidatePfx) but signtool.exe not found in PATH or Windows Kits."
        }
        $ResolvedPfx = (Resolve-Path $CandidatePfx).Path
    }
}

Write-Host "============================================================"
Write-Host " Target        : $Target ($($Cfg.display_name))"
Write-Host " Profile       : $Profile (SFB_MINIMAL_BUILD=$MinimalFlag)"
Write-Host " Product       : $($Cfg.product_name)"
Write-Host " PMIC Wdog Off : $WdogFlag"
Write-Host " NVRAM Persist : $PersistFlag"
Write-Host " Driver Features: $DriverFeatures"
Write-Host " Authenticode  : $(if ($ResolvedPfx) { 'ENABLED (SHA-256)' } else { 'UNSIGNED (no local PFX)' })"
Write-Host " Output Dir    : $OutDir"
Write-Host "============================================================"

if ($Profile -eq "minimal") {
    Write-Warning "MINIMAL release profile selected (Superfastboot + No-Patch ONLY). Not recommended during active development!"
}

New-Item -ItemType Directory -Force $OutDir | Out-Null
if (Test-Path $StageRoot) {
    Remove-Item $StageRoot -Recurse -Force
}
New-Item -ItemType Directory -Force (Join-Path $StageRoot "EFI\Boot") | Out-Null

# 1. Build unified single-image EDK2 loader (BootMenu.efi)
Write-Host "`n[1/3] Building unified EDK2 BootMenu.efi ($Profile)..."
$LoaderBat = Join-Path $RepoRoot "tools\build_loader.bat"
cmd /c "`"$LoaderBat`" `"$($Cfg.product_name)`" $MinimalFlag $WdogFlag $PersistFlag `"$LoaderOut`""
if ($LASTEXITCODE -ne 0) {
    throw "EDK2 loader build failed (exit $LASTEXITCODE)"
}
if ($ResolvedPfx) {
    Invoke-AuthenticodeSign -SignToolPath $SignToolExe -PfxPath $ResolvedPfx -FilePath $LoaderOut
}
Copy-Item $LoaderOut (Join-Path $StageRoot "EFI\Boot\BootMenu.efi") -Force

# 2. Build per-target Rust resident driver (if enabled)
if (-not $SkipDriver -and $Cfg.driver.enabled) {
    Write-Host "`n[2/3] Building target driver ($($Cfg.driver.bin) / features=$DriverFeatures)..."
    Push-Location (Join-Path $RepoRoot "driver")
    try {
        cargo build --release --target aarch64-unknown-uefi --offline `
            --features $DriverFeatures --bin $Cfg.driver.bin
        if ($LASTEXITCODE -ne 0) {
            throw "Driver cargo build failed (exit $LASTEXITCODE)"
        }
    } finally {
        Pop-Location
    }
    $BuiltDrv = Join-Path $RepoRoot "driver\target\aarch64-unknown-uefi\release\$($Cfg.driver.bin).efi"
    $StageDrv = Join-Path $StageRoot $Cfg.driver.stage_path
    New-Item -ItemType Directory -Force (Split-Path -Parent $StageDrv) | Out-Null
    Copy-Item $BuiltDrv $DrvOut -Force
    if ($ResolvedPfx) {
        Invoke-AuthenticodeSign -SignToolPath $SignToolExe -PfxPath $ResolvedPfx -FilePath $DrvOut
    }
    Copy-Item $DrvOut $StageDrv -Force
} else {
    Write-Host "`n[2/3] Skipping target driver."
}

# 3. Pack verified 30 MiB 4K-sector FAT12 qmcs image
if (-not $SkipPack) {
    Write-Host "`n[3/3] Packing verified 4K-sector FAT12 image -> $ImgOut"
    $BpbTemplate = Join-Path $RepoRoot $Cfg.qmcs_bpb_template
    python (Join-Path $RepoRoot "tools\pack_qmcs.py") $StageRoot $ImgOut --template $BpbTemplate
    if ($LASTEXITCODE -ne 0) {
        throw "pack_qmcs.py failed (exit $LASTEXITCODE)"
    }
    Write-Host "`n[DONE] Build artifacts & SHA-256:"
    $HashList = @($LoaderOut)
    if (Test-Path $DrvOut) { $HashList += $DrvOut }
    $HashList += $ImgOut
    Get-FileHash $HashList -Algorithm SHA256 | Format-Table Algorithm, Hash, Path -AutoSize -Wrap
}
