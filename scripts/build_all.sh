#!/usr/bin/env bash
# Reproducible single-file UEFI LLM OS builder
# Supports AMD-only (Vulkan/RADV), NVIDIA-only (open-source Rust nvdriver + CUDA), or Dual Heterogeneous AMD+NVIDIA!
# Tested on Ubuntu 24.04 (native Linux or WSL2).
#
# Configurable environment variables:
#   BUILD_DIR        Working build directory                (default: $HOME/vega_os_build)
#   KERNEL_VER       Linux kernel version                   (default: 7.4)
#   CPU_MARCH        GCC -march target                      (default: znver2; use x86-64-v2 for generic x86_64)
#   GPU_BACKENDS     vulkan | cuda | both                   (default: vulkan)
#   CUDA_ARCHS       CUDA SM architectures when cuda/both   (default: "60;61")
#   AMD_FW_FAMILIES  Space-separated AMD firmware prefixes  (default: "vega10"; e.g. "vega10 vega20 navi12")
#   ENABLE_NVDRIVER  0 | 1 — build open-source nvidia_rs.ko (default: 0; requires rustup + PR #2180)
#   APPLIANCE_CONF   Default appliance.conf baked into EFI  (default: config/appliance.conf)
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"
BUILD_DIR="${BUILD_DIR:-$HOME/vega_os_build}"
KERNEL_VER="${KERNEL_VER:-7.4}"
CPU_MARCH="${CPU_MARCH:-znver2}"
GPU_BACKENDS="${GPU_BACKENDS:-vulkan}"
CUDA_ARCHS="${CUDA_ARCHS:-60;61}"
AMD_FW_FAMILIES="${AMD_FW_FAMILIES:-vega10}"
ENABLE_NVDRIVER="${ENABLE_NVDRIVER:-0}"
APPLIANCE_CONF="${APPLIANCE_CONF:-$REPO_DIR/config/appliance.conf}"

echo "=== [1/6] Checking dependencies (backends=$GPU_BACKENDS, march=$CPU_MARCH, nvdriver=$ENABLE_NVDRIVER) ==="
for cmd in gcc g++ make cmake ninja git flex bison bc cpio zstd lz4 curl tar; do
  command -v "$cmd" >/dev/null || { echo "Missing required tool: $cmd"; exit 1; }
done
[ -x /bin/busybox ] || { echo "Install busybox-static first"; exit 1; }
if [ "$GPU_BACKENDS" = "vulkan" ] || [ "$GPU_BACKENDS" = "both" ]; then
  [ -f /usr/lib/x86_64-linux-gnu/libvulkan_radeon.so ] || { echo "Install mesa-vulkan-drivers libvulkan-dev glslc vulkan-tools"; exit 1; }
fi

mkdir -p "$BUILD_DIR"/{firmware/amdgpu,firmware/rtl_nic}

echo "=== [2/6] Extracting AMD ($AMD_FW_FAMILIES) & Realtek r8169 firmware blobs ==="
for fam in $AMD_FW_FAMILIES; do
  for f in /lib/firmware/amdgpu/${fam}_*.bin.zst; do
    [ -f "$f" ] || continue
    zstd -d -f -q "$f" -o "$BUILD_DIR/firmware/amdgpu/$(basename "$f" .zst)"
  done
done
for f in /lib/firmware/rtl_nic/rtl8168*.fw.zst; do
  [ -f "$f" ] || continue
  zstd -d -f -q "$f" -o "$BUILD_DIR/firmware/rtl_nic/$(basename "$f" .zst)"
done

echo "=== [3/6] Fetching & building llama.cpp ($CPU_MARCH, backends=$GPU_BACKENDS) ==="
if [ ! -d "$BUILD_DIR/llama.cpp" ]; then
  git clone --depth 1 https://github.com/ggml-org/llama.cpp.git "$BUILD_DIR/llama.cpp"
fi

CMAKE_GPU_FLAGS=()
case "$GPU_BACKENDS" in
  vulkan)
    CMAKE_GPU_FLAGS+=(-DGGML_VULKAN=ON -DGGML_CUDA=OFF)
    ;;
  cuda)
    CMAKE_GPU_FLAGS+=(-DGGML_VULKAN=OFF -DGGML_CUDA=ON "-DCMAKE_CUDA_ARCHITECTURES=$CUDA_ARCHS")
    ;;
  both)
    CMAKE_GPU_FLAGS+=(-DGGML_VULKAN=ON -DGGML_CUDA=ON "-DCMAKE_CUDA_ARCHITECTURES=$CUDA_ARCHS")
    ;;
  *)
    echo "Unknown GPU_BACKENDS: $GPU_BACKENDS (use vulkan, cuda, or both)"; exit 1
    ;;
esac

cmake -S "$BUILD_DIR/llama.cpp" -B "$BUILD_DIR/llama.cpp/build-$GPU_BACKENDS" -G Ninja \
  -DCMAKE_BUILD_TYPE=Release \
  "${CMAKE_GPU_FLAGS[@]}" \
  -DGGML_NATIVE=OFF \
  -DGGML_AVX=ON -DGGML_AVX2=ON -DGGML_FMA=ON -DGGML_F16C=ON -DGGML_BMI2=ON \
  -DCMAKE_C_FLAGS="-march=$CPU_MARCH -O3" \
  -DCMAKE_CXX_FLAGS="-march=$CPU_MARCH -O3" \
  -DBUILD_SHARED_LIBS=OFF \
  -DLLAMA_CURL=OFF -DLLAMA_OPENSSL=OFF \
  -DLLAMA_BUILD_TESTS=OFF -DLLAMA_BUILD_EXAMPLES=OFF
cmake --build "$BUILD_DIR/llama.cpp/build-$GPU_BACKENDS" --target llama-server llama-bench llama-cli -j"$(nproc)"

echo "=== [4/6] Assembling embedded initramfs ==="
ROOT="$BUILD_DIR/initramfs"
rm -rf "$ROOT"
mkdir -p "$ROOT"/{bin,sbin,etc,proc,sys,dev,dev/pts,run,tmp,root,mnt,models,boot/efi,usr/bin,usr/sbin,lib64,usr/lib/x86_64-linux-gnu,lib/x86_64-linux-gnu,usr/share/vulkan/icd.d,usr/share/libdrm,usr/share/drirc.d}

cp /bin/busybox "$ROOT/bin/busybox"
chmod 755 "$ROOT/bin/busybox"
for app in $(/bin/busybox --list); do
  [ "$app" = "busybox" ] && continue
  ln -sf /bin/busybox "$ROOT/bin/$app"
done

# Custom scripts & baked-in appliance config
cp "$REPO_DIR/initramfs_scripts/init" "$ROOT/init"
cp "$REPO_DIR/initramfs_scripts/tune-vega" "$ROOT/bin/tune-vega"
cp "$REPO_DIR/initramfs_scripts/unlock-mi25-pptable" "$ROOT/bin/unlock-mi25-pptable"
cp "$REPO_DIR/initramfs_scripts/vega-fan-daemon" "$ROOT/bin/vega-fan-daemon"
cp "$REPO_DIR/initramfs_scripts/start-llama" "$ROOT/bin/start-llama"
cp "$REPO_DIR/initramfs_scripts/load-nvidia" "$ROOT/bin/load-nvidia"
cp "$REPO_DIR/initramfs_scripts/lspci" "$ROOT/bin/lspci"
cp "$APPLIANCE_CONF" "$ROOT/etc/appliance.conf"
chmod 755 "$ROOT/init" "$ROOT/bin/tune-vega" "$ROOT/bin/unlock-mi25-pptable" "$ROOT/bin/vega-fan-daemon" "$ROOT/bin/start-llama" "$ROOT/bin/load-nvidia" "$ROOT/bin/lspci"

cat > "$ROOT/etc/passwd" << 'EOF'
root:x:0:0:root:/root:/bin/sh
EOF
cat > "$ROOT/etc/group" << 'EOF'
root:x:0:
EOF
cat > "$ROOT/etc/hosts" << 'EOF'
127.0.0.1 localhost
EOF

ICD_NAME="radeon_icd.json"
if [ "$GPU_BACKENDS" = "vulkan" ] || [ "$GPU_BACKENDS" = "both" ]; then
  ICD=$(ls /usr/share/vulkan/icd.d/radeon_icd*.json | head -n 1)
  ICD_NAME=$(basename "$ICD")
  sed 's|"libvulkan_radeon.so"|"/usr/lib/x86_64-linux-gnu/libvulkan_radeon.so"|' "$ICD" > "$ROOT/usr/share/vulkan/icd.d/$ICD_NAME"
  cp /usr/lib/x86_64-linux-gnu/libvulkan_radeon.so "$ROOT/usr/lib/x86_64-linux-gnu/"
  [ -f /usr/share/libdrm/amdgpu.ids ] && cp /usr/share/libdrm/amdgpu.ids "$ROOT/usr/share/libdrm/"
  cp /usr/share/drirc.d/* "$ROOT/usr/share/drirc.d/" 2>/dev/null || true
  [ -x /usr/bin/vulkaninfo ] && cp /usr/bin/vulkaninfo "$ROOT/usr/bin/vulkaninfo"
fi

cat > "$ROOT/etc/profile" << EOF
export PATH=/models/opt/dual/bin:/bin:/sbin:/usr/bin:/usr/sbin
export HOME=/root
export TERM=linux
export VK_ICD_FILENAMES=/usr/share/vulkan/icd.d/$ICD_NAME
export LD_LIBRARY_PATH=/models/opt/dual/lib:/usr/lib/x86_64-linux-gnu:/lib/x86_64-linux-gnu
PS1='[vega-llm \w]# '
EOF

for b in llama-server llama-bench llama-cli; do
  cp "$BUILD_DIR/llama.cpp/build-$GPU_BACKENDS/bin/$b" "$ROOT/usr/bin/$b"
  strip --strip-unneeded "$ROOT/usr/bin/$b" || true
  chmod 755 "$ROOT/usr/bin/$b"
done
[ -x /sbin/mke2fs ] && { cp /sbin/mke2fs "$ROOT/sbin/mke2fs"; ln -sf /sbin/mke2fs "$ROOT/sbin/mkfs.ext4"; }
cp -L /lib64/ld-linux-x86-64.so.2 "$ROOT/lib64/ld-linux-x86-64.so.2"

copy_deps() {
  ldd "$1" 2>/dev/null | awk '/=> \// {print $3} /^\t\// {print $1}' | while read -r lib; do
    [ -f "$lib" ] || continue
    mkdir -p "$ROOT$(dirname "$lib")"
    [ -e "$ROOT$lib" ] || cp -L "$lib" "$ROOT$lib"
  done
}
for f in "$ROOT/usr/bin/llama-server" "$ROOT/usr/bin/llama-bench" "$ROOT/usr/bin/llama-cli" \
         "$ROOT/usr/bin/vulkaninfo" "$ROOT/sbin/mke2fs" "$ROOT/usr/lib/x86_64-linux-gnu/libvulkan_radeon.so"; do
  [ -f "$f" ] && copy_deps "$f"
done
for extra in libnss_files.so.2 libnss_dns.so.2 libresolv.so.2 libgcc_s.so.1; do
  p=$(find /lib/x86_64-linux-gnu /usr/lib/x86_64-linux-gnu -name "$extra" 2>/dev/null | head -n 1)
  [ -n "$p" ] && { mkdir -p "$ROOT$(dirname "$p")"; cp -L "$p" "$ROOT$p"; }
done

echo "=== [5/6] Downloading & configuring Linux $KERNEL_VER ==="
KDIR="$BUILD_DIR/linux-$KERNEL_VER"
if [ ! -d "$KDIR" ]; then
  MAJOR="${KERNEL_VER%%.*}"
  curl -fL -o "$BUILD_DIR/linux-$KERNEL_VER.tar.xz" "https://cdn.kernel.org/pub/linux/kernel/v${MAJOR}.x/linux-${KERNEL_VER}.tar.xz"
  tar -xf "$BUILD_DIR/linux-$KERNEL_VER.tar.xz" -C "$BUILD_DIR"
fi

FW_LIST=$(cd "$BUILD_DIR/firmware" && find amdgpu rtl_nic -type f | sort | tr '\n' ' ' | sed 's/ $//')
FRAG="$BUILD_DIR/resolved.config"
sed \
  -e "s|CONFIG_INITRAMFS_SOURCE=.*|CONFIG_INITRAMFS_SOURCE=\"$ROOT\"|" \
  -e "s|CONFIG_EXTRA_FIRMWARE_DIR=.*|CONFIG_EXTRA_FIRMWARE_DIR=\"$BUILD_DIR/firmware\"|" \
  -e "s|CONFIG_EXTRA_FIRMWARE=.*|CONFIG_EXTRA_FIRMWARE=\"$FW_LIST\"|" \
  "$REPO_DIR/config/vega56.config" > "$FRAG"

cd "$KDIR"
make allnoconfig
./scripts/kconfig/merge_config.sh -m .config "$FRAG"
./scripts/config --disable KERNEL_ZSTD --enable KERNEL_LZ4 --disable INITRAMFS_COMPRESSION_ZSTD --enable INITRAMFS_COMPRESSION_LZ4
if [ "$ENABLE_NVDRIVER" = "1" ]; then
  ./scripts/config --enable MODULES --enable MODULE_UNLOAD
fi
make olddefconfig

if [ "$ENABLE_NVDRIVER" = "1" ]; then
  echo "=== [5b/6] Building open-source Rust nvidia_rs.ko (nvdriver PR #2180 + Titan Xp patch) ==="
  make -j"$(nproc)" KCFLAGS="-march=$CPU_MARCH" modules_prepare
  make -j"$(nproc)" KCFLAGS="-march=$CPU_MARCH" modules
  if [ ! -d "$BUILD_DIR/nvdriver" ]; then
    git clone https://github.com/nvdriver/nvdriver.git "$BUILD_DIR/nvdriver"
    cd "$BUILD_DIR/nvdriver"
    git fetch origin pull/2180/head:gp102-boost3-pr
    git checkout gp102-boost3-pr
    git apply "$REPO_DIR/patches/nvdriver-titan-xp-0x1b02.patch"
  fi
  cd "$BUILD_DIR/nvdriver"
  KREL=$(make -s -C "$KDIR" kernelrelease)
  make KERNEL_UNAME="$KREL" SYSSRC="$KDIR" SYSOUT="$KDIR" modules -j"$(nproc)"
  mkdir -p "$ROOT/lib/modules/$KREL"
  cp kernel-open/nvidia_rs.ko "$ROOT/lib/modules/$KREL/nvidia_rs.ko"
  strip --strip-debug "$ROOT/lib/modules/$KREL/nvidia_rs.ko"
  cd "$KDIR"
fi

echo "=== [6/6] Compiling single-file BOOTX64.EFI (-march=$CPU_MARCH) ==="
make -j"$(nproc)" KCFLAGS="-march=$CPU_MARCH" bzImage

mkdir -p "$REPO_DIR/EFI/BOOT"
cp arch/x86/boot/bzImage "$REPO_DIR/EFI/BOOT/BOOTX64.EFI"
ls -lh "$REPO_DIR/EFI/BOOT/BOOTX64.EFI"
sha256sum "$REPO_DIR/EFI/BOOT/BOOTX64.EFI"
echo "BUILD_DONE: $REPO_DIR/EFI/BOOT/BOOTX64.EFI"
