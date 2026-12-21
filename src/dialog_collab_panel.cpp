#include "dialog_collab_panel.h"

#include "collab_controller.h"
#include "compat.h"
#include "dialog_manager.h"
#include "dialogs.h"
#include "include/aegisub/context.h"

#include <wx/button.h>
#include <wx/checkbox.h>
#include <wx/choice.h>
#include <wx/clipbrd.h>
#include <wx/filedlg.h>
#include <wx/image.h>
#include <wx/intl.h>
#include <wx/listctrl.h>
#include <wx/msgdlg.h>
#include <wx/mstream.h>
#include <wx/scrolwin.h>
#include <wx/sizer.h>
#include <wx/spinctrl.h>
#include <wx/statbmp.h>
#include <wx/statbox.h>
#include <wx/stattext.h>
#include <wx/textctrl.h>
#include <wx/utils.h>

namespace {

using namespace agi::collab;

void CopyToClipboard(wxString const& txt) {
	if (wxTheClipboard->Open()) {
		wxTheClipboard->SetData(new wxTextDataObject(txt));
		wxTheClipboard->Close();
	}
}

struct PermDef {
	uint32_t bit;
	const char *label;
};

static constexpr PermDef kPermDefs[] = {
	{ PERM_EDIT_TEXT,       "Edit Subtitle Text" },
	{ PERM_EDIT_TIME,       "Edit Timestamps (Start/End)" },
	{ PERM_EDIT_META,       "Edit Line Metadata (Style/Actor/Layer/Effect)" },
	{ PERM_ADD_DEL_LINES,   "Insert / Delete / Split Lines" },
	{ PERM_REORDER_LINES,   "Reorder / Sort Lines" },
	{ PERM_EDIT_STYLES,     "Edit Styles ([V4+ Styles])" },
	{ PERM_EDIT_SCRIPTINFO, "Edit Script Info / Resolution" },
	{ PERM_BULK_OPS,        "Allow Bulk Edits (> threshold)" },
	{ PERM_LOCK_LINES,      "Claim / Lock Lines" },
	{ PERM_MANAGE_MEMBERS,  "Manage Members & Force Unlock" },
};

class DialogEditMemberPerms final : public wxDialog {
	wxChoice *role_choice_;
	std::vector<wxCheckBox *> perm_cbs_;

	static constexpr Role kRoles[] = { Role::CoHost, Role::Editor, Role::Timer, Role::Translator, Role::Typesetter, Role::Viewer };

	void ApplyRoleSelection() {
		int idx = role_choice_->GetSelection();
		if (idx < 0 || idx >= 6) return;
		uint32_t mask = DefaultPermMaskForRole(kRoles[idx]);
		for (size_t i = 0; i < perm_cbs_.size(); ++i)
			perm_cbs_[i]->SetValue((mask & kPermDefs[i].bit) != 0);
	}

public:
	DialogEditMemberPerms(wxWindow *parent, wxString const& title, Role initial_role, uint32_t initial_mask)
	: wxDialog(parent, wxID_ANY, title)
	{
		auto *sizer = new wxBoxSizer(wxVERTICAL);
		auto *row = new wxBoxSizer(wxHORIZONTAL);
		row->Add(new wxStaticText(this, wxID_ANY, _("Role Preset:")), 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 8);
		wxArrayString names;
		names.Add(_("Co-Host / Admin"));
		names.Add(_("Editor"));
		names.Add(_("Timer"));
		names.Add(_("Translator / Proofreader"));
		names.Add(_("Typesetter"));
		names.Add(_("Viewer (Read-only)"));
		role_choice_ = new wxChoice(this, wxID_ANY, wxDefaultPosition, wxDefaultSize, names);
		int sel = 1;
		for (int i = 0; i < 6; ++i) if (kRoles[i] == initial_role) sel = i;
		role_choice_->SetSelection(sel);
		row->Add(role_choice_, 1, wxEXPAND);
		sizer->Add(row, 0, wxEXPAND | wxALL, 8);

		auto *pbox = new wxStaticBoxSizer(wxVERTICAL, this, _("Fine-Grained Permissions"));
		for (auto const& pd : kPermDefs) {
			auto *cb = new wxCheckBox(this, wxID_ANY, wxGetTranslation(to_wx(pd.label)));
			cb->SetValue((initial_mask & pd.bit) != 0);
			pbox->Add(cb, 0, wxALL, 3);
			perm_cbs_.push_back(cb);
		}
		sizer->Add(pbox, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, 8);
		sizer->Add(CreateStdDialogButtonSizer(wxOK | wxCANCEL), 0, wxEXPAND | wxALL, 8);
		SetSizerAndFit(sizer);
		CenterOnParent();

		role_choice_->Bind(wxEVT_CHOICE, [this](wxCommandEvent &) { ApplyRoleSelection(); });
	}

	Role SelectedRole() const {
		int idx = role_choice_->GetSelection();
		return (idx >= 0 && idx < 6) ? kRoles[idx] : Role::Viewer;
	}

	uint32_t SelectedMask() const {
		uint32_t mask = 0;
		for (size_t i = 0; i < perm_cbs_.size(); ++i)
			if (perm_cbs_[i]->GetValue()) mask |= kPermDefs[i].bit;
		return mask;
	}
};

class DialogIssueInvite final : public wxDialog {
	wxTextCtrl *label_ctrl_;
	wxTextCtrl *custom_code_ctrl_;
	wxChoice *role_choice_;
	wxSpinCtrl *max_uses_ctrl_;
	wxSpinCtrl *exp_min_ctrl_;
	std::vector<wxCheckBox *> perm_cbs_;
	static constexpr Role kRoles[] = { Role::Editor, Role::Timer, Role::Translator, Role::Typesetter, Role::CoHost, Role::Viewer };

	void ApplyRoleSelection() {
		int idx = role_choice_->GetSelection();
		if (idx < 0 || idx >= 6) return;
		uint32_t mask = DefaultPermMaskForRole(kRoles[idx]);
		for (size_t i = 0; i < perm_cbs_.size(); ++i)
			perm_cbs_[i]->SetValue((mask & kPermDefs[i].bit) != 0);
	}

public:
	explicit DialogIssueInvite(wxWindow *parent)
	: wxDialog(parent, wxID_ANY, _("Issue Single-Use Invite Code"))
	{
		auto *sizer = new wxBoxSizer(wxVERTICAL);
		auto *fg = new wxFlexGridSizer(2, 6, 8);
		fg->AddGrowableCol(1, 1);

		fg->Add(new wxStaticText(this, wxID_ANY, _("Collaborator Label:")), 0, wxALIGN_CENTER_VERTICAL);
		label_ctrl_ = new wxTextCtrl(this, wxID_ANY, "", wxDefaultPosition, wxSize(260, -1));
		label_ctrl_->SetHint(_("e.g. Timer - Alex"));
		fg->Add(label_ctrl_, 1, wxEXPAND);

		fg->Add(new wxStaticText(this, wxID_ANY, _("Custom Code (optional):")), 0, wxALIGN_CENTER_VERTICAL);
		custom_code_ctrl_ = new wxTextCtrl(this, wxID_ANY, "");
		custom_code_ctrl_->SetHint(_("Leave empty to auto-generate SGMY-XXXX-XXXX"));
		fg->Add(custom_code_ctrl_, 1, wxEXPAND);

		fg->Add(new wxStaticText(this, wxID_ANY, _("Assigned Role:")), 0, wxALIGN_CENTER_VERTICAL);
		wxArrayString names;
		names.Add(_("Editor"));
		names.Add(_("Timer"));
		names.Add(_("Translator / Proofreader"));
		names.Add(_("Typesetter"));
		names.Add(_("Co-Host / Admin"));
		names.Add(_("Viewer (Read-only)"));
		role_choice_ = new wxChoice(this, wxID_ANY, wxDefaultPosition, wxDefaultSize, names);
		role_choice_->SetSelection(0);
		fg->Add(role_choice_, 1, wxEXPAND);

		fg->Add(new wxStaticText(this, wxID_ANY, _("Max Uses (1 = single person):")), 0, wxALIGN_CENTER_VERTICAL);
		max_uses_ctrl_ = new wxSpinCtrl(this, wxID_ANY, "1", wxDefaultPosition, wxDefaultSize, wxSP_ARROW_KEYS, 1, 16, 1);
		fg->Add(max_uses_ctrl_, 0);

		fg->Add(new wxStaticText(this, wxID_ANY, _("Expires (minutes, 0 = none):")), 0, wxALIGN_CENTER_VERTICAL);
		exp_min_ctrl_ = new wxSpinCtrl(this, wxID_ANY, "1440", wxDefaultPosition, wxDefaultSize, wxSP_ARROW_KEYS, 0, 43200, 1440);
		fg->Add(exp_min_ctrl_, 0);

		sizer->Add(fg, 0, wxEXPAND | wxALL, 8);

		auto *pbox = new wxStaticBoxSizer(wxVERTICAL, this, _("Bound Permissions"));
		for (auto const& pd : kPermDefs) {
			auto *cb = new wxCheckBox(this, wxID_ANY, wxGetTranslation(to_wx(pd.label)));
			pbox->Add(cb, 0, wxALL, 2);
			perm_cbs_.push_back(cb);
		}
		sizer->Add(pbox, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, 8);
		sizer->Add(CreateStdDialogButtonSizer(wxOK | wxCANCEL), 0, wxEXPAND | wxALL, 8);
		SetSizerAndFit(sizer);
		CenterOnParent();

		role_choice_->Bind(wxEVT_CHOICE, [this](wxCommandEvent &) { ApplyRoleSelection(); });
		ApplyRoleSelection();
	}

	std::string Label() const { return from_wx(label_ctrl_->GetValue().Trim(true).Trim(false)); }
	std::string CustomCode() const { return from_wx(custom_code_ctrl_->GetValue().Trim(true).Trim(false)); }
	Role SelectedRole() const { return kRoles[role_choice_->GetSelection()]; }
	int MaxUses() const { return max_uses_ctrl_->GetValue(); }
	int ExpiresMin() const { return exp_min_ctrl_->GetValue(); }
	uint32_t SelectedMask() const {
		uint32_t m = 0;
		for (size_t i = 0; i < perm_cbs_.size(); ++i)
			if (perm_cbs_[i]->GetValue()) m |= kPermDefs[i].bit;
		return m;
	}
};

class DialogCollabHistory final : public wxDialog {
	agi::Context *c_;
	wxChoice *peer_filter_;
	wxListCtrl *list_;
	std::vector<uint32_t> filter_peer_ids_;
	std::vector<uint64_t> row_uids_;

	void Reload() {
		int sel = peer_filter_->GetSelection();
		uint32_t target_pid = (sel >= 0 && static_cast<size_t>(sel) < filter_peer_ids_.size()) ? filter_peer_ids_[static_cast<size_t>(sel)] : 0;
		auto recs = c_->collab->EditHistoryForPeer(target_pid);

		list_->DeleteAllItems();
		row_uids_.clear();
		for (auto it = recs.rbegin(); it != recs.rend(); ++it) {
			long idx = list_->InsertItem(list_->GetItemCount(), wxString::Format("r%llu", static_cast<unsigned long long>(it->rev)));
			list_->SetItem(idx, 1, to_wx(it->author_name));
			list_->SetItem(idx, 2, it->row_index >= 0 ? wxString::Format("#%d", it->row_index + 1) : wxString("-"));
			list_->SetItem(idx, 3, to_wx(it->change_type));
			list_->SetItem(idx, 4, to_wx(it->before_preview));
			list_->SetItem(idx, 5, to_wx(it->after_preview));
			row_uids_.push_back(it->line_uid);
		}
	}

public:
	DialogCollabHistory(wxWindow *parent, agi::Context *c, uint32_t initial_peer_id)
	: wxDialog(parent, wxID_ANY, _("Collaborator Edit History"), wxDefaultPosition, wxSize(760, 440), wxDEFAULT_DIALOG_STYLE | wxRESIZE_BORDER)
	, c_(c)
	{
		auto *root = new wxBoxSizer(wxVERTICAL);
		auto *top = new wxBoxSizer(wxHORIZONTAL);
		top->Add(new wxStaticText(this, wxID_ANY, _("Filter Collaborator:")), 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 8);
		wxArrayString names;
		names.Add(_("All Collaborators"));
		filter_peer_ids_.push_back(0);
		int initial_sel = 0;
		for (auto const& m : c->collab->Members()) {
			names.Add(to_wx(m.nickname));
			filter_peer_ids_.push_back(m.peer_id);
			if (m.peer_id == initial_peer_id)
				initial_sel = static_cast<int>(filter_peer_ids_.size()) - 1;
		}
		peer_filter_ = new wxChoice(this, wxID_ANY, wxDefaultPosition, wxDefaultSize, names);
		peer_filter_->SetSelection(initial_sel);
		auto *refresh_btn = new wxButton(this, wxID_ANY, _("Refresh"));
		top->Add(peer_filter_, 1, wxEXPAND | wxRIGHT, 8);
		top->Add(refresh_btn, 0);
		root->Add(top, 0, wxEXPAND | wxALL, 8);

		list_ = new wxListCtrl(this, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxLC_REPORT | wxLC_SINGLE_SEL);
		list_->InsertColumn(0, _("Rev"), wxLIST_FORMAT_LEFT, 55);
		list_->InsertColumn(1, _("Collaborator"), wxLIST_FORMAT_LEFT, 110);
		list_->InsertColumn(2, _("Line"), wxLIST_FORMAT_LEFT, 55);
		list_->InsertColumn(3, _("Type"), wxLIST_FORMAT_LEFT, 80);
		list_->InsertColumn(4, _("Before"), wxLIST_FORMAT_LEFT, 210);
		list_->InsertColumn(5, _("After"), wxLIST_FORMAT_LEFT, 220);
		root->Add(list_, 1, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, 8);

		auto *hint = new wxStaticText(this, wxID_ANY, _("Tip: Double-click any record to jump directly to that subtitle line."));
		root->Add(hint, 0, wxLEFT | wxRIGHT | wxBOTTOM, 8);
		root->Add(CreateStdDialogButtonSizer(wxCLOSE), 0, wxEXPAND | wxALL, 6);
		SetSizer(root);
		CenterOnParent();

		peer_filter_->Bind(wxEVT_CHOICE, [this](wxCommandEvent &) { Reload(); });
		refresh_btn->Bind(wxEVT_BUTTON, [this](wxCommandEvent &) { Reload(); });
		list_->Bind(wxEVT_LIST_ITEM_ACTIVATED, [this](wxListEvent &evt) {
			long idx = evt.GetIndex();
			if (idx >= 0 && static_cast<size_t>(idx) < row_uids_.size())
				c_->collab->JumpToLineUid(row_uids_[static_cast<size_t>(idx)]);
		});
		Reload();
	}
};

class DialogCollabImages final : public wxDialog {
	agi::Context *c_;
	wxChoice *img_choice_;
	wxStaticText *meta_label_;
	wxScrolledWindow *scroll_;
	wxStaticBitmap *bmp_ctrl_;

	void ShowSelected() {
		auto const& imgs = c_->collab->SharedImages();
		int idx = img_choice_->GetSelection();
		if (idx < 0 || static_cast<size_t>(idx) >= imgs.size()) return;
		auto const& rec = imgs[static_cast<size_t>(idx)];
		meta_label_->SetLabel(wxString::Format("#%llu  |  %s  |  %dx%d",
			static_cast<unsigned long long>(rec.id), to_wx(rec.sender_name), rec.width, rec.height));
		wxMemoryInputStream mis(rec.jpeg_bytes.data(), rec.jpeg_bytes.size());
		wxImage im;
		if (im.LoadFile(mis, wxBITMAP_TYPE_JPEG) && im.IsOk()) {
			int mw = 760, mh = 500;
			if (im.GetWidth() > mw || im.GetHeight() > mh) {
				double s = std::min(double(mw) / im.GetWidth(), double(mh) / im.GetHeight());
				im.Rescale(std::max(1, int(im.GetWidth() * s)), std::max(1, int(im.GetHeight() * s)), wxIMAGE_QUALITY_HIGH);
			}
			bmp_ctrl_->SetBitmap(wxBitmap(im));
			scroll_->FitInside();
			Layout();
		}
	}

public:
	DialogCollabImages(wxWindow *parent, agi::Context *c)
	: wxDialog(parent, wxID_ANY, _("Shared Collaboration Images (RAM-only)"), wxDefaultPosition, wxSize(820, 600), wxDEFAULT_DIALOG_STYLE | wxRESIZE_BORDER)
	, c_(c)
	{
		auto *root = new wxBoxSizer(wxVERTICAL);
		auto *top = new wxBoxSizer(wxHORIZONTAL);
		top->Add(new wxStaticText(this, wxID_ANY, _("Image:")), 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 6);
		wxArrayString items;
		auto const& imgs = c->collab->SharedImages();
		for (auto const& rec : imgs) {
			items.Add(wxString::Format("#%llu - %s (%dx%d)",
				static_cast<unsigned long long>(rec.id), to_wx(rec.sender_name), rec.width, rec.height));
		}
		img_choice_ = new wxChoice(this, wxID_ANY, wxDefaultPosition, wxDefaultSize, items);
		if (!items.empty()) img_choice_->SetSelection(static_cast<int>(items.size()) - 1);
		top->Add(img_choice_, 1, wxEXPAND);
		root->Add(top, 0, wxEXPAND | wxALL, 8);

		meta_label_ = new wxStaticText(this, wxID_ANY, "");
		root->Add(meta_label_, 0, wxLEFT | wxRIGHT | wxBOTTOM, 6);

		scroll_ = new wxScrolledWindow(this, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxHSCROLL | wxVSCROLL);
		scroll_->SetScrollRate(10, 10);
		auto *sb = new wxBoxSizer(wxVERTICAL);
		bmp_ctrl_ = new wxStaticBitmap(scroll_, wxID_ANY, wxNullBitmap);
		sb->Add(bmp_ctrl_, 1, wxALIGN_CENTER | wxALL, 8);
		scroll_->SetSizer(sb);
		root->Add(scroll_, 1, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, 8);

		root->Add(CreateStdDialogButtonSizer(wxCLOSE), 0, wxEXPAND | wxALL, 6);
		SetSizer(root);
		CenterOnParent();

		img_choice_->Bind(wxEVT_CHOICE, [this](wxCommandEvent &) { ShowSelected(); });
		ShowSelected();
	}
};

} // namespace

DialogCollaboration::DialogCollaboration(agi::Context *c)
: wxDialog(c->parent, wxID_ANY, _("Real-time Collaboration Panel"), wxDefaultPosition, wxDefaultSize, wxDEFAULT_DIALOG_STYLE | wxRESIZE_BORDER)
, c_(c)
{
	auto *root = new wxBoxSizer(wxVERTICAL);

	// 1. Room status & sharing
	auto *info_box = new wxStaticBoxSizer(wxVERTICAL, this, _("Session & Sharing"));
	auto *status_row = new wxBoxSizer(wxHORIZONTAL);
	status_label_ = new wxStaticText(this, wxID_ANY, _("Not connected"));
	auto *quick_host_btn = new wxButton(this, wxID_ANY, _("Start Room..."));
	auto *quick_join_btn = new wxButton(this, wxID_ANY, _("Join Room..."));
	status_row->Add(status_label_, 1, wxALIGN_CENTER_VERTICAL | wxRIGHT, 8);
	status_row->Add(quick_host_btn, 0, wxRIGHT, 6);
	status_row->Add(quick_join_btn, 0);
	info_box->Add(status_row, 0, wxEXPAND | wxALL, 4);

	share_link_ctrl_ = new wxTextCtrl(this, wxID_ANY, "", wxDefaultPosition, wxDefaultSize, wxTE_READONLY);
	info_box->Add(share_link_ctrl_, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, 4);

	auto *share_btns = new wxBoxSizer(wxHORIZONTAL);
	copy_web_btn_ = new wxButton(this, wxID_ANY, _("Copy Share Link"));
	copy_uri_btn_ = new wxButton(this, wxID_ANY, _("Copy Direct URI"));
	issue_invite_btn_ = new wxButton(this, wxID_ANY, _("Issue Single-Use Invite..."));
	share_btns->Add(copy_web_btn_, 0, wxRIGHT, 6);
	share_btns->Add(copy_uri_btn_, 0, wxRIGHT, 6);
	share_btns->Add(issue_invite_btn_, 0);
	info_box->Add(share_btns, 0, wxLEFT | wxRIGHT | wxBOTTOM, 4);

	auto *pol_row = new wxBoxSizer(wxHORIZONTAL);
	freeze_cb_ = new wxCheckBox(this, wxID_ANY, _("Freeze Doc (Read-only)"));
	link_cb_ = new wxCheckBox(this, wxID_ANY, _("Allow Share Link"));
	approval_cb_ = new wxCheckBox(this, wxID_ANY, _("Require Approval"));
	pol_row->Add(freeze_cb_, 0, wxRIGHT, 10);
	pol_row->Add(link_cb_, 0, wxRIGHT, 10);
	pol_row->Add(approval_cb_, 0);
	info_box->Add(pol_row, 0, wxLEFT | wxRIGHT | wxBOTTOM, 4);
	root->Add(info_box, 0, wxEXPAND | wxALL, 6);

	// 2. Members & Permissions
	auto *mem_box = new wxStaticBoxSizer(wxVERTICAL, this, _("Collaborators & Permissions"));
	members_list_ = new wxListCtrl(this, wxID_ANY, wxDefaultPosition, FromDIP(wxSize(-1, 150)), wxLC_REPORT | wxLC_SINGLE_SEL);
	members_list_->SetMinSize(FromDIP(wxSize(-1, 140)));
	members_list_->InsertColumn(0, _("Peer"), wxLIST_FORMAT_LEFT, FromDIP(180));
	members_list_->InsertColumn(1, _("Role"), wxLIST_FORMAT_LEFT, FromDIP(110));
	members_list_->InsertColumn(2, _("Active Line"), wxLIST_FORMAT_LEFT, FromDIP(95));
	members_list_->InsertColumn(3, _("Status"), wxLIST_FORMAT_LEFT, FromDIP(130));
	mem_box->Add(members_list_, 1, wxEXPAND | wxALL, 4);

	auto *mem_btns1 = new wxBoxSizer(wxHORIZONTAL);
	jump_btn_ = new wxButton(this, wxID_ANY, _("Jump"));
	follow_btn_ = new wxButton(this, wxID_ANY, _("Follow"));
	auto *edits_btn = new wxButton(this, wxID_ANY, _("View Edits..."));
	mem_btns1->Add(jump_btn_, 0, wxRIGHT, 6);
	mem_btns1->Add(follow_btn_, 0, wxRIGHT, 6);
	mem_btns1->Add(edits_btn, 0);
	mem_box->Add(mem_btns1, 0, wxLEFT | wxRIGHT | wxBOTTOM, 4);

	auto *mem_btns2 = new wxBoxSizer(wxHORIZONTAL);
	perms_btn_ = new wxButton(this, wxID_ANY, _("Permissions..."));
	approve_btn_ = new wxButton(this, wxID_ANY, _("Approve"));
	kick_btn_ = new wxButton(this, wxID_ANY, _("Kick"));
	transfer_btn_ = new wxButton(this, wxID_ANY, _("Make Host"));
	mem_btns2->Add(perms_btn_, 0, wxRIGHT, 6);
	mem_btns2->Add(approve_btn_, 0, wxRIGHT, 6);
	mem_btns2->Add(kick_btn_, 0, wxRIGHT, 6);
	mem_btns2->Add(transfer_btn_, 0);
	mem_box->Add(mem_btns2, 0, wxLEFT | wxRIGHT | wxBOTTOM, 4);
	root->Add(mem_box, 1, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, 6);

	// 3. Line Locks & Save Local Copy
	auto *lock_row = new wxBoxSizer(wxHORIZONTAL);
	auto *lock_btn = new wxButton(this, wxID_ANY, _("Lock Selected Lines"));
	auto *unlock_btn = new wxButton(this, wxID_ANY, _("Unlock Selected Lines"));
	auto *save_copy_btn = new wxButton(this, wxID_ANY, _("Save Local Copy..."));
	auto *leave_btn = new wxButton(this, wxID_ANY, _("Disconnect / Stop Sharing"));
	lock_row->Add(lock_btn, 0, wxRIGHT, 6);
	lock_row->Add(unlock_btn, 0, wxRIGHT, 6);
	lock_row->Add(save_copy_btn, 0, wxRIGHT, 6);
	lock_row->AddStretchSpacer(1);
	lock_row->Add(leave_btn, 0);
	root->Add(lock_row, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, 6);

	// 4. Activity & Chat
	auto *chat_box = new wxStaticBoxSizer(wxVERTICAL, this, _("Activity & Chat"));
	chat_log_ = new wxTextCtrl(this, wxID_ANY, "", wxDefaultPosition, FromDIP(wxSize(-1, 135)), wxTE_MULTILINE | wxTE_READONLY);
	chat_log_->SetMinSize(FromDIP(wxSize(-1, 120)));
	chat_box->Add(chat_log_, 1, wxEXPAND | wxALL, 4);
	auto *send_row = new wxBoxSizer(wxHORIZONTAL);
	chat_input_ = new wxTextCtrl(this, wxID_ANY, "", wxDefaultPosition, wxDefaultSize, wxTE_PROCESS_ENTER);
	chat_input_->SetMaxLength(4000);
	chat_input_->SetHint(_("Send plain text message to collaborators..."));
	auto *send_btn = new wxButton(this, wxID_ANY, _("Send"));
	send_img_btn_ = new wxButton(this, wxID_ANY, _("Send Image..."));
	view_img_btn_ = new wxButton(this, wxID_ANY, _("View Images"));
	voice_btn_ = new wxButton(this, wxID_ANY, _("P2P Voice..."));
	send_row->Add(chat_input_, 1, wxEXPAND | wxRIGHT, 6);
	send_row->Add(send_btn, 0, wxRIGHT, 6);
	send_row->Add(send_img_btn_, 0, wxRIGHT, 6);
	send_row->Add(view_img_btn_, 0, wxRIGHT, 6);
	send_row->Add(voice_btn_, 0);
	chat_box->Add(send_row, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, 4);
	root->Add(chat_box, 1, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, 6);

	SetSizerAndFit(root);
	SetMinSize(FromDIP(wxSize(680, 620)));
	SetSize(FromDIP(wxSize(720, 660)));

	quick_host_btn->Bind(wxEVT_BUTTON, [this](wxCommandEvent &) { ShowCollabHostDialog(c_); });
	quick_join_btn->Bind(wxEVT_BUTTON, [this](wxCommandEvent &) { ShowCollabJoinDialog(c_); });

	BindConnection(c_->collab->AddStateListener(&DialogCollaboration::RefreshAll, this));
	BindConnection(c_->collab->AddPresenceListener(&DialogCollaboration::RefreshAll, this));
	BindConnection(c_->collab->AddChatListener(&DialogCollaboration::OnChatReceived, this));

	copy_reset_timer_.Bind(wxEVT_TIMER, [this](wxTimerEvent &) {
		copy_web_btn_->SetLabel(_("Copy Share Link"));
		copy_uri_btn_->SetLabel(_("Copy Direct URI"));
	});

	copy_web_btn_->Bind(wxEVT_BUTTON, [this](wxCommandEvent &) {
		CopyToClipboard(to_wx(c_->collab->GetShareWebLink()));
		FlashCopied(copy_web_btn_);
	});
	copy_uri_btn_->Bind(wxEVT_BUTTON, [this](wxCommandEvent &) {
		CopyToClipboard(to_wx(c_->collab->GetShareProtocolUri()));
		FlashCopied(copy_uri_btn_);
	});
	issue_invite_btn_->Bind(wxEVT_BUTTON, [this](wxCommandEvent &) {
		DialogIssueInvite dlg(this);
		if (dlg.ShowModal() != wxID_OK) return;
		std::string plain_code, err;
		if (!c_->collab->IssueSingleUseInvite(dlg.Label(), dlg.CustomCode(), dlg.SelectedRole(), dlg.SelectedMask(), dlg.MaxUses(), dlg.ExpiresMin(), plain_code, err)) {
			wxMessageBox(to_wx(err), _("Issue Invite Failed"), wxOK | wxICON_ERROR, this);
			return;
		}
		CopyToClipboard(to_wx(plain_code));
		wxMessageBox(
			_("Single-use invite code issued and copied to clipboard:\n\n") + to_wx(plain_code) +
			_("\n\nSend this short code directly to your collaborator (no website link needed)."),
			_("Invite Code Issued"), wxOK | wxICON_INFORMATION, this);
	});

	freeze_cb_->Bind(wxEVT_CHECKBOX, [this](wxCommandEvent &) { c_->collab->SetGlobalFrozen(freeze_cb_->GetValue()); });
	link_cb_->Bind(wxEVT_CHECKBOX, [this](wxCommandEvent &) { c_->collab->SetLinkEnabled(link_cb_->GetValue()); });
	approval_cb_->Bind(wxEVT_CHECKBOX, [this](wxCommandEvent &) { c_->collab->SetApprovalRequired(approval_cb_->GetValue()); });

	jump_btn_->Bind(wxEVT_BUTTON, [this](wxCommandEvent &) {
		if (uint32_t pid = SelectedPeerId()) c_->collab->JumpToPeer(pid);
	});
	follow_btn_->Bind(wxEVT_BUTTON, [this](wxCommandEvent &) {
		if (uint32_t pid = SelectedPeerId()) c_->collab->SetFollowPeer(pid);
	});
	edits_btn->Bind(wxEVT_BUTTON, [this](wxCommandEvent &) {
		DialogCollabHistory dlg(this, c_, SelectedPeerId());
		dlg.ShowModal();
	});
	members_list_->Bind(wxEVT_LIST_ITEM_ACTIVATED, [this](wxListEvent &) {
		DialogCollabHistory dlg(this, c_, SelectedPeerId());
		dlg.ShowModal();
	});
	perms_btn_->Bind(wxEVT_BUTTON, [this](wxCommandEvent &) {
		uint32_t pid = SelectedPeerId();
		if (!pid) return;
		for (auto const& m : c_->collab->Members()) {
			if (m.peer_id == pid && !m.is_host) {
				DialogEditMemberPerms dlg(this, _("Edit Permissions: ") + to_wx(m.nickname), m.role, m.perm_mask);
				if (dlg.ShowModal() == wxID_OK)
					c_->collab->SetMemberRoleAndPerms(pid, dlg.SelectedRole(), dlg.SelectedMask());
				break;
			}
		}
	});
	approve_btn_->Bind(wxEVT_BUTTON, [this](wxCommandEvent &) {
		if (uint32_t pid = SelectedPeerId()) c_->collab->ApprovePendingPeer(pid, true);
	});
	kick_btn_->Bind(wxEVT_BUTTON, [this](wxCommandEvent &) {
		if (uint32_t pid = SelectedPeerId()) c_->collab->KickMember(pid);
	});
	transfer_btn_->Bind(wxEVT_BUTTON, [this](wxCommandEvent &) {
		if (uint32_t pid = SelectedPeerId()) c_->collab->TransferHost(pid);
	});

	lock_btn->Bind(wxEVT_BUTTON, [this](wxCommandEvent &) { c_->collab->LockSelectedLines(); });
	unlock_btn->Bind(wxEVT_BUTTON, [this](wxCommandEvent &) { c_->collab->UnlockSelectedLines(); });
	save_copy_btn->Bind(wxEVT_BUTTON, [this](wxCommandEvent &) {
		wxString def_name = to_wx(c_->collab->ProjectName().empty() ? "collab_copy" : c_->collab->ProjectName()) + "_copy.ass";
		wxFileDialog fd(this, _("Save Local Copy of Collaborative Subtitles"), "", def_name,
			_("Advanced Substation Alpha (*.ass)|*.ass"), wxFD_SAVE | wxFD_OVERWRITE_PROMPT);
		if (fd.ShowModal() != wxID_OK) return;
		std::string err;
		if (c_->collab->SaveLocalCopy(from_wx(fd.GetPath()), err)) {
			wxMessageBox(_("Local copy saved successfully (without affecting the shared room)."), _("Save Local Copy"), wxOK | wxICON_INFORMATION, this);
		} else {
			wxMessageBox(to_wx(err), _("Save Local Copy Failed"), wxOK | wxICON_ERROR, this);
		}
	});
	leave_btn->Bind(wxEVT_BUTTON, [this](wxCommandEvent &) { c_->collab->Leave("User disconnected"); });

	auto do_send = [this]() {
		std::string txt = from_wx(chat_input_->GetValue().Trim(true).Trim(false));
		if (txt.empty()) return;
		c_->collab->SendChat(txt);
		chat_input_->Clear();
	};
	send_btn->Bind(wxEVT_BUTTON, [do_send](wxCommandEvent &) { do_send(); });
	chat_input_->Bind(wxEVT_TEXT_ENTER, [do_send](wxCommandEvent &) { do_send(); });

	send_img_btn_->Bind(wxEVT_BUTTON, [this](wxCommandEvent &) {
		wxFileDialog fd(this, _("Select Image to Share (E2EE, Zero Server Storage)"), "", "",
			_("Images (*.png;*.jpg;*.jpeg)|*.png;*.jpg;*.jpeg"), wxFD_OPEN | wxFD_FILE_MUST_EXIST);
		if (fd.ShowModal() != wxID_OK) return;
		std::string err;
		if (!c_->collab->SendChatImage(from_wx(fd.GetPath()), err)) {
			wxMessageBox(to_wx(err), _("Send Image Failed"), wxOK | wxICON_ERROR, this);
		}
	});
	view_img_btn_->Bind(wxEVT_BUTTON, [this](wxCommandEvent &) {
		if (c_->collab->SharedImages().empty()) return;
		DialogCollabImages dlg(this, c_);
		dlg.ShowModal();
	});
	voice_btn_->Bind(wxEVT_BUTTON, [this](wxCommandEvent &) {
		std::string url = c_->collab->GetVoiceRoomUrl();
		if (!url.empty()) wxLaunchDefaultBrowser(to_wx(url));
	});
	Bind(wxEVT_ACTIVATE, [this](wxActivateEvent &evt) {
		if (evt.GetActive()) c_->collab->ClearUnreadMessages();
		evt.Skip();
	});

	// Populate existing chat history
	for (auto const& cm : c_->collab->ChatHistory())
		OnChatReceived(cm);
	c_->collab->ClearUnreadMessages();
	RefreshAll();
}

void DialogCollaboration::FlashCopied(wxButton *btn) {
	copy_web_btn_->SetLabel(_("Copy Share Link"));
	copy_uri_btn_->SetLabel(_("Copy Direct URI"));
	if (btn) btn->SetLabel(_("Copied!"));
	copy_reset_timer_.StartOnce(1500);
}

uint32_t DialogCollaboration::SelectedPeerId() const {
	long sel = members_list_->GetNextItem(-1, wxLIST_NEXT_ALL, wxLIST_STATE_SELECTED);
	if (sel < 0) return 0;
	return static_cast<uint32_t>(members_list_->GetItemData(sel));
}

void DialogCollaboration::RefreshAll() {
	auto &cc = *c_->collab;
	bool active = cc.IsActive();
	bool is_host = cc.IsHost();

	status_label_->SetLabel(active ? cc.GetStatusBarText() : _("Offline - Start or Join a collaboration room from the Collaboration menu."));
	size_t unread = cc.UnreadMessageCount();
	SetTitle(unread > 0
		? wxString::Format("[%zu] ", unread) + _("Real-time Collaboration Panel")
		: _("Real-time Collaboration Panel"));
	share_link_ctrl_->SetValue(active ? to_wx(cc.GetShareWebLink()) : wxString());
	copy_web_btn_->Enable(active && !cc.GetShareWebLink().empty());
	copy_uri_btn_->Enable(active && !cc.GetShareProtocolUri().empty());
	issue_invite_btn_->Enable(active && is_host);
	send_img_btn_->Enable(active && cc.State() == ConnectionState::Connected);
	view_img_btn_->Enable(!cc.SharedImages().empty());
	voice_btn_->Enable(active && !cc.GetVoiceRoomUrl().empty());

	freeze_cb_->Enable(active && is_host);
	link_cb_->Enable(active && is_host);
	approval_cb_->Enable(active && is_host);
	freeze_cb_->SetValue(cc.Policy().global_frozen);
	link_cb_->SetValue(cc.Policy().link_enabled);
	approval_cb_->SetValue(cc.Policy().approval_required);

	perms_btn_->Enable(active && is_host);
	approve_btn_->Enable(active && is_host);
	kick_btn_->Enable(active && is_host);
	transfer_btn_->Enable(active && cc.Mode() == SessionMode::RelayHost);

	uint32_t prev_sel = SelectedPeerId();
	members_list_->DeleteAllItems();
	auto members = cc.Members();
	for (size_t i = 0; i < members.size(); ++i) {
		auto const& m = members[i];
		wxString name = to_wx(m.nickname);
		if (m.is_self) name += _(" (You)");
		if (m.is_host) name += " [Host]";
		long idx = members_list_->InsertItem(static_cast<long>(i), name);
		members_list_->SetItemData(idx, static_cast<long>(m.peer_id));
		members_list_->SetItem(idx, 1, to_wx(RoleToString(m.role)));
		members_list_->SetItem(idx, 2, m.active_row >= 0 ? wxString::Format("#%d", m.active_row + 1) : wxString("-"));
		wxString st = m.pending_approval ? _("Waiting Approval") : (cc.FollowedPeerId() == m.peer_id ? _("Following") : _("Online"));
		members_list_->SetItem(idx, 3, st);
		if (m.peer_id == prev_sel)
			members_list_->SetItemState(idx, wxLIST_STATE_SELECTED, wxLIST_STATE_SELECTED);
	}
}

void DialogCollaboration::OnChatReceived(ChatMessage const& msg) {
	wxString line = msg.is_system
		? ("[System] " + to_wx(msg.text) + "\n")
		: (to_wx(msg.sender_name) + ": " + to_wx(msg.text) + "\n");
	chat_log_->AppendText(line);
}

void ShowCollabPanel(agi::Context *c) {
	if (!c || !c->dialog) return;
	c->dialog->Show<DialogCollaboration>(c);
}
