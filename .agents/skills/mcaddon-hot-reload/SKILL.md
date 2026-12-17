---
name: mcaddon-hot-reload
description: Minecraft 基岩版（MCBE）模组的热加载开发闭环：把行为包/资源包同步到游戏的开发包目录，用 `bd reload` 触发游戏内 /reload，再读模组实时写入的游戏日志确认生效。适用于开发 mcaddon（BP/RP/BP/scripts）、改脚本后想不重启游戏验证、排查「改了代码游戏里没反应」「日志没内容」「reload 后状态不对」等场景；同时覆盖本项目原生 C++ 模组（.levipack）无法热重载、只能重启游戏这一边界。
whenToUse: 用户要在 MCBE 行为包/资源包开发中热加载脚本或函数、改完代码同步到游戏并 reload、读实时游戏日志确认版本与报错，或询问开发包目录/日志目录在哪。也用于判断某项改动能否靠 /reload 生效。
---

# MCBE 模组热加载开发闭环

配套 CLI：`bd`（本仓库 `cli/`，零依赖 Node.js 20+，已安装到 PATH）。它通过游戏内 Bedrock DevTool 原生模组的 HTTP 服务执行命令；实时游戏日志也由该原生模组写入。

## 先分清两条产物线

| 类型 | 位置 | 能否 `/reload` 热加载 |
| --- | --- | --- |
| 行为包 / 资源包（mcaddon、BP/RP、BP/scripts） | 游戏数据目录的 `development_behavior_packs` / `development_resource_packs` | 能（脚本与函数内容改动） |
| 本项目原生模组（`.levipack`、`preload-native`） | 启动器原生模组目录 `.../mods/<名称>/` | **不能**。改 `.so` 必须重新构建、替换、重启游戏 |

`bd reload` 只能重载脚本/函数，不能重载 `.so`。改了 C++ 代码要走构建 + 替换 + 重启游戏。

## 关键路径（由 `bd paths` 实时确认）

游戏数据目录（`com.mojang`）：

```
/sdcard/Android/media/org.levimc.launcher/minecraft/_shared/external/games/com.mojang/
├── development_behavior_packs/    开发中的行为包（不被世界缓存，改完 /reload 生效）
├── development_resource_packs/    开发中的资源包
├── behavior_packs/                已导入的正式行为包（世界内导入的 .mcpack 落这里）
├── resource_packs/                已导入的正式资源包
├── minecraftWorlds/<世界ID>/      世界存档；world_behavior_packs.json / world_resource_packs.json 记录世界启用的包
└── logs/                          日志目录（见下）
```

- 原生模组（.levipack）安装目录：`/sdcard/Android/media/org.levimc.launcher/minecraft/com.mojang.minecraftpe/mods/<名称>/`，内含 `manifest.json`、`libbedrock_devtool.so`、`config/config.json`。
- 模组日志：`/sdcard/Android/media/org.levimc.launcher/bedrock-devtool.log`
- 命令消息落盘：`/sdcard/Android/media/org.levimc.launcher/bedrock-devtool-messages.log`（每次启动清空）
- **实时游戏日志**（本原生模组实现）：`.../com.mojang/logs/RealtimeGameLog-<日期>_<时间>-<构建标识>.txt`，每次启动新建一份、保留最近 5 份；行格式与游戏原生日志一致，如 `21:03:12[Scripting][inform]-...`。游戏原生 `ContentLog*.txt` 要退出游戏才落盘，不要等它。
- 游戏运行期间**不要**往 `/sdcard/Download/DSH-Go/` 写文件，会触发启动器导入页并关掉游戏；直接写上面的开发包目录。

更多细节见 `references/paths.md`。

## 标准闭环

```bash
# 0. 一次性确认：服务活着、玩家已进世界、路径都在
bd health
bd paths

# 1. 改仓库里的 BP/RP 源码

# 2. 同步到开发包目录（脚本/函数/行为包内容）
BP="$(bd paths developmentBehaviorPacks)"
rsync -a --delete --exclude node_modules --exclude '.git' <仓库里的BP目录>/ "$BP/<包名>/"
# 没有 rsync 时：cp -r <仓库里的BP目录>/. "$BP/<包名>/"
# 包必须在世界设置里启用过（development 包首次需进世界勾选一次）

# 3. 热重载（游戏内 /reload）
bd reload          # 等价于 /reload
bd reload --all    # 等价于 /reload all

# 4. 读实时日志确认加载的是新代码
bd log --lines 80 --grep "版本|Scripting|error|warning"
# 或者看最近日志：bd log --lines 100
# 持续跟踪：bd log --follow --grep Scripting

# 5. 验证行为（以玩家身份执行命令，取游戏反馈）
bd command "scriptevent xxx:test"
bd messages --since 0 --limit 50
```

**每次 reload 前在代码里打版本标记**（例如 `worldLoad` 时 `console.info("xxx v1.2.3")`），用 `bd log` 看到新版本号才算加载成功。日志里的版本号没变，就不要相信改动生效了。

## 热重载能生效什么、不能生效什么（实测，1.26.52.3）

- `/reload` 重载**所有**行为包的脚本与函数，不能指定单个包。
- 仅修改已有脚本/函数**内容**：`/reload` 生效。
- **新增或删除**脚本文件、改动脚本入口/manifest 结构：`/reload` 不会生效，需退出世界再进入（或重新导入包）。
- `/reload` 会再次触发 `worldLoad`，也会触发 `system.beforeEvents.shutdown`；旧定时器与旧事件订阅自动失效（模块会重新求值），不需要手工清理，但**内存状态会归零**。
- 世界里的实体（模拟玩家、自定义实体等）**不会**被 reload 清除；脚本重载后旧实体句柄失效，应按持久化标识（tag / 世界动态属性）重新获取，不要依赖内存里的句柄。
- 资源包里的贴图/模型/音效等客户端资源：`/reload` 不保证完全刷新，音效等需要完整重启游戏；视觉资源异常先退出重进世界再看。
- 世界动态属性、存档数据跨 reload 保留；脚本内存里的计数器/缓存/冷却会丢失。

依据见 `references/reload-facts.md`。

## 故障排查

| 现象 | 先查 |
| --- | --- |
| `bd health` 连不上 | 游戏是否运行、是否加载了 Bedrock DevTool 原生模组；`bd paths` 看模组日志是否存在；模组日志末尾是否有 `HTTP 服务已监听` |
| `playerReady: false` | 还没进入世界 |
| `bd reload` 返回未捕获反馈 | reload 可能不产生聊天反馈，看 `bd log` 是否有新的 `worldLoad` 日志；必要时 `bd command reload` 看原始 JSON |
| 日志里没有新版本号 | 包没同步对目录 / 世界没启用该开发包 / 改动属于新增或删除文件 / reload 没执行成功 |
| 日志文件不存在 | 模组配置 `realtimeGameLog` 是否为 true；游戏是否已启动并加载模组；`bd paths` 看 `logs/` 目录 |
| 日志里有 `=== 队列溢出` | 日志刷屏丢条，缩短等待或提高筛选 |
| 改 C++ 代码后 reload 无效 | `.so` 不支持热重载，必须重建 `.levipack`、替换启动器模组目录并重启游戏 |

## 相关命令速查

| 命令 | 作用 |
| --- | --- |
| `bd health` | 服务与游戏状态（`playerReady`、`build`、`latestMessageSeq`） |
| `bd paths [--json]` | 打印开发包目录、日志目录、实时日志路径 |
| `bd reload [--all]` | 游戏内 `/reload`（热重载脚本与函数） |
| `bd log [--lines n] [--grep p] [--follow]` | 读/跟踪最新实时游戏日志；也可传日志文件路径 |
| `bd command <命令...>` | 以玩家身份执行单条命令并取反馈 |
| `bd commands <...>` | 流式批量执行（stdin/文件也支持） |
| `bd messages --since N --limit N` | 按游标拉游戏消息历史 |

连接参数：`--url` / `--host` / `--port` / `--token`，默认读仓库 `config/config.json` 与 `127.0.0.1:19133`。
