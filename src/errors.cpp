// errors.cpp - 错误日志与启动错误提示
//
// 注意：这里**不能**用托盘气泡来报错。
// 1) 启动失败最常见的原因就是“托盘图标添加不上”，此时根本没有图标可以挂气泡；
// 2) 气泡（NIF_INFO + NIM_ADD）必须自己往托盘里加一个图标才能弹出来，于是用户会看到
//    “提示说添加托盘图标失败，可托盘里图标又出现了”这种自相矛盾的现象——那个图标是
//    报错窗口自己临时加的，进程一退出就消失。
// 所以统一改用 MessageBox：它不依赖任务栏/资源管理器，也不会在托盘里留下假图标。
#include "common.h"

static std::wstring g_lastErrorLogPath;

static std::wstring GetErrorLogPath() {
    std::wstring path = GetExeDir() + L"\\error_log.txt";
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, NULL,
                           OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h != INVALID_HANDLE_VALUE) {
        CloseHandle(h);
        return path;
    }
    wchar_t tmp[MAX_PATH] = { 0 };
    GetTempPathW(MAX_PATH, tmp);
    return std::wstring(tmp) + L"SingleStart_error_log.txt";
}

// 追加一行错误记录，返回日志路径（即使写入失败也返回“本来打算写”的路径，
// 这样提示里不会出现空路径）
static std::wstring WriteErrorLog(const std::wstring& msg) {
    std::wstring path = GetErrorLogPath();
    g_lastErrorLogPath = path;
    HANDLE h = CreateFileW(path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ, NULL,
                           OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        LOGE(L"错误日志无法写入：%ls", path.c_str());
        return path;
    }
    DWORD fileSize = GetFileSize(h, NULL);
    if (fileSize == 0) { // 空文件先写 UTF-16 BOM，方便记事本识别
        const wchar_t bom = 0xFEFF;
        DWORD w = 0;
        WriteFile(h, &bom, sizeof(bom), &w, NULL);
    }
    SYSTEMTIME st;
    GetLocalTime(&st);
    wchar_t ts[64];
    wsprintfW(ts, L"[%04d-%02d-%02d %02d:%02d:%02d] ",
              st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    std::wstring line = std::wstring(ts) + msg + L"\r\n";
    DWORD w = 0;
    WriteFile(h, line.c_str(), (DWORD)(line.size() * sizeof(wchar_t)), &w, NULL);
    CloseHandle(h);
    LOGE(L"错误日志已写入：%ls", path.c_str());
    return path;
}

// 启动致命错误：写日志 -> 提示 -> 退出
void ShowStartupError(const std::wstring& msg) {
    LOGE(L"启动失败：%ls", msg.c_str());
    std::wstring path = WriteErrorLog(msg);
    std::wstring text = L"启动失败：" + msg + L"\r\n\r\n详细记录：" + path +
                        L"\r\n\r\n软件即将退出。";
    MessageBoxW(NULL, text.c_str(), L"SingleStart 启动错误",
                MB_OK | MB_ICONERROR | MB_TOPMOST | MB_SETFOREGROUND);
    ExitProcess(1);
}

// 非致命故障（例如托盘图标迟迟添加不上）：记录并提示一次，程序继续运行。
// 托盘图标没了只是没有入口，防重复启动的监控逻辑照常工作，没必要把整个程序杀掉。
void ReportStartupProblem(const std::wstring& msg) {
    LOGE(L"启动故障：%ls", msg.c_str());
    std::wstring path = WriteErrorLog(msg);
    std::wstring text = msg +
                        L"\r\n\r\n程序仍在后台运行（防重复启动的拦截功能不受影响），"
                        L"并会继续自动重试添加托盘图标。"
                        L"\r\n\r\n详细记录：" + path;
    MessageBoxW(NULL, text.c_str(), L"SingleStart 运行提示",
                MB_OK | MB_ICONWARNING | MB_TOPMOST | MB_SETFOREGROUND);
}
