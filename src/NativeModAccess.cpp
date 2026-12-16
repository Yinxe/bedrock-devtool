#include "NativeModAccess.h"

#include "FileLog.h"

#include <dlfcn.h>

#include <pl/Mod.hpp>

namespace rcb {
namespace {

/** preloader 的 NativeMod::current() 的 mangled 名。 */
constexpr const char *kCurrentSymbol = "_ZN2pl3mod9NativeMod7currentEv";

/** 本地兜底 logger，在拿不到 preloader logger 时使用。 */
pl::log::Logger &localLogger() {
    static pl::log::Logger logger("BedrockDevTool");
    return logger;
}

pl::mod::NativeMod *gNativeMod = nullptr;
bool gResolved = false;
bool gAttempted = false;

} // namespace

bool initNativeMod() {
    if (gAttempted)
        return gResolved;
    gAttempted = true;

    using CurrentFn = pl::mod::NativeMod *(*)();

    // preloader 由 System.loadLibrary 加载，默认不在全局符号表里，
    // 必须显式 dlopen 且带 RTLD_NOLOAD 拿它已加载的句柄。
    const char *candidates[] = {
        "libpreloader.so",
        "preloader",
        nullptr,
    };

    void *handle = nullptr;
    for (int i = 0; candidates[i] != nullptr; ++i) {
        handle = dlopen(candidates[i], RTLD_LAZY | RTLD_NOLOAD);
        if (handle != nullptr) {
            fileLog("INFO", "找到 preloader 句柄");
            break;
        }
    }

    // 兜底：用 RTLD_DEFAULT 在所有已加载库中查找
    auto fn = reinterpret_cast<CurrentFn>(
        dlsym(handle != nullptr ? handle : RTLD_DEFAULT, kCurrentSymbol));
    if (fn == nullptr) {
        fileLog("WARN", "未找到 NativeMod::current()，退化为仅文件日志");
        return false;
    }

    gNativeMod = fn();
    if (gNativeMod == nullptr) {
        fileLog("WARN", "NativeMod::current() 返回空，退化为仅文件日志");
        return false;
    }

    gResolved = true;
    fileLog("INFO", "已取得 NativeMod");
    return true;
}

pl::log::Logger &nativeLogger() {
    if (gNativeMod != nullptr) {
        return gNativeMod->getLogger();
    }
    return localLogger();
}

bool nativeModAvailable() {
    return gResolved;
}

void *nativeModJavaVm() {
    if (gNativeMod == nullptr)
        return nullptr;
    return gNativeMod->getJavaVM();
}

std::string nativeModConfigPath() {
    if (gNativeMod == nullptr)
        return {};
    return (gNativeMod->getConfigDir() / "config.json").string();
}

} // namespace rcb
