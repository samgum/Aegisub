#include "collab_controller.h"
#include "compat.h"
#include "dialogs.h"
#include "include/aegisub/context.h"
#include "options.h"
#include "subs_controller.h"

#include <wx/button.h>
#include <wx/checkbox.h>
#include <wx/choice.h>
#include <wx/dialog.h>
#include <wx/intl.h>
#include <wx/msgdlg.h>
#include <wx/panel.h>
#include <wx/radiobox.h>
#include <wx/sizer.h>
#include <wx/spinctrl.h>
#include <wx/statbox.h>
#include <wx/stattext.h>
#include <wx/textctrl.h>

namespace {

using namespace agi::collab;

class DialogCollabHost final : public wxDialog {
	agi::Context *c_;
	wxRadioBox *mode_radio_;
	wxTextCtrl *nickname_ctrl_;
	wxTextCtrl *project_ctrl_;
	wxTextCtrl *relay_url_ctrl_;
	wxTextCtrl *token_ctrl_;
	wxSpinCtrl *lan_port_ctrl_;
	wxCheckBox *lan_disc_cb_;
	wxChoice *default_role_choice_;
	wxCheckBox *link_enabled_cb_;
	wxCheckBox *approval_cb_;
	wxSpinCtrl *bulk_limit_ctrl_;
	wxPanel *relay_panel_;
	wxPanel *lan_panel_;

	void UpdateModeVisibility() {
		bool is_relay = (mode_radio_->GetSelection() == 0);
		relay_panel_->Show(is_relay);
		lan_panel_->Show(!is_relay);
		Layout();
		Fit();
	}

	void OnStart(wxCommandEvent &) {
		std::string nick = from_wx(nickname_ctrl_->GetValue().Trim(true).Trim(false));
		std::string nick_err;
		if (!IsValidCollabNickname(nick, &nick_err)) {
			wxMessageBox(to_wx(nick_err), _("Invalid Nickname"), wxOK | wxICON_WARNING, this);
			return;
		}
		OPT_SET("Tool/Collaboration/Nickname")->SetString(nick);

		std::string proj = from_wx(project_ctrl_->GetValue().Trim(true).Trim(false));
		RoomPolicy policy;
		policy.link_enabled = link_enabled_cb_->GetValue();
		policy.approval_required = approval_cb_->GetValue();
		policy.bulk_op_threshold = static_cast<uint32_t>(bulk_limit_ctrl_->GetValue());

		static const Role kRoles[] = { Role::Editor, Role::Translator, Role::Timer, Role::Typesetter, Role::Viewer };
		int rsel = default_role_choice_->GetSelection();
		policy.default_join_role = (rsel >= 0 && rsel < 5) ? kRoles[rsel] : Role::Editor;

		std::string err;
		bool ok = false;
		if (mode_radio_->GetSelection() == 0) {
			std::string relay_url = from_wx(relay_url_ctrl_->GetValue().Trim(true).Trim(false));
			std::string token = from_wx(token_ctrl_->GetValue().Trim(true).Trim(false));
			OPT_SET("Tool/Collaboration/Relay URL")->SetString(relay_url);
			OPT_SET("Tool/Collaboration/Relay Access Token")->SetString(token);
			ok = c_->collab->StartRelayHost(relay_url, token, proj, policy, err);
		} else {
			uint16_t port = static_cast<uint16_t>(lan_port_ctrl_->GetValue());
			OPT_SET("Tool/Collaboration/LAN Port")->SetInt(port);
			OPT_SET("Tool/Collaboration/LAN Discovery")->SetBool(lan_disc_cb_->GetValue());
			ok = c_->collab->StartLanHost(proj, port, lan_disc_cb_->GetValue(), policy, err);
		}

		if (!ok) {
			wxMessageBox(to_wx(err), _("Failed to Start Collaboration"), wxOK | wxICON_ERROR, this);
			return;
		}
		EndModal(wxID_OK);
		ShowCollabPanel(c_);
	}

public:
	DialogCollabHost(agi::Context *c)
	: wxDialog(c->parent, wxID_ANY, _("Start Real-time Collaboration"))
	, c_(c)
	{
		auto *main_sizer = new wxBoxSizer(wxVERTICAL);

		wxString modes[2] = { _("Public / Self-hosted Relay Server (WSS)"), _("Direct / LAN Host (No Server Needed)") };
		mode_radio_ = new wxRadioBox(this, wxID_ANY, _("Connection Mode"), wxDefaultPosition, wxDefaultSize, 2, modes, 1, wxRA_SPECIFY_COLS);
		if (CollabController::GetDefaultRelayUrl().empty())
			mode_radio_->SetSelection(1);
		main_sizer->Add(mode_radio_, 0, wxEXPAND | wxALL, 8);

		auto *basic_grid = new wxFlexGridSizer(2, 6, 8);
		basic_grid->AddGrowableCol(1, 1);
		basic_grid->Add(new wxStaticText(this, wxID_ANY, _("Your Nickname:")), 0, wxALIGN_CENTER_VERTICAL);
		nickname_ctrl_ = new wxTextCtrl(this, wxID_ANY, to_wx(CollabController::GetDefaultNickname()));
		basic_grid->Add(nickname_ctrl_, 1, wxEXPAND);

		basic_grid->Add(new wxStaticText(this, wxID_ANY, _("Project Name:")), 0, wxALIGN_CENTER_VERTICAL);
		project_ctrl_ = new wxTextCtrl(this, wxID_ANY, to_wx(c->subsController->Filename().filename().string()));
		basic_grid->Add(project_ctrl_, 1, wxEXPAND);
		main_sizer->Add(basic_grid, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, 8);

		// Relay settings panel
		relay_panel_ = new wxPanel(this);
		auto *relay_box = new wxStaticBoxSizer(wxVERTICAL, relay_panel_, _("Relay Server Settings"));
		auto *rg = new wxFlexGridSizer(2, 6, 8);
		rg->AddGrowableCol(1, 1);
		rg->Add(new wxStaticText(relay_panel_, wxID_ANY, _("Relay WSS URL:")), 0, wxALIGN_CENTER_VERTICAL);
		relay_url_ctrl_ = new wxTextCtrl(relay_panel_, wxID_ANY, to_wx(CollabController::GetDefaultRelayUrl()), wxDefaultPosition, wxSize(340, -1));
		rg->Add(relay_url_ctrl_, 1, wxEXPAND);
		rg->Add(new wxStaticText(relay_panel_, wxID_ANY, _("Host API Token:")), 0, wxALIGN_CENTER_VERTICAL);
		token_ctrl_ = new wxTextCtrl(relay_panel_, wxID_ANY, to_wx(OPT_GET("Tool/Collaboration/Relay Access Token")->GetString()), wxDefaultPosition, wxDefaultSize, wxTE_PASSWORD);
		token_ctrl_->SetHint(_("Optional if relay is open; required on private host servers"));
		rg->Add(token_ctrl_, 1, wxEXPAND);
		relay_box->Add(rg, 1, wxEXPAND | wxALL, 6);
		relay_panel_->SetSizer(relay_box);
		main_sizer->Add(relay_panel_, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, 8);

		// LAN settings panel
		lan_panel_ = new wxPanel(this);
		auto *lan_box = new wxStaticBoxSizer(wxVERTICAL, lan_panel_, _("Direct / LAN Host Settings"));
		auto *lg = new wxFlexGridSizer(2, 6, 8);
		lg->Add(new wxStaticText(lan_panel_, wxID_ANY, _("Listen Port (TCP):")), 0, wxALIGN_CENTER_VERTICAL);
		lan_port_ctrl_ = new wxSpinCtrl(lan_panel_, wxID_ANY, wxEmptyString, wxDefaultPosition, wxDefaultSize, wxSP_ARROW_KEYS, 1024, 65535, OPT_GET("Tool/Collaboration/LAN Port")->GetInt());
		lg->Add(lan_port_ctrl_, 0);
		lan_box->Add(lg, 0, wxEXPAND | wxALL, 6);
		lan_disc_cb_ = new wxCheckBox(lan_panel_, wxID_ANY, _("Broadcast room on local network (UDP auto-discovery)"));
		lan_disc_cb_->SetValue(OPT_GET("Tool/Collaboration/LAN Discovery")->GetBool());
		lan_box->Add(lan_disc_cb_, 0, wxLEFT | wxRIGHT | wxBOTTOM, 6);
		lan_panel_->SetSizer(lan_box);
		main_sizer->Add(lan_panel_, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, 8);

		// Permissions & Security policy
		auto *pol_box = new wxStaticBoxSizer(wxVERTICAL, this, _("Room Permissions (Adjustable Anytime)"));
		auto *pg = new wxFlexGridSizer(2, 6, 8);
		pg->AddGrowableCol(1, 1);
		pg->Add(new wxStaticText(this, wxID_ANY, _("Default Role for Link Joins:")), 0, wxALIGN_CENTER_VERTICAL);
		wxArrayString role_names;
		role_names.Add(_("Editor (Full subtitle edit)"));
		role_names.Add(_("Translator / Proofreader (Text & Meta)"));
		role_names.Add(_("Timer (Timing & Lines)"));
		role_names.Add(_("Typesetter (Styles & Tags)"));
		role_names.Add(_("Viewer (Read-only)"));
		default_role_choice_ = new wxChoice(this, wxID_ANY, wxDefaultPosition, wxDefaultSize, role_names);
		default_role_choice_->SetSelection(0);
		pg->Add(default_role_choice_, 1, wxEXPAND);

		pg->Add(new wxStaticText(this, wxID_ANY, _("Bulk Edit Threshold (lines):")), 0, wxALIGN_CENTER_VERTICAL);
		bulk_limit_ctrl_ = new wxSpinCtrl(this, wxID_ANY, wxEmptyString, wxDefaultPosition, wxDefaultSize, wxSP_ARROW_KEYS, 5, 10000, OPT_GET("Tool/Collaboration/Bulk Op Threshold")->GetInt());
		pg->Add(bulk_limit_ctrl_, 0);
		pol_box->Add(pg, 0, wxEXPAND | wxALL, 6);

		link_enabled_cb_ = new wxCheckBox(this, wxID_ANY, _("Allow joining via Share Link (uncheck for single-use invite codes only)"));
		link_enabled_cb_->SetValue(true);
		pol_box->Add(link_enabled_cb_, 0, wxLEFT | wxRIGHT | wxBOTTOM, 6);

		approval_cb_ = new wxCheckBox(this, wxID_ANY, _("Require Host approval before new link peers can view/edit"));
		pol_box->Add(approval_cb_, 0, wxLEFT | wxRIGHT | wxBOTTOM, 6);
		main_sizer->Add(pol_box, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, 8);

		auto *btns = CreateStdDialogButtonSizer(wxOK | wxCANCEL);
		if (auto *ok_btn = dynamic_cast<wxButton *>(FindWindow(wxID_OK)))
			ok_btn->SetLabel(_("Start Sharing"));
		main_sizer->Add(btns, 0, wxEXPAND | wxALL, 8);

		SetSizerAndFit(main_sizer);
		CenterOnParent();

		mode_radio_->Bind(wxEVT_RADIOBOX, [this](wxCommandEvent &) { UpdateModeVisibility(); });
		Bind(wxEVT_BUTTON, &DialogCollabHost::OnStart, this, wxID_OK);
		UpdateModeVisibility();
	}
};

} // namespace

void ShowCollabHostDialog(agi::Context *c) {
	if (!c || !c->collab) return;
	if (c->collab->IsActive()) {
		ShowCollabPanel(c);
		return;
	}
	DialogCollabHost dlg(c);
	dlg.ShowModal();
}
