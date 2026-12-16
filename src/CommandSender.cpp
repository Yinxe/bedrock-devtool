#include "CommandSender.h"

#include "BridgeServer.h"

#include <atomic>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <utility>

// 本文件的全部函数都在游戏主线程上被调用（`pumpCommands` → `performFallbackRead` /
// `sendCommandAsPlayer`），因此 **MUST NOT 在这里做任何文件 IO**：
// `/sdcard` 是 FUSE 挂载，一次 fopen+fwrite 可几十毫秒，主线程做这个会直接掉帧。
// 所以这里不 include "Log.h"，也不调 logInfo/logWarn/logError——失败原因一律
// 通过出参（`CommandOutcome::error` / `readRecentMessages` 的 `outError`）上报，
// 由服务线程统一落盘。
namespace rcb::game {
namespace {

// ---- 包结构偏移 ----
// 来自 BedrockTools（MIT）的 Network.hpp，已在 1.26.52.3 上验证偏移可用。
constexpr int kCommandRequestPacketId = 0x4D; // 77
constexpr std::size_t kPacketHeaderSize = 0x30;

namespace CommandRequestPayload {
constexpr std::size_t mCommand = 0;         // std::string（24 字节）
constexpr std::size_t mOrigin = 24;         // CommandOriginData
constexpr std::size_t mInternalSource = 84; // bool
} // namespace CommandRequestPayload

namespace CommandOriginData {
constexpr std::size_t mType = 0; // uint8，0 = 玩家
} // namespace CommandOriginData

// ---- GuiData 结构偏移（BedrockTools，MIT）----
constexpr std::size_t kClientInstanceGuiData = 0x648; // ClientInstance -> GuiData*
constexpr std::size_t kGuiMessagesBegin = 0x138; // GuiData -> 消息数组起点（addMessage 实测）
constexpr std::size_t kGuiMessagesEnd = 0x140; // GuiData -> 消息数组终点（addMessage 实测）
constexpr std::size_t kGuiMessageSize = 0xD8;       // 单条消息大小
constexpr std::size_t kGuiMessageText = 0x8;        // Message 字段
constexpr std::size_t kGuiMessageFullString = 0x40; // FullString 字段（实测有效长串）

/** 最多扫描多少条消息，防止异常数据导致越界。 */
constexpr std::size_t kMaxGuiMessages = 4096;

/** 单条消息最大长度，超长视为异常。 */
constexpr std::size_t kMaxMessageLength = 4096;

/** 按 id 创建包。 */
using CreatePacketFn = std::shared_ptr<void> (*)(int id);

/** 取发包器：ClientInstance 在 +0x1b0 持有 LoopbackPacketSender。 */
using GetPacketSenderFn = void *(*)(void *clientInstance);

/**
 * LoopbackPacketSender::sendToServer(Sender&, Packet&)
 *
 * 1.26.52.3 实测定位：vtable 槽位 5，地址 0xc68fde0。
 * 反汇编确认：x0 = this，x1 = packet，只有两个参数。
 */
using SendToServerFn = void *(*)(void *sender, void *packet);

} // namespace

/**
 * 判断 [addr, addr+len) 是否可读（来自 /proc/self/maps）。
 *
 * 这是安全解引用长串指针的前提：只有确认可读才读，
 * 否则会因野指针崩溃（之前闪退的原因）。
 */
bool isMemoryReadable(std::uintptr_t addr, std::size_t len) {
    // maps 必须定期刷新：游戏运行中会不断分配新堆页，
    // 只读一次会导致新分配的地址全部校验失败（这是之前解码失败的原因）。
    static std::vector<std::pair<std::uintptr_t, std::uintptr_t>> ranges;
    static std::mutex rangesMutex;
    static std::chrono::steady_clock::time_point lastRefresh{};

    // 掩掉 arm64 TBI 标记位（高 8 位）。
    // Android 的 ART 堆指针形如 0xb400007e6804bf80，真实地址是 0x7e6804bf80。
    // 不做这一步会把合法指针判为越界，导致所有字符串解码被跳过。
    constexpr std::uintptr_t kTbiMask = 0x00FFFFFFFFFFFFFFULL;
    addr &= kTbiMask;

    if (addr == 0)
        return false;

    const auto now = std::chrono::steady_clock::now();
    bool needRefresh = ranges.empty() || (now - lastRefresh) > std::chrono::milliseconds(500);

    if (needRefresh) {
        std::lock_guard<std::mutex> lock(rangesMutex);
        const auto now2 = std::chrono::steady_clock::now();
        if (ranges.empty() || (now2 - lastRefresh) > std::chrono::milliseconds(500)) {
            ranges.clear();
            std::ifstream maps("/proc/self/maps");
            std::string line;
            while (std::getline(maps, line)) {
                unsigned long start = 0, end = 0;
                char perms[8] = {};
                if (std::sscanf(line.c_str(), "%lx-%lx %7s", &start, &end, perms) != 3)
                    continue;
                if (perms[0] != 'r')
                    continue;
                ranges.emplace_back(static_cast<std::uintptr_t>(start),
                                    static_cast<std::uintptr_t>(end));
            }
            lastRefresh = now2;
        }
    }

    std::lock_guard<std::mutex> lock(rangesMutex);
    for (const auto &r : ranges) {
        if (addr >= r.first && addr + len <= r.second)
            return true;
    }
    return false;
}

/**
 * 按 libc++ ALTERNATE string layout 读出一个 std::string。
 *
 * 实测确认（1.26.52.3 的 handleText 反汇编）：
 *   0x9ed1ffc: lsr x12, w10, #1      ← 短串长度 = byte0 >> 1
 *   0x9ed2000: tst w10, #1           ← 用 bit0 判断长短（不是 bit7！）
 *   0x9ed2004: csel x10, x12, x11, eq
 *
 * 布局：
 *   短串（bit0 == 0）：byte0 = 长度 << 1，数据从 +1 开始
 *   长串（bit0 == 1）：+8 = 长度，+16 = 数据指针，+0 保留
 *
 * 之前误用标准布局（bit7 判断），所以永远解不出来。
 */
bool readLibcxxString(const std::uintptr_t base, std::string &out) {
    if (!isMemoryReadable(base, 24))
        return false;

    const auto *raw = reinterpret_cast<const unsigned char *>(base);
    const unsigned char b0 = raw[0];

    // 短串：bit0 == 0
    if ((b0 & 1) == 0) {
        const std::size_t len = b0 >> 1;
        if (len == 0)
            return false;
        if (len > 22)
            return false;
        out.assign(reinterpret_cast<const char *>(raw + 1), len);
        return true;
    }

    // 长串：bit0 == 1，+8 = 长度，+16 = 指针
    std::size_t size = 0;
    std::uintptr_t ptr = 0;
    std::memcpy(&size, raw + 8, sizeof(size));
    std::memcpy(&ptr, raw + 16, sizeof(ptr));

    // 掩掉 TBI 标记位后再校验与解引用
    ptr &= 0x00FFFFFFFFFFFFFFULL;

    if (size == 0 || size > kMaxMessageLength)
        return false;
    if (!isMemoryReadable(ptr, size))
        return false;

    out.assign(reinterpret_cast<const char *>(ptr), size);
    return true;
}

std::vector<std::string> readRecentMessages(void *clientInstance, int count,
                                            std::string *outError) {
    std::vector<std::string> result;
    if (outError != nullptr)
        outError->clear();
    if (clientInstance == nullptr || count <= 0) {
        if (outError != nullptr)
            *outError = "客户端实例为空或读取条数非法";
        return result;
    }

    // 优先用 hook 捕获的真实 GuiData 指针（比从 ClientInstance 偏移推导可靠）。
    std::uintptr_t guiData = capturedGuiData();
    if (guiData == 0) {
        // 回退：从 ClientInstance 偏移推导
        const auto clientAddr = reinterpret_cast<std::uintptr_t>(clientInstance);
        // 解引用 clientInstance 前先校验：它可能是已销毁世界的旧对象。
        if (!isMemoryReadable(clientAddr + kClientInstanceGuiData, sizeof(std::uintptr_t))) {
            if (outError != nullptr)
                *outError = "客户端实例不可读，无法取得 GuiData";
            return result;
        }
        guiData = *reinterpret_cast<const std::uintptr_t *>(clientAddr + kClientInstanceGuiData);
    }
    if (guiData == 0) {
        if (outError != nullptr)
            *outError = "GuiData 为空，无法读取消息";
        return result;
    }

    // 纵深防御：解引用 GuiData 之前逐级校验可读性。
    //
    // 即使 stopClientCapture 已补 setGuiDataPointer(0)，仍可能有未预料的路径
    // 让这个指针过期（hook 在别的线程、世界卸载时序、指针被重用……）。
    // isMemoryReadable 查 /proc/self/maps，能挡住段错误——这是捕获路径上
    // 唯一的兜底，因为这里没有 C++ 异常可接。
    //
    // 三处各自校验，任一处不可读就退出：不带着不可读的指针继续解引用。
    if (!isMemoryReadable(guiData, kGuiMessagesEnd + sizeof(std::uintptr_t))) {
        if (outError != nullptr)
            *outError = "GuiData 指针不可读（可能已随世界卸载失效）";
        return result;
    }

    // 取消息数组范围
    const auto begin = *reinterpret_cast<const std::uintptr_t *>(guiData + kGuiMessagesBegin);
    const auto end = *reinterpret_cast<const std::uintptr_t *>(guiData + kGuiMessagesEnd);
    // begin == end 是合法的「空列表」——读成功、确实没有消息。
    // 这对判定很重要：空列表是「游戏侧没产生文本」的独立旁证，
    // 而 begin == 0 / end < begin 是读失败，两者 MUST NOT 混为一谈。
    if (begin == 0 || end < begin) {
        if (outError != nullptr)
            *outError = "消息数组边界为空或倒挂";
        return result;
    }
    if (end == begin)
        return result;

    // 数组本体也必须可读：边界字段读得到不代表指针指向的缓冲区还在。
    // 这一步是真正的纵深防御——GuiData 存活但消息数组被释放时，
    // 只有它会挡住越界读。
    if (!isMemoryReadable(begin, static_cast<std::size_t>(end - begin))) {
        if (outError != nullptr)
            *outError = "消息数组本体不可读（边界指针失效）";
        return result;
    }

    const auto byteCount = end - begin;
    // 校验数据合理性：必须是单条大小的整数倍且数量不超上限
    if (byteCount % kGuiMessageSize != 0 || byteCount / kGuiMessageSize > kMaxGuiMessages) {
        if (outError != nullptr) {
            char buf[160];
            std::snprintf(buf, sizeof(buf), "消息列表异常 begin=0x%zx end=0x%zx count=%zu",
                          static_cast<std::size_t>(begin), static_cast<std::size_t>(end),
                          static_cast<std::size_t>(byteCount));
            *outError = buf;
        }
        return result;
    }

    // 从最新往旧读
    const auto total = byteCount / kGuiMessageSize;
    const auto take = std::min<std::size_t>(static_cast<std::size_t>(count), total);
    for (std::size_t i = 0; i < take; ++i) {
        const auto entry = end - (i + 1) * kGuiMessageSize;
        // 按 libc++ ALTERNATE 布局解析字符串：先试 FullString，再试 Message
        // 优先 FullString（含完整格式），退回 Message
        std::string text;
        if (readLibcxxString(entry + kGuiMessageFullString, text) ||
            readLibcxxString(entry + kGuiMessageText, text)) {
            result.push_back(text);
        }
    }
    return result;
}

bool sendCommandAsPlayer(const Targets &targets, void *clientInstance, const std::string &command,
                         CommandOutcome &out) {
    out = CommandOutcome{};

    if (!targets.ready()) {
        out.error = "内部对象未就绪";
        return false;
    }
    if (clientInstance == nullptr) {
        out.error = "客户端实例为空（游戏未就绪）";
        return false;
    }
    if (command.empty()) {
        out.error = "命令为空";
        return false;
    }

    const auto createPacket = reinterpret_cast<CreatePacketFn>(targets.createPacket);
    const auto getPacketSender = reinterpret_cast<GetPacketSenderFn>(targets.getPacketSender);
    const auto sendToServer = reinterpret_cast<SendToServerFn>(targets.sendToServer);

    if (sendToServer == nullptr) {
        out.error = "sendToServer 未定位";
        return false;
    }

    // 1. 造包
    std::shared_ptr<void> packet;
    try {
        packet = createPacket(kCommandRequestPacketId);
    } catch (...) {
        out.error = "创建命令包时抛出异常";
        return false;
    }
    if (!packet) {
        out.error = "创建命令包失败（返回空）";
        return false;
    }

    // 2. 填命令与来源
    auto *payload = static_cast<std::byte *>(packet.get()) + kPacketHeaderSize;
    try {
        *reinterpret_cast<std::string *>(payload + CommandRequestPayload::mCommand) = command;
        *reinterpret_cast<std::uint8_t *>(payload + CommandRequestPayload::mOrigin +
                                          CommandOriginData::mType) = 0;
        // 必须为 false：设为 true 会被游戏当作「程序内部调用」，
        // 从而抑制命令反馈（聊天栏不显示结果），我们就拿不到执行结果。
        *reinterpret_cast<bool *>(payload + CommandRequestPayload::mInternalSource) = false;
    } catch (...) {
        out.error = "填充命令包字段时抛出异常";
        return false;
    }

    // 3. 取发包器并发送
    void *sender = nullptr;
    try {
        sender = getPacketSender(clientInstance);
    } catch (...) {
        out.error = "取发包器时抛出异常";
        return false;
    }
    if (sender == nullptr) {
        out.error = "发包器为空";
        return false;
    }

    try {
        sendToServer(sender, packet.get());
    } catch (...) {
        out.error = "发包时抛出异常";
        return false;
    }

    out.dispatched = true;
    return true;
}

} // namespace rcb::game
