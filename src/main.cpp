#include <windows.h>
#include <commctrl.h>
#include <richedit.h>
#include <shellapi.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cctype>
#include <cstdint>
#include <cstring>
#include <cwchar>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "json.hpp"

using json = nlohmann::json;
namespace fs = std::filesystem;

#ifndef WM_DPICHANGED
#define WM_DPICHANGED 0x02E0
#endif

namespace {
constexpr wchar_t kWindowClass[] = L"sing-box.Launcher.Window";
constexpr wchar_t kLogFontPickerClass[] = L"sing-box.Launcher.LogFontPicker";
constexpr wchar_t kToggleClass[] = L"sing-box.Launcher.Toggle";  // 开关控件
constexpr wchar_t kButtonClass[] = L"sing-box.Launcher.Button";  // 按钮控件
constexpr UINT kTrayMessage = WM_APP + 1;
constexpr UINT kStopDoneMessage = WM_APP + 2;
constexpr UINT kHideToTrayMessage = WM_APP + 3;
constexpr UINT kElevationHandoffMessage = WM_APP + 4;
constexpr UINT_PTR kTimerId = 1;
constexpr UINT kPollIntervalMs = 300;  // 日志刷新/进程检测间隔
constexpr wchar_t kElevatedStartArgument[] = L"--sing-box-launcher-elevated-start";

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
    bool runAsAdmin = true;

    std::wstring logFile;  // 为空表示不写日志文件（与自动生成的 launcher.json 保持一致）
    bool autoScroll = true;
    std::wstring logFont;

    bool exitOnClose = true;
    bool minimizeToTray = true;
    bool stopOnExit = true;
    DWORD stopTimeoutMs = 5000;              // 0 = 立即强制结束

    bool loggingEnabled = false;             // 由 logFile 是否为空推导
};

// 配色。浅色/深色各一套，窗口、控件、日志框都从这里取色。
struct Theme {
    COLORREF bg, panel, panelBorder, text, subtext;
    COLORREF running, warning, trackOff, knob;
    COLORREF buttonFill, buttonHover, buttonPressed, buttonBorder;
    COLORREF logText;
};

const Theme kLightTheme{
    RGB(243, 244, 246), RGB(255, 255, 255), RGB(221, 224, 230), RGB(24, 26, 31), RGB(107, 114, 128),
    RGB(34, 177, 105), RGB(217, 119, 6), RGB(196, 200, 208), RGB(255, 255, 255),
    RGB(255, 255, 255), RGB(240, 241, 244), RGB(228, 230, 235), RGB(214, 218, 225),
    RGB(31, 35, 41)};

const Theme kDarkTheme{
    RGB(30, 31, 35), RGB(22, 23, 26), RGB(52, 54, 61), RGB(235, 236, 240), RGB(152, 157, 168),
    RGB(46, 194, 122), RGB(245, 166, 35), RGB(74, 77, 86), RGB(255, 255, 255),
    RGB(44, 46, 52), RGB(56, 59, 66), RGB(40, 42, 47), RGB(66, 69, 77),
    RGB(214, 217, 224)};

struct LogTheme {
    COLORREF background, text, error, warning, info, debug;
};

const LogTheme kLatteLogTheme{
    RGB(239, 241, 245), RGB(76, 79, 105), RGB(210, 15, 57),
    RGB(254, 100, 11), RGB(30, 102, 245), RGB(156, 160, 176)};

const LogTheme kMochaLogTheme{
    RGB(30, 30, 46), RGB(205, 214, 244), RGB(243, 139, 168),
    RGB(250, 179, 135), RGB(137, 180, 250), RGB(127, 132, 156)};

struct App {
    HWND window = nullptr;
    HWND title = nullptr;
    HWND status = nullptr;
    HWND toggle = nullptr;
    HWND log = nullptr;
    HWND clearButton = nullptr;
    HWND logFontButton = nullptr;
    HWND autoScrollSwitch = nullptr;
    HWND autoScrollLabel = nullptr;

    Config config;
    std::wstring startupNotice;  // 启动时需要显示在日志框里的提示
    fs::path baseDirectory;
    fs::path absoluteLogFile;

    PROCESS_INFORMATION process{};
    HANDLE job = nullptr;
    HANDLE instanceMutex = nullptr;
    bool startAfterElevation = false;

    NOTIFYICONDATAW tray{};
    HICON iconRunning = nullptr;
    HICON iconStopped = nullptr;
    UINT taskbarCreated = 0;
    UINT activateMessage = 0;  // 第二个实例用它唤起已运行的实例

    HINSTANCE instance = nullptr;
    int dpi = 96;

    // 主题与字体
    bool themeReady = false;
    bool dark = false;
    bool taskbarDark = true;
    const Theme* theme = &kLightTheme;
    const LogTheme* logTheme = &kLatteLogTheme;
    HBRUSH bgBrush = nullptr;
    HBRUSH panelBrush = nullptr;
    HBRUSH logBrush = nullptr;
    RECT panelRect{};
    HFONT fontTitle = nullptr;
    HFONT fontBody = nullptr;
    HFONT fontLog = nullptr;
    HMODULE richEditModule = nullptr;
    std::wstring uiFamily = L"Segoe UI";
    std::wstring monoFamily = L"Consolas";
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

    HANDLE processOutputReader = INVALID_HANDLE_VALUE;
    HANDLE logWriter = INVALID_HANDLE_VALUE;
    HANDLE logReader = INVALID_HANDLE_VALUE;
    std::uint64_t logOffset = 0;
    std::string utf8Carry;
    int ansiState = 0;  // StripAnsi 的状态机：0 正常 / 1 刚读到 ESC / 2 在 CSI 序列内
    bool logNeedsAlign = false;
    bool logLastCR = false;
    int logFileAnsiState = 0;  // 写日志文件时去掉转义码用的状态机（与界面显示的状态互相独立）
    size_t logLength = 0;
    size_t logCurrentLineStart = 0;
    std::wstring logCurrentLinePrefix;
};

App g;

int S(int value) { return MulDiv(value, g.dpi, 96); }  // DIP -> 像素

void UpdateUI();
void UpdateTrayIcon();
void AddTrayIcon();
void RemoveTrayIcon();
void AppendLog(const std::wstring& text);

// 把一小段字节转成 UTF-16：优先按 UTF-8，不合法时退回系统代码页。
std::wstring DecodeChunk(const char* data, int size) {
    const int needed = MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS, data, size, nullptr, 0);
    if (needed > 0) {
        std::wstring result(static_cast<size_t>(needed), L'\0');
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, data, size,
                            result.data(), needed);
        return result;
    }
    const int fallback = MultiByteToWideChar(CP_ACP, 0, data, size, nullptr, 0);
    if (fallback <= 0) return L"?";
    std::wstring result(static_cast<size_t>(fallback), L'\0');
    MultiByteToWideChar(CP_ACP, 0, data, size, result.data(), fallback);
    return result;
}

std::wstring Utf8ToWide(const std::string& value) {
    if (value.empty()) return {};
    const int needed = MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS, value.data(),
        static_cast<int>(value.size()), nullptr, 0);
    if (needed > 0) {
        std::wstring result(static_cast<size_t>(needed), L'\0');
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(),
            static_cast<int>(value.size()), result.data(), needed);
        return result;
    }

    // 日志里可能混入非 UTF-8 字节。按行分别解码：只有真正有问题的那一行
    // 才退回系统代码页，其余行保持正常（否则一个坏字节会让整块输出乱码）。
    std::wstring result;
    size_t start = 0;
    while (start < value.size()) {
        size_t end = value.find('\n', start);
        end = end == std::string::npos ? value.size() : end + 1;
        result += DecodeChunk(value.data() + start, static_cast<int>(end - start));
        start = end;
    }
    return result;
}

std::string WideToUtf8(const std::wstring& value) {
    if (value.empty()) return {};
    const int needed = WideCharToMultiByte(
        CP_UTF8, WC_ERR_INVALID_CHARS, value.data(),
        static_cast<int>(value.size()), nullptr, 0, nullptr, nullptr);
    if (needed <= 0) throw std::runtime_error("Could not encode text as UTF-8");
    std::string result(static_cast<size_t>(needed), '\0');
    if (WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, value.data(),
            static_cast<int>(value.size()), result.data(), needed, nullptr, nullptr) <= 0)
        throw std::runtime_error("Could not encode text as UTF-8");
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

// 读取配置项。类型不对时报出具体是哪个键，而不是 nlohmann 的内部错误信息。
template <typename T>
T ConfigValue(const json& object, const char* key, const T& fallback) {
    try {
        return object.value(key, fallback);
    } catch (const json::exception&) {
        throw std::runtime_error(std::string("\"") + key + "\" has the wrong type");
    }
}

std::wstring JsonString(const json& object, const char* key,
                        const std::string& fallback) {
    return Utf8ToWide(ConfigValue<std::string>(object, key, fallback));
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
    // 同时记入日志框：对话框关掉后，失败原因仍然能在日志里找到。
    if (g.log) {
        std::wstring line = message;
        for (size_t p; (p = line.find(L"\r\n")) != std::wstring::npos;)
            line.replace(p, 2, L" ");
        AppendLog(std::wstring(L"[") + L"Launcher" + L"] " + line + L"\r\n");
    }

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

    // Request administrator privileges only when starting sing-box.
    "run_as_admin": true,

    // File that receives the program's output and is shown in the launcher.
    // Use "" to disable log-file output; the built-in viewer still shows process output.
    "log_file": "",

    // Keep the log view scrolled to the newest line.
    "auto_scroll": true,

    // Font family used by the log viewer.
    "log_font": "",

    // true: closing stops sing-box and exits; false: closing only hides to tray.
    "exit_on_close": true,

    // Minimize the window to the tray.
    "minimize_to_tray": true,

    // Stop the program when exiting through the tray menu.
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
    out["run_as_admin"] = true;
    out["log_file"] = logging.value("enabled", true)
        ? logging.value("file", "sing-box.log") : std::string();
    out["auto_scroll"] = logging.value("auto_scroll", true);
    out["log_font"] = old.value("log_font", "");
    out["exit_on_close"] = true;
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
        config.showConsole = ConfigValue<bool>(root, "show_console", false);
        config.runAsAdmin = ConfigValue<bool>(root, "run_as_admin", true);
        config.logFile = JsonString(root, "log_file", "");
        config.loggingEnabled = !config.logFile.empty();
        config.autoScroll = ConfigValue<bool>(root, "auto_scroll", true);
        config.logFont = JsonString(root, "log_font", "");
        config.exitOnClose = ConfigValue<bool>(root, "exit_on_close", true);
        config.minimizeToTray = ConfigValue<bool>(root, "minimize_to_tray", true);
        config.stopOnExit = ConfigValue<bool>(root, "stop_on_exit", true);
        config.stopTimeoutMs = static_cast<DWORD>(std::clamp<long long>(
            ConfigValue<long long>(root, "stop_timeout_ms", 5000LL), 0, 600000));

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
        ShowError(std::wstring(L"Invalid launcher.json:") +
                  L"\r\n" + path.wstring() +
                  L"\r\n\r\n" + Utf8ToWide(error.what()));
        return false;
    }
}

enum class LogLevel {
    Normal,
    Error,
    Warning,
    Info,
    Debug
};

struct LogLevelToken {
    std::wstring_view text;
    LogLevel level;
};

bool IsLogWordCharacter(wchar_t ch) {
    return (ch >= L'a' && ch <= L'z') ||
        (ch >= L'A' && ch <= L'Z') ||
        (ch >= L'0' && ch <= L'9') || ch == L'_';
}

bool MatchesLogToken(std::wstring_view line, size_t position,
                     std::wstring_view token) {
    if (position > 0 && IsLogWordCharacter(line[position - 1])) return false;
    if (position + token.size() < line.size() &&
        IsLogWordCharacter(line[position + token.size()]))
        return false;

    for (size_t i = 0; i < token.size(); ++i) {
        wchar_t ch = line[position + i];
        if (ch >= L'A' && ch <= L'Z') ch += L'a' - L'A';
        if (ch != token[i]) return false;
    }
    return true;
}

LogLevel ClassifyLogLine(std::wstring_view line) {
    static constexpr std::array<LogLevelToken, 8> tokens{{
        {L"fatal", LogLevel::Error},
        {L"panic", LogLevel::Error},
        {L"error", LogLevel::Error},
        {L"warning", LogLevel::Warning},
        {L"warn", LogLevel::Warning},
        {L"info", LogLevel::Info},
        {L"debug", LogLevel::Debug},
        {L"trace", LogLevel::Debug},
    }};

    size_t firstMatch = std::wstring_view::npos;
    LogLevel level = LogLevel::Normal;
    for (const auto& token : tokens) {
        if (token.text.size() > line.size()) continue;
        for (size_t i = 0; i + token.text.size() <= line.size(); ++i) {
            if (i >= firstMatch) break;
            if (MatchesLogToken(line, i, token.text)) {
                firstMatch = i;
                level = token.level;
                break;
            }
        }
    }
    return level;
}

COLORREF LogLevelColor(LogLevel level) {
    switch (level) {
    case LogLevel::Error: return g.logTheme->error;
    case LogLevel::Warning: return g.logTheme->warning;
    case LogLevel::Info: return g.logTheme->info;
    case LogLevel::Debug: return g.logTheme->debug;
    case LogLevel::Normal: return g.logTheme->text;
    }
    return g.logTheme->text;
}

void SetLogSelectionFormat(COLORREF color, bool bold) {
    CHARFORMAT2W format{};
    format.cbSize = sizeof(format);
    format.dwMask = CFM_COLOR | CFM_BOLD | CFM_FACE;
    format.dwEffects = bold ? CFE_BOLD : 0;
    format.crTextColor = color;
    wcscpy_s(format.szFaceName,
             g.monoFamily.substr(0, LF_FACESIZE - 1).c_str());
    SendMessageW(g.log, EM_SETCHARFORMAT, SCF_SELECTION,
                 reinterpret_cast<LPARAM>(&format));
}

// 日志框当前真实字符数，单位与 EM_SETSEL 一致（RichEdit 里一个换行只占 1 个位置，
// 而我们写入的 "\r\n" 是 2 个 wchar_t，不能用 text.size() 累加来推算位置）。
size_t LogControlLength() {
    GETTEXTLENGTHEX request{};
    request.flags = GTL_NUMCHARS;
    request.codepage = 1200;  // UTF-16
    const LRESULT length = SendMessageW(
        g.log, EM_GETTEXTLENGTHEX, reinterpret_cast<WPARAM>(&request), 0);
    return length < 0 ? 0 : static_cast<size_t>(length);
}

void RehighlightLog() {
    if (!g.log) return;

    const int length = GetWindowTextLengthW(g.log);
    if (length <= 0) return;
    std::vector<wchar_t> text(static_cast<size_t>(length) + 1, L'\0');
    const int copied = GetWindowTextW(g.log, text.data(), length + 1);
    if (copied <= 0) return;

    DWORD selectionStart = 0;
    DWORD selectionEnd = 0;
    SendMessageW(g.log, EM_GETSEL,
                 reinterpret_cast<WPARAM>(&selectionStart),
                 reinterpret_cast<LPARAM>(&selectionEnd));
    const int firstVisible = static_cast<int>(
        SendMessageW(g.log, EM_GETFIRSTVISIBLELINE, 0, 0));

    SendMessageW(g.log, WM_SETREDRAW, FALSE, 0);
    SendMessageW(g.log, EM_SETSEL, 0, -1);
    SetLogSelectionFormat(g.logTheme->text, false);

    // GetWindowTextW 可能返回 "\r\n" 或单个 "\r"，而 EM_SETSEL 里换行只占 1 个位置，
    // 所以单独维护 startCp（控件坐标），遇到 "\r\n" 只算 1。
    const std::wstring_view contents(text.data(), static_cast<size_t>(copied));
    size_t start = 0;
    size_t startCp = 0;
    while (start < contents.size()) {
        size_t contentEnd = start;
        while (contentEnd < contents.size() &&
               contents[contentEnd] != L'\r' && contents[contentEnd] != L'\n')
            ++contentEnd;
        size_t end = contentEnd;
        if (end < contents.size()) {
            end += (contents[end] == L'\r' && end + 1 < contents.size() &&
                    contents[end + 1] == L'\n') ? 2 : 1;
        }
        const size_t lineCp = (contentEnd - start) + (end > contentEnd ? 1 : 0);

        const LogLevel level = ClassifyLogLine(
            contents.substr(start, contentEnd - start));
        if (level != LogLevel::Normal) {
            SendMessageW(g.log, EM_SETSEL, static_cast<WPARAM>(startCp),
                         static_cast<LPARAM>(startCp + lineCp));
            SetLogSelectionFormat(LogLevelColor(level),
                                  level == LogLevel::Error ||
                                  level == LogLevel::Warning);
        }
        start = end;
        startCp += lineCp;
    }

    SendMessageW(g.log, EM_SETSEL, static_cast<WPARAM>(startCp),
                 static_cast<LPARAM>(startCp));
    SetLogSelectionFormat(g.logTheme->text, false);
    SendMessageW(g.log, EM_SETSEL,
                 std::min<DWORD>(selectionStart, static_cast<DWORD>(startCp)),
                 std::min<DWORD>(selectionEnd, static_cast<DWORD>(startCp)));
    const int nowVisible = static_cast<int>(
        SendMessageW(g.log, EM_GETFIRSTVISIBLELINE, 0, 0));
    SendMessageW(g.log, WM_SETREDRAW, TRUE, 0);
    if (nowVisible != firstVisible)
        SendMessageW(g.log, EM_LINESCROLL, 0, firstVisible - nowVisible);
    InvalidateRect(g.log, nullptr, FALSE);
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
            g.logCurrentLineStart = g.logCurrentLineStart >= static_cast<size_t>(cut)
                ? g.logCurrentLineStart - static_cast<size_t>(cut) : 0;
            firstVisible = std::max(0, firstVisible - cutLine);
        }
        g.logLength = LogControlLength();
    }

    const size_t insertionStart = g.logLength;
    SendMessageW(g.log, EM_SETSEL, static_cast<WPARAM>(g.logLength),
                 static_cast<LPARAM>(g.logLength));
    SetLogSelectionFormat(g.logTheme->text, false);
    SendMessageW(g.log, EM_REPLACESEL, FALSE,
                 reinterpret_cast<LPARAM>(text.c_str()));

    // 以控件实际长度为准，并由此判断 "\r\n" 在控件里占 1 还是 2 个位置，
    // 保证下面算出的着色区间与 EM_SETSEL 的坐标一致。
    g.logLength = LogControlLength();
    size_t newlineCount = 0;
    for (wchar_t ch : text) if (ch == L'\n') ++newlineCount;
    const size_t realDelta = g.logLength - std::min(g.logLength, insertionStart);
    const size_t shrinkPerNewline =
        (newlineCount > 0 && realDelta == text.size()) ? 0 : 1;
    size_t newlinesSeen = 0;
    auto toCp = [&](size_t textOffset) {
        return insertionStart + textOffset - newlinesSeen * shrinkPerNewline;
    };

    constexpr size_t kMaxLevelPrefixChars = 256;
    size_t offset = 0;
    while (offset < text.size()) {
        const size_t newline = text.find(L'\n', offset);
        const size_t end = newline == std::wstring::npos
            ? text.size() : newline + 1;
        size_t contentEnd = newline == std::wstring::npos ? end : newline;
        if (contentEnd > offset && text[contentEnd - 1] == L'\r')
            --contentEnd;

        const size_t contentLength = contentEnd - offset;
        if (g.logCurrentLinePrefix.size() < kMaxLevelPrefixChars) {
            const size_t prefixLength = std::min(
                contentLength,
                kMaxLevelPrefixChars - g.logCurrentLinePrefix.size());
            g.logCurrentLinePrefix.append(text, offset, prefixLength);
        }

        if (newline != std::wstring::npos) ++newlinesSeen;  // 本行的换行也计入 end

        const LogLevel level = ClassifyLogLine(g.logCurrentLinePrefix);
        if (level != LogLevel::Normal) {
            SendMessageW(g.log, EM_SETSEL,
                         static_cast<WPARAM>(g.logCurrentLineStart),
                         static_cast<LPARAM>(toCp(end)));
            SetLogSelectionFormat(LogLevelColor(level),
                                  level == LogLevel::Error ||
                                  level == LogLevel::Warning);
        }

        if (newline != std::wstring::npos) {
            g.logCurrentLineStart = toCp(end);
            g.logCurrentLinePrefix.clear();
        }
        offset = end;
    }

    SendMessageW(g.log, EM_SETSEL, static_cast<WPARAM>(g.logLength),
                 static_cast<LPARAM>(g.logLength));
    SetLogSelectionFormat(g.logTheme->text, false);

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
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);

    if (g.logReader == INVALID_HANDLE_VALUE) {
        const DWORD error = GetLastError();
        if (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND)
            return;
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

// 去掉 ANSI/VT 转义序列（如 ESC[36m、ESC[0m）。sing-box 在管道里仍会输出颜色码，
// 而 RichEdit 不解析它们：ESC 不可见，只剩 "[36mINFO[0m" 这样的文本，
// 并且 INFO 前面紧贴字母 m，会让 ClassifyLogLine 的整词匹配失败，整行就没有着色。
// 转义序列全是 ASCII，不会和 UTF-8 多字节序列冲突，所以可以在字节层面处理；
// 状态放在 g.ansiState 里，序列被拆在两次读取之间也不会漏。
std::string StripAnsi(const std::string& in, int& state) {
    std::string out;
    out.reserve(in.size());
    for (const char c : in) {
        const unsigned char b = static_cast<unsigned char>(c);
        switch (state) {
        case 0:
            if (b == 0x1B) state = 1;
            else out.push_back(c);
            break;
        case 1:  // ESC 之后：'[' 进入 CSI，其他双字节转义直接丢弃
            state = (b == '[') ? 2 : 0;
            break;
        case 2:  // CSI：参数/中间字节 0x20-0x3F，终止字节 0x40-0x7E
            if (b >= 0x40 && b <= 0x7E) {
                state = 0;
            } else if (b < 0x20 || b > 0x3F) {
                state = 0;  // 非法字节，放弃这个序列并保留该字节
                out.push_back(c);
            }
            break;
        }
    }
    return out;
}

void AppendDecodedLogData(std::string data) {
    data = StripAnsi(data, g.ansiState);
    if (!g.utf8Carry.empty()) {
        std::string combined = std::move(g.utf8Carry);
        g.utf8Carry.clear();
        combined.append(data);
        data = std::move(combined);
    }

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
            const size_t expected = lead < 0x80 ? 1 :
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

void WriteConfiguredLog(const char* data, DWORD size) {
    if (g.logWriter == INVALID_HANDLE_VALUE) return;

    // 日志文件里不保留颜色转义码，用任何编辑器打开都是干净文本。
    const std::string clean = StripAnsi(std::string(data, size), g.logFileAnsiState);
    const DWORD total = static_cast<DWORD>(clean.size());

    DWORD writtenTotal = 0;
    while (writtenTotal < total) {
        DWORD written = 0;
        if (!WriteFile(g.logWriter, clean.data() + writtenTotal, total - writtenTotal,
                       &written, nullptr) || written == 0) {
            const DWORD error = written == 0 ? ERROR_WRITE_FAULT : GetLastError();
            CloseHandle(g.logWriter);
            g.logWriter = INVALID_HANDLE_VALUE;
            AppendLog(std::wstring(L"[Launcher] Could not write the configured log file. Error: ") +
                      std::to_wstring(error) + L"\r\n");
            return;
        }
        writtenTotal += written;
    }
}

void AppendProcessOutput(const char* data, DWORD size) {
    WriteConfiguredLog(data, size);
    AppendDecodedLogData(std::string(data, size));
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
        g.ansiState = 0;
    }
    if (fileSize == g.logOffset) return;

    // 积压太多（例如窗口隐藏期间）时只追最近一段，防止界面卡死。
    if (fileSize - g.logOffset > kMaxCatchUpBytes) {
        g.logOffset = fileSize - kMaxCatchUpBytes;
        g.utf8Carry.clear();
        g.ansiState = 0;
        g.logNeedsAlign = true;
    }

    LARGE_INTEGER position{};
    position.QuadPart = static_cast<LONGLONG>(g.logOffset);
    if (!SetFilePointerEx(g.logReader, position, nullptr, FILE_BEGIN)) return;

    static std::array<char, 65536> buffer;
    std::string data;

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

    AppendDecodedLogData(std::move(data));
}

void ReadProcessOutput() {
    if (g.processOutputReader == INVALID_HANDLE_VALUE) return;

    static std::array<char, 65536> buffer;
    std::uint64_t totalRead = 0;
    auto readAndAppend = [&](DWORD toRead) {
        DWORD bytesRead = 0;
        if (!ReadFile(g.processOutputReader, buffer.data(), toRead,
                      &bytesRead, nullptr)) {
            if (bytesRead > 0) AppendProcessOutput(buffer.data(), bytesRead);
            return bytesRead;
        }
        if (bytesRead > 0) AppendProcessOutput(buffer.data(), bytesRead);
        return bytesRead;
    };

    while (totalRead < kMaxCatchUpBytes) {
        DWORD available = 0;
        if (!PeekNamedPipe(g.processOutputReader, nullptr, 0, nullptr,
                           &available, nullptr)) {
            const DWORD error = GetLastError();
            if (error == ERROR_BROKEN_PIPE) {
                const DWORD bytesRead = readAndAppend(
                    static_cast<DWORD>(buffer.size()));
                if (bytesRead > 0) {
                    totalRead += bytesRead;
                    continue;
                }
                CloseHandle(g.processOutputReader);
                g.processOutputReader = INVALID_HANDLE_VALUE;
                return;
            }

            AppendLog(std::wstring(L"[Launcher] Could not read sing-box output. Error: ") +
                      std::to_wstring(error) + L"\r\n");
            CloseHandle(g.processOutputReader);
            g.processOutputReader = INVALID_HANDLE_VALUE;
            return;
        }
        if (available == 0) return;

        const DWORD toRead = static_cast<DWORD>(
            std::min<std::uint64_t>(
                {available, buffer.size(), kMaxCatchUpBytes - totalRead}));
        const DWORD bytesRead = readAndAppend(toRead);
        if (bytesRead == 0) {
            const DWORD error = GetLastError();
            if (error == ERROR_BROKEN_PIPE) {
                CloseHandle(g.processOutputReader);
                g.processOutputReader = INVALID_HANDLE_VALUE;
                return;
            }
            AppendLog(std::wstring(L"[Launcher] Could not read sing-box output. Error: ") +
                      std::to_wstring(error) + L"\r\n");
            CloseHandle(g.processOutputReader);
            g.processOutputReader = INVALID_HANDLE_VALUE;
            return;
        }
        totalRead += bytesRead;
    }
}

void ResetLogView() {
    if (g.log) {
        SetWindowTextW(g.log, L"");
        g.logLength = 0;
    }
    g.logCurrentLineStart = 0;
    g.logCurrentLinePrefix.clear();
    g.utf8Carry.clear();
    g.ansiState = 0;
    g.logFileAnsiState = 0;
    g.logLastCR = false;
    g.logNeedsAlign = false;

    // 重新打开配置的日志文件并将读取位置移到末尾，避免与下面的进程输出管道重复显示。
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
    if (g.processOutputReader != INVALID_HANDLE_VALUE) {
        CloseHandle(g.processOutputReader);
        g.processOutputReader = INVALID_HANDLE_VALUE;
    }
    if (g.logWriter != INVALID_HANDLE_VALUE) {
        CloseHandle(g.logWriter);
        g.logWriter = INVALID_HANDLE_VALUE;
    }
    if (!g.utf8Carry.empty()) {
        std::string remainder = std::move(g.utf8Carry);
        g.utf8Carry.clear();
        AppendLog(NormalizeNewlines(Utf8ToWide(remainder)));
    }
    if (g.logReader != INVALID_HANDLE_VALUE) {
        LARGE_INTEGER size{};
        if (GetFileSizeEx(g.logReader, &size)) {
            g.logOffset = static_cast<std::uint64_t>(size.QuadPart);
            g.logNeedsAlign = false;
        }
    }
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

bool IsCurrentProcessElevated() {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token))
        throw std::runtime_error(
            "OpenProcessToken failed. Error: " + std::to_string(GetLastError()));

    TOKEN_ELEVATION elevation{};
    DWORD size = sizeof(elevation);
    const BOOL success = GetTokenInformation(
        token, TokenElevation, &elevation, sizeof(elevation), &size);
    const DWORD error = success ? ERROR_SUCCESS : GetLastError();
    CloseHandle(token);
    if (!success)
        throw std::runtime_error(
            "GetTokenInformation failed. Error: " + std::to_string(error));
    return elevation.TokenIsElevated != 0;
}

bool RequestElevationAndRestart() {
    std::vector<wchar_t> path(32768);
    const DWORD length = GetModuleFileNameW(
        nullptr, path.data(), static_cast<DWORD>(path.size()));
    if (length == 0 || length >= path.size())
        throw std::runtime_error("Cannot resolve launcher executable path");

    SHELLEXECUTEINFOW execute{};
    execute.cbSize = sizeof(execute);
    execute.fMask = SEE_MASK_NOCLOSEPROCESS;
    execute.lpVerb = L"runas";
    execute.lpFile = path.data();
    execute.lpParameters = kElevatedStartArgument;
    execute.nShow = SW_SHOWNORMAL;
    if (!ShellExecuteExW(&execute)) {
        const DWORD error = GetLastError();
        if (error == ERROR_CANCELLED) {
            AppendLog(L"[Launcher] Administrator permission request was cancelled.\r\n");
            return false;
        }
        throw std::runtime_error(
            "ShellExecuteEx failed. Error: " + std::to_string(error));
    }

    if (!PostMessageW(g.window, kElevationHandoffMessage, 0, 0)) {
        const DWORD error = GetLastError();
        if (execute.hProcess) {
            TerminateProcess(execute.hProcess, 1);
            WaitForSingleObject(execute.hProcess, 1000);
            CloseHandle(execute.hProcess);
        }
        throw std::runtime_error(
            "Could not hand off to the elevated launcher. Error: " +
            std::to_string(error));
    }

    if (execute.hProcess) CloseHandle(execute.hProcess);
    return true;
}

bool StartProcess() {
    if (g.running || g.shuttingDown) return g.running;

    HANDLE logHandle = INVALID_HANDLE_VALUE;
    HANDLE outputReader = INVALID_HANDLE_VALUE;
    HANDLE outputWriter = INVALID_HANDLE_VALUE;
    HANDLE nullInput = INVALID_HANDLE_VALUE;
    PROCESS_INFORMATION pi{};
    HANDLE job = nullptr;

    try {
        const fs::path workingDirectory = ResolvePath(g.config.workingDirectory);
        if (!fs::exists(workingDirectory) || !fs::is_directory(workingDirectory)) {
            ShowError(std::wstring(L"Working directory does not exist:") + L"\r\n" +
                      workingDirectory.wstring() + L"\r\n\r\n" +
                      L"Check \"working_directory\" in launcher.json.");
            return false;
        }

        fs::path executable(g.config.executable);
        if (executable.is_relative()) executable = workingDirectory / executable;
        executable = fs::absolute(executable).lexically_normal();

        if (!fs::exists(executable) || !fs::is_regular_file(executable)) {
            ShowError(std::wstring(L"Executable not found:") +
                      L"\r\n" + executable.wstring() + L"\r\n\r\n" +
                      L"Check \"executable\" and \"working_directory\" in launcher.json.");
            return false;
        }

        if (g.config.runAsAdmin && !IsCurrentProcessElevated()) {
            RequestElevationAndRestart();
            return false;
        }

        if (g.config.loggingEnabled) {
            const fs::path parent = g.absoluteLogFile.parent_path();
            if (!parent.empty()) fs::create_directories(parent);

            logHandle = CreateFileW(
                g.absoluteLogFile.c_str(), FILE_APPEND_DATA,
                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);

            if (logHandle == INVALID_HANDLE_VALUE) {
                const DWORD openError = GetLastError();
                throw std::runtime_error(
                    "Cannot open configured log file (Windows error " +
                    std::to_string(openError) + "): " +
                    WideToUtf8(g.absoluteLogFile.wstring()));
            }
        }

        SECURITY_ATTRIBUTES pipeSecurity{sizeof(pipeSecurity), nullptr, TRUE};
        if (!CreatePipe(&outputReader, &outputWriter, &pipeSecurity,
                        static_cast<DWORD>(kMaxCatchUpBytes)))
            throw std::runtime_error("Cannot create sing-box output pipe");
        if (!SetHandleInformation(outputReader, HANDLE_FLAG_INHERIT, 0))
            throw std::runtime_error("Cannot configure sing-box output pipe");

        nullInput = CreateFileW(
            L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
            nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (nullInput == INVALID_HANDLE_VALUE)
            throw std::runtime_error("Cannot open NUL input handle");
        if (!SetHandleInformation(nullInput, HANDLE_FLAG_INHERIT,
                                  HANDLE_FLAG_INHERIT))
            throw std::runtime_error("Cannot configure NUL input handle");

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
        si.dwFlags = STARTF_USESHOWWINDOW | STARTF_USESTDHANDLES;
        // show_console 配置原先从未生效。
        si.wShowWindow = g.config.showConsole ? SW_SHOWNORMAL : SW_HIDE;
        si.hStdInput = nullInput;
        si.hStdOutput = outputWriter;
        si.hStdError = outputWriter;

        DWORD flags = CREATE_NEW_PROCESS_GROUP | CREATE_SUSPENDED;

        // The child gets its own (hidden) console. Do not use CREATE_NO_WINDOW:
        // the stop path attaches to that console to deliver CTRL_BREAK_EVENT.
        const BOOL created = CreateProcessW(
            executable.c_str(), commandLine.data(),
            nullptr, nullptr,
            TRUE,
            flags, nullptr, workingDirectory.c_str(), &si, &pi);
        const DWORD createError = created ? ERROR_SUCCESS : GetLastError();

        CloseHandle(outputWriter);
        outputWriter = INVALID_HANDLE_VALUE;
        if (nullInput != INVALID_HANDLE_VALUE) {
            CloseHandle(nullInput);
            nullInput = INVALID_HANDLE_VALUE;
        }

        if (!created) {
            CloseHandle(outputReader);
            outputReader = INVALID_HANDLE_VALUE;
            if (logHandle != INVALID_HANDLE_VALUE) {
                CloseHandle(logHandle);
                logHandle = INVALID_HANDLE_VALUE;
            }
            std::wstring message = std::wstring(L"CreateProcess failed. Error: ") +
                                   std::to_wstring(createError);
            if (createError == ERROR_ELEVATION_REQUIRED)
                message += std::wstring(L"\r\n\r\n") +
                    L"This program requires administrator rights. Set \"run_as_admin\" to true in launcher.json.";
            ShowError(message);
            return false;
        }

        job = CreateProcessJob();
        if (!job) {
            const DWORD error = GetLastError();
            TerminateProcess(pi.hProcess, 1);
            WaitForSingleObject(pi.hProcess, 3000);
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
            CloseHandle(outputReader);
            outputReader = INVALID_HANDLE_VALUE;
            if (logHandle != INVALID_HANDLE_VALUE) {
                CloseHandle(logHandle);
                logHandle = INVALID_HANDLE_VALUE;
            }
            ShowError(std::wstring(L"CreateJobObject failed. Error: ") +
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
            CloseHandle(outputReader);
            outputReader = INVALID_HANDLE_VALUE;
            if (logHandle != INVALID_HANDLE_VALUE) {
                CloseHandle(logHandle);
                logHandle = INVALID_HANDLE_VALUE;
            }
            ShowError(std::wstring(L"AssignProcessToJobObject failed. Error: ") +
                      std::to_wstring(error));
            return false;
        }

        g.process = pi;
        g.job = job;
        g.processOutputReader = outputReader;
        outputReader = INVALID_HANDLE_VALUE;
        g.logWriter = logHandle;
        logHandle = INVALID_HANDLE_VALUE;
        g.running = true;

        if (ResumeThread(pi.hThread) == static_cast<DWORD>(-1)) {
            const DWORD error = GetLastError();
            TerminateJobObject(job, 1);
            WaitForSingleObject(pi.hProcess, 3000);
            CloseProcessHandles();
            ShowError(std::wstring(L"ResumeThread failed. Error: ") +
                      std::to_wstring(error));
            return false;
        }

        AppendLog(L"\r\n========== sing-box started ==========\r\n");
        return true;
    } catch (const std::exception& error) {
        if (logHandle != INVALID_HANDLE_VALUE) CloseHandle(logHandle);
        if (outputReader != INVALID_HANDLE_VALUE) CloseHandle(outputReader);
        if (outputWriter != INVALID_HANDLE_VALUE) CloseHandle(outputWriter);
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

    ReadProcessOutput();
    CloseProcessHandles();
    AppendLog(L"\r\n========== sing-box stopped ==========\r\n");
    UpdateUI();
    if (g.exitAfterStop) FinishExit();
}

void ExitApplication(bool stopRunning = false) {
    if (g.running && (stopRunning || g.config.stopOnExit)) {
        BeginStop(true);
        return;
    }
    FinishExit();
}

// ---------------------------------------------------------------------------
// 开关控件
// ---------------------------------------------------------------------------
// ---------------------------------------------------------------------------
// 绘制辅助：基于有符号距离场（SDF）的抗锯齿形状。开关、按钮、面板、托盘图标共用。
// ---------------------------------------------------------------------------
struct Rgb { double r, g, b; };

Rgb ToRgb(COLORREF c) {
    return {double(GetRValue(c)), double(GetGValue(c)), double(GetBValue(c))};
}

Rgb Mix(const Rgb& a, const Rgb& b, double t) {
    return {a.r + (b.r - a.r) * t, a.g + (b.g - a.g) * t, a.b + (b.b - a.b) * t};
}

std::uint32_t Pack(const Rgb& c) {
    auto q = [](double v) {
        return static_cast<std::uint32_t>(std::clamp(v + 0.5, 0.0, 255.0));
    };
    return (q(c.r) << 16) | (q(c.g) << 8) | q(c.b);
}

double Coverage(double distance) { return std::clamp(0.5 - distance, 0.0, 1.0); }

double SdRoundRect(double px, double py, double cx, double cy,
                   double hw, double hh, double radius) {
    const double qx = std::abs(px - cx) - (hw - radius);
    const double qy = std::abs(py - cy) - (hh - radius);
    const double ox = std::max(qx, 0.0);
    const double oy = std::max(qy, 0.0);
    return std::sqrt(ox * ox + oy * oy) + std::min(std::max(qx, qy), 0.0) - radius;
}

struct Canvas {
    HBITMAP bitmap = nullptr;
    std::uint32_t* pixels = nullptr;
    int width = 0;
    int height = 0;

    Canvas(HDC like, int w, int h) : width(w), height(h) {
        BITMAPINFO bi{};
        bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bi.bmiHeader.biWidth = w;
        bi.bmiHeader.biHeight = -h;  // top-down
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        bi.bmiHeader.biCompression = BI_RGB;
        void* bits = nullptr;
        bitmap = CreateDIBSection(like, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
        pixels = static_cast<std::uint32_t*>(bits);
    }
    ~Canvas() { if (bitmap) DeleteObject(bitmap); }
    Canvas(const Canvas&) = delete;
    Canvas& operator=(const Canvas&) = delete;

    bool ok() const { return bitmap && pixels; }

    void blit(HDC dc, int x, int y) const {
        HDC memory = CreateCompatibleDC(dc);
        HGDIOBJ old = SelectObject(memory, bitmap);
        BitBlt(dc, x, y, width, height, memory, 0, 0, SRCCOPY);
        SelectObject(memory, old);
        DeleteDC(memory);
    }
};

// 抗锯齿圆角矩形（带 1px 边框）。bg 是矩形外面的底色，用来做边缘混合。
void DrawRoundRectAA(HDC dc, const RECT& r, double radius,
                     COLORREF fill, COLORREF border, COLORREF bg) {
    const int w = r.right - r.left;
    const int h = r.bottom - r.top;
    if (w <= 0 || h <= 0) return;
    Canvas canvas(dc, w, h);
    if (!canvas.ok()) return;

    const Rgb cBg = ToRgb(bg), cFill = ToRgb(fill), cBorder = ToRgb(border);
    const double hw = w / 2.0, hh = h / 2.0;
    radius = std::min(radius, std::min(hw, hh));

    // 距边缘/圆角 2px 以外的内部像素一定是纯填充色，直接写入，省掉每像素的 sqrt。
    // 大面板在每次重绘/拖动窗口时都会走这里。
    const double innerX = hw - radius - 2.0;
    const double innerY = hh - 2.0;
    const std::uint32_t solid = Pack(cFill);

    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            if (std::abs(x + 0.5 - hw) < innerX && std::abs(y + 0.5 - hh) < innerY) {
                canvas.pixels[y * w + x] = solid;
                continue;
            }
            const double d = SdRoundRect(x + 0.5, y + 0.5, hw, hh, hw, hh, radius);
            Rgb c = Mix(cBg, cBorder, Coverage(d));
            c = Mix(c, cFill, Coverage(d + 1.0));
            canvas.pixels[y * w + x] = Pack(c);
        }
    }
    canvas.blit(dc, r.left, r.top);
}

// 开关：药丸形轨道 + 带柔和阴影的圆形旋钮。pos 为 0..1 的动画进度。
void DrawSwitchAA(HDC dc, int w, int h, double pos,
                  bool hover, bool pressed, bool focus, bool disabled) {
    if (w <= 0 || h <= 0) return;
    Canvas canvas(dc, w, h);
    if (!canvas.ok()) return;

    const Theme& t = *g.theme;
    const Rgb bg = ToRgb(t.bg), off = ToRgb(t.trackOff), on = ToRgb(t.running);
    const Rgb knobColor = ToRgb(t.knob);
    const Rgb white{255, 255, 255}, black{0, 0, 0};

    const double pad = std::max(3.0, h * 0.10);
    const double trackH = h - 2 * pad;
    const double trackW = w - 2 * pad;
    const double cx = w / 2.0, cy = h / 2.0;
    const double kr = trackH / 2.0 - trackH * 0.14 + (pressed ? trackH * 0.05 : 0.0);
    const double kx = pad + trackH / 2.0 + pos * (trackW - trackH);

    Rgb track = Mix(off, on, pos);
    if (hover && !disabled) track = Mix(track, white, 0.10);

    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const double px = x + 0.5, py = y + 0.5;
            const double dTrack = SdRoundRect(px, py, cx, cy,
                                              trackW / 2.0, trackH / 2.0, trackH / 2.0);
            const double trackCov = Coverage(dTrack);

            Rgb c = bg;
            if (focus)  // 键盘焦点环
                c = Mix(c, on, Coverage(std::abs(dTrack - 2.0) - 0.75));
            c = Mix(c, track, trackCov);

            if (trackCov > 0.0) {  // 旋钮的柔和阴影，只落在轨道内
                const double dShadow =
                    std::hypot(px - kx, py - (cy + trackH * 0.06)) - kr;
                const double s = std::clamp(1.0 - dShadow / (trackH * 0.16), 0.0, 1.0);
                c = Mix(c, black, s * s * 0.28 * trackCov);
            }

            const double dKnob = std::hypot(px - kx, py - cy) - kr;
            c = Mix(c, knobColor, Coverage(dKnob));

            if (disabled) c = Mix(c, bg, 0.5);
            canvas.pixels[y * w + x] = Pack(c);
        }
    }
    canvas.blit(dc, 0, 0);
}

// ---------------------------------------------------------------------------
// 自绘控件：开关（Switch）与按钮（Button）
// ---------------------------------------------------------------------------
struct CtrlState {
    bool hover = false;
    bool pressed = false;
    bool focus = false;   // 仅键盘操作时显示焦点环
    bool init = false;
    double pos = 0.0;     // 开关动画进度
};

CtrlState* StateOf(HWND hwnd) {
    return reinterpret_cast<CtrlState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
}

bool SwitchTarget(HWND hwnd) {
    return GetDlgCtrlID(hwnd) == 1001 ? g.running : g.autoScroll;
}

void NotifyParentClick(HWND hwnd) {
    SendMessageW(GetParent(hwnd), WM_COMMAND,
                 MAKEWPARAM(GetDlgCtrlID(hwnd), BN_CLICKED),
                 reinterpret_cast<LPARAM>(hwnd));
}

// Tab / Shift+Tab 在自绘控件之间切换焦点（主循环没有使用 IsDialogMessage）。
void FocusNextControl(HWND from) {
    HWND next = GetNextDlgTabItem(GetParent(from), from,
                                  GetKeyState(VK_SHIFT) < 0 ? TRUE : FALSE);
    if (next && next != from) SetFocus(next);
}

LRESULT CALLBACK SwitchProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    CtrlState* st = StateOf(hwnd);
    switch (message) {
    case WM_NCCREATE:
        SetWindowLongPtrW(hwnd, GWLP_USERDATA,
                          reinterpret_cast<LONG_PTR>(new CtrlState()));
        return DefWindowProcW(hwnd, message, wParam, lParam);
    case WM_NCDESTROY:
        delete st;
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
        break;
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps{};
        HDC dc = BeginPaint(hwnd, &ps);
        if (st && g.theme) {
            RECT rc{};
            GetClientRect(hwnd, &rc);
            const double target = SwitchTarget(hwnd) ? 1.0 : 0.0;
            if (!st->init) {
                st->pos = target;
                st->init = true;
            }
            DrawSwitchAA(dc, rc.right, rc.bottom, st->pos, st->hover,
                         st->pressed, st->focus, !IsWindowEnabled(hwnd));
            EndPaint(hwnd, &ps);
            if (std::abs(st->pos - target) > 0.001) SetTimer(hwnd, 1, 15, nullptr);
            return 0;
        }
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_TIMER:
        if (wParam == 1 && st) {
            const double target = SwitchTarget(hwnd) ? 1.0 : 0.0;
            const double diff = target - st->pos;
            if (std::abs(diff) < 0.02) {
                st->pos = target;
                KillTimer(hwnd, 1);
            } else {
                st->pos += diff * 0.35;  // 指数缓动
            }
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
    case WM_MOUSEMOVE:
        if (st && !st->hover) {
            st->hover = true;
            TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd, 0};
            TrackMouseEvent(&tme);
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
    case WM_MOUSELEAVE:
        if (st) st->hover = false;
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    case WM_LBUTTONDOWN:
        if (st && IsWindowEnabled(hwnd)) {
            st->pressed = true;
            st->focus = false;
            SetCapture(hwnd);
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        SetFocus(hwnd);
        return 0;
    case WM_LBUTTONUP: {
        // 只有"在开关上按下，并在开关范围内松开"才算一次点击。
        // 否则从托盘点开窗口时，落在开关上的松开会被误当成点击而启动 sing-box。
        const bool wasPressed = st && st->pressed;
        if (st) st->pressed = false;
        if (GetCapture() == hwnd) ReleaseCapture();
        InvalidateRect(hwnd, nullptr, FALSE);

        RECT client{};
        GetClientRect(hwnd, &client);
        const POINT point{static_cast<short>(LOWORD(lParam)),
                          static_cast<short>(HIWORD(lParam))};
        if (wasPressed && PtInRect(&client, point) && IsWindowEnabled(hwnd))
            NotifyParentClick(hwnd);
        return 0;
    }
    case WM_CAPTURECHANGED:
        if (st) st->pressed = false;
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    case WM_KEYDOWN:
        if (wParam == VK_TAB) {
            FocusNextControl(hwnd);
            return 0;
        }
        if (wParam == VK_SPACE) {
            if (st) {
                st->focus = true;
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            if (!(lParam & (1 << 30)) && IsWindowEnabled(hwnd))  // 忽略按键自动重复
                NotifyParentClick(hwnd);
            return 0;
        }
        break;
    case WM_SETFOCUS:  // 用 Tab 切过来时显示焦点环；鼠标点击不显示
        if (st) st->focus = GetKeyState(VK_TAB) < 0;
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    case WM_KILLFOCUS:
        if (st) st->focus = false;
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    case WM_ENABLE:
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    }
    return DefWindowProcW(hwnd, message, wParam, lParam);
}

LRESULT CALLBACK ButtonProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    CtrlState* st = StateOf(hwnd);
    switch (message) {
    case WM_NCCREATE:
        SetWindowLongPtrW(hwnd, GWLP_USERDATA,
                          reinterpret_cast<LONG_PTR>(new CtrlState()));
        return DefWindowProcW(hwnd, message, wParam, lParam);
    case WM_NCDESTROY:
        delete st;
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
        break;
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps{};
        HDC dc = BeginPaint(hwnd, &ps);
        if (st && g.theme) {
            RECT rc{};
            GetClientRect(hwnd, &rc);
            const Theme& t = *g.theme;

            HDC memory = CreateCompatibleDC(dc);
            HBITMAP bitmap = CreateCompatibleBitmap(dc, rc.right, rc.bottom);
            HGDIOBJ oldBitmap = SelectObject(memory, bitmap);

            const COLORREF fill = st->pressed ? t.buttonPressed
                : st->hover ? t.buttonHover : t.buttonFill;
            DrawRoundRectAA(memory, rc, S(8), fill,
                            st->focus ? t.running : t.buttonBorder, t.bg);

            wchar_t text[64] = {};
            GetWindowTextW(hwnd, text, 64);
            HGDIOBJ oldFont = SelectObject(memory, g.fontBody);
            SetBkMode(memory, TRANSPARENT);
            SetTextColor(memory, t.text);
            DrawTextW(memory, text, -1, &rc,
                      DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
            SelectObject(memory, oldFont);

            BitBlt(dc, 0, 0, rc.right, rc.bottom, memory, 0, 0, SRCCOPY);
            SelectObject(memory, oldBitmap);
            DeleteObject(bitmap);
            DeleteDC(memory);
        }
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_MOUSEMOVE:
        if (st && !st->hover) {
            st->hover = true;
            TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd, 0};
            TrackMouseEvent(&tme);
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
    case WM_MOUSELEAVE:
        if (st) st->hover = false;
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    case WM_LBUTTONDOWN:
        if (st) {
            st->pressed = true;
            SetCapture(hwnd);
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
    case WM_LBUTTONUP: {
        const bool wasPressed = st && st->pressed;
        if (st) st->pressed = false;
        if (GetCapture() == hwnd) ReleaseCapture();
        InvalidateRect(hwnd, nullptr, FALSE);

        RECT client{};
        GetClientRect(hwnd, &client);
        const POINT point{static_cast<short>(LOWORD(lParam)),
                          static_cast<short>(HIWORD(lParam))};
        if (wasPressed && PtInRect(&client, point)) NotifyParentClick(hwnd);
        return 0;
    }
    case WM_KEYDOWN:
        if (wParam == VK_TAB) {
            FocusNextControl(hwnd);
            return 0;
        }
        if (wParam == VK_SPACE || wParam == VK_RETURN) {
            if (!(lParam & (1 << 30))) NotifyParentClick(hwnd);  // 忽略按键自动重复
            return 0;
        }
        break;
    case WM_SETFOCUS:
        if (st) st->focus = GetKeyState(VK_TAB) < 0;
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    case WM_KILLFOCUS:
        if (st) st->focus = false;
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    case WM_CAPTURECHANGED:
        if (st) st->pressed = false;
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    }
    return DefWindowProcW(hwnd, message, wParam, lParam);
}

// ---------------------------------------------------------------------------
// DPI 与嵌入字体
// ---------------------------------------------------------------------------
int QueryDpi(HWND hwnd) {
    using GetDpiForWindowFn = UINT(WINAPI*)(HWND);
    static const auto fn = reinterpret_cast<GetDpiForWindowFn>(
        reinterpret_cast<void*>(
            GetProcAddress(GetModuleHandleW(L"user32.dll"), "GetDpiForWindow")));
    if (fn && hwnd) {
        const UINT value = fn(hwnd);
        if (value) return static_cast<int>(value);
    }
    HDC dc = GetDC(nullptr);
    const int value = dc ? GetDeviceCaps(dc, LOGPIXELSX) : 96;
    if (dc) ReleaseDC(nullptr, dc);
    return value > 0 ? value : 96;
}

struct FontMeta {
    std::wstring family;  // 对应 GDI 使用的字体族名（name 表 nameID 1）
    std::wstring style;   // nameID 2，例如 Regular / Bold
    bool fixedPitch = false;
};

std::uint16_t Be16(const unsigned char* p) {
    return static_cast<std::uint16_t>((p[0] << 8) | p[1]);
}

std::uint32_t Be32(const unsigned char* p) {
    return (static_cast<std::uint32_t>(p[0]) << 24) |
           (static_cast<std::uint32_t>(p[1]) << 16) |
           (static_cast<std::uint32_t>(p[2]) << 8) | p[3];
}

// 直接解析 TTF/OTF/TTC 的 name 与 post 表，得到字体族名和是否等宽，
// 这样放进 resources/ 的字体不需要在代码或配置里写死名字。
bool ParseFontMeta(const unsigned char* data, size_t size, FontMeta& meta) {
    if (size < 12) return false;
    size_t base = 0;
    if (std::memcmp(data, "ttcf", 4) == 0) {
        if (size < 16) return false;
        base = Be32(data + 12);
    }
    if (base + 12 > size) return false;

    const unsigned char* directory = data + base;
    const unsigned numTables = Be16(directory + 4);
    const unsigned char* nameTable = nullptr;
    size_t nameLength = 0;
    const unsigned char* postTable = nullptr;
    size_t postLength = 0;

    for (unsigned i = 0; i < numTables; ++i) {
        const size_t recordOffset = base + 12 + 16 * static_cast<size_t>(i);
        if (recordOffset + 16 > size) break;
        const unsigned char* record = data + recordOffset;
        const size_t offset = Be32(record + 8);
        const size_t length = Be32(record + 12);
        if (offset > size || length > size - offset) continue;
        if (std::memcmp(record, "name", 4) == 0) {
            nameTable = data + offset;
            nameLength = length;
        } else if (std::memcmp(record, "post", 4) == 0) {
            postTable = data + offset;
            postLength = length;
        }
    }

    if (postTable && postLength >= 16) meta.fixedPitch = Be32(postTable + 12) != 0;
    if (!nameTable || nameLength < 6) return false;

    const unsigned count = Be16(nameTable + 2);
    const size_t stringOffset = Be16(nameTable + 4);

    auto readName = [&](unsigned wantedId) -> std::wstring {
        std::wstring best;
        int bestScore = -1;
        for (unsigned i = 0; i < count; ++i) {
            const size_t recordOffset = 6 + 12 * static_cast<size_t>(i);
            if (recordOffset + 12 > nameLength) break;
            const unsigned char* record = nameTable + recordOffset;
            const unsigned platform = Be16(record);
            const unsigned encoding = Be16(record + 2);
            const unsigned language = Be16(record + 4);
            const unsigned id = Be16(record + 6);
            const size_t length = Be16(record + 8);
            const size_t offset = Be16(record + 10);
            if (id != wantedId) continue;
            if (stringOffset + offset + length > nameLength) continue;
            const unsigned char* text = nameTable + stringOffset + offset;

            std::wstring value;
            int score = 0;
            if ((platform == 3 && (encoding == 1 || encoding == 10)) || platform == 0) {
                score = platform == 3 ? (language == 0x409 ? 3 : 2) : 1;
                for (size_t k = 0; k + 1 < length; k += 2)
                    value.push_back(static_cast<wchar_t>(Be16(text + k)));
            } else if (platform == 1 && encoding == 0) {
                for (size_t k = 0; k < length; ++k)
                    value.push_back(static_cast<wchar_t>(text[k]));
            } else {
                continue;
            }
            if (!value.empty() && score > bestScore) {
                best = std::move(value);
                bestScore = score;
            }
        }
        return best;
    };

    meta.family = readName(1);
    if (meta.family.empty()) meta.family = readName(16);
    meta.style = readName(2);
    return !meta.family.empty();
}

BOOL CALLBACK EnumFontResource(HMODULE module, LPCWSTR type, LPWSTR name,
                               LONG_PTR param) {
    HRSRC resource = FindResourceW(module, name, type);
    if (!resource) return TRUE;
    HGLOBAL loaded = LoadResource(module, resource);
    const void* data = loaded ? LockResource(loaded) : nullptr;
    const DWORD size = SizeofResource(module, resource);
    if (!data || size == 0) return TRUE;

    // 以"私有字体"方式装入本进程，不会安装到系统，进程退出即消失。
    DWORD installed = 0;
    HANDLE handle = AddFontMemResourceEx(const_cast<void*>(data), size, nullptr, &installed);
    if (!handle || installed == 0) return TRUE;

    FontMeta meta;
    if (ParseFontMeta(static_cast<const unsigned char*>(data), size, meta))
        reinterpret_cast<std::vector<FontMeta>*>(param)->push_back(std::move(meta));
    return TRUE;
}

void LoadEmbeddedFonts(HINSTANCE instance) {
    std::vector<FontMeta> fonts;
    EnumResourceNamesW(instance, L"LAUNCHERFONT", EnumFontResource,
                       reinterpret_cast<LONG_PTR>(&fonts));
    if (fonts.empty()) return;

    // 优先选 Regular 样式；同为 Regular 时选族名最短的（"Inter" 优于 "Inter Black"）。
    auto better = [](const FontMeta& a, const FontMeta& b) {
        const bool ra = _wcsicmp(a.style.c_str(), L"Regular") == 0;
        const bool rb = _wcsicmp(b.style.c_str(), L"Regular") == 0;
        if (ra != rb) return ra;
        return a.family.size() < b.family.size();
    };

    const FontMeta* ui = nullptr;    // 界面字体：非等宽
    const FontMeta* mono = nullptr;  // 日志字体：等宽
    for (const auto& font : fonts) {
        const FontMeta*& slot = font.fixedPitch ? mono : ui;
        if (!slot || better(font, *slot)) slot = &font;
    }
    if (!ui) ui = mono;  // 只有等宽字体时，界面也用它

    if (ui) g.uiFamily = ui->family;
    if (mono) g.monoFamily = mono->family;
}

BOOL CALLBACK CollectInstalledFont(const LOGFONTW* font, const TEXTMETRICW*,
                                   DWORD, LPARAM param) {
    const std::wstring family = font->lfFaceName;
    if (family.empty() || family.front() == L'@') return TRUE;

    auto& families = *reinterpret_cast<std::vector<std::wstring>*>(param);
    if (std::none_of(families.begin(), families.end(), [&](const auto& existing) {
            return _wcsicmp(existing.c_str(), family.c_str()) == 0;
        }))
        families.push_back(family);
    return TRUE;
}

std::vector<std::wstring> EnumerateInstalledFonts() {
    std::vector<std::wstring> families;
    HDC dc = GetDC(nullptr);
    if (!dc) throw std::runtime_error("Could not access the display device");

    LOGFONTW filter{};
    filter.lfCharSet = DEFAULT_CHARSET;
    const int result = EnumFontFamiliesExW(
        dc, &filter, CollectInstalledFont,
        reinterpret_cast<LPARAM>(&families), 0);
    ReleaseDC(nullptr, dc);
    if (result == 0) throw std::runtime_error("Could not enumerate installed fonts");

    std::sort(families.begin(), families.end(), [](const auto& left, const auto& right) {
        return _wcsicmp(left.c_str(), right.c_str()) < 0;
    });
    return families;
}

size_t SkipJsonTrivia(const std::string& text, size_t position) {
    while (position < text.size()) {
        if (std::isspace(static_cast<unsigned char>(text[position]))) {
            ++position;
        } else if (text.compare(position, 2, "//") == 0) {
            const size_t end = text.find_first_of("\r\n", position + 2);
            position = end == std::string::npos ? text.size() : end;
        } else if (text.compare(position, 2, "/*") == 0) {
            const size_t end = text.find("*/", position + 2);
            if (end == std::string::npos)
                throw std::runtime_error("Unterminated comment in launcher.json");
            position = end + 2;
        } else {
            break;
        }
    }
    return position;
}

size_t EndJsonString(const std::string& text, size_t position) {
    if (position >= text.size() || text[position] != '"')
        throw std::runtime_error("Expected a JSON string in launcher.json");
    for (size_t i = position + 1; i < text.size(); ++i) {
        if (text[i] == '\\') {
            ++i;
        } else if (text[i] == '"') {
            return i + 1;
        }
    }
    throw std::runtime_error("Unterminated string in launcher.json");
}

size_t EndJsonValue(const std::string& text, size_t position) {
    if (position >= text.size())
        throw std::runtime_error("Missing value in launcher.json");
    if (text[position] == '"') return EndJsonString(text, position);

    if (text[position] == '{' || text[position] == '[') {
        std::vector<char> closers;
        for (size_t i = position; i < text.size();) {
            if (text.compare(i, 2, "//") == 0) {
                const size_t end = text.find_first_of("\r\n", i + 2);
                i = end == std::string::npos ? text.size() : end;
            } else if (text.compare(i, 2, "/*") == 0) {
                const size_t end = text.find("*/", i + 2);
                if (end == std::string::npos)
                    throw std::runtime_error("Unterminated comment in launcher.json");
                i = end + 2;
            } else if (text[i] == '"') {
                i = EndJsonString(text, i);
            } else if (text[i] == '{' || text[i] == '[') {
                closers.push_back(text[i] == '{' ? '}' : ']');
                ++i;
            } else if (text[i] == '}' || text[i] == ']') {
                if (closers.empty() || closers.back() != text[i])
                    throw std::runtime_error("Mismatched JSON delimiters in launcher.json");
                closers.pop_back();
                ++i;
                if (closers.empty()) return i;
            } else {
                ++i;
            }
        }
        throw std::runtime_error("Unterminated JSON value in launcher.json");
    }

    size_t i = position;
    while (i < text.size()) {
        if (text[i] == ',' || text[i] == '}') return i;
        if (text.compare(i, 2, "//") == 0) {
            const size_t end = text.find_first_of("\r\n", i + 2);
            i = end == std::string::npos ? text.size() : end;
        } else if (text.compare(i, 2, "/*") == 0) {
            const size_t end = text.find("*/", i + 2);
            if (end == std::string::npos)
                throw std::runtime_error("Unterminated comment in launcher.json");
            i = end + 2;
        } else {
            ++i;
        }
    }
    return i;
}

struct JsonPropertyLocation {
    size_t valueStart = 0;
    size_t valueEnd = 0;
    size_t objectEnd = 0;
    bool found = false;
    bool empty = true;
};

JsonPropertyLocation FindTopLevelJsonProperty(const std::string& text,
                                              const std::string& wanted) {
    JsonPropertyLocation location;
    const size_t contentStart = text.compare(0, 3, "\xEF\xBB\xBF") == 0 ? 3 : 0;
    size_t position = SkipJsonTrivia(text, contentStart);
    if (position >= text.size() || text[position] != '{')
        throw std::runtime_error("launcher.json must contain a JSON object");
    ++position;

    for (;;) {
        position = SkipJsonTrivia(text, position);
        if (position >= text.size())
            throw std::runtime_error("Unterminated object in launcher.json");
        if (text[position] == '}') {
            location.objectEnd = position;
            return location;
        }

        location.empty = false;
        const size_t keyStart = position;
        const size_t keyEnd = EndJsonString(text, keyStart);
        const json key = json::parse(text.substr(keyStart, keyEnd - keyStart));
        position = SkipJsonTrivia(text, keyEnd);
        if (position >= text.size() || text[position] != ':')
            throw std::runtime_error("Expected ':' in launcher.json");

        const size_t valueStart = SkipJsonTrivia(text, position + 1);
        const size_t valueEnd = EndJsonValue(text, valueStart);
        if (key.is_string() && key.get<std::string>() == wanted) {
            location.valueStart = valueStart;
            location.valueEnd = valueEnd;
            location.found = true;
            return location;
        }

        position = SkipJsonTrivia(text, valueEnd);
        if (position < text.size() && text[position] == ',') {
            ++position;
        } else if (position < text.size() && text[position] == '}') {
            location.objectEnd = position;
            return location;
        } else {
            throw std::runtime_error("Expected ',' or '}' in launcher.json");
        }
    }
}

bool ApplySavedLogFont() {
    if (g.config.logFont.empty()) return true;
    try {
        const auto installed = EnumerateInstalledFonts();
        const auto match = std::find_if(installed.begin(), installed.end(),
            [&](const auto& candidate) {
                return _wcsicmp(candidate.c_str(), g.config.logFont.c_str()) == 0;
            });
        if (match == installed.end()) {
            if (_wcsicmp(g.monoFamily.c_str(), g.config.logFont.c_str()) != 0) {
                g.startupNotice += L"[Launcher] Saved log font is not installed; using the default font.\r\n";
                return true;
            }
        } else {
            g.monoFamily = *match;
        }
        return true;
    } catch (const std::exception&) {
        // 字体列表读取失败不应该让整个程序起不来：提示一下，继续用默认字体。
        g.startupNotice += L"[Launcher] Could not check the saved log font; using the default font.\r\n";
        return true;
    }
}

bool WriteExistingConfig(const fs::path& path, const std::string& contents,
                         bool& modified, DWORD& error) {
    HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        error = GetLastError();
        return false;
    }

    LARGE_INTEGER start{};
    if (!SetFilePointerEx(file, start, nullptr, FILE_BEGIN)) {
        error = GetLastError();
        CloseHandle(file);
        return false;
    }

    size_t offset = 0;
    while (offset < contents.size()) {
        const DWORD chunk = static_cast<DWORD>(
            std::min<size_t>(contents.size() - offset, MAXDWORD));
        DWORD written = 0;
        if (!WriteFile(file, contents.data() + offset, chunk, &written, nullptr)) {
            error = GetLastError();
            modified = modified || written > 0;
            CloseHandle(file);
            return false;
        }
        if (written == 0) {
            error = ERROR_WRITE_FAULT;
            CloseHandle(file);
            return false;
        }
        offset += written;
        modified = true;
    }

    if (!SetEndOfFile(file)) {
        error = GetLastError();
        CloseHandle(file);
        return false;
    }
    modified = true;
    if (!FlushFileBuffers(file)) {
        error = GetLastError();
        CloseHandle(file);
        return false;
    }
    CloseHandle(file);
    return true;
}

bool SaveLogFontSetting(const std::wstring& family) {
    const fs::path path = g.baseDirectory / L"launcher.json";
    const fs::path temporaryPath = fs::path(path.wstring() + L".tmp");
    try {
        std::ifstream stream(path, std::ios::binary);
        if (!stream) throw std::runtime_error("Could not open launcher.json");
        std::string text{std::istreambuf_iterator<char>(stream),
                         std::istreambuf_iterator<char>()};
        std::string parseText = text;
        if (parseText.size() >= 3 && parseText.compare(0, 3, "\xEF\xBB\xBF") == 0)
            parseText.erase(0, 3);
        const json root = json::parse(parseText, nullptr, true, true);
        if (!root.is_object())
            throw std::runtime_error("launcher.json must contain a JSON object");

        const std::string originalText = text;
        const JsonPropertyLocation property =
            FindTopLevelJsonProperty(text, "log_font");
        const std::string value = json(WideToUtf8(family)).dump();
        if (property.found) {
            text.replace(property.valueStart, property.valueEnd - property.valueStart, value);
        } else {
            const std::string newline = text.find("\r\n") != std::string::npos
                ? "\r\n" : "\n";
            const std::string member = property.empty
                ? newline + "    \"log_font\": " + value + newline
                : "," + newline + "    \"log_font\": " + value + newline;
            text.insert(property.objectEnd, member);
        }

        if (!WriteTextFile(temporaryPath, text))
            throw std::runtime_error("Could not write temporary configuration");
        if (!MoveFileExW(temporaryPath.c_str(), path.c_str(),
                         MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
            const DWORD replaceError = GetLastError();
            if (replaceError == ERROR_ACCESS_DENIED) {
                bool modified = false;
                DWORD writeError = ERROR_SUCCESS;
                if (WriteExistingConfig(path, text, modified, writeError)) {
                    DeleteFileW(temporaryPath.c_str());
                    g.config.logFont = family;
                    return true;
                }

                DWORD restoreError = ERROR_SUCCESS;
                const bool restored = !modified ||
                    WriteExistingConfig(path, originalText, modified, restoreError);
                DeleteFileW(temporaryPath.c_str());

                std::string detail =
                    "Could not replace launcher.json (Windows error " +
                    std::to_string(replaceError) +
                    "); direct update failed (Windows error " +
                    std::to_string(writeError) + ")";
                if (writeError == ERROR_ACCESS_DENIED)
                    detail += "; launcher.json or its folder is not writable";
                if (modified)
                    detail += restored ? "; original config restored"
                                       : "; restoring the original config also failed (Windows error " +
                                             std::to_string(restoreError) + ")";
                throw std::runtime_error(detail);
            }

            DeleteFileW(temporaryPath.c_str());
            throw std::runtime_error("Could not replace launcher.json (Windows error " +
                                     std::to_string(replaceError) + ")");
        }
        g.config.logFont = family;
        return true;
    } catch (const std::exception& error) {
        ShowError(std::wstring(L"Could not save log font to launcher.json:") +
                  L"\r\n" + Utf8ToWide(error.what()));
        return false;
    }
}

// ---------------------------------------------------------------------------
// 托盘
// ---------------------------------------------------------------------------
// 运行时生成的圆形状态图标：fill 为圆盘颜色，center 为中心点颜色（边缘抗锯齿）。
HICON CreateStatusIcon(COLORREF fill, COLORREF center) {
    const int size = std::max(16, GetSystemMetrics(SM_CXSMICON));

    HDC screen = GetDC(nullptr);
    Canvas canvas(screen, size, size);
    ReleaseDC(nullptr, screen);
    HBITMAP mask = CreateBitmap(size, size, 1, 1, nullptr);
    if (!canvas.ok() || !mask) {
        if (mask) DeleteObject(mask);
        return nullptr;
    }

    const Rgb cFill = ToRgb(fill), cCenter = ToRgb(center);
    const double middle = (size - 1) / 2.0;
    const double radius = size / 2.0 - 1.0;
    for (int y = 0; y < size; ++y) {
        for (int x = 0; x < size; ++x) {
            const double d = std::hypot(x - middle, y - middle);
            const double alpha = Coverage(d - radius);
            const Rgb c = Mix(cFill, cCenter, Coverage(d - radius * 0.35));
            canvas.pixels[y * size + x] =
                (static_cast<std::uint32_t>(alpha * 255.0) << 24) | Pack(c);
        }
    }

    ICONINFO info{};
    info.fIcon = TRUE;
    info.hbmColor = canvas.bitmap;
    info.hbmMask = mask;
    HICON icon = CreateIconIndirect(&info);
    DeleteObject(mask);
    return icon;
}

HICON CurrentTrayIcon() {
    HICON icon = g.running ? g.iconRunning : g.iconStopped;
    return icon ? icon : LoadIconW(nullptr, IDI_APPLICATION);
}

const wchar_t* CurrentTrayTip() {
    return g.shuttingDown ? L"sing-box - Stopping..." :
           g.running ? L"sing-box - Running"
                     : L"sing-box - Stopped";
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

// 托盘气泡通知（窗口藏在托盘里时，用来提示"进程意外退出"等重要事件）。
void ShowTrayBalloon(const wchar_t* title, const wchar_t* text, bool error) {
    if (!g.trayAdded) return;
    NOTIFYICONDATAW data = g.tray;
    data.uFlags = NIF_INFO;
    data.dwInfoFlags = error ? NIIF_ERROR : (NIIF_INFO | NIIF_NOSOUND);
    wcsncpy_s(data.szInfoTitle, title, _TRUNCATE);
    wcsncpy_s(data.szInfo, text, _TRUNCATE);
    Shell_NotifyIconW(NIM_MODIFY, &data);
}

// 退出码：普通值按十进制，崩溃类的大数（如 0xC0000005）按十六进制。
std::wstring FormatExitCode(DWORD code) {
    if (code < 0x10000) return std::to_wstring(code);
    wchar_t buffer[16] = {};
    swprintf_s(buffer, L"0x%08lX", static_cast<unsigned long>(code));
    return buffer;
}

// ---------------------------------------------------------------------------
// 主题（深色/浅色）：实时跟随系统
// ---------------------------------------------------------------------------
// 读取 Personalize 里的 0/1 值。AppsUseLightTheme 管应用窗口，
// SystemUsesLightTheme 管任务栏/托盘区域。读不到时按浅色处理。
bool SystemSettingIsLight(const wchar_t* valueName) {
    DWORD value = 1;
    DWORD size = sizeof(value);
    const LONG result = RegGetValueW(
        HKEY_CURRENT_USER,
        L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
        valueName, RRF_RT_REG_DWORD, nullptr, &value, &size);
    return result != ERROR_SUCCESS || value != 0;
}

HMODULE LoadSystemLibrary(const wchar_t* name) {
    return LoadLibraryExW(name, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
}

// 让系统弹出菜单（托盘右键菜单）使用深色/浅色外观。
// 使用 uxtheme 的未公开导出序号 135（SetPreferredAppMode）与 136（FlushMenuThemes），
// 在 Windows 10 1903+ 与 Windows 11 上可用；取不到时静默跳过，菜单保持系统默认。
void ApplyAppThemeMode(bool dark) {
    static HMODULE uxtheme = LoadSystemLibrary(L"uxtheme.dll");
    if (!uxtheme) return;
    using SetPreferredAppModeFn = int(WINAPI*)(int);
    using FlushMenuThemesFn = void(WINAPI*)();
    const auto setMode = reinterpret_cast<SetPreferredAppModeFn>(
        reinterpret_cast<void*>(GetProcAddress(uxtheme, MAKEINTRESOURCEA(135))));
    const auto flush = reinterpret_cast<FlushMenuThemesFn>(
        reinterpret_cast<void*>(GetProcAddress(uxtheme, MAKEINTRESOURCEA(136))));
    if (setMode) setMode(dark ? 2 : 3);  // 2 = ForceDark, 3 = ForceLight
    if (flush) flush();
}

void SetWindowThemeName(HWND hwnd, const wchar_t* name) {
    static HMODULE uxtheme = LoadSystemLibrary(L"uxtheme.dll");
    if (!uxtheme || !hwnd) return;
    using SetWindowThemeFn = HRESULT(WINAPI*)(HWND, LPCWSTR, LPCWSTR);
    const auto fn = reinterpret_cast<SetWindowThemeFn>(
        reinterpret_cast<void*>(GetProcAddress(uxtheme, "SetWindowTheme")));
    if (fn) fn(hwnd, name, nullptr);
}

void SetDarkTitleBar(HWND hwnd, bool dark) {
    static HMODULE dwm = LoadSystemLibrary(L"dwmapi.dll");
    if (!dwm || !hwnd) return;
    using DwmSetWindowAttributeFn = HRESULT(WINAPI*)(HWND, DWORD, LPCVOID, DWORD);
    const auto fn = reinterpret_cast<DwmSetWindowAttributeFn>(
        reinterpret_cast<void*>(GetProcAddress(dwm, "DwmSetWindowAttribute")));
    if (!fn) return;
    const BOOL value = dark ? TRUE : FALSE;
    // 20 = DWMWA_USE_IMMERSIVE_DARK_MODE；Windows 10 20H1 之前是 19。
    if (FAILED(fn(hwnd, 20, &value, sizeof(value))))
        fn(hwnd, 19, &value, sizeof(value));
}

// 托盘图标的配色跟随"任务栏"的深浅，而不是应用窗口的深浅。
void RebuildTrayIcons() {
    HICON oldRunning = g.iconRunning;
    HICON oldStopped = g.iconStopped;
    g.iconRunning = CreateStatusIcon(RGB(34, 177, 105), RGB(255, 255, 255));
    g.iconStopped = g.taskbarDark
        ? CreateStatusIcon(RGB(156, 161, 172), RGB(28, 29, 33))
        : CreateStatusIcon(RGB(110, 116, 128), RGB(255, 255, 255));
    if (g.trayAdded) UpdateTrayIcon();
    if (oldRunning) DestroyIcon(oldRunning);
    if (oldStopped) DestroyIcon(oldStopped);
}

void ApplyTheme(bool force) {
    const bool dark = !SystemSettingIsLight(L"AppsUseLightTheme");
    const bool taskbarDark = !SystemSettingIsLight(L"SystemUsesLightTheme");

    if (force || !g.themeReady || dark != g.dark) {
        g.dark = dark;
        g.theme = dark ? &kDarkTheme : &kLightTheme;
        g.logTheme = dark ? &kMochaLogTheme : &kLatteLogTheme;

        HBRUSH oldBg = g.bgBrush;
        HBRUSH oldPanel = g.panelBrush;
        HBRUSH oldLog = g.logBrush;
        g.bgBrush = CreateSolidBrush(g.theme->bg);
        g.panelBrush = CreateSolidBrush(g.theme->panel);
        g.logBrush = CreateSolidBrush(g.logTheme->background);
        if (oldBg) DeleteObject(oldBg);
        if (oldPanel) DeleteObject(oldPanel);
        if (oldLog) DeleteObject(oldLog);

        ApplyAppThemeMode(dark);
        if (g.window) {
            SetDarkTitleBar(g.window, dark);
            SetWindowThemeName(g.log, dark ? L"DarkMode_Explorer" : L"Explorer");
            SendMessageW(g.log, EM_SETBKGNDCOLOR, 0,
                         static_cast<LPARAM>(g.logTheme->background));
            RehighlightLog();
            RedrawWindow(g.window, nullptr, nullptr,
                         RDW_INVALIDATE | RDW_ERASE | RDW_FRAME |
                         RDW_ALLCHILDREN | RDW_UPDATENOW);
        }
    }

    if (force || !g.themeReady || taskbarDark != g.taskbarDark) {
        g.taskbarDark = taskbarDark;
        RebuildTrayIcons();
    }
    g.themeReady = true;
}

// ---------------------------------------------------------------------------
// 字体、布局、界面状态
// ---------------------------------------------------------------------------
HFONT MakeFont(const std::wstring& family, int tenthsOfPoint, int weight) {
    LOGFONTW lf{};
    lf.lfHeight = -MulDiv(tenthsOfPoint, g.dpi, 720);
    lf.lfWeight = weight;
    lf.lfCharSet = DEFAULT_CHARSET;
    lf.lfQuality = CLEARTYPE_QUALITY;
    wcscpy_s(lf.lfFaceName, family.substr(0, LF_FACESIZE - 1).c_str());
    return CreateFontIndirectW(&lf);
}

void ApplyFonts() {
    HFONT oldTitle = g.fontTitle, oldBody = g.fontBody, oldLog = g.fontLog;
    g.fontTitle = MakeFont(g.uiFamily, 170, FW_SEMIBOLD);
    g.fontBody = MakeFont(g.uiFamily, 100, FW_NORMAL);
    g.fontLog = MakeFont(g.monoFamily, 100, FW_NORMAL);

    auto set = [](HWND control, HFONT font) {
        if (control) SendMessageW(control, WM_SETFONT, reinterpret_cast<WPARAM>(font), TRUE);
    };
    set(g.title, g.fontTitle);
    set(g.status, g.fontBody);
    set(g.autoScrollLabel, g.fontBody);
    set(g.log, g.fontLog);
    if (g.log) {
        CHARFORMAT2W format{};
        format.cbSize = sizeof(format);
        format.dwMask = CFM_FACE;
        wcscpy_s(format.szFaceName,
                 g.monoFamily.substr(0, LF_FACESIZE - 1).c_str());
        SendMessageW(g.log, EM_SETCHARFORMAT, SCF_ALL,
                     reinterpret_cast<LPARAM>(&format));
    }
    if (g.clearButton) InvalidateRect(g.clearButton, nullptr, FALSE);
    if (g.logFontButton) InvalidateRect(g.logFontButton, nullptr, FALSE);

    if (oldTitle) DeleteObject(oldTitle);
    if (oldBody) DeleteObject(oldBody);
    if (oldLog) DeleteObject(oldLog);
}

struct LogFontPickerState {
    std::vector<std::wstring> families;
    HWND familyCombo = nullptr;
    std::wstring selected;
    int dpi = 96;
    bool done = false;
    bool accepted = false;
};

LRESULT CALLBACK LogFontPickerProc(HWND hwnd, UINT message,
                                   WPARAM wParam, LPARAM lParam) {
    auto* state = reinterpret_cast<LogFontPickerState*>(
        GetWindowLongPtrW(hwnd, GWLP_USERDATA));

    if (message == WM_NCCREATE) {
        const auto* create = reinterpret_cast<const CREATESTRUCTW*>(lParam);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA,
            reinterpret_cast<LONG_PTR>(create->lpCreateParams));
        return TRUE;
    }

    switch (message) {
    case WM_CREATE: {
        const int scale = state->dpi;
        auto d = [scale](int value) { return MulDiv(value, scale, 96); };
        auto child = [&](const wchar_t* type, const wchar_t* text, DWORD style,
                         int x, int y, int width, int height, int id) {
            HWND control = CreateWindowExW(0, type, text,
                WS_CHILD | WS_VISIBLE | style, d(x), d(y), d(width), d(height),
                hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),
                g.instance, nullptr);
            if (control) SendMessageW(control, WM_SETFONT,
                reinterpret_cast<WPARAM>(g.fontBody), TRUE);
            return control;
        };

        child(L"STATIC", L"Font family (each name is shown in its font):",
              SS_LEFT, 16, 12, 350, 20, 10);
        state->familyCombo = child(L"COMBOBOX", L"",
            CBS_DROPDOWNLIST | CBS_OWNERDRAWFIXED | CBS_HASSTRINGS |
                WS_VSCROLL | WS_TABSTOP,
            16, 34, 340, 180, 11);
        HWND ok = child(L"BUTTON", L"OK", WS_TABSTOP | BS_DEFPUSHBUTTON,
                        204, 92, 72, 28, 1);
        HWND cancel = child(L"BUTTON", L"Cancel", WS_TABSTOP | BS_PUSHBUTTON,
                            284, 92, 72, 28, 2);
        if (!state->familyCombo || !ok || !cancel) return -1;

        const int itemHeight = d(24);
        SendMessageW(state->familyCombo, CB_SETITEMHEIGHT, 0, itemHeight);
        SendMessageW(state->familyCombo, CB_SETITEMHEIGHT,
                     static_cast<WPARAM>(-1), itemHeight);
        LRESULT initial = 0;
        for (size_t i = 0; i < state->families.size(); ++i) {
            SendMessageW(state->familyCombo, CB_ADDSTRING, 0,
                         reinterpret_cast<LPARAM>(state->families[i].c_str()));
            if (_wcsicmp(state->families[i].c_str(), state->selected.c_str()) == 0)
                initial = static_cast<LRESULT>(i);
        }
        SendMessageW(state->familyCombo, CB_SETCURSEL, initial, 0);
        SetFocus(state->familyCombo);
        return 0;
    }

    case WM_COMMAND:
        if (LOWORD(wParam) == 1) {
            const LRESULT selection = SendMessageW(state->familyCombo, CB_GETCURSEL, 0, 0);
            if (selection != CB_ERR) {
                state->selected = state->families[static_cast<size_t>(selection)];
                state->accepted = true;
                DestroyWindow(hwnd);
            }
            return 0;
        }
        if (LOWORD(wParam) == 2) {
            DestroyWindow(hwnd);
            return 0;
        }
        break;

    case WM_DRAWITEM: {
        const auto* item = reinterpret_cast<const DRAWITEMSTRUCT*>(lParam);
        if (!item || item->CtlID != 11) break;
        if (item->itemID >= state->families.size()) return TRUE;

        const bool highlighted = (item->itemState & ODS_SELECTED) != 0 &&
            (item->itemState & ODS_COMBOBOXEDIT) == 0;
        FillRect(item->hDC, &item->rcItem,
                 GetSysColorBrush(highlighted ? COLOR_HIGHLIGHT : COLOR_WINDOW));
        SetBkMode(item->hDC, TRANSPARENT);
        SetTextColor(item->hDC,
            GetSysColor(highlighted ? COLOR_HIGHLIGHTTEXT : COLOR_WINDOWTEXT));
        HFONT font = MakeFont(state->families[item->itemID], 100, FW_NORMAL);
        HGDIOBJ oldFont = font ? SelectObject(item->hDC, font) : nullptr;
        RECT textRect = item->rcItem;
        textRect.left += MulDiv(6, state->dpi, 96);
        DrawTextW(item->hDC, state->families[item->itemID].c_str(), -1,
                  &textRect, DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX |
                                 DT_END_ELLIPSIS);
        if (oldFont) SelectObject(item->hDC, oldFont);
        if (font) DeleteObject(font);
        if (item->itemState & ODS_FOCUS)
            DrawFocusRect(item->hDC, &item->rcItem);
        return TRUE;
    }

    case WM_CLOSE:
        DestroyWindow(hwnd);
        return 0;

    case WM_DESTROY:
        state->done = true;
        return 0;
    }

    return DefWindowProcW(hwnd, message, wParam, lParam);
}

bool ShowLogFontPicker(HWND owner, std::wstring& selected) {
    LogFontPickerState state;
    try {
        state.families = EnumerateInstalledFonts();
    } catch (const std::exception& error) {
        ShowError(std::wstring(L"Could not list installed fonts:") +
                  L"\r\n" + Utf8ToWide(error.what()));
        return false;
    }
    if (state.families.empty()) {
        ShowError(L"No installed fonts are available.");
        return false;
    }
    if (std::none_of(state.families.begin(), state.families.end(), [](const auto& family) {
            return _wcsicmp(family.c_str(), g.monoFamily.c_str()) == 0;
        }))
        state.families.push_back(g.monoFamily);
    state.selected = g.monoFamily;
    state.dpi = g.dpi;

    WNDCLASSW pickerClass{};
    pickerClass.lpfnWndProc = LogFontPickerProc;
    pickerClass.hInstance = g.instance;
    pickerClass.lpszClassName = kLogFontPickerClass;
    pickerClass.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    pickerClass.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_BTNFACE + 1);
    SetLastError(0);
    if (!RegisterClassW(&pickerClass) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        ShowError(L"Could not register the log font picker window.");
        return false;
    }

    // 按"客户区大小"反推窗口外框尺寸。直接写死外框大小的话，标题栏和边框会随
    // DPI/系统主题占用不同高度，底部的 OK / Cancel 可能被挤到窗口外面。
    const DWORD dialogStyle = WS_POPUP | WS_CAPTION | WS_SYSMENU;
    const DWORD dialogExStyle = WS_EX_DLGMODALFRAME | WS_EX_CONTROLPARENT;
    RECT frame{0, 0, S(372), S(136)};
    using AdjustWindowRectExForDpiFn = BOOL(WINAPI*)(LPRECT, DWORD, BOOL, DWORD, UINT);
    const auto adjustForDpi = reinterpret_cast<AdjustWindowRectExForDpiFn>(
        reinterpret_cast<void*>(GetProcAddress(
            GetModuleHandleW(L"user32.dll"), "AdjustWindowRectExForDpi")));
    if (!adjustForDpi ||
        !adjustForDpi(&frame, dialogStyle, FALSE, dialogExStyle, static_cast<UINT>(g.dpi)))
        AdjustWindowRectEx(&frame, dialogStyle, FALSE, dialogExStyle);

    HWND dialog = CreateWindowExW(
        dialogExStyle,
        kLogFontPickerClass, L"Log font",
        dialogStyle,
        CW_USEDEFAULT, CW_USEDEFAULT,
        frame.right - frame.left, frame.bottom - frame.top,
        owner, nullptr, g.instance, &state);
    if (!dialog) {
        ShowError(L"Could not create the log font picker window.");
        return false;
    }

    RECT ownerRect{};
    GetWindowRect(owner, &ownerRect);
    RECT dialogRect{};
    GetWindowRect(dialog, &dialogRect);
    SetWindowPos(dialog, HWND_TOP,
        ownerRect.left + ((ownerRect.right - ownerRect.left) -
                          (dialogRect.right - dialogRect.left)) / 2,
        ownerRect.top + ((ownerRect.bottom - ownerRect.top) -
                         (dialogRect.bottom - dialogRect.top)) / 2,
        0, 0, SWP_NOSIZE | SWP_NOACTIVATE);

    EnableWindow(owner, FALSE);
    ShowWindow(dialog, SW_SHOW);
    SetForegroundWindow(dialog);

    MSG message{};
    while (!state.done) {
        const BOOL result = GetMessageW(&message, nullptr, 0, 0);
        if (result <= 0) {
            if (result == 0) PostQuitMessage(static_cast<int>(message.wParam));
            else ShowError(L"Could not process the log font picker window.");
            if (IsWindow(dialog)) DestroyWindow(dialog);
            break;
        }
        if (!IsDialogMessageW(dialog, &message)) {
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
    }

    EnableWindow(owner, TRUE);
    SetForegroundWindow(owner);
    if (state.accepted) selected = std::move(state.selected);
    return state.accepted;
}

COLORREF StatusColor() {
    const Theme& t = *g.theme;
    return g.shuttingDown ? t.warning : g.running ? t.running : t.subtext;
}

void HideToTray() {
    AddTrayIcon();
    // 托盘图标不可用时绝不隐藏窗口，否则用户无法再打开它。
    if (!g.trayAdded) return;

    const bool wasVisible = IsWindowVisible(g.window) != FALSE;
    ShowWindow(g.window, SW_HIDE);

    // 每次运行只在第一次隐藏时提示一下，免得用户以为程序已经退出了。
    static bool hinted = false;
    if (wasVisible && !hinted) {
        hinted = true;
        ShowTrayBalloon(
            L"sing-box Launcher",
            g.running ? L"Still running in the tray."
                      : L"Minimized to the tray.",
            false);
    }
}

void UpdateUI() {
    if (!g.window) return;

    if (g.toggle) {
        EnableWindow(g.toggle, !g.shuttingDown);
        InvalidateRect(g.toggle, nullptr, FALSE);
    }
    if (g.status) {
        SetWindowTextW(g.status,
            g.shuttingDown ? L"Stopping..." :
            g.running ? L"Running"
                      : L"Stopped");
        InvalidateRect(g.status, nullptr, TRUE);
    }
    UpdateTrayIcon();
}

void LayoutControls(HWND hwnd) {
    RECT rc{};
    GetClientRect(hwnd, &rc);
    const int width = rc.right;
    const int height = rc.bottom;

    const int margin = S(24);
    const int headerRight = S(64) + S(16);  // 给右上角开关留出的宽度
    const int panelTop = S(94);
    const int panelBottom = height - S(68);
    const int pad = S(10);
    const int rowHeight = S(34);
    const int rowTop = height - S(24) - rowHeight;

    const RECT panel{margin, panelTop, std::max(margin + S(100), width - margin),
                     std::max(panelTop + S(80), panelBottom)};
    if (!EqualRect(&panel, &g.panelRect)) {
        g.panelRect = panel;
        InvalidateRect(hwnd, nullptr, FALSE);
    }

    HDWP dwp = BeginDeferWindowPos(8);
    auto place = [&](HWND control, int x, int y, int w, int h) {
        if (control && dwp)
            dwp = DeferWindowPos(dwp, control, nullptr, x, y, std::max(1, w), std::max(1, h),
                                 SWP_NOZORDER | SWP_NOACTIVATE);
    };

    place(g.title, margin, S(20), width - 2 * margin - headerRight, S(32));
    place(g.status, margin, S(54), width - 2 * margin - headerRight, S(24));
    place(g.toggle, width - margin - S(64), S(26), S(64), S(34));
    place(g.log, panel.left + pad, panel.top + pad,
          (panel.right - panel.left) - 2 * pad, (panel.bottom - panel.top) - 2 * pad);

    const int clearWidth = S(104);
    const int fontButtonWidth = S(82);
    const int switchWidth = S(44), switchHeight = S(24);
    const int fontButtonX = margin + clearWidth + S(10);
    const int switchX = fontButtonX + fontButtonWidth + S(20);
    place(g.clearButton, margin, rowTop, clearWidth, rowHeight);
    place(g.logFontButton, fontButtonX, rowTop, fontButtonWidth, rowHeight);
    place(g.autoScrollSwitch, switchX, rowTop + (rowHeight - switchHeight) / 2,
          switchWidth, switchHeight);
    place(g.autoScrollLabel, switchX + switchWidth + S(10), rowTop, S(140), rowHeight);

    if (dwp) EndDeferWindowPos(dwp);
}

void ToggleAutoScroll() {
    g.autoScroll = !g.autoScroll;
    if (g.autoScrollSwitch) InvalidateRect(g.autoScrollSwitch, nullptr, FALSE);
    if (g.autoScroll && g.log) SendMessageW(g.log, WM_VSCROLL, SB_BOTTOM, 0);
}

void ShowFromTray() {
    if (!g.window) return;
    ShowWindow(g.window, IsIconic(g.window) ? SW_RESTORE : SW_SHOW);
    SetForegroundWindow(g.window);
    if (g.running) ReadProcessOutput();
    else ReadLogFile();  // 隐藏期间暂停了日志刷新，这里补上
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
        g.dpi = QueryDpi(hwnd);

        // 以管理员运行（TUN 模式常见）时，UIPI 会拦截来自普通权限进程的消息，
        // 显式放行 TaskbarCreated（Explorer 重启）与"唤起窗口"消息。
        if (g.taskbarCreated)
            ChangeWindowMessageFilterEx(hwnd, g.taskbarCreated, MSGFLT_ALLOW, nullptr);
        if (g.activateMessage)
            ChangeWindowMessageFilterEx(hwnd, g.activateMessage, MSGFLT_ALLOW, nullptr);

        auto id = [](int value) {
            return reinterpret_cast<HMENU>(static_cast<INT_PTR>(value));
        };
        const HINSTANCE inst = g.instance;
        constexpr DWORD kChild = WS_CHILD | WS_VISIBLE;

        g.title = CreateWindowExW(0, L"STATIC", L"sing-box",
            kChild | SS_LEFT | SS_NOPREFIX | SS_ENDELLIPSIS,
            0, 0, 10, 10, hwnd, nullptr, inst, nullptr);
        g.status = CreateWindowExW(0, L"STATIC", L"Stopped",
            kChild | SS_LEFT | SS_NOPREFIX | SS_ENDELLIPSIS,
            0, 0, 10, 10, hwnd, nullptr, inst, nullptr);
        g.toggle = CreateWindowExW(0, kToggleClass, L"",
            kChild | WS_TABSTOP, 0, 0, 10, 10, hwnd, id(1001), inst, nullptr);
        g.log = CreateWindowExW(0, L"RICHEDIT50W", L"",
            kChild | ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL |
            WS_VSCROLL | ES_NOHIDESEL,
            0, 0, 10, 10, hwnd, nullptr, inst, nullptr);
        g.clearButton = CreateWindowExW(0, kButtonClass, L"Clear logs",
            kChild | WS_TABSTOP, 0, 0, 10, 10, hwnd, id(1003), inst, nullptr);
        g.logFontButton = CreateWindowExW(0, kButtonClass, L"Log font...",
            kChild | WS_TABSTOP, 0, 0, 10, 10, hwnd, id(1006), inst, nullptr);
        g.autoScrollSwitch = CreateWindowExW(0, kToggleClass, L"",
            kChild | WS_TABSTOP, 0, 0, 10, 10, hwnd, id(1004), inst, nullptr);
        g.autoScrollLabel = CreateWindowExW(0, L"STATIC", L"Auto-scroll",
            kChild | SS_LEFT | SS_CENTERIMAGE | SS_NOTIFY | SS_NOPREFIX,
            0, 0, 10, 10, hwnd, id(1005), inst, nullptr);

        // RichEdit 默认文本上限较低，显式提高以容纳较长日志。
        SendMessageW(g.log, EM_SETLIMITTEXT, 1000000, 0);
        SendMessageW(g.log, EM_SETMARGINS, EC_LEFTMARGIN | EC_RIGHTMARGIN,
                     MAKELPARAM(S(4), S(4)));

        ApplyFonts();
        LayoutControls(hwnd);
        OpenLogReader();
        ApplyTheme(true);
        SetTimer(hwnd, kTimerId, kPollIntervalMs, nullptr);
        AddTrayIcon();
        UpdateUI();
        if (!g.startupNotice.empty()) AppendLog(g.startupNotice);
        if (g.startAfterElevation)
            PostMessageW(hwnd, WM_COMMAND, MAKEWPARAM(1001, 0), 0);
        return 0;
    }

    case WM_GETMINMAXINFO: {
        auto* info = reinterpret_cast<MINMAXINFO*>(lParam);
        info->ptMinTrackSize.x = S(520);
        info->ptMinTrackSize.y = S(420);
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

    case WM_DPICHANGED: {
        g.dpi = HIWORD(wParam);
        const RECT* suggested = reinterpret_cast<const RECT*>(lParam);
        SetWindowPos(hwnd, nullptr, suggested->left, suggested->top,
                     suggested->right - suggested->left,
                     suggested->bottom - suggested->top,
                     SWP_NOZORDER | SWP_NOACTIVATE);
        ApplyFonts();
        SendMessageW(g.log, EM_SETMARGINS, EC_LEFTMARGIN | EC_RIGHTMARGIN,
                     MAKELPARAM(S(4), S(4)));
        LayoutControls(hwnd);
        InvalidateRect(hwnd, nullptr, TRUE);
        return 0;
    }

    case WM_ERASEBKGND: {
        if (!g.bgBrush || !g.theme) break;
        HDC dc = reinterpret_cast<HDC>(wParam);
        RECT client{};
        GetClientRect(hwnd, &client);
        FillRect(dc, &client, g.bgBrush);
        DrawRoundRectAA(dc, g.panelRect, S(12),
                        g.theme->panel, g.theme->panelBorder, g.theme->bg);
        return 1;
    }

    case WM_CTLCOLORSTATIC:
    case WM_CTLCOLOREDIT: {
        if (!g.bgBrush || !g.panelBrush || !g.theme) break;
        HDC dc = reinterpret_cast<HDC>(wParam);
        HWND control = reinterpret_cast<HWND>(lParam);
        const Theme& t = *g.theme;
        if (control == g.log) {  // 只读 RichEdit 也会发 WM_CTLCOLORSTATIC
            SetTextColor(dc, g.logTheme->text);
            SetBkColor(dc, g.logTheme->background);
            return reinterpret_cast<LRESULT>(g.logBrush);
        }
        COLORREF color = t.text;
        if (control == g.status) color = StatusColor();
        else if (control == g.autoScrollLabel) color = t.subtext;
        SetTextColor(dc, color);
        SetBkColor(dc, t.bg);
        return reinterpret_cast<LRESULT>(g.bgBrush);
    }

    case WM_KEYDOWN:
        // 焦点还在窗口本身时按 Tab：把焦点交给第一个可操作的控件（再用 Tab 继续切换）。
        if (wParam == VK_TAB) {
            HWND first = GetNextDlgTabItem(hwnd, nullptr, GetKeyState(VK_SHIFT) < 0 ? TRUE : FALSE);
            if (first) SetFocus(first);
            return 0;
        }
        break;

    // 系统主题/配色变化：立即跟随（同时 WM_TIMER 里也会轮询，双保险）。
    case WM_SETTINGCHANGE:
    case WM_THEMECHANGED:
        ApplyTheme(false);
        return 0;

    case kHideToTrayMessage:
        if (IsIconic(hwnd)) HideToTray();
        return 0;

    case kStopDoneMessage:
        OnStopDone(wParam != 0);
        return 0;

    case kElevationHandoffMessage:
        FinishExit();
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
            g.logCurrentLineStart = 0;
            g.logCurrentLinePrefix.clear();
            return 0;
        case 1004:
        case 1005:
            ToggleAutoScroll();
            return 0;
        case 1006: {
            std::wstring selected;
            if (ShowLogFontPicker(hwnd, selected)) {
                if (selected != g.monoFamily) {
                    g.monoFamily = selected;
                    ApplyFonts();
                }
                if (selected != g.config.logFont)
                    SaveLogFontSetting(selected);
            }
            return 0;
        }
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
            ApplyTheme(false);  // 轮询系统主题（读两个注册表值，开销可忽略）

            if (g.running) {
                // 即使窗口隐藏也要持续读取管道，避免子进程因管道写满而阻塞。
                ReadProcessOutput();
            } else if (IsWindowVisible(hwnd)) {
                ReadLogFile();
            }

            if (g.running && !g.shuttingDown && !IsProcessAlive()) {
                ReadProcessOutput();
                DWORD code = 0;
                GetExitCodeProcess(g.process.hProcess, &code);
                CloseProcessHandles();
                const std::wstring codeText = FormatExitCode(code);
                AppendLog(std::wstring(L"\r\n========== sing-box exited (code ") +
                          codeText +
                          L") ==========\r\n");
                UpdateUI();

                // 窗口藏在托盘里时，进程自己退出了用户是看不到的：弹个气泡提醒。
                if (!IsWindowVisible(hwnd)) {
                    const std::wstring detail =
                        std::wstring(L"Exit code ") + codeText +
                        L". See the log for details.";
                    ShowTrayBalloon(L"sing-box has exited",
                                    detail.c_str(), code != 0);
                }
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
        if (g.exitRequested) return 0;
        if (g.config.exitOnClose) {
            ExitApplication(true);
            return 0;
        }
        HideToTray();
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
        if (g.fontTitle) { DeleteObject(g.fontTitle); g.fontTitle = nullptr; }
        if (g.fontBody) { DeleteObject(g.fontBody); g.fontBody = nullptr; }
        if (g.fontLog) { DeleteObject(g.fontLog); g.fontLog = nullptr; }
        if (g.bgBrush) { DeleteObject(g.bgBrush); g.bgBrush = nullptr; }
        if (g.panelBrush) { DeleteObject(g.panelBrush); g.panelBrush = nullptr; }
        if (g.logBrush) { DeleteObject(g.logBrush); g.logBrush = nullptr; }
        if (g.instanceMutex) {
            CloseHandle(g.instanceMutex);
            g.instanceMutex = nullptr;
        }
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

bool IsElevatedStartCommandLine(const wchar_t* commandLine) {
    if (!commandLine) return false;
    while (*commandLine == L' ' || *commandLine == L'\t')
        ++commandLine;

    size_t length = std::wcslen(commandLine);
    while (length > 0 &&
           (commandLine[length - 1] == L' ' || commandLine[length - 1] == L'\t'))
        --length;

    return length == std::wcslen(kElevatedStartArgument) &&
        std::wcsncmp(commandLine, kElevatedStartArgument, length) == 0;
}
} // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR commandLine, int showCommand) {
    // 若清单文件没有声明 DPI 感知，这里兜底声明 Per-Monitor V2（已声明时调用会失败，忽略即可）。
    // 必须在创建任何窗口之前完成。
    if (HMODULE user32 = GetModuleHandleW(L"user32.dll")) {
        using SetProcessDpiAwarenessContextFn = BOOL(WINAPI*)(HANDLE);
        const auto setContext = reinterpret_cast<SetProcessDpiAwarenessContextFn>(
            reinterpret_cast<void*>(
                GetProcAddress(user32, "SetProcessDpiAwarenessContext")));
        if (setContext) setContext(reinterpret_cast<HANDLE>(static_cast<INT_PTR>(-4)));
    }

    // 单实例：必须放在最前面，这样第二个实例不会读写配置、也不会弹任何对话框。
    const bool elevatedStart = IsElevatedStartCommandLine(commandLine);
    g.activateMessage = RegisterWindowMessageW(L"sing-box.Launcher.Activate");
    HANDLE instanceMutex = nullptr;
    for (int attempt = 0;; ++attempt) {
        SetLastError(0);
        HANDLE candidate = CreateMutexW(
            nullptr, FALSE, L"Local\\sing-box-launcher.SingleInstance");
        const DWORD mutexError = GetLastError();
        const bool alreadyExists = mutexError == ERROR_ALREADY_EXISTS ||
            (!candidate && mutexError == ERROR_ACCESS_DENIED);

        if (!alreadyExists) {
            if (!candidate) {
                ShowError(std::wstring(L"Could not create the single-instance mutex. Error: ") +
                          std::to_wstring(mutexError));
                return 1;
            }
            instanceMutex = candidate;
            break;
        }

        if (candidate) CloseHandle(candidate);
        if (elevatedStart && attempt < 100) {
            Sleep(100);
            continue;
        }
        if (elevatedStart) {
            ShowError(L"Could not take over the launcher after elevation.");
            return 1;
        }

        ActivateExistingInstance();
        return 0;
    }
    g.instanceMutex = instanceMutex;
    g.startAfterElevation = elevatedStart;

    try {
        g.baseDirectory = GetExecutableDirectory();
    } catch (const std::exception& error) {
        MessageBoxA(nullptr, error.what(), "sing-box Launcher",
                    MB_OK | MB_ICONERROR);
        return 1;
    }

    if (!LoadConfig()) return 1;

    g.richEditModule = LoadSystemLibrary(L"Msftedit.dll");
    if (!g.richEditModule) {
        ShowError(L"Could not load Msftedit.dll.");
        if (instanceMutex) CloseHandle(instanceMutex);
        return 1;
    }

    g.instance = instance;
    g.taskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");
    LoadEmbeddedFonts(instance);   // 装入 resources/ 里编译进 exe 的字体
    ApplySavedLogFont();           // 失败只会在日志里提示，不会阻止启动
    g.dpi = QueryDpi(nullptr);     // 先用系统 DPI 估算初始窗口大小

    INITCOMMONCONTROLSEX controls{sizeof(controls), ICC_STANDARD_CLASSES};
    InitCommonControlsEx(&controls);

    WNDCLASSW switchClass{};
    switchClass.lpfnWndProc = SwitchProc;
    switchClass.hInstance = instance;
    switchClass.lpszClassName = kToggleClass;
    switchClass.hCursor = LoadCursorW(nullptr, IDC_HAND);
    if (!RegisterClassW(&switchClass)) return 1;

    WNDCLASSW buttonClass{};
    buttonClass.lpfnWndProc = ButtonProc;
    buttonClass.hInstance = instance;
    buttonClass.lpszClassName = kButtonClass;
    buttonClass.hCursor = LoadCursorW(nullptr, IDC_HAND);
    if (!RegisterClassW(&buttonClass)) return 1;

    WNDCLASSEXW windowClass{};
    windowClass.cbSize = sizeof(windowClass);
    windowClass.style = CS_HREDRAW | CS_VREDRAW;
    windowClass.lpfnWndProc = WindowProc;
    windowClass.hInstance = instance;
    windowClass.lpszClassName = kWindowClass;
    windowClass.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    windowClass.hbrBackground = nullptr;  // 背景由 WM_ERASEBKGND 按主题绘制
    // 窗口/任务栏图标：使用 app.rc 里的 IDI_APP(101)，没有则回退系统默认。
    windowClass.hIcon = LoadIconW(instance, MAKEINTRESOURCEW(101));
    windowClass.hIconSm = static_cast<HICON>(LoadImageW(
        instance, MAKEINTRESOURCEW(101), IMAGE_ICON,
        GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), 0));
    if (!RegisterClassExW(&windowClass)) return 1;

    HWND hwnd = CreateWindowExW(
        0, kWindowClass, L"sing-box Launcher",
        WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
        CW_USEDEFAULT, CW_USEDEFAULT, S(700), S(560),
        nullptr, nullptr, instance, nullptr);
    if (!hwnd) return 1;

    ShowWindow(hwnd, showCommand);
    UpdateWindow(hwnd);

    MSG message{};
    while (GetMessageW(&message, nullptr, 0, 0) > 0) {
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }
    if (g.richEditModule) FreeLibrary(g.richEditModule);
    if (g.instanceMutex) CloseHandle(g.instanceMutex);
    return static_cast<int>(message.wParam);
}
