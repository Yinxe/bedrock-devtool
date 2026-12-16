#include "Utf8.h"

namespace rcb {
namespace {

/**
 * 校验一个 UTF-8 序列的长度与续字节。
 *
 * @param data 序列起点
 * @param size 剩余可读字节数
 * @param seqLen 输出：该字符占几个字节
 * @return 是否合法
 */
bool checkSequence(const unsigned char *data, std::size_t size, std::size_t &seqLen) {
    const unsigned char b0 = data[0];

    // ASCII：直接放行（含 0x00，控制字符由 looksLikeGameText 单独判断）
    if (b0 < 0x80) {
        seqLen = 1;
        return true;
    }

    std::size_t need = 0;
    unsigned int codepoint = 0;

    if ((b0 & 0xE0) == 0xC0) {
        need = 1;
        codepoint = b0 & 0x1F;
        // 过长编码：C0/C1 只能表示 < 0x80 的值，属非法
        if (codepoint == 0)
            return false;
    } else if ((b0 & 0xF0) == 0xE0) {
        need = 2;
        codepoint = b0 & 0x0F;
    } else if ((b0 & 0xF8) == 0xF0) {
        need = 3;
        codepoint = b0 & 0x07;
    } else {
        // 0x80–0xBF 是续字节，不能做首字节；0xF8 以上是非法首字节
        return false;
    }

    if (size < need + 1)
        return false;

    for (std::size_t i = 1; i <= need; ++i) {
        const unsigned char b = data[i];
        if ((b & 0xC0) != 0x80)
            return false;
        codepoint = (codepoint << 6) | (b & 0x3F);
    }

    // 过长编码（例如用 3 字节表示 < 0x800 的值）
    if (need == 2 && codepoint < 0x800)
        return false;
    if (need == 3 && codepoint < 0x10000)
        return false;

    // UTF-16 代理区，不允许出现在 UTF-8 里
    if (codepoint >= 0xD800 && codepoint <= 0xDFFF)
        return false;

    // Unicode 上限
    if (codepoint > 0x10FFFF)
        return false;

    seqLen = need + 1;
    return true;
}

} // namespace

bool isValidUtf8(const char *data, std::size_t size) {
    if (data == nullptr)
        return size == 0;

    const auto *bytes = reinterpret_cast<const unsigned char *>(data);
    std::size_t i = 0;
    while (i < size) {
        std::size_t seqLen = 0;
        if (!checkSequence(bytes + i, size - i, seqLen))
            return false;
        i += seqLen;
    }
    return true;
}

bool isValidUtf8(const std::string &text) {
    return isValidUtf8(text.data(), text.size());
}

bool looksLikeGameText(const std::string &text) {
    // 单字符消息没有实际信息量，且更可能是探测到的垃圾
    if (text.size() < 2)
        return false;

    if (!isValidUtf8(text))
        return false;

    for (const unsigned char c : text) {
        if (c < 0x20) {
            // 只允许换行与制表符；其余控制字符（含 0x1B ESC）视为垃圾
            if (c != '\n' && c != '\t')
                return false;
        }
    }
    return true;
}

} // namespace rcb
