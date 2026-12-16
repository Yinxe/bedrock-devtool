#!/usr/bin/env bash
# 构建原生 mod，产出 .levipack。
#
# 用法：
#   ./scripts/build.sh              # 增量构建
#   ./scripts/build.sh --clean      # 先清空 build 目录
#
# 环境变量：
#   ANDROID_NDK_HOME  NDK 根目录；未设置时按常见位置推断
#
# 依赖全部随仓库分发（third_party/：preloader 头文件、fmt、nlohmann json），
# 不联网拉取，也不依赖外部仓库。
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"
BUILD_DIR="${PROJECT_DIR}/build/arm64-v8a"

if [[ "${1:-}" == "--clean" ]]; then
  rm -rf "${PROJECT_DIR}/build"
  echo "已清空 build 目录"
fi

# ---- 定位 NDK ----
if [[ -z "${ANDROID_NDK_HOME:-}" ]]; then
  for candidate in \
    "/tmp/android-ndk-r28c" \
    "$HOME/Android/Sdk/ndk/28.2.13676358" \
    "/opt/android-ndk-r28c"; do
    if [[ -f "${candidate}/build/cmake/android.toolchain.cmake" ]]; then
      ANDROID_NDK_HOME="${candidate}"
      break
    fi
  done
fi

if [[ -z "${ANDROID_NDK_HOME:-}" || ! -d "${ANDROID_NDK_HOME}/toolchains/llvm/prebuilt/linux-x86_64/sysroot" ]]; then
  echo "错误：找不到可用的 NDK。请设置 ANDROID_NDK_HOME。" >&2
  exit 1
fi
export ANDROID_NDK_HOME
echo "NDK: ${ANDROID_NDK_HOME}"

# 主机是 aarch64 时用自定义 toolchain（NDK 自带工具链是 x86_64，无法执行）
HOST_ARCH="$(uname -m)"
if [[ "${HOST_ARCH}" == "aarch64" ]]; then
  TOOLCHAIN_FILE="${PROJECT_DIR}/cmake/android-aarch64-host.cmake"
  echo "主机架构 ${HOST_ARCH}，使用自定义 toolchain"
else
  TOOLCHAIN_FILE="${ANDROID_NDK_HOME}/build/cmake/android.toolchain.cmake"
  echo "主机架构 ${HOST_ARCH}，使用 NDK 自带 toolchain"
fi

# 构建标识：每次构建唯一。外部可通过环境变量 MOD_BUILD_ID 指定，否则由 CMake 按时间生成。
# 注意不要用 -D 传入：CMake 会把 -D 值写进 CMakeCache，增量构建时复用旧标识。
if [[ -z "${MOD_BUILD_ID:-}" ]]; then
  export MOD_BUILD_ID="$(date +%m%d%H%M%S)"
fi

cmake -S "${PROJECT_DIR}" -B "${BUILD_DIR}" \
  -G Ninja \
  -DCMAKE_MAKE_PROGRAM="$(command -v ninja)" \
  -DCMAKE_TOOLCHAIN_FILE="${TOOLCHAIN_FILE}" \
  -DANDROID_NDK_HOME="${ANDROID_NDK_HOME}" \
  -DANDROID_ABI=arm64-v8a \
  -DANDROID_PLATFORM=android-28 \
  -DANDROID_STL=c++_shared \
  -DCMAKE_BUILD_TYPE=Release

cmake --build "${BUILD_DIR}"

# 符号检查：确认没有未定义的内部符号。
# 这类问题编译能过、链接也能过，只在游戏 dlopen 时报
# "cannot locate symbol"，排查成本很高，所以在这里拦下来。
SO_FILE="${BUILD_DIR}/lib${MOD_LIBRARY_NAME:-bedrock_devtool}.so"
if [[ -f "${SO_FILE}" ]]; then
  UNDEF=$(nm -D -u "${SO_FILE}" 2>/dev/null | grep -E "rcb" || true)
  if [[ -n "${UNDEF}" ]]; then
    echo
    echo "错误：存在未定义的内部符号，游戏加载会失败：" >&2
    echo "${UNDEF}" >&2
    echo "原因通常是函数定义落在匿名命名空间里，与头文件声明不匹配。" >&2
    exit 1
  fi
  echo "符号检查通过：无未定义的内部符号"
fi

echo
echo "构建完成，产物："
ls -1t "${BUILD_DIR}"/*.levipack 2>/dev/null | head -1 | xargs -r ls -lh
