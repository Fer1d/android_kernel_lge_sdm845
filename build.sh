#!/usr/bin/env bash
set -eo pipefail

cd -- "$(dirname -- "$0")"

# ===== 路径配置 =====
CLANG_PATH=/home/six/toolchain/clang-r510928/bin
GCC64_PATH=/home/six/toolchain/gcc-64/bin
GCC32_PATH=/home/six/toolchain/gcc-32/bin
defconfig=arch/arm64/configs/STB_EM_defconfig
override_lto=${LTO+x}
if [[ $override_lto ]]; then
  case "$LTO" in
    thin|full|none) ;;
    *) printf 'LTO 必须为 thin、full 或 none\n' >&2; exit 2 ;;
  esac
elif ! grep -qx 'CONFIG_LTO_CLANG=y[[:space:]]*' "$defconfig"; then
  LTO=none
elif grep -qx 'CONFIG_THINLTO=y[[:space:]]*' "$defconfig"; then
  LTO=thin
else
  LTO=full
fi
OUTPUT_DIR="${OUTPUT_DIR:-${OUTPUT_PREFIX:-.out-clang18}-$LTO}"
config="$OUTPUT_DIR/.config"
KERNEL_LOG="${OUTPUT_DIR}/build.log"

if [[ ! -x "$CLANG_PATH/clang" ]]; then
  printf '找不到可执行的编译器：%s/clang\n' "$CLANG_PATH" >&2
  exit 1
fi

# 按模式保留增量构建结果
mkdir -p "${OUTPUT_DIR}"

# 初始化日志文件
echo "======= 内核编译日志 $(date) =======" > "${KERNEL_LOG}"
echo "" >> "${KERNEL_LOG}"

# 设置编译环境
# 注意: CC=clang 必须作为 make 参数传入(Makefile 里 CC = $(CROSS_COMPILE)gcc
# 是 = 赋值, export 环境变量不生效, 会导致去找不存在的 aarch64-linux-android-gcc)
export PATH="$CLANG_PATH:$PATH"
export CLANG_TRIPLE=aarch64-linux-gnu-
export CROSS_COMPILE=$GCC64_PATH/aarch64-linux-android-
export CROSS_COMPILE_ARM32=$GCC32_PATH/arm-linux-androideabi-

# 生成配置
echo "[$(date '+%Y-%m-%d %H:%M:%S')] 开始生成配置..." | tee -a "${KERNEL_LOG}"
kmake() {
  make O="$OUTPUT_DIR" ARCH=arm64 CC="$CLANG_PATH/clang" LD="$CLANG_PATH/ld.lld" \
    AR=llvm-ar NM=llvm-nm OBJCOPY=llvm-objcopy OBJDUMP=llvm-objdump \
    CLANG_TRIPLE="$CLANG_TRIPLE" CROSS_COMPILE="$CROSS_COMPILE" "$@" 2>&1 | tee -a "$KERNEL_LOG"
}
kmake "${defconfig##*/}"
if [[ $override_lto ]]; then
  if [[ $LTO == none ]]; then
    scripts/config --file "$config" -d LTO_CLANG -e LTO_NONE
  else
    thin=-d
    [[ $LTO != thin ]] || thin=-e
    scripts/config --file "$config" -d LTO_NONE -e LTO_CLANG "$thin" THINLTO
  fi
  kmake olddefconfig
fi
case "$LTO" in
  thin) grep -qx CONFIG_THINLTO=y "$config" ;;
  full) grep -qx CONFIG_LTO_CLANG=y "$config" && grep -qx '# CONFIG_THINLTO is not set' "$config" ;;
  none) grep -qx CONFIG_LTO_NONE=y "$config" ;;
esac || { printf 'LTO=%s 配置失败\n' "$LTO" >&2; exit 1; }
printf 'LTO=%s\n' "$LTO" | tee -a "$KERNEL_LOG"

# 执行编译
echo "" >> "${KERNEL_LOG}"
echo "[$(date '+%Y-%m-%d %H:%M:%S')] 开始编译内核..." | tee -a "${KERNEL_LOG}"
kmake -j"$(nproc)"
if [[ $LTO != none ]]; then
  grep -q -- "-flto=$LTO " "$OUTPUT_DIR/init/.main.o.cmd"
  llvm-dis -o /dev/null "$OUTPUT_DIR/init/main.o"
fi

IMAGE="${OUTPUT_DIR}/arch/arm64/boot/Image.gz-dtb"
if [[ ! -s "$IMAGE" ]]; then
  printf '编译失败：%s 不存在或为空\n' "$IMAGE" | tee -a "$KERNEL_LOG" >&2
  exit 1
fi
python3 scripts/check-arm64-image.py "$OUTPUT_DIR" 2>&1 | tee -a "$KERNEL_LOG"

echo "" >> "${KERNEL_LOG}"
echo "[$(date '+%Y-%m-%d %H:%M:%S')] 编译完成！" | tee -a "${KERNEL_LOG}"