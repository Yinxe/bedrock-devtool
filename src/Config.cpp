#include "Config.h"

#include "FileLog.h"
#include "Log.h"
#include "NativeModAccess.h"

#include <fstream>

#include <nlohmann/json.hpp>

namespace rcb {
namespace {

/**
 * 从 JSON 里读一个整数。
 *
 * 兼容整数、浮点、字符串三种写法——启动器编辑器会把整数存成浮点，
 * 直接用 get<int>() 会抛类型错误。
 */
int readInt(const nlohmann::json &json, const char *key, int fallback) {
    if (!json.contains(key))
        return fallback;
    const auto &value = json[key];
    try {
        if (value.is_number_integer())
            return value.get<int>();
        if (value.is_number_float())
            return static_cast<int>(value.get<double>());
        if (value.is_string()) {
            const std::string text = value.get<std::string>();
            if (text.empty())
                return fallback;
            return std::stoi(text);
        }
    } catch (...) {
        // 值不是可解析的数字（类型不符或溢出），退回默认值。
        // 这里不重抛：配置项损坏不应该让整个模组加载失败。
        logWarn(std::string("配置项 ") + key + " 的值无法解析为整数，使用默认值");
    }
    return fallback;
}

/** 把配置写回文件（内部实现）。 */
bool writeConfigFile(const Config &config, const std::string &path) {
    // 端口与超时写成字符串而不是整数。
    // 启动器的通用 JSON 编辑器会把整数当浮点处理，19133 会显示成 19133.0，
    // 用户看到就以为坏了。写成字符串 "19133" 能保持原样。
    nlohmann::json out;
    out["listenAddress"] = config.listenAddress;
    out["listenPort"] = std::to_string(config.listenPort);
    out["token"] = config.token;
    out["commandTimeoutMs"] = std::to_string(config.commandTimeoutMs);
    out["batchGraceMs"] = std::to_string(config.batchGraceMs);
    out["fallbackGraceMs"] = std::to_string(config.fallbackGraceMs);
    out["maxBodyBytes"] = std::to_string(config.maxBodyBytes);
    out["dedupeWindowMs"] = std::to_string(config.dedupeWindowMs);
    out["fallbackReadCount"] = std::to_string(config.fallbackReadCount);
    out["readTimeoutMs"] = std::to_string(config.readTimeoutMs);
    out["maxConnections"] = std::to_string(config.maxConnections);
    out["realtimeGameLog"] = config.realtimeGameLog;

    std::ofstream file(path);
    if (!file)
        return false;
    file << out.dump(2) << '\n';
    return static_cast<bool>(file);
}

} // namespace

bool loadConfig(Config &out, std::string &error) {
    out = Config{};
    error.clear();

    // 配置目录由启动器提供，形如 <mod root>/config
    std::string path;
    if (nativeModAvailable()) {
        path = nativeModConfigPath();
    }
    if (path.empty()) {
        error = "无法取得配置目录路径";
        return false;
    }

    bool needWriteBack = false;

    std::ifstream file(path);
    if (!file) {
        // 配置文件不存在：用默认值（监听 0.0.0.0，无 token）
        logWarn("配置文件不存在，将创建：" + path);
        out.token.clear();
        needWriteBack = true;
    } else {
        try {
            const auto parsed = nlohmann::json::parse(file);
            out.listenAddress = parsed.value("listenAddress", std::string("0.0.0.0"));
            out.token = parsed.value("token", std::string());

            // 端口与超时兼容三种写法：
            //   19133（整数）、19133.0（启动器编辑器把整数存成浮点）、"19133"（字符串）
            out.listenPort = readInt(parsed, "listenPort", 19133);
            out.commandTimeoutMs = readInt(parsed, "commandTimeoutMs", 400);
            // 批量等待窗与请求体上限：缺失时用默认值，不回写用户配置。
            out.batchGraceMs = readInt(parsed, "batchGraceMs", 60);
            // 兜底补读等待上限：旧配置没有这个键，缺失时用默认 120。
            out.fallbackGraceMs = readInt(parsed, "fallbackGraceMs", 120);
            out.maxBodyBytes = readInt(parsed, "maxBodyBytes", 1048576);
            // 反馈捕获的两项：缺失时用默认值，不回写用户配置。
            out.dedupeWindowMs = readInt(parsed, "dedupeWindowMs", 200);
            out.fallbackReadCount = readInt(parsed, "fallbackReadCount", 8);
            // 连接约束：缺失时用默认值（实测取值，见 Config.h 注释）。
            out.readTimeoutMs = readInt(parsed, "readTimeoutMs", 3000);
            out.maxConnections = readInt(parsed, "maxConnections", 64);
            // 开关默认开启：缺失时保持 true，不要因为旧配置没这个字段就关掉功能。
            out.realtimeGameLog = parsed.value("realtimeGameLog", true);
        } catch (const std::exception &ex) {
            error = std::string("配置解析失败：") + ex.what();
            return false;
        }

        // token 为空是允许的：表示不启用鉴权。
        // 需要保护的场景由用户自己在配置里填 token。
    }

    // 取值范围兜底：负数或过大的值会让去重窗口/补读条数失去意义
    // （负窗口等于关掉去重，超大窗口会把玩家连发的相同命令误合并）。
    if (out.dedupeWindowMs < 0)
        out.dedupeWindowMs = 0;
    if (out.dedupeWindowMs > 5000)
        out.dedupeWindowMs = 5000;
    if (out.fallbackReadCount < 1)
        out.fallbackReadCount = 1;
    if (out.fallbackReadCount > 64)
        out.fallbackReadCount = 64;
    // 兜底等待上限夹取到 1–5000：0 或负数等于让兜底永不生效（捕获链路失效时
    // 唯一能拿到文本的路径被关掉），过大则让批量耗时重新进入分钟级。
    out.fallbackGraceMs = clampFallbackGraceMs(out.fallbackGraceMs);
    // 非正数回落默认值：0 或负数会让「超时/上限」失去意义
    // （0 超时等于立即断开，0 上限等于拒绝一切请求）。
    if (out.readTimeoutMs <= 0)
        out.readTimeoutMs = 3000;
    if (out.readTimeoutMs > 60000)
        out.readTimeoutMs = 60000;
    if (out.maxConnections <= 0)
        out.maxConnections = 64;
    if (out.maxConnections > 4096)
        out.maxConnections = 4096;

    if (needWriteBack) {
        if (writeConfigFile(out, path)) {
            logInfo("配置已写入：" + path);
        } else {
            logError("配置写入失败：" + path);
        }
    }

    if (out.token.empty()) {
        logInfo("未设置访问令牌：接口无需鉴权即可调用");
    } else {
        // 只记事实，不记内容：日志落在 /sdcard（proot、adb、文件管理器都可读），
        // 写入令牌等于把凭据明文暴露给任何具备该目录读权限的工具。
        // 日志的用途是让排查者知道「当前是哪种鉴权状态」，令牌内容对此零贡献；
        // 连长度也不记——长度对排查无用，却仍是凭据的元信息。
        logInfo("已配置访问令牌：接口需要鉴权");
    }
    return true;
}

bool saveConfig(const Config &config, const std::string &path) {
    return writeConfigFile(config, path);
}

int clampFallbackGraceMs(int value) {
    // 下界 1 而不是 0：0 等于关掉兜底，而兜底是捕获链路失效时唯一能拿到
    // 文本的路径。上界 5000：再大就让批量耗时重新进入分钟级。
    if (value < 1)
        return 1;
    if (value > 5000)
        return 5000;
    return value;
}

int fallbackWaitWindowMs(int fallbackGraceMs, int graceMs) {
    const int clamped = clampFallbackGraceMs(fallbackGraceMs);
    // 取 max 而不是固定值：兜底 MUST NOT 比主等待窗短，否则「主路径等 400ms、
    // 兜底只等 120ms」会让慢反馈在主路径已经放弃、兜底又提前超时的夹缝里丢失。
    return graceMs > clamped ? graceMs : clamped;
}

} // namespace rcb
