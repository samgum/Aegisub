// Copyright (c) 2026
//
// Permission to use, copy, modify, and distribute this software for any
// purpose with or without fee is hereby granted, provided that the above
// copyright notice and this permission notice appear in all copies.

/// @file dialog_lrc_ttml_editor.cpp
/// @brief Full-featured LRC / TTML Lyrics Workbench inspired by samgum/lrc-editor:
///  Tab 1: Bidirectional LRC / Enhanced LRC / Apple Music TTML Editor with real-time
///         timestamp anomaly diagnostics (duplicates, regressions, invalid syntax),
///         jump-to-issue navigation, and timestamp syntax repair.
///  Tab 2: LRC Utilities Workbench:
///         - Apply untimed translation onto existing timestamps (smart credit/section skip,
///           replace / inline bilingual template / dual-track same-timestamp output)
///         - Split bilingual lines into original + translation tracks
///         - Linear time transformation (a * t + offset_ms, optional start threshold)
///         - Word-level (Enhanced LRC / Karaoke ASS / TTML) to line-level converter
///         - Genius / document header tag cleaner, blank-line remover, timestamp-safe case converter

#include "ass_dialogue.h"
#include "ass_file.h"
#include "compat.h"
#include "dialogs.h"
#include "format.h"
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
#include <cmath>
#include <cstdio>
#include <fstream>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include <boost/algorithm/string/case_conv.hpp>
#include <boost/algorithm/string/replace.hpp>
#include <boost/algorithm/string/trim.hpp>

#include <wx/button.h>
#include <wx/checkbox.h>
#include <wx/choice.h>
#include <wx/dialog.h>
#include <wx/filedlg.h>
#include <wx/listbox.h>
#include <wx/msgdlg.h>
#include <wx/notebook.h>
#include <wx/panel.h>
#include <wx/sizer.h>
#include <wx/statbox.h>
#include <wx/stattext.h>
#include <wx/textctrl.h>

namespace {

bool parse_lrc_ts_ms(std::string const& body, int64_t& out_ms) {
	size_t colon = body.find(':');
	if (colon == std::string::npos || colon == 0) return false;
	for (size_t i = 0; i < colon; ++i)
		if (!std::isdigit(static_cast<unsigned char>(body[i]))) return false;
	int64_t mins = 0;
	try { mins = std::stoll(body.substr(0, colon)); } catch (...) { return false; }

	size_t rest_start = colon + 1;
	size_t sep = body.find_first_of(".:", rest_start);
	size_t sec_end = sep == std::string::npos ? body.size() : sep;
	if (sec_end == rest_start) return false;
	for (size_t i = rest_start; i < sec_end; ++i)
		if (!std::isdigit(static_cast<unsigned char>(body[i]))) return false;
	int64_t secs = 0;
	try { secs = std::stoll(body.substr(rest_start, sec_end - rest_start)); } catch (...) { return false; }
	if (secs >= 60) return false;

	int64_t frac_ms = 0;
	if (sep != std::string::npos) {
		std::string frac = body.substr(sep + 1);
		if (frac.empty() || frac.size() > 3) return false;
		for (char c : frac)
			if (!std::isdigit(static_cast<unsigned char>(c))) return false;
		int64_t fv = std::stoll(frac);
		frac_ms = frac.size() == 1 ? fv * 100 : frac.size() == 2 ? fv * 10 : fv;
	}
	out_ms = (mins * 60 + secs) * 1000 + frac_ms;
	return true;
}

std::string format_lrc_ms(int64_t ms, bool three_digits = false) {
	if (ms < 0) ms = 0;
	char buf[32];
	if (three_digits) {
		int64_t frac = ms % 1000;
		int64_t sec_tot = ms / 1000;
		std::snprintf(buf, sizeof buf, "%02lld:%02lld.%03lld",
			static_cast<long long>(sec_tot / 60),
			static_cast<long long>(sec_tot % 60),
			static_cast<long long>(frac));
	}
	else {
		int64_t cs_tot = (ms + 5) / 10;
		int64_t sec_tot = cs_tot / 100;
		std::snprintf(buf, sizeof buf, "%02lld:%02lld.%02lld",
			static_cast<long long>(sec_tot / 60),
			static_cast<long long>(sec_tot % 60),
			static_cast<long long>(cs_tot % 100));
	}
	return buf;
}

bool is_lrc_timestamp_body(std::string const& s) {
	int64_t dummy = 0;
	return parse_lrc_ts_ms(s, dummy);
}

bool is_metadata_tag_line(std::string const& trimmed) {
	if (trimmed.size() < 4 || trimmed.front() != '[' || trimmed.back() != ']') return false;
	std::string inner = boost::algorithm::trim_copy(trimmed.substr(1, trimmed.size() - 2));
	auto colon = inner.find(':');
	if (colon == std::string::npos) return false;
	std::string k = boost::algorithm::to_lower_copy(boost::algorithm::trim_copy(inner.substr(0, colon)));
	static const std::set<std::string> meta_keys = {
		"ti", "title", "ar", "artist", "al", "album", "au", "author",
		"by", "offset", "length", "re", "ve", "tool", "encoding",
		"language", "la", "tr", "translation", "translator", "romanization", "romaji"
	};
	return meta_keys.count(k) > 0;
}

bool is_credit_line_text(std::string const& raw) {
	std::string trimmed = boost::algorithm::trim_copy(raw);
	if (trimmed.empty() || trimmed.size() > 96) return false;
	size_t colon = trimmed.find(':');
	if (colon == std::string::npos) colon = trimmed.find("\xEF\xBC\x9A"); // fullwidth ：
	if (colon == std::string::npos || colon == 0) return false;
	std::string role = boost::algorithm::to_lower_copy(boost::algorithm::trim_copy(trimmed.substr(0, colon)));
	static const std::set<std::string> roles = {
		"作词", "作詞", "填词", "填詞", "词", "詞", "作曲", "谱曲", "曲",
		"编曲", "編曲", "制作人", "製作人", "制作", "监制", "監製", "出品",
		"演唱", "歌手", "原唱", "翻唱", "和声", "和聲", "和音", "混音", "缩混",
		"母带", "母帶", "录音", "錄音", "吉他", "贝斯", "鼓", "钢琴", "弦乐",
		"统筹", "企划", "发行", "op", "sp", "词/曲", "作词/作曲",
		"lyric", "lyrics", "lyrics by", "lyricist", "composed", "composed by",
		"composer", "arranged", "arranged by", "arranger", "produced", "produced by",
		"producer", "written", "written by", "vocal", "vocals", "vocals by",
		"mixed", "mixed by", "mastered", "mastered by"
	};
	return roles.count(role) > 0;
}

bool is_genius_section_marker_line(std::string line, bool is_first_content = false) {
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
	if (is_metadata_tag_line("[" + inner + "]")) return false;

	std::string lower = boost::algorithm::to_lower_copy(inner);
	if (is_first_content) {
		if (lower.find("lyrics") != std::string::npos || inner.find("歌詞") != std::string::npos || inner.find("歌词") != std::string::npos)
			return true;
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

std::string strip_lrc_and_word_tags(std::string const& line) {
	std::string s = line;
	size_t pos = 0;
	while (pos < s.size() && s[pos] == '[') {
		size_t cl = s.find(']', pos);
		if (cl == std::string::npos) break;
		std::string body = boost::algorithm::trim_copy(s.substr(pos + 1, cl - pos - 1));
		if (!is_lrc_timestamp_body(body)) break;
		pos = cl + 1;
	}
	std::string rest = s.substr(pos);
	std::string out;
	out.reserve(rest.size());
	for (size_t i = 0; i < rest.size(); ) {
		if (rest[i] == '<') {
			size_t gt = rest.find('>', i + 1);
			if (gt != std::string::npos && is_lrc_timestamp_body(rest.substr(i + 1, gt - i - 1))) {
				i = gt + 1;
				continue;
			}
		}
		out.push_back(rest[i++]);
	}
	return out;
}

struct TimingIssueItem {
	int line_num = 0; // 1-based line in editor
	wxString description;
};

std::vector<TimingIssueItem> scan_lrc_timing_issues(std::string const& src) {
	std::vector<TimingIssueItem> issues;
	std::istringstream iss(src);
	std::string line;
	int line_no = 0;
	int64_t prev_ms = -1;
	int prev_line = 0;

	while (std::getline(iss, line)) {
		++line_no;
		if (!line.empty() && line.back() == '\r') line.pop_back();
		std::string trimmed = boost::algorithm::trim_copy(line);
		if (trimmed.empty() || is_metadata_tag_line(trimmed)) continue;
		if (trimmed[0] != '[') continue;

		size_t cl = trimmed.find(']');
		if (cl == std::string::npos) {
			issues.push_back({line_no, fmt_tl("Line %d: unclosed '[' bracket", line_no)});
			continue;
		}
		std::string body = boost::algorithm::trim_copy(trimmed.substr(1, cl - 1));
		int64_t ts_ms = 0;
		if (!parse_lrc_ts_ms(body, ts_ms)) {
			if (body.find(':') != std::string::npos && std::isdigit(static_cast<unsigned char>(body[0])))
				issues.push_back({line_no, fmt_tl("Line %d: invalid timestamp [%s]", line_no, body)});
			continue;
		}
		if (prev_ms >= 0) {
			if (ts_ms == prev_ms)
				issues.push_back({line_no, fmt_tl("Line %d: duplicate timestamp [%s] (same as line %d)", line_no, body, prev_line)});
			else if (ts_ms < prev_ms)
				issues.push_back({line_no, fmt_tl("Line %d: timestamp regression [%s] < line %d", line_no, body, prev_line)});
		}
		prev_ms = ts_ms;
		prev_line = line_no;

		// Also check inline <mm:ss.xx> word timestamp order
		int64_t word_prev = ts_ms;
		size_t scan = cl + 1;
		while (scan < trimmed.size()) {
			size_t lt = trimmed.find('<', scan);
			if (lt == std::string::npos) break;
			size_t gt = trimmed.find('>', lt + 1);
			if (gt == std::string::npos) break;
			std::string wb = trimmed.substr(lt + 1, gt - lt - 1);
			int64_t wms = 0;
			if (parse_lrc_ts_ms(wb, wms)) {
				if (wms < word_prev)
					issues.push_back({line_no, fmt_tl("Line %d: word timestamp <%s> regresses", line_no, wb)});
				word_prev = wms;
			}
			scan = gt + 1;
		}
	}
	return issues;
}

std::string repair_lrc_syntax(std::string const& src, size_t& fixed_count) {
	fixed_count = 0;
	std::istringstream iss(src);
	std::ostringstream oss;
	std::string line;
	bool first = true;
	while (std::getline(iss, line)) {
		if (!line.empty() && line.back() == '\r') line.pop_back();
		std::string out = line;
		// Normalize fullwidth brackets/colons and comma decimals in leading [mm:ss,xx] or [mm:ss:xx]
		size_t pos = 0;
		while (pos < out.size() && out[pos] == '[') {
			size_t cl = out.find(']', pos);
			if (cl == std::string::npos) break;
			std::string body = boost::algorithm::trim_copy(out.substr(pos + 1, cl - pos - 1));
			std::string norm = body;
			boost::replace_all(norm, ",", ".");
			int64_t ms = 0;
			if (parse_lrc_ts_ms(norm, ms)) {
				bool three = (norm.find('.') != std::string::npos && norm.size() - norm.find('.') - 1 == 3);
				std::string canon = format_lrc_ms(ms, three);
				if (canon != body) {
					out.replace(pos + 1, cl - pos - 1, canon);
					cl = pos + 1 + canon.size();
					++fixed_count;
				}
			}
			pos = cl + 1;
		}
		if (!first) oss << '\n';
		oss << out;
		first = false;
	}
	return oss.str();
}

std::string transform_lrc_times(std::string const& src, double multiplier, int64_t offset_ms, int64_t threshold_ms, bool three_digits, size_t& changed) {
	changed = 0;
	std::istringstream iss(src);
	std::ostringstream oss;
	std::string line;
	bool first = true;
	auto adj = [&](int64_t ms) -> int64_t {
		if (threshold_ms > 0 && ms < threshold_ms) return ms;
		int64_t n = static_cast<int64_t>(std::llround(static_cast<double>(ms) * multiplier)) + offset_ms;
		return std::max<int64_t>(0, n);
	};

	while (std::getline(iss, line)) {
		if (!line.empty() && line.back() == '\r') line.pop_back();
		std::string out;
		out.reserve(line.size() + 8);
		for (size_t i = 0; i < line.size(); ) {
			if (line[i] == '[' || line[i] == '<') {
				char close_ch = (line[i] == '[') ? ']' : '>';
				size_t cl = line.find(close_ch, i + 1);
				if (cl != std::string::npos) {
					std::string body = line.substr(i + 1, cl - i - 1);
					int64_t ms = 0;
					if (parse_lrc_ts_ms(body, ms)) {
						int64_t nms = adj(ms);
						if (nms != ms) ++changed;
						out.push_back(line[i]);
						out += format_lrc_ms(nms, three_digits);
						out.push_back(close_ch);
						i = cl + 1;
						continue;
					}
				}
			}
			out.push_back(line[i++]);
		}
		if (!first) oss << '\n';
		oss << out;
		first = false;
	}
	return oss.str();
}

std::string apply_translation_to_lrc(std::string const& base_lrc, std::string const& trans_text,
                                     int mode, std::string const& inline_tpl,
                                     bool smart_align, bool preserve_credits, size_t& matched_out) {
	matched_out = 0;
	// Extract clean replacement lines
	std::vector<std::string> repl;
	{
		std::istringstream iss(trans_text);
		std::string ln;
		bool seen = false;
		while (std::getline(iss, ln)) {
			if (!ln.empty() && ln.back() == '\r') ln.pop_back();
			std::string trimmed = boost::algorithm::trim_copy(ln);
			if (is_metadata_tag_line(trimmed)) continue;
			std::string stripped = boost::algorithm::trim_copy(strip_lrc_and_word_tags(ln));
			if (smart_align) {
				bool first_c = !seen && !stripped.empty();
				if (!stripped.empty()) seen = true;
				if (is_genius_section_marker_line(stripped, first_c)) continue;
				if (stripped.empty()) continue;
			}
			repl.push_back(stripped);
		}
	}

	std::istringstream iss(base_lrc);
	std::ostringstream oss;
	std::string line;
	size_t ridx = 0;
	bool first = true;
	bool seen_src = false;
	while (std::getline(iss, line)) {
		if (!line.empty() && line.back() == '\r') line.pop_back();
		std::string trimmed = boost::algorithm::trim_copy(line);
		if (!first) oss << '\n';
		first = false;

		if (trimmed.empty() || is_metadata_tag_line(trimmed)) {
			oss << line;
			continue;
		}
		// Peel leading timestamp prefix
		size_t pos = 0;
		while (pos < line.size() && line[pos] == '[') {
			size_t cl = line.find(']', pos);
			if (cl == std::string::npos) break;
			if (!is_lrc_timestamp_body(boost::algorithm::trim_copy(line.substr(pos + 1, cl - pos - 1)))) break;
			pos = cl + 1;
		}
		std::string ts_prefix = line.substr(0, pos);
		std::string body = boost::algorithm::trim_copy(strip_lrc_and_word_tags(line));

		if (body.empty()) {
			oss << line;
			continue;
		}
		bool first_c = !seen_src;
		seen_src = true;
		if (smart_align && ((preserve_credits && is_credit_line_text(body)) || is_genius_section_marker_line(body, first_c))) {
			oss << line;
			continue;
		}

		if (ridx < repl.size() && !repl[ridx].empty()) {
			std::string const& tr = repl[ridx++];
			++matched_out;
			if (mode == 0) {
				// Replace lyric text, keep exact timestamps
				oss << ts_prefix << tr;
			}
			else if (mode == 1) {
				// Inline bilingual template
				std::string merged = inline_tpl.empty() ? "%orig / %trans" : inline_tpl;
				boost::replace_all(merged, "%orig", body);
				boost::replace_all(merged, "%trans", tr);
				oss << ts_prefix << merged;
			}
			else {
				// Dual-track same-timestamp lines
				oss << line << '\n' << ts_prefix << tr;
			}
		}
		else {
			if (ridx < repl.size()) ++ridx;
			oss << line;
		}
	}
	return oss.str();
}

std::string split_bilingual_lrc(std::string const& src, std::string const& delimiter, int keep_mode, size_t& split_count) {
	split_count = 0;
	std::string sep = delimiter.empty() ? " / " : delimiter;
	std::istringstream iss(src);
	std::ostringstream oss;
	std::string line;
	bool first = true;
	while (std::getline(iss, line)) {
		if (!line.empty() && line.back() == '\r') line.pop_back();
		if (!first) oss << '\n';
		first = false;
		size_t pos = 0;
		while (pos < line.size() && line[pos] == '[') {
			size_t cl = line.find(']', pos);
			if (cl == std::string::npos) break;
			if (!is_lrc_timestamp_body(boost::algorithm::trim_copy(line.substr(pos + 1, cl - pos - 1)))) break;
			pos = cl + 1;
		}
		std::string ts = line.substr(0, pos);
		std::string text = line.substr(pos);
		size_t d = text.find(sep);
		if (d == std::string::npos) {
			oss << line;
			continue;
		}
		std::string left = boost::algorithm::trim_copy(text.substr(0, d));
		std::string right = boost::algorithm::trim_copy(text.substr(d + sep.size()));
		++split_count;
		if (keep_mode == 1) oss << ts << left;
		else if (keep_mode == 2) oss << ts << right;
		else oss << ts << left << '\n' << ts << right;
	}
	return oss.str();
}

std::string convert_word_lrc_to_line_lrc(std::string const& src) {
	std::istringstream iss(src);
	std::ostringstream oss;
	std::string line;
	bool first = true;
	while (std::getline(iss, line)) {
		if (!line.empty() && line.back() == '\r') line.pop_back();
		if (!first) oss << '\n';
		first = false;
		size_t pos = 0;
		while (pos < line.size() && line[pos] == '[') {
			size_t cl = line.find(']', pos);
			if (cl == std::string::npos) break;
			if (!is_lrc_timestamp_body(boost::algorithm::trim_copy(line.substr(pos + 1, cl - pos - 1)))) break;
			pos = cl + 1;
		}
		oss << line.substr(0, pos) << strip_lrc_and_word_tags(line);
	}
	return oss.str();
}

std::string clean_genius_sections_text(std::string const& src, size_t& removed_count) {
	removed_count = 0;
	std::istringstream iss(src);
	std::ostringstream oss;
	std::string line;
	bool first = true;
	bool seen_content = false;
	while (std::getline(iss, line)) {
		if (!line.empty() && line.back() == '\r') line.pop_back();
		std::string trimmed = boost::algorithm::trim_copy(line);
		bool first_c = !seen_content && !trimmed.empty() && !is_metadata_tag_line(trimmed);
		if (!trimmed.empty() && !is_metadata_tag_line(trimmed)) seen_content = true;
		if (is_genius_section_marker_line(line, first_c)) {
			++removed_count;
			continue;
		}
		if (!first) oss << '\n';
		oss << line;
		first = false;
	}
	return oss.str();
}

std::string convert_case_protecting_lrc(std::string const& src, int case_mode) {
	// case_mode: 0 = Sentence case, 1 = Title Case, 2 = lower case
	std::istringstream iss(src);
	std::ostringstream oss;
	std::string line;
	bool first = true;
	while (std::getline(iss, line)) {
		if (!line.empty() && line.back() == '\r') line.pop_back();
		if (!first) oss << '\n';
		first = false;
		if (is_metadata_tag_line(boost::algorithm::trim_copy(line))) {
			oss << line;
			continue;
		}
		std::string out = line;
		bool in_tag = false;
		bool need_cap = true;
		for (size_t i = 0; i < out.size(); ++i) {
			char c = out[i];
			if (c == '[' || c == '<' || c == '{') { in_tag = true; continue; }
			if (c == ']' || c == '>' || c == '}') { in_tag = false; continue; }
			if (in_tag) continue;
			unsigned char uc = static_cast<unsigned char>(c);
			if (std::isalpha(uc)) {
				if (case_mode == 2) {
					out[i] = static_cast<char>(std::tolower(uc));
				}
				else if (case_mode == 0) {
					out[i] = need_cap ? static_cast<char>(std::toupper(uc)) : static_cast<char>(std::tolower(uc));
					need_cap = false;
				}
				else {
					out[i] = need_cap ? static_cast<char>(std::toupper(uc)) : static_cast<char>(std::tolower(uc));
					need_cap = false;
				}
			}
			else if (case_mode == 1 && (std::isspace(uc) || c == '-' || c == '/' || c == '(')) {
				need_cap = true;
			}
			else if (case_mode == 0 && (c == '.' || c == '!' || c == '?')) {
				need_cap = true;
			}
		}
		oss << out;
	}
	return oss.str();
}

std::string read_file_utf8(agi::fs::path const& path) {
	std::ifstream ifs(path, std::ios::binary);
	if (!ifs) return {};
	std::ostringstream oss;
	oss << ifs.rdbuf();
	std::string s = oss.str();
	if (s.size() >= 3 && static_cast<unsigned char>(s[0]) == 0xEF && static_cast<unsigned char>(s[1]) == 0xBB && static_cast<unsigned char>(s[2]) == 0xBF)
		s.erase(0, 3);
	return s;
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
	wxListBox *issue_list;
	wxStaticText *status_label;
	std::vector<TimingIssueItem> current_issues;

	// Tab 2 controls
	wxTextCtrl *trans_input;
	wxChoice *trans_mode;
	wxTextCtrl *inline_tpl;
	wxCheckBox *smart_align_cb;
	wxCheckBox *preserve_credits_cb;
	wxTextCtrl *split_delim;
	wxChoice *split_target;
	wxTextCtrl *time_mult;
	wxTextCtrl *time_offset;
	wxTextCtrl *time_from_sec;
	wxCheckBox *three_digit_cb;
	wxChoice *case_choice;

	agi::fs::path temp_path(bool is_ttml) const {
		auto dir = c->path->Decode("?temp");
		agi::fs::CreateDirectory(dir);
		return dir / (is_ttml ? "aegisub_editor_preview.ttml" : "aegisub_editor_preview.lrc");
	}

	void RefreshIssues() {
		issue_list->Clear();
		current_issues.clear();
		if (format_choice->GetSelection() == 1) {
			issue_list->Append(_("TTML XML mode active (timestamp scan runs in LRC mode)."));
			return;
		}
		current_issues = scan_lrc_timing_issues(from_wx(editor->GetValue()));
		if (current_issues.empty()) {
			issue_list->Append(_("No timestamp anomalies detected."));
		}
		else {
			for (auto const& it : current_issues)
				issue_list->Append(it.description);
		}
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
			RefreshIssues();
			status_label->SetLabel(fmt_tl("Loaded %s from current project (%u bytes, %u issue(s)).",
				is_ttml ? "TTML" : "LRC", content.size(), current_issues.size()));
		}
		catch (std::exception const& e) {
			wxMessageBox(to_wx(e.what()), _("LRC / TTML Lyrics Workbench"), wxOK | wxICON_ERROR, this);
		}
	}

	void ApplyToProject(bool merge_mode) {
		bool is_ttml = format_choice->GetSelection() == 1;
		auto tmp = temp_path(is_ttml);
		std::string text = from_wx(editor->GetValue());
		if (!write_file_utf8(tmp, text)) {
			wxMessageBox(_("Failed to write temporary buffer."), _("LRC / TTML Lyrics Workbench"), wxOK | wxICON_ERROR, this);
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
			status_label->SetLabel(fmt_tl("Applied %u line(s) to project (press Ctrl+Z to undo).", count));
		}
		catch (std::exception const& e) {
			wxMessageBox(fmt_tl("Parse failed: %s", e.what()), _("LRC / TTML Lyrics Workbench"), wxOK | wxICON_ERROR, this);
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
		RefreshIssues();
		status_label->SetLabel(fmt_tl("Imported file: %s", p.filename().string()));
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
			status_label->SetLabel(fmt_tl("Exported file: %s", p.string()));
		else
			wxMessageBox(_("Failed to save file."), _("LRC / TTML Lyrics Workbench"), wxOK | wxICON_ERROR, this);
	}

	void OnJumpIssue(wxCommandEvent&) {
		int sel = issue_list->GetSelection();
		if (sel < 0 || static_cast<size_t>(sel) >= current_issues.size()) return;
		int line_idx = std::max(0, current_issues[static_cast<size_t>(sel)].line_num - 1);
		long pos = editor->XYToPosition(0, line_idx);
		if (pos >= 0) {
			editor->SetFocus();
			editor->SetInsertionPoint(pos);
			editor->ShowPosition(pos);
		}
	}

public:
	DialogLrcTtmlEditor(agi::Context *c)
	: wxDialog(c->parent, -1, _("LRC / TTML Lyrics Workbench"), wxDefaultPosition, c->parent ? c->parent->FromDIP(wxSize(980, 700)) : wxSize(980, 700), wxDEFAULT_DIALOG_STYLE | wxRESIZE_BORDER)
	, c(c)
	{
		SetMinSize(FromDIP(wxSize(820, 560)));
		auto *notebook = new wxNotebook(this, -1);

		// ====================================================================
		// Tab 1: Editor & Timestamp Anomaly Checker
		// ====================================================================
		auto *tab_edit = new wxPanel(notebook);
		wxArrayString fmts;
		fmts.Add(_("LRC (Standard / Enhanced Syllable)"));
		fmts.Add(_("TTML / Apple Music Timed Text"));
		format_choice = new wxChoice(tab_edit, -1, wxDefaultPosition, wxDefaultSize, fmts);
		format_choice->SetSelection(0);

		auto *reload_btn = new wxButton(tab_edit, -1, _("Generate from Project"));
		auto *import_btn = new wxButton(tab_edit, -1, _("Open File..."));
		auto *export_btn = new wxButton(tab_edit, -1, _("Save File..."));
		auto *scan_btn = new wxButton(tab_edit, -1, _("Check Timestamps"));
		auto *repair_btn = new wxButton(tab_edit, -1, _("Repair Timestamp Syntax"));
		auto *to_line_btn = new wxButton(tab_edit, -1, _("Convert Word-Level to Line-Level"));

		auto *bar1 = new wxBoxSizer(wxHORIZONTAL);
		bar1->Add(new wxStaticText(tab_edit, -1, _("Format:")), wxSizerFlags().Center().Border(wxRIGHT, 6));
		bar1->Add(format_choice, wxSizerFlags(0).Center().Border(wxRIGHT, 8));
		bar1->Add(reload_btn, wxSizerFlags(0).Center().Border(wxRIGHT, 6));
		bar1->Add(import_btn, wxSizerFlags(0).Center().Border(wxRIGHT, 6));
		bar1->Add(export_btn, wxSizerFlags(0).Center());

		auto *bar2 = new wxBoxSizer(wxHORIZONTAL);
		bar2->Add(scan_btn, wxSizerFlags(0).Center().Border(wxRIGHT, 6));
		bar2->Add(repair_btn, wxSizerFlags(0).Center().Border(wxRIGHT, 6));
		bar2->Add(to_line_btn, wxSizerFlags(0).Center());

		editor = new wxTextCtrl(tab_edit, -1, "", wxDefaultPosition, wxDefaultSize, wxTE_MULTILINE | wxHSCROLL | wxTE_RICH2);
		wxFont mono(10, wxFONTFAMILY_TELETYPE, wxFONTSTYLE_NORMAL, wxFONTWEIGHT_NORMAL);
		editor->SetFont(mono);

		auto *issue_box = new wxStaticBoxSizer(wxVERTICAL, tab_edit, _("Timestamp Diagnostics (click item to jump)"));
		issue_list = new wxListBox(tab_edit, -1, wxDefaultPosition, FromDIP(wxSize(-1, 105)));
		issue_box->Add(issue_list, wxSizerFlags(1).Expand().Border(wxALL, 4));

		auto *edit_sizer = new wxBoxSizer(wxVERTICAL);
		edit_sizer->Add(bar1, wxSizerFlags().Expand().Border(wxALL, 6));
		edit_sizer->Add(bar2, wxSizerFlags().Expand().Border(wxLEFT | wxRIGHT | wxBOTTOM, 6));
		edit_sizer->Add(editor, wxSizerFlags(1).Expand().Border(wxLEFT | wxRIGHT | wxBOTTOM, 6));
		edit_sizer->Add(issue_box, wxSizerFlags(0).Expand().Border(wxLEFT | wxRIGHT | wxBOTTOM, 6));
		tab_edit->SetSizer(edit_sizer);

		// ====================================================================
		// Tab 2: LRC Utilities Workbench
		// ====================================================================
		auto *tab_tools = new wxPanel(notebook);
		auto *tools_sizer = new wxBoxSizer(wxVERTICAL);

		// Section A: Translation Time Applier (Overwrite Lyrics)
		auto *tr_box = new wxStaticBoxSizer(wxVERTICAL, tab_tools, _("Apply Untimed Translation to Current LRC Timestamps"));
		trans_input = new wxTextCtrl(tab_tools, -1, "", wxDefaultPosition, FromDIP(wxSize(-1, 120)), wxTE_MULTILINE);
		trans_input->SetHint(_("Paste untimed translation lines here (one lyric per line). Existing timestamps and blank spacers are preserved."));

		wxArrayString tr_modes;
		tr_modes.Add(_("Replace lyric text (keep timestamps)"));
		tr_modes.Add(_("Inline bilingual template (%orig / %trans)"));
		tr_modes.Add(_("Dual-track same-timestamp lines"));
		trans_mode = new wxChoice(tab_tools, -1, wxDefaultPosition, wxDefaultSize, tr_modes);
		trans_mode->SetSelection(2);
		inline_tpl = new wxTextCtrl(tab_tools, -1, "%orig / %trans");
		smart_align_cb = new wxCheckBox(tab_tools, -1, _("Smart align (skip blank lines & section tags)"));
		smart_align_cb->SetValue(true);
		preserve_credits_cb = new wxCheckBox(tab_tools, -1, _("Preserve credit lines (Lyrics/Composed/Arranged by...)"));
		preserve_credits_cb->SetValue(true);
		auto *apply_tr_btn = new wxButton(tab_tools, -1, _("Apply Translation to Editor"));

		auto *tr_row1 = new wxBoxSizer(wxHORIZONTAL);
		tr_row1->Add(new wxStaticText(tab_tools, -1, _("Output mode:")), wxSizerFlags().Center().Border(wxRIGHT, 6));
		tr_row1->Add(trans_mode, wxSizerFlags(1).Center().Border(wxRIGHT, 8));
		tr_row1->Add(new wxStaticText(tab_tools, -1, _("Template:")), wxSizerFlags().Center().Border(wxRIGHT, 6));
		tr_row1->Add(inline_tpl, wxSizerFlags(1).Center());

		auto *tr_row2 = new wxBoxSizer(wxHORIZONTAL);
		tr_row2->Add(smart_align_cb, wxSizerFlags(0).Center().Border(wxRIGHT, 12));
		tr_row2->Add(preserve_credits_cb, wxSizerFlags(0).Center().Border(wxRIGHT, 12));
		tr_row2->AddStretchSpacer();
		tr_row2->Add(apply_tr_btn, wxSizerFlags(0).Center());

		tr_box->Add(trans_input, wxSizerFlags(1).Expand().Border(wxALL, 4));
		tr_box->Add(tr_row1, wxSizerFlags().Expand().Border(wxLEFT | wxRIGHT | wxBOTTOM, 4));
		tr_box->Add(tr_row2, wxSizerFlags().Expand().Border(wxLEFT | wxRIGHT | wxBOTTOM, 4));

		// Section B: Linear Time Transform (a * t + offset)
		auto *tm_box = new wxStaticBoxSizer(wxHORIZONTAL, tab_tools, _("Linear Time Transform (new_t = factor * t + offset_ms)"));
		time_mult = new wxTextCtrl(tab_tools, -1, "1.0", wxDefaultPosition, FromDIP(wxSize(70, -1)));
		time_offset = new wxTextCtrl(tab_tools, -1, "0", wxDefaultPosition, FromDIP(wxSize(80, -1)));
		time_from_sec = new wxTextCtrl(tab_tools, -1, "0", wxDefaultPosition, FromDIP(wxSize(70, -1)));
		three_digit_cb = new wxCheckBox(tab_tools, -1, _("3-digit ms (.xxx)"));
		auto *apply_tm_btn = new wxButton(tab_tools, -1, _("Transform Times"));
		tm_box->Add(new wxStaticText(tab_tools, -1, _("Factor:")), wxSizerFlags().Center().Border(wxRIGHT, 4));
		tm_box->Add(time_mult, wxSizerFlags(0).Center().Border(wxRIGHT, 10));
		tm_box->Add(new wxStaticText(tab_tools, -1, _("Offset (ms):")), wxSizerFlags().Center().Border(wxRIGHT, 4));
		tm_box->Add(time_offset, wxSizerFlags(0).Center().Border(wxRIGHT, 10));
		tm_box->Add(new wxStaticText(tab_tools, -1, _("From (sec):")), wxSizerFlags().Center().Border(wxRIGHT, 4));
		tm_box->Add(time_from_sec, wxSizerFlags(0).Center().Border(wxRIGHT, 10));
		tm_box->Add(three_digit_cb, wxSizerFlags(0).Center().Border(wxRIGHT, 10));
		tm_box->AddStretchSpacer();
		tm_box->Add(apply_tm_btn, wxSizerFlags(0).Center());

		// Section C: Split Bilingual Lines
		auto *sp_box = new wxStaticBoxSizer(wxHORIZONTAL, tab_tools, _("Split Bilingual Lines"));
		split_delim = new wxTextCtrl(tab_tools, -1, " / ", wxDefaultPosition, FromDIP(wxSize(90, -1)));
		wxArrayString sp_targets;
		sp_targets.Add(_("Dual lines (keep both)"));
		sp_targets.Add(_("Keep original (left) only"));
		sp_targets.Add(_("Keep translation (right) only"));
		split_target = new wxChoice(tab_tools, -1, wxDefaultPosition, wxDefaultSize, sp_targets);
		split_target->SetSelection(0);
		auto *split_btn = new wxButton(tab_tools, -1, _("Split Bilingual"));
		sp_box->Add(new wxStaticText(tab_tools, -1, _("Delimiter:")), wxSizerFlags().Center().Border(wxRIGHT, 6));
		sp_box->Add(split_delim, wxSizerFlags(0).Center().Border(wxRIGHT, 10));
		sp_box->Add(split_target, wxSizerFlags(1).Center().Border(wxRIGHT, 10));
		sp_box->Add(split_btn, wxSizerFlags(0).Center());

		// Section D: Lyrics Cleanup & Case Converter
		auto *cl_box = new wxStaticBoxSizer(wxHORIZONTAL, tab_tools, _("Lyrics Cleanup & Timestamp-Safe Case Converter"));
		auto *clean_genius_btn = new wxButton(tab_tools, -1, _("Clean Genius Tags"));
		auto *strip_blank_btn = new wxButton(tab_tools, -1, _("Remove Blank Lines"));
		wxArrayString case_modes;
		case_modes.Add(_("Sentence case"));
		case_modes.Add(_("Title Case"));
		case_modes.Add(_("lowercase"));
		case_choice = new wxChoice(tab_tools, -1, wxDefaultPosition, wxDefaultSize, case_modes);
		case_choice->SetSelection(0);
		auto *case_btn = new wxButton(tab_tools, -1, _("Convert Case"));
		cl_box->Add(clean_genius_btn, wxSizerFlags(0).Center().Border(wxRIGHT, 6));
		cl_box->Add(strip_blank_btn, wxSizerFlags(0).Center().Border(wxRIGHT, 12));
		cl_box->Add(case_choice, wxSizerFlags(0).Center().Border(wxRIGHT, 6));
		cl_box->Add(case_btn, wxSizerFlags(0).Center());

		tools_sizer->Add(tr_box, wxSizerFlags(1).Expand().Border(wxALL, 6));
		tools_sizer->Add(tm_box, wxSizerFlags(0).Expand().Border(wxLEFT | wxRIGHT | wxBOTTOM, 6));
		tools_sizer->Add(sp_box, wxSizerFlags(0).Expand().Border(wxLEFT | wxRIGHT | wxBOTTOM, 6));
		tools_sizer->Add(cl_box, wxSizerFlags(0).Expand().Border(wxLEFT | wxRIGHT | wxBOTTOM, 6));
		tab_tools->SetSizer(tools_sizer);

		notebook->AddPage(tab_edit, _("Lyrics Editor & Diagnostics"));
		notebook->AddPage(tab_tools, _("LRC Utilities & Bilingual Tools"));

		status_label = new wxStaticText(this, -1, "");
		auto *apply_replace_btn = new wxButton(this, -1, _("Apply to Project (Replace)"));
		auto *apply_merge_btn = new wxButton(this, -1, _("Append / Merge into Project"));
		auto *close_btn = new wxButton(this, wxID_CLOSE, _("Close"));

		auto *bottom = new wxBoxSizer(wxHORIZONTAL);
		bottom->Add(apply_replace_btn, wxSizerFlags().Border(wxRIGHT, 6));
		bottom->Add(apply_merge_btn, wxSizerFlags().Border(wxRIGHT, 6));
		bottom->AddStretchSpacer();
		bottom->Add(close_btn);

		auto *main = new wxBoxSizer(wxVERTICAL);
		main->Add(notebook, wxSizerFlags(1).Expand().Border(wxALL, 6));
		main->Add(status_label, wxSizerFlags().Expand().Border(wxLEFT | wxRIGHT | wxBOTTOM, 6));
		main->Add(bottom, wxSizerFlags().Expand().Border(wxLEFT | wxRIGHT | wxBOTTOM, 6));
		SetSizer(main);
		CenterOnParent();

		// Events
		format_choice->Bind(wxEVT_CHOICE, [this](wxCommandEvent&) { LoadFromProject(); });
		reload_btn->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { LoadFromProject(); });
		import_btn->Bind(wxEVT_BUTTON, &DialogLrcTtmlEditor::OnImportFile, this);
		export_btn->Bind(wxEVT_BUTTON, &DialogLrcTtmlEditor::OnExportFile, this);
		scan_btn->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
			RefreshIssues();
			status_label->SetLabel(fmt_tl("Timestamp scan finished: %u issue(s) found.", current_issues.size()));
		});
		repair_btn->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
			size_t fixed = 0;
			editor->SetValue(to_wx(repair_lrc_syntax(from_wx(editor->GetValue()), fixed)));
			RefreshIssues();
			status_label->SetLabel(fmt_tl("Repaired %u timestamp(s).", fixed));
		});
		to_line_btn->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
			editor->SetValue(to_wx(convert_word_lrc_to_line_lrc(from_wx(editor->GetValue()))));
			RefreshIssues();
			status_label->SetLabel(_("Converted Enhanced word-level LRC to standard line-level LRC."));
		});
		issue_list->Bind(wxEVT_LISTBOX, &DialogLrcTtmlEditor::OnJumpIssue, this);
		issue_list->Bind(wxEVT_LISTBOX_DCLICK, &DialogLrcTtmlEditor::OnJumpIssue, this);

		apply_tr_btn->Bind(wxEVT_BUTTON, [this, notebook](wxCommandEvent&) {
			size_t matched = 0;
			std::string res = apply_translation_to_lrc(
				from_wx(editor->GetValue()),
				from_wx(trans_input->GetValue()),
				trans_mode->GetSelection(),
				from_wx(inline_tpl->GetValue()),
				smart_align_cb->GetValue(),
				preserve_credits_cb->GetValue(),
				matched);
			editor->SetValue(to_wx(res));
			RefreshIssues();
			notebook->SetSelection(0);
			status_label->SetLabel(fmt_tl("Applied translation to %u timed line(s).", matched));
		});

		apply_tm_btn->Bind(wxEVT_BUTTON, [this, notebook](wxCommandEvent&) {
			double mult = wxAtof(time_mult->GetValue());
			if (!std::isfinite(mult) || mult <= 0.0) mult = 1.0;
			int64_t off_ms = static_cast<int64_t>(std::llround(wxAtof(time_offset->GetValue())));
			int64_t from_ms = static_cast<int64_t>(std::llround(wxAtof(time_from_sec->GetValue()) * 1000.0));
			size_t changed = 0;
			editor->SetValue(to_wx(transform_lrc_times(from_wx(editor->GetValue()), mult, off_ms, from_ms, three_digit_cb->GetValue(), changed)));
			RefreshIssues();
			notebook->SetSelection(0);
			status_label->SetLabel(fmt_tl("Transformed %u timestamp(s).", changed));
		});

		split_btn->Bind(wxEVT_BUTTON, [this, notebook](wxCommandEvent&) {
			size_t cnt = 0;
			editor->SetValue(to_wx(split_bilingual_lrc(from_wx(editor->GetValue()), from_wx(split_delim->GetValue()), split_target->GetSelection(), cnt)));
			RefreshIssues();
			notebook->SetSelection(0);
			status_label->SetLabel(fmt_tl("Split %u bilingual line(s).", cnt));
		});

		clean_genius_btn->Bind(wxEVT_BUTTON, [this, notebook](wxCommandEvent&) {
			size_t removed = 0;
			editor->SetValue(to_wx(clean_genius_sections_text(from_wx(editor->GetValue()), removed)));
			RefreshIssues();
			notebook->SetSelection(0);
			status_label->SetLabel(fmt_tl("Removed %u Genius/section marker line(s).", removed));
		});

		strip_blank_btn->Bind(wxEVT_BUTTON, [this, notebook](wxCommandEvent&) {
			std::istringstream iss(from_wx(editor->GetValue()));
			std::ostringstream oss;
			std::string line;
			size_t removed = 0;
			bool first = true;
			while (std::getline(iss, line)) {
				if (!line.empty() && line.back() == '\r') line.pop_back();
				if (boost::algorithm::trim_copy(line).empty()) { ++removed; continue; }
				if (!first) oss << '\n';
				oss << line;
				first = false;
			}
			editor->SetValue(to_wx(oss.str()));
			RefreshIssues();
			notebook->SetSelection(0);
			status_label->SetLabel(fmt_tl("Removed %u blank line(s).", removed));
		});

		case_btn->Bind(wxEVT_BUTTON, [this, notebook](wxCommandEvent&) {
			editor->SetValue(to_wx(convert_case_protecting_lrc(from_wx(editor->GetValue()), case_choice->GetSelection())));
			notebook->SetSelection(0);
			status_label->SetLabel(_("Converted letter casing while preserving all timestamps."));
		});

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
