// monitor.cpp - 进程监控
//
// 两种运行模式（设置里可切换，默认轮询）：
//  - 快速响应（轮询）：每 pollIntervalMs 抓一次进程快照。能捕捉“启动后很快退出”的存根，
//    兼容性最好，但空闲时也会周期性扫描；
//  - 低耗能（窗口事件）：用 SetWinEventHook 监听顶层窗口的创建/显示事件，空闲时不占 CPU。
//    拿不到完全不创建窗口的进程；UWP 的窗口属于 ApplicationFrameHost，需要反查子窗口。
// 两种模式共用同一套“启动提醒 + 重复启动拦截”逻辑（HandleNewProcess）。
#include "common.h"

struct ProcEntry {
    DWORD pid;
    DWORD parentPid;
    std::wstring exe; // 文件名（如 notepad.exe），来自快照 szExeFile，不逐个 OpenProcess 取全路径
};

static std::map<DWORD, ProcEntry> EnumProcs() {
    std::map<DWORD, ProcEntry> out;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return out;
    PROCESSENTRY32W pe;
    pe.dwSize = sizeof(pe);
    if (Process32FirstW(snap, &pe)) {
        do {
            // 直接用快照里的文件名（szExeFile），不再逐个 OpenProcess + 查全路径，大幅降低 CPU 占用
            out[pe.th32ProcessID] = { pe.th32ProcessID, pe.th32ParentProcessID, pe.szExeFile };
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return out;
}

// 程序是否位于 Windows 系统目录（%WINDIR%，含 System32 / SysWOW64 等子目录）下
static bool IsInSystemDir(const std::wstring& fullPath) {
    if (fullPath.empty()) return false;
    wchar_t windir[MAX_PATH];
    UINT n = GetWindowsDirectoryW(windir, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return false;
    std::wstring dir(windir, n);
    while (!dir.empty() && (dir.back() == L'\\' || dir.back() == L'/')) dir.pop_back();
    if (dir.empty() || fullPath.size() <= dir.size()) return false;
    if (_wcsnicmp(fullPath.c_str(), dir.c_str(), dir.size()) != 0) return false;
    wchar_t next = fullPath[dir.size()];
    return next == L'\\' || next == L'/';
}

// Windows 系统目录下属于“日常会用到的自带应用”的程序：不享受系统目录白名单，照常拦截。
// 用户常把它们的快捷方式放在桌面/任务栏，连点时希望只保留第一个实例；
// 其余系统目录程序（cmd、taskmgr、mmc 等与系统自身相关的）仍然白名单豁免。
static const wchar_t* const kSysDirUserApps[] = {
    L"notepad.exe", L"calc.exe", L"mspaint.exe", L"charmap.exe", L"snippingtool.exe",
    L"osk.exe", L"magnify.exe", L"narrator.exe", L"write.exe", L"wordpad.exe",
    L"mstsc.exe", L"stikynot.exe",
};
static bool IsSysDirUserApp(const std::wstring& key) {
    for (const wchar_t* n : kSysDirUserApps)
        if (key == n) return true;
    return false;
}

// 是否 Microsoft Store / UWP 应用：进程位于 ...\WindowsApps\ 目录下
static bool IsStoreAppPath(const std::wstring& fullPath) {
    if (fullPath.empty()) return false;
    return Lower(fullPath).find(L"\\windowsapps\\") != std::wstring::npos;
}

// 是否“由用户点击图标拉起”的父进程：
//   - 桌面快捷方式 / 任务栏 / 文件管理器双击 -> explorer.exe
//   - 部分 UWP 应用 -> ApplicationFrameHost.exe
//   - Win11 商店应用（如计算器 CalculatorApp.exe）由 sihost.exe 激活（仅限 WindowsApps 下的进程）
static bool IsUserLaunchParent(const std::wstring& parentLower, const std::wstring& fullPath) {
    if (parentLower == L"explorer.exe" || parentLower == L"applicationframehost.exe") return true;
    if (parentLower == L"sihost.exe" && IsStoreAppPath(fullPath)) return true;
    return false;
}

// 是否豁免（不拦截）：程序自身、explorer.exe、白名单、Windows 系统目录下与系统相关的程序。
// 系统目录里的日常自带应用（见 kSysDirUserApps）不豁免，照常拦截（桌面/任务栏快捷方式、
// 复制到其他目录的副本都按普通程序处理）。
// 系统后台进程不会被误杀，因为下面的监控只处理”由用户点击图标拉起”的进程。
static bool IsExempt(const std::wstring& exeName, const std::wstring& fullPath) {
    std::wstring key = Lower(exeName);
    if (key == g_ownExeLower) return true;
    if (key == L"explorer.exe") return true; // 资源管理器本体：多开文件窗口是正常需求，永不拦截
    if (IsInSystemDir(fullPath) && !IsSysDirUserApp(key)) return true; // 系统相关程序：白名单豁免
    EnterCriticalSection(&g_settingsLock);
    bool inWl = false;
    for (auto& w : g_settings.whitelist) {
        if (Lower(w) == key) { inWl = true; break; }
    }
    LeaveCriticalSection(&g_settingsLock);
    return inWl;
}

static DWORD g_monitorThreadId = 0;
// 最近一次启动时刻（去重键 -> tick）。只在监控线程里访问，无需加锁。
static std::map<std::wstring, ULONGLONG> g_launchTimes;
// 窗口事件模式已处理过的进程（pid -> 进程创建时间）：用于忽略同一进程后续创建的窗口；
// 创建时间不同说明 pid 被复用，按新启动处理。
static std::map<DWORD, ULONGLONG> g_seenEventPids;
static ULONGLONG g_eventStartFt = 0; // 开始监听窗口事件的时刻（FILETIME），之前就存在的进程一律忽略

// 唤醒监控线程：轮询模式靠事件，窗口事件模式靠线程消息
void WakeMonitor() {
    LOGD(L"唤醒监控线程（设置可能已变更）");
    InterlockedExchange(&g_eventModeFailed, 0); // 允许重新尝试窗口事件
    if (g_monitorWake) SetEvent(g_monitorWake);
    if (g_monitorThreadId) PostThreadMessageW(g_monitorThreadId, WM_MONITOR_SWITCH, 0, 0);
}

static ULONGLONG FileTimeToU64(const FILETIME& ft) {
    return ((ULONGLONG)ft.dwHighDateTime << 32) | ft.dwLowDateTime;
}

// 取进程路径与创建时间（FILETIME 数值）。失败返回 false。
static bool QueryProcPathAndTime(DWORD pid, std::wstring& path, ULONGLONG& createFt) {
    path.clear();
    createFt = 0;
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return false;
    wchar_t buf[MAX_PATH];
    DWORD sz = MAX_PATH;
    bool ok = QueryFullProcessImageNameW(h, 0, buf, &sz) != 0;
    FILETIME ct = { 0, 0 }, et = { 0, 0 }, kt = { 0, 0 }, ut = { 0, 0 };
    if (ok && GetProcessTimes(h, &ct, &et, &kt, &ut)) createFt = FileTimeToU64(ct);
    if (ok) path.assign(buf, sz);
    CloseHandle(h);
    return ok;
}

// 目标 pid 是否由“用户点击图标”拉起（父进程为 explorer / ApplicationFrameHost / 激活商店应用的 sihost）
static bool IsUserLaunched(DWORD pid, const std::wstring& fullPath) {
    std::map<DWORD, ProcEntry> snap = EnumProcs();
    auto it = snap.find(pid);
    if (it == snap.end()) return false;
    auto pit = snap.find(it->second.parentPid);
    if (pit == snap.end()) return false;
    return IsUserLaunchParent(Lower(pit->second.exe), fullPath);
}

// 是否还有同名实例存活（强保证“至少留一个”）。cur 为空时现抓一次快照（窗口事件模式用）。
static bool HasOtherInstance(const std::wstring& exeLower, DWORD excludePid,
                             const std::map<DWORD, ProcEntry>* cur) {
    if (cur) {
        for (auto& k2 : *cur)
            if (k2.first != excludePid && Lower(k2.second.exe) == exeLower) return true;
        return false;
    }
    std::map<DWORD, ProcEntry> snap = EnumProcs();
    for (auto& k2 : snap)
        if (k2.first != excludePid && Lower(k2.second.exe) == exeLower) return true;
    return false;
}

// 进程已存活时长（毫秒，按进程创建时间算）；取不到返回 (ULONGLONG)-1
static ULONGLONG ProcAgeMs(DWORD pid) {
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return (ULONGLONG)-1;
    FILETIME ct = { 0, 0 }, et = { 0, 0 }, kt = { 0, 0 }, ut = { 0, 0 };
    bool ok = GetProcessTimes(h, &ct, &et, &kt, &ut) != 0;
    CloseHandle(h);
    if (!ok) return (ULONGLONG)-1;
    FILETIME nowFt;
    GetSystemTimeAsFileTime(&nowFt);
    ULONGLONG c = FileTimeToU64(ct);
    ULONGLONG n = FileTimeToU64(nowFt);
    if (n <= c) return 0;
    return (n - c) / 10000; // 100ns -> ms
}

// 一次“用户启动了一个程序”的公共处理：发启动提醒，并判断是否重复启动。
static void HandleNewProcess(DWORD pid, const std::wstring& exe,
                             const std::wstring& fullPath,
                             const std::map<DWORD, ProcEntry>* cur) {
    ULONGLONG now = GetTickCount64();
    bool blockDup, remind, blockReminder;
    EnterCriticalSection(&g_settingsLock);
    blockDup      = g_settings.blockDup;
    remind        = g_settings.launchReminder;
    blockReminder = g_settings.blockReminder;
    LeaveCriticalSection(&g_settingsLock);
    DWORD dupWindow = GetDupWindowMs();
    LOGD(L"检测到新进程：%ls (pid=%lu, 路径=%ls)", exe.c_str(), (unsigned long)pid,
         fullPath.empty() ? L"未知" : fullPath.c_str());

    // 启动提醒：检测到软件被用户拉起就提醒（无论是否重复）。
    // 被判定为重复启动并拦截时，是否还弹软件自己的提醒卡片由 blockReminder 开关决定
    // （Windows 系统通知由 blockNotify 单独控制）。
    bool blocked = false;
    auto postReminder = [&]() {
        if (remind && (!blocked || blockReminder)) {
            LOGD(L"投递启动提醒：%ls", exe.c_str());
            PostMessageW(g_trayWnd, WM_REMINDER, 0, (LPARAM)new LaunchEvent{ pid, fullPath, exe });
        }
    };

    // 去重键优先用全路径：不同目录下的同名程序（各自的 setup.exe / Launcher.exe）
    // 不是彼此的“第二实例”，不应互相拦截；取不到路径时退回文件名。
    std::wstring exeLower = Lower(exe);
    std::wstring key = fullPath.empty() ? exeLower : Lower(fullPath);
    auto it = g_launchTimes.find(key);
    ULONGLONG last = (it != g_launchTimes.end()) ? it->second : 0;

    if (last != 0 && (now - last) <= dupWindow) {
        // 强保证“至少一个存活”：杀新进程前先确认还有同名实例在运行。
        // 若原实例已退出（关闭窗口 / 崩溃 / 存根已转交），则放行本次启动，
        // 让它成为存活的实例，避免“拦截后一个都不剩”。
        if (HasOtherInstance(exeLower, pid, cur) && blockDup) {
            // 判定为连点造成的重复启动：结束新进程（是否弹通知/提醒由 blockNotify/blockReminder 决定）
            LOGW(L"判定为重复启动：%ls (pid=%lu)，距上次 %lums", exe.c_str(),
                 (unsigned long)pid, (unsigned long)(now - last));
            // 刚创建的进程要等它满 kKillGraceMs 再结束：初始化尚未完成就 TerminateProcess
            // 会让资源管理器弹“Windows 无法访问指定设备、路径或文件”的系统错误框。
            ULONGLONG age = ProcAgeMs(pid);
            if (age == (ULONGLONG)-1 || age < kKillGraceMs) {
                DWORD waitMs = (age == (ULONGLONG)-1) ? kKillGraceMs : (DWORD)(kKillGraceMs - age);
                Sleep(waitMs);
                // 等待期间原实例可能已退出：重新确认还有同名实例存活，避免把最后一个也结束掉
                if (!HasOtherInstance(exeLower, pid, nullptr)) {
                    g_launchTimes[key] = now;
                    postReminder();
                    return;
                }
            }
            HANDLE h = OpenProcess(PROCESS_TERMINATE, FALSE, pid);
            BOOL killed = FALSE;
            if (h) {
                killed = TerminateProcess(h, 1);
                CloseHandle(h);
            }
            if (!killed) LOGW(L"结束重复进程失败：pid=%lu", (unsigned long)pid);
            if (killed) {
                blocked = true;
                // 总是通知 UI 线程：是否弹系统通知由其中的 blockNotify 判断，
                // 关闭"同时弹出提醒"时还要靠它收掉已有的提醒卡片
                PostMessageW(g_trayWnd, WM_BLOCKED, 0,
                             (LPARAM)new LaunchEvent{ pid, fullPath, exe });
            }
        } else if (last != 0) {
            LOGD(L"同名实例已不存在，放行本次启动：%ls", exe.c_str());
        }
        g_launchTimes[key] = now; // 刷新时间，判定窗口内连续第 3 次点击也能拦住
    } else {
        g_launchTimes[key] = now;
    }
    postReminder();
}

// 清理过期的启动记录（保留 2 倍窗口，给“启动即退出”的存根留出识别余地）
static void PruneLaunchTimes(ULONGLONG now, DWORD dupWindow) {
    for (auto it = g_launchTimes.begin(); it != g_launchTimes.end();) {
        if (now - it->second > (ULONGLONG)dupWindow * 2) it = g_launchTimes.erase(it);
        else ++it;
    }
}

// ---- 轮询模式

static void RunPollingMonitor() {
    // 先取一次基准快照：否则第一次扫描时 prev 为空，本软件启动前就在运行的所有进程
    // 都会被当成“刚启动”——既会误杀同名的既有实例（如已开着的两个记事本），
    // 也会在每个同类进程上弹一条启动提醒。
    std::map<DWORD, ProcEntry> prev = EnumProcs();
    LOGI(L"进入快速响应（轮询）模式，基准进程 %lu 个", (unsigned long)prev.size());
    int snapshotFails = 0;

    for (;;) {
        // 用可等待事件代替 Sleep：切换运行模式/改扫描间隔时能立刻醒来，不必等满一个周期
        DWORD waitMs = GetPollIntervalMs();
        // 刚在任务栏/桌面/开始菜单/资源管理器点过：2 秒内临时按 100ms 扫描，
        // 抓住“启动即退出”的存根。没有点击时不提高频率，空闲 CPU 占用不变。
        DWORD now32 = GetTickCount();
        if (g_shellClickTick != 0 && now32 - g_shellClickTick < 2000 && waitMs > 100)
            waitMs = 100;
        if (g_monitorWake) WaitForSingleObject(g_monitorWake, waitMs);
        else Sleep(waitMs);
        if (GetRunMode() != kRunModePolling) return; // 切换到了窗口事件模式

        auto cur = EnumProcs();
        if (cur.empty()) { // 快照失败：跳过本轮且不更新基准，否则下一轮会把所有进程当成新启动
            if (snapshotFails++ % 100 == 0) LOGW(L"进程快照失败（连续 %d 次）", snapshotFails);
            continue;
        }
        snapshotFails = 0;

        for (auto& kv : cur) {
            DWORD pid = kv.first;
            const std::wstring& exe = kv.second.exe;
            if (prev.count(pid)) continue; // 非新出现的进程

            // 只处理“用户点击图标”发起的启动：
            //   - 桌面快捷方式 / 任务栏 / 文件管理器双击 -> 父进程是 explorer.exe
            //   - 应用商店(UWP)程序 -> ApplicationFrameHost.exe，或 sihost.exe 激活的 WindowsApps 进程
            // 其余一律忽略，避免误杀浏览器等软件自己派生的同名子进程（如 msedge、claude 的多进程）。
            // 父进程直接用快照里的文件名判断（父进程长期存在，必在快照中），与 WinUI 版一致。
            auto pit = cur.find(kv.second.parentPid);
            if (pit == cur.end()) continue;
            std::wstring parentName = Lower(pit->second.exe);
            if (parentName != L"explorer.exe" && parentName != L"applicationframehost.exe"
                && parentName != L"sihost.exe")
                continue;

            // 取进程全路径（在拦截之前取：读 VERSIONINFO 只依赖磁盘文件，进程死不死无影响）
            std::wstring fullPath;
            {
                HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
                if (h) {
                    wchar_t pb[MAX_PATH];
                    DWORD psz = MAX_PATH;
                    if (QueryFullProcessImageNameW(h, 0, pb, &psz)) fullPath.assign(pb, psz);
                    CloseHandle(h);
                }
            }
            if (!IsUserLaunchParent(parentName, fullPath)) continue; // sihost 只认 WindowsApps 下的商店应用

            if (IsExempt(exe, fullPath)) continue;
            HandleNewProcess(pid, exe, fullPath, &cur);
        }

        // 清理必须用“处理完本批新进程之后”的时间：HandleNewProcess 记录的启动时间
        // 晚于循环开头取的快照时间，若拿旧时间做无符号减法会下溢成极大值，
        // 把刚写入的启动记录当场清掉，导致之后的重复启动永远识别不出来。
        PruneLaunchTimes(GetTickCount64(), GetDupWindowMs());
        prev = cur;
    }
}

// ---- 低耗能模式（窗口事件）
// 关心“顶层窗口第一次创建/显示”：CREATE 在 CreateWindowEx 期间就会到达，此时窗口尚未显示，
// 因此启动提醒能在目标窗口出现之前弹出；SHOW 作为兜底（个别程序可能不发 CREATE）。
// 用进程创建时间与开始监听时刻比较，避免把监听开始前就存在的程序（以及它后来弹出的
// 菜单/提示框）误判成新启动；同一进程后续再创建窗口由 g_seenEventPids 忽略。

// UWP 窗口的顶层窗口属于 ApplicationFrameHost，真正的应用进程是它的子窗口
// （通常是 Windows.UI.Core.CoreWindow）。优先按类名找，找不到再退回“PID 不同的子窗口”。
struct UwpFindCtx { DWORD hostPid; DWORD appPid; DWORD anyPid; };
static BOOL CALLBACK FindUwpChildCB(HWND h, LPARAM lp) {
    UwpFindCtx* c = (UwpFindCtx*)lp;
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
static DWORD FindUwpAppPid(HWND frame, DWORD hostPid) {
    UwpFindCtx c = { hostPid, 0, 0 };
    EnumChildWindows(frame, FindUwpChildCB, (LPARAM)&c);
    return c.appPid ? c.appPid : c.anyPid;
}

static void CALLBACK WinEventProc(HWINEVENTHOOK, DWORD event, HWND hwnd,
                                  LONG idObject, LONG idChild, DWORD, DWORD) {
    // CREATE 在窗口创建时到达（此时还没显示），SHOW 兜底：
    // 这样点击软件后、目标窗口显示之前就能弹出提醒。
    if ((event != EVENT_OBJECT_CREATE && event != EVENT_OBJECT_SHOW) ||
        idObject != OBJID_WINDOW || idChild != CHILDID_SELF)
        return;
    if (!hwnd || !IsWindow(hwnd)) return;
    if (GetAncestor(hwnd, GA_ROOT) != hwnd) return; // 只要顶层窗口（过滤各级子控件）
    LOGD(L"窗口事件：event=%lu hwnd=%p", (unsigned long)event, (void*)hwnd);

    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (!pid || pid == GetCurrentProcessId()) return;

    std::wstring path;
    ULONGLONG createFt = 0;
    if (!QueryProcPathAndTime(pid, path, createFt)) return;
    std::wstring exe = GetFileName(path);

    // 有些系统版本会把 UWP 的 CoreWindow 作为顶层窗口直接显示（不套框架窗口），
    // 这种窗口的类名即可确认是 UWP 应用，不再要求父进程是 explorer。
    wchar_t cls[64] = { 0 };
    GetClassNameW(hwnd, cls, 64);
    bool uwpWindow = _wcsicmp(cls, L"Windows.UI.Core.CoreWindow") == 0;

    bool fromUwp = false;
    if (_wcsicmp(exe.c_str(), L"ApplicationFrameHost.exe") == 0) {
        // UWP：框架窗口属于 ApplicationFrameHost，反查真正的应用进程
        DWORD appPid = FindUwpAppPid(hwnd, pid);
        if (!appPid || appPid == GetCurrentProcessId()) {
            LOGD(L"UWP 框架窗口未找到应用进程，忽略");
            return; // 查不到就忽略该事件
        }
        pid = appPid;
        if (!QueryProcPathAndTime(pid, path, createFt)) return;
        exe = GetFileName(path);
        fromUwp = true;
        LOGD(L"UWP 应用进程反查成功：pid=%lu %ls", (unsigned long)pid, exe.c_str());
    }

    // 监听开始前就已存在的进程（含它后来弹出的菜单/提示框）不是“软件启动”
    if (createFt == 0 || createFt < g_eventStartFt) return;

    auto sit = g_seenEventPids.find(pid);
    if (sit != g_seenEventPids.end() && sit->second == createFt) return; // 同一进程的后续窗口
    g_seenEventPids[pid] = createFt;
    LOGD(L"窗口事件发现新进程：pid=%lu %ls", (unsigned long)pid, exe.c_str());

    if (IsExempt(exe, path)) {
        LOGD(L"窗口事件：%ls 在白名单/豁免列表中，忽略", exe.c_str());
        return;
    }
    // UWP 应用已由可见的框架窗口/CoreWindow 确认是用户界面，不再要求父进程是 explorer
    if (!fromUwp && !uwpWindow && !IsUserLaunched(pid, path)) {
        LOGD(L"窗口事件：%ls 非用户点击拉起（父进程不符），忽略", exe.c_str());
        return;
    }

    HandleNewProcess(pid, exe, path, NULL);
    PruneLaunchTimes(GetTickCount64(), GetDupWindowMs());
}

// 进入窗口事件模式，直到运行模式改回轮询（返回 true）或钩子创建失败（返回 false）
static bool RunEventMonitor() {
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    g_eventStartFt = FileTimeToU64(ft);

    HWINEVENTHOOK hook = SetWinEventHook(EVENT_OBJECT_CREATE, EVENT_OBJECT_SHOW, NULL,
                                         WinEventProc, 0, 0,
                                         WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
    if (!hook) {
        LOGE(L"SetWinEventHook 失败，本会话退回快速响应（轮询）模式");
        return false;
    }
    LOGI(L"进入低耗能（窗口事件）模式");

    MSG msg;
    for (;;) {
        BOOL r = GetMessageW(&msg, NULL, 0, 0);
        if (r == 0 || r == -1) break; // WM_QUIT / 出错
        if (msg.message == WM_MONITOR_SWITCH) {
            if (GetRunMode() != kRunModeEvent) {
                LOGI(L"运行模式已切回快速响应，退出窗口事件监听");
                break; // 切回轮询
            }
            LOGD(L"监控线程收到设置变更消息，继续监听");
            continue; // 其它设置变化：继续监听
        }
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    UnhookWinEvent(hook);
    return true;
}

// 监控线程：按当前运行模式运行；切换模式时退出当前循环，进入另一种模式
DWORD WINAPI MonitorThread(LPVOID) {
    g_monitorThreadId = GetCurrentThreadId();
    LOGD(L"监控线程启动，tid=%lu", (unsigned long)g_monitorThreadId);
    for (;;) {
        if (GetRunMode() == kRunModeEvent) {
            if (!RunEventMonitor()) {
                // 钩子创建失败（极少见）：本会话退回轮询，避免监控完全失效。
                // 用户重新选择运行模式时会清掉该标记并再试一次。
                LOGW(L"窗口事件模式不可用，退回轮询");
                InterlockedExchange(&g_eventModeFailed, 1);
            }
        } else {
            RunPollingMonitor();
        }
    }
    return 0;
}
