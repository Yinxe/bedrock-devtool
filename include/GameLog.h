#pragma once

/**
 * @file GameLog.h
 * @brief 实时游戏日志：截获内容日志并按会话落盘。
 *
 * 数据流：
 *
 *   游戏各模块打日志
 *          |
 *          v
 *   ContentLogFileEndPoint 槽位 2   <-- 钩子在这里，游戏阈值过滤之前
 *          |
 *          +--> 本模块：主线程只做内存入队
 *          |
 *          v
 *   游戏自身的阈值过滤与文件写入（原样放行，不受影响）
 *
 * 写入由独立线程完成，避免把 /sdcard 的 FUSE 延迟带进游戏主线程。
 */

namespace rcb::game {

/** 实时日志的启动结果，用于决定是否创建文件。 */
enum class GameLogStart {
    /** 钩子已安装，日志正在写入。 */
    Running,
    /** 日志入口未定位或钩子安装失败；不创建文件。 */
    Unavailable,
};

/**
 * 启动实时日志。
 *
 * 只有返回 Running 时才会创建本次会话的日志文件——失败时不留下
 * 看起来正常但始终为空的文件误导读取方。
 *
 * @param contentLogEntry 日志入口地址；为 0 时直接返回 Unavailable
 * @param levelNameFn 级别名解码函数地址；为 0 时降级为数字形式
 * @param areaNameFn 区域名解码函数地址；为 0 时降级为数字形式
 * @param maxLevel 级别名合法下标上限（含）
 * @param maxArea 区域名合法下标上限（含）
 * @return 启动结果
 */
GameLogStart startGameLog(unsigned long contentLogEntry, unsigned long levelNameFn,
                          unsigned long areaNameFn, int maxLevel, int maxArea);

/**
 * 停止实时日志：卸载钩子、冲刷队列、关闭文件。
 *
 * 可重复调用。
 */
void stopGameLog();

} // namespace rcb::game
