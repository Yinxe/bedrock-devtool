#pragma once

/**
 * @file CommandSender.h
 * @brief 以玩家身份执行 Minecraft 命令。
 *
 * 实现路径（2026-12-04 实测确定）：
 *   1. MinecraftPackets::createPacket(0x4D) 造 CommandRequestPacket
 *   2. 填命令字符串与来源标记
 *   3. 调用 packet->vtable[5] 发送
 *
 * 为什么用 packet 的虚函数而不是 LoopbackPacketSender::sendToServer：
 *   实测发现 LoopbackPacketSender 的 12 个 vtable 槽位里没有发送方法，
 *   真正的发送入口是 Packet 基类的虚函数（vtable slot 5，偏移 0x28）。
 *   所有包（TextPacket / CommandRequestPacket）都走这条路，
 *   所以它是稳定的、与具体包类型无关的入口。
 *
 * 证据：libminecraftpe.so 1.26.52.3 的 0xc63f538-0xc63f550：
 *   ldr x8, [x22]        ; packet vtable
 *   ldr x9, [x8, #0x28]  ; slot 5
 *   mov x0, x22          ; this = packet
 *   blr x9               ; 发送
 */

#include <cstdint>
#include <string>
#include <vector>

#include "GameAccess.h"

namespace rcb::game {

/** 一次命令执行的结果。 */
struct CommandOutcome {
    /** 命令包是否成功发出。 */
    bool dispatched = false;
    /** 失败原因（dispatched 为 false 时有值）。 */
    std::string error;
};

/**
 * 读取 GuiData 消息列表中最新的若干条文本。
 *
 * 命令执行结果（成功提示、错误信息）都会进这个消息列表，
 * 这是获取执行结果最可靠的方式——不依赖 hook 时序。
 *
 * 为什么错误用出参而不是日志：本函数在游戏主线程（`pumpCommands` →
 * `performFallbackRead`）上执行，而 `logWarn` 最终会 `fopen("/sdcard/...")`。
 * /sdcard 是 FUSE 挂载，一次 fopen+fwrite 可几十毫秒，主线程做这个会掉帧。
 * 偏移失效时每条空反馈命令都会走异常分支，批量下就是上千次主线程 fopen。
 * 所以这里只回填原因，由服务线程统一落盘（见 。
 *
 * @param clientInstance 当前客户端实例
 * @param count 最多读取几条（从新到旧）
 * @param outError 输出：失败原因；成功读取（哪怕一条消息都没有）时清空。
 *        调用方靠它区分「游戏消息列表里确实没有新消息」（环境静默的独立旁证）
 *        与「读不到游戏消息列表」（捕获链路失效，MUST NOT 判静默成功）。
 * @return 消息文本列表，最新的在前
 */
std::vector<std::string> readRecentMessages(void *clientInstance, int count,
                                            std::string *outError = nullptr);

/**
 * 以当前本地玩家身份执行一条命令。
 *
 * @param targets 已定位的目标地址
 * @param clientInstance 当前客户端实例
 * @param command 命令字符串，不带前导斜杠
 * @param out 执行结果
 * @return 命令包是否成功发出
 */
bool sendCommandAsPlayer(const Targets &targets, void *clientInstance, const std::string &command,
                         CommandOutcome &out);

} // namespace rcb::game
