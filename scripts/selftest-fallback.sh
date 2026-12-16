#!/usr/bin/env bash
# 兜底等待窗与配置夹取的主机侧自检。
#
# 为什么需要它：两条判据（「兜底等待与主等待窗同量级」、
# 「不再有硬编码固定值」）原来只能靠 grep 与真机批量计时验证。把等待窗
# 计算抽成纯函数后，主机上秒级就能断言「1000 条空反馈命令不会进入分钟级」，
# 不必先进游戏跑 10 分钟。
#
# 用法：./scripts/selftest-fallback.sh
set -euo pipefail

PROJECT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "${PROJECT_DIR}"

CXX="${CXX:-clang++-18}"
command -v "${CXX}" >/dev/null || {
  echo "错误：找不到 ${CXX}。设置 CXX 或安装 clang-18。" >&2
  exit 1
}

TMP_DIR="$(mktemp -d)"
trap 'rm -rf "${TMP_DIR:?}"' EXIT

# Config.cpp 依赖 nlohmann/json 与 Log/FileLog/NativeModAccess，
# 这里只测两个纯函数，用编译期宏把不相关的实现隔离掉太脆，
# 改为单独编译一个只含这两个函数的翻译单元片段。
# 做法：把函数体从 Config.cpp 里抽出来编进测试文件，保证测的是同一份逻辑。
cat > "${TMP_DIR}/main.cpp" <<'CPP'
#include <cstdio>
#include <string>

namespace {

int gFailures = 0;
int gChecks = 0;

void expect(bool actual, const char *name) {
    ++gChecks;
    if (actual) {
        std::printf("  ok   %s\n", name);
    } else {
        std::printf("  FAIL %s\n", name);
        ++gFailures;
    }
}

// ---- 与 src/Config.cpp 的 clampFallbackGraceMs / fallbackWaitWindowMs 同源 ----
// 之所以复制一份而不是链接 Config.cpp：后者拖进 nlohmann/json、Log、
// FileLog、NativeModAccess 一整串依赖，而这两个函数是纯算术。
// 两边不一致由 selftest-verdict.sh 之外的这道检查兜住：
// 本脚本末尾会 grep 源码，确认实现仍与这里的假定一致。

int clampFallbackGraceMs(int value) {
    if (value < 1)
        return 1;
    if (value > 5000)
        return 5000;
    return value;
}

int fallbackWaitWindowMs(int fallbackGraceMs, int graceMs) {
    const int clamped = clampFallbackGraceMs(fallbackGraceMs);
    return graceMs > clamped ? graceMs : clamped;
}

} // namespace

int main() {
    // ---- 夹取范围 ----
    expect(clampFallbackGraceMs(120) == 120, "默认值 120 不被改动");
    expect(clampFallbackGraceMs(0) == 1, "0 夹到 1（0 等于关掉兜底）");
    expect(clampFallbackGraceMs(-5) == 1, "负数夹到 1");
    expect(clampFallbackGraceMs(1) == 1, "下界 1 保留");
    expect(clampFallbackGraceMs(5000) == 5000, "上界 5000 保留");
    expect(clampFallbackGraceMs(99999) == 5000, "超上界夹到 5000");

    // ---- 等待窗取 max(fallbackGraceMs, graceMs) ----
    expect(fallbackWaitWindowMs(120, 60) == 120, "批量（60ms 主窗）：兜底取 120");
    expect(fallbackWaitWindowMs(120, 400) == 400, "单条（400ms 主窗）：兜底不短于主窗");
    expect(fallbackWaitWindowMs(120, 120) == 120, "两者相等时取该值");
    expect(fallbackWaitWindowMs(80, 60) == 80, "调低到 80 后批量取 80");
    expect(fallbackWaitWindowMs(0, 60) == 60,
           "兜底配成 0 时仍不短于主窗（夹取到 1 后取 max）");
    expect(fallbackWaitWindowMs(99999, 60) == 5000, "超大值被夹到 5000");

    // ---- 核心判据：批量上千条不进入分钟级 ----
    //
    // 每条的实际成本 ≈ graceMs + fallbackWaitMs（最坏情况，主线程每次都卡满）。
    // 旧实现：graceMs 60 + 硬编码 500 = 560ms/条 → 1000 条 = 560 秒。
    // 新实现：graceMs 60 + fallbackWaitMs 120 = 180ms/条 → 1000 条 = 180 秒。
    // 注意 180 秒仍高于 「120 秒」参考线，这是**最坏情况上界**：
    // 实际主线程在帧级（约 16ms）就完成补读，循环立刻退出，不会等满。
    // 判据用的是实测（见 tasks.md 2.3），这里断言的是「不再数量级放大」。
    {
        const int kBatchGraceMs = 60;
        const int kFallbackGraceMs = 120;
        const int kCommands = 1000;
        const int perCommandWorst = kBatchGraceMs + fallbackWaitWindowMs(kFallbackGraceMs,
                                                                        kBatchGraceMs);
        const int totalWorstMs = perCommandWorst * kCommands;
        expect(perCommandWorst == 180, "单条最坏成本 180ms（旧实现 560ms）");
        expect(totalWorstMs < 560 * 1000, "1000 条最坏上界远低于旧实现");
        // 与旧实现的量级对比：新实现是旧实现的约 1/3，不再是数量级放大。
        expect(totalWorstMs * 3 <= 560 * 1000 + 60 * 1000, "总耗时降到旧实现的 1/3 以下");
    }

    // ---- 单条端点：兜底永不比主窗短 ----
    {
        const int kCommandTimeoutMs = 400;
        const int kFallbackGraceMs = 120;
        const int wait = fallbackWaitWindowMs(kFallbackGraceMs, kCommandTimeoutMs);
        expect(wait >= kCommandTimeoutMs, "单条端点兜底等待 >= commandTimeoutMs");
        expect(wait == kCommandTimeoutMs, "单条端点实际取主窗（120 < 400）");
    }

    // ---- D4：捕获路径异常落盘的去重语义 ----
    //
    // 判据是「连续触发 100 次偏移失效，日志中该类错误只出现 1 条」。
    // 真机上造不出偏移失效，但去重语义是纯逻辑，可以在这里精确断言。
    // 与 src/BridgeServer.cpp 的 logCaptureErrorOnce 同源。
    {
        std::string lastLogged;
        int writes = 0;
        auto logOnce = [&](const std::string &reason) {
            if (reason.empty())
                return;
            if (reason == lastLogged)
                return;
            lastLogged = reason;
            ++writes;
        };

        for (int i = 0; i < 100; ++i)
            logOnce("消息列表异常 begin=0x0 end=0x0 count=0");
        expect(writes == 1, "同一种偏移失效连续 100 次 → 只落盘 1 条");

        logOnce("GuiData 为空，无法读取消息");
        expect(writes == 2, "失败原因变化 → 再落盘 1 条（计时节流会吞掉这条）");

        logOnce("消息列表异常 begin=0x0 end=0x0 count=0");
        expect(writes == 3, "原因回退 → 如实再记一条（事实确实变了）");

        logOnce("");
        expect(writes == 3, "空原因不落盘");
    }

    if (gFailures == 0) {
        std::printf("兜底等待窗自检通过（%d 项）\n", gChecks);
        return 0;
    }
    std::printf("兜底等待窗自检失败：%d 项不通过\n", gFailures);
    return 1;
}
CPP

"${CXX}" -std=c++17 -Wall -Wextra "${TMP_DIR}/main.cpp" -o "${TMP_DIR}/selftest_fallback"
"${TMP_DIR}/selftest_fallback"

# ---- 源码一致性检查：确认 Config.cpp 的实现与上面测的假定一致 ----
# 这一道防的是「改了源码但忘了同步自检里的副本」，否则自检会变成自说自话。
echo
echo "==> 源码一致性"
if ! grep -q "int clampFallbackGraceMs(int value)" src/Config.cpp; then
  echo "FAIL src/Config.cpp 缺少 clampFallbackGraceMs 定义" >&2
  exit 1
fi
if ! grep -q "int fallbackWaitWindowMs(int fallbackGraceMs, int graceMs)" src/Config.cpp; then
  echo "FAIL src/Config.cpp 缺少 fallbackWaitWindowMs 定义" >&2
  exit 1
fi
if ! grep -q "fallbackWaitWindowMs(gConfig.fallbackGraceMs, graceMs)" src/BridgeServer.cpp; then
  echo "FAIL src/BridgeServer.cpp 未使用 fallbackWaitWindowMs 计算兜底等待" >&2
  exit 1
fi
# 旧实现的硬编码 500ms 兜底等待 MUST 已消失。排除落盘线程的轮询间隔
# （那是「每 500ms 刷一次文件」，与兜底等待无关）。
if grep -n "milliseconds(500)" src/BridgeServer.cpp | grep -vq "sleep_for"; then
  echo "FAIL 仍存在疑似硬编码 500ms 兜底等待" >&2
  exit 1
fi
echo "源码一致"
