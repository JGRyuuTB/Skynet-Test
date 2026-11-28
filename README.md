<p align="center">
  <img src=".github/assets/banner.png" alt="ZeroTwo Kernel — ゼロツー 002" width="100%">
</p>

<h1 align="center">ゼロツー 002-RTX Kernel</h1>

<p align="center">
  <b>Android 17 kernel for the Xiaomi Miatoll family</b><br>
  <sub>Redmi Note 9S · Redmi Note 9 Pro · Redmi Note 9 Pro Max · POCO M2 Pro</sub>
</p>

<p align="center">
  <img src="https://img.shields.io/badge/uname-5.15.170-ff4fa3?style=for-the-badge&labelColor=1a1025" alt="uname 5.15.170">
  <img src="https://img.shields.io/badge/Android-17-ff4fa3?style=for-the-badge&logo=android&logoColor=white&labelColor=1a1025" alt="Android 17">
  <img src="https://img.shields.io/badge/RTX-edition-7cfc9a?style=for-the-badge&labelColor=1a1025" alt="RTX">
  <img src="https://img.shields.io/badge/SM6250-atoll-ffffff?style=for-the-badge&logo=qualcomm&logoColor=white&labelColor=1a1025" alt="SM6250">
</p>

<p align="center">
  <a href="https://github.com/JGRyuuTB/ZERO-002-RTX-Kernel/releases/latest">
    <img src="https://img.shields.io/github/v/release/JGRyuuTB/ZERO-002-RTX-Kernel?style=flat-square&color=ff4fa3&labelColor=1a1025&label=latest" alt="Latest release">
  </a>
  <a href="https://github.com/JGRyuuTB/ZERO-002-RTX-Kernel/releases">
    <img src="https://img.shields.io/github/downloads/JGRyuuTB/ZERO-002-RTX-Kernel/total?style=flat-square&color=ff4fa3&labelColor=1a1025" alt="Downloads">
  </a>
  <a href="https://github.com/JGRyuuTB/ZERO-002-RTX-Kernel/actions">
    <img src="https://img.shields.io/badge/built%20with-GitHub%20Actions-ff4fa3?style=flat-square&logo=githubactions&logoColor=white&labelColor=1a1025" alt="GitHub Actions">
  </a>
</p>

<p align="center">
  <a href="https://github.com/JGRyuuTB/ZERO-002-RTX-Kernel/releases/latest"><b>⬇️ Download</b></a> ·
  <a href="#-variants"><b>🧩 Variants</b></a> ·
  <a href="#-supported-devices"><b>📱 Devices</b></a> ·
  <a href="#-flashing"><b>⚡ Flashing</b></a> ·
  <a href="#-credits"><b>💖 Credits</b></a>
</p>

---

## 🌸 About

**ZERO-002-RTX** is a custom kernel for the Xiaomi Miatoll family, built on the
**4.14.357-openela** LTS tree and presented as **`5.15.170-Android17-ゼロツー002-RTX`**
in `uname -r` and in *Settings → About phone*.

Every build is compiled with **Clang + LLD** (LTO / ThinLTO, shadow call stack) on GitHub Actions
and shipped as a flashable **AnyKernel3** ZIP.

## 🧩 Variants

<table>
  <tr>
    <th width="50%">🤍 Vanilla</th>
    <th width="50%">🩷 BakaSU</th>
  </tr>
  <tr>
    <td>Clean, <b>non-root</b> kernel.</td>
    <td><b>Root</b> built in with <a href="https://github.com/Baka-SU/BakaSU">BakaSU</a> (KernelSU fork, manual hooks).</td>
  </tr>
  <tr>
    <td><code>ZeroTwo-Kernel-5.15.170-Vanilla-&lt;ver&gt;.zip</code></td>
    <td><code>ZeroTwo-Kernel-5.15.170-BakaSU-&lt;ver&gt;.zip</code></td>
  </tr>
</table>

## 📱 Supported devices

| Device | Codename |
| :-- | :--: |
| Redmi Note 9S / Redmi Note 9 Pro (India) | `curtana` |
| Redmi Note 9 Pro (Global) | `joyeuse` |
| Redmi Note 9 Pro Max (India) | `excalibur` |
| POCO M2 Pro | `gram` |
| Unified build | `miatoll` |

<sub>Qualcomm SM6250 "atoll" · arm64 · more details in <a href="docs/DEVICES.md">docs/DEVICES.md</a></sub>

## ⚡ Flashing

1. Download the ZIP for your variant from [**Releases**](https://github.com/JGRyuuTB/ZERO-002-RTX-Kernel/releases/latest).
2. Back up your stock `boot` and `dtbo`.
3. Flash the ZIP from a custom recovery (unlocked bootloader required).
4. Reboot and check *Settings → About phone → Kernel version*.

> [!WARNING]
> Test on **one** device first. A 4.14 vendor kernel must match your ROM's vendor blobs and
> firmware. Flashing a kernel can boot-loop or brick a device — you are responsible for your own
> hardware.

<details>
<summary><b>🔧 Technical details</b></summary>

<br>

| Item | Value |
| :-- | :-- |
| Upstream reference | [`AzyrRuthless/kernel_xiaomi_sm6250`](https://github.com/AzyrRuthless/kernel_xiaomi_sm6250) |
| Pinned commit | `4afc6f0769f0f3b2b10d50d3fa02f0ba7c89a183` — *"miatoll_defconfig: reflect changes"* |
| Kernel version | `4.14.357-openela` (OpenELA LTS) |
| Defconfig | `arch/arm64/configs/vendor/xiaomi/miatoll_defconfig` |
| Notable config | `CONFIG_LTO_CLANG=y`, `CONFIG_THINLTO=y`, `CONFIG_SHADOW_CALL_STACK=y` |

</details>

## 💖 Credits

- The [reference tree](https://github.com/AzyrRuthless/kernel_xiaomi_sm6250) and its upstream chain
  (Xiaomi, Qualcomm / Code Aurora, OpenELA, Linux kernel contributors)
- Saamitk — original repository tooling and documentation
- [BakaSU](https://github.com/Baka-SU/BakaSU) · [AnyKernel3](https://github.com/osm0sis/AnyKernel3)
- The Miatoll community

## 📜 License

The kernel source is **GPL-2.0** (`COPYING`). Project docs, scripts and CI are **GPL-3.0**
([`LICENSE`](LICENSE)) — see [`docs/LICENSE-NOTICE.md`](docs/LICENSE-NOTICE.md).

<p align="center">
  <sub>Independent, unofficial project — not affiliated with Xiaomi, POCO or Qualcomm. Provided as-is, without warranty.</sub><br><br>
  <b>Made with 🩷 by <a href="https://github.com/JGRyuuTB">JGRyuuTB</a></b>
</p>
