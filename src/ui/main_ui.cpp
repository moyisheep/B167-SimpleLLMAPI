// SimpleLLMAPI 控制台 — SDL3 + Dear ImGui
//
// 独立监控面板：约 1 秒轮询 /api/stats?format=tsv，
// 历史数据（/api/history）仅在落库版本 history_rev 变化或切换时间范围时刷新。

#include <imgui.h>
#include <imgui_impl_sdl3.h>
#include <imgui_impl_sdlrenderer3.h>

#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>   // Windows 下由 SDL 提供 WinMain 入口并解析命令行

#include <curl/curl.h>

#ifdef _WIN32
#include <shellapi.h>
#endif

#include <algorithm>
#include <atomic>
#include <cfloat>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cmath>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

// ---------------------------------------------------------------------------
// 暗色主题
// ---------------------------------------------------------------------------
namespace {

// UI 全局状态：主题切换、语言、SDL 窗口句柄。
bool        g_light_theme = false;
bool        g_english     = false;   // 界面语言：false=中文，true=English
SDL_Window* g_window       = nullptr;
float       g_ui_scale     = 1.0f;    // 显示缩放（125% 屏 → 1.25）

/// 按显示缩放换算逻辑像素。
inline float S(float v) { return v * g_ui_scale; }

/// 语言开关：同时给中英两串，按当前语言取一个。
inline const char* L(const char* zh, const char* en) {
    return g_english ? en : zh;
}

// 用户设置（端口、token、主题、窗口尺寸），启动时读、退出时写。
struct UiSettings {
    int         port    = 8787;
    std::string token;
    bool        light   = false;
    bool        english = false;
    int         width   = 1200;
    int         height  = 780;
};
UiSettings  g_settings;
bool        g_autostart     = true;   // 核心没起时自动拉起同目录的核心
bool        g_autostart_done = false;
int         g_selected_prov  = -1;     // 详情弹窗选中的上游下标
bool        g_detail_open    = false; // 详情弹窗是否待打开（只做上升沿，避免每帧重开）
#ifdef _WIN32
void*       g_core_process   = nullptr; // 由界面拉起的核心进程句柄
#endif

/// 设置文件位置：优先 %APPDATA%\SimpleLLMAPI\ui.ini，装到 Program Files 也能写。
std::string SettingsPath() {
    const char* appdata = std::getenv("APPDATA");
    if (appdata && *appdata) {
        std::error_code ec;
        const std::filesystem::path dir = std::filesystem::path(appdata) / "SimpleLLMAPI";
        std::filesystem::create_directories(dir, ec);
        return (dir / "ui.ini").string();
    }
    const char* base = SDL_GetBasePath();
    std::string dir = base ? base : "";
    if (base) SDL_free(const_cast<char*>(base));
    return dir + "ui.ini";
}

void LoadSettings() {
    std::ifstream in(SettingsPath());
    std::string line;
    while (std::getline(in, line)) {
        const std::size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        const std::string k = line.substr(0, eq);
        const std::string v = line.substr(eq + 1);
        if (k == "port")        g_settings.port   = std::atoi(v.c_str());
        else if (k == "token")  g_settings.token  = v;
        else if (k == "light")  g_settings.light  = (v == "1");
        else if (k == "width")  g_settings.width  = std::atoi(v.c_str());
        else if (k == "height") g_settings.height = std::atoi(v.c_str());
        else if (k == "english") g_settings.english = (v == "1");
    }
    if (g_settings.port <= 0 || g_settings.port > 65535) g_settings.port = 8787;
    g_settings.width  = std::max(1000, g_settings.width);
    g_settings.height = std::max(640, g_settings.height);
}

void SaveSettings() {
    std::ofstream out(SettingsPath(), std::ios::trunc);
    if (!out) return;
    int w = g_settings.width, h = g_settings.height;
    if (g_window) SDL_GetWindowSize(g_window, &w, &h);
    // 窗口尺寸按 1x 逻辑像素存，换不同缩放的显示器也能还原成合适的物理大小。
    if (g_ui_scale > 0.0f) {
        w = static_cast<int>(std::lround(w / g_ui_scale));
        h = static_cast<int>(std::lround(h / g_ui_scale));
    }
    out << "port=" << g_settings.port << "\n";
    out << "token=" << g_settings.token << "\n";
    out << "light=" << (g_light_theme ? 1 : 0) << "\n";
    out << "width=" << w << "\n";
    out << "height=" << h << "\n";
    out << "english=" << (g_settings.english ? 1 : 0) << "\n";
}

#ifdef _WIN32
std::wstring ToWide(const std::string& s) {
    if (s.empty()) return std::wstring();
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
    std::wstring w((size_t)n, 0);
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), w.data(), n);
    return w;
}

/// 找同目录下的核心可执行文件。
std::string FindCoreExe() {
    const char* base = SDL_GetBasePath();
    std::string dir = base ? base : "";
    if (base) SDL_free(const_cast<char*>(base));
    const std::string cand = dir + "SimpleLLMAPI.exe";
    if (std::filesystem::exists(cand)) return cand;
    return "";
}

/// 核心日志文件：%APPDATA%\SimpleLLMAPI\core.log（没有 APPDATA 就放 exe 同目录）。
std::string CoreLogPath() {
    const char* appdata = std::getenv("APPDATA");
    if (appdata && *appdata) {
        std::error_code ec;
        const std::filesystem::path dir = std::filesystem::path(appdata) / "SimpleLLMAPI";
        std::filesystem::create_directories(dir, ec);
        return (dir / "core.log").string();
    }
    const char* base = SDL_GetBasePath();
    std::string dir = base ? base : "";
    if (base) SDL_free(const_cast<char*>(base));
    return dir + "core.log";
}

/// 拉起核心（仅 Windows）。
/// 用 CREATE_NO_WINDOW 免得弹一个黑框，标准输出/错误转到 core.log；
/// 进程句柄存起来，界面退出时一并收掉。
bool StartCore(const std::string& exe, int port, std::string& err) {
    std::wstring cmd = L"\"" + ToWide(exe) + L"\" serve --port " + std::to_wstring(port);

    // 日志句柄要可继承，才能传给子进程的 stdout/stderr。
    SECURITY_ATTRIBUTES sa {};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    HANDLE log = CreateFileW(ToWide(CoreLogPath()).c_str(), FILE_APPEND_DATA,
                             FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_ALWAYS,
                             FILE_ATTRIBUTE_NORMAL, nullptr);

    STARTUPINFOW        si {};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput  = nullptr;
    si.hStdOutput = log;
    si.hStdError  = log;

    PROCESS_INFORMATION pi {};
    std::vector<wchar_t> buf(cmd.begin(), cmd.end());
    buf.push_back(L'\0');
    const DWORD flags = CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT;
    if (!CreateProcessW(nullptr, buf.data(), nullptr, nullptr, TRUE, flags, nullptr, nullptr, &si, &pi)) {
        if (log != INVALID_HANDLE_VALUE) CloseHandle(log);
        err = "CreateProcess 失败";
        return false;
    }
    if (log != INVALID_HANDLE_VALUE) CloseHandle(log);   // 子进程已拿到副本
    CloseHandle(pi.hThread);
    g_core_process = pi.hProcess;
    return true;
}
#endif

// ---------------------------------------------------------------------------
// 主题：深色为主，单一强调色，靠留白和层次而不是粗边框
// ---------------------------------------------------------------------------
constexpr ImVec4 kAccent(0.34f, 0.62f, 0.98f, 1.0f);
constexpr ImVec4 kGood(0.30f, 0.78f, 0.55f, 1.0f);
constexpr ImVec4 kWarn(0.96f, 0.72f, 0.35f, 1.0f);
constexpr ImVec4 kBad(0.92f, 0.42f, 0.42f, 1.0f);

inline ImVec4 Muted() { return ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled); }

void ApplyTheme() {
    ImGuiStyle& s = ImGui::GetStyle();
    s.WindowRounding    = 0.0f;
    s.ChildRounding     = 12.0f;
    s.PopupRounding     = 12.0f;
    s.FrameRounding     = 7.0f;
    s.GrabRounding      = 7.0f;
    s.ScrollbarRounding = 9.0f;
    s.TabRounding       = 7.0f;
    s.WindowPadding     = ImVec2(16.0f, 14.0f);
    s.FramePadding      = ImVec2(11.0f, 6.0f);
    s.ItemSpacing       = ImVec2(10.0f, 8.0f);
    s.CellPadding       = ImVec2(9.0f, 6.0f);
    s.WindowBorderSize  = 0.0f;
    s.ChildBorderSize   = 1.0f;
    s.ScrollbarSize     = 10.0f;
    s.AntiAliasedLines  = true;
    s.AntiAliasedFill   = true;

    ImVec4* c = s.Colors;
    if (g_light_theme) {
        c[ImGuiCol_WindowBg]            = ImVec4(0.949f, 0.957f, 0.969f, 1.0f);
        c[ImGuiCol_ChildBg]             = ImVec4(1.000f, 1.000f, 1.000f, 1.0f);
        c[ImGuiCol_PopupBg]             = ImVec4(1.000f, 1.000f, 1.000f, 1.0f);
        c[ImGuiCol_Border]              = ImVec4(0.10f, 0.14f, 0.22f, 0.13f);
        c[ImGuiCol_Text]                = ImVec4(0.12f, 0.15f, 0.20f, 1.0f);
        c[ImGuiCol_TextDisabled]        = ImVec4(0.45f, 0.49f, 0.55f, 1.0f);
        c[ImGuiCol_FrameBg]             = ImVec4(0.898f, 0.914f, 0.937f, 1.0f);
        c[ImGuiCol_FrameBgHovered]      = ImVec4(0.855f, 0.878f, 0.914f, 1.0f);
        c[ImGuiCol_FrameBgActive]       = ImVec4(0.820f, 0.847f, 0.894f, 1.0f);
        c[ImGuiCol_Button]              = ImVec4(0.882f, 0.898f, 0.925f, 1.0f);
        c[ImGuiCol_ButtonHovered]       = ImVec4(0.835f, 0.859f, 0.902f, 1.0f);
        c[ImGuiCol_ButtonActive]        = ImVec4(0.792f, 0.820f, 0.871f, 1.0f);
        c[ImGuiCol_Header]              = ImVec4(0.847f, 0.878f, 0.925f, 1.0f);
        c[ImGuiCol_HeaderHovered]       = ImVec4(0.800f, 0.843f, 0.910f, 1.0f);
        c[ImGuiCol_HeaderActive]        = ImVec4(0.749f, 0.804f, 0.886f, 1.0f);
        c[ImGuiCol_TabSelected]         = ImVec4(1.000f, 1.000f, 1.000f, 1.0f);
        c[ImGuiCol_TabHovered]          = ImVec4(0.902f, 0.918f, 0.945f, 1.0f);
        c[ImGuiCol_TableHeaderBg]       = ImVec4(0.886f, 0.906f, 0.933f, 1.0f);
        c[ImGuiCol_TableBorderStrong]   = ImVec4(0.10f, 0.14f, 0.22f, 0.16f);
        c[ImGuiCol_TableBorderLight]    = ImVec4(0.10f, 0.14f, 0.22f, 0.07f);
        c[ImGuiCol_TableRowBgAlt]       = ImVec4(0.10f, 0.14f, 0.22f, 0.022f);
        c[ImGuiCol_CheckMark]           = ImVec4(0.16f, 0.45f, 0.85f, 1.0f);
        c[ImGuiCol_Separator]           = ImVec4(0.10f, 0.14f, 0.22f, 0.13f);
        c[ImGuiCol_SliderGrab]          = ImVec4(0.16f, 0.45f, 0.85f, 1.0f);
        c[ImGuiCol_SliderGrabActive]    = ImVec4(0.16f, 0.45f, 0.85f, 1.0f);
        c[ImGuiCol_ScrollbarBg]         = ImVec4(0, 0, 0, 0);
        c[ImGuiCol_ScrollbarGrab]       = ImVec4(0.10f, 0.14f, 0.22f, 0.20f);
        c[ImGuiCol_ScrollbarGrabHovered]= ImVec4(0.10f, 0.14f, 0.22f, 0.34f);
        c[ImGuiCol_PlotHistogram]       = ImVec4(0.16f, 0.45f, 0.85f, 1.0f);
    } else {
        c[ImGuiCol_WindowBg]            = ImVec4(0.063f, 0.071f, 0.086f, 1.0f);
        c[ImGuiCol_ChildBg]             = ImVec4(0.094f, 0.102f, 0.122f, 1.0f);
        c[ImGuiCol_PopupBg]             = ImVec4(0.110f, 0.120f, 0.145f, 1.0f);
        c[ImGuiCol_Border]              = ImVec4(1, 1, 1, 0.06f);
        c[ImGuiCol_Text]                = ImVec4(0.89f, 0.91f, 0.94f, 1.0f);
        c[ImGuiCol_TextDisabled]        = ImVec4(0.45f, 0.48f, 0.54f, 1.0f);
        c[ImGuiCol_FrameBg]             = ImVec4(0.135f, 0.145f, 0.170f, 1.0f);
        c[ImGuiCol_FrameBgHovered]      = ImVec4(0.175f, 0.190f, 0.220f, 1.0f);
        c[ImGuiCol_FrameBgActive]       = ImVec4(0.215f, 0.235f, 0.270f, 1.0f);
        c[ImGuiCol_Button]              = ImVec4(0.145f, 0.160f, 0.190f, 1.0f);
        c[ImGuiCol_ButtonHovered]       = ImVec4(0.205f, 0.225f, 0.265f, 1.0f);
        c[ImGuiCol_ButtonActive]        = ImVec4(0.250f, 0.280f, 0.330f, 1.0f);
        c[ImGuiCol_Header]              = ImVec4(0.190f, 0.210f, 0.250f, 1.0f);
        c[ImGuiCol_HeaderHovered]       = ImVec4(0.240f, 0.265f, 0.315f, 1.0f);
        c[ImGuiCol_HeaderActive]        = ImVec4(0.280f, 0.310f, 0.370f, 1.0f);
        c[ImGuiCol_TabSelected]         = ImVec4(0.180f, 0.210f, 0.260f, 1.0f);
        c[ImGuiCol_TabHovered]          = ImVec4(0.170f, 0.190f, 0.230f, 1.0f);
        c[ImGuiCol_TableHeaderBg]       = ImVec4(0.125f, 0.135f, 0.160f, 1.0f);
        c[ImGuiCol_TableBorderStrong]   = ImVec4(1, 1, 1, 0.10f);
        c[ImGuiCol_TableBorderLight]    = ImVec4(1, 1, 1, 0.04f);
        c[ImGuiCol_TableRowBgAlt]       = ImVec4(1, 1, 1, 0.015f);
        c[ImGuiCol_CheckMark]           = kAccent;
        c[ImGuiCol_Separator]           = ImVec4(1, 1, 1, 0.07f);
        c[ImGuiCol_SliderGrab]          = kAccent;
        c[ImGuiCol_SliderGrabActive]    = kAccent;
        c[ImGuiCol_ScrollbarBg]         = ImVec4(0, 0, 0, 0);
        c[ImGuiCol_ScrollbarGrab]       = ImVec4(1, 1, 1, 0.16f);
        c[ImGuiCol_ScrollbarGrabHovered]= ImVec4(1, 1, 1, 0.28f);
        c[ImGuiCol_PlotHistogram]       = kAccent;
    }

    // 所有尺寸按显示器缩放统一放大；每次切主题都会重设基础值再缩放，不会累积。
    s.ScaleAllSizes(g_ui_scale);
}

// ---------------------------------------------------------------------------
// HTTP 后台轮询（libcurl）
// ---------------------------------------------------------------------------
struct Meta {
    std::string version = "?";
    long        uptime_s = 0;
    long        port     = 0;
    long long   history_rev = 0;
    long        requests = 0;
    long        ok       = 0;
    long        fail     = 0;
    long        tokens   = 0;
};

struct ProvRow {
    std::string name, base;
    int models = 0, keys = 0, cooldown = 0;
    int ok = 0, fail = 0, latency = 0;
    int rpm_used = 0, rpm_limit = 0;
    int rpd_used = 0, rpd_limit = 0;
    int tpm_used = 0, tpm_limit = 0;
    int disabled = 0;
};

struct RecRow {
    long long   ts = 0;
    std::string provider, model;
    int  status = 0;
    long ttfb   = 0;
    bool ok     = false;
};

/// 实时模型指标（/api/stats 的 #models 段）：模型 -> 次数 / 错误数 / 平均首字延迟。
struct ModelRow {
    std::string model;
    long        count    = 0;
    long        err      = 0;
    long        avg_ttfb = 0;
};

/// 调用历史里按小时的一行。
struct HistHour {
    long long hour_ts = 0;
    long long requests = 0, ok = 0, fail = 0;
    long long prompt_tokens = 0, completion_tokens = 0, tokens = 0;
    double    avg_ttfb = 0.0;
};

/// 调用历史里按天的一行。
struct HistDay {
    std::string date;
    long long requests = 0, ok = 0, fail = 0;
    long long prompt_tokens = 0, completion_tokens = 0, tokens = 0;
    double    avg_ttfb = 0.0;
};

/// 调用历史里按上游 / 按模型的汇总行。
struct HistGroup {
    std::string name;
    long long requests = 0, ok = 0, fail = 0;
    long long prompt_tokens = 0, completion_tokens = 0, tokens = 0;
    double    avg_ttfb = 0.0, p50_ttfb = 0.0, p95_ttfb = 0.0;
};

struct HistLat {
    long long lo_ms = 0, hi_ms = 0, count = 0;
};

/// 调用历史总量。
struct HistTotal {
    std::string range = "30d";
    int         days = 0;
    long long   rev = 0, from_ts = 0, to_ts = 0;
    long long   requests = 0, ok = 0, fail = 0;
    long long   prompt_tokens = 0, completion_tokens = 0, tokens = 0;
    double      avg_ttfb = 0.0, p50_ttfb = 0.0, p95_ttfb = 0.0;
    int         active_providers = 0, active_models = 0;
};

struct HistData {
    HistTotal total;
    std::vector<HistHour>  hours;
    std::vector<HistDay>   daily;
    std::vector<HistGroup> provs;
    std::vector<HistGroup> models;
    std::vector<HistLat>   latency;
};

/// 历史明细的一条请求记录（/api/history/records）。
struct HistRec {
    long long   ts = 0;
    std::string provider, model;
    int         status = 0;
    bool        ok = false;
    int         ttfb_ms = 0;
    long long   prompt_tokens = 0, completion_tokens = 0;
    std::string source;
};

struct HistRecPage {
    long long total = 0;
    int limit = 0, offset = 0;
    std::vector<HistRec> rows;
};

struct Snapshot {
    Meta                  meta;
    std::vector<ProvRow>  provs;
    std::vector<RecRow>   recs;
    std::vector<ModelRow> models;
    HistData              hist;
    std::vector<std::string> catalog;    // /v1/models 的可用模型目录
    bool                  connected  = false;
    bool                  hist_ok    = false;
    int                   error_kind = 0;   // 0=无 1=需要 token 2=核心未连接
    long long             updated_at = 0;
};

/// 轮询线程不碰 UI 语言状态，错误文案留到渲染线程再取。
const char* ErrorText(int kind) {
    if (kind == 1) return L("需要 token · 启动时加 --token <与核心一致的 token>",
                            "Token required · start with --token <same token as the core>");
    if (kind == 2) return L("核心未连接 · 请先启动 SimpleLLMAPI",
                            "Core not connected · start SimpleLLMAPI first");
    return "";
}

std::mutex              g_snap_mu;
Snapshot                g_snapshot;
std::atomic<bool>       g_poll_stop{false};

// parse_stats / parse_history 的定义在文件后部，这里先声明，供轮询线程使用。
void parse_stats(const std::string& body, Snapshot& snap);
bool parse_history(const std::string& body, HistData& out);
bool parse_records(const std::string& body, HistRecPage& out);

double SteadyNow() {
    return std::chrono::duration<double>(
               std::chrono::steady_clock::now().time_since_epoch()).count();
}

std::string UrlEncode(const std::string& s) {
    static const char* hex = "0123456789ABCDEF";
    std::string out;
    for (unsigned char c : s) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
            c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(hex[c >> 4]);
            out.push_back(hex[c & 0xF]);
        }
    }
    return out;
}

// 轮询开关：暂停时保留上一帧数据，force 用于 F5 立刻重取。
std::atomic<bool>       g_pause{false};
std::atomic<bool>       g_force_refresh{false};
std::atomic<int>        g_port{8787};          // 界面上可改，改完立即重连
std::atomic<int>        g_range_days{30};      // 统计/历史共用时间窗：0=全部 1=24h N=最近N天
std::mutex              g_token_mu;
std::string             g_token;

/// 明细查询（UI 线程发起，轮询线程代跑 curl，避免界面卡顿）。
struct RecordQuery {
    long long   from_ts = 0, to_ts = 0;
    std::string provider, model;
    int         ok_filter = -1;   // -1 全部 0 仅失败 1 仅成功
    int         limit = 100, offset = 0;
    bool        append = false;
    long long   seq = 0;
};
struct RecordState {
    bool        loading = false;
    bool        ok = false;
    bool        available = true;
    long long   done_seq = 0;
    HistRecPage page;
};
std::mutex        g_rec_mu;
RecordQuery       g_rec_req;
RecordState       g_rec_state;
std::atomic<bool> g_rec_pending{false};

void RequestRecords(long long from_ts, long long to_ts, const std::string& provider,
                    const std::string& model, int ok_filter, int offset, bool append) {
    std::lock_guard<std::mutex> lk(g_rec_mu);
    g_rec_req.from_ts  = from_ts;
    g_rec_req.to_ts    = to_ts;
    g_rec_req.provider = provider;
    g_rec_req.model    = model;
    g_rec_req.ok_filter = ok_filter;
    g_rec_req.limit    = 100;
    g_rec_req.offset   = offset;
    g_rec_req.append   = append;
    g_rec_req.seq++;
    g_rec_state.loading = true;
    g_rec_pending.store(true);
}

/// 在线测试：一次流式请求的进度与结果。
struct TestRun {
    bool        running   = false;
    bool        ok        = false;
    bool        cancelled = false;
    bool        have_first = false;
    long        code      = 0;
    double      started   = 0;      // 发出时刻（steady 秒）
    double      ttfb_s    = 0;      // 首个内容分片到达耗时
    double      secs      = 0;      // 总耗时
    long        chunks    = 0;      // 收到的内容分片数
    std::string text;
    std::string model;
};
std::mutex      g_test_mu;
TestRun         g_test;
std::thread     g_test_thread;
std::atomic<bool> g_test_cancel{false};

size_t CurlWriteCb(char* ptr, size_t size, size_t nmemb, std::string* buf) {
    buf->append(ptr, size * nmemb);
    return size * nmemb;
}

/// 拉一个 GET 接口，body 收正文，http_code 回状态码。
bool Fetch(CURL* curl, const std::string& url, const std::string& token,
           long& http_code, std::string& body) {
    body.clear();
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, CurlWriteCb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &body);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, 2000L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, 1000L);

    struct curl_slist* headers = nullptr;
    if (!token.empty()) {
        std::string auth = "Authorization: Bearer " + token;
        headers = curl_slist_append(nullptr, auth.c_str());
        curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    }

    CURLcode res = curl_easy_perform(curl);
    if (headers) curl_slist_free_all(headers);
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);
    return res == CURLE_OK;
}

void PollThread() {
    CURL* curl = curl_easy_init();
    if (!curl) return;

    std::string base;
    std::string token;

    HistData hist_cache;
    bool     hist_ok       = false;
    int      last_range    = -1;
    long long last_rev     = -1;
    double   last_hist_at  = -1e18;
    double   last_cat_at   = -1e18;
    bool     was_connected = false;
    std::vector<std::string> catalog;

    while (!g_poll_stop.load()) {
        // 明细请求：按需代跑，不阻塞界面线程。
        if (g_rec_pending.exchange(false)) {
            RecordQuery rq;
            {
                std::lock_guard<std::mutex> lk(g_rec_mu);
                rq = g_rec_req;
            }
            std::string tok;
            { std::lock_guard<std::mutex> lk(g_token_mu); tok = g_token; }
            const std::string rbase = "http://127.0.0.1:" + std::to_string(g_port.load());
            std::string url = rbase + "/api/history/records?format=tsv&limit=" +
                              std::to_string(rq.limit) + "&offset=" + std::to_string(rq.offset);
            if (rq.from_ts > 0) url += "&from=" + std::to_string(rq.from_ts);
            if (rq.to_ts > 0)   url += "&to=" + std::to_string(rq.to_ts);
            if (!rq.provider.empty()) url += "&provider=" + UrlEncode(rq.provider);
            if (!rq.model.empty())    url += "&model=" + UrlEncode(rq.model);
            if (rq.ok_filter == 0)      url += "&ok=0";
            else if (rq.ok_filter == 1) url += "&ok=1";

            long        code = 0;
            std::string body;
            const bool fetched = Fetch(curl, url, tok, code, body);
            HistRecPage page;
            const bool parsed = fetched && code == 200 && parse_records(body, page);

            std::lock_guard<std::mutex> lk(g_rec_mu);
            if (g_rec_req.seq == rq.seq) {
                g_rec_state.loading = false;
                if (parsed) {
                    g_rec_state.ok        = true;
                    g_rec_state.available = true;
                    if (rq.append) {
                        g_rec_state.page.total = page.total;
                        for (auto& r : page.rows) g_rec_state.page.rows.push_back(std::move(r));
                    } else {
                        g_rec_state.page = std::move(page);
                    }
                } else {
                    g_rec_state.ok        = false;
                    g_rec_state.available = (code != 503);
                    if (!rq.append) g_rec_state.page = HistRecPage();
                }
                g_rec_state.done_seq = rq.seq;
            }
        }

        const bool force = g_force_refresh.exchange(false);
        if (!g_pause.load() || force) {
            // 端口和 token 界面上随时能改，这里每轮取一次最新的。
            base = "http://127.0.0.1:" + std::to_string(g_port.load());
            { std::lock_guard<std::mutex> lk(g_token_mu); token = g_token; }

            long        code = 0;
            std::string body;

            Snapshot snap;
            if (Fetch(curl, base + "/api/stats?format=tsv", token, code, body) && code == 200) {
                parse_stats(body, snap);
                snap.connected = true;
                snap.updated_at = (long long)std::time(nullptr);
            } else if (code == 401) {
                snap.error_kind = 1;
            } else {
                snap.error_kind = 2;
            }

            const double now = SteadyNow();
            if (snap.connected) {
                // 可用模型目录：变化很少，30 秒或重连/强制刷新时再拉。
                if (!was_connected || force || now - last_cat_at >= 30.0) {
                    long        mcode = 0;
                    std::string mbody;
                    if (Fetch(curl, base + "/v1/models", token, mcode, mbody) && mcode == 200) {
                        std::vector<std::string> next;
                        size_t pos = 0;
                        while ((pos = mbody.find("\"id\"", pos)) != std::string::npos) {
                            const size_t colon = mbody.find(':', pos);
                            if (colon == std::string::npos) break;
                            const size_t q1 = mbody.find('"', colon);
                            if (q1 == std::string::npos) break;
                            const size_t q2 = mbody.find('"', q1 + 1);
                            if (q2 == std::string::npos) break;
                            next.push_back(mbody.substr(q1 + 1, q2 - q1 - 1));
                            pos = q2;
                        }
                        catalog = std::move(next);
                        last_cat_at = now;
                    }
                }
                snap.catalog = catalog;

                // 历史：范围切换、重连或落库版本变化时刷新；高频变化时节流 ≥2 秒。
                const int       range = g_range_days.load();
                const long long rev   = snap.meta.history_rev;
                const bool need_hist =
                    !was_connected || force || range != last_range ||
                    (rev != last_rev && now - last_hist_at >= 2.0);
                if (need_hist) {
                    long        hcode = 0;
                    std::string hbody;
                    const std::string label =
                        range <= 0 ? "all" : (range == 1 ? "24h" : std::to_string(range) + "d");
                    if (Fetch(curl, base + "/api/history?range=" + label + "&format=tsv",
                              token, hcode, hbody) && hcode == 200) {
                        HistData parsed;
                        if (parse_history(hbody, parsed)) {
                            hist_cache = std::move(parsed);
                            hist_ok    = true;
                            last_rev   = rev;
                        } else {
                            hist_ok = false;
                        }
                        last_range   = range;
                        last_hist_at = now;
                    } else {
                        hist_ok      = false;
                        last_range   = range;
                        last_hist_at = now;
                        if (hcode == 503) last_rev = rev;
                    }
                }
            } else {
                last_cat_at = -1e18;
                hist_ok     = false;
            }
            snap.hist    = hist_cache;
            snap.hist_ok = snap.connected && hist_ok;
            was_connected = snap.connected;

            {
                std::lock_guard<std::mutex> lock(g_snap_mu);
                g_snapshot = std::move(snap);
            }
        }

        for (int i = 0; i < 20 && !g_poll_stop.load(); ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }

    curl_easy_cleanup(curl);
}

/// JSON 字符串转义（提示词里可能有引号换行）。
std::string EscapeJson(const std::string& s) {
    std::string out;
    for (char c : s) {
        if (c == '"' || c == '\\') { out.push_back('\\'); out.push_back(c); }
        else if (c == '\n') out += "\\n";
        else if (c == '\r') out += "\\r";
        else if (c == '\t') out += "\\t";
        else out.push_back(c);
    }
    return out;
}

/// 从返回里抠出 choices[0].message.content / delta.content。
std::string ExtractContent(const std::string& json) {
    const size_t p = json.find("\"content\"");
    if (p == std::string::npos) return {};
    const size_t colon = json.find(':', p + 9);
    if (colon == std::string::npos) return {};
    size_t i = colon + 1;
    while (i < json.size() && (json[i] == ' ' || json[i] == '\t' || json[i] == '\r' || json[i] == '\n'))
        ++i;
    if (i >= json.size() || json[i] != '"') return {};   // content 为 null 等非字符串
    auto hexval = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    auto read_hex4 = [&](size_t at, unsigned& out) -> bool {
        if (at + 4 > json.size()) return false;
        unsigned v = 0;
        for (size_t k = 0; k < 4; ++k) {
            const int h = hexval(json[at + k]);
            if (h < 0) return false;
            v = (v << 4) | static_cast<unsigned>(h);
        }
        out = v;
        return true;
    };
    auto push_utf8 = [](std::string& out, unsigned cp) {
        if (cp <= 0x7F) {
            out.push_back(static_cast<char>(cp));
        } else if (cp <= 0x7FF) {
            out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else if (cp <= 0xFFFF) {
            out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else {
            out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
    };
    std::string out;
    for (++i; i < json.size() && json[i] != '"'; ++i) {
        if (json[i] != '\\') { out.push_back(json[i]); continue; }
        if (i + 1 >= json.size()) break;
        const char e = json[++i];
        if (e == 'n') out.push_back('\n');
        else if (e == 't') out.push_back('\t');
        else if (e == 'r') out.push_back('\r');
        else if (e == 'b') out.push_back('\b');
        else if (e == 'f') out.push_back('\f');
        else if (e == 'u') {
            unsigned cp = 0;
            if (!read_hex4(i + 1, cp)) continue;
            i += 4;
            if (cp >= 0xD800 && cp <= 0xDBFF && i + 6 < json.size() &&
                json[i + 1] == '\\' && json[i + 2] == 'u') {
                unsigned lo = 0;
                if (read_hex4(i + 3, lo) && lo >= 0xDC00 && lo <= 0xDFFF) {
                    cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                    i += 6;
                }
            }
            push_utf8(out, cp);
        } else {
            out.push_back(e);
        }
    }
    return out;
}

/// 请求中途可以叫停（取消按钮 / 关窗口时用）。
int TestProgressCb(void*, double, double, double, double) {
    return g_test_cancel.load() ? 1 : 0;
}

struct StreamCtx {
    std::string pending;    // 未凑齐一行的残留
    std::string raw;        // 原始响应（错误或非流式回退用，封顶 64 KB）
    std::chrono::steady_clock::time_point start;
};

/// 处理一行 SSE / NDJSON：解析出增量内容并即时追加到 g_test.text。
void FeedStreamLine(const std::string& raw_line, StreamCtx* ctx) {
    std::string line = raw_line;
    if (!line.empty() && line.back() == '\r') line.pop_back();
    std::string payload;
    if (line.rfind("data:", 0) == 0) {
        payload = line.substr(5);
    } else if (!line.empty() && line[0] == '{') {
        payload = line;                       // 也兼容逐行 JSON
    } else {
        return;
    }
    const size_t b = payload.find_first_not_of(" \t");
    if (b == std::string::npos) return;
    payload.erase(0, b);
    if (payload == "[DONE]") return;
    const std::string piece = ExtractContent(payload);
    if (piece.empty()) return;
    const double t = std::chrono::duration<double>(
                         std::chrono::steady_clock::now() - ctx->start).count();
    std::lock_guard<std::mutex> lk(g_test_mu);
    if (!g_test.have_first) { g_test.have_first = true; g_test.ttfb_s = t; }
    g_test.text += piece;
    ++g_test.chunks;
}

size_t TestWriteCb(char* ptr, size_t size, size_t nmemb, StreamCtx* ctx) {
    const size_t n = size * nmemb;
    if (ctx->raw.size() < 65536) {
        const size_t room = 65536 - ctx->raw.size();
        ctx->raw.append(ptr, std::min(n, room));
    }
    ctx->pending.append(ptr, n);
    size_t nl;
    while ((nl = ctx->pending.find('\n')) != std::string::npos) {
        FeedStreamLine(ctx->pending.substr(0, nl), ctx);
        ctx->pending.erase(0, nl + 1);
    }
    return n;
}

/// 发一次测试请求（流式 SSE，逐片追加结果）。
void RunTest(int port, const std::string& token, const std::string& model, const std::string& prompt) {
    CURL* curl = curl_easy_init();
    if (!curl) return;
    const std::string url = "http://127.0.0.1:" + std::to_string(port) + "/v1/chat/completions";
    const std::string body = "{\"model\":\"" + EscapeJson(model) +
                             "\",\"messages\":[{\"role\":\"user\",\"content\":\"" +
                             EscapeJson(prompt) + "\"}],\"stream\":true}";
    StreamCtx ctx;
    ctx.start = std::chrono::steady_clock::now();
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_POST, 1L);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body.c_str());
    curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, static_cast<long>(body.size()));
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, TestWriteCb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &ctx);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, 120000L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, 3000L);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, TestProgressCb);
    struct curl_slist* headers = nullptr;
    headers = curl_slist_append(headers, "Content-Type: application/json");
    headers = curl_slist_append(headers, "Accept: text/event-stream");
    if (!token.empty())
        headers = curl_slist_append(headers, ("Authorization: Bearer " + token).c_str());
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);

    const CURLcode res = curl_easy_perform(curl);
    if (!ctx.pending.empty()) FeedStreamLine(ctx.pending, &ctx);
    long   code = 0;
    double secs = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);
    curl_easy_getinfo(curl, CURLINFO_TOTAL_TIME, &secs);
    const char* err = curl_easy_strerror(res);
    const std::string errtext = err ? err : "";
    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);

    const bool cancelled = g_test_cancel.load() ||
                           res == CURLE_ABORTED_BY_CALLBACK;
    const bool ok = !cancelled && (res == CURLE_OK && code >= 200 && code < 300);

    std::lock_guard<std::mutex> lk(g_test_mu);
    g_test.running   = false;
    g_test.ok        = ok;
    g_test.cancelled = cancelled;
    g_test.code      = code;
    g_test.secs      = secs;
    if (ok) {
        if (g_test.text.empty()) g_test.text = ExtractContent(ctx.raw);
        if (g_test.text.empty()) g_test.text = ctx.raw;   // 上游没按流式返回时兜底
    } else if (g_test.text.empty()) {
        if (!ctx.raw.empty()) g_test.text = ctx.raw;
        else if (!cancelled)  g_test.text = errtext;
    }
}

bool IsConnected() {
    std::lock_guard<std::mutex> lock(g_snap_mu);
    return g_snapshot.connected;
}

Snapshot GetSnapshot() {
    std::lock_guard<std::mutex> lock(g_snap_mu);
    return g_snapshot;
}

// ---------------------------------------------------------------------------
// TSV 解析
// ---------------------------------------------------------------------------
std::vector<std::string> SplitTabs(const std::string& line) {
    std::vector<std::string> out;
    std::size_t start = 0;
    while (true) {
        std::size_t pos = line.find('\t', start);
        if (pos == std::string::npos) {
            out.push_back(line.substr(start));
            return out;
        }
        out.push_back(line.substr(start, pos - start));
        start = pos + 1;
    }
}

long ToLong(const std::string& s) { return std::atol(s.c_str()); }

void parse_stats(const std::string& body, Snapshot& snap) {
    std::istringstream in(body);
    std::string line;
    int section = 0;

    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty()) continue;
        if (line[0] == '#') {
            if (line == "#providers") section = 1;
            else if (line == "#models") section = 2;
            else if (line == "#recent") section = 3;
            else section = 0;
            continue;
        }

        auto f = SplitTabs(line);

        if (section == 0 && f.size() >= 2) {
            if      (f[0] == "version")   snap.meta.version   = f[1];
            else if (f[0] == "uptime_s")  snap.meta.uptime_s  = ToLong(f[1]);
            else if (f[0] == "port")      snap.meta.port      = ToLong(f[1]);
            else if (f[0] == "history_rev") snap.meta.history_rev = std::atoll(f[1].c_str());
            else if (f[0] == "requests")  snap.meta.requests  = ToLong(f[1]);
            else if (f[0] == "ok")        snap.meta.ok        = ToLong(f[1]);
            else if (f[0] == "fail")      snap.meta.fail      = ToLong(f[1]);
            else if (f[0] == "tokens")    snap.meta.tokens    = ToLong(f[1]);
            continue;
        }

        if (section == 1) {
            if (f[0] == "name" || f.size() < 13) continue;
            ProvRow p;
            p.name      = f[0];
            p.base      = f[1];
            p.models    = (int)ToLong(f[2]);
            p.keys      = (int)ToLong(f[3]);
            p.cooldown  = (int)ToLong(f[4]);
            p.ok        = (int)ToLong(f[5]);
            p.fail      = (int)ToLong(f[6]);
            p.latency   = (int)ToLong(f[7]);
            p.rpm_used  = (int)ToLong(f[8]);
            p.rpm_limit = (int)ToLong(f[9]);
            p.rpd_used  = (int)ToLong(f[10]);
            p.rpd_limit = (int)ToLong(f[11]);
            p.disabled  = (int)ToLong(f[12]);
            if (f.size() >= 15) {
                p.tpm_used  = (int)ToLong(f[13]);
                p.tpm_limit = (int)ToLong(f[14]);
            }
            snap.provs.push_back(std::move(p));
        }

        if (section == 2) {
            if (f[0] == "model" || f.size() < 4) continue;
            ModelRow m;
            m.model    = f[0];
            m.count    = ToLong(f[1]);
            m.err      = ToLong(f[2]);
            m.avg_ttfb = ToLong(f[3]);
            snap.models.push_back(std::move(m));
        }

        if (section == 3) {
            if (f[0] == "epoch_s" || f.size() < 6) continue;
            RecRow r;
            r.ts       = std::atoll(f[0].c_str());
            r.provider = f[1];
            r.model    = f[2];
            r.status   = (int)ToLong(f[3]);
            r.ttfb     = ToLong(f[4]);
            r.ok       = ToLong(f[5]) != 0;
            snap.recs.push_back(std::move(r));
        }
    }
}

bool parse_history(const std::string& body, HistData& out) {
    std::istringstream in(body);
    std::string line;
    int  section = -1;   // 0 meta 1 total 2 hourly 3 daily 4 providers 5 models 6 latency
    bool saw = false;

    auto parse_group = [](const std::vector<std::string>& f, HistGroup& g) {
        g.name              = f[0];
        g.requests          = std::atoll(f[1].c_str());
        g.ok                = std::atoll(f[2].c_str());
        g.fail              = std::atoll(f[3].c_str());
        g.prompt_tokens     = std::atoll(f[4].c_str());
        g.completion_tokens = std::atoll(f[5].c_str());
        g.tokens            = std::atoll(f[6].c_str());
        g.avg_ttfb          = std::atof(f[7].c_str());
        g.p50_ttfb          = std::atof(f[8].c_str());
        g.p95_ttfb          = std::atof(f[9].c_str());
    };

    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty()) continue;
        if (line[0] == '#') {
            if      (line == "#meta")      { section = 0; saw = true; }
            else if (line == "#total")     section = 1;
            else if (line == "#hourly")    section = 2;
            else if (line == "#daily")     section = 3;
            else if (line == "#providers") section = 4;
            else if (line == "#models")    section = 5;
            else if (line == "#latency")   section = 6;
            else section = -1;
            continue;
        }

        auto f = SplitTabs(line);

        if (section == 0 && f.size() >= 2) {
            auto& t = out.total;
            if      (f[0] == "range")   t.range   = f[1];
            else if (f[0] == "days")    t.days    = (int)ToLong(f[1]);
            else if (f[0] == "rev")     t.rev     = std::atoll(f[1].c_str());
            else if (f[0] == "from_ts") t.from_ts = std::atoll(f[1].c_str());
            else if (f[0] == "to_ts")   t.to_ts   = std::atoll(f[1].c_str());
            continue;
        }

        if (section == 1 && f.size() >= 2) {
            auto& t = out.total;
            if      (f[0] == "requests")          t.requests          = std::atoll(f[1].c_str());
            else if (f[0] == "ok")                t.ok                = std::atoll(f[1].c_str());
            else if (f[0] == "fail")              t.fail              = std::atoll(f[1].c_str());
            else if (f[0] == "prompt_tokens")     t.prompt_tokens     = std::atoll(f[1].c_str());
            else if (f[0] == "completion_tokens") t.completion_tokens = std::atoll(f[1].c_str());
            else if (f[0] == "tokens")            t.tokens            = std::atoll(f[1].c_str());
            else if (f[0] == "avg_ttfb_ms")       t.avg_ttfb          = std::atof(f[1].c_str());
            else if (f[0] == "p50_ttfb_ms")       t.p50_ttfb          = std::atof(f[1].c_str());
            else if (f[0] == "p95_ttfb_ms")       t.p95_ttfb          = std::atof(f[1].c_str());
            else if (f[0] == "active_providers")  t.active_providers  = (int)ToLong(f[1]);
            else if (f[0] == "active_models")     t.active_models     = (int)ToLong(f[1]);
            continue;
        }

        if (section == 2 && f.size() >= 8 && f[0] != "hour_ts") {
            HistHour h;
            h.hour_ts           = std::atoll(f[0].c_str());
            h.requests          = std::atoll(f[1].c_str());
            h.ok                = std::atoll(f[2].c_str());
            h.fail              = std::atoll(f[3].c_str());
            h.prompt_tokens     = std::atoll(f[4].c_str());
            h.completion_tokens = std::atoll(f[5].c_str());
            h.tokens            = std::atoll(f[6].c_str());
            h.avg_ttfb          = std::atof(f[7].c_str());
            out.hours.push_back(std::move(h));
            continue;
        }

        if (section == 3 && f.size() >= 8 && f[0] != "date") {
            HistDay d;
            d.date              = f[0];
            d.requests          = std::atoll(f[1].c_str());
            d.ok                = std::atoll(f[2].c_str());
            d.fail              = std::atoll(f[3].c_str());
            d.prompt_tokens     = std::atoll(f[4].c_str());
            d.completion_tokens = std::atoll(f[5].c_str());
            d.tokens            = std::atoll(f[6].c_str());
            d.avg_ttfb          = std::atof(f[7].c_str());
            out.daily.push_back(std::move(d));
            continue;
        }

        if (section == 4 && f.size() >= 10 && f[0] != "provider") {
            HistGroup g;
            parse_group(f, g);
            out.provs.push_back(std::move(g));
            continue;
        }

        if (section == 5 && f.size() >= 10 && f[0] != "model") {
            HistGroup g;
            parse_group(f, g);
            out.models.push_back(std::move(g));
            continue;
        }

        if (section == 6 && f.size() >= 3 && f[0] != "lo_ms") {
            HistLat l;
            l.lo_ms = std::atoll(f[0].c_str());
            l.hi_ms = std::atoll(f[1].c_str());
            l.count = std::atoll(f[2].c_str());
            out.latency.push_back(l);
        }
    }
    return saw;
}

bool parse_records(const std::string& body, HistRecPage& out) {
    std::istringstream in(body);
    std::string line;
    int  section = -1;
    bool saw = false;

    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty()) continue;
        if (line[0] == '#') {
            if      (line == "#meta")    { section = 0; saw = true; }
            else if (line == "#records") { section = 1; saw = true; }
            else section = -1;
            continue;
        }

        auto f = SplitTabs(line);

        if (section == 0 && f.size() >= 2) {
            if      (f[0] == "total")  out.total  = std::atoll(f[1].c_str());
            else if (f[0] == "limit")  out.limit  = (int)ToLong(f[1]);
            else if (f[0] == "offset") out.offset = (int)ToLong(f[1]);
            continue;
        }

        if (section == 1 && f.size() >= 9 && f[0] != "ts") {
            HistRec r;
            r.ts                = std::atoll(f[0].c_str());
            r.provider          = f[1];
            r.model             = f[2];
            r.status            = (int)ToLong(f[3]);
            r.ok                = ToLong(f[4]) != 0;
            r.ttfb_ms           = (int)ToLong(f[5]);
            r.prompt_tokens     = std::atoll(f[6].c_str());
            r.completion_tokens = std::atoll(f[7].c_str());
            r.source            = f[8];
            out.rows.push_back(std::move(r));
        }
    }
    return saw;
}

// ---------------------------------------------------------------------------
// UI 渲染
// ---------------------------------------------------------------------------
// ---------------------------------------------------------------------------

// UI 渲染

// ---------------------------------------------------------------------------
// 界面：左侧导航 + 右侧内容，四个页面
// ---------------------------------------------------------------------------

/// 千分位，方便看大数字。
std::string Human(long long n) {
    const bool neg = n < 0;
    const unsigned long long v = neg ? static_cast<unsigned long long>(-n)
                                     : static_cast<unsigned long long>(n);
    const std::string s = std::to_string(v);
    std::string out;
    int cnt = 0;
    for (int i = static_cast<int>(s.size()) - 1; i >= 0; --i) {
        out.push_back(s[i]);
        if (++cnt % 3 == 0 && i > 0) out.push_back(',');
    }
    if (neg) out.push_back('-');
    std::reverse(out.begin(), out.end());
    return out;
}

/// 大数字压缩：1234 → 1.2k，1234567 → 1.2M，省表格宽度。
std::string Compact(long long n) {
    const bool  neg = n < 0;
    const double v  = neg ? -static_cast<double>(n) : static_cast<double>(n);
    char buf[32];
    if (v < 1000.0) {
        snprintf(buf, sizeof(buf), "%lld", n);
    } else if (v < 1000000.0) {
        const double k = v / 1000.0;
        if (std::fabs(k - std::round(k)) < 0.05) snprintf(buf, sizeof(buf), "%lldk", (long long)std::round(k));
        else snprintf(buf, sizeof(buf), "%.1fk", k);
    } else {
        const double m = v / 1000000.0;
        if (std::fabs(m - std::round(m)) < 0.05) snprintf(buf, sizeof(buf), "%lldM", (long long)std::round(m));
        else snprintf(buf, sizeof(buf), "%.1fM", m);
    }
    return buf;
}

/// 太长的名字截断加省略号（不切坏 UTF-8），完整内容用悬浮提示看。
std::string Ellipsis(const std::string& s, size_t max_chars) {
    if (s.size() <= max_chars) return s;
    size_t cut = max_chars - 1;
    while (cut > 0 && (static_cast<unsigned char>(s[cut]) & 0xC0) == 0x80) --cut;
    return s.substr(0, cut) + "…";
}

/// 时间戳转 HH:MM:SS。
std::string ClockText(long long epoch) {
    if (epoch <= 0) return "-";
    time_t tt = static_cast<time_t>(epoch);
    struct tm lt {};
#ifdef _WIN32
    localtime_s(&lt, &tt);
#else
    localtime_r(&tt, &lt);
#endif
    char buf[16];
    snprintf(buf, sizeof(buf), "%02d:%02d:%02d", lt.tm_hour, lt.tm_min, lt.tm_sec);
    return buf;
}

void ToggleFullscreen() {
    if (!g_window) return;
    const bool full = (SDL_GetWindowFlags(g_window) & SDL_WINDOW_FULLSCREEN) != 0;
    SDL_SetWindowFullscreen(g_window, !full);
}

/// 时间戳转 MM-DD HH:MM:SS。
std::string DateTimeText(long long epoch) {
    if (epoch <= 0) return "-";
    time_t tt = static_cast<time_t>(epoch);
    struct tm lt {};
#ifdef _WIN32
    localtime_s(&lt, &tt);
#else
    localtime_r(&tt, &lt);
#endif
    char buf[24];
    snprintf(buf, sizeof(buf), "%02d-%02d %02d:%02d:%02d", lt.tm_mon + 1, lt.tm_mday,
             lt.tm_hour, lt.tm_min, lt.tm_sec);
    return buf;
}

/// 小时桶标签：MM-DD HH:00。
std::string HourBucketText(long long epoch) {
    if (epoch <= 0) return "-";
    time_t tt = static_cast<time_t>(epoch);
    struct tm lt {};
#ifdef _WIN32
    localtime_s(&lt, &tt);
#else
    localtime_r(&tt, &lt);
#endif
    char buf[24];
    snprintf(buf, sizeof(buf), "%02d-%02d %02d:00", lt.tm_mon + 1, lt.tm_mday, lt.tm_hour);
    return buf;
}

/// 趋势图用的小时标签：HH:00。
std::string HourClock(long long epoch) {
    if (epoch <= 0) return "-";
    time_t tt = static_cast<time_t>(epoch);
    struct tm lt {};
#ifdef _WIN32
    localtime_s(&lt, &tt);
#else
    localtime_r(&tt, &lt);
#endif
    char buf[12];
    snprintf(buf, sizeof(buf), "%02d:00", lt.tm_hour);
    return buf;
}

/// "YYYY-MM-DD" → 本地自然日 [from, to)。
bool DayBounds(const std::string& date, long long& from_ts, long long& to_ts) {
    int y = 0, m = 0, d = 0;
    if (std::sscanf(date.c_str(), "%d-%d-%d", &y, &m, &d) != 3) return false;
    struct tm t {};
    t.tm_year = y - 1900;
    t.tm_mon  = m - 1;
    t.tm_mday = d;
    t.tm_isdst = -1;
    const time_t start = mktime(&t);
    if (start == static_cast<time_t>(-1)) return false;
    t.tm_mday += 1;
    t.tm_isdst = -1;
    const time_t end = mktime(&t);
    if (end == static_cast<time_t>(-1)) return false;
    from_ts = static_cast<long long>(start);
    to_ts   = static_cast<long long>(end);
    return true;
}

std::string RangeLabel(int days) {
    if (days <= 0) return "all";
    if (days == 1) return "24h";
    return std::to_string(days) + "d";
}

std::string RangeText(int days) {
    if (days <= 0) return L("全部", "All");
    if (days == 1) return L("24 小时", "24h");
    return std::to_string(days) + L(" 天", "d");
}

/// 胶囊切换按钮：选中态用 Header 底色。
bool TogglePill(const char* label, bool sel) {
    if (sel) ImGui::PushStyleColor(ImGuiCol_Button, ImGui::GetStyleColorVec4(ImGuiCol_Header));
    const bool clicked = ImGui::SmallButton(label);
    if (sel) ImGui::PopStyleColor();
    return clicked;
}

void SwitchRange(int days) {
    if (g_range_days.load() == days) return;
    g_range_days.store(days);
    g_force_refresh.store(true);
}

/// 统计/历史页时间范围切换。include365=true 时多给一个 365 天。
void DrawRangePills(bool include365) {
    bool first = true;
    auto pill = [&](int days, const char* zh, const char* en) {
        if (!first) ImGui::SameLine();
        first = false;
        if (TogglePill(L(zh, en), g_range_days.load() == days) && g_range_days.load() != days)
            SwitchRange(days);
    };
    pill(1, "24 小时", "24h");
    pill(7, "7 天", "7d");
    pill(30, "30 天", "30d");
    pill(90, "90 天", "90d");
    if (include365) pill(365, "365 天", "365d");
    pill(0, "全部", "All");
}

enum class Page { Overview, Providers, Models, History, Test };

Page        g_page          = Page::Overview;
char        g_filter[128] = "";
std::string g_toast;
double      g_toast_until   = 0.0;
ImFont*     g_font_small    = nullptr;   // 12.5
ImFont*     g_font_body     = nullptr;   // 15
ImFont*     g_font_sec      = nullptr;   // 19
ImFont*     g_font_title    = nullptr;   // 24

int  g_trend_metric        = 0;     // 0=请求 1=Token
int  g_model_metric        = 0;     // 模型排行排序指标
bool g_recent_errors_only  = false; // 统计页最近请求过滤

/// 记录明细弹窗的过滤条件与打开请求。
struct DetailFilter {
    long long   from_ts = 0, to_ts = 0;
    std::string provider, model;
    int         ok_filter = -1;
    std::string title;
};
DetailFilter g_detail;
bool g_records_open = false;   // 上升沿触发 OpenPopup（与轮询线程无关）

void OpenRecords(const DetailFilter& f) {
    g_detail = f;
    g_detail.ok_filter = -1;
    {
        std::lock_guard<std::mutex> lk(g_rec_mu);
        g_rec_state = RecordState();
    }
    RequestRecords(f.from_ts, f.to_ts, f.provider, f.model, -1, 0, false);
    g_records_open = true;
}

double NowSeconds() {
    return std::chrono::duration<double>(
               std::chrono::steady_clock::now().time_since_epoch()).count();
}

/// 底部浮层提示条：2.5 秒后淡出。
void Toast(const std::string& msg) {
    g_toast = msg;
    g_toast_until = NowSeconds() + 2.5;
}

/// 复制接口地址并给出提示。
void CopyEndpoint() {
    ImGui::SetClipboardText(("http://127.0.0.1:" + std::to_string(g_port.load()) + "/v1").c_str());
    Toast(L("接口地址已复制到剪贴板", "Endpoint copied to clipboard"));
}

std::string UptimeText(long long sec) {
    if (sec <= 0) return "-";
    char buf[48];
    const long long d = sec / 86400;
    const long long h = (sec % 86400) / 3600;
    const long long m = (sec % 3600) / 60;
    if (g_english) {
        if (d > 0) snprintf(buf, sizeof(buf), "%lldd %lldh", d, h);
        else if (h > 0) snprintf(buf, sizeof(buf), "%lldh %lldm", h, m);
        else snprintf(buf, sizeof(buf), "%lldm %llds", m, sec % 60);
    } else {
        if (d > 0) snprintf(buf, sizeof(buf), "%lld \u5929 %lld \u5c0f\u65f6", d, h);
        else if (h > 0) snprintf(buf, sizeof(buf), "%lld \u5c0f\u65f6 %lld \u5206", h, m);
        else snprintf(buf, sizeof(buf), "%lld \u5206 %lld \u79d2", m, sec % 60);
    }
    return buf;
}

/// 状态色：正常 / 冷却 / 停用 / 全失败。
ImVec4 ProviderColor(const ProvRow& p) {
    if (p.disabled > 0) return kBad;
    if (p.cooldown > 0) return kWarn;
    if (p.fail > 0 && p.ok == 0) return kBad;
    return kGood;
}

/// ImVec4 → ImU32（ImDrawList 只收 ImU32）。
inline ImU32 U32(ImVec4 c) {
    return IM_COL32((int)(c.x * 255.0f + 0.5f), (int)(c.y * 255.0f + 0.5f),
                    (int)(c.z * 255.0f + 0.5f), (int)(c.w * 255.0f + 0.5f));
}

/// 状态点：字体字库里没有实心圆字符，直接画一个圆点。
void DotInline(ImVec4 c) {
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const float h = ImGui::GetTextLineHeight();
    dl->AddCircleFilled(ImVec2(p.x + S(4.0f), p.y + h * 0.5f), S(4.0f), U32(c));
    ImGui::TextUnformatted("  ");
}

/// 侧栏导航项：整行可点，选中态左侧色条 + 淡底色。
bool NavItem(const char* label, bool active) {
    const float h = S(32.0f);
    const ImVec2 pos = ImGui::GetCursorScreenPos();
    const float w = ImGui::GetContentRegionAvail().x;
    const bool clicked = ImGui::InvisibleButton(label, ImVec2(w, h));
    const bool hovered = ImGui::IsItemHovered();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    if (active)
        dl->AddRectFilled(pos, ImVec2(pos.x + w, pos.y + h),
                          U32(ImVec4(kAccent.x, kAccent.y, kAccent.z, 0.18f)), S(5.0f));
    else if (hovered)
        dl->AddRectFilled(pos, ImVec2(pos.x + w, pos.y + h),
                          U32(ImVec4(1, 1, 1, g_light_theme ? 0.05f : 0.07f)), S(5.0f));
    if (active)
        dl->AddRectFilled(pos, ImVec2(pos.x + S(3.0f), pos.y + h), U32(kAccent), S(2.0f));
    const ImVec4 tc = active ? (g_light_theme ? ImVec4(0.10f, 0.16f, 0.28f, 1.0f)
                                               : ImVec4(0.97f, 0.98f, 1.0f, 1.0f))
                             : Muted();
    const ImVec2 tsz = ImGui::CalcTextSize(label);
    dl->AddText(ImVec2(pos.x + S(12.0f), pos.y + (h - tsz.y) * 0.5f), U32(tc), label);
    if (hovered) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    return clicked;
}

/// 一张 KPI 卡：左侧色条 + 大数字 + 名称 + 补充说明。
void KpiCard(const char* id, float w, const std::string& value, const std::string& label,
             const std::string& hint, ImVec4 accent) {
    ImGui::BeginChild(id, ImVec2(w, S(88.0f)), ImGuiChildFlags_Borders);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 o = ImGui::GetWindowPos();
    const ImVec2 s = ImGui::GetWindowSize();
    dl->AddRectFilled(ImVec2(o.x + S(1.0f), o.y + S(14.0f)),
                      ImVec2(o.x + S(4.0f), o.y + s.y - S(14.0f)), U32(accent), S(2.0f));
    ImGui::PushFont(g_font_sec);
    ImGui::TextColored(accent, "%s", value.c_str());
    ImGui::PopFont();
    ImGui::TextUnformatted(label.c_str());
    if (!hint.empty()) ImGui::TextColored(Muted(), "%s", hint.c_str());
    ImGui::EndChild();
}

/// 页面标题 + 说明。
void PageHeader(const char* title, const char* sub = nullptr) {
    ImGui::PushFont(g_font_title);
    ImGui::TextUnformatted(title);
    ImGui::PopFont();
    if (sub) ImGui::TextColored(Muted(), "%s", sub);
    ImGui::Separator();
    ImGui::Spacing();
}

/// 小节标题。
void SectionTitle(const char* text, const char* hint = nullptr) {
    ImGui::PushFont(g_font_sec);
    ImGui::TextUnformatted(text);
    ImGui::PopFont();
    if (hint) {
        ImGui::SameLine();
        ImGui::TextColored(Muted(), "%s", hint);
    }
}

/// 复制一段诊断信息，方便贴给开发者。
void CopyDiagnostics(const Snapshot& snap) {
    std::string s;
    s += "SimpleLLMAPI console diagnostics\n";
    s += "core version : " + snap.meta.version + "\n";
    s += std::string("connected    : ") + (snap.connected ? "yes" : "no") + "\n";
    if (snap.error_kind != 0) s += std::string("error        : ") + ErrorText(snap.error_kind) + "\n";
    s += "uptime       : " + UptimeText(snap.meta.uptime_s) + "\n";
    s += "requests/ok/fail/tokens : " + std::to_string(snap.meta.requests) + "/" +
         std::to_string(snap.meta.ok) + "/" + std::to_string(snap.meta.fail) + "/" +
         std::to_string(snap.meta.tokens) + "\n";
    s += "providers    : " + std::to_string(snap.provs.size()) + "\n";
    for (const auto& p : snap.provs) {
        s += "  - " + p.name + " | " + p.base + " | models=" + std::to_string(p.models) +
             " keys=" + std::to_string(p.keys) + " ok=" + std::to_string(p.ok) +
             " fail=" + std::to_string(p.fail) + " latency=" + std::to_string(p.latency) +
             " cooldown=" + std::to_string(p.cooldown) + " disabled=" + std::to_string(p.disabled) + "\n";
    }
    s += "recent errors:\n";
    int shown = 0;
    for (auto it = snap.recs.rbegin(); it != snap.recs.rend() && shown < 10; ++it) {
        if (it->ok) continue;
        s += "  - " + ClockText(it->ts) + " status=" + std::to_string(it->status) + " " +
             it->provider + "/" + it->model + "\n";
        ++shown;
    }
    ImGui::SetClipboardText(s.c_str());
    Toast(L("诊断信息已复制到剪贴板", "Diagnostics copied to clipboard"));
}

std::string CsvField(const std::string& s) {
    if (s.find_first_of(",\"\n\r") == std::string::npos) return s;
    std::string out = "\"";
    for (char c : s) {
        if (c == '"') out += "\"\"";
        else out.push_back(c);
    }
    out.push_back('"');
    return out;
}

/// 把当前时间范围的历史数据导出成 CSV。
void ExportCsv(const Snapshot& snap) {
    if (!snap.hist_ok) {
        Toast(L("暂无历史可导出", "No history to export"));
        return;
    }
    const char* ad = std::getenv("APPDATA");
    std::string dir = ad ? std::string(ad) + "\\SimpleLLMAPI" : ".";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    const std::string path = dir + "\\history-export.csv";
    std::ofstream out(path, std::ios::trunc);
    if (!out) {
        Toast(L("导出失败：无法写入文件", "Export failed: cannot write file"));
        return;
    }
    const auto& h = snap.hist;
    const auto& t = h.total;
    out << "# range=" << t.range << " days=" << t.days << "\n";
    out << "# requests=" << t.requests << " ok=" << t.ok << " fail=" << t.fail
        << " prompt_tokens=" << t.prompt_tokens << " completion_tokens=" << t.completion_tokens
        << " tokens=" << t.tokens << " avg_ttfb_ms=" << t.avg_ttfb
        << " p50_ttfb_ms=" << t.p50_ttfb << " p95_ttfb_ms=" << t.p95_ttfb << "\n";
    if (t.days == 1) {
        out << "hour,requests,ok,fail,prompt_tokens,completion_tokens,tokens,avg_ttfb_ms\n";
        for (const auto& r : h.hours)
            out << HourBucketText(r.hour_ts) << "," << r.requests << "," << r.ok << "," << r.fail
                << "," << r.prompt_tokens << "," << r.completion_tokens << "," << r.tokens
                << "," << r.avg_ttfb << "\n";
    } else {
        out << "date,requests,ok,fail,prompt_tokens,completion_tokens,tokens,avg_ttfb_ms\n";
        for (const auto& d : h.daily)
            out << d.date << "," << d.requests << "," << d.ok << "," << d.fail
                << "," << d.prompt_tokens << "," << d.completion_tokens << "," << d.tokens
                << "," << d.avg_ttfb << "\n";
    }
    out << "\nprovider,requests,ok,fail,prompt_tokens,completion_tokens,tokens,"
           "avg_ttfb_ms,p50_ttfb_ms,p95_ttfb_ms\n";
    for (const auto& g : h.provs)
        out << CsvField(g.name) << "," << g.requests << "," << g.ok << "," << g.fail << ","
            << g.prompt_tokens << "," << g.completion_tokens << "," << g.tokens << ","
            << g.avg_ttfb << "," << g.p50_ttfb << "," << g.p95_ttfb << "\n";
    out << "\nmodel,requests,ok,fail,prompt_tokens,completion_tokens,tokens,"
           "avg_ttfb_ms,p50_ttfb_ms,p95_ttfb_ms\n";
    for (const auto& g : h.models)
        out << CsvField(g.name) << "," << g.requests << "," << g.ok << "," << g.fail << ","
            << g.prompt_tokens << "," << g.completion_tokens << "," << g.tokens << ","
            << g.avg_ttfb << "," << g.p50_ttfb << "," << g.p95_ttfb << "\n";
    out.close();
    ImGui::SetClipboardText(path.c_str());
    Toast(L("已导出：", "Exported to: ") + path);
}

/// 顶栏。
void DrawTopBar(const Snapshot& snap, bool& running) {
    ImGui::PushFont(g_font_title);
    ImGui::TextColored(kAccent, "SimpleLLMAPI");
    ImGui::PopFont();
    ImGui::SameLine(0, S(12.0f));
    DotInline(snap.connected ? kGood : kBad);
    ImGui::SameLine();
    ImGui::TextColored(snap.connected ? kGood : kBad, "%s",
                       snap.connected ? L("已连接", "Connected") : L("未连接", "Disconnected"));
    ImGui::SameLine(0, S(10.0f));
    ImGui::TextColored(Muted(), "v%s · %s %d",
                       snap.meta.version.c_str(), L("端口", "port"), g_port.load());
    if (snap.connected && snap.meta.uptime_s > 0) {
        ImGui::SameLine(0, S(8.0f));
        ImGui::TextColored(Muted(), "· %s %s", L("运行", "up"),
                           UptimeText(snap.meta.uptime_s).c_str());
    }

    // 右侧操作按钮
    const char* l1 = L("复制地址", "Copy URL");
    const char* l2 = g_pause.load() ? L("继续", "Resume") : L("暂停", "Pause");
    const char* l3 = L("刷新", "Refresh");
    const char* l4 = g_light_theme ? L("暗色", "Dark") : L("亮色", "Light");
    const char* l5 = g_english ? "中文" : "EN";
    const char* l6 = L("全屏", "Fullscreen");
    const float pad = ImGui::GetStyle().FramePadding.x * 2.0f + ImGui::GetStyle().ItemSpacing.x;
    float bw = 0.0f;
    for (const char* t : {l1, l2, l3, l4, l5, l6})
        bw += ImGui::CalcTextSize(t).x + pad;
    if (bw > ImGui::GetContentRegionMax().x - ImGui::GetCursorPosX()) {
        ImGui::NewLine();          // 放不下就换行，别被右边裁掉
    } else {
        ImGui::SetCursorPosX(ImGui::GetContentRegionMax().x - bw);
    }
    if (ImGui::SmallButton(l1)) CopyEndpoint();
    ImGui::SameLine();
    if (ImGui::SmallButton(l2)) g_pause = !g_pause;
    ImGui::SameLine();
    if (ImGui::SmallButton(l3)) g_force_refresh.store(true);
    ImGui::SameLine();
    if (ImGui::SmallButton(l4)) { g_light_theme = !g_light_theme; ApplyTheme(); }
    ImGui::SameLine();
    if (ImGui::SmallButton(l5)) { g_english = !g_english; g_settings.english = g_english; }
    ImGui::SameLine();
    if (ImGui::SmallButton(l6)) ToggleFullscreen();
    (void)running;
}

/// 侧栏。
void DrawSidebar(const Snapshot& snap) {
    ImGui::PushFont(g_font_small);
    ImGui::TextColored(Muted(), "%s", L("导航", "NAVIGATION"));
    ImGui::PopFont();
    ImGui::Spacing();
    if (NavItem(L("统计", "Stats"), g_page == Page::Overview))  g_page = Page::Overview;
    if (NavItem(L("服务商", "Providers"), g_page == Page::Providers)) g_page = Page::Providers;
    if (NavItem(L("模型", "Models"), g_page == Page::Models))      g_page = Page::Models;
    if (NavItem(L("历史", "History"), g_page == Page::History))    g_page = Page::History;
    if (NavItem(L("在线测试", "Live test"), g_page == Page::Test)) g_page = Page::Test;

    ImGui::Spacing();
    ImGui::Separator();
    ImGui::Spacing();
    ImGui::PushFont(g_font_small);
    ImGui::TextColored(Muted(), "%s", L("核心", "CORE"));
    ImGui::PopFont();
    DotInline(snap.connected ? kGood : kBad);
    ImGui::SameLine();
    ImGui::TextColored(snap.connected ? kGood : kBad, "%s",
                       snap.connected ? L("已连接", "connected") : L("未连接", "offline"));
    ImGui::Text("%s %s", L("版本", "version"), snap.meta.version.c_str());
    ImGui::Text("%s %s", L("运行时长", "uptime"), UptimeText(snap.meta.uptime_s).c_str());
    ImGui::Text("%s %d", L("端口", "port"), g_port.load());
    ImGui::Spacing();
    if (ImGui::Button(L("复制诊断信息", "Copy diagnostics"), ImVec2(-1, 0)))
        CopyDiagnostics(snap);

    // 连接设置：改完点应用，轮询线程下一轮就用新端口/token。
    ImGui::Spacing();
    ImGui::Separator();
    ImGui::Spacing();
    ImGui::PushFont(g_font_small);
    ImGui::TextColored(Muted(), "%s", L("连接设置", "CONNECTION"));
    ImGui::PopFont();
    static char port_buf[16]   = "";
    static char token_buf[192] = "";
    static bool inited = false;
    if (!inited) {
        snprintf(port_buf, sizeof(port_buf), "%d", g_port.load());
        std::lock_guard<std::mutex> lk(g_token_mu);
        snprintf(token_buf, sizeof(token_buf), "%s", g_token.c_str());
        inited = true;
    }
    ImGui::TextColored(Muted(), "%s", L("端口", "Port"));
    ImGui::SetNextItemWidth(-1.0f);
    ImGui::InputTextWithHint("##port", "8787", port_buf, sizeof(port_buf),
                             ImGuiInputTextFlags_CharsDecimal);
    ImGui::TextColored(Muted(), "%s", L("Token", "Token"));
    ImGui::SetNextItemWidth(-1.0f);
    ImGui::InputTextWithHint("##token", L("可选，与核心一致", "optional, same as core"),
                             token_buf, sizeof(token_buf));
    if (ImGui::Button(L("应用并重连", "Apply & reconnect"), ImVec2(-1.0f, 0))) {
        const int np = std::atoi(port_buf);
        if (np > 0 && np < 65536) {
            g_port.store(np);
            { std::lock_guard<std::mutex> lk(g_token_mu); g_token = token_buf; }
            g_settings.port  = np;
            g_settings.token = token_buf;
            SaveSettings();
            g_force_refresh.store(true);
            Toast(L("已应用，正在重连核心", "Applied, reconnecting to the core"));
        } else {
            Toast(L("端口不合法", "Invalid port"));
        }
    }
#ifdef _WIN32
    if (ImGui::Button(L("打开配置目录", "Open config folder"), ImVec2(-1.0f, 0))) {
        const char* ad = std::getenv("APPDATA");
        const std::string dir = ad ? std::string(ad) + "\\SimpleLLMAPI" : ".";
        ShellExecuteA(nullptr, "open", dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    }
#endif
}

// ---------------------------------------------------------------------------
// 统计页图表（ImDrawList 直接绘制，无额外依赖）
// ---------------------------------------------------------------------------
struct TrendPoint {
    std::string label, short_label;
    long long   requests = 0, ok = 0, fail = 0;
    long long   prompt_tokens = 0, completion_tokens = 0, tokens = 0;
    double      avg_ttfb = 0.0;
};

std::string ShortDate(const std::string& date) {
    return date.size() >= 10 ? date.substr(5) : date;
}

/// 24h 范围按 24 个小时桶补齐；其它范围直接用按天数据。
std::vector<TrendPoint> BuildTrendPoints(const Snapshot& snap) {
    std::vector<TrendPoint> pts;
    const HistTotal& t = snap.hist.total;
    if (t.days == 1) {
        long long start = t.from_ts;
        if (start <= 0) {
            const long long now = static_cast<long long>(std::time(nullptr));
            start = now - 23 * 3600;
            struct tm lt {};
            time_t tt = static_cast<time_t>(now);
#ifdef _WIN32
            localtime_s(&lt, &tt);
#else
            localtime_r(&tt, &lt);
#endif
            start = now - lt.tm_min * 60 - lt.tm_sec - 23 * 3600;
        }
        std::unordered_map<long long, const HistHour*> by_ts;
        for (const auto& h : snap.hist.hours) by_ts[h.hour_ts] = &h;
        for (int i = 0; i < 24; ++i) {
            const long long ts = start + static_cast<long long>(i) * 3600;
            TrendPoint p;
            p.label = HourClock(ts);
            p.short_label = p.label;
            auto it = by_ts.find(ts);
            if (it != by_ts.end()) {
                const HistHour& h = *it->second;
                p.requests = h.requests;
                p.ok = h.ok;
                p.fail = h.fail;
                p.prompt_tokens = h.prompt_tokens;
                p.completion_tokens = h.completion_tokens;
                p.tokens = h.tokens;
                p.avg_ttfb = h.avg_ttfb;
            }
            pts.push_back(std::move(p));
        }
    } else {
        for (const auto& d : snap.hist.daily) {
            TrendPoint p;
            p.label = d.date;
            p.short_label = ShortDate(d.date);
            p.requests = d.requests;
            p.ok = d.ok;
            p.fail = d.fail;
            p.prompt_tokens = d.prompt_tokens;
            p.completion_tokens = d.completion_tokens;
            p.tokens = d.tokens;
            p.avg_ttfb = d.avg_ttfb;
            pts.push_back(std::move(p));
        }
    }
    return pts;
}

void DrawTrendChart(const std::vector<TrendPoint>& pts, int metric, ImVec2 size) {
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 org = ImGui::GetCursorScreenPos();
    ImGui::InvisibleButton("##trend", size);
    const bool hovered = ImGui::IsItemHovered();
    const ImVec2 mp = ImGui::GetMousePos();

    const float pad_l = S(6.0f), pad_r = S(6.0f);
    const float pad_t = S(22.0f), pad_b = S(20.0f);
    const float x0 = org.x + pad_l, x1 = org.x + size.x - pad_r;
    const float y0 = org.y + pad_t, y1 = org.y + size.y - pad_b;
    const float w = x1 - x0, h = y1 - y0;

    double vmax_d = 0.0;
    for (const auto& p : pts) {
        const double v = metric == 0 ? (double)p.requests : (double)p.tokens;
        if (v > vmax_d) vmax_d = v;
    }
    const ImU32 sep = ImGui::GetColorU32(ImGuiCol_Separator);
    const ImU32 muted = ImGui::GetColorU32(ImGuiCol_TextDisabled);
    const float fs = g_font_small ? g_font_small->FontSize : ImGui::GetFontSize();
    ImFont* fnt = g_font_small ? g_font_small : ImGui::GetFont();

    dl->AddLine(ImVec2(x0, y1), ImVec2(x1, y1), sep, 1.0f);
    dl->AddLine(ImVec2(x0, y0), ImVec2(x1, y0), sep, 1.0f);
    dl->AddLine(ImVec2(x0, y0 + h * 0.5f), ImVec2(x1, y0 + h * 0.5f), sep, 1.0f);

    if (pts.empty() || vmax_d <= 0.0) {
        const char* msg = L("暂无数据", "No data");
        const ImVec2 msz = fnt->CalcTextSizeA(fs, FLT_MAX, 0.0f, msg);
        dl->AddText(fnt, fs, ImVec2(org.x + (size.x - msz.x) * 0.5f,
                                    org.y + (size.y - msz.y) * 0.5f), muted, msg);
        return;
    }

    const float vmax = static_cast<float>(vmax_d);
    const std::string ymax = Compact(static_cast<long long>(std::ceil(vmax_d)));
    dl->AddText(fnt, fs, ImVec2(x0, org.y + S(1.0f)), muted, ymax.c_str());

    const int n = static_cast<int>(pts.size());
    const float slot = w / static_cast<float>(n);

    int hover_i = -1;
    if (hovered && w > 0.0f && mp.x >= x0 && mp.x <= x1 &&
        mp.y >= y0 - S(4.0f) && mp.y <= y1 + S(4.0f)) {
        hover_i = static_cast<int>((mp.x - x0) / slot);
        if (hover_i < 0) hover_i = 0;
        if (hover_i >= n) hover_i = n - 1;
    }
    if (hover_i >= 0)
        dl->AddRectFilled(ImVec2(x0 + slot * hover_i, y0),
                          ImVec2(x0 + slot * (hover_i + 1), y1),
                          U32(ImVec4(kAccent.x, kAccent.y, kAccent.z, 0.09f)));

    const ImVec4 col_a = kAccent;
    const ImVec4 col_b = metric == 0 ? kBad : kGood;
    const float bw = std::max(S(1.0f), std::min(S(22.0f), slot * 0.66f));
    for (int i = 0; i < n; ++i) {
        const TrendPoint& p = pts[i];
        const double va = metric == 0 ? (double)p.ok : (double)p.prompt_tokens;
        const double vb = metric == 0 ? (double)p.fail : (double)p.completion_tokens;
        const float x = x0 + slot * static_cast<float>(i) + (slot - bw) * 0.5f;
        float y = y1;
        if (va > 0.0) {
            const float hh = std::max(S(1.0f), static_cast<float>(va / vmax) * h);
            const float top = std::max(y0, y - hh);
            dl->AddRectFilled(ImVec2(x, top), ImVec2(x + bw, y), U32(col_a), S(1.5f));
            y = top;
        }
        if (vb > 0.0) {
            const float hh = std::max(S(1.0f), static_cast<float>(vb / vmax) * h);
            const float top = std::max(y0, y - hh);
            dl->AddRectFilled(ImVec2(x, top), ImVec2(x + bw, y), U32(col_b), S(1.5f));
        }
    }

    auto draw_x_label = [&](int idx, int align) {
        if (idx < 0 || idx >= n) return;
        const char* txt = pts[idx].short_label.c_str();
        const ImVec2 tsz = fnt->CalcTextSizeA(fs, FLT_MAX, 0.0f, txt);
        float tx = x0 + slot * (static_cast<float>(idx) + 0.5f) - tsz.x * 0.5f;
        if (align == 0) tx = x0;
        else if (align == 2) tx = x1 - tsz.x;
        dl->AddText(fnt, fs, ImVec2(tx, y1 + S(3.0f)), muted, txt);
    };
    if (n == 1) {
        draw_x_label(0, 1);
    } else {
        draw_x_label(0, 0);
        if (n >= 3) draw_x_label(n / 2, 1);
        draw_x_label(n - 1, 2);
    }

    if (hover_i >= 0) {
        const TrendPoint& p = pts[hover_i];
        const double rate = p.requests > 0 ? 100.0 * (double)p.ok / (double)p.requests : 0.0;
        char tip[512];
        snprintf(tip, sizeof(tip),
                 "%s\n%s %s (%s %s / %s %s)\n%s %s (%s %s / %s %s)\n%s %.1f%%\n%s %.0f ms",
                 p.label.c_str(),
                 L("请求", "Requests"), Human(p.requests).c_str(),
                 L("成功", "ok"), Human(p.ok).c_str(), L("失败", "fail"), Human(p.fail).c_str(),
                 L("Token", "Tokens"), Human(p.tokens).c_str(),
                 L("输入", "in"), Human(p.prompt_tokens).c_str(),
                 L("输出", "out"), Human(p.completion_tokens).c_str(),
                 L("成功率", "Success"), rate,
                 L("平均首字", "Avg TTFT"), p.avg_ttfb);
        ImGui::SetTooltip("%s", tip);
    }
}

/// 直方图横轴短标签（各桶上限值；完整区间在悬浮提示里）。
std::string LatBucketLabel(long long lo, long long hi) {
    if (hi <= 0) return Compact(lo) + "+";
    if (lo <= 0) return "<" + Compact(hi);
    return Compact(hi);
}

void DrawLatencyHist(const Snapshot& snap, ImVec2 size) {
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 org = ImGui::GetCursorScreenPos();
    ImGui::InvisibleButton("##lathist", size);
    const bool hovered = ImGui::IsItemHovered();
    const ImVec2 mp = ImGui::GetMousePos();

    const auto& buckets = snap.hist.latency;
    const HistTotal& tot = snap.hist.total;
    const float pad_l = S(6.0f), pad_r = S(6.0f);
    const float pad_t = S(34.0f), pad_b = S(20.0f);
    const float x0 = org.x + pad_l, x1 = org.x + size.x - pad_r;
    const float y0 = org.y + pad_t, y1 = org.y + size.y - pad_b;
    const float w = x1 - x0, h = y1 - y0;
    const ImU32 muted = ImGui::GetColorU32(ImGuiCol_TextDisabled);
    const float fs = g_font_small ? g_font_small->FontSize : ImGui::GetFontSize();
    ImFont* fnt = g_font_small ? g_font_small : ImGui::GetFont();

    long long total_n = 0, vmax = 0;
    for (const auto& b : buckets) {
        total_n += b.count;
        vmax = std::max(vmax, b.count);
    }
    dl->AddLine(ImVec2(x0, y1), ImVec2(x1, y1), ImGui::GetColorU32(ImGuiCol_Separator), 1.0f);

    if (buckets.empty() || total_n == 0) {
        const char* msg = L("暂无延迟样本", "No latency samples");
        const ImVec2 msz = fnt->CalcTextSizeA(fs, FLT_MAX, 0.0f, msg);
        dl->AddText(fnt, fs, ImVec2(org.x + (size.x - msz.x) * 0.5f,
                                    org.y + (size.y - msz.y) * 0.5f), muted, msg);
        return;
    }

    const int n = static_cast<int>(buckets.size());
    const float slot = w / static_cast<float>(n);
    const float bw = std::max(S(2.0f), slot * 0.66f);

    int hover_i = -1;
    float last_lbl_right = -1e9f;
    if (hovered && w > 0.0f && mp.x >= x0 && mp.x <= x1 &&
        mp.y >= y0 - S(4.0f) && mp.y <= y1 + S(4.0f)) {
        hover_i = static_cast<int>((mp.x - x0) / slot);
        if (hover_i < 0) hover_i = 0;
        if (hover_i >= n) hover_i = n - 1;
    }
    for (int i = 0; i < n; ++i) {
        const auto& b = buckets[i];
        const float bh = b.count > 0 ? std::max(S(2.0f), static_cast<float>((double)b.count / (double)vmax) * h)
                                     : 0.0f;
        const float x = x0 + slot * i + (slot - bw) * 0.5f;
        const float bx0 = x0 + slot * i;
        const float bx1 = x0 + slot * (i + 1);
        if (hover_i == i)
            dl->AddRectFilled(ImVec2(bx0, y0), ImVec2(bx1, y1),
                              U32(ImVec4(kAccent.x, kAccent.y, kAccent.z, 0.09f)));
        if (bh > 0.0f) {
            const ImVec4 c = (i == hover_i) ? kAccent : ImVec4(kAccent.x, kAccent.y, kAccent.z, 0.72f);
            dl->AddRectFilled(ImVec2(x, y1 - bh), ImVec2(x + bw, y1), U32(c), S(1.5f));
        }
        const std::string lbl = LatBucketLabel(b.lo_ms, b.hi_ms);
        const ImVec2 lsz = fnt->CalcTextSizeA(fs, FLT_MAX, 0.0f, lbl.c_str());
        const float lx = bx0 + (slot - lsz.x) * 0.5f;
        if (lx >= last_lbl_right + S(2.0f)) {
            dl->AddText(fnt, fs, ImVec2(lx, y1 + S(3.0f)), muted, lbl.c_str());
            last_lbl_right = lx + lsz.x;
        }
    }

    auto marker = [&](double val, ImVec4 col, int row, const char* name) {
        float mx = x1;
        for (int i = 0; i < n; ++i) {
            const auto& b = buckets[i];
            const long long hi = b.hi_ms > 0 ? b.hi_ms : (b.lo_ms * 2 + 1);
            if (val < (double)hi || i == n - 1) {
                const double span = (double)(hi - b.lo_ms);
                double frac = span > 0.0 ? (val - (double)b.lo_ms) / span : 0.5;
                frac = std::max(0.0, std::min(1.0, frac));
                mx = x0 + slot * (static_cast<float>(i) + static_cast<float>(frac));
                break;
            }
        }
        dl->AddLine(ImVec2(mx, y0 - S(2.0f)), ImVec2(mx, y1), U32(col), S(1.5f));
        char lb[48];
        snprintf(lb, sizeof(lb), "%s %.0fms", name, val);
        const ImVec2 tsz = fnt->CalcTextSizeA(fs, FLT_MAX, 0.0f, lb);
        float tx = mx - tsz.x * 0.5f;
        tx = std::max(x0, std::min(x1 - tsz.x, tx));
        dl->AddText(fnt, fs, ImVec2(tx, org.y + S(1.0f) + row * (fs + S(1.0f))), U32(col), lb);
    };
    if (tot.requests > 0) {
        marker(tot.p50_ttfb, kWarn, 0, "P50");
        marker(tot.p95_ttfb, kBad, 1, "P95");
    }

    if (hover_i >= 0) {
        const auto& b = buckets[hover_i];
        const double pct = total_n > 0 ? 100.0 * (double)b.count / (double)total_n : 0.0;
        if (b.hi_ms <= 0)
            ImGui::SetTooltip("%s %s+\n%s %s (%.1f%%)", L("延迟", "Latency"),
                              Compact(b.lo_ms).c_str(), L("次数", "Count"),
                              Human(b.count).c_str(), pct);
        else
            ImGui::SetTooltip("%s %s–%s ms\n%s %s (%.1f%%)", L("延迟", "Latency"),
                              Compact(b.lo_ms).c_str(), Compact(b.hi_ms).c_str(),
                              L("次数", "Count"), Human(b.count).c_str(), pct);
    }
}

void DrawTrendCard(const Snapshot& snap, float width, float height) {
    ImGui::BeginChild("##trend_card", ImVec2(width, height), ImGuiChildFlags_Borders);
    SectionTitle(L("请求趋势", "Request trend"));
    const char* m0 = L("请求", "Requests");
    const char* m1 = L("Token", "Tokens");
    const ImGuiStyle& st = ImGui::GetStyle();
    const float bw = ImGui::CalcTextSize(m0).x + ImGui::CalcTextSize(m1).x +
                     st.FramePadding.x * 4.0f + st.ItemSpacing.x * 2.0f;
    if (ImGui::GetContentRegionAvail().x > bw + S(60.0f)) {
        ImGui::SameLine(ImGui::GetContentRegionMax().x - bw);
        if (TogglePill(m0, g_trend_metric == 0)) g_trend_metric = 0;
        ImGui::SameLine();
        if (TogglePill(m1, g_trend_metric == 1)) g_trend_metric = 1;
    }
    ImGui::Separator();
    const std::vector<TrendPoint> pts = BuildTrendPoints(snap);
    const ImVec2 avail = ImGui::GetContentRegionAvail();
    DrawTrendChart(pts, g_trend_metric,
                   ImVec2(std::max(S(60.0f), avail.x), std::max(S(80.0f), avail.y - S(2.0f))));
    ImGui::EndChild();
}

void DrawLatencyCard(const Snapshot& snap, float width, float height) {
    ImGui::BeginChild("##lat_card", ImVec2(width, height), ImGuiChildFlags_Borders);
    SectionTitle(L("首字延迟分布", "TTFT distribution"));
    ImGui::Separator();
    const ImVec2 avail = ImGui::GetContentRegionAvail();
    DrawLatencyHist(snap, ImVec2(std::max(S(60.0f), avail.x), std::max(S(80.0f), avail.y - S(2.0f))));
    ImGui::EndChild();
}

void DrawProviderPerf(const Snapshot& snap, float width, float height) {
    ImGui::BeginChild("##prov_perf", ImVec2(width, height), ImGuiChildFlags_Borders);
    SectionTitle(L("服务商表现", "Provider performance"), L("点击行查看明细", "click a row for records"));
    ImGui::Separator();
    const auto& groups = snap.hist.provs;
    if (groups.empty()) {
        ImGui::TextColored(Muted(), "%s", L("暂无数据", "No data"));
        ImGui::EndChild();
        return;
    }
    const ImGuiTableFlags tf = ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg |
                               ImGuiTableFlags_ScrollY | ImGuiTableFlags_SizingStretchProp;
    const long long total_req = std::max(1LL, snap.hist.total.requests);
    if (ImGui::BeginTable("##pp", 8, tf)) {
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableSetupColumn(L("服务商", "Provider"), ImGuiTableColumnFlags_WidthStretch, S(110.0f));
        ImGui::TableSetupColumn(L("占比", "Share"), ImGuiTableColumnFlags_WidthFixed, S(36.0f));
        ImGui::TableSetupColumn(L("请求", "Req"), ImGuiTableColumnFlags_WidthFixed, S(40.0f));
        ImGui::TableSetupColumn(L("成功率", "OK%"), ImGuiTableColumnFlags_WidthFixed, S(46.0f));
        ImGui::TableSetupColumn("Tokens", ImGuiTableColumnFlags_WidthFixed, S(52.0f));
        ImGui::TableSetupColumn(L("平均", "Avg"), ImGuiTableColumnFlags_WidthFixed, S(42.0f));
        ImGui::TableSetupColumn("P50", ImGuiTableColumnFlags_WidthFixed, S(34.0f));
        ImGui::TableSetupColumn("P95", ImGuiTableColumnFlags_WidthFixed, S(34.0f));
        ImGui::TableHeadersRow();
        for (size_t i = 0; i < groups.size(); ++i) {
            const HistGroup& g = groups[i];
            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);
            const std::string sel = Ellipsis(g.name, 30) + "##pr" + std::to_string(i);
            if (ImGui::Selectable(sel.c_str(), false, ImGuiSelectableFlags_SpanAllColumns)) {
                DetailFilter f;
                f.from_ts = snap.hist.total.from_ts;
                f.to_ts = snap.hist.total.to_ts > 0 ? snap.hist.total.to_ts + 1 : 0;
                f.provider = g.name;
                f.title = g.name;
                OpenRecords(f);
            }
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip("%s\n%s %s · %s %s\n%s %s / %s %s",
                                  g.name.c_str(),
                                  L("输入", "in"), Human(g.prompt_tokens).c_str(),
                                  L("输出", "out"), Human(g.completion_tokens).c_str(),
                                  L("成功", "ok"), Human(g.ok).c_str(),
                                  L("失败", "fail"), Human(g.fail).c_str());
            }
            ImGui::TableSetColumnIndex(1);
            ImGui::Text("%.1f%%", 100.0 * (double)g.requests / (double)total_req);
            ImGui::TableSetColumnIndex(2);
            ImGui::Text("%s", Human(g.requests).c_str());
            ImGui::TableSetColumnIndex(3);
            const double rate = g.requests > 0 ? 100.0 * (double)g.ok / (double)g.requests : 0.0;
            ImGui::TextColored(rate >= 99.0 ? kGood : (rate >= 90.0 ? kWarn : kBad), "%.1f%%", rate);
            ImGui::TableSetColumnIndex(4);
            ImGui::Text("%s", Compact(g.tokens).c_str());
            ImGui::TableSetColumnIndex(5);
            if (g.requests > 0) ImGui::Text("%.0f ms", g.avg_ttfb);
            else ImGui::TextColored(Muted(), "-");
            ImGui::TableSetColumnIndex(6);
            ImGui::Text("%.0f", g.p50_ttfb);
            ImGui::TableSetColumnIndex(7);
            ImGui::Text("%.0f", g.p95_ttfb);
        }
        ImGui::EndTable();
    }
    ImGui::EndChild();
}

void DrawModelCard(const Snapshot& snap, float width, float height) {
    ImGui::BeginChild("##model_card", ImVec2(width, height), ImGuiChildFlags_Borders);
    SectionTitle(L("模型排行", "Top models"));
    const char* m0 = L("请求", "Reqs");
    const char* m1 = L("Token", "Tokens");
    const ImGuiStyle& st = ImGui::GetStyle();
    const float bw = ImGui::CalcTextSize(m0).x + ImGui::CalcTextSize(m1).x +
                     st.FramePadding.x * 4.0f + st.ItemSpacing.x * 2.0f;
    if (ImGui::GetContentRegionAvail().x > bw + S(40.0f)) {
        ImGui::SameLine(ImGui::GetContentRegionMax().x - bw);
        if (TogglePill(m0, g_model_metric == 0)) g_model_metric = 0;
        ImGui::SameLine();
        if (TogglePill(m1, g_model_metric == 1)) g_model_metric = 1;
    }
    ImGui::Separator();
    auto groups = snap.hist.models;
    auto val = [&](const HistGroup& g) -> long long {
        return g_model_metric == 0 ? g.requests : g.tokens;
    };
    std::sort(groups.begin(), groups.end(), [&](const HistGroup& a, const HistGroup& b) {
        const long long va = val(a), vb = val(b);
        if (va != vb) return va > vb;
        return a.name < b.name;
    });
    if (groups.empty()) {
        ImGui::TextColored(Muted(), "%s", L("暂无模型调用", "No model calls yet"));
        ImGui::EndChild();
        return;
    }
    const long long vmax = std::max(1LL, val(groups.front()));
    const ImVec2 avail = ImGui::GetContentRegionAvail();
    const float row_h = S(24.0f);
    ImGui::BeginChild("##model_rows", ImVec2(0, std::max(S(40.0f), avail.y - S(2.0f))),
                      ImGuiChildFlags_None);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    for (int i = 0; i < static_cast<int>(groups.size()) && i < 30; ++i) {
        const HistGroup& g = groups[i];
        ImGui::PushID(i);
        const ImVec2 p = ImGui::GetCursorScreenPos();
        const float w = ImGui::GetContentRegionAvail().x;
        const bool clicked = ImGui::InvisibleButton("##m", ImVec2(w, row_h));
        const bool hovered = ImGui::IsItemHovered();
        const float frac = static_cast<float>((double)val(g) / (double)vmax);
        const float bar_w = std::max(S(3.0f), w * frac);
        dl->AddRectFilled(ImVec2(p.x, p.y + S(2.0f)), ImVec2(p.x + bar_w, p.y + row_h - S(2.0f)),
                          U32(ImVec4(kAccent.x, kAccent.y, kAccent.z, hovered ? 0.34f : 0.20f)), S(4.0f));
        const float text_y = p.y + (row_h - ImGui::GetTextLineHeight()) * 0.5f;
        const std::string val_s = g_model_metric == 0 ? Human(g.requests) : Compact(g.tokens);
        const ImVec2 vsz = ImGui::CalcTextSize(val_s.c_str());
        const float pad_x = S(6.0f);
        const std::string name = Ellipsis(g.name, 34);
        dl->PushClipRect(ImVec2(p.x, p.y), ImVec2(p.x + w - vsz.x - pad_x * 2.0f, p.y + row_h), true);
        dl->AddText(ImVec2(p.x + pad_x, text_y), U32(ImGui::GetStyleColorVec4(ImGuiCol_Text)), name.c_str());
        dl->PopClipRect();
        dl->AddText(ImVec2(p.x + w - vsz.x - pad_x, text_y), U32(Muted()), val_s.c_str());
        if (hovered) {
            ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
            const double rate = g.requests > 0 ? 100.0 * (double)g.ok / (double)g.requests : 0.0;
            ImGui::SetTooltip(
                "%s\n%s %s (%s %s / %s %s)\n%s %s (%s %s / %s %s)\n%s %.1f%% · %s %.0f / %.0f / %.0f ms",
                g.name.c_str(),
                L("请求", "Requests"), Human(g.requests).c_str(),
                L("成功", "ok"), Human(g.ok).c_str(),
                L("失败", "fail"), Human(g.fail).c_str(),
                L("Token", "Tokens"), Human(g.tokens).c_str(),
                L("输入", "in"), Human(g.prompt_tokens).c_str(),
                L("输出", "out"), Human(g.completion_tokens).c_str(),
                L("成功率", "Success"), rate, L("首字 平均/P50/P95", "TTFT avg/P50/P95"),
                g.avg_ttfb, g.p50_ttfb, g.p95_ttfb);
        }
        if (clicked) {
            DetailFilter f;
            f.from_ts = snap.hist.total.from_ts;
            f.to_ts = snap.hist.total.to_ts > 0 ? snap.hist.total.to_ts + 1 : 0;
            f.model = g.name;
            f.title = g.name;
            OpenRecords(f);
        }
        ImGui::PopID();
    }
    ImGui::EndChild();
    ImGui::EndChild();
}

void DrawRecentCard(const Snapshot& snap, float height) {
    ImGui::BeginChild("##recent_card", ImVec2(0, height), ImGuiChildFlags_Borders);
    SectionTitle(L("最近请求", "Recent requests"));
    const char* f0 = L("全部", "All");
    const char* f1 = L("仅失败", "Errors");
    const ImGuiStyle& st = ImGui::GetStyle();
    const float bw = ImGui::CalcTextSize(f0).x + ImGui::CalcTextSize(f1).x +
                     st.FramePadding.x * 4.0f + st.ItemSpacing.x * 2.0f;
    if (ImGui::GetContentRegionAvail().x > bw + S(80.0f)) {
        ImGui::SameLine(ImGui::GetContentRegionMax().x - bw);
        if (TogglePill(f0, !g_recent_errors_only)) g_recent_errors_only = false;
        ImGui::SameLine();
        if (TogglePill(f1, g_recent_errors_only)) g_recent_errors_only = true;
    }
    ImGui::Separator();
    bool any = false;
    for (const auto& r : snap.recs)
        if (!g_recent_errors_only || !r.ok) { any = true; break; }
    if (!any) {
        ImGui::TextColored(Muted(), "%s", L("暂无请求", "No requests yet"));
        ImGui::EndChild();
        return;
    }
    const ImGuiTableFlags tf = ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg |
                               ImGuiTableFlags_ScrollY;
    if (ImGui::BeginTable("##recent", 5, tf)) {
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableSetupColumn(L("时间", "Time"), ImGuiTableColumnFlags_WidthFixed, S(80.0f));
        ImGui::TableSetupColumn(L("状态", "Status"), ImGuiTableColumnFlags_WidthFixed, S(58.0f));
        ImGui::TableSetupColumn(L("服务商", "Provider"), ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn(L("模型", "Model"), ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn(L("首字", "TTFB"), ImGuiTableColumnFlags_WidthFixed, S(72.0f));
        ImGui::TableHeadersRow();
        for (auto it = snap.recs.rbegin(); it != snap.recs.rend(); ++it) {
            if (g_recent_errors_only && it->ok) continue;
            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);
            ImGui::TextUnformatted(ClockText(it->ts).c_str());
            ImGui::TableSetColumnIndex(1);
            ImGui::TextColored(it->ok ? kGood : kBad, "%d", it->status);
            ImGui::TableSetColumnIndex(2);
            ImGui::TextUnformatted(Ellipsis(it->provider, 26).c_str());
            ImGui::TableSetColumnIndex(3);
            ImGui::TextUnformatted(Ellipsis(it->model, 32).c_str());
            ImGui::TableSetColumnIndex(4);
            if (it->ttfb > 0) ImGui::Text("%ld ms", it->ttfb);
            else ImGui::TextColored(Muted(), "-");
        }
        ImGui::EndTable();
    }
    ImGui::EndChild();
}

/// 统计页。
void PageStats(const Snapshot& snap) {
    PageHeader(L("统计", "Stats"),
               L("调用趋势、延迟分布与服务商/模型表现",
                 "Traffic trends, latency distribution and provider/model performance"));
    ImGui::AlignTextToFramePadding();
    ImGui::TextColored(Muted(), "%s", L("时间范围", "Range"));
    ImGui::SameLine();
    DrawRangePills(false);
    ImGui::Spacing();

    if (!snap.hist_ok) {
        if (!snap.connected) {
            ImGui::TextColored(Muted(), "%s", L("等待核心启动…", "Waiting for the core…"));
            return;
        }
        ImGui::TextColored(kWarn, "%s", L("历史不可用：核心需开启状态库（state_db 不为 off）",
                                          "History unavailable: the core needs state_db enabled"));
        ImGui::Spacing();
        const long long req = snap.meta.requests, ok = snap.meta.ok;
        const double rate = req > 0 ? 100.0 * (double)ok / (double)req : 0.0;
        const float gap = S(10.0f);
        const float w = (ImGui::GetContentRegionAvail().x - 3 * gap) / 4.0f;
        char buf[64];
        snprintf(buf, sizeof(buf), "%.1f%%", rate);
        int rpm = 0;
        const long long now = static_cast<long long>(std::time(nullptr));
        for (const auto& r : snap.recs)
            if (r.ts > 0 && now - r.ts <= 60) ++rpm;
        KpiCard("##lk1", w, Human(req), L("请求总数", "Requests"),
                std::to_string(rpm) + L(" 次/分", " rpm"), kAccent);
        ImGui::SameLine(0, gap);
        KpiCard("##lk2", w, buf, L("成功率", "Success rate"),
                std::to_string(ok) + L(" 成功 / ", " ok / ") + std::to_string(snap.meta.fail) + L(" 失败", " fail"),
                rate >= 99.0 ? kGood : (rate >= 90.0 ? kWarn : kBad));
        ImGui::SameLine(0, gap);
        KpiCard("##lk3", w, Human(snap.meta.tokens), L("Token 用量", "Tokens"), "prompt + completion", kAccent);
        ImGui::SameLine(0, gap);
        KpiCard("##lk4", w, std::to_string(snap.provs.size()), L("服务商", "Providers"),
                L("实时", "live"), kAccent);
        ImGui::Spacing();
        DrawRecentCard(snap, S(220.0f));
        return;
    }

    const HistTotal& t = snap.hist.total;
    const double rate = t.requests > 0 ? 100.0 * (double)t.ok / (double)t.requests : 0.0;
    int rpm = 0;
    const long long now = static_cast<long long>(std::time(nullptr));
    for (const auto& r : snap.recs)
        if (r.ts > 0 && now - r.ts <= 60) ++rpm;

    const float gap = S(10.0f);
    const float kw = (ImGui::GetContentRegionAvail().x - 3 * gap) / 4.0f;
    char rbuf[32], ttfb_val[32], ttfb_hint[80], tok_hint[96];
    snprintf(rbuf, sizeof(rbuf), "%.1f%%", rate);
    if (t.requests > 0) snprintf(ttfb_val, sizeof(ttfb_val), "%.0f ms", t.avg_ttfb);
    else snprintf(ttfb_val, sizeof(ttfb_val), "-");
    snprintf(ttfb_hint, sizeof(ttfb_hint), "P50 %.0f · P95 %.0f ms", t.p50_ttfb, t.p95_ttfb);
    snprintf(tok_hint, sizeof(tok_hint), "%s %s · %s %s",
             L("输入", "in"), Compact(t.prompt_tokens).c_str(),
             L("输出", "out"), Compact(t.completion_tokens).c_str());

    KpiCard("##k1", kw, Human(t.requests), L("请求数", "Requests"),
            std::to_string(rpm) + L(" 次/分 · ", " rpm · ") + RangeText(g_range_days.load()), kAccent);
    ImGui::SameLine(0, gap);
    KpiCard("##k2", kw, rbuf, L("成功率", "Success rate"),
            std::to_string(t.ok) + L(" 成功 / ", " ok / ") + std::to_string(t.fail) + L(" 失败", " fail"),
            rate >= 99.0 ? kGood : (rate >= 90.0 ? kWarn : kBad));
    ImGui::SameLine(0, gap);
    KpiCard("##k3", kw, Human(t.tokens), L("Token 用量", "Tokens"), tok_hint, kAccent);
    ImGui::SameLine(0, gap);
    KpiCard("##k4", kw, ttfb_val, L("首字延迟", "TTFT"), ttfb_hint, kWarn);

    ImGui::TextColored(Muted(), "%s %d · %s %d · %s %lld",
                       L("活跃服务商", "Active providers"), t.active_providers,
                       L("活跃模型", "models"), t.active_models,
                       L("历史版本", "history rev"), t.rev);
    ImGui::Spacing();

    const float avail = ImGui::GetContentRegionAvail().x;
    const float left_w = avail * 0.59f - gap * 0.5f;
    const float right_w = avail - left_w - gap;
    DrawTrendCard(snap, left_w, S(222.0f));
    ImGui::SameLine(0, gap);
    DrawLatencyCard(snap, right_w, S(222.0f));

    ImGui::Spacing();
    DrawProviderPerf(snap, left_w, S(230.0f));
    ImGui::SameLine(0, gap);
    DrawModelCard(snap, right_w, S(230.0f));

    ImGui::Spacing();
    DrawRecentCard(snap, S(196.0f));
}

/// 服务商页。
void PageProviders(const Snapshot& snap) {
    PageHeader(L("服务商", "Providers"), L("路由到各家的实时状态与配额", "Live status and quotas per provider"));
    SectionTitle(L("全部服务商", "All providers"),
                 L("单击名称看详情，双击复制地址", "click for details, double-click copies URL"));
    ImGui::SameLine();
    const char* flabel = L("筛选", "Filter");
    const float fw = S(150.0f);
    const float fw_total = ImGui::CalcTextSize(flabel).x + ImGui::GetStyle().ItemSpacing.x + fw;
    ImGui::SetCursorPosX(ImGui::GetContentRegionMax().x - fw_total);
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(flabel);
    ImGui::SameLine();
    ImGui::SetNextItemWidth(fw);
    ImGui::InputTextWithHint("##filter", L("搜索名称", "search"), g_filter, sizeof(g_filter));
    ImGui::Separator();

    if (snap.provs.empty()) {
        ImGui::TextColored(Muted(), "%s", snap.connected
            ? L("还没有配置服务商，请在 simplellmapi.toml 里添加 [[provider]]",
                "No providers yet — add a [[provider]] block in simplellmapi.toml")
            : L("等待核心启动…", "Waiting for the core…"));
        return;
    }

    int shown = 0;
    ImGuiTableFlags tf = ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg |
                          ImGuiTableFlags_Resizable | ImGuiTableFlags_ScrollY |
                          ImGuiTableFlags_SizingStretchProp;
    if (ImGui::BeginTable("##pt", 8, tf, ImVec2(0, ImGui::GetContentRegionAvail().y - S(4.0f)))) {
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableSetupColumn(L("服务商", "Provider"), ImGuiTableColumnFlags_WidthStretch, S(170.0f));
        ImGui::TableSetupColumn(L("状态", "Status"),      ImGuiTableColumnFlags_WidthFixed, S(92.0f));
        ImGui::TableSetupColumn(L("模型", "Models"),      ImGuiTableColumnFlags_WidthFixed, S(64.0f));
        ImGui::TableSetupColumn(L("密钥", "Keys"),        ImGuiTableColumnFlags_WidthFixed, S(58.0f));
        ImGui::TableSetupColumn(L("成功", "OK"),          ImGuiTableColumnFlags_WidthFixed, S(62.0f));
        ImGui::TableSetupColumn(L("失败", "Fail"),        ImGuiTableColumnFlags_WidthFixed, S(62.0f));
        ImGui::TableSetupColumn(L("延迟", "Latency"),     ImGuiTableColumnFlags_WidthFixed, S(72.0f));
        ImGui::TableSetupColumn(L("配额 rpm/rpd/tpm", "Quota rpm/rpd/tpm"), ImGuiTableColumnFlags_WidthFixed, S(168.0f));
        ImGui::TableHeadersRow();
        for (size_t pi = 0; pi < snap.provs.size(); ++pi) {
            const auto& p = snap.provs[pi];
            if (g_filter[0] &&
                p.name.find(g_filter) == std::string::npos &&
                p.base.find(g_filter) == std::string::npos)
                continue;
            ++shown;
            std::string state;
            if (p.disabled > 0)      state = L("停用 ", "Disabled ") + std::to_string(p.disabled) + L(" 个密钥", " keys");
            else if (p.cooldown > 0) state = L("冷却 ", "Cooling ") + std::to_string(p.cooldown) + "s";
            else                     state = L("正常", "OK");
            std::string quota = L("不限", "unlimited");
            if (p.rpm_limit > 0 || p.rpd_limit > 0 || p.tpm_limit > 0) {
                auto fmt_q = [](long u, long l) -> std::string {
                    return l > 0 ? Compact(u) + "/" + Compact(l) : "-";
                };
                quota = fmt_q(p.rpm_used, p.rpm_limit) + " · "
                      + fmt_q(p.rpd_used, p.rpd_limit) + " · "
                      + fmt_q(p.tpm_used, p.tpm_limit);
            }
            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);
            const std::string shown_name = Ellipsis(p.name, 30);
            const std::string sel = shown_name + "##pn" + std::to_string(pi);
            const bool clicked = ImGui::Selectable(sel.c_str(), false, ImGuiSelectableFlags_AllowOverlap);
            const bool hovered = ImGui::IsItemHovered();
            if (hovered && shown_name.size() != p.name.size())
                ImGui::SetTooltip("%s\n%s", p.name.c_str(), p.base.c_str());
            if (clicked) { g_selected_prov = static_cast<int>(pi); g_detail_open = true; }
            if (ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left) && hovered) {
                ImGui::SetClipboardText(p.base.c_str());
                Toast(L("服务商地址已复制", "Provider URL copied"));
            }
            ImGui::TableSetColumnIndex(1);
            ImGui::TextColored(ProviderColor(p), "%s", state.c_str());
            ImGui::TableSetColumnIndex(2);
            ImGui::Text("%d", p.models);
            ImGui::TableSetColumnIndex(3);
            ImGui::Text("%d", p.keys);
            ImGui::TableSetColumnIndex(4);
            ImGui::TextColored(kGood, "%d", p.ok);
            ImGui::TableSetColumnIndex(5);
            ImGui::TextColored(p.fail ? kBad : Muted(), "%d", p.fail);
            ImGui::TableSetColumnIndex(6);
            if (p.latency > 0) ImGui::Text("%d ms", p.latency);
            else ImGui::TextColored(Muted(), "-");
            ImGui::TableSetColumnIndex(7);
            ImGui::TextUnformatted(quota.c_str());
        }
        ImGui::EndTable();
    }
    if (shown == 0) ImGui::TextColored(Muted(), "%s", L("没有匹配的服务商", "No matching provider"));
}

/// 模型页。
void PageModels(const Snapshot& snap) {
    PageHeader(L("模型", "Models"), L("网关当前可用模型与调用表现", "Available models and their performance"));
    SectionTitle(L("可用模型目录", "Available models"),
                 L("来自 /v1/models · 单击模型名复制", "from /v1/models · click a model to copy"));
    ImGui::Separator();
    if (snap.catalog.empty()) {
        ImGui::TextColored(Muted(), "%s", L("还没有可用模型，先在配置里加一个 [[provider]]",
                                            "No models yet — add a [[provider]] in the config"));
    } else {
        const float cat_h = std::min(S(240.0f), ImGui::GetContentRegionAvail().y * 0.42f);
        ImGui::BeginChild("##cat_box", ImVec2(0, cat_h), ImGuiChildFlags_Borders);
        const ImGuiTableFlags ctf = ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg |
                                    ImGuiTableFlags_ScrollY | ImGuiTableFlags_SizingStretchSame;
        if (ImGui::BeginTable("##cat", 3, ctf)) {
            const int rows = static_cast<int>((snap.catalog.size() + 2) / 3);
            for (int r = 0; r < rows; ++r) {
                ImGui::TableNextRow();
                for (int c = 0; c < 3; ++c) {
                    ImGui::TableSetColumnIndex(c);
                    const size_t idx = static_cast<size_t>(r) * 3 + static_cast<size_t>(c);
                    if (idx >= snap.catalog.size()) continue;
                    const std::string& name = snap.catalog[idx];
                    ImGui::PushID(static_cast<int>(idx));
                    if (ImGui::Selectable(name.c_str(), false, ImGuiSelectableFlags_AllowOverlap)) {
                        ImGui::SetClipboardText(name.c_str());
                        Toast(L("模型名已复制：", "Model copied: ") + name);
                    }
                    if (ImGui::IsItemHovered())
                        ImGui::SetTooltip("%s\n%s", name.c_str(),
                                          L("单击复制模型名", "Click to copy"));
                    ImGui::PopID();
                }
            }
            ImGui::EndTable();
        }
        ImGui::EndChild();
    }
    ImGui::Spacing();
    SectionTitle(L("模型实时指标", "Model metrics"));
    ImGui::Separator();
    if (snap.models.empty()) {
        ImGui::TextColored(Muted(), "%s", L("暂无模型调用记录", "No model calls yet"));
        return;
    }
    ImGuiTableFlags tf = ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY;
    if (ImGui::BeginTable("##mt", 5, tf, ImVec2(0, ImGui::GetContentRegionAvail().y - S(4.0f)))) {
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableSetupColumn(L("模型", "Model"), ImGuiTableColumnFlags_WidthStretch, S(220.0f));
        ImGui::TableSetupColumn(L("调用", "Calls"), ImGuiTableColumnFlags_WidthFixed, S(90.0f));
        ImGui::TableSetupColumn(L("错误", "Errors"), ImGuiTableColumnFlags_WidthFixed, S(90.0f));
        ImGui::TableSetupColumn(L("成功率", "Success"), ImGuiTableColumnFlags_WidthFixed, S(90.0f));
        ImGui::TableSetupColumn(L("平均首字延迟", "Avg TTFB"), ImGuiTableColumnFlags_WidthFixed, S(120.0f));
        ImGui::TableHeadersRow();
        for (const auto& m : snap.models) {
            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);
            ImGui::TextUnformatted(m.model.c_str());
            ImGui::TableSetColumnIndex(1);
            ImGui::Text("%ld", m.count);
            ImGui::TableSetColumnIndex(2);
            ImGui::TextColored(m.err ? kBad : Muted(), "%ld", m.err);
            ImGui::TableSetColumnIndex(3);
            const double r = m.count > 0 ? 100.0 * (m.count - m.err) / static_cast<double>(m.count) : 100.0;
            ImGui::TextColored(r >= 99.0 ? kGood : (r >= 90.0 ? kWarn : kBad), "%.1f%%", r);
            ImGui::TableSetColumnIndex(4);
            if (m.avg_ttfb > 0) ImGui::Text("%ld ms", m.avg_ttfb);
            else ImGui::TextColored(Muted(), "-");
        }
        ImGui::EndTable();
    }
}

/// 历史页。
void PageHistory(const Snapshot& snap) {
    PageHeader(L("调用历史", "Call history"),
               L("按小时/按天/按服务商/按模型的持久化汇总，点击行查看明细",
                 "Persistent hourly, daily, per-provider and per-model totals — click a row for records"));
    ImGui::AlignTextToFramePadding();
    ImGui::TextColored(Muted(), "%s", L("时间范围", "Range"));
    ImGui::SameLine();
    DrawRangePills(true);
    ImGui::SameLine(0, S(12.0f));
    if (ImGui::SmallButton(L("导出 CSV", "Export CSV"))) ExportCsv(snap);
    ImGui::SameLine();
    if (ImGui::SmallButton(L("全部明细", "All records"))) {
        DetailFilter f;
        f.from_ts = snap.hist.total.from_ts;
        f.to_ts = snap.hist.total.to_ts > 0 ? snap.hist.total.to_ts + 1 : 0;
        f.title = RangeText(g_range_days.load());
        OpenRecords(f);
    }
    ImGui::Separator();
    if (!snap.hist_ok) {
        ImGui::TextColored(kWarn, "%s", snap.connected
            ? L("历史不可用：核心需开启状态库（state_db 不为 off）",
                "History unavailable: the core needs state_db enabled")
            : L("等待核心启动…", "Waiting for the core…"));
        return;
    }

    const auto& h = snap.hist;
    const HistTotal& t = h.total;
    ImGui::TextColored(Muted(), "%s", L("汇总", "Summary"));
    ImGui::SameLine();
    ImGui::Text(L("请求 %s · 成功 %s · 失败 %s · 输入 %s / 输出 %s tokens · 首字 平均 %.0f ms · P50 %.0f ms · P95 %.0f ms",
                  "Requests %s · ok %s · fail %s · in %s / out %s tokens · TTFT avg %.0f ms · P50 %.0f ms · P95 %.0f ms"),
                Human(t.requests).c_str(), Human(t.ok).c_str(), Human(t.fail).c_str(),
                Human(t.prompt_tokens).c_str(), Human(t.completion_tokens).c_str(),
                t.avg_ttfb, t.p50_ttfb, t.p95_ttfb);
    ImGui::Separator();

    const float sy = ImGui::GetStyle().ItemSpacing.y;
    const float total_h = ImGui::GetContentRegionAvail().y;
    float child_h = (total_h - sy * 2.0f) / 3.0f;
    if (child_h < S(130.0f)) child_h = S(130.0f);
    const ImGuiTableFlags htf = ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg |
                                ImGuiTableFlags_ScrollY;
    const float cw_s = S(64.0f), cw_m = S(74.0f), cw_l = S(84.0f);

    // 1) 按小时（24h）/ 按天
    ImGui::BeginChild("##h1", ImVec2(0, child_h), ImGuiChildFlags_Borders);
    SectionTitle(t.days == 1 ? L("按小时", "By hour") : L("按天", "By day"),
                 L("点击行查看该时段明细", "click a row to inspect records"));
    ImGui::Separator();
    if (ImGui::BeginTable("##hd", 7, htf)) {
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableSetupColumn(t.days == 1 ? L("小时", "Hour") : L("日期", "Date"),
                                ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn(L("请求", "Req"), ImGuiTableColumnFlags_WidthFixed, cw_s);
        ImGui::TableSetupColumn(L("成功", "OK"), ImGuiTableColumnFlags_WidthFixed, cw_s);
        ImGui::TableSetupColumn(L("失败", "Fail"), ImGuiTableColumnFlags_WidthFixed, cw_s);
        ImGui::TableSetupColumn(L("输入", "In"), ImGuiTableColumnFlags_WidthFixed, cw_m);
        ImGui::TableSetupColumn(L("输出", "Out"), ImGuiTableColumnFlags_WidthFixed, cw_m);
        ImGui::TableSetupColumn(L("平均首字", "Avg TTFT"), ImGuiTableColumnFlags_WidthFixed, cw_l);
        ImGui::TableHeadersRow();
        if (t.days == 1) {
            for (const auto& r : h.hours) {
                ImGui::TableNextRow();
                ImGui::TableSetColumnIndex(0);
                const std::string lbl = HourBucketText(r.hour_ts);
                if (ImGui::Selectable((lbl + "##hr").c_str(), false, ImGuiSelectableFlags_SpanAllColumns)) {
                    DetailFilter f;
                    f.from_ts = r.hour_ts;
                    f.to_ts = r.hour_ts + 3600;
                    f.title = lbl;
                    OpenRecords(f);
                }
                ImGui::TableSetColumnIndex(1);
                ImGui::Text("%s", Human(r.requests).c_str());
                ImGui::TableSetColumnIndex(2);
                ImGui::TextColored(kGood, "%s", Human(r.ok).c_str());
                ImGui::TableSetColumnIndex(3);
                ImGui::TextColored(r.fail ? kBad : Muted(), "%s", Human(r.fail).c_str());
                ImGui::TableSetColumnIndex(4);
                ImGui::Text("%s", Compact(r.prompt_tokens).c_str());
                ImGui::TableSetColumnIndex(5);
                ImGui::Text("%s", Compact(r.completion_tokens).c_str());
                ImGui::TableSetColumnIndex(6);
                if (r.requests > 0) ImGui::Text("%.0f ms", r.avg_ttfb);
                else ImGui::TextColored(Muted(), "-");
            }
        } else {
            for (const auto& d : h.daily) {
                ImGui::TableNextRow();
                ImGui::TableSetColumnIndex(0);
                if (ImGui::Selectable((d.date + "##dr").c_str(), false, ImGuiSelectableFlags_SpanAllColumns)) {
                    DetailFilter f;
                    if (DayBounds(d.date, f.from_ts, f.to_ts)) {
                        f.title = d.date;
                        OpenRecords(f);
                    }
                }
                ImGui::TableSetColumnIndex(1);
                ImGui::Text("%s", Human(d.requests).c_str());
                ImGui::TableSetColumnIndex(2);
                ImGui::TextColored(kGood, "%s", Human(d.ok).c_str());
                ImGui::TableSetColumnIndex(3);
                ImGui::TextColored(d.fail ? kBad : Muted(), "%s", Human(d.fail).c_str());
                ImGui::TableSetColumnIndex(4);
                ImGui::Text("%s", Compact(d.prompt_tokens).c_str());
                ImGui::TableSetColumnIndex(5);
                ImGui::Text("%s", Compact(d.completion_tokens).c_str());
                ImGui::TableSetColumnIndex(6);
                if (d.requests > 0) ImGui::Text("%.0f ms", d.avg_ttfb);
                else ImGui::TextColored(Muted(), "-");
            }
        }
        ImGui::EndTable();
    }
    ImGui::EndChild();

    // 2) 按服务商
    ImGui::BeginChild("##h2", ImVec2(0, child_h), ImGuiChildFlags_Borders);
    SectionTitle(L("按服务商", "By provider"), L("点击行查看明细", "click a row for records"));
    ImGui::Separator();
    if (ImGui::BeginTable("##hp", 9, htf)) {
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableSetupColumn(L("服务商", "Provider"), ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn(L("请求", "Req"), ImGuiTableColumnFlags_WidthFixed, cw_s);
        ImGui::TableSetupColumn(L("成功", "OK"), ImGuiTableColumnFlags_WidthFixed, cw_s);
        ImGui::TableSetupColumn(L("失败", "Fail"), ImGuiTableColumnFlags_WidthFixed, cw_s);
        ImGui::TableSetupColumn(L("输入", "In"), ImGuiTableColumnFlags_WidthFixed, cw_m);
        ImGui::TableSetupColumn(L("输出", "Out"), ImGuiTableColumnFlags_WidthFixed, cw_m);
        ImGui::TableSetupColumn(L("平均", "Avg"), ImGuiTableColumnFlags_WidthFixed, cw_l);
        ImGui::TableSetupColumn("P50", ImGuiTableColumnFlags_WidthFixed, cw_s);
        ImGui::TableSetupColumn("P95", ImGuiTableColumnFlags_WidthFixed, cw_s);
        ImGui::TableHeadersRow();
        for (const auto& g : h.provs) {
            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);
            if (ImGui::Selectable((g.name + "##pv").c_str(), false, ImGuiSelectableFlags_SpanAllColumns)) {
                DetailFilter f;
                f.from_ts = t.from_ts;
                f.to_ts = t.to_ts > 0 ? t.to_ts + 1 : 0;
                f.provider = g.name;
                f.title = g.name;
                OpenRecords(f);
            }
            ImGui::TableSetColumnIndex(1);
            ImGui::Text("%s", Human(g.requests).c_str());
            ImGui::TableSetColumnIndex(2);
            ImGui::TextColored(kGood, "%s", Human(g.ok).c_str());
            ImGui::TableSetColumnIndex(3);
            ImGui::TextColored(g.fail ? kBad : Muted(), "%s", Human(g.fail).c_str());
            ImGui::TableSetColumnIndex(4);
            ImGui::Text("%s", Compact(g.prompt_tokens).c_str());
            ImGui::TableSetColumnIndex(5);
            ImGui::Text("%s", Compact(g.completion_tokens).c_str());
            ImGui::TableSetColumnIndex(6);
            if (g.requests > 0) ImGui::Text("%.0f ms", g.avg_ttfb);
            else ImGui::TextColored(Muted(), "-");
            ImGui::TableSetColumnIndex(7);
            ImGui::Text("%.0f", g.p50_ttfb);
            ImGui::TableSetColumnIndex(8);
            ImGui::Text("%.0f", g.p95_ttfb);
        }
        ImGui::EndTable();
    }
    ImGui::EndChild();

    // 3) 按模型
    ImGui::BeginChild("##h3", ImVec2(0, child_h), ImGuiChildFlags_Borders);
    SectionTitle(L("按模型", "By model"), L("点击行查看明细", "click a row for records"));
    ImGui::Separator();
    if (ImGui::BeginTable("##hm", 9, htf)) {
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableSetupColumn(L("模型", "Model"), ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn(L("请求", "Req"), ImGuiTableColumnFlags_WidthFixed, cw_s);
        ImGui::TableSetupColumn(L("成功", "OK"), ImGuiTableColumnFlags_WidthFixed, cw_s);
        ImGui::TableSetupColumn(L("失败", "Fail"), ImGuiTableColumnFlags_WidthFixed, cw_s);
        ImGui::TableSetupColumn(L("输入", "In"), ImGuiTableColumnFlags_WidthFixed, cw_m);
        ImGui::TableSetupColumn(L("输出", "Out"), ImGuiTableColumnFlags_WidthFixed, cw_m);
        ImGui::TableSetupColumn(L("平均", "Avg"), ImGuiTableColumnFlags_WidthFixed, cw_l);
        ImGui::TableSetupColumn("P50", ImGuiTableColumnFlags_WidthFixed, cw_s);
        ImGui::TableSetupColumn("P95", ImGuiTableColumnFlags_WidthFixed, cw_s);
        ImGui::TableHeadersRow();
        for (const auto& g : h.models) {
            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);
            if (ImGui::Selectable((g.name + "##md").c_str(), false, ImGuiSelectableFlags_SpanAllColumns)) {
                DetailFilter f;
                f.from_ts = t.from_ts;
                f.to_ts = t.to_ts > 0 ? t.to_ts + 1 : 0;
                f.model = g.name;
                f.title = g.name;
                OpenRecords(f);
            }
            ImGui::TableSetColumnIndex(1);
            ImGui::Text("%s", Human(g.requests).c_str());
            ImGui::TableSetColumnIndex(2);
            ImGui::TextColored(kGood, "%s", Human(g.ok).c_str());
            ImGui::TableSetColumnIndex(3);
            ImGui::TextColored(g.fail ? kBad : Muted(), "%s", Human(g.fail).c_str());
            ImGui::TableSetColumnIndex(4);
            ImGui::Text("%s", Compact(g.prompt_tokens).c_str());
            ImGui::TableSetColumnIndex(5);
            ImGui::Text("%s", Compact(g.completion_tokens).c_str());
            ImGui::TableSetColumnIndex(6);
            if (g.requests > 0) ImGui::Text("%.0f ms", g.avg_ttfb);
            else ImGui::TextColored(Muted(), "-");
            ImGui::TableSetColumnIndex(7);
            ImGui::Text("%.0f", g.p50_ttfb);
            ImGui::TableSetColumnIndex(8);
            ImGui::Text("%.0f", g.p95_ttfb);
        }
        ImGui::EndTable();
    }
    ImGui::EndChild();
}

/// 记录明细弹窗：分页加载，可切全部/成功/失败。
void DrawRecordsModal() {
    const std::string title = std::string(L("记录明细", "Records")) + "###records_modal";
    if (g_records_open) {
        ImGui::OpenPopup(title.c_str());
        g_records_open = false;
    }
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    const ImVec2 wsize(std::min(S(860.0f), vp->WorkSize.x - S(60.0f)),
                       std::min(S(580.0f), vp->WorkSize.y - S(60.0f)));
    ImGui::SetNextWindowSize(wsize, ImGuiCond_Appearing);
    if (!ImGui::BeginPopupModal(title.c_str(), nullptr, ImGuiWindowFlags_NoSavedSettings)) return;

    if (ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
        ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
        return;
    }

    ImGui::PushFont(g_font_sec);
    ImGui::TextUnformatted(g_detail.title.empty() ? L("记录明细", "Records") : g_detail.title.c_str());
    ImGui::PopFont();
    ImGui::SameLine();
    std::string scope;
    if (g_detail.provider.empty() && g_detail.model.empty() && g_detail.from_ts > 0 &&
        g_detail.to_ts > g_detail.from_ts && g_detail.to_ts - g_detail.from_ts <= 86400 * 2) {
        scope = DateTimeText(g_detail.from_ts) + " – " + DateTimeText(g_detail.to_ts);
    } else {
        scope = RangeText(g_range_days.load());
    }
    ImGui::TextColored(Muted(), "%s", scope.c_str());
    ImGui::Separator();

    auto refetch = [&](int ok_filter) {
        g_detail.ok_filter = ok_filter;
        {
            std::lock_guard<std::mutex> lk(g_rec_mu);
            g_rec_state.page = HistRecPage();
        }
        RequestRecords(g_detail.from_ts, g_detail.to_ts, g_detail.provider, g_detail.model,
                       ok_filter, 0, false);
    };
    if (TogglePill(L("全部", "All"), g_detail.ok_filter == -1)) refetch(-1);
    ImGui::SameLine();
    if (TogglePill(L("成功", "OK"), g_detail.ok_filter == 1)) refetch(1);
    ImGui::SameLine();
    if (TogglePill(L("失败", "Failed"), g_detail.ok_filter == 0)) refetch(0);
    if (!g_detail.provider.empty()) {
        ImGui::SameLine();
        ImGui::TextColored(Muted(), "· %s %s", L("服务商", "provider"),
                           Ellipsis(g_detail.provider, 24).c_str());
    }
    if (!g_detail.model.empty()) {
        ImGui::SameLine();
        ImGui::TextColored(Muted(), "· %s %s", L("模型", "model"),
                           Ellipsis(g_detail.model, 32).c_str());
    }
    const char* close_label = L("关闭", "Close");
    const float cw = ImGui::CalcTextSize(close_label).x + ImGui::GetStyle().FramePadding.x * 2.0f;
    if (ImGui::GetContentRegionAvail().x > cw + S(20.0f)) {
        ImGui::SameLine(ImGui::GetContentRegionMax().x - cw);
        if (ImGui::SmallButton(close_label)) {
            ImGui::CloseCurrentPopup();
            ImGui::EndPopup();
            return;
        }
    }

    RecordState rs;
    {
        std::lock_guard<std::mutex> lk(g_rec_mu);
        rs.loading = g_rec_state.loading;
        rs.ok = g_rec_state.ok;
        rs.available = g_rec_state.available;
        rs.page = g_rec_state.page;
    }

    if (!rs.available) {
        ImGui::Spacing();
        ImGui::TextColored(kWarn, "%s",
                           L("状态库未启用，没有调用记录可查", "State DB disabled — no records available"));
        ImGui::EndPopup();
        return;
    }
    if (rs.loading && rs.page.rows.empty()) {
        ImGui::Spacing();
        ImGui::TextColored(Muted(), "%s", L("加载中…", "Loading…"));
    }

    const float footer_h = ImGui::GetTextLineHeightWithSpacing() + S(10.0f);
    const float table_h = std::max(S(80.0f), ImGui::GetContentRegionAvail().y - footer_h);
    const ImGuiTableFlags tf = ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg |
                               ImGuiTableFlags_ScrollY | ImGuiTableFlags_Resizable;
    if (ImGui::BeginTable("##rec_tbl", 7, tf, ImVec2(0, table_h))) {
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableSetupColumn(L("时间", "Time"), ImGuiTableColumnFlags_WidthFixed, S(118.0f));
        ImGui::TableSetupColumn(L("状态", "Status"), ImGuiTableColumnFlags_WidthFixed, S(56.0f));
        ImGui::TableSetupColumn(L("服务商", "Provider"), ImGuiTableColumnFlags_WidthStretch, S(110.0f));
        ImGui::TableSetupColumn(L("模型", "Model"), ImGuiTableColumnFlags_WidthStretch, S(150.0f));
        ImGui::TableSetupColumn(L("首字", "TTFB"), ImGuiTableColumnFlags_WidthFixed, S(66.0f));
        ImGui::TableSetupColumn("In / Out", ImGuiTableColumnFlags_WidthFixed, S(108.0f));
        ImGui::TableSetupColumn(L("来源", "Source"), ImGuiTableColumnFlags_WidthFixed, S(68.0f));
        ImGui::TableHeadersRow();
        for (const auto& r : rs.page.rows) {
            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);
            ImGui::TextUnformatted(DateTimeText(r.ts).c_str());
            ImGui::TableSetColumnIndex(1);
            ImGui::TextColored(r.ok ? kGood : kBad, "%d", r.status);
            ImGui::TableSetColumnIndex(2);
            ImGui::TextUnformatted(Ellipsis(r.provider, 22).c_str());
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", r.provider.c_str());
            ImGui::TableSetColumnIndex(3);
            ImGui::TextUnformatted(Ellipsis(r.model, 34).c_str());
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", r.model.c_str());
            ImGui::TableSetColumnIndex(4);
            if (r.ttfb_ms > 0) ImGui::Text("%d ms", r.ttfb_ms);
            else ImGui::TextColored(Muted(), "-");
            ImGui::TableSetColumnIndex(5);
            ImGui::Text("%s / %s", Compact(r.prompt_tokens).c_str(),
                        Compact(r.completion_tokens).c_str());
            ImGui::TableSetColumnIndex(6);
            ImGui::TextUnformatted(r.source.c_str());
        }
        ImGui::EndTable();
    }
    if (!rs.loading && rs.page.rows.empty())
        ImGui::TextColored(Muted(), "%s", L("没有匹配的记录", "No matching records"));

    char foot[128];
    snprintf(foot, sizeof(foot), "%s %s / %s", L("已加载", "Loaded"),
             Human(static_cast<long long>(rs.page.rows.size())).c_str(),
             Human(rs.page.total).c_str());
    if (rs.loading) {
        ImGui::TextColored(Muted(), "%s %s", foot, L("· 加载中…", "· loading…"));
    } else {
        ImGui::TextColored(Muted(), "%s", foot);
    }
    if (!rs.loading && static_cast<long long>(rs.page.rows.size()) < rs.page.total) {
        ImGui::SameLine();
        if (ImGui::SmallButton(L("加载更多", "Load more"))) {
            RequestRecords(g_detail.from_ts, g_detail.to_ts, g_detail.provider, g_detail.model,
                           g_detail.ok_filter, static_cast<int>(rs.page.rows.size()), true);
        }
    }
    ImGui::EndPopup();
}

/// 在线测试页：直接打本机网关（流式），验证整条链路。
void PageTest() {
    PageHeader(L("在线测试", "Live test"),
               L("直接打本机网关（流式），验证整条链路是否通",
                 "streams from the local gateway to check the whole chain"));
    static char model_buf[128]   = "auto";
    static char prompt_buf[2048] = "";
    static bool follow = true;

    ImGui::TextColored(Muted(), "%s", L("模型", "Model"));
    ImGui::SameLine();
    ImGui::SetNextItemWidth(S(260.0f));
    ImGui::InputTextWithHint("##model", "auto", model_buf, sizeof(model_buf));

    ImGui::TextColored(Muted(), "%s", L("提示词", "Prompt"));
    ImGui::InputTextMultiline("##prompt", prompt_buf, sizeof(prompt_buf), ImVec2(-1, S(96)));

    TestRun st;
    {
        std::lock_guard<std::mutex> lk(g_test_mu);
        st.running   = g_test.running;
        st.ok        = g_test.ok;
        st.cancelled = g_test.cancelled;
        st.have_first = g_test.have_first;
        st.code      = g_test.code;
        st.started   = g_test.started;
        st.ttfb_s    = g_test.ttfb_s;
        st.secs      = g_test.secs;
        st.chunks    = g_test.chunks;
        st.model     = g_test.model;
        if (g_test.text.size() <= 40000) st.text = g_test.text;
        else st.text = g_test.text.substr(g_test.text.size() - 40000);
    }
    const bool busy = st.running;

    if (busy) ImGui::BeginDisabled();
    const bool send = ImGui::Button(L("发送请求", "Send"), ImVec2(S(130.0f), 0));
    if (busy) ImGui::EndDisabled();
    if (send && !busy) {
        int port = g_port.load();
        std::string token;
        { std::lock_guard<std::mutex> lk(g_token_mu); token = g_token; }
        if (g_test_thread.joinable()) g_test_thread.join();
        {
            std::lock_guard<std::mutex> lk(g_test_mu);
            g_test = TestRun();
            g_test.running = true;
            g_test.started = NowSeconds();
            g_test.model   = model_buf;
        }
        g_test_cancel.store(false);
        g_test_thread = std::thread(RunTest, port, token, std::string(model_buf),
                                    std::string(prompt_buf));
    }
    ImGui::SameLine();
    if (busy) {
        if (ImGui::Button(L("取消", "Cancel"), ImVec2(S(90.0f), 0))) g_test_cancel.store(true);
    } else {
        if (ImGui::Button(L("清空", "Clear"), ImVec2(S(90.0f), 0))) {
            std::lock_guard<std::mutex> lk(g_test_mu);
            g_test = TestRun();
        }
    }
    ImGui::SameLine();
    ImGui::Checkbox(L("跟随输出", "Follow"), &follow);
    ImGui::SameLine();
    ImGui::TextColored(Muted(), "%s", L("模型填 auto 会自动挑一家可用上游",
                                         "Tip: model=auto lets the gateway pick a provider"));

    ImGui::Spacing();
    if (ImGui::BeginChild("##test_out", ImVec2(0, 0), ImGuiChildFlags_Borders)) {
        if (busy) {
            const double elapsed = NowSeconds() - st.started;
            if (st.chunks > 0) {
                ImGui::TextColored(kAccent, "%s", L("生成中…", "Streaming…"));
                ImGui::SameLine();
                ImGui::TextColored(Muted(), "%.1f s · %s %.0f ms · %ld %s",
                                   elapsed, L("首字", "TTFB"), st.ttfb_s * 1000.0,
                                   st.chunks, L("分片", "chunks"));
            } else {
                ImGui::SetScrollY(0.0f);
                ImGui::TextColored(kAccent, "%s", L("等待上游返回…", "Waiting for the upstream…"));
                ImGui::SameLine();
                ImGui::TextColored(Muted(), "%.1f s", elapsed);
            }
            ImGui::Separator();
        } else if (st.cancelled) {
            ImGui::TextColored(kWarn, "%s", L("已取消", "Cancelled"));
            if (st.chunks > 0) {
                ImGui::SameLine();
                ImGui::TextColored(Muted(), "%ld %s", st.chunks, L("分片", "chunks"));
            }
            ImGui::Separator();
        } else if (!st.text.empty() || st.code != 0) {
            ImGui::TextColored(st.ok ? kGood : kBad, "%s",
                               st.ok ? L("成功", "OK") : L("失败", "Failed"));
            ImGui::SameLine();
            if (st.have_first) {
                ImGui::TextColored(Muted(), "HTTP %ld · %s %.0f ms · %s %.2f s · %s",
                                   st.code, L("首字", "TTFB"), st.ttfb_s * 1000.0,
                                   L("总耗时", "total"), st.secs, st.model.c_str());
            } else {
                ImGui::TextColored(Muted(), "HTTP %ld · %.2f s · %s", st.code, st.secs,
                                   st.model.c_str());
            }
            if (!st.text.empty()) {
                ImGui::SameLine();
                if (ImGui::SmallButton(L("复制结果", "Copy"))) {
                    ImGui::SetClipboardText(st.text.c_str());
                    Toast(L("响应内容已复制", "Response copied"));
                }
            }
            ImGui::Separator();
        }
        if (!st.text.empty()) {
            ImGui::PushTextWrapPos(0.0f);
            ImGui::TextUnformatted(st.text.c_str());
            ImGui::PopTextWrapPos();
            if ((busy || st.cancelled) && follow) ImGui::SetScrollHereY(1.0f);
        } else if (!busy && !st.cancelled && st.code == 0) {
            ImGui::TextColored(Muted(), "%s",
                               L("填个提示词点发送，就能看到首字延迟和流式输出。",
                                 "Type a prompt and hit Send to see latency and streaming output."));
        }
    }
    ImGui::EndChild();
}

/// 未连接时的提示条。
void DisconnectedBanner(const Snapshot& snap) {
    if (snap.connected) return;
    ImGui::PushStyleColor(ImGuiCol_ChildBg, g_light_theme ? ImVec4(1.0f, 0.93f, 0.90f, 1.0f)
                                                          : ImVec4(0.28f, 0.12f, 0.12f, 0.55f));
    ImGui::BeginChild("##disc", ImVec2(0, S(62.0f)), ImGuiChildFlags_Borders);
    DotInline(kBad);
    ImGui::SameLine();
    ImGui::TextColored(kBad, "%s", ErrorText(snap.error_kind));
    ImGui::TextColored(Muted(), "%s", L(
        "会自动尝试启动同目录的 SimpleLLMAPI.exe；也可检查左侧端口/Token 后点刷新。",
        "The console tries to launch SimpleLLMAPI.exe next to it; otherwise check port/token and hit Refresh."));
    ImGui::EndChild();
    ImGui::PopStyleColor();
    ImGui::Spacing();
}

/// 底部状态栏：左侧快捷键提示，右侧更新时间 / 暂停状态。
void DrawFooter(const Snapshot& snap) {
    ImGui::Separator();
    const bool paused = g_pause.load();
    ImGui::TextColored(Muted(), "%s", L(
        "Ctrl+C 复制地址 · 空格 暂停 · F5 刷新 · Ctrl+W 全屏 · Ctrl+Q 退出",
        "Ctrl+C copy URL · Space pause · F5 refresh · Ctrl+W fullscreen · Ctrl+Q quit"));
    std::string right = std::string(paused ? L("已暂停", "Paused") : L("实时更新", "Live")) +
                        " · " + L("更新于 ", "updated ") + ClockText(snap.updated_at);
    if (!snap.connected) right = L("离线", "Offline");
    const float rw = ImGui::CalcTextSize(right.c_str()).x;
    const float rx = ImGui::GetContentRegionMax().x - rw;
    if (rx > ImGui::GetCursorPosX() + S(12.0f)) {
        ImGui::SameLine();
        ImGui::SetCursorPosX(rx);
        ImGui::TextColored(paused ? kWarn : Muted(), "%s", right.c_str());
    }
}

/// 底部居中的浮动提示条，2.5 秒后自动消失。
void DrawToastOverlay() {
    if (g_toast.empty()) return;
    const double now = NowSeconds();
    if (now >= g_toast_until) {
        g_toast.clear();
        return;
    }
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImDrawList* dl = ImGui::GetForegroundDrawList();
    const ImVec2 tsz = ImGui::CalcTextSize(g_toast.c_str());
    const float pad_x = S(16.0f), pad_y = S(9.0f);
    const float w = tsz.x + pad_x * 2.0f, h = tsz.y + pad_y * 2.0f;
    const ImVec2 pos(vp->Pos.x + (vp->Size.x - w) * 0.5f,
                     vp->Pos.y + vp->Size.y - h - S(44.0f));
    dl->AddRectFilled(pos, ImVec2(pos.x + w, pos.y + h),
                      g_light_theme ? IM_COL32(30, 36, 48, 235) : IM_COL32(34, 40, 52, 242), S(6.0f));
    dl->AddRect(pos, ImVec2(pos.x + w, pos.y + h), IM_COL32(86, 158, 250, 200), S(6.0f), 0, S(1.0f));
    dl->AddText(ImVec2(pos.x + pad_x, pos.y + pad_y), IM_COL32(238, 242, 250, 255), g_toast.c_str());
}

/// 主渲染。
void RenderUI(bool& running) {
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(vp->WorkPos);
    ImGui::SetNextWindowSize(vp->WorkSize);
    ImGuiWindowFlags wf = ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoCollapse |
                          ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoBringToFrontOnFocus |
                          ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoScrollbar |
                          ImGuiWindowFlags_NoScrollWithMouse;
    ImGui::Begin("SimpleLLMAPI", nullptr, wf);

    Snapshot snap = GetSnapshot();

    // 快捷键（输入文字时不拦截）
    ImGuiIO& io = ImGui::GetIO();
    if (!io.WantTextInput) {
        if (io.KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_C, false)) CopyEndpoint();
        if (ImGui::IsKeyPressed(ImGuiKey_F5, false)) g_force_refresh.store(true);
        if (ImGui::IsKeyPressed(ImGuiKey_Space, false)) g_pause = !g_pause;
    }
    if (io.KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_Q, false)) running = false;
    if (io.KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_W, false)) ToggleFullscreen();

    DrawTopBar(snap, running);
    ImGui::Separator();

    // 左侧导航 + 右侧内容 + 底部状态栏
    const float footer_h = ImGui::GetTextLineHeight() + ImGui::GetStyle().ItemSpacing.y * 2.0f + S(8.0f);
    float body_h = ImGui::GetContentRegionAvail().y - footer_h;
    if (body_h < S(120.0f)) body_h = ImGui::GetContentRegionAvail().y;
    ImGui::BeginChild("##side", ImVec2(S(190.0f), body_h), ImGuiChildFlags_Borders);
    DrawSidebar(snap);
    ImGui::EndChild();
    ImGui::SameLine();
    ImGui::BeginChild("##content", ImVec2(0, body_h), ImGuiChildFlags_Borders);
    DisconnectedBanner(snap);
    switch (g_page) {
        case Page::Overview:  PageStats(snap);     break;
        case Page::Providers: PageProviders(snap); break;
        case Page::Models:    PageModels(snap);    break;
        case Page::History:   PageHistory(snap);   break;
        case Page::Test:      PageTest();          break;
    }
    ImGui::EndChild();
    DrawFooter(snap);

    // 服务商详情弹窗
    const char* detail_title = L("服务商详情", "Provider details");
    if (g_detail_open) {
        if (g_selected_prov < 0) {
            g_detail_open = false;
        } else if (g_selected_prov < static_cast<int>(snap.provs.size())) {
            ImGui::OpenPopup(detail_title);
            g_detail_open = false;
        }
    }
    if (ImGui::BeginPopupModal(detail_title, nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        if (ImGui::IsKeyPressed(ImGuiKey_Escape, false) ||
            g_selected_prov < 0 || g_selected_prov >= static_cast<int>(snap.provs.size())) {
            g_selected_prov = -1;
            ImGui::CloseCurrentPopup();
        } else {
            const ProvRow& p = snap.provs[g_selected_prov];
            ImGui::PushFont(g_font_sec);
            ImGui::TextUnformatted(p.name.c_str());
            ImGui::PopFont();
            ImGui::SameLine();
            ImGui::TextColored(Muted(), "· %s", p.base.c_str());
            ImGui::Separator();
            ImGui::Text(L("模型 %d · 密钥 %d", "Models %d · Keys %d"), p.models, p.keys);
            ImGui::TextColored(p.ok > 0 ? kGood : Muted(),
                               L("成功 %d", "OK %d"), p.ok);
            ImGui::SameLine();
            ImGui::TextColored(p.fail > 0 ? kBad : Muted(),
                               L(" · 失败 %d", " · fail %d"), p.fail);
            ImGui::SameLine();
            ImGui::Text(L(" · 延迟 %d ms", " · latency %d ms"), p.latency);
            ImGui::Text(L("配额 rpm %d/%d · rpd %d/%d · tpm %d/%d",
                          "Quota rpm %d/%d · rpd %d/%d · tpm %d/%d"),
                        p.rpm_used, p.rpm_limit, p.rpd_used, p.rpd_limit,
                        p.tpm_used, p.tpm_limit);
            ImGui::TextColored(p.cooldown > 0 ? kWarn : Muted(),
                               L("冷却 %d s · 停用密钥 %d", "Cooling %d s · disabled keys %d"),
                               p.cooldown, p.disabled);
            ImGui::Separator();
            if (ImGui::Button(L("复制地址", "Copy URL"))) {
                ImGui::SetClipboardText(p.base.c_str());
                Toast(L("服务商地址已复制", "Provider URL copied"));
            }
            ImGui::SameLine();
            if (ImGui::Button(L("关闭", "Close"))) {
                g_selected_prov = -1;
                ImGui::CloseCurrentPopup();
            }
        }
        ImGui::EndPopup();
    }
    DrawRecordsModal();
    DrawToastOverlay();
    ImGui::End();
}
} // anonymous namespace

// ---------------------------------------------------------------------------
// 入口
// ---------------------------------------------------------------------------
int main(int argc, char* argv[]) {
    LoadSettings();
    g_light_theme = g_settings.light;
    g_english     = g_settings.english;

    int         port  = g_settings.port;
    std::string token = g_settings.token;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--port") == 0 && i + 1 < argc) {
            port = std::atoi(argv[++i]);
        } else if (std::strcmp(argv[i], "--token") == 0 && i + 1 < argc) {
            token = argv[++i];
        } else if (std::strcmp(argv[i], "--light") == 0) {
            g_light_theme = true;   // 启动就用亮色主题
        } else if (std::strcmp(argv[i], "--lang") == 0 && i + 1 < argc) {
            const std::string lang = argv[++i];
            g_english = (lang == "en" || lang == "EN");
            g_settings.english = g_english;
        } else if (std::strcmp(argv[i], "--no-autostart") == 0) {
            g_autostart = false;    // 不自动拉起核心
        }
    }

    if (!SDL_Init(SDL_INIT_VIDEO)) {
        std::fprintf(stderr, "SDL_Init: %s\n", SDL_GetError());
        return 1;
    }

    // 窗口先按逻辑尺寸开，再乘显示器缩放换算成物理像素，
    // 这样 125%/150% 缩放的屏幕上文字和控件不会显得过小。
    const int logical_w = g_settings.width;
    const int logical_h = g_settings.height;
    SDL_Window* window = SDL_CreateWindow(
        "SimpleLLMAPI 控制台", logical_w, logical_h, SDL_WINDOW_RESIZABLE);
    if (!window) {
        std::fprintf(stderr, "SDL_CreateWindow: %s\n", SDL_GetError());
        return 1;
    }
    {
        float sc = SDL_GetWindowDisplayScale(window);
        if (!(sc > 0.5f && sc < 4.0f)) sc = 1.0f;
        g_ui_scale = std::round(sc * 100.0f) / 100.0f;

        const SDL_DisplayID display = SDL_GetDisplayForWindow(window);
        SDL_Rect db {};
        SDL_GetDisplayBounds(display, &db);
        int pw = static_cast<int>(std::lround(logical_w * g_ui_scale));
        int ph = static_cast<int>(std::lround(logical_h * g_ui_scale));
        if (db.w > 0 && db.h > 0) {
            pw = std::min(pw, db.w - 40);
            ph = std::min(ph, db.h - 40);
        }
        SDL_SetWindowSize(window, pw, ph);
        SDL_Rect ub {};
        if (SDL_GetDisplayUsableBounds(display, &ub)) {
            int px = ub.x + (ub.w - pw) / 2;
            int py = ub.y + (ub.h - ph) / 2;
#ifdef _WIN32
            HWND hwnd = static_cast<HWND>(SDL_GetPointerProperty(
                SDL_GetWindowProperties(window), SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr));
            RECT wr {}, cr {};
            POINT org {0, 0};
            if (hwnd && GetWindowRect(hwnd, &wr) && GetClientRect(hwnd, &cr) &&
                ClientToScreen(hwnd, &org)) {
                // SDL_SetWindowPosition 定位的是客户区，补偿标题栏和边框让整个窗口居中。
                const int off_x = org.x - wr.left;
                const int off_y = org.y - wr.top;
                px = ub.x + (ub.w - (wr.right - wr.left)) / 2 + off_x;
                py = ub.y + (ub.h - (wr.bottom - wr.top)) / 2 + off_y;
            }
#endif
            SDL_SetWindowPosition(window, px, py);
        }
    }
    SDL_SetWindowMinimumSize(window, static_cast<int>(std::lround(1000 * g_ui_scale)),
                             static_cast<int>(std::lround(640 * g_ui_scale)));

    g_window = window;

    SDL_Renderer* renderer = SDL_CreateRenderer(window, nullptr);
    if (!renderer) {
        std::fprintf(stderr, "SDL_CreateRenderer: %s\n", SDL_GetError());
        return 1;
    }
    SDL_SetRenderVSync(renderer, 1);

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;

    ImGui_ImplSDL3_InitForSDLRenderer(window, renderer);
    ImGui_ImplSDLRenderer3_Init(renderer);

    // 加载字体：优先微软雅黑，其次其它常见字体；字号按显示缩放放大。
    // 常用简体字表漏了个别界面用字（如“屏”），用 Builder 补上。
    ImFontGlyphRangesBuilder glyph_builder;
    glyph_builder.AddRanges(io.Fonts->GetGlyphRangesChineseSimplifiedCommon());
    glyph_builder.AddText("屏…—–统计趋势活跃排行明细加载更多仅输入输出占比分位延迟分布表现筛选导出刷新服务商成功率首字用量总览暂无数据全部成功失败按小时天模型调用历史记录查看该时段加载中已连接离线暂停继续胶囊");
    static ImVector<ImWchar> zh_ranges;
    glyph_builder.BuildRanges(&zh_ranges);
    const ImWchar* zh = zh_ranges.Data;
    auto add_font = [&](float px) -> ImFont* {
        static const char* kCandidates[] = {"msyh.ttc", "msyh.ttf", "simhei.ttf", "segoeui.ttf"};
        for (const char* name : kCandidates) {
            const std::string path = std::string("C:/Windows/Fonts/") + name;
            std::error_code ec;
            if (!std::filesystem::exists(path, ec)) continue;
            if (ImFont* f = io.Fonts->AddFontFromFileTTF(path.c_str(), px, nullptr, zh))
                return f;
        }
        return nullptr;
    };
    g_font_body  = add_font(15.0f * g_ui_scale);
    g_font_small = add_font(12.5f * g_ui_scale);
    g_font_sec   = add_font(19.0f * g_ui_scale);
    g_font_title = add_font(24.0f * g_ui_scale);
    if (!g_font_body)  g_font_body  = io.Fonts->AddFontDefault();
    if (!g_font_small) g_font_small = g_font_body;
    if (!g_font_sec)   g_font_sec   = g_font_body;
    if (!g_font_title) g_font_title = g_font_body;
    io.Fonts->Build();

    ApplyTheme();

    curl_global_init(CURL_GLOBAL_DEFAULT);
    g_port.store(port);
    { std::lock_guard<std::mutex> lk(g_token_mu); g_token = token; }
    std::thread poller(PollThread);

    bool   running  = true;
    int    no_core_ticks = 0;   // 连续没连上核心的帧数
    SDL_Event evt;
    while (running) {
        while (SDL_PollEvent(&evt)) {
            if (evt.type == SDL_EVENT_QUIT) running = false;
            ImGui_ImplSDL3_ProcessEvent(&evt);
        }

        // 打开就能用：核心没连上时，等两秒还没起来就自动拉起同目录的核心。
        if (g_autostart && !g_autostart_done && !IsConnected()) {
            if (++no_core_ticks > 120) {
                g_autostart_done = true;
#ifdef _WIN32
                const std::string exe = FindCoreExe();
                if (!exe.empty()) {
                    std::string err;
                    if (StartCore(exe, g_port.load(), err)) {
                        no_core_ticks = 0;   // 起来可能要一会儿，再等一轮
                        g_autostart_done = false;
                    }
                }
#endif
            }
        } else if (IsConnected()) {
            no_core_ticks = 0;
        }

        ImGui_ImplSDLRenderer3_NewFrame();
        ImGui_ImplSDL3_NewFrame();
        ImGui::NewFrame();

        RenderUI(running);

        ImGui::Render();
        const ImVec4 bg = ImGui::GetStyleColorVec4(ImGuiCol_WindowBg);
        SDL_SetRenderDrawColor(renderer,
                               static_cast<Uint8>(bg.x * 255.0f + 0.5f),
                               static_cast<Uint8>(bg.y * 255.0f + 0.5f),
                               static_cast<Uint8>(bg.z * 255.0f + 0.5f), 255);
        SDL_RenderClear(renderer);
        ImGui_ImplSDLRenderer3_RenderDrawData(ImGui::GetDrawData(), renderer);
        SDL_RenderPresent(renderer);
    }

    g_poll_stop.store(true);
    g_test_cancel.store(true);          // 退出前把没跑完的测试请求掐掉
    if (g_test_thread.joinable()) g_test_thread.join();
    poller.join();
    curl_global_cleanup();

    SaveSettings();
#ifdef _WIN32
    if (g_core_process) {
        // 由界面拉起的核心，界面退出时一并收掉，避免留下孤儿进程。
        TerminateProcess((HANDLE)g_core_process, 0);
        CloseHandle((HANDLE)g_core_process);
        g_core_process = nullptr;
    }
#endif

    ImGui_ImplSDLRenderer3_Shutdown();
    ImGui_ImplSDL3_Shutdown();
    ImGui::DestroyContext();

    SDL_DestroyRenderer(renderer);
    SDL_DestroyWindow(window);
    SDL_Quit();
    return 0;
}
