// SimpleLLMAPI 控制台 — SDL3 + Dear ImGui
//
// 独立监控面板：每 700 ms 轮询核心的 /api/stats?format=tsv，
// 展示上游状态表、最近请求列表、首字延迟柱状图。

#include <imgui.h>
#include <imgui_impl_sdl3.h>
#include <imgui_impl_sdlrenderer3.h>

#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>   // Windows 下由 SDL 提供 WinMain 入口并解析命令行

#include <curl/curl.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

// ---------------------------------------------------------------------------
// 暗色主题
// ---------------------------------------------------------------------------
namespace {

// UI 全局状态：主题切换、SDL 窗口句柄。
bool        g_light_theme = false;
SDL_Window* g_window       = nullptr;

// 用户设置（端口、token、主题、窗口尺寸），启动时读、退出时写。
struct UiSettings {
    int         port   = 8787;
    std::string token;
    bool        light  = false;
    int         width  = 1200;
    int         height = 780;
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
    out << "port=" << g_settings.port << "\n";
    out << "token=" << g_settings.token << "\n";
    out << "light=" << (g_light_theme ? 1 : 0) << "\n";
    out << "width=" << w << "\n";
    out << "height=" << h << "\n";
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

/// 亮色主题：窗口/表格/文本三层配色，够清楚又不刺眼。
void ApplyLightTheme() {
    ImVec4* c = ImGui::GetStyle().Colors;
    c[ImGuiCol_WindowBg]             = ImVec4(0.94f, 0.95f, 0.96f, 1.00f);
    c[ImGuiCol_ChildBg]              = ImVec4(1.00f, 1.00f, 1.00f, 1.00f);
    c[ImGuiCol_PopupBg]              = ImVec4(1.00f, 1.00f, 1.00f, 0.98f);
    c[ImGuiCol_Border]               = ImVec4(0.75f, 0.77f, 0.80f, 0.60f);
    c[ImGuiCol_FrameBg]              = ImVec4(0.90f, 0.91f, 0.93f, 1.00f);
    c[ImGuiCol_FrameBgHovered]       = ImVec4(0.84f, 0.87f, 0.92f, 1.00f);
    c[ImGuiCol_FrameBgActive]        = ImVec4(0.78f, 0.82f, 0.88f, 1.00f);
    c[ImGuiCol_TitleBg]              = ImVec4(0.88f, 0.89f, 0.92f, 1.00f);
    c[ImGuiCol_TitleBgActive]        = ImVec4(0.84f, 0.87f, 0.92f, 1.00f);
    c[ImGuiCol_MenuBarBg]            = ImVec4(0.90f, 0.91f, 0.94f, 1.00f);
    c[ImGuiCol_ScrollbarBg]          = ImVec4(0.92f, 0.93f, 0.95f, 1.00f);
    c[ImGuiCol_ScrollbarGrab]        = ImVec4(0.70f, 0.72f, 0.76f, 1.00f);
    c[ImGuiCol_ScrollbarGrabHovered] = ImVec4(0.58f, 0.61f, 0.66f, 1.00f);
    c[ImGuiCol_ScrollbarGrabActive]  = ImVec4(0.46f, 0.49f, 0.55f, 1.00f);
    c[ImGuiCol_Button]               = ImVec4(0.85f, 0.88f, 0.93f, 1.00f);
    c[ImGuiCol_ButtonHovered]        = ImVec4(0.78f, 0.83f, 0.90f, 1.00f);
    c[ImGuiCol_ButtonActive]         = ImVec4(0.70f, 0.76f, 0.86f, 1.00f);
    c[ImGuiCol_Header]               = ImVec4(0.85f, 0.88f, 0.93f, 1.00f);
    c[ImGuiCol_HeaderHovered]        = ImVec4(0.78f, 0.83f, 0.90f, 1.00f);
    c[ImGuiCol_HeaderActive]         = ImVec4(0.70f, 0.76f, 0.86f, 1.00f);
    c[ImGuiCol_Text]                 = ImVec4(0.13f, 0.14f, 0.16f, 1.00f);
    c[ImGuiCol_TextDisabled]         = ImVec4(0.50f, 0.52f, 0.56f, 1.00f);
    c[ImGuiCol_TableHeaderBg]        = ImVec4(0.88f, 0.89f, 0.92f, 1.00f);
    c[ImGuiCol_TableBorderStrong]    = ImVec4(0.78f, 0.80f, 0.84f, 1.00f);
    c[ImGuiCol_TableBorderLight]     = ImVec4(0.88f, 0.89f, 0.92f, 1.00f);
    c[ImGuiCol_TableRowBg]           = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_TableRowBgAlt]        = ImVec4(0, 0, 0, 0.02f);
}

void ApplyTheme() {
    if (g_light_theme) {
        ApplyLightTheme();
        return;
    }
    ImGuiStyle& s      = ImGui::GetStyle();
    s.WindowRounding   = 8.0f;
    s.FrameRounding    = 4.0f;
    s.GrabRounding     = 4.0f;
    s.TabRounding      = 4.0f;
    s.ScrollbarRounding = 6.0f;
    s.WindowPadding    = ImVec2(12, 12);
    s.FramePadding     = ImVec2(8, 4);
    s.ItemSpacing      = ImVec2(8, 6);
    s.ScrollbarSize    = 14.0f;

    ImVec4* c = s.Colors;
    c[ImGuiCol_WindowBg]             = ImVec4(0.094f, 0.102f, 0.125f, 1.00f);
    c[ImGuiCol_ChildBg]              = ImVec4(0.110f, 0.118f, 0.140f, 1.00f);
    c[ImGuiCol_PopupBg]              = ImVec4(0.120f, 0.128f, 0.150f, 0.95f);
    c[ImGuiCol_Border]               = ImVec4(0.200f, 0.210f, 0.240f, 0.50f);
    c[ImGuiCol_FrameBg]              = ImVec4(0.140f, 0.150f, 0.180f, 1.00f);
    c[ImGuiCol_FrameBgHovered]       = ImVec4(0.180f, 0.190f, 0.220f, 1.00f);
    c[ImGuiCol_FrameBgActive]        = ImVec4(0.200f, 0.210f, 0.250f, 1.00f);
    c[ImGuiCol_TitleBg]              = ImVec4(0.094f, 0.102f, 0.125f, 1.00f);
    c[ImGuiCol_TitleBgActive]        = ImVec4(0.094f, 0.102f, 0.125f, 1.00f);
    c[ImGuiCol_MenuBarBg]            = ImVec4(0.110f, 0.118f, 0.140f, 1.00f);
    c[ImGuiCol_ScrollbarBg]          = ImVec4(0.094f, 0.102f, 0.125f, 0.50f);
    c[ImGuiCol_ScrollbarGrab]        = ImVec4(0.300f, 0.310f, 0.350f, 1.00f);
    c[ImGuiCol_ScrollbarGrabHovered] = ImVec4(0.400f, 0.410f, 0.450f, 1.00f);
    c[ImGuiCol_ScrollbarGrabActive]  = ImVec4(0.500f, 0.510f, 0.550f, 1.00f);
    c[ImGuiCol_Button]               = ImVec4(0.180f, 0.190f, 0.230f, 1.00f);
    c[ImGuiCol_ButtonHovered]        = ImVec4(0.260f, 0.280f, 0.350f, 1.00f);
    c[ImGuiCol_ButtonActive]         = ImVec4(0.300f, 0.320f, 0.400f, 1.00f);
    c[ImGuiCol_Header]               = ImVec4(0.180f, 0.190f, 0.230f, 1.00f);
    c[ImGuiCol_HeaderHovered]        = ImVec4(0.260f, 0.280f, 0.350f, 1.00f);
    c[ImGuiCol_HeaderActive]         = ImVec4(0.300f, 0.320f, 0.400f, 1.00f);
    c[ImGuiCol_Text]                 = ImVec4(0.920f, 0.930f, 0.950f, 1.00f);
    c[ImGuiCol_TextDisabled]         = ImVec4(0.420f, 0.430f, 0.470f, 1.00f);
    c[ImGuiCol_TableHeaderBg]        = ImVec4(0.160f, 0.170f, 0.210f, 1.00f);
    c[ImGuiCol_TableBorderStrong]    = ImVec4(0.200f, 0.210f, 0.250f, 1.00f);
    c[ImGuiCol_TableBorderLight]     = ImVec4(0.160f, 0.170f, 0.200f, 1.00f);
    c[ImGuiCol_TableRowBg]           = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_TableRowBgAlt]        = ImVec4(1, 1, 1, 0.03f);
}

// ---------------------------------------------------------------------------
// HTTP 后台轮询（libcurl）
// ---------------------------------------------------------------------------
struct Meta {
    std::string version = "?";
    long        uptime_s = 0;
    long        port     = 0;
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

/// 调用历史里按天的一行。
struct HistDay {
    std::string date;
    long        requests = 0;
    long        ok       = 0;
    long        fail     = 0;
    long        tokens   = 0;
};

/// 调用历史里按上游 / 按模型的汇总行。
struct HistGroup {
    std::string name;
    long        requests = 0;
    long        ok       = 0;
    long        fail     = 0;
    long        tokens   = 0;
    long        avg_ttfb = 0;
};

/// 调用历史总量。
struct HistTotal {
    long        days     = 0;
    long        requests = 0;
    long        ok       = 0;
    long        fail     = 0;
    long        tokens   = 0;
};

struct Snapshot {
    Meta                  meta;
    std::vector<ProvRow>  provs;
    std::vector<RecRow>   recs;
    std::vector<ModelRow> models;
    HistTotal             hist_total;
    std::vector<HistDay>  hist_daily;
    std::vector<HistGroup> hist_provs;
    std::vector<HistGroup> hist_models;
    bool                  connected  = false;
    bool                  hist_ok    = false;
    std::string           error;
    long long             updated_at = 0;
};

std::mutex              g_snap_mu;
Snapshot                g_snapshot;
std::atomic<bool>       g_poll_stop{false};

// parse_stats / parse_history 的定义在文件后部，这里先声明，供轮询线程使用。
void parse_stats(const std::string& body, Snapshot& snap);
void parse_history(const std::string& body, HistTotal& total,
                   std::vector<HistDay>& daily, std::vector<HistGroup>& provs,
                   std::vector<HistGroup>& models);

// 轮询开关：暂停时保留上一帧数据，force 用于 F5 立刻重取。
std::atomic<bool>       g_pause{false};
std::atomic<bool>       g_force_refresh{false};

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

void PollThread(int port, const std::string& token) {
    CURL* curl = curl_easy_init();
    if (!curl) return;

    const std::string base = "http://127.0.0.1:" + std::to_string(port);

    while (!g_poll_stop.load()) {
        if (!g_pause.load()) {
            long        code = 0;
            std::string body;

            Snapshot snap;
            if (Fetch(curl, base + "/api/stats?format=tsv", token, code, body) && code == 200) {
                parse_stats(body, snap);
                snap.connected = true;
                snap.updated_at = (long long)std::time(nullptr);
            } else if (code == 401) {
                snap.error = "需要 token · 启动时加 --token <与核心一致的 token>";
            } else {
                snap.error = "核心未连接 · 请先启动 SimpleLLMAPI";
            }

            // 历史接口要状态库开着才有数据；没有也不影响实时面板。
            long        hcode = 0;
            std::string hbody;
            if (snap.connected &&
                Fetch(curl, base + "/api/history?days=7&format=tsv", token, hcode, hbody) &&
                hcode == 200) {
                parse_history(hbody, snap.hist_total, snap.hist_daily, snap.hist_provs,
                              snap.hist_models);
                snap.hist_ok = true;
            }

            {
                std::lock_guard<std::mutex> lock(g_snap_mu);
                g_snapshot = std::move(snap);
            }
        }
        g_force_refresh.store(false);

        for (int i = 0; i < 14 && !g_poll_stop.load(); ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }

    curl_easy_cleanup(curl);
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

void parse_history(const std::string& body, HistTotal& total,
                   std::vector<HistDay>& daily, std::vector<HistGroup>& provs,
                   std::vector<HistGroup>& models) {
    std::istringstream in(body);
    std::string line;
    int section = 0;

    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty()) continue;
        if (line[0] == '#') {
            if (line == "#total") section = 1;
            else if (line == "#daily") section = 2;
            else if (line == "#providers") section = 3;
            else if (line == "#models") section = 4;
            else section = 0;
            continue;
        }

        auto f = SplitTabs(line);

        if (section == 1 && f.size() >= 2) {
            if      (f[0] == "days")     total.days     = ToLong(f[1]);
            else if (f[0] == "requests") total.requests = ToLong(f[1]);
            else if (f[0] == "ok")       total.ok       = ToLong(f[1]);
            else if (f[0] == "fail")     total.fail     = ToLong(f[1]);
            else if (f[0] == "tokens")   total.tokens   = ToLong(f[1]);
            continue;
        }

        if (section == 2 && f.size() >= 5) {
            if (f[0] == "date") continue;
            HistDay d;
            d.date     = f[0];
            d.requests = ToLong(f[1]);
            d.ok       = ToLong(f[2]);
            d.fail     = ToLong(f[3]);
            d.tokens   = ToLong(f[4]);
            daily.push_back(std::move(d));
        }

        if (section == 3 && f.size() >= 6) {
            if (f[0] == "provider") continue;
            HistGroup g;
            g.name     = f[0];
            g.requests = ToLong(f[1]);
            g.ok       = ToLong(f[2]);
            g.fail     = ToLong(f[3]);
            g.tokens   = ToLong(f[4]);
            g.avg_ttfb = ToLong(f[5]);
            provs.push_back(std::move(g));
        }

        if (section == 4 && f.size() >= 6) {
            if (f[0] == "model") continue;
            HistGroup g;
            g.name     = f[0];
            g.requests = ToLong(f[1]);
            g.ok       = ToLong(f[2]);
            g.fail     = ToLong(f[3]);
            g.tokens   = ToLong(f[4]);
            g.avg_ttfb = ToLong(f[5]);
            models.push_back(std::move(g));
        }
    }
}

// ---------------------------------------------------------------------------
// UI 渲染
// ---------------------------------------------------------------------------
// ---------------------------------------------------------------------------

// UI 渲染

// ---------------------------------------------------------------------------

/// 一张统计卡片：大号数值 + 名称 + 补充说明。

void StatCard(const char* id, float width, const std::string& value,
              const std::string& label, const std::string& hint, ImVec4 color) {
    ImGui::BeginChild(id, ImVec2(width, 92), ImGuiChildFlags_Borders);
    ImGui::TextColored(color, "%s", value.c_str());
    ImGui::TextColored(ImVec4(0.58f, 0.60f, 0.66f, 1.0f), "%s", label.c_str());
    if (!hint.empty())
        ImGui::TextColored(ImVec4(0.42f, 0.44f, 0.49f, 1.0f), "%s", hint.c_str());
    ImGui::EndChild();
}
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

void RenderUI(int port, ImFont* title_font, bool& running) {
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(vp->WorkPos);
    ImGui::SetNextWindowSize(vp->WorkSize);
    ImGuiWindowFlags wf = ImGuiWindowFlags_NoMove
                        | ImGuiWindowFlags_NoCollapse
                        | ImGuiWindowFlags_NoBringToFrontOnFocus;
    ImGui::Begin("SimpleLLMAPI 控制台", nullptr, wf);
    Snapshot snap = GetSnapshot();
    const std::string endpoint = "http://127.0.0.1:" + std::to_string(port) + "/v1";
    // ── 快捷键 ──
    ImGuiIO& io = ImGui::GetIO();
    if (io.KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_C, false))
        ImGui::SetClipboardText(endpoint.c_str());
    if (io.KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_Q, false)) running = false;
    if (io.KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_W, false)) ToggleFullscreen();
    if (ImGui::IsKeyPressed(ImGuiKey_F5, false)) g_force_refresh.store(true);
    if (ImGui::IsKeyPressed(ImGuiKey_Space, false)) g_pause = !g_pause;
    // ── 顶部信息条 ──
    {
        ImGui::PushFont(title_font);
        ImGui::TextUnformatted("SimpleLLMAPI");
        ImGui::PopFont();
        ImGui::SameLine(0, 16);
        if (snap.connected) {
            ImGui::TextColored(ImVec4(0.46f, 0.75f, 0.47f, 1.0f), "● 已连接");
            ImGui::SameLine();
            ImGui::TextColored(ImVec4(0.55f, 0.58f, 0.64f, 1.0f),
                               "v%s · 端口 %ld · 更新于 %s",
                               snap.meta.version.c_str(), snap.meta.port,
                               ClockText(snap.updated_at).c_str());
        } else {
            ImGui::TextColored(ImVec4(0.86f, 0.36f, 0.36f, 1.0f), "● 未连接");
            ImGui::SameLine();
            ImGui::TextColored(ImVec4(0.86f, 0.45f, 0.45f, 1.0f), "%s",
                               snap.error.empty() ? "等待核心启动" : snap.error.c_str());
        }
        ImGui::SameLine(0, 18);
        if (ImGui::SmallButton("复制地址")) ImGui::SetClipboardText(endpoint.c_str());
        ImGui::SameLine();
        if (ImGui::SmallButton(g_pause.load() ? "继续刷新" : "暂停刷新")) g_pause = !g_pause;
        ImGui::SameLine();
        if (ImGui::SmallButton("刷新")) g_force_refresh.store(true);
        ImGui::SameLine();
        if (ImGui::SmallButton(g_light_theme ? "暗色" : "亮色")) {
            g_light_theme = !g_light_theme;
            ApplyTheme();
        }
        ImGui::SameLine();
        if (ImGui::SmallButton("最大化")) ToggleFullscreen();
        ImGui::SameLine();
        ImGui::TextColored(ImVec4(0.40f, 0.42f, 0.47f, 1.0f),
                           "Ctrl+C 复制 · 空格 暂停 · F5 刷新 · Ctrl+W 全屏 · Ctrl+Q 退出");
    }
    // ── 告警条：冷却 / 停用 / 全失败的上游一眼可见 ──
    {
        int cooling = 0, disabled = 0, broken = 0;
        for (const auto& p : snap.provs) {
            if (p.cooldown > 0) ++cooling;
            if (p.disabled > 0) ++disabled;
            if (p.ok == 0 && p.fail > 0) ++broken;
        }
        if (cooling || disabled || broken) {
            std::string msg;
            if (cooling)   msg += std::to_string(cooling) + " 家上游冷却中";
            if (disabled) { if (!msg.empty()) msg += " · "; msg += std::to_string(disabled) + " 家有密钥被停用"; }
            if (broken)   { if (!msg.empty()) msg += " · "; msg += std::to_string(broken) + " 家全部失败"; }
            ImGui::TextColored(ImVec4(0.95f, 0.72f, 0.35f, 1.0f), "⚠ %s", msg.c_str());
        }
    }
    ImGui::Separator();
    // ── 统计卡片 ──
    {
        const long long req  = snap.meta.requests;
        const long long ok   = snap.meta.ok;
        const double   rate = req > 0 ? static_cast<double>(ok) / static_cast<double>(req) * 100.0 : 0.0;
        int cooling = 0, disabled = 0, models = 0;
        for (const auto& p : snap.provs) {
            if (p.cooldown > 0) ++cooling;
            if (p.disabled > 0) ++disabled;
            models += p.models;
        }
        const ImVec4 kBlue(0.55f, 0.75f, 1.00f, 1.0f);
        const ImVec4 kGreen(0.46f, 0.78f, 0.52f, 1.0f);
        const ImVec4 kOrange(0.90f, 0.68f, 0.36f, 1.0f);
        const ImVec4 kRed(0.88f, 0.45f, 0.45f, 1.0f);
        char ratebuf[32];
        snprintf(ratebuf, sizeof(ratebuf), "%.1f%%", rate);
        // 五张卡片平铺一行：宽度必须显式给，0 宽会被排到窗口右侧看不见。
        const float cw = (ImGui::GetContentRegionAvail().x - 4 * 8.0f) / 5.0f;
        StatCard("##c1", cw, Human(req), "请求总数", "本次运行", kBlue);
        ImGui::SameLine();
        StatCard("##c2", cw, ratebuf, "成功率",
                 std::to_string(ok) + " 成功 / " + std::to_string(snap.meta.fail) + " 失败",
                 rate >= 99.0 ? kGreen : (rate >= 90.0 ? kOrange : kRed));
        ImGui::SameLine();
        StatCard("##c3", cw, Human(snap.meta.tokens), "Token 用量", "prompt + completion", kBlue);
        ImGui::SameLine();
        StatCard("##c4", cw, std::to_string(cooling), "冷却中的上游",
                 disabled > 0 ? std::to_string(disabled) + " 家有密钥被停用" : "无停用密钥",
                 cooling > 0 ? kOrange : kGreen);
        ImGui::SameLine();
        StatCard("##c5", cw, std::to_string(models), "可用模型",
                 std::to_string(snap.provs.size()) + " 家上游 · " +
                     std::to_string(snap.models.size()) + " 个有调用记录", kBlue);
    }
    ImGui::Separator();
    ImGui::Spacing();
    // ── 页签 ──
    if (ImGui::BeginTabBar("##tabs")) {
        if (ImGui::BeginTabItem("实时")) {
            const float avail  = ImGui::GetContentRegionAvail().x;
            const float left_w = avail * 0.56f - 6.0f;
            const float right_w = avail * 0.44f - 6.0f;
            ImGui::BeginChild("##live_left", ImVec2(left_w, 0), ImGuiChildFlags_Borders);
            ImGui::TextUnformatted("上游状态");
            ImGui::SameLine();
            ImGui::TextColored(ImVec4(0.42f, 0.44f, 0.49f, 1.0f), "双击上游名可复制 base_url");
            ImGui::Separator();
            if (snap.connected && !snap.provs.empty()) {
                ImGuiTableFlags tf = ImGuiTableFlags_Borders
                                   | ImGuiTableFlags_RowBg
                                   | ImGuiTableFlags_Resizable
                                   | ImGuiTableFlags_ScrollY;
                if (ImGui::BeginTable("##pt", 6, tf, ImVec2(0, ImGui::GetContentRegionAvail().y * 0.55f))) {
                    ImGui::TableSetupScrollFreeze(0, 1);
                    ImGui::TableSetupColumn("Provider",  ImGuiTableColumnFlags_WidthFixed, 100.0f);
                    ImGui::TableSetupColumn("状态",      ImGuiTableColumnFlags_WidthFixed,  90.0f);
                    ImGui::TableSetupColumn("模型/密钥", ImGuiTableColumnFlags_WidthFixed,  75.0f);
                    ImGui::TableSetupColumn("成功/失败", ImGuiTableColumnFlags_WidthFixed,  80.0f);
                    ImGui::TableSetupColumn("延迟",      ImGuiTableColumnFlags_WidthFixed,  65.0f);
                    ImGui::TableSetupColumn("配额 rpm/rpd/tpm", ImGuiTableColumnFlags_WidthStretch);
                    ImGui::TableHeadersRow();
                    for (size_t pi = 0; pi < snap.provs.size(); ++pi) {
                        const auto& p = snap.provs[pi];
                        std::string state;
                        if (p.disabled > 0)  state = "停用 " + std::to_string(p.disabled) + " 个密钥";
                        else if (p.cooldown > 0) state = "冷却 " + std::to_string(p.cooldown) + "s";
                        else state = "正常";
                        std::string quota = "不限";
                        if (p.rpm_limit > 0 || p.rpd_limit > 0 || p.tpm_limit > 0) {
                            auto fmt_q = [](long u, long l) -> std::string {
                                return l > 0 ? std::to_string(u) + "/" + std::to_string(l) : "-";
                            };
                            quota = fmt_q(p.rpm_used, p.rpm_limit) + " / "
                                  + fmt_q(p.rpd_used, p.rpd_limit) + " / "
                                  + fmt_q(p.tpm_used, p.tpm_limit);
                        }
                        ImGui::TableNextRow();
                        ImGui::TableSetColumnIndex(0);
                        ImGui::Selectable("##pn", false,
                            ImGuiSelectableFlags_SpanAllColumns | ImGuiSelectableFlags_AllowOverlap);
                        if (ImGui::IsItemHovered()) {
                            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.6f, 0.8f, 1.0f, 1.0f));
                        }
                        ImGui::TextUnformatted(p.name.c_str());
                        if (ImGui::IsItemHovered()) ImGui::PopStyleColor();
                        // 单击看详情，双击复制 base_url。
                        if (ImGui::IsItemClicked(ImGuiMouseButton_Left)) {
                            g_selected_prov = (int)pi;
                            g_detail_open   = true;
                        }
                        if (ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left) &&
                            ImGui::IsItemHovered()) {
                            ImGui::SetClipboardText(p.base.c_str());
                        }
                        ImGui::TableSetColumnIndex(1);
                        if (p.cooldown > 0 || p.disabled > 0)
                            ImGui::TextColored(ImVec4(0.86f, 0.55f, 0.36f, 1.0f), "%s", state.c_str());
                        else
                            ImGui::TextColored(ImVec4(0.46f, 0.75f, 0.47f, 1.0f), "%s", state.c_str());
                        ImGui::TableSetColumnIndex(2);
                        ImGui::Text("%d / %d", p.models, p.keys);
                        ImGui::TableSetColumnIndex(3);
                        ImGui::Text("%d / %d", p.ok, p.fail);
                        ImGui::TableSetColumnIndex(4);
                        if (p.latency > 0) ImGui::Text("%d ms", p.latency);
                        else ImGui::TextColored(ImVec4(0.42f, 0.43f, 0.47f, 1.0f), "-");
                        ImGui::TableSetColumnIndex(5);
                        ImGui::TextUnformatted(quota.c_str());
                    }
                    ImGui::EndTable();
                }
            } else {
                ImGui::TextColored(ImVec4(0.42f, 0.43f, 0.47f, 1.0f), "等待核心连接…");
            }
            ImGui::Separator();
            ImGui::TextUnformatted("模型实时指标");
            ImGui::Separator();
            if (snap.connected && !snap.models.empty()) {
                ImGuiTableFlags tf = ImGuiTableFlags_Borders
                                   | ImGuiTableFlags_RowBg
                                   | ImGuiTableFlags_ScrollY;
                if (ImGui::BeginTable("##mt", 4, tf, ImVec2(0, 0))) {
                    ImGui::TableSetupScrollFreeze(0, 1);
                    ImGui::TableSetupColumn("模型",   ImGuiTableColumnFlags_WidthStretch);
                    ImGui::TableSetupColumn("调用",   ImGuiTableColumnFlags_WidthFixed, 60.0f);
                    ImGui::TableSetupColumn("错误",   ImGuiTableColumnFlags_WidthFixed, 60.0f);
                    ImGui::TableSetupColumn("首字",   ImGuiTableColumnFlags_WidthFixed, 70.0f);
                    ImGui::TableHeadersRow();
                    for (const auto& m : snap.models) {
                        ImGui::TableNextRow();
                        ImGui::TableSetColumnIndex(0);
                        ImGui::TextUnformatted(m.model.c_str());
                        ImGui::TableSetColumnIndex(1);
                        ImGui::Text("%ld", m.count);
                        ImGui::TableSetColumnIndex(2);
                        if (m.err > 0)
                            ImGui::TextColored(ImVec4(0.86f, 0.36f, 0.36f, 1.0f), "%ld", m.err);
                        else
                            ImGui::Text("0");
                        ImGui::TableSetColumnIndex(3);
                        if (m.avg_ttfb > 0) ImGui::Text("%ld ms", m.avg_ttfb);
                        else ImGui::TextColored(ImVec4(0.42f, 0.43f, 0.47f, 1.0f), "-");
                    }
                    ImGui::EndTable();
                }
            } else {
                ImGui::TextColored(ImVec4(0.42f, 0.43f, 0.47f, 1.0f), "暂无模型调用记录");
            }
            ImGui::EndChild();
            ImGui::SameLine();
            ImGui::BeginChild("##live_right", ImVec2(right_w, 0), ImGuiChildFlags_Borders);
            ImGui::TextUnformatted("最近请求");
            ImGui::Separator();
            if (snap.connected && !snap.recs.empty()) {
                ImGuiTableFlags tf = ImGuiTableFlags_Borders
                                   | ImGuiTableFlags_RowBg
                                   | ImGuiTableFlags_Resizable
                                   | ImGuiTableFlags_ScrollY;
                if (ImGui::BeginTable("##rt", 4, tf)) {
                    ImGui::TableSetupScrollFreeze(0, 1);
                    ImGui::TableSetupColumn("时间",        ImGuiTableColumnFlags_WidthFixed,  70.0f);
                    ImGui::TableSetupColumn("上游 / 模型", ImGuiTableColumnFlags_WidthStretch);
                    ImGui::TableSetupColumn("状态",        ImGuiTableColumnFlags_WidthFixed,  70.0f);
                    ImGui::TableSetupColumn("首字",        ImGuiTableColumnFlags_WidthFixed,  60.0f);
                    ImGui::TableHeadersRow();
                    for (const auto& r : snap.recs) {
                        ImGui::TableNextRow();
                        ImGui::TableSetColumnIndex(0);
                        ImGui::TextUnformatted(ClockText(r.ts).c_str());
                        ImGui::TableSetColumnIndex(1);
                        ImGui::Text("%s · %s", r.provider.c_str(), r.model.c_str());
                        ImGui::TableSetColumnIndex(2);
                        if (r.ok)
                            ImGui::TextColored(ImVec4(0.46f, 0.75f, 0.47f, 1.0f), "%d", r.status);
                        else
                            ImGui::TextColored(ImVec4(0.86f, 0.36f, 0.36f, 1.0f), "%d 失败", r.status);
                        ImGui::TableSetColumnIndex(3);
                        ImGui::Text("%ld", r.ttfb);
                    }
                    ImGui::EndTable();
                }
            } else {
                ImGui::TextColored(ImVec4(0.42f, 0.43f, 0.47f, 1.0f), "暂无请求");
            }
            ImGui::EndChild();
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("历史")) {
            if (!snap.hist_ok) {
                ImGui::TextColored(ImVec4(0.86f, 0.55f, 0.36f, 1.0f),
                                   "历史不可用：核心需开启状态库（state_db 不为 off）且至少有一条调用记录");
            } else {
                const HistTotal& t = snap.hist_total;
                ImGui::Text("近 %ld 天 · 请求 %s · 成功 %s · 失败 %s · token %s",
                            t.days, Human(t.requests).c_str(), Human(t.ok).c_str(),
                            Human(t.fail).c_str(), Human(t.tokens).c_str());
                ImGui::Separator();
                const float w = ImGui::GetContentRegionAvail().x;
                const float c1 = w / 3.0f - 8.0f;
                const float c2 = w / 3.0f - 8.0f;
                const float c3 = w / 3.0f;
                ImGui::BeginChild("##h_day", ImVec2(c1, 0), ImGuiChildFlags_Borders);
                ImGui::TextUnformatted("按天");
                ImGui::Separator();
                if (ImGui::BeginTable("##hd", 5,
                        ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY)) {
                    ImGui::TableSetupScrollFreeze(0, 1);
                    ImGui::TableSetupColumn("日期",   ImGuiTableColumnFlags_WidthStretch);
                    ImGui::TableSetupColumn("请求",   ImGuiTableColumnFlags_WidthFixed, 50.0f);
                    ImGui::TableSetupColumn("成功",   ImGuiTableColumnFlags_WidthFixed, 50.0f);
                    ImGui::TableSetupColumn("失败",   ImGuiTableColumnFlags_WidthFixed, 50.0f);
                    ImGui::TableSetupColumn("Token", ImGuiTableColumnFlags_WidthFixed, 70.0f);
                    ImGui::TableHeadersRow();
                    for (const auto& d : snap.hist_daily) {
                        ImGui::TableNextRow();
                        ImGui::TableSetColumnIndex(0);
                        ImGui::TextUnformatted(d.date.c_str());
                        ImGui::TableSetColumnIndex(1);
                        ImGui::Text("%ld", d.requests);
                        ImGui::TableSetColumnIndex(2);
                        ImGui::Text("%ld", d.ok);
                        ImGui::TableSetColumnIndex(3);
                        if (d.fail > 0) ImGui::TextColored(ImVec4(0.86f, 0.36f, 0.36f, 1.0f), "%ld", d.fail);
                        else ImGui::Text("0");
                        ImGui::TableSetColumnIndex(4);
                        ImGui::Text("%ld", d.tokens);
                    }
                    ImGui::EndTable();
                }
                ImGui::EndChild();
                ImGui::SameLine();
                ImGui::BeginChild("##h_prov", ImVec2(c2, 0), ImGuiChildFlags_Borders);
                ImGui::TextUnformatted("按上游");
                ImGui::Separator();
                if (ImGui::BeginTable("##hp", 6,
                        ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY)) {
                    ImGui::TableSetupScrollFreeze(0, 1);
                    ImGui::TableSetupColumn("上游",   ImGuiTableColumnFlags_WidthStretch);
                    ImGui::TableSetupColumn("请求",   ImGuiTableColumnFlags_WidthFixed, 50.0f);
                    ImGui::TableSetupColumn("成功",   ImGuiTableColumnFlags_WidthFixed, 50.0f);
                    ImGui::TableSetupColumn("失败",   ImGuiTableColumnFlags_WidthFixed, 50.0f);
                    ImGui::TableSetupColumn("Token", ImGuiTableColumnFlags_WidthFixed, 70.0f);
                    ImGui::TableSetupColumn("首字",   ImGuiTableColumnFlags_WidthFixed, 60.0f);
                    ImGui::TableHeadersRow();
                    for (const auto& g : snap.hist_provs) {
                        ImGui::TableNextRow();
                        ImGui::TableSetColumnIndex(0);
                        ImGui::TextUnformatted(g.name.c_str());
                        ImGui::TableSetColumnIndex(1);
                        ImGui::Text("%ld", g.requests);
                        ImGui::TableSetColumnIndex(2);
                        ImGui::Text("%ld", g.ok);
                        ImGui::TableSetColumnIndex(3);
                        if (g.fail > 0) ImGui::TextColored(ImVec4(0.86f, 0.36f, 0.36f, 1.0f), "%ld", g.fail);
                        else ImGui::Text("0");
                        ImGui::TableSetColumnIndex(4);
                        ImGui::Text("%ld", g.tokens);
                        ImGui::TableSetColumnIndex(5);
                        if (g.avg_ttfb > 0) ImGui::Text("%ld ms", g.avg_ttfb);
                        else ImGui::Text("-");
                    }
                    ImGui::EndTable();
                }
                ImGui::EndChild();
                ImGui::SameLine();
                ImGui::BeginChild("##h_model", ImVec2(c3, 0), ImGuiChildFlags_Borders);
                ImGui::TextUnformatted("按模型");
                ImGui::Separator();
                if (ImGui::BeginTable("##hm", 6,
                        ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY)) {
                    ImGui::TableSetupScrollFreeze(0, 1);
                    ImGui::TableSetupColumn("模型",   ImGuiTableColumnFlags_WidthStretch);
                    ImGui::TableSetupColumn("请求",   ImGuiTableColumnFlags_WidthFixed, 50.0f);
                    ImGui::TableSetupColumn("成功",   ImGuiTableColumnFlags_WidthFixed, 50.0f);
                    ImGui::TableSetupColumn("失败",   ImGuiTableColumnFlags_WidthFixed, 50.0f);
                    ImGui::TableSetupColumn("Token", ImGuiTableColumnFlags_WidthFixed, 70.0f);
                    ImGui::TableSetupColumn("首字",   ImGuiTableColumnFlags_WidthFixed, 60.0f);
                    ImGui::TableHeadersRow();
                    for (const auto& g : snap.hist_models) {
                        ImGui::TableNextRow();
                        ImGui::TableSetColumnIndex(0);
                        ImGui::TextUnformatted(g.name.c_str());
                        ImGui::TableSetColumnIndex(1);
                        ImGui::Text("%ld", g.requests);
                        ImGui::TableSetColumnIndex(2);
                        ImGui::Text("%ld", g.ok);
                        ImGui::TableSetColumnIndex(3);
                        if (g.fail > 0) ImGui::TextColored(ImVec4(0.86f, 0.36f, 0.36f, 1.0f), "%ld", g.fail);
                        else ImGui::Text("0");
                        ImGui::TableSetColumnIndex(4);
                        ImGui::Text("%ld", g.tokens);
                        ImGui::TableSetColumnIndex(5);
                        if (g.avg_ttfb > 0) ImGui::Text("%ld ms", g.avg_ttfb);
                        else ImGui::Text("-");
                    }
                    ImGui::EndTable();
                }
                ImGui::EndChild();
            }
            ImGui::EndTabItem();
        }
        ImGui::EndTabBar();
    }
    ImGui::Spacing();
    // ── 底部：延迟柱状图 ──
    {
        ImGui::BeginChild("##graph", ImVec2(0, 150), ImGuiChildFlags_Borders,
                           ImGuiWindowFlags_None);
        ImGui::TextUnformatted("最近上游尝试的首字延迟（ms）");
        ImGui::Spacing();
        if (snap.recs.empty()) {
            ImGui::TextColored(ImVec4(0.42f, 0.43f, 0.47f, 1.0f),
                               "暂无请求 · 等待第一个 chat/completions");
        } else {
            ImDrawList* dl = ImGui::GetWindowDrawList();
            ImVec2 pmin = ImGui::GetCursorScreenPos();
            float cw = ImGui::GetContentRegionAvail().x;
            float ch = ImGui::GetContentRegionAvail().y - 18.0f;
            long peak = 200;
            for (const auto& r : snap.recs)
                peak = std::max(peak, r.ttfb);
            int count = (int)snap.recs.size();
            int slot  = std::max(3, (int)cw / std::max(1, count));
            int bar_w = std::max(2, slot - 2);
            float bot = pmin.y + ch;
            for (int i = 0; i < count; ++i) {
                float bh = std::max(2.0f, ch * (snap.recs[i].ttfb / (float)peak));
                float x  = pmin.x + i * slot;
                ImU32 col = snap.recs[i].ok
                    ? IM_COL32(74, 190, 120, 255)
                    : IM_COL32(220, 92, 92, 255);
                dl->AddRectFilled(
                    ImVec2(x, bot - bh),
                    ImVec2(x + bar_w, bot),
                    col, 2.0f);
            }
            ImGui::Dummy(ImVec2(cw, ch));
            ImGui::TextColored(ImVec4(0.43f, 0.45f, 0.49f, 1.0f),
                               "峰值 %ld ms", peak);
        }
        ImGui::EndChild();
    }
    // ── 上游详情弹窗 ──
    if (g_detail_open) {
        if (g_selected_prov < 0) {
            g_detail_open = false;
        } else if (g_selected_prov < (int)snap.provs.size()) {
            // 只在点击的那一帧调用一次，弹窗才能正常关闭/ESC 退出。
            ImGui::OpenPopup("上游详情");
            g_detail_open = false;
        }
        // 上游列表还没拉到就先挂着，等数据到了再弹。
    }
    if (ImGui::BeginPopupModal("上游详情", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        if (g_selected_prov >= 0 && g_selected_prov < (int)snap.provs.size()) {
            const ProvRow& p = snap.provs[g_selected_prov];
            ImGui::TextUnformatted(p.name.c_str());
            ImGui::Separator();
            ImGui::Text("地址：%s", p.base.c_str());
            ImGui::Text("模型 %d · 密钥 %d", p.models, p.keys);
            ImGui::Text("成功 %d · 失败 %d · 延迟 %d ms", p.ok, p.fail, p.latency);
            ImGui::Text("配额 rpm %d/%d · rpd %d/%d · tpm %d/%d",
                        p.rpm_used, p.rpm_limit, p.rpd_used, p.rpd_limit,
                        p.tpm_used, p.tpm_limit);
            ImGui::Text("冷却 %d s · 停用密钥 %d", p.cooldown, p.disabled);
            ImGui::Separator();
            if (ImGui::Button("复制地址")) ImGui::SetClipboardText(p.base.c_str());
            ImGui::SameLine();
            if (ImGui::Button("关闭")) {
                g_selected_prov = -1;
                ImGui::CloseCurrentPopup();
            }
        }
        ImGui::EndPopup();
    }
    ImGui::End();
}
} // anonymous namespace

// ---------------------------------------------------------------------------
// 入口
// ---------------------------------------------------------------------------
int main(int argc, char* argv[]) {
    LoadSettings();
    g_light_theme = g_settings.light;

    int         port  = g_settings.port;
    std::string token = g_settings.token;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--port") == 0 && i + 1 < argc) {
            port = std::atoi(argv[++i]);
        } else if (std::strcmp(argv[i], "--token") == 0 && i + 1 < argc) {
            token = argv[++i];
        } else if (std::strcmp(argv[i], "--light") == 0) {
            g_light_theme = true;   // 启动就用亮色主题
        } else if (std::strcmp(argv[i], "--no-autostart") == 0) {
            g_autostart = false;    // 不自动拉起核心
        }
    }
    g_settings.port  = port;
    g_settings.token = token;

    if (!SDL_Init(SDL_INIT_VIDEO)) {
        std::fprintf(stderr, "SDL_Init: %s\n", SDL_GetError());
        return 1;
    }

    // 窗口按上次的尺寸开，并居中在主显示器上。
    SDL_Rect bounds {};
    SDL_GetDisplayBounds(SDL_GetPrimaryDisplay(), &bounds);
    const int ww = g_settings.width;
    const int hh = g_settings.height;
    const int wx = bounds.x + (bounds.w - ww) / 2;
    const int wy = bounds.y + (bounds.h - hh) / 2;

    // SDL 3.2 的 SDL_CreateWindow 不再收 x/y，位置要单独设。
    SDL_Window* window = SDL_CreateWindow(
        "SimpleLLMAPI 控制台", ww, hh, SDL_WINDOW_RESIZABLE);
    if (!window) {
        std::fprintf(stderr, "SDL_CreateWindow: %s\n", SDL_GetError());
        return 1;
    }
    SDL_SetWindowPosition(window, wx, wy);
    SDL_SetWindowMinimumSize(window, 1000, 640);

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

    // 加载中文字体
    ImFont* title_font = io.Fonts->AddFontFromFileTTF(
        "C:/Windows/Fonts/msyh.ttc", 22.0f, nullptr,
        io.Fonts->GetGlyphRangesChineseSimplifiedCommon());
    io.Fonts->AddFontFromFileTTF(
        "C:/Windows/Fonts/msyh.ttc", 16.0f, nullptr,
        io.Fonts->GetGlyphRangesChineseSimplifiedCommon());
    io.Fonts->Build();

    ApplyTheme();

    curl_global_init(CURL_GLOBAL_DEFAULT);
    std::thread poller(PollThread, port, token);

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
                    if (StartCore(exe, port, err)) {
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

        RenderUI(port, title_font, running);

        ImGui::Render();
        SDL_SetRenderDrawColor(renderer, 24, 26, 32, 255);
        SDL_RenderClear(renderer);
        ImGui_ImplSDLRenderer3_RenderDrawData(ImGui::GetDrawData(), renderer);
        SDL_RenderPresent(renderer);
    }

    g_poll_stop.store(true);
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
