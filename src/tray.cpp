// tray.cpp - 托盘图标 / 气泡 / 托盘窗口 / 低层鼠标钩子
#include "common.h"

static const GUID kIconGuid =
    { 0x7a2f5b3c, 0x1e4d, 0x4f6a, { 0x9b, 0x8c, 0x3d, 0x2e, 0x1f, 0x0a, 0x5b, 0x6c } };

static ULONGLONG g_lastBlockBalloonTick = 0; // 上一次"拦截气泡"的时间：同一波连点只弹一条通知
static bool g_trayUseGuid = true;            // 当前托盘图标是按 GUID 注册还是按 hWnd+uID 注册

// 添加失败后的重试节奏：先快（开机自启时任务栏多半还没就绪），再慢（资源管理器正在重启等）。
// 重试全部异步进行（SetTimer + 消息循环），不阻塞 UI 线程——旧版在启动时 Sleep(200)×20，
// 那 4 秒里窗口消息一条都收不到（包括 TaskbarCreated），任务栏刚好在那期间就绪也发现不了。
static const int  kTrayRetryFastMs  = 500;  // 快重试间隔
static const int  kTrayRetryFastMax = 40;   // 快重试次数（约 20 秒）
static const int  kTrayRetrySlowMs  = 5000; // 慢重试间隔
static const int  kTrayRetrySlowMax = 60;   // 慢重试次数（约 5 分钟）
static int  g_trayRetryCount   = 0;
static bool g_trayRetryTimerOn = false;
static bool g_startupNotifyQueued = false;  // "启动时通知"是否已经排过队（重试成功后再补发一次）

// 低层鼠标钩子：记录最近一次左键点击的屏幕坐标。
// 注：触控在 Win10/11 上不保证注入鼠标消息，故此处只是"点击位置"的首选来源，
// 拿不到时覆盖层会改按目标程序主窗口定位（见 ShowReminder / ReminderTimerTick）。
static POINT g_lastClick = { -1, -1 };
static ULONGLONG g_lastClickTick = 0;
static bool g_hasClick = false;

// ---------------------------------------------------------------- 托盘气泡

// 尝试用指定方式注册托盘图标（一次）
static bool TrayAddOnce(bool useGuid) {
    NOTIFYICONDATAW nid;
    ZeroMemory(&nid, sizeof(nid));
    nid.cbSize = sizeof(nid);
    nid.hWnd = g_trayWnd;
    nid.uID = 1;
    nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP | (useGuid ? NIF_GUID : 0);
    nid.uCallbackMessage = WM_TRAYICON;
    if (useGuid) nid.guidItem = kIconGuid;
    nid.hIcon = g_icon;
    SetStr(nid.szTip, kTrayTip);
    SetLastError(0);
    return Shell_NotifyIconW(NIM_ADD, &nid) != FALSE;
}

// 按指定方式删除托盘图标（残留清理用；图标本来就不存在时返回 false，属正常情况）
static bool TrayDeleteOnce(bool useGuid) {
    NOTIFYICONDATAW nid;
    ZeroMemory(&nid, sizeof(nid));
    nid.cbSize = sizeof(nid);
    nid.hWnd = g_trayWnd;
    nid.uID = 1;
    if (useGuid) {
        nid.uFlags = NIF_GUID;
        nid.guidItem = kIconGuid;
    }
    SetLastError(0);
    return Shell_NotifyIconW(NIM_DELETE, &nid) != FALSE;
}

// 探测图标是不是真的还在通知区域里。
//
// 这是本文件里最重要的一段：Shell_NotifyIcon(NIM_ADD) 返回 FALSE 并**不代表**图标没加上。
// 实测（Win11 26200）：
//   * 上一次运行异常退出，同 GUID 的条目还挂在已经销毁的窗口上 -> 新窗口 NIM_ADD 返回 FALSE
//     （GetLastError=0x80004005），但托盘里那个图标就在那儿；
//   * 资源管理器刚重启、任务栏还没恢复完时也会误报失败。
// 而 NIM_SETVERSION 对“不存在的图标”一定返回 FALSE（同样是 0x80004005），图标在就返回 TRUE，
// 所以用它复核 NIM_ADD 的结果：既不会把“其实已添加”误判成失败（旧版就是这样误杀自己的），
// 也不会重复添加造成托盘里出现两个图标。
static bool TrayExists(bool useGuid) {
    NOTIFYICONDATAW nid;
    ZeroMemory(&nid, sizeof(nid));
    nid.cbSize = sizeof(nid);
    nid.hWnd = g_trayWnd;
    nid.uID = 1;
    nid.uVersion = NOTIFYICON_VERSION_4;
    if (useGuid) {
        nid.uFlags = NIF_GUID;
        nid.guidItem = kIconGuid;
    }
    SetLastError(0);
    return Shell_NotifyIconW(NIM_SETVERSION, &nid) != FALSE;
}

// 通知回调版本设为 NOTIFYICON_VERSION_4（回调 lParam 低 16 位才是鼠标消息）
static void TraySetVersion() {
    NOTIFYICONDATAW nid;
    ZeroMemory(&nid, sizeof(nid));
    nid.cbSize = sizeof(nid);
    nid.hWnd = g_trayWnd;
    nid.uID = 1;
    nid.uVersion = NOTIFYICON_VERSION_4;
    if (g_trayUseGuid) {
        nid.uFlags = NIF_GUID;
        nid.guidItem = kIconGuid;
    }
    SetLastError(0);
    Shell_NotifyIconW(NIM_SETVERSION, &nid);
}

// 刷新图标与提示文字：GUID 条目被 Shell 恢复成旧图标、或中文提示没写进去时，用这个兜底
static void TrayRefresh() {
    NOTIFYICONDATAW nid;
    ZeroMemory(&nid, sizeof(nid));
    nid.cbSize = sizeof(nid);
    nid.hWnd = g_trayWnd;
    nid.uID = 1;
    nid.uFlags = NIF_ICON | NIF_TIP | (g_trayUseGuid ? NIF_GUID : 0);
    if (g_trayUseGuid) nid.guidItem = kIconGuid;
    nid.hIcon = g_icon;
    SetStr(nid.szTip, kTrayTip);
    SetLastError(0);
    Shell_NotifyIconW(NIM_MODIFY, &nid);
}

static void DisarmTrayRetry() {
    if (g_trayRetryTimerOn && g_trayWnd) KillTimer(g_trayWnd, IDT_TRAY);
    g_trayRetryTimerOn = false;
}

// 安排下一次重试（快重试用完转慢重试；再失败就停手，等 TaskbarCreated 再试）
static void ArmTrayRetry() {
    if (!g_trayWnd) return;
    ++g_trayRetryCount;
    if (g_trayRetryCount > kTrayRetryFastMax + kTrayRetrySlowMax) {
        DisarmTrayRetry();
        LOGW(L"托盘图标已连续重试 %d 次仍未成功，停止重试（资源管理器重启时会再试）", g_trayRetryCount);
        return;
    }
    UINT delay = (g_trayRetryCount <= kTrayRetryFastMax)
                     ? (UINT)kTrayRetryFastMs : (UINT)kTrayRetrySlowMs;
    SetTimer(g_trayWnd, IDT_TRAY, delay, NULL);
    g_trayRetryTimerOn = true;
    if (g_trayRetryCount == 1) LOGI(L"托盘图标将在后台重试（先每 %d ms 一次）", kTrayRetryFastMs);
    // 重试进入“慢速阶段”说明不是启动竞态了：提示用户一次，程序继续在后台跑着重试
    if (g_trayRetryCount == kTrayRetryFastMax + 1)
        ReportStartupProblem(L"托盘图标添加失败（已重试约 20 秒）");
}

// 添加托盘图标（只尝试一次，失败会排队后台重试）。返回图标当前是否可用。
bool AddTrayIcon() {
    if (g_trayAdded) return true;

    // 开机自启时这里可能是 0：任务栏还没建好，仅用于日志定位
    if (!FindWindowW(L"Shell_TrayWnd", NULL))
        LOGW(L"添加托盘图标时任务栏尚未就绪（找不到 Shell_TrayWnd）");

    // 上一次异常退出 / 资源管理器重启可能残留同 GUID（或同 hWnd+uID）的条目。
    // 残留条目会让 NIM_ADD 直接失败，所以两种身份都先删一次再添加。
    bool cleanedGuid  = TrayDeleteOnce(true);
    bool cleanedPlain = TrayDeleteOnce(false);
    if (cleanedGuid || cleanedPlain)
        LOGI(L"已清理残留托盘图标（GUID=%d，无 GUID=%d）", (int)cleanedGuid, (int)cleanedPlain);

    bool ok = false;
    if (TrayAddOnce(true)) {
        g_trayUseGuid = true;
        ok = true;
    } else {
        DWORD e1 = GetLastError(); // 紧跟在调用后取，Shell 会设置成 0x80004005 之类
        if (TrayAddOnce(false)) {
            g_trayUseGuid = false;
            ok = true;
            LOGW(L"GUID 方式添加托盘图标失败（GetLastError=%lu），已改用不带 GUID 的方式",
                 (unsigned long)e1);
        } else {
            DWORD e2 = GetLastError();
            // 两种方式都报失败：多半是刚删掉的残留条目还没被 Shell 回收完，再清一次重试；
            // 真不行再用 NIM_SETVERSION 复核，避免把“其实已经添加成功”误判成失败。
            TrayDeleteOnce(true);
            TrayDeleteOnce(false);
            if (TrayAddOnce(true)) {
                g_trayUseGuid = true;
                ok = true;
                LOGI(L"再次清理残留后成功添加托盘图标（GUID）");
            } else if (TrayAddOnce(false)) {
                g_trayUseGuid = false;
                ok = true;
                LOGI(L"再次清理残留后成功添加托盘图标（无 GUID）");
            } else if (TrayExists(true)) {
                g_trayUseGuid = true;
                ok = true;
                LOGW(L"托盘图标其实已存在（NIM_ADD 误报失败，GetLastError=%lu/%lu），按已添加处理",
                     (unsigned long)e1, (unsigned long)e2);
            } else if (TrayExists(false)) {
                g_trayUseGuid = false;
                ok = true;
                LOGW(L"托盘图标其实已存在（无 GUID，GetLastError=%lu/%lu），按已添加处理",
                     (unsigned long)e1, (unsigned long)e2);
            } else {
                LOGW(L"添加托盘图标失败（GUID 方式=%lu，无 GUID 方式=%lu），稍后自动重试",
                     (unsigned long)e1, (unsigned long)e2);
                ArmTrayRetry();
                return false;
            }
        }
    }

    g_trayAdded = true;
    g_trayRetryCount = 0;
    DisarmTrayRetry();
    TraySetVersion();
    TrayRefresh();
    if (!g_startupNotifyQueued) {
        // 启动时通知：图标晚到时补发一次（旧版图标没加成功就永远收不到这条通知）
        bool notify = false;
        EnterCriticalSection(&g_settingsLock);
        notify = g_settings.startupNotify;
        LeaveCriticalSection(&g_settingsLock);
        if (notify) {
            g_startupNotifyQueued = true;
            PostMessageW(g_trayWnd, WM_SHOW_STARTUP, 0, 0);
        }
    }
    return true;
}

void RemoveTrayIcon() {
    if (!g_trayAdded) return;
    LOGD(L"移除托盘图标");
    TrayDeleteOnce(g_trayUseGuid);
    TrayDeleteOnce(!g_trayUseGuid); // 另一种身份也清一遍：退出后不要给下次启动留残留条目
    g_trayAdded = false;
}

static void TrayRetryTick() {
    if (g_trayAdded) {
        DisarmTrayRetry();
        return;
    }
    if (g_trayRetryCount > kTrayRetryFastMax + kTrayRetrySlowMax) {
        DisarmTrayRetry();
        return;
    }
    LOGI(L"重试添加托盘图标（第 %d 次）", g_trayRetryCount + 1);
    AddTrayIcon(); // 成功会自己停掉定时器；失败会再次排队
}

// 显示临时气泡通知（Win11 下为横幅，默认不进通知中心）
void ShowBalloon(const wchar_t* title, const wchar_t* text) {
    LOGD(L"显示托盘气泡：%ls | %ls", title ? title : L"", text ? text : L"");
    if (!g_trayAdded) { // 图标还没加上，气泡无处可挂，直接跳过（不要让它看起来像错误）
        LOGW(L"托盘图标尚未添加，气泡通知已跳过");
        return;
    }
    NOTIFYICONDATAW nid;
    ZeroMemory(&nid, sizeof(nid));
    nid.cbSize = sizeof(nid);
    nid.hWnd = g_trayWnd;
    nid.uID = 1;
    // 图标以 GUID 注册时，NIM_MODIFY 必须同样带上 GUID 才能定位到图标
    nid.uFlags = NIF_INFO | (g_trayUseGuid ? NIF_GUID : 0);
    if (g_trayUseGuid) nid.guidItem = kIconGuid;
    nid.dwInfoFlags = NIIF_INFO;
    SetStr(nid.szInfoTitle, title);
    SetStr(nid.szInfo, text);
    Shell_NotifyIconW(NIM_MODIFY, &nid);
}

// ---------------------------------------------------------------- 鼠标钩子

// 是否还有"新鲜"的用户点击位置（在 kClickFreshMs 内由低层钩子记录）
bool GetLastClickPoint(POINT& out, ULONGLONG now) {
    if (!g_hasClick) return false;
    if (now - g_lastClickTick > kClickFreshMs) return false;
    out = g_lastClick;
    return true;
}

// 点击是否落在可能拉起新程序的位置（任务栏 / 桌面 / 开始菜单或搜索 / 资源管理器）。
// 只认这几类顶层窗口的类名，避免在普通应用里每点一下都触发额外的进程扫描。
static bool IsLaunchClick(POINT pt) {
    HWND h = WindowFromPoint(pt);
    if (!h) return false;
    HWND root = GetAncestor(h, GA_ROOT);
    if (!root) root = h;
    wchar_t cls[64] = { 0 };
    if (!GetClassNameW(root, cls, 64)) return false;
    return _wcsicmp(cls, L"Shell_TrayWnd") == 0 ||                // 任务栏（含应用按钮）
           _wcsicmp(cls, L"Progman") == 0 ||                     // 桌面
           _wcsicmp(cls, L"WorkerW") == 0 ||                     // 桌面（图标/壁纸宿主）
           _wcsicmp(cls, L"CabinetWClass") == 0 ||               // 文件资源管理器
           _wcsicmp(cls, L"Windows.UI.Core.CoreWindow") == 0 ||  // 开始菜单/搜索/UWP
           _wcsicmp(cls, L"XamlExplorerHostIslandWindow") == 0;  // Win11 开始菜单/搜索
}

// 低层鼠标钩子：记录最近一次左键点击（供覆盖层第①级定位）。
// 另外，若点击可能拉起新程序，就唤醒轮询循环并进入 2 秒的快速扫描期——
// 这样即使扫描间隔设得较大（如 500ms），也能抓住“启动即退出”的第二实例；
// 空闲时没有点击，仍完全按用户设置的间隔扫描。
LRESULT CALLBACK MouseHookProc(int code, WPARAM wp, LPARAM lp) {
    if (code == HC_ACTION && wp == WM_LBUTTONDOWN) {
        MSLLHOOKSTRUCT* ms = (MSLLHOOKSTRUCT*)lp;
        g_lastClick = ms->pt;
        g_lastClickTick = GetTickCount64();
        g_hasClick = true;
        if (IsLaunchClick(ms->pt)) {
            g_shellClickTick = GetTickCount();
            if (g_monitorWake) SetEvent(g_monitorWake);
            LOGD(L"任务栏/桌面类点击，进入 2 秒快速扫描（x=%ld y=%ld）", ms->pt.x, ms->pt.y);
        }
    }
    return CallNextHookEx(NULL, code, wp, lp);
}

// ---------------------------------------------------------------- 托盘窗口

static void ShowTrayMenu(HWND hwnd) {
    LOGD(L"显示托盘右键菜单");
    HMENU m = CreatePopupMenu();
    AppendMenuW(m, MF_STRING, IDM_SETTINGS, L"打开设置");
    AppendMenuW(m, MF_SEPARATOR, 0, NULL);
    AppendMenuW(m, MF_STRING, IDM_EXIT, L"退出");
    POINT pt;
    GetCursorPos(&pt);
    SetForegroundWindow(hwnd);
    TrackPopupMenu(m, TPM_RIGHTBUTTON | TPM_BOTTOMALIGN | TPM_LEFTALIGN, pt.x, pt.y, 0, hwnd, NULL);
    PostMessageW(hwnd, WM_NULL, 0, 0);
    DestroyMenu(m);
}

static LRESULT CALLBACK TrayProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    // 资源管理器重启后会广播 TaskbarCreated，托盘图标随之丢失，需要重新添加
    if (g_msgTaskbarCreated != 0 && msg == g_msgTaskbarCreated) {
        LOGI(L"资源管理器重启（TaskbarCreated），重新添加托盘图标");
        RemoveTrayIcon();
        g_trayRetryCount = 0; // 新一轮重试预算
        if (!AddTrayIcon())
            LOGW(L"资源管理器重启后添加托盘图标失败，已排队重试");
        return 0;
    }
    // 系统切换浅色/深色（lParam 为 "ImmersiveColorSet"）：设置界面与提醒卡片一起跟着换
    if (msg == WM_SETTINGCHANGE && lp && !IsBadStringPtrW((LPCWSTR)lp, 64) &&
        _wcsicmp((const wchar_t*)lp, L"ImmersiveColorSet") == 0) {
        OnSystemThemeMaybeChanged();
        return 0;
    }
    switch (msg) {
    case WM_TRAYICON: {
        // 真实托盘回调的 lParam 高 16 位可能带标志（如 0x00010202），
        // 鼠标消息码在低 16 位，必须用 LOWORD 提取
        UINT ev = LOWORD(lp);
        LOGD(L"托盘图标消息：ev=0x%04x", ev);
        if (ev == WM_LBUTTONUP) {
            OpenSettings();
        } else if (ev == WM_RBUTTONUP || ev == WM_CONTEXTMENU) {
            ShowTrayMenu(hwnd);
        }
        break;
    }
    case WM_BLOCKED: {
        // 拦截到重复启动：第一次拦下就立刻弹气泡（原来要等连点结束、防抖 700ms 才弹，
        // 通知会迟到，且显示的是最后一次点击的软件名）。
        // 同一波连点（落在判定时间窗口内）只弹一条，避免连点刷屏。
        // 是否弹系统通知由 blockNotify 决定；关闭"拦截时同时弹出提醒"(blockReminder) 时，
        // 把这次重复启动连带的软件提醒卡片收掉（不然首实例弹出的卡片会留在屏幕上，看起来开关无效）。
        LaunchEvent* e = (LaunchEvent*)lp;
        if (e) {
            LOGW(L"拦截重复启动：%ls (pid=%lu)", e->exe.c_str(), (unsigned long)e->pid);
            EnterCriticalSection(&g_settingsLock);
            bool blockNotify   = g_settings.blockNotify;
            bool blockReminder = g_settings.blockReminder;
            LeaveCriticalSection(&g_settingsLock);
            if (blockNotify) {
                ULONGLONG now = GetTickCount64();
                DWORD gap = GetDupWindowMs();
                if (g_lastBlockBalloonTick == 0 || now - g_lastBlockBalloonTick >= (ULONGLONG)gap) {
                    g_lastBlockBalloonTick = now;
                    std::wstring app = GetAppDisplayName(e->pid, e->path, e->exe);
                    std::wstring titleFmt, contentFmt;
                    GetFormats(titleFmt, contentFmt);
                    std::wstring title   = ReplaceTokens(titleFmt, app);
                    std::wstring content = ConvertEscapes(ReplaceTokens(contentFmt, app));
                    ShowBalloon(title.c_str(), content.c_str());
                }
            }
            if (!blockReminder)
                DismissRemindersForApp(Lower(e->path), Lower(e->exe));
            delete e;
        }
        return 0;
    }
    case WM_REMINDER: {
        // 检测到软件启动：显示覆盖层提醒（无论是否被拦截）
        LaunchEvent* e = (LaunchEvent*)lp;
        if (e) {
            LOGD(L"启动提醒事件：%ls (pid=%lu)", e->exe.c_str(), (unsigned long)e->pid);
            EnterCriticalSection(&g_settingsLock);
            bool remind = g_settings.launchReminder;
            std::wstring contentFmt = EffectiveReminderContent(); // 未自定义则用通知标题
            DWORD to = g_settings.reminderTimeoutMs;
            LeaveCriticalSection(&g_settingsLock);
            if (remind) {
                std::wstring app = GetAppDisplayName(e->pid, e->path, e->exe);
                std::wstring txt = ReplaceTokens(contentFmt, app);
                // 覆盖层左侧要显示程序图标，需要给到进程的 exe 路径
                std::wstring iconPath = e->path.empty() ? QueryProcPath(e->pid) : e->path;
                ShowReminder(e->pid, ConvertEscapes(txt), app, to, iconPath, e->exe);
            }
            delete e;
        }
        return 0;
    }
    case WM_SHOW_STARTUP:
        LOGD(L"启动通知：设置 1.5 秒后显示");
        SetTimer(hwnd, IDT_STARTUP, 1500, NULL); // 稍作延迟，避免刚启动系统未就绪时气泡被吞
        return 0;
    case WM_TIMER:
        if (wp == IDT_STARTUP) {
            KillTimer(hwnd, IDT_STARTUP);
            ShowBalloon(L"SingleStart 已启动",
                        L"SingleStart 正在后台运行。");
        } else if (wp == IDT_TRAY) {
            TrayRetryTick();
        }
        break;
    case WM_COMMAND:
        if (LOWORD(wp) == IDM_SETTINGS) OpenSettings();
        else if (LOWORD(wp) == IDM_EXIT) {
            LOGI(L"用户从托盘菜单退出");
            if (g_settingsPage) SaveSettings();
            PostQuitMessage(0);
        }
        break;
    case WM_DESTROY:
        PostQuitMessage(0);
        break;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

void RegisterTrayClass() {
    WNDCLASSEXW wc;
    ZeroMemory(&wc, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = TrayProc;
    wc.hInstance = g_hInst;
    wc.lpszClassName = kTrayWndClass;
    RegisterClassExW(&wc);
}
