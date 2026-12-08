#include "command.h"

#include "../collab_controller.h"
#include "../compat.h"
#include "../dialogs.h"
#include "../include/aegisub/context.h"

#include <wx/filedlg.h>
#include <wx/intl.h>
#include <wx/msgdlg.h>
#include <wx/utils.h>

namespace {
using cmd::Command;

struct collab_host final : public Command {
	CMD_NAME("collab/host")
	STR_MENU("&Start Real-time Collaboration...")
	STR_DISP("Start Real-time Collaboration")
	STR_HELP("Host a real-time collaborative editing session (Public Relay or Direct/LAN)")

	void operator()(agi::Context *c) override {
		ShowCollabHostDialog(c);
	}
};

struct collab_join final : public Command {
	CMD_NAME("collab/join")
	STR_MENU("&Join Real-time Collaboration...")
	STR_DISP("Join Real-time Collaboration")
	STR_HELP("Join a collaboration room via Share Link, Single-Use Invite Code, or LAN")

	void operator()(agi::Context *c) override {
		ShowCollabJoinDialog(c);
	}
};

struct collab_panel final : public Command {
	CMD_NAME("collab/panel")
	STR_MENU("Collaboration &Panel...")
	STR_DISP("Collaboration Panel")
	STR_HELP("Open the live collaborators, permissions, invites, and chat panel")

	void operator()(agi::Context *c) override {
		ShowCollabPanel(c);
	}
};

struct collab_voice final : public Command {
	CMD_NAME("collab/voice")
	CMD_TYPE(COMMAND_VALIDATE)
	STR_MENU("P2P &Voice Channel...")
	STR_DISP("P2P Voice Channel")
	STR_HELP("Open the browser WebRTC P2P voice channel (Push-to-Talk, mute, volume & device controls; zero server audio)")

	bool Validate(const agi::Context *c) override {
		return c && c->collab && !c->collab->GetVoiceRoomUrl().empty();
	}

	void operator()(agi::Context *c) override {
		std::string url = c->collab->GetVoiceRoomUrl();
		if (!url.empty())
			wxLaunchDefaultBrowser(to_wx(url));
	}
};

struct collab_leave final : public Command {
	CMD_NAME("collab/leave")
	CMD_TYPE(COMMAND_VALIDATE)
	STR_MENU("&Disconnect Collaboration")
	STR_DISP("Disconnect Collaboration")
	STR_HELP("Leave or stop the current real-time collaboration session")

	bool Validate(const agi::Context *c) override {
		return c && c->collab && c->collab->IsActive();
	}

	void operator()(agi::Context *c) override {
		c->collab->Leave("Disconnected by user");
	}
};

struct collab_lock_selected final : public Command {
	CMD_NAME("collab/lock_selected")
	CMD_TYPE(COMMAND_VALIDATE)
	STR_MENU("&Lock Selected Lines (Collab)")
	STR_DISP("Lock Selected Lines (Collab)")
	STR_HELP("Claim and lock the selected subtitle lines so other collaborators cannot overwrite them")

	bool Validate(const agi::Context *c) override {
		return c && c->collab && c->collab->IsActive();
	}

	void operator()(agi::Context *c) override {
		c->collab->LockSelectedLines();
	}
};

struct collab_unlock_selected final : public Command {
	CMD_NAME("collab/unlock_selected")
	CMD_TYPE(COMMAND_VALIDATE)
	STR_MENU("&Unlock Selected Lines (Collab)")
	STR_DISP("Unlock Selected Lines (Collab)")
	STR_HELP("Release collaboration locks on the selected subtitle lines")

	bool Validate(const agi::Context *c) override {
		return c && c->collab && c->collab->IsActive();
	}

	void operator()(agi::Context *c) override {
		c->collab->UnlockSelectedLines();
	}
};

struct collab_save_copy final : public Command {
	CMD_NAME("collab/save_copy")
	CMD_TYPE(COMMAND_VALIDATE)
	STR_MENU("Save &Local Copy...")
	STR_DISP("Save Local Copy")
	STR_HELP("Save a local .ass backup copy of the current collaborative subtitles")

	bool Validate(const agi::Context *c) override {
		return c && c->collab && c->collab->IsActive();
	}

	void operator()(agi::Context *c) override {
		wxString def_name = to_wx(c->collab->ProjectName().empty() ? "collab_copy" : c->collab->ProjectName()) + "_copy.ass";
		wxFileDialog fd(c->parent, _("Save Local Copy of Collaborative Subtitles"), "", def_name,
			_("Advanced Substation Alpha (*.ass)|*.ass"), wxFD_SAVE | wxFD_OVERWRITE_PROMPT);
		if (fd.ShowModal() != wxID_OK) return;
		std::string err;
		if (!c->collab->SaveLocalCopy(from_wx(fd.GetPath()), err))
			wxMessageBox(to_wx(err), _("Save Local Copy Failed"), wxOK | wxICON_ERROR, c->parent);
	}
};

} // namespace

namespace cmd {
void init_collab() {
	reg(std::make_unique<collab_host>());
	reg(std::make_unique<collab_join>());
	reg(std::make_unique<collab_panel>());
	reg(std::make_unique<collab_voice>());
	reg(std::make_unique<collab_leave>());
	reg(std::make_unique<collab_lock_selected>());
	reg(std::make_unique<collab_unlock_selected>());
	reg(std::make_unique<collab_save_copy>());
}
}
