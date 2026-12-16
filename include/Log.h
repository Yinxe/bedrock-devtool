#pragma once

/**
 * @file Log.h
 * @brief 模块内统一的日志入口，同时输出到 logcat 与文件。
 *
 * 为什么需要文件：proot 内读不到 Android logcat（`/dev` 是受限视图），
 * 所以每条日志额外写一份到 /sdcard 上的文件，供外部查看。
 */

#include <pl/Logger.hpp>

#include <string>

namespace rcb {

/** 构建标识：每次构建自动生成，用于确认运行的是哪一版。 */
inline constexpr const char *kBuildId =
#ifdef RCB_BUILD_ID
    RCB_BUILD_ID;
#else
    "dev";
#endif

/** 设置模块级 logger。在 load() 里调用一次。 */
void setLogger(pl::log::Logger &logger);

/** 取得模块级 logger。未设置时返回一个兜底 logger。 */
pl::log::Logger &log();

/** 写一条同时进 logcat 与文件的日志。 */
void logInfo(const std::string &message);
void logWarn(const std::string &message);
void logError(const std::string &message);
void logDebug(const std::string &message);

} // namespace rcb
