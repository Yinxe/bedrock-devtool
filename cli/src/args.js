/**
 * 命令行参数解析。
 *
 * 选项可以写在命令前或命令后；`--` 之后全部按位置参数处理。
 * 遇到未知选项直接报错，避免拼错选项时静默被忽略。
 */

const VALUE_OPTIONS = new Set([
  'url',
  'host',
  'port',
  'token',
  'timeout',
  'file',
  'limit',
  'since',
  'config',
  'lines',
  'grep',
  'wait',
])

const BOOLEAN_OPTIONS = new Set([
  'json',
  'pretty',
  'help',
  'version',
  'no-config',
  'all',
  'follow',
])

const ALIASES = {
  '-u': 'url',
  '-t': 'token',
  '-f': 'file',
  '-h': 'help',
  '-V': 'version',
  '-j': 'json',
}

/** 用法错误（退出码 2）。 */
export class UsageError extends Error {
  constructor(message) {
    super(message)
    this.name = 'UsageError'
  }
}

/**
 * 解析 argv（不含 node 与脚本路径）。
 *
 * @param {string[]} argv
 * @returns {{ command: string | undefined, args: string[], options: Record<string, string | boolean> }}
 */
export function parseArgs(argv) {
  const options = {}
  const positionals = []
  let onlyPositionals = false

  for (let i = 0; i < argv.length; i++) {
    const arg = argv[i]

    if (onlyPositionals) {
      positionals.push(arg)
      continue
    }
    if (arg === '--') {
      onlyPositionals = true
      continue
    }
    if (arg === '-') {
      // 单独一个 - 表示从 stdin 读取，属于位置参数。
      positionals.push(arg)
      continue
    }

    if (arg.startsWith('--')) {
      const eq = arg.indexOf('=')
      const name = eq >= 0 ? arg.slice(2, eq) : arg.slice(2)
      if (BOOLEAN_OPTIONS.has(name)) {
        if (eq >= 0) throw new UsageError(`选项 --${name} 不接受取值`)
        options[name] = true
        continue
      }
      if (VALUE_OPTIONS.has(name)) {
        let value
        if (eq >= 0) {
          value = arg.slice(eq + 1)
        } else {
          value = argv[++i]
          if (value === undefined) throw new UsageError(`选项 --${name} 缺少取值`)
        }
        options[name] = value
        continue
      }
      throw new UsageError(`未知选项：--${name}`)
    }

    if (arg.startsWith('-') && arg.length > 1) {
      const name = ALIASES[arg]
      if (!name) throw new UsageError(`未知选项：${arg}`)
      if (BOOLEAN_OPTIONS.has(name)) {
        options[name] = true
        continue
      }
      const value = argv[++i]
      if (value === undefined) throw new UsageError(`选项 ${arg} 缺少取值`)
      options[name] = value
      continue
    }

    positionals.push(arg)
  }

  const [command, ...args] = positionals
  return { command, args, options }
}

/**
 * 解析整数选项，非法时报用法错误。
 *
 * @param {string} name 选项名（用于错误信息）
 * @param {string | undefined} raw 原始字符串
 * @param {{ min?: number, max?: number }} [range]
 */
export function parseIntegerOption(name, raw, { min, max } = {}) {
  if (!/^\d+$/.test(String(raw))) {
    throw new UsageError(`选项 --${name} 必须是非负整数，收到：${raw}`)
  }
  const value = Number(raw)
  if (!Number.isSafeInteger(value)) {
    throw new UsageError(`选项 --${name} 数值过大：${raw}`)
  }
  if (min !== undefined && value < min) {
    throw new UsageError(`选项 --${name} 不能小于 ${min}，收到：${raw}`)
  }
  if (max !== undefined && value > max) {
    throw new UsageError(`选项 --${name} 不能大于 ${max}，收到：${raw}`)
  }
  return value
}
