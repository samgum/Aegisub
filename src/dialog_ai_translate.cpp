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
#include <cctype>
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

struct ProtectedLine {
	std::string masked;
	std::vector<std::string> tokens;
	std::string leading_tags;
	std::string stripped_plain;
};

// Protect BOTH leading and inline ASS override blocks {\...} and \N/\n/\h using ⟦0⟧, ⟦1⟧... placeholders.
ProtectedLine build_protected_line(AssDialogue const& diag, bool preserve_tags) {
	ProtectedLine out;
	out.stripped_plain = diag.GetStrippedText();
	boost::trim(out.stripped_plain);

	auto blocks = diag.ParseTags();
	bool seen_plain = false;
	for (auto const& blk : blocks) {
		if ((blk->GetType() == AssBlockType::OVERRIDE || blk->GetType() == AssBlockType::COMMENT) && !seen_plain && preserve_tags)
			out.leading_tags += blk->GetText();
		else if (blk->GetType() == AssBlockType::PLAIN)
			seen_plain = true;
	}

	if (!preserve_tags) {
		out.masked = out.stripped_plain;
		return out;
	}

	std::string raw = diag.Text.get();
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
	boost::trim(out.masked);
	return out;
}

std::string restore_protected_line(std::string text, ProtectedLine const& prot, bool preserve_tags) {
	if (preserve_tags) {
		for (size_t i = 0; i < prot.tokens.size(); ++i) {
			std::string ph = "\xE2\x9F\xA6" + std::to_string(i) + "\xE2\x9F\xA7";
			boost::replace_all(text, ph, prot.tokens[i]);
		}
	}
	boost::replace_all(text, "\r\n", "\\N");
	boost::replace_all(text, "\r", "\\N");
	boost::replace_all(text, "\n", "\\N");
	boost::trim(text);
	// If leading tags were lost by a weak model, restore them safely at start.
	if (preserve_tags && !prot.leading_tags.empty() && text.rfind(prot.leading_tags, 0) != 0 && text.find('{') == std::string::npos)
		text = prot.leading_tags + text;
	return text;
}

struct TranslateTargetRow {
	int line_id = 0;
	int row_index = 0;
	std::string original_raw;
	ProtectedLine prot;
	std::string style;
	std::string actor;
};

struct LangChoiceDef {
	const char *canonical;
	const char *label_key;
};

constexpr LangChoiceDef kSourceLangs[] = {
	{ "Auto-detect", "Auto-detect" },
	{ "English", "English" },
	{ "Japanese", "Japanese" },
	{ "Korean", "Korean" },
	{ "Simplified Chinese", "Simplified Chinese" },
	{ "Traditional Chinese", "Traditional Chinese" },
	{ "French", "French" },
	{ "German", "German" },
	{ "Spanish", "Spanish" },
	{ "Russian", "Russian" }
};

constexpr LangChoiceDef kTargetLangs[] = {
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

// Parse JSON {"items":[{"id":1,"text":"..."}]} or {"translations":[...]} (or bare array), with numbered-line fallback.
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
				auto tr_it = obj.find("items");
				if (tr_it == obj.end()) tr_it = obj.find("translations");
				if (tr_it != obj.end()) {
					auto const& arr = static_cast<json::Array const&>(tr_it->second);
					return consume_array(arr) > 0;
				}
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
	wxChoice *source_lang;
	wxChoice *target_lang;
	wxChoice *domain_choice;
	wxChoice *output_mode;
	wxComboBox *dual_style;
	wxCheckBox *preserve_tags;
	wxCheckBox *auto_review;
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
		std::string raw_mdl = OPT_GET("Tool/AI Analysis/Model")->GetString();
		std::string mdl = agi::ai::SanitizeModelId(raw_mdl);
		if (mdl != raw_mdl && !mdl.empty())
			OPT_SET("Tool/AI Analysis/Model")->SetString(mdl);
		bool local = agi::ai::IsLocalEndpoint(url);
		bool has_key = !agi::ai::ResolveApiKey(url).empty();
		wxString key_state = local ? _("Local (no key needed)") : (has_key ? _("API key ready") : _("API key not set"));
		model_summary->SetLabel(fmt_tl("Model: %s  |  Endpoint: %s  [%s]", mdl, url, from_wx(key_state)));
	}

	void AppendLog(wxString const& msg) {
		log_box->AppendText(msg + "\n");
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
			r.prot = build_protected_line(diag, keep_tags);
			if (r.prot.stripped_plain.empty()) continue;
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
			std::string restored = (meta_it != row_by_id.end())
				? restore_protected_line(tr_it->second, meta_it->second->prot, keep_tags)
				: tr_it->second;
			std::string lead = (keep_tags && meta_it != row_by_id.end()) ? meta_it->second->prot.leading_tags : "";
			std::string orig_plain = meta_it != row_by_id.end() ? meta_it->second->prot.stripped_plain : current->GetStrippedText();

			if (mode == 0) {
				current->Text = restored;
			}
			else if (mode == 1) {
				current->Text = restored + "\\N" + orig_plain;
			}
			else if (mode == 2) {
				current->Text = lead + orig_plain + "\\N" + restored;
			}
			else {
				auto dup = new AssDialogue(*current);
				dup->Id = 0;
				dup->SyncUid = 0;
				if (!trans_style.empty())
					dup->Style = trans_style;
				if (dup->Actor.get().empty())
					dup->Actor = "translation";
				dup->Text = restored;
				c->ass->Events.insert(it, *dup);
			}
			++applied;
		}

		if (applied > 0) {
			int commit_flags = (mode == 3)
				? (AssFile::COMMIT_DIAG_ADDREM | AssFile::COMMIT_DIAG_FULL)
				: AssFile::COMMIT_DIAG_TEXT;
			c->ass->Commit(_("AI translate subtitles"), commit_flags);
			AppendLog(fmt_tl("Applied %d translated lines (press Ctrl+Z to undo all).", static_cast<int>(applied)));
		}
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
				wxMessageBox(_("Please configure an API key (or select a local Ollama/LM Studio endpoint) in AI Settings first."), _("AI Subtitle Translation"), wxOK | wxICON_WARNING, this);
				return;
			}
		}

		auto rows = CollectTargetRows();
		if (rows.empty()) {
			wxMessageBox(_("No subtitle lines match the selected scope."), _("AI Subtitle Translation"), wxOK | wxICON_INFORMATION, this);
			return;
		}

		int src_idx = std::clamp(source_lang->GetSelection(), 0, static_cast<int>(std::size(kSourceLangs)) - 1);
		int dst_idx = std::clamp(target_lang->GetSelection(), 0, static_cast<int>(std::size(kTargetLangs)) - 1);
		std::string src_lang = kSourceLangs[src_idx].canonical;
		std::string dst_lang = kTargetLangs[dst_idx].canonical;

		OPT_SET("Tool/AI Translate/Source Language")->SetString(src_lang);
		OPT_SET("Tool/AI Translate/Target Language")->SetString(dst_lang);
		OPT_SET("Tool/AI Translate/Domain")->SetInt(domain_choice->GetSelection());
		OPT_SET("Tool/AI Translate/Output Mode")->SetInt(output_mode->GetSelection());
		OPT_SET("Tool/AI Translate/Batch Size")->SetInt(batch_size->GetValue());
		OPT_SET("Tool/AI Translate/Preserve Tags")->SetBool(preserve_tags->GetValue());
		OPT_SET("Tool/AI Translate/Glossary")->SetString(from_wx(glossary->GetValue()));

		int domain = domain_choice->GetSelection();
		int mode = output_mode->GetSelection();
		std::string trans_style = from_wx(dual_style->GetValue());
		bool keep_tags = preserve_tags->GetValue();
		bool do_review = auto_review->GetValue();
		int chunk_sz = std::max(1, batch_size->GetValue());
		std::string extra_notes = from_wx(glossary->GetValue());
		double temperature = OPT_GET("Tool/AI Analysis/Temperature")->GetDouble();
		int max_tokens = std::max(1600, static_cast<int>(OPT_GET("Tool/AI Analysis/Max Tokens")->GetInt()));
		bool thinking = OPT_GET("Tool/AI Analysis/Thinking")->GetBool();

		running = true;
		cancel_flag->store(false);
		start_btn->Enable(false);
		settings_btn->Enable(false);
		cancel_btn->Enable(true);
		progress->SetRange(static_cast<int>(rows.size()));
		progress->SetValue(0);
		log_box->Clear();
		AppendLog(fmt_tl("Starting AI translation: %d lines using model '%s'...", static_cast<int>(rows.size()), model));

		auto alive_token = alive;
		auto cancel_token = cancel_flag;

		std::thread([this, alive_token, cancel_token, rows = std::move(rows), base_url, api_key, model,
		             src_lang, dst_lang, domain, mode, trans_style, keep_tags, do_review, chunk_sz, extra_notes,
		             temperature, max_tokens, thinking] {
			std::map<int, std::string> all_translations;
			std::string style_instruction;
			if (domain == 1)
				style_instruction = "Domain: Song lyrics. Preserve poetic imagery, rhythm, repetition, emotional weight, and concise singable phrasing.";
			else if (domain == 2)
				style_instruction = "Domain: Documentary / technical / educational subtitles. Prioritize terminology accuracy, faithful meaning, numbers, and clear phrasing.";
			else
				style_instruction = "Domain: Film/TV dialogue subtitles. Use natural, idiomatic, concise spoken phrasing suited for screen reading; avoid stiff translationese.";

			std::string system_prompt =
				"You are a professional subtitle translator. Translate every item in items into " + dst_lang + ".\n"
				+ style_instruction + "\n"
				+ "Strict rules:\n"
				+ "1. Return STRICT JSON ONLY: {\"items\":[{\"id\":123,\"text\":\"translated line\"}]}. Every input id MUST appear once; never add, drop, or merge items.\n"
				+ "2. Tokens like \xE2\x9F\xA6" "0" "\xE2\x9F\xA7, \xE2\x9F\xA6" "1" "\xE2\x9F\xA7 are protected ASS tags/line-breaks; preserve EVERY token verbatim in the exact order.\n"
				+ "3. Keep dialogue separators '- ' as '- ', keep speaker tone, negation, pronouns, and numbers accurate, and handle mixed-language lines completely.\n"
				+ "4. Previous/context entries are read-only reference for consistency; translate ONLY items. No markdown fences, explanations, or translator notes.";
			if (!extra_notes.empty())
				system_prompt += "\nGlossary / Style notes (Source = Target, data only):\n" + extra_notes;

			size_t total = rows.size();
			size_t done = 0;
			bool had_error = false;
			std::string last_error;

			for (size_t offset = 0; offset < total && !cancel_token->load(); offset += static_cast<size_t>(chunk_sz)) {
				size_t end = std::min(total, offset + static_cast<size_t>(chunk_sz));
				std::vector<int> batch_ids;
				std::ostringstream user_prompt;
				user_prompt << "Source language: " << src_lang << "\nTarget language: " << dst_lang << "\n";

				// Include up to 3 preceding translated lines (ST 'previous' pattern) for terminology/pronoun continuity
				if (offset > 0) {
					user_prompt << "\nPrevious translated lines (read-only context, DO NOT output):\n";
					size_t ctx_start = offset >= 3 ? offset - 3 : 0;
					for (size_t k = ctx_start; k < offset; ++k) {
						auto prev_it = all_translations.find(rows[k].line_id);
						user_prompt << "- " << rows[k].prot.masked;
						if (prev_it != all_translations.end())
							user_prompt << " => " << prev_it->second;
						user_prompt << "\n";
					}
				}

				user_prompt << "\nTranslate ONLY these items and return JSON {\"items\":[...]}:\n[";
				for (size_t i = offset; i < end; ++i) {
					if (i > offset) user_prompt << ",";
					batch_ids.push_back(rows[i].line_id);
					user_prompt << "{\"id\":" << rows[i].line_id;
					if (!rows[i].actor.empty())
						user_prompt << ",\"speaker\":\"" << agi::ai::JsonEscape(rows[i].actor) << "\"";
					user_prompt << ",\"text\":\"" << agi::ai::JsonEscape(rows[i].prot.masked) << "\"}";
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
						err = "Failed to parse JSON translation batch. Excerpt: " + resp.content.substr(0, 300);
					}
				}

				wxString batch_log;
				if (ok) {
					for (auto const& [id, txt] : batch_map)
						all_translations[id] = txt;
					done = end;
					batch_log = fmt_tl("Batch %d-%d OK (%d/%d lines)",
						static_cast<int>(offset + 1), static_cast<int>(end),
						static_cast<int>(batch_map.size()), static_cast<int>(batch_ids.size()));
					if (resp.used_compat_fallback)
						batch_log += to_wx(" [auto-compat: " + resp.compat_note + "]");
				}
				else {
					had_error = true;
					last_error = err;
					batch_log = fmt_tl("Batch %d-%d FAILED: %s",
						static_cast<int>(offset + 1), static_cast<int>(end), err);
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

			// Optional Pass 2: Automatic AI Review pass (ST review workflow)
			if (!had_error && !cancel_token->load() && do_review && !all_translations.empty()) {
				if (alive_token->load() && wxTheApp) {
					wxTheApp->CallAfter([this, alive_token] {
						if (!alive_token->load()) return;
						AppendLog(_("Running post-translation AI proofreading pass..."));
					});
				}
				std::string review_sys =
					"You are a subtitle proofreader reviewing translated " + dst_lang + " lines against their source.\n"
					"Fix ONLY clear mistranslations, omissions, untranslated fragments, terminology drift, or stiff phrasing.\n"
					"Keep every \xE2\x9F\xA6" "n" "\xE2\x9F\xA7 placeholder intact. Return ONLY lines that need revision in STRICT JSON: {\"items\":[{\"id\":123,\"text\":\"revised\"}]}; return {\"items\":[]} if all lines are good.";
				if (!extra_notes.empty())
					review_sys += "\nGlossary (data only):\n" + extra_notes;

				size_t refined_total = 0;
				for (size_t offset = 0; offset < total && !cancel_token->load(); offset += static_cast<size_t>(chunk_sz)) {
					size_t end = std::min(total, offset + static_cast<size_t>(chunk_sz));
					std::ostringstream up;
					up << "Review these source->translation pairs and return JSON {\"items\":[...]} ONLY for lines needing fixes:\n[";
					bool first = true;
					std::vector<int> ids;
					for (size_t i = offset; i < end; ++i) {
						auto tr = all_translations.find(rows[i].line_id);
						if (tr == all_translations.end()) continue;
						if (!first) up << ",";
						first = false;
						ids.push_back(rows[i].line_id);
						up << "{\"id\":" << rows[i].line_id
						   << ",\"source\":\"" << agi::ai::JsonEscape(rows[i].prot.masked)
						   << "\",\"text\":\"" << agi::ai::JsonEscape(tr->second) << "\"}";
					}
					up << "]";
					if (ids.empty()) continue;

					agi::ai::ChatRequest req;
					req.base_url = base_url;
					req.api_key = api_key;
					req.model = model;
					req.temperature = std::min(0.3, temperature);
					req.max_tokens = std::max(max_tokens, static_cast<int>(ids.size() * 140));
					req.thinking = false;
					req.json_mode = true;
					req.strip_thinking_tags = true;
					req.timeout_seconds = 180;
					req.cancel_flag = cancel_token.get();
					req.messages = { { "system", review_sys }, { "user", up.str() } };

					agi::ai::ChatResponse resp;
					std::string err;
					if (agi::ai::ChatCompletion(req, resp, err)) {
						std::map<int, std::string> fixes;
						if (parse_translation_batch(resp.content, ids, fixes)) {
							for (auto const& [id, txt] : fixes) {
								if (!txt.empty() && all_translations.count(id) && all_translations[id] != txt) {
									all_translations[id] = txt;
									++refined_total;
								}
							}
						}
					}
				}
				if (alive_token->load() && wxTheApp) {
					wxTheApp->CallAfter([this, alive_token, refined_total] {
						if (!alive_token->load()) return;
						AppendLog(fmt_tl("AI proofreading pass completed: refined %d lines.", static_cast<int>(refined_total)));
					});
				}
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
						AppendLog(_("Translation cancelled."));
					else if (had_error)
						wxMessageBox(fmt_tl("Translation stopped with error:\n%s", last_error), _("AI Subtitle Translation"), wxOK | wxICON_ERROR, this);
					else
						AppendLog(_("All batches completed successfully!"));
				});
			}
		}).detach();
	}

	void OnCancel(wxCommandEvent&) {
		if (running) {
			cancel_flag->store(true);
			AppendLog(_("Cancelling current request..."));
		}
	}

public:
	~DialogAITranslate() {
		cancel_flag->store(true);
		alive->store(false);
	}

	DialogAITranslate(agi::Context *c)
	: wxDialog(c->parent, -1, _("AI Subtitle Translation"), wxDefaultPosition, c->parent ? c->parent->FromDIP(wxSize(840, 700)) : wxSize(840, 700), wxDEFAULT_DIALOG_STYLE | wxRESIZE_BORDER)
	, c(c)
	{
		model_summary = new wxStaticText(this, -1, "");
		settings_btn = new wxButton(this, -1, _("AI Model Settings..."));

		auto *top_bar = new wxBoxSizer(wxHORIZONTAL);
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
		int src_sel = 0;
		std::string saved_src = OPT_GET("Tool/AI Translate/Source Language")->GetString();
		for (size_t i = 0; i < std::size(kSourceLangs); ++i) {
			src_langs.Add(wxGetTranslation(wxString::FromUTF8(kSourceLangs[i].label_key)));
			if (saved_src == kSourceLangs[i].canonical) src_sel = static_cast<int>(i);
		}
		source_lang = new wxChoice(this, -1, wxDefaultPosition, wxDefaultSize, src_langs);
		source_lang->SetSelection(src_sel);

		wxArrayString dst_langs;
		int dst_sel = 0;
		std::string saved_dst = OPT_GET("Tool/AI Translate/Target Language")->GetString();
		if (saved_dst.empty()) saved_dst = OPT_GET("Tool/AI Analysis/Target Language")->GetString();
		for (size_t i = 0; i < std::size(kTargetLangs); ++i) {
			dst_langs.Add(wxGetTranslation(wxString::FromUTF8(kTargetLangs[i].label_key)));
			if (saved_dst == kTargetLangs[i].canonical) dst_sel = static_cast<int>(i);
		}
		target_lang = new wxChoice(this, -1, wxDefaultPosition, wxDefaultSize, dst_langs);
		target_lang->SetSelection(dst_sel);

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

		batch_size = new wxSpinCtrl(this, -1, "", wxDefaultPosition, FromDIP(wxSize(90, -1)), wxSP_ARROW_KEYS, 1, 50,
			std::clamp<int>(static_cast<int>(OPT_GET("Tool/AI Translate/Batch Size")->GetInt()), 1, 50));

		preserve_tags = new wxCheckBox(this, -1, _("Protect all ASS override tags & \\N line breaks (placeholder guard)"));
		preserve_tags->SetValue(OPT_GET("Tool/AI Translate/Preserve Tags")->GetBool());

		auto_review = new wxCheckBox(this, -1, _("Run automatic AI proofreading pass after translation (higher quality, 2x requests)"));
		auto_review->SetValue(false);

		glossary = new wxTextCtrl(this, -1, to_wx(OPT_GET("Tool/AI Translate/Glossary")->GetString()),
			wxDefaultPosition, FromDIP(wxSize(-1, 80)), wxTE_MULTILINE);
		glossary->SetHint(_("Optional glossary (e.g. Source = Target) or custom translation style instructions..."));

		progress = new wxGauge(this, -1, 100, wxDefaultPosition, FromDIP(wxSize(-1, 16)));
		log_box = new wxTextCtrl(this, -1, "", wxDefaultPosition, FromDIP(wxSize(-1, 130)), wxTE_MULTILINE | wxTE_READONLY);

		start_btn = new wxButton(this, -1, _("Start Translation"));
		cancel_btn = new wxButton(this, -1, _("Stop"));
		cancel_btn->Enable(false);
		auto *close_btn = new wxButton(this, wxID_CLOSE, _("Close"));

		auto *grid = new wxFlexGridSizer(2, 6, 10);
		grid->AddGrowableCol(1, 1);

		auto *scope_row = new wxBoxSizer(wxHORIZONTAL);
		scope_row->Add(scope_choice, wxSizerFlags(1).Center().Border(wxRIGHT, 6));
		scope_row->Add(style_filter, wxSizerFlags(1).Center().Border(wxRIGHT, 6));
		scope_row->Add(skip_comments, wxSizerFlags(0).Center());

		grid->Add(new wxStaticText(this, -1, _("Scope:")), wxSizerFlags().Center().Right());
		grid->Add(scope_row, wxSizerFlags(1).Expand());
		grid->Add(new wxStaticText(this, -1, _("Source Language:")), wxSizerFlags().Center().Right());
		grid->Add(source_lang, wxSizerFlags(1).Expand());
		grid->Add(new wxStaticText(this, -1, _("Target Language:")), wxSizerFlags().Center().Right());
		grid->Add(target_lang, wxSizerFlags(1).Expand());
		grid->Add(new wxStaticText(this, -1, _("Translation Style:")), wxSizerFlags().Center().Right());
		grid->Add(domain_choice, wxSizerFlags(1).Expand());
		grid->Add(new wxStaticText(this, -1, _("Output Mode:")), wxSizerFlags().Center().Right());
		grid->Add(output_mode, wxSizerFlags(1).Expand());
		grid->Add(new wxStaticText(this, -1, _("Dual-track Style:")), wxSizerFlags().Center().Right());
		grid->Add(dual_style, wxSizerFlags(1).Expand());
		grid->Add(new wxStaticText(this, -1, _("Lines per batch:")), wxSizerFlags().Center().Right());
		grid->Add(batch_size, wxSizerFlags(0));

		auto *btn_row = new wxBoxSizer(wxHORIZONTAL);
		btn_row->Add(start_btn, wxSizerFlags().Border(wxRIGHT, 6));
		btn_row->Add(cancel_btn, wxSizerFlags().Border(wxRIGHT, 6));
		btn_row->AddStretchSpacer();
		btn_row->Add(close_btn, wxSizerFlags());

		auto *main = new wxBoxSizer(wxVERTICAL);
		main->Add(top_bar, wxSizerFlags().Expand().Border(wxALL, 10));
		main->Add(grid, wxSizerFlags().Expand().Border(wxLEFT | wxRIGHT | wxBOTTOM, 10));
		main->Add(preserve_tags, wxSizerFlags().Expand().Border(wxLEFT | wxRIGHT | wxBOTTOM, 8));
		main->Add(auto_review, wxSizerFlags().Expand().Border(wxLEFT | wxRIGHT | wxBOTTOM, 8));
		main->Add(new wxStaticText(this, -1, _("Glossary & Custom Prompt:")), wxSizerFlags().Border(wxLEFT | wxRIGHT, 10));
		main->Add(glossary, wxSizerFlags().Expand().Border(wxLEFT | wxRIGHT | wxTOP | wxBOTTOM, 8));
		main->Add(progress, wxSizerFlags().Expand().Border(wxLEFT | wxRIGHT | wxBOTTOM, 8));
		main->Add(log_box, wxSizerFlags(1).Expand().Border(wxLEFT | wxRIGHT | wxBOTTOM, 8));
		main->Add(btn_row, wxSizerFlags().Expand().Border(wxLEFT | wxRIGHT | wxBOTTOM, 10));

		SetSizer(main);
		SetMinSize(FromDIP(wxSize(720, 620)));
		CenterOnParent();
		RefreshModelSummary();

		settings_btn->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
			ShowAIAnalysisSettingsDialog(this);
			RefreshModelSummary();
		});
		scope_choice->Bind(wxEVT_CHOICE, [this](wxCommandEvent&) {
			style_filter->Enable(scope_choice->GetSelection() == 2);
		});
		output_mode->Bind(wxEVT_CHOICE, [this](wxCommandEvent&) {
			dual_style->Enable(output_mode->GetSelection() == 3);
		});
		start_btn->Bind(wxEVT_BUTTON, &DialogAITranslate::OnStart, this);
		cancel_btn->Bind(wxEVT_BUTTON, &DialogAITranslate::OnCancel, this);
		Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { EndModal(wxID_CLOSE); }, wxID_CLOSE);
	}
};

} // namespace

void ShowAITranslateDialog(agi::Context *c) {
	DialogAITranslate dlg(c);
	dlg.ShowModal();
}
