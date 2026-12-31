#ifndef CAPTURE_RESOURCE_H
#define CAPTURE_RESOURCE_H

// 资源 ID 定义：Capture.rc（RC 编译器）与 C++ 代码共用，两侧必须保持一致。
// 注意：本文件只允许出现 ASCII 字符与预处理器宏，禁止 C++ 语法。
#define IDI_CAPTURE 101   // 应用主图标（ico/Capture.ico，含 16~256 多档尺寸）

// 区域截屏操作栏图标（img/bar_icons/*.png，已由 tools/prepare_bar_icons.py 统一为白色蒙版 PNG）
// 运行时从 exe 资源内解码，发布单文件 exe 无需附带外部图片目录
#define IDR_BAR_COPY       201
#define IDR_BAR_SAVE       202
#define IDR_BAR_SAVE_AS    203
#define IDR_BAR_MOSAIC     204
#define IDR_BAR_ANNOTATE   205
#define IDR_BAR_OCR        206
#define IDR_BAR_TRANSLATE  207
#define IDR_BAR_SHARE      208
#define IDR_BAR_PIN        209
#define IDR_BAR_LONGSHOT   210
#define IDR_BAR_CLOSE      211
#define IDR_BAR_WECHAT     212
#define IDR_BAR_QQ         213

#endif   // CAPTURE_RESOURCE_H
