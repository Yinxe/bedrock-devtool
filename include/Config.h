#pragma once

/**
 * @file Config.h
 * @brief mod 配置。
 */

#include <string>

namespace rcb {

/** 服务配置。 */
struct Config {
    /** 监听地址。`0.0.0.0` 允许局域网访问（默认）；`127.0.0.1` 仅本机。 */
    std::string listenAddress = "0.0.0.0";
    /** 监听端口。 */
    int listenPort = 19133;
    /** 访问令牌。为空表示不需要鉴权（默认）。 */
    std::string token;
    /** 等待命令结果的时间窗（毫秒）。只影响单条命令。 */
    int commandTimeoutMs = 400;
    /**
     * 批量执行时等待单条命令反馈的时间窗（毫秒）。
     *
     * 批量动辄上千条，若沿用 commandTimeoutMs（400ms），不产生聊天反馈的
     * 命令（如 time set day）每条都要等满窗口，一千条就是 400 秒。
     * 实测单条命令从发包到反馈出现是 6–21ms，60ms 留了约 3 倍余量。
     */
    int batchGraceMs = 60;
    /**
     * 兜底补读的等待上限（毫秒）。
     *
     * 主等待窗到期仍没抓到反馈时，会请主线程从游戏消息列表补读一次。
     * 这个值是「等主线程完成补读」的上限，**不是**固定睡眠时长：
     * 主线程通常在下一次高频回调（帧级，约 16ms）就完成，只有主线程被
     * 卡住时才会等到上限。
     *
     * 为什么必须可配置：旧实现硬编码 500ms，是 `batchGraceMs`
     * （60ms）的 8 倍。1000 条空反馈命令下总耗时从 60 秒涨到 560 秒，
     * 直接违反 batch spec「MUST NOT 达到分钟级以上」。现在实际等待窗取
     * `max(fallbackGraceMs, 当次 graceMs)`——单条端点是
     * `max(fallbackGraceMs, commandTimeoutMs)`，批量是
     * `max(fallbackGraceMs, batchGraceMs)`——保证「兜底永远不比主等待窗短」，
     * 同时不会在小窗场景下放大一个数量级。
     *
     * 批量条数很多且实测总耗时仍偏高时，可把它降到与 `batchGraceMs`
     * 同级（如 80）。取值夹取到 1–5000。
     */
    int fallbackGraceMs = 120;
    /** 请求体大小上限（字节）。默认 1 MiB，够装数万条短命令。 */
    int maxBodyBytes = 1048576;
    /**
     * 消息入库的去重窗口（毫秒）。
     *
     * 同一条游戏消息会被两个捕获点（handleText 与 GuiData::addMessage）
     * 先后各记一次，实测间隔 4–8ms。窗口内文本相同视为重复，只留一条。
     * 窗口不能太大：玩家连发两次相同命令时，第二次的反馈必须能独立记录。
     */
    int dedupeWindowMs = 200;
    /**
     * 兜底补读时从 GuiData 消息列表读多少条（含发包前的快照）。
     *
     * 等待窗到期仍没抓到反馈时，直接读游戏的消息列表补一次。
     * 取 8 条足够覆盖「命令产生多条输出」与「期间夹了几条无关消息」两种情况。
     */
    int fallbackReadCount = 8;
    /**
     * 连接读超时（毫秒）。单次 recv 的超时，也是「读一条请求」的累计预算。
     *
     * 为什么需要：读请求行发生在鉴权之前，没有超时的话一条不发字节的连接
     * 可以无限期占住一个线程——令牌保护不到这个阶段。
     *
     * 取 3000 的依据（docs/research/devtool-connection-limits.md）：本机连续
     * 100 次请求 P50 0.80ms / P95 1.09ms / max 2.72ms，3 秒留约 1000 倍余量，
     * 同时把空闲连接在 3 秒内清掉。实测该值不存在时，不发数据的连接存活超过
     * 120 秒，慢速滴灌（每秒 1 字节）48 秒仍存活。
     */
    int readTimeoutMs = 3000;
    /**
     * 并发连接上限。超过时立即返回 503，不排队、不创建线程。
     *
     * 取 64 的依据（同上文档）：当前无上限时建到 599 条空闲连接服务仍正常，
     * 说明实测触不到上限；但每条连接一个线程、栈默认 8 MiB 虚拟地址，
     * 400 条即 3.2 GiB，更高条数下的内存压力未测。真实并发调用方
     * （技能、探针脚本、Agent）都是串行或个位数并发，64 已远超需求。
     */
    int maxConnections = 64;
    /**
     * 是否启用实时游戏日志。
     *
     * 开启时把游戏内容日志逐条写入独立文件，供运行期读取；
     * 关闭后模组行为与未实现该功能时完全一致。
     */
    bool realtimeGameLog = true;
};

/**
 * 从 mod 配置目录读取 `config.json`。
 *
 * @param out 输出配置
 * @param error 失败原因
 * @return 读取成功时返回 true（token 可为空，表示不启用鉴权）
 */
bool loadConfig(Config &out, std::string &error);

/**
 * 把配置写回 `config.json`。
 *
 * @param config 要保存的配置
 * @param path 目标文件路径
 * @return 是否成功
 */
bool saveConfig(const Config &config, const std::string &path);

/**
 * 把兜底等待窗夹取到合法范围（1–5000 毫秒）。
 *
 * 为什么单独抽成函数：0 或负数等于让兜底永不生效（捕获链路失效时唯一能拿到
 * 文本的路径被关掉），过大则让批量耗时重新进入分钟级。抽出来才能在主机上
 * 跑自检，不必进游戏试配置。
 */
int clampFallbackGraceMs(int value);

/**
 * 算出兜底补读实际可等多久（毫秒）。
 *
 * 取 `max(fallbackGraceMs, graceMs)`：保证兜底永远不比当次主等待窗短
 * （否则慢反馈会因兜底先超时而丢失），同时不会在小窗场景下放大一个数量级。
 * 单条端点传 `commandTimeoutMs`，批量传 `batchGraceMs`。
 *
 * @param fallbackGraceMs 配置的兜底上限，调用前应经 clampFallbackGraceMs 夹取
 * @param graceMs 当次主等待窗
 * @return 兜底可等的毫秒数，恒 >= graceMs
 */
int fallbackWaitWindowMs(int fallbackGraceMs, int graceMs);

} // namespace rcb
