#pragma once
// 轻量 JSON 解析器（header-only）：用于解析翻译 API 的嵌套 JSON 响应。
// 与 settings.cpp 的扁平极简解析不同，这里支持嵌套对象/数组/转义/Unicode 代理对。
// 输出字符串为 std::wstring：原始 UTF-8 字节先批量累积再整批 MultiByteToWideChar，
// 绝不按单字节调用 MultiByteToWideChar（AGENTS.md 记录的乱码坑）。
#include <windows.h>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

namespace jsonmin
{

struct Value
{
    enum Type { Null, Bool, Number, String, Array, Object } type = Null;
    std::wstring str;        // String 内容；Number 原始数字字面量；Bool 为 L"true"/L"false"
    std::vector<Value> items;                            // Array 元素
    std::vector<std::pair<std::wstring, Value>> members; // Object 成员

    const Value* Find(const wchar_t* key) const
    {
        if (type != Object)
            return nullptr;
        for (const auto& kv : members)
        {
            if (kv.first == key)
                return &kv.second;
        }
        return nullptr;
    }

    // 取字符串或数字的文本表示；非字符串/数字返回空串
    std::wstring ScalarText() const
    {
        if (type == String || type == Number)
            return str;
        if (type == Bool)
            return L"true";
        return L"";
    }
};

namespace detail
{

struct Parser
{
    const char* p = nullptr;
    const char* end = nullptr;

    void SkipWs()
    {
        while (p < end && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n'))
            ++p;
    }

    bool Eat(char c)
    {
        SkipWs();
        if (p < end && *p == c)
        {
            ++p;
            return true;
        }
        return false;
    }

    static int HexVal(char c)
    {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    }

    bool ReadHex4(unsigned& out)
    {
        if (end - p < 4)
            return false;
        unsigned v = 0;
        for (int i = 0; i < 4; ++i)
        {
            int h = HexVal(p[i]);
            if (h < 0)
                return false;
            v = (v << 4) | (unsigned)h;
        }
        p += 4;
        out = v;
        return true;
    }

    bool ParseString(std::wstring& out)
    {
        out.clear();
        SkipWs();
        if (p >= end || *p != '"')
            return false;
        ++p;

        std::string raw;   // 未转义的原始 UTF-8 字节缓冲
        auto flush = [&]()
        {
            if (raw.empty())
                return;
            int n = MultiByteToWideChar(CP_UTF8, 0, raw.data(), (int)raw.size(), nullptr, 0);
            if (n > 0)
            {
                size_t old = out.size();
                out.resize(old + (size_t)n);
                MultiByteToWideChar(CP_UTF8, 0, raw.data(), (int)raw.size(), out.data() + old, n);
            }
            raw.clear();
        };

        bool closed = false;
        while (p < end)
        {
            char c = *p;
            if (c == '"')
            {
                ++p;
                closed = true;
                break;
            }
            if (c == '\\')
            {
                if (p + 1 >= end)
                    return false;
                char e = p[1];
                p += 2;
                switch (e)
                {
                case '"':  flush(); out.push_back(L'"');  break;
                case '\\': flush(); out.push_back(L'\\'); break;
                case '/':  flush(); out.push_back(L'/');  break;
                case 'b':  flush(); out.push_back(L'\b'); break;
                case 'f':  flush(); out.push_back(L'\f'); break;
                case 'n':  flush(); out.push_back(L'\n'); break;
                case 'r':  flush(); out.push_back(L'\r'); break;
                case 't':  flush(); out.push_back(L'\t'); break;
                case 'u':
                {
                    flush();
                    unsigned code = 0;
                    if (!ReadHex4(code))
                        return false;
                    if (code >= 0xD800 && code <= 0xDBFF &&
                        end - p >= 6 && p[0] == '\\' && p[1] == 'u')
                    {
                        // 尝试读取紧随的低代理项组成完整码点
                        const char* save = p;
                        p += 2;
                        unsigned low = 0;
                        if (ReadHex4(low) && low >= 0xDC00 && low <= 0xDFFF)
                        {
                            const unsigned offset = ((code - 0xD800u) << 10) + (low - 0xDC00u);
                            out.push_back((wchar_t)(0xD800u + (offset >> 10)));
                            out.push_back((wchar_t)(0xDC00u + (offset & 0x3FFu)));
                            break;
                        }
                        p = save;
                    }
                    out.push_back((wchar_t)code);
                    break;
                }
                default:
                    return false;   // 非法转义直接判解析失败
                }
            }
            else
            {
                raw.push_back(c);
                ++p;
            }
        }
        flush();
        return closed;
    }

    bool ParseValue(Value& v, int depth)
    {
        if (depth > 64)
            return false;   // 防畸形深层嵌套撑爆栈
        SkipWs();
        if (p >= end)
            return false;

        if (*p == '"')
        {
            v.type = Value::String;
            return ParseString(v.str);
        }
        if (*p == '{')
        {
            ++p;
            v.type = Value::Object;
            SkipWs();
            if (Eat('}'))
                return true;
            bool needComma = false;
            while (p < end)
            {
                SkipWs();
                if (needComma && !Eat(','))
                    return false;
                needComma = true;
                std::wstring key;
                if (!ParseString(key))
                    return false;
                if (!Eat(':'))
                    return false;
                Value child;
                if (!ParseValue(child, depth + 1))
                    return false;
                v.members.emplace_back(std::move(key), std::move(child));
                SkipWs();
                if (Eat('}'))
                    return true;
            }
            return false;
        }
        if (*p == '[')
        {
            ++p;
            v.type = Value::Array;
            SkipWs();
            if (Eat(']'))
                return true;
            bool needComma = false;
            while (p < end)
            {
                SkipWs();
                if (needComma && !Eat(','))
                    return false;
                needComma = true;
                Value child;
                if (!ParseValue(child, depth + 1))
                    return false;
                v.items.push_back(std::move(child));
                SkipWs();
                if (Eat(']'))
                    return true;
            }
            return false;
        }
        if (end - p >= 4 && memcmp(p, "true", 4) == 0)
        {
            p += 4;
            v.type = Value::Bool;
            v.str = L"true";
            return true;
        }
        if (end - p >= 5 && memcmp(p, "false", 5) == 0)
        {
            p += 5;
            v.type = Value::Bool;
            v.str = L"false";
            return true;
        }
        if (end - p >= 4 && memcmp(p, "null", 4) == 0)
        {
            p += 4;
            v.type = Value::Null;
            return true;
        }
        // 数字字面量
        const char* start = p;
        if (p < end && *p == '-')
            ++p;
        while (p < end && ((*p >= '0' && *p <= '9') || *p == '.' || *p == 'e' || *p == 'E' || *p == '+' || *p == '-'))
            ++p;
        if (p == start)
            return false;
        v.type = Value::Number;
        v.str.assign(start, p);
        return true;
    }
};

}   // namespace detail

inline bool Parse(const std::string& utf8, Value& out)
{
    out = Value{};
    const char* begin = utf8.data();
    const size_t len = utf8.size();
    // 跳过 UTF-8 BOM
    if (len >= 3 && (unsigned char)begin[0] == 0xEF &&
        (unsigned char)begin[1] == 0xBB && (unsigned char)begin[2] == 0xBF)
    {
        begin += 3;
    }
    detail::Parser ps{ begin, utf8.data() + len };
    if (!ps.ParseValue(out, 0))
        return false;
    ps.SkipWs();
    return ps.p == ps.end;   // 不允许 JSON 值后面拖着垃圾
}

}   // namespace jsonmin
