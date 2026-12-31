#include "translate.h"
#include "json_min.h"
#include "core/util.h"
#include "core/log.h"
#include "ocr/ocr.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winhttp.h>
#include <bcrypt.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cwchar>
#include <memory>
#include <mutex>
#include <system_error>
#include <thread>
#include <vector>

namespace
{

// ---------------------------------------------------------------------------
// 任务线程状态（模式与 ocr.cpp 一致：工作线程写结果，主线程非阻塞 Poll 取走）
// ---------------------------------------------------------------------------
std::thread          g_thread;
std::atomic<bool>    g_busy { false };
std::atomic<bool>    g_done { false };
std::atomic<bool>    g_stopping { false };
std::mutex           g_mu;
TranslateOutcome     g_result;

std::atomic<int>     g_stage { 0 };       // 0=空闲 1=OCR 中 2=翻译中
std::atomic<int>     g_chunkCur { 0 };
std::atomic<int>     g_chunkTotal { 0 };

void Finish(bool ok, std::wstring text, std::wstring orig, std::wstring err,
            int charsUsed, bool wasTest)
{
    {
        std::lock_guard<std::mutex> lock(g_mu);
        g_result.ok           = ok;
        g_result.wasTest      = wasTest;
        g_result.text         = std::move(text);
        g_result.originalText = std::move(orig);
        g_result.error        = std::move(err);
        g_result.charsUsed    = charsUsed;
    }
    g_stage.store(0);
    g_chunkCur.store(0);
    g_chunkTotal.store(0);
    g_busy.store(false);
    g_done.store(true);
}

// ---------------------------------------------------------------------------
// 基础工具
// ---------------------------------------------------------------------------
std::wstring Trim(const std::wstring& s)
{
    const size_t b = s.find_first_not_of(L" \t\r\n");
    if (b == std::wstring::npos)
        return L"";
    const size_t e = s.find_last_not_of(L" \t\r\n");
    return s.substr(b, e - b + 1);
}

std::wstring TruncateW(const std::wstring& s, size_t maxChars)
{
    if (s.size() <= maxChars)
        return s;
    size_t cut = maxChars;
    if (cut > 0 && s[cut - 1] >= 0xD800 && s[cut - 1] <= 0xDBFF)
        --cut;   // 不拆 UTF-16 代理对
    return s.substr(0, cut) + L"…";
}

std::string WideToUtf8Bytes(const std::wstring& s)
{
    return WideToUtf8Str(s);
}

std::wstring Utf8BytesToWide(const std::string& s)
{
    if (s.empty())
        return L"";
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    if (n <= 0)
        return L"";
    std::wstring w((size_t)n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), n);
    return w;
}

std::wstring LowerAscii(std::wstring s)
{
    for (wchar_t& c : s)
    {
        if (c >= L'A' && c <= L'Z')
            c = (wchar_t)(c - L'A' + L'a');
    }
    return s;
}

bool EndsWithNoCase(const std::wstring& s, const wchar_t* suffix)
{
    const size_t n = wcslen(suffix);
    if (s.size() < n)
        return false;
    return LowerAscii(s.substr(s.size() - n)) == LowerAscii(suffix);
}

// BCrypt 计算 MD5 小写 hex（链接 bcrypt.lib，项目已有）
std::wstring Md5HexLower(const std::string& data)
{
    BCRYPT_ALG_HANDLE hAlg = nullptr;
    BCRYPT_HASH_HANDLE hHash = nullptr;
    std::vector<BYTE> hashObj;
    BYTE digest[16] = {};
    bool ok = false;

    if (BCryptOpenAlgorithmProvider(&hAlg, BCRYPT_MD5_ALGORITHM, nullptr, 0) == 0)
    {
        ULONG objLen = 0, cb = 0;
        if (BCryptGetProperty(hAlg, BCRYPT_OBJECT_LENGTH, (PUCHAR)&objLen, sizeof(objLen), &cb, 0) == 0)
        {
            hashObj.resize(objLen);
            if (BCryptCreateHash(hAlg, &hHash, hashObj.data(), objLen, nullptr, 0, 0) == 0)
            {
                if (BCryptHashData(hHash, (PUCHAR)(data.empty() ? "" : data.data()), (ULONG)data.size(), 0) == 0 &&
                    BCryptFinishHash(hHash, digest, sizeof(digest), 0) == 0)
                    ok = true;
                BCryptDestroyHash(hHash);
            }
        }
        BCryptCloseAlgorithmProvider(hAlg, 0);
    }
    if (!ok)
        return L"";

    static const wchar_t hex[] = L"0123456789abcdef";
    std::wstring out;
    out.reserve(32);
    for (BYTE b : digest)
    {
        out.push_back(hex[(b >> 4) & 0xF]);
        out.push_back(hex[b & 0xF]);
    }
    return out;
}

// RFC 3986 percent-encoding（UTF-8 字节级）：空格编码为 %20 而非 '+'，百度/小牛通用
std::string UrlEncodeUtf8(const std::wstring& s)
{
    const std::string u8 = WideToUtf8Bytes(s);
    static const char hex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(u8.size() * 3 / 2 + 8);
    for (unsigned char c : u8)
    {
        const bool unreserved = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                                (c >= '0' && c <= '9') || c == '-' || c == '_' ||
                                c == '.' || c == '~';
        if (unreserved)
        {
            out.push_back((char)c);
        }
        else
        {
            out.push_back('%');
            out.push_back(hex[(c >> 4) & 0xF]);
            out.push_back(hex[c & 0xF]);
        }
    }
    return out;
}

// 生成 JSON 字符串值（含首尾双引号），对 UTF-16 代理对安全
std::string JsonStr(const std::wstring& s)
{
    const std::string u8 = WideToUtf8Bytes(s);
    std::string out;
    out.reserve(u8.size() + 16);
    out.push_back('"');
    static const char hex[] = "0123456789abcdef";
    for (unsigned char c : u8)
    {
        switch (c)
        {
        case '"':  out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\n': out += "\\n";  break;
        case '\r': out += "\\r";  break;
        case '\t': out += "\\t";  break;
        default:
            if (c < 0x20)
            {
                out += "\\u00";
                out.push_back(hex[(c >> 4) & 0xF]);
                out.push_back(hex[c & 0xF]);
            }
            else
            {
                out.push_back((char)c);
            }
            break;
        }
    }
    out.push_back('"');
    return out;
}

std::string JoinForm(const std::vector<std::pair<std::string, std::string>>& kv)
{
    std::string out;
    for (size_t i = 0; i < kv.size(); ++i)
    {
        if (i)
            out.push_back('&');
        out += kv[i].first;
        out.push_back('=');
        out += kv[i].second;   // 调用方负责 UrlEncodeUtf8
    }
    return out;
}

std::wstring CurrentMonthKey()
{
    SYSTEMTIME st{};
    GetLocalTime(&st);
    wchar_t buf[16]{};
    swprintf_s(buf, L"%04d-%02d", (int)st.wYear, (int)st.wMonth);
    return buf;
}

// ---------------------------------------------------------------------------
// HTTP POST（WinHTTP，同步，必须在非 UI 工作线程调用）
// ---------------------------------------------------------------------------
struct WinHttpHandle
{
    HINTERNET h = nullptr;
    ~WinHttpHandle() { if (h) WinHttpCloseHandle(h); }
};

struct HttpReply
{
    bool        transportOk = false;  // 传输层是否完成（拿到响应头与响应体）
    DWORD       win32Err = 0;         // transportOk=false 时的 GetLastError
    std::wstring openErr;             // URL 解析失败等本地原因
    DWORD       status = 0;           // HTTP 状态码
    std::string body;                 // 响应体原始字节（已去 BOM）
};

HttpReply HttpPostUtf8(const std::wstring& url, const std::wstring& contentType,
                       const std::vector<std::wstring>& extraHeaders,
                       const std::string& body)
{
    HttpReply rep;
    URL_COMPONENTS uc{};
    wchar_t host[256] = {};
    wchar_t path[2048] = {};
    wchar_t extra[2048] = {};
    uc.dwStructSize = sizeof(uc);
    uc.lpszHostName = host;         uc.dwHostNameLength = (DWORD)std::size(host);
    uc.lpszUrlPath = path;          uc.dwUrlPathLength = (DWORD)std::size(path);
    // 查询串（如 ?api-version=...）会被 CrackUrl 放进 ExtraInfo，必须接收并拼回路径
    uc.lpszExtraInfo = extra;       uc.dwExtraInfoLength = (DWORD)std::size(extra);

    if (!WinHttpCrackUrl(url.c_str(), 0, 0, &uc))
    {
        rep.win32Err = GetLastError();
        rep.openErr = L"接口地址无法解析：" + TruncateW(url, 120);
        return rep;
    }
    bool secure = (uc.nScheme == INTERNET_SCHEME_HTTPS);
    if (uc.nScheme != INTERNET_SCHEME_HTTPS && uc.nScheme != INTERNET_SCHEME_HTTP)
    {
        rep.openErr = L"接口地址必须以 http:// 或 https:// 开头";
        return rep;
    }

    std::wstring objectName = std::wstring(path) + std::wstring(extra);
    if (objectName.empty())
        objectName = L"/";

    WinHttpHandle hSes{ WinHttpOpen(L"CaptureTranslate/1.0", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                    WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0) };
    if (!hSes.h)
    {
        rep.win32Err = GetLastError();
        return rep;
    }
    WinHttpSetTimeouts(hSes.h, 8000, 8000, 15000, 20000);  // 解析8s/连接8s/发送15s/接收20s

    DWORD protos = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2;
#ifdef WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_3
    protos |= WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_3;
#endif
    WinHttpSetOption(hSes.h, WINHTTP_OPTION_SECURE_PROTOCOLS, &protos, sizeof(protos));
    // 安全边界与 update.cpp 一致：绝不设置任何 IGNORE_* 证书忽略标志

    WinHttpHandle hCon{ WinHttpConnect(hSes.h, host, uc.nPort, 0) };
    if (!hCon.h)
    {
        rep.win32Err = GetLastError();
        return rep;
    }
    WinHttpHandle hReq{ WinHttpOpenRequest(hCon.h, L"POST", objectName.c_str(), nullptr,
                                           WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                           secure ? WINHTTP_FLAG_SECURE : 0) };
    if (!hReq.h)
    {
        rep.win32Err = GetLastError();
        return rep;
    }

    std::wstring headers = L"Content-Type: " + contentType + L"\r\n";
    for (const auto& h : extraHeaders)
    {
        if (!h.empty())
            headers += h + L"\r\n";
    }

    if (body.size() > 8 * 1024 * 1024)
    {
        rep.openErr = L"请求内容过大";
        return rep;
    }
    DWORD bodyLen = (DWORD)body.size();
    if (!WinHttpSendRequest(hReq.h, headers.c_str(), (DWORD)-1,
                            bodyLen ? (LPVOID)body.data() : WINHTTP_NO_REQUEST_DATA,
                            bodyLen, bodyLen, 0))
    {
        rep.win32Err = GetLastError();
        return rep;
    }
    if (!WinHttpReceiveResponse(hReq.h, nullptr))
    {
        rep.win32Err = GetLastError();
        return rep;
    }

    DWORD statusSz = sizeof(rep.status);
    WinHttpQueryHeaders(hReq.h, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                        WINHTTP_HEADER_NAME_BY_INDEX, &rep.status, &statusSz,
                        WINHTTP_NO_HEADER_INDEX);

    std::string raw;
    std::vector<char> buf(64 * 1024);
    bool readOk = true;
    while (true)
    {
        DWORD avail = 0;
        if (!WinHttpQueryDataAvailable(hReq.h, &avail))
        {
            readOk = false;
            rep.win32Err = GetLastError();
            break;
        }
        if (avail == 0)
            break;
        DWORD toRead = (avail > (DWORD)buf.size()) ? (DWORD)buf.size() : avail;
        DWORD got = 0;
        if (!WinHttpReadData(hReq.h, buf.data(), toRead, &got))
        {
            readOk = false;
            rep.win32Err = GetLastError();
            break;
        }
        if (got > 0)
            raw.append(buf.data(), got);
        if (raw.size() > 4 * 1024 * 1024)
        {
            rep.openErr = L"服务器响应体异常过大";
            return rep;
        }
    }
    if (!readOk)
        return rep;

    if (raw.size() >= 3 && (unsigned char)raw[0] == 0xEF &&
        (unsigned char)raw[1] == 0xBB && (unsigned char)raw[2] == 0xBF)
        raw.erase(0, 3);

    rep.transportOk = true;
    rep.body = std::move(raw);
    return rep;
}

std::wstring WinHttpErrText(const HttpReply& r)
{
    if (!r.openErr.empty())
        return r.openErr;
    wchar_t hex[16]{};
    swprintf_s(hex, L"%lu", (unsigned long)r.win32Err);
    switch (r.win32Err)
    {
    case 12007:  // ERROR_WINHTTP_NAME_NOT_RESOLVED
        return L"无法解析服务器域名（网络不通或 DNS 异常，错误码 12007）";
    case 12029:  // ERROR_WINHTTP_CANNOT_CONNECT
        return L"无法连接到翻译服务器（12029）：请检查网络或代理/VPN 设置";
    case 12002:  // ERROR_WINHTTP_TIMEOUT
        return L"翻译请求超时（12002）：服务器响应较慢或网络不稳定，请稍后重试";
    case 12175:  // ERROR_WINHTTP_SECURE_FAILURE
        return L"HTTPS 安全连接失败（12175）：请检查系统时间是否正确或证书链是否可信";
    case 12030:  // ERROR_WINHTTP_CONNECTION_ERROR
        return L"网络连接被服务器关闭（12030）：请稍后重试";
    default:
        return L"网络请求失败（WinHTTP 错误 " + std::wstring(hex) + L"）：请检查网络连接";
    }
}

// ---------------------------------------------------------------------------
// 语言代码映射与文本分段
// ---------------------------------------------------------------------------
const wchar_t* BaiduTargetCode(const std::wstring& tag)
{
    if (tag == L"zh-Hant") return L"cht";
    if (tag == L"en")      return L"en";
    if (tag == L"ja")      return L"jp";
    if (tag == L"ko")      return L"kor";
    return L"zh";
}

const wchar_t* NiuTargetCode(const std::wstring& tag)
{
    if (tag == L"zh-Hant") return L"cht";
    if (tag == L"en")      return L"en";
    if (tag == L"ja")      return L"ja";
    if (tag == L"ko")      return L"ko";
    return L"zh";
}

std::wstring BuildChatUrl(const std::wstring& raw)
{
    std::wstring url = Trim(raw);
    while (url.size() > 8 && url.back() == L'/')
        url.pop_back();
    if (EndsWithNoCase(url, L"/chat/completions"))
        return url;
    if (EndsWithNoCase(url, L"/v1"))
        return url + L"/chat/completions";
    return url;
}

// ---------------------------------------------------------------------------
// 单次分段翻译（只做一次 HTTP 调用，不重试、不限速）
// ---------------------------------------------------------------------------
struct ChunkResult
{
    bool ok = false;
    bool rateLimited = false;
    std::wstring text;
    std::wstring err;
};

// 从 OpenAI 兼容响应 JSON 里提取错误 message 与 code
void ExtractOpenAiError(const std::string& body, std::wstring& msg, std::wstring& code)
{
    msg.clear();
    code.clear();
    jsonmin::Value root;
    if (!jsonmin::Parse(body, root))
        return;
    const jsonmin::Value* err = root.Find(L"error");
    if (err)
    {
        if (err->type == jsonmin::Value::Object)
        {
            if (const auto* m = err->Find(L"message"))
                msg = m->ScalarText();
            if (const auto* c = err->Find(L"code"))
                code = c->ScalarText();
            if (code.empty())
            {
                if (const auto* t = err->Find(L"type"))
                    code = t->ScalarText();
            }
        }
        else
        {
            msg = err->ScalarText();
        }
    }
    if (msg.empty())
    {
        if (const auto* m = root.Find(L"message"))
            msg = m->ScalarText();
        if (msg.empty())
            if (const auto* m = root.Find(L"msg"))
                msg = m->ScalarText();
    }
}

struct ProviderTaskConf
{
    int provider = 0;
    std::wstring targetLang;
    std::wstring ocrLangTag;
    bool baiduAdvanced = false;
    std::wstring key, appId, model, url;
    int monthUsedChars = 0;
    int monthlyLimitChars = 0;
};

void RunChunksAndFinish(const std::wstring& cleanText, int srcChars,
                        const ProviderTaskConf& c, bool wasTest);

std::wstring ExtractChoiceContent(const jsonmin::Value& root)
{
    const jsonmin::Value* choices = root.Find(L"choices");
    if (!choices || choices->type != jsonmin::Value::Array || choices->items.empty())
        return L"";
    const jsonmin::Value* msg = choices->items[0].Find(L"message");
    if (!msg)
        return L"";
    const jsonmin::Value* content = msg->Find(L"content");
    if (!content)
        return L"";
    if (content->type == jsonmin::Value::String)
        return content->str;
    if (content->type == jsonmin::Value::Array)
    {
        std::wstring joined;
        for (const auto& part : content->items)
        {
            if (const auto* t = part.Find(L"text"))
                joined += t->ScalarText();
        }
        return joined;
    }
    return L"";
}

ChunkResult OpenAiCompatibleOnce(const ProviderTaskConf& c, const std::wstring& text)
{
    ChunkResult r;
    const bool isZhipu = (c.provider == TransProviderZhipu);
    const std::wstring url = isZhipu
        ? L"https://open.bigmodel.cn/api/paas/v4/chat/completions"
        : BuildChatUrl(c.url);
    const std::wstring model = c.model.empty() ? L"glm-4.7-flash" : c.model;

    const std::wstring sysPrompt =
        L"你是专业翻译引擎。请把用户给出的文本翻译成" + TranslateTargetLangName(c.targetLang) +
        L"。要求：1.只输出译文本身，不要任何解释、前言、引号或 Markdown 代码块；"
        L"2.保留原文的换行与段落顺序；3.代码、命令行、网址、文件名原样保留不译。";

    std::string body = "{";
    body += "\"model\":" + JsonStr(model) + ",\"messages\":[";
    body += "{\"role\":\"system\",\"content\":" + JsonStr(sysPrompt) + "},";
    body += "{\"role\":\"user\",\"content\":" + JsonStr(text) + "}";
    body += "],\"temperature\":0.2,\"stream\":false";
    if (isZhipu)
        body += ",\"thinking\":{\"type\":\"disabled\"}";   // Flash 是混合思考模型，关思考大幅降延迟
    body += "}";

    std::vector<std::wstring> headers;
    if (!Trim(c.key).empty())
        headers.push_back(L"Authorization: Bearer " + Trim(c.key));

    HttpReply http = HttpPostUtf8(url, L"application/json", headers, body);
    if (!http.transportOk)
    {
        r.err = WinHttpErrText(http);
        return r;
    }

    if (http.status >= 200 && http.status < 300)
    {
        jsonmin::Value root;
        if (jsonmin::Parse(http.body, root))
        {
            std::wstring content = ExtractChoiceContent(root);
            content = Trim(content);
            if (!content.empty())
            {
                r.ok = true;
                r.text = std::move(content);
                return r;
            }
            // 部分模型带思考内容字段：若 content 为空，检查是否有 reasoning 错误提示
            r.err = L"模型返回了空内容（可能触发内容安全过滤，或模型名填错）";
        }
        else
        {
            r.err = L"无法解析接口返回的 JSON 数据";
        }
        // HTTP 200 但没拿到内容：也看看有没有错误字段
        std::wstring msg, code;
        ExtractOpenAiError(http.body, msg, code);
        if (!msg.empty())
            r.err = TruncateW(msg, 180);
        return r;
    }

    std::wstring msg, code;
    ExtractOpenAiError(http.body, msg, code);
    const std::wstring lowMsg = LowerAscii(msg);
    if (http.status == 429 || code == L"1302" || code == L"429" ||
        lowMsg.find(L"rate limit") != std::wstring::npos)
    {
        r.rateLimited = true;
        r.err = L"触发模型接口限流（" + (code.empty() ? L"429" : code) + L"）：免费模型有并发限制，请稍候再试";
        return r;
    }
    if (http.status == 401)
        r.err = L"API Key 无效或已过期（401）：请到控制台重新复制 Key";
    else if (http.status == 403)
        r.err = L"无权限调用该模型（403）：请确认账号已完成实名认证，或检查模型名是否属于免费模型";
    else if (http.status == 404)
        r.err = L"接口地址不存在（404）：请检查接口地址是否填对（注意末尾 /chat/completions）";
    else
        r.err = L"翻译接口返回错误（HTTP " + std::to_wstring(http.status) + L"）";

    if (!msg.empty())
        r.err += L"：" + TruncateW(msg, 180);
    return r;
}

ChunkResult BaiduOnce(const ProviderTaskConf& c, const std::wstring& text)
{
    ChunkResult r;
    const std::wstring appId = Trim(c.appId);
    const std::wstring key = Trim(c.key);
    wchar_t saltBuf[32]{};
    swprintf_s(saltBuf, L"%llu", (unsigned long long)GetTickCount64());
    const std::wstring salt = saltBuf;

    // 百度签名规则：appid + q(未 URL 编码的原文) + salt + 密钥，拼接后转 UTF-8 字节做 MD5
    const std::wstring signSrc = appId + text + salt + key;
    const std::wstring sign = Md5HexLower(WideToUtf8Bytes(signSrc));
    if (sign.size() != 32)
    {
        r.err = L"本地签名计算失败";
        return r;
    }

    std::string body = JoinForm({
        { "q",     UrlEncodeUtf8(text) },
        { "from",  "auto" },
        { "to",    UrlEncodeUtf8(BaiduTargetCode(c.targetLang)) },
        { "appid", UrlEncodeUtf8(appId) },
        { "salt",  UrlEncodeUtf8(salt) },
        { "sign",  UrlEncodeUtf8(sign) },
    });

    HttpReply http = HttpPostUtf8(L"https://api.fanyi.baidu.com/api/trans/vip/translate",
                                  L"application/x-www-form-urlencoded", {}, body);
    if (!http.transportOk)
    {
        r.err = WinHttpErrText(http);
        return r;
    }

    jsonmin::Value root;
    if (!jsonmin::Parse(http.body, root))
    {
        r.err = L"百度翻译返回了无法解析的数据（HTTP " + std::to_wstring(http.status) + L"）";
        return r;
    }

    const std::wstring errCode = root.Find(L"error_code")
        ? Trim(root.Find(L"error_code")->ScalarText()) : L"";
    if (!errCode.empty() && errCode != L"0")
    {
        const std::wstring errMsg = root.Find(L"error_msg")
            ? Trim(root.Find(L"error_msg")->ScalarText()) : L"";
        if (errCode == L"54003")
        {
            r.rateLimited = true;
            r.err = L"访问频率超限（54003）：百度标准版 QPS=1，请稍候再试；完成个人认证升高级版可达 QPS=10";
        }
        else if (errCode == L"54005")
        {
            r.rateLimited = true;
            r.err = L"长文本请求过于频繁（54005），请稍候再试";
        }
        else if (errCode == L"52003")
            r.err = L"未授权用户（52003）：请核对 APP ID 和密钥，并确认已在百度翻译开放平台开通「通用文本翻译」";
        else if (errCode == L"54001")
            r.err = L"签名错误（54001）：请确认填的是「申请信息」里的密钥，不是百度智能云的 AccessKey Secret";
        else if (errCode == L"54004")
            r.err = L"账户余额不足（54004）：可能已超出当月免费额度或欠费。标准版每月免 5 万字符，个人实名升高级版每月免 100 万字符";
        else if (errCode == L"52001")
            r.err = L"百度服务器繁忙超时（52001），请稍后重试";
        else if (errCode == L"58001")
            r.err = L"不支持该语言方向的翻译（58001）：请更换目标语言";
        else
        {
            r.err = L"百度翻译错误（" + errCode + L"）";
            if (!errMsg.empty())
                r.err += L"：" + TruncateW(errMsg, 160);
        }
        return r;
    }

    const jsonmin::Value* trans = root.Find(L"trans_result");
    if (!trans || trans->type != jsonmin::Value::Array)
    {
        r.err = L"百度翻译返回缺少 trans_result 字段";
        return r;
    }
    std::wstring out;
    for (size_t i = 0; i < trans->items.size(); ++i)
    {
        if (const auto* dst = trans->items[i].Find(L"dst"))
        {
            if (i > 0)
                out.push_back(L'\n');
            out += dst->ScalarText();
        }
    }
    r.ok = true;
    r.text = std::move(out);
    return r;
}

ChunkResult NiuTransOnce(const ProviderTaskConf& c, const std::wstring& text)
{
    ChunkResult r;
    const std::wstring appId = Trim(c.appId);
    const std::wstring apikey = Trim(c.key);
    const std::wstring from = L"auto";
    const std::wstring to = NiuTargetCode(c.targetLang);

    FILETIME ft{};
    GetSystemTimeAsFileTime(&ft);
    ULARGE_INTEGER ull{ ft.dwLowDateTime, ft.dwHighDateTime };
    const unsigned long long unixMs = (ull.QuadPart >= 116444736000000000ULL)
        ? ((ull.QuadPart - 116444736000000000ULL) / 10000ULL) : 0ULL;
    const std::wstring ts = std::to_wstring(unixMs);

    // authStr 规则（官方 v2）：apikey 与请求参数按「参数名 ASCII 升序」拼 key=value&...（原始未编码值），取 MD5
    // 参数名排序结果：apikey < appId < from < srcText < timestamp < to
    const std::wstring paramStr =
        L"apikey=" + apikey +
        L"&appId=" + appId +
        L"&from=" + from +
        L"&srcText=" + text +
        L"&timestamp=" + ts +
        L"&to=" + to;
    const std::wstring authStr = Md5HexLower(WideToUtf8Bytes(paramStr));
    if (authStr.size() != 32)
    {
        r.err = L"本地签名计算失败";
        return r;
    }

    std::string body = JoinForm({
        { "from",      UrlEncodeUtf8(from) },
        { "to",        UrlEncodeUtf8(to) },
        { "appId",     UrlEncodeUtf8(appId) },
        { "timestamp", UrlEncodeUtf8(ts) },
        { "srcText",   UrlEncodeUtf8(text) },
        { "authStr",   UrlEncodeUtf8(authStr) },
    });

    HttpReply http = HttpPostUtf8(L"https://api.niutrans.com/v2/text/translate",
                                  L"application/x-www-form-urlencoded", {}, body);
    if (!http.transportOk)
    {
        r.err = WinHttpErrText(http);
        return r;
    }

    jsonmin::Value root;
    if (!jsonmin::Parse(http.body, root))
    {
        r.err = L"小牛翻译返回了无法解析的数据（HTTP " + std::to_wstring(http.status) + L"）";
        return r;
    }

    std::wstring errCode = root.Find(L"errorCode") ? Trim(root.Find(L"errorCode")->ScalarText()) : L"";
    std::wstring errMsg = root.Find(L"errorMsg") ? Trim(root.Find(L"errorMsg")->ScalarText()) : L"";
    if (errMsg.empty() && root.Find(L"msg"))
        errMsg = Trim(root.Find(L"msg")->ScalarText());

    const jsonmin::Value* t1 = root.Find(L"tgtText");
    const jsonmin::Value* t2 = root.Find(L"tgt_text");
    const bool hasTgt = (t1 && t1->type == jsonmin::Value::String) ||
                        (t2 && t2->type == jsonmin::Value::String);
    const bool hasErr = !errCode.empty() && errCode != L"0";

    if (hasTgt && !hasErr)
    {
        r.ok = true;
        r.text = (t1 && t1->type == jsonmin::Value::String) ? t1->str : t2->str;
        return r;
    }
    if (errCode == L"13005")
    {
        // 源语言与目标语言相同：直接保留原文，不视为失败
        r.ok = true;
        r.text = text;
        return r;
    }
    if (http.status == 429 || errCode == L"429" ||
        LowerAscii(errMsg).find(L"频繁") != std::wstring::npos)
    {
        r.rateLimited = true;
        r.err = L"触发小牛翻译频率限制，请稍候再试";
        return r;
    }

    if (errCode == L"20001" || errCode == L"21000")
        r.err = L"小牛翻译鉴权失败（" + errCode + L"）：请核对 AppId 与 APIKey，并确认已在控制台开通「文本 API」服务";
    else if (errCode == L"13002")
        r.err = L"未填写小牛 APIKey（13002）";
    else if (errCode == L"20003")
        r.err = L"小牛翻译参数校验异常（20003）：" + TruncateW(errMsg, 140);
    else
    {
        r.err = L"小牛翻译调用失败";
        if (!errCode.empty())
            r.err += L"（错误码 " + errCode + L"）";
        if (!errMsg.empty())
            r.err += L"：" + TruncateW(errMsg, 160);
    }
    return r;
}

ChunkResult TranslateChunkOnce(const ProviderTaskConf& c, const std::wstring& text)
{
    switch (c.provider)
    {
    case TransProviderBaidu:          return BaiduOnce(c, text);
    case TransProviderNiuTrans:       return NiuTransOnce(c, text);
    case TransProviderZhipu:
    case TransProviderCustomOpenAI:   return OpenAiCompatibleOnce(c, text);
    default:
    {
        ChunkResult r;
        r.err = L"未知的翻译服务商";
        return r;
    }
    }
}

bool SleepInterruptible(DWORD ms)
{
    const ULONGLONG endTick = GetTickCount64() + ms;
    while (true)
    {
        if (g_stopping.load())
            return false;
        const ULONGLONG now = GetTickCount64();
        if (now >= endTick)
            return true;
        ULONGLONG rem = endTick - now;
        if (rem > 50)
            rem = 50;
        Sleep((DWORD)rem);
    }
}

std::wstring NormalizeNewlines(const std::wstring& s)
{
    std::wstring out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i)
    {
        wchar_t c = s[i];
        if (c == L'\r')
        {
            if (i + 1 < s.size() && s[i + 1] == L'\n')
                ++i;
            out.push_back(L'\n');
        }
        else
        {
            out.push_back(c);
        }
    }
    return out;
}

void RunTranslateImage(std::shared_ptr<ImageBGRA> frame, ProviderTaskConf c, int monthlyLimitChars)
{
    if (g_stopping.load())
    {
        Finish(false, L"", L"", L"任务已取消", 0, false);
        return;
    }

    g_stage.store(1);
    std::wstring ocrText, ocrErr;
    LOG_INFO(L"翻译: 开始 OCR (%ux%u, 语言=%s)", frame->w, frame->h,
             c.ocrLangTag.empty() ? L"默认" : c.ocrLangTag.c_str());
    if (!OcrRecognizeBlocking(*frame, c.ocrLangTag, ocrText, ocrErr))
    {
        Finish(false, L"", L"", ocrErr.empty() ? L"文字识别失败" : ocrErr, 0, false);
        return;
    }

    std::wstring clean = Trim(NormalizeNewlines(ocrText));
    if (clean.empty())
    {
        Finish(false, L"", L"", L"未识别到可翻译的文字。\n"
            L"可能选区内没有清晰文本，或「OCR 识别语言」与截图文字语种不匹配；可在设置页切换识别语言后重试。",
            0, false);
        return;
    }

    const int srcChars = (int)((clean.size() > 2000000000ULL) ? 2000000000ULL : clean.size());
    if (monthlyLimitChars > 0 && c.monthUsedChars + srcChars > monthlyLimitChars)
    {
        wchar_t msg[320]{};
        swprintf_s(msg,
            L"已达到设置页设定的本月本地翻译上限（本月已用约 %.1f 万字符，本次约 %.1f 万字符）。\n"
            L"为避免超额扣费，本次未发送云端请求。如需继续，请到「设置 → 截图翻译」调大或关闭该上限。",
            c.monthUsedChars / 10000.0, srcChars / 10000.0);
        Finish(false, L"", clean, msg, 0, false);
        return;
    }

    RunChunksAndFinish(clean, srcChars, c, false);
}

void RunTranslateTest(ProviderTaskConf c)
{
    if (g_stopping.load())
    {
        Finish(false, L"", L"", L"任务已取消", 0, true);
        return;
    }
    // 测试短句覆盖中英文标点与换行，足以验证 Key、接口与编码
    const std::wstring sample = L"Hello, world!\nNice to meet you.";
    g_stage.store(2);
    RunChunksAndFinish(sample, (int)sample.size(), c, true);
}

void RunChunksAndFinish(const std::wstring& cleanText, int srcChars,
                        const ProviderTaskConf& c, bool wasTest)
{
    const int maxChars = TranslateChunkMaxChars(c.provider, c.baiduAdvanced);
    const std::vector<std::wstring> chunks = SplitTranslateChunks(cleanText, maxChars);
    const int total = (int)chunks.size();
    g_stage.store(2);
    g_chunkTotal.store(total);
    g_chunkCur.store(0);

    const DWORD minGapMs = (DWORD)TranslateMinIntervalMs(c.provider, c.baiduAdvanced);
    ULONGLONG lastSendTick = 0;
    std::wstring combined;

    for (int i = 0; i < total; ++i)
    {
        if (g_stopping.load())
        {
            Finish(false, L"", wasTest ? L"" : cleanText, L"任务已取消", 0, wasTest);
            return;
        }
        g_chunkCur.store(i + 1);

        // 串行限速：与上一次请求间隔至少 minGapMs
        if (lastSendTick != 0)
        {
            const ULONGLONG now = GetTickCount64();
            const ULONGLONG gap = now - lastSendTick;
            if (gap < minGapMs)
            {
                if (!SleepInterruptible((DWORD)(minGapMs - gap + 20)))
                {
                    Finish(false, L"", wasTest ? L"" : cleanText, L"任务已取消", 0, wasTest);
                    return;
                }
            }
        }

        lastSendTick = GetTickCount64();
        ChunkResult r = TranslateChunkOnce(c, chunks[i]);
        if (!r.ok && r.rateLimited && !g_stopping.load())
        {
            LOG_WARN(L"翻译遇到限流，1.6s 后重试一次 (分段 %d/%d)", i + 1, total);
            if (!SleepInterruptible(1600))
            {
                Finish(false, L"", wasTest ? L"" : cleanText, L"任务已取消", 0, wasTest);
                return;
            }
            lastSendTick = GetTickCount64();
            r = TranslateChunkOnce(c, chunks[i]);
        }

        if (!r.ok)
        {
            std::wstring err = r.err.empty() ? L"翻译失败" : r.err;
            if (total > 1)
                err += L"\n（第 " + std::to_wstring(i + 1) + L"/" +
                       std::to_wstring(total) + L" 段翻译失败，前面段落未拼接）";
            LOG_WARN(L"翻译失败: provider=%d 分段 %d/%d 原因=%s", c.provider, i + 1, total, err.c_str());
            Finish(false, L"", wasTest ? L"" : cleanText, std::move(err), 0, wasTest);
            return;
        }

        if (!combined.empty())
            combined.push_back(L'\n');
        combined += r.text;
    }

    LOG_INFO(L"翻译成功: provider=%d 分段=%d 源字符=%d 译文字符=%zu",
             c.provider, total, srcChars, combined.size());
    Finish(true, std::move(combined), wasTest ? L"" : cleanText, L"", srcChars, wasTest);
}

ProviderTaskConf MakeTaskConf(const Settings& cfg)
{
    ProviderTaskConf c;
    c.provider = cfg.translateProvider;
    c.targetLang = cfg.translateTargetLang;
    c.ocrLangTag = cfg.ocrLangTag;
    c.baiduAdvanced = cfg.transBaiduAdvanced;

    if (cfg.transUsageMonth == CurrentMonthKey())
        c.monthUsedChars = cfg.transUsageChars;
    else
        c.monthUsedChars = 0;
    if (cfg.transMonthlyLimitK > 0)
        c.monthlyLimitChars = cfg.transMonthlyLimitK * 1000;

    switch (c.provider)
    {
    case TransProviderZhipu:
        c.key = UnprotectSecretB64(cfg.transZhipuKeyEnc);
        c.model = Trim(cfg.transZhipuModel);
        break;
    case TransProviderBaidu:
        c.appId = Trim(cfg.transBaiduAppId);
        c.key = Trim(UnprotectSecretB64(cfg.transBaiduKeyEnc));
        break;
    case TransProviderNiuTrans:
        c.appId = Trim(cfg.transNiuAppId);
        c.key = Trim(UnprotectSecretB64(cfg.transNiuKeyEnc));
        break;
    case TransProviderCustomOpenAI:
        c.url = Trim(cfg.transCustomUrl);
        c.key = Trim(UnprotectSecretB64(cfg.transCustomKeyEnc));
        c.model = Trim(cfg.transCustomModel);
        break;
    default:
        break;
    }
    return c;
}

template <typename Fn>
bool LaunchTask(Fn&& fn)
{
    if (g_stopping.load())
        return false;
    if (g_busy.exchange(true))
        return false;

    if (g_thread.joinable())
        g_thread.join();
    g_done.store(false);
    g_stage.store(0);
    g_chunkCur.store(0);
    g_chunkTotal.store(0);
    try
    {
        g_thread = std::thread(std::forward<Fn>(fn));
    }
    catch (const std::system_error& e)
    {
        g_busy.store(false);
        LOG_ERR(L"翻译: 创建工作线程失败: %hs", e.what());
        return false;
    }
    return true;
}

}   // namespace

// ---------------------------------------------------------------------------
// 对外接口
// ---------------------------------------------------------------------------
bool ValidateTranslateConfig(const Settings& cfg, std::wstring& outErr)
{
    switch (cfg.translateProvider)
    {
    case TransProviderZhipu:
        if (Trim(UnprotectSecretB64(cfg.transZhipuKeyEnc)).empty())
        {
            outErr = L"尚未填写智谱 API Key。\n请点下拉框旁的「?」查看免费申请步骤（1 分钟可领），或直接在下方输入框粘贴 Key。";
            return false;
        }
        if (Trim(cfg.transZhipuModel).empty())
        {
            outErr = L"智谱模型名不能为空（免费模型默认填 glm-4.7-flash）。";
            return false;
        }
        break;
    case TransProviderBaidu:
        if (Trim(cfg.transBaiduAppId).empty() ||
            Trim(UnprotectSecretB64(cfg.transBaiduKeyEnc)).empty())
        {
            outErr = L"尚未填写完整的百度 APP ID 或密钥。\n请在输入框填好（点「?」可查看申请教程）。";
            return false;
        }
        break;
    case TransProviderNiuTrans:
        if (Trim(cfg.transNiuAppId).empty() ||
            Trim(UnprotectSecretB64(cfg.transNiuKeyEnc)).empty())
        {
            outErr = L"尚未填写完整的小牛 AppId 或 APIKey。\n请在输入框填好（点「?」可查看申请教程）。";
            return false;
        }
        break;
    case TransProviderCustomOpenAI:
        if (Trim(cfg.transCustomUrl).empty())
        {
            outErr = L"尚未填写自定义接口地址（如 https://api.deepseek.com/chat/completions 或本地 Ollama 地址）。";
            return false;
        }
        if (Trim(cfg.transCustomModel).empty())
        {
            outErr = L"尚未填写自定义接口的模型名（如 deepseek-chat）。";
            return false;
        }
        break;
    default:
        outErr = L"未知的翻译服务商选项";
        return false;
    }
    return true;
}

bool StartTranslate(const ImageBGRA& img, const Settings& cfg)
{
    if (!img.Valid() || g_stopping.load())
        return false;
    std::wstring err;
    if (!ValidateTranslateConfig(cfg, err))
    {
        LOG_WARN(L"翻译配置未填全，未启动: %s", err.c_str());
        return false;
    }
    ProviderTaskConf c = MakeTaskConf(cfg);
    auto frame = std::make_shared<ImageBGRA>(img);
    return LaunchTask([frame, c]() { RunTranslateImage(frame, c, c.monthlyLimitChars); });
}

bool StartTranslateTest(const Settings& cfg)
{
    std::wstring err;
    if (!ValidateTranslateConfig(cfg, err))
        return false;
    ProviderTaskConf c = MakeTaskConf(cfg);
    return LaunchTask([c]() { RunTranslateTest(c); });
}

bool PollTranslate(TranslateOutcome& out)
{
    if (!g_done.load())
        return false;
    {
        std::lock_guard<std::mutex> lock(g_mu);
        out = std::move(g_result);
        g_result = TranslateOutcome{};
    }
    g_done.store(false);
    if (g_thread.joinable())
        g_thread.join();
    return true;
}

bool TranslateBusy()
{
    return g_busy.load();
}

void GetTranslateProgress(int& stage, int& chunkCur, int& chunkTotal)
{
    stage = g_stage.load();
    chunkCur = g_chunkCur.load();
    chunkTotal = g_chunkTotal.load();
}

void ShutdownTranslate()
{
    g_stopping.store(true);
    if (g_thread.joinable())
        g_thread.join();
}

std::wstring TranslateTargetLangName(const std::wstring& tag)
{
    if (tag == L"zh-Hant") return L"繁体中文";
    if (tag == L"en")      return L"英语";
    if (tag == L"ja")      return L"日语";
    if (tag == L"ko")      return L"韩语";
    return L"简体中文";
}

int TranslateChunkMaxChars(int provider, bool baiduAdvanced)
{
    switch (provider)
    {
    case TransProviderBaidu:    return baiduAdvanced ? 5000 : 900;   // 标准版上限 1000，留安全余量
    case TransProviderNiuTrans: return 1800;
    default:                    return 3500;   // 大模型单段控制篇幅，既保质量又防超时
    }
}

int TranslateMinIntervalMs(int provider, bool baiduAdvanced)
{
    switch (provider)
    {
    case TransProviderBaidu:    return baiduAdvanced ? 120 : 1100;   // 标准版 QPS=1 -> >=1.1s 间隔
    case TransProviderNiuTrans: return 300;
    default:                    return 300;                          // 大模型免费档并发低，温和限速
    }
}

std::vector<std::wstring> SplitTranslateChunks(const std::wstring& text, int maxChars)
{
    std::vector<std::wstring> out;
    if (text.empty())
        return out;
    if (maxChars < 200)
        maxChars = 200;
    const size_t cap = (size_t)maxChars;

    std::vector<std::wstring> lines;
    size_t start = 0;
    while (start <= text.size())
    {
        size_t pos = text.find(L'\n', start);
        if (pos == std::wstring::npos)
        {
            lines.push_back(text.substr(start));
            break;
        }
        lines.push_back(text.substr(start, pos - start));
        start = pos + 1;
        if (start >= text.size())
            break;   // 末尾换行不产生多余空行，避免最后一段多出尾部换行符
    }

    std::wstring cur;
    auto flushCur = [&]()
    {
        if (!cur.empty())
        {
            out.push_back(cur);
            cur.clear();
        }
    };

    for (const std::wstring& line : lines)
    {
        if (line.size() > cap)
        {
            flushCur();
            size_t pos = 0;
            while (pos < line.size())
            {
                size_t len = line.size() - pos;
                if (len > cap)
                {
                    len = cap;
                    // 若切点落在 UTF-16 高代理项后，退 1 个码元保证代理对完整
                    const wchar_t prev = line[pos + len - 1];
                    if (prev >= 0xD800 && prev <= 0xDBFF)
                        --len;
                    if (len == 0)
                        len = 2;   // cap>=200 时绝走不到这里，防御性保底
                }
                out.push_back(line.substr(pos, len));
                pos += len;
            }
        }
        else if (cur.empty())
        {
            cur = line;
        }
        else if (cur.size() + 1 + line.size() <= cap)
        {
            cur.push_back(L'\n');
            cur += line;
        }
        else
        {
            flushCur();
            cur = line;
        }
    }
    flushCur();

    // 去掉纯空白分段（拼接结果以换行符维持段落边界即可）
    std::vector<std::wstring> clean;
    for (auto& s : out)
    {
        if (!Trim(s).empty())
            clean.push_back(std::move(s));
    }
    return clean;
}
