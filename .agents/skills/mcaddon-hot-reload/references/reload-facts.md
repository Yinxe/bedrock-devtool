# /reload 行为依据

来源：FakePlayer 项目探针实测（2026-12-05，Android + LeviLauncher 1.6.0，游戏 1.26.52.3）与官方文档（bedrock-wiki）。

## 命令

- `/reload`：重新加载**所有**行为包的函数与脚本文件；不接受参数，不能指定单个包。
- `/reload all`：与 `/reload` 同类的快捷重载（wiki 记为「a quicker shortcut for reloading a world」）；本 CLI 用 `bd reload --all`。
- 成功时游戏反馈 `函数和脚本文件已重新加载`（中文客户端）。
- 通过 `bd reload` 走的是 `POST /command`，与玩家手输 `/reload` 等价。

## 实测结论（游戏 1.26.52.3）

| 问题 | 结论 |
| --- | --- |
| `/reload` 后旧定时器是否残留 | 不残留；旧 `runInterval` 停止，新会话计数器从 20 重新开始 |
| `/reload` 是否触发 `worldLoad` | **会**再次触发；模块顶层代码重新执行 |
| `/reload` 是否触发 `system.beforeEvents.shutdown` | **会**触发；退出世界也触发同一事件，单凭它不能区分两者 |
| `/reload` 后旧事件订阅是否残留 | 不残留，不会重复累加 |
| `/reload` 后世界里的模拟玩家/实体 | 不被清除；实体仍在，但脚本内存状态重置，旧句柄失效 |
| `/reload` 后标签/动态属性 | 保留 |
| 内存里的计数器/冷却/缓存 | 归零（纯内存，不持久化） |
| 能否只 reload 某一个包 | 不能 |

## 什么能热加载、什么不能

| 改动 | `/reload` 是否生效 | 依据 |
| --- | --- | --- |
| 已有脚本/函数文件的内容修改 | 能 | 官方文档：保存文件后游戏内 `/reload` 即应用 |
| 新增或删除脚本文件 | **不能** | 需退出世界重进（文件集合变化） |
| 脚本入口、manifest 结构变化 | 不保证 | 退出重进最稳 |
| 函数（`.mcfunction`）内容 | 能 | 官方文档 |
| 贴图/模型/音效等客户端资源 | 不保证；音效需完整重启 | 官方 troubleshooting：按路径访问的资源要重载游戏 |
| 原生模组 `.levipack`（C++ `.so`） | **不能** | 原生库在进程内加载，须重新构建并重启游戏 |

## 开发建议

1. **版本标记**：`worldLoad` 时输出 `console.info("<模组> vX.Y.Z")`；`bd reload` 后用 `bd log --grep "vX.Y.Z"` 确认新代码已加载。日志里看不到新版本，就不要相信改动生效。
2. **reload 后重新获取实体**：用持久化标识（tag、世界动态属性）扫描重建，不复用重载前的内存句柄。
3. **重载前可保存状态**：挂在 `system.beforeEvents.shutdown` 上；但要知道退出世界也会触发它。
4. **新增文件要退出世界重进**：`/reload` 只重载已加载的文件集合。
5. **先同步再 reload**：reload 在同步之前执行等于加载旧文件。

## 参考

- `gitRepos/bedrock-wiki/docs/commands/mcfunctions.md`：development 包与 `/reload`
- `gitRepos/bedrock-wiki/docs/guide/project-setup.md`：Development Packs、`/reload all`
- `gitRepos/bedrock-wiki/docs/scripting/game-tests.md`：`/reload` 重载所有函数与脚本
- FakePlayer 项目 `docs/research/api-probe-results.md` 组 reload（R1–R4）
