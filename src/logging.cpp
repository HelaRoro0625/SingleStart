// logging.cpp - 运行日志（可按级别开关，也可由命令行参数临时覆盖设置）
//
// 日志写到程序所在目录的 SingleStart.log（不可写时退回 %TEMP%），UTF-16LE 带 BOM，
// 与 error_log.txt 一致，记事本可直接打开。单文件超过 1 MB 时在本次运行首次写入前
// 轮转为 SingleStart.log.old，避免无限增长。
//
// 设置里的“启用日志记录 / 日志级别”在打开设置界面修改时即时生效；
// 命令行 /log:debug（或 --log=debug）只对本次运行生效，并忽略设置里的开关与级别。
#include "common.h"
#include <cstdarg>

static CRITICAL_SECTION g_logLock;
static bool  g_logLockReady = false;
static volatile LONG g_logEnabled = 0;             // 是否记录
static volatile LONG g_logLevel = (LONG)kLogLevelInfo; // 最低记录级别
static volatile LONG g_logOverride = 0;            // 命令行是否覆盖了设置
static std::wstring g_logPath;
static bool g_logPathReady = false;
static bool g_logRotated = false;

static const wchar_t* LevelTag(DWORD level) {
    switch (level) {
    case kLogLevelDebug:   return L"DEBUG";
    case kLogLevelWarning: return L"WARN ";
    case kLogLevelError:   return L"ERROR";
    default:               return L"INFO ";
    }
}

// 解析日志文件路径（在锁内调用）：优先程序目录，不可写时退回 %TEMP%
static const std::wstring& LogPathLocked() {
    if (g_logPathReady) return g_logPath;
    std::wstring p = GetExeDir() + L"\\SingleStart.log";
    HANDLE h = CreateFileW(p.c_str(), FILE_APPEND_DATA,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                           OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h != INVALID_HANDLE_VALUE) {
        CloseHandle(h);
        g_logPath = p;
    } else {
        wchar_t tmp[MAX_PATH] = { 0 };
        GetTempPathW(MAX_PATH, tmp);
        g_logPath = std::wstring(tmp) + L"SingleStart.log";
    }
    g_logPathReady = true;
    return g_logPath;
}

// 单文件超过 1 MB 时轮转一次（在锁内调用，本次运行只尝试一次）
static void RotateIfNeededLocked() {
    if (g_logRotated) return;
    g_logRotated = true;
    const std::wstring& path = LogPathLocked();
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return;
    LARGE_INTEGER sz;
    sz.QuadPart = 0;
    BOOL ok = GetFileSizeEx(h, &sz);
    CloseHandle(h);
    if (!ok || sz.QuadPart <= 1024 * 1024) return;
    std::wstring oldPath = path + L".old";
    DeleteFileW(oldPath.c_str());
    MoveFileW(path.c_str(), oldPath.c_str()); // 失败（被占用等）就继续追加，不影响记录
}

void LogInit() {
    if (g_logLockReady) return;
    InitializeCriticalSection(&g_logLock);
    g_logLockReady = true;
}

void LogShutdown() {
    // 进程即将退出，监控线程可能还在运行；只关闭记录，不销毁锁，避免并发访问已销毁的临界区。
    InterlockedExchange(&g_logEnabled, 0);
}

void LogSetRuntime(bool enabled, DWORD level) {
    if (level > kLogLevelError) level = kLogLevelInfo;
    InterlockedExchange(&g_logLevel, (LONG)level);
    InterlockedExchange(&g_logEnabled, enabled ? 1 : 0);
}

bool LogCommandLineOverride() {
    return InterlockedCompareExchange(&g_logOverride, 0, 0) != 0;
}

// 把 "debug" / "info" / "warning" / "error" / "off" 解析为开关与级别
static bool ParseLevelToken(const std::wstring& raw, bool& enabled, DWORD& level) {
    std::wstring s = Lower(raw);
    if (s == L"debug" || s == L"d") {
        enabled = true; level = kLogLevelDebug; return true;
    }
    if (s == L"info" || s == L"information" || s == L"i") {
        enabled = true; level = kLogLevelInfo; return true;
    }
    if (s == L"warning" || s == L"warn" || s == L"w") {
        enabled = true; level = kLogLevelWarning; return true;
    }
    if (s == L"error" || s == L"err" || s == L"e") {
        enabled = true; level = kLogLevelError; return true;
    }
    if (s == L"off" || s == L"none" || s == L"disable" || s == L"0") {
        enabled = false; level = kLogLevelInfo; return true;
    }
    return false;
}

static bool StartsWith(const std::wstring& s, const wchar_t* prefix) {
    size_t n = wcslen(prefix);
    return s.size() >= n && s.compare(0, n, prefix) == 0;
}

static void SplitArgs(const std::wstring& s, std::vector<std::wstring>& out) {
    size_t i = 0;
    while (i < s.size()) {
        while (i < s.size() && iswspace(s[i])) ++i;
        if (i >= s.size()) break;
        std::wstring tok;
        if (s[i] == L'"') {
            ++i;
            while (i < s.size() && s[i] != L'"') tok += s[i++];
            if (i < s.size()) ++i; // 跳过收尾引号
        } else {
            while (i < s.size() && !iswspace(s[i])) tok += s[i++];
        }
        out.push_back(tok);
    }
}

// 支持的写法：/log:debug、/log=debug、--log=debug、-log=debug，
// 以及单独一个 /log 或 --log 后跟级别。级别：debug / info / warning / error（也接受 off）。
bool LogParseCommandLine(const wchar_t* cmdLine) {
    if (!cmdLine) return false;
    std::vector<std::wstring> args;
    SplitArgs(cmdLine, args);

    bool any = false, enabled = true;
    DWORD level = kLogLevelInfo;
    for (size_t i = 0; i < args.size(); ++i) {
        std::wstring t = Lower(args[i]);
        std::wstring val;
        bool hasVal = false;
        if (StartsWith(t, L"--log=")) { val = t.substr(6); hasVal = true; }
        else if (StartsWith(t, L"/log=")) { val = t.substr(5); hasVal = true; }
        else if (StartsWith(t, L"/log:")) { val = t.substr(5); hasVal = true; }
        else if (StartsWith(t, L"-log=")) { val = t.substr(5); hasVal = true; }
        else if (StartsWith(t, L"-log:")) { val = t.substr(5); hasVal = true; }
        else if (t == L"--log" || t == L"/log" || t == L"-log") {
            if (i + 1 < args.size()) { val = args[++i]; hasVal = true; }
        }
        if (!hasVal) continue;
        bool en, lvOk;
        DWORD lv;
        lvOk = ParseLevelToken(val, en, lv);
        if (lvOk) {
            any = true;
            enabled = en;
            level = lv;
        }
    }
    if (any) {
        InterlockedExchange(&g_logOverride, 1);
        LogSetRuntime(enabled, level);
    }
    return any;
}

// 按设置应用日志开关/级别；命令行覆盖时忽略设置（以参数为准）
void LogApplySettings() {
    if (LogCommandLineOverride()) return;
    EnterCriticalSection(&g_settingsLock);
    bool enabled = g_settings.logEnabled;
    DWORD level = g_settings.logLevel;
    LeaveCriticalSection(&g_settingsLock);
    LogSetRuntime(enabled, level);
}

void LogWrite(DWORD level, const wchar_t* fmt, ...) {
    if (!g_logLockReady) return;
    if (InterlockedCompareExchange(&g_logEnabled, 0, 0) == 0) return;
    if ((LONG)level < InterlockedCompareExchange(&g_logLevel, 0, 0)) return;

    wchar_t msg[4096];
    msg[0] = 0;
    msg[4095] = 0;
    va_list ap;
    va_start(ap, fmt);
    int n = _vsnwprintf(msg, 4094, fmt, ap);
    va_end(ap);
    if (n >= 0 && n < 4094) msg[n] = 0;
    else msg[4094] = 0;

    SYSTEMTIME st;
    GetLocalTime(&st);
    wchar_t head[128];
    wsprintfW(head, L"[%04d-%02d-%02d %02d:%02d:%02d.%03d] [%s] [pid:%lu tid:%lu] ",
              st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond,
              st.wMilliseconds, LevelTag(level),
              (unsigned long)GetCurrentProcessId(), (unsigned long)GetCurrentThreadId());

    std::wstring line = std::wstring(head) + msg + L"\r\n";

    EnterCriticalSection(&g_logLock);
    RotateIfNeededLocked();
    HANDLE h = CreateFileW(g_logPath.c_str(), FILE_APPEND_DATA,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                           OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h != INVALID_HANDLE_VALUE) {
        if (GetFileSize(h, NULL) == 0) { // 空文件先写 UTF-16LE BOM，方便记事本识别
            const wchar_t bom = 0xFEFF;
            DWORD w = 0;
            WriteFile(h, &bom, sizeof(bom), &w, NULL);
        }
        DWORD w = 0;
        WriteFile(h, line.c_str(), (DWORD)(line.size() * sizeof(wchar_t)), &w, NULL);
        FlushFileBuffers(h);
        CloseHandle(h);
    }
    LeaveCriticalSection(&g_logLock);
}
