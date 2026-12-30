# Linux 7.4 for the Xiaomi Redmi 9C NFC (`angelican`, MT6765)

> [!WARNING]
> **This project is heavily vibe-coded.** The angelican changes are mostly written
> by AIs (Claude and GPT-6.3 Astra) and tested on exactly one phone. Not suitable for upstream
> submission as is. No warranty.

| Repository | What it is |
|---|---|
| [angelican-mainline](https://github.com/NEDOSTUPN0/angelican-mainline) | **start here**: status of the port, boot image tooling, installation |
| linux-mt6765-angelican | this repository, the kernel |
| [mesa-angelican](https://github.com/NEDOSTUPN0/mesa-angelican) | Mesa for its GPU (PowerVR GE8320): Vulkan, OpenGL ES |

Branch `angelican`:

1. a snapshot of [haretic/android-kernel-mt6765-rabbitr1](https://github.com/haretic/android-kernel-mt6765-rabbitr1)
   at `61713405aa5b` (merge of v7.3.8), tag `upstream-61713405a`; history and authorship of the MT6765 work are there
2. the Redmi 9A port from [meowchik69/linux-dandelion-mainline](https://github.com/meowchik69/linux-dandelion-mainline)
3. angelican support

Device tree: `arch/arm64/boot/dts/mediatek/mt6765-xiaomi-angelican.dts`, config: `angelican_defconfig`.

```sh
make ARCH=arm64 LLVM=1 angelican_defconfig
make ARCH=arm64 LLVM=1 Image mediatek/mt6765-xiaomi-angelican.dtb
```

The kernel's own README is in the top directory. License: GPL-2.0, see `COPYING`.
