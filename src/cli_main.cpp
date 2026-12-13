// Copyright (c) 2026
//
// Permission to use, copy, modify, and distribute this software for any
// purpose with or without fee is hereby granted, provided that the above
// copyright notice and this permission notice appear in all copies.

/// @file cli_main.cpp
/// @brief Native zero-dependency CLI & MCP (Model Context Protocol stdio) binary for Aegisub.
/// Supports:
///  1. Live GUI control over Aegisub's loopback HTTP bridge (127.0.0.1 + per-session Bearer token)
///  2. Standard MCP JSON-RPC 2.0 stdio server (`aegisub-cli mcp`) for Antigravity/Claude/Codex/Cursor
///  3. Offline headless subtitle inspection, QA, and conversion (.ass / .srt / .lrc / .ttml)

#include <libaegisub/cajun/elements.h>
#include <libaegisub/cajun/reader.h>
#include <libaegisub/cajun/visitor.h>
#include <libaegisub/cajun/writer.h>

#include <boost/algorithm/string/case_conv.hpp>
#include <boost/algorithm/string/replace.hpp>
#include <boost/algorithm/string/trim.hpp>
#include <boost/asio.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#endif

namespace {

namespace asio = boost::asio;
namespace beast = boost::beast;
namespace http = beast::http;
namespace fs = std::filesystem;
using tcp = asio::ip::tcp;

std::string serialize_json_compact(json::UnknownElement const& el) {
	// cajun Writer pretty-prints with newlines; for MCP stdio JSON-RPC (NDJSON)
	// we MUST emit single-line JSON! Write a compact deterministic serializer.
	struct CompactWriter {
		std::string out;

		void write_str(std::string const& s) {
			out.push_back('"');
			for (unsigned char c : s) {
				switch (c) {
					case '\\': out += "\\\\"; break;
					case '"': out += "\\\""; break;
					case '\n': out += "\\n"; break;
					case '\r': out += "\\r"; break;
					case '\t': out += "\\t"; break;
					case '\b': out += "\\b"; break;
					case '\f': out += "\\f"; break;
					default:
						if (c < 0x20) {
							char buf[7];
							std::snprintf(buf, sizeof buf, "\\u%04x", c);
							out += buf;
						}
						else {
							out.push_back(static_cast<char>(c));
						}
				}
			}
			out.push_back('"');
		}

		void write(json::UnknownElement const& e) {
			struct Visitor : public json::ConstVisitor {
				CompactWriter& w;
				explicit Visitor(CompactWriter& w) : w(w) {}
				void Visit(json::Array const& arr) override {
					w.write_array(arr);
				}
				void Visit(json::Object const& obj) override {
					w.write_object(obj);
				}
				void Visit(int64_t v) override {
					w.out += std::to_string(v);
				}
				void Visit(double v) override {
					std::ostringstream oss;
					oss.imbue(std::locale::classic());
					oss << v;
					w.out += oss.str();
				}
				void Visit(json::String const& s) override {
					w.write_str(s);
				}
				void Visit(bool b) override {
					w.out += b ? "true" : "false";
				}
				void Visit(json::Null const&) override {
					w.out += "null";
				}
			} vis(*this);
			e.Accept(vis);
		}
		void write_array(json::Array const& arr) {
			out.push_back('[');
			for (size_t i = 0; i < arr.size(); ++i) {
				if (i > 0) out.push_back(',');
				write(arr[i]);
			}
			out.push_back(']');
		}
		void write_object(json::Object const& obj) {
			out.push_back('{');
			bool first = true;
			for (auto const& [k, v] : obj) {
				if (!first) out.push_back(',');
				first = false;
				write_str(k);
				out.push_back(':');
				write(v);
			}
			out.push_back('}');
		}
	};
	CompactWriter w;
	w.write(el);
	return w.out;
}

std::string serialize_json_compact(json::Object const& obj) {
	std::ostringstream oss;
	agi::JsonWriter::Write(obj, oss);
	std::istringstream iss(oss.str());
	json::UnknownElement tmp;
	json::Reader::Read(tmp, iss);
	return serialize_json_compact(tmp);
}

std::string serialize_json_pretty(json::Object const& obj) {
	std::ostringstream oss;
	agi::JsonWriter::Write(obj, oss);
	return oss.str();
}

std::string json_get_string(json::Object const& o, std::string const& k, std::string const& def = {}) {
	auto it = o.find(k);
	if (it == o.end()) return def;
	try { return static_cast<json::String const&>(it->second); } catch (...) { return def; }
}

int64_t json_get_int(json::Object const& o, std::string const& k, int64_t def = 0) {
	auto it = o.find(k);
	if (it == o.end()) return def;
	try { return static_cast<json::Integer const&>(it->second); } catch (...) {}
	try { return static_cast<int64_t>(static_cast<json::Double const&>(it->second)); } catch (...) {}
	return def;
}

std::string getenv_str(char const* name) {
#ifdef _WIN32
	char *buf = nullptr;
	size_t len = 0;
	if (_dupenv_s(&buf, &len, name) == 0 && buf) {
		std::string v(buf);
		std::free(buf);
		return v;
	}
	return {};
#else
	const char *v = std::getenv(name);
	return v ? std::string(v) : std::string();
#endif
}

struct BridgeConfig {
	std::string host = "127.0.0.1";
	uint16_t port = 0;
	std::string token;
};

std::vector<fs::path> candidate_discovery_paths() {
	std::vector<fs::path> paths;
	if (auto env = getenv_str("AEGISUB_CONTROL_FILE"); !env.empty())
		paths.emplace_back(env);
#ifdef _WIN32
	if (auto appdata = getenv_str("APPDATA"); !appdata.empty())
		paths.push_back(fs::path(appdata) / "Aegisub" / "control_bridge.json");
#elif defined(__APPLE__)
	if (auto home = getenv_str("HOME"); !home.empty())
		paths.push_back(fs::path(home) / "Library" / "Application Support" / "Aegisub" / "control_bridge.json");
#else
	if (auto xdg = getenv_str("XDG_CONFIG_HOME"); !xdg.empty())
		paths.push_back(fs::path(xdg) / "aegisub" / "control_bridge.json");
	if (auto home = getenv_str("HOME"); !home.empty()) {
		paths.push_back(fs::path(home) / ".aegisub" / "control_bridge.json");
		paths.push_back(fs::path(home) / ".config" / "aegisub" / "control_bridge.json");
	}
#endif
	return paths;
}

bool parse_url_host_port(std::string const& url, std::string& host, uint16_t& port) {
	std::string s = url;
	if (s.rfind("http://", 0) == 0) s.erase(0, 7);
	auto slash = s.find('/');
	if (slash != std::string::npos) s.erase(slash);
	auto colon = s.rfind(':');
	if (colon == std::string::npos) {
		host = s;
		port = 80;
		return !host.empty();
	}
	host = s.substr(0, colon);
	int p = 0;
	try { p = std::stoi(s.substr(colon + 1)); } catch (...) { return false; }
	if (p <= 0 || p > 65535) return false;
	port = static_cast<uint16_t>(p);
	return !host.empty();
}

bool load_bridge_config(BridgeConfig& cfg, std::string const& override_url, std::string const& override_token, std::string& err) {
	if (!override_url.empty()) {
		if (!parse_url_host_port(override_url, cfg.host, cfg.port)) {
			err = "Invalid --url: " + override_url;
			return false;
		}
		cfg.token = override_token.empty() ? getenv_str("AEGISUB_CONTROL_TOKEN") : override_token;
		return true;
	}
	if (auto env_url = getenv_str("AEGISUB_CONTROL_URL"); !env_url.empty()) {
		if (parse_url_host_port(env_url, cfg.host, cfg.port)) {
			cfg.token = override_token.empty() ? getenv_str("AEGISUB_CONTROL_TOKEN") : override_token;
			return true;
		}
	}

	for (auto const& p : candidate_discovery_paths()) {
		std::error_code ec;
		if (!fs::exists(p, ec)) continue;
		std::ifstream ifs(p, std::ios::binary);
		if (!ifs) continue;
		try {
			json::UnknownElement root;
			json::Reader::Read(root, ifs);
			auto const& o = static_cast<json::Object const&>(root);
			cfg.host = json_get_string(o, "host", "127.0.0.1");
			cfg.port = static_cast<uint16_t>(json_get_int(o, "port", 0));
			cfg.token = override_token.empty() ? json_get_string(o, "token") : override_token;
			if (cfg.port > 0) return true;
		} catch (...) {}
	}
	err = "Aegisub local control bridge not found. Make sure Aegisub is running with 'Tools -> Local Control Bridge (CLI / MCP)' enabled.";
	return false;
}

bool call_bridge(BridgeConfig const& cfg, std::string const& method_verb, std::string const& target,
                 std::string const& json_body, std::string& resp_body, int& status_code, std::string& err) {
	try {
		asio::io_context ioc;
		tcp::resolver resolver(ioc);
		beast::tcp_stream stream(ioc);
		stream.expires_after(std::chrono::seconds(180));
		auto results = resolver.resolve(cfg.host, std::to_string(cfg.port));
		stream.connect(results);

		http::verb verb = (method_verb == "GET") ? http::verb::get : http::verb::post;
		http::request<http::string_body> req{verb, target, 11};
		req.set(http::field::host, cfg.host + ":" + std::to_string(cfg.port));
		req.set(http::field::user_agent, "aegisub-cli/1.0");
		req.set(http::field::accept, "application/json");
		if (!cfg.token.empty())
			req.set(http::field::authorization, "Bearer " + cfg.token);
		if (verb == http::verb::post) {
			req.set(http::field::content_type, "application/json; charset=utf-8");
			req.body() = json_body.empty() ? "{}" : json_body;
			req.prepare_payload();
		}

		http::write(stream, req);

		beast::flat_buffer buf;
		http::response_parser<http::string_body> parser;
		parser.body_limit(32 * 1024 * 1024);
		http::read(stream, buf, parser);

		auto res = parser.get();
		status_code = static_cast<int>(res.result_int());
		resp_body = res.body();

		beast::error_code ec;
		stream.socket().shutdown(tcp::socket::shutdown_both, ec);
		return true;
	}
	catch (std::exception const& e) {
		err = std::string("Bridge connection failed: ") + e.what();
		return false;
	}
}

// ============================================================================
// Offline Headless Subtitle Engine (.ass / .srt / .lrc / .ttml)
// ============================================================================
struct SubRow {
	int64_t start_ms = 0;
	int64_t end_ms = 0;
	std::string style = "Default";
	std::string actor;
	std::string effect;
	std::string text;
	bool comment = false;
};

struct SubDoc {
	std::string title;
	std::string artist;
	std::string album;
	std::vector<SubRow> rows;
};

int64_t parse_ass_time(std::string const& s) {
	int h = 0, m = 0, sec = 0, cs = 0;
	if (std::sscanf(s.c_str(), "%d:%d:%d.%d", &h, &m, &sec, &cs) == 4)
		return ((int64_t)h * 3600 + m * 60 + sec) * 1000 + cs * 10;
	return 0;
}

std::string fmt_ass_time(int64_t ms) {
	if (ms < 0) ms = 0;
	int64_t cs_tot = (ms + 5) / 10;
	int64_t cs = cs_tot % 100;
	int64_t sec_tot = cs_tot / 100;
	int64_t sec = sec_tot % 60;
	int64_t min_tot = sec_tot / 60;
	int64_t min = min_tot % 60;
	int64_t hrs = min_tot / 60;
	char buf[32];
	std::snprintf(buf, sizeof buf, "%lld:%02lld:%02lld.%02lld",
		(long long)hrs, (long long)min, (long long)sec, (long long)cs);
	return buf;
}

std::string fmt_srt_time(int64_t ms) {
	if (ms < 0) ms = 0;
	int64_t frac = ms % 1000;
	int64_t sec_tot = ms / 1000;
	int64_t sec = sec_tot % 60;
	int64_t min_tot = sec_tot / 60;
	int64_t min = min_tot % 60;
	int64_t hrs = min_tot / 60;
	char buf[32];
	std::snprintf(buf, sizeof buf, "%02lld:%02lld:%02lld,%03lld",
		(long long)hrs, (long long)min, (long long)sec, (long long)frac);
	return buf;
}

std::string fmt_lrc_time(int64_t ms) {
	if (ms < 0) ms = 0;
	int64_t cs_tot = (ms + 5) / 10;
	int64_t cs = cs_tot % 100;
	int64_t sec_tot = cs_tot / 100;
	int64_t sec = sec_tot % 60;
	int64_t min = sec_tot / 60;
	char buf[32];
	std::snprintf(buf, sizeof buf, "%02lld:%02lld.%02lld",
		(long long)min, (long long)sec, (long long)cs);
	return buf;
}

std::string fmt_ttml_time(int64_t ms) {
	if (ms < 0) ms = 0;
	int64_t frac = ms % 1000;
	int64_t sec_tot = ms / 1000;
	int64_t sec = sec_tot % 60;
	int64_t min_tot = sec_tot / 60;
	int64_t min = min_tot % 60;
	int64_t hrs = min_tot / 60;
	char buf[32];
	std::snprintf(buf, sizeof buf, "%02lld:%02lld:%02lld.%03lld",
		(long long)hrs, (long long)min, (long long)sec, (long long)frac);
	return buf;
}

std::string strip_ass_tags(std::string const& s) {
	std::string out;
	out.reserve(s.size());
	bool in_brace = false;
	for (char c : s) {
		if (c == '{') { in_brace = true; continue; }
		if (c == '}') { in_brace = false; continue; }
		if (!in_brace) out.push_back(c);
	}
	return out;
}

int64_t parse_lrc_ts_offline(std::string const& body) {
	size_t colon = body.find(':');
	if (colon == std::string::npos) return -1;
	int64_t mins = 0, secs = 0, frac_ms = 0;
	auto parse_int = [](std::string_view sv, int64_t& out) {
		if (sv.empty() || sv.find_first_not_of("0123456789") != std::string_view::npos) return false;
		auto r = std::from_chars(sv.data(), sv.data() + sv.size(), out);
		return r.ec == std::errc{} && r.ptr == sv.data() + sv.size();
	};
	if (!parse_int(std::string_view(body).substr(0, colon), mins)) return -1;
	size_t sep = body.find('.', colon + 1);
	if (sep == std::string::npos) sep = body.find(':', colon + 1);
	size_t sec_end = sep == std::string::npos ? body.size() : sep;
	if (!parse_int(std::string_view(body).substr(colon + 1, sec_end - colon - 1), secs) || secs >= 60) return -1;
	if (sep != std::string::npos) {
		std::string_view f = std::string_view(body).substr(sep + 1);
		if (f.empty() || f.size() > 3) return -1;
		int64_t fv = 0;
		if (!parse_int(f, fv)) return -1;
		frac_ms = f.size() == 1 ? fv * 100 : f.size() == 2 ? fv * 10 : fv;
	}
	return (mins * 60 + secs) * 1000 + frac_ms;
}

bool read_offline_sub(fs::path const& path, SubDoc& doc, std::string& err) {
	std::ifstream ifs(path, std::ios::binary);
	if (!ifs) { err = "Failed to open file: " + path.string(); return false; }
	std::ostringstream ss;
	ss << ifs.rdbuf();
	std::string content = ss.str();
	if (content.size() >= 3 && (unsigned char)content[0] == 0xEF && (unsigned char)content[1] == 0xBB && (unsigned char)content[2] == 0xBF)
		content.erase(0, 3);

	std::string ext = boost::algorithm::to_lower_copy(path.extension().string());

	if (ext == ".ass" || ext == ".ssa") {
		std::istringstream iss(content);
		std::string line;
		while (std::getline(iss, line)) {
			if (!line.empty() && line.back() == '\r') line.pop_back();
			if (line.rfind("Title:", 0) == 0) {
				doc.title = boost::algorithm::trim_copy(line.substr(6));
			}
			else if (line.rfind("Dialogue:", 0) == 0 || line.rfind("Comment:", 0) == 0) {
				bool is_comment = line.rfind("Comment:", 0) == 0;
				size_t colon = line.find(':');
				std::string rest = boost::algorithm::trim_left_copy(line.substr(colon + 1));
				// Layer,Start,End,Style,Name,MarginL,MarginR,MarginV,Effect,Text
				std::vector<std::string> fields;
				size_t pos = 0;
				for (int f = 0; f < 9; ++f) {
					size_t comma = rest.find(',', pos);
					if (comma == std::string::npos) break;
					fields.push_back(rest.substr(pos, comma - pos));
					pos = comma + 1;
				}
				if (fields.size() == 9) {
					SubRow r;
					r.comment = is_comment;
					r.start_ms = parse_ass_time(fields[1]);
					r.end_ms = parse_ass_time(fields[2]);
					r.style = fields[3];
					r.actor = fields[4];
					r.effect = fields[8];
					r.text = rest.substr(pos);
					doc.rows.push_back(std::move(r));
				}
			}
		}
		return true;
	}

	if (ext == ".srt") {
		std::istringstream iss(content);
		std::string line;
		auto parse_srt_ts = [](std::string s) -> int64_t {
			boost::trim(s);
			boost::replace_all(s, ",", ".");
			int h = 0, m = 0, sec = 0, ms = 0;
			if (std::sscanf(s.c_str(), "%d:%d:%d.%d", &h, &m, &sec, &ms) == 4)
				return ((int64_t)h * 3600 + m * 60 + sec) * 1000 + ms;
			return -1;
		};
		while (std::getline(iss, line)) {
			if (!line.empty() && line.back() == '\r') line.pop_back();
			auto arrow = line.find("-->");
			if (arrow == std::string::npos) continue;
			int64_t st = parse_srt_ts(line.substr(0, arrow));
			int64_t en = parse_srt_ts(line.substr(arrow + 3));
			if (st < 0 || en < 0) continue;
			std::string txt, tline;
			while (std::getline(iss, tline)) {
				if (!tline.empty() && tline.back() == '\r') tline.pop_back();
				if (boost::algorithm::trim_copy(tline).empty()) break;
				if (!txt.empty()) txt += "\\N";
				txt += tline;
			}
			doc.rows.push_back({st, en, "Default", "", "", txt, false});
		}
		return true;
	}

	if (ext == ".lrc") {
		struct LItem { int64_t start; std::string text; };
		std::vector<LItem> items;
		std::vector<int64_t> clears;
		int64_t offset_ms = 0;
		std::istringstream iss(content);
		std::string line;
		while (std::getline(iss, line)) {
			boost::trim(line);
			if (line.empty() || line[0] != '[') continue;
			std::vector<int64_t> stamps;
			size_t pos = 0;
			while (pos < line.size() && line[pos] == '[') {
				size_t cl = line.find(']', pos);
				if (cl == std::string::npos) break;
				std::string body = boost::algorithm::trim_copy(line.substr(pos + 1, cl - pos - 1));
				int64_t ts = parse_lrc_ts_offline(body);
				if (ts >= 0) stamps.push_back(ts);
				else {
					auto c = body.find(':');
					if (c != std::string::npos) {
						std::string k = boost::algorithm::to_lower_copy(body.substr(0, c));
						std::string v = boost::algorithm::trim_copy(body.substr(c + 1));
						if (k == "ti") doc.title = v;
						else if (k == "ar") doc.artist = v;
						else if (k == "al") doc.album = v;
						else if (k == "offset") { try { offset_ms = std::stoll(v); } catch (...) {} }
					}
				}
				pos = cl + 1;
			}
			std::string text = boost::algorithm::trim_copy(line.substr(pos));
			for (auto ts : stamps) {
				int64_t adj = std::max<int64_t>(0, ts - offset_ms);
				if (text.empty()) clears.push_back(adj);
				else items.push_back({adj, text});
			}
		}
		std::sort(clears.begin(), clears.end());
		std::stable_sort(items.begin(), items.end(), [](LItem const& a, LItem const& b) { return a.start < b.start; });
		for (size_t i = 0; i < items.size(); ++i) {
			size_t nd = i + 1;
			while (nd < items.size() && items[nd].start == items[i].start) ++nd;
			int64_t end_ms = nd < items.size() ? items[nd].start : items[i].start + 5000;
			auto cit = std::upper_bound(clears.begin(), clears.end(), items[i].start);
			if (cit != clears.end() && *cit < end_ms) end_ms = *cit;
			if (end_ms <= items[i].start) end_ms = items[i].start + 500;
			std::string actor = (i > 0 && items[i - 1].start == items[i].start) ? "translation" : "";
			doc.rows.push_back({items[i].start, end_ms, "Default", actor, "", items[i].text, false});
		}
		return true;
	}

	err = "Unsupported offline input format: " + ext + " (open in Aegisub GUI for full TTML/MKV/EBU support)";
	return false;
}

std::string xml_esc(std::string_view s) {
	std::string out;
	for (char c : s) {
		switch (c) {
			case '&': out += "&amp;"; break;
			case '<': out += "&lt;"; break;
			case '>': out += "&gt;"; break;
			case '"': out += "&quot;"; break;
			default: out.push_back(c); break;
		}
	}
	return out;
}

bool write_offline_sub(fs::path const& path, SubDoc const& doc, std::string& err) {
	std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
	if (!ofs) { err = "Failed to write file: " + path.string(); return false; }
	std::string ext = boost::algorithm::to_lower_copy(path.extension().string());

	if (ext == ".ass") {
		ofs << "[Script Info]\n";
		ofs << "Title: " << (doc.title.empty() ? "Default Aegisub file" : doc.title) << "\n";
		ofs << "ScriptType: v4.00+\nWrapStyle: 0\nScaledBorderAndShadow: yes\nPlayResX: 1920\nPlayResY: 1080\n";
		if (!doc.artist.empty()) ofs << "LRC Artist: " << doc.artist << "\n";
		if (!doc.album.empty()) ofs << "LRC Album: " << doc.album << "\n";
		ofs << "\n[V4+ Styles]\n";
		ofs << "Format: Name, Fontname, Fontsize, PrimaryColour, SecondaryColour, OutlineColour, BackColour, Bold, Italic, Underline, StrikeOut, ScaleX, ScaleY, Spacing, Angle, BorderStyle, Outline, Shadow, Alignment, MarginL, MarginR, MarginV, Encoding\n";
		ofs << "Style: Default,Arial,48,&H00FFFFFF,&H000000FF,&H00000000,&H00000000,0,0,0,0,100,100,0,0,1,2,2,2,10,10,10,1\n";
		ofs << "\n[Events]\n";
		ofs << "Format: Layer, Start, End, Style, Name, MarginL, MarginR, MarginV, Effect, Text\n";
		for (auto const& r : doc.rows) {
			ofs << (r.comment ? "Comment: " : "Dialogue: ")
			    << "0," << fmt_ass_time(r.start_ms) << "," << fmt_ass_time(r.end_ms) << ","
			    << r.style << "," << r.actor << ",0,0,0," << r.effect << "," << r.text << "\n";
		}
		return true;
	}
	if (ext == ".srt") {
		int idx = 0;
		for (auto const& r : doc.rows) {
			if (r.comment) continue;
			std::string txt = strip_ass_tags(r.text);
			boost::replace_all(txt, "\\N", "\n");
			boost::replace_all(txt, "\\n", "\n");
			boost::trim(txt);
			if (txt.empty()) continue;
			ofs << ++idx << "\n" << fmt_srt_time(r.start_ms) << " --> " << fmt_srt_time(r.end_ms) << "\n" << txt << "\n\n";
		}
		return true;
	}
	if (ext == ".lrc") {
		if (!doc.title.empty()) ofs << "[ti:" << doc.title << "]\n";
		if (!doc.artist.empty()) ofs << "[ar:" << doc.artist << "]\n";
		if (!doc.album.empty()) ofs << "[al:" << doc.album << "]\n";
		for (auto const& r : doc.rows) {
			if (r.comment) continue;
			std::string txt = strip_ass_tags(r.text);
			boost::replace_all(txt, "\\n", "\\N");
			size_t pos = 0;
			while (pos <= txt.size()) {
				size_t br = txt.find("\\N", pos);
				std::string part = boost::algorithm::trim_copy(br == std::string::npos ? txt.substr(pos) : txt.substr(pos, br - pos));
				if (!part.empty())
					ofs << "[" << fmt_lrc_time(r.start_ms) << "]" << part << "\n";
				if (br == std::string::npos) break;
				pos = br + 2;
			}
		}
		return true;
	}
	if (ext == ".ttml" || ext == ".dfxp") {
		ofs << "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n";
		ofs << "<tt xmlns=\"http://www.w3.org/ns/ttml\" xmlns:ttm=\"http://www.w3.org/ns/ttml#metadata\" xmlns:itunes=\"http://music.apple.com/lyric-ttml-internal\" itunes:timing=\"Line\">\n";
		ofs << "  <body>\n    <div>\n";
		int idx = 0;
		for (auto const& r : doc.rows) {
			if (r.comment) continue;
			std::string txt = strip_ass_tags(r.text);
			boost::replace_all(txt, "\\n", "\\N");
			boost::trim(txt);
			if (txt.empty()) continue;
			std::string escaped;
			size_t pos = 0;
			while (pos <= txt.size()) {
				size_t br = txt.find("\\N", pos);
				if (br == std::string::npos) { escaped += xml_esc(std::string_view(txt).substr(pos)); break; }
				escaped += xml_esc(std::string_view(txt).substr(pos, br - pos)) + "<br/>";
				pos = br + 2;
			}
			ofs << "      <p begin=\"" << fmt_ttml_time(r.start_ms) << "\" end=\"" << fmt_ttml_time(r.end_ms)
			    << "\" itunes:key=\"L" << ++idx << "\">" << escaped << "</p>\n";
		}
		ofs << "    </div>\n  </body>\n</tt>\n";
		return true;
	}
	err = "Unsupported output format: " + ext;
	return false;
}

// ============================================================================
// MCP JSON-RPC 2.0 Stdio Server (`aegisub-cli mcp`)
// ============================================================================
json::Object make_tool_def(std::string const& name, std::string const& desc, std::string const& schema_json) {
	json::Object t;
	t["name"] = name;
	t["description"] = desc;
	std::istringstream iss(schema_json);
	json::UnknownElement schema;
	json::Reader::Read(schema, iss);
	t["inputSchema"] = std::move(schema);
	return t;
}

json::Array build_mcp_tools_list() {
	json::Array tools;
	tools.push_back(make_tool_def("aegisub_status",
		"Get live Aegisub project status: active file, line count, selection, styles, video/audio state, and AI model config.",
		R"({"type":"object","properties":{}})"));
	tools.push_back(make_tool_def("aegisub_list_lines",
		"List or search subtitle lines from the open Aegisub document.",
		R"({"type":"object","properties":{"from":{"type":"integer"},"to":{"type":"integer"},"limit":{"type":"integer"},"style":{"type":"string"},"search":{"type":"string"},"include_comments":{"type":"boolean"},"selected_only":{"type":"boolean"}}})"));
	tools.push_back(make_tool_def("aegisub_batch_edit",
		"Atomically update, insert, delete, or shift subtitle lines in Aegisub with full Ctrl+Z undo support.",
		R"({"type":"object","required":["ops"],"properties":{"commit_message":{"type":"string"},"ops":{"type":"array","items":{"type":"object","required":["op"],"properties":{"op":{"type":"string","enum":["update","insert","delete","shift"]},"row":{"type":"integer"},"id":{"type":"integer"},"before_row":{"type":"integer"},"start_ms":{"type":"integer"},"end_ms":{"type":"integer"},"delta_ms":{"type":"integer"},"selected_only":{"type":"boolean"},"style":{"type":"string"},"actor":{"type":"string"},"effect":{"type":"string"},"layer":{"type":"integer"},"comment":{"type":"boolean"},"text":{"type":"string"}}}}}})"));
	tools.push_back(make_tool_def("aegisub_select_lines",
		"Select specific 1-based subtitle rows and set the active row in Aegisub GUI.",
		R"({"type":"object","properties":{"rows":{"type":"array","items":{"type":"integer"}},"active_row":{"type":"integer"}}})"));
	tools.push_back(make_tool_def("aegisub_list_styles",
		"List all [V4+ Styles] definitions in the current Aegisub project.",
		R"({"type":"object","properties":{}})"));
	tools.push_back(make_tool_def("aegisub_upsert_style",
		"Create or update a [V4+ Styles] style in Aegisub (Ctrl+Z undoable).",
		R"({"type":"object","required":["name"],"properties":{"name":{"type":"string"},"font":{"type":"string"},"fontsize":{"type":"number"},"bold":{"type":"boolean"},"italic":{"type":"boolean"},"alignment":{"type":"integer"},"outline_w":{"type":"number"},"shadow_w":{"type":"number"},"primary":{"type":"string"},"secondary":{"type":"string"},"outline":{"type":"string"},"shadow":{"type":"string"}}})"));
	tools.push_back(make_tool_def("aegisub_set_script_info",
		"Update [Script Info] metadata key-value pairs (e.g. Title, PlayResX, PlayResY).",
		R"({"type":"object","additionalProperties":{"type":"string"}})"));
	tools.push_back(make_tool_def("aegisub_open_file",
		"Open a subtitle (.ass/.srt/.lrc/.ttml), video, or audio file in Aegisub.",
		R"({"type":"object","required":["path"],"properties":{"path":{"type":"string"}}})"));
	tools.push_back(make_tool_def("aegisub_save_file",
		"Save or export the current subtitles to .ass, .srt, .lrc (incl. enhanced karaoke), or .ttml.",
		R"({"type":"object","properties":{"path":{"type":"string"},"encoding":{"type":"string"}}})"));
	tools.push_back(make_tool_def("aegisub_undo_redo",
		"Undo or redo the last edit in Aegisub.",
		R"({"type":"object","required":["action"],"properties":{"action":{"type":"string","enum":["undo","redo"]}}})"));
	tools.push_back(make_tool_def("aegisub_video_seek",
		"Seek Aegisub's video preview to a specific frame number or timestamp in milliseconds.",
		R"({"type":"object","properties":{"frame":{"type":"integer"},"time_ms":{"type":"integer"}}})"));
	tools.push_back(make_tool_def("aegisub_video_capture",
		"Render and save the current (or specified) video frame with libass subtitles as a PNG for visual inspection.",
		R"({"type":"object","properties":{"output_path":{"type":"string"},"frame":{"type":"integer"},"time_ms":{"type":"integer"},"raw":{"type":"boolean"},"subs_only":{"type":"boolean"}}})"));
	tools.push_back(make_tool_def("aegisub_qa_check",
		"Run subtitle quality checks (overlaps, too short/long durations, high CPS, empty text, unbalanced ASS tags).",
		R"({"type":"object","properties":{"max_cps":{"type":"number"},"min_dur_ms":{"type":"integer"},"max_dur_ms":{"type":"integer"},"check_overlaps":{"type":"boolean"}}})"));
	tools.push_back(make_tool_def("aegisub_ai_translate",
		"Run Aegisub's built-in multi-model AI subtitle translator on open subtitles (supports replace, bilingual, dual-track, and dry_run).",
		R"({"type":"object","required":["target_language"],"properties":{"target_language":{"type":"string"},"source_language":{"type":"string"},"output_mode":{"type":"string","enum":["replace","bilingual_trans_top","bilingual_orig_top","dual_track"]},"dual_style":{"type":"string"},"preserve_tags":{"type":"boolean"},"selected_only":{"type":"boolean"},"glossary":{"type":"string"},"base_url":{"type":"string"},"model":{"type":"string"},"api_key":{"type":"string"},"batch_size":{"type":"integer"},"dry_run":{"type":"boolean"}}})"));
	tools.push_back(make_tool_def("aegisub_convert_file",
		"Headless offline conversion between .ass, .srt, .lrc, and .ttml without requiring Aegisub GUI to be open.",
		R"({"type":"object","required":["input_path","output_path"],"properties":{"input_path":{"type":"string"},"output_path":{"type":"string"}}})"));
	return tools;
}

int run_mcp_server(std::string const& override_url, std::string const& override_token) {
#ifdef _WIN32
	_setmode(_fileno(stdin), _O_BINARY);
	_setmode(_fileno(stdout), _O_BINARY);
#endif
	std::string line;
	while (std::getline(std::cin, line)) {
		if (!line.empty() && line.back() == '\r') line.pop_back();
		boost::trim(line);
		if (line.empty()) continue;

		json::Object req;
		try {
			std::istringstream iss(line);
			json::UnknownElement parsed;
			json::Reader::Read(parsed, iss);
			req = std::move(static_cast<json::Object&>(parsed));
		} catch (...) {
			continue;
		}

		std::string method = json_get_string(req, "method");
		bool has_id = req.find("id") != req.end();

		// Notifications have no id and require no response
		if (!has_id) continue;

		json::Object resp;
		resp["jsonrpc"] = "2.0";
		resp["id"] = std::move(req["id"]);

		if (method == "initialize") {
			json::Object res;
			res["protocolVersion"] = "2024-11-05";
			json::Object caps;
			json::Object tools_cap;
			tools_cap["listChanged"] = false;
			caps["tools"] = std::move(tools_cap);
			res["capabilities"] = std::move(caps);
			json::Object info;
			info["name"] = "aegisub-mcp";
			info["version"] = "1.0.0";
			res["serverInfo"] = std::move(info);
			resp["result"] = std::move(res);
		}
		else if (method == "ping") {
			resp["result"] = json::Object{};
		}
		else if (method == "tools/list") {
			json::Object res;
			res["tools"] = build_mcp_tools_list();
			resp["result"] = std::move(res);
		}
		else if (method == "tools/call") {
			json::Object params;
			if (req.find("params") != req.end()) {
				try { params = std::move(static_cast<json::Object&>(req["params"])); } catch (...) {}
			}
			std::string tool_name = json_get_string(params, "name");
			json::Object args;
			if (params.find("arguments") != params.end()) {
				try { args = std::move(static_cast<json::Object&>(params["arguments"])); } catch (...) {}
			}

			std::string tool_output;
			bool is_error = false;

			if (tool_name == "aegisub_convert_file") {
				std::string in_p = json_get_string(args, "input_path");
				std::string out_p = json_get_string(args, "output_path");
				SubDoc doc;
				std::string err;
				if (read_offline_sub(in_p, doc, err) && write_offline_sub(out_p, doc, err)) {
					json::Object o;
					o["ok"] = true;
					o["input_path"] = in_p;
					o["output_path"] = out_p;
					o["line_count"] = static_cast<int64_t>(doc.rows.size());
					tool_output = serialize_json_compact(o);
				}
				else {
					is_error = true;
					tool_output = err;
				}
			}
			else {
				static const std::map<std::string, std::string> route_map = {
					{ "aegisub_status", "/api/status" },
					{ "aegisub_list_lines", "/api/lines/list" },
					{ "aegisub_batch_edit", "/api/lines/batch_edit" },
					{ "aegisub_select_lines", "/api/lines/select" },
					{ "aegisub_list_styles", "/api/styles/list" },
					{ "aegisub_upsert_style", "/api/styles/upsert" },
					{ "aegisub_set_script_info", "/api/script_info/set" },
					{ "aegisub_open_file", "/api/file/open" },
					{ "aegisub_save_file", "/api/file/save" },
					{ "aegisub_video_seek", "/api/video/seek" },
					{ "aegisub_video_capture", "/api/video/capture" },
					{ "aegisub_qa_check", "/api/qa/check" },
					{ "aegisub_ai_translate", "/api/ai/translate" }
				};
				std::string endpoint;
				if (tool_name == "aegisub_undo_redo") {
					std::string act = json_get_string(args, "action", "undo");
					endpoint = (act == "redo") ? "/api/redo" : "/api/undo";
				}
				else {
					auto it = route_map.find(tool_name);
					if (it != route_map.end()) endpoint = it->second;
				}

				if (endpoint.empty()) {
					is_error = true;
					tool_output = "Unknown tool: " + tool_name;
				}
				else {
					BridgeConfig cfg;
					std::string err;
					if (!load_bridge_config(cfg, override_url, override_token, err)) {
						is_error = true;
						tool_output = err;
					}
					else {
						int status = 0;
						std::string body_out;
						if (!call_bridge(cfg, "POST", endpoint, serialize_json_compact(args), body_out, status, err)) {
							is_error = true;
							tool_output = err;
						}
						else {
							is_error = (status < 200 || status >= 300);
							tool_output = body_out;
						}
					}
				}
			}

			json::Object content_item;
			content_item["type"] = "text";
			content_item["text"] = tool_output;
			json::Array content_arr;
			content_arr.push_back(std::move(content_item));
			json::Object res;
			res["content"] = std::move(content_arr);
			res["isError"] = is_error;
			resp["result"] = std::move(res);
		}
		else {
			json::Object e;
			e["code"] = static_cast<int64_t>(-32601);
			e["message"] = "Method not found: " + method;
			resp["error"] = std::move(e);
		}

		std::cout << serialize_json_compact(std::move(resp)) << "\n" << std::flush;
	}
	return 0;
}

void print_help() {
	std::cout <<
		"aegisub-cli — Native CLI & MCP Server for Aegisub\n\n"
		"Usage:\n"
		"  aegisub-cli [--url http://127.0.0.1:PORT] [--token TOKEN] <command> [options]\n\n"
		"MCP Server Mode (stdio JSON-RPC 2.0):\n"
		"  mcp                                   Start MCP server on stdin/stdout\n\n"
		"Live GUI Commands (via Aegisub Local Control Bridge):\n"
		"  health                                Check bridge reachability\n"
		"  status                                Show active project, video, styles, AI config\n"
		"  lines list [--from N] [--to N] [--style S] [--search Q] [--selected]\n"
		"  lines shift --ms DELTA [--row N] [--selected]\n"
		"  lines edit --json '{...}'             Send batch_edit payload\n"
		"  styles list                           List [V4+ Styles]\n"
		"  open <path>                           Open subtitle/video/audio in Aegisub\n"
		"  save [path]                           Save or export (.ass/.srt/.lrc/.ttml)\n"
		"  undo | redo                           Undo or redo last commit\n"
		"  seek (--frame N | --time-ms MS)       Seek video preview\n"
		"  capture [--output file.png] [--frame N] [--time-ms MS] [--raw] [--subs-only]\n"
		"  qa [--max-cps 22] [--min-dur 500] [--max-dur 7000]\n"
		"  translate --target LANG [--mode replace|bilingual_trans_top|bilingual_orig_top|dual_track]\n"
		"            [--base-url URL] [--model ID] [--api-key KEY] [--dry-run]\n"
		"  raw <endpoint> [--json '{...}']       Call any /api/* endpoint directly\n\n"
		"Offline Headless Commands (no GUI required):\n"
		"  convert <input.{ass,srt,lrc}> <output.{ass,srt,lrc,ttml}>\n"
		"  inspect <file.{ass,srt,lrc}> [--from N] [--to N]\n";
}

} // namespace

int main(int argc, char **argv) {
	std::string override_url, override_token;
	std::vector<std::string> args;
	for (int i = 1; i < argc; ++i) {
		std::string a = argv[i];
		if (a == "--url" && i + 1 < argc) override_url = argv[++i];
		else if (a == "--token" && i + 1 < argc) override_token = argv[++i];
		else args.push_back(std::move(a));
	}

	if (args.empty() || args[0] == "-h" || args[0] == "--help" || args[0] == "help") {
		print_help();
		return 0;
	}

	std::string cmd = args[0];
	if (cmd == "mcp")
		return run_mcp_server(override_url, override_token);

	// Offline headless commands
	if (cmd == "convert") {
		if (args.size() < 3) {
			std::cerr << "Usage: aegisub-cli convert <input> <output>\n";
			return 2;
		}
		SubDoc doc;
		std::string err;
		if (!read_offline_sub(args[1], doc, err) || !write_offline_sub(args[2], doc, err)) {
			std::cerr << "Error: " << err << "\n";
			return 1;
		}
		json::Object o;
		o["ok"] = true;
		o["input"] = args[1];
		o["output"] = args[2];
		o["lines"] = static_cast<int64_t>(doc.rows.size());
		std::cout << serialize_json_pretty(o);
		return 0;
	}

	if (cmd == "inspect") {
		if (args.size() < 2) {
			std::cerr << "Usage: aegisub-cli inspect <file> [--from N] [--to N]\n";
			return 2;
		}
		int64_t from_row = 1, to_row = 0;
		for (size_t i = 2; i < args.size(); ++i) {
			if (args[i] == "--from" && i + 1 < args.size()) from_row = std::stoll(args[++i]);
			else if (args[i] == "--to" && i + 1 < args.size()) to_row = std::stoll(args[++i]);
		}
		SubDoc doc;
		std::string err;
		if (!read_offline_sub(args[1], doc, err)) {
			std::cerr << "Error: " << err << "\n";
			return 1;
		}
		json::Object o;
		o["ok"] = true;
		o["file"] = args[1];
		o["title"] = doc.title;
		o["artist"] = doc.artist;
		o["total_lines"] = static_cast<int64_t>(doc.rows.size());
		json::Array arr;
		for (size_t i = 0; i < doc.rows.size(); ++i) {
			int64_t row = static_cast<int64_t>(i + 1);
			if (row < from_row) continue;
			if (to_row > 0 && row > to_row) break;
			json::Object r;
			r["row"] = row;
			r["start_ms"] = doc.rows[i].start_ms;
			r["end_ms"] = doc.rows[i].end_ms;
			r["actor"] = doc.rows[i].actor;
			r["text"] = doc.rows[i].text;
			arr.push_back(std::move(r));
		}
		o["lines"] = std::move(arr);
		std::cout << serialize_json_pretty(std::move(o));
		return 0;
	}

	// Live GUI bridge commands
	BridgeConfig cfg;
	std::string err;
	if (!load_bridge_config(cfg, override_url, override_token, err)) {
		std::cerr << "Error: " << err << "\n";
		return 1;
	}

	std::string verb = "POST";
	std::string endpoint;
	std::string payload = "{}";

	if (cmd == "health") {
		verb = "GET";
		endpoint = "/health";
	}
	else if (cmd == "status") {
		endpoint = "/api/status";
	}
	else if (cmd == "undo") {
		endpoint = "/api/undo";
	}
	else if (cmd == "redo") {
		endpoint = "/api/redo";
	}
	else if (cmd == "open" && args.size() >= 2) {
		endpoint = "/api/file/open";
		json::Object o;
		o["path"] = args[1];
		payload = serialize_json_compact(o);
	}
	else if (cmd == "save") {
		endpoint = "/api/file/save";
		json::Object o;
		if (args.size() >= 2) o["path"] = args[1];
		payload = serialize_json_compact(o);
	}
	else if (cmd == "styles" && args.size() >= 2 && args[1] == "list") {
		endpoint = "/api/styles/list";
	}
	else if (cmd == "lines" && args.size() >= 2) {
		std::string sub = args[1];
		if (sub == "list") {
			endpoint = "/api/lines/list";
			json::Object o;
			for (size_t i = 2; i < args.size(); ++i) {
				if (args[i] == "--from" && i + 1 < args.size()) o["from"] = static_cast<int64_t>(std::stoll(args[++i]));
				else if (args[i] == "--to" && i + 1 < args.size()) o["to"] = static_cast<int64_t>(std::stoll(args[++i]));
				else if (args[i] == "--limit" && i + 1 < args.size()) o["limit"] = static_cast<int64_t>(std::stoll(args[++i]));
				else if (args[i] == "--style" && i + 1 < args.size()) o["style"] = args[++i];
				else if (args[i] == "--search" && i + 1 < args.size()) o["search"] = args[++i];
				else if (args[i] == "--selected") o["selected_only"] = true;
			}
			payload = serialize_json_compact(o);
		}
		else if (sub == "shift") {
			endpoint = "/api/lines/batch_edit";
			json::Object op;
			op["op"] = "shift";
			for (size_t i = 2; i < args.size(); ++i) {
				if (args[i] == "--ms" && i + 1 < args.size()) op["delta_ms"] = static_cast<int64_t>(std::stoll(args[++i]));
				else if (args[i] == "--row" && i + 1 < args.size()) op["row"] = static_cast<int64_t>(std::stoll(args[++i]));
				else if (args[i] == "--selected") op["selected_only"] = true;
			}
			json::Array ops;
			ops.push_back(std::move(op));
			json::Object o;
			o["commit_message"] = "CLI shift times";
			o["ops"] = std::move(ops);
			payload = serialize_json_compact(std::move(o));
		}
		else if (sub == "edit") {
			endpoint = "/api/lines/batch_edit";
			for (size_t i = 2; i < args.size(); ++i) {
				if (args[i] == "--json" && i + 1 < args.size()) payload = args[++i];
			}
		}
		else {
			std::cerr << "Unknown lines subcommand: " << sub << "\n";
			return 2;
		}
	}
	else if (cmd == "seek") {
		endpoint = "/api/video/seek";
		json::Object o;
		for (size_t i = 1; i < args.size(); ++i) {
			if (args[i] == "--frame" && i + 1 < args.size()) o["frame"] = static_cast<int64_t>(std::stoll(args[++i]));
			else if (args[i] == "--time-ms" && i + 1 < args.size()) o["time_ms"] = static_cast<int64_t>(std::stoll(args[++i]));
		}
		payload = serialize_json_compact(o);
	}
	else if (cmd == "capture") {
		endpoint = "/api/video/capture";
		json::Object o;
		for (size_t i = 1; i < args.size(); ++i) {
			if (args[i] == "--output" && i + 1 < args.size()) o["output_path"] = args[++i];
			else if (args[i] == "--frame" && i + 1 < args.size()) o["frame"] = static_cast<int64_t>(std::stoll(args[++i]));
			else if (args[i] == "--time-ms" && i + 1 < args.size()) o["time_ms"] = static_cast<int64_t>(std::stoll(args[++i]));
			else if (args[i] == "--raw") o["raw"] = true;
			else if (args[i] == "--subs-only") o["subs_only"] = true;
		}
		payload = serialize_json_compact(o);
	}
	else if (cmd == "qa") {
		endpoint = "/api/qa/check";
		json::Object o;
		for (size_t i = 1; i < args.size(); ++i) {
			if (args[i] == "--max-cps" && i + 1 < args.size()) o["max_cps"] = std::stod(args[++i]);
			else if (args[i] == "--min-dur" && i + 1 < args.size()) o["min_dur_ms"] = static_cast<int64_t>(std::stoll(args[++i]));
			else if (args[i] == "--max-dur" && i + 1 < args.size()) o["max_dur_ms"] = static_cast<int64_t>(std::stoll(args[++i]));
		}
		payload = serialize_json_compact(o);
	}
	else if (cmd == "translate") {
		endpoint = "/api/ai/translate";
		json::Object o;
		for (size_t i = 1; i < args.size(); ++i) {
			if (args[i] == "--target" && i + 1 < args.size()) o["target_language"] = args[++i];
			else if (args[i] == "--source" && i + 1 < args.size()) o["source_language"] = args[++i];
			else if (args[i] == "--mode" && i + 1 < args.size()) o["output_mode"] = args[++i];
			else if (args[i] == "--dual-style" && i + 1 < args.size()) o["dual_style"] = args[++i];
			else if (args[i] == "--glossary" && i + 1 < args.size()) o["glossary"] = args[++i];
			else if (args[i] == "--base-url" && i + 1 < args.size()) o["base_url"] = args[++i];
			else if (args[i] == "--model" && i + 1 < args.size()) o["model"] = args[++i];
			else if (args[i] == "--api-key" && i + 1 < args.size()) o["api_key"] = args[++i];
			else if (args[i] == "--selected") o["selected_only"] = true;
			else if (args[i] == "--dry-run") o["dry_run"] = true;
		}
		payload = serialize_json_compact(o);
	}
	else if (cmd == "raw" && args.size() >= 2) {
		endpoint = args[1];
		for (size_t i = 2; i < args.size(); ++i) {
			if (args[i] == "--json" && i + 1 < args.size()) payload = args[++i];
			else if (args[i] == "--get") verb = "GET";
		}
	}
	else {
		print_help();
		return 2;
	}

	std::string resp_body;
	int status = 0;
	if (!call_bridge(cfg, verb, endpoint, payload, resp_body, status, err)) {
		std::cerr << "Error: " << err << "\n";
		return 1;
	}

	std::cout << resp_body << "\n";
	return (status >= 200 && status < 300) ? 0 : 1;
}
