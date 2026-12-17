/**
 * bedrock-devtool HTTP 桥的客户端。
 *
 * 只依赖 Node 20+ 内置的 fetch，不引入任何第三方包。
 * 所有 HTTP/网络错误统一转成 BridgeError，调用方按 code / status 区分。
 */

/** 客户端错误（网络失败、HTTP 错误、响应非法）。 */
export class BridgeError extends Error {
  /**
   * @param {string} message
   * @param {{ code?: string, status?: number, body?: unknown, url?: string }} [info]
   */
  constructor(message, { code = 'ERROR', status = 0, body = null, url = '' } = {}) {
    super(message)
    this.name = 'BridgeError'
    this.code = code
    this.status = status
    this.body = body
    this.url = url
  }
}

/**
 * 规范化服务地址：补上 http://，去掉末尾斜杠。
 *
 * @param {string} raw
 * @returns {string}
 */
export function normalizeBaseUrl(raw) {
  let value = String(raw ?? '').trim()
  if (!value) value = 'http://127.0.0.1:19133'
  if (!/^[a-z][a-z0-9+.-]*:\/\//i.test(value)) value = `http://${value}`
  value = value.replace(/\/+$/, '')
  return value
}

export class BedrockClient {
  /**
   * @param {{ baseUrl: string, token?: string, timeoutMs?: number, fetchImpl?: typeof fetch }} options
   */
  constructor({ baseUrl, token = '', timeoutMs = 15000, fetchImpl = globalThis.fetch }) {
    if (typeof fetchImpl !== 'function') {
      throw new BridgeError('当前 Node.js 没有内置 fetch，需要 Node 20 或更高版本', {
        code: 'ENVIRONMENT',
      })
    }
    this.baseUrl = normalizeBaseUrl(baseUrl)
    this.token = token || ''
    this.timeoutMs = Number.isFinite(timeoutMs) ? timeoutMs : 15000
    this.fetchImpl = fetchImpl
  }

  /** 拼出完整地址（保留 baseUrl 里可能存在的路径前缀）。 */
  url(pathname) {
    return this.baseUrl + pathname
  }

  #headers(extra = {}) {
    const headers = { Accept: 'application/json, application/x-ndjson', ...extra }
    if (this.token) headers.Authorization = `Bearer ${this.token}`
    return headers
  }

  #describeFetchError(url, error, { timeoutMs, timedOut }) {
    if (timedOut) {
      return new BridgeError(`请求超时（${timeoutMs}ms）：${url}`, { code: 'TIMEOUT', url })
    }
    const cause = error?.cause?.message || error?.message || String(error)
    return new BridgeError(
      `无法连接 ${url}：${cause}。请确认游戏正在运行、已加载本模组，且地址与端口正确。`,
      { code: 'NETWORK', url }
    )
  }

  #parseBody(text) {
    if (!text) return null
    try {
      return JSON.parse(text)
    } catch {
      return null
    }
  }

  #httpError(url, status, statusText, text) {
    const parsed = this.#parseBody(text)
    const message =
      parsed && typeof parsed === 'object' && typeof parsed.error === 'string'
        ? parsed.error
        : `HTTP ${status}${statusText ? ` ${statusText}` : ''}`
    const code = status === 503 ? 'GAME_NOT_READY' : status === 401 ? 'UNAUTHORIZED' : 'HTTP'
    return new BridgeError(message, {
      code,
      status,
      body: parsed ?? text,
      url,
    })
  }

  /**
   * 发一个 JSON 请求。
   *
   * @param {string} pathname 以 / 开头的路径（可带查询串）
   * @param {{ method?: string, body?: unknown, timeoutMs?: number }} [options]
   */
  async requestJson(pathname, { method = 'GET', body, timeoutMs } = {}) {
    const url = this.url(pathname)
    const timeout = timeoutMs ?? this.timeoutMs
    const controller = new AbortController()
    let timedOut = false
    const timer =
      timeout > 0
        ? setTimeout(() => {
            timedOut = true
            controller.abort()
          }, timeout)
        : null

    try {
      let response
      try {
        response = await this.fetchImpl(url, {
          method,
          headers: this.#headers(
            body === undefined ? {} : { 'Content-Type': 'application/json' }
          ),
          body: body === undefined ? undefined : JSON.stringify(body),
          signal: controller.signal,
        })
      } catch (error) {
        throw this.#describeFetchError(url, error, { timeoutMs: timeout, timedOut })
      }

      let text
      try {
        text = await response.text()
      } catch (error) {
        throw this.#describeFetchError(url, error, { timeoutMs: timeout, timedOut })
      }

      if (!response.ok) {
        throw this.#httpError(url, response.status, response.statusText, text)
      }

      const parsed = this.#parseBody(text)
      if (parsed === null) {
        throw new BridgeError('服务器返回了无法解析的响应', {
          code: 'BAD_RESPONSE',
          status: response.status,
          body: text,
          url,
        })
      }
      return parsed
    } finally {
      if (timer) clearTimeout(timer)
    }
  }

  /** GET /health */
  health({ timeoutMs } = {}) {
    return this.requestJson('/health', { timeoutMs })
  }

  /** GET /endpoints */
  endpoints({ timeoutMs } = {}) {
    return this.requestJson('/endpoints', { timeoutMs })
  }

  /**
   * GET /messages?since=&limit=
   *
   * @param {{ since?: number, limit?: number, timeoutMs?: number }} [options]
   */
  messages({ since, limit, timeoutMs } = {}) {
    const params = new URLSearchParams()
    if (since !== undefined) params.set('since', String(since))
    if (limit !== undefined) params.set('limit', String(limit))
    const qs = params.toString()
    return this.requestJson(`/messages${qs ? `?${qs}` : ''}`, { timeoutMs })
  }

  /**
   * POST /command 执行单条命令。
   *
   * @param {string} command 不含前导斜杠的命令
   * @param {{ timeoutMs?: number }} [options]
   */
  command(command, { timeoutMs } = {}) {
    return this.requestJson('/command', { method: 'POST', body: { command }, timeoutMs })
  }

  /**
   * POST /commands 流式批量执行。
   *
   * 逐行解析 NDJSON，边收边 yield。调用方提前 break 会取消底层请求，
   * 服务端检测到断开后停止执行剩余命令。
   *
   * @param {string[]} commands
   * @param {{ timeoutMs?: number, signal?: AbortSignal }} [options]
   * @returns {AsyncGenerator<Record<string, unknown>>}
   */
  async *streamCommands(commands, { timeoutMs = 0, signal } = {}) {
    const url = this.url('/commands')
    const controller = new AbortController()
    let timedOut = false
    const timer =
      timeoutMs > 0
        ? setTimeout(() => {
            timedOut = true
            controller.abort()
          }, timeoutMs)
        : null
    const onAbort = () => controller.abort()
    if (signal) {
      if (signal.aborted) controller.abort()
      else signal.addEventListener('abort', onAbort, { once: true })
    }

    const parseLine = (line) => {
      try {
        return JSON.parse(line)
      } catch {
        throw new BridgeError(`服务器返回了无法解析的响应行：${line.slice(0, 200)}`, {
          code: 'BAD_RESPONSE',
          body: line,
          url,
        })
      }
    }

    try {
      let response
      try {
        response = await this.fetchImpl(url, {
          method: 'POST',
          headers: this.#headers({
            'Content-Type': 'application/json',
            Accept: 'application/x-ndjson',
          }),
          body: JSON.stringify({ commands }),
          signal: controller.signal,
        })
      } catch (error) {
        throw this.#describeFetchError(url, error, { timeoutMs, timedOut })
      }

      if (!response.ok) {
        const text = await response.text().catch(() => '')
        throw this.#httpError(url, response.status, response.statusText, text)
      }
      if (!response.body) {
        throw new BridgeError('服务器没有返回流式响应体', { code: 'BAD_RESPONSE', url })
      }

      const decoder = new TextDecoder()
      let buffer = ''
      try {
        for await (const chunk of response.body) {
          buffer += decoder.decode(chunk, { stream: true })
          let newline
          while ((newline = buffer.indexOf('\n')) >= 0) {
            const line = buffer.slice(0, newline).trim()
            buffer = buffer.slice(newline + 1)
            if (line) yield parseLine(line)
          }
        }
        buffer += decoder.decode()
        const last = buffer.trim()
        if (last) yield parseLine(last)
      } catch (error) {
        if (error instanceof BridgeError) throw error
        throw this.#describeFetchError(url, error, { timeoutMs, timedOut })
      }
    } finally {
      if (timer) clearTimeout(timer)
      if (signal) signal.removeEventListener('abort', onAbort)
    }
  }
}
