/**
 * 人类可读输出的格式化函数（纯函数，便于测试）。
 */

const pad2 = (value) => String(value).padStart(2, '0')

function formatClock(timestampMs) {
  if (typeof timestampMs !== 'number' || !Number.isFinite(timestampMs)) return '--:--:--'
  const date = new Date(timestampMs)
  return `${pad2(date.getHours())}:${pad2(date.getMinutes())}:${pad2(date.getSeconds())}`
}

function mark(ok) {
  return ok ? '✓' : '✗'
}

/** 格式化 /health 结果。 */
export function formatHealth(health) {
  const lines = []
  lines.push(
    `${mark(health.ok && health.running)} 服务：${health.running ? '运行中' : '未运行'}` +
      `（${health.service ?? 'bedrock-devtool'}，构建 ${health.build ?? '?'}）`
  )
  lines.push(`${mark(health.clientReady)} 客户端：${health.clientReady ? '已就绪' : '未就绪'}`)
  lines.push(
    `${mark(health.playerReady)} 玩家：${
      health.playerReady ? '已进入世界' : '未进入世界（此时不能执行命令）'
    }`
  )
  if (health.scriptBusy !== undefined) {
    lines.push(`  命令执行中：${health.scriptBusy ? '是' : '否'}`)
  }
  if (health.latestMessageSeq !== undefined) {
    lines.push(`  最新消息序号：${health.latestMessageSeq}`)
  }
  if (health.commandTimeoutMs !== undefined) {
    lines.push(`  单条反馈等待窗：${health.commandTimeoutMs}ms`)
  }
  return lines.join('\n') + '\n'
}

/** 格式化 /endpoints 结果。 */
export function formatEndpoints(result) {
  const endpoints = Array.isArray(result.endpoints) ? result.endpoints : []
  const lines = [`${result.service ?? 'bedrock-devtool'}（构建 ${result.build ?? '?'}）共 ${endpoints.length} 个端点：`]
  for (const item of endpoints) {
    const auth = item.auth ? '需 token' : '无需 token'
    lines.push(`  ${String(item.method ?? '?').padEnd(4)} ${item.path}  [${item.response ?? '?'}，${auth}]`)
    if (item.summary) lines.push(`       ${item.summary}`)
  }
  return lines.join('\n') + '\n'
}

/** 格式化单条命令结果（/command）。 */
export function formatCommandResult(result) {
  const lines = []
  const command = result.command ?? ''
  if (!result.dispatched) {
    lines.push(`✗ ${command}`)
    lines.push(`  未发出：${result.error ?? '未知错误'}`)
  } else if (result.ok) {
    lines.push(`✓ ${command}`)
    lines.push(result.feedback ? `  反馈：${result.feedback}` : '  （命令已执行，游戏未产生文本反馈）')
  } else if (result.verdict === 'unconfirmed') {
    lines.push(`? ${command}`)
    lines.push('  已发出，但未捕获反馈，无法确认是否成功')
  } else {
    lines.push(`✗ ${command}`)
    lines.push(`  反馈：${result.feedback || '（无）'}`)
  }
  return lines.join('\n') + '\n'
}

/** 格式化 reload 结果（reload 发出即算接受，反馈可能为空）。 */
export function formatReloadResult(result) {
  const command = result.command ?? 'reload'
  if (!result.dispatched) {
    return `✗ ${command}\n  未发出：${result.error ?? '未知错误'}\n`
  }
  if (result.ok) {
    const lines = [`✓ ${command} 已执行`]
    if (result.feedback) lines.push(`  反馈：${result.feedback}`)
    if (command === 'reload all') {
      lines.push('  注意：/reload all 会重进地图，等待数秒后可用 mcdev health 确认玩家已重新进入世界')
    }
    return lines.join('\n') + '\n'
  }
  if (result.verdict === 'unconfirmed') {
    return (
      `↻ ${command} 已发出（未在等待窗内捕获反馈）\n` +
      '  reload 可能不产生即时反馈；请读实时日志确认脚本是否已重新加载\n'
    )
  }
  return `✗ ${command}\n  反馈：${result.feedback || '（无）'}\n`
}

/** 格式化 scriptevent 触发结果（成功触发但可能无即时反馈）。 */
export function formatScripteventResult(result) {
  const command = result.command ?? 'scriptevent'
  if (!result.dispatched) {
    return `✗ ${command}\n  未发出：${result.error ?? '未知错误'}\n`
  }
  if (result.ok) {
    const lines = [`✓ 已触发 ${command}`]
    if (result.feedback) lines.push(`  反馈：${result.feedback}`)
    return lines.join('\n') + '\n'
  }
  if (result.verdict === 'unconfirmed') {
    return (
      `✓ 已触发 ${command}\n` +
      '  （scriptevent 通常不产生聊天反馈；测试输出请看 mcdev log，或加 --wait 等待消息）\n'
    )
  }
  return `✗ ${command}\n  反馈：${result.feedback || '（无）'}\n`
}

/** 格式化批量流中的一行 item。 */
export function formatBatchItem(item) {
  let status
  let detail
  if (!item.dispatched) {
    status = '✗'
    detail = item.error ?? '未发出'
  } else if (item.ok) {
    status = '✓'
    detail = item.feedback ? item.feedback : '已执行（无反馈）'
  } else if (item.verdict === 'unconfirmed') {
    status = '?'
    detail = '已发出，未捕获反馈（无法确认）'
  } else {
    status = '✗'
    detail = item.feedback || '失败'
  }
  return `[${item.index}] ${status} ${item.command}${detail ? ` → ${detail}` : ''}\n`
}

/** 格式化批量流中的 aborted 行。 */
export function formatBatchAborted(line) {
  return `✗ 批量已中止：${line.reason ?? '未知原因'}（已执行 ${line.executed ?? 0} 条）\n`
}

/** 格式化批量流中的 summary 行。 */
export function formatBatchSummary(summary) {
  return (
    `汇总：成功 ${summary.succeeded}/${summary.total}` +
    `（请求 ${summary.requested}），未捕获 ${summary.uncaptured ?? 0}，` +
    `耗时 ${summary.elapsedMs ?? '?'}ms\n`
  )
}

/** 格式化 /messages 结果。 */
export function formatMessages(result) {
  const messages = Array.isArray(result.messages) ? result.messages : []
  const lines = messages.map((item) => `[${item.seq}] ${formatClock(item.ts)} ${item.text}`)
  if (lines.length === 0) lines.push('（没有新消息）')
  lines.push(`latestSeq=${result.latestSeq} 本页 ${result.count ?? messages.length} 条`)
  return lines.join('\n') + '\n'
}

/** 格式化设备路径结果。 */
export function formatPaths(result) {
  const mark = (ok) => (ok ? '✓' : '✗')
  const lines = [
    '游戏数据目录（com.mojang）：',
    `  ${result.mojangDir}`,
    `  ${mark(result.exists?.developmentBehaviorPacks)} 行为包开发目录：${result.developmentBehaviorPacks}`,
    `  ${mark(result.exists?.developmentResourcePacks)} 资源包开发目录：${result.developmentResourcePacks}`,
    `  ${mark(result.exists?.logsDir)} 日志目录：${result.logsDir}`,
    `  ${mark(result.exists?.modLog)} 模组日志：${result.modLog}`,
    `  ${mark(result.exists?.messagesLog)} 消息落盘日志：${result.messagesLog}`,
    `  实时游戏日志：${result.latestRealtimeLog ?? '（还没有，确认游戏已加载模组）'}`,
    '启动器原生模组目录：',
    `  ${result.launcherModsDir}`,
  ]
  return lines.join('\n') + '\n'
}
