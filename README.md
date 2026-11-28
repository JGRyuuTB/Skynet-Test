# ZERO-002-RTX Kernel — Xiaomi Miatoll (SM6250)

![Kernel](https://img.shields.io/badge/kernel-4.14.357--openela-blue)
![Shown as](https://img.shields.io/badge/uname-5.15.170--Android17-purple)
![Platform](https://img.shields.io/badge/platform-SM6250%20%22atoll%22-green)

**ZERO-002-RTX** (ゼロツー002-RTX) is an Android 17 kernel for the **Xiaomi Miatoll** family
(Redmi Note 9S / 9 Pro / 9 Pro Max and POCO M2 Pro). The real kernel is **4.14.357-openela**; a
uname spoof makes it report `5.15.170-Android17-<kernel_name>` in `uname -r` and in
Settings → About phone.

It is built by GitHub Actions in two variants and shipped as a flashable AnyKernel3 ZIP:

| Variant | Root | Release tag |
| --- | --- | --- |
| **Vanilla** | no | `Vanilla-<version>` |
| **BakaSU** | yes — [BakaSU](https://github.com/Baka-SU/BakaSU) (KernelSU fork, manual hooks) | `BakaSU-<version>` |

> No ZIP has been validated on hardware from this repository yet. Test on one device first.

## Supported devices (unified `miatoll`)

| Device | Codename |
| --- | --- |
| Redmi Note 9S / Redmi Note 9 Pro (India) | `curtana` |
| Redmi Note 9 Pro (Global) | `joyeuse` |
| Redmi Note 9 Pro Max (India) | `excalibur` |
| POCO M2 Pro | `gram` |
| Any unified build | `miatoll` |

Platform: Qualcomm **SM6250 / "atoll"**, `ARCH=arm64`. See [`docs/DEVICES.md`](docs/DEVICES.md).

## Base

| Item | Value |
| --- | --- |
| Upstream reference | [`AzyrRuthless/kernel_xiaomi_sm6250`](https://github.com/AzyrRuthless/kernel_xiaomi_sm6250) |
| Pinned commit | `4afc6f0769f0f3b2b10d50d3fa02f0ba7c89a183` — *"miatoll_defconfig: reflect changes"* |
| Kernel version | `4.14.357-openela` (OpenELA LTS), GPL-2.0 |
| Defconfig | `arch/arm64/configs/vendor/xiaomi/miatoll_defconfig` |
| Notable config | `CONFIG_LTO_CLANG=y`, `CONFIG_THINLTO=y`, `CONFIG_SHADOW_CALL_STACK=y` |

LTO/ThinLTO and shadow call stack require a **Clang + LLD** toolchain; GCC-only builds will not work.

## Uname spoof

| Piece | Role |
| --- | --- |
| `kernel/zerotwo_uname.c` | Presets, build date and `/proc/zerotwo_uname` (root only) |
| `scripts/apply-zerotwo-uname.py` | Hooks the spoof into `newuname()` (`kernel/sys.c`) and `kernel/Makefile` |
| `init/version.c` | `linux_banner` / `init_uts_ns` release |
| `CONFIG_LOCALVERSION` | Kernel name, set by the workflow from `kernel_name` |
| `-DZEROTWO_UNAME_DEFAULT=<n>` | Boot-time preset, passed through `KCFLAGS` |
| `scripts/zerotwo-uname.sh` | On-device helper: `sh zerotwo-uname.sh [list \| off \| <n\|name> \| custom <rel>]` |

## Building with GitHub Actions

Single workflow: [`.github/workflows/Build-Kernel.yaml`](.github/workflows/Build-Kernel.yaml).

**Actions → Android17 - Build Kernel → Run workflow**, then choose:

| Input | Meaning |
| --- | --- |
| `variant` | `Vanilla` or `BakaSU` |
| `release_version` | `R1`, `R2`, `v1.0`… |
| `kernel_name` | Name shown after `5.15.170-Android17-` |
| `uname_preset` | Keep `5.15` |
| `defconfig` | Path inside `arch/arm64/configs` |
| `clang` / `clang_custom` | Toolchain from `scripts/fetch-clang.sh` (`proton` by default) |
| `no_polly` | Disable LLVM Polly |
| `extra_kcflags` | Extra `KCFLAGS`, e.g. `-Wno-error` |
| `force` | Rebuild even if an identical release already exists |

Pushing a tag also builds: `android17-*` → Vanilla, `root-android17-*` → BakaSU.

Requirements:

- Settings → Actions → General → Workflow permissions = **Read and write** (otherwise
  `gh release create` fails with HTTP 403).
- Optional Telegram notification: secrets `TELEGRAM_TOKEN` and `TELEGRAM_CHAT_ID`.

The ZIP is named `ZeroTwo-Kernel-5.15.170-<Vanilla|BakaSU>-<version>.zip`.

## Flashing

Back up stock `boot`/`dtbo`, use an unlocked bootloader and custom recovery, and test on **one**
device first. A 4.14 vendor kernel must match the ROM's vendor blobs and firmware. Flashing a
kernel can boot-loop or brick a device — you are responsible for your own hardware.

## License and credits

- The kernel source is **GPL-2.0** (`COPYING`, SPDX headers). Distributing a ZIP means the
  corresponding source must be available.
- Project docs, scripts and CI are **GPL-3.0** ([`LICENSE`](LICENSE)); see
  [`docs/LICENSE-NOTICE.md`](docs/LICENSE-NOTICE.md).
- Credits: the [reference tree](https://github.com/AzyrRuthless/kernel_xiaomi_sm6250) and its
  upstream chain (Xiaomi, Qualcomm/Code Aurora, OpenELA, Linux kernel contributors), Saamitk
  (original repository tooling and documentation), [BakaSU](https://github.com/Baka-SU/BakaSU),
  [AnyKernel3](https://github.com/osm0sis/AnyKernel3), and the Miatoll community.

**Disclaimer:** Independent, unofficial project; not affiliated with Xiaomi, POCO, Qualcomm or
upstream maintainers. Provided as-is, without warranty.
