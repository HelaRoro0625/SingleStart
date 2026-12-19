// reminder.cpp - 启动提醒覆盖层与动画时钟
//
// 一条提醒 = 一个分层窗口（WS_EX_LAYERED + UpdateLayeredWindow 逐像素 alpha）：
//  - 只有逐像素 alpha 才能画出抗锯齿的圆角与描边（窗口区域 SetWindowRgn 是二值裁剪，
//    角上必然有锯齿），窗口整体的不透明度则由 BLENDFUNCTION 的 SourceConstantAlpha
//    给出，于是"位移/缩放"和"渐显渐隐"可以同时播放、互不干扰；
//  - 卡片内容用 GDI+ 画进 32 位 DIB（圆角走 GraphicsPath、文字走 AntiAliasGridFit）；
//  - 背景优先申请系统模糊材质（Win11 系统背景材质 / Win10 亚克力），申请不到就退回
//    较不透明的纯色，保证任何系统上都看得清。
#include "common.h"

struct ReminderInst {
    HWND hwnd = NULL;
    std::wstring key;   // 去重键：exe 全路径小写（取不到路径时用显示名）
    DWORD targetPid = 0;
    std::wstring text;
    std::wstring app;   // 软件显示名（截断时据此保留“正在启动”等固定文案）
    DWORD timeoutMs = kDefaultReminderTimeout;
    ULONGLONG shownTick = 0;
    int  phase = 0;     // kRemPhase*
    bool anchoredToClick = false;
    bool anchoredToWnd = false;
    int  tickCount = 0;
    HFONT font = NULL;
    HICON icon = NULL;               // 被启动软件的程序图标（SHGetFileInfo 取得，左侧展示）
    Gdiplus::Bitmap* iconBmp = NULL; // 同一个图标的 GDI+ 位图（自绘用，保住 alpha 通道）
    Gdiplus::Font*   gpFont  = NULL; // 由上面的 LOGFONT 生成的 GDI+ 字体（缓存，别每帧重建）

    // 几何与动画（物理像素 / 屏幕坐标）
    int  x = 0, y = 0, w = 0, h = 0;
    int  radius = 0;         // 圆角半径（覆盖动画里会随尺寸收窄）
    int  alpha = 255;        // 当前整体不透明度
    int  baseAlpha = 255;    // 稳定状态的不透明度
    bool popFromBelow = true;// true：起点更低（向上滑入）；false：起点更高（向下滑入）
    int  popY0 = 0;          // 弹出动画起点 y
    int  popY1 = 0;          // 弹出动画终点 y
    int  fadeMs = kFadeMs;   // 本次渐隐时长
    ULONGLONG phaseTick = 0; // 当前阶段开始时刻
    RECT coverFrom = { 0, 0, 0, 0 };
    RECT coverTo   = { 0, 0, 0, 0 };
    HWND targetWnd = NULL;   // 覆盖动画跟随的目标窗口

    // 绘制资源
    HDC     memDC = NULL;
    HBITMAP dib = NULL, oldDib = NULL;
    void*   bits = NULL;
    int     surfW = 0, surfH = 0; // 实际分配的 DIB 尺寸（只增不减，避免缩放动画每帧重建）
    bool    dirty = true;

    // 视觉引导动画：提醒超时消失后仍继续等目标窗口，窗口一出现就补播这段动画
    std::wstring exeName;            // 目标 exe 文件名（小写，用于目标进程已退出时按名字找窗口）
    std::wstring exePath;            // 目标 exe 全路径（小写，优先按它精确匹配窗口）
    ULONGLONG   lastPollTick = 0;    // 上一次轮询目标窗口的时刻（轮询按时间算，与时钟频率解耦）
    ULONGLONG   lastExeScan  = 0;    // 上一次"按 exe 名找窗口"的时刻（这条路径较贵，单独降频）
    bool        pendingCover = false;// 弹出动画结束后立刻进入"覆盖目标窗口"动画
    bool        coverDone = false;   // 本次提醒是否已经播放过覆盖动画
    ULONGLONG   waitUntil = 0;       // 等待目标窗口的截止时刻（0 = 不在等待）
    ULONGLONG   lastDiag = 0;        // 上一次输出诊断日志的时刻（等待目标窗口时，1 秒最多一条）
    bool        surfaceFailLogged = false; // 绘制表面分配失败只记一次日志
    bool        presentFailLogged = false; // UpdateLayeredWindow 失败只记一次日志
    // 补播动画必须回到"隐藏前的位置"，否则弹出位置会跑到窗口那边去
    int  restoreX = 0, restoreY = 0;
    bool restoreFromBelow = true;
    // "视觉引导动画"进度 0..1：小窗放大去覆盖目标窗口时，图标一边往中间聚、一边放大，
    // 文字同时淡出；进度与小窗宽高用的是同一条缓动曲线，所以两者始终同步。
    double coverT = 0.0;
};
static const int kRemPhaseIdle = 0, kRemPhasePopIn = 1, kRemPhaseSteady = 2,
                 kRemPhaseCover = 3, kRemPhaseFade = 4, kRemPhaseWait = 5;
static std::vector<ReminderInst*> g_rems; // 当前显示中的各条提醒（主线程专用）

static LRESULT CALLBACK ReminderProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
static void ReminderTimerTick(ReminderInst* r);

static ReminderInst* FindReminderByKey(const std::wstring& key) {
    for (auto* r : g_rems) if (r->key == key) return r;
    return NULL;
}

// 窗口的可见外框：优先用 DWM 的 EXTENDED_FRAME_BOUNDS（不含 Win10/11 那圈看不见的
// 调整边框），这样"贴窗口"和"覆盖窗口"都不会差出几个像素（避免错位）
static RECT VisibleWindowRect(HWND h) {
    RECT ext;
    if (SUCCEEDED(DwmGetWindowAttribute(h, DWMWA_EXTENDED_FRAME_BOUNDS, &ext, sizeof(ext))) &&
        ext.right > ext.left && ext.bottom > ext.top)
        return ext;
    RECT rc = { 0, 0, 0, 0 };
    GetWindowRect(h, &rc);
    return rc;
}

// 枚举回调：目标 pid 是否已有可见主窗口（用于窗口定位 / 判定“软件完全打开” / 覆盖跟随）
struct FindWndCtx { DWORD pid; HWND hwnd; RECT rc; bool found; };
static BOOL CALLBACK FindMainWndCB(HWND h, LPARAM lp) {
    FindWndCtx* ctx = (FindWndCtx*)lp;
    DWORD pid = 0;
    GetWindowThreadProcessId(h, &pid);
    if (pid != ctx->pid) return TRUE;
    if (!IsWindowVisible(h)) return TRUE;
    if (IsIconic(h)) return TRUE;
    RECT rc;
    if (!GetWindowRect(h, &rc)) return TRUE;
    if (rc.right <= rc.left || rc.bottom <= rc.top) return TRUE;
    BOOL cloaked = FALSE;
    if (SUCCEEDED(DwmGetWindowAttribute(h, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked) return TRUE;
    ctx->rc = VisibleWindowRect(h);
    ctx->hwnd = h;
    ctx->found = true;
    return FALSE; // 找到一个即停
}

static bool FindVisibleMainWindow(DWORD pid, RECT& out, HWND* outWnd = NULL) {
    FindWndCtx ctx = { pid, NULL, { 0, 0, 0, 0 }, false };
    EnumWindows(FindMainWndCB, (LPARAM)&ctx);
    if (ctx.found) {
        out = ctx.rc;
        if (outWnd) *outWnd = ctx.hwnd;
    }
    return ctx.found;
}

// 覆盖动画每一帧都要重新确认目标窗口（窗口被移动/缩放时不能让提醒停在旧位置上）
static bool GetTargetWindowRect(HWND h, RECT& out) {
    if (!h || !IsWindow(h) || !IsWindowVisible(h) || IsIconic(h)) return false;
    RECT rc = VisibleWindowRect(h);
    if (rc.right <= rc.left || rc.bottom <= rc.top) return false;
    out = rc;
    return true;
}

// 按 exe 找可见主窗口：目标进程是个"启动即退出的存根"、真程序窗口稍后才出现时用。
// 优先按全路径精确匹配（同名不同目录的程序不会被认错），路径不可用时才退回文件名。
struct FindExeCtx { const std::wstring* exe; const std::wstring* path; HWND hwnd; RECT rc; bool found; bool allowTool; };
static BOOL CALLBACK FindByExeCB(HWND h, LPARAM lp) {
    FindExeCtx* ctx = (FindExeCtx*)lp;
    if (!IsWindowVisible(h) || IsIconic(h)) return TRUE;
    // 默认跳过工具窗口，但找不到时会在第二轮允许工具窗口（有些程序的主窗口带 WS_EX_TOOLWINDOW）
    if (!ctx->allowTool && (GetWindowLongPtrW(h, GWL_EXSTYLE) & WS_EX_TOOLWINDOW)) return TRUE;
    RECT rc;
    if (!GetWindowRect(h, &rc)) return TRUE;
    if (rc.right <= rc.left || rc.bottom <= rc.top) return TRUE;
    BOOL cloaked = FALSE;
    if (SUCCEEDED(DwmGetWindowAttribute(h, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked) return TRUE;
    DWORD pid = 0;
    GetWindowThreadProcessId(h, &pid);
    if (!pid) return TRUE;
    std::wstring path = QueryProcPath(pid);
    if (path.empty()) return TRUE;
    std::wstring pathLower = Lower(path);
    if (ctx->path && !ctx->path->empty()) {
        if (pathLower != *ctx->path) return TRUE; // 有全路径：只认完全一致的那个程序
    } else if (Lower(GetFileName(path)) != *ctx->exe) {
        return TRUE;
    }
    ctx->rc = VisibleWindowRect(h);
    ctx->hwnd = h;
    ctx->found = true;
    return FALSE; // 找到一个即停
}

static bool FindWindowByExeName(const std::wstring& exeLower, const std::wstring& pathLower,
                                RECT& out, HWND* outWnd) {
    // 先严格（跳过工具窗口），再放宽（允许工具窗口）：
    // 有些程序的主窗口带 WS_EX_TOOLWINDOW，严格匹配会一直找不到。
    for (int pass = 0; pass < 2; ++pass) {
        bool allowTool = (pass == 1);
        // 第一轮：按全路径精确找（避免把别的目录里的同名程序当成目标）
        if (!pathLower.empty()) {
            FindExeCtx ctx = { &exeLower, &pathLower, NULL, { 0, 0, 0, 0 }, false, allowTool };
            EnumWindows(FindByExeCB, (LPARAM)&ctx);
            if (ctx.found) {
                out = ctx.rc;
                if (outWnd) *outWnd = ctx.hwnd;
                if (allowTool) LOGD(L"按全路径找到目标窗口（允许工具窗口）：hwnd=%p", (void*)ctx.hwnd);
                return true;
            }
        }
        // 第二轮：退回按文件名（存根退出后真程序换了目录、或拿不到原始路径的情况）
        if (exeLower.empty()) continue;
        FindExeCtx ctx2 = { &exeLower, NULL, NULL, { 0, 0, 0, 0 }, false, allowTool };
        EnumWindows(FindByExeCB, (LPARAM)&ctx2);
        if (ctx2.found) {
            out = ctx2.rc;
            if (outWnd) *outWnd = ctx2.hwnd;
            if (allowTool) LOGD(L"按文件名找到目标窗口（允许工具窗口）：hwnd=%p", (void*)ctx2.hwnd);
            return true;
        }
    }
    return false;
}

// UWP：可见的框架窗口（类名 ApplicationFrameWindow）属于 ApplicationFrameHost，
// 真正的应用进程是它的子窗口。按子窗口反查应用 pid，再反过来找该 pid 的框架窗口，
// 用于覆盖动画定位（Win7 没有 UWP，这也是 Win10 上可能“找不到窗口”的原因之一）。
struct UwpChildCtx { DWORD hostPid; DWORD appPid; DWORD anyPid; };
static BOOL CALLBACK UwpChildCB(HWND h, LPARAM lp) {
    UwpChildCtx* c = (UwpChildCtx*)lp;
    DWORD pid = 0;
    GetWindowThreadProcessId(h, &pid);
    if (!pid || pid == c->hostPid) return TRUE;
    wchar_t cls[64] = { 0 };
    GetClassNameW(h, cls, 64);
    if (_wcsicmp(cls, L"Windows.UI.Core.CoreWindow") == 0) {
        c->appPid = pid;
        return FALSE; // 找到了，停止枚举
    }
    if (!c->anyPid) c->anyPid = pid;
    return TRUE;
}
struct UwpFrameCtx { DWORD appPid; HWND hwnd; RECT rc; bool found; };
static BOOL CALLBACK UwpFrameCB(HWND h, LPARAM lp) {
    UwpFrameCtx* c = (UwpFrameCtx*)lp;
    if (!IsWindowVisible(h) || IsIconic(h)) return TRUE;
    wchar_t cls[64] = { 0 };
    GetClassNameW(h, cls, 64);
    if (_wcsicmp(cls, L"ApplicationFrameWindow") != 0) return TRUE;
    DWORD hostPid = 0;
    GetWindowThreadProcessId(h, &hostPid);
    if (!hostPid) return TRUE;
    UwpChildCtx cc = { hostPid, 0, 0 };
    EnumChildWindows(h, UwpChildCB, (LPARAM)&cc);
    DWORD appPid = cc.appPid ? cc.appPid : cc.anyPid;
    if (appPid != c->appPid) return TRUE;
    BOOL cloaked = FALSE;
    if (SUCCEEDED(DwmGetWindowAttribute(h, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked)
        return TRUE;
    c->rc = VisibleWindowRect(h);
    if (c->rc.right <= c->rc.left || c->rc.bottom <= c->rc.top) return TRUE;
    c->hwnd = h;
    c->found = true;
    return FALSE; // 找到一个即停
}
static bool FindUwpFrameForPid(DWORD appPid, RECT& out, HWND* outWnd) {
    if (!appPid) return false;
    UwpFrameCtx c = { appPid, NULL, { 0, 0, 0, 0 }, false };
    EnumWindows(UwpFrameCB, (LPARAM)&c);
    if (c.found) {
        out = c.rc;
        if (outWnd) *outWnd = c.hwnd;
        LOGD(L"找到 UWP 框架窗口：hwnd=%p pid=%lu", (void*)c.hwnd, (unsigned long)appPid);
        return true;
    }
    return false;
}

// 调试用：列出目标进程的顶层窗口状态（覆盖动画不生效时用于定位原因）
struct DiagWndCtx { DWORD pid; int count; };
static BOOL CALLBACK DiagWndCB(HWND h, LPARAM lp) {
    DiagWndCtx* c = (DiagWndCtx*)lp;
    if (c->count >= 12) return TRUE;
    DWORD pid = 0;
    GetWindowThreadProcessId(h, &pid);
    if (pid != c->pid) return TRUE;
    wchar_t cls[64] = { 0 };
    GetClassNameW(h, cls, 64);
    RECT rc = { 0, 0, 0, 0 };
    GetWindowRect(h, &rc);
    BOOL cloaked = FALSE;
    DwmGetWindowAttribute(h, DWMWA_CLOAKED, &cloaked, sizeof(cloaked));
    LOGD(L"  目标窗口：hwnd=%p class=%ls visible=%d iconic=%d cloaked=%d exstyle=0x%08lX rect=(%ld,%ld)-(%ld,%ld)",
         (void*)h, cls, IsWindowVisible(h) ? 1 : 0, IsIconic(h) ? 1 : 0, cloaked ? 1 : 0,
         (unsigned long)GetWindowLongPtrW(h, GWL_EXSTYLE),
         rc.left, rc.top, rc.right, rc.bottom);
    ++c->count;
    return TRUE;
}
static void LogTargetWindows(DWORD pid) {
    DiagWndCtx c = { pid, 0 };
    EnumWindows(DiagWndCB, (LPARAM)&c);
}

// 调试用：找不到目标窗口时输出前台窗口信息（UWP 的可见窗口属于 ApplicationFrameHost，
// 这条日志能直接看出是否属于这种情况）
static void LogForegroundWindow() {
    HWND fg = GetForegroundWindow();
    if (!fg) return;
    DWORD pid = 0;
    GetWindowThreadProcessId(fg, &pid);
    std::wstring path = pid ? QueryProcPath(pid) : L"";
    wchar_t cls[64] = { 0 };
    GetClassNameW(fg, cls, 64);
    RECT rc = { 0, 0, 0, 0 };
    GetWindowRect(fg, &rc);
    LOGD(L"  前台窗口：hwnd=%p pid=%lu exe=%ls class=%ls rect=(%ld,%ld)-(%ld,%ld)",
         (void*)fg, (unsigned long)pid,
         path.empty() ? L"（未知）" : GetFileName(path).c_str(), cls,
         rc.left, rc.top, rc.right, rc.bottom);
}

// 目标进程是否已退出（短命存根 / 被拦截杀掉的第二实例）
static bool TargetProcessExited(DWORD pid) {
    HANDLE h = OpenProcess(SYNCHRONIZE, FALSE, pid);
    if (!h) return true;
    DWORD r = WaitForSingleObject(h, 0);
    CloseHandle(h);
    return r == WAIT_OBJECT_0;
}

// 计算提醒该出现在哪：锚点上方 8px、水平居中，并钳制在所在显示器工作区内。
// placedBelow=true 表示上方放不下（点击位置贴着屏幕顶部），于是改放到了锚点下方，
// 弹出动画的方向也要跟着反过来（从上往下）。
static RECT ComputeReminderRect(POINT anchor, int w, int h, bool& placedBelow) {
    HMONITOR mon = MonitorFromPoint(anchor, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi;
    mi.cbSize = sizeof(mi);
    GetMonitorInfoW(mon, &mi);
    RECT wa = mi.rcWork;
    int x = anchor.x - w / 2;
    int y = anchor.y - Sx(8) - h;
    placedBelow = false;
    if (x < wa.left) x = wa.left;
    if (x + w > wa.right) x = wa.right - w;
    if (y < wa.top) { y = anchor.y + Sx(8); placedBelow = true; } // 上方放不下则移到锚点下方
    if (y + h > wa.bottom) y = wa.bottom - h;
    RECT rc = { x, y, x + w, y + h };
    return rc;
}

// ---------------------------------------------------------------- 覆盖层配色

// 覆盖层配色（跟随系统明暗）。这里不使用任何系统模糊/亚克力/云母材质：
// 实测材质的绘制范围是"整块窗口矩形"，与逐像素 alpha 的透明区域无关，
// 一旦生效就会从卡片圆角外的透明像素里透出来（表现为白色直角底），
// 而且分层窗口采样不到背后内容、根本得不到真模糊。
// 逐像素 alpha 才能做出抗锯齿圆角 + 渐隐动画，所以采用半透明纯色底
// （按需求"透明度不要很高"：浅色 98%、深色 96%）。
struct RemTheme {
    COLORREF bg, border, text;
    int bgAlpha;
    int borderAlpha;
};
static RemTheme ReminderColors() {
    RemTheme t;
    if (g_sysDark) {
        t.bg          = RGB(28, 28, 30);
        t.border      = RGB(140, 140, 145); // 灰色描边：和浅色版一样是实描边（之前 alpha 只有 170，深色下几乎看不见）
        t.text        = RGB(240, 240, 240);
        t.bgAlpha     = 246;
        t.borderAlpha = 255;
    } else {
        t.bg          = RGB(255, 251, 225); // 浅黄底（与旧版一致）
        t.border      = RGB(210, 170, 70);
        t.text        = RGB(60, 60, 60);
        t.bgAlpha     = 250;
        t.borderAlpha = 255;
    }
    return t;
}

// ---------------------------------------------------------------- 覆盖层绘制

// 覆盖层要能在"整块窗口那么大"的尺寸上逐帧重绘（"移动到目标窗口并覆盖"的动画），
// 所以背景不能每帧都丢给 GDI+ 的路径抗锯齿去填几百万像素（那样只能跑到 20~30fps）：
//   - 纯色底与 4 条直边用连续的 DWORD 填充（顺序写内存，最快，且轴对齐的边不需要抗锯齿）；
//   - 只有 4 个圆角需要抗锯齿，按"半径 + 配色"预渲染成 4 张小角块缓存起来，每帧直接拷贝；
//   - 文字与图标面积很小，仍然交给 GDI+ 抗锯齿。

// 预乘 alpha 的 32 位像素（BGRA，与 UpdateLayeredWindow 的 AC_SRC_ALPHA 要求一致）
static DWORD PremulColor(COLORREF c, int a) {
    if (a < 0) a = 0;
    if (a > 255) a = 255;
    DWORD r = (DWORD)(GetRValue(c) * a / 255);
    DWORD g = (DWORD)(GetGValue(c) * a / 255);
    DWORD b = (DWORD)(GetBValue(c) * a / 255);
    return ((DWORD)a << 24) | (r << 16) | (g << 8) | b;
}

// 用同一个颜色快速填一块矩形（32bpp 预乘 alpha）。
// 先填第一行，其余行整行 memcpy：memcpy 是向量化的，整屏尺寸下比逐像素循环快好几倍。
static void FillPixels(void* bits, int stride, int x, int y, int w, int h, DWORD pm) {
    if (!bits || w <= 0 || h <= 0) return;
    BYTE* base = (BYTE*)bits + (size_t)y * stride + (size_t)x * 4;
    DWORD* first = (DWORD*)base;
    for (int xx = 0; xx < w; ++xx) first[xx] = pm;
    for (int yy = 1; yy < h; ++yy)
        memcpy(base + (size_t)yy * stride, base, (size_t)w * 4);
}

// 圆角矩形路径（角块与整体绘制共用同一条几何，保证形状完全一致）
static void AddRoundRectPath(Gdiplus::GraphicsPath& path, float x, float y,
                             float w, float h, float rad) {
    float d = rad * 2.0f;
    if (d > w) d = w;
    if (d > h) d = h;
    if (d < 1.0f) d = 1.0f;
    path.StartFigure();
    path.AddArc(x, y, d, d, 180.0f, 90.0f);
    path.AddArc(x + w - d, y, d, d, 270.0f, 90.0f);
    path.AddArc(x + w - d, y + h - d, d, d, 0.0f, 90.0f);
    path.AddArc(x, y + h - d, d, d, 90.0f, 90.0f);
    path.CloseFigure();
}

// 4 个圆角的预渲染角块（配色/半径不变时一直复用，只在换主题时重建一次）
struct CornerTiles {
    bool     valid = false;
    int      radius = 0;
    COLORREF bg = 0, border = 0;
    int      bgAlpha = 0, borderAlpha = 0;
    int      size = 0;              // 每块边长
    std::vector<DWORD> px[4];       // 左上 / 右上 / 左下 / 右下
};
static CornerTiles g_cornerTiles;

static void BuildCornerTiles(int radius, COLORREF bg, int bgAlpha,
                            COLORREF border, int borderAlpha) {
    if (radius < 2) radius = 2;
    if (g_cornerTiles.valid && g_cornerTiles.radius == radius &&
        g_cornerTiles.bg == bg && g_cornerTiles.bgAlpha == bgAlpha &&
        g_cornerTiles.border == border && g_cornerTiles.borderAlpha == borderAlpha)
        return;

    const int R = radius;
    const int S = 3 * R + 2; // 临时画布：两个圆角 + 中间直边都放得下
    const int T = R + 1;     // 每块角块边长（含抗锯齿边缘）
    if (T > S) return;

    HDC screen = GetDC(NULL);
    HDC dc = CreateCompatibleDC(screen);
    ReleaseDC(NULL, screen);
    if (!dc) return;
    BITMAPINFO bi;
    ZeroMemory(&bi, sizeof(bi));
    bi.bmiHeader.biSize        = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth       = S;
    bi.bmiHeader.biHeight      = -S;
    bi.bmiHeader.biPlanes      = 1;
    bi.bmiHeader.biBitCount    = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    void* bits = NULL;
    HBITMAP bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, NULL, 0);
    if (!bmp) {
        DeleteDC(dc);
        return;
    }
    HBITMAP oldBmp = (HBITMAP)SelectObject(dc, bmp);
    memset(bits, 0, (size_t)S * S * 4);
    {
        // 画一次"和大卡片几何完全一致"的圆角矩形，再抠出四个角
        Gdiplus::Bitmap gb(S, S, S * 4, PixelFormat32bppPARGB, (BYTE*)bits);
        Gdiplus::Graphics g(&gb);
        g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
        g.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHalf);
        Gdiplus::GraphicsPath path;
        AddRoundRectPath(path, 0.5f, 0.5f, (float)S - 1.0f, (float)S - 1.0f, (float)R);
        Gdiplus::SolidBrush bgBrush(Gdiplus::Color((BYTE)bgAlpha, GetRValue(bg),
                                                   GetGValue(bg), GetBValue(bg)));
        g.FillPath(&bgBrush, &path);
        Gdiplus::Pen pen(Gdiplus::Color((BYTE)borderAlpha, GetRValue(border),
                                        GetGValue(border), GetBValue(border)), 1.0f);
        g.DrawPath(&pen, &path);
    }
    g_cornerTiles.size = T;
    for (int c = 0; c < 4; ++c) {
        int sx = (c == 1 || c == 3) ? S - T : 0;
        int sy = (c == 2 || c == 3) ? S - T : 0;
        g_cornerTiles.px[c].assign((size_t)T * T, 0);
        for (int y = 0; y < T; ++y)
            memcpy(&g_cornerTiles.px[c][(size_t)y * T],
                   (BYTE*)bits + (size_t)(sy + y) * S * 4 + (size_t)sx * 4,
                   (size_t)T * 4);
    }
    SelectObject(dc, oldBmp);
    DeleteObject(bmp);
    DeleteDC(dc);

    g_cornerTiles.radius      = radius;
    g_cornerTiles.bg          = bg;
    g_cornerTiles.bgAlpha     = bgAlpha;
    g_cornerTiles.border      = border;
    g_cornerTiles.borderAlpha = borderAlpha;
    g_cornerTiles.valid       = true;
}

// 分配（必要时扩容）32 位 DIB 画布。只增不减：覆盖动画每帧尺寸都在变，
// 每帧重建位图会很浪费。
static void EnsureSurface(ReminderInst* r, int needW, int needH) {
    if (needW < 1) needW = 1;
    if (needH < 1) needH = 1;
    if (r->memDC && r->surfW >= needW && r->surfH >= needH) return;
    if (r->memDC) {
        if (r->oldDib) SelectObject(r->memDC, r->oldDib);
        if (r->dib) DeleteObject(r->dib);
        DeleteDC(r->memDC);
        r->memDC = NULL; r->dib = NULL; r->oldDib = NULL; r->bits = NULL;
    }
    int w = (needW > r->surfW) ? needW : r->surfW;
    int h = (needH > r->surfH) ? needH : r->surfH;
    if (w < 1) w = 1;
    if (h < 1) h = 1;
    HDC screen = GetDC(NULL);
    r->memDC = CreateCompatibleDC(screen);
    ReleaseDC(NULL, screen);
    if (!r->memDC) {
        if (!r->surfaceFailLogged) {
            r->surfaceFailLogged = true;
            LOGE(L"CreateCompatibleDC 失败，提醒将无法绘制");
        }
        return;
    }
    BITMAPINFO bi;
    ZeroMemory(&bi, sizeof(bi));
    bi.bmiHeader.biSize        = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth       = w;
    bi.bmiHeader.biHeight      = -h; // 负数=自上而下，与 GDI+ 坐标一致
    bi.bmiHeader.biPlanes      = 1;
    bi.bmiHeader.biBitCount    = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    void* bits = NULL;
    r->dib = CreateDIBSection(r->memDC, &bi, DIB_RGB_COLORS, &bits, NULL, 0);
    if (!r->dib) {
        if (!r->surfaceFailLogged) {
            r->surfaceFailLogged = true;
            LOGE(L"CreateDIBSection 失败（%dx%d），提醒将无法绘制", w, h);
        }
        DeleteDC(r->memDC);
        r->memDC = NULL;
        return;
    }
    r->bits  = bits;
    r->oldDib = (HBITMAP)SelectObject(r->memDC, r->dib);
    r->surfW = w;
    r->surfH = h;
    r->dirty = true;
}

// 把卡片画进 DIB：抗锯齿圆角背景 + 描边 + 程序图标 + 文本
static void RenderReminderContent(ReminderInst* r) {
    if (!r || !r->bits || r->w < 1 || r->h < 1) return;
    const int W = r->w, H = r->h;
    const int stride = r->surfW * 4;
    RemTheme th = ReminderColors();

    int radius = (r->radius > 0) ? r->radius : Sx(16);
    int maxR = (W < H ? W : H) / 2;
    if (radius > maxR) radius = maxR;
    if (radius < 2) radius = 2;

    // ---- 背景：整块纯色 + 4 条直边 + 4 个预渲染角块（见本节开头的性能说明）
    FillPixels(r->bits, stride, 0, 0, W, H, PremulColor(th.bg, th.bgAlpha));
    const DWORD pmBorder = PremulColor(th.border, th.borderAlpha);
    FillPixels(r->bits, stride, radius, 0, W - 2 * radius, 1, pmBorder);
    FillPixels(r->bits, stride, radius, H - 1, W - 2 * radius, 1, pmBorder);
    FillPixels(r->bits, stride, 0, radius, 1, H - 2 * radius, pmBorder);
    FillPixels(r->bits, stride, W - 1, radius, 1, H - 2 * radius, pmBorder);

    BuildCornerTiles(radius, th.bg, th.bgAlpha, th.border, th.borderAlpha);
    const int T = g_cornerTiles.size;
    if (g_cornerTiles.valid && T <= W && T <= H) {
        for (int c = 0; c < 4; ++c) {
            int dx = (c == 1 || c == 3) ? W - T : 0;
            int dy = (c == 2 || c == 3) ? H - T : 0;
            const DWORD* src = g_cornerTiles.px[c].data();
            for (int y = 0; y < T; ++y)
                memcpy((BYTE*)r->bits + (size_t)(dy + y) * stride + (size_t)dx * 4,
                       src + (size_t)y * T, (size_t)T * 4);
        }
    }

    // ---- 文字与图标：面积小，交给 GDI+
    // 文本布局仍用 GDI 量宽度（沿用原有的截断/居中规则），只是画的时候交给 GDI+
    HFONT f = r->font ? r->font : (HFONT)GetStockObject(DEFAULT_GUI_FONT);
    HFONT oldFont = (HFONT)SelectObject(r->memDC, f);

    int iconSize  = Sx(18);
    int iconLeft  = Sx(14);
    int iconRight = Sx(14);
    bool hasIcon  = (r->iconBmp != NULL);
    if (hasIcon) iconRight += iconSize + Sx(10);
    int right = W - Sx(14);
    if (right < iconRight) right = iconRight;

    SIZE tsz = { 0, 0 };
    GetTextExtentPoint32W(r->memDC, r->text.c_str(), (int)r->text.size(), &tsz);
    std::wstring disp;
    int textLeft = iconRight;
    if (tsz.cx <= right - iconRight) {
        // 整段放得下：图标+文字作为一组居中摆放，避免短软件名时右侧大片空白
        int gap = hasIcon ? Sx(10) : 0;
        int groupW = (hasIcon ? iconSize : 0) + gap + tsz.cx;
        int groupLeft = (W - groupW) / 2;
        if (groupLeft < Sx(10)) groupLeft = Sx(10);
        if (hasIcon) iconLeft = groupLeft;
        textLeft = groupLeft + (hasIcon ? iconSize + gap : 0);
        if (textLeft < iconRight) textLeft = iconRight;
        disp = r->text;
    } else {
        // 放不下时：省略的是软件名“后面的部分”，完整保留“正在启动”等固定文案，
        // 输出形如“名字开头...正在启动，请稍候”。
        disp = FitMiddleText(r->text, r->app, r->memDC, f, right - iconRight);
    }
    SelectObject(r->memDC, oldFont);
    if (!hasIcon && disp.empty()) {
        r->dirty = false;
        return;
    }

    // GDI+ 字体由同一个 LOGFONT 生成（字号/字形与 GDI 一致），缓存起来避免每帧重建。
    // 必须在把 DIB 从 DC 里撤出之前创建：Font(HDC, LOGFONT) 要用 DC 的 DPI 信息。
    if (!r->gpFont && !disp.empty()) {
        LOGFONTW lf;
        ZeroMemory(&lf, sizeof(lf));
        if (GetObjectW(f, sizeof(lf), &lf) == 0) lf.lfHeight = -Sx(12);
        Gdiplus::Font* pf = new Gdiplus::Font(r->memDC, &lf);
        if (pf->GetLastStatus() == Gdiplus::Ok) r->gpFont = pf;
        else delete pf;
    }

    // GDI 与 GDI+ 不要同时持有同一块 DIB：画之前把位图从 DC 里撤出，画完再选回去。
    // （两者同时引用同一块内存时，个别驱动上可能出现花屏/撕裂。）
    if (r->dib) SelectObject(r->memDC, r->oldDib);
    {
    Gdiplus::Bitmap gbmp(W, H, stride, PixelFormat32bppPARGB, (BYTE*)r->bits);
    Gdiplus::Graphics g(&gbmp);
    g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    g.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHalf);
    g.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
    g.SetTextRenderingHint(Gdiplus::TextRenderingHintAntiAliasGridFit);

    // 视觉引导动画进度：0 = 普通小窗；1 = 已经盖住目标窗口。
    // 图标从"左侧原始位置/原始大小"过渡到"整块中央、放大到 kCoverIconGrow%"，
    // 文字同步淡出。进度用的是与小窗宽高完全相同的缓动值，所以始终同步。
    double ct = r->coverT;
    if (ct < 0.0) ct = 0.0;
    if (ct > 1.0) ct = 1.0;

    if (hasIcon) {
        int baseSize  = iconSize;
        int baseLeft  = iconLeft;
        int baseTop   = (H - baseSize) / 2;
        double grow   = 1.0 + ((double)kCoverIconGrow / 100.0 - 1.0) * ct;
        int sz = (int)(baseSize * grow + 0.5);
        int cap = H / 4; // 目标窗口很扁/很矮时别把图标放得过大
        if (cap > baseSize && sz > cap) sz = cap;
        if (sz < 1) sz = 1;
        double cx = baseLeft + baseSize / 2.0;
        double cy = baseTop + baseSize / 2.0;
        int tx = (int)(cx + (W / 2.0 - cx) * ct + 0.5);
        int ty = (int)(cy + (H / 2.0 - cy) * ct + 0.5);
        Gdiplus::Rect dst(tx - sz / 2, ty - sz / 2, sz, sz);
        g.DrawImage(r->iconBmp, dst, 0, 0, (INT)r->iconBmp->GetWidth(),
                    (INT)r->iconBmp->GetHeight(), Gdiplus::UnitPixel);
    }
    if (!disp.empty() && ct < 1.0) {
        if (r->gpFont) {
            // GenericTypographic：去掉默认格式自带的那圈内边距，位置才好算准
            const Gdiplus::StringFormat* fmt = Gdiplus::StringFormat::GenericTypographic();
            int textA = (int)(255.0 * (1.0 - ct) + 0.5); // 文字随进度淡出
            if (textA > 0) {
                Gdiplus::SolidBrush tb(Gdiplus::Color((BYTE)textA, GetRValue(th.text),
                                                      GetGValue(th.text), GetBValue(th.text)));
                Gdiplus::REAL lh = r->gpFont->GetHeight(&g);
                Gdiplus::REAL ty = ((Gdiplus::REAL)H - lh) / 2.0f;
                g.DrawString(disp.c_str(), (INT)disp.size(), r->gpFont,
                             Gdiplus::PointF((Gdiplus::REAL)textLeft, ty), fmt, &tb);
            }
        }
    }
    } // gbmp / g 在这里析构：此后 GDI+ 不再持有这块 DIB
    if (r->dib) r->oldDib = (HBITMAP)SelectObject(r->memDC, r->dib);
    r->dirty = false;
}

// 把 DIB 按当前矩形与整体不透明度送上屏幕（逐像素 alpha）
static void PresentReminder(ReminderInst* r) {    if (!r || !r->hwnd || !r->memDC) return;
    if (r->dirty) RenderReminderContent(r);
    HDC screen = GetDC(NULL);
    if (!screen) return;
    POINT dst = { r->x, r->y };
    SIZE  sz  = { r->w, r->h };
    POINT src = { 0, 0 };
    int a = r->alpha;
    if (a < 0) a = 0;
    if (a > 255) a = 255;
    BLENDFUNCTION bf;
    bf.BlendOp             = AC_SRC_OVER;
    bf.BlendFlags          = 0;
    bf.SourceConstantAlpha = (BYTE)a;
    bf.AlphaFormat         = AC_SRC_ALPHA;
    BOOL ok = UpdateLayeredWindow(r->hwnd, screen, &dst, &sz, r->memDC, &src, 0, &bf, ULW_ALPHA);
    if (!ok && !r->presentFailLogged) {
        r->presentFailLogged = true;
        LOGW(L"UpdateLayeredWindow 失败：%dx%d @(%d,%d) alpha=%d GetLastError=%lu",
             r->w, r->h, r->x, r->y, a, (unsigned long)GetLastError());
    }
    ReleaseDC(NULL, screen);
}

// 缓动：末尾带轻微回弹（弹出动画用；back 越大过冲越明显）
static double EaseOutBack(double t, double back) {
    double u = t - 1.0;
    return 1.0 + (back + 1.0) * u * u * u + back * u * u;
}

// 缓动：平滑进出、不回弹（覆盖动画用）
static double EaseInOutCubic(double t) {
    if (t < 0.5) return 4.0 * t * t * t;
    double u = -2.0 * t + 2.0;
    return 1.0 - (u * u * u) / 2.0;
}

// 登记覆盖层窗口类（类已存在时会被系统忽略）
static void RegisterReminderClass() {
    WNDCLASSEXW wc;
    ZeroMemory(&wc, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = ReminderProc;
    wc.hInstance = g_hInst;
    wc.hCursor = LoadCursorW(NULL, IDC_ARROW);
    wc.lpszClassName = kReminderClass;
    RegisterClassExW(&wc);
}

// ---------------------------------------------------------------- 动画时钟
// 为什么不再用 SetTimer：普通定时器受系统时钟粒度（约 15.6ms）和"定时器合并"（timer
// coalescing）影响，即使把 uToleranceDelay 设为 0，请求 16ms 实测也只有 ~22~31ms 一跳
// （也就是 30~45 帧）。这里改用 Win10 1803+ 官方推荐的高精度可等待定时器
// （CREATE_WAITABLE_TIMER_HIGH_RESOLUTION），直接在主线程消息循环里等它，按 16ms 推进动画。

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif

static bool g_animTimerHiRes = false;  // 是否成功拿到高精度可等待定时器
static bool g_animHiResDisabled = false; // 高精度定时器设置失败过：本会话不再尝试
static bool g_remHiRes = false;         // 是否已把系统时钟精度提到 1ms

// 系统时钟精度只在"真的在放动画、且退回的是普通定时器"时提高；
// 稳定/等待阶段不提高、动画结束立刻恢复，避免无谓唤醒费电。
static void ReminderHiResSet(bool on) {
    if (on == g_remHiRes) return;
    g_remHiRes = on;
    if (on) timeBeginPeriod(1); else timeEndPeriod(1);
}

void AnimClockInit() {
    if (g_animTimer) return;
    if (!g_animHiResDisabled) {
        g_animTimer = CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                             TIMER_ALL_ACCESS);
        g_animTimerHiRes = (g_animTimer != NULL);
    }
    if (!g_animTimer) {
        g_animTimer = CreateWaitableTimerW(NULL, FALSE, NULL); // 老系统/高精度不可用时退回普通定时器
        g_animTimerHiRes = false;
    }
}

// 现在需要多快的时钟：有弹出/覆盖/渐隐动画就 16ms，否则 100ms 足够
// （稳定/等待阶段只是每隔一两百毫秒轮询一次目标窗口）。
static int DesiredClockPeriod() {
    for (size_t i = 0; i < g_rems.size(); ++i) {
        int p = g_rems[i]->phase;
        if (p == kRemPhasePopIn || p == kRemPhaseCover || p == kRemPhaseFade) return kRemTimerMs;
    }
    return kRemIdleTickMs;
}

// 武装时钟。幂等：周期没变就不重设（SetWaitableTimer 的 due=0 会立刻触发，
// 每帧都重设会让消息循环空转）。
static void AnimClockArm() {
    AnimClockInit();
    int period = DesiredClockPeriod();
    bool reactivate = (InterlockedExchange(&g_animActive, 1) == 0);
    if (reactivate || period != g_animPeriodMs)
        LOGD(L"动画时钟武装：周期 %dms", period);
    if (g_animTimer && (reactivate || period != g_animPeriodMs)) {
        LARGE_INTEGER due;
        due.QuadPart = 0; // 立即触发，之后每 period 毫秒一次
        if (!SetWaitableTimer(g_animTimer, &due, period, NULL, NULL, FALSE)) {
            // 个别系统上高精度可等待定时器创建成功却无法设置：退回普通定时器，
            // 再不行就完全交给消息循环的超时兜底，避免提醒永远停在 alpha=0 不可见。
            LOGW(L"SetWaitableTimer 失败（高精度=%d），改用普通定时器",
                 g_animTimerHiRes ? 1 : 0);
            CancelWaitableTimer(g_animTimer);
            CloseHandle(g_animTimer);
            g_animTimer = NULL;
            g_animTimerHiRes = false;
            g_animHiResDisabled = true;
            g_animTimer = CreateWaitableTimerW(NULL, FALSE, NULL);
            if (g_animTimer) {
                LARGE_INTEGER due2;
                due2.QuadPart = 0;
                if (!SetWaitableTimer(g_animTimer, &due2, period, NULL, NULL, FALSE)) {
                    LOGW(L"普通可等待定时器也设置失败，改用消息循环超时");
                    CloseHandle(g_animTimer);
                    g_animTimer = NULL;
                }
            } else {
                LOGW(L"创建普通可等待定时器失败，改用消息循环超时");
            }
        }
    }
    g_animPeriodMs = period; // 没有可等待定时器时，消息循环的兜底超时也按这个周期
    // 高精度定时器自带精度，不需要提系统精度；只有退回普通定时器且正在放动画时才提
    ReminderHiResSet(!g_animTimerHiRes && period == kRemTimerMs);
}

// 没有提醒要动了就撤掉时钟，彻底安静下来
static void AnimClockDisarm() {
    LOGD(L"动画时钟停止（没有提醒需要动画）");
    InterlockedExchange(&g_animActive, 0);
    g_animPeriodMs = 0;
    ReminderHiResSet(false);
    if (g_animTimer) CancelWaitableTimer(g_animTimer);
}

// 推进所有在显示的提醒一帧。窗口可能在动画里被销毁，所以先取句柄快照、
// 每次再用 GWLP_USERDATA 换取（此刻仍有效的）实例指针。
void ReminderTickAll() {
    if (g_rems.empty()) return;
    std::vector<HWND> wins;
    wins.reserve(g_rems.size());
    for (size_t i = 0; i < g_rems.size(); ++i) wins.push_back(g_rems[i]->hwnd);
    for (size_t i = 0; i < wins.size(); ++i) {
        HWND h = wins[i];
        if (!h || !IsWindow(h)) continue;
        ReminderInst* r = (ReminderInst*)GetWindowLongPtrW(h, GWLP_USERDATA);
        if (r) ReminderTimerTick(r);
    }
    // 阶段可能刚变过（动画结束 / 进入等待）：按需在 16ms 与 100ms 之间切换时钟频率。
    // 周期没变时 AnimClockArm 是空操作；提醒全都消失时 RemoveReminder 已撤掉时钟。
    if (!g_rems.empty()) AnimClockArm();
}

// 创建一条覆盖层提醒（独立窗口），挂入 g_rems 后返回
static ReminderInst* CreateReminder() {    RegisterReminderClass();
    HWND hwnd = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE |
                                WS_EX_LAYERED | WS_EX_TRANSPARENT,
                                kReminderClass, L"", WS_POPUP,
                                0, 0, OverlayW(), OverlayH(), NULL, NULL, g_hInst, NULL);
    if (!hwnd) {
        LOGE(L"创建提醒窗口失败，GetLastError=%lu", (unsigned long)GetLastError());
        return NULL;
    }
    // 不再用 SetWindowRgn 切圆角：区域裁剪是二值的，角上一定有锯齿。
    // 圆角与描边由逐像素 alpha 的自绘内容给出（见 RenderReminderContent）。
    ReminderInst* r = new ReminderInst();
    r->hwnd = hwnd;
    r->radius = Sx(16);
    NONCLIENTMETRICSW ncm;
    ncm.cbSize = sizeof(ncm);
    SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof(ncm), &ncm, 0);
    r->font = CreateFontIndirectW(&ncm.lfMessageFont);
    SetWindowLongPtrW(hwnd, GWLP_USERDATA, (LONG_PTR)r);
    g_rems.push_back(r);
    return r;
}

// 释放一条提醒：从列表移除并回收绘制资源（在窗口 WM_NCDESTROY 里调用）
static void RemoveReminder(ReminderInst* r) {
    if (!r) return;
    for (size_t i = 0; i < g_rems.size(); ++i) {
        if (g_rems[i] == r) { g_rems.erase(g_rems.begin() + i); break; }
    }
    if (r->gpFont) delete r->gpFont;
    if (r->memDC) {
        if (r->oldDib) SelectObject(r->memDC, r->oldDib);
        if (r->dib) DeleteObject(r->dib);
        DeleteDC(r->memDC);
    }
    if (r->iconBmp) delete r->iconBmp;
    if (r->icon) DestroyIcon(r->icon);
    if (r->font) DeleteObject(r->font);
    if (g_rems.empty()) AnimClockDisarm(); // 最后一条也消失了：停掉动画时钟
    delete r;
}

// 系统明暗变化时，让所有在显示的提醒按新配色重绘
void RefreshReminderTheme() {
    LOGD(L"提醒配色刷新，共 %lu 条", (unsigned long)g_rems.size());
    g_cornerTiles.valid = false; // 配色变了，角块缓存作废
    for (auto* r : g_rems) {
        if (!r || !r->hwnd) continue;
        r->dirty = true;
        PresentReminder(r);
    }
}

static LRESULT CALLBACK ReminderProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    ReminderInst* r = (ReminderInst*)GetWindowLongPtrW(hwnd, GWLP_USERDATA);
    switch (msg) {
    case WM_NCHITTEST:
        return HTTRANSPARENT; // 点击穿透，只作通知
    case WM_ERASEBKGND:
        return 1; // 内容全部由 UpdateLayeredWindow 提供，擦背景只会闪
    case WM_NCDESTROY:
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
        RemoveReminder(r); // 窗口销毁时回收本条实例（此后不再访问 r / hwnd）
        return 0;
    case WM_PAINT: { // 分层窗口不靠 WM_PAINT 出内容，这里只是把无效区标记为已处理
        PAINTSTRUCT ps;
        BeginPaint(hwnd, &ps);
        EndPaint(hwnd, &ps);
        return 0;
    }
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// 进入渐隐阶段
static void StartReminderFade(ReminderInst* r, int ms) {
    LOGD(L"提醒进入渐隐：%ls (%dms)", r->key.c_str(), ms > 0 ? ms : kFadeMs);
    r->phase = kRemPhaseFade;
    r->phaseTick = GetTickCount64();
    r->fadeMs = ms > 0 ? ms : kFadeMs;
}

// 关闭"拦截到重复启动时同时弹出提醒"时，把这次重复启动连带的软件提醒卡片收掉
// （不然首实例弹出的卡片会留在屏幕上，看起来开关无效）。
void DismissRemindersForApp(const std::wstring& exePathLower, const std::wstring& exeNameLower) {
    for (size_t i = 0; i < g_rems.size(); ++i) {
        ReminderInst* r = g_rems[i];
        if (!r) continue;
        bool match = (!exePathLower.empty() && (r->key == exePathLower || r->exePath == exePathLower)) ||
                     (!exeNameLower.empty() && r->exeName == exeNameLower);
        if (match && r->phase != kRemPhaseFade && r->phase != kRemPhaseCover)
            StartReminderFade(r, kFadeMs);
    }
}

// 进入"移动到目标窗口并覆盖"阶段
static void StartReminderCover(ReminderInst* r, HWND target, const RECT& wr) {
    LOGD(L"提醒进入覆盖动画：%ls -> (%ld,%ld)-(%ld,%ld)", r->key.c_str(),
         wr.left, wr.top, wr.right, wr.bottom);
    r->phase = kRemPhaseCover;
    r->phaseTick = GetTickCount64();
    r->coverFrom.left = r->x;  r->coverFrom.top = r->y;
    r->coverFrom.right = r->x + r->w; r->coverFrom.bottom = r->y + r->h;
    r->coverTo = wr;
    r->targetWnd = target;
    r->anchoredToWnd = true;
    r->coverDone = true; // 引导动画已经播过，之后超时消失就不必再等目标窗口了
    // 目标窗口本身也可能是置顶（全屏课堂软件常见）：把提醒重新提到置顶层，
    // 否则覆盖动画会在目标窗口后面播放，看起来像“没有反应”。
    SetWindowPos(r->hwnd, HWND_TOPMOST, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    // 目标尺寸可能很大，先把画布按目标大小备好，动画过程中就不必反复重建位图
    EnsureSurface(r, wr.right - wr.left, wr.bottom - wr.top);
}

// 每 16ms 一次：推进弹出/覆盖/渐隐动画，并（按需）轮询目标窗口
static void ReminderTimerTick(ReminderInst* r) {
    if (!r || !r->hwnd) return;
    ULONGLONG now = GetTickCount64();
    ++r->tickCount;

    if (r->phase == kRemPhasePopIn) {
        // ② 弹出：位移走"回弹"曲线，渐显走更短的时长（渐显比位移先完成）
        double t = (double)(now - r->phaseTick) / (double)kPopMs;
        if (t > 1.0) t = 1.0;
        double e = EaseOutBack(t, kPopBack / 100.0);
        r->y = (int)(r->popY0 + (r->popY1 - r->popY0) * e + (e >= 0 ? 0.5 : -0.5));
        double ft = (double)(now - r->phaseTick) / (double)kPopFadeMs;
        if (ft > 1.0) ft = 1.0;
        r->alpha = (int)(r->baseAlpha * ft + 0.5);
        if (t >= 1.0) {
            r->y = r->popY1;
            r->alpha = r->baseAlpha;
            r->phase = kRemPhaseSteady;
            r->phaseTick = now;
            // 补播的引导动画：弹出结束后立刻接着去覆盖目标窗口
            if (r->pendingCover) {
                r->pendingCover = false;
                RECT tw = { 0, 0, 0, 0 };
                HWND hw = r->targetWnd;
                if (!hw || !GetTargetWindowRect(hw, tw)) {
                    hw = NULL;
                    if (!FindVisibleMainWindow(r->targetPid, tw, &hw))
                        FindWindowByExeName(r->exeName, r->exePath, tw, &hw);
                }
                if (hw) StartReminderCover(r, hw, tw);
            }
        }
        PresentReminder(r);
        return;
    }

    if (r->phase == kRemPhaseSteady) {
        // 按时间轮询（与时钟频率无关）：稳定阶段本来就不需要 60fps
        if (now - r->lastPollTick < (ULONGLONG)kRemPollMs) return;
        r->lastPollTick = now;
        RECT wr;
        HWND hw = NULL;
        bool hasWnd = FindVisibleMainWindow(r->targetPid, wr, &hw);
        // 目标进程是“启动即退出的存根”、或可见窗口属于同名另一个进程（浏览器/CEF 常见）时，
        // 按 exe 名兜底查找。每秒最多一次（要遍历进程，比较贵）。
        if (!hasWnd && now - r->lastExeScan >= (ULONGLONG)kRemExeScanMs) {
            r->lastExeScan = now;
            hasWnd = FindWindowByExeName(r->exeName, r->exePath, wr, &hw);
            if (!hasWnd) hasWnd = FindUwpFrameForPid(r->targetPid, wr, &hw);
        }
        // 第②级定位：没拿到点击位置时，主窗口一出现就贴到窗口上沿
        // （开启"覆盖目标窗口"时不在这里贴，交给下面的覆盖动画一次到位，避免动画起点错位）
        EnterCriticalSection(&g_settingsLock);
        bool cover = g_settings.coverWindow;
        bool follow = g_settings.reminderFollow;
        LeaveCriticalSection(&g_settingsLock);
        // 覆盖动画不生效时，这条诊断能看出是没找到窗口、进程已退出，还是设置没读到
        if (now - r->lastDiag >= 1000) {
            r->lastDiag = now;
            LOGD(L"提醒诊断：pid=%lu 进程存活=%d 找到窗口=%d cover=%d 已等 %lums exe=%ls",
                 (unsigned long)r->targetPid, TargetProcessExited(r->targetPid) ? 0 : 1,
                 hasWnd ? 1 : 0, cover ? 1 : 0, (unsigned long)(now - r->shownTick),
                 r->exeName.empty() ? L"（未知）" : r->exeName.c_str());
            if (!hasWnd) {
                LogTargetWindows(r->targetPid);
                LogForegroundWindow();
            }
        }
        // 设置里关闭"提示框跟随点击位置"后停用动态定位，固定底部中央不动
        if (follow && hasWnd && !cover && !r->anchoredToClick && !r->anchoredToWnd) {
            POINT a = { (wr.left + wr.right) / 2, wr.top };
            bool below = false;
            RECT rc = ComputeReminderRect(a, r->w, r->h, below);
            r->x = rc.left;
            r->y = rc.top;
            r->anchoredToWnd = true;
            PresentReminder(r);
        }
        if (hasWnd) {
            if (cover) {
                // ④ 目标窗口已经显示：移动到窗口位置并放大到窗口大小，覆盖其上
                StartReminderCover(r, hw, wr);
                return;
            }
            StartReminderFade(r, kFadeMs); // 窗口已出现，提醒没用了
        } else if (now - r->shownTick >= r->timeoutMs || TargetProcessExited(r->targetPid)) {
            StartReminderFade(r, kFadeMs); // 超时或进程已退出
        }
        return;
    }

    if (r->phase == kRemPhaseCover) {
        if (r->tickCount % kCoverStepTicks != 0) return;
        // 每帧重新取一次目标窗口矩形：窗口在这期间被拖动/缩放时，提醒不会停在旧位置上
        RECT tw;
        if (GetTargetWindowRect(r->targetWnd, tw)) r->coverTo = tw;
        double t = (double)(now - r->phaseTick) / (double)kCoverMs;
        if (t > 1.0) t = 1.0;
        double e = EaseInOutCubic(t); // 平滑进出、不回弹
        const RECT& a = r->coverFrom;
        const RECT& b = r->coverTo;
        int nx = (int)(a.left   + (b.left   - a.left)   * e + 0.5);
        int ny = (int)(a.top    + (b.top    - a.top)    * e + 0.5);
        int nw = (int)((a.right  - a.left) + ((b.right  - b.left) - (a.right - a.left)) * e + 0.5);
        int nh = (int)((a.bottom - a.top)  + ((b.bottom - b.top)  - (a.bottom - a.top))  * e + 0.5);
        if (nw < 1) nw = 1;
        if (nh < 1) nh = 1;
        r->x = nx;
        r->y = ny;
        if (nw != r->w || nh != r->h) {
            r->w = nw;
            r->h = nh;
            EnsureSurface(r, nw, nh);
            r->dirty = true;
        }
        // 图标/文字动画跟着同一条缓动曲线走（与小窗宽高变化完全同步）
        if (e != r->coverT) {
            r->coverT = e;
            r->dirty = true;
        }
        // 圆角半径保持恒定：一方面放大过程中尺度变化已经很明显，另一方面角块缓存
        // 是按下半径缓存的，半径每帧都变会导致每帧重建角块（得不偿失）。
        if (t >= 1.0) {
            r->x = b.left;
            r->y = b.top;
            StartReminderFade(r, kCoverFadeMs); // 到位后直接渐隐消失
        }
        PresentReminder(r);
        return;
    }

    if (r->phase == kRemPhaseFade) {
        double t = (double)(now - r->phaseTick) / (double)r->fadeMs;
        if (t > 1.0) t = 1.0;
        r->alpha = (int)(r->baseAlpha * (1.0 - t) + 0.5);
        if (t >= 1.0) {
            r->alpha = 0;
            PresentReminder(r);
            // 还欠着"视觉引导动画"没播（目标窗口迟迟没出现）：先不销毁，
            // 隐形地继续等目标窗口，窗口一出现就补播这段动画。
            // 等待总时长以第一次进入等待时算起（waitUntil 只在此处设置一次），
            // 免得"窗口一闪而过"导致反复等下去。
            EnterCriticalSection(&g_settingsLock);
            bool wantCover = g_settings.coverWindow;
            LeaveCriticalSection(&g_settingsLock);
            if (wantCover && !r->coverDone) {
                if (r->waitUntil == 0) {
                    r->waitUntil = now + kCoverWaitMs;
                    // 记住隐藏前的位置与弹出方向：补播动画要从原位置原地弹出，
                    // 不能改用目标窗口的位置（否则看起来就是"错位"）
                    r->restoreX = r->x;
                    r->restoreY = r->y;
                    r->restoreFromBelow = r->popFromBelow;
                }
                if (now < r->waitUntil) {
                    r->phase = kRemPhaseWait;
                    r->phaseTick = now;
                    r->tickCount = 0;
                    r->lastPollTick = 0; // 进入等待后立刻轮询一次
                    r->lastExeScan = 0;
                    return;
                }
            }
            HWND h = r->hwnd;
            DestroyWindow(h); // WM_NCDESTROY 里 RemoveReminder 回收 r，此后不再访问 r
            return;
        }
        PresentReminder(r);
        return;
    }

    if (r->phase == kRemPhaseWait) {
        // 隐形等待目标窗口：一出现就从"隐藏前的原位置"重新弹出，然后接着播覆盖动画
        if (now - r->lastPollTick < (ULONGLONG)kRemWaitPollMs) return;
        r->lastPollTick = now;
        RECT wr;
        HWND hw = NULL;
        bool hasWnd = FindVisibleMainWindow(r->targetPid, wr, &hw);
        if (!hasWnd && now - r->lastExeScan >= (ULONGLONG)kRemExeScanMs) {
            // 目标进程已退出（存根）时按 exe 找：这条路径要遍历进程，降频到 1 秒一次
            r->lastExeScan = now;
            hasWnd = FindWindowByExeName(r->exeName, r->exePath, wr, &hw);
            if (!hasWnd) hasWnd = FindUwpFrameForPid(r->targetPid, wr, &hw);
        }
        if (!hasWnd && now - r->lastDiag >= 1000) {
            r->lastDiag = now;
            LOGD(L"提醒等待诊断：pid=%lu 进程存活=%d 仍在等待目标窗口 exe=%ls",
                 (unsigned long)r->targetPid, TargetProcessExited(r->targetPid) ? 0 : 1,
                 r->exeName.empty() ? L"（未知）" : r->exeName.c_str());
            LogTargetWindows(r->targetPid);
            LogForegroundWindow();
        }
        if (hasWnd) {
            r->targetWnd = hw;
            r->coverTo = wr;
            r->pendingCover = true;
            r->w = OverlayW();
            r->h = OverlayH();
            EnsureSurface(r, r->w, r->h);
            r->dirty = true;
            // 原地弹出：终点点就是隐藏前那一帧的位置，位移方向也沿用当时的方向
            r->popFromBelow = r->restoreFromBelow;
            r->popY1 = r->restoreY;
            r->popY0 = r->restoreY + (r->popFromBelow ? Sx(kPopOffset) : -Sx(kPopOffset));
            r->x = r->restoreX;
            r->y = r->popY0;
            r->alpha = 0;
            r->baseAlpha = 255;
            r->phase = kRemPhasePopIn;
            r->phaseTick = now;
            r->shownTick = now;
            r->tickCount = 0;
            PresentReminder(r);
            return;
        }
        if (now >= r->waitUntil) { // 等够时间还没出现：安静收掉
            HWND h = r->hwnd;
            DestroyWindow(h);
        }
        return;
    }
}

// 取程序图标：优先用 PrivateExtractIconsW 直接取一张较大的图标（小窗里缩到 18px 显示、
// 视觉引导动画里要放大到几十像素，用 shell 的 32x32 放大会糊），失败再退回 shell 大图标。
static HICON LoadAppIcon(const std::wstring& path) {
    if (path.empty()) return NULL;
    HMODULE u32 = GetModuleHandleW(L"user32.dll");
    if (u32) {
        typedef UINT (WINAPI *PFN_PrivateExtractIconsW)(LPCWSTR, int, int, int, HICON*, UINT*, UINT, UINT);
        PFN_PrivateExtractIconsW f =
            (PFN_PrivateExtractIconsW)GetProcAddress(u32, "PrivateExtractIconsW");
        if (f) {
            int want = Sx(64);
            if (want < 32) want = 32;
            HICON ic = NULL;
            UINT id = 0;
            if (f(path.c_str(), 0, want, want, &ic, &id, 1, 0) == 1 && ic) return ic;
        }
    }
    SHFILEINFOW sfi;
    ZeroMemory(&sfi, sizeof(sfi));
    if (SHGetFileInfoW(path.c_str(), FILE_ATTRIBUTE_NORMAL, &sfi, sizeof(sfi),
                       SHGFI_ICON | SHGFI_LARGEICON))
        return sfi.hIcon;
    return NULL;
}

// 显示一条覆盖层提醒。每个软件最多只占一条：同一条还没消失时再次启动（连点、反复点）
// 直接忽略，让"最开始那条"继续播完；不同软件各有各的实例，可以同时显示互不影响。
void ShowReminder(DWORD pid, const std::wstring& text, const std::wstring& app,
                  DWORD timeoutMs, const std::wstring& exePath,
                  const std::wstring& exeName) {
    std::wstring key = exePath.empty() ? Lower(app) : Lower(exePath);
    LOGD(L"准备显示提醒：pid=%lu app=%ls exeName=%ls exePath=%ls", (unsigned long)pid,
         app.c_str(), exeName.empty() ? L"（未知）" : exeName.c_str(),
         exePath.empty() ? L"（未知）" : exePath.c_str());
    if (FindReminderByKey(key)) {
        LOGD(L"该软件的提醒仍在显示，忽略重复提醒：%ls", key.c_str());
        return; // 已有该软件的提醒：忽略本次，不重播
    }
    ReminderInst* r = CreateReminder();
    if (!r) return;
    LOGI(L"显示启动提醒：%ls (pid=%lu, %lums)", app.c_str(), (unsigned long)pid,
         (unsigned long)timeoutMs);
    ULONGLONG now = GetTickCount64();
    r->key = key;
    r->targetPid = pid;
    r->text = text;
    r->app = app;
    r->timeoutMs = timeoutMs;
    r->shownTick = now;
    r->tickCount = 0;
    r->anchoredToClick = false;
    r->anchoredToWnd = false;
    r->targetWnd = NULL;
    r->baseAlpha = 255;
    r->fadeMs = kFadeMs;
    r->radius = Sx(16);
    r->w = OverlayW();
    r->h = OverlayH();
    // 目标 exe（小写）：进程"启动即退出"时靠它继续找真程序的窗口。
    // 有全路径就优先按全路径精确匹配，避免误认其他目录里的同名程序。
    r->exeName = Lower(exeName.empty() ? GetFileName(exePath) : exeName);
    r->exePath = Lower(exePath);
    r->lastPollTick = 0;
    r->lastExeScan = 0;
    r->pendingCover = false;
    r->coverDone = false;
    r->waitUntil = 0;
    r->coverT = 0.0;

    // 左侧展示程序的图标：按本次 exe 路径读取
    r->icon = LoadAppIcon(exePath);
    if (r->icon) r->iconBmp = Gdiplus::Bitmap::FromHICON(r->icon);
    r->dirty = true;

    // 落点：开启"提示框跟随点击位置"（默认，作者原版行为）时
    //   ① 用户点击位置上方；③ 兜底为屏幕底部中央（主窗口出现后交给定时器贴到窗口上沿）。
    // 关闭该开关后固定为主显示器工作区底部中央，不再跟随点击/窗口位置移动。
    bool follow;
    EnterCriticalSection(&g_settingsLock);
    follow = g_settings.reminderFollow;
    LeaveCriticalSection(&g_settingsLock);
    POINT anchor;
    bool placedBelow = false;
    if (follow && GetLastClickPoint(anchor, now)) {
        r->anchoredToClick = true; // 第①级定位
    } else {
        MONITORINFO mi;
        mi.cbSize = sizeof(mi);
        HMONITOR mon = MonitorFromPoint({ 0, 0 }, MONITOR_DEFAULTTOPRIMARY);
        if (!mon || !GetMonitorInfoW(mon, &mi)) {
            mi.rcWork.left = 0;
            mi.rcWork.top = 0;
            mi.rcWork.right = GetSystemMetrics(SM_CXSCREEN);
            mi.rcWork.bottom = GetSystemMetrics(SM_CYSCREEN);
        }
        anchor.x = (mi.rcWork.left + mi.rcWork.right) / 2;
        anchor.y = mi.rcWork.bottom - OverlayH() - Sx(60);
    }
    RECT rc = ComputeReminderRect(anchor, r->w, r->h, placedBelow);

    // ② 弹出动画：默认从下往上滑入（起点比终点低 20px），
    //    只有在"点击位置贴着屏幕顶部、提醒被放到锚点下方"时才改成从上往下滑，
    //    否则向上滑会滑出屏幕外。
    EnsureSurface(r, r->w, r->h);
    r->popFromBelow = !placedBelow;
    r->popY1 = rc.top;
    r->popY0 = rc.top + (r->popFromBelow ? Sx(kPopOffset) : -Sx(kPopOffset));
    r->x = rc.left;
    r->y = r->popY0;
    r->alpha = 0;
    r->phase = kRemPhasePopIn;
    r->phaseTick = now;

    // 逐像素 alpha 的窗口：先把第一帧（半透明、alpha=0）送到屏幕上再显示，
    // 避免先显示出一个系统底色的空窗口
    PresentReminder(r);
    ShowWindow(r->hwnd, SW_SHOWNA);
    // 确保处在置顶层（有些全屏程序自己也是置顶窗口）
    SetWindowPos(r->hwnd, HWND_TOPMOST, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    AnimClockArm(); // 交给动画时钟按 ~16ms 推进（弹出/覆盖/渐隐都在里面）
}
