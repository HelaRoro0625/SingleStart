// registry.cpp - 注册表读写、设置加载、开机自启、设置读取接口
#include "common.h"

// ---------------------------------------------------------------- 注册表

std::wstring RegGetString(const wchar_t* name, const wchar_t* def) {
    // 先问长度再分配：原先固定 1024 字符的缓冲遇到更长的标题/内容会读取失败，
    // 于是静默回退成默认值（用户输入的长文案在重启后丢失）。
    HKEY k = NULL;
    std::wstring out;
    bool got = false;
    DWORD type = 0, sz = 0;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRegRoot, 0, KEY_READ, &k) == ERROR_SUCCESS) {
        if (RegQueryValueExW(k, name, NULL, &type, NULL, &sz) == ERROR_SUCCESS &&
            type == REG_SZ && sz >= sizeof(wchar_t)) {
            std::vector<wchar_t> buf(sz / sizeof(wchar_t) + 1, 0);
            DWORD sz2 = sz;
            if (RegQueryValueExW(k, name, NULL, &type, (BYTE*)buf.data(), &sz2) == ERROR_SUCCESS) {
                out.assign(buf.data());
                got = true;
            }
        }
        RegCloseKey(k);
    }
    return got ? out : std::wstring(def ? def : L"");
}

void RegSetString(const wchar_t* name, const wchar_t* val) {
    HKEY k = NULL;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kRegRoot, 0, NULL, 0, KEY_WRITE, NULL, &k, NULL) == ERROR_SUCCESS) {
        RegSetValueExW(k, name, 0, REG_SZ, (const BYTE*)val, (DWORD)((wcslen(val) + 1) * sizeof(wchar_t)));
        RegCloseKey(k);
    } else {
        LOGW(L"写注册表失败（字符串）：%ls", name);
    }
}

DWORD RegGetDword(const wchar_t* name, DWORD def) {
    HKEY k = NULL;
    DWORD val = def, sz = sizeof(val), type = 0;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRegRoot, 0, KEY_READ, &k) == ERROR_SUCCESS) {
        if (!(RegQueryValueExW(k, name, NULL, &type, (BYTE*)&val, &sz) == ERROR_SUCCESS && type == REG_DWORD))
            val = def;
        RegCloseKey(k);
    }
    return val;
}

void RegSetDword(const wchar_t* name, DWORD val) {
    HKEY k = NULL;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kRegRoot, 0, NULL, 0, KEY_WRITE, NULL, &k, NULL) == ERROR_SUCCESS) {
        RegSetValueExW(k, name, 0, REG_DWORD, (const BYTE*)&val, sizeof(val));
        RegCloseKey(k);
    } else {
        LOGW(L"写注册表失败（DWORD）：%ls", name);
    }
}

std::vector<std::wstring> RegGetMultiString(const wchar_t* name) {
    std::vector<std::wstring> out;
    HKEY k = NULL;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRegRoot, 0, KEY_READ, &k) == ERROR_SUCCESS) {
        DWORD type = 0, sz = 0;
        if (RegQueryValueExW(k, name, NULL, &type, NULL, &sz) == ERROR_SUCCESS &&
            type == REG_MULTI_SZ && sz >= 2) {
            std::vector<wchar_t> buf(sz / sizeof(wchar_t) + 1, 0);
            RegQueryValueExW(k, name, NULL, &type, (BYTE*)buf.data(), &sz);
            const wchar_t* p = buf.data();
            while (*p) {
                out.push_back(p);
                p += wcslen(p) + 1;
            }
        }
        RegCloseKey(k);
    }
    return out;
}

void RegSetMultiString(const wchar_t* name, const std::vector<std::wstring>& vals) {
    std::wstring data;
    for (auto& v : vals) { data += v; data += L'\0'; }
    data += L'\0';
    if (vals.empty()) data += L'\0'; // 空列表也需双结尾符才是合法的 REG_MULTI_SZ
    HKEY k = NULL;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kRegRoot, 0, NULL, 0, KEY_WRITE, NULL, &k, NULL) == ERROR_SUCCESS) {
        RegSetValueExW(k, name, 0, REG_MULTI_SZ, (const BYTE*)data.c_str(),
                       (DWORD)(data.size() * sizeof(wchar_t)));
        RegCloseKey(k);
    } else {
        LOGW(L"写注册表失败（多字符串）：%ls", name);
    }
}

void LoadSettings() {
    g_settings.titleFormat   = RegGetString(L"TitleFormat", kDefaultTitle);
    g_settings.contentFormat = RegGetString(L"ContentFormat", kDefaultContent);
    g_settings.whitelist     = RegGetMultiString(L"Whitelist");
    DWORD p = RegGetDword(L"PollIntervalMs", kDefaultPollIntervalMs);
    if (p < kPollIntervalMin) p = kPollIntervalMin;
    if (p > kPollIntervalMax) p = kPollIntervalMax;
    g_settings.pollIntervalMs = p;
    g_settings.startupNotify     = RegGetDword(L"StartupNotify", 0) != 0;
    g_settings.launchReminder    = RegGetDword(L"LaunchReminder", 1) != 0; // 默认开启
    // 拦截 与 “拦截后气泡通知” 拆成两个独立开关，默认均开启。
    // 兼容旧版：旧版单一开关 BlockNotify 若为 0 表示用户整体关掉了拦截，映射到两开关均关。
    DWORD oldBlock = RegGetDword(L"BlockNotify", 1);
    g_settings.blockNotify       = oldBlock != 0;
    g_settings.blockDup          = RegGetDword(L"BlockDup", oldBlock) != 0;
    // 目标窗口覆盖：新功能，默认关闭
    g_settings.coverWindow       = RegGetDword(L"CoverWindow", 0) != 0;
    // 提醒定位：默认开启=作者原版（跟随点击位置/窗口上沿）；旧版没有该键时按默认 1 处理
    g_settings.reminderFollow    = RegGetDword(L"ReminderFollowClick", 1) != 0;
    // 拦截到重复启动时是否同时弹出软件自己的提醒卡片：默认开启
    g_settings.blockReminder     = RegGetDword(L"BlockReminder", 1) != 0;
    DWORD dw = RegGetDword(L"DupWindowMs", kDefaultDupWindowMs);
    if (dw < kDupWindowMin) dw = kDupWindowMin;
    if (dw > kDupWindowMax) dw = kDupWindowMax;
    g_settings.dupWindowMs = dw;
    // 运行模式：默认轮询；旧版本没有该键，读不到时按默认处理
    DWORD rm = RegGetDword(L"RunMode", kRunModePolling);
    g_settings.runMode = (rm == kRunModeEvent) ? kRunModeEvent : kRunModePolling;
    // 提醒内容与通知标题是两个独立字段：默认值取 kDefaultTitle。
    // （旧行为是“留空则跟随通知标题”，但改动即自动保存会把标题固化进本字段，
    //   之后改标题不再影响提醒文案，反而不易理解，故改为独立默认值。）
    g_settings.reminderContent   = RegGetString(L"ReminderContent", kDefaultTitle);
    DWORD t = RegGetDword(L"ReminderTimeoutMs", kDefaultReminderTimeout);
    if (t < kReminderTimeoutMin) t = kReminderTimeoutMin;
    if (t > kReminderTimeoutMax) t = kReminderTimeoutMax;
    g_settings.reminderTimeoutMs = t;
    // 调试日志：默认关闭，级别默认 info；旧版本没有这两个键时按默认处理
    g_settings.logEnabled = RegGetDword(L"LogEnabled", 0) != 0;
    DWORD ll = RegGetDword(L"LogLevel", kLogLevelInfo);
    if (ll > kLogLevelError) ll = kLogLevelInfo;
    g_settings.logLevel = ll;
    // 兼容旧版本：剥掉模板里残留的 {count}（新版已不支持）
    g_settings.titleFormat   = ReplaceToken(g_settings.titleFormat, L"{count}", L"");
    g_settings.contentFormat = ReplaceToken(g_settings.contentFormat, L"{count}", L"");
    LOGD(L"设置已加载：运行模式=%lu 扫描间隔=%lums 重复窗口=%lums 日志=%d/%lu 白名单=%lu 项",
         (unsigned long)g_settings.runMode, (unsigned long)g_settings.pollIntervalMs,
         (unsigned long)g_settings.dupWindowMs, g_settings.logEnabled ? 1 : 0,
         (unsigned long)g_settings.logLevel, (unsigned long)g_settings.whitelist.size());
}

// 当前进程扫描间隔（毫秒）：UI 线程保存时写入，监控线程每轮读取，改动即时生效
DWORD GetPollIntervalMs() {
    EnterCriticalSection(&g_settingsLock);
    DWORD p = g_settings.pollIntervalMs;
    LeaveCriticalSection(&g_settingsLock);
    if (p < kPollIntervalMin) p = kPollIntervalMin;
    if (p > kPollIntervalMax) p = kPollIntervalMax;
    return p;
}

// 当前"重复启动判定时间"（毫秒）：监控线程每轮读取，设置改动即时生效
DWORD GetDupWindowMs() {
    EnterCriticalSection(&g_settingsLock);
    DWORD v = g_settings.dupWindowMs;
    LeaveCriticalSection(&g_settingsLock);
    if (v < kDupWindowMin) v = kDupWindowMin;
    if (v > kDupWindowMax) v = kDupWindowMax;
    return v;
}

// 当前运行模式。窗口事件钩子创建失败时本会话退回轮询（见 g_eventModeFailed）
DWORD GetRunMode() {
    EnterCriticalSection(&g_settingsLock);
    DWORD m = g_settings.runMode;
    LeaveCriticalSection(&g_settingsLock);
    if (InterlockedCompareExchange(&g_eventModeFailed, 0, 0) != 0) return kRunModePolling;
    return (m == kRunModeEvent) ? kRunModeEvent : kRunModePolling;
}

// 通知标题/内容模板（托盘线程弹通知时读取；与 WinUI 版 SettingsManager.Formats() 对应）
void GetFormats(std::wstring& title, std::wstring& content) {
    EnterCriticalSection(&g_settingsLock);
    title   = g_settings.titleFormat;
    content = g_settings.contentFormat;
    LeaveCriticalSection(&g_settingsLock);
}

// 提醒内容的“实际生效值”：用户没填过（空）就回退到通知标题模板，
// 与设置窗口回填 / 运行时 ShowReminder 的取用逻辑保持一致（避免界面显示空白）。
std::wstring EffectiveReminderContent() {
    return g_settings.reminderContent.empty() ? g_settings.titleFormat
                                              : g_settings.reminderContent;
}

// ---------------------------------------------------------------- 开机自启

bool IsAutoStartEnabled() {
    HKEY k;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRunKey, 0, KEY_READ, &k) == ERROR_SUCCESS) {
        DWORD type = 0, sz = 0;
        LONG r = RegQueryValueExW(k, kRunValueName, NULL, &type, NULL, &sz);
        RegCloseKey(k);
        return r == ERROR_SUCCESS;
    }
    return false;
}

void ApplyAutoStart(bool enable) {
    HKEY k = NULL;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kRunKey, 0, NULL, 0, KEY_WRITE, NULL, &k, NULL) != ERROR_SUCCESS) {
        LOGW(L"打开开机自启注册表键失败");
        return;
    }
    if (enable) {
        wchar_t exe[MAX_PATH];
        if (GetModuleFileNameW(NULL, exe, MAX_PATH)) {
            std::wstring val = L"\"" + std::wstring(exe) + L"\"";
            RegSetValueExW(k, kRunValueName, 0, REG_SZ, (const BYTE*)val.c_str(),
                           (DWORD)((val.size() + 1) * sizeof(wchar_t)));
        }
    } else {
        RegDeleteValueW(k, kRunValueName);
    }
    RegCloseKey(k);
    LOGI(L"开机自启已%ls", enable ? L"启用" : L"关闭");
}
