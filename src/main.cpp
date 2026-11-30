#include <windows.h>
#include <commctrl.h>
#include <shellapi.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <vector>

#include "json.hpp"

using json = nlohmann::json;
namespace fs = std::filesystem;

namespace {
constexpr wchar_t kWindowClass[] = L"sing-box.Launcher.Window";
constexpr wchar_t kToggleClass[] = L"sing-box.Launcher.Toggle";
constexpr UINT kTrayMessage = WM_APP + 1;
constexpr UINT_PTR kTimerId = 1;

constexpr int kMenuShow = 2001;
constexpr int kMenuStart = 2002;
constexpr int kMenuStop = 2003;
constexpr int kMenuExit = 2004;

struct Config {
    std::wstring name = L"sing-box";
    std::wstring executable = L"./sing-box.exe";
    std::wstring workingDirectory = L".";
    std::vector<std::wstring> arguments;

    bool enabled = true;
    bool showConsole = false;

    std::wstring shutdownMethod = L"ctrl_c";
    DWORD timeoutMs = 5000;
    bool forceKill = true;

    bool stopOnExit = true;
    bool minimizeToTray = true;
    DWORD pollIntervalMs = 300;

    bool loggingEnabled = true;
    std::wstring logFile = L"./sing-box.log";
    bool autoScroll = true;
};

struct App {
    HWND window = nullptr;
    HWND title = nullptr;
    HWND status = nullptr;
    HWND toggle = nullptr;
    HWND log = nullptr;
    HWND clearButton = nullptr;
    HWND autoScrollButton = nullptr;

    Config config;
    fs::path baseDirectory;
    fs::path absoluteLogFile;

    PROCESS_INFORMATION process{};
    HANDLE job = nullptr;

    NOTIFYICONDATAW tray{};
    bool trayAdded = false;
    bool running = false;
    bool shuttingDown = false;
    bool exitRequested = false;
    bool autoScroll = true;

    HANDLE logReader = INVALID_HANDLE_VALUE;
    std::uint64_t logOffset = 0;
    std::string utf8Carry;
};

App g;

std::wstring Utf8ToWide(const std::string& value) {
    if (value.empty()) return {};
    const int needed = MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS, value.data(),
        static_cast<int>(value.size()), nullptr, 0);
    if (needed <= 0) {
        // Log output may contain arbitrary bytes. Replace invalid sequences.
        const int fallback = MultiByteToWideChar(
            CP_ACP, 0, value.data(), static_cast<int>(value.size()),
            nullptr, 0);
        if (fallback <= 0) return L"[unconvertible log data]";
        std::wstring result(static_cast<size_t>(fallback), L'\0');
        MultiByteToWideChar(CP_ACP, 0, value.data(),
            static_cast<int>(value.size()), result.data(), fallback);
        return result;
    }
    std::wstring result(static_cast<size_t>(needed), L'\0');
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(),
        static_cast<int>(value.size()), result.data(), needed);
    return result;
}

std::wstring JsonString(const json& object, const char* key,
                        const std::string& fallback) {
    return Utf8ToWide(object.value(key, fallback));
}

std::wstring QuoteArgument(const std::wstring& arg) {
    if (arg.empty()) return L"\"\"";
    if (arg.find_first_of(L" \t\n\v\"") == std::wstring::npos)
        return arg;

    std::wstring out = L"\"";
    size_t slashes = 0;
    for (wchar_t ch : arg) {
        if (ch == L'\\') {
            ++slashes;
        } else if (ch == L'"') {
            out.append(slashes * 2 + 1, L'\\');
            out.push_back(L'"');
            slashes = 0;
        } else {
            out.append(slashes, L'\\');
            slashes = 0;
            out.push_back(ch);
        }
    }
    out.append(slashes * 2, L'\\');
    out.push_back(L'"');
    return out;
}

fs::path GetExecutableDirectory() {
    std::vector<wchar_t> buffer(32768);
    const DWORD length = GetModuleFileNameW(
        nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
    if (length == 0 || length >= buffer.size())
        throw std::runtime_error("Cannot resolve launcher executable path");
    return fs::path(std::wstring(buffer.data(), length)).parent_path();
}

fs::path ResolvePath(const std::wstring& value) {
    fs::path path(value);
    if (path.is_relative()) path = g.baseDirectory / path;
    return fs::absolute(path).lexically_normal();
}

void ShowError(const std::wstring& message) {
    MessageBoxW(g.window, message.c_str(), L"sing-box Launcher",
                MB_OK | MB_ICONERROR);
}

bool LoadConfig() {
    try {
        std::ifstream stream(g.baseDirectory / L"launcher.json");
        if (!stream) throw std::runtime_error("Cannot open launcher.json");
        const json root = json::parse(stream);

        const json application = root.at("application");
        const json startup = root.value("startup", json::object());
        const json shutdown = root.value("shutdown", json::object());
        const json launcher = root.value("launcher", json::object());
        const json logging = root.value("logging", json::object());

        g.config.name = JsonString(application, "name", "sing-box");
        g.config.executable = JsonString(application, "executable", "./sing-box.exe");
        g.config.workingDirectory = JsonString(application, "working_directory", ".");
        g.config.arguments.clear();

        for (const auto& arg : application.value("arguments", json::array())) {
            if (!arg.is_string())
                throw std::runtime_error("application.arguments must contain strings");
            g.config.arguments.push_back(Utf8ToWide(arg.get<std::string>()));
        }

        g.config.enabled = startup.value("enabled", true);
        g.config.showConsole = startup.value("show_console", false);

        g.config.shutdownMethod = JsonString(shutdown, "method", "ctrl_c");
        g.config.timeoutMs = shutdown.value("timeout_ms", DWORD(5000));
        g.config.forceKill = shutdown.value("force_kill", true);

        g.config.stopOnExit = launcher.value("stop_on_exit", true);
        g.config.minimizeToTray = launcher.value("minimize_to_tray", true);
        g.config.pollIntervalMs = std::clamp(
            launcher.value("poll_interval_ms", DWORD(300)), DWORD(100), DWORD(10000));

        g.config.loggingEnabled = logging.value("enabled", true);
        g.config.logFile = JsonString(logging, "file", "./sing-box.log");
        g.config.autoScroll = logging.value("auto_scroll", true);

        g.config.timeoutMs = std::min(g.config.timeoutMs, DWORD(600000));
        if (g.config.executable.empty())
            throw std::runtime_error("application.executable cannot be empty");
        if (g.config.shutdownMethod != L"ctrl_c" &&
            g.config.shutdownMethod != L"terminate")
            throw std::runtime_error("shutdown.method must be ctrl_c or terminate");

        g.absoluteLogFile = ResolvePath(g.config.logFile);
        g.autoScroll = g.config.autoScroll;
        return true;
    } catch (const std::exception& error) {
        ShowError(Utf8ToWide(error.what()));
        return false;
    }
}

void AppendLog(const std::wstring& text) {
    if (!g.log || text.empty()) return;

    int length = GetWindowTextLengthW(g.log);
    if (length > 450000) {
        SetWindowTextW(g.log, L"[Earlier entries omitted from viewer]\r\n");
        length = GetWindowTextLengthW(g.log);
    }

    SendMessageW(g.log, EM_SETSEL, static_cast<WPARAM>(length),
                 static_cast<LPARAM>(length));
    SendMessageW(g.log, EM_REPLACESEL, FALSE,
                 reinterpret_cast<LPARAM>(text.c_str()));

    if (g.autoScroll) {
        SendMessageW(g.log, EM_SCROLLCARET, 0, 0);
    }
}

void OpenLogReader() {
    if (!g.config.loggingEnabled) return;

    g.logReader = CreateFileW(
        g.absoluteLogFile.c_str(), GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);

    if (g.logReader == INVALID_HANDLE_VALUE) {
        AppendLog(L"[Launcher] Could not open log file for viewing.\r\n");
        return;
    }
    g.logOffset = 0;
}

void CloseLogReader() {
    if (g.logReader != INVALID_HANDLE_VALUE) {
        CloseHandle(g.logReader);
        g.logReader = INVALID_HANDLE_VALUE;
    }
}

void ReadLogFile() {
    if (!g.config.loggingEnabled || g.logReader == INVALID_HANDLE_VALUE)
        return;

    LARGE_INTEGER size{};
    if (!GetFileSizeEx(g.logReader, &size)) return;

    // Handle log rotation/truncation.
    if (static_cast<std::uint64_t>(size.QuadPart) < g.logOffset) {
        g.logOffset = 0;
        g.utf8Carry.clear();
    }
    if (static_cast<std::uint64_t>(size.QuadPart) == g.logOffset) return;

    LARGE_INTEGER position{};
    position.QuadPart = static_cast<LONGLONG>(g.logOffset);
    if (!SetFilePointerEx(g.logReader, position, nullptr, FILE_BEGIN)) return;

    std::array<char, 8192> buffer{};
    DWORD bytesRead = 0;
    if (!ReadFile(g.logReader, buffer.data(),
                  static_cast<DWORD>(buffer.size()), &bytesRead, nullptr) ||
        bytesRead == 0)
        return;

    g.logOffset += bytesRead;
    std::string data = g.utf8Carry;
    data.append(buffer.data(), bytesRead);
    g.utf8Carry.clear();

    // Keep a possible incomplete UTF-8 sequence at the end for the next read.
    size_t usable = data.size();
    if (usable > 0) {
        size_t start = usable;
        size_t back = 0;
        while (start > 0 && back < 3 &&
               (static_cast<unsigned char>(data[start - 1]) & 0xC0) == 0x80) {
            --start;
            ++back;
        }
        if (start > 0) {
            const unsigned char lead =
                static_cast<unsigned char>(data[start - 1]);
            size_t expected = lead < 0x80 ? 1 :
                (lead & 0xE0) == 0xC0 ? 2 :
                (lead & 0xF0) == 0xE0 ? 3 :
                (lead & 0xF8) == 0xF0 ? 4 : 1;
            const size_t have = usable - (start - 1);
            if (expected > have) usable = start - 1;
        }
    }

    if (usable < data.size())
        g.utf8Carry.assign(data.data() + usable, data.size() - usable);

    if (usable > 0)
        AppendLog(Utf8ToWide(data.substr(0, usable)));
}

bool IsProcessAlive() {
    return g.running && g.process.hProcess &&
        WaitForSingleObject(g.process.hProcess, 0) == WAIT_TIMEOUT;
}

void CloseProcessHandles() {
    if (g.process.hThread) {
        CloseHandle(g.process.hThread);
        g.process.hThread = nullptr;
    }
    if (g.process.hProcess) {
        CloseHandle(g.process.hProcess);
        g.process.hProcess = nullptr;
    }
    if (g.job) {
        CloseHandle(g.job);
        g.job = nullptr;
    }
    g.process.dwProcessId = 0;
    g.process.dwThreadId = 0;
    g.running = false;
}

HANDLE CreateProcessJob() {
    HANDLE job = CreateJobObjectW(nullptr, nullptr);
    if (!job) return nullptr;

    if (g.config.stopOnExit) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION info{};
        info.BasicLimitInformation.LimitFlags =
            JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        if (!SetInformationJobObject(job,
                JobObjectExtendedLimitInformation, &info, sizeof(info))) {
            CloseHandle(job);
            return nullptr;
        }
    }
    return job;
}

bool StartProcess() {
    if (g.running) return true;
    if (!g.config.enabled) {
        ShowError(L"Starting sing-box is disabled in launcher.json.");
        return false;
    }

    HANDLE logHandle = INVALID_HANDLE_VALUE;
    HANDLE nullInput = INVALID_HANDLE_VALUE;
    PROCESS_INFORMATION pi{};
    HANDLE job = nullptr;

    try {
        const fs::path workingDirectory = ResolvePath(g.config.workingDirectory);
        if (!fs::exists(workingDirectory) || !fs::is_directory(workingDirectory)) {
            ShowError(L"Working directory does not exist:\r\n" +
                      workingDirectory.wstring());
            return false;
        }

        fs::path executable(g.config.executable);
        if (executable.is_relative()) executable = workingDirectory / executable;
        executable = fs::absolute(executable).lexically_normal();

        if (!fs::exists(executable) || !fs::is_regular_file(executable)) {
            ShowError(L"Executable not found:\r\n" + executable.wstring());
            return false;
        }

        if (g.config.loggingEnabled) {
            const fs::path parent = g.absoluteLogFile.parent_path();
            if (!parent.empty()) fs::create_directories(parent);

            logHandle = CreateFileW(
                g.absoluteLogFile.c_str(), FILE_APPEND_DATA,
                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);

            if (logHandle == INVALID_HANDLE_VALUE)
                throw std::runtime_error("Cannot open configured log file");

            SetHandleInformation(logHandle, HANDLE_FLAG_INHERIT,
                                 HANDLE_FLAG_INHERIT);
        }

        nullInput = CreateFileW(
            L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
            nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);

        if (nullInput == INVALID_HANDLE_VALUE)
            throw std::runtime_error("Cannot open NUL input handle");

        SetHandleInformation(nullInput, HANDLE_FLAG_INHERIT,
                             HANDLE_FLAG_INHERIT);

        std::wstring commandLine = QuoteArgument(executable.wstring());
        for (const auto& arg : g.config.arguments) {
            commandLine.push_back(L' ');
            commandLine += QuoteArgument(arg);
        }

        STARTUPINFOW si{};
        si.cb = sizeof(si);
        si.dwFlags = STARTF_USESHOWWINDOW;
        si.wShowWindow = SW_HIDE;

        if (g.config.loggingEnabled) {
            si.dwFlags |= STARTF_USESTDHANDLES;
            si.hStdInput = nullInput;
            si.hStdOutput = logHandle;
            si.hStdError = logHandle;
        }

        DWORD flags = CREATE_NEW_PROCESS_GROUP | CREATE_SUSPENDED;

        // A console is allocated by the launcher and inherited by sing-box.
        // Do not use CREATE_NO_WINDOW: CTRL_BREAK_EVENT needs a console.
        const BOOL created = CreateProcessW(
            executable.c_str(), commandLine.data(),
            nullptr, nullptr, TRUE, flags, nullptr,
            workingDirectory.c_str(), &si, &pi);

        if (logHandle != INVALID_HANDLE_VALUE) {
            CloseHandle(logHandle);
            logHandle = INVALID_HANDLE_VALUE;
        }
        if (nullInput != INVALID_HANDLE_VALUE) {
            CloseHandle(nullInput);
            nullInput = INVALID_HANDLE_VALUE;
        }

        if (!created) {
            const DWORD error = GetLastError();
            ShowError(L"CreateProcess failed. Error: " +
                      std::to_wstring(error));
            return false;
        }

        job = CreateProcessJob();
        if (!job) {
            const DWORD error = GetLastError();
            TerminateProcess(pi.hProcess, 1);
            WaitForSingleObject(pi.hProcess, 3000);
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
            ShowError(L"CreateJobObject failed. Error: " +
                      std::to_wstring(error));
            return false;
        }

        if (!AssignProcessToJobObject(job, pi.hProcess)) {
            const DWORD error = GetLastError();
            TerminateProcess(pi.hProcess, 1);
            WaitForSingleObject(pi.hProcess, 3000);
            CloseHandle(job);
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
            ShowError(L"AssignProcessToJobObject failed. Error: " +
                      std::to_wstring(error));
            return false;
        }

        g.process = pi;
        g.job = job;
        g.running = true;

        if (ResumeThread(pi.hThread) == static_cast<DWORD>(-1)) {
            const DWORD error = GetLastError();
            TerminateJobObject(job, 1);
            WaitForSingleObject(pi.hProcess, 3000);
            CloseProcessHandles();
            ShowError(L"ResumeThread failed. Error: " +
                      std::to_wstring(error));
            return false;
        }

        AppendLog(L"\r\n========== sing-box started ==========\r\n");
        return true;
    } catch (const std::exception& error) {
        if (logHandle != INVALID_HANDLE_VALUE) CloseHandle(logHandle);
        if (nullInput != INVALID_HANDLE_VALUE) CloseHandle(nullInput);
        ShowError(Utf8ToWide(error.what()));
        return false;
    }
}

bool StopProcess() {
    if (!g.running) return true;

    g.shuttingDown = true;
    UpdateWindow(g.window);

    if (g.config.shutdownMethod == L"terminate") {
        if (g.job) TerminateJobObject(g.job, 0);
    } else {
        // CTRL_BREAK_EVENT is sent to the dedicated process group.
        // Windows does not support reliable targeted CTRL_C_EVENT delivery.
        GenerateConsoleCtrlEvent(CTRL_BREAK_EVENT, g.process.dwProcessId);
        WaitForSingleObject(g.process.hProcess, g.config.timeoutMs);
    }

    bool exited = WaitForSingleObject(g.process.hProcess, 0) == WAIT_OBJECT_0;
    if (!exited && g.config.forceKill && g.job) {
        TerminateJobObject(g.job, 1);
        exited = WaitForSingleObject(g.process.hProcess, 3000) == WAIT_OBJECT_0;
    }

    g.shuttingDown = false;
    if (!exited) {
        ShowError(L"Could not stop sing-box. The process is still running.");
        return false;
    }

    CloseProcessHandles();
    AppendLog(L"\r\n========== sing-box stopped ==========\r\n");
    return true;
}

void DrawRoundedRect(HDC dc, const RECT& r, COLORREF color) {
    HBRUSH brush = CreateSolidBrush(color);
    HPEN pen = CreatePen(PS_NULL, 0, color);
    HGDIOBJ oldBrush = SelectObject(dc, brush);
    HGDIOBJ oldPen = SelectObject(dc, pen);
    const int diameter = r.bottom - r.top;
    RoundRect(dc, r.left, r.top, r.right, r.bottom, diameter, diameter);
    SelectObject(dc, oldBrush);
    SelectObject(dc, oldPen);
    DeleteObject(brush);
    DeleteObject(pen);
}

LRESULT CALLBACK ToggleProc(HWND hwnd, UINT message,
                            WPARAM wParam, LPARAM lParam) {
    switch (message) {
    case WM_PAINT: {
        PAINTSTRUCT ps{};
        HDC dc = BeginPaint(hwnd, &ps);
        RECT client{};
        GetClientRect(hwnd, &client);

        HDC memory = CreateCompatibleDC(dc);
        HBITMAP bitmap = CreateCompatibleBitmap(
            dc, client.right - client.left, client.bottom - client.top);
        HGDIOBJ oldBitmap = SelectObject(memory, bitmap);

        FillRect(memory, &client, GetSysColorBrush(COLOR_BTNFACE));

        constexpr int width = 54;
        constexpr int height = 30;
        const int x = (client.right - width) / 2;
        const int y = (client.bottom - height) / 2;
        RECT track{x, y, x + width, y + height};

        DrawRoundedRect(memory, track,
            g.running ? RGB(22, 163, 96) : RGB(145, 145, 145));

        constexpr int knob = 22;
        const int knobX = g.running ? x + width - knob - 4 : x + 4;
        const int knobY = y + 4;

        HBRUSH white = CreateSolidBrush(RGB(255, 255, 255));
        HGDIOBJ oldBrush = SelectObject(memory, white);
        HGDIOBJ oldPen = SelectObject(memory, GetStockObject(NULL_PEN));
        Ellipse(memory, knobX, knobY, knobX + knob, knobY + knob);
        SelectObject(memory, oldPen);
        SelectObject(memory, oldBrush);
        DeleteObject(white);

        BitBlt(dc, 0, 0, client.right, client.bottom,
               memory, 0, 0, SRCCOPY);
        SelectObject(memory, oldBitmap);
        DeleteObject(bitmap);
        DeleteDC(memory);
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_ERASEBKGND:
        return 1;
    case WM_LBUTTONUP:
        if (!g.shuttingDown && g.config.enabled)
            SendMessageW(GetParent(hwnd), WM_COMMAND,
                         MAKEWPARAM(1001, BN_CLICKED),
                         reinterpret_cast<LPARAM>(hwnd));
        return 0;
    case WM_KEYDOWN:
        if (wParam == VK_SPACE || wParam == VK_RETURN) {
            SendMessageW(hwnd, WM_LBUTTONUP, 0, 0);
            return 0;
        }
        break;
    case WM_ENABLE:
        InvalidateRect(hwnd, nullptr, TRUE);
        return 0;
    }
    return DefWindowProcW(hwnd, message, wParam, lParam);
}

void AddTrayIcon() {
    if (g.trayAdded) return;

    g.tray = {};
    g.tray.cbSize = sizeof(g.tray);
    g.tray.hWnd = g.window;
    g.tray.uID = 1;
    g.tray.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
    g.tray.uCallbackMessage = kTrayMessage;
    g.tray.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
    wcscpy_s(g.tray.szTip, L"sing-box Launcher");

    if (Shell_NotifyIconW(NIM_ADD, &g.tray)) {
        g.tray.uVersion = NOTIFYICON_VERSION_4;
        Shell_NotifyIconW(NIM_SETVERSION, &g.tray);
        g.trayAdded = true;
    }
}

void RemoveTrayIcon() {
    if (!g.trayAdded) return;
    Shell_NotifyIconW(NIM_DELETE, &g.tray);
    g.trayAdded = false;
}

void UpdateTrayIcon() {
    if (!g.trayAdded) return;
    wcscpy_s(g.tray.szTip,
        g.running ? L"sing-box - Running" : L"sing-box - Stopped");
    Shell_NotifyIconW(NIM_MODIFY, &g.tray);
}

void UpdateUI() {
    if (!g.window) return;

    if (g.toggle) {
        EnableWindow(g.toggle, !g.shuttingDown && g.config.enabled);
        InvalidateRect(g.toggle, nullptr, TRUE);
    }
    if (g.status) {
        SetWindowTextW(g.status,
            g.shuttingDown ? L"Stopping..." :
            g.running ? L"Running" :
            g.config.enabled ? L"Stopped" : L"Disabled");
    }
    if (g.title) {
        SetWindowTextW(g.title,
            g.running ? L"sing-box is running" : L"sing-box is stopped");
    }
    UpdateTrayIcon();
}

void LayoutControls(HWND hwnd) {
    RECT rc{};
    GetClientRect(hwnd, &rc);
    const int width = rc.right;
    const int height = rc.bottom;

    if (g.title) MoveWindow(g.title, 24, 18, width - 48, 28, TRUE);
    if (g.status) MoveWindow(g.status, 24, 54, 180, 24, TRUE);
    if (g.toggle) MoveWindow(g.toggle, width - 100, 28, 70, 42, TRUE);

    const int logTop = 112;
    if (g.log) MoveWindow(g.log, 20, logTop,
        std::max(100, width - 40), std::max(80, height - logTop - 58), TRUE);
    if (g.clearButton) MoveWindow(g.clearButton, 20, height - 42, 100, 28, TRUE);
    if (g.autoScrollButton) MoveWindow(
        g.autoScrollButton, 132, height - 42, 130, 28, TRUE);
}

void ShowFromTray() {
    ShowWindow(g.window, SW_RESTORE);
    SetForegroundWindow(g.window);
}

void ShowTrayMenu() {
    HMENU menu = CreatePopupMenu();
    if (!menu) return;

    AppendMenuW(menu, MF_STRING, kMenuShow, L"Open sing-box Launcher");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, g.running ? MF_GRAYED : MF_STRING,
                kMenuStart, L"Start sing-box");
    AppendMenuW(menu, g.running ? MF_STRING : MF_GRAYED,
                kMenuStop, L"Stop sing-box");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, kMenuExit, L"Exit");

    POINT point{};
    GetCursorPos(&point);
    SetForegroundWindow(g.window);
    TrackPopupMenu(menu, TPM_RIGHTBUTTON | TPM_BOTTOMALIGN | TPM_LEFTALIGN,
                   point.x, point.y, 0, g.window, nullptr);
    DestroyMenu(menu);
    PostMessageW(g.window, WM_NULL, 0, 0);
}

void ExitApplication() {
    if (g.running && g.config.stopOnExit && !StopProcess())
        return;

    g.exitRequested = true;
    RemoveTrayIcon();
    DestroyWindow(g.window);
}

LRESULT CALLBACK WindowProc(HWND hwnd, UINT message,
                            WPARAM wParam, LPARAM lParam) {
    switch (message) {
    case WM_CREATE: {
        g.window = hwnd;

        g.title = CreateWindowExW(0, L"STATIC", L"sing-box is stopped",
            WS_CHILD | WS_VISIBLE, 24, 18, 400, 28,
            hwnd, nullptr, nullptr, nullptr);
        g.status = CreateWindowExW(0, L"STATIC", L"Stopped",
            WS_CHILD | WS_VISIBLE, 24, 54, 180, 24,
            hwnd, nullptr, nullptr, nullptr);
        g.toggle = CreateWindowExW(0, kToggleClass, L"",
            WS_CHILD | WS_VISIBLE | WS_TABSTOP, 0, 0, 70, 42,
            hwnd, reinterpret_cast<HMENU>(1001),
            GetModuleHandleW(nullptr), nullptr);
        g.log = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"",
            WS_CHILD | WS_VISIBLE | ES_MULTILINE | ES_READONLY |
            ES_AUTOVSCROLL | WS_VSCROLL | ES_NOHIDESEL,
            20, 112, 500, 300, hwnd, nullptr, nullptr, nullptr);
        g.clearButton = CreateWindowExW(0, L"BUTTON", L"Clear logs",
            WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
            20, 0, 100, 28, hwnd, reinterpret_cast<HMENU>(1003),
            nullptr, nullptr);
        g.autoScrollButton = CreateWindowExW(0, L"BUTTON", L"Auto-scroll",
            WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX,
            132, 0, 130, 28, hwnd, reinterpret_cast<HMENU>(1004),
            nullptr, nullptr);

        HFONT guiFont = static_cast<HFONT>(GetStockObject(DEFAULT_GUI_FONT));
        HFONT monoFont = static_cast<HFONT>(GetStockObject(ANSI_FIXED_FONT));
        for (HWND control : {g.title, g.status, g.clearButton, g.autoScrollButton})
            SendMessageW(control, WM_SETFONT, reinterpret_cast<WPARAM>(guiFont), TRUE);
        SendMessageW(g.log, WM_SETFONT, reinterpret_cast<WPARAM>(monoFont), TRUE);
        SendMessageW(g.autoScrollButton, BM_SETCHECK,
                     g.autoScroll ? BST_CHECKED : BST_UNCHECKED, 0);

        LayoutControls(hwnd);
        OpenLogReader();
        SetTimer(hwnd, kTimerId, g.config.pollIntervalMs, nullptr);
        AddTrayIcon();
        UpdateUI();
        return 0;
    }
    case WM_SIZE:
        if (wParam == SIZE_MINIMIZED && g.config.minimizeToTray) {
            AddTrayIcon();
            ShowWindow(hwnd, SW_HIDE);
            return 0;
        }
        LayoutControls(hwnd);
        return 0;

    case WM_COMMAND:
        switch (LOWORD(wParam)) {
        case 1001:
            if (!g.running) StartProcess();
            else StopProcess();
            UpdateUI();
            return 0;
        case 1003:
            SetWindowTextW(g.log, L"");
            return 0;
        case 1004:
            g.autoScroll = SendMessageW(
                g.autoScrollButton, BM_GETCHECK, 0, 0) == BST_CHECKED;
            return 0;
        case kMenuShow:
            ShowFromTray();
            return 0;
        case kMenuStart:
            StartProcess();
            UpdateUI();
            return 0;
        case kMenuStop:
            StopProcess();
            UpdateUI();
            return 0;
        case kMenuExit:
            ExitApplication();
            return 0;
        }
        break;

    case kTrayMessage: {
        const UINT event = LOWORD(lParam);
        if (event == WM_LBUTTONDBLCLK || event == NIN_SELECT)
            ShowFromTray();
        else if (event == WM_RBUTTONUP || event == WM_CONTEXTMENU)
            ShowTrayMenu();
        return 0;
    }

    case WM_TIMER:
        if (wParam == kTimerId) {
            ReadLogFile();
            if (g.running && !IsProcessAlive()) {
                CloseProcessHandles();
                AppendLog(L"\r\n========== sing-box exited ==========\r\n");
                UpdateUI();
            }
        }
        return 0;

    case WM_CLOSE:
        if (!g.exitRequested && g.config.minimizeToTray) {
            AddTrayIcon();
            ShowWindow(hwnd, SW_HIDE);
            return 0;
        }
        ExitApplication();
        return 0;

    case WM_QUERYENDSESSION:
        return TRUE;

    case WM_ENDSESSION:
        if (wParam && g.running && g.config.stopOnExit)
            StopProcess();
        return 0;

    case WM_DESTROY:
        KillTimer(hwnd, kTimerId);
        RemoveTrayIcon();
        CloseLogReader();
        if (g.running) CloseProcessHandles();
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, message, wParam, lParam);
}
} // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int showCommand) {
    try {
        g.baseDirectory = GetExecutableDirectory();
    } catch (const std::exception& error) {
        MessageBoxA(nullptr, error.what(), "sing-box Launcher",
                    MB_OK | MB_ICONERROR);
        return 1;
    }

    if (!LoadConfig()) return 1;

    WNDCLASSW toggleClass{};
    toggleClass.lpfnWndProc = ToggleProc;
    toggleClass.hInstance = instance;
    toggleClass.lpszClassName = kToggleClass;
    toggleClass.hCursor = LoadCursorW(nullptr, IDC_HAND);
    toggleClass.hbrBackground = GetSysColorBrush(COLOR_BTNFACE);
    if (!RegisterClassW(&toggleClass)) return 1;

    INITCOMMONCONTROLSEX controls{sizeof(controls), ICC_STANDARD_CLASSES};
    InitCommonControlsEx(&controls);

    WNDCLASSW windowClass{};
    windowClass.lpfnWndProc = WindowProc;
    windowClass.hInstance = instance;
    windowClass.lpszClassName = kWindowClass;
    windowClass.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    windowClass.hbrBackground = GetSysColorBrush(COLOR_BTNFACE);
    if (!RegisterClassW(&windowClass)) return 1;

    HWND hwnd = CreateWindowExW(
        0, kWindowClass, L"sing-box Launcher",
        WS_OVERLAPPEDWINDOW,
        CW_USEDEFAULT, CW_USEDEFAULT, 680, 540,
        nullptr, nullptr, instance, nullptr);
    if (!hwnd) return 1;

    ShowWindow(hwnd, showCommand);
    UpdateWindow(hwnd);

    MSG message{};
    while (GetMessageW(&message, nullptr, 0, 0) > 0) {
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }
    return static_cast<int>(message.wParam);
}
