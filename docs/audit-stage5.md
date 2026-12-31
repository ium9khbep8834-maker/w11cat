# w11cat 阶段 5：性能优化与长期运行稳定性治理

- 阶段 4 基线提交：`bdb2d0c1e68f997a6b15e747a0bd4f2236787b2a`
- 目标分支：`master`
- 阶段 5 原则：先审查与测量，再按数据优化；不改变 Hook/RVA/ABI/MinHook、watcher、安装事务、配置 schema 与发布边界。

## 一、阶段 5.0：现状审查与基线测量

### 1.1 测量环境

| 项目 | 值 |
|---|---|
| OS | Windows 11 专业版 26H2，Build 26300 |
| StartMenu.dll | 2610.22004.400.0 |
| 会话 | 非管理员交互会话 |
| 显示 | 1680×1050，系统 DPI 96（100%），单活动显示输出（另有虚拟显示适配器，未用于兼容性结论） |
| 构建 | zig 0.15.2，Windows SDK 10.0.22621.0（`tools/build_zig.ps1`，`-O2`） |
| 配置样本 | 5 个原生分类 + 2 个自定义分类（`ai` 6 应用、`娱乐` 1 应用），共 50 个应用；`dirty keys = 5`（`cat:0`、`cat:15`、`cat:16` 及 2 个自定义） |
| 测试包 | 本地临时包（`build/s5pkg`，DLL 与 watcher 哈希匹配），未改 `dist/` / `release/` |

### 1.2 诊断实现与测量方法

新增可选诊断模块（默认关闭，不改变正常路径行为）：

- `src/w11cat/core/perf_stats.h`：纯统计函数 `PercentileUs`（nearest-rank），可离线单测。
- `src/w11cat/core/perf.h/.cpp`：`NowUs()` 使用 `QueryPerformanceCounter` 单调时钟；`Scope` RAII 计时；`Record` 记录 count/fail/total/max/样本，`Add` 计数器，`Gauge` 当前值。
- 开关：仅当 `<dataDir>\perf.enable`（`%LOCALAPPDATA%\Win11StartCategoryStudio\perf.enable`）在 worker 初始化时存在才启用；不写逐条日志。
- 控制：`perf.reset` 重置统计（保留当前 gauge）；`perf.dump` 触发一次转储到 `<dataDir>\perf-latest.json`；worker 退出时自动转储一次。
- 资源：进程 Private Bytes / Working Set / Handle Count / Thread Count / GDI / USER 对象通过 `K32GetProcessMemoryInfo`、`GetProcessHandleCount`、Toolhelp 线程快照、`GetGuiResources` 采集。
- 样本上限：每个路径最多保存 200,000 个 `uint32_t` 微秒样本；count/total/max 始终精确。所有计时数值包含诊断自身开销（开启时）；优化前后使用同一套诊断代码与同一方法。
- 默认关闭时 `Scope` 只做一次原子读取，`Record/Add/Gauge` 直接返回；发布运行不产生 perf 文件或日志。
- 单元测试新增 `TestPerfStats` 13 项断言（空样本、单样本、1..100 的 P50/P95/P99、乱序输入、边界夹取、4 样本）。

被测场景（每个场景前通过 `perf.reset` 清空统计，结束后 `perf.dump` 保存 JSON 到 `build/s5/`，未提交）：

| 场景 | 说明 |
|---|---|
| 隐藏态 15s（启动后） | 宿主已 attach、尚未打开开始菜单；启动/预热基线 |
| 首次打开 3s | 隐藏态 reset 后按 Win 打开菜单，统计菜单变为可见后的刷新 |
| 可见稳态 60s | 菜单保持打开 60s，采集重复刷新 |
| 用户移动 7s | 菜单打开后通过右键 →「将 WorkBuddy AI 移动到」→「其他」移动 1 次应用，随后 5s 菜单保持打开 |
| 菜单关闭后隐藏 15s | 关闭菜单后，宿主内重建恢复与后台兜底刷新 |

### 1.3 关键路径计时基线

#### 可见稳态 60s（菜单保持打开）

| 路径 | 次数 | avg (µs) | P50 | P95 | P99 | max | total (ms) |
|---|---:|---:|---:|---:|---:|---:|---:|
| `tick.total`（每 250ms 的 UI 工作） | 230 | 3698.17 | 3628 | 4326 | 4519 | 4950 | 850.58 |
| `ui.send`（worker→UI 调度往返） | 230 | 3928.69 | 3855 | 4587 | 4796 | 5115 | 903.60 |
| `visual.total`（整次 VisualPass） | 230 | 3418.59 | 3360 | 4033 | 4244 | 4336 | 786.28 |
| `updateCard` | 1610 | 242.46 | 241 | 336 | 428 | 567 | 390.36 |
| `updateCard.tree`（标签/徽标视觉树扫描） | 1610 | 171.38 | 175 | 224 | 301 | 456 | 275.93 |
| `card.snapshot`（卡片快照采集） | 1610 | 37.21 | 42 | 76 | 100 | 240 | 59.92 |
| `card.sync`（仅 dirty 卡） | 1150 | 22.05 | 23 | 35 | 47 | 228 | 25.36 |
| `card.classify` | 1150 | 10.81 | 10 | 19 | 30 | 189 | 12.44 |
| `card.plan` | 1150 | 4.45 | 3 | 10 | 17 | 35 | 5.11 |
| `card.stackRead` | 920 | 3.50 | 3 | 5 | 6 | 15 | 3.22 |
| `card.stackWrite`（检查并仅差异写入） | 920 | 0.25 | 0 | 1 | 1 | 9 | 0.23 |
| `card.itemsWrite`（顶层 ItemsSource 写入） | 0 | - | - | - | - | - | 0 |
| `winrt.class_obj`（`get_class_name`） | 97,716 | 0.57 | 0 | 1 | 3 | 189 | 55.87 |
| `desired.card`（卡片路径的 `BuildDesiredState`） | 1150 | 41.04 | 38 | 61 | 78 | 215 | 47.20 |
| `apply.total` | 57 | 348.28 | 346 | 399 | 499 | 499 | 19.85 |
| `apply.enum`（完整快照枚举） | 57 | 148.68 | 145 | 184 | 233 | 233 | 8.48 |
| `apply.registryUpdate`（临时副本 + `Update`） | 57 | 37.96 | 36 | 52 | 63 | 63 | 2.16 |
| `apply.mapValidate` | 57 | 8.65 | 8 | 16 | 29 | 29 | 0.49 |
| `apply.syncNative` | 57 | 1.75 | 2 | 2 | 2 | 2 | 0.10 |
| `apply.syncCustom` | 57 | 13.98 | 13 | 20 | 35 | 35 | 0.80 |
| `group.read`（每轮 2 个自定义分组） | 114 | 4.52 | 6 | 8 | 11 | 16 | 0.52 |
| `group.set` | 0 | - | - | - | - | - | 0 |
| `desired.apply`（ApplyPass 内 `BuildDesiredState`） | 57 | 55.81 | 54 | 74 | 121 | 121 | 3.18 |

稳态计数与分布（60s）：

| 指标 | 数值 |
|---|---:|
| VisualPass 遍历对象数 | 82,570（平均 359/次，上限 3000） |
| 调用 `UpdateCard` 的卡片数 | 1610（7 张/次 × 230 次） |
| `updateCard.tree` 实际访问节点数 | 79,120（平均 49.1/卡） |
| 脏卡同步次数 / 无变化次数 | 1150 / 1150（`card.changed=0`、`card.topChanged=0`、`card.stackChanged=0`） |
| 非脏卡 `SyncCardItems` 直接返回 | 460 |
| `card.preview.items` / `nested` / `stackObjects` | 3910 / 1610 / 920 |
| `stackReadItems` | 2760（920 次读取，平均 3 项/次） |
| `card.snapshot.dirty` / `.notDirty` | 1150 / 460 |
| `BuildDesiredState` 总调用 | 1207（ApplyPass 57 + 卡片路径 1150） |
| 原生分组同步：changed / unchanged | 0 / 285 |
| 自定义分组同步：created / updated / unchanged | 0 / 0 / 114 |
| `apply.incomplete` / 失败 | 0 / 0 |
| `exceptions.unknown` | 0 |
| `winrt.class_abi` | 0（本配置路径无 ABI 类名读取） |

稳态可见时 UI 线程忙碌比例：`tick.total` 850.58ms / 60s ≈ 1.42% 单核（4Hz，每次平均 3.7ms，P99 4.52ms，最大 4.95ms）。

#### 首次打开 3s（reset 后打开，统计窗口约 4.8s）

| 路径 | 次数 | avg (µs) | P95 | P99 | max | total (ms) |
|---|---:|---:|---:|---:|---:|---:|
| `tick.total` | 18 | 2920.22 | 4315 | 4315 | 4315 | 52.56 |
| `ui.send` | 18 | 3197.89 | 4679 | 4679 | 4679 | 57.56 |
| `visual.total` | 14 | 3366.57 | 3722 | 3722 | 3722 | 47.13 |
| `updateCard` | 98 | 235.58 | 324 | 438 | 438 | 23.09 |
| `updateCard.tree` | 98 | 166.95 | 211 | 316 | 316 | 16.36 |
| `card.snapshot` | 98 | 35.04 | 66 | 87 | 87 | 3.43 |
| `desired.card` | 70 | 39.10 | 53 | 76 | 76 | 2.74 |
| `card.sync` | 70 | 22.84 | 35 | 42 | 42 | 1.60 |
| `apply.total` | 5 | 361.00 | 421 | 421 | 421 | 1.80 |

- 首次打开窗口内 `card.changed=0`、`card.itemsWrite=0`、`group.set=0`；说明卡片同步已在 attach/worker 初始化阶段完成，打开动作本身只是增加可见态 VisualPass 频率。
- 日志时间戳：宿主 attach → `[life] running` ≈ 266ms；attach → 首批 `[card] sync` ≈ 297ms（Windows 11 26300 实测一次）。

#### 用户移动应用（1 次移动 + 5s 观察，窗口 7.0s）

| 路径 / 指标 | 数值 |
|---|---:|
| 移动次数（`[cfg] AddApp` 日志） | 1（WorkBuddy AI：`custom:...ai` → `cat:0`） |
| `apply.total`（最大/移动轮） | 511µs（8 次平均 413.6µs） |
| `apply.syncNative` / `apply.syncCustom`（移动轮） | 90µs / 55µs |
| `group.set` 次数 / 写入操作数 / 总条目 | 2 / 2 / 28 |
| `native.changed` / `custom.updated` | 1 / 1 |
| `card.changed` / `card.topChanged` / `card.itemsWrite` | 1 / 1 / 1 次，1953µs |
| `updateCard` 最大（含写卡片） | 2226µs |
| `card.sync` 最大 | 2035µs |
| 其余 134 次脏卡同步 | 无变化（`card.unchanged=134`） |
| 无变化同步 | `desired.card` 135 次（4.82ms 合计，avg 35.7µs） |
| `visual.total` | 27 次 avg 3267.9µs，max 5137µs |
| `hook.displayName.calls` / extra | 5 次 / avg 2.4µs |

#### 隐藏态 15s（菜单关闭后）

| 路径 | 次数 | avg (µs) | P95 | max | total (ms) |
|---|---:|---:|---:|---:|---:|
| `tick.total` | 60 | 853.02 | 3358 | 7999 | 51.18 |
| `visual.total` | 8 | 4254.75 | 7437 | 7437 | 34.04 |
| `updateCard` | 56 | 315.66 | 529 | 2896 | 17.68 |
| `updateCard.tree` | 56 | 160.52 | 200 | 368 | 8.99 |
| `apply.total` | 15 | 362.07 | 453 | 453 | 5.43 |
| `card.snapshot` | 56 | 37.55 | 80 | 90 | 2.10 |
| `desired.card` | 40 | 39.40 | 60 | 76 | 1.58 |
| `card.sync` | 40 | 90.72 | 39 | 2610 | 3.63 |

- 隐藏态每次 tick 平均 0.85ms；`VisualPass` 降频到约每 2s 一次（15s 内 8 次）。
- 本次隐藏窗口内宿主重建触发了 2 次卡片修正（`card.changed=2`、`card.stackChanged=2`、`card.topChanged=1`、`card.itemsWrite=1` 1.688ms、`card.stackWrite` 1.06ms），证明兜底刷新在菜单关闭后仍能修复宿主重建，且无异常/失败。

#### 启动后隐藏态 15s（首次打开前）

| 路径 | 次数 | avg (µs) | P95 | max | total (ms) |
|---|---:|---:|---:|---:|---:|
| `tick.total` | 61 | 814.46 | 3750 | 9638 | 49.68 |
| `visual.total` | 8 | 3914.25 | 8969 | 8969 | 31.31 |
| `updateCard` | 56 | 245.50 | 414 | 564 | 13.75 |
| `updateCard.tree` | 56 | 174.21 | 311 | 383 | 9.76 |
| `apply.total` | 15 | 378.93 | 497 | 497 | 5.68 |
| `card.snapshot` | 56 | 36.98 | 83 | 118 | 2.07 |
| `desired.card` | 40 | 41.85 | 63 | 101 | 1.67 |
| `card.sync` | 40 | 22.15 | 44 | 54 | 0.89 |

### 1.4 资源基线

| 时点 | Private Bytes | Working Set | Handles | Threads | GDI | USER |
|---|---:|---:|---:|---:|---:|---:|
| 启动后隐藏（首次打开前，15s） | 88.0 MB | 117.9 MB | 1198 | 88 | 1 | 50 |
| 首次打开 3s | 88.3 MB | 118.7 MB | 1228 | 89 | 1 | 57 |
| 可见稳态 60s（未右键菜单） | 86.7 MB | 117.6 MB | 988 | 28 | 1 | 29 |
| 用户移动后（右键菜单+子菜单已使用） | 95.2 MB | 129.8 MB | 1034 | 24 | 44 | 31 |
| 关闭菜单隐藏 15s（同上之后） | 95.0 MB | 129.5 MB | 1031 | 23 | 44 | 31 |

说明：

- 进程为 StartMenuExperienceHost；数值为宿主 + 注入 DLL 的进程整体值，线程数在 23~111 间波动（系统线程池/宿主自身，见第三节需长时观察）。
- 使用一次右键菜单+子菜单后 GDI 对象由 1 变为 44，并在菜单关闭后保持 44；Private/Working Set 增加约 7~8MB，菜单关闭后未立即回落。该现象需要长时间浸泡判断是宿主自身有界缓存还是泄漏，阶段 5.0 不据此直接判定为泄漏。
- `cache.stack = 4`、`cache.image = 0`、`appVms.size = 50`、`registry.present = 50`、`groups.custom = 2`、`dirty.keys = 5` 在稳态窗口保持恒定。
- `runtime.worker = 1`、`runtime.hookActive = 0`（采样时无在途 hook 回调）、`runtime.state = 2 (Running)`。
- 全部场景 `exceptions.unknown = 0`、`apply.incomplete = 0`、`card.fail.* = 0`、`stack rewrite failed` 日志为 0。

### 1.5 模块性能热点表（按实测收益排序）

| 优先级 | 热点 | 证据（可见稳态 60s） | 是否可优化 | 备注 |
|---|---|---|---|---|
| P1 | `UpdateCard` 标签/徽标视觉树扫描 `updateCard.tree` | 275.93ms/min，占 `updateCard` 390.36ms 的 70.7%、`visual.total` 786.28ms 的 35.1%；79,120 节点/min，49.1 节点/卡 | 是 | 每 250ms 对全部 7 张卡片重复深度扫描；无变化时仍扫描 |
| P2 | VisualPass 全视觉树遍历（含 `ClassOfObj`） | `visual.total` 786.28ms/min；遍历 82,570 节点/min；`winrt.class_obj` 97,716 次/min、55.87ms/min | 有风险 | 359 节点/次 × 4Hz；用于发现 CategoryControl 与宿主重建，不能简单跳过 |
| P3 | 脏卡重复同步 + 每卡重复 `BuildDesiredState` | 1150 次卡片同步/min 全部无写入；`desired.card` 47.20ms/min（1150 次），是 `desired.apply` 3.18ms 的 15 倍；`card.snapshot` 59.92ms/min、`card.sync` 25.36ms/min；920 次 stackRead/stackWrite 检查、0 次写入 | 是（可缓存同轮期望状态） | 未变化的 ItemsSource 没有实际写入（已正确跳过写），但重复做快照/分类/布局/比较 |
| P4 | ApplyPass 周期扫描 | 57 次/min，348.28µs/次，19.85ms/min；枚举 50 应用/5 原生分类/2 自定义分组；`BuildDesiredState` 3.18ms/min | 低收益 | 无脏标记时约 1s 一次兜底；同时是宿主重建后恢复的基础 |
| P5 | `ClassOfObj` 高频调用 | 97,716 次/min，0.57µs/次，55.87ms/min | 局部 | 大部分来自 VisualPass 遍历与卡片树扫描；单次成本低，但调用量高 |
| P6 | 原生/自定义分组同步 | 稳态 0 次 `SetGroupApps`；移动场景 2 次共 100µs、写入 2 次 | 否（已增量） | 未变化不写；符合阶段 4 约束 |
| P7 | Hook 额外工作 | `hook.displayName.extra` 2.4µs/次（7s 窗口 5 次）；`hook.catGroups` 额外为 ApplyPass 成本 | 否（低） | 上下文/菜单 Hook 仅用户操作触发，未在隔离窗口捕获；无高频证据 |
| P8 | 日志/字符串/分配 | 稳态 `Log` 不产生逐条日志（`Log` 只在变化时输出）；`std::wstring`/`ClassOfObj` 分配包含在 P2/P5 | 观察 | 未发现独立热点；不做无数据支持的全局缓存 |

结论：已确认“存在可避免的重复工作”（P1/P3），但**不存在无意义的写操作**：稳态 60s `card.changed=0`、`card.topChanged=0`、`card.stackChanged=0`、`card.itemsWrite=0`、`group.set=0`。UI 线程平均每次 tick 3.7ms、P99 4.52ms、最大 4.95ms，当前无响应退化证据；优化目标以降低重复扫描/重复计算为主，不改变调度语义。

### 1.6 生命周期与稳定性风险清单（代码审查 + 基线证据）

| 编号 | 风险 / 发现 | 位置 | 级别 | 证据与处理计划 |
|---|---|---|---|---|
| R1 | **堆叠内部项读取失败后继续使用部分序列**：`card.stackRead` 异常仅记日志，继续按不完整 `curSeq` 计算布局并可能重写堆叠内容 | `ui/category_card_sync.cpp` | 高（稳定性） | 代码审查确认；违反“失败时不使用部分结果覆盖有效状态”。计划在 5.2 改为读取失败即放弃本次卡片更新并保留原 ItemsSource/堆叠内容 |
| R2 | **顶层 ItemsSource `ClearObservableVector` + `Append` 非事务**：写入中途异常会留下空/部分 ItemsSource；且会瞬时清空集合 | `ui/category_card_sync.cpp` | 高（稳定性/功能） | 代码审查确认；计划在 5.2 改为增量 diff 写入（不整体清空），异常时保留尽可能多的旧项 |
| R3 | **堆叠对象 `try_as<IVector>` 失败被当作“无可用堆叠”**：可能把 >4 项卡片降级为前 4 项并丢弃隐藏项 | `ui/category_card_sync.cpp` | 高（功能/异常恢复） | 代码审查确认；计划在 5.2 视为读取失败并保留原状态 |
| R4 | **`g_stackCache` 生命周期**：按卡片 key 持有强引用；缓存于 `ResetRuntimeStateForInit` 清空；删除自定义分类/宿主重建后旧 key 的堆叠对象保留到下次同 key 覆盖或重置；N≤4 时缓存旧堆叠对象以便再次增长复用，宿主重建后存在复用旧对象的可能 | `ui/category_card_sync.cpp` | 中 | 代码审查；5.3 通过宿主重启/分类删除压力验证是否出现旧对象或增长；必要时在 5.2 增加按删除分类清理与重建校验 |
| R5 | **重复初始化可能重复注册窗口事件**：`InstallWindowEventsOnce` 未保存 event_token/revoker，`ResetRuntimeStateForInit` 仅把 `g_windowEventsInstalled=false`；同一进程内 uninstall→initialize 时旧 Window/CoreWindow 处理器仍挂在原对象上 | `w11cat.cpp` | 中 | 代码审查确认（生命周期测试走独立进程，不覆盖同进程重注册）；5.2 评估改为保存 token 并在停止/重置时 revoke |
| R6 | **Reset 在 worker 线程清空 XAML/WinRT 对象**：`ResetRuntimeStateForInit` 在 worker 持有 `g_cfgMu` 时释放 `g_customGroups`、对话框、菜单、timer 等 UI 对象；同一宿主内重初始化时可能与 UI 线程亲和性冲突 | `w11cat.cpp` | 中 | 代码审查；正常宿主重启为进程级，5.3 宿主重启验证；若同进程重初始化场景需要保证 UI 线程清理 |
| R7 | **锁顺序**：已核对 `g_uiSeq → g_taskMu`（不持有等待 UI）；`g_cfgMu → g_stackMu`（仅 ResetCardSyncState）；`g_lifeMu` 包裹 `StopUiResources`（15s 等 worker）但不与 UI 侧反向获取；`g_stackMu` 内不取 `g_cfgMu`；未发现反转环。`Log` 的 SRWLOCK 在 `g_cfgMu` 内可能产生文件 I/O 阻塞但无跨锁环 | 多文件 | 低 | 保持现状；优化不扩大持锁范围，不把未完成快照暴露到锁外 |
| R8 | **`g_menuVisible`/UI 状态非原子跨线程读写**：大部分 UI 线程访问，但 `StopUiResourcesOnThread` 等经 `RunOnUiThread` 执行；`g_menuVisible` 由窗口事件和 Tick（UI 线程）访问，Worker 不直接写；`g_activeMenu` 等仅 UI 线程+Reset（见 R6） | `w11cat.cpp` | 低 | 记录；不引入新的跨线程 UI 访问 |
| R9 | **`g_imgCache` 无 LRU**：达到上限整体清空（有界上限，当前无自定义图标 `cache.image=0`） | `ui/image_loader.cpp` | 低 | 有界，暂不修改 |
| R10 | **O(n²) 查找**：`FindAppIdByVmAbiLocked`、`PreserveNativeCatLocked` 在全应用表线性扫描；50 应用规模下 `ApplyPass` 总耗时 0.35ms/次 | `w11cat.cpp` | 低 | 未进入优化优先级；仅在后续规模增长时评估 |
| R11 | **后台 GDI/USER/内存未回落**：一次右键菜单后 GDI 1→44，Private +~7MB，关闭菜单 15s 后仍为 44/95MB | 宿主资源 | 待验证 | 不能仅凭 15s 判定泄漏；5.3 30 分钟浸泡记录趋势并判断有界缓存/系统行为/真泄漏 |
| R12 | **`DllMain` 创建/启动 worker**：既有设计（loader lock 下创建事件/线程） | `w11cat.cpp` | 低（既有） | 本阶段不改 DLL 加载/注入体系 |

### 1.7 优化优先级与 5.1 选择

1. **5.1 首选：P1 `UpdateCard` 视觉树扫描优化**（275.93ms/min，占可视刷新 35%；每卡约 49 节点、无变化仍全量扫描）。目标：在保持“宿主重建后仍能纠正标签/徽标、无变化不写 UI”的前提下减少重复遍历节点/时间，优化前后用同一场景对比 `updateCard.tree`、`updateCard`、`visual.total` 与节点访问数。
2. 后续候选（按 5.1 后数据决定是否进入）：P3 同轮期望状态快照/查询（消除 1150 次/min 重复 `BuildDesiredState`，47.2ms/min）；P2 VisualPass 遍历缓存需先证明不增加强引用与漏刷新风险。
3. 5.2 优先处理 R1/R2/R3 异常恢复；R4/R5/R6 在 5.2/5.3 按可验证性处理，不把未经证实的问题打包进性能提交。
4. 5.3 完成重复开关 100 次、分类变更压力、宿主/Explorer 重启、30 分钟浸泡与可用 DPI/显示环境验证；当前环境仅 100% DPI 单活动显示，125%/150%、多显示器、其他 Windows build 如无法实测将标记为未验证。

### 1.8 阶段 5.0 改动文件与测试

- 新增：`src/w11cat/core/perf_stats.h`、`src/w11cat/core/perf.h`、`src/w11cat/core/perf.cpp`；
- 修改：`src/w11cat/w11cat.cpp`（仅诊断打点/控制/资源统计，不改变生产调度）、`src/w11cat/ui/category_card_sync.cpp`（诊断打点与计数，不改变同步逻辑）、`src/w11cat/platform/winrt_class.cpp`（计时）、`src/w11cat/ui/image_loader.cpp`（缓存 gauge）、`tools/build_zig.ps1`（加入 perf.cpp）、`tests/unit_tests.cpp`（新增 `TestPerfStats` 13 项）、`src/w11cat/watch/expected_dll_hash.h`（构建自动更新，watcher 重建）；
- 测试：`UNIT_TESTS pass=378 fail=0`（阶段 4 基线 365，+13）、`SECURITY_TESTS 43`、`WATCHER_TESTS 4`、`BOOTSTRAP_TESTS 6`、`INSTALL_TESTS 407`、`LIFECYCLE_TEST PASS`、`ALL_TESTS_PASSED`；
- 构建（诊断基线）：DLL 955392 字节，SHA-256 `26fe1a56d0dc0595d5bcf67deb3537a279760f559ad6e643af5e557c4f31bf24`；watcher 439808 字节（随内嵌哈希重建）；
- `verify_release.ps1` 仍按阶段边界不更新 `dist/`，保留 1 项预期失败（不伪造）。
- 本子阶段提交：`（阶段 5 最终提交清单统一填写实际 SHA）`。

## 二、阶段 5.1：首项性能优化（卡片标签/徽标视觉树缓存）

### 2.1 选择依据与优化设计

依据 5.0 实测，P1 `updateCard.tree` 为最大可安全优化的热点：可见稳态 60s 中 275.93ms/min，占 `updateCard` 的 70.7%、`visual.total` 的 35.1%，每张卡片每次刷新扫描约 49.1 个视觉树节点，即使标签/徽标未变化也重复全量扫描。

优化实现（`src/w11cat/w11cat.cpp`，不改变布局、同步逻辑、Hook/ABI 与调度）：

- 新增 `WeakUiRef`：使用 `IWeakReferenceSource`/`IWeakReference` 的弱引用（先 `QueryInterface` 判空，不支持时自动退化为原扫描路径），**不持有任何 XAML 元素强引用**。
- 新增 `CardTreeCacheEntry`（`card`/`label`/`badge`/`rootGrid` 弱引用），按分类 key 缓存；`ResetRuntimeStateForInit` 清空；`ApplyTpl_Hook` 在模板重新应用时按 key 失效；宿主重建/卡片实例变化时由身份检查自动失效。
- 每次 `UpdateCard` 命中缓存前验证：
  1. 弱引用解析出的 card 与当前 `CategoryControl` 对象 ABI 相同；
  2. label/rootGrid/badge 仍通过 `VisualTreeHelper::GetParent` 挂在当前 card 下（防止元素被模板替换/脱挂后更新到旧对象）。
- 缓存命中后跳过 RootGrid 查找 + 49 节点 DFS；仍每 tick 读取 `label.Text()` 与 `badge.Visibility()`，仅在值不同时写 UI（顺便消除图标移除后反复写 Collapsed 的无意义写操作）。
- 缓存未命中时走原查找路径，并只在找到 label 时写入缓存；弱引用不可用时记录 `updateCard.treeCacheUnsupported` 并保持原逻辑。

### 2.2 优化前后对比（同一配置、同一诊断方法、可见稳态 60s）

| 指标 | 优化前（基线） | 优化后 | 变化 |
|---|---:|---:|---:|
| `tick.total` 总耗时 / avg / P95 / P99 / max | 850.58ms / 3698.17µs / 4326µs / 4519µs / 4950µs | 560.91ms / 2428.19µs / 2853µs / 3046µs / 4398µs | 总耗时 **-34.0%**；avg **-34.3%**；P95 **-34.0%**；P99 **-32.6%** |
| `visual.total` 总耗时 / avg / P95 / P99 / max | 786.28ms / 3418.59µs / 4033µs / 4244µs / 4336µs | 499.32ms / 2161.56µs / 2433µs / 2780µs / 4120µs | 总耗时 **-36.5%**；avg **-36.8%** |
| `updateCard` 次数 / 总耗时 / avg / P95 / P99 / max | 1610 / 390.36ms / 242.46µs / 336µs / 428µs / 567µs | 1617 / 114.17ms / 70.60µs / 120µs / 146µs / 277µs | 单次 avg **-70.9%**；总耗时 **-70.8%** |
| `updateCard.tree` 次数 / 总耗时 | 1610 / 275.93ms | 0 / 0ms | **消除（-100%）** |
| `updateCard.treeVisited` 节点数 | 79,120 | 0 | **-100%** |
| 缓存命中 / 未命中 / 失效 | - | 1617 / 0 / 0（稳态窗口） | 100% 命中；宿主重建窗口实测出现 6 次 miss/invalid 后自动重建缓存且卡片正确 |
| `ui.send` 总耗时 / P95 / P99 / max | 903.60ms / 4587µs / 4796µs / 5115µs | 612.78ms / 3125µs / 3300µs / 4614µs | 总耗时 **-32.2%**；P99 **-31.2%** |
| `card.snapshot` / `card.sync` / `desired.card` | 59.92 / 25.36 / 47.20ms | 60.24 / 24.66 / 46.86ms | 基本不变（后续 P3 候选） |
| `apply.total`（57→58 次） | 19.85ms | 21.43ms | 噪声范围（avg 348→369µs） |
| `winrt.class_obj` 次数 | 97,716（55.87ms） | 98,192（56.65ms） | 未变化（主要来自 VisualPass 全树遍历，属 P2 候选） |
| 稳态 UI 无意义写入 | `card.changed=0`、`topChanged=0`、`stackChanged=0`、`itemsWrite=0`、`group.set=0` | 同样全为 0 | 保持 |

稳态调用分布（优化后 60s）：`updateCard` 1617 次、`card.snapshot` 1617 次、`desired.card` 1155 次、`card.sync` 1155 次（全部 `card.unchanged=1155`）、`visual.visited` 82,929、`apply.total` 58 次、`apply.enum` 58 次、`card.changed` 0、`exceptions.unknown` 0、所有 fail 0。

资源（同一优化后宿主可见稳态）：Private 90.2MB / WS 123.6MB / Handles 1034 / Threads 32 / GDI 12 / USER 38（此前经历一次菜单关闭重开，宿主资源在 86~95MB 间波动；弱引用缓存不保留 UI 强引用，未见可归因于缓存的资源增长）。

### 2.3 实机冒烟与功能回归

- Windows 11 26300 / StartMenu.dll 2610.22004.400.0：打开类别视图，`开发人员工具`/`其他`/`娱乐`/`ai` 卡片 4 槽紧凑、嵌套 Suite/文件夹与 overflow stack 显示与阶段 4 一致（`build/s5-opt-visible.png`，未提交）。
- **重命名路径验证缓存正确性**：点击 `ai` 标签打开重命名对话框（`[label] tap ...`），输入 `2` 后保存为 `2ai`；`[cfg] Rename ... -> '2ai'`，卡片标签实时更新为 `2ai`，布局与堆叠不变；该 6.9s 窗口 `updateCard` 189 次全部 `treeCacheHit=189`、`treeCacheMiss=0`、`treeCacheInvalid=0`，证明缓存命中时仍逐 tick 更新变化的标签文本。
- 菜单关闭后宿主重建/卡片重算路径：此前同一构建的 60s 观察窗口内出现 `treeCacheInvalid=6`、`treeCacheMiss=6`、`treeCacheHit=1247`，缓存自动失效/重建，`[card] sync` 日志与最终画面卡片正常（未出现旧元素更新到已脱离节点的问题）。
- 本阶段未改 Hook/RVA/ABI/MinHook、watcher、安装事务、配置 schema；未更新 `dist/` / `release/`。

### 2.4 改动文件、构建与测试

- 修改：`src/w11cat/w11cat.cpp`（`WeakUiRef`/`CardTreeCacheEntry`/`g_cardTreeCache`、`UpdateCard` 缓存路径与可见性去重写入、`ApplyTpl_Hook` 失效、`ResetRuntimeStateForInit` 清理）、`src/w11cat/watch/expected_dll_hash.h`（构建自动更新）、文档；
- 构建：DLL 962560 字节，SHA-256 `4ba1b2e88e980dfbfc9067afa734260d0a7697422ad16fd8e22460bbfd2110c1`；watcher 439808 字节，SHA-256 `b88e0482c465a22ba35619ee425d2ea5401e168cb9defb590d262625670b4b7e`（内嵌哈希一致）；
- 完整测试：`UNIT_TESTS pass=378 fail=0`、`SECURITY_TESTS pass=43 fail=0`、`WATCHER_TESTS pass=4 fail=0`、`BOOTSTRAP_TESTS pass=6 fail=0`、`INSTALL_TESTS pass=407 fail=0`、`LIFECYCLE_TEST PASS cycles=3 immediate=1`、`ALL_TESTS_PASSED`；本优化为 UI/WinRT 缓存路径，无离线纯逻辑新增，故未新增单测（沿用阶段 5.0 的 378 项回归基线）；
- 本子阶段提交：`（阶段 5 最终提交清单统一填写实际 SHA）`。

### 2.5 未覆盖 / 已知限制（5.1）

- 本次优化不处理 P2 VisualPass 全树遍历与 P3 重复 `BuildDesiredState`/卡片同步，后者保留为后续候选。
- 图标路径（自定义图片/符号徽标）未在本轮实机配置中回归；缓存对 badge 采用同一弱引用+挂载校验与 `ApplyTpl` 失效逻辑，但移除/更换图标后的显示仍由阶段 5.3 功能回归覆盖。
- `updateCard.tree` 在稳态为 0 是指缓存未失效；宿主重建瞬间仍会 miss 并执行原扫描路径（实测约 227µs/次，最多 6 次）。

## 三、阶段 5.2：生命周期与稳定性修复

### 3.1 卡片同步异常恢复与增量向量写入（R1/R2/R3/R4）

修改 `src/w11cat/ui/category_card_sync.{h,cpp}` 与 `w11cat.cpp`：

- **R1 堆叠读取失败不再使用部分序列**：`stackRead` 抛出异常 **或** `try_as<IVector<IInspectable>>()` 返回空时，标记失败、记录 `card.fail.stackRead` 并立即返回，不写缓存/不重写堆叠/不改顶层 ItemsSource，保留原有效卡片状态。
- **R3 堆叠对象无法作为向量访问时不再降级**：`stackObj` 存在但 `try_as` 失败（含缓存堆叠）记录 `card.fail.stackLookup` 并返回，不再把 >4 项卡片退化为前 4 项或丢隐藏项。
- **R2 顶层 ItemsSource 与堆叠内部项改为增量同步**：移除 `ClearObservableVector` 整体清空，新增 `SyncVectorItems`（先做 ABI 相等快速检查；不同则按 ABI 删除多余项、移动/插入缺失项、裁剪尾部；任何 WinRT 异常先尝试增量恢复旧内容，再返回失败并记录日志）。正常无变化时仍只做一次 ABI 比较，不产生写入。
- **多集合一致性**：堆叠写入成功而顶层写入失败时，尝试把堆叠内容回滚到旧值（`card.stackChanged` 记录），避免“堆叠新内容 + 顶层旧槽位”的混合状态。
- **R4 删除自定义分类清理缓存**：新增 `ForgetCardSyncKey(key)`，`ApplyPass` 删除自定义分组时移除对应堆叠缓存项并更新 `cache.stack` gauge（未改动重建复用语义，避免破坏 overflow 复用原生对象的要求）。

验证：

- 构建：DLL 966656 字节，SHA-256 `0d0a18f3bffdeeeca02d57938df023c6b8a101974b1763ad9a6835afc8cfed1c`；watcher 439808 字节，SHA-256 `ee67e8d3bb6ac88c524f5ad366df21e4815e49cbc4f4293df5c5928dd43f43b0`（内嵌哈希一致）。
- 自动化：`UNIT_TESTS pass=378`、`SECURITY 43`、`WATCHER 4`、`BOOTSTRAP 6`、`INSTALL 407`、`LIFECYCLE PASS`、`ALL_TESTS_PASSED`（本修复为 WinRT 运行时路径，无离线纯逻辑新增，未新增单测）。
- 实机（Win11 26300，临时包）：打开类别视图卡片 4 槽/嵌套/overflow 正常；右键将 `DeepSeek Harness` 从 `ai` 移到 `其他` 成功（`[cfg] AddApp`、`refresh custom group 'ai' -> 5 apps`、`card sync cat:0 desired=19`、`card sync custom:ai desired=5`）；期间并发/重建窗口 `card.sync` 1430 次仅 2 次实际变更（`card.changed=2`、`card.topChanged=2`、`card.stackChanged=2`、`card.unchanged=1428`），无 `card.fail.*` / 异常日志，画面紧凑无空白（`build/s5-52-after-move.png`，未提交）。
- 附带实测：顶层 `card.itemsWrite` 由 5.0 移动场景的 1953µs/次 降至本次 2 次合计 1.24ms（avg 619µs、max 758µs），不再出现整表清空窗口。
- 提交：`（阶段 5 最终提交清单统一填写实际 SHA）`。

### 3.2 窗口事件重复注册与生命周期清理（R5）

- `src/w11cat/w11cat.cpp`：`InstallWindowEventsOnce` 保存 `XamlWindow.Activated`、`CoreWindow.VisibilityChanged`、`CoreWindow.Activated` 的 `event_token` 以及窗口/CoreWindow 对象；新增 `RevokeWindowEventsOnThread()`，在 `StopUiResourcesOnThread()`（卸载的 UI 线程清理步骤）撤销全部已注册事件并释放窗口引用、清零 token/标志、记录 `[win] window events revoked`；`ResetRuntimeStateForInit` 不再无条件把 `g_windowEventsInstalled` 置 false，避免同进程 uninstall→initialize 时旧 handler 未撤销又重复注册。
- 行为保持：正常首次初始化仍注册一次（日志 `[win] window events installed`），CoreWindow 可见性事件继续更新 `g_menuVisible` 并驱动菜单隐藏时对话框处理；事件回调内容未改。
- 边界：若卸载时 UI 线程在 1.5s 内完全不可达，`StopUiResources` 保留既有降级日志，撤销会留到宿主进程退出；该路径下标志不被错误清零，不会因重复初始化产生第二次注册。
- 构建：DLL 967680 字节，SHA-256 `e1fc32d35910de90ae601c0503cb01681a8b51f8c48c099e6209eee677e23f7b`；watcher 439808 字节，SHA-256 `80beae631b3fc2a1ba493e6bf4ed01f78207e31290590e10f4ba0ca1a557c2c5`（内嵌哈希一致）。
- 自动化：`UNIT_TESTS pass=378`、`SECURITY 43`、`WATCHER 4`、`BOOTSTRAP 6`、`INSTALL 407`、`LIFECYCLE PASS`、`ALL_TESTS_PASSED`。
- 实机（Win11 26300，临时包）：重新安装并打开开始菜单，日志出现 `[life] running`、`[win] window events installed`，菜单打开/关闭与类别卡片布局正常（`build/s5-52-windowevents.png`，未提交）。

### 3.3 5.2 剩余风险处置说明

- R6（Reset 跨线程清空 XAML 对象）：仅在同一宿主进程内强制重初始化时出现；正常启动/宿主重启为进程级重建，5.3 通过 StartMenuExperienceHost/Explorer 重启覆盖；本阶段不做大范围 UI 线程所有权重构，保留为已知边界。
- R7 锁顺序复审：`SyncVectorItems` 只操作 WinRT 集合，不取任何新锁；`g_stackMu` 仍在 snapshot 采集锁释放后获取，未扩大临界区；未出现锁顺序反转。
- R11（GDI/内存是否回落）：留待 5.3 长时间浸泡与重复开关数据判定。
- 阶段 5.2 两个独立提交：卡片异常恢复 `ade25e7`（5.2-A）与窗口事件撤销（5.2-B，见最终提交清单）。

## 四、阶段 5.3：压力与兼容性验证

### 4.1 重复打开/关闭 100 次

脚本：`build/s5/stress_openclose.ps1`（本地测试脚本，未提交；通过真实任务栏开始按钮切换，检测前景窗口状态，循环 100 次开+关）。

| 指标 | 结果 |
|---|---:|
| 完整开/关循环 | 100 |
| 总耗时 | 41.85s |
| 打开失败 / 关闭失败 | 0 / 0 |
| 打开平均 / 最大 | 174ms / 275ms |
| 关闭平均 / 最大 | 159ms / 633ms |
| 宿主存活 + 模块加载（每 10 轮检查） | True |
| 日志坏行（incomplete/ERROR/sync failed/exception/card fail） | 0 |
| 宿主重建导致的卡片修正日志 / 自定义分组重建日志 | 241 / 160 |
| 卡片 `card.fail.*` / `exceptions.unknown` | 0 / 0 |
| 结束后截图 | 类别卡片 4 槽紧凑、无空白/重复（`build/s5-after-100openclose.png`，未提交） |

**资源增长归因实验（重要）**：100 次开关后 StartMenuExperienceHost Private Bytes 由约 87~90MB 升至约 132~141MB。为判断是否为插件泄漏，做了对照：

| 场景 | 开关前 Private / WS | 100 次开关后 Private / WS | 说明 |
|---|---:|---:|---|
| 含原始自定义配置（插件） | 约 88~95MB（同宿主前序基线） | 141.0MB / 164.2MB | 期间自定义分组重建 160 次、卡片修正 241 次 |
| 空自定义配置（插件，dirty=0） | 87.2MB / 117.8MB | 132.1MB / 162.5MB | 无自定义分组、无卡片修正（`card.changedLogs=0`、`groupRebuildLogs=0`），仍增长约 45MB |
| **纯原生宿主（停止 watcher，宿主不加载 w11cat.dll）** | 88.9MB / 118.7MB | 131.8MB / 161.7MB | `hasDll=False`，同样增长约 43MB |
| 关闭菜单后空闲 20s（插件） | 140.9MB / 164.2MB | 142.1MB / 165.8MB | 不回落 |

结论：该增长在**不加载 w11cat.dll 的原生 StartMenuExperienceHost** 上同样出现（约 0.43MB/次开关），插件与空配置对照数值几乎一致，**不是本插件引入的泄漏**；判定为 Windows 11 Build 26300 原生开始菜单宿主在频繁开关下的行为（XAML/宿主缓存或原生泄漏）。阶段 5.3 长时浸泡继续观察增长是否与开关次数相关，并记录未解释边界。

### 4.2 分类变更与配置压力（11 轮）

脚本 `build/s5/stress_config.ps1`（备份配置派生 11 组配置，每轮 写配置 → 重启宿主 → 等注入/运行 → 检查新日志/扫描/计划/卡片同步 → 记录）：

| 轮次 | 场景 | 新宿主注入/运行 | bad 行 | 启动前瞬态 incomplete | 分组操作日志 | 卡片同步日志 |
|---|---|---|---:|---:|---:|---:|
| 1 | 移动 DeepSeek 到 其他 | True/True | 0 | 1 | 2 | 2 |
| 2 | 移动多个 ai 应用到原生分类 | True/True | 0 | 1 | 2 | 3 |
| 3 | ai 增至 8 应用（overflow） | True/True | 0 | 0 | 2 | 4 |
| 4 | 从 ai 移除 ChatGPT | True/True | 0 | 0 | 2 | 2 |
| 5 | 新建 big 自定义分类（8 应用） | True/True | 0 | 0 | 3 | 4 |
| 6 | 两个自定义分类之间移动应用 | True/True | 0 | 0 | 4 | 0（后续日志窗口外） |
| 7 | 重命名自定义分类 + 新建 | True/True | 0 | 0 | 3 | 4 |
| 8 | 删除自定义分类但 appDest 仍残留引用 | True/True | 0 | 0 | 2 | 3 |
| 9 | 原生/自定义混合增减 | True/True | 0 | 0 | 3 | 4 |
| 10 | 两个大自定义分组 + 空 ai | True/True | 0 | 0 | 4 | 5 |
| 11 | 恢复原始配置 | True/True | 0 | 0 | 2 | 3 |

- **发现并修复的真实缺陷（启动竞态）**：在 5.3 压力测试中，部分新宿主启动时 `ProbeStartMenuModuleInfo` 通过 Toolhelp 快照读到 `StartMenu.dll modBaseSize = 0`，导致 `supported=0` → **跳过全部 Hook，UI 停留在原生状态**（日志 `[init] StartMenu.dll ... size=0x0 supported=0` / `[hook] ... all hooks skipped`），直到再次重启宿主才恢复；在 22+ 次新宿主启动中复现至少 2 次。
  - 修复：`w11cat.cpp` 新增 `QueryStartMenuModuleSizeOnce()`（Toolhelp 读取 0 时用 `K32GetModuleInformation` 兜底）与 `ProbeStartMenuModuleInfo` 最多 20×25ms 的重试；版本/哈希检查逻辑不变，正常启动仍首次成功，不改变 Hook/RVA/ABI。
  - 回归：修复后 11 轮分类压力全通过（`CONFIG_STRESS rounds=11 started=11 failed=0 badLines=0`）；随后追加启动探测复测。
- **启动前瞬态 incomplete 说明**：新宿主刚 attach 时偶发 `[apply] incomplete snapshot: AllApps global pointer unavailable` 或 `no confirmable native categories`，发生在首个完整 `[scan]/[plan]` 之前；按阶段 2 保护逻辑，此时不更新注册表/VM、不同步卡片，下一次重试（Tick/CatGroups）在约 0.9~1s 内成功完成并生成正常计划/卡片同步。不属于运行期快照损坏，也不导致应用消失或配置变化。

### 4.3 启动竞态修复（阶段 5.3 独立提交）

- 修改：`src/w11cat/w11cat.cpp`（`QueryStartMenuModuleSizeOnce`、`ProbeStartMenuModuleInfo` 重试/兜底）、`src/w11cat/watch/expected_dll_hash.h`（构建自动更新）、文档；
- 构建：DLL 967680 字节，SHA-256 `c4a8caf0300af44a3b0edda5db81c8a0969e0f3d9e37f49ed77c9ab83a7e46d9`；watcher 439808 字节，SHA-256 `490243efd85a6ae4f1e072a52df971cbe30c0921324ef4d507cd42480d3622ca`（内嵌哈希一致）；
- 自动化：`UNIT_TESTS pass=378`、`SECURITY 43`、`WATCHER 4`、`BOOTSTRAP 6`、`INSTALL 407`、`LIFECYCLE PASS`、`ALL_TESTS_PASSED`。
- 提交：`（阶段 5 最终提交清单统一填写实际 SHA）`。

### 4.4 宿主与 Explorer 重启验证

| 场景 | 操作 | 结果 |
|---|---|---|
| 开始菜单/宿主进程重启（30+ 次） | 结束 StartMenuExperienceHost，通过任务栏开始按钮启动新宿主，watcher 自动注入 | 全部新宿主 `w11cat.dll` 加载成功、`[life] running`、`[win] window events installed`；新宿主读取配置并执行完整 ApplyPass/卡片同步（见 4.2 的 33 次新宿主启动，修复后 `supported=0` 出现 0 次）；卡片显示与配置一致 |
| 恢复原始配置后重启宿主 | 关闭菜单 → 结束宿主 → 任务栏打开 | 日志显示 `[scan]` 50 应用/5 原生分类、2 自定义分类重建、卡片同步日志正常；`config.json`/`settings.json` 未变（`build/s5-config-backup.json` 为原始备份） |
| Explorer 重启 | 结束 explorer.exe（系统自动重启）→ 打开开始菜单 | StartMenuExperienceHost 重启为新 pid 18308（原 6416 已退出），watcher 在 13:37:34 注入、13:37:35 `[life] running` + 窗口事件安装；开始菜单可打开，50 应用/5 原生分类/2 自定义分类卡片布局正常（`build/s5-after-explorer-restart.png`，未提交） |
| DLL 重初始化 / 同进程卸载再初始化 | `tests/lifecycle_test.ps1`（独立进程注入 → unload → re-init，3 轮） | `LIFECYCLE_TEST PASS cycles=3 immediate=1`；真实 XAML 窗口的 `RevokeWindowEventsOnThread` 路径因无“同进程卸载并保留宿主”的常规入口，仅通过编译/生命周期进程测试，未在真实 XAML 窗口上重复卸载验证（列为未覆盖边界） |
| 配置/图标保持 | 重启前原始配置/无自定义图标，重启后核对 | 配置内容一致；`cache.image=0`；无配置被意外改写 |

### 4.5 30 分钟长时间运行浸泡

脚本 `build/s5/soak.ps1`（本地，未提交）：每轮约 60s，交替执行「打开菜单（任务栏开始按钮）→ 停留 6s → 点击「其他」卡片展开原生分类（切换/展开分类）5s → Esc 收起 3s → 关闭菜单 → 隐藏等待至 60s」；共 30 轮、30.03 分钟。期间无其他 UI 操作。

结果：

- 轮次 30/30；打开失败 0、关闭失败 0、分类切换失败 0、宿主丢失 0；`badLog=0`（无 incomplete / ERROR / failed / unknown exception / card fail / stack rewrite failed / unhandled）。
- 期间 `cardSyncLogs=93`（真实卡片内容变化/自愈），`groupOps=62`（原生宿主重建后自定义分组重建/刷新）；`card.changed=93`、`card.unchanged=11392`、`card.fail.*` 全部为 0、`exceptions.unknown=0`。
- 卡片标签缓存：`treeCacheHit=15,834`、`treeCacheMiss=210`、`treeCacheInvalid=210`（均发生在宿主重建/卡片实例变化后，随后重新命中；无旧对象异常）；`cache.stack=4`、`dirty.keys=5`、`registry.present=50` 全程恒定；`cache.image` 无自定义图标保持 0。
- 诊断样本总数 385,586 条（约 1.47MB 原始样本，仅诊断开启时存在）。

资源采样（同一宿主进程 pid 18308，性能诊断开启）：

| 时点 | Private Bytes | Working Set | Handles | Threads | GDI | USER |
|---|---:|---:|---:|---:|---:|---:|
| 预热（开始后约 6s，菜单关闭） | 89.3 MB | 120.0 MB | 957 | 20 | 15 | 33 |
| 5 分钟（5 轮） | 95.3 MB | 121.9 MB | 983 | 24 | 15 | 37 |
| 15 分钟（15 轮） | 104.6 MB | 132.3 MB | 1005 | 28 | 15 | 39 |
| 25 分钟（25 轮） | 111.4 MB | 135.0 MB | 1020 | 32 | 15 | 45 |
| 30 分钟结束 | 114.1 MB | 135.9 MB | 1004 | 31 | 15 | 44 |

分析：

- 30 分钟内 Private Bytes +24.8MB、Working Set +15.9MB，但增量明显放缓：0→5min +6.0MB、5→15min +9.3MB、15→25min +6.8MB、25→30min +2.7MB；Handles 957→1004 小幅波动、GDI 恒为 15、线程数在宿主线程池范围 20~32 波动；未出现句柄/GDI 持续线性泄漏。
- 打开分类覆盖层与 30 次宿主重建会创建宿主 XAML 弹层/卡片控件；4.1 的原生对照（不加载 w11cat.dll 时同样 +43MB/100 次开关）证明宿主自身在频繁开合/切换时存在类似的 XAML/原生内存增长；插件自有状态（注册表 50、VM 50、dirty=5、stack 缓存 4、tree 缓存 7 key、诊断样本约 1.5MB）均有界且无增长。
- 结论：未发现插件自有容器/缓存或句柄的无界泄漏；宿主进程随打开/展开次数上升的内存未完全回落，不能排除 Windows 11 26300 原生宿主缓存/泄漏，列为已知限制；宿主重启后进程资源回到 ~89MB 基线。

结束状态：浸泡后重新打开开始菜单，卡片 4 槽紧凑、嵌套/overflow 正常（`build/s5-after-soak.png`，未提交）。

### 4.6 Windows 11 兼容性覆盖矩阵

| 维度 | 实际环境 / 覆盖 | 结论 |
|---|---|---|
| Windows build | Windows 11 专业版 26H2，Build 26300 | 已实测（唯一可用环境） |
| StartMenu.dll | 2610.22004.400.0 | 已实测；其他版本未验证（按设计安全跳过 Hook，未泛化兼容） |
| DPI | 系统 `AppliedDPI=96`（100%） | 100% 已实测；125% / 150% **未验证**（未修改系统缩放以避免破坏当前交互会话） |
| 多显示器 | `Screen.AllScreens` 仅 1 个活动屏幕 `\\.\DISPLAY1` 1680×1050（另有 GameViewer Virtual Display Adapter 驱动，未形成活动屏幕） | 单屏已实测；双屏/不同 DPI/热插拔 **未验证** |
| 会话权限 | 非管理员交互会话 | 已实测；管理员会话下安装/卸载与提权启动**未实际执行** |
| 右键菜单 | 原生应用菜单 + w11cat 子菜单（移动目标分类平铺）显示与移动操作 | 已实测；管理员运行/固定/卸载等原生项显示见阶段 3/4，阶段 5 未重新逐项点击；未执行实际提权启动 |
| 宿主/Explorer 重启 | StartMenuExperienceHost 多次重启、Explorer 重启 | 已实测通过 |

### 4.7 阶段 5.3 结论

- 重复开关 100 次、分类变更压力 33 次新宿主启动（含 11 组配置场景 × 3）、宿主/Explorer 重启、30 分钟浸泡全部完成且插件侧无失败/异常/写坏卡片。
- 发现并修复 1 个真实启动竞态（`modBaseSize=0` 导致跳过全部 Hook），独立提交 `2eb0187d20ae6e49c5150290d3c8d44bddd93b2b`；修复后 `supported=0` 未再出现。
- 原生宿主在频繁开关/展开分类时的内存增长已用无插件对照确认属宿主行为，插件缓存/句柄/GDI 有界；未回落部分列为已知系统限制。
- 未实测项：125%/150% DPI、多显示器、其他 Windows build、管理员会话、真实 XAML 同进程卸载事件撤销；均未写成已兼容。

## 五、阶段 5.4：最终验收

### 5.1 最终自动化测试结果

| 测试套件 | 结果 |
|---|---|
| Unit tests | `UNIT_TESTS pass=378 fail=0`（阶段 4 基线 365，新增 `TestPerfStats` 13 项） |
| Security tests | `SECURITY_TESTS pass=43 fail=0` |
| Watcher tests | `WATCHER_TESTS pass=4 fail=0` |
| Bootstrap tests | `BOOTSTRAP_TESTS pass=6 fail=0` |
| Install tests | `INSTALL_TESTS pass=407 fail=0` |
| Lifecycle tests | `LIFECYCLE_TEST PASS cycles=3 immediate=1` |
| 汇总 | `ALL_TESTS_PASSED`（退出码 0） |

- 未删除旧测试、未降低断言、未跳过套件。
- 阶段 4 测试基线全部保持（unit 365→378，security 43，watcher 4，bootstrap 6，install 407，lifecycle PASS）。

### 5.2 最终构建与哈希

| 产物 | 大小 | SHA-256 |
|---|---:|---|
| `build/w11cat.dll`（阶段 5 正式构建） | 967680 字节 | `c4a8caf0300af44a3b0edda5db81c8a0969e0f3d9e37f49ed77c9ab83a7e46d9` |
| `build/w11cat-watch.exe` | 439808 字节 | `490243efd85a6ae4f1e072a52df971cbe30c0921324ef4d507cd42480d3622ca` |

- `src/w11cat/watch/expected_dll_hash.h` 与 DLL SHA-256 一致（构建脚本自动生成，watcher 两阶段重建）。
- `tools/verify_release.ps1`：`VERIFY_FAIL count=1`，唯一失败为 `watcher embedded expected DLL hash matches dist artifact`——原因是遵循发布边界未更新 `dist/`/`release/`（旧发布仍为 v1.0.1 旧二进制），未伪造哈希、未改发布策略；其余发布校验项通过。

### 5.3 改动文件与提交清单

| 提交 | 内容 |
|---|---|
| `d5dfe07c275afd97948e4cf8db73c823b540bd29` | 5.0 可选性能诊断模块、诊断打点、`TestPerfStats` 13 项、基线报告 |
| `0affbd61ec4ea3e4cea24c82403891433ebb68f0` | 5.1 卡片标签/徽标弱引用缓存（`updateCard.tree` 275.93→0ms/min） |
| `ade25e7840992041da497f5e3db388bc2d947346` | 5.2-A 卡片/堆叠增量向量同步与异常恢复（R1/R2/R3/R4） |
| `f09faf969998695c95c75bd1d239b0626ac1aca2` | 5.2-B 窗口/CoreWindow 事件 token 保存与卸载撤销（R5） |
| `2eb0187d20ae6e49c5150290d3c8d44bddd93b2b` | 5.3 启动模块大小探测竞态修复（Toolhelp 0 值兜底 + 重试） |
| `HEAD`（本 5.4 文档提交） | 追加 5.3/5.4 报告、代码治理报告最终更新与发布边界说明 |

改动文件（相对阶段 4 `bdb2d0c`）：

- 新增：`src/w11cat/core/perf.h`、`src/w11cat/core/perf.cpp`、`src/w11cat/core/perf_stats.h`、`docs/audit-stage5.md`；
- 修改：`src/w11cat/w11cat.cpp`、`src/w11cat/ui/category_card_sync.h`、`src/w11cat/ui/category_card_sync.cpp`、`src/w11cat/platform/winrt_class.cpp`、`src/w11cat/ui/image_loader.cpp`、`src/w11cat/watch/expected_dll_hash.h`、`tests/unit_tests.cpp`、`tools/build_zig.ps1`、`docs/code-quality-report.md`；
- 未修改：配置 schema、`storage/config_store.*`、Hook/RVA/ABI/MinHook 调用约定、`watch/w11cat_watch.cpp`、安装/卸载/事务脚本、`dist/`、`release/`、README。

### 5.4 实机验收与 GitHub 状态

- 实机环境：Windows 11 26300 / StartMenu.dll 2610.22004.400.0，100% DPI 单屏，非管理员会话；安装本地临时测试包（v1.0.1 元数据 + 阶段 5 DLL/watcher 哈希匹配）验证；原始用户配置与设置已先备份（`build/s5-config-backup.json`、`build/s5-settings-backup.json`）。
- 已实测：类别卡片 4 槽、原生分类/自定义分类、嵌套 Suite/文件夹、Steam 文件夹展开（阶段 4 已验证，本阶段布局保持）、overflow stack、原生分类展开切换（「其他」）、移动应用（DeepSeek Harness/WorkBuddy AI/WorkBuddy）、重命名（ai→2ai）、宿主重建自愈、100 次开关、30 分钟浸泡、宿主重启、Explorer 重启、锁定 30 分钟资源采样。
- 未完成/已知限制：125%/150% DPI、多显示器、其他 Windows build、管理员会话、真实 XAML 同进程卸载撤销、实时对话框新建/删除分类（本阶段用配置驱动覆盖创建/删除/重命名与卡片重建；阶段 4 已实机验证对话框；5.1 已验证实时重命名）、`dist/`/`release/` 未刷新（保持阶段 4 发布边界）、GitHub Actions 未配置运行。
- GitHub Actions：仓库当前无 `.github/workflows` 运行记录，本阶段未启用/未依赖 Actions，不宣称 Actions 通过。
- GitHub 远端核验：阶段 5 全部提交（含本最终文档提交）推送至 `origin/master`，推送后 `git ls-remote origin refs/heads/master` 与本地 `HEAD` 一致（实际结果见最终交付说明）。
