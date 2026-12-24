#!/usr/bin/env bash
# WSL Ubuntu 本地直接编 PS5 ELF（备用构建路径；CI 与发版权威产物走 ps5/build.sh Docker 构建）。
#
# 前置：
#   sudo apt-get update && sudo apt-get install -y \
#     clang llvm lld make pkg-config curl unzip binutils zlib1g-dev
# SDK 与依赖源码包放在 $HOME（SDK: ~/ps5-payload-sdk，
# libmicrohttpd-1.0.1.tar.gz, mbedtls-2.28.8.tar.gz）。
set -euo pipefail
cd "$(dirname "$0")/.."

SDK="${PS5_PAYLOAD_SDK:-$HOME/ps5-payload-sdk}"
TLS="${TLS_PREFIX:-$HOME/mbedtls-ps5}"
MHD_TGZ="${LIBMICROHTTPD_TARBALL:-$HOME/libmicrohttpd-1.0.1.tar.gz}"
MBED_TGZ="${MBEDTLS_TARBALL:-$HOME/mbedtls-2.28.8.tar.gz}"

if [[ ! -f "$SDK/bin/prospero-clang" ]]; then
  echo "找不到 SDK：$SDK/bin/prospero-clang（SDK 目录不存在或未解压）" >&2
  echo "当前 HOME=$HOME，家目录内容：" >&2
  ls -la "$HOME" 2>&1 | head -20 >&2 || true
  exit 1
fi
# 从 Windows 侧复制进 WSL 的文件会丢掉执行位（模式变成 644），
# 这里统一补回来；SDK 的 bin/、toolchain/ 下的都是脚本或工具。
if [[ ! -x "$SDK/bin/prospero-clang" ]]; then
  echo "SDK 脚本缺少执行位，正在 chmod +x ..."
  chmod -R u+rwX "$SDK" 2>/dev/null || true
  for d in "$SDK/bin" "$SDK/toolchain" "$SDK/target/bin"; do
    if [[ -d "$d" ]]; then
      chmod +x "$d"/* 2>/dev/null || true
    fi
  done
fi
if [[ ! -x "$SDK/bin/prospero-clang" ]]; then
  echo "SDK 脚本仍不可执行：$SDK/bin/prospero-clang" >&2
  ls -ld "$SDK" "$SDK/bin" >&2 || true
  ls -l "$SDK/bin/prospero-clang" >&2 || true
  exit 1
fi
have_llvm_config=0
for c in llvm-config-21 llvm-config-20 llvm-config-19 llvm-config-18 llvm-config-17 llvm-config; do
  if command -v "$c" >/dev/null 2>&1; then have_llvm_config=1; break; fi
done
if ! command -v clang >/dev/null 2>&1 || [ "$have_llvm_config" = 0 ]; then
  echo "缺 clang/llvm：先 sudo apt-get install -y clang llvm lld make pkg-config curl unzip binutils zlib1g-dev" >&2
  exit 1
fi
pick_tool() {
  for c in "$@"; do
    if command -v "$c" >/dev/null 2>&1; then echo "$c"; return 0; fi
  done
  return 1
}
AR_BIN="${MBEDTLS_AR:-$(pick_tool llvm-ar llvm-ar-21 llvm-ar-20 llvm-ar-19 llvm-ar-18 llvm-ar-17 || true)}"
RANLIB_BIN="${MBEDTLS_RANLIB:-$(pick_tool llvm-ranlib llvm-ranlib-21 llvm-ranlib-20 llvm-ranlib-19 llvm-ranlib-18 llvm-ranlib-17 || true)}"

export PS5_PAYLOAD_SDK="$SDK"

if ! "$SDK/bin/prospero-pkg-config" --exists libmicrohttpd; then
  LIBMICROHTTPD_TARBALL="$MHD_TGZ" bash install-libmicrohttpd.sh
fi

if [[ ! -f "$TLS/lib/libmbedtls.a" ]]; then
  MBEDTLS_PREFIX="$TLS" MBEDTLS_TARBALL="$MBED_TGZ" \
    MBEDTLS_AR="$AR_BIN" MBEDTLS_RANLIB="$RANLIB_BIN" \
    bash install-mbedtls.sh
fi

make clean >/dev/null 2>&1 || true
make BUILD_ID="${BUILD_ID:-wsl-local}" PS5_PAYLOAD_SDK="$SDK" TLS_PREFIX="$TLS"
V=$(sed -n 's/^APP_VERSION := //p' Makefile | tr -d ' ')
ls -l "Pan-DL_v${V}.elf"
