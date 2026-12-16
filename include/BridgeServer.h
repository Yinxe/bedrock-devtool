#pragma once

/**
 * @file BridgeServer.h
 * @brief 对外暴露的 HTTP 命令服务。
 *
 * 线程模型：
 *   - 服务线程：accept、解析 HTTP、把命令入队、等待结果、写响应
 *   - 游戏主线程：由 pumpCommands() 取出队列里的命令并执行
 *
 * 服务线程绝不触碰游戏内部对象，只读原子变量。
 */

#include "Config.h"
#include "FeedbackVerdict.h"
#include "GameAccess.h"
#include "MessageDedup.h"

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace rcb {

/**
 * 启动 HTTP 服务。
 *
 * 立即返回，服务在独立线程运行。token 为空表示不启用鉴权。
 *
 * @param config 服务配置
 * @return 是否成功启动
 */
bool startBridge(const Config &config);

/** 停止 HTTP 服务并释放端口。 */
void stopBridge();

/** 填入定位结果。在 enable 里调用一次。 */
void setTargets(const game::Targets &targets);

/** 一条已捕获的游戏消息。 */
struct CapturedMessage {
    std::uint64_t seq{};
    std::int64_t timestampMs{};
    std::string text;
    /**
     * 这条消息是从哪个捕获点进来的。
     *
     * 去重靠它区分「同一事件被两个 hook 各抓一次」与「同一 hook 抓到两个
     * 文本相同的事件」——只有前者才该合并。
     */
    MessageSource source = MessageSource::HandleText;
};

/**
 * 记录一条游戏消息。由 GuiData / TextPacket hook 在游戏主线程调用。
 *
 * @param message 消息文本
 * @param source 捕获来源；去重判据依赖它，MUST NOT 省略
 */
void recordGameMessage(const std::string &message, MessageSource source);

/**
 * 把待落盘的消息写入文件。
 *
 * 必须由服务线程调用，不能在游戏主线程调用——写 /sdcard 会阻塞。
 */
void flushMessageLogToFile();

/**
 * 查询序号大于 since 的消息。
 *
 * @param since 只要序号大于该值的消息（传 0 表示从头）
 * @param limit 最多返回几条
 */
std::vector<CapturedMessage> queryMessages(std::uint64_t since, std::size_t limit);

/** 当前最新的消息序号；没有消息时返回 0。 */
std::uint64_t latestMessageSeq();

/**
 * 判断一条游戏反馈文本是不是错误。
 *
 * 游戏用 §c 颜色代码标记错误文本，语法错误也会带中文关键字。
 * HTTP /command 与 /commands 共用这一个判定，避免两条路径行为不一致。
 *
 * @param feedback 游戏反馈文本
 * @return 是否看起来是错误
 */
bool looksLikeGameError(const std::string &feedback);

/** 记录真实的 GuiData 指针。由 GuiData hook 调用，比偏移推导可靠。 */
void setGuiDataPointer(std::uintptr_t guiData);

/** 取已捕获的 GuiData 指针；未捕获时返回 0。 */
std::uintptr_t capturedGuiData();

/**
 * 以玩家身份执行一条命令并等待反馈。
 *
 * 这是唯一的命令执行入口，内部会：
 *   1. 取串行锁（同一时刻只有一个命令在等反馈，避免串号）
 *   2. 入队，由主线程 pumpCommands() 实际发包
 *   3. 在服务线程轮询消息列表，用基线比对找出本次命令的反馈
 *
 * 供 HTTP /command 与 /commands 共用。
 *
 * 为什么需要 `outFeedbackCaptured` / `outFeedbackSuppressed`：`feedback` 为空有两种
 * 截然不同的含义——命令本身不产生文本反馈（如 `time set day` 在关闭提示时），
 * 或者游戏产生了反馈但两个捕获点都没抓到。调用方靠这两个标记才能区分。
 *
 * @param command 命令字符串，不带前导斜杠
 * @param outFeedback 输出：游戏反馈文本（可能为空）
 * @param outError 输出：失败原因（返回 false 时有值）
 * @param outFeedbackCaptured 输出：是否抓到了反馈文本
 * @param outFeedbackSuppressed 输出：是否已由独立旁证确认「当前环境整体不产生命令提示」。
 *        必须由执行处算出并带出，判定侧不得再读全局计数。
 * @return 命令是否成功发出
 */
bool executeCommand(const std::string &command, std::string &outFeedback, std::string &outError,
                    bool &outFeedbackCaptured, bool &outFeedbackSuppressed);

/**
 * 执行一条命令并等待反馈，反馈等待窗由调用方指定，并报告反馈是否被抓到、
 * 环境是否已确认静默。
 *
 * 批量执行不能沿用单条的 400ms 窗口：不产生聊天反馈的命令（如 time set day）
 * 每条都要等满窗口，一千条就是 400 秒。批量传更短的窗口（默认 60ms）。
 *
 * @param graceMs 等待反馈的毫秒数
 *
 * 批量必须用这个版本：批量下每条都要独立报告捕获状态，
 * 否则「整批 5 条全空」既可能是命令本身无反馈，也可能是全都没抓到。
 *
 * `outFeedbackSuppressed` 在**持有串行锁时**算出：判定所需的
 * 「是否曾捕获」「是否有独立旁证」只在命令执行期间有意义，锁外读会被并发
 * 请求推高的计数污染，方向正是误报成功。
 */
bool executeCommandWithGrace(const std::string &command, int graceMs, std::string &outFeedback,
                             std::string &outError, bool &outFeedbackCaptured,
                             bool &outFeedbackSuppressed);

/**
 * 判定一条已执行命令的结果。
 *
 * 纯函数：不读任何全局可变状态。全部依据由执行处带出，
 * 这样同一请求在任何并发时序下都得到相同判定。
 *
 * 供 HTTP /command 与 /commands 共用，保证两个入口
 * 对同一情况给出一致的 ok。
 *
 * 必须用这个函数而不是自己写 `!looksLikeGameError(feedback)`：
 * 后者会把「反馈没抓到」误判成成功。
 *
 * @param feedbackSuppressed 执行处带出的「环境已确认静默」旁证结论
 */
CommandVerdict judgeCommandResult(bool dispatched, bool feedbackCaptured,
                                  const std::string &feedback, bool feedbackSuppressed);

/** 批量执行中一条命令的结果。 */
struct BatchItemResult {
    /** 在提交数组中的下标。 */
    std::size_t index = 0;
    std::string command;
    /** 命令是否成功交给了游戏。 */
    bool dispatched = false;
    /** 是否成功且反馈不像是错误。 */
    bool ok = false;
    /** 游戏反馈文本；dispatched 为真时有效。 */
    std::string feedback;
    /**
     * 是否真的抓到了反馈文本。
     *
     * `feedback` 为空且本字段为 false 有两种含义，调用方必须区分：
     *   - 命令本身不产生文本反馈（正常，可视为成功）
     *   - 游戏产生了反馈但没抓到（不能视为成功）
     */
    bool feedbackCaptured = false;
    /**
     * 是否已由独立旁证确认「当前环境整体不产生命令提示」。
     *
     * 由执行处带出，判定侧不得再读全局计数——锁外读会被
     * 并发请求推高的计数污染，方向是误报成功。
     */
    bool feedbackSuppressed = false;
    /** 判定结果，与 HTTP /command 的 `verdict` 字段一致。 */
    CommandVerdict verdict = CommandVerdict::Unconfirmed;
    /** 失败原因；dispatched 为假时有效。 */
    std::string error;
    /**
     * 失败原因是「主线程没在 3 秒内发包」。
     *
     * 这不是命令本身的问题，而是命令泵停了（游戏暂停、加载中、hook 失效）。
     * 批量遇到它 MUST 立即停止：后续每条都会等满 3 秒且必然失败。
     */
    bool pumpStalled = false;
};

/**
 * 单条结果的投递回调。
 *
 * 每条命令执行完立即调用一次，调用方自行决定怎么输出
 * （HTTP /commands 写一行 chunk）。
 *
 * @return 返回 false 表示调用方要求停止执行剩余命令
 *         （HTTP 用它实现「客户端断开即停」）
 */
using BatchItemSink = std::function<bool(const BatchItemResult &)>;

/**
 * 逐条串行执行一批命令，每条完成即回调。
 *
 * 语义：不回滚、不中断（除非回调返回 false）、结果与提交顺序一一对应。
 * 反馈采集靠串行锁配对，因此 MUST 串行，不能并行。
 *
 * @param commands 命令列表，不含前导斜杠
 * @param graceMs 单条命令的反馈等待窗（毫秒）
 * @param onItem 每条结果回调；返回 false 时停止
 * @return 实际执行的条数（含被回调中止的那一条）
 */
std::size_t executeCommandBatch(const std::vector<std::string> &commands, int graceMs,
                                const BatchItemSink &onItem);

/**
 * 在主线程泵一次待执行命令。
 *
 * 由游戏主线程的高频回调调用（当前挂在 getLocalPlayer 的 hook 上）。
 * 每次最多执行一条，避免长时间占用主线程。
 */
void pumpCommands();

} // namespace rcb
