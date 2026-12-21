// Copyright (c) 2026, 伤感咩吖
//
// Permission to use, copy, modify, and distribute this software for any
// purpose with or without fee is hereby granted, provided that the above
// copyright notice and this permission notice appear in all copies.
//
// THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
// WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
// MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR ANY
// SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
// WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
// ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
// OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.

/// @file subtitle_format_ttml.cpp
/// @brief Reading and writing TTML (Timed Text Markup Language) / DFXP subtitles.
/// Paragraphs (<p>) map to dialogue lines; word-level <span begin=..> timing
/// maps to ASS \kf sweeping karaoke durations; <br/> becomes \N. Namespaced
/// documents (any prefix, or a default namespace) are handled by comparing
/// local names. Supports Apple Music metadata (ttm:agent speakers,
/// itunes:songPart sections, translations and transliterations).
/// @ingroup subtitle_io

#include "subtitle_format_ttml.h"

#include "ass_dialogue.h"
#include "ass_file.h"
#include "ass_karaoke.h"
#include "options.h"
#include "text_file_writer.h"

#include <libaegisub/ass/karaoke.h>
#include <libaegisub/ass/time.h>
#include <libaegisub/io.h>

#include <wx/xml/xml.h>

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <locale>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include <boost/algorithm/string/replace.hpp>
#include <boost/algorithm/string/trim.hpp>

namespace {
// Use the classic locale on every platform: strtod follows LC_NUMERIC,
// while TTML always uses '.' irrespective of the user's language settings.
bool ParseDouble(std::string_view str, double& out) {
	if (str.empty() || str.size() >= 64) return false;
	std::istringstream stream{std::string(str)};
	stream.imbue(std::locale::classic());
	stream >> std::noskipws >> out;
	return !stream.fail() && stream.eof() && std::isfinite(out) && out >= 0;
}

int64_t Milliseconds(double amount, double scale) {
	double ms = amount * scale;
	if (!std::isfinite(ms) || ms < 0 || ms > std::numeric_limits<int>::max()) return -1;
	return static_cast<int64_t>(std::llround(ms));
}

// Parse a TTML clock-time or offset-time value to milliseconds.
// Supports "HH:MM:SS.mmm", "MM:SS.mmm", "SS.mmm", "123ms", "4.5s", "2m", "1h".
int64_t ParseTTMLTime(std::string_view value) {
	// string_view has no erase(), so trim by moving the ends inward.
	while (!value.empty() && (value.front() == ' ' || value.front() == '\t' || value.front() == '\r' || value.front() == '\n'))
		value.remove_prefix(1);
	while (!value.empty() && (value.back() == ' ' || value.back() == '\t' || value.back() == '\r' || value.back() == '\n'))
		value.remove_suffix(1);
	if (value.empty()) return -1;

	// Offset time with a metric suffix.
	if (!value.empty() && !isdigit(static_cast<unsigned char>(value.back()))) {
		std::string_view suffix = value.substr(value.size() - 1);
		std::string_view num = value.substr(0, value.size() - 1);
		if (suffix == "s" && !num.empty() && num.back() == 'm') {
			// "ms"
			num = value.substr(0, value.size() - 2);
			suffix = "ms";
		}
		double amount = 0.0;
		if (!ParseDouble(num, amount))
			return -1;
		if (suffix == "ms") return Milliseconds(amount, 1);
		if (suffix == "s") return Milliseconds(amount, 1000);
		if (suffix == "m") return Milliseconds(amount, 60000);
		if (suffix == "h") return Milliseconds(amount, 3600000);
		return -1;
	}

	// Clock time with colons. Fraction is separated by '.' (or ',' per spec).
	size_t first_colon = value.find(':');
	if (first_colon == std::string::npos) {
		// Bare seconds like "12.5"
		double seconds = 0.0;
		if (!ParseDouble(value, seconds))
			return -1;
		return Milliseconds(seconds, 1000);
	}

	// Colon-separated clock time: only integral hour/minute components,
	// and a seconds component with an optional decimal fraction.
	size_t last_colon = value.find_last_of(':');
	std::string seconds_part(value.substr(last_colon + 1));
	std::replace(seconds_part.begin(), seconds_part.end(), ',', '.');
	double seconds = 0;
	if (!ParseDouble(seconds_part, seconds) || seconds >= 60) return -1;
	auto integer = [](std::string_view part, int64_t& out) {
		if (part.empty() || part.find_first_not_of("0123456789") != std::string_view::npos) return false;
		auto parsed = std::from_chars(part.data(), part.data() + part.size(), out);
		return parsed.ec == std::errc{} && parsed.ptr == part.data() + part.size();
	};
	int64_t hours = 0, minutes = 0;
	if (first_colon == last_colon) {
		if (!integer(value.substr(0, first_colon), minutes)) return -1;
	}
	else {
		if (!integer(value.substr(0, first_colon), hours)
			|| !integer(value.substr(first_colon + 1, last_colon - first_colon - 1), minutes)
			|| minutes >= 60) return -1;
	}
	return Milliseconds(static_cast<double>(hours) * 3600 + static_cast<double>(minutes) * 60 + seconds, 1000);
}

bool LooksLikeTTML(std::string_view prefix) {
	if (prefix.starts_with("\xEF\xBB\xBF"))
		prefix.remove_prefix(3);

	size_t pos = 0;
	while (pos < prefix.size()) {
		while (pos < prefix.size() && std::isspace(static_cast<unsigned char>(prefix[pos])))
			++pos;
		if (pos >= prefix.size() || prefix[pos] != '<')
			return false;

		if (prefix.substr(pos).starts_with("<?")) {
			auto end = prefix.find("?>", pos + 2);
			if (end == prefix.npos) return false;
			pos = end + 2;
			continue;
		}
		if (prefix.substr(pos).starts_with("<!--")) {
			auto end = prefix.find("-->", pos + 4);
			if (end == prefix.npos) return false;
			pos = end + 3;
			continue;
		}
		if (prefix.substr(pos).starts_with("<!")) {
			auto end = prefix.find('>', pos + 2);
			if (end == prefix.npos) return false;
			pos = end + 1;
			continue;
		}

		size_t name_start = pos + 1;
		size_t name_end = name_start;
		while (name_end < prefix.size() &&
			!std::isspace(static_cast<unsigned char>(prefix[name_end])) &&
			prefix[name_end] != '>' && prefix[name_end] != '/') {
			++name_end;
		}
		auto tag = prefix.substr(name_start, name_end - name_start);
		auto colon = tag.find(':');
		auto local = colon == tag.npos ? tag : tag.substr(colon + 1);
		return local == "tt";
	}
	return false;
}

// Local name of an XML node with any namespace prefix stripped.
std::string LocalName(wxXmlNode const* node) {
	std::string name = node->GetName().ToStdString(wxConvUTF8);
	auto colon = name.find(':');
	return colon == std::string::npos ? name : name.substr(colon + 1);
}

bool IsElement(wxXmlNode const* node, std::string_view local) {
	return LocalName(node) == local;
}

struct TtmlSegment {
	int64_t begin_ms = 0;
	int64_t end_ms = -1;  // -1 when the span carries no end attribute
	std::string text;
	bool bg = false;      // inside a ttm:role="x-bg" background-vocal wrapper
};

struct TtmlParagraph {
	int64_t begin_ms = 0;
	int64_t end_ms = 0;
	std::string karaoke_text; // ASS text with \k segments when timed spans exist
	bool has_karaoke = false;
	std::vector<TtmlSegment> segments;
	std::string actor;
	std::string effect;
	std::string song_part;
	std::string itunes_key;
};

struct TtmlAuxLine {
	std::string lang;
	std::string text;
	bool is_transliteration = false;
};

std::string GetLocalAttr(wxXmlNode const* node, std::string_view local_name) {
	for (auto attr = node->GetAttributes(); attr; attr = attr->GetNext()) {
		std::string name = attr->GetName().ToStdString(wxConvUTF8);
		auto pos = name.find(':');
		if (pos != std::string::npos) name = name.substr(pos + 1);
		if (name == local_name)
			return attr->GetValue().ToStdString(wxConvUTF8);
	}
	return {};
}

std::string FormatTtmlTime(int64_t ms) {
	if (ms < 0) ms = 0;
	int64_t frac = ms % 1000;
	int64_t total_sec = ms / 1000;
	int64_t sec = total_sec % 60;
	int64_t total_min = total_sec / 60;
	int64_t min = total_min % 60;
	int64_t hrs = total_min / 60;
	char buf[32];
	std::snprintf(buf, sizeof(buf), "%02lld:%02lld:%02lld.%03lld",
		static_cast<long long>(hrs),
		static_cast<long long>(min),
		static_cast<long long>(sec),
		static_cast<long long>(frac));
	return buf;
}

std::string XmlEscape(std::string_view text) {
	std::string out;
	out.reserve(text.size() + 16);
	for (char ch : text) {
		switch (ch) {
			case '&': out += "&amp;"; break;
			case '<': out += "&lt;"; break;
			case '>': out += "&gt;"; break;
			case '"': out += "&quot;"; break;
			case '\'': out += "&apos;"; break;
			default: out += ch; break;
		}
	}
	return out;
}

std::string SanitizeXmlId(std::string const& raw) {
	std::string out;
	out.reserve(raw.size() + 2);
	for (unsigned char ch : raw) {
		if (std::isalnum(ch) || ch == '_' || ch == '-' || ch == '.')
			out.push_back(static_cast<char>(ch));
		else
			out.push_back('_');
	}
	if (out.empty() || (!std::isalpha(static_cast<unsigned char>(out.front())) && out.front() != '_'))
		out.insert(out.begin(), 'v');
	return out;
}

bool HasTtmlKaraokeTag(std::string const& raw_text) {
	return raw_text.find("\\k") != std::string::npos
		|| raw_text.find("\\K") != std::string::npos;
}

std::string EscapeAndBreakXml(std::string text) {
	boost::replace_all(text, "\\h", " ");
	boost::replace_all(text, "\\n", "\\N");
	std::string out;
	size_t pos = 0;
	while (pos <= text.size()) {
		size_t br = text.find("\\N", pos);
		if (br == std::string::npos) {
			out += XmlEscape(std::string_view(text).substr(pos));
			break;
		}
		out += XmlEscape(std::string_view(text).substr(pos, br - pos));
		out += "<br/>";
		pos = br + 2;
	}
	return out;
}

std::string BuildEffectLabel(std::string const& song_part, std::string const& role_tag) {
	std::string out;
	if (!song_part.empty())
		out = "songPart:" + song_part;
	if (!role_tag.empty()) {
		if (!out.empty()) out += ";";
		out += role_tag;
	}
	return out;
}

// Determine (begin, end) for a paragraph from begin/end/dur attributes.
bool ParseParagraphTimes(wxXmlNode const* p, int64_t& begin_ms, int64_t& end_ms) {
	std::string begin_str, end_str, dur_str;
	for (auto attr = p->GetAttributes(); attr; attr = attr->GetNext()) {
		std::string name = attr->GetName().ToStdString(wxConvUTF8);
		auto pos = name.find(':');
		if (pos != std::string::npos) name = name.substr(pos + 1);
		if (name == "begin") begin_str = attr->GetValue().ToStdString(wxConvUTF8);
		else if (name == "end") end_str = attr->GetValue().ToStdString(wxConvUTF8);
		else if (name == "dur") dur_str = attr->GetValue().ToStdString(wxConvUTF8);
	}

	begin_ms = ParseTTMLTime(begin_str);
	if (begin_ms < 0) return false;

	if (!end_str.empty()) {
		end_ms = ParseTTMLTime(end_str);
		if (end_ms < 0) return false;
	}
	else if (!dur_str.empty()) {
		int64_t dur = ParseTTMLTime(dur_str);
		if (dur < 0 || dur > std::numeric_limits<int>::max() - begin_ms) return false;
		end_ms = begin_ms + dur;
	}
	else {
		end_ms = begin_ms;
	}

	if (end_ms < begin_ms) end_ms = begin_ms;
	return true;
}

std::string NormalizeXmlText(wxXmlNode const* node, wxXmlNode const* prev = nullptr) {
	std::string raw = node->GetContent().ToStdString(wxConvUTF8);
	bool has_newline = false;
	bool all_ws = true;
	for (char ch : raw) {
		if (ch == '\r' || ch == '\n')
			has_newline = true;
		if (ch != ' ' && ch != '\t' && ch != '\r' && ch != '\n')
			all_ws = false;
	}
	if (!has_newline)
		return raw;
	if (all_ws) {
		auto next = node->GetNext();
		if (!prev || !next
			|| (prev->GetType() == wxXML_ELEMENT_NODE && IsElement(prev, "br"))
			|| (next->GetType() == wxXML_ELEMENT_NODE && IsElement(next, "br")))
			return {};
		return " ";
	}
	std::string out;
	out.reserve(raw.size());
	bool in_ws = false;
	for (unsigned char ch : raw) {
		if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n') {
			if (!in_ws) {
				out.push_back(' ');
				in_ws = true;
			}
		}
		else {
			out.push_back(static_cast<char>(ch));
			in_ws = false;
		}
	}
	return out;
}

bool HasTimedChildSpan(wxXmlNode const* node) {
	for (auto child = node->GetChildren(); child; child = child->GetNext()) {
		if (child->GetType() != wxXML_ELEMENT_NODE) continue;
		if (IsElement(child, "span")) {
			for (auto attr = child->GetAttributes(); attr; attr = attr->GetNext()) {
				std::string name = attr->GetName().ToStdString(wxConvUTF8);
				auto pos = name.find(':');
				if (pos != std::string::npos) name = name.substr(pos + 1);
				if (name == "begin" && ParseTTMLTime(attr->GetValue().ToStdString(wxConvUTF8)) >= 0)
					return true;
			}
		}
		if (HasTimedChildSpan(child))
			return true;
	}
	return false;
}

// Walk a paragraph's children, accumulating plain text and <span>-scoped
// karaoke segments. Runs of text between spans attach to the most recent
// span (or the paragraph preamble when no span has been seen yet).
// Collect all visible text under a node in document order, turning <br/>
// into \N and flattening nested elements (spans inside spans).
std::string CollectVisibleText(wxXmlNode const* node) {
	std::string out;
	wxXmlNode const* prev = nullptr;
	for (auto child = node->GetChildren(); child; prev = child, child = child->GetNext()) {
		switch (child->GetType()) {
			case wxXML_TEXT_NODE:
			case wxXML_CDATA_SECTION_NODE:
				out += NormalizeXmlText(child, prev);
				break;
			case wxXML_ELEMENT_NODE:
				if (IsElement(child, "br"))
					out += "\\N";
				else
					out += CollectVisibleText(child);
				break;
			default:
				break;
		}
	}
	return out;
}

struct ParagraphBuilder {
	std::string pending_bg_prefix;
	std::string pending_lead_prefix;

	void BuildParagraphText(wxXmlNode *p,
		std::string& plain, bool& has_karaoke,
		std::vector<TtmlSegment>& segments, bool bg_voice = false) {
		auto append_text = [&](std::string const& text, bool is_bg) {
			if (text.empty()) return;
			if (has_karaoke && !segments.empty() && segments.back().bg == is_bg)
				segments.back().text += text;
			else if (is_bg)
				pending_bg_prefix += text;
			else if (!has_karaoke)
				plain += text;
			else
				pending_lead_prefix += text;
		};

		wxXmlNode const* prev = nullptr;
		for (auto node = p->GetChildren(); node; prev = node, node = node->GetNext()) {
			switch (node->GetType()) {
				case wxXML_TEXT_NODE:
				case wxXML_CDATA_SECTION_NODE:
					append_text(NormalizeXmlText(node, prev), bg_voice);
					break;
				case wxXML_ELEMENT_NODE: {
					if (IsElement(node, "br")) {
						append_text("\\N", bg_voice);
						break;
					}
					if (IsElement(node, "span")) {
						std::string begin_attr, end_attr, dur_attr;
						bool role_bg = false;
						for (auto attr = node->GetAttributes(); attr; attr = attr->GetNext()) {
							std::string name = attr->GetName().ToStdString(wxConvUTF8);
							auto pos = name.find(':');
							if (pos != std::string::npos) name = name.substr(pos + 1);
							if (name == "begin") begin_attr = attr->GetValue().ToStdString(wxConvUTF8);
							else if (name == "end") end_attr = attr->GetValue().ToStdString(wxConvUTF8);
							else if (name == "dur") dur_attr = attr->GetValue().ToStdString(wxConvUTF8);
							else if (name == "role") {
								// Apple Music marks background vocals with
								// ttm:role="x-bg"; they sing alongside the lead.
								std::string role = attr->GetValue().ToStdString(wxConvUTF8);
								if (role.rfind("x-bg", 0) == 0) role_bg = true;
							}
						}
						bool voice_bg = bg_voice || role_bg;

						// Collect this span's own visible text. Nested spans are
						// flattened in document order — an untimed wrapper span or
						// a timed wrapper containing timed child spans (e.g.
						// ttm:role="x-bg" wrapping word spans in Apple Music TTML)
						// recurses into its children rather than flattening them.
						std::string span_text = CollectVisibleText(node);
						int64_t span_begin = ParseTTMLTime(begin_attr);
						int64_t span_end = end_attr.empty() ? -1 : ParseTTMLTime(end_attr);
						if (span_end < 0 && !dur_attr.empty() && span_begin >= 0) {
							int64_t span_dur = ParseTTMLTime(dur_attr);
							if (span_dur >= 0 && span_dur <= std::numeric_limits<int>::max() - span_begin)
								span_end = span_begin + span_dur;
						}
						if (span_begin >= 0 && !span_text.empty() && !HasTimedChildSpan(node)) {
							has_karaoke = true;
							std::string& prefix = voice_bg ? pending_bg_prefix : pending_lead_prefix;
							if (!prefix.empty()) {
								span_text = prefix + span_text;
								prefix.clear();
							}
							segments.push_back({span_begin, span_end, span_text, voice_bg});
						}
						else if (!span_text.empty()) {
							// Untimed or wrapper span: recurse so timed children
							// still get their own segments with the x-bg voice flag.
							BuildParagraphText(node, plain, has_karaoke, segments, voice_bg);
						}
						break;
					}
					// Other elements: recurse so metadata wrappers never eat text.
					BuildParagraphText(node, plain, has_karaoke, segments, bg_voice);
					break;
				}
				default:
					break;
			}
		}
	}

	void FlushTrailing(std::string& plain, std::vector<TtmlSegment>& segments) {
		auto flush_one = [&](std::string& pending, bool is_bg) {
			if (pending.empty()) return;
			for (auto it = segments.rbegin(); it != segments.rend(); ++it) {
				if (it->bg == is_bg) {
					it->text += pending;
					pending.clear();
					return;
				}
			}
			if (!is_bg)
				plain += pending;
			pending.clear();
		};
		flush_one(pending_bg_prefix, true);
		flush_one(pending_lead_prefix, false);
	}
};

void BuildParagraphText(wxXmlNode *p,
	std::string& plain, bool& has_karaoke,
	std::vector<TtmlSegment>& segments, bool bg_voice = false) {
	ParagraphBuilder builder;
	builder.BuildParagraphText(p, plain, has_karaoke, segments, bg_voice);
	builder.FlushTrailing(plain, segments);
}
}

TTMLSubtitleFormat::TTMLSubtitleFormat()
: SubtitleFormat("TTML Timed Text")
{
}

std::vector<std::string> TTMLSubtitleFormat::GetReadWildcards() const {
	return {"ttml", "dfxp", "xml"};
}

std::vector<std::string> TTMLSubtitleFormat::GetWriteWildcards() const {
	return {"ttml", "dfxp"};
}

bool TTMLSubtitleFormat::CanReadFile(agi::fs::path const& filename, const char *) const {
	if (agi::fs::HasExtension(filename, "ttml") || agi::fs::HasExtension(filename, "dfxp"))
		return true;
	if (!agi::fs::HasExtension(filename, "xml"))
		return false;

	try {
		auto stream = agi::io::Open(filename);
		std::string buf(4096, '\0');
		stream->read(buf.data(), static_cast<std::streamsize>(buf.size()));
		buf.resize(static_cast<size_t>(stream->gcount()));
		return LooksLikeTTML(buf);
	}
	catch (...) {
		return false;
	}
}

void TTMLSubtitleFormat::ReadFile(AssFile *target, agi::fs::path const& filename, agi::vfr::Framerate const&, const char *) const {
	target->LoadDefault(false, OPT_GET("Subtitle Format/TTXT/Default Style Catalog")->GetString());

	wxXmlDocument doc;
	if (!doc.Load(wxString::FromUTF8(filename.string()), "UTF-8", wxXMLDOC_KEEP_WHITESPACE_NODES))
		throw SubtitleFormatParseError("Failed loading TTML XML file.");
	if (!doc.GetRoot() || !IsElement(doc.GetRoot(), "tt"))
		throw SubtitleFormatParseError("Invalid TTML file: root element is not <tt>.");

	// Extract <head>/<metadata>: speaker agents (ttm:agent) and Apple Music
	// <iTunesMetadata> translations/transliterations keyed by itunes:key.
	std::map<std::string, std::string> agent_names;
	std::map<std::string, std::vector<TtmlAuxLine>> aux_by_key;
	{
		std::vector<wxXmlNode*> meta_stack{doc.GetRoot()};
		while (!meta_stack.empty()) {
			wxXmlNode *cur = meta_stack.back();
			meta_stack.pop_back();
			if (cur->GetType() != wxXML_ELEMENT_NODE) continue;

			if (IsElement(cur, "agent")) {
				std::string id = GetLocalAttr(cur, "id");
				if (!id.empty()) {
					std::string display = id;
					for (auto ch = cur->GetChildren(); ch; ch = ch->GetNext()) {
						if (ch->GetType() == wxXML_ELEMENT_NODE && IsElement(ch, "name")) {
							std::string nm = CollectVisibleText(ch);
							boost::trim(nm);
							if (!nm.empty()) {
								display = nm;
								break;
							}
						}
					}
					agent_names[id] = display;
				}
				continue;
			}
			if (IsElement(cur, "translation") || IsElement(cur, "transliteration")) {
				bool is_translit = IsElement(cur, "transliteration");
				std::string lang = GetLocalAttr(cur, "lang");
				for (auto ch = cur->GetChildren(); ch; ch = ch->GetNext()) {
					if (ch->GetType() != wxXML_ELEMENT_NODE || !IsElement(ch, "text")) continue;
					std::string key = GetLocalAttr(ch, "for");
					std::string txt = CollectVisibleText(ch);
					boost::trim(txt);
					if (!key.empty() && !txt.empty())
						aux_by_key[key].push_back({lang, std::move(txt), is_translit});
				}
				continue;
			}
			if (IsElement(cur, "body")) continue;

			std::vector<wxXmlNode*> children;
			for (auto child = cur->GetChildren(); child; child = child->GetNext())
				children.push_back(child);
			meta_stack.insert(meta_stack.end(), children.rbegin(), children.rend());
		}
	}

	std::vector<TtmlParagraph> paragraphs;

	// Depth-first search for <p> elements anywhere below the root (they live
	// under body/div in valid TTML, but real-world files vary).
	struct WalkItem {
		wxXmlNode *node;
		std::string song_part;
	};
	for (auto node = doc.GetRoot(); node; node = node->GetNext()) {
		if (node->GetType() != wxXML_ELEMENT_NODE) continue;

		// Iterative traversal from this top-level node.
		std::vector<WalkItem> stack{{node, {}}};
		while (!stack.empty()) {
			WalkItem item = std::move(stack.back());
			stack.pop_back();
			wxXmlNode *cur = item.node;
			if (cur->GetType() != wxXML_ELEMENT_NODE) continue;
			if (IsElement(cur, "head") || IsElement(cur, "metadata")) continue;

			std::string cur_part = item.song_part;
			if (IsElement(cur, "div")) {
				std::string sp = GetLocalAttr(cur, "songPart");
				if (!sp.empty()) cur_part = sp;
			}

			if (IsElement(cur, "p")) {
				TtmlParagraph para;
				para.song_part = cur_part;
				para.itunes_key = GetLocalAttr(cur, "key");
				std::string agent_id = GetLocalAttr(cur, "agent");
				if (!agent_id.empty()) {
					auto it = agent_names.find(agent_id);
					para.actor = it != agent_names.end() ? it->second : agent_id;
				}
				para.effect = BuildEffectLabel(para.song_part, "");

				bool paragraph_timed = ParseParagraphTimes(cur, para.begin_ms, para.end_ms);
				if (!paragraph_timed) {
					bool has_begin = false;
					for (auto attr = cur->GetAttributes(); attr; attr = attr->GetNext()) {
						auto attr_name = attr->GetName().ToStdString(wxConvUTF8);
						if (attr_name == "begin" || attr_name.ends_with(":begin")) has_begin = true;
					}
					if (has_begin) continue;
					// Apple Music exports songs without any timing at all
					// (itunes:timing="None"): every <p> is bare text. Import
					// them like the plain-text reader does — one untimed row
					// per paragraph — instead of failing the whole file.
					para.begin_ms = 0;
					para.end_ms = 0;
				}

				std::string plain;
				BuildParagraphText(cur, plain, para.has_karaoke, para.segments);

				auto append_aux_rows = [&](TtmlParagraph const& base_para) {
					if (base_para.itunes_key.empty()) return;
					auto aux_it = aux_by_key.find(base_para.itunes_key);
					if (aux_it == aux_by_key.end()) return;
					for (auto const& aux : aux_it->second) {
						TtmlParagraph aux_para;
						aux_para.begin_ms = base_para.begin_ms;
						aux_para.end_ms = base_para.end_ms;
						aux_para.karaoke_text = aux.text;
						std::string role = aux.is_transliteration ? "transliteration" : "translation";
						aux_para.actor = aux.lang.empty() ? role : (role + ":" + aux.lang);
						aux_para.effect = BuildEffectLabel(base_para.song_part, role);
						paragraphs.push_back(std::move(aux_para));
					}
				};

				boost::trim_left(plain);
				if (para.has_karaoke) {
					std::stable_sort(para.segments.begin(), para.segments.end(),
						[](TtmlSegment const& a, TtmlSegment const& b) { return a.begin_ms < b.begin_ms; });
					if (para.end_ms <= para.begin_ms) {
						// Untimed <p> whose word spans still carry timing:
						// derive the row's bounds from the spans themselves.
						if (!paragraph_timed) para.begin_ms = para.segments.front().begin_ms;
						para.end_ms = 0;
						for (auto const& seg : para.segments)
							para.end_ms = std::max(para.end_ms,
								seg.end_ms > seg.begin_ms ? seg.end_ms : std::min<int64_t>(seg.begin_ms + 500, std::numeric_limits<int>::max()));
						para.end_ms = std::max(para.end_ms, para.begin_ms);
					}
					auto karaoke_cs = [](int64_t ms) { return static_cast<int>((ms + 5) / 10); };
					// Word spans that carry their own end keep it (Apple Music
					// data does), so held notes keep their real length; others
					// run to the next word or the line end.
					auto build_karaoke = [&](std::vector<TtmlSegment> const& segs, int64_t line_begin, int64_t line_end) {
						std::string out;
						int64_t elapsed_cs = 0;
						for (size_t s = 0; s < segs.size(); ++s) {
							int64_t seg_begin = std::clamp(segs[s].begin_ms, line_begin, line_end);
							int64_t begin_cs = karaoke_cs(seg_begin - line_begin);
							if (begin_cs > elapsed_cs) {
								out += "{\\k" + std::to_string(begin_cs - elapsed_cs) + "}";
								elapsed_cs = begin_cs;
							}
							int64_t seg_end = segs[s].end_ms > segs[s].begin_ms ? segs[s].end_ms : line_end;
							if (s + 1 < segs.size()) seg_end = std::min(seg_end, segs[s + 1].begin_ms);
							int64_t end_cs = karaoke_cs(std::clamp(seg_end, seg_begin, line_end) - line_begin);
							int64_t dur_cs = std::max<int64_t>(end_cs - elapsed_cs, 0);
							out += "{\\kf" + std::to_string(dur_cs) + "}" + segs[s].text;
							elapsed_cs += dur_cs;
						}
						return out;
					};

					// Background vocals (x-bg) that enter while the lead voice
					// is still singing cannot share one gapless \kf chain —
					// sorting by begin scrambles the word order and the lead's
					// held notes get truncated at the harmony's first word.
					// Split them into their own dialogue row with their real
					// timings; ASS stacks simultaneous rows by itself.
					std::vector<TtmlSegment> lead_segs, bg_segs;
					for (auto const& seg : para.segments)
						(seg.bg ? bg_segs : lead_segs).push_back(seg);

					int64_t lead_last_end = 0;
					for (size_t i = 0; i < lead_segs.size(); ++i) {
						int64_t seg_end = lead_segs[i].end_ms > lead_segs[i].begin_ms
							? lead_segs[i].end_ms
							: (i + 1 < lead_segs.size() ? lead_segs[i + 1].begin_ms : para.end_ms);
						lead_last_end = std::max(lead_last_end, std::max(lead_segs[i].begin_ms, seg_end));
					}

					if (!bg_segs.empty() && !lead_segs.empty()
						&& bg_segs.front().begin_ms < lead_last_end) {
						TtmlParagraph harmony;
						harmony.begin_ms = std::max<int64_t>(para.begin_ms, bg_segs.front().begin_ms);
						bool bg_all_have_end = std::all_of(bg_segs.begin(), bg_segs.end(),
							[](TtmlSegment const& s) { return s.end_ms > s.begin_ms; });
						int64_t bg_max_end = 0;
						for (auto const& seg : bg_segs)
							bg_max_end = std::max(bg_max_end, seg.end_ms);
						harmony.end_ms = bg_all_have_end
							? std::max(bg_max_end, harmony.begin_ms)
							: std::max(para.end_ms, harmony.begin_ms);
						harmony.karaoke_text = build_karaoke(bg_segs, harmony.begin_ms, harmony.end_ms);
						harmony.actor = para.actor;
						harmony.song_part = para.song_part;
						harmony.effect = BuildEffectLabel(para.song_part, "x-bg");
						boost::trim(harmony.karaoke_text);
						para.karaoke_text = plain + build_karaoke(lead_segs, para.begin_ms, para.end_ms);
						boost::trim(para.karaoke_text);

						if (!harmony.karaoke_text.empty() && !para.karaoke_text.empty()) {
							TtmlParagraph lead_copy = para;
							paragraphs.push_back(std::move(para));
							append_aux_rows(lead_copy);
							paragraphs.push_back(std::move(harmony));
							continue;
						}
					}
					if (!bg_segs.empty() && lead_segs.empty())
						para.effect = BuildEffectLabel(para.song_part, "x-bg");
					para.karaoke_text = plain + build_karaoke(para.segments, para.begin_ms, para.end_ms);
				}
				else {
					para.karaoke_text = plain;
				}

				boost::trim(para.karaoke_text);
				if (para.karaoke_text.empty()) continue;
				TtmlParagraph lead_copy = para;
				paragraphs.push_back(std::move(para));
				append_aux_rows(lead_copy);
				continue; // do not recurse into a <p>
			}

			// A LIFO stack must push siblings in reverse to visit them in
			// document order, especially for untimed/equal-time paragraphs.
			std::vector<wxXmlNode*> children;
			for (auto child = cur->GetChildren(); child; child = child->GetNext())
				children.push_back(child);
			for (auto it = children.rbegin(); it != children.rend(); ++it)
				stack.push_back({*it, cur_part});
		}
	}

	if (paragraphs.empty())
		throw SubtitleFormatParseError("No <p> paragraphs found in TTML file.");

	std::stable_sort(paragraphs.begin(), paragraphs.end(),
		[](TtmlParagraph const& a, TtmlParagraph const& b) { return a.begin_ms < b.begin_ms; });

	for (auto const& para : paragraphs) {
		// The events list uses an auto-unlink intrusive hook and owns its
		// nodes via delete-on-dispose, so entries must be raw new'd like
		// every other reader does; a smart pointer would unlink and free
		// each row the moment it goes out of scope.
		auto diag = new AssDialogue;
		diag->Start = agi::Time(std::max<int64_t>(para.begin_ms, 0));
		diag->End = agi::Time(std::max(para.end_ms, para.begin_ms));
		diag->Text = para.karaoke_text;
		if (!para.actor.empty())
			diag->Actor = para.actor;
		if (!para.effect.empty())
			diag->Effect = para.effect;
		target->Events.push_back(*diag);
	}
}

void TTMLSubtitleFormat::WriteFile(const AssFile *src, agi::fs::path const& filename, agi::vfr::Framerate const&, const char *) const {
	TextFileWriter file(filename, "UTF-8");

	std::vector<const AssDialogue*> rows;
	bool any_karaoke = false;
	std::map<std::string, std::string> actor_to_id;
	std::vector<std::pair<std::string, std::string>> agents;

	for (auto const& line : src->Events) {
		if (line.Comment) continue;
		rows.push_back(&line);
		if (!any_karaoke && HasTtmlKaraokeTag(line.Text.get())) {
			auto syls = ParseKaraokeSyllables(&line);
			if (syls.size() > 1 || (!syls.empty() && syls.front().duration > 0))
				any_karaoke = true;
		}
		std::string actor = line.Actor.get();
		boost::trim(actor);
		if (!actor.empty() && actor_to_id.find(actor) == actor_to_id.end()) {
			std::string id = SanitizeXmlId(actor);
			// Ensure uniqueness after sanitization
			std::string unique_id = id;
			int suffix = 2;
			while (std::any_of(agents.begin(), agents.end(), [&](auto const& p) { return p.first == unique_id; }))
				unique_id = id + "_" + std::to_string(suffix++);
			actor_to_id[actor] = unique_id;
			agents.emplace_back(unique_id, actor);
		}
	}

	std::stable_sort(rows.begin(), rows.end(), [](const AssDialogue *a, const AssDialogue *b) {
		return a->Start < b->Start;
	});

	file.WriteLineToFile("<?xml version=\"1.0\" encoding=\"UTF-8\"?>");
	file.WriteLineToFile(
		std::string("<tt xmlns=\"http://www.w3.org/ns/ttml\" ")
		+ "xmlns:ttm=\"http://www.w3.org/ns/ttml#metadata\" "
		+ "xmlns:itunes=\"http://music.apple.com/lyric-ttml-internal\" "
		+ "itunes:timing=\"" + (any_karaoke ? "Word" : "Line") + "\">");

	auto title = src->GetScriptInfo("Title");
	if (!agents.empty() || (!title.empty() && title != "Default Aegisub file")) {
		file.WriteLineToFile("  <head>");
		file.WriteLineToFile("    <metadata>");
		if (!title.empty() && title != "Default Aegisub file")
			file.WriteLineToFile("      <ttm:title>" + XmlEscape(title) + "</ttm:title>");
		for (auto const& [id, name] : agents) {
			file.WriteLineToFile("      <ttm:agent type=\"person\" xml:id=\"" + XmlEscape(id) + "\"><ttm:name type=\"full\">" + XmlEscape(name) + "</ttm:name></ttm:agent>");
		}
		file.WriteLineToFile("    </metadata>");
		file.WriteLineToFile("  </head>");
	}

	file.WriteLineToFile("  <body>");
	file.WriteLineToFile("    <div>");

	int line_idx = 0;
	for (auto const* line : rows) {
		++line_idx;
		int64_t start_ms = line->Start;
		int64_t end_ms = std::max<int64_t>(line->End, start_ms);
		std::string actor = line->Actor.get();
		boost::trim(actor);
		std::string effect = line->Effect.get();
		bool is_bg = effect.find("x-bg") != std::string::npos;

		std::string attrs = "begin=\"" + FormatTtmlTime(start_ms)
			+ "\" end=\"" + FormatTtmlTime(end_ms)
			+ "\" itunes:key=\"L" + std::to_string(line_idx) + "\"";
		if (!actor.empty()) {
			auto it = actor_to_id.find(actor);
			if (it != actor_to_id.end())
				attrs += " ttm:agent=\"" + XmlEscape(it->second) + "\"";
		}

		std::string inner;
		bool wrote_karaoke = false;
		if (HasTtmlKaraokeTag(line->Text.get())) {
			auto syls = ParseKaraokeSyllables(line);
			std::string spans;
			bool any_text = false;
			for (auto const& syl : syls) {
				if (syl.text.empty()) continue;
				any_text = true;
				int64_t s_begin = std::max<int64_t>(syl.start_time, start_ms);
				int64_t s_end = std::max<int64_t>(s_begin, static_cast<int64_t>(syl.start_time) + syl.duration);
				if (end_ms > start_ms && s_end > end_ms) s_end = end_ms;
				spans += "<span begin=\"" + FormatTtmlTime(s_begin)
					+ "\" end=\"" + FormatTtmlTime(s_end) + "\">"
					+ EscapeAndBreakXml(syl.text) + "</span>";
			}
			if (any_text) {
				inner = std::move(spans);
				wrote_karaoke = true;
			}
		}

		if (!wrote_karaoke) {
			std::string stripped = line->GetStrippedText();
			boost::trim(stripped);
			if (stripped.empty()) continue;
			inner = EscapeAndBreakXml(stripped);
		}

		if (is_bg)
			inner = "<span ttm:role=\"x-bg\">" + inner + "</span>";

		file.WriteLineToFile("      <p " + attrs + ">" + inner + "</p>");
	}

	file.WriteLineToFile("    </div>");
	file.WriteLineToFile("  </body>");
	file.WriteLineToFile("</tt>");
}
