# OnePlus 8 Pro (IN2020) platform package

This package builds the firmware volume for `instantnoodlep`. The menu milestone
is closed on hardware: `fastboot boot` of our own image shows the UniXNU menu at
1080x2376, and the volume/power keys drive it.

## What the volume contains

Core (MdeModulePkg / ArmPkg / EmbeddedPkg) plus:

- `SiliciumPkg/Drivers/SimpleFbDxe` — GOP on the framebuffer the bootloader has
  already turned on, at the `Display Reserved` region (0x9C000000). No panel
  initialisation is needed or attempted.
- `Binaries/instantnoodlep/QcomPkg/Drivers/KonaKeysDxe` — the key driver ported
  from the working reference image (GUID `9c4f1b27-6a3d-4e58-9b71-2d8c5f0a3e64`).
  It installs `EFI_SIMPLE_TEXT_INPUT_PROTOCOL` and its DEPEX only needs
  `gEfiPcdProtocolGuid`. See that directory's `README.md` for the source, hash
  and extraction commands.
- The UniXNU stack: `UniXNU`, `UniXNUDxe`, `UniXNURamDiskDxe`, `DarwinBoot`,
  with `DiskIoDxe` and `Fat`.
- ACPI tables (`instantnoodlep/AcpiTables.inf`).

## What is deliberately disabled, and why

All 50 vendor DXE drivers extracted from this phone's own `xbl_a`
(`Binaries/instantnoodlep/QcomPkg/Drivers/*`) are commented out in
`Include/DXE.inc` and `Include/APRIORI.inc`.

They are *not* usable in this firmware. Even the four plainest of them
(`EnvDxe`, `SmemDxe`, `PlatformInfoDxe`, `ChipInfoDxe`) crash the phone with a
Qualcomm 900E crash dump, while the core-only volume boots the menu fine. Groups
of 9, 8, 4, 16 and 19 drivers were tried; every group crashed the same way. The
binaries were built for the vendor UEFI and depend on its DAL/config tables,
protocol versions and PCDs, which a Mu-Silicium port does not provide. Adding
them is not a bisection problem, so they stay out.

The two services that were wanted from them are provided by our own code:

- display: `SimpleFbDxe`, drawing into the framebuffer the ABL already scans;
- input: the ported `KonaKeysDxe`.

`APRIORI DXE { }` entries only order dispatch; an `INF` line placed *outside*
that block is a separate firmware-volume entry and will duplicate a module that
is also listed in `DXE.inc`.

## Device facts baked into the build

| Item | Value | Why |
| --- | --- | --- |
| FD base / size | `0x9E400000` / 4 MiB | the window this phone's ABL loads (verified against the reference image's BootShim header) |
| Boot image | header v2, kernel = 112-byte BootShim + FD, `kernel_compression = none`, our own DTB in the `dtb` field | matches the hardware-validated transport of the reference image and of our own working images |
| Panel / menu | 1080x2376, 32 bpp | the device's current DSI mode and the working reference's `SimpleFbDxe` constants. 1440x3168 is the panel's native mode, but the ABL scans 1080x2376; drawing at 1440 tiles the menu ~4x. |
| Boot cmdline | `console=ttyMSM0,115200n8 androidboot.hardware=qcom` | matches the reference image |
| Memory map | device DT reserved-memory; FD at `0x9E400000`; TLMM block at `0xF000000` (16 MiB); SPMI at `0xC440000` inside the AOSS window | `Library/MemoryMapLib/MemoryMapLib.c`. The SEC's `ValidateMemoryMap()` calls `CpuDeadLoop()` on any overlapping region, so this table must stay overlap-free. |

## Build

```sh
build -p Platforms/OnePlus/instantnoodlepPkg/instantnoodlep.dsc -a AARCH64 \
      -t CLANGPDB -b RELEASE -D FD_BASE=0x9E400000 -D FD_SIZE=0x400000 \
      -D FD_BLOCKS=0x400 -D ENABLE_SECUREBOOT=0 -D MEMORY_PROTECTION=FALSE \
      -D SHIP_MODE=FALSE -D DEVICE_MODEL=0
```

The output is `Build/instantnoodlepPkg/RELEASE_CLANGPDB/FV/SILICIUM_UEFI.fd`,
exactly 4 MiB.
