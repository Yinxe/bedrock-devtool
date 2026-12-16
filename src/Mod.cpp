#include "Mod.h"

#include "BridgeServer.h"
#include "ClientInstance.h"
#include "Config.h"
#include "FileLog.h"
#include "GameAccess.h"
#include "GameLog.h"
#include "Log.h"
#include "NativeModAccess.h"

#include <fmt/format.h>

namespace rcb {

namespace {

/** 定位结果，进程内唯一。 */
game::Targets gTargets;

/** 服务配置。 */
Config gConfig;

} // namespace

Mod &Mod::instance() {
    static Mod mod;
    return mod;
}

Mod::Mod() {
    // 最早的一条痕迹：构造函数在 mod 被 dlopen 后、load() 之前执行。
    // 只依赖 libc，不依赖 fmt 与 preloader。
    resetFileLog();
    fileLog("INFO", "Mod 构造函数已执行（.so 加载成功，注册入口被调用）");

    // 尝试取得 preloader 的 NativeMod，失败也不影响 mod 继续运行
    initNativeMod();
    setLogger(nativeLogger());
    logInfo("日志系统就绪");
    logInfo(fmt::format("构建标识: {}", kBuildId));
}

bool Mod::load() {
    logInfo("load() 开始");

    if (!nativeModAvailable()) {
        logWarn("未取得 NativeMod，跳过目录初始化（仍可继续运行）");
        return true;
    }

    // 读配置。token 可留空，表示不启用鉴权。
    std::string error;
    if (!loadConfig(gConfig, error)) {
        logError(error);
    } else {
        logInfo(fmt::format("配置已读取：监听 {}:{}", gConfig.listenAddress, gConfig.listenPort));
    }

    logInfo("load() 完成");
    return true;
}

bool Mod::enable() {
    logInfo("enable() 开始：定位游戏内部对象");

    const bool allOk = game::resolveAll(gTargets);

    // 只要取玩家的入口定位到了，就安装 hook 采集客户端实例与本地玩家
    if (gTargets.getLocalPlayer != 0) {
        if (!game::startClientCapture(gTargets)) {
            logError("客户端实例捕获安装失败");
        }
    } else {
        logError("getLocalPlayer 未定位，跳过 hook 安装");
    }

    // 把定位结果交给协议层，供命令执行使用
    setTargets(gTargets);

    // 启动实时游戏日志：钩住内容日志入口，逐条写入独立文件。
    // 只在定位成功且配置开启时启动；失败时游戏照常运行，也不创建文件。
    if (gConfig.realtimeGameLog) {
        const auto result = game::startGameLog(
            gTargets.contentLogEntry, gTargets.contentLogLevelName, gTargets.contentLogAreaName,
            gTargets.contentLogMaxLevel, gTargets.contentLogMaxArea);
        if (result == game::GameLogStart::Unavailable) {
            logWarn("实时游戏日志不可用：内容日志入口缺失或钩子安装失败");
        }
    } else {
        logInfo("实时游戏日志已在配置中关闭");
    }

    // 启动 HTTP 服务
    if (startBridge(gConfig)) {
        logInfo("协议服务已启动");
    } else {
        logError("协议服务启动失败");
    }

    if (allOk) {
        logInfo("已启用：内部对象就绪");
    } else {
        logError("已启用但部分内部对象缺失，命令功能不可用");
    }
    return true;
}

bool Mod::disable() {
    stopBridge();
    // 先停日志：卸载钩子、冲刷队列、关闭文件，避免留下未写入的内容。
    game::stopGameLog();
    game::stopClientCapture();
    logInfo("已禁用");
    return true;
}

bool Mod::unload() {
    // 兜底停止全部子系统。这三个函数都设计成可重复调用。
    //
    // 为什么必须有：preloader 只在 state == Enabled 时调 disable；若
    // enable 中途抛异常（如 std::thread 构造失败），状态会停在 Loaded，
    // 于是只调 unload。此时钩子、线程、文件都已创建，不在这里收尾就会
    // 泄漏——钩子继续入队、队列涨满后静默丢弃所有游戏日志，而且全局
    // std::thread 仍 joinable，进程退出时析构直接 std::terminate。
    stopBridge();
    game::stopGameLog();
    game::stopClientCapture();
    logInfo("已卸载");
    return true;
}

} // namespace rcb
