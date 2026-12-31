# Capture — 轻量屏幕录制工具（Windows）

## 项目概况

Windows 桌面录屏应用：捕获主显示器画面 + 可选的系统声音/麦克风（两路可各自开关、各选设备、带增益），
编码为 MP4（H.264 + AAC）。
单窗口 ImGui 界面：截屏 / 录屏 / 设置三页，含实时预览、录制控制、状态栏；
支持托盘驻留后台运行、全局快捷键、设置持久化（UTF-8 JSON）、开机自启动。

## 技术栈

- 语言/标准：C++20，MSVC（PlatformToolset v145，Unicode 字符集）
- UI：Win32 窗口 + Dear ImGui v1.93（DX11 后端，源码内嵌于 `imgui/`，勿改动）
- 图形：Direct3D 11（设备需 `BGRA_SUPPORT | VIDEO_SUPPORT`，已开多线程保护）
- 屏幕捕获：Windows.Graphics.Capture（WGC，FramePool + FrameArrived 回调）
- 编码：Media Foundation SinkWriter（H.264 硬编优先，无硬编时回退软编；AAC 音频）
- 音频：WASAPI 采集，系统声音走 Loopback、麦克风走 eCapture，输出统一为 int16 PCM 48kHz 双声道
  （float/单声道源自动转换）；两路同开时由 `AudioMixer` 按时间戳对齐后混音（增益 + 限幅）
- 工程文件：`Capture.slnx` + `Capture.vcxproj`（Debug/Release × Win32/x64，开发以 x64 为主）

## 文件结构（源码位于 `src/`，按模块分类）

| 文件 | 职责 |
| --- | --- |
| `src/main.cpp` | 入口 `wWinMain`：窗口/设备/ImGui 初始化、消息循环、录制状态机（空闲 → recording → saving → 空闲）、UI 动作执行 |
| `src/app_state.h` | 全局运行状态：录制状态机、预览/截图纹理、UI→主循环动作请求、Toast/错误弹窗 |
| `src/ui/ui_app.h/.cpp` | 主界面框架：导航/状态栏/页面切换/错误弹窗；设置页（快捷键编辑、开机自启动） |
| `src/ui/page_capture.h/.cpp` | 截屏页（输出目录/文件名/保存格式/「保存后自动复制」开关） |
| `src/ui/page_record.h/.cpp` | 录屏页：实时预览、输出位置/帧率/分辨率/码率/关键帧间隔(GOP)/分段时长/编码方式/音频配置（系统声音与麦克风各自开关 + 设备选择器 + 增益 + 双音轨）、录制控制 |
| `src/ui/overlay_bar.h/.cpp` | `OverlayBar*`：录制中悬浮控制条（Win32 GDI 自绘置顶小条，计时 + 暂停/继续 + 麦克风静音 + 停止 + 拖动）。只负责显示与命中，动作经回调交给主循环，不持有业务状态 |
| `src/ui/live_annot.h/.cpp` | `LiveAnnot*`：录制中实时标注层（全屏置顶分层窗口，GDI+ 画到预乘 alpha DIB，`UpdateLayeredWindowIndirect` 按脏矩形增量上传）。画笔/直线/矩形/椭圆/聚光灯 + 8 色 + 清除/退出；只负责显示与命中，样式持久化与退出处理经回调交给主循环 |
| `src/ui/ui_widgets.h/.cpp` | 控件库：按钮/开关/分段/下拉/卡片/路径行/焦点环（主控件自绘，下拉复用原生 popup） |
| `src/ui/ui_theme.h/.cpp` | 主题：深/浅色配色、间距与控件尺寸常量、字体槽位 |
| `src/settings/settings.h/.cpp` | 用户设置（UTF-8 JSON，原子写入）：目录/文件名模板/帧率/画质/音频（含两路开关、设备 ID、增益）/快捷键/界面/自启动意愿。文件位置 `DataSubDir(L"config") + L"\\settings.json"`；缺失/损坏时自动重建默认配置（损坏另存 `.bak`） |
| `src/graphics/graphics.h/.cpp` | D3D11 设备 + 交换链封装（Init/Resize/BeginFrame/Present） |
| `src/capture/capture.h/.cpp` | `ScreenCapture`：WGC 捕获封装（`StartForMonitor`/`StartForWindow` + 内部共用的 `StartWithItem`），工作线程回调输出最新帧 BGRA 纹理 + 100ns 时间戳；`EnumerateMonitors/FindMonitor/EnumerateWindows` 供画面来源选择器使用 |
| `src/screenshot/screenshot.h/.cpp` | `GrabLatestFrame`（纹理→CPU BGRA）/ `CropImage`（按像素矩形裁剪）/ `SaveImage`（WIC，PNG·JPEG·BMP·TIFF·GIF）/ 格式表（`ShotFormatExt`·`ShotFormatLabel`·`StripImageExtension`）/ `CopyToClipboard`（CF_DIB） |
| `src/recorder/gif_export.h/.cpp` | `ExportMp4ToGif`：纯 MF SourceReader + WIC 的 MP4→动态 GIF 转码（非 UI 线程阻塞调用，支持进度与取消，取消时不落盘）。注意截图格式表的 GIF 是静态单帧，这里是录后 MP4 转多帧动画 GIF，两者互不相关 |
| `src/screenshot/snipping.h/.cpp` | `RunSnipping`：全屏置顶分层窗口遮罩，冻结帧上拖拽框选；可选窗口识别，Esc/右键取消。**确认后显示图标快捷操作栏**（11 个 36x36 图标按钮 + 悬停自绘 Tooltip + 「分享」展开微信/QQ 图标子面板）；支持 `autoTranslate`（松手直接返回 `SnipAction::Translate`） |
| `src/screenshot/annotate.h/.cpp` | `RunAnnotator`：标注编辑器（GDI+ 绘制）。矩形/椭圆/直线/箭头/画笔/高亮笔/文字/序号/选择，8 固定色 + 5 档线宽，**画完的图形可选中后移动/缩放/改色/删除，文字可双击重编辑**，操作列表 + 20 步撤销/重做/清空；输入裁剪后的 `ImageBGRA`，输出同尺寸标注图 |
| `src/screenshot/longshot.h/.cpp` | `RunLongShot`：长截屏（滚动截图）引擎。自己开 WGC 会话逐屏滚动取帧、拼成长图；交互模式带进度小窗（完成 / 改为手动滚动 / 取消）；自动模式靠 `SendInput` 注入滚轮，自适应步长，滚不动或位移不可靠时切手动 |
| `src/screenshot/longshot_stitch.h/.cpp` | 长截屏拼接核心（纯算法、无 Win32 依赖，可直接黑盒验证）：行签名位移检测 + 流式追加 + 固定行/列（页头页脚侧栏）三模式填充 |
| `src/ocr/ocr.h/.cpp` | `Windows.Media.Ocr` 离线识别；`StartOcr` 支持可选 `langTag` 指定语言包，`OcrRecognizeBlocking` 供翻译线程同步调用，`GetInstalledOcrLanguageTags` 枚举本机已装 OCR 语言包 |
| `src/translate/translate.h/.cpp` + `json_min.h` | 云端翻译后端（智谱 GLM / 百度 / 小牛 / 自定义 OpenAI 兼容）：WinHTTP 同步 POST + BCrypt MD5，工作线程内「OCR → 分段串行限速请求 → 限流退避重试一次」串行编排，主循环 `PollTranslate` 非阻塞取结果；`json_min.h` 为支持嵌套/Unicode 代理对的轻量 JSON 解析器 |
| `src/screenshot/bar_icons.h/.cpp` | 操作栏内嵌图标：`Capture.rc` 以 `RCDATA` 嵌入 `img/bar_icons/*.png`（纯白 + alpha 蒙版，由 `tools/prepare_bar_icons.py` 生成），运行时 WIC 解码缓存 alpha，按前景色 tint 做 2x2 超采样 alpha 混合进遮罩 DIB |
| `src/ui/ocr_window.h/.cpp` | 结果小窗（按窗口独立 `ResultWin` 状态）：OCR 结果窗（`文字识别`）与翻译结果窗（`截图翻译`）互不影响；翻译窗支持「查看原文 / 查看译文」切换与复制 |
| `src/recorder/recorder.h/.cpp` | `Recorder`：MF SinkWriter 封装，码率/硬件加速/音频码率可配；视频走系统内存路径，GPU 回读为立即上下文拷贝 + 双暂存错帧阻塞 Map；`WriteVideoFrame`/`WriteAudio`/`Stop`（Finalize 可能阻塞数秒）/`ReleaseDeviceResources` |
| `src/audio/audio.h/.cpp` | `AudioCapture`：WASAPI 采集封装（`AudioRole::System` 走 eRender+LOOPBACK，`AudioRole::Mic` 走 eCapture），`Open`/`Start`/`Stop` 三段式，设备 ID 可指定（空 = 默认），输出恒为 48kHz/双声道/16bit（float、单声道源自动转换）；`EnumerateAudioDevices` 供设备选择器使用 |
| `src/audio/mixer.h/.cpp` | `AudioMixer`：系统声音 + 麦克风双路按时间戳对齐后相加（各路增益 + 硬限幅），窗口内缺失数据填静音；两路都开时才用，单路直接透传 |
| `src/audio/audio_fx.h/.cpp` | `AudioFx`：麦克风增强链（80Hz 高通 → 噪声门 → AGC → 回声侧链衰减 → 软限幅）。`PushSystemRef` 喂系统声音做参考，`ProcessMic` 就地处理 48kHz/16bit 双声道块；回声抑制是半双工侧链衰减，不是 AEC |
| `src/core/cli.h/.cpp` | 无界面命令行（`--record` / `--shot`）：自己建 D3D11 + WGC + Recorder，复用 capture/recorder/audio/mixer/screenshot/settings/log；结果路径写 stdout，退出码区分失败原因。必须在单实例互斥量与 `LogInit` 之前调用 |
| `src/core/hotkey.h/.cpp` | 全局快捷键注册（RegisterHotKey），与应用冲突时回退。共 7 个（ID 1..7：截图/录制/显示/暂停/标注/长截屏/`HK_TRANSLATE_ID` 翻译） |
| `src/core/trayicon.h/.cpp` | 托盘图标与菜单（隐藏窗口后台驻留） |
| `src/core/appicon.h/.cpp` | 应用图标加载（exe 资源 IDI_CAPTURE） |
| `src/core/autostart.h/.cpp` | 开机自启动：HKCU Run 注册表读写；启用时始终写当前 exe 路径，供启动时自愈 |
| `src/core/util.h/.cpp` | 通用工具：编码转换、桌面路径、文件名模板展开、时间本地化等；**运行数据目录定位**（`DataRootDir`/`DataSubDir`：exe 同级优先、不可写时回退 `%APPDATA%\Capture`）、`DirIsWritable` 可写探针、`SystemBuildNumber`（ntdll `RtlGetVersion` 取真实版本号） |
| `src/core/log.h/.cpp` | 日志模块：写入 log/ 目录下按启动时间命名的 TXT，多线程安全（目录由 `util.cpp` 的 `DataSubDir(L"log")` 定位，与配置同源） |
| `src/core/version.h` | **版本号单一真源**（SemVer 三个整数宏 + 字符串宏）。纯宏、无 C++ 语法：Capture.rc 会 include 它，而 RC 预处理器不支持字符串化 |
| `app.manifest` | 应用清单（supportedOS / PerMonitorV2 / longPathAware / UTF-8 代码页 / asInvoker / Common-Controls v6），由 vcxproj 四配置的 `<AdditionalManifestFiles>` 合入 exe |
| `src/core/update.h/.cpp` | 应用内更新：查 GitHub Releases → 下载 exe → 自替换替换并重启。网络与磁盘操作全在工作线程，UI 只读状态快照 |

## 架构与线程模型

- 单一 D3D11 设备被 UI 渲染、WGC、MF 三方共享（创建时即设 `SetMultithreadProtected(TRUE)`）。
- 执行流：
  1. UI 线程：消息循环 + ImGui 渲染 + 录制控制（Start/Stop 调用点）。
  2. WGC 帧回调线程：`OnCaptureFrame` → 录制中则 `WriteVideoFrame`，同时更新最新帧供预览。
  3. 音频采集线程（最多两条，系统声音/麦克风各一条）：`OnSysAudioData`/`OnMicAudioData`
     → 按录制开始时的路由决定去向：单路直通 `WriteAudio`，两路则 `g_mixer.Push`，
     由混音器在采集线程内合成一条 PCM 后回调 `WriteAudio`。
- 时间戳统一使用 100ns 单位（QPC/MFGetSystemTime 同一时钟基准），录制起始时刻 `baseTime` 做归零。
- 暂停：音视频回调直接丢帧，恢复时 `baseTime += 暂停时长`，时间轴无缝（暂停段被剪掉）。
- 停止录制分两阶段：Phase1 快速停写入（UI 立即显示"正在保存"），Phase2 首帧起工作线程
  执行 `Finalize`（阻塞数秒），完成后主循环回收线程并 Toast；退出/设备丢失都等 saving 清零。
- 音频启动失败不阻断视频录制，仅 UI 橙色提示；两路各自独立，一路失败只丢该路。

## 重要约定 / 踩坑记录

- **翻译与 API 密钥约定（2027-01-01 新增）**：
  1) API Key 绝不写死进代码，也绝不把明文写进 `settings.json`：落盘的 `*KeyEnc` 一律是 `ProtectSecretB64`（DPAPI + 固定 entropy + Base64，纯 ASCII）的结果；设置页编辑缓冲用明文 `char[]`，同步到 `cfg` 时加密。换电脑/换 Windows 账户解不开（返回空串，用户重填即可），不能当 bug 崩溃。
  2) 各家 Key 分开存独立配置键（`transZhipuKeyEnc`/`transBaiduKeyEnc` 等），切换服务商下拉绝不能互相覆盖；`translateProvider` 枚举值只追加不插中间，`translateTargetLang` 用字符串 tag 存。
  3) **MD5 签名用原始未编码文本，HTTP body 才做 URL Encode**：百度 `sign=MD5(appid+q(原始)+salt+key)`（UTF-8 字节）；小牛 v2 `authStr=MD5(参数名 ASCII 升序拼接 key=value&，含 apikey，原始值)`，`timestamp` 用毫秒且签名与 body 一致；`UrlEncodeUtf8` 是 RFC3986（空格 `%20` 不是 `+`）。
  4) **`WinHttpCrackUrl` 的查询串在 `lpszExtraInfo`**：自定义 OpenAI 接口若带 `?api-version=` 等参数，只取 `lpszUrlPath` 会把查询串丢掉，必须把 path + extraInfo 一起传给 `WinHttpOpenRequest`。绝不设置 `WINHTTP_OPTION_SECURITY_FLAGS` 忽略证书。
  5) **百度标准版 ≠ 高级版**：标准版 5 万字符/月、单次 1000 字符、QPS=1（分段 900、间隔 >=1.1s）；用户已实名升高级版并勾选 `transBaiduAdvanced` 才按 5000 字符分段、120ms 间隔。智谱免费模型会换代（glm-4.5-flash 已下线路由到 glm-4.7-flash），故 `transZhipuModel` 可编辑，GLM 调用带 `"thinking":{"type":"disabled"}` 关思考，自定义 OpenAI 后端不发非标准 `thinking` 字段。
  6) **主循环轮询线程纪律照旧**：`PollTranslate` 非阻塞，月度用量累计、`g_cfg` 修改和 `SaveSettings` 只在主线程做（跨月自动清零 `transUsageMonth`）；设置页「测试翻译」结果（`wasTest=true`）只写回 `AppState::transTestText` 供卡片显示，绝不弹结果窗。
- **图标操作栏与内嵌图标约定（2027-01-01 新增）**：
  1) 发布物是单文件绿色 exe，图标**必须作为 `RCDATA` 资源打进 exe**，运行时不许读 `img/` 目录。换图标流程：替换 `img/` 下原图后运行 `python tools/prepare_bar_icons.py`，再重新编译。
  2) `FindResourceW` 的资源类型用 `MAKEINTRESOURCEW(10)`（即 `RT_RCDATA`），避免在没定义 `UNICODE` 宏的编译里 `RT_RCDATA` 变成 ANSI 串报类型错。
  3) 图标绘制直接往 `hdcWork` 的 DIB（`c.workBits`）做 alpha 混合：必须先在 `Compose` 里用 GDI 画完按钮底块并 `GdiFlush()`，再写 DIB 像素，之后再画 Tooltip；图标栏是 `ULW_OPAQUE`，不需要管目标 alpha。
  4) **Tooltip 直接画在遮罩自身的 DIB 上，不新建 HWND**（避开新置顶窗口 `ImmAssociateContext` 输入法崩溃坑与 Z 序/焦点问题）。悬停 450ms 由现有 50ms `kEscTimerId` 定时器检测，**只在 `tipVisible` 翻转时调一次 `Compose`**，分享子菜单展开或鼠标移出/点击按钮时立即隐藏。
  5) 脚本自动化模拟悬停测试注意：只用 `SetCursorPos` 不保证向窗口派发 `WM_MOUSEMOVE`，要用 `mouse_event(MOUSEEVENTF_MOVE)`（或 `SendInput`）合成真实鼠标移动输入。
  6) `HotkeyManager` 现在 `N=7`（`hotkey.cpp` 的 `ids/outs/oks` 同步扩），UI 侧 `kHotkeyCount=7`、`SetHotkeyText` 七参、`ui_app.h` 的 `UiContext::hotkeyTranslate`、`page_capture.cpp` 快捷键提示同步。新键 `hotkeyTranslate`（默认 `Ctrl+Shift+T`）是新增字段，**不参与**旧的 `hotkeyScheme`（Ctrl+Alt→Ctrl+Shift）代际迁移。

- **源文件必须保存为 UTF-8 编码；MSVC 编译必须带 `/utf-8`**（已在 vcxproj 四个配置中配置）。
  历史教训：UTF-8 无 BOM 的中文源文件在默认代码页 936（GBK）下会产生 C4819/C2143/C2001 等编译错误。
- 链接依赖：`d3d11.lib;dxgi.lib;d3dcompiler.lib;windowsapp.lib;mfplat.lib;mfreadwrite.lib;mfuuid.lib;ole32.lib;windowscodecs.lib;shell32.lib;comctl32.lib;shlwapi.lib;propsys.lib;winhttp.lib;imm32.lib;dwmapi.lib;gdiplus.lib;comdlg32.lib;dbghelp.lib;bcrypt.lib;wtsapi32.lib;crypt32.lib`
  （`crypt32.lib` 供 DPAPI `CryptProtectData`/`CryptUnprotectData` 与 Base64 编解码；`bcrypt.lib` 供 MD5/SHA-256）
  （`propsys.lib` 读设备友好名的 `PropVariant` 接口；`winhttp.lib`
  供 `core/update.cpp` 做 HTTPS；`imm32.lib` 供框选遮罩解绑 IME；
  `dwmapi.lib` 供框选遮罩读 `DWMWA_EXTENDED_FRAME_BOUNDS`/`DWMWA_CLOAKED`）。
- **改 `winhttp` 相关代码时注意**：`winhttp.h` 只声明 Unicode 版函数，
  名字**没有** `W` 后缀（`WinHttpQueryHeaders` 而非 `WinHttpQueryHeadersW`），
  参数是 `LPCWSTR`。取单个响应头（如 `Location`）用 `WINHTTP_QUERY_LOCATION`
  （枚举值 33），**没有** `WINHTTP_QUERY_HEADER` 这个常量，写错会一直取不到值
  从而被误判成「重定向缺少 Location」。
- 中文 UI 字体：加载 `C:\Windows\Fonts\msyh.ttc`（微软雅黑），失败回退默认字体（否则中文显示为豆腐块）。
- H.264 要求宽高为偶数，`Recorder::Init` 内自动向下取偶。
- WGC 回调中的纹理由内部持有，回调外不得长期保存裸指针，需保留自行拷贝。
- **ImGui 手动布局卡片（ChannelsSplit 自绘背景）左右两侧都没有 WindowPadding**：
  卡片不是 child，内容直接画在页面 child（`"content"`，`WindowPadding = CardPad`）里。
  - **左侧**：`Indent(pad)` 修不好「换行后光标退回内容区左缘」的问题——`Indent` 只把光标往右推，
    第 2 行起文字/控件会紧贴卡片左边界（首行因 `SetCursorScreenPos` 显式定位看不出问题，更具迷惑性）。
    修复：内容开头 `Indent(pad)`、结尾 `Unindent(pad)` 配对。
  - **右侧**：`Indent` **完全不管右边界**，而卡片右缘恰好**就是**页面 child 的内容区右缘
    （卡片 `cardW` 取的就是 `GetContentRegionAvail().x`，两者同源）。故任何按
    `GetContentRegionAvail().x` 测宽或右对齐的控件（`ToggleRow` 的开关、
    `SetNextItemWidth(-1.0f)` 的进度条/输入框）在手动布局卡片里会**精确压在卡片描边上**，
    零留白，且与上方 `BeginChild` 卡片的同名控件明显对不齐。
    **必须显式扣掉 `Control::CardPad`**：`ToggleRow` 传第四参 `rightInset`，
    整宽控件写 `-(pad + Control::EdgeInset)`（EdgeInset 另防滚动容器裁剪线削掉描边半像素）。
  - 结论：**新建卡片一律优先用 `PushCardStyle + BeginChild`**，左右 padding 自动生效，
    不要为了「高度随内容自适应」而去写手动布局——那正是右侧留白缺失的来源。
- **ImGui 1.92+ child 样式变化**：`BeginChild` 不传 `ImGuiChildFlags_Borders` 时被视为无边框，
  边框与 WindowPadding 被强制清零，`PushCardStyle` 会整体失效。
- **枚举型配置值只能追加**：档位值会写进 `settings.json`（如 `RecResolution`）。
  在枚举中间插值会让旧配置里的数字指向另一个档位（曾是 720P），新档位一律追加到末尾。
- **界面预估与实际取值必须同源**：录制码率同时用于 `Recorder::Init` 与界面的体积预估，
  统一走 `ResolveRecordBitrateMbps`，不要在两处各写一套推导逻辑。
- **`ImGui::Combo` 参数顺序是 `(label, current, items, count)`**（不是 items 在前）；
  多个 Combo 必须各自 `PushID`，否则 ImGui 按控件 ID 缓存的预览值会串到相邻控件。
  选项超过 3 个用 `ComboRow` 而非 `Segmented`：分段控件会把每项压到不足 60px，中文标签必然截断。
- **WIC 只对部分格式提供编码器**：可写的是 PNG / JPEG / BMP / TIFF / GIF；
  WebP、HEIF、JPEG XL 在系统里只有解码器，`CreateEncoder` 必然失败，故不在格式表内。
  格式表（扩展名/短名/文案/GUID）是唯一数据源，UI 选项与路径后缀都从它派生。
- **WIC 无法设置编码质量，别加 JPEG 质量选项**：SDK 里没有任何 WIC 质量 API/GUID；
  `IWICBitmapEncoder::CreateNewFrame` 拿到的 `IPropertyBag2`（ocidl 版，只有 `Read/Write/…`）
  对 `"WIC/JPEG/Quality"`/`"Quality"` 写入一律返回 `E_NOTIMPL`（0x80004005），
  枚举它的属性再逐个 `Write` 甚至会直接访问冲突。实测 640×400 噪声图：
  PNG 874K / JPEG 219K / BMP 1000K / TIFF 1055K / GIF 344K，JPEG 用的是编码器默认质量。
  要可控质量只能引第三方编码库（如 libjpeg-turbo / stb），当前不引入。
- **多帧动画 GIF 编码（`recorder/gif_export.cpp`，实测验证，勿凭直觉改）**：
  - SourceReader 必须开 `MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING=TRUE`（否则只解封装吐 H.264 码流）
    与 `MF_SOURCE_READER_DISABLE_DXVA=TRUE`（拿系统内存缓冲）；请求 RGB32 用只设 major/subtype 的
    新 `IMFMediaType`（从压缩流类型 `CopyAllItems` 或禁硬件转换均报 `0xC00D36B4`）。
  - **MF RGB32 的第 4 字节是保留位（常为 0），不是不透明 Alpha**：直接喂 `32bppBGRA` 给 WIC
    会因 alpha=0 被当成全透明而写出全黑帧，必须把每个像素第 4 字节强制设为 255。
  - RGB32 正 stride 是 bottom-up，且缓冲高度含宏块 16 对齐填充（如 360→368，垃圾行在高地址尾部）：
    逻辑显示尺寸取首帧解码后的 `MF_MT_MINIMUM_DISPLAY_APERTURE`，只读前 `dispH` 行（顶行偏移
    `(dispH-1)*stride`、向下步长 `-stride`）。首帧 `ReadSample` 的 `flags=0x20`（CURRENTMEDIATYPECHANGED）
    是从压缩流切到解码类型的正常标志，不能当错误拒绝。
  - 循环写 `GUID_MetadataFormatAPE` writer（`Application`=`VT_UI1|VT_VECTOR` 11 字节 `NETSCAPE2.0`，
    `Data`=4 字节 `{0x03,0x01,0,0}`，带子块长度字节）`AddWriter` 到编码器的 `IWICMetadataBlockWriter`；
    帧延迟/Disposal 用 `frame->GetMetadataQueryWriter()` 写 `/grctlext/Delay`(VT_UI2) 与 `/grctlext/Disposal`
    (VT_UI1=1)，不走 IPropertyBag2。延迟钳 `>=2cs`（<20ms 会被浏览器强制改成 100ms），档位用
    10fps(10cs)/12.5fps(8cs)/20fps(5cs) 以严格整除 10ms。
- **`IPropertyBag2` 在 wincodec.h 链里是 ocidl.h 那个版本**（`Read/Write/CountProperties/
  GetPropertyInfo/LoadObject`，参数是 `PROPBAG2`+`VARIANT`），没有 `WriteValue`；
  `PROPVARIANT` 的数值成员是 `fltVal/uiVal/…`（`r4` 是 `VARIANT` 的成员名，不是 PROPVARIANT 的）。
  注意 `AppState::errPopup` 是 **UTF-8 的 `std::string`**，`toast` 才是 `std::wstring`，
  别给 `errPopup` 赋 `Utf8ToWide(...)` 的结果。
- **WASAPI loopback 在播放端无活动时完全不产数据**（`GetNextPacketSize` 恒为 0，
  `Initialize`/`Start` 全部成功但 2 秒 0 个包；同一设备伴随播放提示音时 2 秒 199 个包）。
  因此任何「等两路数据到齐再输出」的策略都会把整条音轨卡死在起点。
- **部分 USB 耳机麦克风返回的 `IAudioCaptureClient::GetBuffer` 的 qpcPos 不随时间推进**
  （实测该设备 qpcPos 恒定，块时间戳间隔显示 0ms）。用它做时间源会让音轨时间轴停在原地，
  表现为「音频只录到开头一瞬」（混音器/编码器都按时间戳推进）。
  现策略：优先用 qpcPos，检测到「增量 < 本块帧时长的一半」即切换为块到达时刻（QPC），并做单调化。
- **混音输出上界必须取各路末尾的交集（min），不能取最大值**：取最大值时相位稍慢的一路会
  永远落在输出游标之前而被整段跳过（实测麦克风被系统声音吞掉）。取交集则要防停摆：
  停摆的一路会拖住输出，故按墙钟剔除「超过 200ms 无新数据」的通道，它恢复送数据时
  `Push` 重置时间原点重新纳入（原点对齐到数据时刻，允许最多 200ms 落后）。
- **剔除判据不能用「输出游标落后量」**：交集推进下游标永不超前，落后量恒为 0，永远剔不掉（死锁）。
  只能用墙钟（最后一次 Push 的时刻）。
- **SDK 里没有 `WaveGetProductName`**（10.0.28000.0 的 um 头全部搜不到）；设备友好名只能读
  `PKEY_Device_FriendlyName`，而本机 `propkey.h` 未导出该键，需按 `devpkey.h` 的定义手写
  `PROPERTYKEY`（fmtid `{a45c254e-df1c-4efd-8020-67d146a850e0}`，pid 14），并链 `propsys.lib`。
- **`IMMDeviceCollection::GetCount` 是 out 参数形式**（`GetCount(UINT*)`），不是属性式 `GetCount()`。
- **极简 JSON 解析器的三个坑（`settings.cpp`，均已实测复现，改前务必先看懂）：**
  1. **键之间的分隔符不能无条件吃掉**。循环里写 `if (!cur.Eat(',')) break;` 时，第一个键之前根本没有逗号，
     光标停在 `"` 上，逗号与 `}` 都吃不到，循环会在读第一个键之前就退出 —— 整个文件**零个键**加载，
     而函数照样 `return true` 并打印"配置已加载"，隐蔽性极强（表现为重启后所有设置回默认值）。
     正确做法是加 `bool needComma`：首键免逗号，之后每轮必须先吃到 `,`。
  2. **`ReadKey` 只吃到冒号为止，判断值类型前必须 `SkipWs()`**。
     `"key": "value"` 里冒号后有空格，`*cur.p == '"'` 判不出来，带引号的字符串会被当标量读取，
     于是所有字符串 key 的分支全部落空；数值类则读到 `"1080"` 这种带引号的串，`atoi` 归 0，
     再被 `FillDefaults` 的兜底值盖住 —— 看起来"能读出一部分配置"，实则全错，极易误判为已修好。
  3. **UTF-8 解码严禁按单字节调用 `MultiByteToWideChar`**。多字节序列被逐个拆开后每次输入都是不完整
     序列，返回 `U+FFFD`，中文全部变成问号（实测 `录制_{date}` → `??????_{date}`）。
     必须先把连续原始字节累积到缓冲，再整批转换。
  结论：这三条属于「编译无错、运行无警、日志正常」型缺陷，**任何配置读写的改动都要拿真实
  `settings.json` 跑一遍黑盒验证**（把字段预设成哨兵值，读不到就是没生效），只靠编译通过会漏。
- **`ID3D11DeviceContext::Map` 会占住 D3D 全局锁**：`Recorder::WriteVideoFrame` 跑在 WGC 帧回调线程，
  原先在持锁状态下做阻塞式 `Map`，等待 GPU 期间 UI 线程的 ImGui 绘制被串行阻塞，录制时界面明显卡顿。
  正确解法是**双暂存错帧回读**（见下一条）：读的永远是上一帧的拷贝，GPU 早已完成，
  普通（阻塞）Map 立即返回，锁占用趋近于零。曾试过的 DO_NOT_WAIT 轮询 + 延迟上下文
  方案已被推翻（下一条，致 TDR），勿回退。
- **录制中途改变显示器分辨率必须中止，不能硬写**：帧纹理尺寸会变但 SinkWriter 已按旧尺寸配置，
  继续写会把新画面裁/补成旧尺寸（拉伸变形），且暂存纹理的惰性重建会退化成「每帧销毁重建数 MB 纹理」。
  现由 `Recorder` 在 `Init` 记下源尺寸基准、`WriteVideoFrame` 入口比对后置 `IsSrcSizeBroken()`，
  主循环轮询该标志走标准两阶段停止流程并弹提示。
- **录制回读管线严禁延迟上下文与 DO_NOT_WAIT 轮询（曾致 TDR，"AMD 硬编干崩"系误诊）**：
  2026-10-03 为解决「回读 Map 占 D3D 全局锁卡 UI」引入的形态——每帧
  `CreateDeferredContext`/`FinishCommandList`/`ExecuteCommandList` 回放 +
  `Map(READ|DO_NOT_WAIT)` 轮询——在本机 AMD RX 9060 XT 驱动上必然触发
  `DXGI_ERROR_DRIVER_INTERNAL_ERROR(0x887A0020)`：录制开始后 150~260ms 设备被移除
  （硬编第 ~22 帧，软编第 ~5 帧），**与硬件/软件编码完全无关**。
  早前"AMDh264Encoder 高码率 TDR"是误诊（当时只见过硬编场景崩溃，且误信
  「延迟上下文从第 1 帧就在跑而崩溃在第 ~22 帧，时序对不上，已排除」的推理——
  驱动内部错误随帧累积，不必然首帧触发）。现形态：拷贝与缩放绘制全部走立即上下文
  （多线程保护下跨线程安全，capture.cpp 每帧同形态已长期稳定）+ **双暂存错帧回读**：
  本帧只拷贝进 `staging[stageNext_]`，读的是上一帧拷进另一个 staging 的数据
  （GPU 已有一帧时间完成），普通阻塞 Map 立即返回——既不占锁卡 UI，
  也不用任何非常规标志。修复后软编/硬编各实测 10s：142/145 帧、0 帧错误、无 TDR。
  判断诱因时注意：错误码出现在 `Map` 上不代表 `Map` 是元凶，它只是第一个撞上死设备的调用点。
- **GPU 设备丢失后做进程内恢复，不再退出程序**：设备一丢所有渲染停摆是既定事实
  （`IsDeviceLostHr()`（`core/util.h`）统一判定；`Graphics::Present` /
  `Recorder::WriteVideoFrame` 首次命中即置位标志只记一次日志；主循环轮询后先走
  标准两阶段停止把手头帧 Finalize 进文件），但随后**在进程内重建设备链即可继续运行**，
  无需退出：ImGui 上下文/字体图集、窗口/托盘/热键都与设备无关。
  恢复顺序（`RecoverFromDeviceLost`，main.cpp）：停 WGC → `ImGui_ImplDX11_Shutdown` →
  清 UI 纹理 → `Recorder::ReleaseDeviceResources()`（暂存/缩放/着色器/采样器全绑定
  旧设备，必须清）→ `Graphics::Shutdown/Init` → `ImGui_ImplDX11_Init` → 重建图标与
  缩略图 SRV → WGC 重启 → 继续。注意 `Graphics::Init` 与 `Recorder::Init` 都会清各自的
  `deviceLost_`；设备丢失期间主循环跳过整段 UI 渲染（ImGui DX11 后端在死设备上
  Map 失败的行为不保证）。恢复失败（重建设备失败）才弹窗退出。
- **`gdiplus.h` 在 `WIN32_LEAN_AND_MEAN` 下必须先 `#include <objidl.h>`**：
  windows.h 被精简后不含 OLE 头，gdiplus 的 `GdiplusMetafile.h`/`GdiplusBitmap.h`
  会因 `IStream` 未声明报出一百多个连带错误（C2065/C2146/C2447），看起来像 GDI+ 本身坏了。
  另外 `Pen::GetColor` 是 **out 参数**形式（`GetColor(Color*)`），
  `Graphics::DrawLine` 传 `LONG` 会在 `INT` / `REAL` 两个重载间报 C2668 不明确，需显式 `(INT)`。
- **任何新的全屏置顶窗口都必须 `ImmAssociateContext(hwnd, nullptr)`**：
  标注窗口加上之前，取焦点会让豆包输入法 `tsf-oime-core.dll` 在 TSF 侧崩掉整个进程
  （事件查看器 `0xc0000005`，程序日志停在窗口显示之后无后续）。框选遮罩早已这么做，
  新窗口漏掉就复现；标注窗口本身不需要文字输入。仅缓解，根治要等输入法侧修。
- **通过 HDC 往 32bpp DIB 上做 GDI/GDI+ 合成后，必须把 alpha 字节强制置 255**：
  这些绘制路径不保证写 alpha，一旦被写成 0，存 PNG 会整张透明，而剪贴板 CF_DIB
  根本不看 alpha —— 表现为「复制正常、保存全透明」，极易误判成 WIC 编码器的问题。
- **模态子窗口的消息循环不能 `PostQuitMessage`**：退出标志一旦留在主线程队列，
  主循环下一次 `GetMessage` 立刻返回 0，整个程序跟着退出。正确做法与框选遮罩一致：
  `WM_DESTROY` 直接 return、循环用 `while (!done) { PeekMessage ... }`、
  只派发 `msg.hwnd == 本窗口` 的消息（否则热键/托盘消息会重入截图流程）。
- **长驻 WGC 会话跨锁屏/显示器拓扑切换后会进入「僵尸黑帧」态（实测 2026-12-30，v2.4.1 修复）**：
  本机装有网易 UU 远程（GameViewer，`private_screen=1` + 虚拟显示适配器）时，远控接入会关物理屏
  （`ScMonitorPower`）、切到 `default_virtual_screen` 并重枚举物理显示器实例（同一物理屏出现多个 PnP `UID`）。
  切回本地后肉眼看到的屏幕正常，但开机时建的那条 WGC 会话仍在持续回调纯黑帧（不是停帧，
  `latestTex_` 被黑帧覆盖，GPU 没丢设备，`running_` 一直为 true；日志因只打首帧而毫无动静）。
  托盘隐藏态 `BeginShot` 原先不等新帧直接吃 `latestTex_`，导致框选整屏纯黑、复制也是黑图。
  **约定**：
  1) 托盘隐藏态截图同样进 `ShotPhase::WaitFrame` 等两帧新画面，不直接拿缓存帧进框选；
  2) 截图前查 `IsItemClosed()` / `LastFrameAgeMs()`；等帧超时（500ms）或抓到纯黑底图（`IsBlackImage` 网格采样）
     走 `RestartPreviewCaptureForRecovery` 重建会话重试（上限 `kShotMaxCaptureRetries`=3），
     重试后仍纯黑必须报错（提示检查远控「隐私屏/黑屏保护」），不能继续弹黑遮罩；
  3) `WM_WTSSESSION_CHANGE`（解锁/远控接入切换，需链 `wtsapi32.lib` + `WTSRegisterSessionNotification`）、
     `WM_DISPLAYCHANGE`、`WM_POWERBROADCAST` 唤醒会置自愈标志，主循环防抖 300ms 且仅在空闲态重建；
  4) 空闲断流看门狗判「5s 无新帧」必须先确认输入桌面为 `Default`（`OpenInputDesktop`），
     锁屏/关屏下 WGC 不出帧属正常；`LastFrameAgeMs()` 在尚未收到首帧时按会话启动时长计，给首帧宽限期；
  5) `item_.Closed` 回调里只置原子标志并记日志，**绝不能反向调 `Close()`/`Stop()`**（同栈死锁）；
     录制/保存中（`g_st.IsBusy()`）严禁重启 `g_cap`（编码器帧源会被掐断）。

## 版本管理与自动更新

### 版本号：单一真源

**`src/core/version.h` 是全仓库唯一需要改版本号的地方**，改一处即同时生效于：

1. exe 资源属性（`Capture.rc` 的 `VS_VERSION_INFO`，`FILEVERSION` 取整数宏、
   `FileVersion`/`ProductVersion` 取字符串宏）
2. 界面左下角显示（`ui_app.cpp` 的 `Update::VersionDisplay()`）
3. 与 GitHub Release `tag_name` 的新旧比较（`update.cpp` 的 `IsNewer`）

不存在第二份需要手工同步的版本号。

**踩坑：RC 预处理器不支持字符串化（`#`）与相邻字面量拼接**，所以
`CAPTURE_VERSION_STR` 只能显式写出，无法由三个整数宏拼出来。
代价是字符串与整数可能脱节，因此 `update.cpp` 顶部有
`static_assert(VersionStrConsistent())` 在编译期校验二者一致——
只改其一时编译直接失败，不会带着两个版本号发出去。

另注：`Capture.rc` 需要 `#pragma code_page(65001)` 才能在字符串表里写中文；
而 RC 预处理器拿不到 `_DEBUG`（`_DEBUG` 不会传给 `rc.exe`），
故 `FILEFLAGS` 一律为 0，Debug/Release 不体现在版本资源里。

### 自动更新链路

`core/update.cpp`，链路为：查 `/releases/latest` → 下载 → 校验 → 替换 → 重启。

**为什么用 `/releases/latest` 而不是 `/releases` 列表**：前者自动排除草稿与
预发布（prerelease），语义恰好等于「正式版」。故测试版必须标 prerelease，
否则正式版用户会被提示去装测试版。

**替换自身复用同一个 exe 的助手模式**（命令行 `--apply-update`），不引入第二个
可执行文件。原理：**运行中的映像不能被覆盖，但可以改名**——助手等旧进程退出后，
先把当前 exe 改名成 `Capture.exe.old`，再把新文件移到位，最后拉起新版本。
`.old` 留给新实例下次启动删除（`CleanupStaleBackup`）；万一新版本起不来，
用户改名回滚即可。

**`--apply-update` 的 `RunApplyHelper()` 必须排在单实例互斥量之前**
（`wWinMain` 最开头）。否则助��这个第二实例会被互斥量判定成「已有实例」直接退出，
永远等不到该做的换文件动作。

**重启带 `--updated` 标记**，新实例据此**重试等待互斥量**（最多 10s）：
旧进程刚退出时内核尚未释放互斥量，不重试就会被秒退，用户看到的是
「程序自己关掉了且再也不出现」。

**助手也是本进程的孩子**，主进程退出后仍会继续运行，不受影响。

### 安全性边界（务必如实告知用户）

exe **没有 Authenticode 签名**，可信度只有一层：

1. WinHTTP 的 HTTPS 证书链校验（默认开启；代码里**不得**设置
   `WINHTTP_OPTION_SECURITY_FLAGS` 的 `IGNORE_*` 标志），并显式要求 TLS 1.2+
   （下载完整性只核对 Release 元数据里的 size，不做哈希）

这层挡得住传输截断，**挡不住文件被替换、CA 被攻破或本机被装根证书**。
给 `core/update.cpp` 加 `WinVerifyTrust` 验签才真正闭环，见 `docs/RELEASING.md`
的「后续」一节。**在签名之前，对外不要宣称更新包「已验证来源可信」。**

### 产物命名是硬性约定

`Capture-x64.exe` / `Capture-win32.exe`（固定名，不带版本号）。
名字对不上，用户点检查更新会得到「无法解析 GitHub 返回的发布信息」。
固定名的原因：带版本号会导致手动下载后堆出一堆旧文件，
桌面快捷方式也会因文件名变化而失效（自动更新是原地覆盖，不受影响）。
详见 `docs/RELEASING.md`。

### 其他约定

- **GitHub 未认证接口限流是每 IP 每小时 60 次**。公司/校园/云主机 NAT 出口
  容易和别人共用这个额度，用满就是 403。故 `HttpGet` 对 401/403/404/429
  分别给了可执行的中文文案，而不是干巴巴的「HTTP 403」。
- **启动自动检查最短间隔 24 小时**（`updateAutoCheck` / `updateLastCheck` /
  `updateSkipTag` 三个键落盘在 `settings.json`），避免频繁触发限流与打扰用户。
- **`update.cpp` 的极简 JSON 取值器**只做「按 key 取字符串/整数」，
  `assets` 数组靠花括号配平切分（产物名与直链里不含花括号）。
  解析失败时会把响应开头 2KB 打进日志——GitHub 改了字段格式能立刻看出来。
- **录制/保存期间更新按钮一律禁用**：换文件必须等程序完全空闲，
  否则助手要等主进程退出、而主进程此时还在等 `Finalize`，用户看到的是「点了没反应」。

## 构建与运行

- 用 Visual Studio 打开 `Capture.slnx`（或 msbuild `Capture.vcxproj`），选 x64 配置编译。
- 输出为 Win32 GUI 程序（`wWinMain`），运行后主显示器预览常开，默认输出路径为 `桌面\录制_yyyyMMdd_HHmmss.mp4`。

### 本机工具链位置（不在 PATH，也不在默认安装路径）

Visual Studio 装在 **D 盘**，所以 `where msbuild` / `where cl` 一律找不到，
`C:\Program Files*\Microsoft Visual Studio` 下只有 Installer（没有 C++ 工具链）。
实际可用路径：

| 用途 | 路径 |
| --- | --- |
| MSBuild（命令行编译首选，amd64） | `D:\Software\Microsoft Visual Studio\18\Community\MSBuild\Current\Bin\amd64\MSBuild.exe` |
| 环境初始化脚本 | `D:\Software\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat` |
| `cl.exe`（v145 工具集） | `D:\Software\Microsoft Visual Studio\18\Community\VC\Tools\MSVC\14.51.36231\bin\Hostx64\x64\cl.exe` |
| Windows SDK 头文件（核对 API 用） | `C:\Program Files (x86)\Windows Kits\10\Include\10.0.26100.0` |

命令行编译（工作目录为仓库根）：

```powershell
& 'D:\Software\Microsoft Visual Studio\18\Community\MSBuild\Current\Bin\amd64\MSBuild.exe' `
  Capture.vcxproj /p:Configuration=Release /p:Platform=x64 /v:minimal /nologo
```

要点：

- **`v145` 工具集只存在于 MSBuild 侧目录 `MSBuild\Microsoft\VC\`（那里有 v150/v160/v170/v180，没有 v145）；
  MSVC 编译器本体在 `VC\Tools\MSVC\14.51.36231`（另有旧版 14.29.30133）。两者版本号不对应，
  不要按 `VC\Tools\MSVC\` 下的数字去拼工具集名。**
- 工程里 `WindowsTargetPlatformVersion` 写的是 `10.0`（跟随最新已装 SDK），
  本机实装 10.0.26100.0 与 10.0.28000.0。
- 想直接调 `cl.exe` 必须先跑 `vcvars64.bat`，否则 `INCLUDE`/`LIB` 为空、WinRT 与 WIC 头都找不到。

## 截屏链路（区域 / 全屏合一）

- 单一入口（按钮或热键）→ `BeginShot`：主窗口可见时先 `SW_HIDE`，统一进 `WaitFrame` 等 WGC 送来
  2 帧新画面（托盘隐藏态同样等新鲜帧；500ms 超时或纯黑底图自动重建会话重试，上限 3 次，仍失败明确报错），
  确保冻结帧来自当前健康会话且不含本程序窗口。
- `RunSnipping` 建 `WS_POPUP | WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_LAYERED` 遮罩窗口覆盖主显示器，
  底图为冻结帧；`UpdateLayeredWindow(ULW_OPAQUE)` 推画面，故无需关心 GDI 写出的 alpha 字节。
- 渲染分三层 DIB：帧原图（只填一次）→ 压暗图（初始化时逐通道乘 0.42）→ 合成图
  （每次重绘只在压暗底上还原选区，鼠标移动时无逐像素运算）。
- 交互（`windowPick=true`，截屏）：鼠标移动时用 `EnumWindows` 按 Z 序取光标下最上层顶层窗口
  （跳过本进程窗口、不可见/最小化、`WS_EX_TRANSPARENT`、DWM cloaked、桌面 `Progman`/`WorkerW`），
  可见边界取 `DWMWA_EXTENDED_FRAME_BOUNDS`（`GetWindowRect` 含约 7px 透明阴影外扩），
  在高亮窗口上单击（位移 ≤6px）即截该窗口；Ctrl+单击始终截整屏，桌面空白处单击也截整屏；
  按住左键拖动超过阈值即隐藏高亮、转为普通区域框选（锚点仍是最初按下的位置）。
  松开时的最终位移仍 ≤6px 一律按单击处理（拖出去又拖回来不会退化成窄条）。
  `windowPick=false`（区域录制）保持原行为：单击=整屏、拖拽=选区。Esc / 右键取消。
  遮罩的消息循环只分发遮罩窗口自身的消息，避免热键/托盘消息重入（WM_QUIT 必须放行）。

### 标注编辑（`annotate.cpp`）

- `DoShot` 的顺序：`RunSnipping` →（若用户点了「标注」则内部已跑过 `RunAnnotator`，
  结果在 `sel.edited`）→ 按 `sel.action` 输出。标注**在框选模态内部**启动，
  不是 `DoShot` 里另开一段：遮罩先 `SW_HIDE`、跑编辑器、把标注图写回帧 DIB、
  `RebuildDim` 重建压暗层、`SW_SHOW` 回来继续显示操作栏。这样用户画完还能
  接着选复制 / 保存 / 另存为，且能反复进标注（第二次以 `sel.edited` 为底）。
  主窗口的 `RestoreWindowAfterShot` 仍在整次框选结束后调用，否则会先闪一下主界面。
- 标注窗口是独立的全屏 `WS_POPUP | WS_EX_TOPMOST | WS_EX_TOOLWINDOW` 普通窗口（非分层窗口），
  **四层 DIB**：`hdcSrc` 原图 → `hdcBase` 原图 + 已提交图形（图像坐标）→
  `hdcStill` 整屏静态层（深色底 + 缩放后的 base + 图片描边）→
  `hdcScreen` 最终显示层（still + 拖拽预览 + 工具栏 + 提示）。
- **拖动预览必须是脏区增量，不能整图重合成**（第一版就是这么写的，实测卡到一帧一帧）：
  每次鼠标移动把 2560×1440 的 base 全图 Blt 一遍、再做一次整屏 HALFTONE 缩放、
  `WM_PAINT` 里再贴一次全屏，单帧 25~40ms。现形态：只恢复"上一帧预览占用的矩形"
  （`previewDirty` ∪ 新脏区，从 `hdcStill` 拷回），用世界变换把预览直接画到 `hdcScreen`，
  `WM_PAINT` 只贴 `ps.rcPaint`。实测长箭头 0.33ms/帧（600×500 图）、0.86ms/帧（2560×1440 全屏）。
- 预览用 `Graphics::TranslateTransform + ScaleTransform` 画在显示层，坐标仍是图像坐标、
  线宽随 `scale` 缩放，因此与最终烧进输出的样子一致；**不需要再维护一层图像尺寸的合成图**。
- 提交单个图形时只把该图形的图像包围盒区域刷进 `hdcStill`（`UpdateStillRegion`）；
  只有撤销/重做/清空才整图重建（它们可能改动任意位置）。
- 悬停工具栏只重画面板区域（`ComposeChrome`），不能走 `ComposeAll`（那会整屏 Blt）。
- 鼠标消息比 `WM_PAINT` 优先投递，预览后不 `UpdateWindow` 的话画面会肉眼可见地滞后一截。
- 坐标全部是**图像像素**，缩放只发生在 base → still 那一跳；
  `ClientToImage` 负责把客户区坐标除 `scale` 并夹在图片内，输出尺寸因此恒等于输入。
- 线宽按**屏幕显示像素**定义，落到图像时除以 `scale`：大图缩小显示时输出线相应变粗，
  保证 100% 查看时与编辑时观感一致。高亮笔固定 alpha=90 且宽度至少 14px。
- 历史用**完整快照**（`snaps` 存 `vector<Op>`），撤销/重做/清空共用一套状态，
  上限 20 步；超出时丢最旧快照（图形仍在图上，只是不能再撤到那一步）。
- **画完的图形必须能再调整**（`selOp` / `BeginSelDrag` / `CommitSelDrag`）：
  - 选中态**不属于静态层**，画在 `hdcScreen` 上，`selDirty` 记录它上次占用的矩形。
    任何走 `ComposeAll` / `ComposeChrome` 的重绘之后都必须补一次 `DrawSelection`，
    否则悬停一下工具栏虚线框就没了（`ComposeChrome` 只重画面板区域，最容易漏）。
  - 拖动已有图形时**不能每帧整图重建**：按下时把该图形从 base 摘掉（`RebuildBaseSkipping`）
    并重刷一次 still，之后只走 `UpdatePreviewOp` + `RefreshSelection` 的脏区增量，
    松手才写回 `ops` 并整屏重贴一次。顺序必须是「先重画选中框，再画图形预览」，
    反过来会被选中框的"恢复旧区域"擦掉预览。
  - `BeginSelDrag` 里要 `SetRectEmpty(&selDirty)`：整屏重贴已经把旧选中框抹掉了，
    留着它会让 `RefreshSelection` 去"恢复"一块不该恢复的区域。
  - 拖动结束要单独推一格历史（`snaps` + `snapIdx`），**不能调 `PushSnapshot`**
    ——它会再整图重建一遍 base/still，白扔几十毫秒。同理 `ApplyStyleToSelection`
    之后要按原下标恢复 `selOp`（`PushSnapshot` 在历史超限时会把它清掉）。
  - 文字的实际排版尺寸存在 `Op::boxW/boxH`（`UpdateOpMetrics` 用 GDI+ `MeasureString` 量）。
    选中框、命中测试、脏区都靠它贴合文字本身；按字数估算对中文/大写明显偏窄。
  - **双击进编辑需要 `CS_DBLCLKS`**（窗口类已加），否则永远收不到 `WM_LBUTTONDBLCLK`。
  - Esc 的语义统一为「有选中先取消选中，没有才取消整次标注」——
    `WM_KEYDOWN` 与 50ms 兜底定时器两处都要这么判，只改一处会出现
    「按 Esc 想取消选中却把整张图的标注全丢了」。

## 变更记录（只记功能级变更，小修不记）

- 2027-01-01 区域截图翻译（云端 API 用户自配 Key）+ 快捷操作栏图标化 + OCR 可选识别语言
  （Release|x64 与 Release|Win32 全量构建通过；黑盒/集成测试 41 项 + 本地 mock HTTP 全链路 +
  实机 GUI 热键/真 OCR+mock 翻译/原文译文切换/11 图标绘制/Tooltip/分享子面板冒烟全过）：
  - **新模块**：`src/translate/translate.h/.cpp` + `json_min.h`（4 后端：智谱 `glm-4.7-flash` 默认推荐、
    百度（区分标准/高级版）、小牛 v2（每日 20 万字免费，`authStr` MD5）、自定义 OpenAI 兼容含本地 Ollama）。
    分段按换行优先、超长硬切不拆代理对，串行限速请求，限流最多退避 1.6s 重试一次。
  - **设置页**：「截图翻译」卡片（`PushCardStyle + BeginChild(ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY)`），
    服务商下拉 + 右侧「?」弹模态申请指南（含对应官网、免费政策、分步申请教程、「打开申请网站」「复制网址」按钮）；
    各服务商独立凭据框（Key 密码遮罩可切显示，DPAPI 加密落盘，各自独立保存）、目标语言与 OCR 识别语言下拉、
    月度本机用量估算与软上限（千字符，0 不限）、「测试翻译」按钮（测输入框当前内容并顺手保存）。
  - **图标操作栏**：主栏 11 个 36x36 图标按钮（新增 `BarTranslate`/`SnipAction::Translate` 均追加在枚举末尾），
    100% DPI 总宽 466px（原文字栏 ~666px，新增「翻译」文字按钮后本将达 ~730px）；「分享」子面板改微信/QQ 图标按钮；
    打码小工具栏与标注编辑器按钮保持原样未动。
  - **OCR 与结果窗**：`StartOcr` 增加 `langTag`（空=原默认中文优先逻辑，修复写死中文引擎导致英文/日文识别差的问题），
    抽出 `OcrRecognizeBlocking` 供翻译线程直接同步调用；结果窗重构为按 HWND 独立状态，OCR 窗与翻译窗互不覆盖。
  - **热键**：新增 `hotkeyTranslate`（默认 `Ctrl+Shift+T`），`HotkeyManager` N 6→7，`HK_TRANSLATE_ID=7`；
    截屏页新增「截图翻译」入口按钮。热键入口松手即自动翻译，普通截图在操作栏点「翻译」图标翻译调整后的选区。
  - **配置新增键**：`translateProvider`（默认 0=智谱）、`translateTargetLang`（`zh-Hans` 等字符串）、`ocrLangTag`、
    `transBaiduAdvanced`、`transZhipuKeyEnc`/`transBaiduKeyEnc`/`transNiuKeyEnc`/`transCustomKeyEnc`（均为 DPAPI Base64 密文）、
    `transZhipuModel`/`transBaiduAppId`/`transNiuAppId`/`transCustomUrl`/`transCustomModel`、`transUsageMonth`/
    `transUsageChars`/`transMonthlyLimitK`、`hotkeyTranslate`。全部经真实 `settings.cpp` 哨兵值往返 + 无明文检查 +
    老配置升级 + 越界回落黑盒实测通过。

- 2026-12-28 MP4 导出动态 GIF（v2.4.0）：新增 `src/recorder/gif_export.h/.cpp`（MF SourceReader
  解码 + WIC 多帧 GIF 编码，纯系统组件无 ffmpeg 依赖，无限循环），录屏页新增「导出 GIF 动图」
  参数区（`gifFpsPreset`/`gifWidth`/`gifMaxSeconds`）与进度/取消 UI，最近录制支持一键「转 GIF」

- 2026-12-19 悬浮控制条排除出捕获 + 鼠标指针开关上移（v2.3.0；Release/Debug × x64/Win32
  全量 Rebuild 通过）：
  - **悬浮控制条被录进视频**：控制条是独立置顶分层窗口，WGC 整屏捕获会把它一起录进去。
    创建窗口后调用 `SetWindowDisplayAffinity(hwnd, WDA_EXCLUDEFROMCAPTURE)`（Win10 2004+，
    与长截屏进度窗同策略），屏幕可见但不进录屏/预览/截屏；旧系统调用失败仅记 WARN。
  - **「画面包含鼠标指针」开关**：功能早已存在（`includeCursor`，经
    `ScreenCapture::SetCursorCapture` 实时刷 WGC 会话），此前埋在录屏页「音频与画面」
    分组底部；现移到右栏顶部「画面来源」下方并补状态提示，避免用户以为没有该开关。

- 2026-12-14 长截屏（滚动截图）（Release|x64 全量 Rebuild 通过；
  拼接核心黑盒 31 项 + CLI 端到端 + 可滚动窗口 4520 行逐像素比对全过）：
  - **功能**：框选一个区域后自动逐屏滚动，把内容拼成一整张长图（网页、长聊天记录、
    长文档）。三个入口：全局热键 `Ctrl+Shift+L`、框选操作栏的「长截屏」按钮、
    截屏页的「长截屏」按钮；CLI 加 `--longshot`（与 `--shot`/`--record` 三选一）。
    结果仍走原有截图管线（复制 / 保存 / 另存为 / 文字识别 / 分享 / 贴图）。
  - **新模块**：`screenshot/longshot.h/.cpp`（引擎，含进度小窗与捕获会话）+
    `screenshot/longshot_stitch.h/.cpp`（纯算法拼接核心，无 Win32 依赖，
    可脱离 GUI 直接黑盒验证——这次正是靠它把位移检测的三个缺陷测出来的）。
  - **用「显示器捕获 + 裁剪」而不是窗口捕获**：选区可以跨多个窗口，也可能只框住
    窗口的一部分，窗口捕获拿不到选区外的像素。进度小窗放选区外 +
    `SetWindowDisplayAffinity(WDA_EXCLUDEFROMCAPTURE)` 双保险，不会被拍进结果。
  - **位移检测必须从比较的「两侧」都排除固定行**：页头/页脚/悬浮工具条在滚动时
    像素不变。若只跳过 `prev[i] == cur[i]` 的 i 侧、不跳过 `cur[i+d]` 侧，
    位移 d 把某个固定行挪进比较窗口时那几行会系统性失配。实测 240 行视口 +
    底部 40 行固定页脚、真实位移 150 只能拿到 0.56 分，被判「不可靠」，
    长截屏永远只出单屏。改为先把「同位置不变」的行整体标记为 `fixedRow`，
    比较时两侧任一命中就跳过，得分立刻恢复到 1.0。
  - **行签名而不是全图 SAD**：1440p 一帧 8MB，对每个候选位移做全图 SAD 是
    O(W·H²)，跑不动。按行算 64 位 FNV 签名，再找「签名相等的最长连续行段」，
    复杂度降到 O(H²) 次整数比较。
  - **不能拿「帧序号多久没变」判画面静止**：WGC 在画面内容不变时也会持续送帧
    （实测静态桌面下帧序号一直在涨），按序号判每次都要撞满超时——80 次滚动就是
    80 × 1.2s ≈ 100 秒（实测正是 102 秒）。改为「连续两次抓到的像素完全一致」
    才算静止：内容驱动，与送帧节奏无关。同一次任务从 **102 秒降到 3.3 秒**，
    拼出的高度还从 1280 行涨到 4520 行（之前超时导致大量帧被当成「没动」）。
  - **滚轮步长必须「从小往大」自适应，不能从估算值往下减**：一格滚轮的行数因应用
    而异（文本控件 3 行、浏览器约 100 行、部分应用整屏），无法预知。
    曾经按「3 行/格」估算初始步长，对浏览器会**高估 30 倍以上**（800px 视口算出
    192 格，撞 `kMaxNotches=60`），必然滚过头，然后要减半 7 次才降到 1 格——
    期间一直丢帧，实测直接失败（`--longshot` 对 100 行/格的可滚动窗口返回 exit=3）。
    现形态：**从 1 格起步**，每次成功追加后用实测值反推
    `每格行数 = 追加行数 / 本次格数`，再按 `目标位移 / 每格行数` 定下一轮格数。
    文本控件 1→60 格、浏览器 1→8 格，都在两三轮内收敛。多花的只是开头一两次捕获，
    换来的是「不猜应用类型」。
  - **回滚必须逐格退到基准帧，且探针不能用 `Advance`**：发现滚过头后，
    「只退 1 格」会让画面停在基准下方 N-1 格，下一轮必然再判不可靠（死循环）；
    「按 N 格盲退」又可能退过头（滚动量非线性，应用会吸附/加速）。故逐格退、
    每退一格抓帧比对，直到与基准帧逐像素全等（`LongShotStitcher::MatchesBase`）。
    **`MatchesBase` 是只读的，不能拿 `Advance` 当探针**——`Advance` 会追加行并
    改写基准帧，试探途中一次误判就把垃圾行写进结果、把基准带偏。
    也**不要引入「重新对齐基准」的机制**：基准帧的底边必须与结果图底边重合，
    强行把基准挪到别处会让后续拼接产生重复行或缺口。
  - **「没滚动」和「滚到底」必须分开报**：一行都没拼上时，CLI 必须返回失败
    （否则脚本拿到一张普通截图当成成功），GUI 要提示切手动。只有已经拼到内容
    之后再滚不动才算「到底了，正常结束」。
    **所有放弃分支都要按这个口径判**：`Unreliable` 分支里「反复取不到可靠位移」
    曾经只 `stopLoop = true`，随后因 `addedH == 0` 设了 err 却仍 `return true`，
    CLI 于是输出一张单屏图 + 退出码 0。凡「一行都没拼上」的收尾都必须 `return false`。
  - **长图必须降采样才能建 SRV**：D3D11 纹理单边上限 16384，而长截屏很容易
    超（800×30000）。新增 `MakeThumbnail`（盒式平均，双线性会把文字抹成灰雾）
    降到 4096 以内再 `CreateMemorySRV`；`g_st.lastShot` 仍存原图供「再次复制」/
    文字识别用。不降采样时界面上「上次截图」是一片空白，且没有任何报错。
  - **静态区填充三模式**（`LongShotFill`，配置键 `longShotFill`）：边缘延展
    （取上方同列像素，多行连续填充自然级联）/ 纯色（该列出现最多的颜色）/
    留白。判定按行 + 按列双向做：固定行（页头页脚）与固定列（侧栏）都要填掉，
    否则每滚一屏就会把页脚再抄一遍。
  - **同一台显示器不允许两个 WGC 会话同时拍**：CLI 里先取首帧再 `Stop()`，
    把屏幕让给引擎；GUI 侧进长截屏前也要先停预览会话。两个会话并存时后开的
    那个拿不到帧，表现为「一直等首帧」。
  - **配置新增两键**：`hotkeyLongShot`（默认 `Ctrl+Shift+L`）/ `longShotFill`
    （0/1/2，越界按 `ClampInt` 语义回落默认 0）。`HotkeyManager` 的 `N` 从 5
    改到 6，`kHotkeyCount`/`g_hkEdit`/`SetHotkeyText` 同步扩一档。
    黑盒实测（链接真实 `settings.cpp`）：默认值、越界回落、空热键回填、
    哨兵值往返（`Ctrl+Alt+F9`/`Win+Alt+L` + 填充 1/2）共 8 项全过。
  - **`RunSnipping` 新增三个参数**：`device`（长截屏要重开捕获会话）、
    `longShotFill`、`autoLongShot`（热键入口：选区一确认就直接进长截屏，
    不必再点操作栏）。`SnipSelection` 新增 `screenPx`（选区在虚拟屏坐标系里的
    矩形——`px` 只是相对帧的偏移，换算不出屏幕位置）与 `targetWnd`。
  - **长截屏结果绝不能写回帧缓冲**：长图高度与选区不同，只能走 `edited` +
    `annotated = true` 这条输出路径（与多屏跨屏选区同一套机制）。

- 2026-12-14 截图提示清理 / 标注图形可再调整 / 默认快捷键改 Ctrl+Shift
  （Release|x64 构建通过；标注三条链路 + 框选遮罩 + 配置迁移共 6 组实机冒烟全过）：
  - **移除全部顶部提示条**：`snipping.cpp` 的 `kHintText` / `kHintTextLegacy` /
    `kHintTextConfirm` / `kHintTextAdjust` / `kHintTextMosaic` / `kHintTextLocked`
    六条文案与 `kHintTop` 一并删除，`Compose` 不再调 `DrawTextBox` 画提示；
    `annotate.cpp` 的 `kHint` / `kHintPx` / `DrawHint` / `Ctx::hintRect` / `hFontSmall`
    也全部删除，图片显示区顶部改为直接 `top = margin`。
    **代价**：锁定态与打码模式失去了「怎么退出/怎么解锁」的文案，只剩手柄消失 +
    操作栏按钮本身表达；键位说明转移到设置页热键表与 README。
  - **标注图形可再调整**（新增 `AnnotateSelect` 工具 + `selOp` 选中模型）：
    详见上文「画完的图形必须能再调整」。要点是选中态画在显示层、拖动走脏区增量、
    `Op` 新增 `boxW/boxH`（GDI+ `MeasureString` 量的真实排版尺寸）替代按字数估算。
    工具栏因此变成 9 工具 + 撤销/重做/清空/删除 + 取消/完成，`LayoutUI` 增加了
    「一行放不下就换行」的分支（按钮最小宽 46、内边距 8，`kToolPad`）。
  - **默认快捷键 `Ctrl+Alt+*` → `Ctrl+Shift+*`**：`Settings` 默认值与 `FillDefaults`
    同步改；`hotkey.cpp` 的注册回退顺序改为 `Win+Shift` → `Ctrl+Shift` → `Alt+Shift`。
    **配置迁移必须一次性**：新增 `hotkeyScheme`（成员默认 0 = 未迁移，当前 2），
    `FillDefaults` 开头调 `MigrateHotkeys`。三个坑都实测过：
    1) `hotkeyScheme` 的成员默认值**必须写 0**。写成 2 会让「旧配置里没有这个键」
       被当成「已迁移过」，`Ctrl+Alt` 那套默认值永远搬不过来；
    2) 迁移要在 `FillDefaults` 的补默认值**之前**跑，否则空字段先被填成新默认值，
       迁移就再也看不出「这项原来是老默认值」；
    3) 靠 `_wcsicmp` 逐项比对旧默认值，只搬「还停留在旧默认值」的项，
       用户手工改过的组合必须保留。
    黑盒实测（链接真实 `settings.cpp`）：老配置迁移、自定义 `Ctrl+Shift+X` 保留、
    全新配置生成、已迁移后手动改回 `Ctrl+Alt+S` 不被再次覆盖，四项全过。

- 2026-12-06 全量审查修复批次（25 文件；Release|x64 全量 Rebuild 通过 +
  截图/录制/CLI 三条链路实机冒烟）：
  - **设备丢失恢复死循环（最高优先级）**：`Recorder::ReleaseDeviceResources` 原先
    只清纹理/着色器，**没有清 `deviceLost_`**；而 `deviceLost_` 仅由 `Recorder::Init`
    清零，恢复路径（`RecoverFromDeviceLost`）根本不调 `Init`。结果主循环下一轮
    又命中 `IsDeviceLost()`，无限「弹窗→重建设备→弹窗」。
    **约定**：凡「恢复路径不重新 Init」的资源标志，必须在 `ReleaseDeviceResources`
    里一并清（现含 `deviceLost_` / `srcSizeBroken_` / `brokenW_/brokenH_`）。
    AGENTS.md 旧文里「Init 会清标志」这句话只在「重新录制」时成立，别拿它当恢复路径的依据。
  - **WGC 帧池不会随内容变大重建**：`OnFrameArrived` 里 `contentW > srcDesc.Width`
    时静默 `return`。窗口最大化 / 切高分辨率 / 旋转屏幕后每帧都被丢，而
    `latestTex_` 保持旧尺寸 → `Recorder` 的尺寸守卫永远不触发 → 用户拿到一段
    「画面卡死」的视频且无任何提示。现按 `item_.Size()` `framePool_.Recreate`
    （注意 `Recreate` 需要重新 `CreateDirect3D11DeviceFromDXGIDevice`，
    且该文件的智能指针是 winrt 的 `com_ptr`，不是 WRL 的 `ComPtr`）。
  - **框选底图必须按「真实捕获来源」摆放**：`RunSnipping` 原先无条件用
    `MonitorFromPoint({0,0}, PRIMARY)` 的矩形铺冻结帧。捕获源可以是
    `captureMonitorDevice` 指定的任意显示器（副屏在主屏左/上方时 `vx != mon.left`），
    也可以是一个窗口（那时帧尺寸与主屏无关，会被拉伸铺满主屏）。
    现 `ScreenCapture::SourceRect()` 记录来源矩形（显示器 `rcMonitor` /
    窗口 `DWMWA_EXTENDED_FRAME_BOUNDS`），`RunSnipping` 新增 `srcRect` 参数按它摆放，
    并把遮罩扩到「虚拟屏 ∪ 来源矩形」（窗口跨屏/负坐标时不至于框不到）。
    **新增窗口类置顶窗口时，凡是「按坐标贴图」的地方都要问一句「这个坐标相对谁」**。
  - **`c.full` 漏清**：确认态下在选区外拖出新选区（`pendingReselect` →
    `dragging` 转换处）没清 `full`。上一次单击得到的是整屏，于是返回时仍按整屏
    处理 —— 区域录制静默退化为整屏。`FinishSelection` 的 `tiny` 分支与
    `ResizeSelection` 都会设 `full`，唯独这条路径漏了。
  - **音量增益只在混音器里生效（功能缺陷）**：`sysVolume/micVolume` 原先仅在
    `AudioMixer::Configure` 里被应用。单路直通（`SysDirect`/`MicDirect`）与
    双音轨（`Dual`）两条路径根本不经过混音器，于是「只开一路」或「开双音轨」时
    音量滑块完全没作用，录出来恒为原音量。现新增 `ApplyPcmGain`（audio.h，
    int16 饱和钳位）在直通/双轨路径就地应用；混音路径仍交给混音器（不要重复乘）。
    CLI 侧用 `g_sysGain/g_micGain` 原子量传同一份系数。
  - **音频采集线程静默退出**：`GetBuffer` 失败（设备拔出 / 驱动重置 / 被独占）
    原先直接 `return`，`running_` 仍为 true、UI 一切正常，用户事后才发现
    「录到一半没声音」。现置 `failed_`，`AudioCapture::HasFailed()` 供主循环/CLI 轮询提示。
    另补 `Start()` 的两处收尾：`client_->Start()` 失败时释放已挂上的设备句柄；
    `std::thread` 构造失败（资源耗尽）时停 client 再返回 false（原先会抛异常穿出去）。
  - **截图保存的「线程忙」被当成「创建失败」**：`BeginShotSave` 原先在上一张还在
    写盘时 `return false`，调用方据此退回**同步**保存 —— 于是 UI 在那十几秒里
    完全冻住，正是异步化要消灭的问题。现改为排队（`ShotSaveJob::pending*`），
    由 `PollShotSave` 在上一张收尾后接手。
    **`FinishShotSave(bool wait)` 的 `wait` 语义必须保住**：主循环每帧调的是
    `wait=false`（只认 `done`，绝不 join），只有「受理新任务」才允许 `wait=true`。
    本次修复过程中一度把 `done` 判据删掉，导致每帧都 join，等于把异步化改回同步。
  - **模态窗口不得因外部销毁而卡死循环**：`WM_DESTROY` 里必须置 `done`。
    Alt+F4 走 `WM_CLOSE → DestroyWindow`，原先 `c.done` 仍为 false 而定时器随之消失，
    循环永久卡在 `WaitMessage()`（主窗口已 `SW_HIDE`，只能杀进程）。
    标注窗口另加 `WM_CLOSE → Cancel`。
  - **标注撤销/重做不能复用 `PushSnapshot`**：后者会 `resize(snapIdx+1)` 截断重做分支
    再 `push_back` 当前状态，撤销后仍停在同一步 → 「只能退一步、重做永远无效」。
    新增 `RestoreSnapshot`（只恢复 `ops` + 重建三层）。
  - **输入态按 Esc 只应丢文字**：`WM_KEYDOWN` 的处理必然早于 50ms 兜底 tick，
    故输入态 Esc 分支要顺手 `escDown = true`；否则 tick 看到「Esc 仍按着且是新按下」
    就会 `Cancel` 整次标注。
  - **`WM_CAPTURECHANGED` 要判状态**：本窗口自己在落笔结束/点按钮后会 `ReleaseCapture`，
    系统同步派发该消息且 `lParam == NULL`。不判 `drawing/pressed` 就会每次松手都做
    一遍全屏重合成 + 全量上传（4K 多屏数十毫秒）。
  - **客户区被 `HTCAPTION` 接管的窗口收到的是 `WM_NCRBUTTONUP`**，不是
    `WM_RBUTTONUP`；贴图的「右键关闭」此前因此是死代码。
  - **自启动自愈不得覆盖用户的关闭动作**：原先只看 `cfg.autoStart`，注册表值被
    用户/任务管理器删掉后下次启动又写回去。现用 `AutostartValueExists()` 区分
    「值被删（尊重）」与「值还在但 exe 搬家（自愈重写）」，并把配置意愿同步关闭。
  - **托盘**：补 `TaskbarCreated` 广播处理（资源管理器重启后图标不再凭空消失）；
    `Update()` 在 tip/图标都没变时直接返回（原先每 500ms 一次跨进程 NIM_MODIFY）；
    `OnMessage` 的主动投递判定排除鼠标事件（NOTIFYICON_VERSION_4 下 `wParam`
    是图标 x 坐标，小整数会与 `TrayAction` 撞值）。
  - **更新链路**：`Apply()` 拉起助手前按 `verifiedSha256` **再复验一次**（Ready 态
    可停留任意久，临时目录文件可能被替换）；`--pid` 缺失/非法直接拒绝执行；
    下载落盘改为 `fflush + _commit + fclose` 三步检查（`res.bytes` 统计的是 stdio
    缓冲字节，磁盘满时会在 fclose 刷盘阶段丢尾）；「忽略此版本」立即落盘。
  - **截图写盘**改「同目录临时文件 + `MoveFileEx` 替换」：`CREATE_ALWAYS` 会在
    写失败时把用户原文件截成 0 字节。剪贴板 `OpenClipboard` 补短暂重试。
  - **命令行**：`--duration/--fps/--region` 改严格整数解析。`_wtoi` 解析失败返回 0，
    而 `--duration 0` 的语义是「一直录到 Ctrl+C」——脚本里一个笔误就是永不停止的录制。
  - **实时标注**：停止录制时 `LiveAnnotHide()`（全屏置顶且拦截鼠标，不收起会挡住
    主界面/弹窗，而热键在非录制态又会拒绝关闭）；热键改为「可见即可关」；
    笔画数上限 256（超出丢最旧并重建）；画笔单点提交时按「所有点重合」画圆点
    （否则零长度线段在 GDI+ 不保证出图，落点会消失）。
  - **性能/健壮性**：悬浮条拖到副屏后按「条所在显示器」夹取（原先按主屏矩形夹，
    会把它拉回主屏边缘）；拖动过程本身也夹取（原先可整条拖出屏外且本次录制内拖不回来）；
    空闲预览不再显示开机时长作为计时，且预览态不看 `showOverlayBar`（文案已承诺）；
    打码撤销缓冲与多屏虚拟屏底图加分配上限/异常兜底（此时主窗口已隐藏，闪退无提示）；
    崩溃处理器改用 `TerminateProcess`（`ExitProcess` 会跑 atexit/DLL 析构，崩溃时刻可能等坏锁）；
    孤立 `crash_*.txt` 纳入轮转；`bitrateMbps` 手改成 1~4 时按「自动」处理；
    `shotDir` 不再被 `FillDefaults` 固化成 `saveDir`（否则「跟随录屏目录」变成一次性快照）。
  - **`OpenRecorderSegment` 不得碰 `g_st`**：它会跑在分段切换的工作线程上，
    而 `toast/errPopup` 都是非原子的 `std::string/std::wstring`。回退 H.264 的提示
    改由 `g_rotateFellBack` 带回主线程，在 `PollSegmentRotation` 里发。
  - **切分片途中停止要记账**：`StopRecordingPhase1` join 掉切换线程后，成功的新分片
    原先不入 `g_segPaths`/`g_lastRecPath`（历史里消失、「打开文件位置」指向上一片），
    失败的错误也被吞。现两条分支都在 join 后结算。
    另外**切分片期间用户可能按了暂停**：此时 `pauseStartTs` 早于新 `baseTime`，
    恢复时 `baseTime += (now - pauseStartTs)` 会多前移一段，新片开头若干秒的样本
    全被当成负数丢弃 —— `PollSegmentRotation` 里要把 `pauseStartTs` 对齐到新 `baseTime`。
  - **工作线程/队列相关的两条通用约定**（本次踩到，后续改这些地方先看）：
    1) 主循环每帧调的轮询函数**不能阻塞**（`join`/`sleep`/锁都要先判「已完成」）；
    2) 工作线程只能写「自己独占 + 原子」的字段，任何 `g_st.toast/errPopup/路径`
       都必须带回主线程再写。

- 2026-11-30 P2 批次：HEVC/AV1 + fMP4 / 麦克风增强 + 音画偏移 / 录制中实时标注 /
  命令行自动化 / 悬浮条可发现性（Release|x64 构建通过）：
  - **编码格式**（`recorder.cpp` 的 `ProbeCodecSupport`/`CodecOf`）：`MFTEnumEx` 按格式
    先硬后软两轮枚举；软件轮必须用 `MFT_ENUM_FLAG_ALL & ~MFT_ENUM_FLAG_HARDWARE`
    （用 ALL 会把硬编 MFT 混进软件结果）。HEVC 设 `MF_MT_MPEG2_PROFILE =
    eAVEncH265VProfile_Main_420_8`（**SDK 里没有 `MF_MT_MPEG2_MAIN`**），AV1 不设 profile。
    建流失败按「请求组合 → 纯软编 → 单音轨 → 单音轨+软编」逐级降级；`Init` 前先探测，
    不可用时给出「本机没有可用的 HEVC/AV1 编码器」而不是让 `AddStream` 报怪错。
  - **fMP4 平台限制（本机实测，别当成 bug 反复查）**：HEVC + fMP4 的 `BeginWriting`
    必失败 `0xC00D36B4(MF_E_INVALIDMEDIATYPE)`（换 profile/level/分辨率/硬软编都一样，
    裸 SinkWriter 同样失败）→ 自动退回标准 MP4 并记 WARN，`IsFragmented()` 返回实际值；
    AV1 + fMP4 能建流能 Finalize，但 MF 解码器读 3~5 帧后报 `0xC00D36CB`。
    **fMP4 目前只对 H.264 可靠，UI 文案不得承诺 AV1+fMP4 的播放兼容性。**
  - **麦克风增强链**（新增 `src/audio/audio_fx.h/.cpp`）：80Hz 二阶 Butterworth 高通 →
    噪声门（−50dBFS / 6dB 膝 / 5ms 起 / 150ms 放）→ AGC（目标 −18dBFS，0.25~8x，τ=200ms）
    → 回声侧链衰减（系统声音 −45→−6dBFS 映射到最多 −18dB，300ms 挂起）→ 软限幅（膝 0.95）。
    **回声抑制是半双工侧链衰减，不是 AEC**，文案必须如实写。
    只在 `OnMicAudioData` 里就地处理，且必须排在静音分支之后（静音块不该被 AGC 抬高）。
    音画偏移在时间戳上加 `audioOffsetMs * 10000`（100ns 单位），正数 = 音频延后。
  - **实时标注层**（新增 `src/ui/live_annot.h/.cpp`）：全屏（虚拟屏）置顶分层窗口，
    **两层 32bpp top-down DIB**（content = 已提交笔画 / disp = 合成结果），每帧只把脏矩形
    从 content `memcpy` 到 disp，再用 `UpdateLayeredWindowIndirect` 只推该脏矩形
    （2560×1440 全屏 32bpp 约 14MB，全量上传会掉帧）。
    **空像素 alpha 必须是 1 而不是 0**：分层窗口按像素 alpha 做命中测试，alpha=0 会把鼠标
    透传给下层程序，整块屏幕就画不了。
    **GDI+ 必须画到 `PixelFormat32bppPARGB` 的 Bitmap 包装上，不能用 `Graphics(HDC)`**：
    后者走 GDI 路径不保证写 alpha，笔迹会带着底色的 alpha=1，等于看不见。
    回调走 `PostMessage(WM_APP+0x61)` 异步派发（调用方可能在窗口过程栈上 `LiveAnnotHide`）；
    Esc 靠 50ms 定时器 `GetAsyncKeyState` 兜底（`WS_EX_NOACTIVATE` 永远收不到 WM_KEYDOWN），
    且必须 `escArmed`：重新显示时要先观察到 Esc 抬起，否则上一次按住的键会立刻退出。
  - **命令行**（新增 `src/core/cli.h/.cpp`）：`CliRunFromCommandLine()` 必须在
    `RunApplyHelper()` 之后、**单实例互斥量与 `LogInit` 之前**调用——GUI 常驻托盘时再跑
    一次 CLI 会被互斥量判成「已有实例」秒退；而 CLI 内部自己调 `LogInit`，否则
    capture/recorder 的 `LOG_*` 会写未初始化的临界区。stdout 只输出结果路径（一行一个），
    进度/告警/错误走 stderr（GUI 子系统要 `AttachConsole` 才看得见）。
  - **悬浮条可发现性**：它只在 `g_st.recording && showOverlayBar` 时显示，空闲时完全看不到，
    用户极易以为功能没生效。除录屏页写明出现条件外，新增「预览悬浮控制条（5 秒）」
    按钮（`AppState::wantOverlayPreview` + 主循环 `g_overlayPreviewUntil`），
    并在开始录制处补 `LOG_INFO`——这是排查「录制时没看到悬浮条」的唯一线索。
  - **配置新增九键**：`videoCodec` / `fragmentedMp4` / `micAgc` / `micDenoise` /
    `micEchoSuppress` / `audioOffsetMs`（−200..200）/ `hotkeyAnnot` /
    `liveAnnotTool`（0..4）/ `liveAnnotColor`（0..7）。全部经
    「链接真实 `settings.cpp` 的黑盒程序」哨兵值往返 + 越界钳制实测 13 项全过
    （临时工程放 `.build-check/`，验证完即删，勿入库）。
  - **踩坑：文件改写工具的 mtime 可能不更新**，MSBuild 的增量判定会因此**静默跳过**
    被改过的源文件，表现为「改了代码、编译成功、行为没变」。本批次被它骗了三次
    （标注层诊断日志始终不进日志）。改完源文件若行为不变，先 `/t:Rebuild` 或核对
    `x64/Release/*.obj` 的 mtime 是否比源文件新。
- 2026-11-30 P1 批次：分段录制 / 双音轨 / GOP / 悬浮控制条 / 多屏框选 / 选区锁定
  （Release|x64 构建通过）：
  - **选区锁定（缺陷修复）**：标注或打码把结果烧进帧缓冲后，选区四角手柄与内部平移
    必须冻结——原先拖一下手柄，标注图形仍绑在旧选区上，用户看到的是「刚画好的图全没了」。
    实现：`SnipCtx::lockSelection`，`HitGrip`/`ResizeSelection`/方向键微调/选区外重开框选
    四个入口全部拒绝；`Compose` 不画手柄；标注完成与打码「保留」两处置位；
    锁定态的 `U` 键解锁出口保留（解锁即丢弃编辑，属用户显式选择）。
    **注意**：遮罩与标注编辑器顶部的操作提示条已于 2026-12-14 全部移除（见下方变更记录），
    锁定态不再有文案提示，只能靠手柄消失 + 拖动无效来表达「已锁定」。
    **注意**：解锁只清标志，不还原像素（还原走 `DropAnnotation` 的既有路径）。
  - **分段录制**（main.cpp）：`g_segIndex/g_segPattern/g_segPaths/g_segStartTick`，
    到点（`segmentMin`）或 `IsSrcSizeBroken()` 时调 `BeginSegmentRotation`：工作线程先
    `g_rec.Stop()`（Finalize 旧片，可能阻塞数秒）再 `OpenRecorderSegment` 建新片，主循环
    `PollSegmentRotation` 收尾（换 `baseTime`、记账、Toast）。切换期间 `g_rotating` 置位，
    视频/音频回调直接丢样本——**不能只靠 `g_st.recording`**，否则界面与悬浮条会闪。
    分片文件名在模板后追加 `_2`/`_3`（`SegmentPattern`），不复用 `{n}`（那是同名去重序号）。
    新片 `baseTime = MFGetSystemTime()`，在途样本算出负数——写入侧**必须丢弃负数而不是
    钳到 0**，否则新文件开头会堆一坨重复样本（`WriteVideoFrame`/`WriteAudio` 调用点均按此改）。
    停止时若正在切分片，先 join 再 `StopAudio`；退出清理也要 join `g_rotThread`。
  - **双音轨**（`Recorder::Init` 的 `dualAudio`）：两路都开且用户开启时各写一条 AAC 音轨
    （音轨 2 = 系统声音、音轨 3 = 麦克风），`WriteAudio(..., track)` 按轨写入，每条轨各自
    维护时间戳单调化。**建流失败会内部回退单音轨**（`HasDualAudio()` 返回实际值），
    故调用方必须按实际值决定路由，否则麦克风数据会被静默丢弃。混音器输出签名固定写 track 0。
  - **关键帧间隔**：`MF_MT_MAX_KEYFRAME_SPACING`（UINT32 = fps × gopSec，钳 1..10）只设在
    视频**输出**媒体类型上；`AddStream` 不认时删属性重试一次并记 WARN。
  - **悬浮控制条**（新增 `src/ui/overlay_bar.h/.cpp`）：独立置顶无激活窗口，GDI 双缓冲自绘，
    `ImmAssociateContext(hwnd, nullptr)` + 吞 `WM_IME_*`（同其它置顶窗口）。只显示与命中，
    点击经 `OverlayAction` 回调转成 `wantPause/wantResume/wantStopRecord`，与界面按钮同一条路。
    麦克风静音（`AppState::micMuted`）用**等长全零块**替换该路而不是丢块：丢块会在音轨上留空洞。
  - **多屏框选**（`snipping.cpp`）：进入框选时先合成一张虚拟屏底图（主显示器用调用方冻结帧，
    其余屏 `BitBlt` 桌面快照），`monX/monY/monW/monH` 与帧尺寸随之变成虚拟屏，坐标映射
    退化为恒等，`RebuildDim`/放大镜/打码全部无需改。**区域录制（`actionBar=false`）返回前
    必须把选区换算回主显示器帧坐标**（跨屏则夹回主屏并记 WARN），否则 `Recorder` 会裁错区域。
    **截图流程的跨屏选区必须在这里现裁一张**并按 `annotated = true` 返回：调用方看到
    `annotated` 就直接用 `edited`，否则按 `px` 从它手里的主显示器帧裁剪——虚拟屏坐标它裁不出来。
    三个实现细节：`GetDIBits` 前必须先把位图从 DC 解选（否则取不到像素）；合成结果的 alpha
    字节要强制置 255（BI_RGB 不保证，为 0 时存 PNG 整张透明）；标注裁剪要用 `c.srcFrame`
    而不是调用方传进来的 `frame`，否则多屏下是「虚拟屏坐标 + 主屏底图」。
  - **尺寸变化切分片必须用新尺寸**（`Recorder::BrokenSourceSize`）：`IsSrcSizeBroken()`
    只说明「变了」，不给出变成了多少。若照 `SourceSize()` 的旧尺寸重建编码器，新片写第一帧
    就又会判一次尺寸不符，陷入无限切分片。故 `WriteVideoFrame` 检测到变化时把新尺寸存进
    `brokenW_/brokenH_`，切分片用它；同时置 `g_segNoCrop`——旧的分区裁剪矩形对新尺寸已失效，
    这一片改录整帧（比把裁剪区夹成窄条更可预期）。
  - **空音轨要补静音**（`g_dualFillTrack`）：编码器建了两条音轨但其中一路采集没启动起来时，
    那条轨会一帧数据都没有，MF 对「建了流却零样本」的收尾不保证。让在写的那一路顺带
    补等长静音块（`track = g_dualFillTrack`）。分片切换后要重查 `HasDualAudio()`：新片回退
    单音轨时必须把路由从 `Dual` 改回 `Mix`，否则麦克风的 track 1 写入被静默丢弃。
  - **静音状态单一真源**：`AppState::micMuted`（原子，音频线程读）。悬浮条按钮与录屏页按钮
    都只置 `wantMicMuteToggle`，由主循环改状态并 Toast——与暂停/停止同一条路，避免两处各写一份。
    **双音轨下静音必须写 track 1**：写成 track 0 会把静音串进系统声音那条轨。
  - **配置新增四键**：`gopSec`（1..10，钳制）/ `dualAudio` / `segmentMin`（0/10/30/60，
    非法值按 0）/ `showOverlayBar`。录屏页新增对应四项控件（另有录制中的麦克风静音按钮）。

- 2026-11-30 P0 批次：崩溃转储 / 截图异步保存 / 标注文字与序号 / 打码 / 贴图 /
  暂停热键 / 更新包 SHA-256（Release|x64 构建通过）：
  - **崩溃转储**（新增 `src/core/crash.h/.cpp`）：`SetUnhandledExceptionFilter` 写
    `log/crash_yyyyMMdd_HHmmss.dmp`（`MiniDumpWithDataSegs|MiniDumpWithThreadInfo`）+ 同名 .txt
    （异常码/地址/模块基址/PID/TID/系统版本）。处理器内**只允许栈缓冲与不分配内存的 Win32 调用**：
    不 new、不拼 `std::wstring`、不加锁、不调 `LOG_*`（日志锁与堆在崩溃时刻都可能是坏的），
    模块基址取链接器符号 `__ImageBase` 而不是 `GetModuleHandleW`（后者要拿加载器锁，
    崩溃很可能正发生在持锁时）。入口 `wWinMain` 在 `LogInit` 前安装。
    `TakeCrashReport` 启动时取最新未提示的转储并加 `seen_` 前缀（不加前缀会每次启动重复提示），
    `CleanupCrashDumps(10)` 按文件名时间戳轮转。链接新增 `dbghelp.lib`。
  - **截图异步保存**（main.cpp `BeginShotSave`/`PollShotSave`）：只把 `SaveImage` 放进工作线程，
    剪贴板/Toast/历史留在主线程（剪贴板必须在有消息队列的 UI 线程操作）。
    **工作线程持有自己的像素副本**——`DoShot` 的 img 随后会被 move 进 `g_st.lastShot`，
    直接引用会读到已被搬空的缓冲。失败时要把受理阶段写下的 `g_st.shotPath` 撤回。
  - **标注文字/序号**（`annotate.cpp`）：`AnnotateText`/`AnnotateNumber` 追加在枚举末尾。
    文字工具需要输入法，而标注窗口平时必须 `ImmAssociateContext(hwnd, nullptr)`（防第三方输入法
    在 TSF 侧崩溃），故**只在输入态期间临时接回**，退出立刻解绑；中文只能从
    `WM_IME_COMPOSITION` 的 `GCS_RESULTSTR` 取，只处理 `WM_CHAR` 收不到。输入态下
    Enter/Esc/Backspace 必须先于「完成标注/取消标注」分支截获，Esc 兜底定时器也要跳过。
    序号由「当前 ops 里同类型图形数 + 1」推导，不用独立计数器，撤销后编号才正确。
  - **打码**（`snipping.cpp`）：快捷操作栏新增「打码」，进入就地打码模式（不关遮罩），
    拖矩形即按块取平均色像素化；每块存该矩形的原始像素用于撤销，模式结束即释放缓冲。
    帧像素改写后要同步 `c.edited` 并把矩形并进 `annotFrameRect`，否则拖动选区还原时
    会出现「遮罩上有马赛克、输出却是干净的」。
  - **贴图**（新增 `src/ui/pin_window.h/.cpp`）：无边框置顶小窗，`WM_NCHITTEST` 把客户区
    当作标题栏直接走系统拖动；双击/右键/Esc 关闭，滚轮缩放。同样解绑 IMM 并吞掉 `WM_IME_*`。
    退出时 `CloseAllPinWindows()`（贴图窗口不归主窗口所有）。
  - **暂停热键**：`HK_PAUSE_ID` + `hotkeyPause`（默认 `Ctrl+Alt+P`）。`HotkeyManager::Apply`
    与设置页热键表都改成按数量循环（原写死 3 项），新增热键只需加一个枚举值与一行文案。
  - **更新包 SHA-256**（`update.cpp`）：BCrypt 流式算本地文件哈希，与 Release 里
    `<产物名>.sha256` 附件比对；附件缺失时只记 WARN 并继续（向后兼容），
    日志文案区分「已核对」与「未核对」，**不得再宣称已验证来源**。
  - **文档口径**：README/CHANGELOG 里「下载后校验 SHA-256」从承诺变成了实际行为；
    仍需如实告知 exe 无代码签名。

- 2026-11-30 关闭主界面不再弹托盘气泡（Release|x64 构建通过）：
  用户反馈每次点关闭按钮收进托盘都会弹出「Capture 仍在后台运行」提示，觉得多余。
  已删除 `WM_CLOSE` 里的 `TrayIcon::Notify` 调用与只为它存在的 `g_trayHintShown` 标志，
  `TrayIcon::Notify` 本身保留（其它通知仍可用）；收进托盘的行为、托盘图标与菜单均不变。
- 2026-11-29 截图的去向改由快捷操作栏按钮决定（v2.0.0；Release|x64 构建通过；
  配置迁移另用链接真实 `settings.cpp` 的黑盒程序实测 21 项全过）：
  - **不兼容变更**：删除截屏页的 `shotSaveFile` / `shotCopyClip` / `shotActionBar`
    三个开关与对应配置键。原来「两个输出开关都关掉 → 截完图什么都不发生」是可达死局，
    现在截图流程恒显示操作栏，点什么做什么。旧配置读到三个废弃键只忽略、不报错。
  - **操作栏扩为 7 项**：复制 / 保存 / 另存为 / 标注 / 文字识别 / 分享 / ×。
    「复制」只进剪贴板不落盘，「文字识别」只识别不落盘，要文件必须点保存类按钮。
  - **保存**：`NextShotPath` 按模板写进 `ShotOutputDir()`（截屏页目录优先，空则跟随
    录屏输出目录），`UniquePath` 自动去重。
  - **另存为**：新增 `PromptShotSavePath`（main.cpp）。**用经典 `GetSaveFileNameW`，
    不要换成 COM 版 `IFileSaveDialog`**：本进程主线程 `CoInitializeEx` 是
    `COINIT_MULTITHREADED`，后者 `Show()` 后永久不返回（事件查看器 `AppHangB1`，
    `0x80000001`）；COM 版要可靠工作需要独立 STA 线程，改造面太大。
    筛选器由格式表派生；**最终编码格式按用户输入的扩展名反查**（在对话框里把名字改成
    `.jpg` 就该存 JPEG，不能沿用筛选器），认不出才补当前格式的标准扩展名。
    默认文件名不能借 `BuildFilePath` 拼——它把空目录补成 `.`，得到 `.\截图.png`
    这种带路径的"文件名"。链接新增 `comdlg32.lib`（四个配置都要）。
  - **标注改为在框选模态内部启动**：点「标注」先 `SW_HIDE` 遮罩 → 跑 `RunAnnotator`
    → 标注图写回帧 DIB → `RebuildDim` 重建压暗层 → `SW_SHOW` 回来重新显示操作栏。
    好处是画完还能接着选复制/保存/另存为，且可反复进标注（第二次以 `c.edited` 为底，
    不会丢掉第一遍的图形）。压暗底图的计算因此从 `RunSnipping` 初始化段提成 `RebuildDim`。
  - **Esc 兜底要重新武装**：标注里按 Esc 是"取消标注"，回到遮罩时那一下按键可能还按着，
    原来的 `WM_TIMER` 轮询会立刻把整次截图取消掉（刚画好的图全丢）。加 `escArmed`：
    必须观察到 Esc 抬起一次才重新生效。
  - **配置迁移**：`shotAutoCopy` 是唯一保留的截图开关（保存/另存为写盘成功后是否顺手
    进剪贴板）。旧文件没有新键时用旧的 `shotCopyClip` 当初值，用户习惯不被重置。
  - 踩坑记录里那条「截屏页双开关」的描述已过时，见上方文件结构表。

- 2026-11-15 截图标注编辑器（x64 Release 构建通过；本机 2560×1440 / 96dpi 用模拟输入
  跑完「框选 → 标注 → 完成」全链路实测）：
  - **入口**：快捷操作栏新增「标注」（顺序变为 复制 / 标注 / 文字识别 / 分享 / ×）。
    标注与文字识别是互斥的两条去向，选了标注就不再走 OCR。
  - **编辑器**：新增 `src/screenshot/annotate.h/.cpp`，独立全屏置顶窗口（GDI+ 绘制）。
    工具为矩形 / 椭圆 / 直线 / 箭头 / 画笔 / 高亮笔；8 个固定颜色（红橙黄绿蓝紫白黑），
    不做自定义取色；线宽 5 档（2/4/7/11/16 显示像素，按 DPI 缩放）。
    操作列表 + 快照式历史，撤销/重做各 20 步，另有清空；回车完成、Esc 取消、右键不响应。
  - **输出**：标注图替换裁剪图后走原有链路，去向完全跟随「保存为文件」「复制到剪贴板」
    两个开关（不像「复制」按钮那样强制复制）；两者都关时明确提示结果未输出。
    编辑结果同时成为「上次截图」（缩略图 / 再次复制 / 文字识别都用标注版）。
  - **配置**：新增 `shotAnnotTool` / `shotAnnotColor` / `shotAnnotWidth`，跨会话记住上次样式。
  - **实测**：矩形、箭头、椭圆（空心）、画笔、高亮的落笔位置与颜色逐像素核对；
    Ctrl+Z 撤销后输出只保留前一个图形；2560×1440 全屏截图在缩放显示下
    标注坐标还原到原图误差 ≤2px；PNG 全部 alpha=255、剪贴板同时有 600×500 图像。
  - **拖动性能（同日修复）**：第一版每次鼠标移动都做整图 Blt + 整屏 HALFTONE 缩放 +
    全屏 `WM_PAINT`，实测 25~40ms/帧，用户感知为"一帧一帧"。改为四层 DIB +
    预览脏区增量 + 按下即画起点圆点（详见「标注编辑」小节），
    实测 0.33ms/帧（600×500）、0.86ms/帧（2560×1440 缩放显示）。
  - 踩坑见「重要约定」新增的四条（gdiplus/objidl、IME 解绑、alpha 强制 255、模态循环）。

- 2026-10-22 截图快捷操作栏 + 文字识别 + 分享（Debug/Release × Win32/x64 编译通过，
  审查修复后 x64 Release 再次构建通过；`Windows.Media.Ocr` 的 zh-Hans 引擎、
  SoftwareBitmap 像素写入与 `shotActionBar` JSON 往返均已用独立小程序实测）：
  - **快捷操作栏**：框选松手后遮罩不关闭，在选区右下角显示「复制 / 文字识别 / 分享 / ×」；
    贴屏幕底部时自动翻到选区上方，分享展开「微信 / QQ」子菜单。点任一动作才按
    「保存为文件」「复制到剪贴板」开关执行输出；× / Esc / 右键丢弃，不保存、不复制。
  - **延迟输出**：`RunSnipping` 新增 `actionBar` 参数与 `SnipAction` 返回值；
    `DoShot` 把原来的即时保存/复制改为按动作分发。复制/分享即使自动复制开关关闭
    也必须写剪贴板（否则功能无从谈起）；文字识别只按开关顺带复制图片。
  - **文字识别**：新增 `src/ocr/`，走系统 `Windows.Media.Ocr`（离线、无第三方库），
    工作线程识别 + 主循环 `PollOcr` 轮询；结果用独立置顶小窗展示（只读多行文本、
    复制文字、关闭），窗口随新截图收起。中文语言包缺失时给出安装指引。
  - **分享**：新增 `src/core/share.h/.cpp`，复制图片后按进程名找微信/QQ 窗口并置前；
    未运行则按 App Paths（WeChat.exe / Weixin.exe / QQ.exe）或 `weixin://` / `tencent://`
    拉起。只做到「复制 + 唤起」，不自动选好友、不自动发送。
  - **配置**：新增 `shotActionBar`（默认 true，`settings.json` 中的 `shotActionBar`）；
    关闭后恢复旧的「松手即保存/复制」流程。截屏页双输出全关的拦截改为
    仅在快捷操作栏关闭时生效。
  - 踩坑：`SoftwareBitmap::LockBuffer` 返回的 `BitmapBuffer` 与
    `IMemoryBufferReference` 必须都释放（`Close()` + `buffer = nullptr`），
    否则 `RecognizeAsync` 报 `WINCODEC_ERR_ALREADYLOCKED (0x88982F0D)`；
    SDK 的 `IMemoryBufferByteAccess` 在 `winrt/MemoryBuffer.h`（`#include <MemoryBuffer.h>`）。

- 2026-10-22 区域截图支持窗口识别（Debug/Release × Win32/x64 四配置重建通过）：
  - 遮罩打开即识别光标下窗口并高亮（还原亮度 + 边框 + 「窗口 W × H」标签），
    鼠标移动实时切换目标；单击（位移 ≤6px）直接截取高亮窗口，桌面空白处单击仍截整屏。
  - `Ctrl+单击`始终截整屏（按下瞬间按住 Ctrl 即生效），给「屏幕被最大化窗口铺满、
    没有桌面空白可点」的情况保留整屏入口；遮罩与截屏页提示均已写明。
  - 按住左键拖动超过阈值即切换为普通区域框选（高亮消失，锚点仍是最初按下位置），
    之后划多大区域就截多大；Esc / 右键 / 回车等原有交互不变。
  - 单击判定只看松开时的最终位移：曾经拖出去又拖回来仍按单击处理，
    不再因 `movedBeyondSlop` 已置位而退化成 1~2px 窄条（截屏与区域录制两条路径都修）。
  - `RunSnipping` 新增 `windowPick` 参数：截屏传 `true`；区域录制传 `false`，
    单击=整屏的旧行为不受影响。
  - 窗口识别：`EnumWindows` 按 Z 序取首个命中点，跳过本进程窗口、不可见/最小化、
    `WS_EX_TRANSPARENT`、`SetLayeredWindowAttributes` 设过 `LWA_ALPHA` 且 alpha=0
    的分层窗口、DWM cloaked、桌面 `Progman`/`WorkerW`（逐像素 alpha 的
    `UpdateLayeredWindow` 窗口查不到 alpha，不在跳过范围内）；
    可见边界用 `DWMWA_EXTENDED_FRAME_BOUNDS`（避免 `GetWindowRect` 带出的透明阴影边），
    失败回退 `GetWindowRect`；窗口跨屏时夹到主显示器（有底图）范围。
  - 悬停识别命中后缓存窗口句柄：鼠标仍在该窗口 `GetWindowRect` 内时不再全量枚举，
    但每次命中缓存都要沿 `GW_HWNDPREV` 向上回溯更高层窗口（否则小窗口盖在大窗口上、
    鼠标移回小窗口区域时会一直停留在大的那个）；鼠标按下时清空缓存强制重查 Z 序。
  - `UpdateHover` 只更新状态并返回是否变化，由调用方决定是否 `Compose`，
    消除鼠标按下时的一次全屏重复合成（多屏 4K 下即数十 MB 的无谓上传）。
  - 新增 `dwmapi.lib` 链接依赖。

- 2026-10-18 隐蔽缺陷批量修复（15 项；Debug/Release × Win32/x64 四配置重建通过 +
  启动冒烟）。背景：低配机上"截完屏后没反应、随后程序退出"暂无法复现，先把
  审查中能明确确认的问题清掉：
  - **崩溃级**：`hotkey.cpp` 日志宽窄混用（宽格式串 `%s` + `std::string` → heap
    越界读，热键注册失败/重复时必走）改 `%hs`；`log.cpp` 的 `vswprintf` 截断不保证
    NUL 结尾（update 的 2KB dump 可稳定触发栈越界读）改 `_vsnwprintf_s(_TRUNCATE)`，
    `LogShutdown` 的 `fclose` 挪进临界区、判空同锁（原 check-then-use 会写已释放
    FILE*）；`page_record` 两处 `TextColored` 把运行时字符串当格式串，改 `"%s"`；
    `WriteVideoFrame/ConsumeStagedFrame` 补 dev/ctx/ready 空判；两处 `std::thread`
    构造（更新 worker、保存线程）包 try/catch——原先资源耗尽抛 `std::system_error`
    直接 terminate。
  - **MF 生命周期**：`ProbeHardwareEncoderName` 自配 MFStartup/MFShutdown（原先裸调
    MFTEnumEx：不保证 MF 已启动，且与保存线程 StopLocked 的 MFShutdown 并发），
    顺带修 count==0 时 acts 不释放。
  - **录制状态机**：`Recorder::Init` 全程持 `mutex_`（原先只有 StopLocked 在锁内，
    余下状态裸写与在途写入并发是 UAF/撕裂读）；视频 `WriteSample` 加时间戳单调钳位
    （照音频侧，防暂停恢复后倒退报 MF_E_INVALIDREQUEST 丢帧）；`AudioMixer::SetOutput`
    补锁（std::function 并发 move-assign 是 UB）。recorder.h 头注释里"延迟上下文"
    的过时描述已纠正（与 TDR 红线相悖，防有人改回去）。
  - **热键**：注册改带 `MOD_NOREPEAT`（原先靠 WM_HOTKEY 的 lParam bit15 过滤长按，
    那一位恒为 0，从未生效）；左侧导航切页改走 `SetPage`（原先直接改 page_，
    带着热键捕获态切离设置页后全局热键被 WM_HOTKEY 永久吞掉）。
  - **更新模块**：`WinHttpQueryHeaders` 长度参数单位改字节（原按字符数低报，
    Location >1KB 的签名直链被误判"缺少 Location"）；更新助手等旧进程超时后不再
    强行换文件（原会新旧实例并存/新实例抢不到互斥量秒退）；重定向跳数耗尽补错误文案。
  - **其他**：`SaveSettings` 检查 ferror/fclose，失败丢弃 .tmp 不覆盖完好配置；
    UTF-8 按字节截断改 `TruncateUtf8`（util，3 处调用点，不再切出乱码半字符）；
    `SaveImage` 显式 `ComScope`（util 新增，audio 的同名守卫并入共用——WIC 不再
    依赖"shell/WinRT 隐式初始化过 COM"这一巧合）；`PickFolderDialog` 补回调使初始
    目录真正生效（lParam 无 lpfn 时被忽略）；更新下载浮层去掉 `AlwaysAutoResize`
    （与 ProgressBar(-1) 循环依赖导致宽度逐帧抖动）。
  - **未做（回归风险大，留专项）**：截图保存/编码异步化与保存期泵消息（UI 线程长
    耗时是"截完屏没反应"的头号嫌疑，GIF 量化大图在弱 CPU 上可达十几秒）；
    `GrabLatestFrame` 与 `ConsumeStagedFrame` 的阻塞 Map 仍占 D3D 全局锁（录制路径的
    "Map 持锁 + 停止时 UI join 音频线程"死锁链只做了外围缓解）；`Drain` 持 mixer 锁
    回调；混音环形缓冲超 4 秒静默覆写；框选遮罩对非主显示器/窗口来源的底图放置。

- 2026-10-06 豆包输入法致崩的缓解（Debug/Release × Win32/x64 四配置重建通过）：
  - 现象：游戏中截图时程序消失；`D:\Software\Capture\log\20261006_155853.txt`
    断在「框选: 遮罩已显示」无后续（日志逐行 flush，可信），另两份旧日志同断点；
    事件查看器 2 秒后跟 `Application Error`：`tsf-oime-core.dll`（豆包 v0.9.1.22）
    `0xc0000005@0x1df48`，10/4 起累计十余次同模块同偏移，另两次与框选无关。
    结论：崩溃方是输入法在窗口取焦点时的 hook，本程序代码不是 faulting 模块。
  - 缓解：遮罩窗口 `ImmAssociateContext(hwnd, nullptr)` 解绑 IMM，
    `SnipProc` 吞掉 `WM_IME_*` 五个消息（遮罩永不输入文字）；链接加 `imm32.lib`。
    仅缓解非根治（崩溃在 TSF 侧），用户侧仍建议更新/切换输入法，见 CHANGELOG。
  - 否决掉的方案：`ImmDisableTextFrameService` 在本机实测恒返回 FALSE
   （裸线程/建消息队列后/CoInit 后、`-1` 与真实 TID 均试过），不可用，未进代码。
- 2026-10-06 更新流程可见性（Release|x64 重建通过）：
  - 下载/校验中新增全页面浮层进度（`DrawUpdateProgressOverlay`）：之前进度只在设置页
    卡片里，而发现弹窗一点就关且无 toast，不在设置页就表现为「点了没反应」；
    弹窗点的下载也补了 toast。
  - 下载完成新增全局「更新已就绪」弹窗 + toast（之前只在设置页出现按钮，无任何通知）；
    录制/保存中安装按钮禁用，与卡片一致。
  - 更新失败新增全局「更新失败」弹窗（含重试/打开发布页/关闭，按错误文本去重）；
    仅用户主动操作后才弹，开机自动检查的失败只写状态行，避免无网络时每次启动都打扰。
  - 注意：本改动须随下个 PATCH 版本发布，不可直接替换 v1.0.1 附件（exe 变了 SHA-256
    就对不上，1.0.0 客户端会校验失败）。
> 本节是**仓库内部**的实现记录，粒度比面向用户的 `CHANGELOG.md` 粗。
> 发版时要写给用户看的内容整理到 `CHANGELOG.md`；发布流程见 `docs/RELEASING.md`。

- 2026-10-06 设置页热键支持按键捕获（Release|x64 重建通过）：
  - 每行新增「更改」按钮：点击后该行进入捕获态，直接按组合键录入，
    成功即填入并自动应用保存 + 重注册；Esc / 「取消」/ 切页作废。
  - 新增 `HotkeyManager::Compose`（修饰键 + 主键组装规范串，裸键/不支持的主键拒绝），
    主键集与 `Parse` 同源（A-Z / 0-9 / F1-F24 / Space / Insert / Delete /
    Pause / Tab / Home / End / PrtSc），`KeyName` 是唯一数据源。
  - 捕获期间主循环吞掉 `WM_HOTKEY`（`UiApp::IsCapturingHotkey`），避免按到旧组合
    误触截图/录制；捕获行输入框禁用展示，他行输入框锁定但可切换捕获目标；
    手动输入框与「应用并保存」保留，走同一 `ApplyAllHotkeys` 入口。
- 2026-10-06 开机自启动只驻留托盘（Release|x64 重建通过）：
  - 自启动注册表命令追加 ` --minimized`，开机由 Explorer 拉起时主窗口保持
    `SW_HIDE`、仅托盘图标驻留；用户双击/正常启动仍走 `nShowCmd` 原样显示。
  - 旧值迁移：`AutostartIsEnabled` 只比对 exe 路径（带/不带标志都算已启用，
    设置页开关不乱跳），缺标志的旧值由主入口启动时补写一次；
    新增 `AutostartHasMinimizedFlag` 供迁移判断，`--tray` 也认作同义标志。
  - 更新重启透传最小化态：`Apply` → 助手 → 新版本三段命令行都携带
    `--minimized`，开机自启后更新不会突然弹主窗口。
- 2026-10-04 版本管理 + 应用内自动更新（Release/Debug × x64/Win32 四配置
  重建通过；设置项改动按 AGENTS.md 要求做了 JSON 黑盒往返实测 18 项全过；
  网络层对 github.com 实测 TLS/证书链/分块读取/落盘字节数一致，
  404 与 403 两条错误文案均真实触发验证）：
  - **版本单一真源** `src/core/version.h`（SemVer 宏，RC 预处理器安全），
    驱动 exe `VS_VERSION_INFO`、界面显示、与 Release tag 比较；
    `static_assert` 校验字符串宏与整数宏一致，防脱节。
    `Capture.rc` 加 `#pragma code_page(65001)` 以便字符串表写中文。
    原先 `kVersion = "v1.0"` 硬编码在 `ui_app.cpp`，已移除。
  - **`core/update.h/.cpp`**：查 `/releases/latest` → 下载 → SHA-256 校验
    （BCrypt）→ 自替换替换并重启。助手复用本 exe 的 `--apply-update` 模式，
    靠「运行中映像可改名不可覆盖」实现无第二个可执行文件的替换；
    旧进程 exe 留 `.old` 备份，新实例启动时清理。
  - **入口顺序**：`RunApplyHelper()` 必须在单实例互斥量之前（否则助手被
    互斥量秒退）；重启实例带 `--updated` 时**重试等待互斥量最多 10s**
    （旧进程刚退出时内核尚未释放互斥量，否则用户看到程序自己关掉不再出现）。
  - **UI**：设置页新增「版本与更新」卡片（当前版本 / 状态行 / 进度条 /
    按钮组 / 自动检查开关），高度按内容实际结束位置反算——状态在
    检查中/有新版本/下载中/已就绪/失败之间切换，行数会变，写死必然溢出。
    发现新版本弹模态框（含发布说明与四个动作）。托盘菜单加「检查更新…」。
  - **配置新增三键**：`updateAutoCheck` / `updateLastCheck`（Unix 秒）/
    `updateSkipTag`；启动静默检查最短间隔 24h，避免频繁触发 GitHub 限流。
  - **HTTP 错误文案分状态码**：GitHub 未认证接口是每 IP 每小时 60 次，
    NAT 出口容易共用额度被打满（403），故 401/403/404/429 各给可执行文案。
  - **`TrayAction::CheckUpdate` 必须是枚举最后一个成员**：`OnMessage` 用
    「值落在 `Show..CheckUpdate` 区间」识别主动投递，新增成员忘改上界
    会表现为「菜单点了没反应」。
- 2026-10-04 P1+P2（Debug/Release ×64 重建通过）：
  - **暂停/继续**：`AppState::paused` + 主循环 `wantPause/wantResume`，
    回调层丢帧、恢复时 `baseTime += 暂停时长`（暂停段被剪掉，混音器按跳变自愈）；
    录屏页暂停时双按钮（继续/停止），状态栏/托盘/预览计时经 `RecElapsedSec` 同源扣除暂停段；
    录制热键在暂停态按一次=继续，托盘菜单增“暂停/继续”项。
  - **画面来源**：录屏页新增来源下拉（显示器/窗口/区域）；
    `capture` 新增 `EnumerateMonitors/FindMonitor/EnumerateWindows` 与
    `StartForMonitor/StartForWindow`（公共会话逻辑下沉 `StartWithItem`）；
    显示器按设备名持久化（拔出回退主显示器），窗口为会话内 HWND（关闭则中止录制），
    区域在开始时复用框选、按裁剪区原分辨率录制（`Recorder::Init` 新增 `crop` 参数，
    暂存按裁剪尺寸建、`ConsumeStagedFrame` 改传有效像素）。
    来源切换经 `wantCaptureRestart` 在空闲时重启预览；`RecoverFromDeviceLost` 同走新入口。
  - **延时开始**：设置 `recDelaySec`（立即/3/5/10 秒），倒计时显示在录制按钮区，
    再按一次开始键/停止键取消；切换画面来源自动取消倒计时。
  - **画质预设**：清晰优先（原画60fps自动）/均衡（1080P30fps自动）/小体积（720P30fps8M）。
  - **录后动作**：`openFolderAfterRec` 开关，异步保存完成后 `RevealInExplorer`。
  - **异步保存**：`StopRecordingPhase2` 首帧起线程跑 `Finalize`，主循环轮询
    `g_saveDone` 后 join 收尾；保存期间界面不卡，退出/设备丢失照常等待收尾。
  - **电平表**：`AudioCapture::Level()`（真实包峰值+150ms 衰零，试音/录制共用），
    主循环 20fps 刷到 `AppState::sysLevel/micLevel`，录屏页两路音量下滑条显示；
    新增空闲“试音 5 秒”（只采电平不写文件，开始录制自动顶掉）。
  - **框选放大镜+微调**：遮罩拖拽时光标旁 8 倍放大镜（十字线+自动避让选区），
    方向键 1px 微调（Shift=10px），回车确认。
  - **历史**：截图/录制各记最近 8 条（会话内），两页底部最多 4 个定位按钮。
  - **小修**：窗口外框尺寸 `WM_EXITSIZEMOVE` 回存；光标开关经 `wantCursorRefresh`
    实时刷到 WGC 会话；托盘增“打开输出目录”；Toast 4s→5s。
- 2026-10-04 P0 健壮性三件套（Debug/Release ×64 重建通过）：
  - **尾帧刷入**：`Recorder::StopLocked` 在 `Finalize` 前调新增 `FlushPendingFrame()`，
    把双暂存里压着的最后一帧送编码，否则尾部恒丢一帧且音频尾比视频长。
    另加 `lastAudioTs_/audioHasData_` 对音频 `WriteSample` 时间戳做单调钳位，
    防静音保活块与真实包交错时倒退报 `MF_E_INVALIDREQUEST`。
  - **静音保活**：`AudioCapture::ThreadProc` 空闲超 20ms 即补一块 960 帧静音
    （QPC 时间戳+单调化）。Loopback 无播放时本来 0 包，单路直通音轨会出空洞；
    补后混音路由也不再因一路静默频繁触发 200ms 停摆剔除。
  - **磁盘预检+录中保护**：新增 `core/util::GetFreeDiskBytes`；
    `StartRecording` 按“2 分钟预估”预检（<100MB 拒绝，<500MB/不足 2 分钟 Toast 警告），
    录制中每 2s 轮询一次，<100MB 自动走标准停止并弹窗，避免 0 字节残文件。
- 2026-10-04 TDR 根因纠正 + 设备丢失进程内恢复：本机"录制开始即 TDR"的真正根因是
  10-03 读回管线引入的延迟上下文拷贝 + DO_NOT_WAIT 轮询（纯软编同样崩，第 5~6 帧，
  与 AMD 硬编 MFT 无关，推翻同日早前的"硬编干崩驱动"结论）；回读改为立即上下文 +
  双暂存错帧阻塞 Map（`ConsumeStagedFrame`/`EnsureStagingPair`）。设备丢失后不再
  弹窗即退：新增 `RecoverFromDeviceLost()` 重建设备链（WGC/ImGui 后端/UI 纹理/
  设备与交换链），程序回到可用状态继续运行；丢失期间跳过 UI 渲染。
  软编/硬编各实测 10s：142/145 帧、0 帧错误、无 TDR。
- 2026-10-04 GPU 设备丢失（TDR）处理：新增 `IsDeviceLostHr()` 统一判定丢失类错误码；
  `Graphics` 暴露 `IsDeviceLost()`/`QueryDeviceRemovedReason()`，`Recorder` 暴露 `IsDeviceLost()`；
  主循环检测到后走标准两阶段停止、弹出原生错误框并退出（不进程内重建设备）。
  背景：本机 AMD 硬编在 2560×1440@60 下实测把驱动干崩，原先表现为静默卡死 + 残缺 MP4。
  （注：本条"退出"策略与"硬编干崩"归因当日稍后均被上方条目取代——根因是回读管线，
  且已改为进程内恢复。）
- 2026-10-03 全量缺陷修复（功能级，12 项，Debug/Release ×64 全量重建通过；
   JSON 解析改动另用链接真实 `settings.cpp` 的小程序做了黑盒实测）：
  - **配置持久化修复（致命）**：`LoadSettings` 的解析循环首键无条件吃逗号导致**一个键都读不到**；
    追加 needComma 标记修复。同时修掉「判断值类型前未 SkipWs 使字符串被当标量」（第二条隐藏缺陷）
    与「`JsonUnescape` 逐字节解码把中文转成 U+FFFD」两条，并补上缺失的 `withMic` 读取分支。
    修复前每次启动全部回默认值，且日志仍显示"配置已加载"。
  - **保存阶段的退出请求不再丢失**：原逻辑在 `Saving` 态三个分支都不走且 `wantQuit` 已清零，
     用户点退出毫无反应；改为登记 `g_quitPending`，由 Finalize 完成后执行销毁并给出 Toast。
  - **录制中改变画面尺寸自动中止**：`Recorder` 记录源尺寸基准并暴露 `IsSrcSizeBroken()`，
     主循环轮询后走标准停止流程 + 错误弹窗；`capture` 侧对源尺寸变化补一条告警日志。
  - **录制时的 D3D 回读不再阻塞 UI**：新增 `MapReadNonBlocking`（DO_NOT_WAIT 轮询 + 超时降级阻塞），
     抽出 `EnsureDeferred` 供缩放/非缩放两条路径共用，拷贝命令改由延迟上下文录制后一次性 Execute。
  - **开始录制前先 `EnsureDir`**：目录不存在时不再只报含糊的"创建 SinkWriter 失败"。
  - **音频 COM 生命周期归位**：`AudioCapture::Open` 改用 `ComScope` 作用域守卫，
     采集线程在 `ThreadProc` 内自行初始化，删除主线程反复开关 COM 的 `comInited_` 成员；
     一并删掉从未被读取的 `formatSupported` 出参。
  - **单实例**：`Local\Capture.SingleInstance` 互斥量放在 `LogInit` 之前判定，
     检测到已有实例则 `PostMessage(WM_CAPTURE_WAKE)` 把它的窗口唤到前台后直接退出（不碰日志与配置）。
  - **日志轮转**：`LogInit` 在打开本次日志后按文件名排序（字典序即时间序）保留最近 20 份，其余删除。
  - **框选遮罩覆盖全部显示器**：窗口由主显示器扩到虚拟屏，引入 `monX/monY/monW/monH` 参与坐标换算，
     选区夹在主显示器矩形内（非主显示器无底图，填纯暗底）；单显示器时数值与改动前完全等价。
  - **框选 Esc 兜底**：新增 `WM_TIMER` 轮询 `GetAsyncKeyState(VK_ESCAPE)`，
     解决遮罩失焦后 WM_KEYDOWN 收不到 Esc、只能右键退出的卡死问题。
- 2026-10-03 音频由「只录系统声音」扩为系统声音 + 麦克风双路：两路各自独立开关、
  各自可选设备（下拉选择器 + 刷新按钮）、各自增益（10~300%）；两路同开时由
  `src/audio/mixer` 按时间戳对齐后相加再编码（MP4 只有一条 AAC 音轨）；
  `LoopbackAudio` 重构为 `AudioCapture`（可指定角色与设备 ID），新增 `EnumerateAudioDevices`；
  采集链路 `Open`/`Start` 分离，开始录制时先探测设备再决定要不要建音轨，一路失败只丢该路；
  混音器自带停摆降级（某路 >200ms 无数据即剔除并可恢复），不会出现「有麦克风却录不进声音」。
  配置新增 `withSystemAudio`/`withMic`/`sysAudioDevice`/`micDevice`/`sysVolume`/`micVolume`；
  `withAudio` 作为旧字段保留并作为 `withSystemAudio` 的初值读取。
- 2026-10-03 截图保存格式由「只存 PNG」扩到 5 种并改用下拉框选择：PNG（无损）/
  JPEG / BMP / TIFF / GIF，均为系统 WIC 自带编码器（实测 5 种全部可写）；
  `SavePng` 改为 `SaveImage(path, img, format)`，扩展名/短名/下拉文案集中在
  `screenshot.cpp` 的格式表；配置新增 `shotFormat`；文件名模板里的图片扩展名会被自动替换为所选格式。
- 2026-10-03 录屏配置项补齐并改用下拉框：帧率扩到 7 档（15/24/25/30/50/60/120）、
  新增 1440p 与 4K 档位、视频码率（自动 + 6 档手动）、硬件加速编码开关、AAC 音频码率；
  控件库新增 `ComboRow`，配置量大的项不再用分段控件；底部预估同步显示实际 Mbps。
- 2026-10-03 设置页新增「开机自启动」开关：`core/autostart` 读写 HKCU Run 注册表；
  启动时按配置意愿自愈（exe 位置变化/值丢失自动重写）；开关态每帧读注册表真实状态。
- v1.0 前（阶段性）：UI 拆分至 `src/ui/`（页面/控件库/主题）；设置持久化 `settings.json`；
  全局快捷键 + 托盘驻留；全屏遮罩框选截图链路（见「截屏链路」节）。
- 2026-10-04 审查问题修复（11 项；Debug/Release ×64 全量重建通过）：
  - 区域录制的界面预估与实际同源：`CapRegion` 时分辨率档位实际不生效（`Recorder::Init`
    用裁剪区覆盖 `outW/outH`），故录屏页把分辨率下拉置灰并改提示文案；底部体积预估
    改为「按所选区域尺寸计算」，不再报一个与文件不符的数字。预设仍可用（帧率/码率生效）。
  - 截屏页「最近截图」计入 `MeasureFooterHeight`（新增 `FooterMetrics::historyRows`）：
    此前追加在固定区之后却不预留高度，卡片内容溢出、child 长出滚动条，缩略图与底部
    固定区的比例关系失效。显示行数由 `HistoryRowCount()` 统一给出，避免测量与绘制写死不同值。
  - 「最近录制」移出 `BeginDisabled` 作用域：录制/保存中也能点开上一次的成片。
  - 裁剪区钳位补 `min(copyW, outW_)` / `min(copyH, outH_)`：`Init` 已把裁剪夹到源尺寸内，
    该分支当前不可达，但一旦触发，`ConsumeStagedFrame` 慢路径会按 `copyW*4` 写出超过
    `dstStride` 的行、末行越过 MF 缓冲末尾。
  - `AppState::baseTime` 改 `std::atomic<long long>`：暂停恢复会在录制中途改写它，
    而 WGC 帧回调线程与音频线程都在读，普通 `long long` 属数据竞争。
  - 区域框选改为与截图同构的两阶段（`RecPhase::WaitRegionFrame` + 主循环轮询），
    不再用 `Sleep` 阻塞消息循环，避免窗口进入「未响应」。补齐与之冲突的动作：等帧期间的
    截图/试音被拦下并提示，换来源、退出、再次按开始都会作废该阶段并把隐藏的窗口放回来
    （帧号已丢弃，无法继续推进）。
  - `StartPreviewCapture` 回退到主显示器时一并把 `captureSource` 复位为 `CapMonitor`
    并落盘，界面状态与实际预览一致；录屏页在窗口失效时给出橙色提示。
  - 主题补 `ImGuiCol_PlotHistogram/Hovered`：`ProgressBar` 取的是 PlotHistogram 而非
    PlotLines，此前电平条用 ImGui 默认色渲染，深浅主题下都不协调。
  - `EnumerateWindows` 结果按标题排序（标题相同再按句柄）：`EnumWindows` 返回 Z 序，
    界面里表现为顺序随机。
  - 移除已删除的 `.trae/documents/capture-core-recording-plan.md` 引用。
- 2026-10-04 复审问题修复（6 项；Debug/Release ×64 全量重建通过）：
  - **等帧期间的截图拦截是死代码**：拦截块排在 `if (g_st.wantShot)` 之后，而后者会无条件
    清掉 `wantShot` 并直接 `BeginShot()`。区域框选等帧期按截图热键会先弹一层截图遮罩，
    紧接着同一轮主循环再弹一层区域遮罩（两层顺序叠加，而非注释描述的「先拦下」）。
    已把拦截块前移到 `BeginShot` 之前。
  - **设备恢复时区域阶段只作废、不还原窗口**：`RecoverFromDeviceLost` 里
    `g_recPhase = RecPhase::None` 漏了 `RestoreWindowAfterRegion()`，与其余三处作废点
    不一致。设备丢失恰好落在「已 `SW_HIDE` 主窗口、等区域帧」的 ≤400ms 窗口内时，
    主窗口会永久停在 `SW_HIDE`（界面还在渲染到隐藏窗口，用户只能走托盘唤回）。
  - **试音失败不释放麦克风**：`StartMicTest` 中 `Open` 已把句柄挂到 `AudioCapture` 上，
    `Start` 失败时直接 return，而 `g_micTestActive` 仍为 false ——
    5 秒超时回收与 `StartRecording` 的「先停掉试音」都不会来，句柄一直挂到下次
    `Open`/进程退出。补 `g_micAudio.Stop()`。
  - **窗口被关后预览不会自动回退**：`StartPreviewCapture` 的回退分支只在启动与
    `wantCaptureRestart`（换来源/选窗口）时触发；空闲期目标窗口被关，没有任何东西触发它，
    预览永久冻结在最后一帧、按开始录制只会弹「所选窗口已关闭」。主循环新增检测：
    空闲 + `CapWindow` + `capWindow` 非空且已失效 → 置 `wantCaptureRestart`，
    复用既有回退路径（回退成功后 `capWindow` 清空 + `captureSource` 变 `CapMonitor`，
    条件自然不再命中，不会每帧重试）。录屏页提示文案同步改为「将回退到显示器」。
  - `WM_EXITSIZEMOVE` 补 `IsZoomed` 判断：双击标题栏最大化同样会走一次 EXITSIZEMOVE，
    原先会把整屏尺寸当成外框尺寸存进 `windowW/windowH`，下次启动还原成「几乎全屏」。
  - 删除已无调用方的 `ScreenCapture::Start`（`main.cpp` 一律走
    `StartPreviewCapture` → `StartForMonitor/StartForWindow`），避免捕获层多一个入口。

## 发布适配（发 GitHub 前必看）

「发版前要检查什么」这一节写在 `docs/RELEASING.md`，本节只记**实现层面的坑**。

### 运行数据的位置：exe 同级优先，不可写时回退

配置 `config/settings.json` 与日志 `log/` 都由 `core/util.cpp` 的
`DataRootDir()` / `DataSubDir()` 定位：

- **exe 目录可写**（便携模式）→ 就用它。exe 与 `config/`、`log/` 同一个文件夹，
  拷走即带走配置。
- **exe 目录不可写**（典型如 `C:\Program Files`）→ 回退 `%APPDATA%\Capture\`。
  实际落点写在启动日志第一行。

踩坑与约定：

- **原先的实现是「从 exe 目录向上最多 5 层找已有的 `config`/`log` 子目录」**
  （`FindDataDir` / `log.cpp` 的 `ResolveLogDir`，两份重复代码）。那是开发期的便利，
  对发布版是隐患：exe 放在 `D:\Tools\` 时会误命中 `D:\config` 这类无关目录，
  于是配置与日志凭空跑到别处，用户和排查问题的人都不知道去哪找。
  现已统一到 `DataSubDir()` 一处，`FindDataDir` 已删除（`update.cpp` 里那份
  重复的 `DirIsWritable` 也一并并回 `util.cpp`）。
- **`DirIsWritable` 用 `FILE_FLAG_DELETE_ON_CLOSE` 探针**：句柄一关文件就没，
  不会在用户的 exe 目录或 `%APPDATA%` 里留垃圾。注意**不要**顺手改成普通的
  创建+删除：程序崩溃时残留的探针文件比少一个判据麻烦得多。
- **`ExeDir()` 用动态缓冲而非 `MAX_PATH` 数组**：长路径安装目录下 `GetModuleFileNameW`
  会被截断成半截路径，随后所有配置/日志路径全错。`update.cpp` 的 `SelfExePath()`
  本来就是动态的，现在两边一致。
- **配置缺失或损坏时自动重建**：文件不存在走「按默认值初始化」；
  文件存在但解析不出（大小异常 / 缺 `{`）时，**先复制一份 `settings.json.bak`**
  再写默认配置 —— 用户手改坏 JSON 时不该连旧设置一起丢。
  重建前会 `s = Settings()` 清零，避免把上次解析出的半截值当成默认值写回去。
- **`DataRootDir()` 的缓存不是线程安全的**，只允许主线程调用（配置读写、
  `LogInit` 都在启动路径的主线程上）。
- ⚠️ **本机 `%APPDATA%\Capture` 已存在**，且里面有一个**别的程序**留下的
  `ScreenRecorder.ini`。回退路径撞名不是本项目引入的，但要知道这个目录不干净。

### Release 必须静态链接 CRT（发布阻塞项）

`vcxproj` 的 Release 两个配置写了 `<RuntimeLibrary>MultiThreaded</RuntimeLibrary>`
（Debug 保持 `/MDd`）。原先没写，Release 继承默认 `/MD`，产物导入
`MSVCP140.dll` / `VCRUNTIME140.dll` / `VCRUNTIME140_1.dll` —— **那三个 DLL
只随 VC++ Redistributable 分发，系统默认不带**。本机因为装了 VS 一直正常，
从 GitHub 下载的用户会直接报「VCRUNTIME140.dll 缺失」起不来。
这是典型的「本地全绿、发布即废」，改链接方式后必须用
`dumpbin /dependents` 验一次（`docs/RELEASING.md` 第 5.1 节）。

### 应用清单 app.manifest

根目录新增 `app.manifest`，通过 `<AdditionalManifestFiles>` 挂进
**四个配置**（只挂 Release 会让 Debug 构不出正确清单）。内含：

| 声明 | 为什么 |
| --- | --- |
| `supportedOS` Win10/11 | 缺了它系统按 Win7 处理进程（DPI 虚拟化、部分 API 走旧分支） |
| `dpiAware=true/pm` + `PerMonitorV2` | 混合 DPI 多屏不糊。清单是权威来源（须在窗口创建前生效），`main.cpp` 的 `ImGui_ImplWin32_EnableDpiAwareness()` 只是运行时兜底 |
| `longPathAware` | 配置/日志路径拼在 exe 目录上，深目录下可能超 260 |
| `activeCodePage=UTF-8` | 本程序文件 IO 全走 W 版 API 不受影响，给第三方/系统组件兜底 |
| `asInvoker` | 录屏要抓整个桌面，提权无必要且部分机器上会让 WGC 取不到画面 |
| `Common-Controls v6` | 资源管理器里 exe 不显示成经典外观 |

- **`<heapType>SegmentHeap</heapType>` 由 vcxproj 的 `<EnableSegmentHeap>` 自动注入，
  `app.manifest` 里不要重复写**（mt.exe 合并时会冲突）。
- 验证方式：`mt.exe -inputresource:<exe>;#1`（`docs/RELEASING.md` 第 5.2 节）。

### 启动时检查系统版本下限

`main.cpp` 在 `LogInit()` 之后立刻用 `SystemBuildNumber()`（`util.cpp`，
走 ntdll 的 `RtlGetVersion`）判断是否 ≥ 17763，不足则弹框并退出。

- **不用 `GetVersionEx`**：它受清单 `supportedOS` 影响，没声明 Win10 就返回 6.2。
- **不用 `VerifyVersionInfo`**：参数容易填错（`dwBuildNumber` 在 16 位域里），
  填错时静默判定为「不支持」。
- 取不到版本号（返回 0）一律放行 —— 宁可让用户试，也不该因为探测失败把人挡在门外。

## 后续规划（未实现）

框选后手柄调整（拖动/缩放已选区）、麦克风回声消除（AEC）。
