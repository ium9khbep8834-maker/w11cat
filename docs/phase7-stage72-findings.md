# 阶段 7.2 实施记录与实机验证（嵌套分类右键接入）

- 基线：`5f32a049…` → 分支 `feature/nested-categories-right-click`
- 提交：见本文件所在提交（`feat(ui): … (stage 7.2)`）

## 1. 实现的改动（`src/w11cat/w11cat.cpp`）

1. **菜单入口复用现有 `AppendCategoryActions`**（不新增任何面板/窗口）：
   - 新增「新建子分类…」：父级 = 当前菜单对应的分类 key。分类卡片右键、以及**展开的分类面板内空白处右键**都会弹出同一份菜单（后者在 v1.1.0 就已被 `ResolveHit` 解析为当前分类 key，实测日志 `[ctx] frame hit=1 key='cat:16'`）。
   - 自定义分类新增「移动到」子菜单：候选为带路径标签（`A / B`）的完整目标列表，排除自身及其子树；非根节点额外提供「根目录（顶级分类）」。
   - 「新建分类…」保留为根级创建。
2. **创建对话框支持父级**：`ShowNewCategoryDialog(parentKey)`，标题/提示随父级变化（「新建子分类」「在『娱乐』内新建子分类」）；同一父级下同名自动加序号（`UniqueSiblingName`）；创建走 `CreateCustomUnder`（校验父级存在、深度上限）。
3. **删除语义**：`DeleteCustomCategory` 改用树模型的"提升"策略——子分类提升到被删节点的父级，直接应用归属移到父级（父级为自定义分类则并入其 apps 并改写 appDest；父级为原生分类则改写 appDest；父级为根则恢复系统原分类）；删除对话框文案按是否有子分类区分。
4. **根级可见 / 嵌套隐藏**：`ApplyPass` 只为 `parent == ""` 的自定义分类把组对象 `Append` 到根 `CategorizedGroups` 向量；嵌套分类仍创建原生组对象并保存在 `g_customGroups`/`g_customPtrToKey`，作为**隐藏组**参与应用观测（`ApplyPass` 扫描）与 `SetGroupApps` 同步，但不进根网格。支持根↔嵌套切换时的可见/隐藏迁移日志（`promoted to visible` / `demoted to hidden`）。`g_dirtyKeys` 过滤掉无卡片的隐藏组。
5. **应用移动目标带路径**：`ListCategories` 改为树序带路径标签；`AppendMoveTargetItems` 顶部新增「恢复到系统原分类（根）」。

## 2. 实机验证（Win11 26300，开发版 DLL 临时部署，已还原官方 1.1.0）

| 步骤 | 结果 | 证据 |
|---|---|---|
| 打开开始菜单（v3 配置下） | 正常，2 张自定义根卡片 `ai`、`娱乐` 与 5 个原生分类 | `build/ui/40-dev-open.png`、日志 `created visible custom group` x2 |
| 自定义分类卡片右键 | 菜单含「移动到 ▸」「新建子分类…」「新建分类…」等 | `build/ui/41-dev-cardmenu.png` |
| 点击「新建子分类…」 | 弹出「新建子分类 / 在『娱乐』内新建子分类」对话框 | `build/ui/43-dev-subcatdlg.png`，日志 `[menu] item clicked: 新建子分类…` |
| 输入 `Sub1` 点创建 | 配置写入 `{"id":"…","name":"Sub1","parent":"custom:…娱乐","apps":[]}`，schema `version: 3`；日志 `created hidden custom group 'Sub1'`，根卡片数量不变 | 配置见阶段测试记录；日志 20:02:38 |
| 重启宿主 / 重开开始菜单 | `created visible custom group 'ai' / '娱乐'` + `created hidden custom group 'Sub1'`，无 `hresult` 报错，根网格仍只有 2 张自定义卡片 | 日志 20:07:29、`build/ui/46-clean-dev.png` |

## 3. 未完成 / 阻塞点

**嵌套子分类没有显示位**：原生"打开分类"展开面板（覆盖层）只渲染该组 `Apps` 向量中的磁贴/Suite 项。

- 已做的受控实验（已回退，未进入提交）：把子分类的 `AllAppsGroupViewModel` 直接 `Append` 进父分类组的 `Apps` 向量 → 原生集合不接受该对象，`ApplyPass` 每轮 `hresult 0x80004002`。结论：该路径走不通，已回退，之后日志为零错误。
- 因此当前状态：**子分类可以创建、可持久化、不泄漏到根网格**，但"创建后在父分类内部显示子分类卡片、并可再次打开子分类"这一交互尚未实现。
- 该问题属于产品/UI 决策，不是纯实现细节，需用户批准其中一条路线后再做：
  - **路线 A（原生优先，低风险）**：继续逆向原生文件夹/Suite 工厂，尝试让子分类以原生"套件卡片"出现在父分类展开面板内；不确定存在可用工厂，风险高。
  - **路线 B（就地注入）**：在展开的分类面板内就地注入一行与原生卡片同风格的子分类卡片（不新开窗口；右键菜单完全复用 `AppendCategoryActions`；点击后由 w11cat 在同一面板区域内切换到子分类视图并提供返回路径）。这是新增 UI 元素，按 4.4 需先获批准。
  - **路线 C（保持现状）**：子分类仅保存在数据中，暂不提供 UI 展示；不推荐。

## 4. 机器状态说明

测试完成后已还原：`%LOCALAPPDATA%\w11cat\w11cat.dll` 换回官方 `82e6997e…`、watcher 换回官方 `505d1967…`；`config.json` 还原为测试前 v2 配置（2 个分类）；重启后日志显示 `customs=2`，无错误。测试期间产生的 `Sub1` 仅存在于当时临时配置，已随还原移除（配置备份见 `build/config-before-s7-tests.json`）。
