// Copyright (c) 2026
//
// Permission to use, copy, modify, and distribute this software for any
// purpose with or without fee is hereby granted, provided that the above
// copyright notice and this permission notice appear in all copies.

#include "ass_dialogue.h"
#include "ass_file.h"
#include "compat.h"
#include "dialogs.h"
#include "include/aegisub/context.h"
#include "project.h"
#include "subtitle_format.h"
#include "subtitle_format_lrc.h"
#include "subtitle_format_ttml.h"

#include <libaegisub/fs.h>
#include <libaegisub/path.h>
#include <libaegisub/vfr.h>

#include <algorithm>
#include <cctype>
#include <fstream>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include <boost/algorithm/string/case_conv.hpp>
#include <boost/algorithm/string/trim.hpp>

#include <wx/button.h>
#include <wx/choice.h>
#include <wx/dialog.h>
#include <wx/filedlg.h>
#include <wx/msgdlg.h>
#include <wx/sizer.h>
#include <wx/stattext.h>
#include <wx/textctrl.h>

namespace {

// Genius / lyrics section marker cleaner modeled on lyrics-tools:
// removes whole-line section labels such as [Intro], [Verse 1: Artist], [Chorus],
// [Pre-Chorus], [Bridge], [Outro], [主歌], [副歌], while strictly preserving
// [mm:ss.xx] timestamps and [ti:]/[ar:]/[offset:] LRC metadata tags.
bool is_lrc_timestamp_body(std::string const& s) {
	size_t colon = s.find(':');
	if (colon == std::string::npos || colon == 0) return false;
	for (size_t i = 0; i < colon; ++i)
		if (!std::isdigit(static_cast<unsigned char>(s[i]))) return false;
	size_t rest_start = colon + 1;
	size_t sep = s.find_first_of(".:", rest_start);
	size_t sec_end = sep == std::string::npos ? s.size() : sep;
	if (sec_end == rest_start) return false;
	for (size_t i = rest_start; i < sec_end; ++i)
		if (!std::isdigit(static_cast<unsigned char>(s[i]))) return false;
	if (sep != std::string::npos) {
		if (sep + 1 >= s.size()) return false;
		for (size_t i = sep + 1; i < s.size(); ++i)
			if (!std::isdigit(static_cast<unsigned char>(s[i]))) return false;
	}
	return true;
}

bool is_genius_section_marker_line(std::string line) {
	boost::trim(line);
	if (line.size() < 3) return false;
	std::string inner;
	if (line.front() == '[' && line.back() == ']') {
		inner = line.substr(1, line.size() - 2);
	}
	else if (line.rfind("\xE3\x80\x90", 0) == 0 && line.size() >= 6 && line.compare(line.size() - 3, 3, "\xE3\x80\x91") == 0) {
		inner = line.substr(3, line.size() - 6);
	}
	else {
		return false;
	}

	boost::trim(inner);
	if (inner.empty() || is_lrc_timestamp_body(inner)) return false;

	std::string lower = boost::algorithm::to_lower_copy(inner);
	static const std::set<std::string> meta_keys = {
		"ti", "title", "ar", "artist", "al", "album", "au", "author",
		"by", "offset", "length", "re", "ve", "tool", "encoding",
		"language", "la", "tr", "translation", "translator", "romanization", "romaji"
	};
	auto colon = lower.find(':');
	if (colon != std::string::npos) {
		std::string k = lower.substr(0, colon);
		boost::trim(k);
		if (meta_keys.count(k)) return false;
	}

	static const std::vector<std::string> aliases = {
		"instrumental introduction", "instrumental interlude", "instrumental outro",
		"instrumental intro", "instrumental break", "background vocals",
		"non-lyrical vocals", "spoken word", "post-chorus", "post chorus",
		"pre-chorus", "pre chorus", "post-hook", "pre-hook", "dance break",
		"guitar solo", "piano solo", "drum solo", "vocal break",
		"introduction", "instrumental", "interlude", "breakdown", "transition",
		"refrain", "chorus", "bridge", "verse", "intro", "outro", "hook",
		"break", "drop", "solo", "spoken", "skit", "part", "sample", "vocals",
		"vocal", "choir", "orchestra", "reprise", "buildup", "build-up",
		"opening", "ending", "rap",
		"前副歌", "预副歌", "后副歌", "器乐间奏", "器乐前奏", "器乐尾奏",
		"前奏", "主歌", "副歌", "桥段", "间奏", "尾奏", "收尾", "独奏", "说唱", "合唱", "器乐", "念白", "过渡"
	};

	for (auto const& alias : aliases) {
		if (lower == alias) return true;
		if (lower.rfind(alias, 0) == 0 && lower.size() > alias.size()) {
			char next = lower[alias.size()];
			if (next == ' ' || next == ':' || next == '-' || next == '(')
				return true;
		}
	}
	return false;
}

std::string clean_genius_sections_text(std::string const& src, size_t& removed_count) {
	removed_count = 0;
	std::istringstream iss(src);
	std::ostringstream oss;
	std::string line;
	bool first = true;
	while (std::getline(iss, line)) {
		if (!line.empty() && line.back() == '\r') line.pop_back();
		if (is_genius_section_marker_line(line)) {
			++removed_count;
			continue;
		}
		if (!first) oss << '\n';
		oss << line;
		first = false;
	}
	return oss.str();
}

std::string read_file_utf8(agi::fs::path const& path) {
	std::ifstream ifs(path, std::ios::binary);
	if (!ifs) return {};
	std::ostringstream oss;
	oss << ifs.rdbuf();
	return oss.str();
}

bool write_file_utf8(agi::fs::path const& path, std::string const& content) {
	std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
	if (!ofs) return false;
	ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
	return ofs.good();
}

class DialogLrcTtmlEditor final : public wxDialog {
	agi::Context *c;
	wxChoice *format_choice;
	wxTextCtrl *editor;
	wxStaticText *status_label;

	agi::fs::path temp_path(bool is_ttml) const {
		auto dir = c->path->Decode("?temp");
		agi::fs::CreateDirectory(dir);
		return dir / (is_ttml ? "aegisub_editor_preview.ttml" : "aegisub_editor_preview.lrc");
	}

	void LoadFromProject() {
		bool is_ttml = format_choice->GetSelection() == 1;
		auto tmp = temp_path(is_ttml);
		try {
			if (is_ttml) {
				TTMLSubtitleFormat fmt;
				fmt.WriteFile(c->ass.get(), tmp, c->project->Timecodes(), "UTF-8");
			}
			else {
				LrcSubtitleFormat fmt;
				fmt.WriteFile(c->ass.get(), tmp, c->project->Timecodes(), "UTF-8");
			}
			std::string content = read_file_utf8(tmp);
			editor->SetValue(to_wx(content));
			status_label->SetLabel(wxString::Format(_("Loaded %s preview from current project (%zu bytes)."),
				is_ttml ? "TTML" : "LRC", content.size()));
		}
		catch (std::exception const& e) {
			wxMessageBox(to_wx(e.what()), _("LRC / TTML Editor"), wxOK | wxICON_ERROR, this);
		}
	}

	void ApplyToProject(bool merge_mode) {
		bool is_ttml = format_choice->GetSelection() == 1;
		auto tmp = temp_path(is_ttml);
		std::string text = from_wx(editor->GetValue());
		if (!write_file_utf8(tmp, text)) {
			wxMessageBox(_("Failed to write temporary buffer."), _("LRC / TTML Editor"), wxOK | wxICON_ERROR, this);
			return;
		}

		try {
			AssFile parsed;
			if (is_ttml) {
				TTMLSubtitleFormat fmt;
				fmt.ReadFile(&parsed, tmp, c->project->Timecodes(), "UTF-8");
			}
			else {
				LrcSubtitleFormat fmt;
				fmt.ReadFile(&parsed, tmp, c->project->Timecodes(), "UTF-8");
			}

			size_t count = parsed.Events.size();
			if (!merge_mode) {
				c->ass->Events.clear_and_dispose([](AssDialogue *e) { delete e; });
			}
			for (auto const& ev : parsed.Events) {
				auto copy = new AssDialogue(ev);
				copy->Id = 0;
				copy->SyncUid = 0;
				c->ass->Events.push_back(*copy);
			}
			if (!merge_mode) {
				for (char const* key : { "Title", "LRC Title", "LRC Artist", "LRC Album", "LRC By" }) {
					auto val = parsed.GetScriptInfo(key);
					if (!val.empty() && val != "Default Aegisub file")
						c->ass->SetScriptInfo(key, val);
				}
			}
			c->ass->Commit(merge_mode ? _("merge LRC/TTML lines") : _("apply LRC/TTML editor"), AssFile::COMMIT_DIAG_ADDREM | AssFile::COMMIT_DIAG_FULL);
			status_label->SetLabel(wxString::Format(_("Applied %zu lines to project (Ctrl+Z to undo)."), count));
		}
		catch (std::exception const& e) {
			wxMessageBox(to_wx(std::string("Parse failed: ") + e.what()), _("LRC / TTML Editor"), wxOK | wxICON_ERROR, this);
		}
	}

	void OnImportFile(wxCommandEvent&) {
		wxFileDialog fd(this, _("Import LRC or TTML file"), "", "",
			_("Lyrics & Timed Text (*.lrc;*.ttml;*.dfxp;*.xml)|*.lrc;*.ttml;*.dfxp;*.xml|All files (*.*)|*.*"),
			wxFD_OPEN | wxFD_FILE_MUST_EXIST);
		if (fd.ShowModal() != wxID_OK) return;
		agi::fs::path p = from_wx(fd.GetPath());
		std::string ext = boost::algorithm::to_lower_copy(p.extension().string());
		format_choice->SetSelection((ext == ".ttml" || ext == ".dfxp" || ext == ".xml") ? 1 : 0);
		editor->SetValue(to_wx(read_file_utf8(p)));
		status_label->SetLabel(to_wx("Loaded file: " + p.filename().string()));
	}

	void OnExportFile(wxCommandEvent&) {
		bool is_ttml = format_choice->GetSelection() == 1;
		wxFileDialog fd(this, is_ttml ? _("Export TTML") : _("Export LRC"), "",
			is_ttml ? "lyrics.ttml" : "lyrics.lrc",
			is_ttml ? _("TTML Timed Text (*.ttml;*.dfxp)|*.ttml;*.dfxp") : _("LRC Lyrics (*.lrc)|*.lrc"),
			wxFD_SAVE | wxFD_OVERWRITE_PROMPT);
		if (fd.ShowModal() != wxID_OK) return;
		agi::fs::path p = from_wx(fd.GetPath());
		if (write_file_utf8(p, from_wx(editor->GetValue())))
			status_label->SetLabel(to_wx("Exported: " + p.string()));
		else
			wxMessageBox(_("Failed to save file."), _("LRC / TTML Editor"), wxOK | wxICON_ERROR, this);
	}

	void OnCleanGenius(wxCommandEvent&) {
		size_t removed = 0;
		std::string cleaned = clean_genius_sections_text(from_wx(editor->GetValue()), removed);
		editor->SetValue(to_wx(cleaned));
		status_label->SetLabel(wxString::Format(_("Removed %zu Genius/section marker line(s)."), removed));
	}

	void OnStripBlankLines(wxCommandEvent&) {
		std::istringstream iss(from_wx(editor->GetValue()));
		std::ostringstream oss;
		std::string line;
		size_t removed = 0;
		bool first = true;
		while (std::getline(iss, line)) {
			if (!line.empty() && line.back() == '\r') line.pop_back();
			std::string trimmed = boost::algorithm::trim_copy(line);
			if (trimmed.empty()) {
				++removed;
				continue;
			}
			if (!first) oss << '\n';
			oss << line;
			first = false;
		}
		editor->SetValue(to_wx(oss.str()));
		status_label->SetLabel(wxString::Format(_("Removed %zu blank line(s)."), removed));
	}

public:
	DialogLrcTtmlEditor(agi::Context *c)
	: wxDialog(c->parent, -1, _("LRC / TTML Lyrics Editor"), wxDefaultPosition, wxSize(820, 620), wxDEFAULT_DIALOG_STYLE | wxRESIZE_BORDER)
	, c(c)
	{
		wxArrayString fmts;
		fmts.Add(_("LRC (Plain / Enhanced Syllable)"));
		fmts.Add(_("TTML / Apple Music Timed Text"));
		format_choice = new wxChoice(this, -1, wxDefaultPosition, wxDefaultSize, fmts);
		format_choice->SetSelection(0);

		auto reload_btn = new wxButton(this, -1, _("Generate from Project"));
		auto import_btn = new wxButton(this, -1, _("Open File..."));
		auto export_btn = new wxButton(this, -1, _("Save File..."));
		auto clean_genius_btn = new wxButton(this, -1, _("Clean Genius Tags"));
		auto strip_blank_btn = new wxButton(this, -1, _("Remove Blank Lines"));

		auto toolbar = new wxBoxSizer(wxHORIZONTAL);
		toolbar->Add(new wxStaticText(this, -1, _("Format:")), wxSizerFlags().Center().Border(wxRIGHT, 6));
		toolbar->Add(format_choice, wxSizerFlags(0).Center().Border(wxRIGHT, 8));
		toolbar->Add(reload_btn, wxSizerFlags(0).Center().Border(wxRIGHT, 6));
		toolbar->Add(import_btn, wxSizerFlags(0).Center().Border(wxRIGHT, 6));
		toolbar->Add(export_btn, wxSizerFlags(0).Center().Border(wxRIGHT, 12));
		toolbar->Add(clean_genius_btn, wxSizerFlags(0).Center().Border(wxRIGHT, 6));
		toolbar->Add(strip_blank_btn, wxSizerFlags(0).Center());

		editor = new wxTextCtrl(this, -1, "", wxDefaultPosition, wxDefaultSize, wxTE_MULTILINE | wxHSCROLL);
		wxFont mono(10, wxFONTFAMILY_TELETYPE, wxFONTSTYLE_NORMAL, wxFONTWEIGHT_NORMAL);
		editor->SetFont(mono);

		status_label = new wxStaticText(this, -1, "");

		auto apply_replace_btn = new wxButton(this, -1, _("Apply to Project (Replace)"));
		auto apply_merge_btn = new wxButton(this, -1, _("Append / Merge into Project"));
		auto close_btn = new wxButton(this, wxID_CLOSE, _("Close"));

		auto bottom = new wxBoxSizer(wxHORIZONTAL);
		bottom->Add(apply_replace_btn, wxSizerFlags().Border(wxRIGHT, 6));
		bottom->Add(apply_merge_btn, wxSizerFlags().Border(wxRIGHT, 6));
		bottom->AddStretchSpacer();
		bottom->Add(close_btn);

		auto main = new wxBoxSizer(wxVERTICAL);
		main->Add(toolbar, wxSizerFlags().Expand().Border());
		main->Add(editor, wxSizerFlags(1).Expand().Border(wxLEFT | wxRIGHT | wxBOTTOM));
		main->Add(status_label, wxSizerFlags().Expand().Border(wxLEFT | wxRIGHT | wxBOTTOM));
		main->Add(bottom, wxSizerFlags().Expand().Border(wxLEFT | wxRIGHT | wxBOTTOM));
		SetSizer(main);
		CenterOnParent();

		format_choice->Bind(wxEVT_CHOICE, [this](wxCommandEvent&) { LoadFromProject(); });
		reload_btn->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { LoadFromProject(); });
		import_btn->Bind(wxEVT_BUTTON, &DialogLrcTtmlEditor::OnImportFile, this);
		export_btn->Bind(wxEVT_BUTTON, &DialogLrcTtmlEditor::OnExportFile, this);
		clean_genius_btn->Bind(wxEVT_BUTTON, &DialogLrcTtmlEditor::OnCleanGenius, this);
		strip_blank_btn->Bind(wxEVT_BUTTON, &DialogLrcTtmlEditor::OnStripBlankLines, this);
		apply_replace_btn->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { ApplyToProject(false); });
		apply_merge_btn->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { ApplyToProject(true); });
		Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { EndModal(wxID_CLOSE); }, wxID_CLOSE);

		LoadFromProject();
	}
};

} // namespace

void ShowLrcTtmlEditorDialog(agi::Context *c) {
	DialogLrcTtmlEditor(c).ShowModal();
}
