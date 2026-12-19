// common.h - SingleStart 各模块共享的常量、全局状态与函数声明
//
// 模块划分（编译后仍链接成单个 exe）：
//   main.cpp          程序入口、消息循环、启动/清理
//   globals.cpp       全局变量定义
//   util.cpp          字符串 / 路径 / 版本信息等工具函数
//   registry.cpp      注册表读写、设置加载、开机自启、设置读取接口
//   theme.cpp         深色模式、配色、DPI 相关绘制辅助、资源图片
//   errors.cpp        错误日志与启动错误提示
//   tray.cpp          托盘图标 / 气泡 / 托盘窗口 / 鼠标钩子
//   settings_ui.cpp   设置窗口、页面排版、白名单列表、保存与还原
//   about.cpp         关于窗口
//   reminder.cpp      启动提醒覆盖层与动画时钟
//   monitor.cpp       进程监控（轮询 / 窗口事件两种运行模式）
#pragma once

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <commctrl.h>
#include <shellapi.h>
#include <tlhelp32.h>
#include <commdlg.h>   // GetOpenFileNameW（白名单"添加软件"）
#include <winver.h>    // GetFileVersionInfo 系列（读取软件名 FileDescription）
#include <dwmapi.h>    // DWMWA_CLOAKED（覆盖层主窗口检测）/ 系统背景材质
#include <uxtheme.h>   // SetWindowTheme（设置界面深色模式）
#include <vsstyle.h>   // BP_RADIOBUTTON / RBS_*（自绘单选按钮时用系统主题画圆点）
#include <objidl.h>    // GDI+ 需要 IStream
#include <gdiplus.h>   // 覆盖层抗锯齿绘制（圆角、文字、图标）
#include <mmsystem.h>  // timeBeginPeriod：动画期间提高定时器精度，否则 16ms 定时器实际约 31ms
#include <cmath>
#include <cwctype>
#include <map>
#include <string>
#include <vector>

#ifdef _MSC_VER
#pragma comment(lib, "gdiplus")
#pragma comment(lib, "uxtheme")
#endif

// ---------------------------------------------------------------- 常量

static const wchar_t* kMutexName      = L"Local\\SingleStart_SingleInstance";
static const wchar_t* kTrayWndClass   = L"SingleStart_TrayWndClass";
static const wchar_t* kSettingsClass  = L"SingleStart_SettingsWndClass";
static const wchar_t* kPageClass      = L"SingleStart_SettingsPageClass";
static const wchar_t* kAboutClass     = L"SingleStart_AboutWndClass";
static const wchar_t* kSettingsTitle  = L"SingleStart 设置";
static const wchar_t* kRegRoot        = L"Software\\HelaRoro\\SingleStart";
static const wchar_t* kRunKey         = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
static const wchar_t* kRunValueName   = L"SingleStart";
static const wchar_t* kTrayTip        = L"SingleStart";
static const wchar_t* kDefaultTitle   = L"{app}正在启动，请稍候";
static const wchar_t* kDefaultContent = L"无需再打开{app}！";

static const DWORD kDefaultReminderTimeout = 5000; // 启动提醒默认显示时长（毫秒）
static const DWORD kReminderTimeoutMin      = 500;
static const DWORD kReminderTimeoutMax      = 60000;
static const DWORD kClickFreshMs            = 3000; // 钩子记录到的点击在此时限内才视为"本次启动的点击位置"
static const int   kOverlayW  = 360;
static const int   kOverlayH  = 48;
static const wchar_t* kReminderClass = L"SingleStart_ReminderClass";

// 覆盖层动画参数（时间单位毫秒，位移单位逻辑像素）
static const int kRemTimerMs     = 16;  // 有动画时的时钟周期（≈60fps），动画才顺滑
static const int kRemIdleTickMs  = 100; // 没有动画（稳定/等待）时的时钟周期：省电，不必 60fps 空转
static const int kRemPollMs      = 160; // 稳定阶段轮询目标窗口的间隔（按时间算，与时钟周期无关）
static const int kRemWaitPollMs  = 500; // 隐形等待阶段的轮询间隔
static const int kRemExeScanMs   = 1000;// 等待阶段"按 exe 名找窗口"的频率（要遍历进程，降频调用）
static const int kPopMs          = 260; // 弹出位移时长
static const int kPopFadeMs      = 120; // 弹出期间的渐显时长（比渐隐快）
static const int kPopOffset      = 20;  // 弹出起点与终点的位移距离
static const int kPopBack        = 145; // 回弹强度（百分比，145≈7% 过冲，越大回弹越明显）
static const int kFadeMs         = 480; // 渐隐时长（超时/目标进程退出，与原版速度接近）
static const int kCoverMs        = 380; // 移动到目标窗口并放大的时长
static const int kCoverFadeMs    = 260; // 覆盖到位后的渐隐时长
static const int kCoverStepTicks = 1;   // 覆盖动画每帧都出（配合下方的快速绘制，跑满 60fps）
static const int kCoverWaitMs    = 20000; // 提醒超时消失后，仍继续等目标窗口出现的时长
static const int kCoverIconGrow  = 350;   // 视觉引导动画末尾图标放大到百分之多少（350 = 3.5 倍）

// 判定"连点重复启动"的时间窗口（毫秒）：可在设置里调整，默认 2 秒（与 WinUI 版一致）
static const DWORD kDefaultDupWindowMs = 2000;
static const DWORD kDupWindowMin       = 500;
static const DWORD kDupWindowMax       = 10000;
static const DWORD kDefaultPollIntervalMs = 100; // 进程扫描间隔默认值（毫秒），可在设置里调整
static const DWORD kPollIntervalMin = 20;        // 可设置的下限：数值越小越灵敏，但更耗 CPU
static const DWORD kPollIntervalMax = 2000;      // 可设置的上限：数值越大越省 CPU，但可能漏掉短命存根
// 间隔必须足够小，才能捕捉"重复启动后自己很快退出的第二实例"
// （例如 TIM、QQ 自带单实例检测，连点时第二个进程存活不足 150ms，间隔太大时会漏掉）
// 结束被拦截的新进程前的最短等待（毫秒）：等它走完启动初始化。刚创建的进程若在
// 初始化完成前（实测约 30ms 内）就被 TerminateProcess，资源管理器会弹出
// “Windows 无法访问指定设备、路径或文件”的系统错误框；这里留足余量。
static const DWORD kKillGraceMs = 150;

// 运行模式：快速响应（轮询，默认，兼容性最好）或低耗能（窗口事件，空闲时不占 CPU）。
// 低耗能模式依赖系统广播的顶层窗口显示事件，看不到完全不创建窗口的进程。
static const DWORD kRunModePolling = 0;
static const DWORD kRunModeEvent   = 1;

// 日志级别（数值越大越严重）：记录时只写“不低于当前级别”的日志。
// 命令行可用 /log:debug 或 --log=debug 临时覆盖设置里的开关与级别。
static const DWORD kLogLevelDebug   = 0;
static const DWORD kLogLevelInfo    = 1;
static const DWORD kLogLevelWarning = 2;
static const DWORD kLogLevelError   = 3;

#define WM_TRAYICON   (WM_APP + 1)
#define WM_BLOCKED    (WM_APP + 2)  // 监控线程：拦截到一次重复启动
#define WM_REMINDER   (WM_APP + 3)  // 监控线程：检测到软件启动（无论是否拦截），显示覆盖层提醒
#define WM_SHOW_STARTUP (WM_APP + 4) // 启动时通知
#define WM_MONITOR_SWITCH (WM_APP + 5) // 投递给监控线程：运行模式变了，重新读取设置
#define IDT_STARTUP   3
#define IDT_THEME     5
#define IDT_TRAY      6   // 托盘图标添加失败后的后台重试

#define IDM_SETTINGS  500
#define IDM_EXIT      501

// 设置窗口控件 ID
#define IDC_AUTOSTART    101
#define IDC_TITLE_EDIT   102
#define IDC_CONTENT_EDIT 103
#define IDC_WL_EDIT      104  // 已弃用：白名单改用列表 IDC_WL_LIST
#define IDC_SAVE_BTN     105  // 已弃用：改为改动即自动保存
#define IDC_EXIT_BTN     106
#define IDC_POLL_EDIT    108  // 进程扫描间隔（毫秒）
#define IDC_RESTORE_BTN  109  // 还原默认设置
#define IDC_STARTUP_NOTIFY   110 // 启动时通知
#define IDC_LAUNCH_REMINDER  111 // 其他程序启动时提醒
#define IDC_REMINDER_EDIT    112 // 提醒内容自定义
#define IDC_REMINDER_TIMEOUT_EDIT 113 // 提醒显示时长（毫秒）
#define IDC_WL_LIST          114 // 白名单列表（自绘 ListBox）
#define IDC_WL_ADD           115 // 添加软件
#define IDC_BLOCK_DUP        116 // 拦截重复启动（连点只保留第一个窗口）
#define IDC_BLOCK_NOTIFY     117 // 拦截到重复启动时气泡通知
#define IDC_COVER_WINDOW     118 // 视觉引导动画：提醒移动到目标软件窗口并覆盖（依赖"其他软件启动时提醒"）
#define IDC_DUP_WINDOW_EDIT  119 // 重复启动判定时间（毫秒）
#define IDC_RUN_MODE_POLL    121 // 运行模式：快速响应（轮询）
#define IDC_RUN_MODE_EVENT   122 // 运行模式：低耗能（窗口事件）
#define IDC_ABOUT_BTN        123 // 设置页最底部：关于
#define IDC_REMINDER_FOLLOW  140 // 提醒卡片跟随点击位置/窗口上沿（作者原版定位；关闭则固定底部中央）
#define IDC_BLOCK_REMINDER   141 // 拦截到重复启动时同时弹出软件自己的提醒卡片（与系统通知独立）
#define IDC_LOG_ENABLED      124 // 调试：启用日志记录
#define IDC_LOG_DEBUG        125 // 调试：日志级别 debug
#define IDC_LOG_INFO         126 // 调试：日志级别 info
#define IDC_LOG_WARNING      127 // 调试：日志级别 warning
#define IDC_LOG_ERROR        128 // 调试：日志级别 error
#define IDR_AI_BADGE         200 // 资源：AI_Used.png（app.rc 里以 RCDATA 嵌入）
// 关于窗口控件
#define IDC_ABOUT_TEXT       160
#define IDC_ABOUT_GITHUB     161
#define IDC_ABOUT_FORUM_USER 162
#define IDC_ABOUT_FORUM      163
#define IDC_ABOUT_CLOSE      164
#define IDC_ABOUT_BADGE      165
// 分组标题（纯文字 STATIC，用正常文字色，与灰色说明文字区分开）；区间用于 WM_CTLCOLORSTATIC 判断
#define IDC_SEC_FIRST        130
#define IDC_SEC_STARTUP      130 // 启动与通知
#define IDC_SEC_REMINDER     131 // 启动提醒弹窗
#define IDC_SEC_BLOCK        132 // 重复启动拦截
#define IDC_SEC_WHITELIST    133 // 白名单
#define IDC_SEC_OTHER        134 // 其他
#define IDC_SEC_DEBUG        135 // 调试
#define IDC_SEC_LAST         135

static const int kPageCtlW = 280;  // 页面控件的逻辑宽度（输入框/列表/按钮统一宽度）
static const int kPageIndent = 12; // 分组内选项相对分组标题的缩进

// ---------------------------------------------------------------- 高分屏 / 大缩放
// 软件按“系统 DPI 感知”运行（app.manifest 声明 dpiAware=true，wWinMain 里 SetProcessDPIAware）。
// 字体取系统消息字体（SystemParametersInfo 返回的 lfMessageFont 已按系统 DPI 缩放），
// 但界面里所有固定像素尺寸必须随系统 DPI 一起放大，否则高分屏（125%/150%/200%…）下
// 控件、覆盖层相对放大的文字会显得偏小、文字被裁剪、控件错位，导致显示不一致。
// 这里统一提供按系统 DPI 换算的缩放，g_dpiScale 在入口处根据系统 DPI 计算。
extern double g_dpiScale; // 系统缩放比（dpi / 96）
inline int Sx(int v) { return (int)(v * g_dpiScale + 0.5); }
inline int OverlayW() { return Sx(kOverlayW); }
inline int OverlayH() { return Sx(kOverlayH); }

template <size_t N>
inline void SetStr(wchar_t (&dst)[N], const wchar_t* src) {
    wcsncpy(dst, src, N - 1);
    dst[N - 1] = L'\0';
}

// ---------------------------------------------------------------- 数据结构

struct Settings {
    std::wstring titleFormat;
    std::wstring contentFormat;
    std::vector<std::wstring> whitelist; // 白名单：程序文件名（小写）
    DWORD pollIntervalMs = kDefaultPollIntervalMs; // 进程扫描间隔（毫秒），监控线程每轮读取
    bool  startupNotify  = false;  // 启动时通知
    bool  launchReminder = true;   // 其他程序启动时提醒（默认开启）
    bool  blockDup       = true;   // 拦截重复启动（连点只保留第一个窗口，默认开启）
    bool  blockNotify    = true;   // 拦截到重复启动时气泡通知（默认开启）
    bool  coverWindow    = false;  // 目标软件窗口出现后，提醒移动到该窗口并覆盖（默认关闭）
    bool  reminderFollow = true;   // 提醒卡片跟随点击位置/窗口上沿（默认开启=作者原版行为；关闭则固定底部中央）
    bool  blockReminder  = true;   // 拦截到重复启动时同时弹出提醒卡片（默认开启）
    DWORD dupWindowMs = kDefaultDupWindowMs; // 重复启动判定时间（毫秒），监控线程每轮读取
    DWORD runMode = kRunModePolling; // 运行模式：0=快速响应（轮询），1=低耗能（窗口事件）
    std::wstring reminderContent;  // 提醒内容模板（默认与通知标题一致）
    DWORD reminderTimeoutMs = kDefaultReminderTimeout; // 提醒显示时长（毫秒）
    bool  logEnabled = false;      // 调试：是否写日志
    DWORD logLevel = kLogLevelInfo;// 调试：日志级别（0=debug … 3=error）
};

// 监控线程向 UI 线程投递"一次启动事件"（含进程路径，供显示软件名 / 覆盖层提醒）
struct LaunchEvent {
    DWORD pid;
    std::wstring path; // 进程全路径（监控线程尽力取到；读 VERSIONINFO 不依赖进程存活）
    std::wstring exe;  // 快照里的文件名（兜底用）
};

// 设置界面配色（浅色 / 深色两套；g_uiDarkBuilt 记录画刷是按哪套建的）
struct UiTheme {
    COLORREF pageBg, text, subText, fieldBg, fieldText, selBg, selText, sep;
    HBRUSH   brPage, brField, brSel, brSep;
};

// ---------------------------------------------------------------- 全局状态（定义见 globals.cpp）

extern HINSTANCE g_hInst;
extern HWND      g_trayWnd;
extern HWND      g_settingsWnd;
extern HWND      g_settingsPage;
extern HICON     g_icon;
extern bool      g_trayAdded;
extern UINT      g_msgTaskbarCreated; // 资源管理器重启通知（TaskbarCreated 广播）
extern volatile LONG g_eventModeFailed; // 窗口事件钩子创建失败：本会话退回轮询
extern HANDLE    g_monitorWake;       // 自动复位事件：唤醒轮询循环立即扫描/重读运行模式

extern std::wstring g_ownExeLower;

extern Settings g_settings;
extern CRITICAL_SECTION g_settingsLock; // 保护 g_settings（UI 线程写，监控线程读）

// 低层鼠标钩子记录最近一次点击；g_shellClickTick 用于点击后临时提高扫描频率（见 monitor.cpp）
extern volatile DWORD g_shellClickTick;

// 深色模式状态（定义见 theme.cpp）
extern bool  g_sysDark;     // 系统当前是否为深色
extern bool  g_darkUiReady; // 设置界面深色是否可用（uxtheme 深色接口 + Win10 1809+）
extern UiTheme g_ui;
extern Gdiplus::Bitmap* g_aiBadge; // AI_Used.png（资源缺失时为 NULL）

// 提醒动画时钟（定义见 reminder.cpp；main.cpp 的消息循环直接等待 g_animTimer）
extern HANDLE g_animTimer;
extern volatile LONG g_animActive; // 时钟是否已武装（有提醒在显示）
extern int g_animPeriodMs;         // 当前时钟周期（16=有动画，100=仅轮询）

// ---------------------------------------------------------------- 工具函数（util.cpp）

std::wstring Lower(const std::wstring& s);
std::wstring GetFileName(const std::wstring& p);
std::wstring GetExeDir();
std::wstring ReplaceToken(const std::wstring& tmpl, const std::wstring& token,
                          const std::wstring& rep);
std::wstring ReplaceTokens(const std::wstring& tmpl, const std::wstring& app);
std::wstring ConvertEscapes(const std::wstring& s);
std::wstring GetAppDisplayName(DWORD pid, const std::wstring& path, const std::wstring& exe);
std::wstring QueryProcPath(DWORD pid);
std::wstring FitMiddleText(const std::wstring& s, const std::wstring& app,
                           HDC hdc, HFONT font, int avail);

// ---------------------------------------------------------------- 注册表 / 设置（registry.cpp）

std::wstring RegGetString(const wchar_t* name, const wchar_t* def);
void RegSetString(const wchar_t* name, const wchar_t* val);
DWORD RegGetDword(const wchar_t* name, DWORD def);
void RegSetDword(const wchar_t* name, DWORD val);
std::vector<std::wstring> RegGetMultiString(const wchar_t* name);
void RegSetMultiString(const wchar_t* name, const std::vector<std::wstring>& vals);

void LoadSettings();
DWORD GetPollIntervalMs();
DWORD GetDupWindowMs();
DWORD GetRunMode();
void GetFormats(std::wstring& title, std::wstring& content);
std::wstring EffectiveReminderContent();

bool IsAutoStartEnabled();
void ApplyAutoStart(bool enable);

// ---------------------------------------------------------------- 主题 / 资源（theme.cpp）

Gdiplus::Bitmap* LoadPngResource(int id);
void DrawRadioDot(HWND ctl, HDC hdc, int x, int y, int d, bool checked, bool disabled = false);
void DrawAiBadgeImage(HDC hdc, const RECT& rc);
void InitDarkModeSupport();
void BuildUiTheme();
void ApplyWindowDarkTheme(HWND top, bool dark);
void ApplyTitleBarTheme(HWND hwnd, bool dark);
void OnSystemThemeMaybeChanged();
void ApplySettingsTheme(HWND hwnd);

// ---------------------------------------------------------------- 日志（logging.cpp）

void LogInit();                 // 初始化日志（在入口最开头调用）
void LogShutdown();
void LogSetRuntime(bool enabled, DWORD level);
void LogApplySettings();        // 按 g_settings 应用日志开关/级别（命令行覆盖时忽略）
bool LogParseCommandLine(const wchar_t* cmdLine); // /log:debug 或 --log=debug；返回是否覆盖设置
bool LogCommandLineOverride();
void LogWrite(DWORD level, const wchar_t* fmt, ...);

#define LOGD(...) LogWrite(kLogLevelDebug, __VA_ARGS__)
#define LOGI(...) LogWrite(kLogLevelInfo, __VA_ARGS__)
#define LOGW(...) LogWrite(kLogLevelWarning, __VA_ARGS__)
#define LOGE(...) LogWrite(kLogLevelError, __VA_ARGS__)

// ---------------------------------------------------------------- 错误处理（errors.cpp）

// 致命错误：写 error_log.txt -> MessageBox 提示 -> 退出进程
void ShowStartupError(const std::wstring& msg);
// 非致命故障：写 error_log.txt -> MessageBox 提示一次，程序继续运行（如托盘图标添加失败）
void ReportStartupProblem(const std::wstring& msg);

// ---------------------------------------------------------------- 托盘（tray.cpp）

bool GetLastClickPoint(POINT& out, ULONGLONG now);
bool AddTrayIcon(); // 尝试添加一次；失败会排队后台重试。返回图标当前是否可用
void RemoveTrayIcon();
void ShowBalloon(const wchar_t* title, const wchar_t* text);
void RegisterTrayClass();
LRESULT CALLBACK MouseHookProc(int code, WPARAM wp, LPARAM lp);

// ---------------------------------------------------------------- 设置窗口 / 关于（settings_ui.cpp, about.cpp）

void OpenSettings();
void SaveSettings();
void ShowAboutDialog(HWND owner);

// ---------------------------------------------------------------- 提醒覆盖层（reminder.cpp）

void RefreshReminderTheme();
void ShowReminder(DWORD pid, const std::wstring& text, const std::wstring& app,
                  DWORD timeoutMs, const std::wstring& exePath,
                  const std::wstring& exeName);
void ReminderTickAll();
void AnimClockInit();
// 拦截到重复启动且关闭“同时弹出提醒”时，收掉该软件已弹出的提醒卡片
void DismissRemindersForApp(const std::wstring& exePathLower, const std::wstring& exeNameLower);

// ---------------------------------------------------------------- 进程监控（monitor.cpp）

void WakeMonitor();
DWORD WINAPI MonitorThread(LPVOID);
