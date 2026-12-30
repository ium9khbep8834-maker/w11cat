# Windows 11 原生开始菜单 Category 视图深度扩展 — 研究日志

> **说明（v1.0.1）**：第 14 节记录的“一键安装命令内置第三方代理镜像测速/下载”方案已在 v1.0.0 安全加固中**废止**（现仅从官方 GitHub Release 固定版本下载并校验 SHA-256），该节仅作历史记录保留。文中出现的 `C:\Users\Administrator\...` 等路径为当时开发机环境，不代表当前仓库依赖。

> 记录已通过实验验证的事实、从源码/符号推导的结论、以及待验证假设。

## 0. 测试环境（已验证）

| 项目 | 值 |
|---|---|
| OS | Windows 11 专业版 26H2，Build 26300.10251（x64） |
| 开始菜单宿主 | `C:\Windows\SystemApps\Microsoft.Windows.StartMenuExperienceHost_cw5n1h2txyewy\StartMenuExperienceHost.exe` |
| 旧版 UI DLL | `StartDocked.dll`（同包内，10.0.26100.10248；仍被加载，但新 UI 不在其中） |
| **实际 Category 视图实现** | `C:\Windows\SystemApps\MicrosoftWindows.Client.Core_cw5n1h2txyewy\StartMenu.dll`（4,946,944 字节，版本 2610.22004.400.0，`FileDescription` 空） |
| 同目录辅助 | `StartMenu.NET.dll`（23 KB）、`resources.pri`（12.5 MB，含 StartMenu XBF）、`StartMenu\Assets\AllAppCategoryMappings`（1.7 MB） |
| 运行时模块 | 进程同时加载 `Windows.UI.Xaml.dll`（UWP XAML）与 `Microsoft.UI.Xaml.dll`（WinUI 2.x 控件：ItemsRepeater/DropDownButton/AnimatedIcon 等） |
| 符号 | 已从微软符号服务器下载 `StartMenu.pdb`（31 MB，GUID BAA78A69F2C94297AFF3D81604F5BC12，age 1），导出 85,770 个符号（34,065 个函数）到 `research/symbols/StartMenu.symbols.txt` |

工具链（本机现装）：
- `D:\VS2022BT`（VS 2022 Build Tools，MSVC 14.44.35207 + Windows SDK 10.0.26100 + LLVM/clang-cl）
- `tools/build.ps1`：免 vcvars 的 MSVC 构建脚本（PowerShell 设置 INCLUDE/LIB 后调用 cl.exe）
- Python：本机安装的 `python.exe`（已装 pefile / capstone / ziglang）
- 注入器：`tools/inject.ps1`（CreateRemoteThread + LoadLibraryW），已成功注入 StartMenuExperienceHost.exe
- UI 自动化：`tools/ui.ps1`（SendInput 键盘/鼠标；屏幕 1680x1050）
- 符号分析：`tools/pdb_symbols.py`（下载 PDB + dbghelp 枚举）、`tools/disasm.py`（带符号/字符串注解的反汇编）、`tools/symdb.py`、`tools/syms.py`

## 1. 现有开源项目研究（已验证结论）

### 1.1 Windhawk "Start Menu Category Manager"（Feuer，v1.0.0，307 KB 源码）
- 仅针对 **Build 26300**（与本机一致），README 自述 "vibe coded"。
- **分类数据来源**：`StartTileData.dll` 通过 `RegGetValueW` 读取 `HKCU\Software\Microsoft\Windows\CurrentVersion\Start\TileProperties\<tileKey>` 的 `Category`（REG_DWORD）。
- **修改分类**：在 `StartMenuExperienceHost.exe` 内 Hook `kernelbase!RegGetValueW`，当 `key==HKCU`、`value=="Category"`、`subKey` 含 `\Start\TileProperties\` 时返回自身存储里的覆盖值（不写注册表）。
- **右键菜单注入**：Hook `StartMenu.dll` 的 `winrt::impl::consume_Windows_Foundation_Collections_IVector<IVector<MenuFlyoutItemBase>,MenuFlyoutItemBase>::Append`；当检测到 "Start settings" 菜单项（按图标字形或文本）被 Append 时，追加自定义 `MenuFlyoutItem`（"Manage Categories"）+ `MenuFlyoutSeparator`。这是针对 **开始菜单空白区域右键菜单**（`StartBlendedFlexFrame::OnContextRequested`），不是分类卡片右键。
- **空分类隐藏**：Hook `CategoryProvider::PruneAndCombineCategories`（可选）、`StartBlendedFlexFrame::OnContextRequested`、`IVector<IObservableVector<AllAppsGroupViewModel>>::ReplaceAll`，并在 Start 的 CoreWindow（窗口类 `Windows.UI.Core.CoreWindow`）上 SetTimer + 遍历视觉树（找 `GridView` → `ItemsWrapGrid` → `GridViewItem`，`DataContext` 转 `ICollectionViewGroup`，`GroupItems().Size()==0` 视为空分类）折叠/移除空卡片。
- **分类 ID 表**（0..31，仅 Windows 11 26H2 build 26300 上实测）：0=Other，1=Accessibility，2/5/13=Productivity，3=Games，4=Travel，6/7/22/23/30=Creativity，8=Social，9=Utilities & Tools，10=Kids & Family，11=Medical，12=Health & Fitness，14/21/24/25/31=Information & Reading，15=Developer Tools，16=Entertainment，17=Music，18=Personal Finance，19=Education，20=Business，26=Sports，27=Lifestyle，28=Shopping，29=Food & Dining。
- 行为规律：某分类 ≥3 个应用才独立成卡片；1~2 个应用会被合并到更宽泛的分类（如 Games/Music/Sports → Entertainment；Travel/Medical/Health & Fitness/Personal Finance/Shopping/Food & Dining → Lifestyle）。
- 管理器窗口运行在 `explorer.exe` 中（UWP XAML Islands），通过命名事件与 Start 进程通信，并通过重启 `StartMenuExperienceHost.exe` 让新分类生效。
- **局限**：无法创建新分类、不能改名/改图标、右键入口只在空白区、依赖重启 Start 进程生效。

### 1.2 Windhawk "Start Menu Groups"（DanRotaru，v1.1.0，505 KB 源码）
- 不 Hook StartMenu.dll 任何函数；直接在 `StartMenuExperienceHost.exe` 内通过 `Windows.UI.Xaml.Window::Current().Content()` 操作视觉树，**用自绘的 XAML 控件替换/隐藏原生 Category 区域**，实现自己的分组卡片、拖拽、右键菜单、设置窗口。
- **不符合本项目约束**（替换原生分类卡片），但其 XAML 访问手法（`Window::Current()`、`VisualTreeHelper`、`VisualTreeHelper.GetOpenPopupsForXamlRoot`、`Input::FocusManager` 等）与"通过 Window 消息在 UI 线程执行代码"的手法可复用。
- 说明：在 Start 进程内访问 UWP XAML API 完全可行（与我们的 probe 结果一致）。

### 1.3 ExplorerPatcher
- 主要处理任务栏/开始菜单宿主替换（ep_startmenu 为 Win10 开始菜单移植），不提供原生 Category 数据模型扩展；对本项目参考价值低（未深入）。

### 1.4 其它参考
- `ridhoyaka` 仓库：手工改注册表 `TileProperties\<key>\Category` 改变应用分类（实测 ID 与上面一致）。
- `start-menu-all-apps.wh.cpp`（Windhawk）：修改全部应用列表的视图模式（注册表 `AllAppsViewMode` 等），与 Category 视图切换相关。

## 2. 原生 Category 视图运行时架构（已通过实验 + 符号验证）

### 2.1 进程与模块（probe 实测，PID 12088/16352）
- `Window::Current().Content()` 的运行时类为 **`StartMenu.StartBlendedFlexFrame`**（UserControl/Control，composed，实现 IControlOverrides 等）。
- `Windows.UI.Xaml.Window::Current()`、`VisualTreeHelper` 在 UI 线程（CoreWindow 所属线程，窗口类 `Windows.UI.Core.CoreWindow`）调用成功；跨线程需通过 `WH_CALLWNDPROC` + `SendMessageTimeout`（已验证可行，参考 `src/probe/probe_xaml.cpp`）。

### 2.2 首页「全部」区域的视觉树（实测，gen=1 完整 dump 见 `research/logs/probe.log`）
```
StartMenu.StartBlendedFlexFrame
└─ Grid 'FrameRoot' → Grid 'AnimationRoot' → Grid 'MainMenu' → Grid 'MainContent'
   └─ Frame 'StartFrame' → Grid 'PageRoot'
      ├─ ... 搜索框、已固定(PinnedList)、最近使用(RecommendedList) ...
      └─ (全部区块)
         ├─ Grid 'AllListHeading'
         │   ├─ TextBlock 'AllListHeadingText'  ("全部")
         │   └─ Microsoft.UI.Xaml.Controls.DropDownButton 'ViewSelectionButton' ("视图: 类别")
         └─ (GridView，ItemsWrapGrid 面板)          ← 分类卡片列表
            ├─ ItemsWrapGrid (children=5)
            │  ├─ GridViewItem  dc=StartMenu.AllAppsGroupViewModel
            │  │   └─ Grid 'RootGrid' (dc=AllAppsGroupViewModel)
            │  │      ├─ Border (卡片背景)
            │  │      └─ ContentPresenter → StartMenu.CategoryControl (dc=AllAppsGroupViewModel)
            │  │          └─ Grid 'RootGrid' (模板根)
            │  │             ├─ Border (背景)
            │  │             ├─ ScrollViewer 'ScrollViewer'
            │  │             │   └─ Border 'Root' → Grid
            │  │             │      ├─ ScrollContentPresenter → ItemsPresenter
            │  │             │      │   ├─ ContentControl (dc=AllAppsGroupViewModel)
            │  │             │      │   ├─ ItemsWrapGrid (应用磁贴)
            │  │             │      │   │   ├─ ContentPresenter dc=StartMenu.AllAppsTileViewModel
            │  │             │      │   │   │   └─ Button 'LogoContainer' → Grid → Border 'BackgroundBorder' + ContentPresenter → Image 'AllAppsTileLogo'
            │  │             │      │   │   ├─ ContentPresenter dc=StartMenu.AllAppsSuiteTileViewModel (套件磁贴)
            │  │             │      │   │   └─ ContentPresenter dc=IObservableVector<IAllAppsItemViewModel> (文件夹)
            │  │             │      │   │       └─ Button 'FolderPlate' → Grid → Border 'BackgroundBorder' + ContentPresenter → ItemsRepeater 'LogosRepeater' → Grid → Image ×4
            │  │             │      │   └─ ContentControl
            │  │             │      └─ (ScrollBar 等 3 个 Grid + Border 'ScrollBarSeparator')
            │  │             └─ Button 'SeeAllButton' → Grid → Border 'BackgroundBorder' + ContentPresenter → TextBlock 'SeeAllButtonLabelTextblock' (卡片底部标签=分类名)
            │  └─ ... 其余 4 个卡片 ...
```

要点：
- **原生分类卡片 = `GridViewItem` + `StartMenu.CategoryControl`**（DataContext 为 `StartMenu.AllAppsGroupViewModel`），位于一个 `GridView`（`ItemsWrapGrid` 面板）中。
- 卡片内应用磁贴的 DataContext 是 `StartMenu.AllAppsTileViewModel`（套件为 `AllAppsSuiteTileViewModel`，文件夹为 `IObservableVector<IAllAppsItemViewModel>`）。
- 卡片底部标签（分类名）是 `Button 'SeeAllButton'` 内的 `TextBlock 'SeeAllButtonLabelTextblock'`；点击 `SeeAllButton` 会打开该分类详情页。
- 视觉树中**未发现原生卡片级右键菜单或 ContextFlyout**；右键处理在代码里（`CategoryControl::OnContextRequested`）。

### 2.3 StartMenu.dll 关键符号（RVA 为模块内偏移，基址 0x7FF923CA0000 起）
CategoryControl（卡片内应用/整卡控制器，GridView 子类）：
| 符号 | RVA | 说明（反汇编验证） |
|---|---|---|
| `CategoryControl::OnContextRequested` | 0x11DDC0 | 取 sender.DataContext → 转 `IAllAppsTileViewModel`；构造 `FlyoutShowOptions`（Position/Placement），调用 `ShowContextMenuAsync(this, sender, tileVM?, point, args)` |
| `CategoryControl::ShowContextMenuAsync` | 0x121FCC（协程 resume 0x121470，0xB54 字节） | 使用 `IAllAppsTileViewModel2`、`PolicyManager::GetInstance`、`OnMenuFlyoutClosing` —— 构建原生应用右键菜单（固定/卸载/应用设置等） |
| `CategoryControl::OnApplyTemplate` | 0x11D01C | 模板应用（绑定 SeeAllButton 等） |
| `CategoryControl::PrepareContainerForItemOverride` | 0x12010C | 容器准备：注册 Pointer/Tapped/ContextRequested/DragStarting/DropCompleted/GettingFocus 事件 |
| `CategoryControl::OnAppsListItemClick` | 0x11D560 | 磁贴点击 |
| `CategoryControl::OnTileDragStarting` / `OnTileDropCompleted` | 0x11F9B0 / 0x11FD60 | 卡片内应用拖拽（原生已有 DragStarting/DropCompleted 处理） |
| `CategoryControl::SeeAllButtonClicked` / `SeeAllButtonTapped` | 0x121340 / 0x1213B0 | 查看全部 |
| `CategoryControl::CategoryName` (get/set) | 0x11AD24 / 0x11ADDC | 依赖属性（`s_categoryNameProperty` 0x472548） |
| `CategoryControl::OnMenuFlyoutClosing` | 0x11F2A0 | 菜单关闭回调 |
| `CategoryControl::UpdateToolTip` | 0x122598 | Tooltip |
| `CategoryControl::OnGettingFocus` / `OnCategoryOpened` | 0x11E470 / 0x11DC6C | 焦点/展开 |

CategoryProvider（分类数据服务，单例 `CategoryProvider::GetOrCreateSharedInstanceAsync`）：
| 符号 | RVA |
|---|---|
| `CategoryProvider::InitializeAsync` | 0x12E7CC（resume 0x12E450） |
| `CategoryProvider::BuildTileIdToCategoryMappingAsync` | 0x12AB90（resume 0x129E30） |
| `CategoryProvider::DecompressMappingFileAsync` | 0x12BD10（resume 0x12B110）— 解压 `AllAppCategoryMappings` |
| `CategoryProvider::ReadJsonMappingsAsync` | 0x1303A0（resume 0x12FED0） |
| `CategoryProvider::FetchNewMappingsAsync` | 0x12CDB4（resume 0x12C490）— 云端更新映射 |
| `CategoryProvider::GetCategoryForTile` | 0x12D1C4 — `GetAppIdFromTileId` → 查 `IMap<hstring,AppCategory>`（SRW 共享锁）；同时检查 `Tile::ExtendedProperties`（ITile6）；未命中记录 `CategoryProvider_AppUncategorized` |
| `CategoryProvider::PruneAndCombineCategories` | 0x12F44C — 调用 `CombineCategories`（`std::map<AppCategory, std::vector<AppCategory>>` 合并表） |
| `CategoryProvider::CombineCategories` | 0x12ACFC |
| `CategoryProvider::RankCategories` / `RankAppsInCategory` | 0x12FC80 / 0x12FB88 |
| `CategoryProvider::TryGetCategoriesForTiles` | 0x131A80 |
| `CategoryProvider::TriggerCategoriesUpdated` | 0x13191C |
| `CategoryProvider::OnCategoryChangedTimerTick` | 0x12F3D0 |
| `CategoryProvider::SerializeToJson` / `DeserializeFromJson` | 0x130A58 / 0x12BDF8 |
| `CategoryProvider::GetCategoryMappingCacheVersion` / `NeedToFetchNewMappings` | 0x12D3A8 / 0x12EE08 |

AllAppsViewModel（全部应用页 ViewModel）：
| 符号 | RVA |
|---|---|
| `AllAppsViewModel::UpdateCategoryGroupsAsync` | 0x2D2D54（resume 0x2D15D0，0x177C 字节）— 使用 `IMap<GroupingType, IObservableVector<AllAppsGroupViewModel>>`、`IVector<IObservableVector<AllAppsGroupViewModel>>`、`GetAppIdFromTileId`、`IAllAppsTileViewModel` 等构建分类分组 |
| `AllAppsViewModel::UpdateCategoryGroups` | 0x2D0DE8 |
| `AllAppsViewModel::CategorizedGroups` (getter) | 0x2C37B8（produce getter 0x2D4150） |
| `AllAppsViewModel::OnCategoriesUpdated` | 0x2CAE60（resume 0x2CACE0） |
| `AllAppsViewModel::InitializeGroups` / `InitializeGroupsInternalAsync` | 0x0B4BB0 / 0x2CA3A8 |
| `AllAppsViewModel::HandleTileAddedInternal` / `HandleTileRemovedInternal` | 0x2C83DC / 0x2C9448（resume 0x2C74B0 / 0x2C84E0） |
| `AllAppsViewModel::IsCategoryViewAllowed` / `GetViewModeFromRegistry` | 0x2CA928 / 0x2C71E8 |
| `AllAppsViewModel::CategoriesViewName` / `AlphaViewName` / `GridViewName` | 0x004004 / 0x2C330C / 0x2C73F4 |

AllAppsGroupViewModel（分类卡片 ViewModel，实现 `IAllAppsGroupViewModel` + `ICollectionViewGroup` + `INotifyPropertyChanged`）：
| 符号 | RVA |
|---|---|
| `AllAppsGroupViewModel::DisplayName` | 0x05A5C4（produce getter 0x054460） |
| `produce<...IAllAppsGroupViewModel>::get_ZoomedOutDisplayName` | 0x0F9570 |
| `get_Apps` / `get_CategoryId` / `get_HasApps` / `get_HasZoomedOutGlyph` / `get_SortByRanking` / `put_SortByRanking` | 0x0F8E00 / 0x0F8EC0 / 0x0F9120 / 0x0F9220 / 0x0F9420 / 0x0F97A0 |
| 构造 `AllAppsGroupViewModel::AllAppsGroupViewModel` | 0x076F20 / 0x0EF4B0 / 0x0EF6E4 |
| 工厂 `IAllAppsGroupViewModelFactory::CreateInstance` | 0x0F0770 → `make<AllAppsGroupViewModel>(hstring const&, ResourceResolver const&)` |
| `CreateInstance2` | 0x0F0660 → `make<AllAppsGroupViewModel>(hstring const&, ResourceResolver const&, ?)` |
| `CreateInstance3` | 0x0F06E0 → `make<AllAppsGroupViewModel>(hstring const&, ResourceResolver const&, ?, ?)` |
| `AddAppOrFirstAppOfSuiteToGroup` | 0x0F0168 |
| `GenerateSummaryAndOverflowNarratorStrings` | 0x0F0AC8 |
| `HandleAppsVectorChanged` | 0x0F47F0 |
| `Insert` / `InsertAppInSortedOrder` / `SortApps` / `SortByRanking` | 0x0F4D50 / 0x0F4E40 / 0x0F6E24 / 0x0F71FC |
| `SummaryAppList` / `SummaryNarratorString` / `UpdateSummaryAppList` | 0x0F73DC / 0x0F7470 / 0x0F7510 |

StartBlendedFlexFrame（根框架）：
- `OnContextRequested`（mod 中已引用，空白区右键菜单 = "Start settings"）。
- `StartBlendedFlexFrame.xbf`、`StartHome.xbf`、`StartResources.xbf` 位于 Client.Core `resources.pri`（`ms-resource://MicrosoftWindows.Client.Core/Files/StartMenu/...xbf`）。

### 2.4 数据流（已验证 + 推导）
```
StartTileData.dll 读 HKCU\...\Start\TileProperties\<key>\Category (RegGetValueW)
        │  (以及 Tile::ExtendedProperties)
        ▼
CategoryProvider（单例）
  ├─ AllAppCategoryMappings 资产（解压 → tileId/appId→AppCategory 映射）
  ├─ FetchNewMappingsAsync（云端映射缓存）
  ├─ GetCategoryForTile(tile) → AppCategory
  ├─ PruneAndCombineCategories（<3 应用的分类合并到宽分类）
  └─ RankCategories / RankAppsInCategory（排序）
        ▼
AllAppsViewModel::UpdateCategoryGroupsAsync
  ├─ 读取 Tiles（IAllAppsTileViewModel），按 AppCategory 分组
  └─ 生成 IObservableVector<AllAppsGroupViewModel>（CategorizedGroups / 分组 map）
        ▼
XAML: GridView(ItemsWrapGrid) → GridViewItem(dc=AllAppsGroupViewModel)
        → StartMenu.CategoryControl（模板：ScrollViewer + ItemsWrapGrid 应用磁贴 + SeeAllButton）
```

## 3. 实验记录

### 实验 1（已完成）：注入 + UI 线程执行 + 视觉树探测
- `src/probe/probe.cpp`（纯 WinRT ABI，zig 编译）与 `src/probe/probe_xaml.cpp`（C++/WinRT，MSVC 编译）：
  - `CreateRemoteThread(LoadLibraryW)` 注入 `StartMenuExperienceHost.exe` 成功（返回模块基址）。
  - 在 worker 线程通过 `EnumWindows` 找到本进程 `Windows.UI.Core.CoreWindow`，用 `SetWindowsHookExW(WH_CALLWNDPROC)` + `SendMessageTimeoutW(自定义注册消息)` 在 UI 线程执行探测代码成功（`SetWindowSubclass` 在跨线程时返回失败，改用此方案）。
  - UI 线程上 `Window::Current()` 非空、`Window.Visible=1`、`Content()` = `StartMenu.StartBlendedFlexFrame`，`VisualTreeHelper` 遍历成功（578 节点）。
  - 记录完整视觉树于 `research/logs/probe.log`（gen=1 为首页「全部」分类卡片区）。
- 备注：根元素 `Visibility=0`（StartBlendedFlexFrame 自身），但子元素正常显示；判断可见性需看内部 `MainContent`/`StartFrame`。

### 实验 2（已完成）：右键事件拦截
测试 DLL `src/exp2/exp2.cpp`（MinHook + C++/WinRT）Hook 了：
- `CategoryControl::OnContextRequested`（0x11DDC0）
- `CategoryControl::ShowContextMenuAsync`（0x121FCC）
- `StartBlendedFlexFrame::OnContextRequested`（0x18FF24）
- `AllAppsControl::OnContextRequested`（0x0E4BF0）
- `produce<AllAppsGroupViewModel, IAllAppsGroupViewModel>::get_DisplayName`（0x054460）

实测结果（注入 PID 6468 等）：
| 右键位置 | 触发的 Hook | 结果 |
|---|---|---|
| 应用磁贴（`AllAppsTileViewModel`） | `CategoryControl::OnContextRequested`（sender=ContentPresenter，dc=StartMenu.AllAppsTileViewModel）→ `ShowContextMenuAsync`（this + 4 参数） | 原生应用右键菜单（固定/取消固定、以管理员身份运行、打开文件位置、卸载等） |
| 文件夹磁贴（`IObservableVector<IAllAppsItemViewModel>`） | `CategoryControl::OnContextRequested`（未处理）→ 冒泡到 `StartBlendedFlexFrame::OnContextRequested` | 原生"开始菜单设置"单菜单项 |
| 卡片背景（空白区域） | 冒泡到 `StartBlendedFlexFrame::OnContextRequested` | 原生"开始菜单设置"菜单 |
| 卡片底部 `SeeAllButton` 标签 | 视命中区域可能命中磁贴（走应用菜单） | — |

重要教训：
- 不要在 Hook 里对 `self`（composed XAML 实现对象）做 `copy_from_abi`/AddRef/Release —— 会导致 Start 进程约 2 秒后崩溃（0xc0000005，StartMenu.dll+0xE0830 vcall thunk）。
- `CategoryControl::ShowContextMenuAsync` 调用约定：`(this, a1, a2, a3, a4)`（5 个寄存器参数），纯透传安全。
- 右键应用磁贴时，原生处理会消费事件，不再冒泡到 Frame；右键卡片背景/文件夹磁贴则冒泡到 Frame。

### 实验 3（已完成）：原生数据模型读写
测试 DLL `src/exp3/exp3.cpp`（注入后约 4 秒执行一次，在 UI 线程运行）：
- 全局（RVA）：`m_resourceResolver` @ 0x472658、`m_allAppsList` @ 0x472628、`m_allAppsTileCollection` @ 0x472638（均非空）。
- 视觉树中找到 5 张卡片的 `GridViewItem.DataContext`（ABI 指针即 `IAllAppsGroupViewModel*`），直接调用 thunk 读取：
  - `get_CategoryId`（0x0F8EC0）：`dword [self+0x50]`；本机实测值：16=高效工作(5 apps)、9=开发人员工具(15)、0=其他(27)、15=实用程序与工具(4)、13=娱乐(11)。
  - `get_Apps`（0x0F8E00）：返回 `IObservableVector<StartMenu.IAllAppsItemViewModel>`，Size 与卡片应用数一致。
  - `get_GroupItems`（0x0F90C0）：`[self+0x58]` 为空（返回 null，卡片视图不用它）。
  - 注意：`AppCategory` 枚举值与语言无关，但本机（中文 26H2）实测的 ID→名称映射与 Category Manager README 的巴西葡语表**不同**（如 16=高效工作、9=开发人员工具、15=实用程序与工具、13=娱乐）。实现中不能硬编码映射，应以原生 `DisplayName` 为准。
- `AllAppsViewModel::CategorizedGroups`（thunk 0x2D4150，`(self, void** out)`，self=`m_allAppsList`）→ `IObservableVector<StartMenu.AllAppsGroupViewModel>`，可用 cppwinrt `try_as<IVector<IInspectable>>()` 成功，Size=5，`GetAt(i)` 返回各 `StartMenu.AllAppsGroupViewModel`。

### 实验 4（已完成，核心里程碑）：通过原生工厂创建并注入自定义分类卡片
- `StartMenu.dll!DllGetActivationFactory`（2 参数：`HRESULT(HSTRING classId, void** factory)`；**不要**传 3 个参数，否则崩溃）：
  - `classId = "StartMenu.AllAppsGroupViewModel"` → hr=0。
  - 返回的 factory 对象 +0x8 处是 `IAllAppsGroupViewModelFactory` 接口指针，其 vtable 槽位 6/7/8 = `CreateInstance`(0xF0770) / `CreateInstance2`(0xF0660) / `CreateInstance3`(0xF06E0)。
  - `CreateInstance(factory+8, HSTRING name, resolver=m_resourceResolver, void** out)` → hr=0，返回 `StartMenu.AllAppsGroupViewModel` 实例（DisplayName=传入名，CategoryId=-1，Apps 为空 `IObservableVector<IAllAppsItemViewModel>`）。
  - `CreateInstance2` 签名多一个 `hstring`；`CreateInstance3` 再多一个 `AppCategory`（从 make<> 符号推得：`(hstring, ResourceResolver const&, hstring, AppCategory)`）。
- 将某原生分类 Apps 向量中的第一个应用项（`StartMenu.AllAppsTileViewModel`）`Append` 到新组对象的 Apps 向量 → 新组 Apps Size=1。
- 将新组对象 `Append` 到 `CategorizedGroups`（`IVector<IInspectable>::Append`）→ Size=6。
- **结果：4 秒后再次探测，视觉树中 `GridViewItem(dc=StartMenu.AllAppsGroupViewModel)` 数量变为 6，截图确认原生 UI 自动渲染出第 6 张原生分类卡片（含复制的 Excel 图标），完全复用原生 `CategoryControl` 模板/布局。**
- 说明：新组对象创建后，Start 自己的 `get_DisplayName` 也会被调用（Hook 记录到 `self=新组指针 -> '我的分类'`）。

## 4. 待验证假设 / 下一步实验

1. **改名**：Hook `produce<AllAppsGroupViewModel, IAllAppsGroupViewModel>::get_DisplayName`（0x054460，签名 `HRESULT __stdcall(void* self, HSTRING* out)`），对自定义组/被改名组返回自定义名称的 HSTRING（需正确释放/复制 hstring）。同时注意 `get_ZoomedOutDisplayName`（0x0F9570）。
2. **自定义图标**：卡片模板中应用图标为 `Image name='AllAppsTileLogo'`（在 `ContentPresenter` → `Button 'LogoContainer'` → Grid → `ContentPresenter` → Image 内）；可在 UI 线程遍历卡片找到该 Image，替换 `Source` 为自定义 `BitmapImage`（或对空组叠加 Image）。
3. **应用归属修改**：
   - 对原生分类：Hook `CategoryProvider::GetCategoryForTile` 或 `kernelbase!RegGetValueW`（参考 Category Manager）改分类 ID，再触发 `TriggerCategoriesUpdated`/`UpdateCategoryGroupsAsync` 或重启 Start 生效。
   - 对自定义分类：运行时从原分类 Apps 向量 `RemoveAt` 并从自定义组 Apps 向量 `Append`；在 Start 重建分组（`UpdateCategoryGroups`/`OnCategoriesUpdated`）后需重新应用（Hook 这些函数或定时校验）。
4. **右键菜单**：Hook `CategoryControl::OnContextRequested`（磁贴右键）与 `StartBlendedFlexFrame::OnContextRequested`（卡片背景右键，检查 OriginalSource 是否在 CategoryControl 内），弹出原生 `MenuFlyout`（`MenuFlyoutItem` + `FontIcon`）实现 重命名/改图标/添加应用/移除应用/删除分类/新建分类/移动到分类。
5. **持久化**：JSON 存 `%LOCALAPPDATA%\Win11StartCategoryStudio\config.json`；Start 重启后重新应用（Hook `AllAppsViewModel::UpdateCategoryGroups`/`OnCategoriesUpdated` 在重建后注入自定义组）。
6. **拖拽**：`CategoryControl::OnTileDragStarting`（0x11F9B0）/`OnTileDropCompleted`（0x11FD60）可研究，作为增强项。

## 5. 方案对比（风险/可行性）

| 方案 | 思路 | 优点 | 风险 |
|---|---|---|---|
| **A. 数据模型扩展（首选）** | 在 Start 进程内 Hook `AllAppsViewModel::UpdateCategoryGroupsAsync`/`CategorizedGroups`，向原生分组列表追加用原生工厂创建的 `AllAppsGroupViewModel`（自定义名称/图标/应用）；Hook `get_DisplayName` 改名；Hook `CategoryProvider::GetCategoryForTile` 改归属；原生 `CategoryControl` 模板渲染 | 完全复用原生卡片控件/模板/动画/布局；最符合约束 | 需精确掌握 `AllAppsGroupViewModel`/`AllAppsViewModel` 内部布局与向量接口；工厂 `ResourceResolver` 参数需从现有对象获取或 Hook 构造；Windows 更新可能改内部符号 |
| **B. XAML 视觉树扩展** | 在现有卡片上附加右键 `ContextRequested` + 自定义 `MenuFlyout`；对自定义分类在原生 GridView 的 `ItemsSource` 后追加项或叠加卡片；通过修改 `SeeAllButtonLabelTextblock` 改名 | 对内部函数依赖少，较稳健 | 自定义分类仍需进入原生列表才能布局；改名/图标在容器回收时需重施；拖拽依赖原生逻辑 |
| **C. 混合（推荐落地）** | 右键菜单与编辑 UI 用 B（XAML 事件 + 原生 MenuFlyout/ContentDialog）；数据/分类注入/归属/改名用 A（Hook 原生数据模型 + 工厂创建原生 VM） | 兼顾原生外观与可控性 | 需要两套机制协同（对象标识、线程、重启恢复） |
| D. 替换 UI（Start Menu Groups 方式） | 自绘分组卡片 | 实现自由 | **违反"必须保留原生分类卡片"原则，不采用** |

### 实验 5（已完成，产品化）：w11cat.dll 原生 Category 视图自定义管理

源码：`src\w11cat\w11cat.cpp`（单文件产品实现，zig 0.15.2 编译为 `build\w11cat.dll`，687104 字节）。

**分层架构**
1. 日志/存储层：`%LOCALAPPDATA%\Win11StartCategoryStudio\logs\w11cat.log`（>4MB 轮转 `.old`，UTF-8，CRITICAL_SECTION 保护）；`config.json` 临时文件 + `MoveFileEx(MOVEFILE_REPLACE_EXISTING|WRITE_THROUGH)` 原子写；内置极简 JSON 解析/序列化（支持 `\u` 与代理对）。
2. 配置模型：`customs[{id,name,apps}]`、`renames{key→name}`、`icons{key→{path,glyph}}`、`appDest{appName→destKey}`；key 规则：原生 `cat:<CategoryId>`，自定义 `custom:<id>`；目标 `none` 表示从分类移除（不属于任何分类）。
3. 数据引擎 `ApplyPass()`：读 `m_allAppsList → CategorizedGroups`，建立应用名→VM 注册表；对每个原生组按 `EffectiveDest` 计算期望列表并 `SetGroupApps`（保留非 tile 的文件夹项）；移除已删自定义组；为每个 custom 经原生工厂 `CreateInstance` 创建/刷新原生 `AllAppsGroupViewModel` 并 `Append` 到 `CategorizedGroups`。
4. 视觉层 `VisualPass()`：遍历 `Window::Current().Content()` 找 `StartMenu.CategoryControl`（不深入卡片内部）；`UpdateCard()` 负责改名（`SeeAllButtonLabelTextblock`）、徽标（`Border 'W11CatIconBadge'`，Row=0、ZIndex=100、22×22 圆角、右下 Margin 8/5；图片经 WIC → `SoftwareBitmap` → `SoftwareBitmapSource`，或 `Segoe Fluent Icons` 字形）、`SyncCardItems()`（把卡片 `ItemsSource` 摘要向量同步为 `group.Apps` 前 4 个 tile VM）。
5. 交互层：`CategoryCtx_Hook`（磁贴右键，sender=ContentPresenter）与 `FrameCtx_Hook`（卡片背景/标签/空卡片右键，`args.OriginalSource()` 向上回溯）→ `ResolveHit`（DataContext 类名判型 + 多接口 `FindInterfacePtrForThunk`）→ `ShowCardMenu` 原生 `MenuFlyout`（首项不可点分类名、移动到子菜单列出所有分类、从此分类移除、重命名/自定义图标/添加应用/移除应用/删除分类/新建分类）。编辑 UI 全部为原生 `ContentDialog`（重命名、图标：TextBox+浏览 FileOpenPicker+ComboBox 字形、添加应用 CheckBox 列表、移除应用、新建分类、删除确认）。
6. Hook 安装：集中 RVA 表 + 逐函数 8 字节签名校验 + MinHook；校验失败仅记日志不崩溃（降级为不注入原始函数）；`W11Cat_Uninstall()` 可停用；工厂经 `DllGetActivationFactory("StartMenu.AllAppsGroupViewModel")` 获取并校验 `vt[6]-base==0x0F0770`。
7. 调度：worker 线程 650ms 循环 `RunOnUiThread(Tick)`（WH_CALLWNDPROC + SendMessageTimeout 2500ms）；`Tick` 脏标记驱动（`SaveConfigLocked` 置 `g_dirty` → 立即 `ApplyPass`+`VisualPass`；否则每 4 tick 兜底 ApplyPass、每 2 tick VisualPass）。

**本轮新定位并解决的关键事实**
- `OnContextRequested` 的 argsPtr 是 `IInspectable*`（需先 `*(void**)argsPtr`），sender 同理；直接 `copy_from_abi` 会在 XAML 内崩溃。
- 卡片 `ItemsSource`（`IObservableVector<Object>`，摘要向量）与 `group.Apps` 是不同对象：修改 `group.Apps` 后原生卡片不刷新，必须 `SyncCardItems()` 直接改 `ItemsSource`（日志 `[card] sync tiles key=cat:16 -> 2` 与截图 s77 证实即时生效）。
- 卡片 `RootGrid` 有 2 个 `RowDefinitions`（第 0 行=卡片内容，第 1 行=标签行）；徽标放 Row 0 才位于卡片内部右下角（RowSpan=2 会落到标签行右侧）。
- 未滚动时第二排卡片底部被开始菜单窗口裁剪，徽标需滚动后才可见（不是未渲染）。
- 宿主重启或开始菜单重开时原生会重建 `CategorizedGroups`（日志 `custom group '游戏收藏' vanished from vector, recreating`），`ApplyPass` 兜底重建。

**验证记录（z1→成品，全部有日志/截图/配置证据）**
| 验证项 | 证据 |
|---|---|
| zig 工具链替代 MSVC | `tools\build_zig.ps1`；z1 注入成功、hook 全部生效 |
| 右键磁贴/卡片标签/自定义空卡片 | s45/s50/s72/s78（`[ctx] frame hit=1 key='cat:13'`） |
| 自定义图标-图片 | s51/s52/s53 对话框输入路径 → `[cfg] Icon cat:16` → s60/crop5 徽标（紫色 W）；重启后 s61 保持 |
| 自定义图标-内置字形 | config glyph=`\uE7FC` → s80 徽标显示白色字形 |
| 移动应用（原生→原生） | 菜单子菜单选"办公效率" → `appDest: Game Bar→cat:13`、`[scan] 13 (n=11)`、`16 (n=2)` |
| 移除应用（自定义内） | `RemoveApp 'Excel' from custom`、`native cat=13 apps 10 -> 11`、`custom group -> 0 apps`、`[scan] 13=Excel,...(n=11)` |
| 移除应用（原生内，运行时刷新） | `RemoveApp '媒体播放器' from cat:16`、`[apply] native cat=16 apps 3 -> 2`、`[card] sync tiles key=cat:16 -> 2`、s77 即时 2 磁贴 |
| 删除自定义分类 | 确认框 → `DeleteCustom` → `removed custom group` → s75 只剩 5 张原生卡片 |
| 运行时 UI 同步 | s66/s69 旧问题定位为 ItemsSource≠Apps；加 `SyncCardItems` 后 s71/s77 即时刷新 |
| 崩溃检查 | 最近 40 分钟 Application 事件 1000 无新增 |

**工具链变更**：暂停恢复后原 `D:\VS2022BT` MSVC 工具链已不在本机，改用 `C:\zig\zig.exe`（0.15.2）：
`zig c++ -target x86_64-windows-gnu -std=c++20 -O2 -shared -fms-extensions` + SDK 22621 `cppwinrt` 头 + 自建 `build\zinc\__chrono\system_clock.h`（把 libc++ 的 system_clock duration 改为 100ns 以匹配 cppwinrt 假设）+ `build\zlib\libuuid.a`（由 zig 缓存的 uuid.obj 打包）+ MinHook 源码用 zig cc 重编为 `build\zobj\*.obj`；mingw 头缺 `shobjidl_core.h`，在 `__MINGW32__` 下按 ABI 声明 `IInitializeWithWindow` 并 `__CRT_UUID_DECL`。MSVC 路径 `tools\build.ps1` 保留备用。

## 6. 卡片槽位（堆叠/套件）与原生重建

**卡片 ItemsSource 的真实结构（日志 [items] 实测）**：不是 `group.Apps` 的投影，而是原生算出的「预览槽位」，最多 4 个元素：

- 应用 <=4 个：4 个（或更少）`StartMenu.AllAppsTileViewModel`；
- 应用 >4 个：前 3 个 tile + 第 4 个是嵌套集合 `Windows.Foundation.Collections.IObservableVector1<StartMenu.IAllAppsItemViewModel>`，原生模板据此渲染右下角「多余应用堆叠」小方块；
- 带套件的分类还会混入 `StartMenu.AllAppsSuiteTileViewModel`（不在 `group.Apps` 里，属原生另算）。

**旧实现的缺陷**：无条件把槽位重建为「前 4 个 tile」，等于同时抹掉堆叠与套件 —— 这就是「右下角堆叠消失」的根因。

**自建堆叠集合不可行（已验证）**：自己 `single_threaded_observable_vector<IInspectable>` 的参数化 IID 是 `IVector<Object>`，与原生 `IVector<IAllAppsItemViewModel>` 不同；按 ABI 直接调该对象槽位会命中 `IObservableVector` 的 `remove_VectorChanged` 而崩溃（宿主退出，已复现）。因此必须复用原生那个嵌套集合对象本身。

**现实现**：
1. 用 `g_dirtyKeys` 记录「配置确实改动过应用归属」的分组；未改动的分组一次都不碰 `ItemsSource`，原生堆叠/套件原样保留；
2. 改动过的分组只补必要槽位（n>4 且存在原生堆叠对象时 = 3 tile + 堆叠对象，否则最多 4 tile）；
3. 巡检 250ms；`ApplyPass` 间隔 900ms；原生在开始菜单重新展开时按自身数据重建一次，扩展在约 0.3s 内补回。

**尝试过但未采用的 Hook**：`AllAppsViewModel::UpdateCategoryGroupsAsync` 协程 Resume（RVA 0x2D15D0，签名 `4C 8B DC 49 89 5B 10`）与 `InitializeGroupsInternalAsync` 内 lambda（RVA 0x2C2038，签名 `48 89 5C 24 10 48 89 74`）。两者都在本机多次展开/等待 3 分钟以上未触发（日志无 `[rebuild]`/`[initg]`），说明展开时的重建走的是其它路径，故未保留这两个 Hook。

## 7. 右键菜单重构：原生菜单 + 二级菜单、展开视图、空白区新建

**目标**：磁贴右键保留原生菜单（以管理员身份运行 / 打开文件位置 / 固定… / 卸载 / 最近…）；分类展开后的磁贴右键同样有扩展项；「全部」类别网格任意空白处右键可新建分类。

**原生菜单增强（已实测）**：
- 原生磁贴菜单由 `StartMenu.dll` 内部 `CreateMenuFlyout`（RVA 0x213560，sret 槽在 rcx，rcx/rdx/r8/r9 + 栈上 3 个参数）构建，之后才 ShowAt。Hook 该函数返回后即可在弹出前拿到 MenuFlyout：`*(void**)out` → `MenuFlyout`。
- 直接改 `MenuFlyoutPresenter.Items()` 不可行：`pr.Items().Append(...)` 报 0x8000FFFF（presenter 的 ItemsSource 已绑定原生 flyout 的内部集合）。
- 用 `MenuFlyout::MenuFlyout`（0x211F00）ctor Hook 捕获 flyout 再 `flyout.Items().Append(sub)` 可行（已实测打开中的 presenter 立即从 8 项变 9 项、菜单实时刷新显示「w11cat 测试子菜单」），但需等菜单已弹出；最终改为直接 Hook `CreateMenuFlyout`，在 ShowAt 之前追加，零延迟且天然位于末尾。
- 系统 XAML MenuFlyout 不支持二级子菜单再嵌套二级子菜单（顶层 `MenuFlyoutSubItem` 正常展开，嵌套项点击会把整菜单关掉）→ 分类列表平铺进顶层子菜单「将「应用」移动到」，另一顶层子菜单为「w11cat 分类管理」。
- 实测原生菜单项（展开分类视图右键 Excel，`MenuFlyoutPresenter` 8 项）：固定到“开始”屏幕 / 分隔 / 以管理员身份运行 / 打开文件位置 / 分隔 / 固定到任务栏 / 卸载 / `JumpViewMenuFlyoutItem`（最近）。追加后 11 项。

**展开分类视图的右键入口（实测）**：
- `AllAppsControl::OnContextRequested`（0xE4BF0，签名 `48 89 5C 24 20 55 56 57 41 56 41 57`）已 Hook 并在 `[hook]` 日志确认安装成功，但在展开分类面板右键磁贴时从不触发。
- 真正触发的是 `UniversalTileContainer::OnContextRequested`（RVA 0x1F0310，签名 `48 89 5C 24 20 55 56 57`）：日志 `[ctx] univtile src=... class=Windows.UI.Xaml.Controls.Border app='Excel'`。应用名通过从 OriginalSource 向上找 DataContext/Content 的 `StartMenu.AllAppsTileViewModel` 得到（`ResolveTileAppName`）；分类键取 `EffectiveDest(app)`。
- 卡片视图磁贴右键仍由 `CategoryControl::OnContextRequested`（0x11DDC0）触发；原生代码对非 tile 的 DataContext 直接返回（不建菜单），所以卡片空白处仍用扩展自建 MenuFlyout。

**卡片视图与空白区（实测）**：
- `CategoryCtx_Hook` / `FrameCtx_Hook` 命中磁贴（appName 非空）时只登记上下文并放行原生；命中卡片本体时照旧用自建菜单。
- 空白区：`FrameCtx_Hook` 未命中且视觉祖先含 `GridView` + `SemanticZoom`（在 `StartMenu.StartHome` 内）→ 弹「新建分类…」单菜单（日志 `[ctx] blank-area new-category menu queued`）。「视图:类别」DropDownButton 也在该 GridView 子树内，同样生效；「全部」TextBlock 不产生 ContextRequested（系统死区，无法经此路径覆盖）。
- 自建 MenuFlyout 改用 `ShowAt(target, FlyoutShowOptions)`（Position=TryGetPosition 点，Placement=BottomEdgeAlignedLeft，ShowMode=Standard）并从 `Window::Current().Dispatcher().RunAsync` 排队弹出，与原生时序一致。

**测试工具注意**：`tools/ui.ps1` 的 click 按下-抬起仅 60ms，对自建 MenuFlyout 的菜单项可能不触发 Click（原生项容忍）；改用按住 180ms 的真实节奏（SetCursorPos→200ms→down→180ms→up）后自建菜单项全部正常（重命名/新建分类对话框均弹出）。这是合成点击的时序问题，不是产品缺陷。

---

## 8. 点击分类标签改为改名 + 「打开分类」入口（2026-12-28）

**目标**：点击分类卡片下方名称文字不再展开分类，而是直接打开「重命名分类」对话框；同时为原生「展开分类」保留替代入口。

**原生点击链路（PDB 公共符号 + 反汇编实测）**：
- 卡片模板 `Button 'SeeAllButton'`（内含 `TextBlock 'SeeAllButtonLabelTextblock'`）在 `CategoryControl::OnApplyTemplate`（0x11D01C）里给 `Tapped` 绑 `SeeAllButtonTapped`（0x1213B0）、给 `Click` 绑 `SeeAllButtonClicked`（0x121340）。
- 两个处理器都调用 `CategoryControl::OnCategoryOpened`（0x11DC6C）：检查 Feature_49221331 → 读 `[this+8]`（C++/WinRT 可组合类型的内部 XAML 对象）QI `IFrameworkElement` 取 `DataContext` → 触发 `this+0x1f0` 处的 `CategoryOpened` 事件；订阅者 `StartHome::OnCategoryOpened`（0x1AD550）/ `AllAppsControl::OnCategoryOpened`（0xE4A30）做原生展开。`SeeAllButtonTapped` 另外把 `TappedRoutedEventArgs.Handled` 置 true。
- 另有点击卡片右下角「更多」堆叠方块（FolderPlate，走 `CategoryControl::OnAppsListItemClick` 0x11D560）也会调用 `OnCategoryOpened`。
- 实测：鼠标点标签只触发 `SeeAllButtonTapped`（sender=Button，DataContext=StartMenu.AllAppsGroupViewModel，可解析出 key=cat:N）；`SeeAllButtonClicked` 不触发（键盘/辅助技术激活时才走）。

**实现**：
- Hook `CategoryControl::SeeAllButtonTapped`（RVA 0x1213B0，签名字节 `48 89 5C 24 10 57 48 83 EC 40 49 8B F8`）：由 sender 向上找 `AllAppsGroupViewModel` → 解析 key；命中则 `args.Handled(true)` + 不调原函数 + `PostUi(ShowRenameDialog(key))`；解析失败回退原生。
- `SeeAllButtonClicked` 不 Hook → 键盘聚焦名称后回车仍是原生展开（保留无障碍路径）。

**替代展开入口「打开分类」的踩坑记录（均已实测）**：
1. 直接 `OnCategoryOpened(winrt::get_abi(cc))` → 宿主当场崩溃（Windows 重新拉起新 `StartMenuExperienceHost`）。根因：`CategoryControl` 是 C++/WinRT 可组合类型，实现对象 `this` 与 XAML 接口指针（`DependencyObject`/`FrameworkElement` 的 get_abi）不是同一地址（对象内多个 interface 子对象），传给 `OnCategoryOpened` 后它按 `[this+8]` 读内部对象，读出垃圾 → 崩。
2. `FrameworkElementAutomationPeer::CreatePeerForElement(btn)` → `GetPattern(Invoke)` → `IInvokeProvider.Invoke()`：日志确认调用成功返回，但没有触发原生 `SeeAllButtonClicked`（无 Click）→ 不展开。此路不通。
3. 最终方案：Hook `CategoryControl::OnContextRequested`（0x11DDC0，`self`=实现对象）与 `SeeAllButtonTapped` 时记录 `key -> impl`；`OnApplyTemplate`（0x11D01C，签名 `48 89 5C 24 10 48 89 74 24 18`）用 `[self+8]` 反推 key 记录；并把 `[impl+8]`（inner）及其 FrameworkElement 接口指针登记进 `g_implByInner`，`FrameCtx_Hook` 命中卡片时可凭 `get_abi(hi.card)` 反查回 impl。点「打开分类」时 → 校验后直接调 `g_onCategoryOpened(impl)`（RVA 0x11DC6C，签名 `40 53 48 83 EC 40 48 8B 05`），实测与原生点击展开完全一致、宿主不崩。
4. 跨会话过期：开始菜单关闭重开后卡片对象重建，旧 impl 地址会被复用（实测同一地址先后属于 cat:15 与 cat:13）。`CanExpandCategory` / `ExpandCategoryByKey` 调用前用 `KeyFromCategoryImpl` 校验：`VirtualQuery` 可读性 + `[impl+8]` 的 vtable 属于已加载的 Xaml/StartMenu 模块 + 重新读 `DataContext` 解析出的 key 必须一致，否则丢弃映射；`AppendCategoryActions` 仅在 `CanExpandCategory(key)` 为真时才显示「打开分类」项，避免出现点了没反应的空项。
5. `OnApplyTemplate` 钩子在注入时通常不会补触发（模板在 attach 前已应用），所以首次映射主要来自右键磁贴/卡片触发的 `CategoryControl::OnContextRequested` 或点标签（`SeeAllButtonTapped`）。

**日志**：`[card] impl recorded key=... impl=... inner=... cardFE=... src=ctx|tap|apply|frame`、`[menu] item clicked: <文本>`、`[label] tap on category label -> rename dialog key=...`、`[expand] OnCategoryOpened key=... impl=...`、`[expand] impl stale ... dropped`。

**测试工具注意（本轮新发现）**：
- 自建 MenuFlyout 打开后，合成点击想命中菜单项，需要「先移动光标并留出悬停时间（约 200ms+），再按下-抬起」；纯 `SetCursorPos → 立即 down` 或菜单刚打开后的首次点击可能被忽略（先 move 再 click，或点第二次即可）。属合成输入时序，真实鼠标无此问题。
- 宿主被测试弄崩过一次后，任务管理器里会出现一个 0MB、无模块的 `StartMenuExperienceHost` 僵尸进程条目（pid 仍在、工作集 0），不影响新宿主注入；`build\hosts.ps1` 可分辨。

---

## 9. 移动应用不再退出分类 + 开机自启可靠性（2026-12-29）

### 9.1 展开分类里移动一个应用，就被踢回卡片视图

根因：`SetGroupApps` 原来采用「把 `group.Apps` 集合清空再重填」。原生展开的分类视图绑定的是这个集合，集合瞬时为空 → 原生判定分类已空 → 立刻收起展开页。

修复：改为增量 diff —— 先删掉「目标里没有」的项（从尾往前），再逐位置 `InsertAt` / `Append` 补齐顺序，**任何时刻集合都不为空**（除非目标本身就空）。

实测：展开「高效工作」→ 右键 Excel → 将「Excel」移动到 → 娱乐 → 仍停留在「高效工作」展开视图，Excel 从列表消失、其余磁贴保留；日志 `[apply] group ... synced -> N apps (diff)`。

### 9.2 重启电脑后完全不生效

证据链：

| 项 | 值 |
|---|---|
| 计划任务 `\w11cat` | 存在、LoggedOn 触发、Ready |
| LastRunTime / LastTaskResult | `07:06:28` / `0xC000013A`（STATUS_CONTROL_C_EXIT，被强行终止） |
| `%LOCALAPPDATA%\w11cat\logs\watch.log` | 当天**没有任何记录**（连第一行 `watcher start` 都没写） |
| 宿主 | `07:06:31` 才启动，此时 watcher 已死，无人注入 |

根因：登录瞬间会话尚未初始化完成，`powershell.exe -WindowStyle Hidden` 启动后立即被系统终结（连脚本第一行都跑不到）；且 `0xC000013A` 之后任务没有复活机制，导致重启后整段时间失效。

修复（四层）：

1. **原生无窗口注入器** `src/w11cat/watch/w11cat_watch.cpp`：zig 编译加 `-Wl,--subsystem,windows`（PE subsystem=2），计划任务直接执行 `w11cat-watch.exe`，不再拉起 powershell，不弹任何控制台窗口。
2. **登录触发器延迟 45 秒**：避开登录瞬间的会话初始化窗口。
3. **周期自检**：实测 `AtLogOn` 触发器上的 `Repetition` 设置成功但**不会真正触发**；改为第二个 `Daily` 触发器 + `Repetition`（每 3 分钟、持续 1 天），`NextRun` 正确递增。
4. 注入器健壮性：单实例 mutex（重复触发直接退出）、Toolhelp 模块快照 `ERROR_BAD_LENGTH` 重试、同一 pid 5 秒注入节流、失败 30 秒退避并限频写日志。

验证：任务启动 → 注入器存活且 `MainWindowHandle=0`（无窗口）→ 杀掉宿主 → 新宿主 2 秒内被自动注入 → 杀掉注入器 → 下一个 3 分钟边界自动复活并补注入。

**日志关键字**：`watcher start pid=... dll=...`、`injected pid=... module=0x...`、`inject FAILED pid=... <原因> (try N)`（`watch.log`）；`[apply] group ... synced -> N apps (diff)`（`w11cat.log`）。

---

## 10. 「新建分类」限定到「全部」区域 + 资源占用优化（2026-12-29）

### 10.1 任何空白处右键都弹「新建分类」

原判定 `IsInCategoryArea`：祖先链中同时出现 `GridView` 和 `SemanticZoom` 就算「全部/类别」区域。实测「全部」区域祖先链里**没有** `AllAppsControl`（它不是 XAML 元素类名），而「已固定」「最近使用」也有同样的 GridView/SemanticZoom 祖先，因此整个开始菜单的空白处都命中。

两次失败尝试：
1. 用 `AllAppsControl` 类名匹配 —— 祖先链里不存在该类名，永不命中。
2. 比较 GridView 的 `ItemsSource` 与 `CategorizedGroups` 集合指针 —— 原生把集合包了一层，abi 不同（日志 `gridview src=... catvec=... match=0`）。

最终方案：**比首项身份**。取原生 `CategorizedGroups[0]` 的 abi，与祖先 GridView 的 `ItemsControl.Items[0]` 比较；相同才说明这块网格就是「全部/类别」网格（日志 `gridview item0=... cat0=... match=1`）。结构上「已固定」「最近使用」的网格首项是各自的数据源，不可能等于 category group VM。

> 后续修正：该判定仍有漏洞（整个内容区共享同一个 GridView，「已固定」标题也在这个 GridView 里），见第 11 节。

实测：全部区域卡片间隙右键弹「新建分类…」（match=1，s 系列截图 p3）；「最近使用」标题空白右键回归原生菜单（刷新 / 「开始」菜单设置），不再误弹。

### 10.2 资源占用测试与优化

采样条件：4 核，开始菜单打开静止，30 秒 CPU 时间差。

| 状态 | 宿主 CPU | 宿主工作集 | watcher CPU |
|---|---|---|---|
| 未注入（基线） | 0.01% | 159.5 MB | — |
| 注入（优化前） | 0.25% | 172.0 MB | 0.378% |
| 注入（优化后，菜单打开） | 0.098% | 160.4 MB | 0.182% |
| 注入（优化后，菜单收起） | 0.078% | 160.3 MB | 0.182% |

两处优化：

1. **watcher**：轮询 300ms → 800ms；新增 `pid -> 进程创建时间` 缓存，已注入的宿主不再每轮做 Toolhelp 模块快照（只做一次 `OpenProcess+GetProcessTimes`）。CPU 0.378% → 0.182%。
2. **视觉巡检**：`IsWindowVisible` 对 UWP CoreWindow 关闭时仍返回 true（实测关闭后 CPU 无变化），改用「前台窗口是否属于本进程」判定；菜单收起时 `VisualPass` 从每 250ms 降到每 2 秒兜底一次。宿主 CPU 0.25% → 0.098%（关闭 0.078%）。

结论：常驻总开销 < 0.1% CPU（宿主）+ 0.18%（注入器）、内存增量约 1–9MB，未达到需要大改的程度；但上面两处属于"顺手就能去掉的空转"，已改掉并回归验证（全部区域空白右键仍正常弹菜单）。

---

## 11. 「新建分类」范围二次修正：只认「全部」标题下的卡片网格（2026-12-29 晚）

用户反馈：第 10 节的「首项身份」判定仍不够——在「已固定」标题/空白处右键还是会弹「新建分类」。

### 11.1 复现与根因

实测右键「已固定」标题文字（源元素 `TextBlock PinnedListHeaderText`，文本 `已固定`），日志：

```
[ctx] gridview count=6 item0cls=StartMenu.AllAppsGroupViewModel identity=1 ...
```

**整个开始菜单内容区共享同一个 GridView**（实测 `ActualWidth×ActualHeight = 832×736`，覆盖从已固定到全部的全部内容区），它的 `Items[0]` 就是 `CategorizedGroups[0]`，所以只看「祖先里有这个 GridView」或「点击点是否在网格矩形内」都区分不出来。这就是「首项身份」判定的漏洞。

再对比两条祖先链：

| 点击位置 | 源→GridView 链路 |
|---|---|
| 「已固定」标题 / 空白 | `TextBlock/Grid < … < ContentPresenter < ContentControl < ItemsPresenter < … < GridView`（经过 **GridViewItem 项容器**） |
| 「全部」卡片间隙 / 右侧空白 / 行间空白 | `Grid < Border < ScrollViewer < Border < GridView`（直接命中 GridView 模板面板，**没有 ContentControl**） |

### 11.2 最终判定（IsInAllAppsArea）

1. 从 `OriginalSource` 向上找 `*.GridView`；
2. 该 GridView 的 `Items[0]` 必须与原生 `CategorizedGroups[0]` 是同一个对象（`identity=1`，确认是类别卡片网格）；
3. 源元素到 GridView 的链路上**没有经过 `ContentControl`**（`inItemContainer=0`，排除挂在项容器里的已固定/最近使用标题与空白）。

日志：`[ctx] gridview count=.. identity=.. inItemContainer=.. -> allapps=0/1`。

### 11.3 实测矩阵

| 位置 | 结果 |
|---|---|
| 「全部」卡片间隙 (653,689) | `allapps=1` → 弹「新建分类…」✅ |
| 「全部」右侧空白 (1227,689) | `allapps=1` → 弹「新建分类…」✅ |
| 「全部」两行卡片间空白 (984,787) | `allapps=1` → 弹「新建分类…」✅ |
| 「已固定」标题 (600,226) | `identity=1 inItemContainer=1` → 忽略 ✅ |
| 「已固定」右侧空白 (1225,282) | 先命中已固定 GridView(identity=0)，再命中主 GridView(inItemContainer=1) → 忽略 ✅ |
| 「已固定」图标间隙 (758,282) | 命中磁贴 → 原生磁贴菜单（无新建分类）✅ |
| 「最近使用」标题右侧空白 (1017,380) | 原生菜单（刷新 / 「开始」菜单设置）✅ |
| 「最近使用」文件项 (1181,468) | 原生菜单（打开文件位置/共享/从列表中删除）✅ |
| 展开的分类面板空白 (628,492) | `StartMenu.FolderModal` → 忽略，原生「「开始」菜单设置」菜单 ✅ |

---

## 12. 新建分类对话框：占位符默认名 + 灰色遮罩收缩到开始菜单面板（2026-12-29 晚）

### 12.1 占位文字 + 空输入默认名

`ShowNewCategoryDialog` 原来 `tb.Text(L"我的分类")` 预填真文字（光标在开头、需手动删）。改为 `tb.PlaceholderText(L"我的分类")`（灰色占位，输入即覆盖）；确定时若 `Trim` 后为空则用 `我的分类`；若与现有分类重名自动加 ` 2`/` 3` 序号。

实测：直接点「创建」→ 日志 `[cfg] CreateCustom '我的分类' id=c2026122919542749200`，新卡片出现；测试后已恢复配置。

### 12.2 灰色遮罩覆盖过大

实测取证（对话框打开时 `VisualTreeHelper.GetOpenPopups(Window)` 有两个弹层）：

| 元素 | 位置/尺寸 | 说明 |
|---|---|---|
| Popup0 → ContentDialog → … → Border `BackgroundElement` | (591,387) 498×229 | 对话框本体（这块名虽叫 BackgroundElement，其实是对话框白底） |
| Popup1 → **Rectangle `SmokeLayerBackground`** | (0,0) 1680×1002 | 真正的灰色遮罩，铺满整个窗口 |
| 主视觉树 Border `AcrylicBorder` | (423,124) 834×866 圆角 8 | 开始菜单亚克力面板（可见圆角面板本体） |
| 主视觉树 Grid `FrameRoot` | (411,112) 858×890 | 含阴影留边 |

遮罩比面板大一圈（左右各 12px、底部 12px）且是方角 —— 在圆角面板外围露出灰色方角/灰边，看起来很难看。

修复 `ConstrainSmokeLayer()`：对话框打开后（`Tick` 等到第 3 拍弹层就绪）遍历主视觉树找到 `Border name='AcrylicBorder'` 的位置/尺寸/`CornerRadius`(8)，然后取 `GetOpenPopups` 里的 `Rectangle name='SmokeLayerBackground'`，设为 `HorizontalAlignment=Left`、`VerticalAlignment=Top`、`Width/Height`=面板、`Margin=(423,124,0,0)`、`RadiusX/RadiusY=8`，与面板完全贴合。

实测（像素检查）：遮罩前 `x=423..1256`、`y=124..988`，与面板完全一致，四角为圆角；日志 `[dlg] smoke constrained to panel pos=(423,124) size=(834,866) r=8.0`。所有 ContentDialog（重命名/图标/添加/移除/删除/新建）共用这一遮罩处理。

### 12.3 修掉弹窗瞬间的方形闪烁

第一版实现在 `Tick` 里等第 3 拍（≈750ms）才约束，用户能先看到一下整窗方形灰罩再缩回去。改为：`ShowDialog` 里 `dlg.ShowAsync()` 返回后**立即**调用 `ConstrainSmokeLayer()`（此时弹层已同步创建），再挂 `dlg.Loaded` 回调，`Tick` 仅作兜底（`g_smokeApplied` 标记，成功即停）。实测日志：点击菜单 `19:59:33.020` → `[dlg] smoke constrained ... 19:59:33.065`，间隔 45ms（同一帧内完成），不再有可见的方形溢出。

## 13. 对话框随开始菜单一起收起 + 调试版/正式版切换（2026-12-29 深夜）

### 13.1 问题现象与定位

打开对话框（新建分类等）后点击桌面空白处：开始菜单收起，但对话框要等菜单动画基本结束才消失（约 200ms+ 的滞后，观感是"对话框停在原地"）；更严重的是**再次打开开始菜单时旧对话框又会重新出现**（`ContentDialog` 会话没被结束，开始菜单重新显示时弹层随之恢复）。

根因：扩展只在 `Tick` 巡检里用 `GetForegroundWindow()` 是否属于本进程判断菜单可见性。而按 `Win` 或点击开始按钮打开开始菜单时，前台窗口常常是 `SearchHost.exe`（搜索主机），不是本进程；点击桌面时前台窗口先变成 `Progman`/`WorkerW`，但扩展手里的可见性状态没有被事件驱动地更新，对话框要等下一轮巡检才被关掉，且 `Hide()` 未结束时重开菜单会把旧弹层带回来。

### 13.2 最终修复

- 事件驱动：订阅 `CoreWindow.VisibilityChanged` 维护 `g_menuVisible`；订阅窗口 `Window.Activated` 与 `CoreWindow.Activated`，在 `CoreWindowActivationState::Deactivated` 时清零可见状态。
- UI 线程 30ms `DispatcherTimer`（`EnsureDialogFgTimer()`，仅在对话框打开期间运行）：`IsStartMenuForeground()` 判定前台属于本进程或 `SearchHost.exe` 即视为开始菜单仍在前台；前台被桌面或其它窗口夺走则立刻 `HideCurrentDialog(L"foreground left start menu")`。文件选择器打开期间 `g_pickerBusy=true` 不误关；`g_dialogHiding` 防重复 `Hide()`。
- `Tick` 兜底：`g_currentDialog` 存在且 `!g_menuVisible` 时同样走 `HideCurrentDialog`，并清理 `g_pendingDialogOp` / `g_currentDialog`，确保重开菜单不残留。
- 时序实测：点击桌面后 `Hide` 发起于 `08.192`，`VisibilityChanged visible=0` 于 `08.385`（滞后 ~210ms）；像素采样显示点击后 ~70ms 对话框开始淡出、~122ms 消失（修复前 230ms 仍可见蓝色按钮）。
- 崩溃教训：早期用后台线程 `FgWatchThread` + `PostUi` 派发，`Window::Current()` 失败时回退逻辑在后台线程直接碰 UI 导致宿主 `0xc615` AV 崩溃。最终改为纯 UI 线程 `DispatcherTimer`，不再跨线程碰 XAML 对象；修复后再无 Application Error 1000。

### 13.3 调试版与正式版分离（本地调试接口不发布）

- 调试版目录：`F:\w11cat-debug\`（`src`、`build\b.ps1`、`dist\w11cat.dll`、`dist\w11cat-watch.exe`、`send.ps1`、`chan\`）。调试源码用 `#ifdef W11CAT_DEBUG` 包住文件通道命令（`state | dialog_new | dialog_close | popups | log <text>`），方便测试时免鼠标驱动。该目录**保留**，后续继续迭代可直接使用。
- 正式版构建：`gh-publish\build\b.ps1`（不定义 `W11CAT_DEBUG`），源码由调试版修复经剥离调试块移植（`port_release.py`，仅临时使用），确认正式源码中无 `W11CAT_DEBUG`/`DebugProcessCmd`/`w11cat-debug` 残留。
- 本机切回正式版：停止 `F:\w11cat-debug\dist\w11cat-watch.exe` → 新版 `dist\w11cat.dll` 部署到 `%LOCALAPPDATA%\w11cat\` → 重新启用计划任务 `w11cat` 并注入 → 确认宿主只加载 `%LOCALAPPDATA%\w11cat\w11cat.dll`（哈希与发布 dist 一致），且调试通道脚本不再得到响应。
- 正式版版本号：1.0.0（发布基线），远端仓库仍为单根提交、仅 `master` 分支。

## 14. 一键安装命令内置下载线路测速（2026-12-29 晚）【已废弃】

README 一键安装命令改为：先并行检测「GitHub 直连 + 国内镜像」延时 → 打印各线路结果 → 选择延时最低线路下载 → 校验 zip 后解压安装。

- 线路列表（6 条）：GitHub 直连（codeload）、`gh-proxy.com`、`gh-proxy.org`、`gh.monlor.com`、`ghproxy.imciel.com`、`ghproxy.net`。2026-12-29 本机实测这些 HEAD 均返回 200；其余尝试过的公开镜像（ghfast.top、github.moeyy.xyz、hub.gitmirror.com、ghproxy.cc 等）TLS 握手失败或返回 HTML，未纳入。
- 测速实现：`HttpWebRequest` 异步 `HEAD` 并行发出，`Timeout=2000ms`，主循环每 10ms 轮询 `IAsyncResult.IsCompleted` 记录各自耗时，最多 2.2s 强制截止；仅当状态 200 且耗时 ≤2000ms 记为 `[OK]`，否则按超时/失败打印并跳过。实测测速阶段约 1.2–2.2s。
- PS 5.1 坑：`Sort-Object ms` 对 hashtable 不生效（实测返回乱序，导致选错"最快"线路），改用 `Sort-Object {[int]$_.ms}`。
- 下载：用 Win11 自带的 `curl.exe -fsSL --connect-timeout 5 --max-time 45 --speed-limit 1024 --speed-time 10` 按测速排序依次尝试；校验文件前两字节为 `PK`（80,75）确认是 zip，失败自动换下一条，最后回退 GitHub 直连。实测镜像偶尔返回 200 的 HTML 限流页，该兜底能成功装完（解压 → 调用 install.ps1，实测 44s 完成，全自动无交互）。
- 外壳注意：`powershell -Command "..."` 里的 `$` 在 PowerShell 窗口会被外层提前展开，命令只能在 CMD 粘贴（PowerShell 用户先输入 `cmd` 回车）；README 已按此说明。
- 实测输出格式（对齐后）：
  ```
  正在检测下载线路...
  [OK]   GitHub 直连        1671 ms
  [FAIL] gh-proxy.com       超时
  ...
  [OK]   ghproxy.imciel.com 1220 ms

  已选择：ghproxy.imciel.com
  正在下载 w11cat...
  ```

## 15. 安全审计整改（2026-12-30，v1.0.0 安全基线）

按《w11cat 安全审计与漏洞修复任务书》完成 P0/P1/P2/P3 整改（详见 `docs/security-audit-report.md`）：

- 供应链：README 一键命令改为仅官方 GitHub Release 固定 v1.0.0 + `SHA256SUMS.txt` 完整 SHA-256 + 安全 ZIP 结构校验 + 固定路径 `w11cat-1.0.0\tools\install.ps1`；不再自动使用第三方代理镜像；`install.ps1` 校验 `release/release.json`、`dist/SHA256SUMS.txt`，ACL 检查/收紧、事务部署回滚、任务所有权检查。
- 注入器：编译期将 DLL SHA-256 写入 `src/w11cat/watch/expected_dll_hash.h`；watcher 只接受自身目录同名 DLL，`FILE_SHARE_READ` 句柄防替换，最小进程权限 `0x2A`，检查所有 Win32 返回值，等待超时/失败不释放远程内存并延迟清理，加载后确认目标模块路径。
- DLL：加入生命周期状态机、停止事件、HookCallScope 回调计数、`W11Cat_Uninstall` 停止 worker/等待回调/反初始化、`W11Cat_Initialize` 可重复初始化；日志锁改静态 SRWLOCK；`PostUi` 不再跨线程直接调用 UI。
- 输入安全：JSON 严格有界解析、配置文件/字段限制、路径安全规范化、原子保存；图像解码大小/尺寸/像素限制与缓存上限；`rva_table.h` 集中 RVA+签名并检查 StartMenu.dll 版本 `2610.22004.400.0`、未知版本安全降级。
- 结构：拆分 `core/log`、`platform/file_utils`、`model/json`、`storage/config_store`、`ui/image_loader` 独立编译单元；空 `catch (...)` 改为限频日志；新增 `tests/` 测试与 `ci/github-workflows/ci.yml` / `release.yml`（上传令牌缺少 workflow 权限，启用说明见 `ci/github-workflows/README.md`）。
- 发布：`tools/build_zig.ps1` 两阶段构建并生成 `dist/SHA256SUMS.txt`；`tools/make_release.ps1` 生成带源提交/工具链/依赖摘要/签名状态的 `release/release.json` 与确定性 ZIP；`tools/verify_release.ps1` 离线校验。
- 未完成/未验证项：无受信任 Authenticode 证书（发布为未签名，策略框架已具备）；真实超时注入/事务回滚故障注入未实测；应用稳定身份（AUMID/PFN）评估后仍保留显示名键；Hook/UI 业务仍集中在 `w11cat.cpp`；GitHub Actions 首跑待推送后观察。
