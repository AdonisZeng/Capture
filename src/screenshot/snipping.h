#pragma once
// 区域框选遮罩：全屏置顶分层窗口显示冻结帧，鼠标拖拽确定截图区域
//
// 交互规约（与截屏页说明一致）：
//   windowPick = true（截屏）：
//     移动鼠标        -> 自动高亮光标下的窗口
//     单击（位移小于阈值）-> 截取高亮窗口；无高亮窗口（桌面空白）时截整屏
//     Ctrl+单击       -> 无视高亮窗口，始终截整屏
//     按住左键拖出矩形 -> 截取该区域（位移超过阈值即切换到框选）
//   windowPick = false（区域录制等）：
//     单击 -> 整屏；拖拽 -> 选区（保持原有行为）
//   松手后选区进入「可调整态」，不立即定死：
//     拖四角 / 四边中点的手柄 -> 缩放选区
//     拖选区内部             -> 整体平移选区
//     点选区外空白           -> 重新拉一个选区
//     方向键                 -> 微调右下角（Shift 步进 10px）
//   确认：截图流程（actionBar=true）显示快捷操作栏，点按钮即确认；
//         区域录制（actionBar=false）按回车 / 双击选区内部确认。
//   调整选区会使之前的标注结果失效（标注图形与选区已不对应，按原始帧还原）。
//   Esc / 右键 -> 取消
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11.h>
#include <functional>
#include "screenshot/screenshot.h"

struct AnnotateStyle;   // 定义见 screenshot/annotate.h

// 快捷操作栏动作。截图流程固定启用操作栏（区域录制不启用，其 action 恒为 None），
// 截图结果去向完全由这里决定，不再有「保存为文件 / 复制到剪贴板」之类的预设开关
enum class SnipAction
{
    None = 0,     // 未启用快捷操作栏（区域录制等非截图流程）
    Copy,         // 复制到剪贴板（不落盘）
    Save,         // 保存到设置里的输出目录（文件名按模板 + 自动去重）
    SaveAs,       // 另存为：弹文件对话框由用户选路径
    Ocr,          // 文字识别
    ShareWeChat,  // 分享到微信
    ShareQQ,      // 分享到 QQ
    Annotate,     // 进入标注编辑器（标注完成后再弹一次快捷操作栏）
    Pin,          // 贴图置顶：把选区图片做成一个置顶小窗浮在桌面上（可拖动/滚轮缩放/双击关闭）
    Translate,    // 区域翻译：OCR + 云端翻译（参数只追加到末尾）
};

struct SnipSelection
{
    bool ok = false;          // true = 用户已确认；false = 取消或初始化失败
    bool fullScreen = false;  // 单击桌面空白处得到的整屏选区（区域内无窗口时）
    RECT px{};                // 相对帧左上角的像素坐标，左/上含，右/下不含
    SnipAction action = SnipAction::None;  // 快捷操作栏选择的功能
    // 用户走过「标注」时置 true，此时 edited 才是最终图像（尺寸与 px 一致），
    // 调用方应优先使用它，而不是自己再从帧里裁剪
    bool annotated = false;
    ImageBGRA edited;

    // 选区在虚拟屏坐标系里的矩形（屏幕物理像素）。
    // 长截屏必须用它去重新开捕获会话，仅靠 px（相对帧）无法定位屏幕上的位置。
    // 帧来源与虚拟屏坐标不一致时（窗口捕获等）该值可能为全 0，调用方需判空
    RECT screenPx{};
    // 框选时命中的目标窗口（单击选窗口时非空；拖拽选区时为光标下最上层窗口或空）。
    // 长截屏目前统一用「显示器捕获 + 裁剪」，此字段仅供调用方记录/日志用
    HWND targetWnd = nullptr;
};

// 模态运行框选：内部自建窗口并跑消息循环，返回前已完成窗口与 GDI 资源销毁。
// frame 为遮罩底图，调用方须先隐藏主窗口并取到不含自身窗口的最新帧。
// windowPick = true 时启用「悬停识别窗口 + 单击截窗口」；区域录制传 false 保持原行为。
// actionBar = true 时松手不立即返回，而是在选区右下角显示快捷操作栏
// （复制 / 保存 / 另存为 / 标注 / 文字识别 / 分享 / ×），用户点按钮后才返回；
// 截图流程恒传 true，区域录制传 false。
// annotStyle 为标注编辑器上次的样式（可为 nullptr，此时不持久化也不影响功能），
// 标注过程中用户改动会回写到该对象。
// srcRect 为 frame 在虚拟屏坐标系里的矩形（来源显示器或来源窗口的屏幕矩形，
// 由调用方从 ScreenCapture::SourceRect() 取得；取不到传 nullptr）。
//   多屏时冻结帧必须按它摆放：硬套主显示器矩形会让底图与选区整体错位，
//   窗口来源更会被拉伸铺满主屏。为空时退回「按主显示器摆放」的旧行为。
// device 为共享的 D3D11 设备，供「长截屏」在遮罩内部重开捕获会话用；
//   传 nullptr 时操作栏的「长截屏」按钮仍显示，但点下去只会提示不可用。
// longShotFill 为长截屏静止区（页头/页脚/侧栏）填充方式，取 settings.h 的 LongShotFill。
// autoLongShot = true（热键入口）时，选区一确认就直接跑长截屏，不用再点操作栏按钮；
//   跑完仍回到操作栏让用户选复制/保存/另存为。
// suspendPreview / resumePreview：长截屏要在同一台显示器上另开 WGC 会话，
//   而调用方的预览会话此时还开着——两个会话同时拍同一台显示器时后开的那个
//   拿不到帧（表现为「一直等首帧」）。故引擎运行期间要先停预览、跑完再恢复。
//   两个回调都可为 nullptr（区域录制等场景本来就没预览）。
// autoTranslate = true（截屏翻译热键入口）时，选区一确认（松手/单击窗口）就直接返回
//   SnipAction::Translate，由调用方走 OCR + 翻译流程，不弹操作栏再等用户点一次。
bool RunSnipping(HINSTANCE hinst, const ImageBGRA& frame, SnipSelection& out,
                 bool windowPick, bool actionBar = false,
                 AnnotateStyle* annotStyle = nullptr, const RECT* srcRect = nullptr,
                 ID3D11Device* device = nullptr, int longShotFill = 0,
                 bool autoLongShot = false,
                 std::function<void()> suspendPreview = nullptr,
                 std::function<void()> resumePreview = nullptr,
                 bool autoTranslate = false);
