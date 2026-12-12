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
#include <cstring>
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

void ApplyTheme() {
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

struct Snapshot {
    Meta                  meta;
    std::vector<ProvRow>  provs;
    std::vector<RecRow>   recs;
    bool                  connected = false;
    std::string           error;
};

std::mutex              g_snap_mu;
Snapshot                g_snapshot;
std::atomic<bool>       g_poll_stop{false};

// parse_stats 的定义在文件后部，这里先声明，供轮询线程使用。
void parse_stats(const std::string& body, Meta& meta,
                 std::vector<ProvRow>& provs, std::vector<RecRow>& recs);

size_t CurlWriteCb(char* ptr, size_t size, size_t nmemb, std::string* buf) {
    buf->append(ptr, size * nmemb);
    return size * nmemb;
}

void PollThread(int port, const std::string& token) {
    CURL* curl = curl_easy_init();
    if (!curl) return;

    std::string url = "http://127.0.0.1:" + std::to_string(port) + "/api/stats?format=tsv";

    while (!g_poll_stop.load()) {
        std::string body;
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

        long http_code = 0;
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);

        Snapshot snap;
        if (res == CURLE_OK && http_code == 200) {
            parse_stats(body, snap.meta, snap.provs, snap.recs);
            snap.connected = true;
        } else if (http_code == 401) {
            snap.error = "需要 token · 启动时加 --token <与核心一致的 token>";
        } else {
            snap.error = "核心未连接 · 请先启动 SimpleLLMAPI";
        }

        {
            std::lock_guard<std::mutex> lock(g_snap_mu);
            g_snapshot = std::move(snap);
        }

        for (int i = 0; i < 14 && !g_poll_stop.load(); ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }

    curl_easy_cleanup(curl);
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

void parse_stats(const std::string& body, Meta& meta,
                 std::vector<ProvRow>& provs, std::vector<RecRow>& recs) {
    std::istringstream in(body);
    std::string line;
    int section = 0;

    while (std::getline(in, line)) {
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
            if      (f[0] == "version")   meta.version   = f[1];
            else if (f[0] == "uptime_s")  meta.uptime_s  = ToLong(f[1]);
            else if (f[0] == "requests")  meta.requests  = ToLong(f[1]);
            else if (f[0] == "ok")        meta.ok        = ToLong(f[1]);
            else if (f[0] == "fail")      meta.fail      = ToLong(f[1]);
            else if (f[0] == "tokens")    meta.tokens    = ToLong(f[1]);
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
            provs.push_back(std::move(p));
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
            recs.push_back(std::move(r));
        }
    }
}

// ---------------------------------------------------------------------------
// UI 渲染
// ---------------------------------------------------------------------------
void RenderUI(int port, ImFont* title_font) {
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(vp->WorkPos);
    ImGui::SetNextWindowSize(vp->WorkSize);

    ImGuiWindowFlags wf = ImGuiWindowFlags_NoResize
                        | ImGuiWindowFlags_NoMove
                        | ImGuiWindowFlags_NoCollapse
                        | ImGuiWindowFlags_NoTitleBar
                        | ImGuiWindowFlags_NoScrollbar
                        | ImGuiWindowFlags_NoBringToFrontOnFocus;

    ImGui::Begin("##main", nullptr, wf);

    Snapshot snap = GetSnapshot();

    // ── 顶部信息条 ──
    {
        ImGui::PushFont(title_font);
        ImGui::TextUnformatted("SimpleLLMAPI");
        ImGui::PopFont();

        ImGui::SameLine(0, 20);
        ImGui::TextColored(ImVec4(0.55f, 0.75f, 1.0f, 1.0f),
                           "http://127.0.0.1:%d/v1", port);

        ImGui::SameLine(0, 20);
        if (!snap.connected) {
            ImGui::TextColored(ImVec4(0.86f, 0.36f, 0.36f, 1.0f), "%s",
                               snap.error.empty() ? "核心未连接" : snap.error.c_str());
        } else {
            const Meta& m = snap.meta;
            ImGui::Text("v%s · 运行 %ld 分钟 · 请求 %ld（成功 %ld / 失败 %ld）· 用量 %ld token",
                        m.version.c_str(), m.uptime_s / 60, m.requests,
                        m.ok, m.fail, m.tokens);
        }

        ImGui::SameLine(0, 20);
        if (ImGui::SmallButton("Copy Address")) {
            char buf[64];
            snprintf(buf, sizeof(buf), "http://127.0.0.1:%d/v1", port);
            ImGui::SetClipboardText(buf);
        }
    }

    ImGui::Separator();
    ImGui::Spacing();

    // ── 中间：左 provider 表，右最近请求 ──
    float avail = ImGui::GetContentRegionAvail().x;
    float left_w = avail * 0.55f - 6.0f;
    float right_w = avail * 0.45f - 6.0f;

    // ── 左：上游状态 ──
    ImGui::BeginChild("##providers", ImVec2(left_w, 0), ImGuiChildFlags_Borders,
                       ImGuiWindowFlags_None);
    ImGui::TextUnformatted("上游状态");
    ImGui::Separator();
    ImGui::Spacing();

    if (snap.connected && !snap.provs.empty()) {
        ImGuiTableFlags tf = ImGuiTableFlags_Borders
                           | ImGuiTableFlags_RowBg
                           | ImGuiTableFlags_Resizable
                           | ImGuiTableFlags_ScrollY;
        if (ImGui::BeginTable("##pt", 6, tf)) {
            ImGui::TableSetupScrollFreeze(0, 1);
            ImGui::TableSetupColumn("Provider",  ImGuiTableColumnFlags_WidthFixed, 100.0f);
            ImGui::TableSetupColumn("状态",      ImGuiTableColumnFlags_WidthFixed,  90.0f);
            ImGui::TableSetupColumn("模型/密钥", ImGuiTableColumnFlags_WidthFixed,  75.0f);
            ImGui::TableSetupColumn("成功/失败", ImGuiTableColumnFlags_WidthFixed,  80.0f);
            ImGui::TableSetupColumn("延迟",      ImGuiTableColumnFlags_WidthFixed,  65.0f);
            ImGui::TableSetupColumn("配额",      ImGuiTableColumnFlags_WidthStretch);
            ImGui::TableHeadersRow();

            for (const auto& p : snap.provs) {
                std::string state;
                if (p.disabled > 0)  state = "停用 " + std::to_string(p.disabled) + " 个密钥";
                else if (p.cooldown > 0) state = "冷却 " + std::to_string(p.cooldown) + "s";
                else state = "正常";

                std::string quota = "不限";
                if (p.rpm_limit > 0 || p.rpd_limit > 0 || p.tpm_limit > 0) {
                    auto fmt_q = [](int u, int l) -> std::string {
                        return l > 0 ? std::to_string(u) + "/" + std::to_string(l) : "-";
                    };
                    quota = fmt_q(p.rpm_used, p.rpm_limit) + " / "
                          + fmt_q(p.rpd_used, p.rpd_limit) + " / "
                          + fmt_q(p.tpm_used, p.tpm_limit);
                }

                ImGui::TableNextRow(ImGuiTableRowFlags_None, 0);

                ImGui::TableSetColumnIndex(0);
                ImVec2 cp = ImGui::GetCursorPos();
                ImGui::Selectable("", false,
                    ImGuiSelectableFlags_SpanAllColumns | ImGuiSelectableFlags_AllowOverlap);
                if (ImGui::IsItemHovered()) {
                    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.6f, 0.8f, 1.0f, 1.0f));
                }
                ImGui::SetCursorPos(cp);
                ImGui::TextUnformatted(p.name.c_str());
                if (ImGui::IsItemHovered()) ImGui::PopStyleColor();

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
    ImGui::EndChild();

    ImGui::SameLine();

    // ── 右：最近请求 ──
    ImGui::BeginChild("##recent", ImVec2(right_w, 0), ImGuiChildFlags_Borders,
                       ImGuiWindowFlags_None);
    ImGui::TextUnformatted("最近请求");
    ImGui::Separator();
    ImGui::Spacing();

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
                time_t tt = (time_t)r.ts;
                struct tm lt {};
#ifdef _WIN32
                localtime_s(&lt, &tt);
#else
                localtime_r(&tt, &lt);
#endif
                char tb[16];
                snprintf(tb, sizeof(tb), "%02d:%02d:%02d",
                         lt.tm_hour, lt.tm_min, lt.tm_sec);

                ImGui::TableNextRow();
                ImGui::TableSetColumnIndex(0);
                ImGui::TextUnformatted(tb);
                ImGui::TableSetColumnIndex(1);
                ImGui::Text("%s · %s", r.provider.c_str(), r.model.c_str());
                ImGui::TableSetColumnIndex(2);
                if (r.ok) ImGui::Text("%d", r.status);
                else ImGui::TextColored(ImVec4(0.86f, 0.36f, 0.36f, 1.0f),
                                        "%d 失败", r.status);
                ImGui::TableSetColumnIndex(3);
                ImGui::Text("%ld", r.ttfb);
            }
            ImGui::EndTable();
        }
    } else {
        ImGui::TextColored(ImVec4(0.42f, 0.43f, 0.47f, 1.0f), "暂无请求");
    }
    ImGui::EndChild();

    ImGui::Spacing();
    ImGui::Separator();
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

    ImGui::End();
}

} // anonymous namespace

// ---------------------------------------------------------------------------
// 入口
// ---------------------------------------------------------------------------
int main(int argc, char* argv[]) {
    int         port  = 8787;
    std::string token;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--port") == 0 && i + 1 < argc)
            port = std::atoi(argv[++i]);
        else if (std::strcmp(argv[i], "--token") == 0 && i + 1 < argc)
            token = argv[++i];
    }

    if (!SDL_Init(SDL_INIT_VIDEO)) {
        std::fprintf(stderr, "SDL_Init: %s\n", SDL_GetError());
        return 1;
    }

    SDL_Window* window = SDL_CreateWindow(
        "SimpleLLMAPI 控制台", 1200, 780, SDL_WINDOW_RESIZABLE);
    if (!window) {
        std::fprintf(stderr, "SDL_CreateWindow: %s\n", SDL_GetError());
        return 1;
    }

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

    bool running = true;
    SDL_Event evt;
    while (running) {
        while (SDL_PollEvent(&evt)) {
            if (evt.type == SDL_EVENT_QUIT) running = false;
            ImGui_ImplSDL3_ProcessEvent(&evt);
        }

        ImGui_ImplSDLRenderer3_NewFrame();
        ImGui_ImplSDL3_NewFrame();
        ImGui::NewFrame();

        RenderUI(port, title_font);

        ImGui::Render();
        SDL_SetRenderDrawColor(renderer, 24, 26, 32, 255);
        SDL_RenderClear(renderer);
        ImGui_ImplSDLRenderer3_RenderDrawData(ImGui::GetDrawData(), renderer);
        SDL_RenderPresent(renderer);
    }

    g_poll_stop.store(true);
    poller.join();
    curl_global_cleanup();

    ImGui_ImplSDLRenderer3_Shutdown();
    ImGui_ImplSDL3_Shutdown();
    ImGui::DestroyContext();

    SDL_DestroyRenderer(renderer);
    SDL_DestroyWindow(window);
    SDL_Quit();
    return 0;
}
