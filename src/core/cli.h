#pragma once
// 无界面命令行自动化（--record / --shot）：供 CI / 批处理录屏与截图。
//
// 集成方式（main.cpp 的 wWinMain 最开头，**必须排在单实例互斥量与 LogInit 之前**）：
//     if (const int cliCode = CliRunFromCommandLine(); cliCode >= 0)
//         return cliCode;
// 返回 -1 表示「不是命令行模式」，调用方继续走 GUI 流程。
// 为什么必须在单实例互斥量之前：GUI 常驻托盘时再跑一次 CLI 录制，若先抢互斥量
// 会被判定成「已有实例」直接退出，命令什么都不做。
//
// 设计要点：
// - 不依赖 ImGui / 主窗口 / AppState：自己建 D3D11 设备、自己开 WGC 会话，
//   复用 capture / recorder / audio / mixer / screenshot / settings / log 模块。
// - 命中 CLI 后 wWinMain 直接返回：不建窗口、不注册托盘与热键、不装崩溃处理器。
// - 参数解析（CliParse）与执行（CliRun）分离，便于单独测试与 lead 侧集成。
// - 输出约定：**结果路径写 stdout**（一行，UTF-8，便于脚本直接取）；
//   进度、告警与错误写 stderr。GUI 子系统进程会主动 AttachConsole(父进程) 后输出，
//   因此从 cmd 里直接调用也能看到文字（cmd 不会等 GUI 进程，取结果请用文件或等待）。
// - 退出码见 CliExitCode；被 Ctrl+C 中止时会尽量把已写入的 MP4 Finalize 完整
//   （退出码 6，文件路径仍打印到 stdout）。
//
// 参数表（--help 也会打印同一份）：
//   --record             录制到 MP4
//   --shot               抓取一帧保存为图片
//   --longshot           长截屏：自动滚动并拼接成一整张长图（与 --shot/--record 互斥）
//   --out <路径>         输出文件；缺省按 settings.json 的目录/模板与当前时间命名
//   --source <来源>      monitor（默认）| window | region
//   --title <子串>       --source window 时按标题子串找窗口（不区分大小写）
//   --region x,y,w,h     --source region 的裁剪区域（相对所捕获显示器左上角的像素）
//   --duration <秒>      录制时长；0（默认）= 直到 Ctrl+C / 进程被终止
//   --fps <帧率>         1..240；缺省用 settings.json 的 fps
//   --system-audio       录制系统声音（扬声器 Loopback）
//   --mic                录制麦克风
//   -h / --help          打印用法
//   --version            打印版本
#include <string>

struct CliOptions
{
    bool record = false;          // --record
    bool shot   = false;          // --shot
    bool longShot = false;        // --longshot（滚动截图，自动拼接）
    std::wstring out;             // --out <路径>（.mp4 或 .png/.jpg…；缺省则自动按时间命名到桌面）
    std::wstring source;          // --source monitor|window|region
    std::wstring title;           // --title <窗口标题子串>（source=window 时按标题找窗口）
    int  durationSec = 0;         // --duration <秒>（0 = 直到按 Ctrl+C / 进程被终止）
    int  fps = 0;                 // --fps <帧率>（0 = 用 settings.json 的值）
    int  region[4] = {0,0,0,0};   // --region x,y,w,h（source=region）
    bool systemAudio = false;     // --system-audio
    bool mic = false;             // --mic
};

// 进程退出码（CliRun 的返回值）
enum CliExitCode
{
    CliExitOk         = 0,   // 成功
    CliExitUsage      = 1,   // 参数错误 / 参数组合不合法
    CliExitInit       = 2,   // 初始化失败（COM / 日志 / MF / D3D11 设备）
    CliExitCapture    = 3,   // 捕获启动失败或取不到画面（找不到窗口 / 5 秒无首帧）
    CliExitRecord     = 4,   // 录制/编码失败（Recorder::Init 失败、画面尺寸变化等）
    CliExitSave       = 5,   // 输出失败（目录不可用、存图失败、文件为 0 字节）
    CliExitAborted    = 6,   // 被 Ctrl+C / 中断信号中止（文件已尽量 Finalize）
    CliExitDeviceLost = 7,   // GPU 设备丢失（TDR / 驱动重置）
};

// 解析命令行。仅当出现 --record / --shot 时返回 true（= 命令行模式）并填充 o。
// 参数有误时仍返回 true（调用方据此进入 CLI 分支），错误文本留在内部由 CliRun
// 打印并返回 CliExitUsage —— 这样「GUI 被别的参数启动」不会被误判成 CLI 模式。
bool CliParse(int argc, wchar_t** argv, CliOptions& o);

// 执行一次命令行任务，返回进程退出码。阻塞到任务结束（录制按 --duration 或 Ctrl+C）。
// 自行完成：控制台挂接、DPI 感知、CoInitializeEx(MTA)、日志、MFStartup、
// D3D11 设备、WGC 会话、编码/音频链路与收尾（Finalize / LogShutdown / CoUninitialize）。
int CliRun(const CliOptions& o);

// 便捷入口：用 GetCommandLineW 解析并执行。返回 -1 = 不是命令行模式（继续 GUI）。
int CliRunFromCommandLine();

// 打印用法（stdout）
void CliPrintUsage();
