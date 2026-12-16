#include "FileLog.h"

#include <cstdio>
#include <ctime>

namespace rcb {
namespace {

/**
 * 日志文件路径。
 *
 * 选在 /sdcard/Android/media/org.levimc.launcher/ 下：
 *   - proot 可直接读取（实测该目录可读写）
 *   - 与 mod 同进程的启动器有 sdcard_rw 权限，能写
 * 不用 /data/data/.../cache 是因为 proot 进不去。
 */
constexpr const char *kLogPath = "/sdcard/Android/media/org.levimc.launcher/bedrock-devtool.log";

/** 写一行，不依赖任何 C++ 标准库容器。 */
void writeLine(const char *level, const char *message) noexcept {
    FILE *f = std::fopen(kLogPath, "a");
    if (f == nullptr)
        return;

    const std::time_t now = std::time(nullptr);
    std::tm tm{};
    localtime_r(&now, &tm);
    std::fprintf(f, "%02d:%02d:%02d [%s] %s\n", tm.tm_hour, tm.tm_min, tm.tm_sec, level, message);
    std::fclose(f);
}

} // namespace

void fileLog(const char *level, const char *message) noexcept {
    writeLine(level, message);
}

const char *fileLogPath() noexcept {
    return kLogPath;
}

void fileLogRaw(const char *level, const char *message) noexcept {
    writeLine(level, message);
}

void resetFileLog() noexcept {
    FILE *f = std::fopen(kLogPath, "w");
    if (f == nullptr)
        return;
    std::fputs("=== Bedrock DevTool ===\n", f);
    std::fclose(f);
    writeLine("INFO", "日志已初始化");
}

} // namespace rcb
