#pragma once

/**
 * @file Utf8.h
 * @brief UTF-8 校验与文本可信度判断。
 *
 * 为什么需要：从游戏内存里"猜"出来的字符串不能直接当文本用。
 * GuiMessage 的字段偏移靠试探，探到非字符串字段时会把一个 ART 堆指针
 * 当成 libc++ 短串解出来，得到几字节垃圾（实测：指针 0xb400007d89131b08
 * 的 byte0=0x08 → 长度 4 → 解出 1b 13 89 7d）。
 *
 * 这类垃圾有两个后果：
 *   1. 进 nlohmann::json 后序列化抛 type_error.316，异常逃出线程 → 整个游戏进程 abort；
 *   2. 即使是合法 UTF-8 的乱码，也会污染消息历史。
 *
 * 所以在**捕获入口**就把不可信的文本挡掉，而不是等到序列化时才炸。
 */

#include <cstddef>
#include <string>

namespace rcb {

/**
 * 判断字节序列是否是合法 UTF-8。
 *
 * 覆盖常见错误：截断的多字节序列、非法续字节、过长编码（overlong）、
 * UTF-16 代理区（U+D800–U+DFFF）、超出 U+10FFFF。
 */
bool isValidUtf8(const char *data, std::size_t size);

/** 判断字符串是否是合法 UTF-8。 */
bool isValidUtf8(const std::string &text);

/**
 * 判断一段文本是否像真实的游戏聊天 / 命令反馈。
 *
 * 条件：合法 UTF-8、长度 >= 2、不含除换行与制表符以外的控制字符。
 *
 * 控制字符这一条是试探偏移的关键过滤：垃圾字节几乎总带 0x00–0x1F，
 * 而真实反馈只有 §颜色标记与普通文字。
 */
bool looksLikeGameText(const std::string &text);

} // namespace rcb
