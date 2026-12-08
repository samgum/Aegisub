#include "collab_controller.h"
#include "compat.h"
#include "dialogs.h"
#include "include/aegisub/context.h"
#include "options.h"

#include <libaegisub/collab/transport.h>
#include <libaegisub/dispatch.h>

#include <atomic>
#include <memory>
#include <vector>

#include <wx/button.h>
#include <wx/clipbrd.h>
#include <wx/dialog.h>
#include <wx/intl.h>
#include <wx/listctrl.h>
#include <wx/msgdlg.h>
#include <wx/sizer.h>
#include <wx/statbox.h>
#include <wx/stattext.h>
#include <wx/textctrl.h>

namespace {

using namespace agi::collab;

class DialogCollabJoin final : public wxDialog {
	agi::Context *c_;
	wxTextCtrl *target_ctrl_;
	wxTextCtrl *nickname_ctrl_;
	wxTextCtrl *relay_ctrl_;
	wxListCtrl *lan_list_;
	std::unique_ptr<LanDiscovery> discovery_;
	std::vector<DiscoveredLanRoom> discovered_;
	std::shared_ptr<std::atomic<bool>> alive_ = std::make_shared<std::atomic<bool>>(true);

	void PreFillFromClipboard() {
		if (!wxTheClipboard->Open()) return;
		if (wxTheClipboard->IsSupported(wxDF_TEXT)) {
			wxTextDataObject data;
			wxTheClipboard->GetData(data);
			std::string s = from_wx(data.GetText().Trim(true).Trim(false));
			if (s.rfind("aegisub-sync://", 0) == 0 ||
			    s.rfind("ws://", 0) == 0 ||
			    s.rfind("SGMY-", 0) == 0 ||
			    (s.rfind("https://", 0) == 0 && s.find("/join/") != std::string::npos)) {
				target_ctrl_->SetValue(to_wx(s));
			}
		}
		wxTheClipboard->Close();
	}

	void RefreshLanList() {
		lan_list_->DeleteAllItems();
		for (size_t i = 0; i < discovered_.size(); ++i) {
			auto const& r = discovered_[i];
			long idx = lan_list_->InsertItem(static_cast<long>(i), to_wx(r.room_name.empty() ? "LAN Room" : r.room_name));
			lan_list_->SetItem(idx, 1, to_wx(r.host_name));
			lan_list_->SetItem(idx, 2, to_wx(r.ip + ":" + std::to_string(r.port)));
			lan_list_->SetItem(idx, 3, wxString::Format("%u/%u", r.peer_count, r.max_peers));
		}
	}

	void OnJoin(wxCommandEvent &) {
		std::string target = from_wx(target_ctrl_->GetValue().Trim(true).Trim(false));
		if (target.empty()) {
			wxMessageBox(_("Please paste a Share Link, Single-Use Invite Code, or LAN IP:Port."), _("Join Collaboration"), wxOK | wxICON_WARNING, this);
			return;
		}
		std::string nick = from_wx(nickname_ctrl_->GetValue().Trim(true).Trim(false));
		std::string nick_err;
		if (!IsValidCollabNickname(nick, &nick_err)) {
			wxMessageBox(to_wx(nick_err), _("Invalid Nickname"), wxOK | wxICON_WARNING, this);
			return;
		}
		OPT_SET("Tool/Collaboration/Nickname")->SetString(nick);

		std::string relay_override = from_wx(relay_ctrl_->GetValue().Trim(true).Trim(false));
		std::string err;
		if (!c_->collab->JoinTarget(target, relay_override, nick, err)) {
			wxMessageBox(to_wx(err), _("Failed to Join Collaboration"), wxOK | wxICON_ERROR, this);
			return;
		}
		EndModal(wxID_OK);
		ShowCollabPanel(c_);
	}

	void OnLanActivated(wxListEvent &evt) {
		long idx = evt.GetIndex();
		if (idx < 0 || static_cast<size_t>(idx) >= discovered_.size()) return;
		auto const& r = discovered_[static_cast<size_t>(idx)];
		target_ctrl_->SetValue(to_wx("ws://" + r.ip + ":" + std::to_string(r.port)));
	}

public:
	DialogCollabJoin(agi::Context *c)
	: wxDialog(c->parent, wxID_ANY, _("Join Real-time Collaboration"))
	, c_(c)
	{
		auto *main_sizer = new wxBoxSizer(wxVERTICAL);

		auto *hint = new wxStaticText(this, wxID_ANY,
			_("Paste a Share Link (https://... or aegisub-sync://...), a Single-Use Invite Code (e.g. SGMY-XXXX-XXXX),\n"
			  "a Room Code, or a Direct LAN address (IP:Port):"));
		main_sizer->Add(hint, 0, wxALL, 8);

		auto *fg = new wxFlexGridSizer(2, 6, 8);
		fg->AddGrowableCol(1, 1);

		fg->Add(new wxStaticText(this, wxID_ANY, _("Link / Invite Code / Address:")), 0, wxALIGN_CENTER_VERTICAL);
		target_ctrl_ = new wxTextCtrl(this, wxID_ANY, "", wxDefaultPosition, wxSize(380, -1));
		fg->Add(target_ctrl_, 1, wxEXPAND);

		fg->Add(new wxStaticText(this, wxID_ANY, _("Your Nickname:")), 0, wxALIGN_CENTER_VERTICAL);
		nickname_ctrl_ = new wxTextCtrl(this, wxID_ANY, to_wx(CollabController::GetDefaultNickname()));
		fg->Add(nickname_ctrl_, 1, wxEXPAND);

		fg->Add(new wxStaticText(this, wxID_ANY, _("Relay Server (auto-filled):")), 0, wxALIGN_CENTER_VERTICAL);
		relay_ctrl_ = new wxTextCtrl(this, wxID_ANY, to_wx(CollabController::GetDefaultRelayUrl()));
		relay_ctrl_->SetHint(_("Used for short invite codes / room codes"));
		fg->Add(relay_ctrl_, 1, wxEXPAND);

		main_sizer->Add(fg, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, 8);

		auto *lan_box = new wxStaticBoxSizer(wxVERTICAL, this, _("Discovered LAN Rooms (Double-click to fill)"));
		lan_list_ = new wxListCtrl(this, wxID_ANY, wxDefaultPosition, wxSize(480, 120), wxLC_REPORT | wxLC_SINGLE_SEL);
		lan_list_->InsertColumn(0, _("Project"), wxLIST_FORMAT_LEFT, 160);
		lan_list_->InsertColumn(1, _("Host"), wxLIST_FORMAT_LEFT, 110);
		lan_list_->InsertColumn(2, _("Address"), wxLIST_FORMAT_LEFT, 140);
		lan_list_->InsertColumn(3, _("Peers"), wxLIST_FORMAT_LEFT, 60);
		lan_box->Add(lan_list_, 1, wxEXPAND | wxALL, 4);
		main_sizer->Add(lan_box, 1, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, 8);

		auto *btns = CreateStdDialogButtonSizer(wxOK | wxCANCEL);
		if (auto *ok_btn = dynamic_cast<wxButton *>(FindWindow(wxID_OK)))
			ok_btn->SetLabel(_("Join Room"));
		main_sizer->Add(btns, 0, wxEXPAND | wxALL, 8);

		SetSizerAndFit(main_sizer);
		CenterOnParent();

		PreFillFromClipboard();

		discovery_ = std::make_unique<LanDiscovery>();
		auto alive = alive_;
		discovery_->StartListening([this, alive](DiscoveredLanRoom const& room) {
			agi::dispatch::Main().Async([this, alive, room]() {
				if (!alive->load()) return;
				bool updated = false;
				for (auto &d : discovered_) {
					if (d.ip == room.ip && d.port == room.port) {
						d = room;
						updated = true;
						break;
					}
				}
				if (!updated) discovered_.push_back(room);
				RefreshLanList();
			});
		});

		lan_list_->Bind(wxEVT_LIST_ITEM_ACTIVATED, &DialogCollabJoin::OnLanActivated, this);
		Bind(wxEVT_BUTTON, &DialogCollabJoin::OnJoin, this, wxID_OK);
	}

	~DialogCollabJoin() override {
		alive_->store(false);
		if (discovery_) discovery_->Stop();
	}
};

} // namespace

void ShowCollabJoinDialog(agi::Context *c) {
	if (!c || !c->collab) return;
	if (c->collab->IsActive()) {
		ShowCollabPanel(c);
		return;
	}
	DialogCollabJoin dlg(c);
	dlg.ShowModal();
}
