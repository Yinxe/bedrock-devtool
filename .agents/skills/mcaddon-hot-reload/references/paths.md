# 路径与日志格式

所有路径集中定义在 `cli/src/paths.js`，模组侧在 `src/GameLog.cpp`、`src/FileLog.cpp`、`src/BridgeServer.cpp`。
`bd paths` 会打印并检查存在性；`bd paths <key>` 只输出单个路径。

## 目录

根目录（LeviLauncher + Android）：

```
/sdcard/Android/media/org.levimc.launcher/
├── bedrock-devtool.log                  原生模组日志（proot 内可直接读）
├── bedrock-devtool-messages.log         命令消息异步落盘（每次启动清空）
└── minecraft/
    ├── com.mojang.minecraftpe/mods/     启动器原生模组（.levipack 解压后在这里）
    │   └── <模组名>/manifest.json、*.so、config/config.json
    └── _shared/external/games/com.mojang/   游戏数据目录（com.mojang）
        ├── development_behavior_packs/  开发行为包（热加载用这里，不是 behavior_packs）
        ├── development_resource_packs/  开发资源包
        ├── behavior_packs/              已导入的正式行为包
        ├── resource_packs/              已导入的正式资源包
        ├── minecraftWorlds/<世界ID>/    世界存档
        │   ├── world_behavior_packs.json
        │   └── world_resource_packs.json
        └── logs/
            ├── RealtimeGameLog-*.txt    本模组写的实时游戏日志
            └── ContentLog*.txt          游戏原生日志（退出时才落盘）
```

## 开发包目录 vs 正式包目录

- `development_behavior_packs` / `development_resource_packs`：官方推荐的热加载位置，包不写入世界缓存，改完文件 `/reload` 即生效。
- `behavior_packs` / `resource_packs`：通过 `.mcpack`/`.mcaddon` 导入的稳定包。
- 世界必须**启用**对应开发包（`world_behavior_packs.json` 里要有该包 UUID），否则同步了也不会被加载。开发包首次通常要在世界设置里勾选一次。

## 实时游戏日志

由原生模组钩住游戏内容日志入口后逐条写入，**运行期间就能读**，不必等退出游戏。

- 文件名：`RealtimeGameLog-<YYYY-MM-DD>_<HH-MM-SS>-<构建标识>.txt`
- 每次启动游戏新建一份，**保留最近 5 份**；只清理这个前缀，不碰游戏原生日志。
- 文件头含构建标识、会话开始时间、级别/区域名解码是否降级。
- 行格式与游戏内容日志一致：

```
21:03:12[Scripting][inform]-Plugin Discovered [假人框架] PackId [...]
21:03:15[Dimensions][warning]-fakeplayertest |  -> format_version: ...
```

- 级别与区域名解码失败时降级为 `[area12][level1]`，文件头会注明。
- 队列溢出时会写 `=== 队列溢出，已丢弃 N 条日志 ===`，看到它说明日志有缺口。
- 配置项 `realtimeGameLog` 为 `false` 时不产生实时日志（文件也不会创建）。

## 取最新日志

```bash
bd log                      # 最新实时日志最后 50 行
bd log --lines 200          # 最后 200 行
bd log --lines 0            # 全部
bd log --grep "Scripting"   # 正则（不区分大小写）过滤
bd log --follow --grep err  # 持续跟踪新增行
bd log /path/to/file.txt    # 指定文件
```

`bd log` 按**修改时间**选最新文件，不按文件名字典序（同一秒内重启会带 `-1` 后缀，字典序不可靠）。
