#pragma once

/**
 * @file FileLog.h
 * @brief 不依赖任何外部符号的极简文件日志。
 *
 * 用途：在 mod 加载的最早阶段（preloader 的 logger 尚未可用、
 * 甚至 C++ 运行时尚未完全就绪时）就能留下痕迹。
 *
 * 为什么需要：启动器与 mod 的日志只走 Android logcat，proot 内的
 * /dev 是受限视图读不到；`adb devices` 也无设备连接。因此 mod 自己
 * 把关键事件写到 /sdcard 上的文件，proot 可直接读。
 *
 * 只依赖 fopen/fprintf/fclose（libc），不依赖 fmt、不依赖 preloader。
 */

namespace rcb {

/**
 * 写一行到文件日志。
 *
 * 每行自动加时间戳。线程安全（内部加锁）。
 * 任何一步失败都静默返回，绝不抛异常。
 */
void fileLog(const char *level, const char *message) noexcept;

/** 清空日志文件并写一行启动标记。 */
void resetFileLog() noexcept;

/** 取日志文件路径。 */
[[nodiscard]] const char *fileLogPath() noexcept;

/** 直接写一行原始文本（不加格式化）。 */
void fileLogRaw(const char *level, const char *message) noexcept;

} // namespace rcb
