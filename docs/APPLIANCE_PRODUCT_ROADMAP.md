# Local LLM LAN Appliance — Productization Roadmap & Notes

Concept: A plug-and-play, zero-subscription, single-GPU **local LLM LAN appliance** built on **Vega-LLM OS** (monolithic single-file Linux 7.4 `BOOTX64.EFI`). A buyer plugs in power + Ethernet, opens `http://llm.local:8080`, and gets unlimited private access to modern 30B–56B local models with 128K–256K context — zero Docker, zero ROCm/CUDA driver headaches, zero cloud privacy leaks.

---

## Core Architectural Advantages
- **Immutable OS in RAM (`BOOTX64.EFI`):** The entire OS (~123 MB LZ4-compressed Linux 7.4 + BusyBox + Mesa RADV + `llama.cpp`) runs out of RAM. Customers literally cannot brick or corrupt the OS by pulling the power cord.
- **Zero-Rebuild Modularity (`appliance.conf`):** Swapping GPUs, models, network mode, or power/thermal profiles requires only editing a small config file on the FAT32 EFI partition or `/models`.
- **100% Mainline Open-Source GPU Stack (AMD):** Uses mainline Linux `amdgpu` + Mesa RADV Vulkan (completely bypassing AMD's discontinued ROCm stack for Vega 10 / `gfx900` and Vega 20 / `gfx906`).

---

## Reference Hardware & BOM Strategy

### Sweet-Spot Target: **AMD Instinct MI25 (16 GB HBM2, WX 9100 VBIOS)**
- **Why MI25:** ~$120–$150 used (~$9/GB HBM2), 16 GB HBM2 (`484 GB/s`), native 2×-rate FP16, onboard 4-pin PWM fan header, Mini-DisplayPort unlocked via Radeon Pro WX 9100 VBIOS.
- **Cooling:** Dual-ball-bearing 75×25 mm 12V 4-pin GPU radial blower (**`PLB07525B12HH`** or **`FD7525H12D`**, 37 mm 3-screw triangle mount, ~$12–$18) paired with `vega-fan-daemon` (`~950 RPM` quiet idle, ramps automatically under load).
- **Power & Clock Profile:** Soft `pp_table` in RAM (`unlock-mi25-pptable`, zero VBIOS flashing) capped safely at **200–250 W**, `1,500 MHz @ 1,075 mV` core, `945 MHz @ 1,000 mV` HBM2 (`-b 2048 -ub 512 -fa on`). Runs safely on any 500 W+ PSU.
- **Measured Performance (on a 4-core i5-6500 + 8 GB RAM + PCIe Gen3 x1!):**
  - **`Qwen4-35B-A3B-QUASAR-Q2_K_XL` (56.38B, 128K `f16` KV, 100% HBM2):** **`509.7 tok/s`** `pp512` / **`43.9 tok/s`** `tg64` (`39.6 tok/s` live real-world)
  - **`Muse-Glimmer-1.5-30B-UD-IQ2_XXS` (30B dense, 256K `q8_0` KV, 100% HBM2):** **`17.1 tok/s`** live real-world (with `4.46 GiB` HBM2 still free — enough to step up to 3-bit `IQ3_M`!)

### Supply-Risk Backup GPUs (Same `appliance.conf` Architecture)
Because used MI25 supply at ≤$150 is finite, keep the image hardware-agnostic across:
1. **AMD Instinct MI25 (16 GB HBM2)** — primary ~$150 target (`vega10`)
2. **AMD Instinct MI50 (16 GB / 32 GB HBM2, `1,024 GB/s`)** — premium tier (`AMD_FW_FAMILIES="vega20"`)
3. **Intel Arc A770 (16 GB GDDR6, `560 GB/s`)** — retail desktop fallback with standard cooler (`i915`/`xe` + Mesa ANV Vulkan)
4. **NVIDIA TITAN Xp (12 GB) / P100 (16 GB HBM2) / CMP 100-210 (16 GB HBM2)** — optional open-source Rust `nvdriver` builds

### Rough Target BOM (~$350–$420)
| Component | Target Cost | Notes |
| :--- | :---: | :--- |
| AMD Instinct MI25 (16 GB HBM2) | ~$130–$150 | Flashed to WX 9100 VBIOS |
| 75 mm Dual-Ball Blower Fan (`PLB07525B12HH` / `FD7525H12D`) | ~$15 | Plugs into onboard 4-pin PWM header |
| Used mATX Motherboard + 4C/6C CPU + 16 GB DDR4 | ~$100–$130 | Must support Above 4G Decoding + Re-Size BAR + PCIe 3.0 x16 |
| 256 GB M.2 NVMe SSD | ~$25 | 512 MB FAT32 ESP + `ext4` `/models` |
| 500–550 W 80+ Bronze/Gold PSU | ~$40–$50 | Ample headroom for 200–250 W GPU + 65 W CPU |
| Compact mATX or 2020 T-Slot Open-Air Frame | ~$35–$50 | Great airflow + clean aesthetic |

---

## Productization Checklist (Zero-Support-Ticket Appliance)

### 1. Zero-Config Networking (DHCP + mDNS `llm.local`)
- Replace default static IP with **BusyBox `udhcpc`** (DHCP client) so the appliance works on any home/office router immediately.
- Add a tiny mDNS responder advertising **`llm.local`** (and print the acquired IP on the local console / HDMI / Mini-DP screen).
- Keep static IP available as an optional override in `appliance.conf`.

### 2. Lightweight Web Admin & Model Switcher (Port `80`)
- Serve a minimal BusyBox `httpd` + CGI dashboard on port `80` (linking straight to `llama-server` on `:8080`):
  - **Live hardware card:** GPU temp (edge/junction/HBM2), fan RPM, power draw (W), VRAM used/total.
  - **One-click Model Switcher:** Toggle between pre-loaded models (e.g., *Fast 40 tok/s — Qwen4 56B* vs. *Deep 17 tok/s — Muse Glimmer 1.5 30B*) without touching SSH.
  - **Appliance controls:** Clean **Reboot** / **Shutdown** buttons, network info, and optional API key setup.

### 3. Hardened Customer Defaults & Agent Sandboxing
- **Unprivileged `llama-server` user (`llm`):** Run `llama-server` as non-root `uid 1001` so the built-in `--agent` tools **cannot** delete models, edit `/etc/shadow`, touch `/boot/efi`, or modify `/sys` GPU clocks.
  - `/models/llm/models` mounted/owned read-only for `llm`.
  - Write access granted **only** to `/models/agent_workspace`, `/models/prompt_cache`, and `/models/slots`.
- **Network & shell hardening:**
  - `ENABLE_TELNET="0"` by default.
  - Dropbear SSH (`:22`, `brian`/admin user + `sudo`, root SSH disabled via `-w`) disabled by default on customer units — or enabled with a per-unit random password printed on the chassis label.
  - Require `--api-key` (and disable `--allow-unauthenticated-tools`) before enabling remote access.

### 4. Optional Remote Access (Cloudflare Zero Trust)
- **`cloudflared` Private Network Tunnel:** Single static binary (no systemd, no D-Bus, no `nftables`), configured via `CF_TUNNEL_TOKEN` in `appliance.conf`. Routes the appliance's LAN IP directly into a user's existing **Cloudflare WARP** mesh for private anywhere access to `:8080` and SSH `:22`.

### 5. Commercial Licensing & Compliance
- **Pre-loaded models:** Ship **Apache 2.0 / MIT** models only so redistribution is 100% commercially clean:
  - `QUASAR-QAT/Qwen4-35B-A3B` (Apache 2.0)
  - `Meta Muse-Glimmer-1.5-30B` (Apache 2.0)
  - `IBM Granite 4.2` (Apache 2.0)
- **Open-source / GPL compliance:** Linux kernel, BusyBox, Dropbear, Mesa RADV, and `llama.cpp` source/build instructions remain publicly available in `waz664/vega-llm-os` (including exact kernel config and patches).

---

## Next Implementation Milestones
- [ ] Add `udhcpc` DHCP mode (`NET_MODE="dhcp|static"`) + `llm.local` mDNS to `initramfs_scripts/init`
- [ ] Add unprivileged `llm` user + sandboxed `/models/agent_workspace` in `start-llama`
- [ ] Build lightweight BusyBox `httpd` CGI status + model-switcher page on port `80`
- [ ] Add optional `cloudflared` static binary + `CF_TUNNEL_TOKEN` support in `appliance.conf`
- [ ] Test full cold-boot experience on a fresh PCIe 3.0 x16 motherboard with MI25 + `PLB07525B12HH` blower
