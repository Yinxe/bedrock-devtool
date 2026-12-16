#!/usr/bin/env bash
# 去重判据的主机侧自检。
#
# 为什么需要它：捕获链路（hook、GuiData 读取）只能真机验证，
# 但「什么算重复消息」是纯逻辑，可以在这里秒级跑完。
# 改去重规则后先跑这个，再进游戏，能省掉一轮真机往返。
#
# 用法：./scripts/selftest-dedup.sh
set -euo pipefail

PROJECT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "${PROJECT_DIR}"

CXX="${CXX:-clang++-18}"
command -v "${CXX}" >/dev/null || {
  echo "错误：找不到 ${CXX}。设置 CXX 或安装 clang-18。" >&2
  exit 1
}

# 用独立目录变量 + ${VAR:?} 保护：mktemp 失败时 TMP_DIR 为空，
# 未保护的 `rm -rf "$(dirname ...)"` 会退化成删当前目录或根目录。
TMP_DIR="$(mktemp -d)"
TMP_BIN="${TMP_DIR}/selftest_dedup"
trap 'rm -rf "${TMP_DIR:?}"' EXIT

cat > "$(dirname "${TMP_BIN}")/main.cpp" <<'CPP'
#include "MessageDedup.h"

#include <cstdio>
#include <string>
#include <vector>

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

} // namespace

int main() {
    using rcb::isDuplicateCapture;
    using rcb::MessageSource;
    using rcb::normalizeMessageText;

    constexpr auto kHandleText = MessageSource::HandleText;
    constexpr auto kGuiData = MessageSource::GuiDataAddMessage;

    // ---- 归一化 ----
    expect(normalizeMessageText("  abc  ") == "abc", "去除首尾空白");
    expect(normalizeMessageText("§c错误") == "§c错误", "保留颜色码");
    expect(normalizeMessageText("") == "", "空串保持空");
    expect(normalizeMessageText("   ") == "", "纯空白归一为空");

    // ---- 不同来源 + 窗口内相同文本：合并（同一条消息被两个 hook 各抓一次）----
    expect(isDuplicateCapture("§c语法错误", 1000, kHandleText, " §c语法错误", 1005, kGuiData, 200),
           "不同来源 + 窗口内相同文本（仅前导空格不同）判为重复");
    expect(isDuplicateCapture("同一句", 1000, kHandleText, "同一句", 1004, kGuiData, 200),
           "不同来源 + 窗口内相同文本判为重复");
    expect(isDuplicateCapture("x", 1000, kHandleText, "x", 1199, kGuiData, 200),
           "不同来源 + 窗口边界内判为重复");
    // 来源顺序无关：反方向也必须判重复
    expect(isDuplicateCapture("同一句", 1000, kGuiData, "同一句", 1004, kHandleText, 200),
           "来源顺序反过来同样判为重复");

    // ---- 核心回归：同来源连续相同文本 MUST NOT 合并 ----
    //
    // 这是核心判据。命令串行执行、批量等待窗 60ms 时，
    // 连续两条相同命令的反馈间隔可能只有 40ms，落在 200ms 去重窗内。
    // 只按文本判重会把后一条合法反馈丢弃。
    expect(!isDuplicateCapture("同一句", 1000, kHandleText, "同一句", 1004, kHandleText, 200),
           "同来源连续相同文本 MUST NOT 合并（间隔 4ms）");
    expect(!isDuplicateCapture("同一句", 1000, kGuiData, "同一句", 1040, kGuiData, 200),
           "同来源连续相同文本 MUST NOT 合并（间隔 40ms，批量场景）");
    expect(!isDuplicateCapture("§c语法错误", 1000, kGuiData, "§c语法错误", 1000, kGuiData, 200),
           "同来源同一毫秒也不合并（两个独立事件）");

    // ---- 窗口外：保留 ----
    expect(!isDuplicateCapture("同一句", 1000, kHandleText, "同一句", 1200, kGuiData, 200),
           "不同来源但窗口边界上不算重复");
    expect(!isDuplicateCapture("同一句", 1000, kHandleText, "同一句", 1300, kGuiData, 200),
           "不同来源但窗口外相同文本保留两条");

    // ---- 其他不合并情形 ----
    expect(!isDuplicateCapture("a", 1000, kHandleText, "b", 1001, kGuiData, 200), "不同文本不合并");
    expect(!isDuplicateCapture("a", 1000, kHandleText, "a", 1001, kGuiData, 0),
           "窗口为 0 表示关闭去重");
    expect(!isDuplicateCapture("a", 1000, kHandleText, "a", 900, kGuiData, 200), "时钟回拨不判重复");

    // ---- 批量相同命令的实际序列 ----
    //
    // 模拟「连续 5 条相同错误命令」的真实到达顺序：每条命令的反馈会先经
    // handleText、再经 GuiData 各来一次（同一条消息的两个来源），然后下一条
    // 命令的反馈才到。断言：5 条命令的反馈全部保留（不被合并掉）。
    {
        struct Arrival {
            std::int64_t ts;
            MessageSource source;
        };
        // 每 40ms 一条命令；每条命令内部两个来源间隔 5ms
        const Arrival arrivals[] = {
            {1000, kHandleText}, {1005, kGuiData}, // 命令 1
            {1040, kHandleText}, {1045, kGuiData}, // 命令 2
            {1080, kHandleText}, {1085, kGuiData}, // 命令 3
            {1120, kHandleText}, {1125, kGuiData}, // 命令 4
            {1160, kHandleText}, {1165, kGuiData}, // 命令 5
        };

        std::string lastText;
        std::int64_t lastTs = 0;
        MessageSource lastSource = kHandleText;
        bool hasLast = false;
        int kept = 0;
        for (const auto &arrival : arrivals) {
            const std::string text = "§c未知的命令";
            if (hasLast &&
                isDuplicateCapture(lastText, lastTs, lastSource, text, arrival.ts, arrival.source,
                                   200)) {
                continue; // 被判重复，丢弃
            }
            lastText = text;
            lastTs = arrival.ts;
            lastSource = arrival.source;
            hasLast = true;
            ++kept;
        }
        // 5 条命令 × 2 来源，其中每条命令的第 2 个来源被合并 → 应保留 5 条
        expect(kept == 5, "连续 5 条相同命令：每条反馈各保留 1 条（共 5 条）");
    }

    // ---- 旧行为反证：只按文本判重会丢掉后一条 ----
    //
    // 显式构造「只看文本 + 时间窗」的旧判据，证明它确实会吞掉合法反馈。
    // 这保证「按来源去重」不是形式主义。
    {
        auto legacyIsDuplicate = [](const std::string &lastText, std::int64_t lastTs,
                                    const std::string &text, std::int64_t nowMs, int windowMs) {
            if (windowMs <= 0)
                return false;
            const auto elapsed = nowMs - lastTs;
            if (elapsed < 0 || elapsed >= windowMs)
                return false;
            return normalizeMessageText(lastText) == normalizeMessageText(text);
        };
        // 同来源、间隔 40ms、同文本：旧判据判重复（错），新判据不判重复（对）
        expect(legacyIsDuplicate("同一句", 1000, "同一句", 1040, 200),
               "旧判据（只按文本）会把 40ms 后的同文本判为重复——这正是要修的缺陷");
        expect(!isDuplicateCapture("同一句", 1000, kHandleText, "同一句", 1040, kHandleText, 200),
               "新判据（按来源）正确保留它");
    }


    // ---- D8：相关性复核（排除明显无关的聊天）----
    //
    // 判据原则：只排除**可枚举的系统事件公告**，不要求包含命令文本。
    // 这些样本全部取自实测日志（bedrock-devtool-messages.log）。

    // 1) 必须被排除的无关文本（实测会抢占反馈位置的来源）
    expect(rcb::isLikelyUnrelatedChatter("§e测试_跨维度销毁 掉出了这个世界"),
           "排除：假人掉出世界公告");
    expect(rcb::isLikelyUnrelatedChatter("§e测试_背包往返 加入了游戏"), "排除：假人加入公告");
    expect(rcb::isLikelyUnrelatedChatter("§e测试_未位移 离开了游戏"), "排除：假人离开公告");
    expect(rcb::isLikelyUnrelatedChatter("§l§6═══ 测试总览 ═══§r"), "排除：测试套件标题");
    expect(rcb::isLikelyUnrelatedChatter("§8run=20261209-202603§r"), "排除：测试运行标识");
    expect(rcb::isLikelyUnrelatedChatter(
               "§a✔ 通过 1§r  §c✘ 失败 0§r  §7○ 跳过 0§r  §f共 1§r  §8(5176ms)§r"),
           "排除：测试统计行");
    expect(rcb::isLikelyUnrelatedChatter(
               "§4!§r §ffakeplayer/inventory:offline-online-roundtrip§r  §8..."),
           "排除：测试用例标识行");
    expect(rcb::isLikelyUnrelatedChatter(""), "排除：空文本");

    // 2) 必须保留的合法反馈（实测原文）
    //
    // 这几条与命令字面毫无关系，正是「不能要求包含命令片段」的理由。
    expect(!rcb::isLikelyUnrelatedChatter("你已被给予 钻石 * 1"),
           "保留：give 的反馈（与命令字面无关）");
    expect(!rcb::isLikelyUnrelatedChatter("将时间设为 52177000"), "保留：time set 的反馈");
    expect(!rcb::isLikelyUnrelatedChatter("白天为 13080"), "保留：time query 的反馈");
    expect(!rcb::isLikelyUnrelatedChatter("游戏规则 sendCommandFeedback 已更新为 true"),
           "保留：gamerule 的反馈");
    expect(!rcb::isLikelyUnrelatedChatter("sendCommandFeedback = true"),
           "保留：gamerule 查询的反馈");
    expect(!rcb::isLikelyUnrelatedChatter(
               "§c语法错误：意外的“vbadcmd_zzz”：出现在“>>vbadcmd_zzz<<”"),
           "保留：语法错误反馈（必须能判出失败）");
    expect(!rcb::isLikelyUnrelatedChatter("[persona.kai_name] hello-world-abc"),
           "保留：say 的反馈");
    expect(!rcb::isLikelyUnrelatedChatter("§7§opersona.kai_name 悄悄地对你说：hi-there"),
           "保留：tell 的反馈");
    expect(!rcb::isLikelyUnrelatedChatter("tr-marker-xyz"), "保留：tellraw 的反馈");
    expect(!rcb::isLikelyUnrelatedChatter("* persona.kai_name waves-here"), "保留：me 的反馈");
    expect(!rcb::isLikelyUnrelatedChatter("Script event fp:test has been sent"),
           "保留：未枚举的系统消息（判据保守，宁可漏排除）");

    // 3) 候选序列里挑出真正属于本条命令的那一条
    //
    // 这正是 D8 缺陷场景：无关聊天排在前面，真实反馈排在后面。
    {
        const std::vector<std::string> candidates{
            "§e测试_跨维度销毁 掉出了这个世界", // 无关，抢占位置
            "§c语法错误：意外的“vbadcmd_zzz”：出现在“>>vbadcmd_zzz<<”", // 真实反馈
        };
        expect(rcb::pickRelatedFeedback(candidates) ==
                   "§c语法错误：意外的“vbadcmd_zzz”：出现在“>>vbadcmd_zzz<<”",
               "D8：跳过无关聊天，取到真实的语法错误反馈");
    }

    // 4) 只有无关聊天时必须返回空（按未捕获处理），MUST NOT 退回随便取一条
    {
        const std::vector<std::string> candidates{
            "§e测试_A 加入了游戏",
            "§l§6═══ 测试总览 ═══§r",
            "§e测试_A 掉出了这个世界",
        };
        expect(rcb::pickRelatedFeedback(candidates).empty(),
               "D8：只给无关聊天 → 返回空（不把无关文本当反馈）");
    }

    // 5) 空候选列表
    {
        const std::vector<std::string> empty;
        expect(rcb::pickRelatedFeedback(empty).empty(), "D8：空候选 → 返回空");
    }

    // ---- 差集退化回归（D8 附带修复）----
    //
    // 原实现用文本多重集扣减，在重复文本下会把真实新增也扣掉。
    // 实测同一令牌连跑三轮捕获数 5/5 → 4/5 → 2/5。
    {
        // 列表变长：快照 1 条重复文本，当前 2 条相同文本 → 新增 1 条
        const std::vector<std::string> snapshot{"§c错误"};
        const std::vector<std::string> current{"§c错误", "§c错误"};
        expect(rcb::selectNewMessages(current, snapshot).size() == 1,
               "重复文本 + 列表变长 → 正确识别 1 条新增（多重集会算出 0 条）");
    }
    {
        // 列表变长 2 条，全部同文本
        const std::vector<std::string> snapshot{"§c错误"};
        const std::vector<std::string> current{"§c错误", "§c错误", "§c错误"};
        expect(rcb::selectNewMessages(current, snapshot).size() == 2,
               "重复文本 + 列表变长 2 → 正确识别 2 条新增");
    }
    {
        // 多轮连续同令牌：每轮都能拿到 1 条新增（原实现会逐轮退化）
        std::vector<std::string> snapshot{"§c错误"};
        int captured = 0;
        for (int round = 0; round < 5; ++round) {
            auto current = snapshot;
            current.insert(current.begin(), "§c错误"); // 头部追加一条
            if (current.size() > 8)
                current.pop_back(); // 满了就淘汰最旧
            const auto added = rcb::selectNewMessages(current, snapshot);
            if (added.size() == 1 && added.front() == "§c错误")
                ++captured;
            snapshot = current;
        }
        expect(captured == 5, "连续 5 轮同令牌：每轮都拿到 1 条新增（不退化）");
    }

    if (gFailures == 0) {
        std::printf("去重自检通过（%d 项）\n", gChecks);
        return 0;
    }
    std::printf("去重自检失败：%d 项不通过\n", gFailures);
    return 1;
}
CPP

"${CXX}" -std=c++17 -Wall -Wextra -I include \
  "$(dirname "${TMP_BIN}")/main.cpp" src/MessageDedup.cpp -o "${TMP_BIN}"
"${TMP_BIN}"
