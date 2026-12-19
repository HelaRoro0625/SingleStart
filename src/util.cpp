// util.cpp - 字符串 / 路径 / 版本信息等工具函数
#include "common.h"

#if defined(__MINGW32__)
// ---------------------------------------------------------------- Win7 兼容
// 静态链接的 winpthread（libstdc++ 的线程支持层）引用了 Windows 8 才加入 kernel32 的
// GetSystemTimePreciseAsFileTime；本程序自身并未调用它，但 PE 导入表在加载时就会解析，
// 未装该 API 的 Win7 上会在启动前报“无法定位程序输入点”。
// 这里在程序内提供同签名实现（退回 GetSystemTimeAsFileTime），让链接器把 winpthread 的
// 引用解析到本地，从而不再从 kernel32 导入该函数。（仅 MinGW 构建需要）
extern "C" {
void WINAPI SS_GetSystemTimePreciseAsFileTimeCompat(LPFILETIME ft) {
    GetSystemTimeAsFileTime(ft);
}
extern void (WINAPI * __imp_GetSystemTimePreciseAsFileTime)(LPFILETIME);
}
void (WINAPI * __imp_GetSystemTimePreciseAsFileTime)(LPFILETIME)
    = SS_GetSystemTimePreciseAsFileTimeCompat;
#endif

std::wstring Lower(const std::wstring& s) {
    std::wstring r = s;
    for (auto& c : r) c = (wchar_t)towlower(c);
    return r;
}

std::wstring GetFileName(const std::wstring& p) {
    size_t pos = p.find_last_of(L"\\/");
    return (pos == std::wstring::npos) ? p : p.substr(pos + 1);
}

std::wstring GetExeDir() {
    wchar_t buf[MAX_PATH];
    DWORD n = GetModuleFileNameW(NULL, buf, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return L"";
    std::wstring p(buf, n);
    size_t pos = p.find_last_of(L"\\/");
    if (pos != std::wstring::npos) p = p.substr(0, pos);
    return p;
}

std::wstring ReplaceToken(const std::wstring& tmpl, const std::wstring& token,
                          const std::wstring& rep) {
    std::wstring out = tmpl;
    size_t pos = 0;
    while ((pos = out.find(token, pos)) != std::wstring::npos) {
        out.replace(pos, token.size(), rep);
        pos += rep.size();
    }
    return out;
}

// 把模板中的 {app} 替换为软件显示名
std::wstring ReplaceTokens(const std::wstring& tmpl, const std::wstring& app) {
    return ReplaceToken(tmpl, L"{app}", app);
}

// 把内容里字面的 \n 转成换行
std::wstring ConvertEscapes(const std::wstring& s) {
    std::wstring out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == L'\\' && i + 1 < s.size() && s[i + 1] == L'n') {
            out += L"\r\n";
            ++i;
        } else {
            out += s[i];
        }
    }
    return out;
}

// 读取 exe 版本信息里的 FileDescription 作为软件显示名（枚举 Translation 支持多语言资源）
std::wstring GetFileDescription(const std::wstring& path) {
    DWORD hnd = 0;
    DWORD sz = GetFileVersionInfoSizeW(path.c_str(), &hnd);
    if (!sz) return L"";
    std::vector<BYTE> buf(sz);
    if (!GetFileVersionInfoW(path.c_str(), hnd, sz, buf.data())) return L"";
    struct LangCp { WORD lang, cp; };
    LangCp* langs = NULL;
    UINT n = 0;
    if (VerQueryValueW(buf.data(), L"\\VarFileInfo\\Translation", (void**)&langs, &n) && n >= sizeof(LangCp)) {
        for (UINT i = 0; i < n / sizeof(LangCp); ++i) {
            wchar_t key[64];
            wsprintfW(key, L"\\StringFileInfo\\%04x%04x\\FileDescription", langs[i].lang, langs[i].cp);
            wchar_t* val = NULL;
            UINT vlen = 0;
            if (VerQueryValueW(buf.data(), key, (void**)&val, &vlen) && val && *val) return val;
        }
    }
    wchar_t* val = NULL;
    UINT vlen = 0;
    if (VerQueryValueW(buf.data(), L"\\StringFileInfo\\040904b0\\FileDescription", (void**)&val, &vlen) && val && *val)
        return val;
    return L"";
}

// 判断字符是否为 CJK 汉字（用于"名字-描述"无空格形式时，仅当后接中文才截断，避免误伤 7-Zip 这类）
static bool IsCJK(wchar_t c) {
    return (c >= 0x2E80 && c <= 0x2FFF) ||
           (c >= 0x3400 && c <= 0x4DBF) ||
           (c >= 0x4E00 && c <= 0x9FFF) ||
           (c >= 0xF900 && c <= 0xFAFF);
}

static bool IsSpaceOrTab(wchar_t c) {
    return c == L' ' || c == L'\t' || c == L'　'; // 含全角空格
}

// 全角横杠（不会出现在文件名里，遇到即视为"名字－描述"分隔）
static bool IsWideDash(wchar_t c) {
    return c == L'－' || c == L'—' || c == L'–' ||
           c == L'―' || c == L'─';
}

// 显示名只取 FileDescription 中"名字"部分：去掉横杠及后面的内容。
// 半角连字符仅在两侧有空白、或后接中文时截断（7-Zip、1Password 这类文件名型连字符保留）。
static std::wstring StripDescriptionTail(const std::wstring& desc) {
    for (size_t i = 0; i < desc.size(); ++i) {
        wchar_t c = desc[i];
        if (c == L'-') {
            bool leftSpace = (i > 0) && IsSpaceOrTab(desc[i - 1]);
            bool rightCjk = (i + 1 < desc.size()) && IsCJK(desc[i + 1]);
            if (!leftSpace && !rightCjk) continue;
        } else if (!IsWideDash(c)) {
            continue;
        }
        std::wstring r = desc.substr(0, i);
        while (!r.empty() && IsSpaceOrTab(r.back())) r.pop_back();
        return r;
    }
    return desc;
}

// 得到软件的显示名：FileDescription(去横杠后缀) -> 文件名去扩展名 -> exe 文件名去扩展名
std::wstring GetAppDisplayName(DWORD pid, const std::wstring& path, const std::wstring& exe) {
    std::wstring p = path;
    if (p.empty() && pid) { // path 为空（监控线程没取到）时按 pid 现取
        HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
        if (h) {
            wchar_t buf[MAX_PATH];
            DWORD sz = MAX_PATH;
            if (QueryFullProcessImageNameW(h, 0, buf, &sz)) p.assign(buf, sz);
            CloseHandle(h);
        }
    }
    if (!p.empty()) {
        std::wstring desc = GetFileDescription(p);
        if (!desc.empty()) {
            std::wstring name = StripDescriptionTail(desc);
            if (!name.empty()) return name;
        }
        std::wstring base = GetFileName(p);
        size_t dot = base.find_last_of(L'.');
        if (dot != std::wstring::npos) base = base.substr(0, dot);
        if (!base.empty()) return base;
    }
    std::wstring e = GetFileName(exe);
    size_t dot = e.find_last_of(L'.');
    if (dot != std::wstring::npos) e = e.substr(0, dot);
    return e.empty() ? L"未知程序" : e;
}

// 按 pid 取进程全路径（供启动提醒覆盖层加载程序图标；失败返回空串）
std::wstring QueryProcPath(DWORD pid) {
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return L"";
    wchar_t buf[MAX_PATH];
    DWORD sz = MAX_PATH;
    std::wstring r;
    if (QueryFullProcessImageNameW(h, 0, buf, &sz)) r.assign(buf, sz);
    CloseHandle(h);
    return r;
}

// 文字超出可用宽度时的截断规则：
// 默认模板形如“{app}正在启动，请稍候”——软件名在前、固定文案在后。因此要省略的应是
// 软件名“后面的部分”，固定文案（“正在启动”等）必须完整保留：输出形如
// “名字开头...正在启动，请稍候”。自定模板里软件名不在开头等情况下，退化为保留
// 尽量多的头部与尾部、中间省略。返回的字符串保证在不换行的宽度内可完整画出。
std::wstring FitMiddleText(const std::wstring& s, const std::wstring& app,
                           HDC hdc, HFONT font, int avail) {
    if (avail <= 0) return L"";
    HFONT oldFont = (HFONT)SelectObject(hdc, font);
    SIZE fsz;
    if (GetTextExtentPoint32W(hdc, s.c_str(), (int)s.size(), &fsz) && fsz.cx <= avail) {
        SelectObject(hdc, oldFont);
        return s; // 完全放得下，不截断
    }
    std::wstring dots = L"...";
    SIZE dsz;
    GetTextExtentPoint32W(hdc, dots.c_str(), (int)dots.size(), &dsz);
    int dotW = dsz.cx;
    if (dotW > avail) { SelectObject(hdc, oldFont); return L""; }

    // 文本以软件名开头时，软件名之后的部分视为必须完整保留的固定文案
    bool hasSuffix = !app.empty() && s.size() > app.size() && s.compare(0, app.size(), app) == 0;
    if (hasSuffix) {
        std::wstring suffix = s.substr(app.size());
        SIZE ssz;
        GetTextExtentPoint32W(hdc, suffix.c_str(), (int)suffix.size(), &ssz);
        if (ssz.cx + dotW <= avail) {
            // 固定文案整段保留；剩余宽度给软件名“开头”，省略的是名字后半部分
            int headAvail = avail - ssz.cx - dotW;
            int lo = 0, hi = (int)app.size(), best = 0;
            while (lo <= hi) {
                int mid = (lo + hi) / 2; // 保留软件名开头 mid 个字符
                if (mid == 0) { best = 0; lo = mid + 1; }
                else {
                    SIZE hsz;
                    if (GetTextExtentPoint32W(hdc, app.c_str(), mid, &hsz) && hsz.cx <= headAvail) {
                        best = mid;
                        lo = mid + 1;
                    } else hi = mid - 1;
                }
            }
            std::wstring res = app.substr(0, (size_t)best);
            if (best < (int)app.size()) res += dots;
            res += suffix;
            SelectObject(hdc, oldFont);
            return res;
        }
    }

    // 兜底（自定模板软件名不在开头等）：头部与尾部尽量保留，中间省略
    int lo = 0, hi = (int)s.size(), tailN = 0;
    while (lo <= hi) {
        int mid = (lo + hi) / 2; // 保留末尾 mid 个字符
        if (mid == 0) { tailN = 0; lo = mid + 1; }
        else {
            SIZE tsz;
            if (GetTextExtentPoint32W(hdc, s.c_str() + (int)s.size() - mid, mid, &tsz) && tsz.cx <= avail) {
                tailN = mid;
                lo = mid + 1;
            } else hi = mid - 1;
        }
    }
    std::wstring tail = s.substr((size_t)s.size() - tailN);
    SIZE tw;
    GetTextExtentPoint32W(hdc, tail.c_str(), (int)tail.size(), &tw);
    int headAvail = avail - tw.cx - dotW;
    lo = 0; hi = (int)s.size() - tailN; // 头部不与尾部重叠
    int headN = 0;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (mid == 0) { headN = 0; lo = mid + 1; }
        else {
            SIZE hsz;
            if (GetTextExtentPoint32W(hdc, s.c_str(), mid, &hsz) && hsz.cx <= headAvail) {
                headN = mid;
                lo = mid + 1;
            } else hi = mid - 1;
        }
    }
    std::wstring res = s.substr(0, (size_t)headN);
    if (headN < (int)(s.size() - tailN)) res += dots;
    res += tail;
    SelectObject(hdc, oldFont);
    return res;
}
