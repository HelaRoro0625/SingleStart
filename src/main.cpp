// main.cpp - 程序入口、消息循环、启动 / 清理
//
// SingleStart - 防重复启动工具（守护其他软件）
// 由 HelaRoro 和 DeepSeek V4 Flash 共同开发
//
// 功能：
//  1. 后台常驻，仅在托盘显示图标，无主窗口。
//  2. 后台进程监控：发现某程序已有实例在运行、且距上次启动 <= 2 秒内再次被启动时，
//     判定为"连点造成的重复启动"，立即结束新进程并弹托盘气泡通知。
//  3. 白名单（列表形式，可增删）、explorer.exe、程序自身永不拦截，也不触发启动提醒；
//     系统自带应用（计算器、记事本等）同样在拦截范围内。
//  4. 通知标题/内容可自定义，支持 {app}（软件名称，取自 exe 版本信息的 FileDescription）。
//  5. 托盘图标：左键单击打开设置；右键菜单可打开设置 / 退出。
//  6. 开机自启、启动时通知、其他程序启动时提醒、重复启动拦截开关、进程扫描间隔、白名单等设置保存在 HKCU 注册表。
//  7. 其他程序启动时提醒：检测到软件启动时，在屏幕上方显示无按钮的圆角提醒，随后自动淡出。
//     弹出时同时播放"快速渐显 + 上滑回弹"动画（点击位置在屏幕顶部时改为下滑），
//     整条提醒是自绘的抗锯齿卡片，并跟随系统深浅色。
//  8. 可选（设置里开关，需先开启"其他软件启动时提醒"，默认关闭）：目标软件窗口真正显示后，
//     提醒移动到该窗口的位置、放大到窗口大小覆盖其上，然后渐隐消失。
//  9. 设置界面与提醒卡片都跟随系统明暗自动切换；提醒卡片为较不透明的半透明卡片，
//     圆角/描边全部走逐像素 alpha 抗锯齿（不使用系统模糊材质，原因见 ReminderColors 注释）。
// 10. 启动出错时在程序所在目录写 error_log.txt（不可写则退回 %TEMP%）；致命错误弹提示框后退出，
//     托盘图标添加失败只记日志 + 后台重试，程序继续运行（见 tray.cpp / errors.cpp）。
//
// 逻辑与 SingleStart-WinUI（WinUI 3 版）保持一致：2 秒重复窗口、可配置扫描间隔（默认 100ms，
// 范围 20–2000）、还原默认设置、开机自启在保存时统一应用。注册表键位与 WinUI 版相同，设置可共享。
//
// 各模块的划分见 common.h 开头的说明；编译后仍链接成单个 exe。
#include "common.h"

int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE, LPWSTR lpCmdLine, int) {
    g_hInst = hInst;

    // 日志要最早初始化：即使后面启动失败，也能通过 /log:debug 参数拿到启动过程记录。
    // 参数存在时忽略设置里的日志选项（以参数为准），本次运行有效。
    LogInit();
    bool logOverride = LogParseCommandLine(lpCmdLine);
    if (!logOverride) {
        // 设置尚未加载（互斥体失败等路径发生在 LoadSettings 之前），先直接读注册表里的日志开关
        DWORD lv = RegGetDword(L"LogLevel", kLogLevelInfo);
        if (lv > kLogLevelError) lv = kLogLevelInfo;
        LogSetRuntime(RegGetDword(L"LogEnabled", 0) != 0, lv);
    }
    LOGI(L"======== SingleStart 启动 ========");
    LOGD(L"命令行参数：%ls", (lpCmdLine && *lpCmdLine) ? lpCmdLine : L"（无）");
    if (logOverride) LOGI(L"日志级别已由命令行参数覆盖");

    SetProcessDPIAware();
    // 计算系统缩放（系统 DPI / 96），据此放大所有固定像素布局，保证高分屏/大缩放显示一致
    {
        HDC sdc = GetDC(NULL);
        int dpi = GetDeviceCaps(sdc, LOGPIXELSX);
        ReleaseDC(NULL, sdc);
        if (dpi <= 0) dpi = 96;
        g_dpiScale = dpi / 96.0;
    }
    LOGD(L"系统 DPI=%d，缩放=%.2f", (int)(g_dpiScale * 96.0 + 0.5), g_dpiScale);

    // 深色模式支持（uxtheme 深色接口 + 系统当前明暗），要在建窗口前准备好
    InitDarkModeSupport();
    BuildUiTheme();

    // GDI+：覆盖层提醒的圆角/文字/图标都靠它做抗锯齿
    ULONG_PTR gdipToken = 0;
    {
        Gdiplus::GdiplusStartupInput gdipInput;
        Gdiplus::GdiplusStartup(&gdipToken, &gdipInput, NULL);
    }
    LOGD(L"GDI+ 初始化完成");
    g_aiBadge = LoadPngResource(IDR_AI_BADGE); // 关于窗口底部标识（资源缺失时留空，不影响其它功能）
    if (!g_aiBadge) LOGW(L"AI 使用标识图片加载失败（不影响其它功能）");

    // 启用 ComCtl32 v6 视觉样式（现代按钮/编辑框外观；需配合 app.manifest 声明 v6 依赖）
    INITCOMMONCONTROLSEX icc = { sizeof(icc), ICC_STANDARD_CLASSES };
    InitCommonControlsEx(&icc);

    // 守护者自身单实例
    HANDLE hMutex = CreateMutexW(NULL, TRUE, kMutexName);
    if (!hMutex) {
        LOGE(L"创建单实例互斥体失败");
        ShowStartupError(L"创建单实例互斥体失败");
        return 1;
    }
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        LOGI(L"已有实例在运行，本进程退出");
        ReleaseMutex(hMutex);
        CloseHandle(hMutex);
        return 0;
    }
    LOGD(L"单实例互斥体创建成功");

    InitializeCriticalSection(&g_settingsLock);
    LoadSettings();
    LogApplySettings();

    {
        wchar_t buf[MAX_PATH];
        if (GetModuleFileNameW(NULL, buf, MAX_PATH)) g_ownExeLower = Lower(GetFileName(buf));
    }
    LOGD(L"程序路径：%ls", g_ownExeLower.c_str());

    RegisterTrayClass();
    // 用真实但不显示的顶层窗口承载托盘图标（比 message-only 更可靠地接收托盘回调）
    g_trayWnd = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, kTrayWndClass, L"SingleStart",
                                WS_OVERLAPPED, 0, 0, 0, 0, NULL, NULL, hInst, NULL);
    if (!g_trayWnd) {
        LOGE(L"创建托盘窗口失败，GetLastError=%lu", (unsigned long)GetLastError());
        ShowStartupError(L"创建托盘窗口失败");
        return 1;
    }
    LOGD(L"托盘窗口已创建");

    g_icon = LoadIconW(hInst, MAKEINTRESOURCE(1));
    if (!g_icon) g_icon = LoadIconW(NULL, IDI_APPLICATION);
    if (!g_icon) LOGW(L"托盘图标资源加载失败，使用系统默认图标");

    // 注册资源管理器重启通知，用于重启后重新添加托盘图标
    g_msgTaskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");

    // 托盘图标：这里只是第一次尝试，失败**不再退出程序**。
    // 旧版失败就 ShowStartupError + return 1，但 Shell_NotifyIcon(NIM_ADD) 在
    //   * 托盘里还有上次异常退出残留的同 GUID 条目（图标其实已经在，接口却返回 FALSE），
    //   * 开机自启时任务栏还没就绪、资源管理器正在重启，
    // 这些情况下会把“其实已经加好”的图标报成失败，于是程序自己把自己杀掉了。
    // 现在改为：记日志 + 后台异步重试，监控功能照常启动（见 tray.cpp 的 AddTrayIcon/TrayRetryTick）。
    if (!AddTrayIcon())
        LOGW(L"首次添加托盘图标失败，已在后台排队重试（程序继续运行）");
    else
        LOGI(L"托盘图标已添加");

    // 低层鼠标钩子：记录用户点击位置（供启动提醒覆盖层定位）
    HHOOK mouseHook = SetWindowsHookExW(WH_MOUSE_LL, MouseHookProc, hInst, 0);
    if (!mouseHook) LOGW(L"鼠标钩子创建失败（提醒将按目标窗口定位）");

    // 监控线程的唤醒事件（自动复位）：切换运行模式时立即生效，不必等满一个轮询周期
    g_monitorWake = CreateEventW(NULL, FALSE, FALSE, NULL);

    HANDLE hThread = CreateThread(NULL, 0, MonitorThread, NULL, 0, NULL);
    if (!hThread) {
        LOGE(L"创建监控线程失败");
        ShowStartupError(L"创建监控线程失败");
        return 1;
    }
    CloseHandle(hThread); // 线程持续运行，句柄无需保留
    LOGI(L"监控线程已启动");

    AnimClockInit(); // 动画时钟（有提醒显示时才武装，平时完全静默）

    // 消息循环：同时等"动画时钟"和"窗口消息"。动画时钟到点就推进一帧提醒动画，
    // 这样动画节奏由高精度可等待定时器决定，不受 SetTimer 的系统粒度/定时器合并影响。
    MSG msg;
    ZeroMemory(&msg, sizeof(msg));
    int exitCode = 0;
    for (;;) {
        // 正常情况下等"动画时钟 + 窗口消息"；万一系统连可等待定时器都建不出来，
        // 就退化成"动画期间 16ms 超时轮询"，功能不受影响。
        DWORD waitCount = g_animTimer ? 1 : 0;
        HANDLE* waitHandles = g_animTimer ? &g_animTimer : NULL;
        DWORD timeout = INFINITE;
        if (!g_animTimer && InterlockedCompareExchange(&g_animActive, 0, 0) != 0)
            timeout = (DWORD)(g_animPeriodMs > 0 ? g_animPeriodMs : kRemTimerMs);
        DWORD w = MsgWaitForMultipleObjectsEx(waitCount, waitHandles, timeout, QS_ALLINPUT,
                                              MWMO_INPUTAVAILABLE);
        bool animTick = g_animTimer ? (w == WAIT_OBJECT_0) : (w == WAIT_TIMEOUT);
        if (animTick) { // 动画帧
            if (InterlockedCompareExchange(&g_animActive, 0, 0) != 0) ReminderTickAll();
            continue;
        }
        if (w == (g_animTimer ? WAIT_OBJECT_0 + 1 : WAIT_OBJECT_0)) { // 有窗口消息
            bool quit = false;
            while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)) {
                if (msg.message == WM_QUIT) { quit = true; break; }
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
            if (quit) { exitCode = (int)msg.wParam; break; }
            continue;
        }
        break; // 等待失败（极少见），直接退出循环
    }

    LOGI(L"消息循环结束，开始清理（退出码 %d）", exitCode);
    RemoveTrayIcon();
    if (mouseHook) UnhookWindowsHookEx(mouseHook);
    if (g_monitorWake) { CloseHandle(g_monitorWake); g_monitorWake = NULL; }
    if (g_animTimer) { CancelWaitableTimer(g_animTimer); CloseHandle(g_animTimer); g_animTimer = NULL; }
    CloseHandle(hMutex);
    if (g_settingsPage) SaveSettings(); // 设置窗口还开着时，退出前把改动落盘
    if (g_settingsWnd) DestroyWindow(g_settingsWnd);
    if (g_aiBadge) { delete g_aiBadge; g_aiBadge = NULL; }
    LOGI(L"======== SingleStart 退出 ========");
    LogShutdown();
    if (gdipToken) Gdiplus::GdiplusShutdown(gdipToken);
    return exitCode;
}
