#include <wx/wx.h>
#include <wx/clipbrd.h>

// M3 会把这里换成真正的控制台：provider 列表、实时请求流、用量曲线。
// 当前只是一个能编译、能启动的壳，方便先把 vcpkg + VS2019 的构建链跑通。

class SimpleLLMAPIApp : public wxApp {
public:
    bool OnInit() override {
        auto* frame = new wxFrame(nullptr, wxID_ANY,
                                  wxString::FromUTF8("SimpleLLMAPI"),
                                  wxDefaultPosition, wxSize(760, 470));
        frame->SetMinSize(wxSize(560, 360));

        auto* panel = new wxPanel(frame);
        auto* root  = new wxBoxSizer(wxVERTICAL);

        auto* title = new wxStaticText(panel, wxID_ANY,
                                       wxString::FromUTF8("SimpleLLMAPI"));
        wxFont title_font = title->GetFont();
        title_font.SetPointSize(title_font.GetPointSize() + 9);
        title_font.SetWeight(wxFONTWEIGHT_BOLD);
        title->SetFont(title_font);

        auto* hint = new wxStaticText(
            panel, wxID_ANY,
            wxString::FromUTF8("这是一个界面壳。核心服务请单独运行：\n\n"
                               "    SimpleLLMAPI.exe serve\n\n"
                               "然后把任意 OpenAI 客户端的 base_url 指向：\n\n"
                               "    http://127.0.0.1:8787/v1"));

        auto* copy_button = new wxButton(panel, wxID_ANY,
                                         wxString::FromUTF8("复制 API 地址"));
        copy_button->Bind(wxEVT_BUTTON, [](wxCommandEvent&) {
            if (wxTheClipboard->Open()) {
                wxTheClipboard->SetData(
                    new wxTextDataObject("http://127.0.0.1:8787/v1"));
                wxTheClipboard->Close();
            }
        });

        root->AddSpacer(20);
        root->Add(title, 0, wxLEFT | wxRIGHT, 26);
        root->AddSpacer(10);
        root->Add(hint, 0, wxLEFT | wxRIGHT, 26);
        root->AddSpacer(18);
        root->Add(copy_button, 0, wxLEFT | wxRIGHT, 26);
        root->AddStretchSpacer();

        panel->SetSizer(root);
        frame->Centre();
        frame->Show();
        return true;
    }
};

wxIMPLEMENT_APP(SimpleLLMAPIApp);
