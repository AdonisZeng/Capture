#pragma once
// 用户设置：录制/截图参数 + 快捷键 + 界面状态，持久化为 UTF-8 JSON
#include <string>

// 录制分辨率档位（Settings::recResolution 取值）
// 注意：新档位只能追加到末尾。数值会写进 settings.json，
// 插在中间会让旧配置里的数字指向另一个档位（2 曾是 720P）
enum RecResolution
{
    RecResNative = 0,   // 原画：跟随画面源分辨率
    RecRes1080P  = 1,   // 1920×1080
    RecRes720P   = 2,   // 1280×720
    RecRes1440P  = 3,   // 2560×1440
    RecRes2160P  = 4,   // 3840×2160
    RecResCount  = 5
};

// 截图保存格式（Settings::shotFormat 取值）
// 只列系统 WIC 自带编码器的格式；WebP / HEIF / JPEG XL 在 WIC 里只有解码器，
// 故不在支持范围内。扩展名与显示文案统一由 screenshot.h 的
// ShotFormatExt / ShotFormatLabel 提供，不要在此处另写一份
// 注意：新格式只能追加到末尾，数值会写进 settings.json
enum ShotFormat
{
    ShotFormatPng  = 0,   // 无损，体积中等
    ShotFormatJpeg = 1,   // 有损，体积小（质量由 WIC 默认值决定，不可调）
    ShotFormatBmp  = 2,   // 未压缩，体积最大
    ShotFormatTiff = 3,   // 无损，兼容印刷软件
    ShotFormatGif  = 4,   // 256 色
    ShotFormatCount= 5
};

// 画面来源（Settings::captureSource 取值，新值只能追加）
enum CapSource
{
    CapMonitor = 0,   // 显示器（captureMonitorDevice 为空 = 主显示器）
    CapWindow  = 1,   // 指定窗口（HWND 会话内有效，不持久化）
    CapRegion  = 2,   // 区域（开始录制时框选，按所选区域原分辨率录制）
    CapSourceCount = 3
};

// 长截屏里「不随内容滚动的那部分」（固定页头/页脚/侧栏）在拼接图里的填充方式
// （Settings::longShotFill 取值）。新值只能追加
enum LongShotFill
{
    LongShotFillEdge  = 0,   // 边缘延展：把首屏该列的最后一像素往下拉（默认，最不突兀）
    LongShotFillSolid = 1,   // 纯色：取该列出现最多的颜色（适合纯色侧栏/背景）
    LongShotFillBlank = 2,   // 留白：填白色（适合要拿去二次排版、不希望有伪内容）
    LongShotFillCount = 3
};

// 截图翻译服务商（Settings::translateProvider 取值）。新值只能追加到末尾
enum TranslateProvider
{
    TransProviderZhipu = 0,        // 智谱 GLM（默认，免费 Flash 模型，长期免费）
    TransProviderBaidu = 1,        // 百度通用文本翻译（个人实名高级版 100 万字符/月）
    TransProviderNiuTrans = 2,     // 小牛翻译 v2（每日免费 20 万字符）
    TransProviderCustomOpenAI = 3, // 自定义 OpenAI 兼容接口（DeepSeek / 通义 / 本地 Ollama 等）
    TransProviderCount = 4
};

struct Settings
{
    // ---- 录制 ----
    std::wstring saveDir        = L"";   // 输出目录（空 = 首次运行时取桌面）
    std::wstring recordPattern  = L"录制_{date}_{time}";   // 不含扩展名
    int          fps            = 60;   // 15 / 24 / 25 / 30 / 50 / 60 / 120
    int          recResolution  = RecResNative;   // RecResolution：以分辨率决定画质
    int          bitrateMbps    = 0;    // 视频码率：0 = 按分辨率自动，否则 5..200 手动指定
    bool         hwEncode       = true; // 允许硬件加速编码（关闭则纯软件编码）
    bool         withSystemAudio= true; // 录制扬声器系统声音
    bool         withMic        = false;// 录制麦克风（与系统声音可各自独立开关）
    std::wstring sysAudioDevice = L"";  // 系统声音设备 ID（空 = 系统默认播放设备）
    std::wstring micDevice      = L"";  // 麦克风设备 ID（空 = 系统默认录音设备）
    int          sysVolume      = 100;  // 系统声音增益 %（0..200，100 = 原音量）
    int          micVolume      = 100;  // 麦克风增益 %（0..200，100 = 原音量）
    int          audioBitrate   = 192;  // AAC 音频码率 kbps：96 / 128 / 192 / 256
    // 系统声音与麦克风各写一条音轨（MP4 支持多音轨，后期可单独调音量/静音）。
    // 关闭时两路在写入前混成一条（默认，兼容性最好；单轨 MP4 到处能播）
    bool         dualAudio      = false;
    // 关键帧间隔（秒）：GOP = fps × gopSec。剪辑/推流/网页拖动定位都要求更密的关键帧，
    // 录屏默认 2 秒（体积与可拖动性折中）。取值 1..10
    int          gopSec         = 2;
    bool         includeCursor  = true; // 画面含鼠标指针
    int          captureSource  = CapMonitor; // CapSource：显示器 / 窗口 / 区域
    std::wstring captureMonitorDevice = L"";  // 显示器设备名（如 \\.\DISPLAY1，空 = 主显示器）
    int          recDelaySec    = 0;    // 开始录制前的延时秒数（0 = 立即）
    bool         openFolderAfterRec = false;  // 录制保存完成后打开文件位置
    // 分段录制（分钟）：0 = 不分段。到点自动结束当前分片并接着录下一片，
    // 每个分片都是独立可播的 MP4。崩溃/断电最多损失当前这一片，
    // 长时间录制也不会因为一个损坏的索引丢掉整段。取值 0/10/30/60
    int          segmentMin     = 0;
    // 录制中在屏幕角落显示悬浮控制条（计时 / 暂停 / 麦克风静音 / 停止）
    bool         showOverlayBar = true;
    // 视频编码格式（RecVideoCodec：0=H.264 1=HEVC 2=AV1）。HEVC/AV1 需要系统
    // 装了对应编码器（MFT），界面按 ProbeCodecSupport 的结果置灰不可用项
    int          videoCodec     = 0;
    // 崩溃容忍容器：用分片 MP4（fMP4）写盘，索引周期性落盘，进程被强杀/断电后
    // 文件通常仍可播放。代价是个别老播放器不认 fMP4，故默认关闭
    bool         fragmentedMp4  = false;
    // ---- MP4 导出动态 GIF（纯 WIC + MF，见 recorder/gif_export.h）----
    // GIF 无音轨、256 色有损；参数只影响导出，不影响 MP4 录制
    int          gifFpsPreset   = 0;    // 0=10fps(10cs) 1=12.5fps(8cs) 2=20fps(5cs)
    int          gifWidth       = 640;  // 目标宽度（等比缩小不放大）：480 / 640 / 960 / 1280
    int          gifMaxSeconds  = 30;   // 最长导出秒数：10 / 30 / 60 / 0(不限)

    // ---- 音频增强（麦克风链路，见 src/audio/audio_fx.h）----
    bool         micAgc         = false;  // 自动增益（AGC）
    bool         micDenoise     = true;   // 噪声抑制（高通 + 噪声门）
    bool         micEchoSuppress= false;  // 回声抑制（半双工侧链衰减，不是回声消除）
    int          audioOffsetMs  = 0;      // 音画偏移（毫秒，-200..200，正数 = 音频延后）

    // ---- 实时标注（见 src/ui/live_annot.h）----
    std::wstring hotkeyAnnot    = L"Ctrl+Shift+A";  // 显示/隐藏实时标注层
    int          liveAnnotTool  = 0;   // LiveAnnotTool
    int          liveAnnotColor = 0;   // 调色板索引（与标注编辑器同源）

    // ---- 截图 ----
    std::wstring shotDir        = L"";   // 空 = 跟随 saveDir
    std::wstring shotPattern    = L"截图_{date}_{time}";
    // 截图输出去向完全由快捷操作栏的按钮决定（复制 / 保存 / 另存为 / 标注 / 识别 / 分享），
    // 不再有「保存为文件」「复制到剪贴板」「显示快捷操作栏」三个开关。
    // 唯一保留的开关是「保存后自动复制」：点保存/另存为写盘成功后是否顺手进剪贴板
    bool         shotAutoCopy   = true;  // 保存成功后自动复制到剪贴板
    int          shotFormat     = ShotFormatPng;   // 保存格式：ShotFormat
    // 标注编辑器上次使用的样式（跨会话保留，取值见 screenshot/annotate.h）
    int          shotAnnotTool  = 0;     // AnnotateTool
    int          shotAnnotColor = 0;     // 调色板索引
    int          shotAnnotWidth = 1;     // 线宽档位索引

    // ---- 截图翻译（见 src/translate/translate.h）----
    int          translateProvider   = TransProviderZhipu;  // TranslateProvider：默认智谱
    // 目标语言用字符串键存（zh-Hans / zh-Hant / en / ja / ko），不受枚举插值规则影响
    std::wstring translateTargetLang = L"zh-Hans";
    // 系统 OCR 识别语言 tag（如 zh-Hans / en-US / ja）：空 = 默认中文优先退回用户语言
    std::wstring ocrLangTag          = L"";
    bool         transBaiduAdvanced  = false; // 百度已完成个人实名并切换为高级版（影响分段长度与限速间隔）

    // API 密钥：内存与设置页编辑用明文，落盘 settings.json 时一律经 DPAPI 加密为 Base64
    // （*KeyEnc 字段本身就是密文 Base64，settings.json 中绝不出现明文 Key）
    std::wstring transZhipuKeyEnc;
    std::wstring transZhipuModel     = L"glm-4.7-flash"; // 免费模型换代时可在设置页修改
    std::wstring transBaiduAppId;                       // APP ID（非敏感标识，明文存）
    std::wstring transBaiduKeyEnc;                      // 百度密钥（DPAPI 密文）
    std::wstring transNiuAppId;                         // 小牛 AppId（明文）
    std::wstring transNiuKeyEnc;                        // 小牛 APIKey（DPAPI 密文）
    std::wstring transCustomUrl;                        // 自定义 OpenAI 兼容接口地址
    std::wstring transCustomKeyEnc;                     // 自定义接口 Key（可空，如本地 Ollama）
    std::wstring transCustomModel;                      // 自定义接口模型名

    // 本地月度用量估算（仅统计本机成功的源文本字符数，跨月自动清零，不能替代云控制台账单）
    std::wstring transUsageMonth;      // 形如 "2026-12"，空 = 未统计过
    int          transUsageChars    = 0;    // 0..2000000000
    int          transMonthlyLimitK = 0;    // 本地月度软上限（千字符，0 = 不限制）

    // ---- 快捷键 ----
    // 默认全部 Ctrl+Shift+字母：Ctrl+Alt+* 与大量 IDE / 输入法 / 显卡驱动工具冲突，
    // 而 Ctrl+Shift+字母在 Windows 上几乎没人注册成全局热键
    std::wstring hotkeyCapture  = L"Ctrl+Shift+S";  // 区域截图（占用则回退 Win+Shift+S）
    std::wstring hotkeyRecord   = L"Ctrl+Shift+R";  // 开始/停止录制
    std::wstring hotkeyShow     = L"Ctrl+Shift+C";  // 显示主窗口
    std::wstring hotkeyPause    = L"Ctrl+Shift+P";  // 暂停 / 继续录制
    std::wstring hotkeyLongShot = L"Ctrl+Shift+L";  // 长截屏（滚动截图）
    std::wstring hotkeyTranslate= L"Ctrl+Shift+T";  // 区域截屏翻译（新键，不参与旧默认迁移）
    // 快捷键方案的迁移版本：0/1 = 老的 Ctrl+Alt 默认值，2 = Ctrl+Shift。
    // 默认必须是 0：旧配置文件里根本没有这个键，读到的是成员默认值，
    // 写成 2 会让「老配置」被误判成「已迁移过」，Ctrl+Alt 那套默认值永远搬不过来。
    // 只在加载时做一次代际迁移，避免每次启动都把用户手动改回的组合搬走
    int          hotkeyScheme   = 0;

    // ---- 长截屏 ----
    // 静止区（页头/页脚/侧栏这类不随滚动变化的列）在拼接结果里怎么填。
    // 详见 LongShotFill 与 screenshot/longshot.h
    int          longShotFill   = LongShotFillEdge;

    // ---- 通用 ----
    bool         autoStart      = false; // 开机自动启动（实际生效以注册表 HKCU Run 为准）

    // ---- 更新（core/update.h）----
    bool         updateAutoCheck = true; // 启动时静默检查更新（最短间隔 24h）
    long long    updateLastCheck = 0;    // 上次检查时刻（Unix 秒，0 = 从未检查）
    std::wstring updateSkipTag   = L"";  // 用户选择忽略的版本（tag_name，如 v1.2.0）

    // ---- 界面 ----
    int          lastPage       = 0;    // 0=截屏 1=录屏
    bool         darkMode       = true; // true=深色 false=浅色
    int          windowW        = 1080;
    int          windowH        = 700;
};

// settings.json 完整路径（位于 exe 同级，向上最多 5 层查找已有数据目录）
std::wstring SettingsFilePath();
// 读取；文件不存在时返回 false 并保持 s 为默认值
bool LoadSettings(Settings& s);
// 原子写入（先写 .tmp 再 MoveFileEx 覆盖）
bool SaveSettings(const Settings& s);
// 补全空字段（首次运行：目录取桌面）
void FillDefaults(Settings& s);
// 由画面源尺寸 + 档位算出实际编码尺寸：等比缩放、只缩不放、宽高向下取偶（H.264 要求）
void RecordOutputSize(unsigned srcW, unsigned srcH, int preset,
                      unsigned& outW, unsigned& outH);
// 按输出分辨率给出推荐码率（Mbps）：分辨率越高码率越高
int RecordBitrateMbps(unsigned outW, unsigned outH);
// 实际使用的视频码率：Settings::bitrateMbps > 0 时取手动值，否则按分辨率自动。
// 录制入口与界面上的体积预估必须共用本函数，否则两者会显示不一致
int ResolveRecordBitrateMbps(const Settings& s, unsigned outW, unsigned outH);
// 按当前设置预览最终输出路径（seq=1 便于观察）
std::wstring PreviewRecordPath(const Settings& s);
std::wstring PreviewShotPath(const Settings& s);
