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
#include "include/aegisub/context.h"
#include "options.h"
#include "selection_controller.h"

#include <libaegisub/cajun/elements.h>
#include <libaegisub/cajun/reader.h>

#include <algorithm>
#include <atomic>
#include <cctype>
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

struct TranslateTargetRow {
	int line_id = 0;       // AssDialogue::Id for safe lookup on main thread
	int row_index = 0;
	std::string original_raw;
	std::string leading_tags;
	std::string plain_text;
	std::string style;
	std::string actor;
};

// Extract leading ASS override tag blocks (e.g. {\pos(100,200)\an8}) and plain text
// so line-level positioning/styling survives AI translation intact.
void split_leading_tags_and_plain(AssDialogue const& diag, bool preserve_tags, std::string& leading_tags, std::string& plain_text) {
	leading_tags.clear();
	plain_text.clear();
	auto blocks = diag.ParseTags();
	bool seen_plain = false;
	for (auto const& blk : blocks) {
		switch (blk->GetType()) {
			case AssBlockType::OVERRIDE:
			case AssBlockType::COMMENT:
				if (!seen_plain && preserve_tags)
					leading_tags += blk->GetText();
				break;
			case AssBlockType::PLAIN:
				seen_plain = true;
				plain_text += blk->GetText();
				break;
			case AssBlockType::DRAWING:
				break;
		}
	}
	boost::trim(plain_text);
}

std::string strip_markdown_fences(std::string s) {
	boost::trim(s);
	if (s.rfind("```", 0) == 0) {
		size_t nl = s.find('\n');
		if (nl != std::string::npos)
			s.erase(0, nl + 1);
		size_t end_fence = s.rfind("```");
		if (end_fence != std::string::npos)
			s.erase(end_fence);
	}
	boost::trim(s);
	return s;
}

std::string sanitize_translated_line(std::string s) {
	boost::replace_all(s, "\r\n", "\\N");
	boost::replace_all(s, "\r", "\\N");
	boost::replace_all(s, "\n", "\\N");
	boost::trim(s);
	return s;
}

// Parse JSON {"translations":[{"id":1,"text":"..."}]} (or bare array), with numbered-line fallback.
bool parse_translation_batch(std::string const& content, std::vector<int> const& expected_ids, std::map<int, std::string>& out_map) {
	std::string cleaned = strip_markdown_fences(agi::ai::StripThinkBlocks(content));

	auto try_parse_json_slice = [&](std::string const& slice) -> bool {
		try {
			std::istringstream iss(slice);
			json::UnknownElement root;
			json::Reader::Read(root, iss);

			auto consume_array = [&](json::Array const& arr) -> size_t {
				size_t found = 0;
				for (auto const& item : arr) {
					try {
						auto const& obj = static_cast<json::Object const&>(item);
						auto id_it = obj.find("id");
						auto text_it = obj.find("text");
						if (text_it == obj.end()) text_it = obj.find("translation");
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
						std::string txt = static_cast<json::String const&>(text_it->second);
						if (id >= 0) {
							out_map[id] = sanitize_translated_line(std::move(txt));
							++found;
						}
					} catch (...) {}
				}
				return found;
			};

			try {
				auto const& obj = static_cast<json::Object const&>(root);
				auto tr_it = obj.find("translations");
				if (tr_it != obj.end()) {
					auto const& arr = static_cast<json::Array const&>(tr_it->second);
					return consume_array(arr) > 0;
				}
				// Also support {"1": "translated", "2": "..."} object format
				size_t found = 0;
				for (auto const& [k, v] : obj) {
					try {
						int id = std::stoi(k);
						std::string txt = static_cast<json::String const&>(v);
						out_map[id] = sanitize_translated_line(std::move(txt));
						++found;
					} catch (...) {}
				}
				return found > 0;
			} catch (...) {
				auto const& arr = static_cast<json::Array const&>(root);
				return consume_array(arr) > 0;
			}
		} catch (...) {
			return false;
		}
	};

	if (try_parse_json_slice(cleaned))
		return true;

	// Extract outermost {...} or [...] if model wrapped prose around JSON
	size_t obj_start = cleaned.find('{');
	size_t obj_end = cleaned.rfind('}');
	if (obj_start != std::string::npos && obj_end != std::string::npos && obj_end > obj_start) {
		if (try_parse_json_slice(cleaned.substr(obj_start, obj_end - obj_start + 1)))
			return true;
	}
	size_t arr_start = cleaned.find('[');
	size_t arr_end = cleaned.rfind(']');
	if (arr_start != std::string::npos && arr_end != std::string::npos && arr_end > arr_start) {
		if (try_parse_json_slice(cleaned.substr(arr_start, arr_end - arr_start + 1)))
			return true;
	}

	// Fallback: numbered lines "[id] translation" or "id: translation"
	std::istringstream lines_ss(cleaned);
	std::string line;
	size_t parsed_count = 0;
	std::vector<std::string> raw_lines;
	while (std::getline(lines_ss, line)) {
		boost::trim(line);
		if (line.empty()) continue;
		raw_lines.push_back(line);
		size_t p = 0;
		if (line[p] == '[') ++p;
		size_t num_start = p;
		while (p < line.size() && std::isdigit(static_cast<unsigned char>(line[p]))) ++p;
		if (p > num_start && p < line.size() && (line[p] == ']' || line[p] == ':' || line[p] == '.' || line[p] == ')')) {
			int id = std::stoi(line.substr(num_start, p - num_start));
			++p;
			if (p < line.size() && line[p] == ':') ++p;
			std::string val = line.substr(p);
			boost::trim(val);
			if (!val.empty()) {
				out_map[id] = sanitize_translated_line(std::move(val));
				++parsed_count;
			}
		}
	}
	if (parsed_count > 0) return true;

	// Final fallback: exact line count match
	if (raw_lines.size() == expected_ids.size()) {
		for (size_t i = 0; i < expected_ids.size(); ++i)
			out_map[expected_ids[i]] = sanitize_translated_line(raw_lines[i]);
		return true;
	}
	return false;
}

class DialogAITranslate final : public wxDialog {
	agi::Context *c;
	wxStaticText *model_summary;
	wxChoice *scope_choice;
	wxChoice *style_filter;
	wxCheckBox *skip_comments;
	wxComboBox *source_lang;
	wxComboBox *target_lang;
	wxChoice *domain_choice;
	wxChoice *output_mode;
	wxComboBox *dual_style;
	wxCheckBox *preserve_tags;
	wxSpinCtrl *batch_size;
	wxTextCtrl *glossary;
	wxGauge *progress;
	wxTextCtrl *log_box;
	wxButton *start_btn;
	wxButton *cancel_btn;
	wxButton *settings_btn;

	std::shared_ptr<std::atomic_bool> alive = std::make_shared<std::atomic_bool>(true);
	std::shared_ptr<std::atomic_bool> cancel_flag = std::make_shared<std::atomic_bool>(false);
	bool running = false;

	void RefreshModelSummary() {
		std::string url = OPT_GET("Tool/AI Analysis/Base URL")->GetString();
		std::string mdl = OPT_GET("Tool/AI Analysis/Model")->GetString();
		bool local = agi::ai::IsLocalEndpoint(url);
		bool has_key = !agi::ai::ResolveApiKey(url).empty();
		std::string key_state = local ? "local (no key needed)" : (has_key ? "API key ready" : "API key not set");
		model_summary->SetLabel(to_wx("Model: " + mdl + "  |  Endpoint: " + url + "  [" + key_state + "]"));
	}

	void AppendLog(std::string const& msg) {
		log_box->AppendText(to_wx(msg + "\n"));
	}

	std::vector<TranslateTargetRow> CollectTargetRows() const {
		std::vector<TranslateTargetRow> rows;
		int scope = scope_choice->GetSelection();
		std::string filter_style = from_wx(style_filter->GetStringSelection());
		bool ignore_comments = skip_comments->GetValue();
		bool keep_tags = preserve_tags->GetValue();
		auto const& sel = c->selectionController->GetSelectedSet();

		int idx = 0;
		for (auto const& diag : c->ass->Events) {
			++idx;
			if (ignore_comments && diag.Comment) continue;
			if (scope == 1 && sel.find(const_cast<AssDialogue*>(&diag)) == sel.end()) continue;
			if (scope == 2 && diag.Style.get() != filter_style) continue;

			TranslateTargetRow r;
			r.line_id = diag.Id;
			r.row_index = idx;
			r.original_raw = diag.Text.get();
			r.style = diag.Style.get();
			r.actor = diag.Actor.get();
			split_leading_tags_and_plain(diag, keep_tags, r.leading_tags, r.plain_text);
			if (r.plain_text.empty()) continue;
			rows.push_back(std::move(r));
		}
		return rows;
	}

	void ApplyTranslations(std::vector<TranslateTargetRow> const& rows, std::map<int, std::string> const& translated, int mode, std::string const& trans_style, bool keep_tags) {
		if (translated.empty()) return;

		std::map<int, TranslateTargetRow const*> row_by_id;
		for (auto const& r : rows)
			row_by_id[r.line_id] = &r;

		size_t applied = 0;
		for (auto it = c->ass->Events.begin(); it != c->ass->Events.end(); ) {
			auto current = it++;
			auto tr_it = translated.find(current->Id);
			if (tr_it == translated.end() || tr_it->second.empty()) continue;

			auto meta_it = row_by_id.find(current->Id);
			std::string lead = (keep_tags && meta_it != row_by_id.end()) ? meta_it->second->leading_tags : "";
			std::string orig_plain = meta_it != row_by_id.end() ? meta_it->second->plain_text : current->GetStrippedText();
			std::string const& trans = tr_it->second;

			if (mode == 0) {
				// Replace original text
				current->Text = lead + trans;
			}
			else if (mode == 1) {
				// Bilingual single line: translation on top, original below
				current->Text = lead + trans + "\\N" + orig_plain;
			}
			else if (mode == 2) {
				// Bilingual single line: original on top, translation below
				current->Text = lead + orig_plain + "\\N" + trans;
			}
			else {
				// Dual-track: keep original row, insert translated sibling right after it
				auto dup = new AssDialogue(*current);
				dup->Id = 0;
				dup->SyncUid = 0;
				if (!trans_style.empty())
					dup->Style = trans_style;
				if (dup->Actor.get().empty())
					dup->Actor = "translation";
				dup->Text = lead + trans;
				c->ass->Events.insert(it, *dup);
			}
			++applied;
		}

		if (applied > 0) {
			int commit_flags = (mode == 3)
				? (AssFile::COMMIT_DIAG_ADDREM | AssFile::COMMIT_DIAG_FULL)
				: AssFile::COMMIT_DIAG_TEXT;
			c->ass->Commit(_("AI translate subtitles"), commit_flags);
			AppendLog("Applied " + std::to_string(applied) + " translated lines (press Ctrl+Z to undo all).");
		}
	}

	void OnStart(wxCommandEvent&) {
		if (running) return;

		std::string base_url = OPT_GET("Tool/AI Analysis/Base URL")->GetString();
		std::string model = OPT_GET("Tool/AI Analysis/Model")->GetString();
		std::string api_key = agi::ai::ResolveApiKey(base_url);
		if (api_key.empty() && !agi::ai::IsLocalEndpoint(base_url)) {
			ShowAIAnalysisSettingsDialog(this);
			RefreshModelSummary();
			base_url = OPT_GET("Tool/AI Analysis/Base URL")->GetString();
			model = OPT_GET("Tool/AI Analysis/Model")->GetString();
			api_key = agi::ai::ResolveApiKey(base_url);
			if (api_key.empty() && !agi::ai::IsLocalEndpoint(base_url)) {
				wxMessageBox(_("Please configure an API key (or select a local Ollama/LM Studio endpoint) in AI Settings first."), _("AI Subtitle Translation"), wxOK | wxICON_WARNING, this);
				return;
			}
		}

		auto rows = CollectTargetRows();
		if (rows.empty()) {
			wxMessageBox(_("No subtitle lines match the selected scope."), _("AI Subtitle Translation"), wxOK | wxICON_INFORMATION, this);
			return;
		}

		// Save preferences
		OPT_SET("Tool/AI Translate/Source Language")->SetString(from_wx(source_lang->GetValue()));
		OPT_SET("Tool/AI Translate/Target Language")->SetString(from_wx(target_lang->GetValue()));
		OPT_SET("Tool/AI Translate/Domain")->SetInt(domain_choice->GetSelection());
		OPT_SET("Tool/AI Translate/Output Mode")->SetInt(output_mode->GetSelection());
		OPT_SET("Tool/AI Translate/Batch Size")->SetInt(batch_size->GetValue());
		OPT_SET("Tool/AI Translate/Preserve Tags")->SetBool(preserve_tags->GetValue());
		OPT_SET("Tool/AI Translate/Glossary")->SetString(from_wx(glossary->GetValue()));

		std::string src_lang = from_wx(source_lang->GetValue());
		std::string dst_lang = from_wx(target_lang->GetValue());
		int domain = domain_choice->GetSelection();
		int mode = output_mode->GetSelection();
		std::string trans_style = from_wx(dual_style->GetValue());
		bool keep_tags = preserve_tags->GetValue();
		int chunk_sz = std::max(1, batch_size->GetValue());
		std::string extra_notes = from_wx(glossary->GetValue());
		double temperature = OPT_GET("Tool/AI Analysis/Temperature")->GetDouble();
		int max_tokens = std::max(1200, static_cast<int>(OPT_GET("Tool/AI Analysis/Max Tokens")->GetInt()));
		bool thinking = OPT_GET("Tool/AI Analysis/Thinking")->GetBool();

		running = true;
		cancel_flag->store(false);
		start_btn->Enable(false);
		settings_btn->Enable(false);
		cancel_btn->Enable(true);
		progress->SetRange(static_cast<int>(rows.size()));
		progress->SetValue(0);
		log_box->Clear();
		AppendLog("Starting AI translation: " + std::to_string(rows.size()) + " lines using model '" + model + "'...");

		auto alive_token = alive;
		auto cancel_token = cancel_flag;

		std::thread([this, alive_token, cancel_token, rows = std::move(rows), base_url, api_key, model,
		             src_lang, dst_lang, domain, mode, trans_style, keep_tags, chunk_sz, extra_notes,
		             temperature, max_tokens, thinking] {
			std::map<int, std::string> all_translations;
			std::string style_instruction;
			if (domain == 1)
				style_instruction = "These lines are song lyrics. Preserve poetic imagery, rhythm, emotional tone, and concise line length suitable for bilingual lyric subtitles.";
			else if (domain == 2)
				style_instruction = "These lines are documentary/educational subtitles. Prioritize terminology accuracy, faithful meaning, and clear phrasing.";
			else
				style_instruction = "These lines are film/TV dialogue subtitles. Use natural, idiomatic, concise subtitle phrasing matching the speaker's tone.";

			std::string system_prompt =
				"You are a professional subtitle translator. Translate each numbered item into " + dst_lang + ". "
				+ style_instruction + " "
				+ "Preserve \\N line breaks when appropriate. Do NOT add explanations, notes, or markdown. "
				+ "Return STRICT JSON ONLY in the exact schema: {\"translations\":[{\"id\":123,\"text\":\"translated line\"}]}. "
				+ "Every input id MUST appear exactly once in translations.";
			if (!extra_notes.empty())
				system_prompt += "\nGlossary / style instructions:\n" + extra_notes;

			size_t total = rows.size();
			size_t done = 0;
			bool had_error = false;
			std::string last_error;

			for (size_t offset = 0; offset < total && !cancel_token->load(); offset += static_cast<size_t>(chunk_sz)) {
				size_t end = std::min(total, offset + static_cast<size_t>(chunk_sz));
				std::vector<int> batch_ids;
				std::ostringstream user_prompt;
				user_prompt << "Source language: " << (src_lang.empty() ? "Auto-detect" : src_lang)
				            << "\nTarget language: " << dst_lang << "\n";

				// Include up to 2 preceding lines as read-only context
				if (offset > 0) {
					user_prompt << "\nContext (previous lines, DO NOT include in JSON output):\n";
					size_t ctx_start = offset >= 2 ? offset - 2 : 0;
					for (size_t k = ctx_start; k < offset; ++k)
						user_prompt << "- " << rows[k].plain_text << "\n";
				}

				user_prompt << "\nTranslate ONLY these lines and return JSON:\n[";
				for (size_t i = offset; i < end; ++i) {
					if (i > offset) user_prompt << ",";
					batch_ids.push_back(rows[i].line_id);
					user_prompt << "{\"id\":" << rows[i].line_id;
					if (!rows[i].actor.empty())
						user_prompt << ",\"speaker\":\"" << agi::ai::JsonEscape(rows[i].actor) << "\"";
					user_prompt << ",\"text\":\"" << agi::ai::JsonEscape(rows[i].plain_text) << "\"}";
				}
				user_prompt << "]";

				agi::ai::ChatRequest req;
				req.base_url = base_url;
				req.api_key = api_key;
				req.model = model;
				req.temperature = temperature;
				req.max_tokens = std::max(max_tokens, static_cast<int>((end - offset) * 160));
				req.thinking = thinking;
				req.json_mode = true;
				req.strip_thinking_tags = true;
				req.timeout_seconds = 180;
				req.cancel_flag = cancel_token.get();
				req.messages = {
					{ "system", system_prompt },
					{ "user", user_prompt.str() }
				};

				agi::ai::ChatResponse resp;
				std::string err;
				bool ok = agi::ai::ChatCompletion(req, resp, err);
				std::map<int, std::string> batch_map;
				if (ok) {
					if (!parse_translation_batch(resp.content, batch_ids, batch_map)) {
						ok = false;
						err = "Failed to parse JSON translation batch. Raw excerpt: " + resp.content.substr(0, 300);
					}
				}

				std::string batch_log;
				if (ok) {
					for (auto const& [id, txt] : batch_map)
						all_translations[id] = txt;
					done = end;
					batch_log = "Batch " + std::to_string(offset + 1) + "-" + std::to_string(end)
						+ " OK (" + std::to_string(batch_map.size()) + "/" + std::to_string(batch_ids.size()) + " lines)";
					if (resp.used_compat_fallback)
						batch_log += " [auto-compat: " + resp.compat_note + "]";
				}
				else {
					had_error = true;
					last_error = err;
					batch_log = "Batch " + std::to_string(offset + 1) + "-" + std::to_string(end) + " FAILED: " + err;
				}

				if (alive_token->load() && wxTheApp) {
					wxTheApp->CallAfter([this, alive_token, done, batch_log] {
						if (!alive_token->load()) return;
						progress->SetValue(static_cast<int>(done));
						AppendLog(batch_log);
					});
				}
				if (had_error) break;
			}

			bool cancelled = cancel_token->load();
			if (alive_token->load() && wxTheApp) {
				wxTheApp->CallAfter([this, alive_token, rows = std::move(rows), all_translations = std::move(all_translations),
				                     mode, trans_style, keep_tags, cancelled, had_error, last_error] {
					if (!alive_token->load()) return;
					running = false;
					start_btn->Enable(true);
					settings_btn->Enable(true);
					cancel_btn->Enable(false);

					if (!all_translations.empty())
						ApplyTranslations(rows, all_translations, mode, trans_style, keep_tags);

					if (cancelled)
						AppendLog("Translation cancelled.");
					else if (had_error)
						wxMessageBox(to_wx("Translation stopped with error:\n" + last_error), _("AI Subtitle Translation"), wxOK | wxICON_ERROR, this);
					else
						AppendLog("All batches completed successfully!");
				});
			}
		}).detach();
	}

	void OnCancel(wxCommandEvent&) {
		if (running) {
			cancel_flag->store(true);
			AppendLog("Cancelling current request...");
		}
	}

public:
	~DialogAITranslate() {
		cancel_flag->store(true);
		alive->store(false);
	}

	DialogAITranslate(agi::Context *c)
	: wxDialog(c->parent, -1, _("AI Subtitle Translation"), wxDefaultPosition, wxSize(760, 620), wxDEFAULT_DIALOG_STYLE | wxRESIZE_BORDER)
	, c(c)
	{
		model_summary = new wxStaticText(this, -1, "");
		settings_btn = new wxButton(this, -1, _("AI Model Settings..."));

		auto top_bar = new wxBoxSizer(wxHORIZONTAL);
		top_bar->Add(model_summary, wxSizerFlags(1).Center().Border(wxRIGHT, 8));
		top_bar->Add(settings_btn, wxSizerFlags(0).Center());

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

		wxArrayString src_langs;
		for (char const* l : { "Auto-detect", "English", "Japanese", "Korean", "Simplified Chinese", "Traditional Chinese", "French", "German", "Spanish", "Russian" })
			src_langs.Add(l);
		std::string saved_src = OPT_GET("Tool/AI Translate/Source Language")->GetString();
		source_lang = new wxComboBox(this, -1, to_wx(saved_src.empty() ? "Auto-detect" : saved_src), wxDefaultPosition, wxDefaultSize, src_langs);

		wxArrayString dst_langs;
		for (char const* l : { "Simplified Chinese", "Traditional Chinese", "English", "Japanese", "Korean", "French", "German", "Spanish", "Russian" })
			dst_langs.Add(l);
		std::string saved_dst = OPT_GET("Tool/AI Translate/Target Language")->GetString();
		if (saved_dst.empty()) saved_dst = OPT_GET("Tool/AI Analysis/Target Language")->GetString();
		target_lang = new wxComboBox(this, -1, to_wx(saved_dst.empty() ? "Simplified Chinese" : saved_dst), wxDefaultPosition, wxDefaultSize, dst_langs);

		wxArrayString domains;
		domains.Add(_("Film / TV Dialogue (natural & concise)"));
		domains.Add(_("Song Lyrics (poetic & rhythmic)"));
		domains.Add(_("Documentary / Technical (faithful terminology)"));
		domain_choice = new wxChoice(this, -1, wxDefaultPosition, wxDefaultSize, domains);
		domain_choice->SetSelection(std::clamp<int>(static_cast<int>(OPT_GET("Tool/AI Translate/Domain")->GetInt()), 0, 2));

		wxArrayString modes;
		modes.Add(_("Replace original text"));
		modes.Add(_("Bilingual single line (Translation on top / Original below)"));
		modes.Add(_("Bilingual single line (Original on top / Translation below)"));
		modes.Add(_("Dual-track rows (Keep original, insert translated row)"));
		output_mode = new wxChoice(this, -1, wxDefaultPosition, wxDefaultSize, modes);
		output_mode->SetSelection(std::clamp<int>(static_cast<int>(OPT_GET("Tool/AI Translate/Output Mode")->GetInt()), 0, 3));

		dual_style = new wxComboBox(this, -1, styles.empty() ? wxString("Default") : styles[0], wxDefaultPosition, wxDefaultSize, styles);
		dual_style->Enable(output_mode->GetSelection() == 3);

		preserve_tags = new wxCheckBox(this, -1, _("Preserve leading ASS override tags (e.g. {\\an8}, {\\pos(...)})"));
		preserve_tags->SetValue(OPT_GET("Tool/AI Translate/Preserve Tags")->GetBool());

		batch_size = new wxSpinCtrl(this, -1, "", wxDefaultPosition, wxDefaultSize, wxSP_ARROW_KEYS, 1, 50,
			std::clamp<int>(static_cast<int>(OPT_GET("Tool/AI Translate/Batch Size")->GetInt()), 1, 50));

		glossary = new wxTextCtrl(this, -1, to_wx(OPT_GET("Tool/AI Translate/Glossary")->GetString()),
			wxDefaultPosition, wxSize(-1, 64), wxTE_MULTILINE);
		glossary->SetHint(_("Optional glossary / character names / tone instructions (e.g. 'Aurora -> 欧若拉; keep slang casual')"));

		progress = new wxGauge(this, -1, 100);
		log_box = new wxTextCtrl(this, -1, "", wxDefaultPosition, wxDefaultSize, wxTE_MULTILINE | wxTE_READONLY);

		start_btn = new wxButton(this, -1, _("Start Translation"));
		cancel_btn = new wxButton(this, -1, _("Stop"));
		cancel_btn->Enable(false);
		auto close_btn = new wxButton(this, wxID_CLOSE, _("Close"));

		auto grid = new wxFlexGridSizer(2, 6, 8);
		grid->AddGrowableCol(1, 1);

		auto scope_row = new wxBoxSizer(wxHORIZONTAL);
		scope_row->Add(scope_choice, wxSizerFlags(1).Expand().Border(wxRIGHT, 6));
		scope_row->Add(style_filter, wxSizerFlags(1).Expand().Border(wxRIGHT, 6));
		scope_row->Add(skip_comments, wxSizerFlags(0).Center());

		grid->Add(new wxStaticText(this, -1, _("Scope")), wxSizerFlags().Center().Right());
		grid->Add(scope_row, wxSizerFlags(1).Expand());
		grid->Add(new wxStaticText(this, -1, _("Source language")), wxSizerFlags().Center().Right());
		grid->Add(source_lang, wxSizerFlags(1).Expand());
		grid->Add(new wxStaticText(this, -1, _("Target language")), wxSizerFlags().Center().Right());
		grid->Add(target_lang, wxSizerFlags(1).Expand());
		grid->Add(new wxStaticText(this, -1, _("Translation style")), wxSizerFlags().Center().Right());
		grid->Add(domain_choice, wxSizerFlags(1).Expand());
		grid->Add(new wxStaticText(this, -1, _("Output mode")), wxSizerFlags().Center().Right());
		grid->Add(output_mode, wxSizerFlags(1).Expand());
		grid->Add(new wxStaticText(this, -1, _("Dual-track style")), wxSizerFlags().Center().Right());
		grid->Add(dual_style, wxSizerFlags(1).Expand());
		grid->Add(new wxStaticText(this, -1, _("Lines per batch")), wxSizerFlags().Center().Right());
		grid->Add(batch_size, wxSizerFlags(0));

		auto btn_row = new wxBoxSizer(wxHORIZONTAL);
		btn_row->Add(start_btn, wxSizerFlags().Border(wxRIGHT, 6));
		btn_row->Add(cancel_btn, wxSizerFlags().Border(wxRIGHT, 6));
		btn_row->AddStretchSpacer();
		btn_row->Add(close_btn);

		auto main = new wxBoxSizer(wxVERTICAL);
		main->Add(top_bar, wxSizerFlags().Expand().Border());
		main->Add(grid, wxSizerFlags().Expand().Border(wxLEFT | wxRIGHT | wxBOTTOM));
		main->Add(preserve_tags, wxSizerFlags().Expand().Border(wxLEFT | wxRIGHT | wxBOTTOM));
		main->Add(new wxStaticText(this, -1, _("Glossary & Custom Prompt:")), wxSizerFlags().Border(wxLEFT | wxRIGHT));
		main->Add(glossary, wxSizerFlags().Expand().Border(wxLEFT | wxRIGHT | wxBOTTOM));
		main->Add(progress, wxSizerFlags().Expand().Border(wxLEFT | wxRIGHT | wxBOTTOM));
		main->Add(log_box, wxSizerFlags(1).Expand().Border(wxLEFT | wxRIGHT | wxBOTTOM));
		main->Add(btn_row, wxSizerFlags().Expand().Border(wxLEFT | wxRIGHT | wxBOTTOM));
		SetSizer(main);
		CenterOnParent();
		RefreshModelSummary();

		scope_choice->Bind(wxEVT_CHOICE, [this](wxCommandEvent&) {
			style_filter->Enable(scope_choice->GetSelection() == 2);
		});
		output_mode->Bind(wxEVT_CHOICE, [this](wxCommandEvent&) {
			dual_style->Enable(output_mode->GetSelection() == 3);
		});
		settings_btn->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
			ShowAIAnalysisSettingsDialog(this);
			RefreshModelSummary();
		});
		start_btn->Bind(wxEVT_BUTTON, &DialogAITranslate::OnStart, this);
		cancel_btn->Bind(wxEVT_BUTTON, &DialogAITranslate::OnCancel, this);
		Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
			if (running) cancel_flag->store(true);
			EndModal(wxID_CLOSE);
		}, wxID_CLOSE);
	}
};

} // namespace

void ShowAITranslateDialog(agi::Context *c) {
	DialogAITranslate(c).ShowModal();
}
