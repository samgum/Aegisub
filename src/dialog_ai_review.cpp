// Copyright (c) 2026
//
// Permission to use, copy, modify, and distribute this software for any
// purpose with or without fee is hereby granted, provided that the above
// copyright notice and this permission notice appear in all copies.

#include "ai_client.h"
#include "ass_dialogue.h"
#include "ass_file.h"
#include "compat.h"
#include "dialogs.h"
#include "format.h"
#include "include/aegisub/context.h"
#include "options.h"
#include "selection_controller.h"

#include <libaegisub/cajun/elements.h>
#include <libaegisub/cajun/reader.h>

#include <algorithm>
#include <atomic>
#include <iterator>
#include <map>
#include <memory>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <boost/algorithm/string/replace.hpp>
#include <boost/algorithm/string/trim.hpp>

#include <wx/app.h>
#include <wx/button.h>
#include <wx/checkbox.h>
#include <wx/checklst.h>
#include <wx/choice.h>
#include <wx/combobox.h>
#include <wx/dialog.h>
#include <wx/gauge.h>
#include <wx/msgdlg.h>
#include <wx/sizer.h>
#include <wx/spinctrl.h>
#include <wx/stattext.h>
#include <wx/textctrl.h>

namespace {

struct ProtectedText {
	std::string masked;
	std::vector<std::string> tokens;
};

// Replace ASS override blocks {\...} and \N / \n / \h with ⟦0⟧, ⟦1⟧... placeholders so AI never breaks styling.
ProtectedText protect_ass_tags(std::string const& raw) {
	ProtectedText out;
	out.masked.reserve(raw.size() + 16);
	size_t i = 0;
	while (i < raw.size()) {
		if (raw[i] == '{') {
			size_t close = raw.find('}', i + 1);
			if (close != std::string::npos) {
				size_t idx = out.tokens.size();
				out.tokens.push_back(raw.substr(i, close - i + 1));
				out.masked += "\xE2\x9F\xA6" + std::to_string(idx) + "\xE2\x9F\xA7";
				i = close + 1;
				continue;
			}
		}
		if (raw[i] == '\\' && i + 1 < raw.size() && (raw[i + 1] == 'N' || raw[i + 1] == 'n' || raw[i + 1] == 'h')) {
			size_t idx = out.tokens.size();
			out.tokens.push_back(raw.substr(i, 2));
			out.masked += "\xE2\x9F\xA6" + std::to_string(idx) + "\xE2\x9F\xA7";
			i += 2;
			continue;
		}
		out.masked.push_back(raw[i++]);
	}
	return out;
}

std::string restore_ass_tags(std::string text, std::vector<std::string> const& tokens) {
	for (size_t i = 0; i < tokens.size(); ++i) {
		std::string ph = "\xE2\x9F\xA6" + std::to_string(i) + "\xE2\x9F\xA7";
		boost::replace_all(text, ph, tokens[i]);
	}
	boost::replace_all(text, "\r\n", "\\N");
	boost::replace_all(text, "\r", "\\N");
	boost::replace_all(text, "\n", "\\N");
	boost::trim(text);
	return text;
}

struct ReviewTargetRow {
	int line_id = 0;
	int row_index = 0;
	std::string original_raw;
	ProtectedText protected_text;
	std::string actor;
};

struct ReviewSuggestion {
	int line_id = 0;
	int row_index = 0;
	std::string before_raw;
	std::string after_raw;
	std::string reason;
};

std::string strip_fences(std::string s) {
	boost::trim(s);
	if (s.rfind("```", 0) == 0) {
		size_t nl = s.find('\n');
		if (nl != std::string::npos) s.erase(0, nl + 1);
		size_t end_f = s.rfind("```");
		if (end_f != std::string::npos) s.erase(end_f);
	}
	boost::trim(s);
	return s;
}

struct ParsedReviewItem {
	int id = -1;
	std::string text;
	std::string reason;
};

bool parse_review_items_json(std::string const& content, std::vector<ParsedReviewItem>& out_items) {
	out_items.clear();
	std::string cleaned = strip_fences(agi::ai::StripThinkBlocks(content));

	auto try_slice = [&](std::string const& slice) -> bool {
		try {
			std::istringstream iss(slice);
			json::UnknownElement root;
			json::Reader::Read(root, iss);

			auto consume_arr = [&](json::Array const& arr) -> bool {
				for (auto const& item : arr) {
					try {
						auto const& obj = static_cast<json::Object const&>(item);
						auto id_it = obj.find("id");
						auto text_it = obj.find("text");
						if (id_it == obj.end() || text_it == obj.end()) continue;
						int id = -1;
						try { id = static_cast<int>(static_cast<json::Integer const&>(id_it->second)); }
						catch (...) {
							try { id = static_cast<int>(static_cast<json::Double const&>(id_it->second)); }
							catch (...) {
								try { id = std::stoi(static_cast<std::string const&>(static_cast<json::String const&>(id_it->second))); }
								catch (...) {}
							}
						}
						if (id < 0) continue;
						ParsedReviewItem pi;
						pi.id = id;
						pi.text = static_cast<json::String const&>(text_it->second);
						auto r_it = obj.find("reason");
						if (r_it != obj.end()) {
							try { pi.reason = static_cast<json::String const&>(r_it->second); } catch (...) {}
						}
						out_items.push_back(std::move(pi));
					} catch (...) {}
				}
				return true;
			};

			try {
				auto const& obj = static_cast<json::Object const&>(root);
				auto it = obj.find("items");
				if (it == obj.end()) it = obj.find("revisions");
				if (it != obj.end()) {
					auto const& arr = static_cast<json::Array const&>(it->second);
					return consume_arr(arr);
				}
				return false;
			} catch (...) {
				auto const& arr = static_cast<json::Array const&>(root);
				return consume_arr(arr);
			}
		} catch (...) {
			return false;
		}
	};

	if (try_slice(cleaned)) return true;
	size_t s = cleaned.find('{');
	size_t e = cleaned.rfind('}');
	if (s != std::string::npos && e != std::string::npos && e > s)
		return try_slice(cleaned.substr(s, e - s + 1));
	return false;
}

struct TargetLangOption {
	const char *prompt_name;
	const char *label_key;
};

constexpr TargetLangOption kReviewLangs[] = {
	{ "Simplified Chinese", "Simplified Chinese" },
	{ "Traditional Chinese", "Traditional Chinese" },
	{ "English", "English" },
	{ "Japanese", "Japanese" },
	{ "Korean", "Korean" },
	{ "French", "French" },
	{ "German", "German" },
	{ "Spanish", "Spanish" },
	{ "Russian", "Russian" }
};

class DialogAIReview final : public wxDialog {
	agi::Context *c;
	wxStaticText *model_summary;
	wxButton *settings_btn;
	wxChoice *scope_choice;
	wxChoice *style_filter;
	wxCheckBox *skip_comments;
	wxChoice *lang_choice;
	wxSpinCtrl *batch_size;
	wxTextCtrl *glossary;
	wxGauge *progress;
	wxCheckListBox *suggestion_list;
	wxTextCtrl *detail_before;
	wxTextCtrl *detail_after;
	wxStaticText *detail_reason;
	wxButton *start_btn;
	wxButton *stop_btn;
	wxButton *select_all_btn;
	wxButton *deselect_all_btn;
	wxButton *apply_btn;

	std::vector<ReviewSuggestion> suggestions;
	std::shared_ptr<std::atomic_bool> alive = std::make_shared<std::atomic_bool>(true);
	std::shared_ptr<std::atomic_bool> cancel_flag = std::make_shared<std::atomic_bool>(false);
	bool running = false;

	void RefreshModelSummary() {
		std::string url = OPT_GET("Tool/AI Analysis/Base URL")->GetString();
		std::string raw_mdl = OPT_GET("Tool/AI Analysis/Model")->GetString();
		std::string mdl = agi::ai::SanitizeModelId(raw_mdl);
		if (mdl != raw_mdl && !mdl.empty())
			OPT_SET("Tool/AI Analysis/Model")->SetString(mdl);
		bool local = agi::ai::IsLocalEndpoint(url);
		bool has_key = !agi::ai::ResolveApiKey(url).empty();
		wxString key_state = local ? _("Local (no key needed)") : (has_key ? _("API key ready") : _("API key not set"));
		model_summary->SetLabel(fmt_tl("Model: %s  |  Endpoint: %s  [%s]", mdl, url, from_wx(key_state)));
	}

	std::vector<ReviewTargetRow> CollectRows() const {
		std::vector<ReviewTargetRow> rows;
		int scope = scope_choice->GetSelection();
		std::string filter_style = from_wx(style_filter->GetStringSelection());
		bool ignore_comments = skip_comments->GetValue();
		auto const& sel = c->selectionController->GetSelectedSet();

		int idx = 0;
		for (auto const& d : c->ass->Events) {
			++idx;
			if (ignore_comments && d.Comment) continue;
			if (scope == 1 && sel.find(const_cast<AssDialogue*>(&d)) == sel.end()) continue;
			if (scope == 2 && d.Style.get() != filter_style) continue;

			std::string raw = d.Text.get();
			auto prot = protect_ass_tags(raw);
			std::string trimmed = prot.masked;
			boost::trim(trimmed);
			if (trimmed.empty()) continue;

			ReviewTargetRow r;
			r.line_id = d.Id;
			r.row_index = idx;
			r.original_raw = raw;
			r.protected_text = std::move(prot);
			r.actor = d.Actor.get();
			rows.push_back(std::move(r));
		}
		return rows;
	}

	void ShowSuggestionDetail(int sel) {
		if (sel < 0 || static_cast<size_t>(sel) >= suggestions.size()) {
			detail_before->Clear();
			detail_after->Clear();
			detail_reason->SetLabel("");
			return;
		}
		auto const& s = suggestions[sel];
		detail_before->ChangeValue(to_wx(s.before_raw));
		detail_after->ChangeValue(to_wx(s.after_raw));
		detail_reason->SetLabel(fmt_tl("Reason: %s", s.reason.empty() ? "-" : s.reason));
	}

	void OnStart(wxCommandEvent&) {
		if (running) return;
		std::string base_url = OPT_GET("Tool/AI Analysis/Base URL")->GetString();
		std::string model = agi::ai::SanitizeModelId(OPT_GET("Tool/AI Analysis/Model")->GetString());
		std::string api_key = agi::ai::ResolveApiKey(base_url);
		if (api_key.empty() && !agi::ai::IsLocalEndpoint(base_url)) {
			ShowAIAnalysisSettingsDialog(this);
			RefreshModelSummary();
			base_url = OPT_GET("Tool/AI Analysis/Base URL")->GetString();
			model = agi::ai::SanitizeModelId(OPT_GET("Tool/AI Analysis/Model")->GetString());
			api_key = agi::ai::ResolveApiKey(base_url);
			if (api_key.empty() && !agi::ai::IsLocalEndpoint(base_url)) {
				wxMessageBox(_("Please configure an API key (or select a local Ollama/LM Studio endpoint) in AI Settings first."),
					_("AI Subtitle Proofread & Polish"), wxOK | wxICON_WARNING, this);
				return;
			}
		}

		auto rows = CollectRows();
		if (rows.empty()) {
			wxMessageBox(_("No subtitle lines match the selected scope."), _("AI Subtitle Proofread & Polish"), wxOK | wxICON_INFORMATION, this);
			return;
		}

		int lang_idx = std::clamp(lang_choice->GetSelection(), 0, static_cast<int>(std::size(kReviewLangs)) - 1);
		std::string target_lang = kReviewLangs[lang_idx].prompt_name;
		int chunk_sz = std::max(5, batch_size->GetValue());
		std::string notes = from_wx(glossary->GetValue());
		double temperature = std::min(0.4, OPT_GET("Tool/AI Analysis/Temperature")->GetDouble());
		int max_tokens = std::max(1600, static_cast<int>(OPT_GET("Tool/AI Analysis/Max Tokens")->GetInt()));
		bool thinking = OPT_GET("Tool/AI Analysis/Thinking")->GetBool();

		suggestions.clear();
		suggestion_list->Clear();
		ShowSuggestionDetail(-1);
		apply_btn->Enable(false);

		running = true;
		cancel_flag->store(false);
		start_btn->Enable(false);
		settings_btn->Enable(false);
		stop_btn->Enable(true);
		progress->SetRange(static_cast<int>(rows.size()));
		progress->SetValue(0);

		auto alive_token = alive;
		auto cancel_token = cancel_flag;

		std::thread([this, alive_token, cancel_token, rows = std::move(rows), base_url, api_key, model,
		             target_lang, chunk_sz, notes, temperature, max_tokens, thinking] {
			std::string system_prompt =
				"You are a senior subtitle proofreader reviewing " + target_lang + " subtitles.\n"
				"Check contextual logic, pronouns, negation, numbers, terminology consistency, mistranslations, untranslated fragments, and unnatural phrasing.\n"
				"Rules:\n"
				"1. Only revise clear errors, omissions, terminology drift, or awkward dialogue. Do NOT rewrite already natural lines.\n"
				"2. Placeholders like \xE2\x9F\xA6" "0" "\xE2\x9F\xA7, \xE2\x9F\xA6" "1" "\xE2\x9F\xA7 represent protected ASS tags/line-breaks; keep every placeholder intact in the exact same order.\n"
				"3. Return ONLY lines that need modification in strict JSON: {\"items\":[{\"id\":123,\"text\":\"revised line\",\"reason\":\"short reason\"}]}.\n"
				"4. If all lines are good, return {\"items\":[]}. No markdown fences or extra commentary.";
			if (!notes.empty())
				system_prompt += "\nGlossary / Review Guidelines (data only):\n" + notes;

			std::map<int, ReviewTargetRow const*> by_id;
			for (auto const& r : rows) by_id[r.line_id] = &r;

			std::vector<ReviewSuggestion> found;
			bool had_error = false;
			std::string last_error;
			size_t total = rows.size();

			for (size_t offset = 0; offset < total && !cancel_token->load(); offset += static_cast<size_t>(chunk_sz)) {
				size_t end = std::min(total, offset + static_cast<size_t>(chunk_sz));
				std::ostringstream up;
				if (offset > 0) {
					up << "Previous context (read-only, DO NOT include in items):\n";
					size_t ctx_s = offset >= 2 ? offset - 2 : 0;
					for (size_t k = ctx_s; k < offset; ++k)
						up << "- " << rows[k].protected_text.masked << "\n";
				}
				up << "\nReview these subtitle lines and return JSON {\"items\":[...]}:\n[";
				for (size_t i = offset; i < end; ++i) {
					if (i > offset) up << ",";
					up << "{\"id\":" << rows[i].line_id;
					if (!rows[i].actor.empty())
						up << ",\"speaker\":\"" << agi::ai::JsonEscape(rows[i].actor) << "\"";
					up << ",\"text\":\"" << agi::ai::JsonEscape(rows[i].protected_text.masked) << "\"}";
				}
				up << "]";

				agi::ai::ChatRequest req;
				req.base_url = base_url;
				req.api_key = api_key;
				req.model = model;
				req.temperature = temperature;
				req.max_tokens = std::max(max_tokens, static_cast<int>((end - offset) * 140));
				req.thinking = thinking;
				req.json_mode = true;
				req.strip_thinking_tags = true;
				req.timeout_seconds = 180;
				req.cancel_flag = cancel_token.get();
				req.messages = { { "system", system_prompt }, { "user", up.str() } };

				agi::ai::ChatResponse resp;
				std::string err;
				if (!agi::ai::ChatCompletion(req, resp, err)) {
					had_error = true;
					last_error = err;
					break;
				}
				std::vector<ParsedReviewItem> batch_items;
				if (!parse_review_items_json(resp.content, batch_items)) {
					had_error = true;
					last_error = "Failed to parse AI review JSON: " + resp.content.substr(0, 300);
					break;
				}

				std::vector<ReviewSuggestion> batch_new;
				for (auto const& pi : batch_items) {
					auto it = by_id.find(pi.id);
					if (it == by_id.end()) continue;
					std::string restored = restore_ass_tags(pi.text, it->second->protected_text.tokens);
					if (restored.empty() || restored == it->second->original_raw) continue;
					batch_new.push_back({ pi.id, it->second->row_index, it->second->original_raw, std::move(restored), pi.reason });
				}

				if (alive_token->load() && wxTheApp) {
					wxTheApp->CallAfter([this, alive_token, end, batch_new = std::move(batch_new)] {
						if (!alive_token->load()) return;
						progress->SetValue(static_cast<int>(end));
						for (auto const& s : batch_new) {
							suggestions.push_back(s);
							wxString label = fmt_tl("#%d  %s  ->  %s", s.row_index, s.before_raw, s.after_raw);
							int idx = suggestion_list->Append(label);
							suggestion_list->Check(idx, true);
						}
						if (!suggestions.empty())
							apply_btn->Enable(true);
					});
				}
			}

			bool cancelled = cancel_token->load();
			if (alive_token->load() && wxTheApp) {
				wxTheApp->CallAfter([this, alive_token, cancelled, had_error, last_error] {
					if (!alive_token->load()) return;
					running = false;
					start_btn->Enable(true);
					settings_btn->Enable(true);
					stop_btn->Enable(false);
					apply_btn->Enable(!suggestions.empty());
					if (had_error)
						wxMessageBox(fmt_tl("AI review stopped with error:\n%s", last_error),
							_("AI Subtitle Proofread & Polish"), wxOK | wxICON_ERROR, this);
					else if (!cancelled && suggestions.empty())
						wxMessageBox(_("Review completed! No subtitle lines required revision."),
							_("AI Subtitle Proofread & Polish"), wxOK | wxICON_INFORMATION, this);
				});
			}
		}).detach();
	}

	void OnApply(wxCommandEvent&) {
		std::map<int, std::string> updates;
		for (size_t i = 0; i < suggestions.size(); ++i) {
			if (suggestion_list->IsChecked(static_cast<unsigned int>(i)))
				updates[suggestions[i].line_id] = suggestions[i].after_raw;
		}
		if (updates.empty()) {
			wxMessageBox(_("No suggestions are checked."), _("AI Subtitle Proofread & Polish"), wxOK | wxICON_INFORMATION, this);
			return;
		}

		size_t applied = 0;
		for (auto& d : c->ass->Events) {
			auto it = updates.find(d.Id);
			if (it != updates.end()) {
				d.Text = it->second;
				++applied;
			}
		}
		if (applied > 0) {
			c->ass->Commit(_("AI proofread and polish"), AssFile::COMMIT_DIAG_TEXT);
			wxMessageBox(fmt_tl("Applied %d revisions (press Ctrl+Z to undo).", static_cast<int>(applied)),
				_("AI Subtitle Proofread & Polish"), wxOK | wxICON_INFORMATION, this);
		}
	}

public:
	~DialogAIReview() {
		cancel_flag->store(true);
		alive->store(false);
	}

	DialogAIReview(agi::Context *c)
	: wxDialog(c->parent, -1, _("AI Subtitle Proofread & Polish"), wxDefaultPosition, c->parent ? c->parent->FromDIP(wxSize(920, 700)) : wxSize(920, 700), wxDEFAULT_DIALOG_STYLE | wxRESIZE_BORDER)
	, c(c)
	{
		model_summary = new wxStaticText(this, -1, "");
		settings_btn = new wxButton(this, -1, _("AI Model Settings..."));

		auto *top_bar = new wxBoxSizer(wxHORIZONTAL);
		top_bar->Add(model_summary, wxSizerFlags(1).CenterVertical().Border(wxRIGHT, 8));
		top_bar->Add(settings_btn, wxSizerFlags().CenterVertical());

		wxArrayString scopes;
		scopes.Add(_("All lines"));
		scopes.Add(_("Selected lines only"));
		scopes.Add(_("Specific style only"));
		scope_choice = new wxChoice(this, -1, wxDefaultPosition, wxDefaultSize, scopes);
		scope_choice->SetSelection(c->selectionController->GetSelectedSet().size() > 1 ? 1 : 0);

		wxArrayString styles;
		for (auto const& s : c->ass->GetStyles())
			styles.Add(to_wx(s));
		style_filter = new wxChoice(this, -1, wxDefaultPosition, wxDefaultSize, styles);
		if (!styles.empty()) style_filter->SetSelection(0);
		style_filter->Enable(scope_choice->GetSelection() == 2);

		skip_comments = new wxCheckBox(this, -1, _("Skip comment lines"));
		skip_comments->SetValue(true);

		wxArrayString langs;
		for (auto const& l : kReviewLangs)
			langs.Add(wxGetTranslation(wxString::FromUTF8(l.label_key)));
		lang_choice = new wxChoice(this, -1, wxDefaultPosition, wxDefaultSize, langs);
		lang_choice->SetSelection(0);

		batch_size = new wxSpinCtrl(this, -1, "25", wxDefaultPosition, FromDIP(wxSize(80, -1)), wxSP_ARROW_KEYS, 5, 80, 25);

		glossary = new wxTextCtrl(this, -1, to_wx(OPT_GET("Tool/AI Translate/Glossary")->GetString()),
			wxDefaultPosition, FromDIP(wxSize(-1, 64)), wxTE_MULTILINE);
		glossary->SetHint(_("Optional glossary (Source = Target) or proofreading instructions..."));

		progress = new wxGauge(this, -1, 100, wxDefaultPosition, FromDIP(wxSize(-1, 16)));
		suggestion_list = new wxCheckListBox(this, -1, wxDefaultPosition, FromDIP(wxSize(-1, 220)));

		detail_before = new wxTextCtrl(this, -1, "", wxDefaultPosition, FromDIP(wxSize(-1, 48)), wxTE_MULTILINE | wxTE_READONLY);
		detail_after = new wxTextCtrl(this, -1, "", wxDefaultPosition, FromDIP(wxSize(-1, 48)), wxTE_MULTILINE);
		detail_reason = new wxStaticText(this, -1, "");

		start_btn = new wxButton(this, -1, _("Start AI Review"));
		stop_btn = new wxButton(this, -1, _("Stop"));
		stop_btn->Enable(false);
		select_all_btn = new wxButton(this, -1, _("Select All"));
		deselect_all_btn = new wxButton(this, -1, _("Deselect All"));
		apply_btn = new wxButton(this, -1, _("Apply Selected Revisions"));
		apply_btn->Enable(false);
		auto *close_btn = new wxButton(this, wxID_CLOSE, _("Close"));

		auto *grid = new wxFlexGridSizer(2, 6, 10);
		grid->AddGrowableCol(1, 1);

		auto *scope_row = new wxBoxSizer(wxHORIZONTAL);
		scope_row->Add(scope_choice, wxSizerFlags(1).CenterVertical().Border(wxRIGHT, 6));
		scope_row->Add(style_filter, wxSizerFlags(1).CenterVertical().Border(wxRIGHT, 8));
		scope_row->Add(skip_comments, wxSizerFlags().CenterVertical());
		grid->Add(new wxStaticText(this, -1, _("Scope:")), wxSizerFlags().CenterVertical());
		grid->Add(scope_row, wxSizerFlags(1).Expand());

		auto *lang_row = new wxBoxSizer(wxHORIZONTAL);
		lang_row->Add(lang_choice, wxSizerFlags(1).CenterVertical().Border(wxRIGHT, 12));
		lang_row->Add(new wxStaticText(this, -1, _("Lines per batch:")), wxSizerFlags().CenterVertical().Border(wxRIGHT, 6));
		lang_row->Add(batch_size, wxSizerFlags().CenterVertical());
		grid->Add(new wxStaticText(this, -1, _("Subtitle Language:")), wxSizerFlags().CenterVertical());
		grid->Add(lang_row, wxSizerFlags(1).Expand());

		auto *diff_grid = new wxFlexGridSizer(2, 4, 8);
		diff_grid->AddGrowableCol(1, 1);
		diff_grid->Add(new wxStaticText(this, -1, _("Original:")), wxSizerFlags().CenterVertical());
		diff_grid->Add(detail_before, wxSizerFlags(1).Expand());
		diff_grid->Add(new wxStaticText(this, -1, _("Suggested (editable):")), wxSizerFlags().CenterVertical());
		diff_grid->Add(detail_after, wxSizerFlags(1).Expand());

		auto *btn_row = new wxBoxSizer(wxHORIZONTAL);
		btn_row->Add(start_btn, wxSizerFlags().Border(wxRIGHT, 6));
		btn_row->Add(stop_btn, wxSizerFlags().Border(wxRIGHT, 12));
		btn_row->Add(select_all_btn, wxSizerFlags().Border(wxRIGHT, 6));
		btn_row->Add(deselect_all_btn, wxSizerFlags().Border(wxRIGHT, 12));
		btn_row->Add(apply_btn, wxSizerFlags().Border(wxRIGHT, 6));
		btn_row->AddStretchSpacer(1);
		btn_row->Add(close_btn, wxSizerFlags());

		auto *root = new wxBoxSizer(wxVERTICAL);
		root->Add(top_bar, wxSizerFlags().Expand().Border(wxALL, 10));
		root->Add(grid, wxSizerFlags().Expand().Border(wxLEFT | wxRIGHT | wxBOTTOM, 10));
		root->Add(new wxStaticText(this, -1, _("Glossary & Review Guidelines:")), wxSizerFlags().Border(wxLEFT | wxRIGHT, 10));
		root->Add(glossary, wxSizerFlags().Expand().Border(wxLEFT | wxRIGHT | wxTOP | wxBOTTOM, 8));
		root->Add(progress, wxSizerFlags().Expand().Border(wxLEFT | wxRIGHT | wxBOTTOM, 6));
		root->Add(new wxStaticText(this, -1, _("Suggested Revisions (check items to apply):")), wxSizerFlags().Border(wxLEFT | wxRIGHT, 10));
		root->Add(suggestion_list, wxSizerFlags(1).Expand().Border(wxLEFT | wxRIGHT | wxTOP | wxBOTTOM, 8));
		root->Add(diff_grid, wxSizerFlags().Expand().Border(wxLEFT | wxRIGHT | wxBOTTOM, 8));
		root->Add(detail_reason, wxSizerFlags().Expand().Border(wxLEFT | wxRIGHT | wxBOTTOM, 8));
		root->Add(btn_row, wxSizerFlags().Expand().Border(wxLEFT | wxRIGHT | wxBOTTOM, 10));

		SetSizer(root);
		SetMinSize(FromDIP(wxSize(780, 600)));
		CenterOnParent();
		RefreshModelSummary();

		settings_btn->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
			ShowAIAnalysisSettingsDialog(this);
			RefreshModelSummary();
		});
		scope_choice->Bind(wxEVT_CHOICE, [this](wxCommandEvent&) {
			style_filter->Enable(scope_choice->GetSelection() == 2);
		});
		suggestion_list->Bind(wxEVT_LISTBOX, [this](wxCommandEvent&) {
			ShowSuggestionDetail(suggestion_list->GetSelection());
		});
		detail_after->Bind(wxEVT_TEXT, [this](wxCommandEvent&) {
			int sel = suggestion_list->GetSelection();
			if (sel >= 0 && static_cast<size_t>(sel) < suggestions.size()) {
				suggestions[sel].after_raw = from_wx(detail_after->GetValue());
			}
		});
		start_btn->Bind(wxEVT_BUTTON, &DialogAIReview::OnStart, this);
		stop_btn->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
			if (running) cancel_flag->store(true);
		});
		select_all_btn->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
			for (unsigned int i = 0; i < suggestion_list->GetCount(); ++i)
				suggestion_list->Check(i, true);
		});
		deselect_all_btn->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
			for (unsigned int i = 0; i < suggestion_list->GetCount(); ++i)
				suggestion_list->Check(i, false);
		});
		apply_btn->Bind(wxEVT_BUTTON, &DialogAIReview::OnApply, this);
		close_btn->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { Close(); });
	}
};

} // namespace

void ShowAIReviewDialog(agi::Context *c) {
	DialogAIReview dlg(c);
	dlg.ShowModal();
}
