#include "FeedbackVerdict.h"

#include <cctype>
#include <string>
#include <vector>

namespace rcb {
namespace {

/** 把命令拆成小写 token（去前导斜杠、去多余空白）。 */
std::vector<std::string> commandTokens(const std::string &command) {
    std::vector<std::string> tokens;
    std::size_t i = 0;
    const std::size_t size = command.size();
    while (i < size) {
        while (i < size && (command[i] == ' ' || command[i] == '\t'))
            ++i;
        if (i < size && command[i] == '/' && tokens.empty())
            ++i;
        std::string token;
        while (i < size && command[i] != ' ' && command[i] != '\t') {
            token.push_back(static_cast<char>(::tolower(static_cast<unsigned char>(command[i]))));
            ++i;
        }
        if (!token.empty())
            tokens.push_back(std::move(token));
    }
    return tokens;
}

/** 去掉 `minecraft:` 命名空间前缀。 */
std::string stripNamespace(const std::string &token) {
    constexpr const char *kNamespace = "minecraft:";
    constexpr std::size_t kNamespaceLength = 10;
    if (token.size() > kNamespaceLength && token.compare(0, kNamespaceLength, kNamespace) == 0)
        return token.substr(kNamespaceLength);
    return token;
}

} // namespace

CommandVerdict judgeCommand(bool dispatched, bool feedbackCaptured, bool looksLikeError,
                            bool feedbackSuppressed) {
    // 包都没发出去：确定失败。
    if (!dispatched)
        return CommandVerdict::Failure;

    // 抓到了文本：按文本内容判。
    if (feedbackCaptured)
        return looksLikeError ? CommandVerdict::Failure : CommandVerdict::Success;

    // 没抓到文本，且没有独立旁证证明「游戏侧确实没有产生提示」→ 无法确认。
    if (!feedbackSuppressed)
        return CommandVerdict::Unconfirmed;

    // 没抓到文本，但已有独立旁证确认游戏侧没有新消息 → 属于静默成功。
    return CommandVerdict::Success;
}

bool verdictIsOk(CommandVerdict verdict) {
    return verdict == CommandVerdict::Success;
}

const char *verdictName(CommandVerdict verdict) {
    switch (verdict) {
    case CommandVerdict::Success: return "success";
    case CommandVerdict::Failure: return "failure";
    case CommandVerdict::Unconfirmed: return "unconfirmed";
    }
    return "unconfirmed";
}

bool commandAlwaysProducesFeedback(const std::string &command) {
    auto tokens = commandTokens(command);
    if (tokens.empty())
        return false;

    // `execute ... run <子命令>`：真正产生输出的是 run 后面那条，
    // 只看首 token 会把 `execute as @a run say hi` 误判成「无反馈命令」。
    // 嵌套 execute 一并剥掉（`execute ... run execute ... run say hi`）。
    std::size_t position = 0;
    while (stripNamespace(tokens[position]) == "execute") {
        std::size_t runAt = position + 1;
        while (runAt < tokens.size() && stripNamespace(tokens[runAt]) != "run")
            ++runAt;
        if (runAt >= tokens.size() - 1)
            return false; // execute 后面没有子命令，无从判断
        position = runAt + 1;
    }

    const std::string verb = stripNamespace(tokens[position]);
    // 只列「直接把文本推进聊天栏」的命令。它们不经过 sendCommandFeedback
    // 这条 gamerule，因此任何环境下都该在消息列表里留下一条；
    // 拿不到就是捕获链路坏了。
    return verb == "say" || verb == "tell" || verb == "msg" || verb == "w" || verb == "me" ||
           verb == "tellraw";
}

bool isFeedbackSuppressed(bool everCaptured, bool hasFeedbackCapableCommand,
                          bool silenceConfirmed) {
    // 抓到过任意一条反馈就证明环境会产生提示：此后的空反馈只能是漏抓。
    // 这条不再需要「连续 N 条」作前提——要求抓到过之后一律不算成功。
    if (everCaptured)
        return false;

    // 命令本身必定产生可见文本却没拿到 → 捕获链路失效，不是环境静默。
    if (hasFeedbackCapableCommand)
        return false;

    // 没有独立旁证（兜底补读没成功执行）时无法区分「环境静默」与「捕获失效」，
    // 按「无法确认」处理。这是修掉同义反复的关键：捕获链路整体失效时
    // 这条为假，于是不会出现「从第 N 条起全报成功」。
    if (!silenceConfirmed)
        return false;

    return true;
}

} // namespace rcb
