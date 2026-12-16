#pragma once

/**
 * @file FeedbackVerdict.h
 * @brief 由「反馈捕获情况」判定一条命令是否成功。
 *
 * 为什么单独抽出来：这段是纯逻辑，不碰游戏内存与锁，可以在主机上跑单元测试。
 * 它承载的是最容易出错的一条规则——**空反馈不等于成功**。
 *
 * 背景：旧实现用 `looksLikeGameError("") == false` 把所有空反馈判成成功，
 * 于是「语法错误但反馈没抓到」被报成 `ok: true`。实测 30 条错误命令里有
 * 17 条属于这种情况，调用方完全无从察觉。
 *
 * 第二轮修正：
 * 上一版把「连续 N 条空反馈」当作「环境不产生提示」的证据，那是**同义反复**——
 * 捕获链路整体失效时它同样成立，于是失败命令又被判成功。现在静默成功必须
 * 拿到不经过反馈链路的独立旁证，拿不到就判「无法确认」。
 */

#include <string>

namespace rcb {

/** 一条命令的判定结果。 */
enum class CommandVerdict {
    /** 可确认成功。 */
    Success,
    /** 可确认失败（抓到了错误文本，或发包失败）。 */
    Failure,
    /** 无法确认：命令发出去了，但反馈没抓到，也不知道该不该有反馈。 */
    Unconfirmed,
};

/**
 * 判定一条命令的结果。
 *
 * 纯函数：四个入参就是全部依据，不读任何全局状态。这样并发请求之间不可能
 * 互相污染判定——上一版在锁外读全局计数，A 的判定会被 B 推高的计数改掉。
 *
 * @param dispatched 命令包是否成功发出
 * @param feedbackCaptured 是否抓到了反馈文本
 * @param looksLikeError 抓到的文本是否像错误（无反馈时忽略）
 * @param feedbackSuppressed 是否已由独立旁证确认「当前环境整体不产生命令提示」
 *        （见 isFeedbackSuppressed）。为 true 时空反馈按静默成功处理；
 *        为 false 时空反馈一律「无法确认」。
 */
CommandVerdict judgeCommand(bool dispatched, bool feedbackCaptured, bool looksLikeError,
                            bool feedbackSuppressed);

/**
 * 判定结果是否应报为 `ok: true`。
 *
 * 只有 Success 算成功；Unconfirmed MUST NOT 算成功——这正是本次修复的核心。
 */
bool verdictIsOk(CommandVerdict verdict);

/**
 * 把判定结果转成稳定的字符串标识，供响应字段使用。
 *
 * 取值：`success` / `failure` / `unconfirmed`。
 */
const char *verdictName(CommandVerdict verdict);

/**
 * 判断一条命令是否属于「必定产生可见文本」的类别（命令类别旁证）。
 *
 * 只收聊天类命令（`say` / `tell` / `msg` / `w` / `me` / `tellraw`）：它们直接把
 * 文本推进聊天栏，不经过 `sendCommandFeedback` 这条 gamerule，因此**任何环境下**
 * 都该在游戏的消息列表里留下一条。这类命令拿不到反馈，只能解释为捕获链路坏了，
 * 此时 MUST NOT 把空反馈当静默成功。
 *
 * 为什么不做反向的「哪些命令不产生反馈」白名单：那正是本变更否决的方案——
 * 版本升级即腐化，且覆盖不到自定义命令。这里只列「一定会有输出」的极少数，
 * 漏列一个的代价只是少一条旁证（方向保守），不会反过来误报成功。
 *
 * 为什么不收 `title` / `titleraw`：它们是屏幕标题，不进聊天消息列表，
 * 列进来会把「正常显示但没进消息列表」误判成捕获链路失效。
 *
 * @param command 命令字符串，可带前导斜杠
 */
bool commandAlwaysProducesFeedback(const std::string &command);

/**
 * 判断「空反馈」能否按静默成功处理。
 *
 * 判定「环境整体不产生命令提示」MUST 依赖**不经过反馈链路**的独立旁证，
 * MUST NOT 用「连续 N 条命令都没有反馈」自证——后者正是待判定的现象：
 * 捕获链路整体失效时它同样成立，会把失败命令误报成功（f2fcf57 的残留缺陷）。
 *
 * 因此下面三条 MUST 同时成立，缺一条即判「无法确认」：
 *   1. `silenceConfirmed`：游戏侧确实没有产生新消息——兜底补读成功执行且没有
 *      新增文本。这是唯一真正独立的旁证：它读游戏自己的消息列表，不经过两个
 *      hook。捕获链路整体失效时补读也失效，本条件为假，于是所有命令都判
 *      「无法确认」，不再出现「从第 3 条起全报成功」。
 *   2. `everCaptured == false`：本进程从未抓到过任何反馈。抓到过任意一条就
 *      证明环境会产生提示，此后的空反馈只能是漏抓。
 *   3. `hasFeedbackCapableCommand == false`：命令不属于「必定有输出」的类别
 *      （见 commandAlwaysProducesFeedback）。属于该类别却拿不到文本，说明是
 *      捕获坏了，不是命令本来就没提示。
 *
 * 取舍是刻意的保守取向：报「无法确认」会让调用方去查，报「成功」会让调用方
 * 以为没事。代价是 `sendCommandFeedback=false` 且兜底补读也失效的环境会全部
 * 报 unconfirmed——但那种环境本就无法自动确认，应由使用者显式处理。
 *
 * @param everCaptured 本进程启动以来是否抓到过反馈
 * @param hasFeedbackCapableCommand 该命令是否属于「必定产生可见文本」的类别
 * @param silenceConfirmed 是否有独立旁证确认游戏侧确实没有产生新消息
 */
bool isFeedbackSuppressed(bool everCaptured, bool hasFeedbackCapableCommand, bool silenceConfirmed);

} // namespace rcb
