# Vega-LLM OS — Modular Single-File Bare-Metal Linux 7.4 UEFI LLM Appliance

A minimal, **single-file (`BOOTX64.EFI`)** x86_64 UEFI Linux 7.4 operating system built from source to squeeze maximum LLM inference performance out of older **AMD HBM2 GPUs**, **NVIDIA Pascal/Volta GPUs** (via the **open-source Rust [`nvdriver`](https://github.com/nvdriver/nvdriver)** kernel module — zero proprietary NVIDIA kernel driver!), or **both simultaneously in a heterogeneous CUDA + Vulkan VRAM pool**.

- **Zero desktop / systemd / GRUB bloat:** UEFI boots `\EFI\BOOT\BOOTX64.EFI` directly (LZ4-compressed, including BusyBox, headless Mesa RADV Vulkan, `llama.cpp`, and optional open-source `nvidia_rs.ko`).
- **Modular & config-driven (no rebuild required to swap GPUs, models, or network):** All hardware, network, GPU driver, and `llama-server` settings are driven by `appliance.conf` with a 3-tier override cascade:
  1. `/etc/appliance.conf` (baked defaults inside `BOOTX64.EFI`)
  2. `/boot/efi/appliance.conf` (FAT32 EFI partition — editable directly from Windows/Linux/macOS)
  3. `/models/appliance.conf` (NVMe `ext4` partition — highest priority)
- **Hardware auto-detection (`LLAMA_PROFILE=auto`):** Automatically detects whether you booted with **Dual CUDA + Vulkan**, **AMD Vulkan only**, or **NVIDIA CUDA only** and selects the matching tensor split, MoE offload, and KV cache settings.
- **Hardware tuning built in:**
  - **AMD Vega 56:** `amdgpu.ppfeaturemask=0xffffffff` unlocked in `CONFIG_CMDLINE`, OverDrive P6/P7 undervolt + 940 MHz HBM2 + 247W `COMPUTE` profile + quiet dynamic blower fan daemon (`22%` idle → `80%` load).
  - **NVIDIA TITAN Xp (`10de:1b02`):** Open-source Rust `nvidia_rs.ko` (PR `#2180` + [`patches/nvdriver-titan-xp-0x1b02.patch`](patches/nvdriver-titan-xp-0x1b02.patch)) with full **P0 GDDR5X (`5,508 MHz` / 11 Gbps)**, **Boost 3.0 (`1,911 MHz`)**, INA3221 power telemetry, and automatic **P0 ↔ P8 (`20 W` idle)** clock scaling.
  - **NVMe N-gram/Engram tuning:** `read_ahead_kb=0` and `nomerges=2` for 4 KB random lookups on multi-billion-parameter Engram tables.

---

## Reference Test Rig

| Component | Spec |
| :--- | :--- |
| **Motherboard** | Gigabyte A520M S2H (Realtek 8118 GbE LAN / `r8169`, Above 4G + Re-Size BAR ON) |
| **CPU** | AMD Ryzen 7 3700X (8C/16T Zen 2, `-march=znver2`, `amd-pstate-epp` `performance`) |
| **RAM** | 16 GB (2×8 GB) Dual-Channel DDR4-3200 |
| **GPU 0 (CUDA)** | NVIDIA TITAN Xp (12 GB GDDR5X, GP102 `10de:1b02`, open-source Rust `nvdriver`) |
| **GPU 1 (Vulkan)** | AMD Radeon RX Vega 56 Airboost (8 GB HBM2, `gfx900`, built-in `amdgpu` + Mesa RADV) |
| **Storage** | Samsung PM9A1 256 GB M.2 NVMe (`/boot/efi` 512 MB FAT32 + `/models` 233 GB `ext4`) |

---

## Measured Benchmarks (Linux 7.4 Bare Metal)

### 1. 20 GB Heterogeneous Dual-GPU (`CUDA0,Vulkan0`) vs. Single Vega 56 — **56.38B `QUASAR-QAT/Qwen4-35B-A3B`**
*All 40 MoE layers fit **100% in combined 20 GB VRAM (`-ncmoe 0 -ts 11,8`)**, while the 10.73 GB (20.5B) Engram/n-gram lookup table stays in DDR4-3200 / NVMe.*

| Model (56.38B Total) | Vega 56 Solo (8 GB + DDR4) | **Titan Xp + Vega 56 (20 GB VRAM)** | Speedup |
| :--- | :---: | :---: | :---: |
| **`Qwen4-35B-A3B-QUASAR-Q2_K_XL`** (23.75 GiB) | `292.5` pp512 / `35.25` tg64 (`-ncmoe 30`) | **`785.9` pp512 / `44.46` tg64** (`-ncmoe 0`) | **2.69× prefill / 1.26× gen** |
| **`Qwen4-35B-A3B-QUASAR-IQ3_S`** (26.17 GiB) | `122.7` pp512 / `29.50` tg64 (`-ncmoe 35`) | **`774.7` pp512 / `44.50` tg64** (`-ncmoe 0`) | **6.31× prefill / 1.51× gen** |

- **Live `llama-server` (`Q2_K_XL`, `256K` / `262,144` `q8_0` KV cache, 1 slot, `--agent`, `--webui`):** **`38.9 tok/s`** real-world generation with 100% of MoE weights in VRAM.

### 2. Single-GPU Dense Model: `NVIDIA-Nemotron-3.5-Bolt-E4B-UD-Q4_K_XL.gguf` (4.70 GiB)
*For comparison, an AMD BC-160 on Windows 11 scored ~1,000 tok/s prefill / ~40 tok/s generation.*

| GPU & Driver | Clocks | `pp512` (tok/s) | `tg128` (tok/s) |
| :--- | :--- | :---: | :---: |
| **AMD Vega 56** (stock, built-in `amdgpu` + RADV) | 1590 MHz / 800 MHz HBM2 | 1,521.9 | 55.57 |
| **AMD Vega 56** (baked OverDrive tune) | 1660 MHz @ 1125 mV / 940 MHz HBM2 | **1,694.3** | **64.47** |
| **NVIDIA TITAN Xp** (open-source `nvdriver`, P8 idle) | 607 MHz / 405 MHz GDDR5X | 532.6 | 6.57 |
| **NVIDIA TITAN Xp** (open-source `nvdriver` + **P0/Boost 3.0 patch**) | **1,911 MHz / 5,508 MHz GDDR5X** | **1,501.4** | **41.65** |

### 3. Budget ~$150 Single-Card 16 GB HBM2 Showcase: **AMD Instinct MI25 (WX 9100 VBIOS)**
*Tested on an Onda B250 mining board (Intel Core i5-6500, 8 GB DDR4, SATA SSD) booted off a single 123 MB `x86-64-v3` USB `BOOTX64.EFI` with zero out-of-tree drivers and only `75 MiB` RAM / `7 MiB` VRAM OS overhead (`16,360 / 16,368 MiB` HBM2 free!).*

- **Soft `pp_table` unlock ([`unlock-mi25-pptable`](initramfs_scripts/unlock-mi25-pptable)):** Patches the WX 9100 PowerPlay table live in RAM (zero VBIOS flashing) from `170 W` → `250 W` cap (`1,500 MHz @ 1,075 mV` core / `945 MHz @ 1,000 mV` HBM2).
- **PCIe Gen1 vs. Gen3 discovery:** Flipping the Onda B250 slot from `Gen1 x1` (`250 MB/s`) → `Gen3 x1` (`985 MB/s`) jumped generation by **+47%–55%**:

| Model on **$150 MI25 (16 GB HBM2, `250 W` soft `pp_table`)** | `Gen1 x1` (`250 MB/s`) | **`Gen3 x1` (`985 MB/s`)** |
| :--- | :---: | :---: |
| **`Qwen4-35B-A3B-QUASAR-Q2_K_XL`** *(56.38B, 100% HBM2 `-ncmoe 0`)* | `462.2` pp512 / `28.29` tg64 | **`509.7` pp512 / `43.90` tg64** |
| **`Nemotron-3.5-Bolt-E4B-Q4_K_M`** *(5.74 GiB, 100% HBM2)* | `1,012.5` pp512 / `39.22` tg128 | **`1,347.6` pp512 / `57.69` tg128** |

- **Live `llama-server` (`Qwen4-35B-A3B-QUASAR-Q2_K_XL`, `128K` native `f16` KV, `16,090 / 16,368 MiB` HBM2):** **`39.63 tok/s`** real-world generation and **`377.2 tok/s`** prefill on a single ~$150 card!

### 4. Single-GPU Dense 30B on 12 GB: **Meta `Muse-Glimmer-1.5-30B-UD-IQ2_XXS`** (`9.99 GiB`)
- **NVIDIA TITAN Xp (`CUDA0` solo, `950 mV` undervolt cap, `128K` `q8_0` KV, `11,036 / 12,288 MiB` VRAM):** **`342.7 tok/s` `pp512`** | **`14.55 tok/s` `tg128`** (`13.7–14.0 tok/s` live).

### 5. Single-GPU Hybrid (HBM2 + DDR4-3200): `Qwen3.5-35B-A3B-UD-IQ4_XS.gguf` (16.28 GiB)
- **Vega 56 Solo (`-ncmoe 30 -t 8 -fa 1`):** `272.2 tok/s` `pp512` | `34.93 tok/s` `tg64` (`6,503 / 8,176 MiB` HBM2 VRAM).

---

## Repository Layout

```text
├── config/
│   ├── appliance.conf                       # Default runtime config (baked into /etc/appliance.conf)
│   ├── profiles/                            # Drop-in hardware profiles (copy to /boot/efi/appliance.conf)
│   │   ├── dual-titan-xp-vega56-256k.conf   # 20 GB dual-GPU Qwen4 Q2_K_XL @ 256K context
│   │   ├── dual-titan-xp-vega56-iq3s.conf   # 20 GB dual-GPU Qwen4 IQ3_S @ 128K context
│   │   ├── vega56-solo.conf                 # 8 GB Vega 56 + DDR4 hybrid @ 128K f16 KV
│   │   └── titan-xp-solo.conf               # 12 GB Titan Xp solo on open-source nvdriver
│   ├── vega56.config                        # Minimal kernel config fragment (allnoconfig base)
│   ├── kernel.config                        # Full resolved Linux 6.12.123 config
│   └── kernel-7.4.config                    # Full resolved Linux 7.4.0 config (with CONFIG_MODULES=y)
├── patches/
│   └── nvdriver-titan-xp-0x1b02.patch       # Enables P0 GDDR5X + Boost 3.0 + PMU fan on Titan Xp (10de:1b02)
├── initramfs_scripts/
│   ├── init                                 # PID 1: config cascade, network, NVMe, AMD/NVIDIA bringup, llama-server
│   ├── start-llama                          # Hardware-aware llama-server launcher (auto or custom profile)
│   ├── load-nvidia                          # Auto-detects NVIDIA PCIe GPUs, loads nvidia_rs.ko & binds /dev nodes
│   ├── tune-vega                            # Sysfs helper for Vega 56 clocks, voltage, power cap, fan, temps
│   ├── vega-fan-daemon                      # Quiet dynamic Vega 56 blower fan curve (22% idle -> 80% load)
│   └── lspci                                # Zero-dependency /sys/bus/pci inspector
├── scripts/
│   ├── build_all.sh                         # Modular builder (AMD Vulkan, NVIDIA CUDA/nvdriver, or both)
│   └── deploy_ota.ps1                       # Over-the-air Ethernet updater (pushes BOOTX64.EFI + SHA-256 check)
└── format_usb.ps1                           # Windows Admin helper to format a FAT32 UEFI boot USB
```

---

## Runtime Configuration (No Rebuild Required!)

Copy any profile from [`config/profiles/`](config/profiles/) (or write your own) to `/boot/efi/appliance.conf` (FAT32) or `/models/appliance.conf` (`ext4`) and reboot — or restart `llama-server` with `/bin/start-llama`.

| Variable | Default | Description |
| :--- | :--- | :--- |
| `HOSTNAME` | `vega-llm` | Appliance hostname |
| `NET_IP` / `NET_GW` / `NET_DNS` | `192.168.128.8/24` / `.1` / `.1` | Static LAN networking |
| `EFI_DEV` / `MODELS_DEV` | `/dev/nvme0n1p1` / `p2` | Partitions for `/boot/efi` and `/models` |
| `AMD_GPU_TUNE` | `auto` | `auto` (tunes Vega 10 `1002:687f` only), `vega56`, or `none` |
| `NVIDIA_DRIVER` | `auto` | `auto` (loads `nvidia_rs.ko` if NVIDIA GPU found) or `none` |
| `LLAMA_PROFILE` | `auto` | `auto` (detects Dual/Vulkan/CUDA) or `custom` |
| `LLAMA_MODEL` | `Qwen4-35B-A3B-Q2_K_XL` | Path to `.gguf` (auto-discovers first `.gguf` in `/models` if absent) |
| `LLAMA_DEV` / `LLAMA_TS` | auto | Backend device list (e.g. `CUDA0,Vulkan0`) & tensor split (`11,8`) |
| `LLAMA_CTX` / `LLAMA_KV_TYPE` | `262144` / `q8_0` (dual) | Context length and KV cache quant (`f16`, `q8_0`, `q4_0`) |
| `LLAMA_NCMOE` | `0` (dual) / `30` (Vega solo) | MoE layers offloaded to CPU RAM (`0` = 100% VRAM) |
| `LLAMA_EXTRA_ARGS` | *(empty)* | Any extra `llama-server` CLI flags |

---

## Building From Source (Ubuntu 24.04 or WSL2)

### 1. Install prerequisites
```bash
sudo apt-get update
sudo apt-get install -y \
  build-essential flex bison libssl-dev libelf-dev bc cpio zstd lz4 \
  cmake ninja-build git curl tar \
  busybox-static linux-firmware \
  mesa-vulkan-drivers libvulkan-dev glslc vulkan-tools
```

### 2. Choose your build options
`scripts/build_all.sh` is parameterized via environment variables:

```bash
# Example A: Default AMD Vega 56 / MI25 Vulkan appliance
./scripts/build_all.sh

# Example B: Generic Intel/AMD CPU + multiple AMD GPU families (Vega 10, MI50, BC-160, W6800)
CPU_MARCH=x86-64-v2 AMD_FW_FAMILIES="vega10 vega20 navi12 sienna_cichlid" ./scripts/build_all.sh

# Example C: Full 20 GB Heterogeneous Dual-GPU (AMD Vulkan + NVIDIA CUDA + open-source Rust nvdriver)
GPU_BACKENDS=both CUDA_ARCHS="60;61" ENABLE_NVDRIVER=1 ./scripts/build_all.sh

# Example D: Bake a specific default profile into BOOTX64.EFI
APPLIANCE_CONF=config/profiles/vega56-solo.conf ./scripts/build_all.sh
```

> **Note on NVIDIA userspace:** When `ENABLE_NVDRIVER=1`, `build_all.sh` builds `nvidia_rs.ko` from `nvdriver` PR `#2180` with [`patches/nvdriver-titan-xp-0x1b02.patch`](patches/nvdriver-titan-xp-0x1b02.patch) applied. You will also need the matching `580.178.04` CUDA userspace libraries (`libcuda.so`, `libnvidia-ptxjitcompiler.so`, `libnvidia-ml.so`, `nvidia-smi`) and pre-GSP firmware packs (`gp10x.fw`, `gp107-acr.fw`, `gp107-pmu.fw`) staged in the initramfs (see `nvdriver`'s `extract_gv100_firmware.py --family all`).

---

## Deploying & Booting on Bare Metal

### Recommended BIOS Settings
- **Secure Boot:** Disabled | **CSM Support:** Disabled (UEFI-only)
- **Above 4G Decoding:** Enabled | **Re-Size BAR Support:** Enabled
- **X.M.P. / D.O.C.P.:** Enabled | **CPPC & Preferred Cores:** Enabled

### Booting & Over-The-Air (OTA) Updates
1. Format a USB drive as **FAT32** and copy `EFI/BOOT/BOOTX64.EFI` to `\EFI\BOOT\BOOTX64.EFI`.
2. For self-booting off an internal NVMe, create `/dev/nvme0n1p1` (512 MB FAT32 ESP) and `/dev/nvme0n1p2` (`ext4` for `/models`), copy `BOOTX64.EFI` to `/boot/efi/EFI/BOOT/BOOTX64.EFI`, and push future updates over Ethernet in ~2 seconds:
   ```powershell
   .\scripts\deploy_ota.ps1 -HostIp 192.168.128.8 -Reboot
   ```
3. Connect over your LAN:
   - **Web UI (Llama Chat + Agent):** `http://192.168.128.8:8080`
   - **Root Shell (LAN only, no auth):** `telnet 192.168.128.8` (port 23)

> **Security Note:** This image enables an unauthenticated Telnet root shell on port 23 and runs `llama-server` with `--allow-unauthenticated-tools` for fast LAN experimentation. Do **not** expose it directly to the internet; set `ENABLE_TELNET="0"`, `LLAMA_ENABLE_AGENT="0"`, and add `--api-key` in `appliance.conf` before deploying outside a trusted LAN.
