#include "MessageDedup.h"

#include <algorithm>
#include <set>

namespace rcb {

std::string normalizeMessageText(const std::string &text) {
    auto isSpace = [](unsigned char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r'; };
    std::size_t begin = 0;
    std::size_t end = text.size();
    while (begin < end && isSpace(static_cast<unsigned char>(text[begin])))
        ++begin;
    while (end > begin && isSpace(static_cast<unsigned char>(text[end - 1])))
        --end;
    return text.substr(begin, end - begin);
}

bool isDuplicateCapture(const std::string &lastText, std::int64_t lastTimestampMs,
                        MessageSource lastSource, const std::string &text, std::int64_t nowMs,
                        MessageSource source, int windowMs) {
    if (windowMs <= 0)
        return false;

    // 来源相同 → 这是同一捕获点的两次独立记录，不是重复。
    // 命令串行执行时连续两条相同命令的反馈间隔可能只有 40ms，落在去重窗内；
    // 仅按「同文本 + 时间窗」判重会把后一条合法反馈丢掉。
    if (source == lastSource)
        return false;

    const auto elapsed = nowMs - lastTimestampMs;
    // 负值说明时钟回拨，不是「刚发生的重复」，按不重复处理。
    if (elapsed < 0 || elapsed >= windowMs)
        return false;

    return normalizeMessageText(lastText) == normalizeMessageText(text);
}

std::vector<std::string> selectNewMessages(const std::vector<std::string> &current,
                                           const std::vector<std::string> &snapshot) {
    // 按「新增边界」求新增，而不是按文本多重集扣减。
    //
    // 原实现用 multiset 逐条「消耗」快照里的文本。它在**列表已满且文本大量
    // 重复**时会完全失效：快照是 8 条相同文本、当前也是 8 条相同文本
    // （新增 1 条 + 淘汰 1 条），多重集会把这 8 条全部扣掉，算出「没有新增」，
    // 于是本条命令的真实反馈被丢弃。实测同一令牌连跑三轮捕获数
    // 5/5 → 4/5 → 2/5、而 dedupeDropped 每轮稳定 +3，正说明问题在比对本身。
    //
    // 现在的做法：两个列表都是从新到旧排列，新增条目一定在**最前端**，
    // 旧条目的相对顺序不变。于是枚举「前端新增了几条」（k），用**全长重叠**
    // 校验 current[k..] 是否与 snapshot[0..] 逐条相等，取最小的 k。
    //
    // 为什么用全长重叠而不是只比尾部：尾部对齐在「新增 1 条 + 淘汰 1 条」
    // 时（长度不变）会因为尾部错位一位而算出 k=0，把整条列表都当成新增。
    // 全长重叠同时容忍「头部新增」与「尾部淘汰」。
    //
    // 取最小 k 是刻意的保守取向：k 越小，被认定为「本次新增」的条目越少，
    // 无关聊天被误当成本条反馈的机会也越少。
    //
    // 但 k 有一个**硬下界**：消息列表只在头部追加、在尾部淘汰，所以
    // current 的长度 = k + snapshot 长度 - 淘汰数，即
    //     k = current.size() - snapshot.size() + 淘汰数 >= current.size() - snapshot.size()
    // 列表变长时这个下界大于 0，能挡住「全是相同文本时 k=0 误判为无新增」——
    // 例如快照 1 条「§c错误」、当前 2 条「§c错误」，一定是新增了 1 条。
    // 长度相同时下界为 0，此时「新增 1 条 + 淘汰 1 条」在纯文本上确实不可分辨，
    // 保守返回空（见上文残余局限）。
    const std::size_t total = current.size();
    const std::size_t minFresh =
        total > snapshot.size() ? total - snapshot.size() : static_cast<std::size_t>(0);
    for (std::size_t k = minFresh; k <= total; ++k) {
        const std::size_t overlap = std::min(total - k, snapshot.size());
        bool matched = true;
        for (std::size_t i = 0; i < overlap; ++i) {
            // 比较前归一化：同一条消息经两个捕获点解码可能有前导空白差异，
            // 不做归一化会让一条旧消息被误判成「新增」。
            if (normalizeMessageText(current[k + i]) != normalizeMessageText(snapshot[i])) {
                matched = false;
                break;
            }
        }
        if (!matched)
            continue;

        // current 从新到旧；新增部分在头部 [0, k)。倒置成从旧到新，
        // 让调用方取 front() 拿到本次命令最早的一条反馈。
        std::vector<std::string> fresh(current.begin(), current.begin() + k);
        std::reverse(fresh.begin(), fresh.end());
        return fresh;
    }

    // 走到这里说明连「全部算新增」（k = total，overlap = 0）都没命中，
    // 只可能是 snapshot 比 current 长且完全对不上。保守返回空。
    return {};
}

namespace {

/** 去掉颜色码 `§x`（`§` + 一个字符），用于模式匹配。 */
std::string stripColorCodes(const std::string &text) {
    std::string out;
    out.reserve(text.size());
    for (std::size_t i = 0; i < text.size(); ++i) {
        // `§` 在 UTF-8 里是 0xC2 0xA7。用字节序列判断，避免依赖字符串长度语义。
        if (static_cast<unsigned char>(text[i]) == 0xC2 && i + 2 < text.size() &&
            static_cast<unsigned char>(text[i + 1]) == 0xA7) {
            i += 2; // 跳过 § 与其后的格式字符
            continue;
        }
        out.push_back(text[i]);
    }
    return out;
}

/** 判断 `haystack` 是否包含 `needle`。 */
bool contains(const std::string &haystack, const char *needle) {
    return haystack.find(needle) != std::string::npos;
}

} // namespace

bool isLikelyUnrelatedChatter(const std::string &text) {
    const auto plain = stripColorCodes(normalizeMessageText(text));
    if (plain.empty())
        return true; // 空文本不可能是有效反馈

    // ---- 实体/玩家生命周期公告 ----
    //
    // 这些是游戏自动产生的广播，与任何命令都无关，且实测会插入聊天栏
    // 抢占反馈位置（正是 D8 缺陷的触发源）。
    if (contains(plain, "加入了游戏") || contains(plain, "离开了游戏") ||
        contains(plain, "掉出了这个世界") || contains(plain, "加入了世界")) {
        return true;
    }

    // ---- 假人测试套件的输出 ----
    //
    // 实测会连续刷屏（「═══ 测试总览 ═══」「✔ 通过 1」「fakeplayer/xxx:yyy」），
    // 是本次实测里抢占反馈的主要来源。
    if (contains(plain, "═══") || contains(plain, "测试总览"))
        return true;
    if (plain.rfind("run=", 0) == 0)
        return true;
    // 「✔ 通过 N  ✘ 失败 N」这类统计行
    if (contains(plain, "通过") && contains(plain, "失败") && contains(plain, "跳过"))
        return true;
    // 测试用例标识：`fakeplayer/<分组>:<用例名>`
    if (contains(plain, "fakeplayer/"))
        return true;

    // 其余一律保留。这是刻意的宽松取向——「必须包含命令片段」会把
    // `give`/`time set`/`gamerule` 这类字面无关的合法反馈全判成无关，
    // 那会让所有命令都变成「未捕获」，比原缺陷更糟。
    return false;
}

std::string pickRelatedFeedback(const std::vector<std::string> &candidates) {
    for (const auto &item : candidates) {
        if (!isLikelyUnrelatedChatter(item))
            return item;
    }
    // 全部被判无关：返回空，调用方按「未捕获」处理。
    // MUST NOT 退回到「随便取一条」——那正是 D8 要修的缺陷。
    return {};
}

} // namespace rcb
