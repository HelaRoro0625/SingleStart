// about.cpp - 关于窗口
#include "common.h"

static HWND g_aboutWnd = NULL;

// 关于文案（版本号与 app.rc 的 VERSIONINFO 保持一致）
static const wchar_t* kAboutText =
    L"SingleStart 26.12 Beta，由HelaRoro开发，使用DeepSeek Flash系列模型，"
    L"配合Claude Code与DeepSeek Harness进行代码生成。\n\n"
    L"欢迎大家访问智教联盟论坛！智教联盟论坛是全国最大的电教委在线交流社区，"
    L"始于 2024，由一群有着远大志向的中学生构建。";

static void ApplyAboutTheme(HWND hwnd) {
    if (!hwnd) return;
    bool dark = g_sysDark && g_darkUiReady;
    ApplyWindowDarkTheme(hwnd, dark);
    ApplyTitleBarTheme(hwnd, dark);
    RedrawWindow(hwnd, NULL, NULL, RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN | RDW_UPDATENOW);
}

static LRESULT CALLBACK AboutProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_CREATE: {
        if (g_icon) {
            SendMessageW(hwnd, WM_SETICON, ICON_BIG, (LPARAM)g_icon);
            SendMessageW(hwnd, WM_SETICON, ICON_SMALL, (LPARAM)g_icon);
        }
        NONCLIENTMETRICSW ncm;
        ncm.cbSize = sizeof(ncm);
        SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof(ncm), &ncm, 0);
        HFONT f = CreateFontIndirectW(&ncm.lfMessageFont);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, (LONG_PTR)f); // 字体随窗口销毁

        RECT rc;
        GetClientRect(hwnd, &rc);
        const int pad    = Sx(16);
        const int btnH   = Sx(30);
        const int gap    = Sx(8);
        const int btnW   = rc.right - pad * 2; // 内容宽度：窗口宽度按它（AI_Used.png 的宽度）确定
        const int btnNum = 4;
        const int btnsH  = btnNum * btnH + (btnNum - 1) * gap;
        int badgeH = btnW / 3; // AI_Used.png 是 3:1
        if (badgeH < 1) badgeH = 1;
        int textH = rc.bottom - pad * 2 - btnsH - badgeH - Sx(24);
        if (textH < Sx(40)) textH = Sx(40);

        HWND text = CreateWindowExW(0, L"STATIC", kAboutText,
                                    WS_CHILD | WS_VISIBLE | SS_LEFT | SS_NOPREFIX,
                                    pad, pad, btnW, textH, hwnd,
                                    (HMENU)IDC_ABOUT_TEXT, g_hInst, NULL);
        SendMessageW(text, WM_SETFONT, (WPARAM)f, TRUE);

        // 四个按钮各占一行（按钮文案较长，整行宽度才放得下）
        static const wchar_t* labels[btnNum] = {
            L"访问HelaRoro的GitHub主页",
            L"访问HelaRoro的智教联盟论坛主页",
            L"访问智教联盟论坛",
            L"关闭"
        };
        static const int ids[btnNum] = {
            IDC_ABOUT_GITHUB, IDC_ABOUT_FORUM_USER, IDC_ABOUT_FORUM, IDC_ABOUT_CLOSE
        };
        int y = pad + textH + Sx(12);
        for (int i = 0; i < btnNum; ++i) {
            HWND b = CreateWindowExW(0, L"BUTTON", labels[i],
                                     WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                                     pad, y, btnW, btnH, hwnd,
                                     (HMENU)(INT_PTR)ids[i], g_hInst, NULL);
            SendMessageW(b, WM_SETFONT, (WPARAM)f, TRUE);
            y += btnH;
            if (i + 1 < btnNum) y += gap;
        }

        // 底部 AI 使用标识：与设置页一致，宽度正好等于内容宽度
        CreateWindowExW(0, L"STATIC", L"", WS_CHILD | WS_VISIBLE | SS_OWNERDRAW,
                        pad, y + Sx(12), btnW, badgeH, hwnd,
                        (HMENU)IDC_ABOUT_BADGE, g_hInst, NULL);
        ApplyAboutTheme(hwnd);
        return 0;
    }
    case WM_ERASEBKGND: {
        RECT rc;
        GetClientRect(hwnd, &rc);
        FillRect((HDC)wp, &rc, g_ui.brPage);
        return 1;
    }
    case WM_CTLCOLORSTATIC: {
        HDC hdc = (HDC)wp;
        SetTextColor(hdc, g_ui.text);
        SetBkColor(hdc, g_ui.pageBg);
        return (LRESULT)g_ui.brPage;
    }
    case WM_CTLCOLORBTN: {
        HDC hdc = (HDC)wp;
        SetTextColor(hdc, g_ui.text);
        SetBkColor(hdc, g_ui.pageBg);
        return (LRESULT)g_ui.brPage;
    }
    case WM_DRAWITEM: {
        LPDRAWITEMSTRUCT dis = (LPDRAWITEMSTRUCT)lp;
        if (dis->CtlType == ODT_STATIC && dis->CtlID == IDC_ABOUT_BADGE) {
            FillRect(dis->hDC, &dis->rcItem, g_ui.brPage);
            DrawAiBadgeImage(dis->hDC, dis->rcItem);
            return TRUE;
        }
        break;
    }
    case WM_SETTINGCHANGE:
        if (lp && !IsBadStringPtrW((LPCWSTR)lp, 64) &&
            _wcsicmp((const wchar_t*)lp, L"ImmersiveColorSet") == 0) {
            bool before = g_sysDark && g_darkUiReady;
            OnSystemThemeMaybeChanged();
            if ((g_sysDark && g_darkUiReady) != before) ApplyAboutTheme(hwnd);
        }
        return 0;
    case WM_THEMECHANGED: {
        // 注意 SetWindowTheme 本身也会发来 WM_THEMECHANGED。只有系统明暗真的变化时才重套主题，
        // 否则 ApplyAboutTheme -> SetWindowTheme -> WM_THEMECHANGED 会无限递归（界面卡死并崩溃）。
        bool before = g_sysDark && g_darkUiReady;
        OnSystemThemeMaybeChanged();
        if ((g_sysDark && g_darkUiReady) != before) ApplyAboutTheme(hwnd);
        return 0;
    }
    case WM_COMMAND:
        switch (LOWORD(wp)) {
        case IDC_ABOUT_GITHUB:
            LOGD(L"关于：打开 GitHub 主页");
            ShellExecuteW(hwnd, L"open", L"https://github.com/HelaRoro0625",
                          NULL, NULL, SW_SHOWNORMAL);
            break;
        case IDC_ABOUT_FORUM_USER:
            LOGD(L"关于：打开论坛个人主页");
            ShellExecuteW(hwnd, L"open", L"https://forum.smart-teach.cn/u/HelaRoro",
                          NULL, NULL, SW_SHOWNORMAL);
            break;
        case IDC_ABOUT_FORUM:
            LOGD(L"关于：打开智教联盟论坛");
            ShellExecuteW(hwnd, L"open", L"https://forum.smart-teach.cn/",
                          NULL, NULL, SW_SHOWNORMAL);
            break;
        case IDC_ABOUT_CLOSE:
            DestroyWindow(hwnd);
            break;
        }
        return 0;
    case WM_CLOSE:
        DestroyWindow(hwnd);
        return 0;
    case WM_DESTROY: {
        HWND owner = GetWindow(hwnd, GW_OWNER);
        g_aboutWnd = NULL;
        if (owner) { // 解除模态，把焦点还给设置窗口
            EnableWindow(owner, TRUE);
            SetForegroundWindow(owner);
        }
        return 0;
    }
    case WM_NCDESTROY: { // 子控件已全部销毁，此时才能安全删除窗口自己的字体
        HFONT f = (HFONT)GetWindowLongPtrW(hwnd, GWLP_USERDATA);
        if (f) { DeleteObject(f); SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0); }
        break;
    }
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

void ShowAboutDialog(HWND owner) {
    LOGD(L"打开关于窗口");
    if (g_aboutWnd) {
        if (IsIconic(g_aboutWnd)) ShowWindow(g_aboutWnd, SW_RESTORE);
        ShowWindow(g_aboutWnd, SW_SHOW);
        SetForegroundWindow(g_aboutWnd);
        return;
    }
    static bool clsRegistered = false;
    if (!clsRegistered) {
        WNDCLASSEXW wc;
        ZeroMemory(&wc, sizeof(wc));
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = AboutProc;
        wc.hInstance = g_hInst;
        wc.hCursor = LoadCursorW(NULL, IDC_ARROW);
        wc.hbrBackground = NULL; // 底色由 WM_ERASEBKGND 按当前明暗填充
        wc.lpszClassName = kAboutClass;
        RegisterClassExW(&wc);
        clsRegistered = true;
    }
    // 窗口宽度刚好容纳 AI_Used.png（内容宽度与设置页一致），高度按正文实测值计算，
    // 避免不同 DPI/字体下正文被裁剪。
    const int pad      = Sx(16);
    const int contentW = Sx(kPageCtlW);
    const int btnH     = Sx(30);
    const int gap      = Sx(8);
    const int btnsH    = 4 * btnH + 3 * gap;
    const int badgeH   = contentW / 3;
    int textH = Sx(120);
    {
        NONCLIENTMETRICSW ncm;
        ncm.cbSize = sizeof(ncm);
        SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof(ncm), &ncm, 0);
        HFONT f = CreateFontIndirectW(&ncm.lfMessageFont);
        HDC dc = GetDC(NULL);
        if (dc && f) {
            HFONT old = (HFONT)SelectObject(dc, f);
            RECT tr = { 0, 0, contentW, 0 };
            DrawTextW(dc, kAboutText, -1, &tr, DT_CALCRECT | DT_WORDBREAK | DT_NOPREFIX);
            SelectObject(dc, old);
            textH = tr.bottom - tr.top;
        }
        if (dc) ReleaseDC(NULL, dc);
        if (f) DeleteObject(f);
    }
    textH += Sx(8); // GDI 与 STATIC 的换行细节可能差一点，留出余量
    if (textH < Sx(40)) textH = Sx(40);

    RECT cr = { 0, 0, contentW + pad * 2,
                pad + textH + Sx(12) + btnsH + Sx(12) + badgeH + pad };
    const DWORD style   = WS_POPUP | WS_CAPTION | WS_SYSMENU;
    const DWORD exStyle = WS_EX_TOOLWINDOW;
    AdjustWindowRectEx(&cr, style, FALSE, exStyle);
    const int w = cr.right - cr.left;
    const int h = cr.bottom - cr.top;

    int x = 0, y = 0;
    RECT orc;
    if (owner && GetWindowRect(owner, &orc)) {
        x = orc.left + ((orc.right - orc.left) - w) / 2;
        y = orc.top + ((orc.bottom - orc.top) - h) / 2;
    } else {
        RECT wa = { 0, 0, 0, 0 };
        SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0);
        x = wa.left + ((wa.right - wa.left) - w) / 2;
        y = wa.top + ((wa.bottom - wa.top) - h) / 2;
    }
    g_aboutWnd = CreateWindowExW(exStyle, kAboutClass, L"关于 SingleStart",
                                 style, x, y, w, h, owner, NULL, g_hInst, NULL);
    if (!g_aboutWnd) {
        LOGE(L"创建关于窗口失败，GetLastError=%lu", (unsigned long)GetLastError());
        return;
    }
    if (owner) EnableWindow(owner, FALSE); // 模态：关于窗口关闭前禁用设置窗口
    ShowWindow(g_aboutWnd, SW_SHOW);
    SetForegroundWindow(g_aboutWnd);
    UpdateWindow(g_aboutWnd);
}
