#!/usr/bin/env bash
# C++ 代码检查：格式 + 符号。
#
# 为什么不跑 clang-tidy：单个文件要 11 秒（重复解析 nlohmann/json、fmt、
# preloader SDK 等头文件），11 个文件串行约 2 分钟，日常迭代太慢。
# 静态分析改为按需手动跑：
#   clang-tidy-18 -p build/arm64-v8a src/<文件>.cpp
#
# 保留的两道关都很快（秒级）：
#   1. clang-format  风格统一
#   2. 符号检查      未定义内部符号会让 dlopen 失败，必须拦
set -euo pipefail

PROJECT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "${PROJECT_DIR}"

CLANG_FORMAT="${CLANG_FORMAT:-clang-format-18}"

command -v "${CLANG_FORMAT}" >/dev/null || {
  echo "错误：找不到 ${CLANG_FORMAT}。安装：apt-get install -y clang-format-18" >&2
  exit 1
}

echo "==> 1/3 检查格式（不修改文件）"
if ! "${CLANG_FORMAT}" --dry-run --Werror src/*.cpp include/*.h 2>&1; then
  echo
  echo "格式不合规。运行以下命令自动修复：" >&2
  echo "  ${CLANG_FORMAT} -i src/*.cpp include/*.h" >&2
  exit 1
fi
echo "格式检查通过"

echo
echo "==> 2/3 纯逻辑自检"
# 这三个脚本跑的是去重、判定与兜底等待窗的纯函数，秒级完成，
# 不需要游戏或构建产物。放在这里是为了让「改判定规则」有执行保证——
# 否则规则会随实现腐化而无人发现。
"${PROJECT_DIR}/scripts/selftest-dedup.sh"
"${PROJECT_DIR}/scripts/selftest-verdict.sh"
"${PROJECT_DIR}/scripts/selftest-fallback.sh"

echo
echo "==> 3/3 符号检查"
BUILD_DIR="${PROJECT_DIR}/build/arm64-v8a"
if [[ -f "${BUILD_DIR}/libbedrock_devtool.so" ]]; then
  UNDEF=$(nm -D -u "${BUILD_DIR}/libbedrock_devtool.so" 2>/dev/null | grep -E "rcb" || true)
  if [[ -n "${UNDEF}" ]]; then
    echo "存在未定义的内部符号，游戏加载会失败：" >&2
    echo "${UNDEF}" >&2
    exit 1
  fi
  echo "符号检查通过"
else
  echo "跳过：还没有构建产物"
fi

echo
echo "全部检查通过"
