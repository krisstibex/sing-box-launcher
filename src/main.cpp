#include <windows.h>
#include <commctrl.h>
#include <shellapi.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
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
constexpr UINT kStopDoneMessage = WM_APP + 2;
constexpr UINT kHideToTrayMessage = WM_APP + 3;
constexpr UINT_PTR kTimerId = 1;
constexpr UINT kPollIntervalMs = 300;  // 日志刷新/进程检测间隔

constexpr int kMenuShow = 2001;
constexpr int kMenuStart = 2002;
constexpr int kMenuStop = 2003;
constexpr int kMenuExit = 2004;

constexpr size_t kMaxLogChars = 400000;               // 日志框最大字符数
constexpr std::uint64_t kMaxCatchUpBytes = 256 * 1024; // 单次最多追赶的日志量
constexpr std::uint64_t kInitialTailBytes = 64 * 1024; // 启动时只读日志尾部
constexpr ULONGLONG kTrayRetryMs = 3000;

// 与 launcher.json 一一对应的扁平配置。
struct Config {
    std::wstring executable = L"sing-box.exe";
    std::vector<std::wstring> arguments = {L"run", L"-c", L"config.json"};
    std::wstring workingDirectory = L".";
    bool showConsole = false;

    std::wstring logFile = L"sing-box.log";  // 为空表示不记录日志
    bool autoScroll = true;

    bool minimizeToTray = true;
    bool stopOnExit = true;
    DWORD stopTimeoutMs = 5000;              // 0 = 立即强制结束

    bool loggingEnabled = true;              // 由 logFile 是否为空推导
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
    std::wstring startupNotice;  // 启动时需要显示在日志框里的提示
    fs::path baseDirectory;
    fs::path absoluteLogFile;

    PROCESS_INFORMATION process{};
    HANDLE job = nullptr;

    NOTIFYICONDATAW tray{};
    HICON iconRunning = nullptr;
    HICON iconStopped = nullptr;
    UINT taskbarCreated = 0;
    UINT activateMessage = 0;  // 第二个实例用它唤起已运行的实例
    ULONGLONG trayRetryTick = 0;
    bool trayAdded = false;
    bool trayV4 = false;
    bool menuOpen = false;
    bool togglePressed = false;

    bool running = false;
    bool shuttingDown = false;
    bool exitRequested = false;
    bool exitAfterStop = false;
    bool autoScroll = true;

    HANDLE logReader = INVALID_HANDLE_VALUE;
    std::uint64_t logOffset = 0;
    std::string utf8Carry;
    bool logNeedsAlign = false;
    bool logLastCR = false;
    size_t logLength = 0;
};

App g;

void UpdateUI();
void UpdateTrayIcon();
void AddTrayIcon();
void RemoveTrayIcon();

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

// EDIT 控件只认 \r\n；sing-box 写出的是 \n，需要转换。同时去掉 NUL，
// 否则 EM_REPLACESEL 会在 NUL 处截断整段文本。
std::wstring NormalizeNewlines(const std::wstring& in) {
    std::wstring out;
    out.reserve(in.size() + in.size() / 16);
    for (wchar_t ch : in) {
        if (ch == L'\0') continue;
        if (ch == L'\r') {
            out += L"\r\n";
            g.logLastCR = true;
        } else if (ch == L'\n') {
            if (!g.logLastCR) out += L"\r\n";
            g.logLastCR = false;
        } else {
            g.logLastCR = false;
            out.push_back(ch);
        }
    }
    return out;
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
    // 窗口隐藏到托盘时不能把它当 owner，否则对话框可能躲在后面。
    HWND owner = (g.window && IsWindowVisible(g.window) && !IsIconic(g.window))
        ? g.window : nullptr;
    MessageBoxW(owner, message.c_str(), L"sing-box Launcher",
                MB_OK | MB_ICONERROR | MB_SETFOREGROUND);
}

// 程序同目录下没有配置文件时自动生成的默认配置。
// 注释仅用英文，避免源码编码不同导致生成的文件乱码。
constexpr char kDefaultConfig[] = R"JSON({
    // Program to launch. A relative path is resolved against "working_directory".
    "executable": "sing-box.exe",

    // Command-line arguments passed to the program.
    "arguments": ["run", "-c", "config.json"],

    // Working directory. A relative path is resolved against this launcher's folder.
    "working_directory": ".",

    // Show the program's own console window.
    "show_console": false,

    // File that receives the program's output and is shown in the launcher.
    // Use "" to disable logging.
    "log_file": "sing-box.log",

    // Keep the log view scrolled to the newest line.
    "auto_scroll": true,

    // Closing or minimizing the window hides it to the tray.
    "minimize_to_tray": true,

    // Stop the program when the launcher exits.
    "stop_on_exit": true,

    // On stop: ask the program to exit and wait this many milliseconds,
    // then kill it. 0 = kill immediately.
    "stop_timeout_ms": 5000
}
)JSON";

bool WriteTextFile(const fs::path& path, const std::string& text) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) return false;
    out.write(text.data(), static_cast<std::streamsize>(text.size()));
    return static_cast<bool>(out);
}

// 旧版嵌套格式（application/startup/shutdown/launcher/logging）-> 新版扁平格式。
std::string MigrateLegacyConfig(const json& old) {
    const json application = old.value("application", json::object());
    const json startup = old.value("startup", json::object());
    const json shutdown = old.value("shutdown", json::object());
    const json launcher = old.value("launcher", json::object());
    const json logging = old.value("logging", json::object());

    nlohmann::ordered_json out;
    out["executable"] = application.value("executable", "sing-box.exe");
    out["arguments"] = application.value("arguments", json::array());
    out["working_directory"] = application.value("working_directory", ".");
    out["show_console"] = startup.value("show_console", false);
    out["log_file"] = logging.value("enabled", true)
        ? logging.value("file", "sing-box.log") : std::string();
    out["auto_scroll"] = logging.value("auto_scroll", true);
    out["minimize_to_tray"] = launcher.value("minimize_to_tray", true);
    out["stop_on_exit"] = launcher.value("stop_on_exit", true);
    out["stop_timeout_ms"] =
        shutdown.value("method", "ctrl_c") == "terminate"
            ? 0 : shutdown.value("timeout_ms", 5000);
    return out.dump(4) + "\n";
}

bool LoadConfig() {
    const fs::path path = g.baseDirectory / L"launcher.json";
    try {
        std::string text;
        std::error_code ec;

        if (!fs::exists(path, ec)) {
            // 没有配置文件：生成默认配置；写入失败（只读目录等）则仅在内存中使用默认值。
            text = kDefaultConfig;
            g.startupNotice += WriteTextFile(path, text)
                ? L"[Launcher] launcher.json not found - a default one was created.\r\n"
                : L"[Launcher] launcher.json not found and could not be created; using defaults.\r\n";
        } else {
            std::ifstream stream(path, std::ios::binary);
            if (!stream) throw std::runtime_error("Cannot open file");
            text.assign(std::istreambuf_iterator<char>(stream),
                        std::istreambuf_iterator<char>());
            if (text.size() >= 3 && text.compare(0, 3, "\xEF\xBB\xBF") == 0)
                text.erase(0, 3);  // UTF-8 BOM
        }

        // 允许 // 和 /* */ 注释（需要 json.hpp >= 3.9）。
        json root = json::parse(text, nullptr, true, true);
        if (!root.is_object())
            throw std::runtime_error("The file must contain a JSON object");

        if (root.contains("application")) {
            // 检测到旧版格式：自动迁移，并把旧文件备份为 launcher.json.bak。
            const std::string migrated = MigrateLegacyConfig(root);
            root = json::parse(migrated);
            std::error_code copyError;
            fs::copy_file(path, fs::path(path.wstring() + L".bak"),
                          fs::copy_options::overwrite_existing, copyError);
            g.startupNotice += WriteTextFile(path, migrated)
                ? L"[Launcher] Old launcher.json upgraded to the new format (backup: launcher.json.bak).\r\n"
                : L"[Launcher] Old launcher.json was read but could not be upgraded on disk.\r\n";
        }

        Config config;  // 以默认值为起点，缺失的键保持默认
        config.executable = JsonString(root, "executable", "sing-box.exe");
        config.workingDirectory = JsonString(root, "working_directory", ".");
        config.showConsole = root.value("show_console", false);
        config.logFile = JsonString(root, "log_file", "sing-box.log");
        config.loggingEnabled = !config.logFile.empty();
        config.autoScroll = root.value("auto_scroll", true);
        config.minimizeToTray = root.value("minimize_to_tray", true);
        config.stopOnExit = root.value("stop_on_exit", true);
        config.stopTimeoutMs = static_cast<DWORD>(
            std::clamp<long long>(root.value("stop_timeout_ms", 5000LL), 0, 600000));

        if (root.contains("arguments")) {
            const json& args = root.at("arguments");
            if (!args.is_array())
                throw std::runtime_error("\"arguments\" must be an array of strings");
            config.arguments.clear();
            for (const auto& arg : args) {
                if (!arg.is_string())
                    throw std::runtime_error("\"arguments\" must be an array of strings");
                config.arguments.push_back(Utf8ToWide(arg.get<std::string>()));
            }
        }

        if (config.executable.empty())
            throw std::runtime_error("\"executable\" cannot be empty");

        g.config = std::move(config);
        g.absoluteLogFile = g.config.loggingEnabled
            ? ResolvePath(g.config.logFile) : fs::path();
        g.autoScroll = g.config.autoScroll;
        return true;
    } catch (const std::exception& error) {
        ShowError(L"Invalid launcher.json:\r\n" + path.wstring() +
                  L"\r\n\r\n" + Utf8ToWide(error.what()));
        return false;
    }
}

void AppendLog(const std::wstring& text) {
    if (!g.log || text.empty()) return;

    SendMessageW(g.log, WM_SETREDRAW, FALSE, 0);
    int firstVisible = static_cast<int>(
        SendMessageW(g.log, EM_GETFIRSTVISIBLELINE, 0, 0));

    // 超出上限：删掉前一半（按行），而不是整框清空。
    if (g.logLength + text.size() > kMaxLogChars) {
        const int lines = static_cast<int>(
            SendMessageW(g.log, EM_GETLINECOUNT, 0, 0));
        const int cutLine = lines / 2;
        const int cut = static_cast<int>(
            SendMessageW(g.log, EM_LINEINDEX, cutLine, 0));
        if (cut > 0) {
            SendMessageW(g.log, EM_SETSEL, 0, cut);
            SendMessageW(g.log, EM_REPLACESEL, FALSE,
                         reinterpret_cast<LPARAM>(L""));
            firstVisible = std::max(0, firstVisible - cutLine);
        }
        g.logLength = static_cast<size_t>(GetWindowTextLengthW(g.log));
    }

    SendMessageW(g.log, EM_SETSEL, static_cast<WPARAM>(g.logLength),
                 static_cast<LPARAM>(g.logLength));
    SendMessageW(g.log, EM_REPLACESEL, FALSE,
                 reinterpret_cast<LPARAM>(text.c_str()));
    g.logLength += text.size();

    // 必须先恢复重绘再滚动：重绘关闭期间 EDIT 的滚动请求不会真正生效，
    // 这是上一版自动滚动失效的原因。
    SendMessageW(g.log, WM_SETREDRAW, TRUE, 0);

    if (g.autoScroll) {
        SendMessageW(g.log, WM_VSCROLL, SB_BOTTOM, 0);
    } else {
        // 关闭自动滚动时保持用户当前的阅读位置。
        const int now = static_cast<int>(
            SendMessageW(g.log, EM_GETFIRSTVISIBLELINE, 0, 0));
        if (now != firstVisible)
            SendMessageW(g.log, EM_LINESCROLL, 0, firstVisible - now);
    }
    InvalidateRect(g.log, nullptr, FALSE);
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

    // 只显示日志尾部，避免启动时把巨大的历史日志全部塞进编辑框。
    g.logOffset = 0;
    LARGE_INTEGER size{};
    if (GetFileSizeEx(g.logReader, &size) &&
        static_cast<std::uint64_t>(size.QuadPart) > kInitialTailBytes) {
        g.logOffset = static_cast<std::uint64_t>(size.QuadPart) - kInitialTailBytes;
        g.logNeedsAlign = true;
    }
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
    const std::uint64_t fileSize = static_cast<std::uint64_t>(size.QuadPart);

    // Handle log rotation/truncation.
    if (fileSize < g.logOffset) {
        g.logOffset = 0;
        g.utf8Carry.clear();
    }
    if (fileSize == g.logOffset) return;

    // 积压太多（例如窗口隐藏期间）时只追最近一段，防止界面卡死。
    if (fileSize - g.logOffset > kMaxCatchUpBytes) {
        g.logOffset = fileSize - kMaxCatchUpBytes;
        g.utf8Carry.clear();
        g.logNeedsAlign = true;
    }

    LARGE_INTEGER position{};
    position.QuadPart = static_cast<LONGLONG>(g.logOffset);
    if (!SetFilePointerEx(g.logReader, position, nullptr, FILE_BEGIN)) return;

    static std::array<char, 65536> buffer;
    std::string data = std::move(g.utf8Carry);
    g.utf8Carry.clear();

    // 一次 tick 读到 EOF（原来每次只读 8KB，日志量大时会越拖越慢）。
    std::uint64_t remaining = fileSize - g.logOffset;
    while (remaining > 0) {
        const DWORD toRead = static_cast<DWORD>(
            std::min<std::uint64_t>(remaining, buffer.size()));
        DWORD bytesRead = 0;
        if (!ReadFile(g.logReader, buffer.data(), toRead, &bytesRead, nullptr) ||
            bytesRead == 0)
            break;
        data.append(buffer.data(), bytesRead);
        g.logOffset += bytesRead;
        remaining -= bytesRead;
    }

    // 从文件中间开始读时，丢弃开头被截断的 UTF-8 续字节。
    if (g.logNeedsAlign && !data.empty()) {
        size_t skip = 0;
        while (skip < data.size() &&
               (static_cast<unsigned char>(data[skip]) & 0xC0) == 0x80)
            ++skip;
        data.erase(0, skip);
        g.logNeedsAlign = false;
    }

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
        AppendLog(NormalizeNewlines(Utf8ToWide(data.substr(0, usable))));
}

void ResetLogView() {
    if (g.log) {
        SetWindowTextW(g.log, L"");
        g.logLength = 0;
    }
    g.utf8Carry.clear();
    g.logLastCR = false;
    g.logNeedsAlign = false;

    // 每次启动都重新打开读取句柄。旧句柄在日志文件被删除/重建/目录刚创建时
    // 会指向一个不再增长的旧文件（或根本没打开成功），表现为：日志文件正常，
    // 但界面里只有启动器自己的消息。此时 StartProcess 已保证文件和目录存在。
    CloseLogReader();
    OpenLogReader();
    if (g.logReader != INVALID_HANDLE_VALUE) {
        LARGE_INTEGER size{};
        g.logOffset = GetFileSizeEx(g.logReader, &size)
            ? static_cast<std::uint64_t>(size.QuadPart) : 0;
        g.logNeedsAlign = false;
    }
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
    if (g.running || g.shuttingDown) return g.running;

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

            nullInput = CreateFileW(
                L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);

            if (nullInput == INVALID_HANDLE_VALUE)
                throw std::runtime_error("Cannot open NUL input handle");

            SetHandleInformation(nullInput, HANDLE_FLAG_INHERIT,
                                 HANDLE_FLAG_INHERIT);
        }

        // 每次启动都清空终端视图，并让日志读取位置跳到文件末尾，
        // 这样界面上只显示本次运行的输出。必须在子进程恢复运行之前完成。
        ResetLogView();

        std::wstring commandLine = QuoteArgument(executable.wstring());
        for (const auto& arg : g.config.arguments) {
            commandLine.push_back(L' ');
            commandLine += QuoteArgument(arg);
        }

        STARTUPINFOW si{};
        si.cb = sizeof(si);
        si.dwFlags = STARTF_USESHOWWINDOW;
        // show_console 配置原先从未生效。
        si.wShowWindow = g.config.showConsole ? SW_SHOWNORMAL : SW_HIDE;

        if (g.config.loggingEnabled) {
            si.dwFlags |= STARTF_USESTDHANDLES;
            si.hStdInput = nullInput;
            si.hStdOutput = logHandle;
            si.hStdError = logHandle;
        }

        DWORD flags = CREATE_NEW_PROCESS_GROUP | CREATE_SUSPENDED;

        // The child gets its own (hidden) console. Do not use CREATE_NO_WINDOW:
        // the stop path attaches to that console to deliver CTRL_BREAK_EVENT.
        const BOOL created = CreateProcessW(
            executable.c_str(), commandLine.data(),
            nullptr, nullptr,
            g.config.loggingEnabled ? TRUE : FALSE,
            flags, nullptr, workingDirectory.c_str(), &si, &pi);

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

// ---------------------------------------------------------------------------
// 异步停止：所有阻塞等待都放到工作线程里，UI 线程（含托盘消息）不再被卡住。
// ---------------------------------------------------------------------------
struct StopRequest {
    HWND window = nullptr;
    HANDLE process = nullptr;
    HANDLE job = nullptr;
    DWORD pid = 0;
    bool terminate = false;
    DWORD timeoutMs = 5000;
    bool forceKill = true;
};

// 启动器是 GUI 程序，自己没有控制台，GenerateConsoleCtrlEvent 直接调用会失败
// （原代码每次都白等满 timeout 才强杀）。必须先 AttachConsole 到子进程的控制台。
bool SendCtrlBreak(DWORD pid) {
    FreeConsole();
    if (!AttachConsole(pid)) return false;
    SetConsoleCtrlHandler(nullptr, TRUE);  // 自己忽略 Ctrl 事件
    const BOOL ok = GenerateConsoleCtrlEvent(CTRL_BREAK_EVENT, pid);
    Sleep(100);                            // 给事件投递留一点时间
    FreeConsole();
    SetConsoleCtrlHandler(nullptr, FALSE);
    return ok != FALSE;
}

DWORD WINAPI StopWorker(LPVOID param) {
    std::unique_ptr<StopRequest> req(static_cast<StopRequest*>(param));
    auto exited = [&](DWORD ms) {
        return WaitForSingleObject(req->process, ms) == WAIT_OBJECT_0;
    };

    bool done = exited(0);
    if (!done) {
        if (req->terminate) {
            if (req->job) TerminateJobObject(req->job, 0);
            else TerminateProcess(req->process, 0);
            done = exited(3000);
        } else {
            SendCtrlBreak(req->pid);
            done = exited(req->timeoutMs);
        }
    }
    if (!done && req->forceKill) {
        if (req->job) TerminateJobObject(req->job, 1);
        else TerminateProcess(req->process, 1);
        done = exited(3000);
    }

    HWND window = req->window;
    CloseHandle(req->process);
    if (req->job) CloseHandle(req->job);
    PostMessageW(window, kStopDoneMessage, done ? 1 : 0, 0);
    return 0;
}

void FinishExit() {
    g.exitRequested = true;
    RemoveTrayIcon();
    DestroyWindow(g.window);
}

void BeginStop(bool exitAfter) {
    if (exitAfter) g.exitAfterStop = true;
    if (g.shuttingDown) return;
    if (!g.running) {
        if (g.exitAfterStop) FinishExit();
        return;
    }

    auto request = std::make_unique<StopRequest>();
    request->window = g.window;
    request->pid = g.process.dwProcessId;
    request->terminate = g.config.stopTimeoutMs == 0;
    request->timeoutMs = g.config.stopTimeoutMs;
    request->forceKill = true;  // 超时后总是强制结束，否则进程可能永远停不下来

    // 给工作线程复制一份句柄，避免与 UI 线程关闭句柄产生竞争。
    HANDLE self = GetCurrentProcess();
    if (!DuplicateHandle(self, g.process.hProcess, self, &request->process,
                         SYNCHRONIZE | PROCESS_TERMINATE, FALSE, 0)) {
        ShowError(L"Could not stop sing-box (DuplicateHandle failed).");
        g.exitAfterStop = false;
        return;
    }
    if (g.job)
        DuplicateHandle(self, g.job, self, &request->job, 0, FALSE,
                        DUPLICATE_SAME_ACCESS);

    g.shuttingDown = true;
    UpdateUI();

    HANDLE thread = CreateThread(nullptr, 0, StopWorker, request.get(), 0, nullptr);
    if (!thread) {
        g.shuttingDown = false;
        CloseHandle(request->process);
        if (request->job) CloseHandle(request->job);
        g.exitAfterStop = false;
        UpdateUI();
        ShowError(L"Could not stop sing-box (CreateThread failed).");
        return;
    }
    request.release();  // 由工作线程接管
    CloseHandle(thread);
}

void OnStopDone(bool exited) {
    g.shuttingDown = false;
    if (!exited) {
        g.exitAfterStop = false;
        UpdateUI();
        ShowError(L"Could not stop sing-box. The process is still running.");
        return;
    }

    ReadLogFile();
    CloseProcessHandles();
    AppendLog(L"\r\n========== sing-box stopped ==========\r\n");
    UpdateUI();
    if (g.exitAfterStop) FinishExit();
}

void ExitApplication() {
    if (g.running && g.config.stopOnExit) {
        BeginStop(true);
        return;
    }
    FinishExit();
}

// ---------------------------------------------------------------------------
// 开关控件
// ---------------------------------------------------------------------------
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
    case WM_LBUTTONDOWN:
        // 只有在开关上按下，才允许随后的松开触发切换。
        // 否则从托盘点开窗口时，落在开关上的"松开"会被误当成点击而启动 sing-box。
        if (!g.shuttingDown) {
            g.togglePressed = true;
            SetCapture(hwnd);
        }
        SetFocus(hwnd);
        return 0;
    case WM_LBUTTONUP: {
        const bool wasPressed = g.togglePressed;
        g.togglePressed = false;
        if (GetCapture() == hwnd) ReleaseCapture();

        RECT client{};
        GetClientRect(hwnd, &client);
        const POINT point{static_cast<short>(LOWORD(lParam)),
                          static_cast<short>(HIWORD(lParam))};
        if (wasPressed && PtInRect(&client, point) &&
            !g.shuttingDown)
            SendMessageW(GetParent(hwnd), WM_COMMAND,
                         MAKEWPARAM(1001, BN_CLICKED),
                         reinterpret_cast<LPARAM>(hwnd));
        return 0;
    }
    case WM_CAPTURECHANGED:
        g.togglePressed = false;
        return 0;
    case WM_KEYDOWN:
        if (wParam == VK_SPACE) {
            if (!(lParam & (1 << 30)) && !g.shuttingDown)
                SendMessageW(GetParent(hwnd), WM_COMMAND,
                             MAKEWPARAM(1001, BN_CLICKED),
                             reinterpret_cast<LPARAM>(hwnd));
            return 0;
        }
        break;
    case WM_ENABLE:
        InvalidateRect(hwnd, nullptr, TRUE);
        return 0;
    }
    return DefWindowProcW(hwnd, message, wParam, lParam);
}

// ---------------------------------------------------------------------------
// 托盘
// ---------------------------------------------------------------------------
// 运行时生成圆形状态图标（绿=运行，灰=停止），不再使用通用应用图标。
HICON CreateStatusIcon(COLORREF fill) {
    const int size = std::max(16, GetSystemMetrics(SM_CXSMICON));

    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = size;
    bi.bmiHeader.biHeight = -size;  // top-down
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;

    void* bits = nullptr;
    HDC screen = GetDC(nullptr);
    HBITMAP color = CreateDIBSection(screen, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    ReleaseDC(nullptr, screen);
    HBITMAP mask = CreateBitmap(size, size, 1, 1, nullptr);
    if (!color || !mask || !bits) {
        if (color) DeleteObject(color);
        if (mask) DeleteObject(mask);
        return nullptr;
    }

    auto* pixels = static_cast<std::uint32_t*>(bits);
    const double center = (size - 1) / 2.0;
    const double radius = size / 2.0 - 1.0;
    for (int y = 0; y < size; ++y) {
        for (int x = 0; x < size; ++x) {
            const double d = std::hypot(x - center, y - center);
            const double coverage = std::clamp(radius + 0.5 - d, 0.0, 1.0);
            const std::uint32_t alpha = static_cast<std::uint32_t>(coverage * 255.0);
            std::uint32_t r = GetRValue(fill), gr = GetGValue(fill), b = GetBValue(fill);
            if (d < radius * 0.35) r = gr = b = 255;  // 中间的白点
            pixels[y * size + x] = (alpha << 24) | (r << 16) | (gr << 8) | b;
        }
    }

    ICONINFO info{};
    info.fIcon = TRUE;
    info.hbmColor = color;
    info.hbmMask = mask;
    HICON icon = CreateIconIndirect(&info);
    DeleteObject(color);
    DeleteObject(mask);
    return icon;
}

HICON CurrentTrayIcon() {
    HICON icon = g.running ? g.iconRunning : g.iconStopped;
    return icon ? icon : LoadIconW(nullptr, IDI_APPLICATION);
}

const wchar_t* CurrentTrayTip() {
    return g.shuttingDown ? L"sing-box - Stopping..." :
           g.running ? L"sing-box - Running" : L"sing-box - Stopped";
}

void FillTrayData() {
    g.tray.cbSize = sizeof(g.tray);
    g.tray.hWnd = g.window;
    g.tray.uID = 1;
    // NOTIFYICON_VERSION_4 下必须带 NIF_SHOWTIP，否则不显示悬停提示。
    g.tray.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP | NIF_SHOWTIP;
    g.tray.uCallbackMessage = kTrayMessage;
    g.tray.hIcon = CurrentTrayIcon();
    wcscpy_s(g.tray.szTip, CurrentTrayTip());
}

void AddTrayIcon() {
    if (g.trayAdded || !g.window) return;

    g.tray = {};
    FillTrayData();

    if (!Shell_NotifyIconW(NIM_ADD, &g.tray)) {
        // 图标可能已存在（残留），尝试直接修改；都失败才算失败，稍后由定时器重试。
        if (!Shell_NotifyIconW(NIM_MODIFY, &g.tray)) return;
    }

    g.tray.uVersion = NOTIFYICON_VERSION_4;
    g.trayV4 = Shell_NotifyIconW(NIM_SETVERSION, &g.tray) != FALSE;
    g.trayAdded = true;
}

void RemoveTrayIcon() {
    if (!g.trayAdded) return;
    Shell_NotifyIconW(NIM_DELETE, &g.tray);
    g.trayAdded = false;
}

void UpdateTrayIcon() {
    if (!g.trayAdded) {
        AddTrayIcon();
        return;
    }
    FillTrayData();
    if (!Shell_NotifyIconW(NIM_MODIFY, &g.tray)) {
        // 图标已丢失（例如 Explorer 重启）：重新添加。
        g.trayAdded = false;
        AddTrayIcon();
    }
}

void HideToTray() {
    AddTrayIcon();
    // 托盘图标不可用时绝不隐藏窗口，否则用户无法再打开它。
    if (g.trayAdded) ShowWindow(g.window, SW_HIDE);
}

void UpdateUI() {
    if (!g.window) return;

    if (g.toggle) {
        EnableWindow(g.toggle, !g.shuttingDown);
        InvalidateRect(g.toggle, nullptr, TRUE);
    }
    if (g.status) {
        SetWindowTextW(g.status,
            g.shuttingDown ? L"Stopping..." :
            g.running ? L"Running" : L"Stopped");
    }
    if (g.title) {
        SetWindowTextW(g.title,
            g.shuttingDown ? L"sing-box is stopping" :
            g.running ? L"sing-box is running" : L"sing-box is stopped");
    }
    UpdateTrayIcon();
}

void LayoutControls(HWND hwnd) {
    RECT rc{};
    GetClientRect(hwnd, &rc);
    const int width = rc.right;
    const int height = rc.bottom;

    HDWP dwp = BeginDeferWindowPos(6);
    auto place = [&](HWND control, int x, int y, int w, int h) {
        if (control && dwp)
            dwp = DeferWindowPos(dwp, control, nullptr, x, y, w, h,
                                 SWP_NOZORDER | SWP_NOACTIVATE);
    };

    const int logTop = 112;
    place(g.title, 24, 18, std::max(50, width - 140), 28);
    place(g.status, 24, 54, 180, 24);
    place(g.toggle, width - 100, 28, 70, 42);
    place(g.log, 20, logTop,
          std::max(100, width - 40), std::max(80, height - logTop - 58));
    place(g.clearButton, 20, height - 42, 100, 28);
    place(g.autoScrollButton, 132, height - 42, 130, 28);

    if (dwp) EndDeferWindowPos(dwp);
}

void ShowFromTray() {
    if (!g.window) return;
    ShowWindow(g.window, IsIconic(g.window) ? SW_RESTORE : SW_SHOW);
    SetForegroundWindow(g.window);
    ReadLogFile();  // 隐藏期间暂停了日志刷新，这里补上
}

void ShowTrayMenu() {
    if (g.menuOpen) return;  // 防止 WM_RBUTTONUP / WM_CONTEXTMENU 重复弹出

    HMENU menu = CreatePopupMenu();
    if (!menu) return;

    const UINT startFlag = (g.running || g.shuttingDown) ? MF_GRAYED : MF_STRING;
    const UINT stopFlag = (g.running && !g.shuttingDown) ? MF_STRING : MF_GRAYED;

    AppendMenuW(menu, MF_STRING, kMenuShow, L"Open sing-box Launcher");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, startFlag, kMenuStart, L"Start sing-box");
    AppendMenuW(menu, stopFlag, kMenuStop, L"Stop sing-box");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, kMenuExit, L"Exit");
    SetMenuDefaultItem(menu, kMenuShow, FALSE);

    POINT point{};
    GetCursorPos(&point);
    g.menuOpen = true;
    SetForegroundWindow(g.window);
    TrackPopupMenu(menu, TPM_RIGHTBUTTON | TPM_BOTTOMALIGN | TPM_LEFTALIGN,
                   point.x, point.y, 0, g.window, nullptr);
    g.menuOpen = false;
    DestroyMenu(menu);
    PostMessageW(g.window, WM_NULL, 0, 0);
}

LRESULT CALLBACK WindowProc(HWND hwnd, UINT message,
                            WPARAM wParam, LPARAM lParam) {
    // Explorer 重启后会广播 TaskbarCreated，必须重新添加托盘图标。
    if (g.taskbarCreated && message == g.taskbarCreated) {
        g.trayAdded = false;
        AddTrayIcon();
        return 0;
    }

    // 另一个实例被启动：显示并置前本实例的窗口（无论它是隐藏在托盘还是被最小化）。
    if (g.activateMessage && message == g.activateMessage) {
        ShowFromTray();
        return 0;
    }

    switch (message) {
    case WM_CREATE: {
        g.window = hwnd;

        // 以管理员运行（TUN 模式常见）时，UIPI 会拦截来自普通权限 Explorer 的
        // TaskbarCreated，导致 Explorer 重启后托盘图标永久丢失。显式放行。
        if (g.taskbarCreated)
            ChangeWindowMessageFilterEx(hwnd, g.taskbarCreated, MSGFLT_ALLOW, nullptr);
        if (g.activateMessage)
            ChangeWindowMessageFilterEx(hwnd, g.activateMessage, MSGFLT_ALLOW, nullptr);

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

        // EDIT 默认只容纳约 3 万字符，超出后 EM_REPLACESEL 静默失败，日志"停更"。
        SendMessageW(g.log, EM_SETLIMITTEXT, 1000000, 0);

        HFONT guiFont = static_cast<HFONT>(GetStockObject(DEFAULT_GUI_FONT));
        HFONT monoFont = static_cast<HFONT>(GetStockObject(ANSI_FIXED_FONT));
        for (HWND control : {g.title, g.status, g.clearButton, g.autoScrollButton})
            SendMessageW(control, WM_SETFONT, reinterpret_cast<WPARAM>(guiFont), TRUE);
        SendMessageW(g.log, WM_SETFONT, reinterpret_cast<WPARAM>(monoFont), TRUE);
        SendMessageW(g.autoScrollButton, BM_SETCHECK,
                     g.autoScroll ? BST_CHECKED : BST_UNCHECKED, 0);

        g.iconRunning = CreateStatusIcon(RGB(22, 163, 96));
        g.iconStopped = CreateStatusIcon(RGB(145, 145, 145));

        LayoutControls(hwnd);
        OpenLogReader();
        SetTimer(hwnd, kTimerId, kPollIntervalMs, nullptr);
        AddTrayIcon();
        UpdateUI();
        if (!g.startupNotice.empty()) AppendLog(g.startupNotice);
        return 0;
    }
    case WM_SIZE:
        if (wParam == SIZE_MINIMIZED) {
            // 不在 WM_SIZE 里直接隐藏（重入 + 最小化动画会出问题），投递后处理。
            if (g.config.minimizeToTray)
                PostMessageW(hwnd, kHideToTrayMessage, 0, 0);
            return 0;
        }
        LayoutControls(hwnd);
        return 0;

    case kHideToTrayMessage:
        if (IsIconic(hwnd)) HideToTray();
        return 0;

    case kStopDoneMessage:
        OnStopDone(wParam != 0);
        return 0;

    case WM_COMMAND:
        switch (LOWORD(wParam)) {
        case 1001:
            if (g.shuttingDown) return 0;
            if (!g.running) {
                StartProcess();
                UpdateUI();
            } else {
                BeginStop(false);
            }
            return 0;
        case 1003:
            SetWindowTextW(g.log, L"");
            g.logLength = 0;
            return 0;
        case 1004:
            g.autoScroll = SendMessageW(
                g.autoScrollButton, BM_GETCHECK, 0, 0) == BST_CHECKED;
            if (g.autoScroll)
                SendMessageW(g.log, WM_VSCROLL, SB_BOTTOM, 0);
            return 0;
        case kMenuShow:
            ShowFromTray();
            return 0;
        case kMenuStart:
            if (!g.running && !g.shuttingDown) {
                StartProcess();
                UpdateUI();
            }
            return 0;
        case kMenuStop:
            if (g.running) BeginStop(false);
            return 0;
        case kMenuExit:
            ExitApplication();
            return 0;
        }
        break;

    case kTrayMessage: {
        // v4 回调：LOWORD(lParam) 为事件；若 SETVERSION 失败则 lParam 本身就是事件。
        const UINT event = g.trayV4 ? LOWORD(lParam) : static_cast<UINT>(lParam);
        switch (event) {
        case NIN_SELECT:
        case NIN_KEYSELECT:
        case WM_LBUTTONDBLCLK:
            ShowFromTray();
            break;
        case WM_CONTEXTMENU:
            ShowTrayMenu();
            break;
        case WM_RBUTTONUP:
            // v4 同时会发 WM_CONTEXTMENU，只在非 v4 时处理，避免菜单弹两次。
            if (!g.trayV4) ShowTrayMenu();
            break;
        }
        return 0;
    }

    case WM_TIMER:
        if (wParam == kTimerId) {
            // 窗口隐藏在托盘时不刷新日志框，省 CPU；显示时再补。
            if (IsWindowVisible(hwnd)) ReadLogFile();

            if (g.running && !g.shuttingDown && !IsProcessAlive()) {
                ReadLogFile();
                DWORD code = 0;
                GetExitCodeProcess(g.process.hProcess, &code);
                CloseProcessHandles();
                AppendLog(L"\r\n========== sing-box exited (code " +
                          std::to_wstring(code) + L") ==========\r\n");
                UpdateUI();
            }

            // 托盘图标不在时（启动时 Explorer 未就绪等）定期重试。
            if (!g.trayAdded) {
                const ULONGLONG now = GetTickCount64();
                if (now - g.trayRetryTick >= kTrayRetryMs) {
                    g.trayRetryTick = now;
                    AddTrayIcon();
                }
            }
        }
        return 0;

    case WM_CLOSE:
        if (!g.exitRequested && g.config.minimizeToTray) {
            AddTrayIcon();
            if (g.trayAdded) {
                ShowWindow(hwnd, SW_HIDE);
                return 0;
            }
            // 没有托盘图标就不能藏起来，直接按退出处理。
        }
        ExitApplication();
        return 0;

    case WM_QUERYENDSESSION:
        return TRUE;

    case WM_ENDSESSION:
        // 系统即将关机/注销，没时间优雅停止，直接结束进程树。
        if (wParam && g.running && g.config.stopOnExit && g.job)
            TerminateJobObject(g.job, 0);
        if (wParam) RemoveTrayIcon();
        return 0;

    case WM_DESTROY:
        KillTimer(hwnd, kTimerId);
        RemoveTrayIcon();
        CloseLogReader();
        if (g.running) CloseProcessHandles();
        if (g.iconRunning) { DestroyIcon(g.iconRunning); g.iconRunning = nullptr; }
        if (g.iconStopped) { DestroyIcon(g.iconStopped); g.iconStopped = nullptr; }
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, message, wParam, lParam);
}

void ActivateExistingInstance() {
    // 第一个实例可能还在创建窗口，最多等 3 秒。
    for (int i = 0; i < 30; ++i) {
        HWND existing = FindWindowW(kWindowClass, nullptr);  // 隐藏的窗口也能找到
        if (existing) {
            DWORD pid = 0;
            GetWindowThreadProcessId(existing, &pid);
            AllowSetForegroundWindow(pid);  // 让对方有权把窗口置前
            PostMessageW(existing, g.activateMessage, 0, 0);
            return;
        }
        Sleep(100);
    }
}
} // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int showCommand) {
    // 单实例：必须放在最前面，这样第二个实例不会读写配置、也不会弹任何对话框。
    g.activateMessage = RegisterWindowMessageW(L"sing-box.Launcher.Activate");
    SetLastError(0);
    HANDLE instanceMutex = CreateMutexW(
        nullptr, FALSE, L"Local\\sing-box-launcher.SingleInstance");
    const DWORD mutexError = GetLastError();
    // 已存在；或者对方是管理员权限创建的、本实例无权打开（ACCESS_DENIED），同样视为已运行。
    if (mutexError == ERROR_ALREADY_EXISTS ||
        (!instanceMutex && mutexError == ERROR_ACCESS_DENIED)) {
        ActivateExistingInstance();
        if (instanceMutex) CloseHandle(instanceMutex);
        return 0;
    }

    try {
        g.baseDirectory = GetExecutableDirectory();
    } catch (const std::exception& error) {
        MessageBoxA(nullptr, error.what(), "sing-box Launcher",
                    MB_OK | MB_ICONERROR);
        return 1;
    }

    if (!LoadConfig()) return 1;

    g.taskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");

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
    if (instanceMutex) CloseHandle(instanceMutex);
    return static_cast<int>(message.wParam);
}
