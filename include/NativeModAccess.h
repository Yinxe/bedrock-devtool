#pragma once

/**
 * @file NativeModAccess.h
 * @brief 在运行时取得 preloader 的 NativeMod 对象。
 *
 * 为什么不能直接调用 `ll::mod::NativeMod::current()`：
 *   preloader 以 `System.loadLibrary("preloader")` 加载，符号不是全局可见，
 *   直接引用会在 dlopen 阶段报
 *     cannot locate symbol "_ZN2pl3mod9NativeMod7currentEv"
 *   导致整个 mod 加载失败。
 *
 * 因此这里用 dlsym 在运行时按名字查找，找不到也不影响 mod 加载，
 * 只是拿不到 logger 等 preloader 提供的便利设施。
 */

#include <pl/Logger.hpp>

#include <string>

namespace rcb {

/**
 * 初始化 NativeMod 访问。
 *
 * 在 Mod 的构造函数里调用一次。内部尝试 dlsym 解析
 * `pl::mod::NativeMod::current()`，失败时退化为只有文件日志。
 *
 * @return 是否成功取得 NativeMod
 */
bool initNativeMod();

/** 取得 preloader 的 logger；未取得时返回一个本地 logger。 */
pl::log::Logger &nativeLogger();

/** 是否已成功取得 NativeMod（决定能否用 preloader 的高级功能）。 */
[[nodiscard]] bool nativeModAvailable();

/** 取得配置文件路径；未取得 NativeMod 时返回空串。 */
[[nodiscard]] std::string nativeModConfigPath();

/** 取得 JavaVM；未取得 NativeMod 时返回 nullptr。 */
[[nodiscard]] void *nativeModJavaVm();

} // namespace rcb
