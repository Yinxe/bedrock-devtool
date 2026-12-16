#!/usr/bin/env bash
# 结果判定与兜底比对的纯逻辑自检。
#
# 为什么需要它：这两段承载的是最容易出错的规则——
#   - 空反馈不等于成功（旧实现把它当成功，30 条错误命令误报 17 条）
#   - 静默成功必须有独立旁证（「连续 N 条空」自证是同义反复，捕获链路整体
#     失效时同样成立，于是失败命令又被误报成功）
#   - 兜底补读按文本多重集求新增（GuiData 数组会滚动位移）
# 都是纯函数，主机上秒级可验证，不必进游戏。
#
# 用法：./scripts/selftest-verdict.sh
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

cat > "${TMP_DIR}/main.cpp" <<'CPP'
#include "FeedbackVerdict.h"
#include "MessageDedup.h"

#include <cstddef>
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

using namespace rcb;

/**
 * 一条命令执行完时带出的判定依据快照。
 *
 * 对应 BridgeServer.cpp 里 executeCommandWithGrace 在**持有串行锁时**
 * 算出的四元组。判定只吃这份快照，不再回读任何全局量。
 */
struct VerdictInputs {
    bool dispatched = true;
    bool feedbackCaptured = false;
    bool looksLikeError = false;
    bool feedbackSuppressed = false;
};

CommandVerdict verdictOf(const VerdictInputs &in) {
    return judgeCommand(in.dispatched, in.feedbackCaptured, in.looksLikeError,
                        in.feedbackSuppressed);
}

/**
 * 模拟命令执行处（executeCommandWithGrace）的收口行为。
 *
 * 与真实实现的顺序一致：先更新统计，再在同一个临界区内算出 suppressed。
 * 这里保留全局计数，正是为了能构造出「锁外读全局」会读到的值，
 * 从而说明判定为什么必须只吃快照。
 */
struct SimulatedExecutor {
    bool everCaptured = false;
    std::size_t consecutiveUncaptured = 0;

    /** 执行一条命令，返回该条自己的判定依据快照。 */
    VerdictInputs run(const std::string &command, bool captured, bool silenceConfirmed) {
        if (captured) {
            everCaptured = true;
            consecutiveUncaptured = 0;
        } else {
            ++consecutiveUncaptured;
        }
        VerdictInputs in;
        in.dispatched = true;
        in.feedbackCaptured = captured;
        in.looksLikeError = false;
        in.feedbackSuppressed = isFeedbackSuppressed(
            everCaptured, commandAlwaysProducesFeedback(command), silenceConfirmed);
        return in;
    }
};

} // namespace

int main() {
    // ---- 判定：抓到了文本 ----
    expect(judgeCommand(true, true, false, false) == CommandVerdict::Success,
           "抓到正常文本 → 成功");
    expect(judgeCommand(true, true, true, false) == CommandVerdict::Failure,
           "抓到错误文本 → 失败");
    expect(judgeCommand(true, true, true, true) == CommandVerdict::Failure,
           "环境抑制反馈时，抓到错误文本仍判失败");

    // ---- 判定：没抓到文本 ----
    expect(judgeCommand(true, false, false, false) == CommandVerdict::Unconfirmed,
           "没抓到反馈且没有独立旁证 → 无法确认");
    expect(judgeCommand(true, false, false, true) == CommandVerdict::Success,
           "没抓到反馈但有独立旁证证明游戏侧无新消息 → 静默成功");

    // ---- 判定：包没发出去 ----
    expect(judgeCommand(false, false, false, false) == CommandVerdict::Failure,
           "发包失败 → 失败");
    expect(judgeCommand(false, false, false, true) == CommandVerdict::Failure,
           "发包失败不受环境抑制影响 → 失败");

    // ---- ok 只认 Success ----
    expect(verdictIsOk(CommandVerdict::Success), "Success 算 ok");
    expect(!verdictIsOk(CommandVerdict::Failure), "Failure 不算 ok");
    expect(!verdictIsOk(CommandVerdict::Unconfirmed),
           "Unconfirmed 不算 ok（本次修复的核心）");

    // ---- 判定名稳定 ----
    expect(std::string(verdictName(CommandVerdict::Success)) == "success", "verdict 名 success");
    expect(std::string(verdictName(CommandVerdict::Failure)) == "failure", "verdict 名 failure");
    expect(std::string(verdictName(CommandVerdict::Unconfirmed)) == "unconfirmed",
           "verdict 名 unconfirmed");

    // ---- 命令类别旁证 ----
    expect(commandAlwaysProducesFeedback("say hi"), "say 属必定产生反馈的类别");
    expect(commandAlwaysProducesFeedback("/say hi"), "带前导斜杠同样识别");
    expect(commandAlwaysProducesFeedback("  SAY hi"), "大小写与多余空白不影响识别");
    expect(commandAlwaysProducesFeedback("tell @a hi"), "tell 属该类别");
    expect(commandAlwaysProducesFeedback("tellraw @a {\"rawtext\":[]}"), "tellraw 属该类别");
    expect(commandAlwaysProducesFeedback("execute as @a run say hi"),
           "execute ... run 剥到真正的子命令");
    expect(!commandAlwaysProducesFeedback("time set day"), "time set 不属于该类别");
    expect(!commandAlwaysProducesFeedback("give @s apple"), "give 不属于该类别");
    expect(!commandAlwaysProducesFeedback("title @a title hi"),
           "title 是屏幕标题不进消息列表，不算旁证");
    expect(!commandAlwaysProducesFeedback(""), "空命令不算");

    // ---- 静默判据：必须有独立旁证 ----
    expect(isFeedbackSuppressed(false, false, true), "从未捕获 + 非必有反馈命令 + 补读可用 → 静默");
    expect(!isFeedbackSuppressed(false, false, false),
           "补读不可用（无独立旁证）→ MUST NOT 判静默");
    expect(!isFeedbackSuppressed(false, true, true),
           "命令必有反馈却拿不到 → 捕获失效，MUST NOT 判静默");
    expect(!isFeedbackSuppressed(true, false, true), "曾经抓到过 → 永不判静默");
    expect(!isFeedbackSuppressed(true, true, true), "曾经抓到过且命令必有反馈 → 不判静默");

    // ---- 核心回归：捕获链路整体失效 ----
    //
    // 场景：两个 hook 全部失效，兜底补读也读不到游戏消息列表（偏移失效），
    // 连续提交 10 条命令。旧实现从第 3 条起把空反馈当「环境静默」判成功；
    // 现在每条都 MUST 是 unconfirmed。
    {
        SimulatedExecutor executor;
        int successCount = 0;
        int unconfirmedCount = 0;
        for (int i = 0; i < 10; ++i) {
            // silenceConfirmed=false：补读读不到游戏消息列表，没有任何独立旁证
            const auto inputs = executor.run("time set day", false, false);
            const auto verdict = verdictOf(inputs);
            if (verdict == CommandVerdict::Success)
                ++successCount;
            if (verdict == CommandVerdict::Unconfirmed)
                ++unconfirmedCount;
        }
        expect(unconfirmedCount == 10, "捕获链路整体失效：连续 10 条全部 unconfirmed");
        expect(successCount == 0, "捕获链路整体失效：MUST NOT 有任何一条判 success");
    }

    // ---- 同一场景下命令类别旁证也能挡住误报 ----
    //
    // 即使补读意外返回了「读到且无新增」（silenceConfirmed=true），
    // say 这类必定产生文本的命令拿不到反馈仍 MUST NOT 判成功。
    {
        SimulatedExecutor executor;
        const auto inputs = executor.run("say hello", false, true);
        expect(verdictOf(inputs) == CommandVerdict::Unconfirmed,
               "say 拿不到反馈且无捕获记录 → 无法确认（不是静默成功）");
    }

    // ---- 并发判定稳定性 ----
    //
    // 请求 A 执行完、拿到自己的快照；随后 B 执行并把全局计数推高。
    // A 的判定 MUST 只取决于 A 自己的快照，与 B 无关。
    {
        SimulatedExecutor executor;
        // A：空反馈，补读不可用（无旁证）→ 自己的快照是「无法确认」
        const auto inputsA = executor.run("time set day", false, false);
        const auto verdictABeforeB = verdictOf(inputsA);
        expect(verdictABeforeB == CommandVerdict::Unconfirmed, "并发：A 执行完判为 unconfirmed");

        // B、C 接着执行，把连续未捕获条数推到 3——正是旧实现会读到的值
        executor.run("time set day", false, false);
        executor.run("time set day", false, false);
        expect(executor.consecutiveUncaptured >= 3, "并发：B/C 已把全局计数推到 3 以上");

        // A 的判定用同一份快照重算，结果必须不变
        const auto verdictAAfterB = verdictOf(inputsA);
        expect(verdictAAfterB == verdictABeforeB,
               "并发：A 的 verdict 不因 B/C 执行而改变（判定只吃快照）");

        // 反证：若像旧实现那样在锁外回读全局状态，A 会被 B/C 推高的计数改判。
        // 这里显式构造那条路径，证明「判定收口」不是形式主义。
        const bool legacySuppressed = isFeedbackSuppressed(
            executor.everCaptured, commandAlwaysProducesFeedback("time set day"),
            /*silenceConfirmed=*/true); // 旧实现没有这一项，只能假定成立
        const auto legacyVerdict =
            judgeCommand(inputsA.dispatched, inputsA.feedbackCaptured, inputsA.looksLikeError,
                         legacySuppressed);
        expect(legacyVerdict != verdictABeforeB,
               "并发：锁外读全局状态会改掉 A 的判定（说明收口的必要性）");
    }

    // ---- 兜底比对：按文本多重集求新增 ----
    // 从新到旧排列，与 readRecentMessages() 的返回顺序一致
    {
        const std::vector<std::string> snapshot{"旧消息C", "旧消息B", "旧消息A"};
        const std::vector<std::string> current{"新反馈", "旧消息C", "旧消息B", "旧消息A"};
        const auto added = selectNewMessages(current, snapshot);
        expect(added.size() == 1 && added.front() == "新反馈", "新增一条被正确识别");
    }
    {
        // 数组滚动：长度不变（淘汰一条旧消息 + 新增一条）
        const std::vector<std::string> snapshot{"旧消息C", "旧消息B", "旧消息A"};
        const std::vector<std::string> current{"新反馈", "旧消息C", "旧消息B"};
        const auto added = selectNewMessages(current, snapshot);
        expect(added.size() == 1 && added.front() == "新反馈", "数组滚动时长度不变仍能识别");
    }
    {
        // 无新增：这正是「游戏侧确实没有产生文本」的独立旁证形态
        const std::vector<std::string> snapshot{"A", "B"};
        const std::vector<std::string> current{"A", "B"};
        expect(selectNewMessages(current, snapshot).empty(), "无新增时返回空");
    }
    {
        // 同一命令产生多条输出：按从旧到新返回，front() 是最早的
        const std::vector<std::string> snapshot{"旧"};
        const std::vector<std::string> current{"第三条", "第二条", "第一条", "旧"};
        const auto added = selectNewMessages(current, snapshot);
        expect(added.size() == 3, "多条新增全部识别");
        expect(added.front() == "第一条", "多条新增按从旧到新排列");
    }
    {
        // 重复文本：快照里有一条，当前有两条 → 只算新增一条
        const std::vector<std::string> snapshot{"§c错误"};
        const std::vector<std::string> current{"§c错误", "§c错误"};
        const auto added = selectNewMessages(current, snapshot);
        expect(added.size() == 1 && added.front() == "§c错误", "重复文本只算一条新增");
    }
    {
        // 归一化：仅前导空格不同视为同一条，不算新增
        const std::vector<std::string> snapshot{"§c错误"};
        const std::vector<std::string> current{" §c错误"};
        expect(selectNewMessages(current, snapshot).empty(), "仅空白差异不算新增");
    }

    if (gFailures == 0) {
        std::printf("判定与兜底比对自检通过（%d 项）\n", gChecks);
        return 0;
    }
    std::printf("自检失败：%d 项不通过\n", gFailures);
    return 1;
}
CPP

"${CXX}" -std=c++17 -Wall -Wextra -I include \
  "${TMP_DIR}/main.cpp" src/FeedbackVerdict.cpp src/MessageDedup.cpp -o "${TMP_DIR}/selftest"
"${TMP_DIR}/selftest"
