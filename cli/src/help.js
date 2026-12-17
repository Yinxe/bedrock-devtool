/** 版本与帮助文本。 */

export const VERSION = '0.1.0'

export const HELP = `bedrock-devtool CLI — 与游戏内 Bedrock DevTool 模组通信的命令行工具

用法：
  mcdev [全局选项] <命令> [参数...]

命令：
  health                         查看服务与游戏就绪状态
  endpoints                      列出服务暴露的全部 HTTP 端点
  messages [since]               按序号游标拉取游戏消息历史
  command <命令...>              执行单条命令（别名：run）
  commands [命令...]             流式批量执行命令（别名：batch）
  reload                         在游戏中执行 /reload（重载脚本与函数，不重进世界）
  scriptevent <id> [data...]     触发 /scriptevent（快捷测试入口，--wait 等待消息）
  paths [key]                    打印游戏数据目录与实时日志路径（key 只输出单个路径）
  log [--lines n] [--grep p]     查看最新实时游戏日志（--follow 持续跟踪）
  help                           显示本帮助
  version                        显示版本号

全局选项：
  -u, --url <url>                服务地址，如 http://127.0.0.1:19133
      --host <host>              服务主机（配合 --port，默认 127.0.0.1）
      --port <port>              服务端口（默认 19133）
  -t, --token <token>            鉴权令牌（对应配置里的 token）
  -j, --json                     输出原始 JSON（批量模式输出 NDJSON）
      --pretty                   配合 --json 缩进输出（批量模式不生效）
      --timeout <ms>             请求超时毫秒数（批量默认不超时）
  -f, --file <path>              从文件读取命令（每行一条，# 开头为注释）
      --all                      reload：执行 /reload all（重载世界与全部资源/行为包，会重进地图）
      --lines <n>                log：显示最后 n 行（默认 50，0 表示全部）
      --grep <pattern>           log：按正则过滤（非法正则退化为子串匹配）
      --follow                   log：持续跟踪新增内容（Ctrl+C 退出）
      --wait <ms>                scriptevent：触发后等待并打印新消息的毫秒数
      --limit <n>                messages：最多返回条数（1-500）
      --since <seq>              messages：只取序号大于该值的消息
      --config <path>            指定 config.json 路径（默认自动查找）
      --no-config                不读取 config.json，只用默认值与选项
  -h, --help                     显示本帮助
  -V, --version                  显示版本号

输入方式：
  mcdev command "time set day"
  mcdev command give @s diamond 64
  echo "time set day" | mcdev command
  mcdev commands "time set day" "weather clear"
  mcdev commands -f commands.txt
  mcdev commands - < commands.txt        # 或 JSON 数组：["cmd1","cmd2"]

环境变量：
  BEDROCK_DEVTOOL_URL            默认服务地址
  BEDROCK_DEVTOOL_TOKEN          默认鉴权令牌
  BEDROCK_DEVTOOL_TIMEOUT_MS     默认请求超时

退出码：
  0  成功
  1  游戏侧失败 / 无法确认 / 批量中止
  2  用法错误、连接失败或 HTTP 错误
  3  游戏未就绪（玩家未进入世界，HTTP 503）

示例：
  mcdev health
  mcdev command "give @s diamond 64"
  mcdev reload
  mcdev reload --all
  mcdev scriptevent fp:test
  mcdev scriptevent fp:test --wait 1500
  mcdev paths
  mcdev paths developmentBehaviorPacks
  mcdev log --lines 100 --grep Scripting
  mcdev commands "time set day" "weather clear" --json
  mcdev messages --since 0 --limit 20
  mcdev --url http://192.168.1.10:19133 --token secret health
`
