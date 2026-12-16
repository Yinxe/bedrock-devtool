#include "VersionAdapter.h"

#include <array>

namespace rcb::game {
namespace {

/**
 * 内容日志入口的适配条目。
 *
 * 1.26.52.3 实测（离线静态分析，2026-12-04）：
 *   ContentLogFileEndPoint typeinfo = 0x1326ce38
 *   虚表地址点                      = 0x1326c990
 *   槽位 2                          = 0x128a82e0（日志入口）
 *   级别解码函数                    = 0x128e5968（cmp w0,#3，表 @0x132702f0）
 *   区域解码函数                    = 0x128e598c（cmp w0,#0x28，表 @0x13270390）
 *
 * 两个解码函数的字节特征用「前缀 + 通配 adrp + 后缀」组成：
 * 中间的 adrp 立即数随链接布局变化，因此留 4 字节通配。
 * 加长到含 `add x8,x8,#表偏移` 与 `ldr x0,[x8,w0,uxtw #3]; ret` 后，
 * 在 .text 段内各自唯一命中（短前缀会命中 5 处，故必须加长）。
 *
 * 重要：这些特征必须与其他目标的特征**合并成一次批量扫描**。
 * preloader 的 resolveSignature 是单条接口，每条都要遍历整个可执行段
 * （约 196 MB）；逐条调用会成倍放大耗时。2026-12-04 真机 ANR 就是
 * 7 条各自扫描导致的（栈顶 pl::memory::resolveSignatures）。
 * 批量接口 resolveSignatures 把所有模式编译成一组，只遍历一遍。
 */
constexpr std::array<ContentLogAdapter, 1> kAdapters{{
    {
        "22ContentLogFileEndPoint",
        2,
        // 1F 0C 00 71  cmp  w0, #0x3
        // A8 00 00 54  b.hi 越界分支
        // ?? ?? ?? ??  adrp x8, <表页>
        // 08 C1 0B 91  add  x8, x8, #0x2f0
        // 00 59 60 F8  ldr  x0, [x8, w0, uxtw #3]
        // C0 03 5F D6  ret
        "1F 0C 00 71 A8 00 00 54 ? ? ? ? 08 C1 0B 91 00 59 60 F8 C0 03 5F D6",
        // 1F A0 00 71  cmp  w0, #0x28
        // A8 00 00 54  b.hi 越界分支
        // ?? ?? ?? ??  adrp x8, <表页>
        // 08 41 0C 91  add  x8, x8, #0x310
        // 00 59 60 F8  ldr  x0, [x8, w0, uxtw #3]
        // C0 03 5F D6  ret
        "1F A0 00 71 A8 00 00 54 ? ? ? ? 08 41 0C 91 00 59 60 F8 C0 03 5F D6",
        3,
        0x28,
        "1.26.52.*",
    },
}};

} // namespace

const ContentLogAdapter *contentLogAdapters(std::size_t &count) {
    count = kAdapters.size();
    return kAdapters.data();
}

} // namespace rcb::game
