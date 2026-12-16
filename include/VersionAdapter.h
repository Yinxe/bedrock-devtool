#pragma once

/**
 * @file VersionAdapter.h
 * @brief 按游戏版本组织的内部目标适配表。
 *
 * 为什么按「类型名 + 槽位」而不是版本号匹配：
 * preloader 不提供游戏版本查询接口，运行时拿不到 `1.26.52.3` 这样的版本号。
 * 因此条目以「类型名 + 槽位」自证适用性——定位成功即视为该版本匹配，
 * 全部条目失败则明确拒绝，绝不回退到猜测的地址
 * （无适配条目时明确拒绝，不回退到猜测的地址）。
 *
 * 新增游戏版本支持时只在此增补条目，业务代码不改。
 */

#include <cstddef>
#include <string_view>

namespace rcb::game {

/**
 * 内容日志入口的版本适配条目。
 *
 * 日志入口的调用约定（1.26.52.3 反汇编确认）：
 *   void log(this, int area, int level, const char* msg)
 * 第 4 个参数是不含前缀的原始消息，前缀由游戏自行拼接。
 */
struct ContentLogAdapter {
    /** 文件端点类的 RTTI 类型名（含 Itanium ABI 的长度前缀）。 */
    std::string_view typeName;
    /** 日志入口在虚表中的槽位（自地址点起算）。 */
    std::size_t logSlot;
    /** 级别名解码函数的字节特征；空表示该版本不提供。 */
    std::string_view levelNameSignature;
    /** 区域名解码函数的字节特征；空表示该版本不提供。 */
    std::string_view areaNameSignature;
    /** 级别名的最大合法下标（含）；越界时游戏返回 unknown。 */
    int maxLevel;
    /** 区域名的最大合法下标（含）；越界时游戏返回 unknown。 */
    int maxArea;
    /** 该条目对应的游戏版本，仅用于日志与排查。 */
    std::string_view gameVersions;
};

/**
 * 取得全部内容日志适配条目。
 *
 * @param count 输出条目数量
 * @return 条目数组首地址；返回的数组在进程生命周期内有效
 */
const ContentLogAdapter *contentLogAdapters(std::size_t &count);

} // namespace rcb::game
