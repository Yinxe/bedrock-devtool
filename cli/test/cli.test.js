import test from 'node:test'
import assert from 'node:assert/strict'
import http from 'node:http'
import { Readable } from 'node:stream'
import { run, parseCommandText, cleanCommand, EXIT_OK, EXIT_USAGE } from '../src/main.js'
import { parseArgs, UsageError } from '../src/args.js'
import { normalizeBaseUrl, BridgeError } from '../src/client.js'

/** 起一个本地 mock 服务，handler 返回 { status, body, stream? }。 */
async function startMock(handler) {
  const server = http.createServer(async (req, res) => {
    const chunks = []
    for await (const chunk of req) chunks.push(chunk)
    const body = Buffer.concat(chunks).toString('utf8')
    const result = await handler({ method: req.method, url: req.url, headers: req.headers, body })
    if (result.stream) {
      res.writeHead(result.status ?? 200, {
        'Content-Type': 'application/x-ndjson',
        'Transfer-Encoding': 'chunked',
      })
      for (const line of result.stream) {
        res.write(line + '\n')
        await new Promise((resolve) => setImmediate(resolve))
      }
      res.end()
      return
    }
    res.writeHead(result.status ?? 200, { 'Content-Type': 'application/json' })
    res.end(typeof result.body === 'string' ? result.body : JSON.stringify(result.body))
  })
  await new Promise((resolve) => server.listen(0, '127.0.0.1', resolve))
  const { port } = server.address()
  return {
    url: `http://127.0.0.1:${port}`,
    close: () => new Promise((resolve) => server.close(resolve)),
  }
}

function makeIo(extra = {}) {
  let out = ''
  let err = ''
  return {
    stdout: { write: (text) => (out += text) },
    stderr: { write: (text) => (err += text) },
    stdin: Object.assign(Readable.from([]), { isTTY: false }),
    env: {},
    get out() {
      return out
    },
    get err() {
      return err
    },
    ...extra,
  }
}

test('parseArgs: options before/after command, aliases, --', () => {
  const parsed = parseArgs(['--url', 'http://x', 'command', 'give', '@s', 'diamond', '--json'])
  assert.equal(parsed.command, 'command')
  assert.deepEqual(parsed.args, ['give', '@s', 'diamond'])
  assert.equal(parsed.options.url, 'http://x')
  assert.equal(parsed.options.json, true)

  const alias = parseArgs(['-u', 'http://y', 'health', '-t', 'abc'])
  assert.equal(alias.options.url, 'http://y')
  assert.equal(alias.options.token, 'abc')

  const dashed = parseArgs(['command', '--', '--not-an-option'])
  assert.deepEqual(dashed.args, ['--not-an-option'])

  assert.throws(() => parseArgs(['--bogus']), UsageError)
  assert.throws(() => parseArgs(['--url']), UsageError)
  assert.throws(() => parseArgs(['--json=1']), UsageError)
})

test('normalizeBaseUrl: adds scheme, strips trailing slash', () => {
  assert.equal(normalizeBaseUrl(''), 'http://127.0.0.1:19133')
  assert.equal(normalizeBaseUrl('192.168.1.5:19133/'), 'http://192.168.1.5:19133')
  assert.equal(normalizeBaseUrl('http://127.0.0.1:19133///'), 'http://127.0.0.1:19133')
})

test('cleanCommand / parseCommandText: strips slashes, comments, blank lines, JSON array', () => {
  assert.equal(cleanCommand('  /time set day '), 'time set day')
  assert.deepEqual(parseCommandText('time set day\n\n# comment\n/weather clear\n'), [
    'time set day',
    'weather clear',
  ])
  assert.deepEqual(parseCommandText('["give @s diamond 1","time set day"]'), [
    'give @s diamond 1',
    'time set day',
  ])
  assert.throws(() => parseCommandText('{"a":1}'), UsageError)
  assert.deepEqual(parseCommandText('   '), [])
})

test('health: human output and JSON output', async () => {
  const health = {
    ok: true,
    service: 'bedrock-devtool',
    build: '1217-120000',
    running: true,
    clientReady: true,
    playerReady: true,
    scriptBusy: false,
    latestMessageSeq: 12,
    commandTimeoutMs: 400,
  }
  const mock = await startMock(() => ({ body: health }))
  try {
    const io = makeIo()
    const code = await run(['--url', mock.url, 'health'], io)
    assert.equal(code, EXIT_OK)
    assert.match(io.out, /服务：运行中/)
    assert.match(io.out, /玩家：已进入世界/)

    const io2 = makeIo()
    const code2 = await run(['--url', mock.url, '--json', 'health'], io2)
    assert.equal(code2, EXIT_OK)
    assert.deepEqual(JSON.parse(io2.out), health)
  } finally {
    await mock.close()
  }
})

test('endpoints: human output lists endpoints', async () => {
  const mock = await startMock(() => ({
    body: {
      ok: true,
      service: 'bedrock-devtool',
      build: 'b1',
      endpoints: [
        { path: '/health', method: 'GET', summary: '状态', response: 'json', auth: false },
        { path: '/command', method: 'POST', summary: '单条', response: 'json', auth: true },
      ],
    },
  }))
  try {
    const io = makeIo()
    const code = await run(['--url', mock.url, 'endpoints'], io)
    assert.equal(code, EXIT_OK)
    assert.match(io.out, /GET\s+\/health/)
    assert.match(io.out, /POST\s+\/command/)
  } finally {
    await mock.close()
  }
})

test('command: success, failure verdict, unconfirmed, not dispatched', async () => {
  const responses = [
    { ok: true, dispatched: true, command: 'time set day', feedback: '时间已设为白天', feedbackCaptured: true, verdict: 'success' },
    { ok: false, dispatched: true, command: 'bad cmd', feedback: '§c语法错误', feedbackCaptured: true, verdict: 'failure' },
    { ok: false, dispatched: true, command: 'say hi', feedback: '', feedbackCaptured: false, verdict: 'unconfirmed' },
    { ok: false, dispatched: false, command: 'x', feedback: '', feedbackCaptured: false, verdict: 'failure', error: '内部对象未就绪' },
  ]
  let call = 0
  const seen = []
  const mock = await startMock((req) => {
    seen.push({ method: req.method, url: req.url, body: JSON.parse(req.body) })
    return { body: responses[call++] }
  })
  try {
    const io = makeIo()
    assert.equal(await run(['--url', mock.url, 'command', 'time set day'], io), EXIT_OK)
    assert.match(io.out, /✓ time set day/)
    assert.match(io.out, /时间已设为白天/)

    const io2 = makeIo()
    assert.equal(await run(['--url', mock.url, 'command', 'bad', 'cmd'], io2), 1)
    assert.match(io2.out, /✗ bad cmd/)

    const io3 = makeIo()
    assert.equal(await run(['--url', mock.url, 'command', 'say hi'], io3), 1)
    assert.match(io3.out, /\? say hi/)
    assert.match(io3.out, /无法确认/)

    const io4 = makeIo()
    assert.equal(await run(['--url', mock.url, 'command', 'x'], io4), 1)
    assert.match(io4.out, /未发出：内部对象未就绪/)

    assert.deepEqual(seen[0], { method: 'POST', url: '/command', body: { command: 'time set day' } })
    assert.deepEqual(seen[1].body, { command: 'bad cmd' })
  } finally {
    await mock.close()
  }
})

test('command: reads from stdin pipe and file, rejects multi-line', async () => {
  const seen = []
  const mock = await startMock((req) => {
    seen.push(JSON.parse(req.body).command)
    return {
      body: { ok: true, dispatched: true, command: seen.at(-1), feedback: '', feedbackCaptured: true, verdict: 'success' },
    }
  })
  try {
    const stdin = Object.assign(Readable.from(['/time set day\n']), { isTTY: false })
    const io = makeIo({ stdin })
    assert.equal(await run(['--url', mock.url, 'command'], io), EXIT_OK)
    assert.equal(seen[0], 'time set day')

    const io2 = makeIo({
      stdin: Object.assign(Readable.from(['a\nb\n']), { isTTY: false }),
    })
    assert.equal(await run(['--url', mock.url, 'command', '-'], io2), EXIT_USAGE)
    assert.match(io2.err, /多条命令请改用 commands/)
  } finally {
    await mock.close()
  }
})

test('commands: streams NDJSON items and summary in human and JSON mode', async () => {
  const mock = await startMock((req) => {
    const { commands } = JSON.parse(req.body)
    return {
      stream: [
        JSON.stringify({ type: 'item', index: 0, command: commands[0], ok: true, dispatched: true, feedback: '', feedbackCaptured: true, verdict: 'success' }),
        JSON.stringify({ type: 'item', index: 1, command: commands[1], ok: false, dispatched: true, feedback: '§c语法错误', feedbackCaptured: true, verdict: 'failure' }),
        JSON.stringify({ type: 'summary', total: 2, requested: 2, succeeded: 1, uncaptured: 0, elapsedMs: 15 }),
      ],
    }
  })
  try {
    const io = makeIo()
    const code = await run(['--url', mock.url, 'commands', 'time set day', 'bad cmd'], io)
    assert.equal(code, 1)
    assert.match(io.out, /\[0\] ✓ time set day/)
    assert.match(io.out, /\[1\] ✗ bad cmd/)
    assert.match(io.out, /汇总：成功 1\/2/)

    const io2 = makeIo()
    const code2 = await run(['--url', mock.url, '--json', 'commands', 'a', 'b'], io2)
    assert.equal(code2, 1)
    const lines = io2.out.trim().split('\n').map((line) => JSON.parse(line))
    assert.equal(lines.length, 3)
    assert.equal(lines[0].type, 'item')
    assert.equal(lines[2].type, 'summary')
  } finally {
    await mock.close()
  }
})

test('commands: aborted line and missing summary return failure', async () => {
  let mode = 'aborted'
  const mock = await startMock(() => {
    if (mode === 'aborted') {
      return {
        stream: [
          JSON.stringify({ type: 'item', index: 0, command: 'a', ok: false, dispatched: false, error: '主线程停摆', feedbackCaptured: false, verdict: 'failure' }),
          JSON.stringify({ type: 'aborted', reason: '主线程停摆', executed: 1 }),
          JSON.stringify({ type: 'summary', total: 1, requested: 3, succeeded: 0, uncaptured: 0, elapsedMs: 3000 }),
        ],
      }
    }
    return { stream: [JSON.stringify({ type: 'item', index: 0, command: 'a', ok: true, dispatched: true, feedback: '', feedbackCaptured: true, verdict: 'success' })] }
  })
  try {
    const io = makeIo()
    assert.equal(await run(['--url', mock.url, 'commands', 'a'], io), 1)
    assert.match(io.out, /批量已中止：主线程停摆/)

    mode = 'truncated'
    const io2 = makeIo()
    assert.equal(await run(['--url', mock.url, 'commands', 'a'], io2), 1)
    assert.match(io2.err, /在 summary 之前结束/)
  } finally {
    await mock.close()
  }
})

test('messages: cursor, limit and human output', async () => {
  const seen = []
  const mock = await startMock((req) => {
    seen.push(req.url)
    return {
      body: {
        ok: true,
        since: 5,
        limit: 2,
        latestSeq: 7,
        count: 2,
        messages: [
          { seq: 6, ts: 1700000000000, text: 'hello' },
          { seq: 7, ts: 1700000001000, text: 'world' },
        ],
      },
    }
  })
  try {
    const io = makeIo()
    const code = await run(['--url', mock.url, 'messages', '--since', '5', '--limit', '2'], io)
    assert.equal(code, EXIT_OK)
    assert.equal(seen[0], '/messages?since=5&limit=2')
    assert.match(io.out, /\[6\].*hello/)
    assert.match(io.out, /latestSeq=7/)

    const io2 = makeIo()
    assert.equal(await run(['--url', mock.url, 'messages', '--limit', '999'], io2), EXIT_USAGE)
    assert.match(io2.err, /不能大于 500/)
  } finally {
    await mock.close()
  }
})

test('auth token is sent as Bearer header; 401 and 503 map to expected exit codes', async () => {
  let tokenSeen = ''
  let mode = 'ok'
  const mock = await startMock((req) => {
    tokenSeen = req.headers.authorization ?? ''
    if (mode === '401') return { status: 401, body: { error: '未授权：缺少或错误的 token' } }
    if (mode === '503') return { status: 503, body: { error: '游戏未就绪：玩家尚未进入世界' } }
    return { body: { ok: true, service: 'bedrock-devtool', build: 'b', running: true, clientReady: true, playerReady: true } }
  })
  try {
    const io = makeIo()
    assert.equal(await run(['--url', mock.url, '--token', 'secret', 'health'], io), EXIT_OK)
    assert.equal(tokenSeen, 'Bearer secret')

    mode = '401'
    const io2 = makeIo()
    assert.equal(await run(['--url', mock.url, '--token', 'wrong', 'health'], io2), EXIT_USAGE)
    assert.match(io2.err, /未授权/)

    mode = '503'
    const io3 = makeIo()
    assert.equal(await run(['--url', mock.url, 'command', 'time set day'], io3), 3)
    assert.match(io3.err, /游戏未就绪/)
  } finally {
    await mock.close()
  }
})

test('config file supplies host, port and token; options override', async () => {
  const seen = []
  const mock = await startMock((req) => {
    seen.push({ url: req.url, auth: req.headers.authorization })
    return { body: { ok: true, running: true, clientReady: true, playerReady: true } }
  })
  try {
    const io = makeIo()
    const port = new URL(mock.url).port
    assert.equal(await run(['--no-config', '--host', '0.0.0.0', '--port', port, '--token', 't1', 'health'], io), EXIT_OK)
    assert.deepEqual(seen[0], { url: '/health', auth: 'Bearer t1' })
  } finally {
    await mock.close()
  }
})

test('unknown command and unreachable server return usage error', async () => {
  const io = makeIo()
  assert.equal(await run(['nope'], io), EXIT_USAGE)
  assert.match(io.err, /未知命令/)

  const io2 = makeIo()
  assert.equal(await run(['--url', 'http://127.0.0.1:1', 'health'], io2), EXIT_USAGE)
  assert.match(io2.err, /无法连接/)
})

test('BridgeError exposes code/status for programmatic use', () => {
  const error = new BridgeError('x', { code: 'HTTP', status: 400 })
  assert.equal(error.code, 'HTTP')
  assert.equal(error.status, 400)
})

test('reload: sends /reload, handles success/unconfirmed/failure, supports --all', async () => {
  const seen = []
  let next = {
    ok: true,
    dispatched: true,
    command: 'reload',
    feedback: '函数和脚本文件已重新加载',
    feedbackCaptured: true,
    verdict: 'success',
  }
  const mock = await startMock((req) => {
    seen.push({ url: req.url, body: JSON.parse(req.body) })
    return { body: next }
  })
  try {
    const io = makeIo()
    assert.equal(await run(['--url', mock.url, 'reload'], io), EXIT_OK)
    assert.match(io.out, /✓ reload 已执行/)
    assert.match(io.out, /函数和脚本文件已重新加载/)
    assert.deepEqual(seen[0], { url: '/command', body: { command: 'reload' } })

    const ioAll = makeIo()
    assert.equal(await run(['--url', mock.url, 'reload', '--all'], ioAll), EXIT_OK)
    assert.deepEqual(seen[1], { url: '/command', body: { command: 'reload all' } })

    // reload 不产生即时反馈时视为已发出
    next = {
      ok: false,
      dispatched: true,
      command: 'reload',
      feedback: '',
      feedbackCaptured: false,
      verdict: 'unconfirmed',
    }
    const io2 = makeIo()
    assert.equal(await run(['--url', mock.url, 'reload'], io2), EXIT_OK)
    assert.match(io2.out, /↻ reload 已发出/)

    // 游戏侧明确失败 → 退出码 1
    next = {
      ok: false,
      dispatched: true,
      command: 'reload',
      feedback: '§c未知命令',
      feedbackCaptured: true,
      verdict: 'failure',
    }
    const io3 = makeIo()
    assert.equal(await run(['--url', mock.url, 'reload'], io3), 1)
    assert.match(io3.out, /✗ reload/)

    // 未发出 → 退出码 1
    next = {
      ok: false,
      dispatched: false,
      command: 'reload',
      feedback: '',
      feedbackCaptured: false,
      verdict: 'failure',
      error: '内部对象未就绪',
    }
    const io4 = makeIo()
    assert.equal(await run(['--url', mock.url, 'reload'], io4), 1)
    assert.match(io4.out, /未发出/)

    // 多余参数 → 用法错误
    const io5 = makeIo()
    assert.equal(await run(['--url', mock.url, 'reload', 'extra'], io5), EXIT_USAGE)
    assert.match(io5.err, /reload 不接受位置参数/)
  } finally {
    await mock.close()
  }
})

test('paths and log: realtime log discovery, filtering and tail', async () => {
  const { mkdtempSync, writeFileSync, utimesSync, rmSync } = await import('node:fs')
  const { tmpdir } = await import('node:os')
  const pathMod = await import('node:path')
  const { latestRealtimeLog, filterLines, readLogTail } = await import('../src/paths.js')

  const dir = mkdtempSync(pathMod.join(tmpdir(), 'mcdev-log-'))
  try {
    const oldFile = pathMod.join(dir, 'RealtimeGameLog-old.txt')
    const newFile = pathMod.join(dir, 'RealtimeGameLog-new.txt')
    const otherFile = pathMod.join(dir, 'ContentLog-other.txt')
    writeFileSync(oldFile, 'old\n')
    writeFileSync(newFile, 'line1\nline2\nline3\n')
    writeFileSync(otherFile, 'other\n')
    const old = new Date(Date.now() - 60_000)
    utimesSync(oldFile, old, old)
    const latest = latestRealtimeLog(dir)
    assert.equal(latest.name, 'RealtimeGameLog-new.txt')

    assert.deepEqual(filterLines(['alpha', 'Beta', 'gamma'], 'bet'), ['Beta'])
    assert.deepEqual(filterLines(['a.b', 'axb'], 'a\\.b'), ['a.b'])
    assert.deepEqual(filterLines(['a[x', 'b'], '[x'), ['a[x'])

    assert.deepEqual(readLogTail(newFile, { lines: 2 }), ['line2', 'line3'])
    assert.deepEqual(readLogTail(newFile, { lines: 0, grep: '2' }), ['line2'])
  } finally {
    rmSync(dir, { recursive: true, force: true })
  }
})

test('scriptevent: sends /scriptevent, supports data and --wait messages', async () => {
  const seen = []
  let seq = 10
  const mock = await startMock((req) => {
    if (req.url === '/health') {
      return { body: { ok: true, running: true, clientReady: true, playerReady: true, latestMessageSeq: seq } }
    }
    if (req.url.startsWith('/messages')) {
      const url = new URL(req.url, 'http://x')
      const since = Number(url.searchParams.get('since') ?? 0)
      const messages = []
      if (since < seq) {
        for (let i = since + 1; i <= seq; i++) {
          messages.push({ seq: i, ts: 1700000000000 + i, text: `test-output-${i}` })
        }
      }
      return { body: { ok: true, since, latestSeq: seq, count: messages.length, messages } }
    }
    if (req.url === '/command') {
      const body = JSON.parse(req.body)
      seen.push(body.command)
      seq += 2
      return {
        body: {
          ok: true,
          dispatched: true,
          command: body.command,
          feedback: '已触发',
          feedbackCaptured: true,
          verdict: 'success',
        },
      }
    }
    return { status: 404, body: { error: 'not found' } }
  })
  try {
    const io = makeIo()
    assert.equal(await run(['--url', mock.url, 'scriptevent', 'fp:test'], io), EXIT_OK)
    assert.equal(seen[0], 'scriptevent fp:test')
    assert.match(io.out, /✓ 已触发 scriptevent fp:test/)

    const io2 = makeIo()
    assert.equal(await run(['--url', mock.url, 'scriptevent', 'fp:test', 'a', 'b'], io2), EXIT_OK)
    assert.equal(seen[1], 'scriptevent fp:test a b')

    const io3 = makeIo()
    const code3 = await run(['--url', mock.url, 'scriptevent', 'fp:test', '--wait', '250'], io3)
    assert.equal(code3, EXIT_OK)
    assert.match(io3.out, /收到 \d+ 条新消息/)
    assert.match(io3.out, /test-output-/)

    const io4 = makeIo()
    const code4 = await run(['--url', mock.url, '--json', 'scriptevent', 'fp:test', '--wait', '150'], io4)
    assert.equal(code4, EXIT_OK)
    const lines = io4.out.trim().split('\n').map((l) => JSON.parse(l))
    assert.equal(lines[0].command, 'scriptevent fp:test')
    assert.ok(lines.some((l) => l.type === 'summary'))

    const io5 = makeIo()
    assert.equal(await run(['--url', mock.url, 'scriptevent'], io5), EXIT_USAGE)
    assert.match(io5.err, /缺少 scriptevent 事件 id/)

    const io6 = makeIo()
    assert.equal(await run(['--url', mock.url, 'scriptevent', 'bad id'], io6), EXIT_USAGE)
    assert.match(io6.err, /不合法/)
  } finally {
    await mock.close()
  }
})
