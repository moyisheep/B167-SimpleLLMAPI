#include <wx/wx.h>
#include <wx/clipbrd.h>
#include <wx/dataview.h>
#include <wx/dcbuffer.h>
#include <wx/webrequest.h>

#include <algorithm>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#define U8(s) wxString::FromUTF8(s)

namespace {

// ---------------------------------------------------------------------------
// /api/stats?format=tsv 的解析结果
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
    std::string name;
    std::string base;
    int         models    = 0;
    int         keys      = 0;
    int         cooldown  = 0;
    int         ok        = 0;
    int         fail      = 0;
    int         latency   = 0;
    int         rpm_used  = 0;
    int         rpm_limit = 0;
    int         rpd_used  = 0;
    int         rpd_limit = 0;
    int         tpm_used  = 0;
    int         tpm_limit = 0;
    int         disabled  = 0;
};

struct RecRow {
    long long   ts     = 0;
    std::string provider;
    std::string model;
    int         status = 0;
    long        ttfb   = 0;
    bool        ok     = false;
};

struct GraphBar {
    long ttfb = 0;
    bool ok   = false;
};

std::vector<std::string> split_tabs(const std::string& line) {
    std::vector<std::string> out;
    std::size_t start = 0;
    while (true) {
        const std::size_t pos = line.find('\t', start);
        if (pos == std::string::npos) {
            out.push_back(line.substr(start));
            return out;
        }
        out.push_back(line.substr(start, pos - start));
        start = pos + 1;
    }
}

long to_long(const std::string& s) { return std::atol(s.c_str()); }

void parse_stats(const std::string& body, Meta& meta, std::vector<ProvRow>& provs,
                 std::vector<RecRow>& recs) {
    std::istringstream in(body);
    std::string line;
    int section = 0;   // 0=meta 1=providers 2=models 3=recent

    while (std::getline(in, line)) {
        if (line.empty()) continue;
        if (line[0] == '#') {
            if (line == "#providers") section = 1;
            else if (line == "#models") section = 2;
            else if (line == "#recent") section = 3;
            else section = 0;
            continue;
        }

        const std::vector<std::string> f = split_tabs(line);

        if (section == 0 && f.size() >= 2) {
            if (f[0] == "version") meta.version = f[1];
            else if (f[0] == "uptime_s") meta.uptime_s = to_long(f[1]);
            else if (f[0] == "requests") meta.requests = to_long(f[1]);
            else if (f[0] == "ok") meta.ok = to_long(f[1]);
            else if (f[0] == "fail") meta.fail = to_long(f[1]);
            else if (f[0] == "tokens") meta.tokens = to_long(f[1]);
            continue;
        }

        if (section == 1) {
            if (f[0] == "name") continue;   // 表头
            if (f.size() < 13) continue;
            ProvRow p;
            p.name      = f[0];
            p.base      = f[1];
            p.models    = static_cast<int>(to_long(f[2]));
            p.keys      = static_cast<int>(to_long(f[3]));
            p.cooldown  = static_cast<int>(to_long(f[4]));
            p.ok        = static_cast<int>(to_long(f[5]));
            p.fail      = static_cast<int>(to_long(f[6]));
            p.latency   = static_cast<int>(to_long(f[7]));
            p.rpm_used  = static_cast<int>(to_long(f[8]));
            p.rpm_limit = static_cast<int>(to_long(f[9]));
            p.rpd_used  = static_cast<int>(to_long(f[10]));
            p.rpd_limit = static_cast<int>(to_long(f[11]));
            p.disabled  = static_cast<int>(to_long(f[12]));
            if (f.size() >= 15) {
                p.tpm_used  = static_cast<int>(to_long(f[13]));
                p.tpm_limit = static_cast<int>(to_long(f[14]));
            }
            provs.push_back(std::move(p));
            continue;
        }

        if (section == 3) {
            if (f[0] == "epoch_s") continue;   // 表头
            if (f.size() < 6) continue;
            RecRow r;
            r.ts       = std::atoll(f[0].c_str());
            r.provider = f[1];
            r.model    = f[2];
            r.status   = static_cast<int>(to_long(f[3]));
            r.ttfb     = to_long(f[4]);
            r.ok       = to_long(f[5]) != 0;
            recs.push_back(std::move(r));
        }
    }
}

// ---------------------------------------------------------------------------
// 延迟柱状图：绿色成功、红色失败，横轴是最近若干次上游尝试
// ---------------------------------------------------------------------------
class GraphPanel : public wxPanel {
public:
    explicit GraphPanel(wxWindow* parent) : wxPanel(parent, wxID_ANY) {
        SetBackgroundStyle(wxBG_STYLE_PAINT);
        SetBackgroundColour(wxColour(24, 26, 32));
        SetMinSize(wxSize(-1, 130));
        Bind(wxEVT_PAINT, &GraphPanel::OnPaint, this);
    }

    void SetBars(std::vector<GraphBar> bars) {
        bars_ = std::move(bars);
        Refresh();
    }

private:
    void OnPaint(wxPaintEvent&) {
        wxAutoBufferedPaintDC dc(this);
        dc.SetBackground(wxBrush(GetBackgroundColour()));
        dc.Clear();

        const wxSize size = GetClientSize();
        dc.SetTextForeground(wxColour(150, 155, 165));
        dc.SetFont(GetFont());

        if (bars_.empty()) {
            dc.DrawText(U8("暂无请求 · 等待第一个 chat/completions"), wxPoint(12, 10));
            return;
        }

        dc.DrawText(U8("最近上游尝试的首字延迟（ms）"), wxPoint(12, 8));

        const int left     = 12;
        const int top      = 30;
        const int bottom   = size.y - 14;
        const int usable_h = std::max(1, bottom - top);
        const int usable_w = std::max(1, size.x - left * 2);

        long peak = 200;   // 至少按 200ms 归一化，避免微小抖动被放大成满屏
        for (const GraphBar& b : bars_) peak = std::max(peak, b.ttfb);

        const int count = static_cast<int>(bars_.size());
        const int slot  = std::max(3, usable_w / std::max(1, count));
        const int bar_w = std::max(2, slot - 2);

        for (int i = 0; i < count; ++i) {
            const GraphBar& b = bars_[i];
            const int h =
                std::max(2, static_cast<int>(usable_h * (b.ttfb / static_cast<double>(peak))));
            const int x = left + i * slot;
            dc.SetPen(wxPen(b.ok ? wxColour(74, 190, 120) : wxColour(220, 92, 92)));
            dc.SetBrush(wxBrush(b.ok ? wxColour(74, 190, 120) : wxColour(220, 92, 92)));
            dc.DrawRectangle(x, bottom - h, bar_w, h);
        }

        dc.SetTextForeground(wxColour(110, 115, 125));
        dc.DrawText(wxString::Format(U8("峰值 %ld ms"), peak), wxPoint(left, bottom + 2));
    }

    std::vector<GraphBar> bars_;
};

} // namespace

// ---------------------------------------------------------------------------
class MainFrame : public wxFrame {
public:
    explicit MainFrame(int port, wxString token)
        : wxFrame(nullptr, wxID_ANY, U8("SimpleLLMAPI 控制台"), wxDefaultPosition,
                  wxSize(1060, 720)),
          port_(port), token_(std::move(token)), timer_(this) {
        SetMinSize(wxSize(820, 560));

        auto* root = new wxBoxSizer(wxVERTICAL);

        // 顶部信息条
        auto* head = new wxBoxSizer(wxHORIZONTAL);
        auto* title = new wxStaticText(this, wxID_ANY, U8("SimpleLLMAPI"));
        wxFont titleFont = title->GetFont();
        titleFont.SetPointSize(titleFont.GetPointSize() + 4);
        titleFont.SetWeight(wxFONTWEIGHT_BOLD);
        title->SetFont(titleFont);

        address_ = new wxStaticText(
            this, wxID_ANY,
            wxString::Format("http://127.0.0.1:%d/v1", port_));
        summary_ = new wxStaticText(this, wxID_ANY, U8("连接中…"));

        head->Add(title, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 12);
        head->Add(address_, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 16);
        head->Add(summary_, 1, wxALIGN_CENTER_VERTICAL);

        auto* copy = new wxButton(this, wxID_ANY, U8("复制地址"), wxDefaultPosition,
                                  wxDefaultSize, wxBU_EXACTFIT);
        copy->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
            if (wxTheClipboard->Open()) {
                wxTheClipboard->SetData(new wxTextDataObject(address_->GetLabel()));
                wxTheClipboard->Close();
            }
        });
        head->Add(copy, 0, wxALIGN_CENTER_VERTICAL);
        root->Add(head, 0, wxEXPAND | wxALL, 12);

        // 中间：左 provider 表，右最近请求
        auto* middle = new wxBoxSizer(wxHORIZONTAL);

        providers_ = new wxDataViewListCtrl(this, wxID_ANY, wxDefaultPosition, wxDefaultSize,
                                            wxDV_ROW_LINES | wxDV_SINGLE);
        providers_->AppendTextColumn(U8("Provider"), wxDATAVIEW_CELL_INERT, 110,
                                     wxALIGN_LEFT, wxDATAVIEW_COL_RESIZABLE);
        providers_->AppendTextColumn(U8("状态"), wxDATAVIEW_CELL_INERT, 100,
                                     wxALIGN_LEFT, wxDATAVIEW_COL_RESIZABLE);
        providers_->AppendTextColumn(U8("模型/密钥"), wxDATAVIEW_CELL_INERT, 90,
                                     wxALIGN_LEFT, wxDATAVIEW_COL_RESIZABLE);
        providers_->AppendTextColumn(U8("成功/失败"), wxDATAVIEW_CELL_INERT, 95,
                                     wxALIGN_LEFT, wxDATAVIEW_COL_RESIZABLE);
        providers_->AppendTextColumn(U8("延迟"), wxDATAVIEW_CELL_INERT, 75,
                                     wxALIGN_LEFT, wxDATAVIEW_COL_RESIZABLE);
        providers_->AppendTextColumn(U8("配额 rpm / rpd / tpm"), wxDATAVIEW_CELL_INERT, 170,
                                     wxALIGN_LEFT, wxDATAVIEW_COL_RESIZABLE);

        recent_ = new wxListCtrl(this, wxID_ANY, wxDefaultPosition, wxDefaultSize,
                                 wxLC_REPORT | wxLC_SINGLE_SEL);
        recent_->AppendColumn(U8("时间"), wxLIST_FORMAT_LEFT, 80);
        recent_->AppendColumn(U8("上游 / 模型"), wxLIST_FORMAT_LEFT, 240);
        recent_->AppendColumn(U8("状态"), wxLIST_FORMAT_LEFT, 90);
        recent_->AppendColumn(U8("首字"), wxLIST_FORMAT_RIGHT, 70);

        auto* leftBox = new wxBoxSizer(wxVERTICAL);
        leftBox->Add(new wxStaticText(this, wxID_ANY, U8("上游状态")), 0, wxBOTTOM, 4);
        leftBox->Add(providers_, 1, wxEXPAND);

        auto* rightBox = new wxBoxSizer(wxVERTICAL);
        rightBox->Add(new wxStaticText(this, wxID_ANY, U8("最近请求")), 0, wxBOTTOM, 4);
        rightBox->Add(recent_, 1, wxEXPAND);

        middle->Add(leftBox, 3, wxEXPAND | wxRIGHT, 12);
        middle->Add(rightBox, 2, wxEXPAND);
        root->Add(middle, 1, wxEXPAND | wxLEFT | wxRIGHT, 12);

        // 底部：延迟曲线
        graph_ = new GraphPanel(this);
        root->Add(graph_, 0, wxEXPAND | wxALL, 12);

        SetSizer(root);

        Bind(wxEVT_WEBREQUEST_STATE, &MainFrame::OnWebRequest, this);
        timer_.Bind(wxEVT_TIMER, [this](wxTimerEvent&) { Poll(); });
        timer_.Start(700);
        Poll();   // 不等第一次 tick
    }

private:
    void Poll() {
        if (in_flight_) return;

        request_ = wxWebSession::GetDefault().CreateRequest(
            this, wxString::Format("http://127.0.0.1:%d/api/stats?format=tsv", port_));
        if (!request_.IsOk()) {
            summary_->SetLabel(U8("核心未连接"));
            return;
        }
        // 核心开了 api_token 时，界面也要带同一个 token 才能取数。
        if (!token_.empty()) {
            request_.SetHeader("Authorization", "Bearer " + token_);
        }
        request_.Start();
        in_flight_ = true;
    }

    void OnWebRequest(wxWebRequestEvent& evt) {
        switch (evt.GetState()) {
            case wxWebRequest::State_Completed:
                in_flight_ = false;
                if (evt.GetResponse().GetStatus() == 401) {
                    summary_->SetLabel(
                        U8("需要 token · 启动时加 --token <与核心一致的 token>"));
                    break;
                }
                Apply(evt.GetResponse().AsString().ToStdString());
                break;
            case wxWebRequest::State_Failed:
                in_flight_ = false;
                summary_->SetLabel(U8("核心未连接 · 请先启动 SimpleLLMAPI"));
                break;
            case wxWebRequest::State_Cancelled:
                in_flight_ = false;
                break;
            default:
                break;
        }
    }

    void Apply(const std::string& body) {
        if (body.empty()) return;

        Meta               meta;
        std::vector<ProvRow> provs;
        std::vector<RecRow>  recs;
        parse_stats(body, meta, provs, recs);

        summary_->SetLabel(wxString::Format(
            U8("v%s · 运行 %ld 分钟 · 请求 %ld（成功 %ld / 失败 %ld）· 用量 %ld token"),
            meta.version, meta.uptime_s / 60, meta.requests, meta.ok, meta.fail,
            meta.tokens));

        providers_->DeleteAllItems();
        for (const ProvRow& p : provs) {
            wxString state;
            if (p.disabled > 0) {
                state = wxString::Format(U8("停用 %d 个密钥"), p.disabled);
            } else if (p.cooldown > 0) {
                state = wxString::Format(U8("冷却 %ds"), p.cooldown);
            } else {
                state = U8("正常");
            }

            wxString quota = U8("不限");
            if (p.rpm_limit > 0 || p.rpd_limit > 0 || p.tpm_limit > 0) {
                quota = wxString::Format(
                    "%s / %s / %s",
                    p.rpm_limit > 0 ? wxString::Format("%d/%d", p.rpm_used, p.rpm_limit)
                                    : wxString("-"),
                    p.rpd_limit > 0 ? wxString::Format("%d/%d", p.rpd_used, p.rpd_limit)
                                    : wxString("-"),
                    p.tpm_limit > 0 ? wxString::Format("%d/%d", p.tpm_used, p.tpm_limit)
                                    : wxString("-"));
            }

            wxVector<wxVariant> row;
            row.push_back(wxVariant(U8(p.name.c_str())));
            row.push_back(wxVariant(state));
            row.push_back(wxVariant(wxString::Format("%d / %d", p.models, p.keys)));
            row.push_back(wxVariant(wxString::Format("%d / %d", p.ok, p.fail)));
            row.push_back(wxVariant(p.latency > 0 ? wxString::Format("%d ms", p.latency)
                                                  : wxString("-")));
            row.push_back(wxVariant(quota));
            providers_->AppendItem(row);
        }

        recent_->DeleteAllItems();
        long row_index = 0;
        for (const RecRow& r : recs) {
            const wxString when =
                wxDateTime(static_cast<time_t>(r.ts)).Format("%H:%M:%S");
            recent_->InsertItem(row_index, when);
            recent_->SetItem(row_index, 1,
                             wxString::Format("%s · %s", U8(r.provider.c_str()),
                                              U8(r.model.c_str())));
            recent_->SetItem(row_index, 2,
                             r.ok ? wxString::Format("%d", r.status)
                                  : wxString::Format(U8("%d 失败"), r.status));
            recent_->SetItem(row_index, 3, wxString::Format("%ld", r.ttfb));
            ++row_index;
        }

        std::vector<GraphBar> bars;
        bars.reserve(recs.size());
        for (const RecRow& r : recs) {
            GraphBar b;
            b.ttfb = r.ttfb;
            b.ok   = r.ok;
            bars.push_back(b);
        }
        graph_->SetBars(std::move(bars));
    }

    int            port_;
    wxString       token_;
    wxTimer        timer_;
    wxWebRequest   request_;
    bool           in_flight_ = false;

    wxStaticText*       address_  = nullptr;
    wxStaticText*       summary_  = nullptr;
    wxDataViewListCtrl* providers_ = nullptr;
    wxListCtrl*         recent_   = nullptr;
    GraphPanel*         graph_    = nullptr;
};

// ---------------------------------------------------------------------------
class UiApp : public wxApp {
public:
    bool OnInit() override {
        long     port = 8787;
        wxString token;
        for (int i = 1; i < argc; ++i) {
            const wxString arg = argv[i];
            if (arg == "--port" && i + 1 < argc) {
                argv[++i].ToLong(&port);
            } else if (arg == "--token" && i + 1 < argc) {
                token = argv[++i];
            }
        }

        auto* frame = new MainFrame(static_cast<int>(port), std::move(token));
        frame->Show();
        return true;
    }
};

wxIMPLEMENT_APP(UiApp);
