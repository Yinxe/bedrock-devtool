# Bedrock DevTool

LeviLauncher 原生 mod（`.levipack`）。让游戏外部的程序通过 HTTP 以玩家身份执行 Minecraft 命令，并取回执行结果。

**没有任何游戏内界面**：配置改 `config/config.json`，调用走 HTTP。

## 这是什么

启动器只加载 `manifest.json` 中 `type` 为 `preload-native` 的 mod。这个 mod 编译成 Android 原生库（`.so`），与游戏运行在同一个进程里，因此能直接访问游戏内部对象，并拥有完整的 POSIX 能力（可以开 TCP 端口）。

`.levipack` 只是打包格式（zip），与行为包的 `.mcaddon` 是两条互不相干的产物线。

## 构建

需要 Android NDK、CMake、Ninja 与 Python 3。依赖（preloader 头文件、fmt、nlohmann json）已随仓库放在 `third_party/`，构建不联网、也不依赖外部仓库。

第三方来源：`third_party/fmt` 与 `third_party/nlohmann` 分别来自 fmt 11.2.0、nlohmann/json 3.11.3（均为 MIT）；`third_party/preloader-sdk` 来自 [LiteLDev/preloader-android](https://github.com/LiteLDev/preloader-android) 的 `include/pl`。

```bash
export ANDROID_NDK_HOME=/path/to/android-ndk-r28c
./scripts/build.sh --clean
```

产物：`build/arm64-v8a/bedrock_devtool-0.1.0+<构建标识>-arm64-v8a.levipack`
（每次构建自动生成唯一标识，写入二进制、manifest 版本、产物文件名与 `/health` 的 `build` 字段。）

### GitHub Actions 自动构建

推送代码或开 PR 时，`.github/workflows/build.yml` 会自动：

1. 运行 `./scripts/check.sh`（格式检查 + 纯逻辑自检）
2. 下载 Android NDK r28c 并构建 `.levipack`
3. 校验包结构（单一顶层目录、恰好一个 `.so`、无 data descriptor）
4. 上传产物到该次运行的 Artifacts

发布规则：

- 推送到 `main`：自动更新一个滚动 Release（tag `latest`），资产始终是最新构建
- 推送 `v*` tag（如 `git tag v0.1.0 && git push origin v0.1.0`）：创建对应版本的 Release 并附加 `.levipack`

在 GitHub 的 Releases 页面直接下载 `.levipack` 即可安装。

## 安装

1. 把 `.levipack` 复制到手机
2. LeviLauncher → 启动页 → Mods 卡片 → Manage → Add Mod → 选择该文件
3. 确认 mod 出现在列表中且开关已启用
4. 启动游戏，进入一个存档
5. 用 `/health` 确认 `playerReady` 为 `true`

**注意**：游戏运行期间不要往 `/sdcard/Download/DSH-Go/` 写文件，会触发启动器导入页并关掉游戏。

## 配置

配置在 `config/config.json`，默认值如下：

```json
{
  "listenAddress": "0.0.0.0",
  "listenPort": "19133",
  "token": "",
  "commandTimeoutMs": "400",
  "batchGraceMs": "60",
  "fallbackGraceMs": "120",
  "maxBodyBytes": "1048576",
  "readTimeoutMs": "3000",
  "maxConnections": "64",
  "dedupeWindowMs": "200",
  "fallbackReadCount": "8",
  "realtimeGameLog": true
}
```

| 字段                | 默认      | 说明                                                                     |
| ------------------- | --------- | ------------------------------------------------------------------------ |
| `listenAddress`     | `0.0.0.0` | 默认局域网可访问；改 `127.0.0.1` 则仅本机                                |
| `listenPort`        | `19133`   | 监听端口                                                                 |
| `token`             | 空        | **留空表示不需要鉴权**；填了则请求必须带 `Authorization: Bearer <token>` |
| `commandTimeoutMs`  | `400`     | 等待单条命令结果的时间窗（`/command`）                                   |
| `batchGraceMs`      | `60`      | 批量执行时等待单条反馈的时间窗，只影响 `/commands`                        |
| `fallbackGraceMs`   | `120`     | 兜底补读的等待上限，取 `max(fallbackGraceMs, 当次等待窗)`                 |
| `maxBodyBytes`      | `1048576` | 请求体大小上限（字节，默认 1 MiB），够装数万条短命令                     |
| `readTimeoutMs`     | `3000`    | 单连接读取请求的超时（毫秒）                                             |
| `maxConnections`    | `64`      | 并发连接上限，超过立即返回 503                                           |
| `dedupeWindowMs`    | `200`     | 两个捕获点同一消息的去重窗口（毫秒）                                     |
| `fallbackReadCount` | `8`       | 兜底补读时从游戏消息列表读取的条数                                       |
| `realtimeGameLog`   | `true`    | 是否把游戏内容日志逐条写入实时日志文件                                   |

数字项三种写法都接受：`60`、`60.0`、`"60"`。改配置后需重启游戏生效（本模组没有运行时配置界面）。
新增键缺失时按默认值运行，不会回写你的配置文件。

## 使用

### 执行命令

```bash
# 默认无需 token
curl -s -X POST http://127.0.0.1:19133/command \
  -d '{"command":"give @s diamond 64"}'

# 局域网访问（换成手机实际 IP）
curl -s -X POST http://192.168.1.x:19133/command \
  -d '{"command":"time set day"}'
```

返回：

```json
{
  "ok": true,
  "dispatched": true,
  "command": "give @s diamond 64",
  "feedback": "给予 凯 钻石 * 64 效果"
}
```

| 字段         | 说明                                                        |
| ------------ | ----------------------------------------------------------- |
| `ok`                | 命令可确认成功（`verdict` 为 `success`）                     |
| `dispatched`        | 命令是否已交给游戏执行；`ok` 为假而它为真，说明是游戏侧报错 |
| `command`           | 回显下发的命令                                               |
| `feedback`          | 游戏产生的反馈原文；未捕获时为空字符串                       |
| `feedbackCaptured`  | 是否真的抓到了反馈文本                                       |
| `verdict`           | `success` / `failure` / `unconfirmed`（无法确认不算成功）    |
| `error`             | 仅 `dispatched` 为假时出现，说明为什么没发出去               |

响应里**没有 `build`**：版本标识只在 `/health` 返回，用它确认跑的是哪一版。

`@s` 指向当前玩家，所以 `give @s` / `tp @s` 这类命令作用在玩家自己身上。

多条命令不要串成一条，用下面的批量端点。

### 批量执行（流式）

一次请求执行任意多条命令，**每执行完一条立刻回传一行**，不必等整批跑完。

```bash
# -N 关掉 curl 的输出缓冲，不加会看不到流式效果
curl -sN -X POST http://127.0.0.1:19133/commands \
  -d '{"commands":["time set day","bad cmd"]}'
```

响应是 `Transfer-Encoding: chunked` 的 NDJSON，每行一个独立 JSON 对象：

```json
{"type":"item","index":0,"command":"time set day",
 "ok":true,"dispatched":true,"feedback":""}
{"type":"item","index":1,"command":"bad cmd",
 "ok":false,"dispatched":true,"feedback":"§c语法错误..."}
{"type":"summary","total":2,"requested":2,"succeeded":1,"elapsedMs":312}
```

上面每行在真实响应里都是完整的一行（示例为便于手机阅读折了行），逐行解析即可。
`item` 行另含 `feedbackCaptured`、`verdict`，`summary` 另含 `uncaptured`（未捕获反馈的条数）。

| 行类型    | 关键字段                            | 含义                                   |
| --------- | ----------------------------------- | -------------------------------------- |
| `item`    | `index` `command` `ok` `dispatched` | 一条命令的结果                         |
| `summary` | `total` `succeeded` `elapsedMs`     | 汇总，正常结束时的最后一行             |
| `aborted` | `reason` `executed`                 | 执行被中止（见下），随后仍推 `summary` |

`item` 行带 `feedback`（游戏反馈原文）；`dispatched` 为假时该字段换成 `error`。
`summary` 里 `total` 是实际执行的条数，另有 `requested` 表示请求里一共给了多少条。

要点：

- **不设条数上限**：只受请求体上限 `maxBodyBytes`（默认 1 MiB）约束，
  全部条目都会执行，不截断、不因条数拒绝
- **反馈窗口 60ms**：批量用 `batchGraceMs`（默认 60ms），单条 `/command` 仍是
  `commandTimeoutMs`（默认 400ms）。不产生反馈的命令（如 `time set day`）
  每条只等 60ms，1000 条约 1 分钟；有反馈的命令反馈一到就返回
- **断开即停**：客户端中途断开后立即停止执行剩余命令，已执行的不回滚
- **串行执行**：与单条共用同一条执行通道，后到的请求排队；不要同时发多个大批量
- **主线程停摆会中止**：游戏暂停、加载中或钩子失效导致命令泵不工作时，
  推一行 `{"type":"aborted","reason":"...","executed":N}` 再推 `summary` 结束，
  不会干等 N 条 × 3 秒
- **被缓冲也不丢数据**：即使客户端等连接关闭才返回，拿到的仍是完整 NDJSON，
  逐行解析即可

### 存活探测

```bash
curl -s http://127.0.0.1:19133/health
```

```json
{ "ok": true, "build": "1204-152654", "running": true, "clientReady": true, "playerReady": true }
```

`playerReady` 为 `false` 表示还没进入世界，此时发命令不会生效。

## 实时游戏日志

游戏原生的内容日志（`ContentLog*.txt`）**在运行期间完全不落盘**，退出时才一次性刷写。这个模组钩住游戏的内容日志入口，把每一条日志即时写进独立文件，因此**不用退出游戏就能读日志**。

### 位置

与游戏原生日志同目录：

```
/sdcard/Android/media/org.levimc.launcher/minecraft/_shared/external/games/com.mojang/logs/
```

### 文件名

```
RealtimeGameLog-<日期>_<时间>-<构建标识>.txt
```

例：`RealtimeGameLog-2026-12-04_21-03-12-1204-202145.txt`

每次启动游戏生成一份新文件，**保留最近 5 份**，超出时自动删除最旧的。清理只匹配 `RealtimeGameLog-*.txt`，不会碰游戏原生日志与本模组的其他日志。

### 行格式

与游戏原生内容日志一致，可用同一套规则解析：

```
21:03:12[Scripting][inform]-Plugin Discovered [假人框架] PackId [...]
21:03:15[Dimensions][warning]-fakeplayertest |  -> format_version: ...
```

### 比原生日志更全

游戏在写文件**之前**会按自己的级别阈值过滤掉一部分日志。钩子装在过滤之前，所以被游戏丢弃的日志这里仍有。

### 降级

日志入口定位失败或钩子安装失败时，**不会创建文件**（避免留下看起来正常但始终为空的文件），失败原因写进 `bedrock-devtool.log`，游戏照常运行。

级别名/区域名解码函数定位失败时会降级为数字形式（如 `[area12][level1]`），文件头会注明降级状态。

### 开关

配置项 `realtimeGameLog`，默认 `true`。设为 `false` 后模组行为与未实现该功能时一致，不产生实时日志。

## 命令行工具（CLI）

仓库自带一个零依赖的 Node.js 命令行客户端 `cli/`，把上面这些 HTTP 接口封装成 `mcdev` 命令，比手写 `curl` 更顺手，也方便 Agent / 脚本直接调用。

### 安装与运行

需要 Node.js 20 或更高版本，**不需要 `npm install`**（只用内置模块）：

```bash
cd cli
node bin/mcdev.js health

# 或者把 mcdev 加到 PATH 里，之后直接 mcdev ...
npm link    # 在 cli/ 目录执行
# 或者
ln -sf "$PWD/bin/mcdev.js" /usr/local/bin/mcdev
```

### 常用命令

```bash
mcdev health                          # 服务与游戏状态
mcdev endpoints                       # 列出 HTTP 端点
mcdev command "give @s diamond 64"    # 执行单条命令
mcdev command give @s diamond 64      # 引号可以省，参数会拼回一条命令
mcdev commands "time set day" "weather clear"   # 流式批量执行
mcdev messages --since 0 --limit 20   # 按游标拉消息
mcdev reload                          # 游戏内 /reload（重载脚本与函数，不重进世界）
mcdev reload --all                    # 游戏内 /reload all（重新加载世界与所有资源/行为包，会重进地图）
mcdev scriptevent fp:test             # 触发 /scriptevent fp:test（快捷测试入口）
mcdev scriptevent fp:test --wait 1500 # 触发后等待 1.5 秒并打印新消息
mcdev paths                           # 游戏数据目录、开发包目录与实时日志路径
mcdev paths developmentBehaviorPacks  # 只输出单个路径，便于脚本取值
mcdev log --lines 80 --grep Scripting # 查看最新实时游戏日志（--follow 持续跟踪）

# 从管道或文件读取命令（每行一条，# 开头为注释；也支持 JSON 字符串数组）
mcdev commands - < commands.txt
mcdev commands -f commands.txt
echo "time set day" | mcdev command
```

`command` / `commands` 开头的 `/` 会自动去掉；批量执行会逐条打印结果并在最后打印汇总。

### 全局选项

| 选项 | 说明 |
| --- | --- |
| `-u, --url <url>` | 服务地址，默认 `http://127.0.0.1:19133` |
| `--host <host>` / `--port <port>` | 分别指定主机与端口（`0.0.0.0` 会自动换成 `127.0.0.1`） |
| `-t, --token <token>` | 鉴权令牌，对应配置里的 `token` |
| `-j, --json` | 输出原始 JSON；批量模式输出 NDJSON |
| `--pretty` | 配合 `--json` 缩进输出 |
| `--timeout <ms>` | 请求超时（批量默认不超时） |
| `-f, --file <path>` | 从文件读取命令 |
| `--all` | `reload`：执行 `/reload all`（重新加载世界与所有资源/行为包，会重进地图） |
| `--lines <n>` / `--grep <pattern>` / `--follow` | `log`：显示行数、正则过滤、持续跟踪 |
| `--wait <ms>` | `scriptevent`：触发后等待并打印新消息的毫秒数 |
| `--since` / `--limit` | `messages` 的游标与条数上限（1–500） |
| `--config <path>` / `--no-config` | 指定或跳过 `config/config.json` |

连接参数优先级：命令行选项 > 环境变量 > `config/config.json` > 内置默认值。
环境变量有 `BEDROCK_DEVTOOL_URL`、`BEDROCK_DEVTOOL_TOKEN`、`BEDROCK_DEVTOOL_TIMEOUT_MS`。

### 退出码

| 退出码 | 含义 |
| --- | --- |
| 0 | 成功 |
| 1 | 游戏侧失败 / 无法确认 / 批量中止 |
| 2 | 用法错误、连接失败或 HTTP 错误 |
| 3 | 游戏未就绪（玩家未进入世界，HTTP 503） |

### 测试

```bash
cd cli && npm test
```

测试用 Node 内置 `node:test` 起本地 mock HTTP 服务，覆盖单条命令、流式批量、`aborted`、消息游标、鉴权、错误码与退出码。

## 热加载开发（行为包 / 资源包）

行为包（BP）、资源包（RP）以及其中的脚本（`BP/scripts`）和函数（`.mcfunction`）可以在**不重启游戏**的情况下热加载：把包放到游戏的开发包目录，改完文件后在游戏内执行 `/reload`。配合本仓库的 `mcdev` CLI，同步、重载、看日志三条命令就能完成一轮闭环。

### 两条产物线不要混

| 类型 | 位置 | 能否热加载 |
| --- | --- | --- |
| 行为包 / 资源包（`.mcaddon`、BP/RP、BP/scripts） | `com.mojang/development_behavior_packs/`、`com.mojang/development_resource_packs/` | 能。改脚本/函数内容后 `/reload` 生效 |
| 本仓库原生模组（`.levipack`，`preload-native` 的 `.so`） | `/sdcard/Android/media/org.levimc.launcher/minecraft/com.mojang.minecraftpe/mods/<模组名>/` | **不能**。改 C++ 必须重新构建、替换 `.so` 并重启游戏 |

`mcdev reload` 只重载行为包里的脚本与函数，不会重载原生 `.so`；`mcdev reload --all` 会重新加载世界与所有资源/行为包，**会重进地图**。

### 目录

游戏数据目录（`com.mojang`，以下为 Android + LeviLauncher 的默认位置）：

```
/sdcard/Android/media/org.levimc.launcher/minecraft/_shared/external/games/com.mojang/
├── development_behavior_packs/    开发中的行为包（热加载放这里）
├── development_resource_packs/    开发中的资源包
├── behavior_packs/                已导入的正式行为包（.mcpack 导入后在这里）
├── resource_packs/                已导入的正式资源包
├── minecraftWorlds/<世界ID>/      世界存档；world_behavior_packs.json / world_resource_packs.json 记录该世界启用的包
└── logs/
    ├── RealtimeGameLog-*.txt      本模组写入的实时游戏日志（见上一节「实时游戏日志」）
    └── ContentLog*.txt            游戏原生日志（退出游戏才落盘，别等它）
```

其他相关路径：

| 用途 | 路径 |
| --- | --- |
| 原生模组安装目录 | `/sdcard/Android/media/org.levimc.launcher/minecraft/com.mojang.minecraftpe/mods/<模组名>/` |
| 模组自身日志 | `/sdcard/Android/media/org.levimc.launcher/bedrock-devtool.log` |
| 命令消息落盘 | `/sdcard/Android/media/org.levimc.launcher/bedrock-devtool-messages.log`（每次启动清空） |
| 实时游戏日志目录 | `/sdcard/Android/media/org.levimc.launcher/minecraft/_shared/external/games/com.mojang/logs/` |

这些路径集中定义在 `cli/src/paths.js`（模组侧在 `src/GameLog.cpp`、`src/FileLog.cpp`），换设备时只改一处。`mcdev paths` 会检查并打印它们：

```bash
mcdev paths                               # 人类可读输出
mcdev paths --json                        # 机器可读
mcdev paths developmentBehaviorPacks      # 只输出单个路径，便于脚本赋值
```

**注意**：游戏运行期间不要往 `/sdcard/Download/DSH-Go/` 写文件，会触发启动器导入页并关掉游戏；直接写上面的开发包目录即可。

### 标准闭环

```bash
# 0. 确认前提：服务可达、玩家已进入世界、目录存在
mcdev health
mcdev paths

# 1. 修改仓库里的 BP/RP 源码

# 2. 同步到开发包目录（目录名与包名自定，和世界启用的包对应）
BP="$(mcdev paths developmentBehaviorPacks)"
cp -r <仓库里的BP目录>/. "$BP/<包名>/"
# 有 rsync 时更省事：rsync -a --delete --exclude node_modules --exclude '.git' <仓库里的BP目录>/ "$BP/<包名>/"

# 3. 在游戏内执行 /reload（等价于玩家手输）
mcdev reload          # /reload：重载所有行为包的脚本与函数，不重进世界
mcdev reload --all    # /reload all：重新加载世界与所有资源/行为包（会重进地图）

# 4. 读实时日志，确认加载的是新代码
mcdev log --lines 80 --grep "Scripting|error|warning"
mcdev log --follow --grep Scripting     # 持续跟踪新增行，Ctrl+C 退出

# 5. 触发游戏内测试入口并取回反馈（--wait 等待脚本输出的后续消息）
mcdev scriptevent xxx:test
mcdev scriptevent xxx:test --wait 1500
mcdev command "scriptevent xxx:test"   # 等价写法
mcdev messages --since 0 --limit 50     # 命令产生多条输出或异步结果时用这个补读
```

前提：包必须已在世界设置里启用。开发包首次使用通常需要在世界的「行为包 / 资源包」页面勾选一次（对应 `minecraftWorlds/<世界ID>/world_behavior_packs.json`、`world_resource_packs.json` 里的 UUID 条目），否则同步了也不会被加载。

**每次改动都在代码里打版本标记**（例如在 `worldLoad` 时 `console.info("xxx v1.2.3")`），`mcdev reload` 后用 `mcdev log` 看到新版本号才算加载成功。日志里版本没变，就不要相信改动生效了。

### `/reload` 与 `/reload all` 的区别

游戏内 `help reload` 原文：

```
reload:
重新加载所有行为包中的所有函数和脚本文件，或者重新加载世界和所有资源及行为包。
使用：
- /reload [all: reload_all]
```

| 命令 | 作用 | 是否重进世界 |
| --- | --- | --- |
| `/reload`（`mcdev reload`） | 重载所有行为包中的函数与脚本文件 | **不重进**，玩家留在原地，世界状态保留 |
| `/reload all`（`mcdev reload --all`） | 重新加载世界和所有资源及行为包 | **会重进地图**：玩家被重新载入世界，期间几秒内命令可能返回未确认，等 `mcdev health` 恢复 `playerReady: true` 再继续 |

### `/reload` 能生效和不能生效的改动

以下为游戏 1.26.52.3 的实测结论（来源：FakePlayer 项目探针，`api-probe-results.md` 的 reload 组；官方文档见 `gitRepos/bedrock-wiki/docs/commands/mcfunctions.md` 与 `docs/guide/project-setup.md`）：

| 改动 | `/reload` 是否生效 |
| --- | --- |
| 已有脚本文件、已有 `.mcfunction` 文件的**内容**修改 | 生效 |
| **新增或删除**脚本文件、改脚本入口或 manifest 结构 | 不生效，需退出世界再进入（或重新导入包） |
| 贴图/模型/音效等客户端资源 | 不保证；音效等需要完整重启游戏，视觉资源异常先退出重进世界再看 |
| 原生模组 `.so`（`.levipack`） | 不生效，必须重新构建并重启游戏 |

`/reload` 的运行时语义：

- 重载**所有**行为包的脚本与函数，命令不接受参数，不能指定单个包。
- 会再次触发 `worldLoad`（模块重新求值、顶层代码重新执行），也会触发 `system.beforeEvents.shutdown`；退出世界同样触发 `shutdown`，单凭它区分不了重载和退出。
- 旧定时器（`system.runInterval` 等）和旧事件订阅**自动失效，不残留**，不需要手工清理；但脚本内存里的计数器、缓存、冷却会归零。
- 世界里的实体（模拟玩家、自定义实体等）**不会被清除**；重载后旧实体句柄失效，应按持久化标识（tag / 世界动态属性）重新查找，不要复用内存句柄。
- 世界动态属性、存档数据跨 reload 保留。

### 故障排查

| 现象 | 先查 |
| --- | --- |
| `mcdev health` 连不上 | 游戏是否运行、是否加载了 Bedrock DevTool 原生模组；`mcdev paths` 看模组日志是否存在；模组日志末尾是否有 `HTTP 服务已监听` |
| `playerReady: false` | 还没进入世界，先进入一个存档 |
| `mcdev reload` 返回未捕获反馈 | reload 可能不产生聊天反馈；用 `mcdev log` 看是否有新的 `worldLoad` 日志，或 `mcdev command reload --json` 看原始结果 |
| 日志里没有新版本号 | 包没同步对目录 / 世界没启用该开发包 / 改动属于新增或删除文件 / reload 没成功 |
| 找不到实时日志 | 配置项 `realtimeGameLog` 是否为 `true`；游戏是否已启动并加载模组；`mcdev paths` 看 `logs/` 目录 |
| 日志里有 `=== 队列溢出` | 日志刷屏丢条，缩短等待时间或加大 `--grep` 筛选 |
| 改 C++ 后 reload 无效 | `.so` 不支持热重载，重建 `.levipack`、替换启动器模组目录并重启游戏 |

## 安全提示

默认监听 `0.0.0.0` 且无令牌，意味着**同网段任何设备都能执行游戏命令**。

- 只在本机使用：把 `config/config.json` 的 `listenAddress` 改成 `127.0.0.1`
- 需要局域网访问：至少设置一个 `token`
- 所有端点都会校验 `Origin` 头防 DNS rebinding，非本机来源返回 403

## 故障排查

| 现象                          | 排查                                                                        |
| ----------------------------- | --------------------------------------------------------------------------- |
| 端口连不上                    | 游戏是否在运行；`/health` 是否有响应；日志里是否有 `HTTP 服务已监听`        |
| 401 未授权                    | 配置里填了 `token`，但请求没带或带错；留空则不需要鉴权                      |
| `playerReady: false`          | 还没进入世界，先在游戏里进一个存档                                          |
| `feedback` 为空且 `verdict` 为 `success` | 该命令本身不产生聊天提示，属正常                                |
| `verdict` 为 `unconfirmed`    | 命令发出去了但反馈没抓到，**不要当成功**；查 `/health` 的 `capture` 统计      |
| 看不到流式效果                | `curl` 少加了 `-N`，输出被缓冲到连接关闭才显示                              |
| 400 提示改用 `/commands`      | 把 `commands` 数组发给了 `/command`，单条端点只认 `command`                 |
| 413 请求体过大                | 超过 `maxBodyBytes`（默认 1 MiB），分批发送或调大该值                       |
| 批量中途出现 `aborted`        | 主线程命令泵没在跑（游戏暂停/加载中/钩子失效），恢复后重发                  |
| 游戏崩溃                      | 查看 mod 日志末尾；确认没有在游戏运行时往 `/sdcard/Download/DSH-Go/` 写文件 |
| 命令没生效                    | 检查是否为目标选择器写错（`@s` 指玩家自己）；权限类命令需作弊开启           |

## 日志

mod 自身日志，proot 内可直接读：

```
/sdcard/Android/media/org.levimc.launcher/bedrock-devtool.log
```

启动器日志是 logcat-only（TAG `MinecraftLaunchTrace`），proot 内读不到。

## 接口说明

### 端点一览

| 方法 | 路径         | 作用                       | 响应           |
| ---- | ------------ | -------------------------- | -------------- |
| GET  | `/health`    | 服务与游戏状态，无需 token | JSON           |
| GET  | `/endpoints` | 本清单（服务自描述）       | JSON           |
| GET  | `/messages`  | 按序号游标拉消息           | JSON           |
| POST | `/command`   | 执行单条命令               | JSON           |
| POST | `/commands`  | 流式批量执行               | chunked NDJSON |

其余路径返回 404，响应体里同样带这份清单。

### `GET /endpoints`

不用翻文档就能知道有哪些接口：

```bash
curl -s http://127.0.0.1:19133/endpoints
```

```json
{
  "ok": true,
  "service": "bedrock-devtool",
  "build": "1206-145100",
  "endpoints": [
    {
      "path": "/health",
      "method": "GET",
      "summary": "服务与游戏就绪状态，含构建标识",
      "response": "json",
      "auth": false
    },
    {
      "path": "/commands",
      "method": "POST",
      "summary": "批量执行命令，逐条流式推送结果，无条数上限",
      "response": "ndjson-stream",
      "auth": true,
      "body": { "commands": "字符串数组" },
      "lineTypes": ["item", "aborted", "summary"]
    }
  ]
}
```

每项含 `path`、`method`、`summary`、`response`（`json` 或 `ndjson-stream`）、
`auth`（是否需要 token），带请求体或查询参数的端点另有 `body` / `query` 字段。
清单与实际路由一致，改了接口就跟着变。

路径写错时（404）响应体也带 `endpoints` 清单，可直接照抄正确写法：

```json
{"error":"未知路径","path":"/commnd","endpoints":[...]}
```

### `GET /health`

返回服务与游戏状态：

```json
{
  "ok": true,
  "service": "bedrock-devtool",
  "build": "1204-190333",
  "running": true,
  "clientReady": true,
  "playerReady": true,
  "scriptBusy": false,
  "latestMessageSeq": 131,
  "messageBufferSize": 5000,
  "commandTimeoutMs": 400
}
```

`build` 是构建标识，**只有这里返回**，用于确认运行的是哪一版。

`scriptBusy` 表示有命令在排队或等反馈。命令执行极快（6–21ms），
外部采样很难抓到 `true`，不要用它做精确观测。

### `GET /messages?since=<seq>&limit=<n>`

按序号游标拉取游戏消息历史，用于获取多条输出或异步任务的后续结果。

```bash
curl -s 'http://127.0.0.1:19133/messages?since=0&limit=50'
```

返回 `messages` 数组（每项含 `seq` / `ts` / `text`）与 `latestSeq`。
下次请求把 `since` 设为上次的 `latestSeq` 即可增量拉取。

内存保留最近 5000 条，同时异步落盘到 `bedrock-devtool-messages.log`（每次启动清空）。

### `POST /command`

单条命令，一次性 JSON 响应。

请求体：

```json
{ "command": "字符串，不含前导斜杠" }
```

服务线程入队后返回等待，游戏主线程取出执行，随后在时间窗内轮询 `GuiData` 消息列表取回反馈。

请求体里带 `commands`（批量）时返回 400 并提示改用 `/commands`。

### `POST /commands`

流式批量，用法与行格式见上文「批量执行（流式）」。

请求体：

```json
{ "commands": ["time set day", "weather clear"] }
```

`commands` 必须是字符串数组，不能为空数组，条目不能混入非字符串或空字符串；
条目数不设上限，只受 `maxBodyBytes` 约束。

响应为 `Content-Type: application/x-ndjson` + `Transfer-Encoding: chunked`：
先逐条推 `item` 行，最后推一行 `summary` 后关闭连接；主线程停摆时先推 `aborted`
再推 `summary`。参数校验全部在开流之前完成，非法请求得到的是普通 4xx JSON，
不会是一个已经开始又中途出错的流。

### 错误响应

| 状态码 | 含义                                                                    |
| ------ | ----------------------------------------------------------------------- |
| 400    | `/command`：请求体不是合法 JSON，或缺少 `command` 字段                  |
| 400    | `/commands`：`commands` 不是数组、为空数组、含非字符串条目或空字符串    |
| 400    | 把批量发给 `/command`（请求体含 `commands`）：提示改用 `/commands`      |
| 401    | token 缺失或不匹配                                                      |
| 403    | 请求带了非本机 `Origin` 头                                              |
| 404    | 路径不存在，响应体为 `{"error":"未知路径"}`；可用端点见「接口说明」小节 |
| 405    | 方法不对（`/command`、`/commands` 只接受 POST）                         |
| 413    | 请求体超过 `maxBodyBytes`，响应里带该上限值                             |
| 503    | 游戏未就绪：玩家还没进入世界                                            |

## 目录

```
bedrock-devtool/
├── CMakeLists.txt      构建配置
├── manifest.json       mod 清单（启动器据此识别与加载）
├── config/             默认配置，随包分发
├── cmake/              交叉编译工具链、stub 库、导出符号脚本、打包脚本
├── third_party/        随仓库分发的依赖（preloader 头文件、fmt、nlohmann json）
├── include/            头文件
├── src/                C++ 源码
├── scripts/build.sh    构建入口
├── scripts/check.sh    C++ 格式与自检
├── cli/                Node.js 命令行客户端（零依赖）
└── README.md           本文档
```
