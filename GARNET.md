# Xiaomi Garnet (Redmi Note 13 Pro 5G / POCO X6 5G)

## Build

```sh
make ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- defconfig garnet.config
make ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- -j$(nproc) Image qcom/sm7435-xiaomi-garnet.dtb
```

Outputs:

- `arch/arm64/boot/Image` -> ESP `/vmlinuz`
- `arch/arm64/boot/dts/qcom/sm7435-xiaomi-garnet.dtb` -> ESP `/sm7435-xiaomi-garnet.dtb`

There is one DTB. It describes the N16 PA panel
(`qcom,mdss_dsi_n16_36_0d_0a_dsc_vid`) and the native display handoff.

## Boot

U-Boot (`boot.img`) + ESP with `extlinux/extlinux.conf`. No display
specific kernel arguments are needed; for example:

```
LINUX /vmlinuz
FDT /sm7435-xiaomi-garnet.dtb
INITRD /initramfs.img
APPEND console=tty0 clk_ignore_unused pd_ignore_unused msm.separate_gpu_kms=1 panic=10 rdinit=/init rw root=/dev/sda34
```

Keep `clk_ignore_unused pd_ignore_unused`: the bootloader splash must stay
alive until msm takes over the panel.

## Display check

simpledrm shows the splash first, then msm takes over the panel that the
bootloader initialised. In `dmesg`:

```
panel-novatek-nt37706 ae94000.dsi.0: pa_reuse_boot: deferring DCS until video
panel-novatek-nt37706 ae94000.dsi.0: PA after brightness: power mode=0x9c
```

`cat /proc/fb` shows `msm-kmsdrmfb`. There must be no `dpu error` or
`vblank timeout` lines. A single `dsi_err_worker: status=4` at handoff is
expected. `power mode=0xc` means the panel stayed in sleep: send the
whole `dmesg`.

`panel_novatek_nt37706.pa_reuse_boot=0` forces a full panel init on the
first prepare (debug only; it leaves the screen black on this device).
