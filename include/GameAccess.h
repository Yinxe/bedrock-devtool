#pragma once

/**
 * @file GameAccess.h
 * @brief 在符号被剥离的游戏库上定位内部对象与方法。
 *
 * 定位策略：
 *   1. 优先用 RTTI 类型信息 + 虚表槽位（对符号剥离不敏感）
 *   2. 失败则回退到字节特征扫描
 *   3. 两者都失败时报告失败，绝不猜测
 *
 * 目标版本 1.26.52.3 的实测情况：
 *   - C++ 业务符号未导出到动态符号表，dlsym 不可用
 *   - RTTI 类型信息字符串完整保留在 .rodata
 *   - 部分字节签名随版本失效
 */

#include <cstdint>
#include <string_view>

namespace rcb::game {

/** 定位目标。失败时地址为 0。 */
struct Targets {
    /** 当前客户端实例的取值方法：void* (*)() 或从 hook 取得。 */
    std::uintptr_t getLocalPlayer = 0;
    /** 取网络发包器：void* (*)(void* clientInstance)。 */
    std::uintptr_t getPacketSender = 0;
    /** 按 id 创建包：shared_ptr<void> (*)(int id)。 */
    std::uintptr_t createPacket = 0;
    /** 发包：void* (*)(void* sender, void* packet)。 */
    std::uintptr_t sendToServer = 0;
    /** 消息分发（用于捕获命令结果）：void (*)(void* guiData, void* msg, int ctx)。 */
    std::uintptr_t guiDataAddMessage = 0;

    /**
     * 网络文本处理入口：void (*)(void* handler, void* source, void* packet)。
     *
     * 与上面的签名合并到同一次批量扫描里解析，避免单独再扫一遍全段
     * （逐条扫描会成倍放大耗时，是 ANR 的根因）。
     */
    std::uintptr_t handleText = 0;

    /**
     * 内容日志入口：void (*)(void* this, int area, int level, const char* msg)。
     *
     * 从 ContentLogFileEndPoint 虚表槽位取得，见 VersionAdapter。
     * 该函数在游戏按级别阈值过滤之前被调用，因此能拿到比原生日志更全的内容。
     */
    std::uintptr_t contentLogEntry = 0;
    /** 级别名解码：const char* (*)(int level)。为 0 表示降级为数字形式。 */
    std::uintptr_t contentLogLevelName = 0;
    /** 区域名解码：const char* (*)(int area)。为 0 表示降级为数字形式。 */
    std::uintptr_t contentLogAreaName = 0;
    /** 级别名合法下标上限（含）。 */
    int contentLogMaxLevel = 0;
    /** 区域名合法下标上限（含）。 */
    int contentLogMaxArea = 0;

    /** 游戏库可执行段的地址范围，用于校验定位结果。 */
    std::uintptr_t textStart = 0;
    std::uintptr_t textEnd = 0;

    /** 全部关键目标是否就绪。 */
    [[nodiscard]] bool ready() const {
        return getLocalPlayer != 0 && getPacketSender != 0 && createPacket != 0 &&
               sendToServer != 0;
    }
};

/**
 * 执行全部定位。
 *
 * @param out 输出结果，失败的目标地址为 0
 * @return 关键目标（发包三件套 + 取玩家）是否全部定位成功
 */
bool resolveAll(Targets &out);

/**
 * 校验一个地址是否落在游戏库的可执行段内。
 *
 * @param targets 已填充 textStart/textEnd 的定位结果
 * @param address 待校验地址
 * @return 地址有效返回 true
 */
[[nodiscard]] bool isValidCodeAddress(const Targets &targets, std::uintptr_t address);

/** 检查某个类型名在游戏库里是否可见（用于确认 RTTI 可用）。 */
[[nodiscard]] bool hasTypeInfo(std::string_view name);

} // namespace rcb::game
