#include "GameLog.h"

#include "Log.h"

#include <pl/memory/Hook.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <cerrno>

#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace rcb::game {
namespace {

/** 内容日志入口的原始签名：void (this, area, level, msg)。 */
using ContentLogEntryFn = void (*)(void *, int, int, const char *);
/** 级别名解码：const char* (level)。 */
using NameFn = const char *(*)(int);

/**
 * 日志目录。
 *
 * 与游戏原生内容日志同目录，便于一次列目录就同时看到两类日志。
 * 换设备时需同步修改 FileLog.cpp 中的启动器根路径。
 */
constexpr const char *kLogDir =
    "/sdcard/Android/media/org.levimc.launcher/minecraft/_shared/external/games/com.mojang/logs";

/** 本功能产生的文件名前缀。清理只认这个前缀，绝不碰原生日志。 */
constexpr const char *kFilePrefix = "RealtimeGameLog-";

/** 保留的会话日志份数。 */
constexpr std::size_t kKeepFiles = 5;

/** 单条消息的最大长度，超出截断，避免异常长消息撑爆队列。 */
constexpr std::size_t kMaxMessageBytes = 8192;

/**
 * 队列容量上限。
 *
 * 满了就丢弃并计数，而不是无限增长——日志刷屏时宁可丢也不撑爆内存。
 * 丢弃数量会写进文件，读取方能看到缺口。
 */
constexpr std::size_t kQueueCapacity = 4096;

/** 一条待写入的日志。 */
struct PendingLog {
    std::string message;
    int area = 0;
    int level = 0;
    std::time_t when = 0;
};

// ---- 钩子状态 ----
/**
 * 原函数指针。
 *
 * 用原子类型：detour 在游戏各线程读取，主线程在停止流程里写。
 * 普通指针会构成数据竞争（UB），实测风险是 detour 读到撕裂/过期值后
 * 跳到已释放的 trampoline，直接崩游戏进程。
 */
/**
 * 交给 preloader 的原函数槽位。
 *
 * 必须是文件级静态变量：hook() 会把这个指针存进钩子链，之后每次
 * rebuildChain 都往它写原函数地址。传局部变量地址会让这些写入落在
 * 已销毁的栈帧上，原函数指针变成垃圾值，游戏自身的日志被静默丢弃
 * （2026-12-04 实测：ContentLog 缺了 6 条 FP_TEST）。
 *
 * detour 直接读这个槽位而不是另存一份副本：链在运行期可能被
 * rebuild（其他 mod 钩同一函数时），副本会过期。
 */
void *gOriginalEntrySlot = nullptr;
pl::memory::HookHandle gHook;

/**
 * detour 是否已进入。
 *
 * 卸载钩子时若 detour 正在执行，直接销毁钩子会让它返回后跳到已失效的
 * trampoline 上。这里用计数配合「卸载后等待在途调用退出」把窗口关掉。
 */
std::atomic<int> gInFlight{0};

// ---- 写入状态 ----
std::mutex gQueueMutex;
std::condition_variable gQueueCv;
std::deque<PendingLog> gQueue;
std::atomic<bool> gRunning{false};
std::atomic<std::uint64_t> gDropped{0};
std::thread gWriter;
FILE *gFile = nullptr;
std::mutex gFileMutex;

// ---- 解码函数（安装后不变）----
NameFn gLevelName = nullptr;
NameFn gAreaName = nullptr;
int gMaxLevel = 0;
int gMaxArea = 0;

std::string gLogPath;

/**
 * 取区域名。
 *
 * 解码函数定位失败时降级为数字形式，而不是放弃落盘。
 * 越界下标按游戏自身的行为处理：游戏在越界时返回 unknown，这里同样兜底。
 */
std::string areaName(int area) {
    if (gAreaName != nullptr && area >= 0 && area <= gMaxArea) {
        const char *name = gAreaName(area);
        if (name != nullptr && name[0] != '\0')
            return name;
    }
    return "area" + std::to_string(area);
}

/** 取级别名。降级策略同 areaName。 */
std::string levelName(int level) {
    if (gLevelName != nullptr && level >= 0 && level <= gMaxLevel) {
        const char *name = gLevelName(level);
        if (name != nullptr && name[0] != '\0')
            return name;
    }
    return "level" + std::to_string(level);
}

/**
 * 把时间格式化为 HH:MM:SS。
 *
 * localtime_r 失败时不能输出 tm 里的全零——那会写成 00:00:00，
 * 看起来像合法时间，排查时会误导。用显式占位符代替。
 */
std::string formatClock(std::time_t when) {
    std::tm tm{};
    if (localtime_r(&when, &tm) == nullptr)
        return "--:--:--";
    char buf[16] = {};
    std::snprintf(buf, sizeof(buf), "%02d:%02d:%02d", tm.tm_hour, tm.tm_min, tm.tm_sec);
    return buf;
}

/** 把时间格式化为文件名用的 YYYY-MM-DD_HH-MM-SS。失败时用占位符。 */
std::string formatStamp(std::time_t when) {
    std::tm tm{};
    if (localtime_r(&when, &tm) == nullptr)
        return "unknown-time";
    char buf[32] = {};
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02d_%02d-%02d-%02d", tm.tm_year + 1900,
                  tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec);
    return buf;
}

/**
 * 清理超出保留份数的旧会话日志。
 *
 * 只处理以 kFilePrefix 开头、以 .txt 结尾的文件。目录里还有游戏原生的
 * ContentLog*.txt 与本模组的 bedrock-devtool*.log，都不能碰。
 *
 * 按修改时间排序而不是文件名：同一秒内启动多次时文件名带序号后缀
 * （如 ...-1204-211502-1.txt），字典序会把 -1 排在无后缀之前，
 * 与真实创建顺序相反。修改时间才是可靠依据。
 */
void pruneOldFiles() {
    DIR *dir = opendir(kLogDir);
    if (dir == nullptr)
        return;

    struct Entry {
        std::string name;
        std::time_t mtime = 0;
    };
    std::vector<Entry> entries;

    // 当前会话文件必须无条件保留，不能被算进待删集合。
    const std::string currentName = gLogPath.substr(gLogPath.find_last_of('/') + 1);

    while (dirent *entry = readdir(dir)) {
        const std::string name = entry->d_name;
        if (name.size() <= std::strlen(kFilePrefix))
            continue;
        if (name.rfind(kFilePrefix, 0) != 0)
            continue;
        if (name.size() < 4 || name.compare(name.size() - 4, 4, ".txt") != 0)
            continue;
        if (name == currentName)
            continue;

        Entry item;
        item.name = name;
        const std::string full = std::string(kLogDir) + "/" + name;
        struct stat st {};
        if (::stat(full.c_str(), &st) == 0)
            item.mtime = st.st_mtime;
        entries.push_back(std::move(item));
    }
    closedir(dir);

    // 保留份数含当前文件，因此旧文件最多保留 kKeepFiles - 1 份。
    const std::size_t keepOld = kKeepFiles > 0 ? kKeepFiles - 1 : 0;
    if (entries.size() <= keepOld)
        return;

    // 旧的在前；时间相同时用名字兜底，保证顺序稳定。
    std::sort(entries.begin(), entries.end(), [](const Entry &a, const Entry &b) {
        if (a.mtime != b.mtime)
            return a.mtime < b.mtime;
        return a.name < b.name;
    });

    const std::size_t removeCount = entries.size() - keepOld;
    for (std::size_t i = 0; i < removeCount; ++i) {
        const std::string full = std::string(kLogDir) + "/" + entries[i].name;
        if (std::remove(full.c_str()) == 0) {
            rcb::logInfo("已清理旧会话日志：" + entries[i].name);
        } else {
            rcb::logWarn("清理旧会话日志失败：" + entries[i].name);
        }
    }
}

/** 创建本次会话的日志文件并写入文件头。 */
bool createSessionFile() {
    const std::time_t now = std::time(nullptr);
    const std::string stamp = formatStamp(now);

    // 同一秒内可能启动两次（快速重启）。用 "w" 会覆盖上一份会话日志，
    // 而「按会话分文件」的前提是每次启动都有独立文件。加序号直到不重名。
    //
    // 不用 fopen 的 "x" 标志：bionic 的 stdio.h 没有文档保证支持它，
    // 用 open(O_CREAT|O_EXCL) + fdopen 在两个平台上行为一致。
    gLogPath.clear();
    for (int attempt = 0; attempt < 100; ++attempt) {
        std::string candidate = std::string(kLogDir) + "/" + kFilePrefix + stamp + "-" + kBuildId;
        if (attempt > 0)
            candidate += "-" + std::to_string(attempt);
        candidate += ".txt";

        const int fd = ::open(candidate.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
        if (fd >= 0) {
            gFile = ::fdopen(fd, "w");
            if (gFile == nullptr) {
                ::close(fd);
                ::unlink(candidate.c_str());
                break;
            }
            gLogPath = std::move(candidate);
            break;
        }
        // 文件已存在则换下一个序号；其他错误（目录不可写等）直接放弃。
        if (errno != EEXIST)
            break;
    }

    if (gFile == nullptr) {
        rcb::logError("无法创建实时日志文件（目录不可写或重名过多）：" + std::string(kLogDir));
        return false;
    }

    std::string header = "=== Bedrock DevTool 实时游戏日志 ===\n";
    header += "构建标识: " + std::string(kBuildId) + "\n";
    header += "会话开始: " + formatStamp(now) + "\n";
    // 降级状态写进文件头：读取方一眼能看出区域名/级别名是否可信。
    if (gLevelName == nullptr || gAreaName == nullptr) {
        header += "降级状态: ";
        if (gLevelName == nullptr)
            header += "级别名解码不可用 ";
        if (gAreaName == nullptr)
            header += "区域名解码不可用 ";
        header += "（对应字段以数字形式记录）\n";
    } else {
        header += "降级状态: 无（区域名与级别名均为游戏原始名称）\n";
    }
    header += "说明: 本文件为游戏运行期的实时日志，逐条写入；"
              "游戏原生 ContentLog 仍会在退出时另外产生。\n\n";

    std::fwrite(header.data(), 1, header.size(), gFile);
    std::fflush(gFile);

    // 清理在创建之后执行，保证本次会话文件一定保留。
    pruneOldFiles();
    return true;
}

/** 把一批日志拼成文本写入文件。 */
void writeBatch(const std::deque<PendingLog> &batch) {
    // 拼接在锁外完成：areaName/levelName 会调用游戏函数，不应持锁等待。
    std::string out;
    out.reserve(batch.size() * 96);

    // 先报告丢弃：读取方能看到日志有缺口，而不是误以为没有日志。
    // 注意：这里不动丢弃计数，避免文件已关时计数被清零却没写出去。
    const auto dropped = gDropped.load(std::memory_order_relaxed);
    if (dropped > 0) {
        out += "=== 队列溢出，已丢弃 " + std::to_string(dropped) + " 条日志 ===\n";
    }

    for (const auto &item : batch) {
        out += formatClock(item.when);
        out += '[';
        out += areaName(item.area);
        out += "][";
        out += levelName(item.level);
        out += "]-";
        out += item.message;
        out += '\n';
    }

    std::lock_guard<std::mutex> lock(gFileMutex);
    if (gFile == nullptr)
        return;

    // 确认要写入后才清零，保证计数与落盘一致。
    if (dropped > 0)
        gDropped.fetch_sub(dropped, std::memory_order_relaxed);

    // 检查写入结果：/sdcard 可能写满、FUSE 可能断开。
    // 静默失败会让读取方以为日志到此为止，而实际是丢了。
    const std::size_t written = std::fwrite(out.data(), 1, out.size(), gFile);
    if (written != out.size() || std::fflush(gFile) != 0) {
        // 把本批条数记回丢弃计数，下一批会写出缺口标记。
        gDropped.fetch_add(batch.size(), std::memory_order_relaxed);
        // 清掉错误标志，否则后续 fwrite 会一直失败。
        std::clearerr(gFile);
    }
}

/**
 * 单批最多写多少条。
 *
 * 不设上限时队列满（4096 条）会一次拼出约 32 MB 再 fwrite，
 * 慢速 FUSE 上可能几十到几百毫秒；而 disable 在主线程 join 写入线程，
 * 会直接卡帧。分批后每批都短，主线程最多等一批。
 */
constexpr std::size_t kBatchLimit = 256;

/** 写入线程：批量取队列、写文件。 */
void writerLoop() {
    while (true) {
        std::deque<PendingLog> batch;
        {
            std::unique_lock<std::mutex> lock(gQueueMutex);
            gQueueCv.wait_for(lock, std::chrono::milliseconds(200), [] {
                return !gQueue.empty() || !gRunning.load(std::memory_order_acquire);
            });
            if (!gRunning.load(std::memory_order_acquire) && gQueue.empty())
                break;
            // 每批限流：一次只取 kBatchLimit 条。
            while (!gQueue.empty() && batch.size() < kBatchLimit) {
                batch.push_back(std::move(gQueue.front()));
                gQueue.pop_front();
            }
        }
        if (!batch.empty())
            writeBatch(batch);
    }

    // 退出前把残留写完，避免关闭时丢尾。
    while (true) {
        std::deque<PendingLog> rest;
        {
            std::lock_guard<std::mutex> lock(gQueueMutex);
            while (!gQueue.empty() && rest.size() < kBatchLimit) {
                rest.push_back(std::move(gQueue.front()));
                gQueue.pop_front();
            }
        }
        if (rest.empty())
            break;
        writeBatch(rest);
    }
}

/**
 * 内容日志入口的 detour。
 *
 * 只做两件事：把消息复制进队列、原样调用原函数。
 * 这里绝不做文件 IO——/sdcard 是 FUSE 挂载，一次写入可能几十毫秒，
 * 会直接拖慢游戏主线程。
 */
void contentLogDetour(void *self, int area, int level, const char *msg) {
    // 记录在途调用：卸载钩子时要等这些调用退出，避免 trampoline 被提前释放。
    gInFlight.fetch_add(1, std::memory_order_acq_rel);

    if (msg != nullptr && gRunning.load(std::memory_order_acquire)) {
        // strlen 与字符串构造都在锁外完成：日志刷屏时多条游戏线程会
        // 同时进这里，持锁做 strlen（无长度上界）与 8 KB 堆分配会让
        // 它们排队等锁，可能拖住主线程。
        std::size_t len = std::strlen(msg);
        if (len > kMaxMessageBytes) {
            len = kMaxMessageBytes;
            // 按字节截断可能切在多字节字符中间，落盘后出现非法 UTF-8，
            // 读取方按行解析或转 JSON 会出错。回退到字符边界。
            while (len > 0 && (static_cast<unsigned char>(msg[len]) & 0xC0) == 0x80) {
                --len;
            }
        }

        PendingLog item;
        item.message.assign(msg, len);
        item.area = area;
        item.level = level;
        item.when = std::time(nullptr);

        bool pushed = false;
        {
            std::lock_guard<std::mutex> lock(gQueueMutex);
            if (gQueue.size() < kQueueCapacity) {
                gQueue.push_back(std::move(item));
                pushed = true;
            }
        }
        if (pushed) {
            gQueueCv.notify_one();
        } else {
            gDropped.fetch_add(1, std::memory_order_relaxed);
        }
    }

    // 原样放行：游戏自身的日志文件必须照常产生。
    // 直接读槽位并只取一次，避免两次读之间被改写。
    const auto original = reinterpret_cast<ContentLogEntryFn>(gOriginalEntrySlot);
    if (original != nullptr) {
        original(self, area, level, msg);
    }

    gInFlight.fetch_sub(1, std::memory_order_acq_rel);
}

} // namespace

GameLogStart startGameLog(unsigned long contentLogEntry, unsigned long levelNameFn,
                          unsigned long areaNameFn, int maxLevel, int maxArea) {
    if (gRunning.load(std::memory_order_acquire)) {
        rcb::logDebug("实时日志已在运行，跳过");
        return GameLogStart::Running;
    }

    if (contentLogEntry == 0) {
        rcb::logWarn("内容日志入口未定位，实时日志不可用（游戏照常运行）");
        return GameLogStart::Unavailable;
    }

    gLevelName = reinterpret_cast<NameFn>(levelNameFn);
    gAreaName = reinterpret_cast<NameFn>(areaNameFn);
    gMaxLevel = maxLevel;
    gMaxArea = maxArea;

    // 清掉上一次会话可能残留的队列与丢弃计数。
    // stop 时已经通过 gRunning 拦新入队，但已进入 detour 的调用仍可能
    // 在 writer 退出后 push 一条；不清理会让旧会话的日志（带旧时间戳）
    // 写进新会话文件，排查时被误当成本次启动的内容。
    {
        std::lock_guard<std::mutex> lock(gQueueMutex);
        gQueue.clear();
        gDropped.store(0, std::memory_order_relaxed);
    }

    // 先装钩子：装不上就不创建文件，避免留下看起来正常但始终为空的文件。
    //
    // 注意 original 指针的生命周期：preloader 的 hook() 会把该指针存进
    // 钩子链，之后每次 rebuildChain 都通过它写入原函数地址。
    // 因此绝不能传局部变量的地址——函数返回后栈帧失效，后续写入会落在
    // 已销毁的内存上，gOriginalEntry 拿到的就是垃圾值，游戏自身的日志
    // 会被静默丢弃（2026-12-04 实测：ContentLog 缺了 6 条 FP_TEST）。
    // 用文件级静态变量，生命周期覆盖整个进程。
    gHook = pl::memory::HookHandle(reinterpret_cast<void *>(contentLogEntry),
                                   reinterpret_cast<void *>(&contentLogDetour),
                                   reinterpret_cast<void **>(&gOriginalEntrySlot));
    if (!gHook.installed()) {
        rcb::logError("安装内容日志钩子失败，实时日志不可用（游戏照常运行）");
        gOriginalEntrySlot = nullptr;
        return GameLogStart::Unavailable;
    }

    if (!createSessionFile()) {
        // 与 stopGameLog 同样的顺序：先等在途调用退出再卸钩子，
        // 否则 detour 返回时会跳进已释放的 trampoline。
        for (int i = 0; i < 100000 && gInFlight.load(std::memory_order_acquire) > 0; ++i) {
            std::this_thread::yield();
        }
        gHook.reset();
        gOriginalEntrySlot = nullptr;
        return GameLogStart::Unavailable;
    }

    // 先把 gRunning 置 true 再起线程：writerLoop 的退出条件依赖它。
    // 但线程构造可能抛 std::system_error（资源耗尽），那样会留下
    // 「gRunning=true 却无人消费」的状态——之后所有重试都会在入口
    // 直接返回 Running，队列只进不出。所以这里捕获并完整回滚。
    gRunning.store(true, std::memory_order_release);
    try {
        // join 过的 thread 其 joinable() 为 false，这里可直接赋值新线程。
        gWriter = std::thread(writerLoop);
    } catch (const std::exception &ex) {
        rcb::logError(fmt::format("创建日志写入线程失败：{}", ex.what()));
        gRunning.store(false, std::memory_order_release);
        {
            std::lock_guard<std::mutex> lock(gFileMutex);
            if (gFile != nullptr) {
                std::fclose(gFile);
                gFile = nullptr;
            }
        }
        // 与 stopGameLog 相同：等在途调用退出后再卸钩子，避免 trampoline 竞态。
        for (int i = 0; i < 100000 && gInFlight.load(std::memory_order_acquire) > 0; ++i) {
            std::this_thread::yield();
        }
        gHook.reset();
        gOriginalEntrySlot = nullptr;
        return GameLogStart::Unavailable;
    }

    rcb::logInfo("实时日志已启动：" + gLogPath);
    return GameLogStart::Running;
}

void stopGameLog() {
    // 即使未运行也要走完卸载：启动到一半失败时钩子可能已装上。
    const bool wasRunning = gRunning.exchange(false, std::memory_order_acq_rel);

    // 卸载顺序（preloader 的 unhook 不等待在途调用，必须自己处理）：
    //
    //   unhook 只把 detour 从链上摘掉、再 GlossHookReplaceNewFunc 改跳转；
    //   链变空时 HookData 析构会 GlossHookDelete 释放 trampoline。
    //   已经在执行的 detour 返回时会跳到这块已释放的内存 —— 直接崩溃。
    //
    // 所以：先让 detour 变成「纯放行」（gRunning 已置 false，入队分支跳过），
    // 再等在途调用归零，最后才 reset。
    //
    // 等待不会无限循环：gRunning 为 false 后 detour 内不再有入队与文件操作，
    // 只剩一次函数调用，耗时在微秒级。
    if (gHook.installed()) {
        for (int i = 0; i < 100000 && gInFlight.load(std::memory_order_acquire) > 0; ++i) {
            std::this_thread::yield();
        }
        // 超时也继续卸载：卡在这里会让游戏无法退出，比极小概率的竞态更糟。
        gHook.reset();
    }

    // 不置空 gOriginalEntrySlot：钩子已卸载，不会再有调用进入 detour。
    // 保留它反而更安全——极端时序下若有残留调用，仍能正确放行原函数，
    // 不会丢掉游戏自身的日志。

    if (!wasRunning)
        return;

    gQueueCv.notify_all();
    if (gWriter.joinable())
        gWriter.join();

    {
        std::lock_guard<std::mutex> lock(gFileMutex);
        if (gFile != nullptr) {
            std::fclose(gFile);
            gFile = nullptr;
        }
    }

    rcb::logInfo("实时日志已停止：" + gLogPath);
}

} // namespace rcb::game
