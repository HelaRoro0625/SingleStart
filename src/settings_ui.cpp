// settings_ui.cpp - 设置窗口、页面排版、白名单列表、保存与还原
#include "common.h"

static int       g_contentHeight = 0;
static int       g_scrollPos     = 0;
static HFONT     g_font          = NULL;

// 设置页控件登记表：按这张表统一排版（表内顺序 = 页面上到下）
struct PageItem { HWND hwnd; int indent; int h; int gapAfter; };
static std::vector<PageItem> g_pageItems;

static LRESULT CALLBACK SettingsProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
static LRESULT CALLBACK PageProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
static void LayoutPage(HWND host);
static void SubclassWhitelistList(HWND wlList);
static void SubclassContentEdit(HWND edit);
static void ApplyScroll(HWND hwnd);
static bool HandleChildWheel(HWND child, WPARAM wp);
static void EnableTouchPan(HWND child);

// ---------------------------------------------------------------- 触屏滑动
//
// 触控在 Win32 里会被系统“提升”成鼠标消息，所以点按按钮/勾选框本来就能用；
// 但单指拖动不会自动滚动页面（那需要 Direct Manipulation / WM_POINTER 自己实现），
// 这里补上：单指上下滑 = 整页跟随手指滚动。
//   * 只认触控/笔“提升”出来的鼠标消息（GetMessageExtraInfo 带 0xFF515700 签名），
//     鼠标拖动的行为保持系统默认（例如在通知内容里拖动选字）；
//   * 位移超过阈值才算滑动，否则仍按一次点按处理，不会吞掉按钮、勾选框的点击；
//   * 超过阈值后把鼠标捕获交给设置窗口，子控件就收不到抬起消息，不会误触发点击；
//   * 1:1 跟手、松手即停（不做惯性，避免轻轻一甩就滑出去很远）。
static bool  g_panTracking    = false; // 已按下，正在观察是否构成滑动
static bool  g_panActive      = false; // 已超过阈值，确实在滚动
static POINT g_panStartScreen = { 0, 0 }; // 按下点（屏幕坐标）
static int   g_panStartScroll = 0;        // 按下时的滚动位置

// 这条鼠标消息是不是触控/笔“提升”出来的
static bool IsTouchMouseMsg() {
    ULONG_PTR extra = GetMessageExtraInfo();
    return (extra & (ULONG_PTR)0xFFFFFF00) == (ULONG_PTR)0xFF515700;
}

static void PanBegin(HWND hwnd, LPARAM lp) {
    g_panTracking = false;
    g_panActive = false;
    if (!IsTouchMouseMsg()) return; // 鼠标：不接管
    POINT pt = { (short)LOWORD(lp), (short)HIWORD(lp) };
    ClientToScreen(hwnd, &pt);
    g_panStartScreen = pt;
    g_panStartScroll = g_scrollPos;
    g_panTracking = true;
}

// 返回 true 表示这次移动已被滑动消化，调用方应吞掉该消息
static bool PanMove(HWND hwnd, LPARAM lp) {
    if (!g_panTracking) return false;
    POINT pt = { (short)LOWORD(lp), (short)HIWORD(lp) };
    ClientToScreen(hwnd, &pt);
    int dy = (int)(pt.y - g_panStartScreen.y);
    if (!g_panActive) {
        if (dy > -Sx(8) && dy < Sx(8)) return false; // 手指轻微抖动：仍算点按
        g_panActive = true;
        if (g_settingsWnd) SetCapture(g_settingsWnd); // 抢捕获，让子控件取消按下状态
    }
    g_scrollPos = g_panStartScroll - dy; // 向上拖 = 内容上移，所以是减
    ApplyScroll(g_settingsWnd);
    return true;
}

// 返回 true 表示这次抬起属于滑动，调用方应吞掉，避免控件误触发点击
static bool PanEnd() {
    bool moved = g_panActive;
    g_panTracking = false;
    g_panActive = false;
    if (moved && g_settingsWnd && GetCapture() == g_settingsWnd) ReleaseCapture();
    return moved;
}

// 给页面里的每个子控件挂上滑动识别（控件自己会捕获鼠标，移动消息只发给它）
static const wchar_t* kPanOrigProp = L"SingleStartPanOrigProc";

static LRESULT CALLBACK PanSubclassProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    WNDPROC orig = (WNDPROC)GetPropW(hwnd, kPanOrigProp);
    switch (msg) {
    case WM_LBUTTONDOWN:
        PanBegin(hwnd, lp);
        break;
    case WM_MOUSEMOVE:
        if ((wp & MK_LBUTTON) && PanMove(hwnd, lp)) return 0;
        break;
    case WM_LBUTTONUP:
        if (PanEnd()) return 0;
        break;
    case WM_NCDESTROY:
        RemovePropW(hwnd, kPanOrigProp);
        break;
    }
    if (!orig) return DefWindowProcW(hwnd, msg, wp, lp);
    return CallWindowProcW(orig, hwnd, msg, wp, lp);
}

static void EnableTouchPan(HWND child) {
    if (!child || GetPropW(child, kPanOrigProp)) return;
    WNDPROC orig = (WNDPROC)SetWindowLongPtrW(child, GWLP_WNDPROC, (LONG_PTR)PanSubclassProc);
    if (orig) SetPropW(child, kPanOrigProp, (HANDLE)orig);
}

static const wchar_t* LogLevelLabel(DWORD level) {
    switch (level) {
    case kLogLevelDebug:   return L"debug";
    case kLogLevelWarning: return L"warning";
    case kLogLevelError:   return L"error";
    default:               return L"info";
    }
}

// ---------------------------------------------------------------- 白名单列表（子类）

static WNDPROC g_origWlProc = NULL;
// 最近一次由 WM_RBUTTONDOWN 删除白名单项的时间：用于忽略紧随其后的 WM_CONTEXTMENU，防止重复删除下一项
static ULONGLONG g_wlRightDeleteTick = 0;

// 子类白名单 ListBox：右键或触控长按点中某行则删除该行；其余交给基类处理，并抢焦点让滚轮作用于列表。
// 触控长按在系统里通常等价于右键（注入 WM_RBUTTONDOWN，部分驱动只发 WM_CONTEXTMENU），两条通道都处理并去重。
static LRESULT CALLBACK WhitelistSubclassProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_LBUTTONDOWN:
        SetFocus(hwnd); // 让随后的滚轮消息发到列表
        break;
    case WM_MOUSEWHEEL: // 还能滚就交给列表原生处理；到顶/到底则把滚轮转给整页
        if (HandleChildWheel(hwnd, wp)) return 0;
        break;
    case WM_RBUTTONDOWN: { // 右键 / 触控长按注入的右键：命中即删
        POINT pt;
        pt.x = (short)LOWORD(lp);
        pt.y = (short)HIWORD(lp);
        LRESULT res = SendMessageW(hwnd, LB_ITEMFROMPOINT, 0, MAKELPARAM(pt.x, pt.y));
        if (res != LB_ERR && HIWORD(res) == 0) { // HIWORD==0 表示点在项上，空白处不删
            g_wlRightDeleteTick = GetTickCount64();
            SendMessageW(hwnd, LB_DELETESTRING, (int)LOWORD(res), 0);
            return 0;
        }
        break;
    }
    case WM_CONTEXTMENU: { // 兜底通道：某些长按只发 WM_CONTEXTMENU
        POINT pt;
        if ((short)LOWORD(lp) == -1) GetCursorPos(&pt); // 键盘触发（Shift+F10）时无坐标，用光标位置
        else { pt.x = (short)LOWORD(lp); pt.y = (short)HIWORD(lp); }
        POINT c = pt;
        ScreenToClient(hwnd, &c);
        LRESULT res = SendMessageW(hwnd, LB_ITEMFROMPOINT, 0, MAKELPARAM(c.x, c.y));
        if (res != LB_ERR && HIWORD(res) == 0) {
            if (GetTickCount64() - g_wlRightDeleteTick >= 600) { // 刚删过的不再删，防误删下一项
                SendMessageW(hwnd, LB_DELETESTRING, (int)LOWORD(res), 0);
            }
            return 0;
        }
        break;
    }
    case WM_NCDESTROY: {
        // 恢复原窗口过程并把消息交给它收尾。注意先在局部变量里留一份：
        // 置空 g_origWlProc 之后再传给 CallWindowProcW 会传入 NULL（原过程收不到 WM_NCDESTROY）。
        WNDPROC orig = g_origWlProc;
        g_origWlProc = NULL;
        if (orig) {
            SetWindowLongPtrW(hwnd, GWLP_WNDPROC, (LONG_PTR)orig);
            return CallWindowProcW(orig, hwnd, msg, wp, lp);
        }
        break;
    }
    }
    if (!g_origWlProc) return DefWindowProcW(hwnd, msg, wp, lp);
    return CallWindowProcW(g_origWlProc, hwnd, msg, wp, lp);
}

static void SubclassWhitelistList(HWND wlList) {
    if (!wlList) return;
    g_origWlProc = (WNDPROC)SetWindowLongPtrW(wlList, GWLP_WNDPROC, (LONG_PTR)WhitelistSubclassProc);
}

// 通知内容编辑框的子类：滚轮在顶/底时转给整页（焦点在编辑框上时 WM_MOUSEWHEEL 直接发到这里）
static WNDPROC g_origContentProc = NULL;

static LRESULT CALLBACK ContentEditSubclassProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_MOUSEWHEEL:
        if (HandleChildWheel(hwnd, wp)) return 0;
        break;
    case WM_NCDESTROY: {
        // 同白名单列表子类：先留一份原过程再恢复，收尾的 WM_NCDESTROY 要交回原过程
        WNDPROC orig = g_origContentProc;
        g_origContentProc = NULL;
        if (orig) {
            SetWindowLongPtrW(hwnd, GWLP_WNDPROC, (LONG_PTR)orig);
            return CallWindowProcW(orig, hwnd, msg, wp, lp);
        }
        break;
    }
    }
    if (!g_origContentProc) return DefWindowProcW(hwnd, msg, wp, lp);
    return CallWindowProcW(g_origContentProc, hwnd, msg, wp, lp);
}

static void SubclassContentEdit(HWND edit) {
    if (!edit) return;
    g_origContentProc = (WNDPROC)SetWindowLongPtrW(edit, GWLP_WNDPROC, (LONG_PTR)ContentEditSubclassProc);
}

// ---------------------------------------------------------------- 保存 / 还原

void SaveSettings() {
    if (!g_settingsPage) return;
    wchar_t buf[4096];

    std::wstring title, content;
    GetWindowTextW(GetDlgItem(g_settingsPage, IDC_TITLE_EDIT), buf, 4095);
    title = buf;
    GetWindowTextW(GetDlgItem(g_settingsPage, IDC_CONTENT_EDIT), buf, 4095);
    content = buf;

    // 白名单：从列表控件逐项读出
    std::vector<std::wstring> wl;
    HWND wlList = GetDlgItem(g_settingsPage, IDC_WL_LIST);
    int nItems = (int)SendMessageW(wlList, LB_GETCOUNT, 0, 0);
    for (int i = 0; i < nItems; ++i) {
        int len = (int)SendMessageW(wlList, LB_GETTEXTLEN, i, 0);
        if (len <= 0 || len >= 4096) continue;
        std::wstring s;
        s.resize((size_t)len + 1);
        SendMessageW(wlList, LB_GETTEXT, i, (LPARAM)s.data());
        s.resize(wcslen(s.c_str()));
        if (!s.empty()) wl.push_back(s);
    }

    // 进程扫描间隔：读输入框并限制在合法范围
    BOOL ok = FALSE;
    DWORD poll = GetDlgItemInt(g_settingsPage, IDC_POLL_EDIT, &ok, FALSE);
    if (!ok) poll = kDefaultPollIntervalMs;
    DWORD pollRaw = poll;
    if (poll < kPollIntervalMin) poll = kPollIntervalMin;
    if (poll > kPollIntervalMax) poll = kPollIntervalMax;
    // 被夹到范围外时把实际生效值写回输入框，否则界面显示的数值与真正生效的不一致
    if (ok && poll != pollRaw) SetDlgItemInt(g_settingsPage, IDC_POLL_EDIT, (int)poll, FALSE);

    // 新功能开关。注意：禁用的编辑框 GetWindowText 仍可正常读值，
    // 故一律照读并保存，关闭->再开启时内容不会丢。
    bool startupNotify  = IsDlgButtonChecked(g_settingsPage, IDC_STARTUP_NOTIFY) == BST_CHECKED;
    bool launchReminder = IsDlgButtonChecked(g_settingsPage, IDC_LAUNCH_REMINDER) == BST_CHECKED;
    bool blockDup       = IsDlgButtonChecked(g_settingsPage, IDC_BLOCK_DUP) == BST_CHECKED;
    bool blockNotify    = IsDlgButtonChecked(g_settingsPage, IDC_BLOCK_NOTIFY) == BST_CHECKED;
    // 覆盖开关被禁用（没开提醒）时也照读照存，重新开启提醒后不会丢
    bool coverWindow    = IsDlgButtonChecked(g_settingsPage, IDC_COVER_WINDOW) == BST_CHECKED;
    // 运行模式：点击时已即时写入 g_settings.runMode（自绘按钮不保存勾选状态）
    DWORD runMode = g_settings.runMode;
    // 调试日志：日志级别在点击时已即时写入 g_settings.logLevel
    bool  logEnabled = IsDlgButtonChecked(g_settingsPage, IDC_LOG_ENABLED) == BST_CHECKED;
    DWORD logLevel   = g_settings.logLevel;
    // 重复启动判定时间：读输入框并夹到合法范围（夹取后写回界面，避免显示值与生效值不一致）
    BOOL okDup = FALSE;
    DWORD dupWindow = GetDlgItemInt(g_settingsPage, IDC_DUP_WINDOW_EDIT, &okDup, FALSE);
    if (!okDup) dupWindow = kDefaultDupWindowMs;
    DWORD dupWindowRaw = dupWindow;
    if (dupWindow < kDupWindowMin) dupWindow = kDupWindowMin;
    if (dupWindow > kDupWindowMax) dupWindow = kDupWindowMax;
    if (okDup && dupWindow != dupWindowRaw)
        SetDlgItemInt(g_settingsPage, IDC_DUP_WINDOW_EDIT, (int)dupWindow, FALSE);
    std::wstring reminderContent;
    GetWindowTextW(GetDlgItem(g_settingsPage, IDC_REMINDER_EDIT), buf, 4095);
    reminderContent = buf;
    DWORD reminderTimeout = GetDlgItemInt(g_settingsPage, IDC_REMINDER_TIMEOUT_EDIT, &ok, FALSE);
    if (!ok) reminderTimeout = kDefaultReminderTimeout;
    DWORD reminderTimeoutRaw = reminderTimeout;
    if (reminderTimeout < kReminderTimeoutMin) reminderTimeout = kReminderTimeoutMin;
    if (reminderTimeout > kReminderTimeoutMax) reminderTimeout = kReminderTimeoutMax;
    if (ok && reminderTimeout != reminderTimeoutRaw)
        SetDlgItemInt(g_settingsPage, IDC_REMINDER_TIMEOUT_EDIT, (int)reminderTimeout, FALSE);

    EnterCriticalSection(&g_settingsLock);
    g_settings.titleFormat       = title;
    g_settings.contentFormat     = content;
    g_settings.whitelist         = wl;
    g_settings.pollIntervalMs    = poll;
    g_settings.startupNotify     = startupNotify;
    g_settings.launchReminder    = launchReminder;
    g_settings.blockDup          = blockDup;
    g_settings.blockNotify       = blockNotify;
    g_settings.coverWindow       = coverWindow;
    g_settings.dupWindowMs       = dupWindow;
    g_settings.runMode           = runMode;
    g_settings.reminderContent   = reminderContent;
    g_settings.reminderTimeoutMs = reminderTimeout;
    g_settings.logEnabled        = logEnabled;
    g_settings.logLevel          = logLevel;
    LeaveCriticalSection(&g_settingsLock);

    RegSetString(L"TitleFormat", title.c_str());
    RegSetString(L"ContentFormat", content.c_str());
    RegSetMultiString(L"Whitelist", wl);
    RegSetDword(L"PollIntervalMs", poll);
    RegSetDword(L"StartupNotify", startupNotify ? 1 : 0);
    RegSetDword(L"LaunchReminder", launchReminder ? 1 : 0);
    RegSetDword(L"BlockDup", blockDup ? 1 : 0);
    RegSetDword(L"BlockNotify", blockNotify ? 1 : 0);
    RegSetDword(L"CoverWindow", coverWindow ? 1 : 0);
    RegSetDword(L"DupWindowMs", dupWindow);
    RegSetDword(L"RunMode", runMode);
    RegSetString(L"ReminderContent", reminderContent.c_str());
    RegSetDword(L"ReminderTimeoutMs", reminderTimeout);
    RegSetDword(L"LogEnabled", logEnabled ? 1 : 0);
    RegSetDword(L"LogLevel", logLevel);

    // 应用开机自启（与 WinUI 版一致：统一在保存时应用，而非勾选时立即执行）
    ApplyAutoStart(IsDlgButtonChecked(g_settingsPage, IDC_AUTOSTART) == BST_CHECKED);

    // 日志开关/级别即时生效；命令行指定过 /log 时以参数为准（详见 logging.cpp）
    LogApplySettings();
    LOGI(L"设置已保存：运行模式=%ls 扫描间隔=%lums 重复窗口=%lums 日志=%ls/%ls",
         runMode == kRunModeEvent ? L"低耗能" : L"快速响应",
         (unsigned long)poll, (unsigned long)dupWindow,
         logEnabled ? L"开" : L"关", LogLevelLabel(logLevel));
}

// 保存时机：关闭设置窗口（X / Alt+F4）时保存一次，退出软件时再补一次。
// 没有“保存”按钮，也不做改动即保存。

// 还原默认设置（与 WinUI 版一致：恢复默认标题/内容/白名单/扫描间隔，并关闭开机自启）
static void RestoreDefaults(HWND hwnd) {
    int r = MessageBoxW(hwnd, L"确定要还原默认设置吗？", L"还原默认设置",
                        MB_ICONQUESTION | MB_OKCANCEL);
    if (r != IDOK) return;

    EnterCriticalSection(&g_settingsLock);
    g_settings.titleFormat       = kDefaultTitle;
    g_settings.contentFormat     = kDefaultContent;
    g_settings.whitelist.clear();
    g_settings.pollIntervalMs    = kDefaultPollIntervalMs;
    g_settings.startupNotify     = false;
    g_settings.launchReminder    = true;   // 提醒功能默认开启
    g_settings.blockDup          = true;   // 拦截重复启动默认开启
    g_settings.blockNotify       = true;   // 拦截到重复启动时气泡通知默认开启
    g_settings.coverWindow       = false;  // 覆盖目标窗口是新功能，默认关闭
    g_settings.dupWindowMs       = kDefaultDupWindowMs;
    g_settings.runMode           = kRunModePolling; // 运行模式默认轮询
    g_settings.reminderContent   = kDefaultTitle; // 提醒内容有自己的默认值，不跟随通知标题
    g_settings.reminderTimeoutMs = kDefaultReminderTimeout;
    g_settings.logEnabled        = false;         // 日志默认关闭
    g_settings.logLevel          = kLogLevelInfo;
    LeaveCriticalSection(&g_settingsLock);

    RegSetString(L"TitleFormat", kDefaultTitle);
    RegSetString(L"ContentFormat", kDefaultContent);
    RegSetMultiString(L"Whitelist", std::vector<std::wstring>());
    RegSetDword(L"PollIntervalMs", kDefaultPollIntervalMs);
    RegSetDword(L"StartupNotify", 0);
    RegSetDword(L"LaunchReminder", 1);
    RegSetDword(L"BlockDup", 1);
    RegSetDword(L"BlockNotify", 1);
    RegSetDword(L"CoverWindow", 0);
    RegSetDword(L"DupWindowMs", kDefaultDupWindowMs);
    RegSetDword(L"RunMode", kRunModePolling);
    RegSetString(L"ReminderContent", kDefaultTitle);
    RegSetDword(L"ReminderTimeoutMs", kDefaultReminderTimeout);
    RegSetDword(L"LogEnabled", 0);
    RegSetDword(L"LogLevel", kLogLevelInfo);
    ApplyAutoStart(false);

    // 刷新界面
    SetWindowTextW(GetDlgItem(g_settingsPage, IDC_TITLE_EDIT), kDefaultTitle);
    SetWindowTextW(GetDlgItem(g_settingsPage, IDC_CONTENT_EDIT), kDefaultContent);
    SendMessageW(GetDlgItem(g_settingsPage, IDC_WL_LIST), LB_RESETCONTENT, 0, 0);
    SetDlgItemInt(g_settingsPage, IDC_POLL_EDIT, kDefaultPollIntervalMs, FALSE);
    SetDlgItemInt(g_settingsPage, IDC_DUP_WINDOW_EDIT, kDefaultDupWindowMs, FALSE);
    SetWindowTextW(GetDlgItem(g_settingsPage, IDC_REMINDER_EDIT), kDefaultTitle);
    SetDlgItemInt(g_settingsPage, IDC_REMINDER_TIMEOUT_EDIT, kDefaultReminderTimeout, FALSE);
    CheckDlgButton(g_settingsPage, IDC_AUTOSTART, BST_UNCHECKED);
    CheckDlgButton(g_settingsPage, IDC_STARTUP_NOTIFY, BST_UNCHECKED);
    CheckDlgButton(g_settingsPage, IDC_LAUNCH_REMINDER, BST_CHECKED); // 启动提醒默认开启
    CheckDlgButton(g_settingsPage, IDC_BLOCK_DUP, BST_CHECKED); // 拦截重复启动默认开启
    CheckDlgButton(g_settingsPage, IDC_BLOCK_NOTIFY, BST_CHECKED); // 拦截到重复启动时气泡通知默认开启
    CheckDlgButton(g_settingsPage, IDC_COVER_WINDOW, BST_UNCHECKED); // 覆盖目标窗口默认关闭
    CheckDlgButton(g_settingsPage, IDC_LOG_ENABLED, BST_UNCHECKED);  // 日志默认关闭
    InvalidateRect(GetDlgItem(g_settingsPage, IDC_RUN_MODE_POLL), NULL, TRUE);
    InvalidateRect(GetDlgItem(g_settingsPage, IDC_RUN_MODE_EVENT), NULL, TRUE);
    InvalidateRect(GetDlgItem(g_settingsPage, IDC_LOG_DEBUG), NULL, TRUE);
    InvalidateRect(GetDlgItem(g_settingsPage, IDC_LOG_INFO), NULL, TRUE);
    InvalidateRect(GetDlgItem(g_settingsPage, IDC_LOG_WARNING), NULL, TRUE);
    InvalidateRect(GetDlgItem(g_settingsPage, IDC_LOG_ERROR), NULL, TRUE);
    EnableWindow(GetDlgItem(g_settingsPage, IDC_REMINDER_EDIT), TRUE);
    EnableWindow(GetDlgItem(g_settingsPage, IDC_REMINDER_TIMEOUT_EDIT), TRUE);
    EnableWindow(GetDlgItem(g_settingsPage, IDC_COVER_WINDOW), TRUE); // 提醒默认开启，故覆盖开关可用
    EnableWindow(GetDlgItem(g_settingsPage, IDC_BLOCK_NOTIFY), TRUE); // 拦截与气泡通知默认均开启
    EnableWindow(GetDlgItem(g_settingsPage, IDC_DUP_WINDOW_EDIT), TRUE); // 拦截默认开启，故判定时间可编辑
    EnableWindow(GetDlgItem(g_settingsPage, IDC_POLL_EDIT), TRUE); // 运行模式默认轮询，扫描间隔可编辑
    EnableWindow(GetDlgItem(g_settingsPage, IDC_TITLE_EDIT), TRUE);
    EnableWindow(GetDlgItem(g_settingsPage, IDC_CONTENT_EDIT), TRUE);
    EnableWindow(GetDlgItem(g_settingsPage, IDC_LOG_DEBUG), FALSE);   // 日志默认关闭，级别不可选
    EnableWindow(GetDlgItem(g_settingsPage, IDC_LOG_INFO), FALSE);
    EnableWindow(GetDlgItem(g_settingsPage, IDC_LOG_WARNING), FALSE);
    EnableWindow(GetDlgItem(g_settingsPage, IDC_LOG_ERROR), FALSE);

    // 还原后立即落盘，避免用户以为已生效、实际还停在旧设置上。
    LOGI(L"用户执行了“还原默认设置”");
    SaveSettings();
    WakeMonitor(); // 运行模式可能从低耗能切回快速响应，通知监控线程
}

// ---------------------------------------------------------------- 页面排版与滚动

// 页面滚动：把整页子窗口按当前滚动位置摆放
static void ApplyScroll(HWND hwnd) {
    RECT rc;
    GetClientRect(hwnd, &rc);
    int maxScroll = g_contentHeight - rc.bottom;
    if (maxScroll < 0) maxScroll = 0;
    if (g_scrollPos > maxScroll) g_scrollPos = maxScroll;
    if (g_scrollPos < 0) g_scrollPos = 0;
    SCROLLINFO si;
    ZeroMemory(&si, sizeof(si));
    si.cbSize = sizeof(si);
    si.fMask = SIF_RANGE | SIF_PAGE | SIF_POS;
    si.nMin = 0;
    si.nMax = g_contentHeight - 1;
    si.nPage = rc.bottom;
    si.nPos = g_scrollPos;
    SetScrollInfo(hwnd, SB_VERT, &si, TRUE);
    if (g_settingsPage) {
        int w = rc.right;
        if (w < 1) w = 1;
        SetWindowPos(g_settingsPage, NULL, 0, -g_scrollPos, w, g_contentHeight, SWP_NOZORDER);
    }
}

// 子控件的滚动状态（EDIT / LISTBOX 都靠标准垂直滚动条，单位分别是显示行 / 项）：
// nPos 为当前位置，maxPos 为最大可滚位置（nMax - nPage + 1，和 ApplyScroll 的公式一致）。
struct CtlScrollState {
    bool valid   = false;
    int  pos     = 0;
    int  maxPos  = 0;
    bool canUp   = false;
    bool canDown = false;
};

static CtlScrollState GetCtlScrollState(HWND ctl) {
    CtlScrollState st;
    if (!ctl) return st;
    SCROLLINFO si;
    ZeroMemory(&si, sizeof(si));
    si.cbSize = sizeof(si);
    si.fMask = SIF_RANGE | SIF_PAGE | SIF_POS;
    if (!GetScrollInfo(ctl, SB_VERT, &si)) return st;
    st.valid = true;
    st.pos = si.nPos;
    int maxPos = si.nMax - (int)si.nPage + 1;
    if (maxPos < 0) maxPos = 0;
    st.maxPos = maxPos;
    st.canUp = si.nPos > si.nMin;
    st.canDown = si.nPos < maxPos;
    return st;
}

// 按滚轮增量滚动整页（与 WM_MOUSEWHEEL 里的整页滚动同一规则）
static void WheelScrollPage(HWND settingsWnd, int delta) {
    if (!settingsWnd) return;
    g_scrollPos -= delta / WHEEL_DELTA * Sx(30);
    ApplyScroll(settingsWnd);
}

// 可滚子控件的滚轮判定：还能往该方向滚就返回 false 交给控件原生处理；
// 已经到顶/到底（或内容不足一屏）则把这次滚轮转给整页，返回 true 表示已处理。
static bool HandleChildWheel(HWND child, WPARAM wp) {
    int delta = GET_WHEEL_DELTA_WPARAM(wp);
    if (delta == 0) return true;
    CtlScrollState st = GetCtlScrollState(child);
    if (st.valid && (delta > 0 ? st.canUp : st.canDown)) return false;
    WheelScrollPage(g_settingsWnd, delta);
    return true;
}

// 按登记表把页面控件从上到下摆一遍（分组内选项按 indent 缩进）
static void LayoutPage(HWND host) {
    if (!g_settingsPage) return;
    const int M = Sx(14);
    int y = Sx(8);
    for (size_t i = 0; i < g_pageItems.size(); ++i) {
        const PageItem& it = g_pageItems[i];
        if (!it.hwnd) continue;
        int x = M + Sx(it.indent);
        int w = Sx(kPageCtlW) - Sx(it.indent);
        ShowWindow(it.hwnd, SW_SHOWNA);
        SetWindowPos(it.hwnd, NULL, x, y, w, Sx(it.h), SWP_NOZORDER | SWP_NOACTIVATE);
        y += Sx(it.h) + Sx(it.gapAfter);
    }
    g_contentHeight = y;
    if (host) ApplyScroll(host);
}

// 页面窗口：把控件的 WM_COMMAND / WM_NOTIFY 转发给设置窗口，并处理静态文字底色
static LRESULT CALLBACK PageProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_COMMAND:
        SendMessageW(GetParent(hwnd), WM_COMMAND, wp, lp);
        return 0;
    case WM_NOTIFY:
        SendMessageW(GetParent(hwnd), WM_NOTIFY, wp, lp);
        return 0;
    case WM_DRAWITEM:      // 自绘 ListBox（白名单）绘制消息：转发给设置窗口
    case WM_MEASUREITEM:
        // 必须返回设置窗口的处理结果（尤其 WM_MEASUREITEM 需返回 TRUE 才能让行高生效）
        return SendMessageW(GetParent(hwnd), msg, wp, lp);
    // 触屏滑动：写在页面空白处（控件之间的间隙）时由此识别
    case WM_LBUTTONDOWN:
        PanBegin(hwnd, lp);
        break;
    case WM_MOUSEMOVE:
        if ((wp & MK_LBUTTON) && PanMove(hwnd, lp)) return 0;
        break;
    case WM_LBUTTONUP:
        if (PanEnd()) return 0;
        break;
    case WM_ERASEBKGND: { // 类背景画刷为 NULL，底色由这里按当前明暗填充
        RECT rc;
        GetClientRect(hwnd, &rc);
        FillRect((HDC)wp, &rc, g_ui.brPage);
        return 1;
    }
    case WM_CTLCOLORSTATIC: {
        // 静态标签（字段标题 / 提示等）文字用灰色，
        // 背景与页面底色一致，避免文字以系统默认色绘制而显得突兀；
        // 分组标题用正常文字色，才像"标题"而不是提示。
        HDC hdc = (HDC)wp;
        int id = ((HWND)lp != NULL) ? GetDlgCtrlID((HWND)lp) : 0;
        bool isHeader = (id >= IDC_SEC_FIRST && id <= IDC_SEC_LAST);
        SetTextColor(hdc, isHeader ? g_ui.text : g_ui.subText);
        SetBkColor(hdc, g_ui.pageBg);
        return (LRESULT)g_ui.brPage;
    }
    case WM_CTLCOLOREDIT:
    case WM_CTLCOLORLISTBOX: {
        // 输入框 / 列表底色：深色时跟着变暗（不依赖系统控件的深色主题）
        HDC hdc = (HDC)wp;
        SetTextColor(hdc, g_ui.fieldText);
        SetBkColor(hdc, g_ui.fieldBg);
        return (LRESULT)g_ui.brField;
    }
    case WM_CTLCOLORBTN: {
        // 复选框/单选按钮的文字颜色由这里决定；深色模式下必须显式设成浅色，
        // 否则系统按默认黑字绘制，落在深色背景上几乎看不清。
        HDC hdc = (HDC)wp;
        SetTextColor(hdc, g_ui.text);
        SetBkColor(hdc, g_ui.pageBg);
        return (LRESULT)g_ui.brPage;
    }
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// ---------------------------------------------------------------- 设置窗口

static LRESULT CALLBACK SettingsProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_CREATE: {
        // 设置窗口图标（标题栏 + 任务栏）
        if (g_icon) {
            SendMessageW(hwnd, WM_SETICON, ICON_BIG, (LPARAM)g_icon);
            SendMessageW(hwnd, WM_SETICON, ICON_SMALL, (LPARAM)g_icon);
        }
        g_settingsPage = CreateWindowExW(0, kPageClass, L"",
                                         WS_CHILD | WS_VISIBLE | WS_CLIPCHILDREN,
                                         0, 0, 0, 0, hwnd, NULL, g_hInst, NULL);
        HWND page = g_settingsPage;
        // 逻辑像素宽度，实际像素由布局时统一按系统缩放换算。
        // 注意不要再写成 Sx(280)：布局里已经换算过，重复换算会得到 缩放² 的宽度，
        // 高分屏（125%/150%/200%）下控件会宽出窗口被截断。
        // 所有控件统一这个宽度（输入框、白名单列表、按钮都一样宽）。

        NONCLIENTMETRICSW ncm;
        ncm.cbSize = sizeof(ncm);
        SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof(ncm), &ncm, 0);
        g_font = CreateFontIndirectW(&ncm.lfMessageFont);
        HFONT f = g_font;

        // 控件一律先建在 (0,0)，位置交给 LayoutPage 统一排版：
        // 整页按"分组标题 + 分割线 + 缩进的选项"分成若干组，indent 是缩进（0 或 kPageIndent），
        // gapAfter 是它与下一个控件之间的逻辑间距。
        g_pageItems.clear();
        auto mkCtl = [&](const wchar_t* cls, const wchar_t* text, DWORD style,
                         int h, HMENU id, int indent, int gapAfter) -> HWND {
            HWND c = CreateWindowExW(0, cls, text, WS_CHILD | WS_VISIBLE | style,
                                     0, 0, Sx(kPageCtlW), Sx(h), page, id, g_hInst, NULL);
            SendMessageW(c, WM_SETFONT, (WPARAM)f, TRUE);
            EnableTouchPan(c); // 触屏单指上下滑：在控件上起手也能滚页
            PageItem it;
            it.hwnd = c;
            it.indent = indent;
            it.h = h;
            it.gapAfter = gapAfter;
            g_pageItems.push_back(it);
            return c;
        };
        auto secTitle = [&](const wchar_t* text, HMENU id) { // 分组标题（正常文字色）
            mkCtl(L"STATIC", text, 0, 22, id, 0, 2);
        };
        auto secLine = [&]() {                              // 分组分割线（自绘）
            mkCtl(L"STATIC", L"", SS_OWNERDRAW, 10, NULL, 0, 10);
        };

        // ---- 基本
        secTitle(L"基本", (HMENU)IDC_SEC_STARTUP);
        secLine();
        mkCtl(L"BUTTON", L"开机自动启动", BS_AUTOCHECKBOX, 24, (HMENU)IDC_AUTOSTART, kPageIndent, 10);
        mkCtl(L"BUTTON", L"本软件启动时通知", BS_AUTOCHECKBOX, 24, (HMENU)IDC_STARTUP_NOTIFY, kPageIndent, 10);
        // 运行模式：快速响应（轮询，兼容性最好）/ 低耗能（窗口事件，空闲时不占 CPU）。
        // 自绘按钮：圆点用系统主题的 BP_RADIOBUTTON 绘制（保持系统样式），
        // 文字用当前主题文字色单独绘制（深色模式下不会变成黑字）。
        // 选中项以 g_settings.runMode 为准，由 WM_COMMAND 按点击的控件切换。
        mkCtl(L"STATIC", L"运行模式", 0, 20, NULL, kPageIndent, 4);
        mkCtl(L"BUTTON", L"快速响应", BS_OWNERDRAW, 24,
              (HMENU)IDC_RUN_MODE_POLL, kPageIndent, 6);
        mkCtl(L"BUTTON", L"低耗能", BS_OWNERDRAW, 24,
              (HMENU)IDC_RUN_MODE_EVENT, kPageIndent, 18);

        // ---- 拦截（放在提醒之前）
        secTitle(L"拦截", (HMENU)IDC_SEC_BLOCK);
        secLine();
        // 拦截重复启动 与 拦截后气泡通知：两个独立开关（默认均开启）
        mkCtl(L"BUTTON", L"拦截重复启动", BS_AUTOCHECKBOX, 24, (HMENU)IDC_BLOCK_DUP, kPageIndent, 10);
        // 气泡通知控制下方标题/内容的可编辑性
        mkCtl(L"BUTTON", L"拦截到重复启动时气泡通知", BS_AUTOCHECKBOX, 24, (HMENU)IDC_BLOCK_NOTIFY, kPageIndent, 10);
        // 重复启动判定时间（在这个时间窗口内再次启动才算重复；仅在开启拦截时可用）
        mkCtl(L"STATIC", L"重复启动判定时间（毫秒）", 0, 20, NULL, kPageIndent, 4);
        mkCtl(L"EDIT", L"2000", ES_AUTOHSCROLL | ES_NUMBER, 26, (HMENU)IDC_DUP_WINDOW_EDIT, kPageIndent, 10);
        // 通知标题
        mkCtl(L"STATIC", L"通知标题", 0, 20, NULL, kPageIndent, 4);
        mkCtl(L"EDIT", L"", ES_AUTOHSCROLL, 26, (HMENU)IDC_TITLE_EDIT, kPageIndent, 10);
        // 通知内容
        mkCtl(L"STATIC", L"通知内容", 0, 20, NULL, kPageIndent, 4);
        mkCtl(L"EDIT", L"", ES_MULTILINE | ES_AUTOVSCROLL | WS_VSCROLL | ES_WANTRETURN,
              90, (HMENU)IDC_CONTENT_EDIT, kPageIndent, 4);
        mkCtl(L"STATIC", L"支持 {app}，\\n 表示换行。", 0, 32, NULL, kPageIndent, 18);

        // ---- 提醒
        secTitle(L"提醒", (HMENU)IDC_SEC_REMINDER);
        secLine();
        // 其他程序启动时提醒
        mkCtl(L"BUTTON", L"其他软件启动时提醒", BS_AUTOCHECKBOX, 24, (HMENU)IDC_LAUNCH_REMINDER, kPageIndent, 10);
        // 提醒内容（仅开启时可编辑）
        mkCtl(L"STATIC", L"提醒内容", 0, 20, NULL, kPageIndent, 4);
        mkCtl(L"EDIT", L"", ES_AUTOHSCROLL, 26, (HMENU)IDC_REMINDER_EDIT, kPageIndent, 4);
        mkCtl(L"STATIC", L"{app} 会被替换为软件名称，\\n 表示换行。", 0, 32, NULL, kPageIndent, 12);
        // 提醒显示时长
        mkCtl(L"STATIC", L"提醒显示时长（毫秒）", 0, 20, NULL, kPageIndent, 4);
        mkCtl(L"EDIT", L"", ES_AUTOHSCROLL | ES_NUMBER, 26, (HMENU)IDC_REMINDER_TIMEOUT_EDIT, kPageIndent, 10);
        // 视觉引导动画（依赖"其他软件启动时提醒"，未开启时置灰不可选）
        mkCtl(L"BUTTON", L"视觉引导动画", BS_AUTOCHECKBOX, 24, (HMENU)IDC_COVER_WINDOW, kPageIndent, 18);

        // ---- 白名单（列表形式，自带滚动条，独立于页面滚动）
        secTitle(L"白名单", (HMENU)IDC_SEC_WHITELIST);
        secLine();
        // LBS_HASSTRINGS 必须加：owner-draw 列表没有它，LB_ADDSTRING 存的是被截断的 item data
        // 而非字符串，会导致列表项乱码且 LB_GETTEXT 读不回来（保存白名单时丢数据）
        mkCtl(L"LISTBOX", L"", LBS_OWNERDRAWFIXED | LBS_HASSTRINGS | LBS_NOINTEGRALHEIGHT | WS_VSCROLL | WS_BORDER | LBS_NOTIFY,
              150, (HMENU)IDC_WL_LIST, kPageIndent, 4);
        // 与列表同宽，保持整个白名单区块左对齐、右端齐平
        mkCtl(L"BUTTON", L"添加软件…", BS_PUSHBUTTON, 30, (HMENU)IDC_WL_ADD, kPageIndent, 6);
        mkCtl(L"STATIC", L"列表内的程序不会拦截或提醒，右键或长按删除。", 0, 32, NULL, kPageIndent, 18);

        // ---- 高级
        secTitle(L"高级", (HMENU)IDC_SEC_OTHER);
        secLine();
        // 进程扫描间隔
        mkCtl(L"STATIC", L"进程扫描间隔（毫秒）", 0, 20, NULL, kPageIndent, 4);
        mkCtl(L"EDIT", L"100", ES_AUTOHSCROLL | ES_NUMBER, 26, (HMENU)IDC_POLL_EDIT, kPageIndent, 18);

        // ---- 调试：日志开关与级别（级别选项仅在开启日志时可用）
        secTitle(L"调试", (HMENU)IDC_SEC_DEBUG);
        secLine();
        mkCtl(L"BUTTON", L"启用日志记录", BS_AUTOCHECKBOX, 24,
              (HMENU)IDC_LOG_ENABLED, kPageIndent, 10);
        mkCtl(L"STATIC", L"日志级别", 0, 20, NULL, kPageIndent, 4);
        mkCtl(L"BUTTON", L"debug", BS_OWNERDRAW, 24, (HMENU)IDC_LOG_DEBUG, kPageIndent, 4);
        mkCtl(L"BUTTON", L"info", BS_OWNERDRAW, 24, (HMENU)IDC_LOG_INFO, kPageIndent, 4);
        mkCtl(L"BUTTON", L"warning", BS_OWNERDRAW, 24, (HMENU)IDC_LOG_WARNING, kPageIndent, 4);
        mkCtl(L"BUTTON", L"error", BS_OWNERDRAW, 24, (HMENU)IDC_LOG_ERROR, kPageIndent, 8);

        // 关于，以及排在它下方的操作按钮（每个独占一行，与输入框/列表同宽）。
        // 没有“保存”按钮：关闭设置窗口时保存。
        mkCtl(L"BUTTON", L"关于", BS_PUSHBUTTON, 30, (HMENU)IDC_ABOUT_BTN, kPageIndent, 10);
        mkCtl(L"BUTTON", L"退出软件", BS_PUSHBUTTON, 30, (HMENU)IDC_EXIT_BTN, kPageIndent, 10);
        mkCtl(L"BUTTON", L"还原默认设置", BS_PUSHBUTTON, 30, (HMENU)IDC_RESTORE_BTN, kPageIndent, 8);

        LayoutPage(hwnd);

        // 载入当前设置
        CheckDlgButton(page, IDC_AUTOSTART, IsAutoStartEnabled() ? BST_CHECKED : BST_UNCHECKED);
        CheckDlgButton(page, IDC_STARTUP_NOTIFY, g_settings.startupNotify ? BST_CHECKED : BST_UNCHECKED);
        CheckDlgButton(page, IDC_LAUNCH_REMINDER, g_settings.launchReminder ? BST_CHECKED : BST_UNCHECKED);
        CheckDlgButton(page, IDC_BLOCK_DUP, g_settings.blockDup ? BST_CHECKED : BST_UNCHECKED);
        CheckDlgButton(page, IDC_BLOCK_NOTIFY, g_settings.blockNotify ? BST_CHECKED : BST_UNCHECKED);
        CheckDlgButton(page, IDC_COVER_WINDOW, g_settings.coverWindow ? BST_CHECKED : BST_UNCHECKED);
        CheckDlgButton(page, IDC_LOG_ENABLED, g_settings.logEnabled ? BST_CHECKED : BST_UNCHECKED);
        SetWindowTextW(GetDlgItem(page, IDC_REMINDER_EDIT), EffectiveReminderContent().c_str());
        SetDlgItemInt(page, IDC_REMINDER_TIMEOUT_EDIT, (int)g_settings.reminderTimeoutMs, FALSE);
        SetWindowTextW(GetDlgItem(page, IDC_TITLE_EDIT), g_settings.titleFormat.c_str());
        SetWindowTextW(GetDlgItem(page, IDC_CONTENT_EDIT), g_settings.contentFormat.c_str());
        SubclassWhitelistList(GetDlgItem(page, IDC_WL_LIST)); // 先子类再填充，确保删除按钮命中
        SubclassContentEdit(GetDlgItem(page, IDC_CONTENT_EDIT)); // 滚轮到顶/到底时转给整页
        for (auto& w : g_settings.whitelist)
            SendMessageW(GetDlgItem(page, IDC_WL_LIST), LB_ADDSTRING, 0, (LPARAM)w.c_str());
        SetDlgItemInt(page, IDC_POLL_EDIT, (int)g_settings.pollIntervalMs, FALSE);
        SetDlgItemInt(page, IDC_DUP_WINDOW_EDIT, (int)g_settings.dupWindowMs, FALSE);
        // 提醒内容/时长仅在"其他程序启动时提醒"开启时可编辑；覆盖开关同样依赖它
        bool remindOn = g_settings.launchReminder;
        EnableWindow(GetDlgItem(page, IDC_REMINDER_EDIT), remindOn);
        EnableWindow(GetDlgItem(page, IDC_REMINDER_TIMEOUT_EDIT), remindOn);
        EnableWindow(GetDlgItem(page, IDC_COVER_WINDOW), remindOn);
        // 拦截关闭时，"拦截气泡通知"选项、判定时间及标题/内容一并禁用
        EnableWindow(GetDlgItem(page, IDC_BLOCK_NOTIFY), g_settings.blockDup);
        EnableWindow(GetDlgItem(page, IDC_DUP_WINDOW_EDIT), g_settings.blockDup);
        // 扫描间隔只对“快速响应”（轮询）模式有意义；低耗能模式空闲不扫描，置灰避免误解
        EnableWindow(GetDlgItem(page, IDC_POLL_EDIT), g_settings.runMode == kRunModePolling);
        EnableWindow(GetDlgItem(page, IDC_TITLE_EDIT), g_settings.blockDup && g_settings.blockNotify);
        EnableWindow(GetDlgItem(page, IDC_CONTENT_EDIT), g_settings.blockDup && g_settings.blockNotify);
        // 日志级别仅在开启日志时可改
        EnableWindow(GetDlgItem(page, IDC_LOG_DEBUG), g_settings.logEnabled);
        EnableWindow(GetDlgItem(page, IDC_LOG_INFO), g_settings.logEnabled);
        EnableWindow(GetDlgItem(page, IDC_LOG_WARNING), g_settings.logEnabled);
        EnableWindow(GetDlgItem(page, IDC_LOG_ERROR), g_settings.logEnabled);
        // 跟随系统明暗（深色时把标准控件一起换成深色主题）
        SetTimer(hwnd, IDT_THEME, 1000, NULL); // 兜底轮询：系统切换明暗时 WM_SETTINGCHANGE 偶尔收不到
        ApplySettingsTheme(hwnd);
        return 0;
    }

    case WM_ERASEBKGND: { // 客户区被页面子窗口盖住，这里只兜底避免拉伸时露白
        RECT rc;
        GetClientRect(hwnd, &rc);
        FillRect((HDC)wp, &rc, g_ui.brPage);
        return 1;
    }

    case WM_SETTINGCHANGE:
        // 系统切换浅色/深色时会广播 WM_SETTINGCHANGE，lParam 为 "ImmersiveColorSet"
        if (lp && !IsBadStringPtrW((LPCWSTR)lp, 64) &&
            _wcsicmp((const wchar_t*)lp, L"ImmersiveColorSet") == 0)
            OnSystemThemeMaybeChanged();
        return 0;

    case WM_THEMECHANGED:
        OnSystemThemeMaybeChanged();
        return 0;

    case WM_TIMER:
        if (wp == IDT_THEME) {
            OnSystemThemeMaybeChanged();
            return 0;
        }
        break;

    case WM_SIZE:
        if (g_settingsPage) ApplyScroll(hwnd);
        return 0;

    case WM_VSCROLL: {
        RECT rc;
        GetClientRect(hwnd, &rc);
        int maxScroll = g_contentHeight - rc.bottom;
        if (maxScroll < 0) maxScroll = 0;
        int pos = g_scrollPos;
        switch (LOWORD(wp)) {
        case SB_TOP:         pos = 0; break;
        case SB_BOTTOM:      pos = maxScroll; break;
        case SB_LINEUP:      pos -= Sx(20); break;
        case SB_LINEDOWN:    pos += Sx(20); break;
        case SB_PAGEUP:      pos -= (rc.bottom - Sx(20)); break;
        case SB_PAGEDOWN:    pos += (rc.bottom - Sx(20)); break;
        case SB_THUMBTRACK:
        case SB_THUMBPOSITION: pos = HIWORD(wp); break;
        }
        if (pos < 0) pos = 0;
        if (pos > maxScroll) pos = maxScroll;
        g_scrollPos = pos;
        ApplyScroll(hwnd);
        return 0;
    }

    case WM_MOUSEWHEEL: {
        // 光标下是白名单列表 / 通知内容框时交给控件自己判断：还能滚就滚控件，
        // 到顶/到底则由子类把这次滚轮转给整页（焦点在控件上时消息直接进子类，不经过这里）
        POINT pt;
        GetCursorPos(&pt); // 用实时光标位置，避免 GetMessagePos 的 16 位坐标在多屏/高分下溢出
        HWND hit = WindowFromPoint(pt);
        HWND wlList = g_settingsPage ? GetDlgItem(g_settingsPage, IDC_WL_LIST) : NULL;
        HWND contentEdit = g_settingsPage ? GetDlgItem(g_settingsPage, IDC_CONTENT_EDIT) : NULL;
        if (hit && (hit == wlList || hit == contentEdit)) {
            SendMessageW(hit, WM_MOUSEWHEEL, wp, lp);
            return 0;
        }
        WheelScrollPage(hwnd, GET_WHEEL_DELTA_WPARAM(wp));
        return 0;
    }

    // 触屏滑动（见文件开头的 PanBegin/PanMove/PanEnd 说明）：
    // 按下可能落在页面空白处，也可能落在某个子控件上（子控件由 PanSubclassProc 处理）；
    // 一旦超过阈值，捕获被抢到本窗口，后续消息就都在这里处理。
    case WM_LBUTTONDOWN:
        PanBegin(hwnd, lp);
        break;
    case WM_MOUSEMOVE:
        if ((wp & MK_LBUTTON) && PanMove(hwnd, lp)) return 0;
        break;
    case WM_LBUTTONUP:
        if (PanEnd()) return 0;
        break;
    case WM_CAPTURECHANGED:
        // 拖动途中被别的窗口抢走捕获（弹出菜单、切换窗口等）：结束本次滑动
        g_panTracking = false;
        g_panActive = false;
        break;

    case WM_GETMINMAXINFO: {        MINMAXINFO* mmi = (MINMAXINFO*)lp;
        // 最小宽度不小于整行控件所需宽度（左右边距 + cw），否则拉窄后控件右端会被切掉
        mmi->ptMinTrackSize.x = Sx(330);
        mmi->ptMinTrackSize.y = Sx(220);
        mmi->ptMaxTrackSize.y = GetSystemMetrics(SM_CYFULLSCREEN); // 允许拉到满屏高度，减少滚动
        return 0;
    }

    // 自绘 ListBox（白名单）：行高固定、逐行绘制
    case WM_MEASUREITEM: {
        MEASUREITEMSTRUCT* mi = (MEASUREITEMSTRUCT*)lp;
        if (mi->CtlType == ODT_LISTBOX) mi->itemHeight = Sx(24);
        return TRUE;
    }

    case WM_DRAWITEM: {
        LPDRAWITEMSTRUCT dis = (LPDRAWITEMSTRUCT)lp;
        if (dis->CtlType == ODT_STATIC) {
            RECT rc = dis->rcItem;
            // 先铺页面底色：透明 PNG 的圆角靠它透出正确的明暗底色，滚动时也不留残影
            FillRect(dis->hDC, &rc, g_ui.brPage);
            // 自绘 STATIC 是分组分割线：在竖直中线画一条 1px 细线
            int y = rc.top + (rc.bottom - rc.top) / 2;
            RECT line = { rc.left, y, rc.right, y + 1 };
            FillRect(dis->hDC, &line, g_ui.brSep);
            return TRUE;
        }
        // 自绘单选按钮：圆点交给系统主题绘制，文字使用当前主题文字色
        bool isRunRadio = (dis->CtlID == IDC_RUN_MODE_POLL || dis->CtlID == IDC_RUN_MODE_EVENT);
        bool isLogRadio = (dis->CtlID >= IDC_LOG_DEBUG && dis->CtlID <= IDC_LOG_ERROR);
        if (dis->CtlType == ODT_BUTTON && (isRunRadio || isLogRadio)) {
            HDC hdc = dis->hDC;
            RECT rc = dis->rcItem;
            FillRect(hdc, &rc, g_ui.brPage);
            bool checked;
            if (isRunRadio)
                checked = (dis->CtlID == IDC_RUN_MODE_EVENT)
                          ? (g_settings.runMode == kRunModeEvent)
                          : (g_settings.runMode != kRunModeEvent);
            else // 日志级别按控件 ID 顺序映射到 0..3
                checked = (g_settings.logLevel == (DWORD)(dis->CtlID - IDC_LOG_DEBUG));
            bool disabled = (dis->itemState & ODS_DISABLED) != 0;
            const int d = Sx(14);
            int x = rc.left + Sx(2);
            int y = rc.top + ((rc.bottom - rc.top) - d) / 2;
            DrawRadioDot(dis->hwndItem, hdc, x, y, d, checked, disabled);
            SetBkMode(hdc, TRANSPARENT);
            SetTextColor(hdc, disabled ? g_ui.subText : g_ui.text);
            wchar_t text[128] = { 0 };
            GetWindowTextW(dis->hwndItem, text, 128);
            RECT tr = rc;
            tr.left = x + d + Sx(7);
            DrawTextW(hdc, text, -1, &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
            return TRUE;
        }
        if (dis->CtlType != ODT_LISTBOX) break;
        HDC hdc = dis->hDC;
        RECT rc = dis->rcItem;
        if (dis->itemState & ODS_SELECTED) {
            FillRect(hdc, &rc, g_ui.brPage); // 先铺底，避免选中行两侧留白
            FillRect(hdc, &rc, g_ui.brSel);
            SetTextColor(hdc, g_ui.selText);
        } else {
            FillRect(hdc, &rc, g_ui.brField);
            SetTextColor(hdc, g_ui.fieldText);
        }
        SetBkMode(hdc, TRANSPARENT);
        wchar_t tbuf[512] = { 0 };
        if (dis->itemID != (UINT)-1)
            SendMessageW(dis->hwndItem, LB_GETTEXT, dis->itemID, (LPARAM)tbuf);
        RECT tr = rc;
        tr.left += 4;
        tr.right -= 4;
        DrawTextW(hdc, tbuf, -1, &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
        return TRUE;
    }

    case WM_COMMAND:
        switch (LOWORD(wp)) {
        // 各控件只在勾选/输入时调整相互的可用状态，真正的落盘在关闭设置窗口时进行
        case IDC_EXIT_BTN:
            if (g_settingsPage) SaveSettings(); // 退出软件前把未保存的改动落盘
            DestroyWindow(hwnd);
            PostQuitMessage(0);
            break;
        case IDC_RESTORE_BTN:
            RestoreDefaults(hwnd);
            break;
        case IDC_RUN_MODE_POLL:
        case IDC_RUN_MODE_EVENT:
            // 运行模式改动即时生效（不必等关闭设置窗口）：先写进内存设置，再唤醒监控线程
            if (HIWORD(wp) == BN_CLICKED) {
                DWORD mode = (LOWORD(wp) == IDC_RUN_MODE_EVENT) ? kRunModeEvent : kRunModePolling;
                EnterCriticalSection(&g_settingsLock);
                g_settings.runMode = mode;
                LeaveCriticalSection(&g_settingsLock);
                InvalidateRect(GetDlgItem(g_settingsPage, IDC_RUN_MODE_POLL), NULL, TRUE);
                InvalidateRect(GetDlgItem(g_settingsPage, IDC_RUN_MODE_EVENT), NULL, TRUE);
                WakeMonitor();
                // 扫描间隔只对“快速响应”（轮询）模式有意义
                EnableWindow(GetDlgItem(g_settingsPage, IDC_POLL_EDIT), mode == kRunModePolling);
                LOGI(L"运行模式已切换为%ls", mode == kRunModeEvent ? L"低耗能" : L"快速响应");
            }
            break;
        case IDC_LOG_ENABLED:
            if (HIWORD(wp) == BN_CLICKED) {
                bool on = IsDlgButtonChecked(g_settingsPage, IDC_LOG_ENABLED) == BST_CHECKED;
                EnterCriticalSection(&g_settingsLock);
                g_settings.logEnabled = on;
                LeaveCriticalSection(&g_settingsLock);
                EnableWindow(GetDlgItem(g_settingsPage, IDC_LOG_DEBUG), on);
                EnableWindow(GetDlgItem(g_settingsPage, IDC_LOG_INFO), on);
                EnableWindow(GetDlgItem(g_settingsPage, IDC_LOG_WARNING), on);
                EnableWindow(GetDlgItem(g_settingsPage, IDC_LOG_ERROR), on);
                InvalidateRect(GetDlgItem(g_settingsPage, IDC_LOG_DEBUG), NULL, TRUE);
                InvalidateRect(GetDlgItem(g_settingsPage, IDC_LOG_INFO), NULL, TRUE);
                InvalidateRect(GetDlgItem(g_settingsPage, IDC_LOG_WARNING), NULL, TRUE);
                InvalidateRect(GetDlgItem(g_settingsPage, IDC_LOG_ERROR), NULL, TRUE);
                LogApplySettings();
                LOGI(L"日志记录已%ls（级别 %ls）", on ? L"启用" : L"关闭",
                     LogLevelLabel(g_settings.logLevel));
            }
            break;
        case IDC_LOG_DEBUG:
        case IDC_LOG_INFO:
        case IDC_LOG_WARNING:
        case IDC_LOG_ERROR:
            if (HIWORD(wp) == BN_CLICKED) {
                DWORD level = (DWORD)(LOWORD(wp) - IDC_LOG_DEBUG);
                EnterCriticalSection(&g_settingsLock);
                g_settings.logLevel = level;
                LeaveCriticalSection(&g_settingsLock);
                InvalidateRect(GetDlgItem(g_settingsPage, IDC_LOG_DEBUG), NULL, TRUE);
                InvalidateRect(GetDlgItem(g_settingsPage, IDC_LOG_INFO), NULL, TRUE);
                InvalidateRect(GetDlgItem(g_settingsPage, IDC_LOG_WARNING), NULL, TRUE);
                InvalidateRect(GetDlgItem(g_settingsPage, IDC_LOG_ERROR), NULL, TRUE);
                LogApplySettings();
                LOGI(L"日志级别已设为 %ls", LogLevelLabel(level));
            }
            break;
        case IDC_ABOUT_BTN:
            ShowAboutDialog(hwnd);
            break;
        case IDC_LAUNCH_REMINDER:
            if (HIWORD(wp) == BN_CLICKED) {
                bool on = IsDlgButtonChecked(g_settingsPage, IDC_LAUNCH_REMINDER) == BST_CHECKED;
                EnableWindow(GetDlgItem(g_settingsPage, IDC_REMINDER_EDIT), on);
                EnableWindow(GetDlgItem(g_settingsPage, IDC_REMINDER_TIMEOUT_EDIT), on);
                // 覆盖功能依附于提醒功能：提醒关闭时置灰不可勾选（勾选状态保留）
                EnableWindow(GetDlgItem(g_settingsPage, IDC_COVER_WINDOW), on);
            }
            break;
        case IDC_COVER_WINDOW:
            // 立即生效：方便“改了设置马上点软件验证”，不必先关闭设置窗口
            if (HIWORD(wp) == BN_CLICKED) {
                bool on = IsDlgButtonChecked(g_settingsPage, IDC_COVER_WINDOW) == BST_CHECKED;
                EnterCriticalSection(&g_settingsLock);
                g_settings.coverWindow = on;
                LeaveCriticalSection(&g_settingsLock);
                LOGI(L"视觉引导动画已%ls", on ? L"开启" : L"关闭");
            }
            break;
        case IDC_BLOCK_DUP: // 关闭拦截时，拦截气泡通知选项及其文案一并禁用
            if (HIWORD(wp) == BN_CLICKED) {
                bool dup  = IsDlgButtonChecked(g_settingsPage, IDC_BLOCK_DUP) == BST_CHECKED;
                bool noti = IsDlgButtonChecked(g_settingsPage, IDC_BLOCK_NOTIFY) == BST_CHECKED;
                EnableWindow(GetDlgItem(g_settingsPage, IDC_BLOCK_NOTIFY), dup);
                EnableWindow(GetDlgItem(g_settingsPage, IDC_DUP_WINDOW_EDIT), dup);
                EnableWindow(GetDlgItem(g_settingsPage, IDC_TITLE_EDIT), dup && noti);
                EnableWindow(GetDlgItem(g_settingsPage, IDC_CONTENT_EDIT), dup && noti);
            }
            break;
        case IDC_BLOCK_NOTIFY:
            if (HIWORD(wp) == BN_CLICKED) {
                bool on  = IsDlgButtonChecked(g_settingsPage, IDC_BLOCK_NOTIFY) == BST_CHECKED;
                bool dup = IsDlgButtonChecked(g_settingsPage, IDC_BLOCK_DUP) == BST_CHECKED;
                EnableWindow(GetDlgItem(g_settingsPage, IDC_TITLE_EDIT), dup && on); // 与创建时的判定保持一致
                EnableWindow(GetDlgItem(g_settingsPage, IDC_CONTENT_EDIT), dup && on);
            }
            break;
        case IDC_WL_ADD: {
            wchar_t fname[MAX_PATH] = { 0 };
            OPENFILENAMEW ofn;
            ZeroMemory(&ofn, sizeof(ofn));
            ofn.lStructSize = sizeof(ofn);
            ofn.hwndOwner = hwnd;
            ofn.lpstrFilter = L"程序 (*.exe)\0*.exe\0所有文件 (*.*)\0*.*\0\0";
            ofn.lpstrFile = fname;
            ofn.nMaxFile = MAX_PATH;
            ofn.Flags = OFN_FILEMUSTEXIST | OFN_NOCHANGEDIR;
            if (GetOpenFileNameW(&ofn)) {
                std::wstring name = Lower(GetFileName(fname));
                if (!name.empty()) {
                    SendMessageW(GetDlgItem(g_settingsPage, IDC_WL_LIST), LB_ADDSTRING, 0, (LPARAM)name.c_str());
                    LOGI(L"白名单添加：%ls", name.c_str());
                }
            }
            break;
        }
        }
        return 0;

    case WM_CLOSE:
        if (g_settingsPage) SaveSettings(); // 关闭设置窗口即保存（无“保存”按钮）
        ShowWindow(hwnd, SW_HIDE);          // 关闭 = 隐藏，再次打开直接显示
        return 0;

    case WM_DESTROY:
        KillTimer(hwnd, IDT_THEME);
        g_settingsWnd = NULL;
        g_settingsPage = NULL;
        if (g_font) {
            DeleteObject(g_font);
            g_font = NULL;
        }
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// 把设置窗口带到前台（避免开在其它窗口后面，用户以为没反应）
static void BringSettingsToFront() {
    if (!g_settingsWnd) return;
    if (IsIconic(g_settingsWnd)) ShowWindow(g_settingsWnd, SW_RESTORE);
    ShowWindow(g_settingsWnd, SW_SHOW);
    SetForegroundWindow(g_settingsWnd);
    SetWindowPos(g_settingsWnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE);
    SetWindowPos(g_settingsWnd, HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE);
}

static void RegisterSettingsClass() {
    WNDCLASSEXW wc;
    ZeroMemory(&wc, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = SettingsProc;
    wc.hInstance = g_hInst;
    wc.hCursor = LoadCursorW(NULL, IDC_ARROW);
    wc.lpszClassName = kSettingsClass;
    RegisterClassExW(&wc);
}

static void RegisterPageClass() {
    WNDCLASSEXW wc;
    ZeroMemory(&wc, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = PageProc; // 页面窗口必须用 PageProc：把控件消息转发给设置窗口并处理底色
    wc.hInstance = g_hInst;
    wc.hbrBackground = NULL; // 底色由 PageProc 的 WM_ERASEBKGND 按当前明暗填充（深色模式需要）
    wc.lpszClassName = kPageClass;
    RegisterClassExW(&wc);
}

void OpenSettings() {
    LOGD(L"打开设置窗口");
    if (g_settingsWnd) {
        BringSettingsToFront();
        return;
    }
    RegisterSettingsClass();
    RegisterPageClass();
    g_settingsWnd = CreateWindowExW(0, kSettingsClass, kSettingsTitle,
                                    WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX |
                                    WS_MAXIMIZEBOX | WS_VSCROLL | WS_CLIPCHILDREN,
                                    CW_USEDEFAULT, CW_USEDEFAULT, Sx(340), Sx(660),
                                    NULL, NULL, g_hInst, NULL);
    if (g_settingsWnd) {
        ShowWindow(g_settingsWnd, SW_SHOW);
        SetForegroundWindow(g_settingsWnd);
        UpdateWindow(g_settingsWnd);
    } else {
        LOGE(L"创建设置窗口失败，GetLastError=%lu", (unsigned long)GetLastError());
    }
}
