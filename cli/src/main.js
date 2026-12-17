/**
 * CLI 主流程：解析参数 → 读取配置 → 构造客户端 → 执行命令 → 返回退出码。
 *
 * 所有 I/O 通过参数注入，便于在测试里替换 stdin/stdout/fetch。
 */

import { existsSync, readFileSync, statSync } from 'node:fs'
import path from 'node:path'
import { fileURLToPath } from 'node:url'
import { parseArgs, parseIntegerOption, UsageError } from './args.js'
import { BedrockClient, BridgeError, normalizeBaseUrl } from './client.js'
import { HELP, VERSION } from './help.js'
import {
  devicePaths,
  filterLines,
  inspectPaths,
  latestRealtimeLog,
  readLogTail,
} from './paths.js'
import {
  formatBatchAborted,
  formatBatchItem,
  formatBatchSummary,
  formatCommandResult,
  formatEndpoints,
  formatHealth,
  formatMessages,
  formatPaths,
  formatReloadResult,
  formatScripteventResult,
} from './output.js'

export const EXIT_OK = 0
export const EXIT_COMMAND_FAILED = 1
export const EXIT_USAGE = 2
export const EXIT_GAME_NOT_READY = 3

const DEFAULT_PORT = '19133'
const DEFAULT_TIMEOUT_MS = 15000

/** 去掉命令开头的前导斜杠与首尾空白。 */
export function cleanCommand(raw) {
  return String(raw).trim().replace(/^\/+/, '')
}

/** 把主机名里的通配监听地址换成可连接地址，并给 IPv6 加方括号。 */
function connectableHost(host) {
  let value = String(host ?? '').trim()
  if (!value || value === '0.0.0.0' || value === '::' || value === '[::]') value = '127.0.0.1'
  if (value === '::1') value = '[::1]'
  else if (value.includes(':') && !value.startsWith('[')) value = `[${value}]`
  return value
}

/**
 * 读取 config/config.json（项目自带配置）。
 *
 * 显式 --config 找不到时报错；自动查找找不到时静默忽略。
 */
export function loadConfigFile(options, cwd) {
  if (options['no-config']) return null

  if (options.config) {
    const file = path.resolve(cwd, options.config)
    try {
      return JSON.parse(readFileSync(file, 'utf8'))
    } catch (error) {
      throw new UsageError(`无法读取配置文件 ${file}：${error.message}`)
    }
  }

  const candidates = [
    fileURLToPath(new URL('../../config/config.json', import.meta.url)),
    path.resolve(cwd, 'config/config.json'),
  ]
  for (const file of candidates) {
    try {
      const data = JSON.parse(readFileSync(file, 'utf8'))
      if (data && typeof data === 'object') return data
    } catch {
      // 自动查找失败就继续找下一个
    }
  }
  return null
}

/**
 * 决定连接地址、令牌与默认超时。
 *
 * 优先级：命令行选项 > 环境变量 > config.json > 内置默认值。
 */
export function resolveConnection(options, config, env) {
  const configHost = typeof config?.listenAddress === 'string' ? config.listenAddress : ''
  const configPort =
    config?.listenPort !== undefined && config?.listenPort !== null
      ? String(config.listenPort)
      : ''

  let baseUrl = ''
  if (options.url) {
    baseUrl = options.url
  } else if (options.host || options.port) {
    const host = connectableHost(options.host || configHost || '127.0.0.1')
    baseUrl = `http://${host}:${options.port || configPort || DEFAULT_PORT}`
  } else if (env.BEDROCK_DEVTOOL_URL) {
    baseUrl = env.BEDROCK_DEVTOOL_URL
  } else if (configHost) {
    baseUrl = `http://${connectableHost(configHost)}:${configPort || DEFAULT_PORT}`
  } else {
    baseUrl = `http://127.0.0.1:${configPort || DEFAULT_PORT}`
  }
  baseUrl = normalizeBaseUrl(baseUrl)

  const token =
    options.token ??
    env.BEDROCK_DEVTOOL_TOKEN ??
    (typeof config?.token === 'string' ? config.token : '')

  let timeoutMs = DEFAULT_TIMEOUT_MS
  if (options.timeout !== undefined) {
    timeoutMs = parseIntegerOption('timeout', options.timeout, { min: 1 })
  } else if (env.BEDROCK_DEVTOOL_TIMEOUT_MS) {
    timeoutMs = parseIntegerOption('BEDROCK_DEVTOOL_TIMEOUT_MS', env.BEDROCK_DEVTOOL_TIMEOUT_MS, {
      min: 1,
    })
  }

  return { baseUrl, token: String(token ?? ''), timeoutMs }
}

/** 读取整个输入流为字符串。 */
async function readStream(stream) {
  const chunks = []
  for await (const chunk of stream) {
    chunks.push(typeof chunk === 'string' ? Buffer.from(chunk) : Buffer.from(chunk))
  }
  return Buffer.concat(chunks).toString('utf8')
}

/** 把文本解析成命令数组：JSON 字符串数组，或每行一条。 */
export function parseCommandText(text) {
  const trimmed = String(text ?? '').trim()
  if (!trimmed) return []
  if (trimmed.startsWith('[') || trimmed.startsWith('{')) {
    let parsed
    try {
      parsed = JSON.parse(trimmed)
    } catch (error) {
      throw new UsageError(`命令数组不是合法 JSON：${error.message}`)
    }
    if (!Array.isArray(parsed) || parsed.some((item) => typeof item !== 'string')) {
      throw new UsageError('JSON 输入必须是字符串数组')
    }
    return parsed.map(cleanCommand).filter(Boolean)
  }
  return trimmed
    .split(/\r?\n/)
    .map((line) => line.trim())
    .filter((line) => line && !line.startsWith('#'))
    .map(cleanCommand)
    .filter(Boolean)
}

async function resolveSingleCommand(args, options, stdin, cwd) {
  let text
  if (options.file) {
    try {
      text = readFileSync(path.resolve(cwd, options.file), 'utf8')
    } catch (error) {
      throw new UsageError(`无法读取命令文件 ${options.file}：${error.message}`)
    }
  } else if (args.length > 0 && args[0] === '-') {
    text = await readStream(stdin)
  } else if (args.length > 0) {
    text = args.join(' ')
  } else {
    if (stdin.isTTY) throw new UsageError('缺少命令内容：请传入命令参数、-f 文件或通过管道输入')
    text = await readStream(stdin)
  }
  const lines = String(text)
    .split(/\r?\n/)
    .map((line) => line.trim())
    .filter((line) => line && !line.startsWith('#'))
  if (lines.length === 0) throw new UsageError('命令内容为空')
  if (lines.length > 1) {
    throw new UsageError('单条命令里出现了多行；执行多条命令请改用 commands')
  }
  const command = cleanCommand(lines[0])
  if (!command) throw new UsageError('命令内容为空')
  return command
}

async function resolveBatchCommands(args, options, stdin, cwd) {
  let text
  if (options.file) {
    try {
      text = readFileSync(path.resolve(cwd, options.file), 'utf8')
    } catch (error) {
      throw new UsageError(`无法读取命令文件 ${options.file}：${error.message}`)
    }
  } else if (args.length > 0 && args[0] === '-') {
    text = await readStream(stdin)
  } else if (args.length > 0) {
    return args.map(cleanCommand).map((command) => {
      if (!command) throw new UsageError('commands 中存在空命令')
      return command
    })
  } else {
    if (stdin.isTTY) throw new UsageError('缺少命令内容：请传入命令参数、-f 文件或通过管道输入')
    text = await readStream(stdin)
  }
  const commands = parseCommandText(text)
  if (commands.length === 0) throw new UsageError('命令列表为空')
  return commands
}

function printJson(write, value, pretty) {
  write(JSON.stringify(value, null, pretty ? 2 : 0) + '\n')
}

/**
 * 运行 CLI。
 *
 * @param {string[]} argv
 * @param {{
 *   stdin?: NodeJS.ReadableStream & { isTTY?: boolean },
 *   stdout?: { write(text: string): unknown },
 *   stderr?: { write(text: string): unknown },
 *   env?: Record<string, string | undefined>,
 *   fetchImpl?: typeof fetch,
 *   cwd?: string,
 * }} [io]
 * @returns {Promise<number>} 退出码
 */
export async function run(argv, io = {}) {
  const stdin = io.stdin ?? process.stdin
  const stdout = io.stdout ?? process.stdout
  const stderr = io.stderr ?? process.stderr
  const env = io.env ?? process.env
  const fetchImpl = io.fetchImpl ?? globalThis.fetch
  const cwd = io.cwd ?? process.cwd()
  const write = (text) => stdout.write(text)
  const writeErr = (text) => stderr.write(text)

  let parsed
  try {
    parsed = parseArgs(argv)
  } catch (error) {
    writeErr(`错误：${error.message}\n\n${HELP}`)
    return EXIT_USAGE
  }
  const { command, args } = parsed
  const options = { ...parsed.options, ...(io.options ?? {}) }
  const wantJson = Boolean(options.json)
  const pretty = Boolean(options.pretty)

  if (options.help || command === 'help') {
    write(HELP)
    return EXIT_OK
  }
  if (options.version || command === 'version') {
    write(`${VERSION}\n`)
    return EXIT_OK
  }
  if (command === undefined) {
    write(HELP)
    return EXIT_OK
  }

  const known = new Set([
    'health',
    'endpoints',
    'messages',
    'command',
    'run',
    'commands',
    'batch',
    'reload',
    'scriptevent',
    'paths',
    'log',
  ])
  if (!known.has(command)) {
    writeErr(`错误：未知命令 ${command}\n\n${HELP}`)
    return EXIT_USAGE
  }

  // 离线命令：不依赖 HTTP 服务，先于连接配置处理。
  if (command === 'paths') {
    const info = inspectPaths()
    if (args.length > 0) {
      // mcdev paths <key>：只输出单个路径，便于脚本取值，如 export BP=$(mcdev paths developmentBehaviorPacks)
      const key = args[0]
      if (!(key in info)) {
        writeErr(`错误：未知路径键 ${key}。可用键：${Object.keys(info).join(', ')}\n`)
        return EXIT_USAGE
      }
      const value = info[key]
      if (value === null || value === undefined) {
        writeErr(`错误：${key} 不存在\n`)
        return EXIT_USAGE
      }
      write(`${typeof value === 'string' ? value : JSON.stringify(value)}\n`)
      return EXIT_OK
    }
    if (wantJson) printJson(write, info, pretty)
    else write(formatPaths(info))
    return EXIT_OK
  }
  if (command === 'log') {
    try {
      const paths = devicePaths()
      const target = args[0] ? args[0] : null
      const file = target || latestRealtimeLog(paths.logsDir)?.path
      if (!file || !existsSync(file)) {
        writeErr('错误：找不到实时游戏日志。确认游戏已加载本模组，或用 mcdev paths 查看日志目录。\n')
        return EXIT_USAGE
      }
      const lines =
        options.lines !== undefined ? parseIntegerOption('lines', options.lines, { min: 0 }) : 50
      const printTail = () => {
        const rows = readLogTail(file, { lines, grep: options.grep })
        for (const row of rows) write(`${row}\n`)
      }
      if (!options.follow) {
        printTail()
        return EXIT_OK
      }
      // --follow：先打印当前尾部，再持续跟踪新增内容。
      printTail()
      let offset = statSync(file).size
      const timer = setInterval(() => {
        try {
          const size = statSync(file).size
          if (size <= offset) {
            if (size < offset) offset = 0
            return
          }
          const fd = readFileSync(file)
          const chunk = fd.subarray(offset).toString('utf8')
          offset = size
          for (const row of filterLines(chunk.split(/\r?\n/).filter(Boolean), options.grep)) {
            write(`${row}\n`)
          }
        } catch {
          // 文件被轮转或暂不可读时静默等待下一次轮询
        }
      }, 500)
      await new Promise((resolve) => {
        process.once('SIGINT', resolve)
        process.once('SIGTERM', resolve)
      })
      clearInterval(timer)
      return EXIT_OK
    } catch (error) {
      if (error instanceof UsageError) {
        writeErr(`错误：${error.message}\n`)
        return EXIT_USAGE
      }
      throw error
    }
  }

  let connection
  try {
    const config = loadConfigFile(options, cwd)
    connection = resolveConnection(options, config, env)
  } catch (error) {
    if (error instanceof UsageError) {
      writeErr(`错误：${error.message}\n`)
      return EXIT_USAGE
    }
    throw error
  }

  const client = new BedrockClient({
    baseUrl: connection.baseUrl,
    token: connection.token,
    timeoutMs: connection.timeoutMs,
    fetchImpl,
  })

  try {
    if (command === 'health') {
      const result = await client.health()
      if (wantJson) printJson(write, result, pretty)
      else write(formatHealth(result))
      return result.ok && result.running ? EXIT_OK : EXIT_COMMAND_FAILED
    }

    if (command === 'endpoints') {
      const result = await client.endpoints()
      if (wantJson) printJson(write, result, pretty)
      else write(formatEndpoints(result))
      return EXIT_OK
    }

    if (command === 'messages') {
      const sinceRaw = args[0] ?? options.since
      const since =
        sinceRaw !== undefined ? parseIntegerOption('since', sinceRaw, { min: 0 }) : 0
      const limit =
        options.limit !== undefined
          ? parseIntegerOption('limit', options.limit, { min: 1, max: 500 })
          : undefined
      const result = await client.messages({ since, limit })
      if (wantJson) printJson(write, result, pretty)
      else write(formatMessages(result))
      return EXIT_OK
    }

    if (command === 'command' || command === 'run') {
      const text = await resolveSingleCommand(args, options, stdin, cwd)
      const result = await client.command(text)
      if (wantJson) printJson(write, result, pretty)
      else write(formatCommandResult(result))
      return result.ok ? EXIT_OK : EXIT_COMMAND_FAILED
    }

    if (command === 'reload') {
      if (args.length > 0) {
        throw new UsageError('reload 不接受位置参数（可选 --all）')
      }
      const reloadCommand = options.all ? 'reload all' : 'reload'
      const result = await client.command(reloadCommand)
      if (wantJson) printJson(write, result, pretty)
      else write(formatReloadResult(result))
      if (!result.dispatched) return EXIT_COMMAND_FAILED
      if (result.ok || result.verdict === 'unconfirmed') return EXIT_OK
      return EXIT_COMMAND_FAILED
    }

    if (command === 'scriptevent') {
      if (args.length === 0) {
        throw new UsageError('缺少 scriptevent 事件 id，例如：mcdev scriptevent fp:test')
      }
      const id = cleanCommand(args[0])
      if (!id || /\s/.test(id)) {
        throw new UsageError(`scriptevent 事件 id 不合法：${args[0]}`)
      }
      const data = args.slice(1).join(' ').trim()
      const fullCommand = data ? `scriptevent ${id} ${data}` : `scriptevent ${id}`
      const waitMs =
        options.wait !== undefined ? parseIntegerOption('wait', options.wait, { min: 0 }) : 0
      let lastSeq = 0
      if (waitMs > 0) {
        try {
          const health = await client.health()
          lastSeq = Number.isFinite(health.latestMessageSeq) ? health.latestMessageSeq : 0
        } catch {
          lastSeq = 0
        }
      }
      const result = await client.command(fullCommand)
      if (wantJson) printJson(write, result, pretty)
      else write(formatScripteventResult(result))

      let received = 0
      if (waitMs > 0) {
        const deadline = Date.now() + waitMs
        while (Date.now() < deadline) {
          const page = await client.messages({ since: lastSeq, limit: 500 })
          const items = Array.isArray(page.messages) ? page.messages : []
          for (const item of items) {
            if (item.seq <= lastSeq) continue
            lastSeq = item.seq
            if (options.grep && !filterLines([item.text], options.grep).length) continue
            received += 1
            if (wantJson) write(JSON.stringify({ type: 'message', ...item }) + '\n')
            else write(`[${item.seq}] ${item.text}\n`)
          }
          if (Date.now() >= deadline) break
          await new Promise((resolve) => setTimeout(resolve, 100))
        }
        if (wantJson) {
          write(JSON.stringify({ type: 'summary', messages: received, latestSeq: lastSeq }) + '\n')
        } else {
          write(`等待 ${waitMs}ms，收到 ${received} 条新消息\n`)
        }
      }
      if (!result.dispatched) return EXIT_COMMAND_FAILED
      if (result.ok || result.verdict === 'unconfirmed') return EXIT_OK
      return EXIT_COMMAND_FAILED
    }

    if (command === 'commands' || command === 'batch') {
      const commands = await resolveBatchCommands(args, options, stdin, cwd)
      const timeoutMs =
        options.timeout !== undefined
          ? parseIntegerOption('timeout', options.timeout, { min: 1 })
          : 0
      let aborted = false
      let summary = null
      for await (const line of client.streamCommands(commands, { timeoutMs })) {
        if (line.type === 'item') {
          if (wantJson) write(JSON.stringify(line) + '\n')
          else write(formatBatchItem(line))
        } else if (line.type === 'aborted') {
          aborted = true
          if (wantJson) write(JSON.stringify(line) + '\n')
          else write(formatBatchAborted(line))
        } else if (line.type === 'summary') {
          summary = line
          if (wantJson) write(JSON.stringify(line) + '\n')
          else write(formatBatchSummary(line))
        } else {
          if (wantJson) write(JSON.stringify(line) + '\n')
        }
      }
      if (!summary) {
        writeErr('警告：响应在 summary 之前结束，可能连接被中断\n')
        return EXIT_COMMAND_FAILED
      }
      if (aborted) return EXIT_COMMAND_FAILED
      return summary.succeeded === summary.total ? EXIT_OK : EXIT_COMMAND_FAILED
    }
  } catch (error) {
    if (error instanceof UsageError) {
      writeErr(`错误：${error.message}\n`)
      return EXIT_USAGE
    }
    if (error instanceof BridgeError) {
      if (error.code === 'GAME_NOT_READY') {
        writeErr(`游戏未就绪：${error.message}\n`)
        return EXIT_GAME_NOT_READY
      }
      writeErr(`错误：${error.message}\n`)
      return EXIT_USAGE
    }
    throw error
  }
  return EXIT_USAGE
}
