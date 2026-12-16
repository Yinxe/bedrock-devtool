#include "GameAccess.h"

#include "Log.h"
#include "VersionAdapter.h"

#include <fmt/format.h>
#include <pl/memory/Signature.hpp>
#include <pl/memory/Vtable.hpp>

#include <cstdio>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

namespace rcb::game {
namespace {

constexpr std::string_view kModule = "libminecraftpe.so";

/** 一个内存映射区间。 */
struct Region {
    std::uintptr_t start = 0;
    std::uintptr_t end = 0;
    bool executable = false;
};

/**
 * 从 /proc/self/maps 读取游戏库的内存区间。
 *
 * 只收集 libminecraftpe.so 的映射，用于：
 *   1. 取得可执行段范围，校验定位结果
 *   2. 判断游戏库是否已加载（mod 的 load 阶段可能还没加载）
 */
std::vector<Region> readModuleRegions() {
    std::vector<Region> regions;
    std::ifstream maps("/proc/self/maps");
    if (!maps) {
        rcb::logError(fmt::format("无法读取 /proc/self/maps"));
        return regions;
    }

    std::string line;
    while (std::getline(maps, line)) {
        if (line.find(kModule) == std::string::npos)
            continue;

        Region region;
        unsigned long start = 0;
        unsigned long end = 0;
        char perms[8] = {};
        // 行格式：<start>-<end> <perms> <offset> <dev> <inode> <path>
        if (std::sscanf(line.c_str(), "%lx-%lx %7s", &start, &end, perms) != 3)
            continue;

        region.start = static_cast<std::uintptr_t>(start);
        region.end = static_cast<std::uintptr_t>(end);
        region.executable = perms[2] == 'x';
        regions.push_back(region);
    }
    return regions;
}

/** 按 RTTI 类型信息 + 虚表槽位定位，失败返回 0。 */
std::uintptr_t byVtable(std::string_view typeInfoName, std::size_t slot) {
    const auto address = pl::memory::resolveVtableFunction(typeInfoName, slot, kModule);
    if (address == 0) {
        rcb::logDebug(fmt::format("RTTI 定位失败：{} slot {}", typeInfoName, slot));
    }
    return address;
}

/**
 * 按字节特征批量定位。
 *
 * 单条接口 resolveSignature 每条都要遍历整个可执行段，逐条调用会成倍
 * 放大耗时（2026-12-04 真机 ANR 的根因）。这里统一走批量接口：
 * 所有模式编译成一组，只遍历一遍。
 *
 * @param requests 特征与输出槽位；slot 为 0 表示未命中
 */
struct SigRequest {
    const char *label;
    std::string_view signature;
    std::uintptr_t *slot;
};

void resolveBySignatures(std::vector<SigRequest> &requests) {
    if (requests.empty())
        return;

    std::vector<std::string> signatures;
    signatures.reserve(requests.size());
    for (const auto &request : requests)
        signatures.emplace_back(request.signature);

    const auto found = pl::memory::resolveSignatures(signatures, kModule);
    for (const auto &request : requests) {
        const auto it = found.find(std::string(request.signature));
        *request.slot = (it == found.end()) ? 0 : it->second;
        if (*request.slot == 0) {
            rcb::logDebug(fmt::format("签名定位失败：{}", request.label));
        }
    }
}

} // namespace

bool isValidCodeAddress(const Targets &targets, std::uintptr_t address) {
    if (address == 0)
        return false;
    if (targets.textStart == 0 || targets.textEnd == 0)
        return false;
    return address >= targets.textStart && address < targets.textEnd;
}

bool hasTypeInfo(std::string_view name) {
    // 通过解析游戏库 .rodata 里的 typeinfo name 判断，代价较高，
    // 这里简化为尝试解析虚表槽 0（析构函数），非 0 即视为类型信息可见。
    return pl::memory::resolveVtableFunction(name, 0, kModule) != 0;
}

bool resolveAll(Targets &out) {
    out = Targets{};

    const auto regions = readModuleRegions();
    if (regions.empty()) {
        rcb::logError(fmt::format("游戏库 {} 未加载，无法定位内部对象", kModule));
        return false;
    }

    // 取可执行段范围（可能有多段，取最小起点与最大终点）
    for (const auto &region : regions) {
        if (!region.executable)
            continue;
        if (out.textStart == 0 || region.start < out.textStart)
            out.textStart = region.start;
        if (region.end > out.textEnd)
            out.textEnd = region.end;
    }
    rcb::logInfo(fmt::format("游戏库已加载，可执行段 {:#x}-{:#x}（{} 个映射）", out.textStart,
                             out.textEnd, regions.size()));

    // ---- 1. 收集全部字节特征，合并成一次批量扫描 ----
    //
    // 为什么必须批量：preloader 的 resolveSignature 是单条接口，每条都要
    // 遍历整个可执行段（约 196 MB）。逐条调用会成倍放大耗时——2026-12-04
    // 真机 ANR 就是 7 条各自扫描导致的（崩溃栈顶为
    // pl::memory::resolveSignatures，主线程阻塞 4 秒以上）。
    // 批量接口把所有模式编译成一组，只遍历一遍。
    std::vector<SigRequest> requests;
    // 预留容量：slot 指向 out 的成员，vector 扩容不影响它，但省一次重分配。
    requests.reserve(8);

    requests.push_back(
        {"ClientInstanceGetPacketSender",
         "? ? ? F9 C0 03 5F D6 ? ? ? F9 ? ? ? F9 ? ? ? F9 20 00 1F D6 ? ? ? F9 ? ? ? "
         "F9 ? ? ? F9 20 00 1F D6 ? ? ? A9",
         &out.getPacketSender});
    requests.push_back(
        {"MinecraftPacketsCreatePacket",
         "? ? ? 71 ? ? ? 54 E9 03 00 2A ? ? ? ? ? ? ? 91 ? ? ? ? ? ? ? 78 6B 09 0C 8B",
         &out.createPacket});
    requests.push_back({"ClientInstanceGetLocalPlayer",
                        "? ? ? D1 ? ? ? A9 ? ? ? F9 ? ? ? 91 53 D0 3B D5 E8 03 00 AA "
                        "? ? ? 91 ? ? ? F9 ? ? ? 91 ? ? "
                        "? F8 ? ? ? ? ? ? ? 91 ? ? ? ? ? ? ? 36 ? ? ? 91 ? ? ? 52 ? ? "
                        "? ? ? ? ? ? E0 03 1F AA ? ? ? "
                        "F9 ? ? ? F8 1F 01 09 EB ? ? ? 54 ? ? ? A9 ? ? ? F9 ? ? ? 91 "
                        "C0 03 5F D6 ? ? ? ? C0 03 5F D6",
                        &out.getLocalPlayer});
    requests.push_back({"GuiDataAddMessage",
                        "? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 FD 03 00 91 ? ? ? A9 F4 03 02 2A "
                        "F3 03 00 AA 1F 01 09 EB",
                        &out.guiDataAddMessage});
    // handleText 原本在 ClientInstance 里单独扫描，现并入同一批：
    // 少一次全段遍历，也避免启用阶段重复扫描。
    // 签名必须与原先那份逐字节一致，否则定位会静默失败。
    requests.push_back(
        {"ClientNetworkHandlerHandleText",
         "? ? ? D1 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? 91 57 D0 3B D5 F4 03 00 "
         "AA ? ? ? 91 ? ? ? F9 F3 03 02 AA ? ? ? F8 ? ? ? ? ? ? ? 12",
         &out.handleText});

    // ---- 2. 内容日志入口：RTTI + 虚表定位（不走签名扫描），并收集解码函数特征 ----
    // 遍历版本适配条目：定位成功即视为该版本匹配；全部失败则明确拒绝，
    // 绝不回退到猜测的地址（见 game-internal-access 的「明确拒绝」）。
    {
        std::size_t adapterCount = 0;
        const auto *adapters = contentLogAdapters(adapterCount);
        for (std::size_t i = 0; i < adapterCount; ++i) {
            const auto &adapter = adapters[i];
            const auto entry = byVtable(adapter.typeName, adapter.logSlot);
            if (entry == 0) {
                rcb::logWarn(fmt::format("内容日志适配条目未命中：类型 {} 槽位 {}（适用 {}）",
                                         adapter.typeName, adapter.logSlot, adapter.gameVersions));
                continue;
            }

            out.contentLogEntry = entry;
            out.contentLogMaxLevel = adapter.maxLevel;
            out.contentLogMaxArea = adapter.maxArea;
            // 两个解码函数是可选增强：定位失败时降级为数字形式，
            // 不影响日志落盘本身。特征并入上面的批量扫描。
            if (!adapter.levelNameSignature.empty()) {
                requests.push_back(
                    {"ContentLogLevelName", adapter.levelNameSignature, &out.contentLogLevelName});
            }
            if (!adapter.areaNameSignature.empty()) {
                requests.push_back(
                    {"ContentLogAreaName", adapter.areaNameSignature, &out.contentLogAreaName});
            }
            rcb::logInfo(fmt::format("内容日志适配条目已命中：{} 槽位 {}（适用 {}）",
                                     adapter.typeName, adapter.logSlot, adapter.gameVersions));
            break;
        }
        if (out.contentLogEntry == 0) {
            rcb::logWarn("没有可用的内容日志适配条目：实时日志功能不可用，游戏照常运行");
        }
    }

    // ---- 3. 一次批量扫描解析全部特征 ----
    resolveBySignatures(requests);

    // sendToServer 用 RTTI + vtable 槽位定位（比字节签名稳定）。
    // 实测 1.26.52.3：LoopbackPacketSender vtable 槽位 5 = sendToServer。
    out.sendToServer = byVtable("20LoopbackPacketSender", 5);

    // ---- 5. 校验 ----
    struct Item {
        const char *name;
        // 指向 out 的成员：校验失败时要能把它清零，
        // 否则非法地址会被上层当函数指针调用。
        std::uintptr_t *slot;
        bool required;
    };
    const Item items[] = {
        {"getPacketSender", &out.getPacketSender, true},
        {"createPacket", &out.createPacket, true},
        {"sendToServer", &out.sendToServer, true},
        {"getLocalPlayer", &out.getLocalPlayer, true},
        {"guiDataAddMessage", &out.guiDataAddMessage, false},
        {"handleText", &out.handleText, false},
        {"contentLogEntry", &out.contentLogEntry, false},
        {"contentLogLevelName", &out.contentLogLevelName, false},
        {"contentLogAreaName", &out.contentLogAreaName, false},
    };

    bool allRequiredOk = true;
    for (const auto &item : items) {
        const bool valid = isValidCodeAddress(out, *item.slot);
        if (valid) {
            rcb::logInfo(fmt::format("定位成功：{} = {:#x}", item.name, *item.slot));
        } else {
            // 校验失败必须清零，不能只记日志。
            // 否则非法地址会被上层当作有效函数指针调用（解码函数在写入
            // 线程里被直接调用、日志入口会被装成 detour 目标），直接崩溃。
            *item.slot = 0;
            if (item.required) {
                rcb::logError(fmt::format("定位失败：{}（必需）", item.name));
                allRequiredOk = false;
            } else {
                rcb::logWarn(fmt::format("定位失败：{}（可选，相关功能不可用）", item.name));
            }
        }
    }

    if (!allRequiredOk) {
        rcb::logError(fmt::format("关键目标未全部定位，命令功能不可用"));
    }
    return allRequiredOk;
}

} // namespace rcb::game
