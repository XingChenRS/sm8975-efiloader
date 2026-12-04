# Upstream EDK2 / QcomModulePkg Source Pin

This repository stays lightweight by keeping the large upstream EDK2 tree out of the main Git history (`vendor/` is gitignored).

- **Upstream Repository**: `https://github.com/SuperTurtleDev/gbl_root_canoe.git`
- **Pinned Base Commit**: `71e6898e7e548ee86aa3a0c587e24798e19035ee`
- **Tracked Patch**: `loader/patches/sm8975-unified-loader.patch` (all edits against tracked upstream files under `submodules/uefi/edk2`)
- **Tracked Overlay**: `loader/overlay/QcomModulePkg/Application/LinuxLoader/` (all newly added and rewritten unified-loader source files)

## Reproducing `vendor/gbl_root_canoe` on a Fresh Clone

```powershell
git clone https://github.com/SuperTurtleDev/gbl_root_canoe.git vendor/gbl_root_canoe
git -C vendor/gbl_root_canoe checkout 71e6898e7e548ee86aa3a0c587e24798e19035ee
git -C vendor/gbl_root_canoe apply --whitespace=nowarn ..\..\loader\patches\sm8975-unified-loader.patch
Copy-Item -Force loader\overlay\QcomModulePkg\Application\LinuxLoader\* `
  vendor\gbl_root_canoe\submodules\uefi\edk2\QcomModulePkg\Application\LinuxLoader\
```

Then build BaseTools (once on Windows):
```powershell
.\tools\build_basetools.bat
```

And build any target/profile via the top-level entry point:
```powershell
.\build.ps1 -Target redmagic-sm8975 -Profile full
```
