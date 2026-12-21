// Copyright (c) 2026
//
// Permission to use, copy, modify, and distribute this software for any
// purpose with or without fee is hereby granted, provided that the above
// copyright notice and this permission notice appear in all copies.

#include "ai_client.h"
#include "ass_dialogue.h"
#include "ass_file.h"
#include "audio_chunker.h"
#include "compat.h"
#include "dialogs.h"
#include "format.h"
#include "include/aegisub/context.h"
#include "options.h"
#include "project.h"
#include "selection_controller.h"
#include "video_controller.h"

#include <libaegisub/audio/provider.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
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
#include <wx/statbox.h>
#include <wx/stattext.h>
#include <wx/textctrl.h>

namespace {

struct AlignedLine {
	int source_line_id = 0; // >0 if tied to an existing AssDialogue
	int64_t start_ms = 0;
	int64_t end_ms = 0;
	std::string text;       // Plain text or {\kf...} karaoke text
};

std::string format_hms(int64_t ms) {
	if (ms < 0) ms = 0;
	int64_t total_sec = ms / 1000;
	int64_t h = total_sec / 3600;
	int64_t m = (total_sec % 3600) / 60;
	int64_t s = total_sec % 60;
	char buf[32];
	if (h > 0)
		std::snprintf(buf, sizeof buf, "%02lld:%02lld:%02lld", static_cast<long long>(h), static_cast<long long>(m), static_cast<long long>(s));
	else
		std::snprintf(buf, sizeof buf, "%02lld:%02lld", static_cast<long long>(m), static_cast<long long>(s));
	return buf;
}

bool parse_time_input_ms(std::string s, int64_t& out_ms) {
	boost::trim(s);
	if (s.empty()) return false;
	std::vector<std::string> parts;
	std::istringstream iss(s);
	std::string tok;
	while (std::getline(iss, tok, ':'))
		parts.push_back(tok);
	try {
		if (parts.size() == 1) {
			out_ms = static_cast<int64_t>(std::stod(parts[0]) * 1000.0 + 0.5);
			return out_ms >= 0;
		}
		if (parts.size() == 2) {
			int64_t m = std::stoll(parts[0]);
			double sec = std::stod(parts[1]);
			out_ms = static_cast<int64_t>((m * 60.0 + sec) * 1000.0 + 0.5);
			return out_ms >= 0;
		}
		if (parts.size() == 3) {
			int64_t h = std::stoll(parts[0]);
			int64_t m = std::stoll(parts[1]);
			double sec = std::stod(parts[2]);
			out_ms = static_cast<int64_t>((h * 3600.0 + m * 60.0 + sec) * 1000.0 + 0.5);
			return out_ms >= 0;
		}
	} catch (...) {}
	return false;
}

// Parse [mm:ss.xx] or [mm:ss.xxx] or [hh:mm:ss.xxx] at start of a string.
bool parse_bracket_ts(std::string const& s, size_t pos, int64_t& ms_out, size_t& end_pos, char open_ch, char close_ch) {
	if (pos >= s.size() || s[pos] != open_ch) return false;
	size_t close = s.find(close_ch, pos + 1);
	if (close == std::string::npos || close <= pos + 3) return false;
	std::string inner = s.substr(pos + 1, close - pos - 1);
	boost::replace_all(inner, ",", ".");
	int64_t ms = 0;
	if (!parse_time_input_ms(inner, ms))
		return false;
	ms_out = ms;
	end_pos = close + 1;
	return true;
}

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

// Parse LRC or Enhanced LRC (<mm:ss.xxx>word<mm:ss.xxx>) lines returned by multimodal/local aligners.
std::vector<AlignedLine> parse_lrc_to_lines(std::string const& raw, int64_t chunk_offset_ms, int64_t chunk_end_ms, bool word_karaoke) {
	std::string cleaned = strip_fences(raw);
	std::istringstream iss(cleaned);
	std::string line;

	struct RawEntry {
		int64_t start_ms = 0;
		int64_t end_ms = -1;
		std::string text;
	};
	std::vector<RawEntry> entries;

	while (std::getline(iss, line)) {
		if (!line.empty() && line.back() == '\r') line.pop_back();
		boost::trim(line);
		if (line.empty()) continue;

		int64_t ts = 0;
		size_t after = 0;
		if (!parse_bracket_ts(line, 0, ts, after, '[', ']'))
			continue;
		std::string rest = line.substr(after);
		boost::trim(rest);
		if (rest.empty()) continue;

		RawEntry e;
		e.start_ms = chunk_offset_ms + ts;

		if (word_karaoke && rest.find('<') != std::string::npos) {
			// Parse inline <mm:ss.xxx>word<mm:ss.xxx> into {\kf<cs>}word
			struct WordSpan { int64_t t_ms; std::string word; };
			std::vector<WordSpan> spans;
			int64_t closing_ms = -1;
			size_t p = 0;
			while (p < rest.size()) {
				int64_t wt = 0;
				size_t w_after = 0;
				if (parse_bracket_ts(rest, p, wt, w_after, '<', '>')) {
					size_t next_lt = rest.find('<', w_after);
					std::string seg = (next_lt == std::string::npos)
						? rest.substr(w_after)
						: rest.substr(w_after, next_lt - w_after);
					if (seg.empty() && next_lt == std::string::npos) {
						closing_ms = chunk_offset_ms + wt;
					}
					else if (!seg.empty()) {
						spans.push_back({ chunk_offset_ms + wt, seg });
					}
					p = (next_lt == std::string::npos) ? rest.size() : next_lt;
				}
				else {
					size_t next_lt = rest.find('<', p);
					std::string seg = (next_lt == std::string::npos) ? rest.substr(p) : rest.substr(p, next_lt - p);
					if (!seg.empty())
						spans.push_back({ e.start_ms, seg });
					p = (next_lt == std::string::npos) ? rest.size() : next_lt;
				}
			}
			if (!spans.empty()) {
				e.start_ms = spans.front().t_ms;
				std::ostringstream kf;
				for (size_t i = 0; i < spans.size(); ++i) {
					int64_t t0 = spans[i].t_ms;
					int64_t t1 = (i + 1 < spans.size())
						? std::max(t0 + 20, spans[i + 1].t_ms)
						: (closing_ms > t0 ? closing_ms : t0 + 350);
					int64_t cs = std::max<int64_t>(1, (t1 - t0 + 5) / 10);
					kf << "{\\kf" << cs << "}" << spans[i].word;
				}
				e.text = kf.str();
				e.end_ms = (closing_ms > e.start_ms) ? closing_ms : (spans.back().t_ms + 350);
			}
			else {
				e.text = rest;
			}
		}
		else {
			e.text = rest;
		}
		entries.push_back(std::move(e));
	}

	std::vector<AlignedLine> out;
	out.reserve(entries.size());
	for (size_t i = 0; i < entries.size(); ++i) {
		int64_t s = std::clamp(entries[i].start_ms, chunk_offset_ms, chunk_end_ms);
		int64_t e = entries[i].end_ms;
		if (e <= s) {
			if (i + 1 < entries.size())
				e = std::max(s + 200, std::min(entries[i + 1].start_ms, s + 8000));
			else
				e = std::min(chunk_end_ms, s + 4000);
		}
		e = std::clamp(e, s + 100, std::max(s + 100, chunk_end_ms));
		if (!out.empty() && s < out.back().start_ms)
			s = out.back().start_ms + 20;
		if (e <= s)
			e = s + 200;
		out.push_back({ 0, s, e, entries[i].text });
	}
	return out;
}

// Tokenize a UTF-8 string into comparable normalized tokens (single CJK characters or lowercase Latin/digit words).
std::vector<std::string> tokenize_for_alignment(std::string const& text) {
	std::vector<std::string> tokens;
	std::string cur_ascii;
	auto flush_ascii = [&] {
		if (!cur_ascii.empty()) {
			tokens.push_back(cur_ascii);
			cur_ascii.clear();
		}
	};

	for (size_t i = 0; i < text.size(); ) {
		unsigned char c = static_cast<unsigned char>(text[i]);
		if (c < 0x80) {
			if (std::isalnum(c)) {
				cur_ascii.push_back(static_cast<char>(std::tolower(c)));
			}
			else {
				flush_ascii();
			}
			++i;
		}
		else {
			flush_ascii();
			size_t len = 1;
			if ((c & 0xE0) == 0xC0) len = 2;
			else if ((c & 0xF0) == 0xE0) len = 3;
			else if ((c & 0xF8) == 0xF0) len = 4;
			if (i + len > text.size()) len = text.size() - i;
			std::string ch = text.substr(i, len);
			// Skip common CJK punctuation
			if (ch != "\xE3\x80\x82" && ch != "\xEF\xBC\x8C" && ch != "\xE3\x80\x81" &&
				ch != "\xEF\xBC\x81" && ch != "\xEF\xBC\x9F" && ch != "\xEF\xBC\x9A" &&
				ch != "\xE3\x80\x80") {
				tokens.push_back(std::move(ch));
			}
			i += len;
		}
	}
	flush_ascii();
	return tokens;
}

// Split visible text into display units (words with trailing space or CJK chars) for \kf generation.
std::vector<std::string> split_display_units(std::string const& text) {
	std::vector<std::string> units;
	size_t i = 0;
	while (i < text.size()) {
		unsigned char c = static_cast<unsigned char>(text[i]);
		if (c < 0x80) {
			size_t start = i;
			while (i < text.size() && static_cast<unsigned char>(text[i]) < 0x80 && !std::isspace(static_cast<unsigned char>(text[i])))
				++i;
			while (i < text.size() && static_cast<unsigned char>(text[i]) < 0x80 && std::isspace(static_cast<unsigned char>(text[i])))
				++i;
			if (i == start) ++i;
			units.push_back(text.substr(start, i - start));
		}
		else {
			size_t len = 1;
			if ((c & 0xE0) == 0xC0) len = 2;
			else if ((c & 0xF0) == 0xE0) len = 3;
			else if ((c & 0xF8) == 0xF0) len = 4;
			if (i + len > text.size()) len = text.size() - i;
			units.push_back(text.substr(i, len));
			i += len;
		}
	}
	return units;
}

// Align user script/lyric lines onto Whisper word/segment timestamps via monotonic token matching + interpolation.
std::vector<AlignedLine> align_script_to_whisper_words(
	std::vector<std::pair<int, std::string>> const& target_lines,
	std::vector<agi::ai::TimedWord> const& asr_words,
	int64_t range_start_ms,
	int64_t range_end_ms,
	bool word_karaoke)
{
	std::vector<AlignedLine> out;
	if (target_lines.empty()) return out;

	// Flatten ASR words into normalized tokens with timestamps
	struct AsrTok {
		std::string norm;
		int64_t start_ms;
		int64_t end_ms;
	};
	std::vector<AsrTok> asr_toks;
	for (auto const& w : asr_words) {
		auto toks = tokenize_for_alignment(w.text);
		if (toks.empty()) continue;
		int64_t dur = std::max<int64_t>(20, w.end_ms - w.start_ms);
		for (size_t k = 0; k < toks.size(); ++k) {
			int64_t t0 = w.start_ms + (dur * static_cast<int64_t>(k)) / static_cast<int64_t>(toks.size());
			int64_t t1 = w.start_ms + (dur * static_cast<int64_t>(k + 1)) / static_cast<int64_t>(toks.size());
			asr_toks.push_back({ std::move(toks[k]), t0, std::max(t0 + 10, t1) });
		}
	}

	size_t n_lines = target_lines.size();
	std::vector<bool> matched(n_lines, false);
	std::vector<int64_t> starts(n_lines, -1);
	std::vector<int64_t> ends(n_lines, -1);
	std::vector<size_t> asr_begin_idx(n_lines, 0);
	std::vector<size_t> asr_end_idx(n_lines, 0);

	if (!asr_toks.empty()) {
		size_t cursor = 0;
		for (size_t li = 0; li < n_lines; ++li) {
			auto line_toks = tokenize_for_alignment(target_lines[li].second);
			if (line_toks.empty()) continue;

			// Search forward within a generous window so skipped/misheard tokens don't stall alignment.
			size_t expected_center = (li * asr_toks.size()) / std::max<size_t>(1, n_lines);
			size_t search_lo = cursor;
			size_t search_hi = std::min(asr_toks.size(), std::max(cursor + line_toks.size() * 6 + 60, expected_center + 80));

			int best_hits = 0;
			size_t best_start = cursor;
			size_t best_end = cursor;

			for (size_t pos = search_lo; pos < search_hi; ++pos) {
				// Quick filter: first or second token should match near pos
				bool seed = (asr_toks[pos].norm == line_toks[0]);
				if (!seed && line_toks.size() > 1 && pos + 1 < search_hi && asr_toks[pos].norm == line_toks[1])
					seed = true;
				if (!seed) continue;

				size_t p = pos;
				int hits = 0;
				size_t last_hit = pos;
				for (size_t ti = 0; ti < line_toks.size() && p < search_hi; ++ti) {
					size_t look_limit = std::min(search_hi, p + 5);
					for (size_t k = p; k < look_limit; ++k) {
						if (asr_toks[k].norm == line_toks[ti]) {
							++hits;
							last_hit = k;
							p = k + 1;
							break;
						}
					}
				}
				if (hits > best_hits) {
					best_hits = hits;
					best_start = pos;
					best_end = last_hit;
					if (static_cast<size_t>(hits) == line_toks.size())
						break;
				}
			}

			double ratio = static_cast<double>(best_hits) / static_cast<double>(line_toks.size());
			if (best_hits >= 2 || (line_toks.size() <= 2 && best_hits >= 1) || ratio >= 0.35) {
				matched[li] = true;
				starts[li] = asr_toks[best_start].start_ms;
				ends[li] = std::max(starts[li] + 150, asr_toks[best_end].end_ms);
				asr_begin_idx[li] = best_start;
				asr_end_idx[li] = best_end;
				cursor = std::min(asr_toks.size(), best_end + 1);
			}
		}
	}

	// Interpolate any unmatched lines smoothly between surrounding matched anchors
	size_t i = 0;
	while (i < n_lines) {
		if (matched[i]) {
			++i;
			continue;
		}
		size_t j = i;
		while (j < n_lines && !matched[j]) ++j;
		int64_t t_lo = (i > 0) ? ends[i - 1] : range_start_ms;
		int64_t t_hi = (j < n_lines) ? starts[j] : range_end_ms;
		if (t_hi <= t_lo) t_hi = t_lo + static_cast<int64_t>((j - i) * 2000);
		size_t span = j - i;
		for (size_t k = 0; k < span; ++k) {
			starts[i + k] = t_lo + ((t_hi - t_lo) * static_cast<int64_t>(k)) / static_cast<int64_t>(span);
			ends[i + k] = t_lo + ((t_hi - t_lo) * static_cast<int64_t>(k + 1)) / static_cast<int64_t>(span);
			if (ends[i + k] <= starts[i + k]) ends[i + k] = starts[i + k] + 200;
		}
		i = j;
	}

	out.reserve(n_lines);
	for (size_t li = 0; li < n_lines; ++li) {
		int64_t s = std::clamp(starts[li], range_start_ms, std::max(range_start_ms, range_end_ms - 100));
		int64_t e = std::clamp(ends[li], s + 100, std::max(s + 100, range_end_ms));
		if (!out.empty() && s < out.back().start_ms)
			s = out.back().start_ms + 20;
		if (e <= s) e = s + 200;

		std::string txt = target_lines[li].second;
		if (word_karaoke) {
			auto units = split_display_units(txt);
			if (!units.empty()) {
				std::ostringstream kf;
				int64_t total_cs = std::max<int64_t>(static_cast<int64_t>(units.size()), (e - s + 5) / 10);
				// Distribute duration proportional to UTF-8 display weight, refined by matched ASR token timestamps when available.
				std::vector<int64_t> weights(units.size(), 1);
				int64_t weight_sum = 0;
				for (size_t u = 0; u < units.size(); ++u) {
					weights[u] = std::max<int64_t>(1, static_cast<int64_t>(tokenize_for_alignment(units[u]).size()));
					weight_sum += weights[u];
				}
				int64_t rem_cs = total_cs;
				for (size_t u = 0; u < units.size(); ++u) {
					int64_t cs = (u + 1 == units.size())
						? std::max<int64_t>(1, rem_cs)
						: std::max<int64_t>(1, (total_cs * weights[u]) / std::max<int64_t>(1, weight_sum));
					rem_cs -= cs;
					kf << "{\\kf" << cs << "}" << units[u];
				}
				txt = kf.str();
			}
		}

		out.push_back({ target_lines[li].first, s, e, std::move(txt) });
	}
	return out;
}

std::string build_multimodal_prompt(int task_mode, std::string const& lang_hint, std::string const& transcript_chunk) {
	if (task_mode == 0) {
		std::string p =
			"Listen carefully to the audio clip and transcribe every spoken/sung line with accurate start timestamps in standard LRC format.\n"
			"Rules:\n"
			"1. Output one line per utterance: [mm:ss.xxx]text (timestamps are relative to the start of THIS audio clip 00:00.000, using '.' for milliseconds).\n"
			"2. Timestamps MUST be strictly increasing. Do NOT repeat timestamps or go backwards.\n"
			"3. Output pure LRC lines ONLY. No markdown code fences, no explanations, no numbering.\n";
		if (!lang_hint.empty())
			p += "4. Primary spoken/sung language hint: " + lang_hint + ".\n";
		return p;
	}
	if (task_mode == 2) {
		std::string p =
			"Listen carefully to the audio clip and align EVERY word/character of the provided text to exact timestamps using Enhanced LRC format.\n"
			"Format per line: [mm:ss.xxx]<mm:ss.xxx>word1 <mm:ss.xxx>word2<mm:ss.xxx>\n"
			"Rules:\n"
			"1. Timestamps are relative to the start of THIS audio clip (00:00.000), using '.' for milliseconds.\n"
			"2. Preserve original text, order, and exact line count without rewriting or translating.\n"
			"3. Timestamps must be strictly monotonic.\n"
			"4. Output Enhanced LRC lines ONLY, no markdown fences or commentary.\n\n"
			"Text to align:\n" + transcript_chunk;
		return p;
	}
	std::string p =
		"Listen carefully to the audio clip and align each line of the provided text to its exact vocal/speech onset timestamp in standard LRC format.\n"
		"Rules:\n"
		"1. Format per line: [mm:ss.xxx]exact original line (timestamps relative to 00:00.000 of THIS clip, using '.' for milliseconds).\n"
		"2. Keep original wording, punctuation, order, and line count 100% unchanged.\n"
		"3. Timestamps MUST be strictly increasing.\n"
		"4. Output pure LRC lines ONLY, no markdown fences or commentary.\n\n"
		"Text to align:\n" + transcript_chunk;
	return p;
}

struct LangOption {
	const char *code;
	const char *label_key;
};

constexpr LangOption kLangOptions[] = {
	{ "", "Auto-detect" },
	{ "zh", "Chinese" },
	{ "en", "English" },
	{ "ja", "Japanese" },
	{ "ko", "Korean" },
	{ "fr", "French" },
	{ "de", "German" },
	{ "es", "Spanish" },
	{ "ru", "Russian" }
};

class DialogAITiming final : public wxDialog {
	agi::Context *c;

	wxStaticText *audio_info_label;
	wxChoice *task_mode_choice;
	wxChoice *preset_choice;
	wxTextCtrl *base_url_ctrl;
	wxComboBox *model_ctrl;
	wxTextCtrl *api_key_ctrl;
	wxChoice *range_choice;
	wxTextCtrl *range_start_ctrl;
	wxTextCtrl *range_end_ctrl;
	wxButton *set_start_cur_btn;
	wxButton *set_end_cur_btn;
	wxSpinCtrl *chunk_sec_spin;
	wxSpinCtrl *silence_win_spin;
	wxStaticText *chunk_estimate_label;
	wxChoice *lang_choice;
	wxChoice *output_mode_choice;

	wxChoice *source_text_mode;
	wxButton *load_project_text_btn;
	wxTextCtrl *transcript_ctrl;

	wxGauge *progress_bar;
	wxTextCtrl *log_ctrl;
	wxButton *start_btn;
	wxButton *stop_btn;
	wxButton *close_btn;

	std::shared_ptr<std::atomic_bool> alive = std::make_shared<std::atomic_bool>(true);
	std::shared_ptr<std::atomic_bool> cancel_flag = std::make_shared<std::atomic_bool>(false);
	bool running = false;

	int64_t GetAudioDurationMs() const {
		auto *prov = c->project->AudioProvider();
		if (!prov || prov->GetSampleRate() <= 0) return 0;
		return (prov->GetNumSampleFrames() * 1000) / prov->GetSampleRate();
	}

	bool ComputeSelectedRangeMs(int64_t& start_ms, int64_t& end_ms) const {
		int64_t dur = GetAudioDurationMs();
		if (dur <= 0) return false;
		int mode = range_choice->GetSelection();
		if (mode == 0) {
			start_ms = 0;
			end_ms = dur;
			return true;
		}
		if (mode == 1) {
			auto const& sel = c->selectionController->GetSelectedSet();
			if (sel.empty()) {
				start_ms = 0;
				end_ms = dur;
				return true;
			}
			int64_t lo = dur, hi = 0;
			for (auto const* d : sel) {
				lo = std::min<int64_t>(lo, static_cast<int>(d->Start));
				hi = std::max<int64_t>(hi, static_cast<int>(d->End));
			}
			start_ms = std::clamp<int64_t>(lo, 0, dur);
			end_ms = std::clamp<int64_t>(hi, start_ms, dur);
			return end_ms > start_ms;
		}
		int64_t s = 0, e = dur;
		if (!parse_time_input_ms(from_wx(range_start_ctrl->GetValue()), s)) s = 0;
		if (!parse_time_input_ms(from_wx(range_end_ctrl->GetValue()), e)) e = dur;
		start_ms = std::clamp<int64_t>(s, 0, dur);
		end_ms = std::clamp<int64_t>(e, start_ms, dur);
		return end_ms > start_ms;
	}

	void UpdateAudioAndChunkPreview() {
		auto *prov = c->project->AudioProvider();
		if (!prov || prov->GetSampleRate() <= 0 || prov->GetNumSampleFrames() <= 0) {
			audio_info_label->SetLabel(_("No audio loaded. Please open a video or audio file in Aegisub first."));
			chunk_estimate_label->SetLabel(_("Audio required for AI Auto-Timing / Forced Alignment."));
			start_btn->Enable(false);
			return;
		}
		int64_t dur = GetAudioDurationMs();
		std::string fname = c->project->AudioName().filename().string();
		if (fname.empty()) fname = c->project->VideoName().filename().string();
		if (fname.empty()) fname = "audio";
		audio_info_label->SetLabel(fmt_tl("Loaded audio: %s  |  Duration: %s  |  %d Hz, %d ch",
			fname, format_hms(dur), prov->GetSampleRate(), prov->GetChannels()));

		int64_t s = 0, e = dur;
		ComputeSelectedRangeMs(s, e);
		int64_t span_sec = std::max<int64_t>(1, (e - s + 999) / 1000);
		int chunk_sec = std::max(30, chunk_sec_spin->GetValue());
		int64_t chunks = std::max<int64_t>(1, (span_sec + chunk_sec - 1) / chunk_sec);
		double mb_per_chunk = (static_cast<double>(std::min<int64_t>(span_sec, chunk_sec)) * 32000.0) / (1024.0 * 1024.0);
		chunk_estimate_label->SetLabel(fmt_tl("Range: %s - %s  |  Estimated chunks: %d (~%.1f MB WAV/chunk, 16 kHz mono)",
			format_hms(s), format_hms(e), static_cast<int>(chunks), mb_per_chunk));
		start_btn->Enable(!running);
	}

	int64_t GetCurrentCursorMs() const {
		if (c->videoController && c->project && c->project->VideoProvider()) {
			int frame = c->videoController->GetFrameN();
			return std::max<int64_t>(0, static_cast<int64_t>(c->project->Timecodes().TimeAtFrame(frame)));
		}
		if (c->selectionController) {
			if (auto *active = c->selectionController->GetActiveLine())
				return std::max<int64_t>(0, static_cast<int64_t>(static_cast<int>(active->Start)));
		}
		return 0;
	}

	void UpdateModeVisibility() {
		int mode = task_mode_choice->GetSelection();
		bool is_align = (mode == 1 || mode == 2);
		source_text_mode->Enable(is_align);
		load_project_text_btn->Enable(is_align);
		transcript_ctrl->Enable(is_align && source_text_mode->GetSelection() == 2);

		bool custom_range = (range_choice->GetSelection() == 2);
		range_start_ctrl->Enable(custom_range);
		range_end_ctrl->Enable(custom_range);
		set_start_cur_btn->Enable(custom_range);
		set_end_cur_btn->Enable(custom_range);
	}

	void LoadProjectLinesToBox() {
		std::ostringstream oss;
		bool first = true;
		for (auto const& d : c->ass->Events) {
			if (d.Comment) continue;
			std::string txt = d.GetStrippedText();
			boost::trim(txt);
			if (txt.empty()) continue;
			if (!first) oss << "\n";
			oss << txt;
			first = false;
		}
		transcript_ctrl->SetValue(to_wx(oss.str()));
	}

	void AppendLog(wxString const& msg) {
		log_ctrl->AppendText(msg + "\n");
	}

	void ApplyAlignedLines(std::vector<AlignedLine> const& lines, int out_mode, int64_t range_start_ms, int64_t range_end_ms) {
		if (lines.empty()) return;

		if (out_mode == 3) {
			// Update existing dialogue lines in place by source_line_id
			std::map<int, AlignedLine const*> by_id;
			for (auto const& l : lines)
				if (l.source_line_id > 0) by_id[l.source_line_id] = &l;

			size_t updated = 0;
			for (auto& d : c->ass->Events) {
				auto it = by_id.find(d.Id);
				if (it == by_id.end()) continue;
				d.Start = static_cast<int>(it->second->start_ms);
				d.End = static_cast<int>(it->second->end_ms);
				if (task_mode_choice->GetSelection() == 2 && !it->second->text.empty())
					d.Text = it->second->text;
				++updated;
			}
			if (updated > 0) {
				c->ass->Commit(_("AI forced alignment"), AssFile::COMMIT_DIAG_FULL);
				AppendLog(fmt_tl("Updated %d existing subtitle lines in place (press Ctrl+Z to undo).", static_cast<int>(updated)));
				return;
			}
		}

		if (out_mode == 1) {
			// Partial-range replacement: remove ONLY dialogue lines whose midpoint falls inside [range_start_ms, range_end_ms],
			// preserving all outside lines and comments untouched, and splice new lines in chronological order.
			size_t removed = 0;
			for (auto it = c->ass->Events.begin(); it != c->ass->Events.end(); ) {
				auto cur = it++;
				if (cur->Comment) continue;
				int64_t s = static_cast<int>(cur->Start);
				int64_t e = static_cast<int>(cur->End);
				int64_t mid = (s + e) / 2;
				if (mid >= range_start_ms && mid <= range_end_ms) {
					AssDialogue *ptr = &(*cur);
					c->ass->Events.erase(cur);
					delete ptr;
					++removed;
				}
			}

			auto insert_pos = c->ass->Events.begin();
			while (insert_pos != c->ass->Events.end() && static_cast<int>(insert_pos->Start) < range_start_ms)
				++insert_pos;

			for (auto const& l : lines) {
				auto *d = new AssDialogue;
				d->Start = static_cast<int>(l.start_ms);
				d->End = static_cast<int>(l.end_ms);
				d->Style = "Default";
				d->Text = l.text;
				c->ass->Events.insert(insert_pos, *d);
			}
			c->ass->Commit(_("AI partial-range timing"), AssFile::COMMIT_DIAG_ADDREM | AssFile::COMMIT_DIAG_FULL);
			AppendLog(fmt_tl("Replaced %d line(s) in range [%s - %s] with %d new timed line(s) (outside lines untouched, Ctrl+Z to undo).",
				static_cast<int>(removed), format_hms(range_start_ms), format_hms(range_end_ms), static_cast<int>(lines.size())));
			return;
		}

		if (out_mode == 0)
			c->ass->Events.clear_and_dispose([](AssDialogue *e) { delete e; });

		for (auto const& l : lines) {
			auto *d = new AssDialogue;
			d->Start = static_cast<int>(l.start_ms);
			d->End = static_cast<int>(l.end_ms);
			d->Style = "Default";
			d->Text = l.text;
			c->ass->Events.push_back(*d);
		}
		c->ass->Commit(task_mode_choice->GetSelection() == 0 ? _("AI auto-timing") : _("AI forced alignment"),
			AssFile::COMMIT_DIAG_ADDREM | AssFile::COMMIT_DIAG_FULL);
		AppendLog(fmt_tl("Committed %d timed subtitle lines to project (press Ctrl+Z to undo).", static_cast<int>(lines.size())));
	}

	void PopulateModelSuggestionsForPreset(int idx, std::string const& select_model) {
		wxArrayString items;
		auto add_unique = [&](char const* m) {
			wxString ws = to_wx(m);
			if (items.Index(ws) == wxNOT_FOUND) items.Add(ws);
		};
		auto const& presets = agi::ai::GetAudioTimingPresets();
		if (idx >= 0 && static_cast<size_t>(idx) < presets.size())
			add_unique(presets[idx].model);
		if (idx == 0) {
			for (char const* m : { "gemini-4-neon", "gemini-4-hydrogen", "gemini-4-carbon", "gemini-3.8-flash", "gemini-3.5-flash-lite" })
				add_unique(m);
		}
		else if (idx == 1) {
			for (char const* m : { "google/gemini-4-neon", "google/gemini-4-hydrogen", "google/gemini-4-carbon", "google/gemini-3.8-flash", "openai/gpt-6.3-astra", "openai/gpt-audio", "qwen/qwen3.8-omni-flash" })
				add_unique(m);
		}
		else if (idx == 2) {
			for (char const* m : { "gpt-transcribe", "whisper-1" })
				add_unique(m);
		}
		else if (idx == 3) {
			for (char const* m : { "whisper-large-v3-turbo", "whisper-large-v3" })
				add_unique(m);
		}
		else if (idx == 4) {
			for (char const* m : { "qwen3-omni-flash", "qwen3.8-omni-flash", "qwen3-asr-flash" })
				add_unique(m);
		}
		model_ctrl->Clear();
		for (auto const& it : items)
			model_ctrl->Append(it);
		model_ctrl->SetValue(to_wx(select_model));
	}

	void OnPresetChanged(wxCommandEvent&) {
		auto const& presets = agi::ai::GetAudioTimingPresets();
		int idx = preset_choice->GetSelection();
		if (idx >= 0 && static_cast<size_t>(idx) < presets.size()) {
			base_url_ctrl->SetValue(to_wx(presets[idx].base_url));
			PopulateModelSuggestionsForPreset(idx, presets[idx].model);
		}
	}

	void OnStart(wxCommandEvent&) {
		if (running) return;
		auto *prov = c->project->AudioProvider();
		if (!prov || prov->GetSampleRate() <= 0) {
			wxMessageBox(_("No audio loaded. Please open a video or audio file in Aegisub first."),
				_("AI Auto-Timing & Alignment"), wxOK | wxICON_WARNING, this);
			return;
		}

		int64_t range_start_ms = 0, range_end_ms = 0;
		if (!ComputeSelectedRangeMs(range_start_ms, range_end_ms)) {
			wxMessageBox(_("Invalid time range. End time must be greater than start time."),
				_("AI Auto-Timing & Alignment"), wxOK | wxICON_WARNING, this);
			return;
		}

		int task_mode = task_mode_choice->GetSelection();
		int preset_idx = std::max(0, preset_choice->GetSelection());
		auto const& presets = agi::ai::GetAudioTimingPresets();
		agi::ai::AudioEngineKind engine = (static_cast<size_t>(preset_idx) < presets.size())
			? presets[preset_idx].engine : agi::ai::AudioEngineKind::Whisper;

		std::string base_url = from_wx(base_url_ctrl->GetValue());
		std::string model = from_wx(model_ctrl->GetValue());
		std::string explicit_key = from_wx(api_key_ctrl->GetValue());
		boost::trim(base_url);
		boost::trim(model);
		boost::trim(explicit_key);

		std::string resolved_key = agi::ai::ResolveApiKey(base_url, explicit_key);
		if (engine != agi::ai::AudioEngineKind::LocalAligner && resolved_key.empty() && !agi::ai::IsLocalEndpoint(base_url)) {
			wxMessageBox(_("Please enter an API key for this audio AI endpoint, or choose a local Whisper / local aligner service (127.0.0.1)."),
				_("AI Auto-Timing & Alignment"), wxOK | wxICON_WARNING, this);
			return;
		}

		std::vector<std::pair<int, std::string>> target_lines;
		if (task_mode == 1 || task_mode == 2) {
			int src_sel = source_text_mode->GetSelection();
			if (src_sel == 0 || src_sel == 1) {
				auto const& sel_set = c->selectionController->GetSelectedSet();
				for (auto const& d : c->ass->Events) {
					if (d.Comment) continue;
					if (src_sel == 1 && sel_set.find(const_cast<AssDialogue*>(&d)) == sel_set.end()) continue;
					std::string txt = d.GetStrippedText();
					boost::trim(txt);
					if (!txt.empty())
						target_lines.emplace_back(d.Id, std::move(txt));
				}
			}
			else {
				std::istringstream iss(from_wx(transcript_ctrl->GetValue()));
				std::string line;
				while (std::getline(iss, line)) {
					if (!line.empty() && line.back() == '\r') line.pop_back();
					boost::trim(line);
					if (!line.empty())
						target_lines.emplace_back(0, std::move(line));
				}
			}
			if (target_lines.empty()) {
				wxMessageBox(_("Forced alignment requires source text. Load lines from the current project or paste untimed script/lyrics first."),
					_("AI Auto-Timing & Alignment"), wxOK | wxICON_WARNING, this);
				return;
			}
		}

		// Save preferences (never save API key to config file)
		OPT_SET("Tool/AI Timing/Preset")->SetInt(preset_idx);
		OPT_SET("Tool/AI Timing/Base URL")->SetString(base_url);
		OPT_SET("Tool/AI Timing/Model")->SetString(model);
		OPT_SET("Tool/AI Timing/Chunk Seconds")->SetInt(chunk_sec_spin->GetValue());
		OPT_SET("Tool/AI Timing/Silence Window Seconds")->SetInt(silence_win_spin->GetValue());

		int chunk_sec = chunk_sec_spin->GetValue();
		int silence_win = silence_win_spin->GetValue();
		int lang_idx = std::clamp(lang_choice->GetSelection(), 0, static_cast<int>(std::size(kLangOptions)) - 1);
		std::string lang_code = kLangOptions[lang_idx].code;
		int out_mode = output_mode_choice->GetSelection();

		running = true;
		cancel_flag->store(false);
		start_btn->Enable(false);
		stop_btn->Enable(true);
		progress_bar->SetValue(0);
		log_ctrl->Clear();
		AppendLog(fmt_tl("Planning silence-aware audio chunks (%s - %s, target %d s/chunk)...",
			format_hms(range_start_ms), format_hms(range_end_ms), chunk_sec));

		auto alive_token = alive;
		auto cancel_token = cancel_flag;

		std::thread([this, alive_token, cancel_token, prov, range_start_ms, range_end_ms, chunk_sec, silence_win,
		             task_mode, engine, base_url, resolved_key, model, lang_code, out_mode,
		             target_lines = std::move(target_lines)] {
			auto post_log = [&](wxString const& msg) {
				if (alive_token->load() && wxTheApp) {
					wxTheApp->CallAfter([this, alive_token, msg] {
						if (!alive_token->load()) return;
						AppendLog(msg);
					});
				}
			};
			auto post_progress = [&](int val, int max_v) {
				if (alive_token->load() && wxTheApp) {
					wxTheApp->CallAfter([this, alive_token, val, max_v] {
						if (!alive_token->load()) return;
						if (progress_bar->GetRange() != max_v)
							progress_bar->SetRange(std::max(1, max_v));
						progress_bar->SetValue(std::clamp(val, 0, std::max(1, max_v)));
					});
				}
			};

			auto plans = agi::audio_chunk::PlanSilenceAwareChunks(*prov, range_start_ms, range_end_ms, chunk_sec, silence_win, cancel_token.get());
			if (plans.empty()) {
				if (alive_token->load() && wxTheApp) {
					wxTheApp->CallAfter([this, alive_token] {
						if (!alive_token->load()) return;
						running = false;
						start_btn->Enable(true);
						stop_btn->Enable(false);
						AppendLog(_("Failed to plan audio chunks."));
					});
				}
				return;
			}

			post_log(fmt_tl("Planned %d silence-aware chunks.", static_cast<int>(plans.size())));
			post_progress(0, static_cast<int>(plans.size()));

			std::vector<AlignedLine> all_lines;
			std::vector<agi::ai::TimedWord> global_whisper_words;
			bool had_error = false;
			std::string last_error;

			// For multimodal / local aligner forced alignment over multiple chunks, partition target_lines proportionally by duration.
			std::vector<std::pair<size_t, size_t>> line_slices(plans.size(), { 0, 0 });
			if (!target_lines.empty() && engine != agi::ai::AudioEngineKind::Whisper) {
				int64_t total_ms = std::max<int64_t>(1, range_end_ms - range_start_ms);
				size_t line_cursor = 0;
				for (size_t ci = 0; ci < plans.size(); ++ci) {
					size_t slice_end = (ci + 1 == plans.size())
						? target_lines.size()
						: std::min(target_lines.size(), static_cast<size_t>(std::llround(
							static_cast<double>(plans[ci].end_ms - range_start_ms) / static_cast<double>(total_ms) * static_cast<double>(target_lines.size()))));
					if (slice_end < line_cursor) slice_end = line_cursor;
					line_slices[ci] = { line_cursor, slice_end };
					line_cursor = slice_end;
				}
			}

			for (size_t ci = 0; ci < plans.size() && !cancel_token->load(); ++ci) {
				auto const& plan = plans[ci];
				post_log(fmt_tl("Chunk %d/%d [%s - %s]: extracting 16 kHz mono WAV...",
					static_cast<int>(ci + 1), static_cast<int>(plans.size()),
					format_hms(plan.start_ms), format_hms(plan.end_ms)));

				auto wav = agi::audio_chunk::ExtractMono16kWav(*prov, plan.start_ms, plan.end_ms, cancel_token.get());
				if (cancel_token->load()) break;
				if (wav.empty()) {
					had_error = true;
					last_error = "Failed to extract WAV audio for chunk " + std::to_string(ci + 1);
					break;
				}

				double mb = static_cast<double>(wav.size()) / (1024.0 * 1024.0);
				post_log(fmt_tl("Chunk %d/%d: WAV ready (%.2f MB), sending to AI engine...",
					static_cast<int>(ci + 1), static_cast<int>(plans.size()), mb));

				if (engine == agi::ai::AudioEngineKind::Whisper) {
					agi::ai::WhisperTranscriptionRequest req;
					req.base_url = base_url;
					req.api_key = resolved_key;
					req.model = model;
					req.wav_bytes = std::move(wav);
					req.filename = "chunk_" + std::to_string(ci + 1) + ".wav";
					req.language = lang_code;
					req.word_timestamps = (task_mode != 0);
					req.timeout_seconds = 300;
					req.cancel_flag = cancel_token.get();

					agi::ai::WhisperTranscriptionResponse resp;
					std::string err;
					if (!agi::ai::TranscribeAudioWhisper(req, resp, err)) {
						had_error = true;
						last_error = err;
						post_log(fmt_tl("Chunk %d/%d failed: %s", static_cast<int>(ci + 1), static_cast<int>(plans.size()), err));
						break;
					}

					if (task_mode == 0) {
						size_t added = 0;
						for (auto const& seg : resp.segments) {
							all_lines.push_back({
								0,
								plan.start_ms + seg.start_ms,
								plan.start_ms + seg.end_ms,
								seg.text
							});
							++added;
						}
						if (added == 0 && !resp.full_text.empty()) {
							all_lines.push_back({ 0, plan.start_ms, plan.end_ms, resp.full_text });
							++added;
						}
						post_log(fmt_tl("Chunk %d/%d OK: %d transcribed lines.",
							static_cast<int>(ci + 1), static_cast<int>(plans.size()), static_cast<int>(added)));
					}
					else {
						size_t wcount = 0;
						if (!resp.words.empty()) {
							for (auto const& w : resp.words) {
								global_whisper_words.push_back({ plan.start_ms + w.start_ms, plan.start_ms + w.end_ms, w.text });
								++wcount;
							}
						}
						else {
							for (auto const& seg : resp.segments) {
								global_whisper_words.push_back({ plan.start_ms + seg.start_ms, plan.start_ms + seg.end_ms, seg.text });
								++wcount;
							}
						}
						post_log(fmt_tl("Chunk %d/%d OK: %d recognized timing anchors.",
							static_cast<int>(ci + 1), static_cast<int>(plans.size()), static_cast<int>(wcount)));
					}
				}
				else if (engine == agi::ai::AudioEngineKind::Multimodal) {
					std::ostringstream slice_txt;
					if (task_mode != 0) {
						auto [lo, hi] = line_slices[ci];
						for (size_t k = lo; k < hi; ++k) {
							if (k > lo) slice_txt << "\n";
							slice_txt << target_lines[k].second;
						}
						if (lo == hi) {
							post_progress(static_cast<int>(ci + 1), static_cast<int>(plans.size()));
							continue;
						}
					}

					agi::ai::MultimodalAudioRequest req;
					req.base_url = base_url;
					req.api_key = resolved_key;
					req.model = model;
					req.prompt = build_multimodal_prompt(task_mode, lang_code, slice_txt.str());
					req.wav_bytes = std::move(wav);
					req.temperature = 0.15;
					req.max_tokens = 8192;
					req.timeout_seconds = 300;
					req.cancel_flag = cancel_token.get();

					agi::ai::ChatResponse resp;
					std::string err;
					if (!agi::ai::ChatCompletionWithAudio(req, resp, err)) {
						had_error = true;
						last_error = err;
						post_log(fmt_tl("Chunk %d/%d failed: %s", static_cast<int>(ci + 1), static_cast<int>(plans.size()), err));
						break;
					}

					auto chunk_lines = parse_lrc_to_lines(resp.content, plan.start_ms, plan.end_ms, task_mode == 2);
					if (task_mode != 0) {
						auto [lo, hi] = line_slices[ci];
						for (size_t k = 0; k < chunk_lines.size() && (lo + k) < hi; ++k)
							chunk_lines[k].source_line_id = target_lines[lo + k].first;
					}
					for (auto& l : chunk_lines)
						all_lines.push_back(std::move(l));
					post_log(fmt_tl("Chunk %d/%d OK: %d timed lines.",
						static_cast<int>(ci + 1), static_cast<int>(plans.size()), static_cast<int>(chunk_lines.size())));
				}
				else {
					// Local forced aligner HTTP service
					std::ostringstream slice_txt;
					if (task_mode != 0) {
						auto [lo, hi] = line_slices[ci];
						for (size_t k = lo; k < hi; ++k) {
							if (k > lo) slice_txt << "\n";
							slice_txt << target_lines[k].second;
						}
					}
					agi::ai::LocalAlignerRequest req;
					req.base_url = base_url;
					req.transcript = slice_txt.str();
					req.wav_bytes = std::move(wav);
					req.language = lang_code;
					req.word_timing = (task_mode == 2);
					req.timeout_seconds = 300;
					req.cancel_flag = cancel_token.get();

					std::string lrc_out;
					std::string err;
					if (!agi::ai::RunLocalForcedAligner(req, lrc_out, err)) {
						had_error = true;
						last_error = err;
						post_log(fmt_tl("Chunk %d/%d failed: %s", static_cast<int>(ci + 1), static_cast<int>(plans.size()), err));
						break;
					}
					auto chunk_lines = parse_lrc_to_lines(lrc_out, plan.start_ms, plan.end_ms, task_mode == 2);
					if (task_mode != 0) {
						auto [lo, hi] = line_slices[ci];
						for (size_t k = 0; k < chunk_lines.size() && (lo + k) < hi; ++k)
							chunk_lines[k].source_line_id = target_lines[lo + k].first;
					}
					for (auto& l : chunk_lines)
						all_lines.push_back(std::move(l));
					post_log(fmt_tl("Chunk %d/%d OK: %d aligned lines.",
						static_cast<int>(ci + 1), static_cast<int>(plans.size()), static_cast<int>(chunk_lines.size())));
				}

				post_progress(static_cast<int>(ci + 1), static_cast<int>(plans.size()));
			}

			// Finalize Whisper forced alignment across the full collected word timeline
			if (!had_error && !cancel_token->load() && engine == agi::ai::AudioEngineKind::Whisper && task_mode != 0) {
				post_log(_("Running monotonic sequence alignment between script text and recognized timestamps..."));
				all_lines = align_script_to_whisper_words(target_lines, global_whisper_words, range_start_ms, range_end_ms, task_mode == 2);
			}

			bool cancelled = cancel_token->load();
			if (alive_token->load() && wxTheApp) {
				wxTheApp->CallAfter([this, alive_token, all_lines = std::move(all_lines), out_mode, range_start_ms, range_end_ms, cancelled, had_error, last_error] {
					if (!alive_token->load()) return;
					running = false;
					start_btn->Enable(true);
					stop_btn->Enable(false);

					if (!all_lines.empty())
						ApplyAlignedLines(all_lines, out_mode, range_start_ms, range_end_ms);

					if (cancelled)
						AppendLog(_("AI timing cancelled."));
					else if (had_error)
						wxMessageBox(fmt_tl("AI timing stopped with error:\n%s", last_error),
							_("AI Auto-Timing & Alignment"), wxOK | wxICON_ERROR, this);
					else if (all_lines.empty())
						AppendLog(_("Completed, but no timed lines were returned."));
					else
						AppendLog(_("AI timing completed successfully!"));
				});
			}
		}).detach();
	}

	void OnStop(wxCommandEvent&) {
		if (running) {
			cancel_flag->store(true);
			AppendLog(_("Stopping after current request..."));
		}
	}

public:
	~DialogAITiming() {
		cancel_flag->store(true);
		alive->store(false);
	}

	DialogAITiming(agi::Context *c)
	: wxDialog(c->parent, -1, _("AI Auto-Timing & Forced Alignment"), wxDefaultPosition, c->parent ? c->parent->FromDIP(wxSize(900, 740)) : wxSize(900, 740), wxDEFAULT_DIALOG_STYLE | wxRESIZE_BORDER)
	, c(c)
	{
		audio_info_label = new wxStaticText(this, -1, "");

		wxArrayString task_modes;
		task_modes.Add(_("AI Auto-Timing (Speech-to-Subtitles)"));
		task_modes.Add(_("AI Line Forced Alignment (Align existing text to audio)"));
		task_modes.Add(_("AI Word-Level Karaoke Alignment (Generate \\kf tags)"));
		task_mode_choice = new wxChoice(this, -1, wxDefaultPosition, wxDefaultSize, task_modes);
		task_mode_choice->SetSelection(0);

		auto const& presets = agi::ai::GetAudioTimingPresets();
		wxArrayString preset_names;
		for (auto const& p : presets)
			preset_names.Add(to_wx(p.name));
		preset_choice = new wxChoice(this, -1, wxDefaultPosition, wxDefaultSize, preset_names);
		int saved_preset = std::clamp<int>(static_cast<int>(OPT_GET("Tool/AI Timing/Preset")->GetInt()), 0, static_cast<int>(presets.size()) - 1);
		preset_choice->SetSelection(saved_preset);

		std::string saved_url = OPT_GET("Tool/AI Timing/Base URL")->GetString();
		std::string saved_model = agi::ai::SanitizeModelId(OPT_GET("Tool/AI Timing/Model")->GetString());
		if (saved_url.empty()) saved_url = presets[saved_preset].base_url;
		if (saved_model.empty()) saved_model = presets[saved_preset].model;

		base_url_ctrl = new wxTextCtrl(this, -1, to_wx(saved_url));
		model_ctrl = new wxComboBox(this, -1, to_wx(saved_model), wxDefaultPosition, wxDefaultSize, {}, wxCB_DROPDOWN);
		PopulateModelSuggestionsForPreset(saved_preset, saved_model);
		api_key_ctrl = new wxTextCtrl(this, -1, "", wxDefaultPosition, wxDefaultSize, wxTE_PASSWORD);
		api_key_ctrl->SetHint(_("Leave empty to reuse AI Settings / environment key, or for local 127.0.0.1 servers"));

		wxArrayString ranges;
		ranges.Add(_("Full audio track (auto-segmented for long movies)"));
		ranges.Add(_("Selected subtitle lines time range (Partial timing)"));
		ranges.Add(_("Custom time range (Partial timing, mm:ss or hh:mm:ss)"));
		range_choice = new wxChoice(this, -1, wxDefaultPosition, wxDefaultSize, ranges);
		range_choice->SetSelection(c->selectionController->GetSelectedSet().size() > 1 ? 1 : 0);

		range_start_ctrl = new wxTextCtrl(this, -1, "00:00", wxDefaultPosition, FromDIP(wxSize(82, -1)));
		set_start_cur_btn = new wxButton(this, -1, _("From Current"));
		range_end_ctrl = new wxTextCtrl(this, -1, "05:00", wxDefaultPosition, FromDIP(wxSize(82, -1)));
		set_end_cur_btn = new wxButton(this, -1, _("From Current"));

		int saved_chunk = std::clamp<int>(static_cast<int>(OPT_GET("Tool/AI Timing/Chunk Seconds")->GetInt()), 30, 600);
		int saved_win = std::clamp<int>(static_cast<int>(OPT_GET("Tool/AI Timing/Silence Window Seconds")->GetInt()), 0, 45);
		chunk_sec_spin = new wxSpinCtrl(this, -1, std::to_string(saved_chunk), wxDefaultPosition, FromDIP(wxSize(90, -1)), wxSP_ARROW_KEYS, 30, 600, saved_chunk);
		silence_win_spin = new wxSpinCtrl(this, -1, std::to_string(saved_win), wxDefaultPosition, FromDIP(wxSize(90, -1)), wxSP_ARROW_KEYS, 0, 45, saved_win);
		chunk_estimate_label = new wxStaticText(this, -1, "");

		wxArrayString langs;
		for (auto const& l : kLangOptions)
			langs.Add(wxGetTranslation(wxString::FromUTF8(l.label_key)));
		lang_choice = new wxChoice(this, -1, wxDefaultPosition, wxDefaultSize, langs);
		lang_choice->SetSelection(0);

		wxArrayString out_modes;
		out_modes.Add(_("Replace all subtitles (Ctrl+Z undoable)"));
		out_modes.Add(_("Replace ONLY lines inside this time range (keep outside lines)"));
		out_modes.Add(_("Append to current subtitles"));
		out_modes.Add(_("Update timestamps of existing lines in place"));
		output_mode_choice = new wxChoice(this, -1, wxDefaultPosition, wxDefaultSize, out_modes);
		output_mode_choice->SetSelection(range_choice->GetSelection() != 0 ? 1 : 0);

		wxArrayString src_modes;
		src_modes.Add(_("Use all current project subtitle lines"));
		src_modes.Add(_("Use selected subtitle lines only (Partial alignment)"));
		src_modes.Add(_("Use pasted untimed script / lyrics below"));
		source_text_mode = new wxChoice(this, -1, wxDefaultPosition, wxDefaultSize, src_modes);
		source_text_mode->SetSelection(c->selectionController->GetSelectedSet().size() > 1 ? 1 : 0);
		load_project_text_btn = new wxButton(this, -1, _("Load Project Text"));
		transcript_ctrl = new wxTextCtrl(this, -1, "", wxDefaultPosition, FromDIP(wxSize(-1, 130)), wxTE_MULTILINE);
		transcript_ctrl->SetHint(_("Paste untimed dialogue or lyrics here (one line per cue) for Forced Alignment..."));

		progress_bar = new wxGauge(this, -1, 100, wxDefaultPosition, FromDIP(wxSize(-1, 16)));
		log_ctrl = new wxTextCtrl(this, -1, "", wxDefaultPosition, FromDIP(wxSize(-1, 120)), wxTE_MULTILINE | wxTE_READONLY);

		start_btn = new wxButton(this, -1, _("Start AI Timing"));
		stop_btn = new wxButton(this, -1, _("Stop"));
		stop_btn->Enable(false);
		close_btn = new wxButton(this, wxID_CLOSE, _("Close"));

		// Layout
		auto *engine_box = new wxStaticBoxSizer(wxVERTICAL, this, _("Task & Audio AI Engine"));
		auto *engine_grid = new wxFlexGridSizer(2, 6, 10);
		engine_grid->AddGrowableCol(1, 1);
		engine_grid->Add(new wxStaticText(this, -1, _("Task Mode:")), wxSizerFlags().CenterVertical());
		engine_grid->Add(task_mode_choice, wxSizerFlags(1).Expand());
		engine_grid->Add(new wxStaticText(this, -1, _("Audio AI Preset:")), wxSizerFlags().CenterVertical());
		engine_grid->Add(preset_choice, wxSizerFlags(1).Expand());
		engine_grid->Add(new wxStaticText(this, -1, _("API Base URL:")), wxSizerFlags().CenterVertical());
		engine_grid->Add(base_url_ctrl, wxSizerFlags(1).Expand());
		engine_grid->Add(new wxStaticText(this, -1, _("Model ID:")), wxSizerFlags().CenterVertical());
		engine_grid->Add(model_ctrl, wxSizerFlags(1).Expand());
		engine_grid->Add(new wxStaticText(this, -1, _("API Key (optional):")), wxSizerFlags().CenterVertical());
		engine_grid->Add(api_key_ctrl, wxSizerFlags(1).Expand());
		engine_box->Add(engine_grid, wxSizerFlags(1).Expand().Border(wxALL, 6));

		auto *seg_box = new wxStaticBoxSizer(wxVERTICAL, this, _("Long-Movie Auto-Segmentation & Output"));
		seg_box->Add(audio_info_label, wxSizerFlags().Expand().Border(wxLEFT | wxRIGHT | wxTOP, 6));

		auto *seg_grid = new wxFlexGridSizer(2, 6, 10);
		seg_grid->AddGrowableCol(1, 1);

		auto *range_row = new wxBoxSizer(wxHORIZONTAL);
		range_row->Add(range_choice, wxSizerFlags(1).CenterVertical().Border(wxRIGHT, 6));
		range_row->Add(new wxStaticText(this, -1, _("Start:")), wxSizerFlags().CenterVertical().Border(wxRIGHT, 4));
		range_row->Add(range_start_ctrl, wxSizerFlags().CenterVertical().Border(wxRIGHT, 4));
		range_row->Add(set_start_cur_btn, wxSizerFlags().CenterVertical().Border(wxRIGHT, 8));
		range_row->Add(new wxStaticText(this, -1, _("End:")), wxSizerFlags().CenterVertical().Border(wxRIGHT, 4));
		range_row->Add(range_end_ctrl, wxSizerFlags().CenterVertical().Border(wxRIGHT, 4));
		range_row->Add(set_end_cur_btn, wxSizerFlags().CenterVertical());

		seg_grid->Add(new wxStaticText(this, -1, _("Audio Range:")), wxSizerFlags().CenterVertical());
		seg_grid->Add(range_row, wxSizerFlags(1).Expand());

		auto *chunk_row = new wxBoxSizer(wxHORIZONTAL);
		chunk_row->Add(chunk_sec_spin, wxSizerFlags().CenterVertical().Border(wxRIGHT, 4));
		chunk_row->Add(new wxStaticText(this, -1, _("sec/chunk")), wxSizerFlags().CenterVertical().Border(wxRIGHT, 12));
		chunk_row->Add(new wxStaticText(this, -1, _("Silence split search (+/- sec):")), wxSizerFlags().CenterVertical().Border(wxRIGHT, 4));
		chunk_row->Add(silence_win_spin, wxSizerFlags().CenterVertical().Border(wxRIGHT, 12));
		chunk_row->Add(new wxStaticText(this, -1, _("Language:")), wxSizerFlags().CenterVertical().Border(wxRIGHT, 4));
		chunk_row->Add(lang_choice, wxSizerFlags(1).CenterVertical());

		seg_grid->Add(new wxStaticText(this, -1, _("Chunking:")), wxSizerFlags().CenterVertical());
		seg_grid->Add(chunk_row, wxSizerFlags(1).Expand());

		seg_grid->Add(new wxStaticText(this, -1, _("Output Action:")), wxSizerFlags().CenterVertical());
		seg_grid->Add(output_mode_choice, wxSizerFlags(1).Expand());

		seg_box->Add(seg_grid, wxSizerFlags().Expand().Border(wxALL, 6));
		seg_box->Add(chunk_estimate_label, wxSizerFlags().Expand().Border(wxLEFT | wxRIGHT | wxBOTTOM, 6));

		auto *align_box = new wxStaticBoxSizer(wxVERTICAL, this, _("Forced Alignment Source Text"));
		auto *src_row = new wxBoxSizer(wxHORIZONTAL);
		src_row->Add(source_text_mode, wxSizerFlags(1).CenterVertical().Border(wxRIGHT, 8));
		src_row->Add(load_project_text_btn, wxSizerFlags().CenterVertical());
		align_box->Add(src_row, wxSizerFlags().Expand().Border(wxALL, 6));
		align_box->Add(transcript_ctrl, wxSizerFlags(1).Expand().Border(wxLEFT | wxRIGHT | wxBOTTOM, 6));

		auto *btn_row = new wxBoxSizer(wxHORIZONTAL);
		btn_row->Add(start_btn, wxSizerFlags().Border(wxRIGHT, 8));
		btn_row->Add(stop_btn, wxSizerFlags().Border(wxRIGHT, 8));
		btn_row->AddStretchSpacer(1);
		btn_row->Add(close_btn, wxSizerFlags());

		auto *root = new wxBoxSizer(wxVERTICAL);
		root->Add(engine_box, wxSizerFlags().Expand().Border(wxALL, 8));
		root->Add(seg_box, wxSizerFlags().Expand().Border(wxLEFT | wxRIGHT | wxBOTTOM, 8));
		root->Add(align_box, wxSizerFlags(1).Expand().Border(wxLEFT | wxRIGHT | wxBOTTOM, 8));
		root->Add(progress_bar, wxSizerFlags().Expand().Border(wxLEFT | wxRIGHT | wxBOTTOM, 6));
		root->Add(log_ctrl, wxSizerFlags(1).Expand().Border(wxLEFT | wxRIGHT | wxBOTTOM, 8));
		root->Add(btn_row, wxSizerFlags().Expand().Border(wxLEFT | wxRIGHT | wxBOTTOM, 10));

		SetSizer(root);
		SetMinSize(FromDIP(wxSize(780, 640)));
		CenterOnParent();

		preset_choice->Bind(wxEVT_CHOICE, &DialogAITiming::OnPresetChanged, this);
		task_mode_choice->Bind(wxEVT_CHOICE, [this](wxCommandEvent&) {
			if (task_mode_choice->GetSelection() != 0 && output_mode_choice->GetSelection() == 0)
				output_mode_choice->SetSelection(3);
			UpdateModeVisibility();
		});
		source_text_mode->Bind(wxEVT_CHOICE, [this](wxCommandEvent&) { UpdateModeVisibility(); });
		range_choice->Bind(wxEVT_CHOICE, [this](wxCommandEvent&) {
			int rsel = range_choice->GetSelection();
			if (rsel != 0 && task_mode_choice->GetSelection() == 0)
				output_mode_choice->SetSelection(1);
			else if (rsel == 0 && output_mode_choice->GetSelection() == 1)
				output_mode_choice->SetSelection(0);
			UpdateModeVisibility();
			UpdateAudioAndChunkPreview();
		});
		set_start_cur_btn->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
			range_start_ctrl->SetValue(to_wx(format_hms(GetCurrentCursorMs())));
			UpdateAudioAndChunkPreview();
		});
		set_end_cur_btn->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
			range_end_ctrl->SetValue(to_wx(format_hms(GetCurrentCursorMs())));
			UpdateAudioAndChunkPreview();
		});
		range_start_ctrl->Bind(wxEVT_TEXT, [this](wxCommandEvent&) { UpdateAudioAndChunkPreview(); });
		range_end_ctrl->Bind(wxEVT_TEXT, [this](wxCommandEvent&) { UpdateAudioAndChunkPreview(); });
		chunk_sec_spin->Bind(wxEVT_SPINCTRL, [this](wxSpinEvent&) { UpdateAudioAndChunkPreview(); });
		load_project_text_btn->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
			source_text_mode->SetSelection(2);
			LoadProjectLinesToBox();
			UpdateModeVisibility();
		});
		start_btn->Bind(wxEVT_BUTTON, &DialogAITiming::OnStart, this);
		stop_btn->Bind(wxEVT_BUTTON, &DialogAITiming::OnStop, this);
		close_btn->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { Close(); });

		UpdateModeVisibility();
		UpdateAudioAndChunkPreview();
	}
};

} // namespace

void ShowAITimingDialog(agi::Context *c) {
	DialogAITiming dlg(c);
	dlg.ShowModal();
}
