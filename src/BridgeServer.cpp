#include "BridgeServer.h"

#include "ClientInstance.h"
#include "CommandSender.h"
#include "FileLog.h"
#include "JsonUtil.h"
#include "Log.h"
#include "MessageDedup.h"
#include "NativeModAccess.h"
#include "Utf8.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <exception>
#include <mutex>
#include <queue>
#include <string>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

namespace rcb {
namespace {

using json = nlohmann::json;

/** 单条待执行命令。 */
struct PendingCommand {
    std::string command;
    std::chrono::steady_clock::time_point deadline;
    /** 结果回填。 */
    std::string feedback;
    bool success = false;
    bool done = false;
    /** 包已发出，等待收集反馈。 */
    bool dispatched = false;
    /**
     * 发包前的消息序号基线。
     *
     * 用序号而不是文本比对：文本比对在同一命令重复执行时会失效
     * （新反馈与旧反馈文本相同，会被误判为「旧消息」而丢弃）。
     * 序号单调递增，永远能区分。
     */
    std::uint64_t baselineSeq = 0;

    /**
     * 发包前的 GuiData 消息快照（由主线程填写）。
     *
     * 为什么快照必须在主线程取：GuiData 是游戏对象，服务线程直接解引用
     * 会与主线程的消息数组重排并发，isMemoryReadable 只挡得住段错误，
     * 挡不住 TOCTOU。所以所有触碰游戏内存的动作都留在主线程。
     */
    std::vector<std::string> snapshot;

    /**
     * 快照读取是否成功。
     *
     * 为 false 时 `snapshot` 是空向量，与「列表本来就没有消息」无法区分：
     * 拿空快照去比对会把游戏列表里的全部消息都当成「本次新增」，
     * 从而把一条陈旧消息误认成这条命令的反馈。所以失败时 MUST NOT 用
     * 这个快照做归属，也就不具备「游戏侧确实没有新消息」这条旁证。
     */
    bool snapshotOk = false;

    /** 主线程已完成兜底补读（无论是否取到文本）。 */
    bool fallbackDone = false;
    /**
     * 兜底补读这条路径本身是否可用（读到了游戏的消息列表）。
     *
     * 这是判定「环境静默」唯一不经过反馈链路的旁证：补读读的是游戏自己的
     * 消息列表，与两个 hook 无关。它都读不到东西时，说明「没反馈」既可能是
     * 环境静默、也可能是整条捕获链路失效——此时 MUST NOT 判静默成功。
     */
    bool fallbackReadOk = false;
    /**
     * 兜底补读的失败原因（由主线程填写，服务线程取走落盘）。
     *
     * 主线程只写这个字段，不写日志——写日志会 fopen("/sdcard/...")，
     * 那是主线程不能做的事。
     */
    std::string fallbackError;
    /** 兜底补读取到的新增消息，从旧到新；为空表示没取到。 */
    std::vector<std::string> fallbackAdded;
};

std::atomic<bool> gRunning{false};
std::thread gServerThread;
int gListenFd = -1;
Config gConfig;

// 命令队列：服务线程入队，主线程出队
std::mutex gQueueMutex;
std::condition_variable gQueueCv;
std::queue<std::shared_ptr<PendingCommand>> gQueue;

/**
 * 待执行的兜底补读请求。
 *
 * 为什么单独一个槽位而不是复用命令队列：pumpCommands 会把命令从队列里弹出，
 * 弹出后队列里就没有它了，服务线程再想请求补读就找不到对象。
 * 这个槽位持有同一份 shared_ptr，生命周期与命令一致。
 */
std::mutex gFallbackMutex;
std::shared_ptr<PendingCommand> gFallbackRequest;

/**
 * 兜底补读累计失败次数（诊断用，见 /health）。
 *
 * 主线程侧只做原子自增，**不写日志**：`/sdcard` 是 FUSE，
 * 一次 fopen+fwrite 可几十毫秒，主线程做这个会直接掉帧。偏移失效时
 * 每条空反馈命令都会失败一次，批量 1000 条就是 1000 次主线程 fopen。
 * 真正的落盘由服务线程按「上次已记录原因」去重后统一执行。
 */
std::atomic<std::uint64_t> gFallbackErrors{0};

/**
 * 兜底补读失败原因的去重状态（只在服务线程侧访问）。
 *
 * 用「上次已记录原因」去重而不是计时节流：同一种失败连续发生 100 次，
 * 日志里一条就够说明问题；而失败原因变化（偏移失效 → 数组异常）是不同
 * 的事实，必须各记一条。计时节流会把「换了种坏法」也一起吞掉。
 */
std::mutex gFallbackLogMutex;
std::string gLastLoggedFallbackError;

/**
 * 把捕获路径上的异常落盘，同一原因只记一次。
 *
 * **MUST NOT 在游戏主线程调用**：写日志会 fopen("/sdcard/...")。
 * 主线程只负责把原因放进 `PendingCommand` 的字段，由服务线程取走后调本函数。
 *
 * 为什么按「原因」而不是按「次数」去重：失败次数在持续增长，但日志价值只在
 * 「出现过这类失败」，记一次足够；次数本身由 `/health` 的 `fallbackErrors`
 * 暴露。反过来，原因变化（偏移失效 → 数组异常）是不同的事实，必须各记一条，
 * 所以不用计时节流——那会把「换了种坏法」一起吞掉。
 *
 * @param prefix 日志前缀，用于区分是哪条捕获路径
 * @param reason 失败原因；与上次已记录的相同则不再重复落盘
 */
void logCaptureErrorOnce(const char *prefix, const std::string &reason) {
    if (reason.empty())
        return;
    {
        std::lock_guard<std::mutex> lock(gFallbackLogMutex);
        if (reason == gLastLoggedFallbackError)
            return;
        gLastLoggedFallbackError = reason;
    }
    logWarn(std::string(prefix) + reason);
}

/**
 * 主线程执行一次兜底补读（若有请求）。
 *
 * **必须在主线程**：要直接读 GuiData 消息数组（游戏对象），
 * 服务线程碰会与主线程的消息数组重排并发，isMemoryReadable 只挡得住
 * 段错误，挡不住 TOCTOU。
 *
 * 与主路径的分工：主路径看消息缓冲（hook 捕获的副本），
 * 这条看游戏自己的消息列表，所以 hook 没触达时仍可能取到文本。
 */
void performFallbackRead() {
    std::shared_ptr<PendingCommand> pending;
    {
        std::lock_guard<std::mutex> lock(gFallbackMutex);
        if (!gFallbackRequest)
            return;
        pending = gFallbackRequest;
        gFallbackRequest.reset();
    }

    // 出参而非日志：本函数在主线程上跑，不能做文件 IO。
    std::string readError;
    const auto current = game::readRecentMessages(
        game::currentClientInstance(), static_cast<int>(gConfig.fallbackReadCount), &readError);

    // 发包前的快照没读到 → 无从判断哪些消息是「本次新增」。
    // 拿空快照去比对会把游戏列表里的全部旧消息都算成新增，把一条陈旧消息
    // 误认成这条命令的反馈——那是比「没反馈」更糟的错误（报出别人的文本）。
    if (readError.empty() && !pending->snapshotOk) {
        readError = "发包前消息快照不可用，无法判断新增消息";
    }

    std::vector<std::string> added;
    if (readError.empty())
        added = rcb::selectNewMessages(current, pending->snapshot);

    if (!readError.empty()) {
        // 主线程侧只累加原子计数，落盘交给服务线程（logCaptureErrorOnce）。
        gFallbackErrors.fetch_add(1);
    }

    std::lock_guard<std::mutex> lock(gFallbackMutex);
    // 补读是否可用是「环境静默」唯一不经过反馈链路的旁证：
    // 读得到游戏消息列表且没有新增 → 游戏确实没为这条命令产生文本；
    // 读不到 → 既可能是静默也可能是整条捕获链路失效，MUST NOT 判静默成功。
    pending->fallbackReadOk = readError.empty();
    pending->fallbackError = std::move(readError);
    pending->fallbackAdded = std::move(added);
    pending->fallbackDone = true;
}

/**
 * 命令执行串行锁。
 *
 * 为什么必须串行：反馈采集靠「与发包前的消息快照比对，找出新增消息」，
 * 而游戏的聊天消息是一个全局列表，不携带「这条是哪个命令产生的」信息。
 * 两个命令并发时它们的基线相同，任何新消息对两者都是「新的」，
 * 先返回的请求会把另一条的反馈抢走，导致结果串号。
 *
 * 串行化后同一时刻只有一个命令处于「已发出、等反馈」状态，
 * 基线比对就退化成可靠的单命令配对。代价是并发请求排队，
 * 但命令本身执行极快（毫秒级），排队延迟可接受。
 */
std::mutex gCommandExecMutex;

/** 正在执行（排队或等反馈）的命令数，供 /health 的 scriptBusy 使用。 */
std::atomic<int> gBusyCommands{0};

/** 当前活跃连接数。超过 gConfig.maxConnections 时新连接立即被拒。 */
std::atomic<int> gActiveConnections{0};

/**
 * 连接名额的 RAII 守卫。
 *
 * 为什么必须用 RAII：handleConnectionImpl 内有大量提前 return，
 * 逐处手写递减必然漏一个，漏一次就是永久泄漏一个名额，最终服务拒绝一切请求。
 * 把递减放进析构函数，任何 return / 异常路径都自动归还。
 */
struct ConnectionSlot {
    bool acquired = false;

    /** 尝试占一个名额。超限时返回 false，不改变计数。 */
    bool tryAcquire() {
        const int limit = gConfig.maxConnections > 0 ? gConfig.maxConnections : 64;
        // 先加后判：避免「判完再加」的竞态（两个线程同时看到 n-1）
        const int current = gActiveConnections.fetch_add(1) + 1;
        if (current > limit) {
            gActiveConnections.fetch_sub(1);
            return false;
        }
        acquired = true;
        return true;
    }

    ~ConnectionSlot() {
        if (acquired)
            gActiveConnections.fetch_sub(1);
    }

    ConnectionSlot() = default;
    ConnectionSlot(const ConnectionSlot &) = delete;
    ConnectionSlot &operator=(const ConnectionSlot &) = delete;
};

/** 消息落盘线程。独立于 accept 循环，因为 accept 会阻塞。 */
std::thread gMessageFlushThread;
std::atomic<bool> gMessageFlushRunning{false};

/** 落盘线程主循环：每 500ms 把待写消息刷进文件。 */
void messageFlushLoop() {
    while (gMessageFlushRunning.load()) {
        flushMessageLogToFile();
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }
    // 退出前最后刷一次，避免丢掉尾巴
    flushMessageLogToFile();
}

/**
 * 已捕获的游戏消息日志。
 *
 * 每条消息带全局递增序号（seq）与时间戳，保留最近 kMessageLogCapacity 条。
 * 序号让外部客户端能用 since=<seq> 增量拉取：拿到一批后记住最大 seq，
 * 下次带它来只取更新的。这样异步任务在命令超时后产生的输出也能被拉走，
 * 不需要为「启动异步任务」这类场景延长超时。
 */
constexpr std::size_t kMessageLogCapacity = 5000;

std::mutex gMessageMutex;
std::deque<CapturedMessage> gMessageLog;
std::uint64_t gNextMessageSeq = 1;

/**
 * 待落盘的消息队列。
 *
 * 消息在游戏主线程捕获，绝不能在那里做文件 IO——/sdcard 是 FUSE 挂载，
 * 一次 fopen+fwrite+fclose 可能几十毫秒，会直接掉帧。
 * 所以主线程只往这里 push（纯内存操作），由服务线程定期取走写文件。
 */
std::mutex gPendingFileMutex;
std::vector<CapturedMessage> gPendingFileMessages;

/** 被去重丢弃的重复消息累计条数（诊断用，见 /health）。 */
std::atomic<std::uint64_t> gDedupeDropped{0};

/**
 * 反馈捕获统计。
 *
 * 三个计数只在已串行的命令路径上写，读侧（HTTP 线程）只要求弱一致，
 * 所以用原子量而不加锁。重启归零——这是进程内统计，不做持久化。
 */
struct CaptureStats {
    /** 抓到了反馈文本（不论内容是否报错）。 */
    std::atomic<std::uint64_t> captured{0};
    /** 等待窗与兜底补读都没抓到文本。 */
    std::atomic<std::uint64_t> uncaptured{0};
    /** 主路径没抓到、由兜底补读命中的条数（captured 的子集）。 */
    std::atomic<std::uint64_t> fallbackHits{0};
};
CaptureStats gCaptureStats;

/**
 * 连续未捕获反馈的条数。
 *
 * 用于判定「当前环境整体不产生命令提示」（见 FeedbackVerdict.h）：
 * 连续若干条全空说明是环境问题，空反馈属正常；只要有一条抓到，
 * 就说明环境会产生提示，之后的空反馈都算漏抓。
 */
std::atomic<std::size_t> gConsecutiveUncaptured{0};

/** 消息历史文件路径（与主日志分开，避免混在一起）。 */
constexpr const char *kMessageLogPath =
    "/sdcard/Android/media/org.levimc.launcher/bedrock-devtool-messages.log";

/** 定位结果，由 Mod 在 enable 时填入。 */
game::Targets gTargets;

/** 真实的 GuiData 指针，由 hook 捕获。 */
std::atomic<std::uintptr_t> gGuiData{0};

/** 关闭 socket 并忽略错误。 */
void closeFd(int fd) {
    if (fd >= 0)
        ::close(fd);
}

/** 从 socket 读一行（到 \r\n），超时返回空。 */
/** 去掉首尾空白（含 \r）。 */
std::string trim(const std::string &text) {
    const auto begin = text.find_first_not_of(" \t\r\n");
    if (begin == std::string::npos)
        return {};
    const auto end = text.find_last_not_of(" \t\r\n");
    return text.substr(begin, end - begin + 1);
}

/**
 * 判断 recv 的失败是否为「读超时」。
 *
 * 设置了 SO_RCVTIMEO 之后，超时表现为 recv 返回 -1 且 errno 为
 * EAGAIN / EWOULDBLOCK，与「对端正常关闭」（返回 0）必须区分开：
 * 前者要记日志并尽快断开，后者是正常结束。
 */
bool isRecvTimeout(ssize_t n) {
    if (n >= 0)
        return false;
    return errno == EAGAIN || errno == EWOULDBLOCK;
}

/**
 * 读一行（到 \n 为止）。
 *
 * 两道超时保护，缺一不可：
 *   1. SO_RCVTIMEO（由 handleConnection 在 accept 后设置）——防「完全不动」，
 *      单次 recv 卡满 readTimeoutMs 就返回 EAGAIN。
 *   2. 本函数内的累计截止时间——防「慢速滴灌」。SO_RCVTIMEO 是**每次 recv**
 *      的超时，逐字节读的实现下，每秒发 1 字节的攻击者可以让连接存活
 *      8192 × readTimeoutMs（实测：不设超时时滴灌 48 秒仍存活）。
 *
 * 超预算返回空串，与现有「读失败」语义一致，调用方按请求非法关闭连接。
 */
std::string readLine(int fd, std::chrono::steady_clock::time_point deadline) {
    std::string line;
    char ch = 0;
    while (true) {
        // 累计预算：慢速滴灌在这里被截断，不会拖到 8192 × readTimeoutMs
        if (std::chrono::steady_clock::now() >= deadline) {
            logWarn("读取请求超时（累计预算用尽），关闭连接");
            return {};
        }
        const ssize_t n = ::recv(fd, &ch, 1, 0);
        if (n == 0)
            return {}; // 对端正常关闭
        if (n < 0) {
            if (isRecvTimeout(n))
                logWarn("读取请求超时（单次 recv 超时），关闭连接");
            return {};
        }
        if (ch == '\n')
            break;
        if (ch != '\r')
            line.push_back(ch);
        if (line.size() > 8192)
            return {};
    }
    return line;
}

/** 读满指定字节数。超时与对端关闭都返回空串。 */
std::string readBytes(int fd, std::size_t count, std::chrono::steady_clock::time_point deadline) {
    std::string data;
    data.resize(count);
    std::size_t got = 0;
    while (got < count) {
        if (std::chrono::steady_clock::now() >= deadline) {
            logWarn("读取请求体超时（累计预算用尽），关闭连接");
            return {};
        }
        const ssize_t n = ::recv(fd, data.data() + got, count - got, 0);
        if (n == 0)
            return {};
        if (n < 0) {
            if (isRecvTimeout(n))
                logWarn("读取请求体超时（单次 recv 超时），关闭连接");
            return {};
        }
        got += static_cast<std::size_t>(n);
    }
    return data;
}

/** 发送全部数据。 */
void writeAll(int fd, const std::string &data) {
    std::size_t sent = 0;
    while (sent < data.size()) {
        const ssize_t n = ::send(fd, data.data() + sent, data.size() - sent, MSG_NOSIGNAL);
        if (n <= 0)
            return;
        sent += static_cast<std::size_t>(n);
    }
}

/**
 * 发送全部数据，并报告对端是否还活着。
 *
 * writeAll 失败时静默返回，用于「一次性响应写完就关连接」的场景没问题；
 * 但流式响应必须知道写是否成功——对端断开时 send 返回 EPIPE/ECONNRESET，
 * 这就是「客户端断开」的信号，批量应立即停止而不是继续往游戏里塞命令。
 *
 * @return 数据是否全部写出（false 表示对端已断开或出错）
 */
bool writeAllChecked(int fd, const std::string &data) {
    std::size_t sent = 0;
    while (sent < data.size()) {
        const ssize_t n = ::send(fd, data.data() + sent, data.size() - sent, MSG_NOSIGNAL);
        if (n <= 0)
            return false;
        sent += static_cast<std::size_t>(n);
    }
    return true;
}

/**
 * 流式响应写入器：按 HTTP/1.1 chunked 逐行推送 NDJSON。
 *
 * 为什么不用 httpResponse：它固定写 Content-Length，而流式响应在写完之前
 * 根本不知道总长度。chunked 是 HTTP/1.1 里「边产生边发送」的标准做法。
 *
 * 为什么每行一个 JSON 对象（NDJSON）：调用方按行读即可，不需要跨行缓冲，
 * 也不需要维护「数组还没闭合」这种中间状态。
 *
 * 一旦某次写入失败（客户端断开），对象就记住失败状态，后续写入直接返回
 * false，批量循环据此停止执行剩余命令。
 */
class ChunkedStreamWriter {
public:
    explicit ChunkedStreamWriter(int fd) : fd_(fd) {}

    /** 写响应头。必须在写任何数据行之前调用一次。 */
    bool writeHeader() {
        std::string head = "HTTP/1.1 200 OK\r\n";
        head += "Content-Type: application/x-ndjson; charset=utf-8\r\n";
        head += "Transfer-Encoding: chunked\r\n";
        // 明确告诉中间层不要缓冲：否则代理会把流攒起来，流式就失效了。
        head += "Cache-Control: no-store\r\n";
        head += "X-Accel-Buffering: no\r\n";
        head += "Connection: close\r\n\r\n";
        return writeRaw(head);
    }

    /** 推送一行 JSON（内部自动加换行）。 */
    bool writeLine(const std::string &line) { return writeChunk(line + "\n"); }

    /** 写结束块，正常收尾。 */
    bool finish() {
        if (!ok_)
            return false;
        return writeRaw("0\r\n\r\n");
    }

    /** 之前是否有写入失败（通常意味着客户端断开）。 */
    [[nodiscard]] bool failed() const { return !ok_; }

private:
    bool writeChunk(const std::string &data) {
        if (!ok_ || data.empty())
            return ok_;
        // chunk 长度是十六进制，后面跟 CRLF、数据、再跟 CRLF
        std::string frame;
        frame.reserve(data.size() + 24);
        char sizeBuffer[24];
        const int written = std::snprintf(sizeBuffer, sizeof(sizeBuffer), "%zx\r\n", data.size());
        if (written > 0)
            frame.append(sizeBuffer, static_cast<std::size_t>(written));
        frame += data;
        frame += "\r\n";
        return writeRaw(frame);
    }

    bool writeRaw(const std::string &data) {
        if (!ok_)
            return false;
        if (!writeAllChecked(fd_, data)) {
            ok_ = false;
            return false;
        }
        return true;
    }

    int fd_;
    bool ok_ = true;
};

/** 组装 HTTP 响应。 */
std::string httpResponse(int status, const std::string &body) {
    const char *reason = status == 200   ? "OK"
                         : status == 400 ? "Bad Request"
                         : status == 401 ? "Unauthorized"
                         : status == 403 ? "Forbidden"
                         : status == 404 ? "Not Found"
                         : status == 405 ? "Method Not Allowed"
                         : status == 413 ? "Payload Too Large"
                         : status == 503 ? "Service Unavailable"
                                         : "Error";
    std::string out = "HTTP/1.1 " + std::to_string(status) + " " + reason + "\r\n";
    out += "Content-Type: application/json; charset=utf-8\r\n";
    out += "Content-Length: " + std::to_string(body.size()) + "\r\n";
    out += "Connection: close\r\n\r\n";
    out += body;
    return out;
}

/** 校验 Authorization 头。 */
bool authorized(const std::string &headerLine) {
    // 未配置 token：不启用鉴权，任何请求都放行
    if (gConfig.token.empty())
        return true;

    // 期望：Authorization: Bearer <token>
    constexpr const char *kPrefix = "authorization:";
    std::string lower = headerLine;
    for (auto &c : lower)
        c = static_cast<char>(::tolower(static_cast<unsigned char>(c)));
    if (lower.rfind(kPrefix, 0) != 0)
        return false;

    std::string value = headerLine.substr(std::strlen(kPrefix));
    while (!value.empty() && (value.front() == ' ' || value.front() == '\t'))
        value.erase(value.begin());
    constexpr const char *kBearer = "Bearer ";
    if (value.rfind(kBearer, 0) != 0)
        return false;
    return value.substr(std::strlen(kBearer)) == gConfig.token;
}

/**
 * 校验 Origin 头，防 DNS rebinding。
 *
 * 浏览器页面访问本地服务会带 Origin，恶意网页可借此跨源调用本地端口，
 * 因此对全部端点统一校验（默认拒绝）。curl 与普通脚本调用通常不带这个头。
 * 允许的情况：头不存在、值为 null、来源是 localhost / 127.0.0.1 / [::1]。
 *
 * @param origin Origin 头的值（已 trim）
 * @return 是否允许该来源
 */
bool isOriginAllowed(const std::string &origin) {
    if (origin.empty())
        return true; // curl / 脚本通常不带
    if (origin == "null")
        return true; // 部分本地客户端

    const bool isLocal = origin.find("//localhost") != std::string::npos ||
                         origin.find("//127.0.0.1") != std::string::npos ||
                         origin.find("//[::1]") != std::string::npos;
    return isLocal;
}

/**
 * 端点清单。
 *
 * 存在的理由：调用方（Agent、脚本、人）不该靠翻文档才知道有哪些接口，
 * 也不该在路径打错时只收到一句「未知路径」。把清单做成可查询的数据，
 * 服务自己就是自己的文档，改接口时不会出现「代码改了文档没改」。
 *
 * 字段说明：
 *   - path/method：怎么调
 *   - summary：一句话作用
 *   - response：响应形态（json / ndjson-stream）
 *   - auth：是否需要令牌（只有 /health 与 404 不需要）
 */
json describeEndpoints() {
    json list = json::array();

    list.push_back(json{{"path", "/health"},
                        {"method", "GET"},
                        {"summary", "服务与游戏就绪状态，含构建标识"},
                        {"response", "json"},
                        {"auth", false}});

    list.push_back(json{{"path", "/endpoints"},
                        {"method", "GET"},
                        {"summary", "本清单：服务暴露的全部端点"},
                        {"response", "json"},
                        {"auth", true}});

    list.push_back(json{{"path", "/command"},
                        {"method", "POST"},
                        {"summary", "执行单条命令，返回游戏反馈"},
                        {"response", "json"},
                        {"auth", true},
                        {"body", json{{"command", "字符串，不含前导斜杠"}}}});

    list.push_back(json{{"path", "/commands"},
                        {"method", "POST"},
                        {"summary", "批量执行命令，逐条流式推送结果，无条数上限"},
                        {"response", "ndjson-stream"},
                        {"auth", true},
                        {"body", json{{"commands", "字符串数组"}}},
                        {"lineTypes", json::array({"item", "aborted", "summary"})}});

    list.push_back(json{{"path", "/messages"},
                        {"method", "GET"},
                        {"summary", "按序号游标增量拉取游戏消息历史"},
                        {"response", "json"},
                        {"auth", true},
                        {"query", json{{"since", "起始序号（不含）"}, {"limit", "最多返回条数"}}}});

    json out;
    out["ok"] = true;
    out["service"] = "bedrock-devtool";
    out["build"] = kBuildId;
    out["endpoints"] = list;
    return out;
}

/**
 * 处理流式批量端点 `POST /commands`。
 *
 * 与 `/command` 的区别只有三点：接受的是数组、响应是 chunked 流、单条反馈
 * 等待窗更短。执行本身走同一个 executeCommandBatch，避免两条路径日后分叉。
 *
 * 参数校验全部放在开流之前：一旦开始推流就不能再改状态码，所以
 * 「非数组 / 空数组 / 条目非法」必须在这之前以 4xx 拒绝。
 */
void handleBatchStream(int fd, const std::string &method, const std::string &body) {
    if (method != "POST") {
        writeAll(fd, httpResponse(405, R"({"error":"只支持 POST"})"));
        closeFd(fd);
        return;
    }

    // 参数校验先于环境校验：请求本身不合法时，回「游戏未就绪」是误导
    // （用户会以为等进世界再重试就行，实际是 JSON 写错了）。
    // 与 /command 的顺序保持一致，两个端点对同一类错误的判定不应分叉。
    json parsed;
    try {
        parsed = json::parse(body);
    } catch (...) {
        writeAll(fd, httpResponse(400, R"({"error":"请求体不是合法 JSON"})"));
        closeFd(fd);
        return;
    }

    if (!parsed.contains("commands")) {
        writeAll(fd, httpResponse(400, R"({"error":"缺少 commands 字段（字符串数组）"})"));
        closeFd(fd);
        return;
    }
    if (!parsed["commands"].is_array()) {
        writeAll(fd, httpResponse(400, R"({"error":"commands 必须是字符串数组"})"));
        closeFd(fd);
        return;
    }

    const auto &list = parsed["commands"];
    if (list.empty()) {
        writeAll(fd, httpResponse(400, R"({"error":"commands 不能是空数组"})"));
        closeFd(fd);
        return;
    }

    // 逐项校验，报出第一个非法项的下标，便于调用方定位。
    std::vector<std::string> commands;
    commands.reserve(list.size());
    for (std::size_t i = 0; i < list.size(); ++i) {
        if (!list[i].is_string()) {
            writeAll(fd,
                     httpResponse(400, safeDump(json{{"error", "commands 的每一项都必须是字符串"},
                                                     {"index", i}})));
            closeFd(fd);
            return;
        }
        const std::string command = list[i].get<std::string>();
        if (command.empty()) {
            writeAll(fd, httpResponse(400, safeDump(json{{"error", "commands 中有空字符串"},
                                                         {"index", i}})));
            closeFd(fd);
            return;
        }
        commands.push_back(command);
    }

    // 环境校验放在参数校验之后：所有参数都合法了，才值得判断「现在能不能执行」。
    if (!game::playerReady()) {
        writeAll(fd, httpResponse(503, R"({"error":"游戏未就绪：玩家尚未进入世界"})"));
        closeFd(fd);
        return;
    }

    ChunkedStreamWriter writer(fd);
    if (!writer.writeHeader()) {
        closeFd(fd);
        return;
    }

    const auto startedAt = std::chrono::steady_clock::now();
    std::size_t succeeded = 0;
    std::size_t uncaptured = 0;
    bool aborted = false;
    std::string abortReason;

    const std::size_t executed =
        executeCommandBatch(commands, gConfig.batchGraceMs, [&](const BatchItemResult &item) {
            if (item.ok)
                ++succeeded;
            if (item.dispatched && !item.feedbackCaptured)
                ++uncaptured;

            json line;
            line["type"] = "item";
            line["index"] = item.index;
            line["command"] = item.command;
            line["ok"] = item.ok;
            line["dispatched"] = item.dispatched;
            line["feedbackCaptured"] = item.feedbackCaptured;
            line["verdict"] = verdictName(item.verdict);
            if (item.dispatched) {
                line["feedback"] = item.feedback;
            } else {
                line["error"] = item.error;
            }

            if (item.pumpStalled) {
                aborted = true;
                abortReason = item.error;
            }

            // 写失败意味着客户端已断开，返回 false 让批量停止。
            return writer.writeLine(safeDump(line));
        });

    if (aborted) {
        writer.writeLine(
            safeDump(json{{"type", "aborted"}, {"reason", abortReason}, {"executed", executed}}));
    }

    const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                               std::chrono::steady_clock::now() - startedAt)
                               .count();
    writer.writeLine(safeDump(json{{"type", "summary"},
                                   {"total", executed},
                                   {"requested", commands.size()},
                                   {"succeeded", succeeded},
                                   {"uncaptured", uncaptured},
                                   {"elapsedMs", elapsedMs}}));
    writer.finish();
    closeFd(fd);
}

/**
 * 处理一个连接的实现体。
 *
 * 只由 handleConnection 调用——不要把异常放出去，见那边的说明。
 */
void handleConnectionImpl(int fd) {
    // 整条请求的读取预算：请求行 + 头部 + 请求体共用这一个截止时间。
    // 用 steady_clock（单调时钟），不受系统时间调整影响。
    const auto readDeadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(gConfig.readTimeoutMs);

    // 读请求行
    const std::string requestLine = readLine(fd, readDeadline);
    if (requestLine.empty()) {
        closeFd(fd);
        return;
    }

    // 解析方法和路径
    std::string method, path;
    {
        const auto firstSpace = requestLine.find(' ');
        const auto secondSpace = requestLine.find(' ', firstSpace + 1);
        if (firstSpace == std::string::npos || secondSpace == std::string::npos) {
            writeAll(fd, httpResponse(400, R"({"error":"请求行格式非法"})"));
            closeFd(fd);
            return;
        }
        method = requestLine.substr(0, firstSpace);
        path = requestLine.substr(firstSpace + 1, secondSpace - firstSpace - 1);
    }

    // 读头部
    bool hasAuth = false;
    std::size_t contentLength = 0;
    std::string originHeader;
    while (true) {
        const std::string line = readLine(fd, readDeadline);
        if (line.empty())
            break;
        if (authorized(line))
            hasAuth = true;
        if (line.size() > 15) {
            std::string lower = line;
            for (auto &c : lower)
                c = static_cast<char>(::tolower(static_cast<unsigned char>(c)));
            if (lower.rfind("content-length:", 0) == 0) {
                contentLength = static_cast<std::size_t>(std::stoul(line.substr(15)));
            } else if (lower.rfind("origin:", 0) == 0) {
                originHeader = trim(line.substr(7));
            }
        }
    }

    // ---- 来源校验（全部端点统一，MUST 在鉴权与业务逻辑之前）----
    //
    // 放在路由分派之前，新增端点天然受保护，不会因为「忘了加」而开洞。
    //
    // 顺序：MUST 早于鉴权。403 表达「这个来源不被允许」，与凭据无关；
    // 先 401 再 403 会让攻击者用「是否返回 401」探测令牌是否正确。
    if (!isOriginAllowed(originHeader)) {
        writeAll(fd, httpResponse(403, R"({"error":"Origin 不被允许"})"));
        closeFd(fd);
        return;
    }

    // 读请求体
    std::string body;
    if (contentLength > 0) {
        // 上限可配置：批量端点要装得下数千条命令，默认 1 MiB。
        const auto maxBody =
            static_cast<std::size_t>(gConfig.maxBodyBytes > 0 ? gConfig.maxBodyBytes : 1048576);
        if (contentLength > maxBody) {
            writeAll(fd, httpResponse(413, safeDump(json{{"error", "请求体过大"},
                                                         {"maxBodyBytes", maxBody}})));
            closeFd(fd);
            return;
        }
        body = readBytes(fd, contentLength, readDeadline);
    }

    // 路由：/health 不需要鉴权，其余需要
    if (path == "/health" && method == "GET") {
        json out;
        out["ok"] = true;
        out["service"] = "bedrock-devtool";
        out["build"] = kBuildId;
        out["running"] = gRunning.load();
        out["clientReady"] = game::clientReady();
        out["playerReady"] = game::playerReady();
        // scriptBusy：有命令在排队或正在等反馈。客户端可用它判断
        // 「现在发命令会不会排队」，避免误判超时原因。
        out["scriptBusy"] = gBusyCommands.load() > 0;
        out["latestMessageSeq"] = latestMessageSeq();
        out["messageBufferSize"] = kMessageLogCapacity;
        out["commandTimeoutMs"] = gConfig.commandTimeoutMs;
        // 反馈捕获统计：调用方靠它判断「拿不到反馈」是环境问题还是缺陷。
        // 三个计数在服务重启后归零（进程内统计，不持久化）。
        out["capture"] = json{{"captured", gCaptureStats.captured.load()},
                              {"uncaptured", gCaptureStats.uncaptured.load()},
                              {"fallbackHits", gCaptureStats.fallbackHits.load()},
                              {"fallbackErrors", gFallbackErrors.load()},
                              {"dedupeDropped", gDedupeDropped.load()},
                              {"consecutiveUncaptured", gConsecutiveUncaptured.load()}};
        writeAll(fd, httpResponse(200, safeDump(out)));
        closeFd(fd);
        return;
    }

    if (!hasAuth) {
        writeAll(fd, httpResponse(401, R"({"error":"未授权：缺少或错误的 token"})"));
        closeFd(fd);
        return;
    }

    // ---- 消息历史 ----
    // GET /messages?since=<seq>&limit=<n>
    // 返回序号大于 since 的消息。客户端记住返回里的 latestSeq，
    // 下次带它来只取更新的——这样异步任务在命令超时后的输出也能拉到。
    if (path.rfind("/messages", 0) == 0 && method == "GET") {
        std::uint64_t since = 0;
        std::size_t limit = 50;
        const auto queryPos = path.find('?');
        if (queryPos != std::string::npos) {
            const std::string query = path.substr(queryPos + 1);
            std::size_t pos = 0;
            while (pos < query.size()) {
                const auto amp = query.find('&', pos);
                const std::string pair =
                    query.substr(pos, amp == std::string::npos ? std::string::npos : amp - pos);
                const auto eq = pair.find('=');
                if (eq != std::string::npos) {
                    const std::string key = pair.substr(0, eq);
                    const std::string value = pair.substr(eq + 1);
                    try {
                        if (key == "since")
                            since = std::stoull(value);
                        if (key == "limit")
                            limit = static_cast<std::size_t>(std::stoul(value));
                    } catch (...) {
                        // 查询参数非法（非数字/溢出）时保留默认值，不影响请求处理。
                        // 这里显式记录，避免「参数写错了但看起来正常」的困惑。
                        logWarn("消息查询参数非法，已按默认值处理");
                    }
                }
                if (amp == std::string::npos)
                    break;
                pos = amp + 1;
            }
        }
        if (limit == 0)
            limit = 50;
        if (limit > 500)
            limit = 500; // 单次上限，避免一次拉爆

        const auto messages = queryMessages(since, limit);
        json out;
        out["ok"] = true;
        out["since"] = since;
        out["limit"] = limit;
        out["latestSeq"] = latestMessageSeq();
        out["count"] = messages.size();
        json items = json::array();
        for (const auto &item : messages) {
            items.push_back(json{{"seq", item.seq}, {"ts", item.timestampMs}, {"text", item.text}});
        }
        out["messages"] = items;
        writeAll(fd, httpResponse(200, safeDump(out)));
        closeFd(fd);
        return;
    }

    // ---- 端点自描述 ----
    // 让调用方（Agent、脚本、人）不用翻文档就能发现这个服务有哪些接口。
    // 放在鉴权之后：端点清单本身不敏感，但保持「除 /health 外都要鉴权」的一致性。
    if (path == "/endpoints" && method == "GET") {
        writeAll(fd, httpResponse(200, safeDump(describeEndpoints())));
        closeFd(fd);
        return;
    }

    // ---- 流式批量端点 ----
    // 放在 /command 之前：两者路径不同，但先处理批量能让下面的单条分支
    // 保持「只认 command」的简单形态，不需要在里面再分派一次。
    if (path == "/commands") {
        handleBatchStream(fd, method, body);
        return;
    }

    if (path != "/command") {
        // 404 也带上端点清单：路径打错时直接看到正确写法，而不是再去翻文档。
        json out{
            {"error", "未知路径"}, {"path", path}, {"endpoints", describeEndpoints()["endpoints"]}};
        writeAll(fd, httpResponse(404, safeDump(out)));
        closeFd(fd);
        return;
    }
    if (method != "POST") {
        writeAll(fd, httpResponse(405, R"({"error":"只支持 POST"})"));
        closeFd(fd);
        return;
    }

    // 解析命令
    std::string command;
    bool sentBatchField = false;
    try {
        const auto parsed = json::parse(body);
        command = parsed.value("command", "");
        // 误把批量发给单条端点：给出正确用法，而不是笼统说「缺少 command 字段」。
        sentBatchField = command.empty() && parsed.contains("commands");
    } catch (...) {
        writeAll(fd, httpResponse(400, R"({"error":"请求体不是合法 JSON"})"));
        closeFd(fd);
        return;
    }
    if (command.empty()) {
        if (sentBatchField) {
            writeAll(
                fd,
                httpResponse(
                    400, R"({"error":"批量命令请改用 POST /commands（流式返回，无条数上限）"})"));
        } else {
            writeAll(fd, httpResponse(400, R"({"error":"缺少 command 字段"})"));
        }
        closeFd(fd);
        return;
    }

    // 游戏未就绪时直接拒绝
    if (!game::playerReady()) {
        writeAll(fd, httpResponse(503, R"({"error":"游戏未就绪：玩家尚未进入世界"})"));
        closeFd(fd);
        return;
    }

    // 执行命令（内部串行化，保证反馈不会串号）
    std::string feedback;
    std::string error;
    bool feedbackCaptured = false;
    bool feedbackSuppressed = false;
    const bool dispatched =
        executeCommand(command, feedback, error, feedbackCaptured, feedbackSuppressed);

    const auto verdict =
        judgeCommandResult(dispatched, feedbackCaptured, feedback, feedbackSuppressed);

    json out;
    // ok 由统一判定产出，不再写 `dispatched && !looksLikeGameError(feedback)`：
    // 那种写法会把「反馈没抓到」当成成功（旧实现 30 条错误命令误报 17 条成功）。
    out["ok"] = verdictIsOk(verdict);
    out["dispatched"] = dispatched;
    out["command"] = command;
    out["feedback"] = feedback;
    // 反馈是否真抓到：调用方靠它区分「命令本身无反馈」与「反馈漏抓」。
    out["feedbackCaptured"] = feedbackCaptured;
    out["verdict"] = verdictName(verdict);
    if (!dispatched)
        out["error"] = error;
    writeAll(fd, httpResponse(200, safeDump(out)));
    closeFd(fd);
}

/**
 * 处理一个连接。
 *
 * 为什么整个函数包 try/catch：每个连接跑在 `std::thread(...).detach()` 里，
 * 异常逃出线程函数会触发 std::terminate() → abort()，整个游戏进程跟着死。
 * 2026-12-04 的崩溃就是这么来的：nlohmann 序列化抛 type_error.316，
 * 从这里的线程一路逃到 terminate，用户看到的是"启动器闪退"。
 *
 * 现在文本在捕获入口已过滤、序列化改用 safeDump，这里是第三道保险：
 * 就算将来又冒出别的异常（内存分配失败、解析越界……），
 * 也只丢这一个连接，游戏继续跑。
 */
void handleConnection(int fd) {
    // 名额守卫：任何 return / 异常路径都自动归还名额。
    // 注意 accept 循环里已做过一次上限判定，这里再占一次是权威判定——
    // 循环里的预判只是为了「不创建线程」，真正的计数以这里为准。
    ConnectionSlot slot;
    if (!slot.tryAcquire()) {
        writeAll(fd, httpResponse(503, R"({"error":"连接数已达上限，请稍后重试"})"));
        closeFd(fd);
        return;
    }

    // 单次 recv 的超时。防「完全不动」的连接长期占住线程；
    // 慢速滴灌由 readLine/readBytes 的累计截止时间兜住（见那两个函数的注释）。
    if (gConfig.readTimeoutMs > 0) {
        timeval tv{};
        tv.tv_sec = gConfig.readTimeoutMs / 1000;
        tv.tv_usec = (gConfig.readTimeoutMs % 1000) * 1000;
        ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    }

    try {
        handleConnectionImpl(fd);
    } catch (const std::exception &error) {
        logError(std::string("连接处理异常，已忽略：") + error.what());
        closeFd(fd);
    } catch (...) {
        logError("连接处理未知异常，已忽略");
        closeFd(fd);
    }
}

/** 服务线程主循环。 */
void serverLoop() {
    gListenFd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (gListenFd < 0) {
        logError("创建 socket 失败");
        gRunning.store(false);
        return;
    }

    int reuse = 1;
    ::setsockopt(gListenFd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<uint16_t>(gConfig.listenPort));
    if (::inet_pton(AF_INET, gConfig.listenAddress.c_str(), &addr.sin_addr) != 1) {
        logError(fmt::format("监听地址非法：{}", gConfig.listenAddress));
        closeFd(gListenFd);
        gRunning.store(false);
        return;
    }

    if (::bind(gListenFd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) != 0) {
        logError(fmt::format("绑定 {}:{} 失败（端口被占用？）", gConfig.listenAddress,
                             gConfig.listenPort));
        closeFd(gListenFd);
        gRunning.store(false);
        return;
    }
    if (::listen(gListenFd, 8) != 0) {
        logError("listen 失败");
        closeFd(gListenFd);
        gRunning.store(false);
        return;
    }

    logInfo(fmt::format("HTTP 服务已监听 {}:{}", gConfig.listenAddress, gConfig.listenPort));
    if (gConfig.listenAddress == "0.0.0.0" && gConfig.token.empty()) {
        logWarn("安全提示：当前监听 0.0.0.0 且未设令牌，同网段设备都能执行游戏命令。"
                "只在本机使用时建议把 listenAddress 改为 127.0.0.1。");
    }

    while (gRunning.load()) {
        sockaddr_in peer{};
        socklen_t peerLen = sizeof(peer);
        const int client = ::accept(gListenFd, reinterpret_cast<sockaddr *>(&peer), &peerLen);
        if (client < 0) {
            if (!gRunning.load())
                break;
            continue;
        }
        // 并发上限：超限时立即写 503 并关闭，MUST NOT 创建处理线程。
        // 判定放在这里而不是只放在 handleConnection 里，是为了避免
        // 「为一条注定被拒的连接创建线程」——线程本身才是要保护的资源。
        const int limit = gConfig.maxConnections > 0 ? gConfig.maxConnections : 64;
        if (gActiveConnections.load() >= limit) {
            writeAll(client, httpResponse(503, R"({"error":"连接数已达上限，请稍后重试"})"));
            closeFd(client);
            continue;
        }
        // 每连接一个短生命周期线程，避免阻塞 accept
        std::thread(handleConnection, client).detach();
    }

    closeFd(gListenFd);
    gListenFd = -1;
    logInfo("HTTP 服务已停止");
}

} // namespace

bool looksLikeGameError(const std::string &feedback) {
    if (feedback.empty())
        return false;
    // §c 是游戏标记错误文本的颜色代码
    if (feedback.find("§c") != std::string::npos)
        return true;
    // 没有颜色码时靠关键字兜底
    if (feedback.find("语法错误") != std::string::npos)
        return true;
    if (feedback.find("未知") != std::string::npos)
        return true;
    if (feedback.find("无法") != std::string::npos)
        return true;
    if (feedback.find("失败") != std::string::npos)
        return true;
    return false;
}

/**
 * 判定一条已执行命令的结果。
 *
 * 纯函数：不读任何全局可变状态。上一版在锁外 load()
 * gConsecutiveUncaptured 与 gCaptureStats，并发请求 B 会把计数推高，
 * 于是 A 的判定在返回后被改掉——方向正是误报成功。现在 suppressed
 * 由 executeCommandWithGrace 在持锁时算出并带出，这里只做纯映射。
 */
CommandVerdict judgeCommandResult(bool dispatched, bool feedbackCaptured,
                                  const std::string &feedback, bool feedbackSuppressed) {
    return judgeCommand(dispatched, feedbackCaptured, looksLikeGameError(feedback),
                        feedbackSuppressed);
}

bool executeCommand(const std::string &command, std::string &outFeedback, std::string &outError,
                    bool &outFeedbackCaptured, bool &outFeedbackSuppressed) {
    outFeedbackCaptured = false;
    outFeedbackSuppressed = false;
    return executeCommandWithGrace(command, gConfig.commandTimeoutMs, outFeedback, outError,
                                   outFeedbackCaptured, outFeedbackSuppressed);
}

bool executeCommandWithGrace(const std::string &command, int graceMs, std::string &outFeedback,
                             std::string &outError, bool &outFeedbackCaptured,
                             bool &outFeedbackSuppressed) {
    outFeedback.clear();
    outError.clear();
    outFeedbackCaptured = false;
    outFeedbackSuppressed = false;

    if (!game::playerReady()) {
        outError = "游戏未就绪：玩家尚未进入世界";
        return false;
    }

    // 串行化：同一时刻只有一个命令处于「已发出、等反馈」状态。
    // 用 unique_lock 让所有 return 分支都自动释放。
    // 计数放在加锁之后：此时已确定拿到执行权，才算「忙碌」。
    std::unique_lock<std::mutex> execLock(gCommandExecMutex);
    gBusyCommands.fetch_add(1);
    // 保证所有 return 路径都减回去
    struct BusyGuard {
        std::atomic<int> &counter;
        ~BusyGuard() { counter.fetch_sub(1); }
    } busyGuard{gBusyCommands};

    auto pending = std::make_shared<PendingCommand>();
    pending->command = command;
    pending->deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(graceMs);
    {
        std::lock_guard<std::mutex> lock(gQueueMutex);
        gQueue.push(pending);
    }
    gQueueCv.notify_one();

    // 等主线程发包
    const auto sendDeadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(3000);
    bool wasDispatched = false;
    bool finished = false;
    while (std::chrono::steady_clock::now() < sendDeadline) {
        {
            std::lock_guard<std::mutex> lock(gQueueMutex);
            if (pending->done) {
                finished = true;
                if (!pending->success)
                    outError = pending->feedback;
                break;
            }
            if (pending->dispatched) {
                wasDispatched = true;
                break;
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }

    if (finished) {
        // 发包失败：主线程只把原因放进 pending->feedback（它不能写日志），
        // 由这里——服务线程——落盘。否则「造包失败/发包器为空」这类问题
        // 在日志里完全没有痕迹，只能靠调用方逐条看响应。
        if (!outError.empty())
            logCaptureErrorOnce("命令发包失败：", outError);
        return false;
    }
    if (!wasDispatched) {
        outError = "命令执行超时：主线程未在 3 秒内发包";
        // 命令泵停了（游戏暂停/加载中/hook 失效）：这是环境级故障，
        // 批量下会连累后续每一条，必须在日志里留痕。
        logCaptureErrorOnce("命令发包失败：", outError);
        return false;
    }

    // 主路径：轮询消息缓冲，从「序号大于基线的候选」里挑出与本条命令相关的反馈。
    //
    // 为什么不能直接取 front()：任何在发包后进入缓冲的无关文本
    // 都会抢占反馈位置——假人加入/离开提示、测试套件输出、其他来源的广播。
    // 实测三次独立命中：语法必然错误的命令因为反馈位置被
    // 「测试_跨维度销毁 掉出了这个世界」占据，被报成 ok: true。
    // 方向仍是误报成功，与本次其余缺陷同源。
    //
    // 现在对候选逐条做相关性复核（pickRelatedFeedback），不相关就继续向后找；
    // 全部不相关时保持空，交给兜底路径，最终按「未捕获」处理。
    std::string feedback;
    const auto collectDeadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(graceMs);
    while (std::chrono::steady_clock::now() < collectDeadline) {
        // 只取序号大于基线的消息——序号单调递增，不会把重复文本误判为旧消息。
        // 多取几条（16）而不只是 1 条：无关聊天可能连续刷屏，
        // 只看前几条会把真正的反馈挤在候选窗口之外。
        const auto fresh = queryMessages(pending->baselineSeq, 16);
        if (!fresh.empty()) {
            std::vector<std::string> candidates;
            candidates.reserve(fresh.size());
            for (const auto &item : fresh)
                candidates.push_back(item.text);
            // queryMessages 返回从旧到新，正好是 pickRelatedFeedback 期望的顺序。
            feedback = pickRelatedFeedback(candidates);
            // 找到相关反馈才结束轮询；只有无关聊天时继续等，
            // 因为真正的反馈可能稍后才到。
            if (!feedback.empty())
                break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
    }

    // 兜底补读的等待上限。
    //
    // 取 max(fallbackGraceMs, graceMs) 而不是固定值：
    //   - 单条端点 graceMs == commandTimeoutMs → max(fallbackGraceMs, commandTimeoutMs)
    //   - 批量 graceMs == batchGraceMs         → max(fallbackGraceMs, batchGraceMs)
    // 这样既保证「兜底永远不比主等待窗短」（否则慢反馈会因兜底先超时而丢失），
    // 又不会在小窗场景下放大一个数量级——旧实现硬编码 500ms 是 batchGraceMs
    // （60ms）的 8 倍，1000 条空反馈命令的总耗时从 60 秒涨到 560 秒，
    // 直接违反 batch spec「MUST NOT 达到分钟级以上」。
    //
    // 注意这是**上限**不是固定睡眠：主线程通常在下一次高频回调（帧级，约 16ms）
    // 就完成补读，循环会立刻退出。只有主线程被卡住时才会等满。
    const int fallbackWaitMs = fallbackWaitWindowMs(gConfig.fallbackGraceMs, graceMs);

    // 兜底路径：主路径空手而归时，请主线程从 GuiData 消息列表补读一次。
    //
    // 为什么必须有这一步：实测 30 条互不相同的语法错误命令里有 17 条
    // 在主路径上拿不到反馈，且这些文本从未进过消息缓冲——说明捕获点
    // 没触达，不是「等得不够久」。GuiData 是游戏自己的消息列表，
    // 只要消息显示在聊天栏里就一定在里面，与 hook 是否触发无关。
    //
    // 为什么由主线程读而不是在这里直接读：GuiData 是游戏对象，
    // 服务线程解引用会与主线程的消息数组重排并发（TOCTOU）。
    bool fromFallback = false;
    // 补读这条路径是否可用（读到游戏消息列表）——判定「环境静默」的唯一独立旁证。
    // 没走补读分支时保持 false：没拿到旁证就只能判「无法确认」。
    bool fallbackReadOk = false;
    // 补读的失败原因（主线程填写，这里取走后落盘）。
    std::string fallbackError;
    if (feedback.empty()) {
        {
            std::lock_guard<std::mutex> lock(gFallbackMutex);
            pending->fallbackDone = false;
            pending->fallbackReadOk = false;
            pending->fallbackAdded.clear();
            gFallbackRequest = pending;
        }

        // 等主线程完成补读。主线程正常时下一次高频回调就会处理（帧级，约 16ms），
        // 上限由 fallbackWaitMs 控制，不再硬编码 500ms。
        const auto fallbackDeadline =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(fallbackWaitMs);
        bool fallbackReady = false;
        while (std::chrono::steady_clock::now() < fallbackDeadline) {
            {
                std::lock_guard<std::mutex> lock(gFallbackMutex);
                if (pending->fallbackDone) {
                    fallbackReady = true;
                    break;
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }

        // 超时就把请求撤掉，别让主线程为一个已放弃的命令白读一次。
        // 正常完成时槽位已被 performFallbackRead 取走，这里只是兜底清理。
        std::lock_guard<std::mutex> lock(gFallbackMutex);
        if (gFallbackRequest == pending)
            gFallbackRequest.reset();
        if (fallbackReady && !pending->fallbackAdded.empty()) {
            // 兜底路径同样要做相关性复核：补读拿到的是游戏消息
            // 列表的新增条目，同样可能混入无关聊天。取第一条相关文本；
            // 全部无关时保持空，最终按「未捕获」处理。
            feedback = pickRelatedFeedback(pending->fallbackAdded);
            fromFallback = true;
        }
        // 补读超时 = 没拿到独立旁证，按「无法确认」方向处理（fallbackReadOk 保持 false）。
        fallbackReadOk = fallbackReady && pending->fallbackReadOk;
        // 失败原因取出来交给服务线程落盘（本线程就是服务线程，可以写日志）。
        // 主线程只把它放进字段，没有做过任何文件 IO。
        fallbackError = std::move(pending->fallbackError);
    }

    // 兜底失败落盘：放在锁外，避免持锁期间做文件 IO（/sdcard 是 FUSE，
    // 一次 fopen+fwrite 可几十毫秒，会拖住下一个排队命令）。
    // 同一原因只记一次——连续 100 次偏移失效在日志里只留 1 条。
    if (!fallbackError.empty())
        logCaptureErrorOnce("兜底补读失败：", fallbackError);

    outFeedback = feedback;
    outFeedbackCaptured = !feedback.empty();

    // 统计：只在真正走完流程的命令上计数，发包失败的不算
    // （那些由调用方按 error 处理，不属于「捕获失败」）。
    if (outFeedbackCaptured) {
        gCaptureStats.captured.fetch_add(1);
        gConsecutiveUncaptured.store(0);
        if (fromFallback)
            gCaptureStats.fallbackHits.fetch_add(1);
    } else {
        gCaptureStats.uncaptured.fetch_add(1);
        gConsecutiveUncaptured.fetch_add(1);
    }

    // ---- 判定收口----
    //
    // 必须在这里、仍持有 gCommandExecMutex 时算出 suppressed 并带出。
    // 原因：判定依赖「本进程是否曾捕获」与「本条是否有独立旁证」，
    // 而这两个量只在命令执行期间有意义。若让调用方在锁外再读全局计数，
    // 并发请求 B 会把计数推高，A 的判定随之改变——方向正是误报成功。
    //
    // 纯函数 judgeCommandResult 只接收这里带出的结论，不再碰任何全局量，
    // 于是同一请求在任何并发时序下都得到相同判定。
    const bool everCaptured = gCaptureStats.captured.load() > 0;
    const bool hasFeedbackCapableCommand = commandAlwaysProducesFeedback(command);
    outFeedbackSuppressed =
        isFeedbackSuppressed(everCaptured, hasFeedbackCapableCommand, fallbackReadOk);

    return true;
}

std::size_t executeCommandBatch(const std::vector<std::string> &commands, int graceMs,
                                const BatchItemSink &onItem) {
    std::size_t executed = 0;
    for (std::size_t i = 0; i < commands.size(); ++i) {
        BatchItemResult item;
        item.index = i;
        item.command = commands[i];

        // 空命令不发给游戏：发包必然失败，还会在反馈里留下一条误导性的记录。
        if (item.command.empty()) {
            item.dispatched = false;
            item.error = "空命令";
            ++executed;
            if (!onItem(item))
                break;
            continue;
        }

        const bool dispatched =
            executeCommandWithGrace(item.command, graceMs, item.feedback, item.error,
                                    item.feedbackCaptured, item.feedbackSuppressed);
        item.dispatched = dispatched;
        // 与 /command 走同一套判定：空反馈不再自动算成功。
        item.verdict = judgeCommandResult(dispatched, item.feedbackCaptured, item.feedback,
                                          item.feedbackSuppressed);
        item.ok = verdictIsOk(item.verdict);

        // 命令泵停了（游戏暂停/加载中/hook 失效）时，后续每条都会等满 3 秒发包超时
        // 且必然失败。这不是「条数太多」，是环境不可用，继续跑毫无意义。
        item.pumpStalled =
            !dispatched && item.error.find("主线程未在 3 秒内发包") != std::string::npos;

        ++executed;
        const bool keepGoing = onItem(item);
        if (!keepGoing || item.pumpStalled)
            break;
    }
    return executed;
}

bool startBridge(const Config &config) {
    if (gRunning.load()) {
        logWarn("服务已在运行");
        return true;
    }
    gConfig = config;
    gRunning.store(true);

    // ---- 捕获统计归零（spec「统计 MUST 在服务每次启动时归零」）----
    //
    // 为什么必须在 startBridge 里显式清零：这些是**进程内累计值**，不持久化，
    // 但热重载（disable → enable）不会重建进程，全局量会带着上一次运行的值
    // 继续累加。调用方拿 /health 的 capture 判断「拿不到反馈是环境问题还是
    // 缺陷」时，混入上一轮的数字会直接把结论带偏。
    //
    // 一并清「连续未捕获」与「上次已记录错误」：前者是判定输入，留着会让
    // 重启后的头几条命令带着旧环境的状态；后者不清会导致重启后同样的
    // 失败原因不再落盘（去重状态跨了会话）。
    gCaptureStats.captured.store(0);
    gCaptureStats.uncaptured.store(0);
    gCaptureStats.fallbackHits.store(0);
    gConsecutiveUncaptured.store(0);
    gDedupeDropped.store(0);
    gFallbackErrors.store(0);
    {
        std::lock_guard<std::mutex> lock(gFallbackLogMutex);
        gLastLoggedFallbackError.clear();
    }

    // 每次启动清空消息历史文件，只保留本次会话的记录
    {
        FILE *file = std::fopen(kMessageLogPath, "w");
        if (file != nullptr) {
            std::fputs("# seq\ttimestamp\ttext\n", file);
            std::fclose(file);
        }
    }
    gMessageFlushRunning.store(true);
    gMessageFlushThread = std::thread(messageFlushLoop);

    gServerThread = std::thread(serverLoop);
    return true;
}

void stopBridge() {
    if (!gRunning.exchange(false))
        return;
    // 唤醒 accept：连一下自己
    if (gListenFd >= 0) {
        const int wake = ::socket(AF_INET, SOCK_STREAM, 0);
        if (wake >= 0) {
            sockaddr_in addr{};
            addr.sin_family = AF_INET;
            addr.sin_port = htons(static_cast<uint16_t>(gConfig.listenPort));
            if (::inet_pton(AF_INET, gConfig.listenAddress.c_str(), &addr.sin_addr) == 1) {
                ::connect(wake, reinterpret_cast<sockaddr *>(&addr), sizeof(addr));
            }
            closeFd(wake);
        }
    }
    if (gServerThread.joinable())
        gServerThread.join();

    gMessageFlushRunning.store(false);
    if (gMessageFlushThread.joinable())
        gMessageFlushThread.join();
}

void setTargets(const game::Targets &targets) {
    gTargets = targets;
}

void setGuiDataPointer(std::uintptr_t guiData) {
    gGuiData.store(guiData);
}

std::uintptr_t capturedGuiData() {
    return gGuiData.load();
}

/**
 * 去重判据的实现在 MessageDedup.cpp：抽成纯函数是为了能在主机上跑单元测试，
 * 不必每次改去重规则都进游戏验证。
 */
void recordGameMessage(const std::string &message, MessageSource source) {
    // 这个函数在游戏主线程被调用（GuiData / TextPacket hook）。
    // 只做内存操作与入队，绝不做文件 IO。
    //
    // 入口再校验一次：hook 侧的过滤是"第一道"，但 recordGameMessage 是
    // 所有消息的唯一汇聚点，放在这里才能保证缓冲区里永远没有非法字节。
    // 非法字节进 nlohmann::json 会让序列化抛 type_error.316，
    // 异常逃出 detached 线程 → std::terminate → 整个游戏进程 abort。
    if (!isValidUtf8(message))
        return;

    const auto nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                           std::chrono::system_clock::now().time_since_epoch())
                           .count();

    std::lock_guard<std::mutex> lock(gMessageMutex);

    // 去重：只与缓冲中最近一条比较，且要求**来源不同**。
    //
    // 为什么不查整个缓冲：重复捕获只会在极短时间内成对出现（实测 4–8ms），
    // 全缓冲查找会把「玩家连发两次相同命令」误合并成一条。
    // 窗口外相同文本照常记录，保证同一命令的重复执行可区分。
    //
    // 为什么必须看来源：命令串行执行、批量等待窗 60ms，连续两条相同命令的
    // 反馈间隔可能只有 40ms，落在 200ms 去重窗内。只看文本会把后一条合法
    // 反馈丢掉。当前实现原先靠「错误命令多半走兜底 500ms 把间隔撑过窗口」
    // 侥幸通过，机制上不安全。
    if (!gMessageLog.empty()) {
        const auto &last = gMessageLog.back();
        if (isDuplicateCapture(last.text, last.timestampMs, last.source, message, nowMs, source,
                               gConfig.dedupeWindowMs)) {
            gDedupeDropped.fetch_add(1);
            return;
        }
    }

    CapturedMessage captured;
    captured.seq = gNextMessageSeq++;
    captured.timestampMs = nowMs;
    captured.text = message;
    captured.source = source;
    gMessageLog.push_back(captured);
    if (gMessageLog.size() > kMessageLogCapacity) {
        gMessageLog.pop_front();
    }

    // 同一条消息也投递给落盘队列（同样只是内存操作）
    {
        std::lock_guard<std::mutex> fileLock(gPendingFileMutex);
        gPendingFileMessages.push_back(captured);
        // 上限保护：服务线程若长时间没取（例如被命令阻塞），
        // 不能让队列无限涨。丢弃最旧的，保证主线程内存可控。
        if (gPendingFileMessages.size() > kMessageLogCapacity) {
            gPendingFileMessages.erase(gPendingFileMessages.begin());
        }
    }
}

void flushMessageLogToFile() {
    // 由服务线程调用：把待落盘的消息一次写进文件。
    std::vector<CapturedMessage> batch;
    {
        std::lock_guard<std::mutex> lock(gPendingFileMutex);
        if (gPendingFileMessages.empty())
            return;
        batch.swap(gPendingFileMessages);
    }

    FILE *file = std::fopen(kMessageLogPath, "a");
    if (file == nullptr)
        return;
    for (const auto &item : batch) {
        std::fprintf(file, "%llu\t%lld\t%s\n", static_cast<unsigned long long>(item.seq),
                     static_cast<long long>(item.timestampMs), item.text.c_str());
    }
    std::fclose(file);
}

std::vector<CapturedMessage> queryMessages(std::uint64_t since, std::size_t limit) {
    std::vector<CapturedMessage> result;
    std::lock_guard<std::mutex> lock(gMessageMutex);
    for (const auto &item : gMessageLog) {
        if (item.seq <= since)
            continue;
        result.push_back(item);
        if (result.size() >= limit)
            break;
    }
    return result;
}

std::uint64_t latestMessageSeq() {
    std::lock_guard<std::mutex> lock(gMessageMutex);
    return gNextMessageSeq > 1 ? gNextMessageSeq - 1 : 0;
}

void pumpCommands() {
    // 先处理待办的兜底补读请求：它比发包更轻，且服务线程正在等它。
    performFallbackRead();

    std::shared_ptr<PendingCommand> pending;
    {
        std::lock_guard<std::mutex> lock(gQueueMutex);
        if (gQueue.empty())
            return;
        pending = gQueue.front();
        gQueue.pop();
    }

    // 发包前记录当前消息序号，之后凡是 seq 更大的消息都是本次命令产生的
    pending->baselineSeq = latestMessageSeq();

    // 发包前记录 GuiData 消息快照，供兜底补读比对。
    //
    // 为什么在发包前、且在主线程取：GuiData 是游戏对象，只有主线程能安全触碰；
    // 快照必须在发包前，否则命令自己的反馈会混进「已知消息」里。
    //
    // 读失败时 snapshotOk 为 false：空快照与「列表本来就没有消息」无法区分，
    // 拿它去比对会把游戏列表里的全部旧消息都当成「本次新增」，把一条陈旧
    // 消息误认成这条命令的反馈。所以失败时 MUST NOT 用这个快照做归属，
    // 也不具备「游戏侧确实没有新消息」这条旁证。
    // 失败原因不在这里写日志——这是主线程。
    std::string snapshotError;
    pending->snapshot = game::readRecentMessages(
        game::currentClientInstance(), static_cast<int>(gConfig.fallbackReadCount), &snapshotError);
    pending->snapshotOk = snapshotError.empty();

    // 只在主线程造包 + 发包，不等待、不睡眠，避免阻塞游戏。
    game::CommandOutcome outcome;
    const bool sent = game::sendCommandAsPlayer(gTargets, game::currentClientInstance(),
                                                pending->command, outcome);

    if (!sent) {
        std::lock_guard<std::mutex> lock(gQueueMutex);
        pending->done = true;
        pending->success = false;
        pending->feedback = outcome.error;
        return;
    }

    // 发包成功。先标记 dispatched，反馈由服务线程稍后补全，
    // 这样主线程不阻塞，又能拿到结果。
    {
        std::lock_guard<std::mutex> lock(gQueueMutex);
        pending->dispatched = true;
    }
}

} // namespace rcb
