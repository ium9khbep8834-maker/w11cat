# 阶段 7.0：嵌套分类根因分析与最小改动设计

- 分析基线：`5f32a049846a8fc4c8dcf5de23627c521f0e6d1a`（v1.1.0，阶段 6 稳定基线）
- 只读对照：`822ed4936b21957695b9bdc15a30cdac845aa1fb`（归档分支 `archive/pre-recovery-master-20261231`，v1.1.1 失败尝试）
- 开发分支：`feature/nested-categories-right-click`
- 本阶段不改动任何生产源码，仅产出本分析。

## 1. 基线核验

- `git rev-parse HEAD` = `5f32a049846a8fc4c8dcf5de23627c521f0e6d1a`，工作区干净。
- v1.1.0 测试基线：UNIT 378 / SECURITY 43 / RELEASE_TRUST 37 / WATCHER 4 / BOOTSTRAP 42 / INSTALL 417 / LIFECYCLE PASS（阶段 6 验收报告）。
- `master`、`v1.1.0` 标签、归档分支均不属本阶段改名对象，全部保持原样。

## 2. 现有数据结构与调用链

### 2.1 配置层（`storage/config_store.*`）

```
struct CustomCategory { wstring id; wstring name; vector<wstring> apps; };   // 无 parent，无层级
struct Config {
  vector<CustomCategory> customs;        // 全部是根级自定义分类，顺序即根卡片顺序
  map<wstring,wstring> renames;          // 仅原生 cat:N 改名
  map<wstring, pair<wstring,wstring>> icons;
  map<wstring,wstring> appDest;          // appName -> 单一目标 key 或 "none"
};
kCurrentConfigVersion = 2;
```

- 键空间：`cat:<N>`（原生分类）与 `custom:<id>`（自定义分类）。
- `LoadConfigLocked()`：version > 2 → 只读+默认值；version < 2 → 内存迁移；解析失败 → 备份并恢复默认。
- `SerializeConfigLocked()`：固定写 `version: 2` 的扁平 `customs[]`，无任何树字段。
- 上限：`kMaxCustoms = 64`。

### 2.2 模型层（`model/category_model.*`）

- `EffectiveDestKey`：`appDest` 优先 → 否则第一个包含该应用的 custom → 否则原生分类；只能表达"应用属于某一个扁平键"。
- `BuildDesiredState`：按 `cfg.customs` 顺序为每个 custom 生成一个 `GroupPlan`，全部平级；`dirtyKeys` 覆盖所有 custom。
- `ConfigCreateCustom/ConfigDeleteCustom/ConfigAddAppToCategory/ConfigRemoveAppFromCategory`：全部是单层语义。

### 2.3 运行层（`w11cat.cpp`）

- 原生分类：从开始菜单全局对象的 `CategorizedGroups` 向量读 `AllAppsGroupViewModel`（`CategoryId >= 0`）。
- 自定义分类：`ApplyPass` 用原生工厂 `CreateGroup(name, appIds)` 新建 `AllAppsGroupViewModel`，**全部 `vec.Append` 到根向量**；`g_customGroups`（key→group）与 `g_customPtrToKey`（group ABI→key）是一级映射。
- 应用观测：`ApplyPass` 扫描原生组与 `g_customGroups` 中所有组的 `Apps` 向量里的普通磁贴（`IsTileClass`），喂给 `AppRegistry`。**若某个自定义组不再存在于 `g_customGroups` 或不再被扫描，其应用会被判 absent 并最终 prune**——这是嵌套节点必须保留"隐藏原生组"的根本原因。
- 组内容同步：`SetGroupApps` 用增量 diff 同步向量（不整体清空，避免展开视图收起），并把 `!IsTileClass` 的对象（原生 Suite/文件夹、overflow 堆叠）作为不透明项保留。
- 卡片显示：`VisualPass` → `UpdateCard(key)` → `w11ui::SyncCardItems`（`ui/category_card_sync.cpp`）+ `model/card_layout.cpp` 的 4 槽/overflow 规划；缓存 `g_cardTreeCache[key]`。
- 右键菜单：
  - `CategoryCtx_Hook` / `FrameCtx_Hook` → `ResolveHit` → 磁贴则 `ArmNativeMenuCtx`（原生菜单 + `CreateMenuFlyout_Hook` 追加「移动到」「w11cat 分类管理」）；卡片空白则 `ShowCardMenu`（`AppendCategoryActions`：打开分类/重命名/图标/添加应用/移除应用/删除分类/新建分类）。
  - 「全部」区域空白（`IsInAllAppsArea`）→ `ShowBlankAreaMenu`（只有「新建分类…」）。
  - 展开分类：`ExpandCategoryByKey(key)` → 原生 `OnCategoryOpened(impl)`（`impl` 来自 `OnApplyTemplate`/`SeeAllTapped`/右键时记录的 `CategoryControl` 实现对象）。
- 没有"当前打开的分类"状态；没有进入子分类的路径；`AppendMoveTargetItems` 与 `ListCategories` 都是扁平列表。

## 3. 两个核心问题的根因定位

### 3.1 「分类内部无法创建子分类」

- **数据层**：`CustomCategory` 没有 `parent`；schema v2 没有任何层级字段，解析器会丢弃未知字段。
- **操作层**：`ShowNewCategoryDialog()` / `CreateCustomCategory()` / `ConfigCreateCustom` 都不接受父级参数，创建永远是根级。
- **入口层**：分类内部（展开后的分类页）空白处右键由原生处理，v1.1.0 只在「全部」主页空白处弹「新建分类…」；没有"在当前分类里新建子分类"的入口。
- **显示层**：所有 custom 都被 `ApplyPass` 追加为根卡片，没有任何"在当前分类内部显示子分类卡片"的渲染路径。

### 3.2 「深层分类内部应用无法管理」

- 模型上应用归属只能指向一个扁平键，没有跨层目标概念；菜单 `ListCategories`/`AppendMoveTargetItems` 是扁平列表，多层时会重名歧义。
- 更深层的原因是 3.1：没有子分类，也就不存在"在子分类里管理应用"的路径。
- 一旦子分类存在且其组对象是"隐藏原生组"（不进根向量、但仍在 `g_customGroups` 中参与 `ApplyPass` 观测与 `SetGroupApps` 同步），其应用归属、移动、移除逻辑与根级自定义分类**完全相同**——这部分 v1.1.0 的现有代码可以复用，不需要重写。

### 3.3 归因结论

| 层面 | 缺失/缺陷 | 是否已正常 |
|---|---|---|
| 配置 schema | 无 parent/层级，v2 解析会丢弃未知字段 | 否，需 schema v3 |
| 树模型 | 无父子查询、环/悬空防护、移动/删除策略 | 否，需新增纯模型模块 |
| 根级物化 | 所有 custom 都是根卡片 | 需区分根/嵌套（根可见，嵌套为隐藏组） |
| 隐藏组观测 | 机制本身可行（`g_customGroups` 扫描路径与根无关） | 是，复用 |
| 组内容同步 | `SetGroupApps` 增量同步与不透明项保留已具备 | 是，复用 |
| 卡片同步 | `UpdateCard/SyncCardItems/card_layout` 只处理根卡片预览 | 是，根卡片行为不动；嵌套节点无卡片 |
| 右键菜单骨架 | `AppendCategoryActions` 已集中管理分类操作；`ResolveHit` 能按卡片解析 key | 是，复用并扩展 |
| 展开态上下文 | 无"当前打开的是哪个分类"状态；分类页空白右键无入口 | 需少量新增 |
| 应用移动目标 | 扁平列表，多层重名歧义 | 需改为带路径目标列表 |

## 4. 归档 v1.1.1 失败原因分析（只读对照，未复用其代码）

归档分支的真实改动（`git diff --stat 5f32a049 822ed493`）：新增 `model/category_tree.cpp/h`（709 行）、schema v3、`w11cat.cpp` +693 行、新增 `.github/workflows/ci.yml`、修改 bootstrap/README/测试并重发布 1.1.1。

其实现要点（`docs/audit-nested-categories.md` §5–§7）：

1. 数据层思路本身成立：`CustomCategory::parent`、树模型、根级可见 + 嵌套隐藏组、提升/递归删除策略。
2. **偏离用户产品设计的关键**：它认定"原生展开面板无法承载子分类卡片"，于是新建了 **ContentDialog 分类管理面板**（路径栏、子分类列表、内联输入框、上移/下移、移出按钮、移动应用下拉框、删除确认条），并把它作为进入子分类与管理的**唯一**入口（右键菜单只加了「管理此分类（子分类 / 应用）…」）——这正是用户明确拒绝的"管理器式交互"，取代了右键优先的简洁操作。
3. 除方向性错误外还引入了一次严重实现缺陷（隐藏组迭代器复用导致卡片空白/应用被 prune，`e090a4a` 才修复），说明"隐藏组 + 根向量"这套机制对迭代/重建顺序敏感，实现时必须状态单一化、避免迭代中修改容器。

## 5. 最小改动设计（本阶段遵循的边界）

原则：**只改"树关系 + 入口 + 目标列表"，不改 Hook/MinHook/RVA/ABI/注入/watcher/安装事务/卡片布局算法**；不新增任何独立管理器窗口或面板。

### 5.1 数据模型（阶段 7.1）

- `CustomCategory` 增加 `std::wstring parent`：`""`（根）| `custom:<id>` | `cat:<N>`。
- `kCurrentConfigVersion = 3`；`customs[]` 增加可选 `"parent"` 字段（v2 读入等价于全部 `parent=""`）。
- 新增纯模块 `model/category_tree.h/.cpp`：
  - 查询：`ParentOf` / `ChildrenOf`（顺序取自 `customs` 向量相对顺序）/ `PathKeys` / `DepthOf` / `IsDescendant` / 带缩进路径的移动目标列表；
  - 校验/规范化：悬空父、自指、环、超深（上限 32，迭代实现，超限返回明确错误）→ 归一化为根并记录；
  - 写操作（失败不修改 cfg）：`CreateCustomUnder` / `RenameCustom` / `MoveCustom`（禁止移到自身或后代）/ `DeleteCustom(key, policy)`（默认提升：子分类升到被删节点父级、直接应用移至父级或恢复原生；`recursive`：整棵子树删除、应用恢复原生、清理图标）；
  - 应用归属：`MoveAppToCategory`（目标可为任意层自定义分类、原生分类或恢复到系统原分类）、`RestoreAppToNative`。
- 兼容：v2 配置读入无变化（`parent=""`）；首次迁移前一次性备份 `config.json.v2.bak`（已存在则不覆盖）；迁移/归一化不回写磁盘，直到用户下一次配置变更。
- 上限：`kMaxCustoms` 提升到 256（树总节点），深度上限 32。

### 5.2 持久化行为

- 保存写 `version: 3`，每个 custom 增加 `"parent": "..."`（根写 `""`）。
- 读取 v3 后调用 `NormalizeCategoryTree`：重名不再用于定位对象（始终以 key 定位）；无效父/环/超深自动归一化并记录日志；`appDest` 指向不存在的节点时清理回退。
- 更高版本仍只读保护；损坏仍备份恢复；原子写与失败保护复用现有 `SaveConfigLocked` 实现（不改）。

### 5.3 根级物化与隐藏组（阶段 7.2 基础）

- 只有 `parent == ""` 的 custom 进入 `CategorizedGroups` 根向量（可见根卡片）。
- 所有 custom（含嵌套）都保有原生 `AllAppsGroupViewModel`，嵌套节点为**隐藏组**：只存在于 `g_customGroups`/`g_customPtrToKey`，参与 `ApplyPass` 观测与 `SetGroupApps` 同步，不加入根向量。
- 当节点从嵌套变为根（提升/移动）→ 把其组对象 Append 到根向量并触发卡片同步；从根变为嵌套 → 从根向量移除并清理其卡片缓存；删除 → 从向量移除并销毁引用。
- 迭代顺序安全：每次同步按 key 计划查找，不在遍历 `g_customGroups` 时增删容器。

### 5.4 右键入口（阶段 7.2）

- 分类卡片右键菜单（根级与嵌套级一致，复用 `AppendCategoryActions`）：打开分类 / 重命名分类… / 自定义图标… / 添加应用… / 移除应用… / 删除分类… / **新建子分类…** / 新建分类…。
- 打开某个分类后（`ExpandCategoryByKey` 记录当前展开分类 key），在分类页空白处右键 → 菜单顶部为「新建子分类…」（父级 = 当前展开分类），不再只有主页的「新建分类…」。
- 「新建子分类…」：沿用原 `ShowNewCategoryDialog` 的输入对话框形态，仅标题/提示与父级不同；同名（同父）自动加序号；创建后该父级内的子分类立即可见。
- 「移动到分类…」：目标列表改为带路径（如 `ai / 娱乐`），排除自身与后代；应用移动菜单同样使用带路径目标并追加「恢复到系统原分类」。
- 嵌套分类内部的应用右键：沿用现有磁贴右键路径（`ArmNativeMenuCtx` → 原生菜单 + 「移动到」 + 「w11cat 分类管理」）。key 解析来自 `g_customPtrToKey`（隐藏组同样登记），因此与根级完全一致。

### 5.5 子分类在分类内部如何显示

- 原生"打开分类"页面只能渲染 `Apps` 向量中的磁贴/Suite 项，不能把 `AllAppsGroupViewModel` 渲染成卡片（v1.1.1 审计结论，同样作为本轮约束）。
- 本轮**不采用**管理器窗口/面板。显示路径在 7.2 实机上验证后确定，候选（按侵入性从低到高）：
  1. 若原生展开页对 `Apps` 向量中特定对象有原生的"文件夹"容器行为可复用，则优先复用原生渲染；
  2. 否则在展开页容器内就地注入与原生卡片同款的轻量卡片元素（不新开窗口、不改变原生卡片尺寸/风格），右键菜单仍走 `AppendCategoryActions`。
- 在该路径确定并实机验证之前，不宣称"嵌套分类 UI 完成"。

### 5.6 不修改的模块

Hook 集合与 `rva_table.h`、MinHook、注入流程、watcher、生命周期、安装/升级/回滚/卸载事务、bootstrap/发布清单/签名、`card_layout` 槽位算法、`category_card_sync` 的增量同步算法、`AppRegistry` 的观测/prune 规则。

## 6. 测试计划

- 7.1 单元（新增到 `tests/unit_tests.cpp`）：根/子/多层创建；重命名不改 parent；移动到合法/非法父级（自身、后代）；环/悬空/超深加载归一化；删除（提升/递归）后子分类与应用归属正确；同名不同父可区分；schema v2→v3 迁移、v3 往返序列化；v3 保存后重新加载结构等价；失败操作不修改配置。
- 7.2/7.3 实机（Win11 26300）：分类内右键创建子分类 → 子分类显示在父分类内 → 打开子分类再创建下一层 → 深层分类内应用右键（打开/移除/移动）→ 重开与宿主/Explorer 重启后持久化正确 → 原有根级卡片/菜单/布局无退化。
- 7.4：运行全套 `tests/run_tests.ps1`，核对既有测试数量不减少（378 基线只增不减）。
