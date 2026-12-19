// globals.cpp - 各模块共享的全局变量定义
#include "common.h"

double g_dpiScale = 1.0;

HINSTANCE g_hInst         = NULL;
HWND      g_trayWnd       = NULL;
HWND      g_settingsWnd   = NULL;
HWND      g_settingsPage  = NULL;
HICON     g_icon          = NULL;
bool      g_trayAdded     = false;
UINT      g_msgTaskbarCreated = 0; // 资源管理器重启通知（TaskbarCreated 广播）
volatile LONG g_eventModeFailed = 0;  // 窗口事件钩子创建失败：本会话退回轮询
HANDLE    g_monitorWake = NULL;       // 自动复位事件：唤醒轮询循环立即扫描/重读运行模式

std::wstring g_ownExeLower;

Settings g_settings;
CRITICAL_SECTION g_settingsLock; // 保护 g_settings（UI 线程写，监控线程读）

volatile DWORD g_shellClickTick = 0;

bool  g_sysDark     = false; // 系统当前是否为深色
bool  g_darkUiReady = false; // 设置界面深色是否可用（uxtheme 深色接口 + Win10 1809+）
UiTheme g_ui;
Gdiplus::Bitmap* g_aiBadge = NULL;

HANDLE g_animTimer  = NULL;
volatile LONG g_animActive = 0;
int  g_animPeriodMs = 0;
