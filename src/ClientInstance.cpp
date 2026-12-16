#include "ClientInstance.h"

#include "BridgeServer.h"
#include "FileLog.h"
#include "Log.h"
#include "Utf8.h"

#include <fmt/format.h>
#include <pl/memory/Hook.hpp>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <mutex>
#include <string>
#include <vector>

namespace rcb::game {
namespace {

/** getLocalPlayer 的原始函数签名：LocalPlayer* (ClientInstance*) */
using GetLocalPlayerFn = void *(*)(void *clientInstance);

std::atomic<void *> gClientInstance{nullptr};
std::atomic<void *> gLocalPlayer{nullptr};
GetLocalPlayerFn gOriginalGetLocalPlayer = nullptr;
pl::memory::HookHandle gHook;

/** GuiData::addMessage 的原始签名：void (GuiData*, GuiMessage*, int) */
using GuiDataAddMessageFn = void (*)(void *, void *, int);
GuiDataAddMessageFn gOriginalAddMessage = nullptr;
pl::memory::HookHandle gMessageHook;

/**
 * ClientNetworkHandler::handleText 的原始函数指针。
 *
 * 实测（BedrockTools 的 autogg.cpp）：三个参数 (handler, source, packet)。
 * 之前写成两个参数导致 hook 失效。
 */
using HandleTextFn = void (*)(void *handler, void *source, void *packet);
HandleTextFn gOriginalHandleText = nullptr;
pl::memory::HookHandle gTextHook;

/** TextPacket 在 1.26.52.3 上的偏移（BedrockTools，MIT）。 */
constexpr std::size_t kTextPacketBody = 0x58;
constexpr std::size_t kTextPacketVariant = 0x90;
constexpr std::size_t kTextAuthorMessage = 0x78;
constexpr std::size_t kTextMessageOnly = 0x60;

// GuiMessage 结构偏移（来自 BedrockTools UI.hpp，MIT）

/**
 * GuiData::addMessage 的 detour：抓取游戏反馈文本。
 *
 * 命令的成功/失败提示都经这里显示，是捕获结果最可靠的点。
 */
/** 可读内存区间，来自 /proc/self/maps。 */
struct MemRange {
    std::uintptr_t start;
    std::uintptr_t end;
};

std::vector<MemRange> gReadableRanges;
std::once_flag gRangesOnce;

/** 解析 /proc/self/maps，收集可读区间。 */
void loadReadableRanges() {
    std::ifstream maps("/proc/self/maps");
    if (!maps)
        return;
    std::string line;
    while (std::getline(maps, line)) {
        unsigned long start = 0;
        unsigned long end = 0;
        char perms[8] = {};
        if (std::sscanf(line.c_str(), "%lx-%lx %7s", &start, &end, perms) != 3)
            continue;
        if (perms[0] != 'r')
            continue;
        gReadableRanges.push_back(
            {static_cast<std::uintptr_t>(start), static_cast<std::uintptr_t>(end)});
    }
}

/**
 * 判断 [addr, addr+len) 是否完整落在可读区间内。
 *
 * 这是避免段错误的关键：只有确认可读才解引用。
 */
bool isReadable(std::uintptr_t addr, std::size_t len) {
    std::call_once(gRangesOnce, loadReadableRanges);
    // 掩掉 arm64 TBI 标记位
    addr &= 0x00FFFFFFFFFFFFFFULL;
    if (addr == 0)
        return false;
    for (const auto &range : gReadableRanges) {
        if (addr >= range.start && addr + len <= range.end)
            return true;
    }
    return false;
}

/**
 * 按 libc++ ALTERNATE string layout 读出一个 std::string（带指针校验）。
 *
 * 实测确认（1.26.52.3 handleText 反汇编 0x9ed1ffc/0x9ed2000）：
 *   短串 bit0 == 0，长度 = byte0 >> 1，数据从 +1
 *   长串 bit0 == 1，+8 = 长度，+16 = 指针
 *
 * 注意：指针带 arm64 TBI 标记（高 8 位），必须先掩掉再校验与解引用。
 */
bool readLibcxxStringAt(std::uintptr_t base, std::string &out) {
    if (!isReadable(base, 24))
        return false;
    const auto *raw = reinterpret_cast<const unsigned char *>(base);
    const unsigned char b0 = raw[0];

    if ((b0 & 1) == 0) {
        const std::size_t len = b0 >> 1;
        if (len == 0 || len > 22)
            return false;
        out.assign(reinterpret_cast<const char *>(raw + 1), len);
        return true;
    }

    std::size_t size = 0;
    std::uintptr_t ptr = 0;
    std::memcpy(&size, raw + 8, sizeof(size));
    std::memcpy(&ptr, raw + 16, sizeof(ptr));
    ptr &= 0x00FFFFFFFFFFFFFFULL; // 掩掉 TBI

    if (size == 0 || size > 4096)
        return false;
    if (!isReadable(ptr, size))
        return false;
    out.assign(reinterpret_cast<const char *>(ptr), size);
    return true;
}

/**
 * ClientNetworkHandler::handleText 的 detour。
 *
 * 游戏收到的每条文本消息（含命令反馈）都经过这里。
 * 参数顺序经反汇编确认：x0 = handler，x1 = source，x2 = packet。
 */
void handleTextDetour(void *handler, void *source, void *packet) {
    if (packet != nullptr) {
        const auto base = reinterpret_cast<std::uintptr_t>(packet) + kTextPacketBody;
        if (isReadable(base, 0x100)) {
            std::uint32_t variant = 0;
            std::memcpy(&variant, reinterpret_cast<const void *>(base + kTextPacketVariant),
                        sizeof(variant));

            const std::size_t msgOffset = (variant == 1) ? kTextAuthorMessage : kTextMessageOnly;

            std::string text;
            if (readLibcxxStringAt(base + msgOffset, text) && rcb::looksLikeGameText(text)) {
                rcb::recordGameMessage(text, rcb::MessageSource::HandleText);
            }
        }
    }
    if (gOriginalHandleText != nullptr) {
        gOriginalHandleText(handler, source, packet);
    }
}

/**
 * GuiData::addMessage 的 detour。
 *
 * 只做两件事：记录 GuiData 指针、扫描消息里的文本。
 * 所有指针解引用都先经 /proc/self/maps 校验，绝不会因野指针崩溃。
 */
void addMessageDetour(void *guiData, void *message, int context) {
    if (guiData != nullptr) {
        rcb::setGuiDataPointer(reinterpret_cast<std::uintptr_t>(guiData));
    }

    if (message != nullptr) {
        // GuiMessage 布局（由 0x960d294 的复制模式实测确认）：
        //   +0x08 / +0x20 / +0x40 / 0x58 / 0x70 / 0x88 是字符串
        // 取第一个能解出**可信文本**的字段。
        //
        // 为什么不能只看"能解出字符串"：试探偏移时会撞上非字符串字段，
        // 把 ART 堆指针当成 libc++ 短串解码。实测踩坑（2026-12-04 崩溃）：
        //   字段内容是 0xb400007d89131b08
        //   byte0 = 0x08 → bit0=0 → 短串 → 长度 = 0x08>>1 = 4 → 取 raw[1..4]
        //   得到 1b 13 89 7d —— 恰好是指针自己的高字节，纯垃圾。
        // 这段垃圾进 JSON 后序列化抛 type_error.316，直接崩掉整个游戏进程。
        // 所以这里用 looksLikeGameText 过滤：合法 UTF-8 + 无控制字符。
        const auto base = reinterpret_cast<std::uintptr_t>(message);
        for (const std::size_t off : {0x08UL, 0x20UL, 0x40UL, 0x58UL, 0x70UL, 0x88UL}) {
            std::string text;
            if (readLibcxxStringAt(base + off, text) && rcb::looksLikeGameText(text)) {
                rcb::recordGameMessage(text, rcb::MessageSource::GuiDataAddMessage);
                break;
            }
        }
    }

    if (gOriginalAddMessage != nullptr) {
        gOriginalAddMessage(guiData, message, context);
    }
}

/**
 * getLocalPlayer 的 detour。
 *
 * 第一个参数是 ClientInstance*，返回值是 LocalPlayer*。
 * 每次调用都更新缓存，这样玩家切换世界、重生后指针自动刷新。
 */
void *getLocalPlayerDetour(void *clientInstance) {
    // 借这个高频回调在主线程泵命令。
    // pumpCommands 内部只做造包+发包，不等待、不睡眠，耗时在微秒级，
    // 不会阻塞游戏主线程。
    rcb::pumpCommands();

    void *player = nullptr;
    if (gOriginalGetLocalPlayer != nullptr) {
        player = gOriginalGetLocalPlayer(clientInstance);
    }

    if (clientInstance != nullptr) {
        // 首次捕获时打一条日志，便于在设备上确认 hook 是否工作
        if (gClientInstance.load(std::memory_order_acquire) == nullptr) {
            rcb::logInfo(fmt::format("首次捕获客户端实例：{:#x}",
                                     reinterpret_cast<std::uintptr_t>(clientInstance)));
        }
        gClientInstance.store(clientInstance, std::memory_order_release);
    }
    // 只在非空时更新玩家，避免离开世界时把有效指针清掉后
    // 短暂的空窗期被命令路径误判
    if (player != nullptr) {
        if (gLocalPlayer.load(std::memory_order_acquire) == nullptr) {
            rcb::logInfo(fmt::format("首次捕获本地玩家：{:#x}（已进入世界）",
                                     reinterpret_cast<std::uintptr_t>(player)));
        }
        gLocalPlayer.store(player, std::memory_order_release);
    }

    return player;
}

} // namespace

bool startClientCapture(const Targets &targets) {
    if (gHook.installed()) {
        rcb::logDebug(fmt::format("客户端实例捕获已安装，跳过"));
        return true;
    }

    if (targets.getLocalPlayer == 0) {
        rcb::logError(fmt::format("getLocalPlayer 未定位，无法捕获客户端实例"));
        return false;
    }

    gHook = pl::memory::HookHandle(reinterpret_cast<void *>(targets.getLocalPlayer),
                                   reinterpret_cast<void *>(&getLocalPlayerDetour),
                                   reinterpret_cast<void **>(&gOriginalGetLocalPlayer));

    if (!gHook.installed()) {
        rcb::logError(fmt::format("安装 getLocalPlayer hook 失败"));
        return false;
    }

    rcb::logInfo(fmt::format("已安装 getLocalPlayer hook，开始捕获客户端实例"));

    // 安装 GuiData::addMessage hook：捕获真实的 GuiData 指针与游戏消息文本。
    // 这是拿到命令执行结果最可靠的途径——游戏每次往聊天栏推消息都会经过这里。
    if (targets.guiDataAddMessage != 0) {
        gMessageHook = pl::memory::HookHandle(reinterpret_cast<void *>(targets.guiDataAddMessage),
                                              reinterpret_cast<void *>(&addMessageDetour),
                                              reinterpret_cast<void **>(&gOriginalAddMessage));
        if (gMessageHook.installed()) {
            rcb::logInfo(fmt::format("已安装 GuiData::addMessage hook，可捕获命令结果"));
        } else {
            rcb::logError(fmt::format("安装 GuiData::addMessage hook 失败"));
        }
    } else {
        rcb::logError(fmt::format("guiDataAddMessage 未定位，无法捕获命令结果"));
    }
    // 安装 ClientNetworkHandler::handleText hook：游戏收到的所有文本
    // （含命令反馈）都经过这里，是比 GuiData 更可靠的捕获点。
    // 地址由 GameAccess 的批量扫描一并解析，这里不再单独扫一遍全段。
    const auto handleTextAddr = targets.handleText;
    if (handleTextAddr != 0) {
        gTextHook = pl::memory::HookHandle(reinterpret_cast<void *>(handleTextAddr),
                                           reinterpret_cast<void *>(&handleTextDetour),
                                           reinterpret_cast<void **>(&gOriginalHandleText));
        if (gTextHook.installed()) {
            rcb::logInfo(fmt::format("已安装 handleText hook，可捕获游戏消息"));
        } else {
            rcb::logError(fmt::format("安装 handleText hook 失败"));
        }
    } else {
        rcb::logError(fmt::format("handleText 签名未命中"));
    }

    return true;
}

void stopClientCapture() {
    if (gTextHook.installed())
        gTextHook.reset();
    if (gMessageHook.installed())
        gMessageHook.reset();
    if (gHook.installed())
        gHook.reset();

    // 缓存指针必须无条件清零，不能跟着「钩子是否装上」走。
    // 否则 getLocalPlayer 钩子没装成、但消息钩子装成的情况下，
    // gLocalPlayer 会继续指向已销毁世界的对象，playerReady() 仍返回 true，
    // /command 就会拿野指针去执行命令。
    gClientInstance.store(nullptr, std::memory_order_release);
    gLocalPlayer.store(nullptr, std::memory_order_release);
    // gGuiData 同样必须失效。
    //
    // 它原先只在 addMessageDetour 里 store，从不清理：跨世界切换后旧 GuiData
    // 已被释放，而 gGuiData 仍指向那块内存。上个变更把 readRecentMessages
    // 从「零调用点」变成「每条空反馈命令都调」，理论风险变成可达崩溃。
    // 放在这里而不是别处：stopClientCapture 是捕获生命周期的唯一收口点，
    // 三个缓存指针在同一处失效，不会出现「清了这个忘了那个」。
    rcb::setGuiDataPointer(0);

    rcb::logInfo("已卸载客户端实例捕获");
}

void *currentClientInstance() {
    return gClientInstance.load(std::memory_order_acquire);
}

void *currentLocalPlayer() {
    return gLocalPlayer.load(std::memory_order_acquire);
}

bool clientReady() {
    return currentClientInstance() != nullptr;
}

bool playerReady() {
    return currentLocalPlayer() != nullptr;
}

} // namespace rcb::game
