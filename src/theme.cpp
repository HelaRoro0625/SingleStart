// theme.cpp - 深色模式、界面配色、资源图片与自绘辅助
//
// 系统"应用模式"开关保存在 HKCU\...\Themes\Personalize\AppsUseLightTheme（0=深色，1=浅色）。
// 设置界面靠 uxtheme 的深色主题把标准控件一起变暗（该接口未文档化，按序号动态取，
// 老系统取不到就整体保持浅色，功能不受影响）；覆盖层提醒是自绘的，任何系统都能跟随深色。
#include "common.h"

typedef BOOL (WINAPI *PFN_AllowDarkModeForWindow)(HWND, BOOL);
typedef int  (WINAPI *PFN_SetPreferredAppMode)(int);
typedef void (WINAPI *PFN_FlushMenuThemes)(void);

static DWORD g_winBuild = 0; // 系统内部版本号（判断亚克力/云母等接口是否可用）
static PFN_AllowDarkModeForWindow g_pAllowDarkModeForWindow = NULL;
static PFN_SetPreferredAppMode    g_pSetPreferredAppMode    = NULL;
static PFN_FlushMenuThemes        g_pFlushMenuThemes        = NULL;

static bool g_uiBuilt     = false;
static bool g_uiDarkBuilt = false;

// 从 RCDATA 资源读 PNG 并交给 GDI+ 解码（调用前 GDI+ 必须已 GdiplusStartup）
Gdiplus::Bitmap* LoadPngResource(int id) {
    HRSRC hr = FindResourceW(g_hInst, MAKEINTRESOURCEW(id), RT_RCDATA);
    if (!hr) {
        LOGW(L"找不到 PNG 资源 id=%d", id);
        return NULL;
    }
    DWORD sz = SizeofResource(g_hInst, hr);
    HGLOBAL res = LoadResource(g_hInst, hr);
    void* src = res ? LockResource(res) : NULL;
    if (!src || !sz) return NULL;
    HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, sz);
    if (!mem) return NULL;
    void* dst = GlobalLock(mem);
    if (!dst) { GlobalFree(mem); return NULL; }
    memcpy(dst, src, sz);
    GlobalUnlock(mem);
    IStream* st = NULL;
    if (FAILED(CreateStreamOnHGlobal(mem, TRUE, &st)) || !st) { GlobalFree(mem); return NULL; }
    Gdiplus::Bitmap* bmp = Gdiplus::Bitmap::FromStream(st);
    st->Release();
    if (bmp && bmp->GetLastStatus() != Gdiplus::Ok) { delete bmp; bmp = NULL; }
    return bmp;
}

// 用系统主题画单选圆点（保持系统样式）；主题取不到时退回 DrawFrameControl 的系统样式
void DrawRadioDot(HWND ctl, HDC hdc, int x, int y, int d, bool checked, bool disabled) {
    RECT rc = { x, y, x + d, y + d };
    HTHEME th = OpenThemeData(ctl, L"Button");
    if (th) {
        int state;
        if (disabled) state = checked ? RBS_CHECKEDDISABLED : RBS_UNCHECKEDDISABLED;
        else          state = checked ? RBS_CHECKEDNORMAL    : RBS_UNCHECKEDNORMAL;
        HRESULT hr = DrawThemeBackground(th, hdc, BP_RADIOBUTTON, state, &rc, NULL);
        CloseThemeData(th);
        if (SUCCEEDED(hr)) return;
    }
    UINT st = DFCS_BUTTONRADIO | (checked ? DFCS_CHECKED : 0) | (disabled ? DFCS_INACTIVE : 0);
    DrawFrameControl(hdc, &rc, DFC_BUTTON, st);
}

// 把 AI 使用标识等比缩放、居中画进指定矩形（调用方负责先铺好底色）
void DrawAiBadgeImage(HDC hdc, const RECT& rc) {
    if (!g_aiBadge || rc.right <= rc.left || rc.bottom <= rc.top) return;
    double sw = (double)g_aiBadge->GetWidth();
    double sh = (double)g_aiBadge->GetHeight();
    if (sw <= 0.0 || sh <= 0.0) return;
    int cw = rc.right - rc.left, ch = rc.bottom - rc.top;
    double s = cw / sw < ch / sh ? cw / sw : ch / sh;
    int dw = (int)(sw * s + 0.5), dh = (int)(sh * s + 0.5);
    if (dw < 1) dw = 1;
    if (dh < 1) dh = 1;
    int dx = rc.left + (cw - dw) / 2;
    int dy = rc.top + (ch - dh) / 2;
    Gdiplus::Graphics g(hdc);
    g.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
    g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    g.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHalf);
    g.DrawImage(g_aiBadge, Gdiplus::Rect(dx, dy, dw, dh));
}

// GetVersionEx 会被兼容性清单改写，这里改用 ntdll!RtlGetVersion 取真实版本号
static DWORD GetWindowsBuild() {
    // 布局必须与 RTL_OSVERSIONINFOW 完全一致：5 个 ULONG 之后紧跟 128 个 WCHAR。
    // （多插字段会让 RtlGetVersion 写入的字符串错位；这里只读 build，但别留下这个坑。）
    struct Osvi {
        ULONG size, major, minor, build, platform;
        wchar_t csd[128];
    };
    HMODULE nt = GetModuleHandleW(L"ntdll.dll");
    if (nt) {
        typedef LONG (WINAPI *PFN_RtlGetVersion)(void*);
        PFN_RtlGetVersion f = (PFN_RtlGetVersion)GetProcAddress(nt, "RtlGetVersion");
        if (f) {
            Osvi v;
            ZeroMemory(&v, sizeof(v));
            v.size = sizeof(v);
            if (f(&v) == 0 && v.build) return v.build;
        }
    }
    return 0;
}

static bool SystemUsesDarkTheme() {
    HKEY k = NULL;
    DWORD v = 1, sz = sizeof(v), type = 0;
    if (RegOpenKeyExW(HKEY_CURRENT_USER,
                      L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                      0, KEY_READ, &k) == ERROR_SUCCESS) {
        if (RegQueryValueExW(k, L"AppsUseLightTheme", NULL, &type, (BYTE*)&v, &sz) != ERROR_SUCCESS ||
            type != REG_DWORD)
            v = 1; // 读不到按浅色处理
        RegCloseKey(k);
    }
    return v == 0;
}

void InitDarkModeSupport() {
    if (!g_winBuild) g_winBuild = GetWindowsBuild();
    HMODULE ux = LoadLibraryW(L"uxtheme.dll");
    if (ux) {
        g_pAllowDarkModeForWindow = (PFN_AllowDarkModeForWindow)GetProcAddress(ux, MAKEINTRESOURCEA(133));
        g_pSetPreferredAppMode    = (PFN_SetPreferredAppMode)GetProcAddress(ux, MAKEINTRESOURCEA(135));
        g_pFlushMenuThemes        = (PFN_FlushMenuThemes)GetProcAddress(ux, MAKEINTRESOURCEA(136));
    }
    g_darkUiReady = (g_winBuild >= 17763) && g_pAllowDarkModeForWindow && g_pSetPreferredAppMode;
    if (g_darkUiReady) g_pSetPreferredAppMode(1); // PreferredAppMode::AllowDark
    g_sysDark = SystemUsesDarkTheme();
    LOGI(L"深色模式支持：系统版本=%lu 可用=%d 系统深色=%d",
         (unsigned long)g_winBuild, g_darkUiReady ? 1 : 0, g_sysDark ? 1 : 0);
}

// 按当前明暗重建配色画刷（明暗没变就直接返回）
void BuildUiTheme() {
    bool dark = g_sysDark && g_darkUiReady;
    if (g_uiBuilt && dark == g_uiDarkBuilt) return;
    if (g_ui.brPage)  { DeleteObject(g_ui.brPage);  g_ui.brPage  = NULL; }
    if (g_ui.brField) { DeleteObject(g_ui.brField); g_ui.brField = NULL; }
    if (g_ui.brSel)   { DeleteObject(g_ui.brSel);   g_ui.brSel   = NULL; }
    if (g_ui.brSep)   { DeleteObject(g_ui.brSep);   g_ui.brSep   = NULL; }
    if (dark) {
        g_ui.pageBg    = RGB(32, 32, 32);
        g_ui.text      = RGB(240, 240, 240);
        g_ui.subText   = RGB(155, 155, 155);
        g_ui.fieldBg   = RGB(45, 45, 45);
        g_ui.fieldText = RGB(238, 238, 238);
        g_ui.selBg     = RGB(38, 79, 120);
        g_ui.selText   = RGB(255, 255, 255);
        g_ui.sep       = RGB(72, 72, 72);
    } else {
        g_ui.pageBg    = GetSysColor(COLOR_BTNFACE);
        g_ui.text      = GetSysColor(COLOR_WINDOWTEXT);
        g_ui.subText   = GetSysColor(COLOR_GRAYTEXT);
        g_ui.fieldBg   = GetSysColor(COLOR_WINDOW);
        g_ui.fieldText = GetSysColor(COLOR_WINDOWTEXT);
        g_ui.selBg     = GetSysColor(COLOR_HIGHLIGHT);
        g_ui.selText   = GetSysColor(COLOR_HIGHLIGHTTEXT);
        g_ui.sep       = RGB(214, 214, 214);
    }
    g_ui.brPage  = CreateSolidBrush(g_ui.pageBg);
    g_ui.brField = CreateSolidBrush(g_ui.fieldBg);
    g_ui.brSel   = CreateSolidBrush(g_ui.selBg);
    g_ui.brSep   = CreateSolidBrush(g_ui.sep);
    g_uiDarkBuilt = dark;
    g_uiBuilt = true;
    LOGD(L"界面配色已重建：%ls", dark ? L"深色" : L"浅色");
}

static BOOL CALLBACK ThemeChildCB(HWND child, LPARAM lp) {
    bool dark = lp != 0;
    if (g_pAllowDarkModeForWindow) g_pAllowDarkModeForWindow(child, dark ? TRUE : FALSE);
    SetWindowTheme(child, dark ? L"DarkMode_Explorer" : NULL, NULL);
    return TRUE;
}

// 给窗口及其全部子控件套用/撤销深色主题（EnumChildWindows 会递归到所有后代）
void ApplyWindowDarkTheme(HWND top, bool dark) {
    if (!top || !g_darkUiReady) return;
    if (g_pAllowDarkModeForWindow) g_pAllowDarkModeForWindow(top, dark ? TRUE : FALSE);
    SetWindowTheme(top, dark ? L"DarkMode_Explorer" : NULL, NULL);
    EnumChildWindows(top, ThemeChildCB, dark ? 1 : 0);
}

// 标题栏深色（Win10 1809+ 用属性 20，更早的预览版用 19）
void ApplyTitleBarTheme(HWND hwnd, bool dark) {
    if (!hwnd || g_winBuild < 17763) return;
    BOOL v = dark ? TRUE : FALSE;
    if (FAILED(DwmSetWindowAttribute(hwnd, 20, &v, sizeof(v))))
        DwmSetWindowAttribute(hwnd, 19, &v, sizeof(v));
}

// 系统明暗可能变化时调用（WM_SETTINGCHANGE / 定时兜底）：真的变了才重刷
void OnSystemThemeMaybeChanged() {
    bool dark = SystemUsesDarkTheme();
    if (dark == g_sysDark) return;
    g_sysDark = dark;
    LOGI(L"系统明暗已切换为%ls", dark ? L"深色" : L"浅色");
    if (g_settingsWnd) ApplySettingsTheme(g_settingsWnd);
    RefreshReminderTheme();
}

// 套用设置窗口主题（配色 + 控件主题 + 标题栏）并重画
void ApplySettingsTheme(HWND hwnd) {
    if (!hwnd) return;
    BuildUiTheme();
    bool dark = g_sysDark && g_darkUiReady;
    ApplyWindowDarkTheme(hwnd, dark);
    ApplyTitleBarTheme(hwnd, dark);
    if (dark && g_pFlushMenuThemes) g_pFlushMenuThemes();
    RedrawWindow(hwnd, NULL, NULL, RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN | RDW_UPDATENOW);
}
