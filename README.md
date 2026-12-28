# Vega-LLM OS — Single-File Bare-Metal Linux 7.4 UEFI LLM Appliance

A minimal, monolithic, **single-file (`BOOTX64.EFI`)** x86_64 UEFI Linux 7.4 operating system built from source to squeeze maximum LLM inference performance out of older AMD HBM2 GPUs (tested on an **AMD Radeon RX Vega 56 Airboost 8 GB**) paired with DDR4 RAM and an M.2 NVMe SSD.

- **Zero kernel modules (`CONFIG_MODULES=n`):** `amdgpu`, Display Core, HSA/KFD, `r8169` Ethernet, NVMe, USB HID, and `amd_pstate` are all compiled directly into the kernel.
- **Zero external firmware files:** All 16 `amdgpu/vega10_*.bin` and `rtl_nic/rtl8168*.fw` blobs are embedded straight inside the kernel binary (`CONFIG_EXTRA_FIRMWARE`).
- **Zero desktop / systemd / GRUB bloat:** UEFI boots `\EFI\BOOT\BOOTX64.EFI` directly (~122 MB LZ4-compressed, including BusyBox, headless Mesa RADV Vulkan, and `llama.cpp`). The entire OS uses only **~28 MiB of VRAM** and **~400 MiB of RAM**, leaving **8,160 / 8,176 MiB VRAM** and **>15 GiB DDR4** free for models and KV cache.
- **Hardware OverDrive unlocked out of the box:** `amdgpu.ppfeaturemask=0xffffffff` is baked into `CONFIG_CMDLINE`, giving full `/sys` control over HBM2 clocks, core P6/P7 undervolting, `COMPUTE` power profile, power cap, and blower fan speed.

---

## Tested Hardware

| Component | Spec |
| :--- | :--- |
| **Motherboard** | Gigabyte A520M S2H (Realtek 8118 GbE LAN / `r8169`) |
| **CPU** | AMD Ryzen 7 3700X (8C/16T Zen 2, compiled with `-march=znver2`, `amd-pstate-epp` `performance`) |
| **RAM** | 16 GB (2×8 GB) Dual-Channel DDR4-3200 |
| **GPU** | AMD Radeon RX Vega 56 Airboost (8 GB HBM2, `gfx900`, `rebar: 1`) |
| **Storage** | Samsung PM9A1 256 GB M.2 NVMe (`/boot/efi` 512 MB FAT32 + `/models` 233 GB `ext4`) |

---

## Measured Benchmarks (Vega 56 Airboost on Linux 7.4 / 6.12 + Mesa 25.2 RADV)

### 1. Fully In-VRAM: `NVIDIA-Nemotron-3.5-Bolt-E4B-UD-Q4_K_XL.gguf` (4.70 GiB, 7.52B / 4B active)
*For comparison, an AMD BC-160 on Windows 11 scored ~1,000 tok/s prefill / ~40 tok/s generation on this model.*

| Vega 56 Profile | Core P7 | HBM2 P3 | Power / Mode | `pp512` (tok/s) | `tg128` (tok/s) | Temps (Edge/Junc/HBM) |
| :--- | :--- | :--- | :--- | :---: | :---: | :---: |
| Stock | 1590 MHz @ 1200 mV | 800 MHz | Auto | 1,521.9 | 55.57 | 52°C / 54°C / 54°C |
| Tune #1 | 1630 MHz @ 1100 mV | 900 MHz | 247W / COMPUTE | 1,676.0 | 62.17 | 56°C / 60°C / 60°C |
| **Tune #2 (baked)** | **1660 MHz @ 1125 mV** | **940 MHz** | **247W / COMPUTE (locked DPM)** | **1,694.3** | **64.47** | **48°C / 52°C / 55°C** |

> **Key finding:** Above 940 MHz HBM2 (tested 950–960 MHz), Vega 56 loosens its memory timing strap and drops to ~63.3 tok/s. Native `f16` KV cache beats `q8_0` KV by **+2.86 tok/s (+4.4%)** on Vega 10 thanks to native 2×-rate FP16.

### 2. Hybrid HBM2 + DDR4-3200: `Qwen3.5-35B-A3B-UD-IQ4_XS.gguf` (16.28 GiB, 34.66B / 3B active)
- **Sweet spot:** `-ngl 99 -ncmoe 30 -t 8 -fa 1` → **272.2 tok/s `pp512`** | **34.93 tok/s `tg64`** (`6,503 / 8,176 MiB` HBM2 VRAM with 32K context).
- **Finding:** `-t 8` (1 thread per physical Zen 2 core) beats `-t 16` by **+5.4 tok/s** during decode by eliminating SMT cache contention.

### 3. 3-Tier Hybrid (HBM2 + DDR4-3200 + NVMe N-gram Table): `QUASAR-QAT/Qwen4-35B-A3B` (`Q2_K_XL`, **56.38B total**)
*Shard 1 (13.04 GB 35B MoE) split across 8 GB HBM2 + 16 GB DDR4; Shard 2 (10.73 GB 20.5B Engram/n-gram lookup table) `mmap`'d off the Samsung PM9A1 NVMe with `read_ahead_kb=0` and `nomerges=2`.*

- **Raw `llama-bench` peak (`-ncmoe 23`, `-t 8`):** **408.3 tok/s `pp512`** | **39.39 tok/s `tg64`**
- **Live `llama-server` with 128K (`131,072`) native `f16` KV (`-ncmoe 30`, `-t 8 -tb 16`, 1 slot):**
  - `VRAM: 7,848 / 8,176 MiB` (zero weight spill to PCIe GTT)
  - **~30.0 tok/s** warm real-world generation with live NVMe n-gram lookups, **~292 tok/s** `pp512`

---

## Repository Layout

```text
├── config/
│   ├── vega56.config          # Minimal kernel config fragment (allnoconfig base)
│   ├── kernel.config          # Full resolved Linux 6.12.123 config
│   └── kernel-7.4.config      # Full resolved Linux 7.4.0 config
├── initramfs_scripts/
│   ├── init                   # PID 1: network, NVMe mount/4KB tuning, Vega OverDrive, telnetd, llama-server
│   ├── tune-vega              # Sysfs helper for Vega 56 clocks, voltage, power cap, fan, temps
│   ├── start-llama            # llama-server launcher (128K f16 KV, 1 slot, --agent, --webui)
│   └── lspci                  # Zero-dependency /sys/bus/pci inspector
├── scripts/
│   ├── build_all.sh           # End-to-end builder (Linux 7.4 + firmware + llama.cpp + Mesa RADV -> BOOTX64.EFI)
│   └── deploy_ota.ps1         # Over-the-air Ethernet updater (pushes BOOTX64.EFI to NVMe ESP + SHA-256 check)
└── format_usb.ps1             # Windows Admin helper to format a FAT32 UEFI boot USB
```

---

## Step-by-Step: Build From Source (Ubuntu 24.04 or WSL2)

### 1. Install build prerequisites
```bash
sudo apt-get update
sudo apt-get install -y \
  build-essential flex bison libssl-dev libelf-dev bc cpio zstd lz4 \
  cmake ninja-build git curl tar \
  busybox-static linux-firmware \
  mesa-vulkan-drivers libvulkan-dev glslc vulkan-tools
```

### 2. Customize network / model (optional)
Edit `initramfs_scripts/init` and `initramfs_scripts/start-llama` before building if you want a different static IP (default: `192.168.128.8/24`, gw/DNS `192.168.128.1`) or default model path.

### 3. Build `BOOTX64.EFI`
```bash
./scripts/build_all.sh
# For non-Zen2 CPUs (e.g. Intel or older AMD):
# CPU_MARCH=x86-64-v2 ./scripts/build_all.sh
```
This outputs a single self-contained `EFI/BOOT/BOOTX64.EFI` (~122 MB).

---

## Deploying & Booting on Bare Metal

### Recommended BIOS Settings
- **Secure Boot:** Disabled
- **CSM Support:** Disabled (UEFI-only boot)
- **Above 4G Decoding:** Enabled
- **Re-Size BAR Support:** Enabled (`rebar: 1` maps the full 8 GB HBM2 BAR!)
- **X.M.P. / D.O.C.P.:** Enabled (DDR4-3200)
- **CPPC & CPPC Preferred Cores:** Enabled (feeds hints to `amd-pstate-epp`)

### First Boot (USB Stick)
1. Format any USB drive as **FAT32**.
2. Copy `EFI/BOOT/BOOTX64.EFI` onto the USB drive at `\EFI\BOOT\BOOTX64.EFI` (literally the only file needed).
3. Boot from the USB drive's UEFI entry (`F12`).
4. Connect over your LAN:
   - **Web UI (Llama Chat + Agent):** `http://192.168.128.8:8080`
   - **Root Shell (LAN only, no auth):** `telnet 192.168.128.8` (port 23)

### Making an Internal M.2 NVMe Self-Bootable
Partition `/dev/nvme0n1` into:
- `/dev/nvme0n1p1`: **512 MB FAT32** (type `ef`, EFI System Partition) → auto-mounts to `/boot/efi`
- `/dev/nvme0n1p2`: **Remaining space `ext4`** → auto-mounts to `/models` (`noatime,nodiratime`)

Copy `BOOTX64.EFI` to `/boot/efi/EFI/BOOT/BOOTX64.EFI`, unplug the USB stick, and set the NVMe as UEFI Boot #1. Future kernel updates can be pushed over Gigabit Ethernet in ~2 seconds with:
```powershell
.\scripts\deploy_ota.ps1 -HostIp 192.168.128.8 -Reboot
```

---

## Adapting for Other AMD HBM2 / RDNA GPUs
Because `amdgpu` is built straight into the kernel, supporting other AMD GPUs only requires adding their firmware blobs to `CONFIG_EXTRA_FIRMWARE` in `scripts/build_all.sh`:
- **AMD Instinct MI25 (16 GB HBM2):** Already supported out of the box (`vega10_*.bin`)!
- **AMD Instinct MI50 (32 GB HBM2):** Add `amdgpu/vega20_*.bin`.
- **AMD BC-160 (8 GB HBM2):** Add `amdgpu/navi12_*.bin`.
- **AMD Radeon Pro W6800 (32 GB GDDR6):** Add `amdgpu/sienna_cichlid_*.bin`.

> **Security Note:** This image starts an unauthenticated Telnet root shell on port 23 and runs `llama-server` with `--allow-unauthenticated-tools` for fast LAN experimentation. Do **not** expose it directly to the internet; add Dropbear SSH and an API key (`--api-key`) before deploying outside a trusted LAN.
