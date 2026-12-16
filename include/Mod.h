#pragma once

/**
 * @file Mod.h
 * @brief 远程命令桥 mod 的生命周期对象。
 *
 * 注意：这里不直接引用 `ll::mod::NativeMod`。
 * preloader 的符号不是全局可见的，直接引用会让 dlopen 失败
 * （cannot locate symbol "_ZN2pl3mod9NativeMod7currentEv"）。
 * 所有对 preloader 的访问都通过 NativeModAccess 在运行时解析。
 */

namespace rcb {

/** 远程命令桥 mod 的生命周期对象。 */
class Mod {
public:
    /** 取得进程内唯一的 mod 实例。 */
    static Mod &instance();

    Mod();

    /** 加载阶段：读配置、建目录。失败返回 false，不抛异常。 */
    bool load();

    /** 启用阶段：定位内部对象、起服务。 */
    bool enable();

    /** 禁用阶段：停服务。 */
    bool disable();

    /** 卸载阶段：释放剩余状态。 */
    bool unload();
};

} // namespace rcb
