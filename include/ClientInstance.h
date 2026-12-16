#pragma once

/**
 * @file ClientInstance.h
 * @brief 捕获并持有当前客户端实例与本地玩家。
 *
 * 游戏没有导出「取客户端实例」的函数。目标版本 1.26.52.3 上
 * ClientInstance::update 的字节签名已失效（实测 0 命中），但
 * ClientInstance::getLocalPlayer 的签名可命中（实测 1 处）。
 *
 * 因此这里 hook getLocalPlayer：
 *   - 第一个参数（this）就是 ClientInstance*
 *   - 返回值就是 LocalPlayer*
 * 一次 hook 同时拿到两个目标，且该函数在游戏运行期被高频调用，
 * 捕获时机稳定。
 */

#include <cstdint>

#include "GameAccess.h"

namespace rcb::game {

/**
 * 安装 getLocalPlayer 的 hook，开始捕获客户端实例与本地玩家。
 *
 * @param targets 已定位的目标
 * @return hook 是否安装成功
 */
bool startClientCapture(const Targets &targets);

/** 卸载 hook。 */
void stopClientCapture();

/**
 * 取得当前客户端实例。
 *
 * @return 客户端实例指针；未捕获到时返回 nullptr
 */
void *currentClientInstance();

/**
 * 取得当前本地玩家。
 *
 * @return 本地玩家指针；未进入世界时返回 nullptr
 */
void *currentLocalPlayer();

/** 是否已捕获到客户端实例。 */
[[nodiscard]] bool clientReady();

/** 是否已捕获到本地玩家（即已进入世界）。 */
[[nodiscard]] bool playerReady();

} // namespace rcb::game
