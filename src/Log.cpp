#include "Log.h"

#include "FileLog.h"

namespace rcb {
namespace {

pl::log::Logger *gLogger = nullptr;

/** 兜底 logger，在 setLogger 之前使用。 */
pl::log::Logger &fallbackLogger() {
    static pl::log::Logger logger("BedrockDevTool");
    return logger;
}

} // namespace

void setLogger(pl::log::Logger &logger) {
    gLogger = &logger;
}

pl::log::Logger &log() {
    return gLogger != nullptr ? *gLogger : fallbackLogger();
}

void logInfo(const std::string &message) {
    log().info("{}", message);
    fileLog("INFO", message.c_str());
}

void logWarn(const std::string &message) {
    log().warn("{}", message);
    fileLog("WARN", message.c_str());
}

void logError(const std::string &message) {
    log().error("{}", message);
    fileLog("ERROR", message.c_str());
}

void logDebug(const std::string &message) {
    log().debug("{}", message);
    fileLog("DEBUG", message.c_str());
}

} // namespace rcb
