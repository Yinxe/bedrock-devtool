#pragma once

/**
 * @file JsonUtil.h
 * @brief 统一的 JSON 序列化入口。
 *
 * 为什么不直接调用 `json::dump()`：nlohmann 默认用 strict 错误处理，
 * 序列化遇到非法 UTF-8 会抛 `type_error.316`。这个异常一旦从
 * detached 线程里逃出去就是 `std::terminate()` → SIGABRT，
 * 整个游戏进程跟着死（2026-12-04 的实际崩溃）。
 *
 * 文本已经在捕获入口用 looksLikeGameText 过滤过，这里再兜一层：
 * 即使将来有别的路径把脏数据塞进 json，也只是被替换成 '?'，不会崩。
 */

#include <string>

#include <nlohmann/json.hpp>

namespace rcb {

/**
 * 安全序列化：非法 UTF-8 字节替换为 '?'，绝不抛异常。
 *
 * 参数与 nlohmann::json::dump 的默认值一致（紧凑输出、不转义非 ASCII），
 * 只是把错误处理从 strict 换成 replace。
 */
inline std::string safeDump(const nlohmann::json &value) {
    return value.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
}

} // namespace rcb
