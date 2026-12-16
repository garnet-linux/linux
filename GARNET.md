# Xiaomi Garnet (Redmi Note 13 Pro 5G / POCO X6 5G)

Display: U-Boot exposes the bootloader splash as a UEFI GOP framebuffer.
With an EFI stub boot, simpledrm shows the console on it, then msm takes
over the panel the bootloader initialised (N16 PA,
`qcom,mdss_dsi_n16_36_0d_0a_dsc_vid`). One DTB, no display-specific kernel
arguments.

## Build

```sh
make ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- defconfig garnet-display-panel.config
make ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- -j$(nproc) Image qcom/sm7435-xiaomi-garnet.dtb
```

`garnet-display-panel.config` is `garnet.config` plus the native
DISPCC/NT37706 panel options; use plain `garnet.config` for builds without
the native display panel.

- `arch/arm64/boot/Image` (EFI stub) -> ESP `/vmlinuz`
- `arch/arm64/boot/dts/qcom/sm7435-xiaomi-garnet.dtb` -> ESP `/sm7435-xiaomi-garnet.dtb`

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

Keep `clk_ignore_unused pd_ignore_unused`: the splash must stay alive
until msm takes over the panel.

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

```
efi: EFI v2.11 by Das U-Boot
[drm] Initialized simpledrm 1.0.0 for simple-framebuffer.0 on minor 0
panel-novatek-nt37706 ae94000.dsi.0: pa_reuse_boot: deferring DCS until video
msm_dpu ae01000.display-controller: [drm] fb0: msm-kmsdrmfb frame buffer device
panel-novatek-nt37706 ae94000.dsi.0: PA after brightness: power mode=0x9c
```

`cat /proc/fb` shows `msm-kmsdrmfb`. There must be no `dpu error` or
`vblank timeout` lines. A single `dsi_err_worker: status=4` at handoff is
expected. `power mode=0xc` means the panel stayed in sleep: send the whole
`dmesg`.

Booting the same DTB with `booti` (extlinux) also works, but without
the simpledrm console before msm: the screen keeps the splash until msm
takes over.

`panel_novatek_nt37706.pa_reuse_boot=0` forces a full panel init on the
first prepare (debug only; it leaves the screen black on this device).
