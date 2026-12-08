#pragma once

#include <libaegisub/signal.h>

#include <wx/dialog.h>
#include <wx/timer.h>

namespace agi {
	struct Context;
	namespace collab { struct ChatMessage; }
}
class wxButton;
class wxCheckBox;
class wxListCtrl;
class wxStaticText;
class wxTextCtrl;

class DialogCollaboration final : public wxDialog, private agi::signal::ConnectionScope {
	agi::Context *c_;

	wxStaticText *status_label_;
	wxTextCtrl *share_link_ctrl_;
	wxButton *copy_web_btn_;
	wxButton *copy_uri_btn_;
	wxButton *issue_invite_btn_;

	wxCheckBox *freeze_cb_;
	wxCheckBox *link_cb_;
	wxCheckBox *approval_cb_;

	wxListCtrl *members_list_;
	wxButton *jump_btn_;
	wxButton *follow_btn_;
	wxButton *perms_btn_;
	wxButton *approve_btn_;
	wxButton *kick_btn_;
	wxButton *transfer_btn_;

	wxTextCtrl *chat_log_;
	wxTextCtrl *chat_input_;
	wxButton *send_img_btn_;
	wxButton *view_img_btn_;
	wxButton *voice_btn_;
	wxTimer copy_reset_timer_;

	void RefreshAll();
	void OnChatReceived(agi::collab::ChatMessage const& msg);
	uint32_t SelectedPeerId() const;
	void FlashCopied(wxButton *btn);

public:
	explicit DialogCollaboration(agi::Context *c);
};
