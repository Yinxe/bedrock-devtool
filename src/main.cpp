#include "FileLog.h"
#include "Mod.h"

#include <pl/Mod.hpp>

// 向 preloader 注册生命周期对象。
// 宏展开为 extern "C" PLGetModRegistration()，是启动器发现 mod 的唯一入口。
//
// 这里不能直接写日志：PL_REGISTER_MOD 展开后是一个返回注册结构的函数，
// 插入语句需要绕开宏。因此在 Mod 的构造函数里写第一行日志，
// 构造函数在 materializeModInstance 时被调用，早于 load()。
PL_REGISTER_MOD(rcb::Mod, rcb::Mod::instance());
