/**
 * 设备路径与实时日志读取。
 *
 * 路径集中定义在这里：模组（GameLog.cpp / FileLog.cpp）与本 CLI 必须指向
 * 同一批目录，换设备时只改一处。默认值对应 LeviLauncher + Android 手机。
 */

import { existsSync, readFileSync, readdirSync, statSync } from 'node:fs'
import path from 'node:path'

export const LAUNCHER_DIR = '/sdcard/Android/media/org.levimc.launcher'
export const MOJANG_DIR = `${LAUNCHER_DIR}/minecraft/_shared/external/games/com.mojang`

/** 实时日志文件名前缀，由模组 GameLog.cpp 写入。 */
export const REALTIME_LOG_PREFIX = 'RealtimeGameLog-'

/** 全部设备路径。 */
export function devicePaths() {
  return {
    launcherDir: LAUNCHER_DIR,
    mojangDir: MOJANG_DIR,
    developmentBehaviorPacks: `${MOJANG_DIR}/development_behavior_packs`,
    developmentResourcePacks: `${MOJANG_DIR}/development_resource_packs`,
    behaviorPacks: `${MOJANG_DIR}/behavior_packs`,
    resourcePacks: `${MOJANG_DIR}/resource_packs`,
    worldsDir: `${MOJANG_DIR}/minecraftWorlds`,
    logsDir: `${MOJANG_DIR}/logs`,
    realtimeLogPrefix: REALTIME_LOG_PREFIX,
    modLog: `${LAUNCHER_DIR}/bedrock-devtool.log`,
    messagesLog: `${LAUNCHER_DIR}/bedrock-devtool-messages.log`,
    launcherModsDir: `${LAUNCHER_DIR}/minecraft/com.mojang.minecraftpe/mods`,
  }
}

/**
 * 找最新的实时游戏日志（按修改时间，不按文件名）。
 *
 * 模组每次启动生成一份 `RealtimeGameLog-<日期>_<时间>-<构建>.txt`，保留最近 5 份。
 * 返回 null 表示日志目录不存在或还没有日志。
 *
 * @param {string} [logsDir]
 * @returns {{ path: string, name: string, mtimeMs: number, size: number } | null}
 */
export function latestRealtimeLog(logsDir = devicePaths().logsDir) {
  let names
  try {
    names = readdirSync(logsDir)
  } catch {
    return null
  }
  let best = null
  for (const name of names) {
    if (!name.startsWith(REALTIME_LOG_PREFIX) || !name.endsWith('.txt')) continue
    const full = path.join(logsDir, name)
    let stat
    try {
      stat = statSync(full)
    } catch {
      continue
    }
    if (!stat.isFile()) continue
    if (!best || stat.mtimeMs > best.mtimeMs) {
      best = { path: full, name, mtimeMs: stat.mtimeMs, size: stat.size }
    }
  }
  return best
}

/** 检查各目录/文件是否存在，返回带存在标记的对象。 */
export function inspectPaths() {
  const paths = devicePaths()
  const latest = latestRealtimeLog(paths.logsDir)
  return {
    ...paths,
    latestRealtimeLog: latest ? latest.path : null,
    exists: {
      mojangDir: existsSync(paths.mojangDir),
      developmentBehaviorPacks: existsSync(paths.developmentBehaviorPacks),
      developmentResourcePacks: existsSync(paths.developmentResourcePacks),
      logsDir: existsSync(paths.logsDir),
      modLog: existsSync(paths.modLog),
      messagesLog: existsSync(paths.messagesLog),
    },
  }
}

/** 按行过滤：优先按正则（不区分大小写），正则非法时退化为子串匹配。 */
export function filterLines(lines, pattern) {
  if (!pattern) return lines
  let regex = null
  try {
    regex = new RegExp(pattern, 'i')
  } catch {
    regex = null
  }
  return lines.filter((line) => (regex ? regex.test(line) : line.includes(pattern)))
}

/**
 * 读取日志文件最后若干行（可按模式过滤）。
 *
 * @param {string} file
 * @param {{ lines?: number, grep?: string }} [options]
 * @returns {string[]}
 */
export function readLogTail(file, { lines = 50, grep } = {}) {
  const text = readFileSync(file, 'utf8')
  let rows = text.split(/\r?\n/)
  if (rows.length > 0 && rows[rows.length - 1] === '') rows.pop()
  rows = filterLines(rows, grep)
  return lines > 0 ? rows.slice(-lines) : rows
}
