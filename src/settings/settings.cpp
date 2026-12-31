#include "settings.h"
#include "core/util.h"
#include "core/log.h"
#include "screenshot/screenshot.h"   // ShotFormatExt：预览路径的扩展名与实际编码同源
#include "screenshot/annotate.h"     // 标注样式的取值范围与界面同源
#include <windows.h>
#include <cstdio>
#include <cstdlib>
#include <ctime>      // time：校验 updateLastCheck 不落在未来
#include <vector>

// ---------------------------------------------------------------------------
// 极简 JSON 读写：仅支持「扁平对象 + 字符串/数字/布尔」，无依赖、无转义数组
// ---------------------------------------------------------------------------
namespace {

std::string JsonEscape(const std::wstring& s)
{
    std::string out;
    out.reserve(s.size() * 2 + 8);
    for (wchar_t c : s)
    {
        switch (c)
        {
        case L'\\': out += "\\\\"; break;
        case L'"':  out += "\\\""; break;
        case L'\n': out += "\\n";  break;
        case L'\r': out += "\\r";  break;
        case L'\t': out += "\\t";  break;
        default:
            if (c < 0x20)
            {
                char buf[8] = {};
                sprintf_s(buf, "\\u%04x", (unsigned)c);
                out += buf;
            }
            else
            {
                // wchar_t -> UTF-8 逐字符（设置项均为 BMP 内字符）
                char buf[4] = {};
                int n = WideCharToMultiByte(CP_UTF8, 0, &c, 1, buf, 4, nullptr, nullptr);
                out.append(buf, n);
            }
            break;
        }
    }
    return out;
}

// 两阶段：原始字节先累积到 utf8 缓冲，转义出现（或字符串结束）时整批解码成宽字符。
// 严禁按单个字节调用 MultiByteToWideChar：多字节序列被拆开后每次输入都是不完整序列，
// 会返回 U+FFFD，中文全部变成问号（实测 "录制" -> "??????"）。
std::wstring JsonUnescape(const std::string& s)
{
    std::wstring out;
    out.reserve(s.size());
    std::string utf8;   // 已累积、尚未解码的原始 UTF-8 片段

    // 把累积的原始字节一次性解成宽字符并追加
    auto flush = [&]()
    {
        if (utf8.empty())
            return;
        int n = MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), (int)utf8.size(), nullptr, 0);
        if (n > 0)
        {
            std::wstring w((size_t)n, L'\0');
            MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), (int)utf8.size(), &w[0], n);
            out.append(w);
        }
        utf8.clear();
    };

    for (size_t i = 0; i < s.size(); ++i)
    {
        if (s[i] != '\\' || i + 1 >= s.size())
        {
            utf8.push_back(s[i]);   // 原始字节，交给 flush 整批处理
            continue;
        }
        char c = s[++i];
        switch (c)
        {
        case 'n': flush(); out.push_back(L'\n'); break;
        case 'r': flush(); out.push_back(L'\r'); break;
        case 't': flush(); out.push_back(L'\t'); break;
        case 'u':
        {
            flush();   // \uXXXX 直接产出宽字符，先把前面的原始字节解掉以保证顺序
            if (i + 4 < s.size())
            {
                unsigned code = (unsigned)strtoul(s.substr(i + 1, 4).c_str(), nullptr, 16);
                i += 4;
                if (code >= 0xD800 && code <= 0xDBFF && i + 6 < s.size() &&
                    s[i + 1] == '\\' && s[i + 2] == 'u')
                {
                    unsigned low = (unsigned)strtoul(s.substr(i + 3, 4).c_str(), nullptr, 16);
                    if (low >= 0xDC00 && low <= 0xDFFF)
                    {
                        code = 0x10000 + ((code - 0xD800) << 10) + (low - 0xDC00);
                        i += 6;
                    }
                }
                if (code < 0x10000)
                    out.push_back((wchar_t)code);
                else
                {
                    code -= 0x10000;
                    out.push_back((wchar_t)(0xD800 + (code >> 10)));
                    out.push_back((wchar_t)(0xDC00 + (code & 0x3FF)));
                }
            }
            break;
        }
        default: flush(); out.push_back((wchar_t)(unsigned char)c); break;
        }
    }
    flush();   // 收尾：尾部若还有未解码的原始字节必须补解
    return out;
}

// 去掉字符串两侧空白
std::string Trim(const std::string& s)
{
    size_t b = s.find_first_not_of(" \t\r\n");
    if (b == std::string::npos)
        return "";
    size_t e = s.find_last_not_of(" \t\r\n");
    return s.substr(b, e - b + 1);
}

struct Cursor
{
    const char* p;
    const char* end;

    void SkipWs() { while (p < end && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) ++p; }
    bool Eat(char c)
    {
        SkipWs();
        if (p < end && *p == c) { ++p; return true; }
        return false;
    }
    // 读 "key" 或 key（双引号可选）
    bool ReadKey(std::string& out)
    {
        SkipWs();
        bool quoted = (p < end && *p == '"');
        if (quoted) ++p;
        std::string k;
        while (p < end && *p != '"' && *p != ':' && *p != '\n')
            k.push_back(*p++);
        if (quoted && p < end && *p == '"') ++p;
        if (!Eat(':')) return false;
        out = Trim(k);
        return true;
    }
    bool ReadString(std::string& out)
    {
        SkipWs();
        if (p >= end || *p != '"') return false;
        ++p;
        std::string v;
        while (p < end && *p != '"')
        {
            if (*p == '\\' && p + 1 < end) { v.push_back(*p++); }
            v.push_back(*p++);
        }
        if (p < end) ++p;
        out = v;
        return true;
    }
    bool ReadScalar(std::string& out)
    {
        SkipWs();
        std::string v;
        while (p < end && *p != ',' && *p != '}' && *p != '\n')
            v.push_back(*p++);
        out = Trim(v);
        return !out.empty();
    }
};

}   // namespace

// ---------------------------------------------------------------------------
// 路径 / 读写
// ---------------------------------------------------------------------------
std::wstring SettingsFilePath()
{
    // 固定落在数据根目录下的 config\：优先 exe 同级（便携），exe 目录不可写时
    // 由 DataRootDir() 回退到 %APPDATA%\Capture。见 core/util.h 的说明。
    return DataSubDir(L"config") + L"\\settings.json";
}

namespace {
void ClampInt(int& v, int lo, int hi, int fallback)
{
    if (v < lo || v > hi) v = fallback;
}

// 快捷键默认值的代际迁移（一次性，靠 hotkeyScheme 记版本）。
// 老版本的默认组合是 Ctrl+Alt+S/R/C/P/A，与大量 IDE、输入法、显卡驱动工具冲突，
// 现统一改成 Ctrl+Shift+同字母。用户在设置页手工改过的组合（不等于旧默认值）
// 一律保留 —— 只把「还是旧默认值」的那几项搬过去，否则升级会把用户的自定义抹掉。
// 迁移只做一次：如果每次加载都跑，用户特意把某项改回 Ctrl+Alt+S 也会在下次启动
// 被强行搬走，等于设置页改不动
constexpr int kHotkeySchemeCurrent = 2;

void MigrateHotkeyLegacy(std::wstring& hk, const wchar_t* oldDefault,
                         const wchar_t* newDefault)
{
    if (_wcsicmp(hk.c_str(), oldDefault) == 0)
        hk = newDefault;
}

void MigrateHotkeys(Settings& s)
{
    if (s.hotkeyScheme >= kHotkeySchemeCurrent)
        return;
    MigrateHotkeyLegacy(s.hotkeyCapture, L"Ctrl+Alt+S", L"Ctrl+Shift+S");
    MigrateHotkeyLegacy(s.hotkeyRecord,  L"Ctrl+Alt+R", L"Ctrl+Shift+R");
    MigrateHotkeyLegacy(s.hotkeyShow,    L"Ctrl+Alt+C", L"Ctrl+Shift+C");
    MigrateHotkeyLegacy(s.hotkeyPause,   L"Ctrl+Alt+P", L"Ctrl+Shift+P");
    MigrateHotkeyLegacy(s.hotkeyAnnot,   L"Ctrl+Alt+A", L"Ctrl+Shift+A");
    s.hotkeyScheme = kHotkeySchemeCurrent;
    LOG_INFO(L"快捷键已迁移到 Ctrl+Shift 方案（原 Ctrl+Alt 默认值）");
}
}   // namespace

void FillDefaults(Settings& s)
{
    // 老配置里没有 hotkeyScheme（读到的是成员默认值 0 = 未迁移），
    // 先跑一次代际迁移再补默认值：顺序反过来的话，空字段会被填成新默认值，
    // 迁移就永远看不出「这项原来是老默认值」
    MigrateHotkeys(s);
    if (s.saveDir.empty())
        s.saveDir = DesktopDir();
    // shotDir 为空 = 跟随 saveDir（见 SaveSettings 的注释与 ShotOutputDir()）。
    // 这里刻意不把它填成 saveDir：填了之后「跟随」就变成一次性快照，
    // 用户以后改录屏目录，截图仍写进旧目录，而界面上看不出任何区别
    if (s.recordPattern.empty())
        s.recordPattern = L"录制_{date}_{time}";
    if (s.shotPattern.empty())
        s.shotPattern = L"截图_{date}_{time}";
    if (s.hotkeyCapture.empty())  s.hotkeyCapture  = L"Ctrl+Shift+S";
    if (s.hotkeyRecord.empty())   s.hotkeyRecord   = L"Ctrl+Shift+R";
    if (s.hotkeyShow.empty())     s.hotkeyShow     = L"Ctrl+Shift+C";
    if (s.hotkeyPause.empty())    s.hotkeyPause    = L"Ctrl+Shift+P";
    if (s.hotkeyAnnot.empty())    s.hotkeyAnnot    = L"Ctrl+Shift+A";
    if (s.hotkeyLongShot.empty()) s.hotkeyLongShot = L"Ctrl+Shift+L";
    if (s.hotkeyTranslate.empty()) s.hotkeyTranslate = L"Ctrl+Shift+T";
    ClampInt(s.translateProvider, 0, TransProviderCount - 1, TransProviderZhipu);
    if (s.translateTargetLang != L"zh-Hans" && s.translateTargetLang != L"zh-Hant" &&
        s.translateTargetLang != L"en" && s.translateTargetLang != L"ja" &&
        s.translateTargetLang != L"ko")
        s.translateTargetLang = L"zh-Hans";
    if (s.transZhipuModel.empty())
        s.transZhipuModel = L"glm-4.7-flash";
    ClampInt(s.transUsageChars, 0, 2000000000, 0);
    ClampInt(s.transMonthlyLimitK, 0, 1000000, 0);
    ClampInt(s.fps, 15, 120, 60);
    ClampInt(s.recResolution, 0, RecResCount - 1, RecResNative);
    ClampInt(s.bitrateMbps, 0, 200, 0);
    // 0 = 按分辨率自动，否则约定为 5..200 Mbps。手改成 1~4 会得到一个画质不可用
    // 的文件（且界面预估会如实显示这个离谱的小码率），按「自动」处理更合理
    if (s.bitrateMbps > 0 && s.bitrateMbps < 5)
        s.bitrateMbps = 0;
    ClampInt(s.audioBitrate, 64, 320, 192);
    // GOP 1..10 秒：0 或负数会让 MF 的关键帧间隔退化（可能每帧都是 I 帧），
    // 过大则拖动定位非常迟钝，都不该从手改配置里生效
    ClampInt(s.gopSec, 1, 10, 2);
    // 分段只支持固定几档；手改出来的其它值按「不分段」处理，避免出现 3 秒一片
    if (s.segmentMin != 0 && s.segmentMin != 10 &&
        s.segmentMin != 30 && s.segmentMin != 60)
        s.segmentMin = 0;
    ClampInt(s.sysVolume, 0, 200, 100);
    ClampInt(s.micVolume, 0, 200, 100);
    ClampInt(s.captureSource, 0, CapSourceCount - 1, CapMonitor);
    ClampInt(s.recDelaySec, 0, 30, 0);
    ClampInt(s.shotFormat, 0, ShotFormatCount - 1, ShotFormatPng);
    ClampInt(s.shotAnnotTool,  0, AnnotateToolCount - 1,      0);
    ClampInt(s.shotAnnotColor, 0, AnnotateColorCount() - 1,   0);
    ClampInt(s.shotAnnotWidth, 0, AnnotateWidthCount() - 1,   1);
    // 长截屏静止区填充方式（LongShotFill 共 3 项）
    ClampInt(s.longShotFill, 0, LongShotFillCount - 1, LongShotFillEdge);
    // 编码格式：0=H.264 1=HEVC 2=AV1（RecVideoCodec）。本机没有该格式编码器时
    // 录制入口会回退 H.264，故这里只做取值范围钳制
    ClampInt(s.videoCodec, 0, 2, 0);
    ClampInt(s.gifFpsPreset, 0, 2, 0);
    if (s.gifWidth != 480 && s.gifWidth != 640 && s.gifWidth != 960 && s.gifWidth != 1280)
        s.gifWidth = 640;
    if (s.gifMaxSeconds != 0 && s.gifMaxSeconds != 10 &&
        s.gifMaxSeconds != 30 && s.gifMaxSeconds != 60)
        s.gifMaxSeconds = 30;
    // 音画偏移 ±200ms：正数 = 音频延后（USB 麦克风常见固定延迟）
    ClampInt(s.audioOffsetMs, -200, 200, 0);
    // 实时标注样式（LiveAnnotTool 共 5 项、调色板 8 色，与标注编辑器同源）
    ClampInt(s.liveAnnotTool, 0, 4, 0);
    ClampInt(s.liveAnnotColor, 0, 7, 0);
    ClampInt(s.lastPage, 0, 3, 0);
    ClampInt(s.windowW, 900, 3840, 1080);
    ClampInt(s.windowH, 600, 2160, 700);
    // 上次检查时刻必须落在 (0, 现在]：负数与「未来的时间戳」都要归零。
// 未来值（系统时间回拨、手改配置）会让 now - updateLastCheck 恒为负，
// 距上次检查永远达不到 24h，自动检查被永久饿死且没有任何提示
    if (s.updateLastCheck < 0 || s.updateLastCheck > (long long)time(nullptr) + 3600)
        s.updateLastCheck = 0;
}

// 配置缺失或损坏时的兜底：先写一份默认配置，让文件「存在」这件事对后续代码是恒真的
//（否则每次启动都要走一遍「文件不存在」的分支，而 SaveSettings 的失败会被静默吞掉）。
// 损坏时先把原文件留一份 .bak：用户手改坏 JSON 的场景下不能连旧设置一起丢。
void RecreateWithDefaults(Settings& s)
{
    const std::wstring path = SettingsFilePath();
    if (GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES &&
        !CopyFileW(path.c_str(), (path + L".bak").c_str(), FALSE))
        LOG_WARN(L"旧配置备份失败(0x%08lX): %s", GetLastError(), path.c_str());

    s = Settings();      // 从零开始，不带上次解析出的半截值
    FillDefaults(s);
    if (!SaveSettings(s))
        LOG_WARN(L"默认配置写入失败, 本次运行结束时可能丢失设置: %s", path.c_str());
    else
        LOG_INFO(L"已写入默认配置: %s", path.c_str());
}

bool LoadSettings(Settings& s)
{
    std::wstring path = SettingsFilePath();
    FILE* f = _wfsopen(path.c_str(), L"rb", _SH_DENYNO);
    if (!f)
    {
        LOG_INFO(L"未找到配置文件, 按默认值初始化: %s", path.c_str());
        RecreateWithDefaults(s);
        return false;
    }
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (size <= 0 || size > 4 * 1024 * 1024)
    {
        fclose(f);
        LOG_WARN(L"配置文件大小异常(%ld 字节), 已重建为默认配置", size);
        RecreateWithDefaults(s);
        return false;
    }
    std::vector<char> buf((size_t)size + 1, 0);
    size_t got = fread(buf.data(), 1, (size_t)size, f);
    fclose(f);
    buf[got] = '\0';
    // 跳过 UTF-8 BOM
    const char* begin = buf.data();
    if (got >= 3 && (unsigned char)begin[0] == 0xEF &&
        (unsigned char)begin[1] == 0xBB && (unsigned char)begin[2] == 0xBF)
        begin += 3;

    Cursor cur{ begin, buf.data() + got };
    if (!cur.Eat('{'))
    {
        LOG_WARN(L"配置文件格式错误(缺少 '{'), 已重建为默认配置");
        RecreateWithDefaults(s);
        return false;
    }

    int parsed = 0;
    // 旧配置迁移：1.1.0 及更早有三个截图开关（shotSaveFile / shotCopyClip /
    // shotActionBar），1.2.0 起全部移除，只留 shotAutoCopy。旧文件里没有新键时，
    // 用旧的「复制到剪贴板」当新开关初值，用户原来的习惯不至于被重置成默认值
    bool sawAutoCopy = false, sawOldCopyClip = false, oldCopyClip = false;
    // 第一个键之前没有逗号，故不能无条件 Eat(',')：那样光标停在 '"' 上，
    // 逗号与 '}' 都吃不到，循环会在读第一个键之前就 break —— 整个文件一个键都不加载，
    // 每次启动全部回到默认值（实测 27 个键 -> parsed=0，详见 AGENTS.md）
    bool needComma = false;
    while (cur.p < cur.end)
    {
        cur.SkipWs();
        if (cur.Eat('}')) break;                     // 空对象或已读到对象尾部
        if (needComma && !cur.Eat(',')) break;       // 键之间必须有分隔符，否则视为格式错误
        needComma = true;

        std::string key, val;
        if (!cur.ReadKey(key)) break;
        if (key.empty()) continue;

        // ReadKey 只吃到冒号为止，冒号与值之间可能有空格/换行。
        // 不先跳过空白，*cur.p 是空格而非 '"'，带引号的字符串会被当成标量读取，
        // 于是 key=="saveDir" 之类的分支全部落空（值变成 "\"D:\\xxx\""，atoi 归 0）
        cur.SkipWs();
        if (cur.p < cur.end && *cur.p == '"')
        {
            if (!cur.ReadString(val)) break;
            std::wstring wv = JsonUnescape(val);
            if      (key == "saveDir")       s.saveDir       = wv;
            else if (key == "recordPattern") s.recordPattern = wv;
            else if (key == "shotDir")       s.shotDir       = wv;
            else if (key == "shotPattern")   s.shotPattern   = wv;
            else if (key == "hotkeyCapture") s.hotkeyCapture = wv;
            else if (key == "hotkeyRecord")  s.hotkeyRecord  = wv;
            else if (key == "hotkeyShow")    s.hotkeyShow    = wv;
            else if (key == "hotkeyPause")   s.hotkeyPause   = wv;
            else if (key == "hotkeyAnnot")   s.hotkeyAnnot   = wv;
            else if (key == "hotkeyLongShot") s.hotkeyLongShot = wv;
            else if (key == "hotkeyTranslate") s.hotkeyTranslate = wv;
            else if (key == "translateTargetLang") s.translateTargetLang = wv;
            else if (key == "ocrLangTag")     s.ocrLangTag     = wv;
            else if (key == "transZhipuKeyEnc") s.transZhipuKeyEnc = wv;
            else if (key == "transZhipuModel") s.transZhipuModel = wv;
            else if (key == "transBaiduAppId") s.transBaiduAppId = wv;
            else if (key == "transBaiduKeyEnc") s.transBaiduKeyEnc = wv;
            else if (key == "transNiuAppId")   s.transNiuAppId  = wv;
            else if (key == "transNiuKeyEnc")  s.transNiuKeyEnc = wv;
            else if (key == "transCustomUrl")  s.transCustomUrl = wv;
            else if (key == "transCustomKeyEnc") s.transCustomKeyEnc = wv;
            else if (key == "transCustomModel") s.transCustomModel = wv;
            else if (key == "transUsageMonth") s.transUsageMonth = wv;
            else if (key == "sysAudioDevice") s.sysAudioDevice = wv;
            else if (key == "micDevice")     s.micDevice     = wv;
            else if (key == "captureMonitorDevice") s.captureMonitorDevice = wv;
            else if (key == "updateSkipTag")  s.updateSkipTag  = wv;
            else parsed++;
        }
        else
        {
            if (!cur.ReadScalar(val)) break;
            if      (key == "fps")           s.fps          = atoi(val.c_str());
            else if (key == "recResolution") s.recResolution = atoi(val.c_str());
            else if (key == "bitrateMbps")  s.bitrateMbps  = atoi(val.c_str());
            else if (key == "audioBitrate")  s.audioBitrate  = atoi(val.c_str());
            else if (key == "sysVolume")     s.sysVolume     = atoi(val.c_str());
            else if (key == "micVolume")     s.micVolume     = atoi(val.c_str());
            else if (key == "captureSource") s.captureSource = atoi(val.c_str());
            else if (key == "recDelaySec")   s.recDelaySec   = atoi(val.c_str());
            else if (key == "lastPage")      s.lastPage     = atoi(val.c_str());
            else if (key == "shotFormat")    s.shotFormat   = atoi(val.c_str());
            else if (key == "shotAnnotTool")  s.shotAnnotTool  = atoi(val.c_str());
            else if (key == "shotAnnotColor") s.shotAnnotColor = atoi(val.c_str());
            else if (key == "shotAnnotWidth") s.shotAnnotWidth = atoi(val.c_str());
            else if (key == "longShotFill")  s.longShotFill  = atoi(val.c_str());
            else if (key == "translateProvider") s.translateProvider = atoi(val.c_str());
            else if (key == "transBaiduAdvanced") s.transBaiduAdvanced = (val == "true");
            else if (key == "transUsageChars") s.transUsageChars = atoi(val.c_str());
            else if (key == "transMonthlyLimitK") s.transMonthlyLimitK = atoi(val.c_str());
            else if (key == "windowW")       s.windowW      = atoi(val.c_str());
            else if (key == "windowH")       s.windowH      = atoi(val.c_str());
            else if (key == "updateLastCheck") s.updateLastCheck = _strtoi64(val.c_str(), nullptr, 10);
            // withAudio 是旧配置里的系统声音开关，读取时映射到 withSystemAudio 保持兼容
            else if (key == "withAudio" || key == "withSystemAudio")
                                        s.withSystemAudio = (val == "true");
            // withMic 由 SaveSettings 写出，此前漏了读取分支导致麦克风开关无法持久化
            else if (key == "withMic")     s.withMic      = (val == "true");
            else if (key == "dualAudio")   s.dualAudio    = (val == "true");
            else if (key == "showOverlayBar") s.showOverlayBar = (val == "true");
            else if (key == "videoCodec")    s.videoCodec    = atoi(val.c_str());
            else if (key == "fragmentedMp4") s.fragmentedMp4 = (val == "true");
            else if (key == "gifFpsPreset")  s.gifFpsPreset  = atoi(val.c_str());
            else if (key == "gifWidth")      s.gifWidth      = atoi(val.c_str());
            else if (key == "gifMaxSeconds") s.gifMaxSeconds = atoi(val.c_str());
            else if (key == "micAgc")        s.micAgc        = (val == "true");
            else if (key == "micDenoise")    s.micDenoise    = (val == "true");
            else if (key == "micEchoSuppress") s.micEchoSuppress = (val == "true");
            else if (key == "audioOffsetMs") s.audioOffsetMs = atoi(val.c_str());
            else if (key == "liveAnnotTool") s.liveAnnotTool = atoi(val.c_str());
            else if (key == "liveAnnotColor") s.liveAnnotColor = atoi(val.c_str());
            else if (key == "hotkeyScheme")  s.hotkeyScheme  = atoi(val.c_str());
            else if (key == "gopSec")      s.gopSec       = atoi(val.c_str());
            else if (key == "segmentMin")  s.segmentMin   = atoi(val.c_str());
            else if (key == "includeCursor") s.includeCursor= (val == "true");
            else if (key == "openFolderAfterRec") s.openFolderAfterRec = (val == "true");
            else if (key == "hwEncode")      s.hwEncode     = (val == "true");
            else if (key == "shotAutoCopy")  { s.shotAutoCopy = (val == "true"); sawAutoCopy = true; }
            // 旧版本（1.1.0 及更早）的三个截图开关已废弃：读到就忽略。旧的
            // 「复制到剪贴板」只用来给新开关「保存后自动复制」补一个初值（见循环外）
            else if (key == "shotCopyClip")  { oldCopyClip = (val == "true"); sawOldCopyClip = true; }
            else if (key == "shotSaveFile" || key == "shotActionBar") { /* 已移除，忽略 */ }
            else if (key == "darkMode")      s.darkMode     = (val == "true");
            else if (key == "autoStart")     s.autoStart    = (val == "true");
            else if (key == "updateAutoCheck") s.updateAutoCheck = (val == "true");
            else parsed++;
        }
    }

    if (!sawAutoCopy && sawOldCopyClip)
        s.shotAutoCopy = oldCopyClip;

    FillDefaults(s);
    // 必须在 FillDefaults 之后：先补齐空值（新默认），再把仍停留在旧默认的组合搬过来
    MigrateHotkeys(s);
    LOG_INFO(L"配置已加载: %s (未识别键 %d)", path.c_str(), parsed);
    return true;
}

bool SaveSettings(const Settings& s)
{
    std::wstring path = SettingsFilePath();
    std::wstring dir, file;
    SplitPath(path, dir, file);
    if (!EnsureDir(dir))
    {
        LOG_ERR(L"无法创建配置目录: %s", dir.c_str());
        return false;
    }
    std::wstring tmp = path + L".tmp";

    FILE* f = _wfsopen(tmp.c_str(), L"wb", _SH_DENYNO);
    if (!f)
    {
        LOG_ERR(L"配置文件写入失败: %s", tmp.c_str());
        return false;
    }
    fprintf(f, "{\n");
    fprintf(f, "  \"saveDir\": \"%s\",\n",       JsonEscape(s.saveDir).c_str());
    fprintf(f, "  \"recordPattern\": \"%s\",\n", JsonEscape(s.recordPattern).c_str());
    fprintf(f, "  \"shotDir\": \"%s\",\n",       JsonEscape(s.shotDir).c_str());
    fprintf(f, "  \"shotPattern\": \"%s\",\n",   JsonEscape(s.shotPattern).c_str());
    fprintf(f, "  \"hotkeyCapture\": \"%s\",\n", JsonEscape(s.hotkeyCapture).c_str());
    fprintf(f, "  \"hotkeyRecord\": \"%s\",\n",  JsonEscape(s.hotkeyRecord).c_str());
    fprintf(f, "  \"hotkeyShow\": \"%s\",\n",    JsonEscape(s.hotkeyShow).c_str());
    fprintf(f, "  \"hotkeyPause\": \"%s\",\n",   JsonEscape(s.hotkeyPause).c_str());
    fprintf(f, "  \"hotkeyAnnot\": \"%s\",\n",   JsonEscape(s.hotkeyAnnot).c_str());
    fprintf(f, "  \"hotkeyLongShot\": \"%s\",\n", JsonEscape(s.hotkeyLongShot).c_str());
    fprintf(f, "  \"hotkeyScheme\": %d,\n",     s.hotkeyScheme);
    fprintf(f, "  \"sysAudioDevice\": \"%s\",\n", JsonEscape(s.sysAudioDevice).c_str());
    fprintf(f, "  \"micDevice\": \"%s\",\n",    JsonEscape(s.micDevice).c_str());
    fprintf(f, "  \"captureMonitorDevice\": \"%s\",\n", JsonEscape(s.captureMonitorDevice).c_str());
    fprintf(f, "  \"captureSource\": %d,\n",    s.captureSource);
    fprintf(f, "  \"recDelaySec\": %d,\n",      s.recDelaySec);
    fprintf(f, "  \"fps\": %d,\n",              s.fps);
    fprintf(f, "  \"recResolution\": %d,\n",    s.recResolution);
    fprintf(f, "  \"bitrateMbps\": %d,\n",      s.bitrateMbps);
    fprintf(f, "  \"hwEncode\": %s,\n",         s.hwEncode ? "true" : "false");
    fprintf(f, "  \"withSystemAudio\": %s,\n", s.withSystemAudio ? "true" : "false");
    fprintf(f, "  \"withMic\": %s,\n",         s.withMic ? "true" : "false");
    fprintf(f, "  \"sysVolume\": %d,\n",       s.sysVolume);
    fprintf(f, "  \"micVolume\": %d,\n",       s.micVolume);
    fprintf(f, "  \"audioBitrate\": %d,\n",     s.audioBitrate);
    fprintf(f, "  \"dualAudio\": %s,\n",      s.dualAudio ? "true" : "false");
    fprintf(f, "  \"gopSec\": %d,\n",         s.gopSec);
    fprintf(f, "  \"segmentMin\": %d,\n",     s.segmentMin);
    fprintf(f, "  \"showOverlayBar\": %s,\n", s.showOverlayBar ? "true" : "false");
    fprintf(f, "  \"videoCodec\": %d,\n",     s.videoCodec);
    fprintf(f, "  \"fragmentedMp4\": %s,\n",  s.fragmentedMp4 ? "true" : "false");
    fprintf(f, "  \"gifFpsPreset\": %d,\n",    s.gifFpsPreset);
    fprintf(f, "  \"gifWidth\": %d,\n",        s.gifWidth);
    fprintf(f, "  \"gifMaxSeconds\": %d,\n",   s.gifMaxSeconds);
    fprintf(f, "  \"micAgc\": %s,\n",         s.micAgc ? "true" : "false");
    fprintf(f, "  \"micDenoise\": %s,\n",     s.micDenoise ? "true" : "false");
    fprintf(f, "  \"micEchoSuppress\": %s,\n", s.micEchoSuppress ? "true" : "false");
    fprintf(f, "  \"audioOffsetMs\": %d,\n",  s.audioOffsetMs);
    fprintf(f, "  \"liveAnnotTool\": %d,\n",  s.liveAnnotTool);
    fprintf(f, "  \"liveAnnotColor\": %d,\n", s.liveAnnotColor);
    fprintf(f, "  \"includeCursor\": %s,\n",    s.includeCursor ? "true" : "false");
    fprintf(f, "  \"openFolderAfterRec\": %s,\n", s.openFolderAfterRec ? "true" : "false");
    fprintf(f, "  \"shotAutoCopy\": %s,\n",    s.shotAutoCopy ? "true" : "false");
    fprintf(f, "  \"shotFormat\": %d,\n",       s.shotFormat);
    fprintf(f, "  \"shotAnnotTool\": %d,\n",    s.shotAnnotTool);
    fprintf(f, "  \"shotAnnotColor\": %d,\n",   s.shotAnnotColor);
    fprintf(f, "  \"shotAnnotWidth\": %d,\n",   s.shotAnnotWidth);
    fprintf(f, "  \"longShotFill\": %d,\n",     s.longShotFill);
    fprintf(f, "  \"hotkeyTranslate\": \"%s\",\n", JsonEscape(s.hotkeyTranslate).c_str());
    fprintf(f, "  \"translateProvider\": %d,\n", s.translateProvider);
    fprintf(f, "  \"translateTargetLang\": \"%s\",\n", JsonEscape(s.translateTargetLang).c_str());
    fprintf(f, "  \"ocrLangTag\": \"%s\",\n", JsonEscape(s.ocrLangTag).c_str());
    fprintf(f, "  \"transBaiduAdvanced\": %s,\n", s.transBaiduAdvanced ? "true" : "false");
    fprintf(f, "  \"transZhipuKeyEnc\": \"%s\",\n", JsonEscape(s.transZhipuKeyEnc).c_str());
    fprintf(f, "  \"transZhipuModel\": \"%s\",\n", JsonEscape(s.transZhipuModel).c_str());
    fprintf(f, "  \"transBaiduAppId\": \"%s\",\n", JsonEscape(s.transBaiduAppId).c_str());
    fprintf(f, "  \"transBaiduKeyEnc\": \"%s\",\n", JsonEscape(s.transBaiduKeyEnc).c_str());
    fprintf(f, "  \"transNiuAppId\": \"%s\",\n", JsonEscape(s.transNiuAppId).c_str());
    fprintf(f, "  \"transNiuKeyEnc\": \"%s\",\n", JsonEscape(s.transNiuKeyEnc).c_str());
    fprintf(f, "  \"transCustomUrl\": \"%s\",\n", JsonEscape(s.transCustomUrl).c_str());
    fprintf(f, "  \"transCustomKeyEnc\": \"%s\",\n", JsonEscape(s.transCustomKeyEnc).c_str());
    fprintf(f, "  \"transCustomModel\": \"%s\",\n", JsonEscape(s.transCustomModel).c_str());
    fprintf(f, "  \"transUsageMonth\": \"%s\",\n", JsonEscape(s.transUsageMonth).c_str());
    fprintf(f, "  \"transUsageChars\": %d,\n", s.transUsageChars);
    fprintf(f, "  \"transMonthlyLimitK\": %d,\n", s.transMonthlyLimitK);
    fprintf(f, "  \"lastPage\": %d,\n",         s.lastPage);
    fprintf(f, "  \"autoStart\": %s,\n",        s.autoStart ? "true" : "false");
    fprintf(f, "  \"darkMode\": %s,\n",         s.darkMode ? "true" : "false");
    fprintf(f, "  \"windowW\": %d,\n",          s.windowW);
    fprintf(f, "  \"windowH\": %d,\n",          s.windowH);
    fprintf(f, "  \"updateAutoCheck\": %s,\n",  s.updateAutoCheck ? "true" : "false");
    fprintf(f, "  \"updateLastCheck\": %lld,\n", s.updateLastCheck);
    fprintf(f, "  \"updateSkipTag\": \"%s\"\n", JsonEscape(s.updateSkipTag).c_str());
    fprintf(f, "}\n");
    // 磁盘满/写入出错时不能拿残缺的 .tmp 去替换完好的 settings.json：
    // 检查每个写入阶段的错误位与 fclose 返回值，失败就丢弃临时文件
    const bool writeOk = (ferror(f) == 0);
    const bool closeOk = (fclose(f) == 0);
    if (!writeOk || !closeOk)
    {
        LOG_ERR(L"配置文件写入未完成(磁盘满?): %s", tmp.c_str());
        DeleteFileW(tmp.c_str());
        return false;
    }

    if (!MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING))
    {
        LOG_ERR(L"配置文件替换失败(0x%08lX): %s", GetLastError(), path.c_str());
        DeleteFileW(tmp.c_str());
        return false;
    }
    return true;
}

void RecordOutputSize(unsigned srcW, unsigned srcH, int preset,
                      unsigned& outW, unsigned& outH)
{
    outW = outH = 0;
    if (srcW == 0 || srcH == 0)
        return;

    unsigned boxW = 0, boxH = 0;   // 档位上限（0 = 不限，取原画）
    switch (preset)
    {
    case RecRes1080P: boxW = 1920; boxH = 1080; break;
    case RecRes720P:  boxW = 1280; boxH = 720;  break;
    case RecRes1440P: boxW = 2560; boxH = 1440; break;
    case RecRes2160P: boxW = 3840; boxH = 2160; break;
    default: break;
    }

    if (boxW == 0 || boxH == 0)
    {
        outW = srcW & ~1u;
        outH = srcH & ~1u;   // H.264 要求宽高为偶数
        return;
    }

    // 等比装进档位框内，且只缩不放（源小于档位时按源尺寸录制）
    const double sx = (double)boxW / (double)srcW;
    const double sy = (double)boxH / (double)srcH;
    double s = sx < sy ? sx : sy;
    if (s > 1.0)
        s = 1.0;

    unsigned w = (unsigned)(srcW * s + 0.5);
    unsigned h = (unsigned)(srcH * s + 0.5);
    if (w < 2) w = 2;
    if (h < 2) h = 2;
    outW = w & ~1u;
    outH = h & ~1u;
}

int RecordBitrateMbps(unsigned outW, unsigned outH)
{
    const double px = (double)outW * (double)outH;
    if (px >= 3840.0 * 2160.0) return 40;
    if (px >= 2560.0 * 1440.0) return 24;
    if (px >= 1920.0 * 1080.0) return 16;
    if (px >= 1280.0 * 720.0)  return 10;
    return 6;
}

int ResolveRecordBitrateMbps(const Settings& s, unsigned outW, unsigned outH)
{
    return s.bitrateMbps > 0 ? s.bitrateMbps : RecordBitrateMbps(outW, outH);
}

std::wstring PreviewRecordPath(const Settings& s)
{
    return BuildFilePath(s.saveDir, s.recordPattern, L".mp4", 1);
}

std::wstring PreviewShotPath(const Settings& s)
{
    std::wstring dir = s.shotDir.empty() ? s.saveDir : s.shotDir;
    return BuildFilePath(dir, StripImageExtension(s.shotPattern), ShotFormatExt(s.shotFormat), 1);
}
