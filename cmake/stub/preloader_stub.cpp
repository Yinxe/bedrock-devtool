/**
 * @file preloader_stub.cpp
 * @brief 链接期桩库，soname 与真实 libpreloader.so 相同。
 *
 * 为什么需要：
 *   启动器用 `System.loadLibrary("preloader")` 加载 preloader，走的是
 *   RTLD_LOCAL，其符号不在全局符号表里。mod 的 .so 由 `System.load()`
 *   加载，在 dlopen 阶段就要解析全部符号，因此直接引用 `pl::*` 会报
 *     cannot locate symbol "_ZN2pl6memory4hookEPvS1_PS1_NS0_12HookPriorityE"
 *   导致 mod 加载失败。
 *
 * 解法：
 *   把本文件编成一个 soname 为 `libpreloader.so` 的桩库，mod 链接它，
 *   于是 mod 的 .so 里出现 `DT_NEEDED libpreloader.so`。运行时动态链接器
 *   发现同名 soname 的库已加载（即真实的 preloader），直接用它来解析符号，
 *   走的是依赖作用域，不受 RTLD_LOCAL 限制。
 *
 * 注意：
 *   - 本桩库只用于链接，绝不打进 .levipack
 *   - 桩里的函数体不会被执行，真实符号由 preloader 提供
 *   - 新增 pl:: 调用时，必须在这里补上对应的桩定义
 */

#include <pl/memory/Hook.hpp>
#include <pl/memory/Signature.hpp>
#include <pl/memory/Vtable.hpp>

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace pl::memory {

// 以下实现只为让链接器满意，运行时由真实 preloader 的同名符号覆盖。

uintptr_t resolveVtableFunction(std::string_view, std::size_t, std::string_view) {
    return 0;
}

uintptr_t resolveSignature(std::string_view, std::string_view) { return 0; }

std::unordered_map<std::string, uintptr_t>
resolveSignatures(std::span<const std::string>, std::string_view) {
    return {};
}

int hook(FuncPtr, FuncPtr, FuncPtr *, HookPriority) { return -1; }

bool unhook(FuncPtr, FuncPtr) { return false; }

} // namespace pl::memory
