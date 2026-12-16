# Xiaomi Garnet (Redmi Note 13 Pro 5G / POCO X6 5G)

One kernel Image supports both display paths. Select the DTB before boot
using the **active** Android panel name, not a list of supported panels.

**Upgrading from the single-DTB build?** Replace the old DTB alongside
the kernel. The old `sm7435-xiaomi-garnet.dtb` enables native PA even
on an unknown panel. The new file with that name selects simpledrm.
Check `devicetree` in systemd-boot or `FDT` in extlinux against the
filenames below.

Use the same DTB for EFI and booti:

- N16 PA `36 0d 0a` (`xiaomi 36 0d 0a video mode dsc dsi panel`):
  `sm7435-xiaomi-garnet-pa-native.dtb`. Firmware splash until MSM takes
  over at 1220×2712, 60 Hz preferred, 90 and 120 Hz selectable.
- N16 `42 02 0b`, `41 02 0c`, other or unknown:
  `sm7435-xiaomi-garnet.dtb`. Simpledrm uses the firmware framebuffer;
  no native DSI commands, refresh switching or panel brightness control.

Both paths were tested on a physical N16 PA. The other panel IDs were
used to test selection only; their hardware is still unverified.

The bootloader must leave the 1220×2712 framebuffer at 0xb8000000 with
4880-byte stride. The DTB selects the driver; the kernel cannot identify
the panel by reading DCS before taking over the firmware link.
Configure scaling in each desktop environment or compositor.

## Build

```sh
make ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- defconfig garnet.config
make ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- -j$(nproc) Image \
    qcom/sm7435-xiaomi-garnet.dtb qcom/sm7435-xiaomi-garnet-pa-native.dtb
```

- `arch/arm64/boot/Image` (EFI stub) -> ESP `/vmlinuz`
- Copy the selected DTB from `arch/arm64/boot/dts/qcom/` to the ESP.
  The example below defaults to simpledrm. For confirmed PA, use the
  `-pa-native.dtb` filename in both the copy and the boot entry.

## ESP

The Garnet U-Boot (`boot.img`) reads a FAT ESP from `boot_a`
(`scsi 4:e`). Layout:

```
/EFI/BOOT/BOOTAA64.EFI          systemd-boot (systemd-bootaa64.efi)
/loader/loader.conf
/loader/entries/garnet.conf
/vmlinuz
/sm7435-xiaomi-garnet.dtb
/initramfs.img
/extlinux/extlinux.conf         optional, booti path (no GOP console)
```

`loader/loader.conf`:

```
default garnet.conf
timeout 5
```

`loader/entries/garnet.conf` (set `root=` for your rootfs):

```
title   Garnet Linux (EFI, GOP)
linux   /vmlinuz
initrd  /initramfs.img
devicetree /sm7435-xiaomi-garnet.dtb
options console=tty0 clk_ignore_unused pd_ignore_unused msm.separate_gpu_kms=1 panic=10 rdinit=/init rw root=/dev/sda34
```

Keep `clk_ignore_unused pd_ignore_unused` to preserve firmware scanout.

Create and flash (Android on slot B, `boot_a` is the inactive slot):

```sh
truncate -s 192M esp.img && mkfs.vfat -F 32 esp.img
mmd -i esp.img ::EFI ::EFI/BOOT ::loader ::loader/entries
mcopy -i esp.img systemd-bootaa64.efi ::EFI/BOOT/BOOTAA64.EFI
mcopy -i esp.img loader.conf ::loader/
mcopy -i esp.img garnet.conf ::loader/entries/
mcopy -i esp.img Image ::vmlinuz
mcopy -i esp.img sm7435-xiaomi-garnet.dtb initramfs.img ::
fastboot flash boot_a esp.img
fastboot boot boot.img          # Garnet U-Boot
```

`systemd-bootaa64.efi` comes from the `systemd-boot-efi` package
(arm64), e.g. Debian `systemd-boot-efi_*_arm64.deb`.

In the U-Boot menu (Volume Down opens it) choose `Boot`
(`bootefi bootmgr`), which starts systemd-boot from the ESP.

## Display check

Fallback: `cat /proc/fb` shows `simpledrmdrmfb`, with no native panel
probe. Check for SMMU faults and verify a stable, legible console.

Confirmed PA:

```
efi: EFI v2.11 by Das U-Boot
panel-novatek-nt37706 ae94000.dsi.0: pa_reuse_boot: deferring DCS until video
msm_dpu ae01000.display-controller: [drm] fb0: msm-kmsdrmfb frame buffer device
panel-novatek-nt37706 ae94000.dsi.0: PA after brightness: power mode=0x9c
```

`cat /proc/fb` shows `msm-kmsdrmfb`. There must be no `dpu error` or
`vblank timeout` lines. A single `dsi_err_worker: status=4` at handoff is
expected. `power mode=0xc` means the panel stayed in sleep: send the whole
`dmesg`.

The EFI line is absent with `booti`. Neither path should register simpledrm
or efifb. Check 60 → 90 → 120 → 60 Hz, including after display power cycling.

`panel_novatek_nt37706.pa_reuse_boot=0` forces a full panel init on the
first prepare (debug only; it leaves the screen black on this device).
