// Copyright (c) 2026
//
// Permission to use, copy, modify, and distribute this software for any
// purpose with or without fee is hereby granted, provided that the above
// copyright notice and this permission notice appear in all copies.

#include "control_bridge.h"

#include "ai_client.h"
#include "ass_dialogue.h"
#include "ass_file.h"
#include "ass_info.h"
#include "ass_style.h"
#include "async_video_provider.h"
#include "compat.h"
#include "include/aegisub/context.h"
#include "options.h"
#include "project.h"
#include "selection_controller.h"
#include "subs_controller.h"
#include "subtitle_format.h"
#include "version.h"
#include "video_controller.h"
#include "video_frame.h"

#include <libaegisub/cajun/elements.h>
#include <libaegisub/cajun/reader.h>
#include <libaegisub/cajun/writer.h>
#include <libaegisub/dispatch.h>
#include <libaegisub/fs.h>
#include <libaegisub/log.h>
#include <libaegisub/path.h>

#include <boost/algorithm/string/case_conv.hpp>
#include <boost/algorithm/string/replace.hpp>
#include <boost/algorithm/string/trim.hpp>
#include <boost/asio.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <future>
#include <map>
#include <mutex>
#include <random>
#include <sstream>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <process.h>
#define AEGISUB_GETPID() _getpid()
#else
#include <unistd.h>
#define AEGISUB_GETPID() getpid()
#endif

#include <wx/button.h>
#include <wx/checkbox.h>
#include <wx/clipbrd.h>
#include <wx/dataobj.h>
#include <wx/dialog.h>
#include <wx/sizer.h>
#include <wx/spinctrl.h>
#include <wx/stattext.h>
#include <wx/textctrl.h>

#include "dialogs.h"

namespace agi {
namespace {

namespace asio = boost::asio;
namespace beast = boost::beast;
namespace http = beast::http;
using tcp = asio::ip::tcp;

std::string generate_random_token() {
	std::random_device rd;
	std::mt19937_64 gen((static_cast<uint64_t>(rd()) << 32) ^ static_cast<uint64_t>(
		std::chrono::high_resolution_clock::now().time_since_epoch().count()));
	static const char hex[] = "0123456789abcdef";
	std::string out;
	out.reserve(32);
	for (int i = 0; i < 4; ++i) {
		uint64_t v = gen();
		for (int j = 0; j < 8; ++j) {
			out.push_back(hex[(v >> (j * 4)) & 0xF]);
		}
	}
	return out;
}

std::string serialize_json(json::Object const& obj) {
	std::ostringstream oss;
	agi::JsonWriter::Write(obj, oss);
	return oss.str();
}

std::string json_get_string(json::Object const& obj, std::string const& key, std::string const& def = {}) {
	auto it = obj.find(key);
	if (it == obj.end()) return def;
	try { return static_cast<json::String const&>(it->second); } catch (...) { return def; }
}

int64_t json_get_int(json::Object const& obj, std::string const& key, int64_t def = 0) {
	auto it = obj.find(key);
	if (it == obj.end()) return def;
	try { return static_cast<json::Integer const&>(it->second); } catch (...) {}
	try { return static_cast<int64_t>(static_cast<json::Double const&>(it->second)); } catch (...) {}
	return def;
}

bool json_get_bool(json::Object const& obj, std::string const& key, bool def = false) {
	auto it = obj.find(key);
	if (it == obj.end()) return def;
	try { return static_cast<json::Boolean const&>(it->second); } catch (...) { return def; }
}

double json_get_double(json::Object const& obj, std::string const& key, double def = 0.0) {
	auto it = obj.find(key);
	if (it == obj.end()) return def;
	try { return static_cast<json::Double const&>(it->second); } catch (...) {}
	try { return static_cast<double>(static_cast<json::Integer const&>(it->second)); } catch (...) {}
	return def;
}

bool json_has(json::Object const& obj, std::string const& key) {
	return obj.find(key) != obj.end();
}

json::Object make_error(std::string const& msg) {
	json::Object o;
	o["ok"] = false;
	o["error"] = msg;
	return o;
}

json::Object dialogue_to_json(AssDialogue const& d, int row_1based) {
	json::Object o;
	o["row"] = static_cast<int64_t>(row_1based);
	o["id"] = static_cast<int64_t>(d.Id);
	o["comment"] = d.Comment;
	o["layer"] = static_cast<int64_t>(d.Layer);
	o["start_ms"] = static_cast<int64_t>(static_cast<int>(d.Start));
	o["end_ms"] = static_cast<int64_t>(static_cast<int>(d.End));
	o["start"] = d.Start.GetAssFormatted();
	o["end"] = d.End.GetAssFormatted();
	o["style"] = d.Style.get();
	o["actor"] = d.Actor.get();
	o["effect"] = d.Effect.get();
	o["text"] = d.Text.get();
	o["stripped_text"] = d.GetStrippedText();
	return o;
}

AssDialogue *find_dialogue(AssFile *ass, int64_t id, int64_t row_1based) {
	if (id > 0) {
		for (auto& d : ass->Events) {
			if (d.Id == id) return &d;
		}
	}
	if (row_1based > 0) {
		int64_t idx = 0;
		for (auto& d : ass->Events) {
			++idx;
			if (idx == row_1based) return &d;
		}
	}
	return nullptr;
}

bool check_unbalanced_braces(std::string const& text) {
	int depth = 0;
	for (char c : text) {
		if (c == '{') ++depth;
		else if (c == '}') {
			--depth;
			if (depth < 0) return true;
		}
	}
	return depth != 0;
}

} // namespace

struct ControlBridge::Impl : public std::enable_shared_from_this<ControlBridge::Impl> {
	Context *context = nullptr;
	std::atomic_bool running{false};
	std::atomic_bool stopping{false};
	uint16_t port = 0;
	std::string token;
	agi::fs::path info_path;

	asio::io_context ioc;
	std::unique_ptr<tcp::acceptor> acceptor;
	std::thread worker;
	std::mutex state_mutex;

	explicit Impl(Context *ctx) : context(ctx) {}

	template<typename Fn>
	json::Object RunOnMain(Fn&& fn) {
		if (stopping.load())
			return make_error("Control bridge is shutting down.");

		auto prom = std::make_shared<std::promise<json::Object>>();
		auto fut = prom->get_future();
		auto self = shared_from_this();

		agi::dispatch::Main().Async([self, prom, fn = std::forward<Fn>(fn)]() mutable {
			if (self->stopping.load() || !self->context || !self->context->ass) {
				prom->set_value(make_error("Aegisub context unavailable."));
				return;
			}
			try {
				prom->set_value(fn(self->context));
			}
			catch (agi::Exception const& e) {
				prom->set_value(make_error(e.GetMessage()));
			}
			catch (std::exception const& e) {
				prom->set_value(make_error(e.what()));
			}
			catch (...) {
				prom->set_value(make_error("Unknown internal error."));
			}
		});

		if (fut.wait_for(std::chrono::seconds(30)) != std::future_status::ready)
			return make_error("Timed out waiting for Aegisub main thread.");
		return fut.get();
	}

	json::Object HandleStatus() {
		return RunOnMain([](Context *c) {
			json::Object o;
			o["ok"] = true;
			o["app"] = "Aegisub";
			o["version"] = std::string(GetAegisubLongVersionString());
			o["subtitle_path"] = c->subsController ? c->subsController->Filename().string() : "";
			o["modified"] = c->subsController ? c->subsController->IsModified() : false;
			o["line_count"] = static_cast<int64_t>(c->ass->Events.size());

			int play_w = 0, play_h = 0;
			c->ass->GetResolution(play_w, play_h);
			o["script_width"] = static_cast<int64_t>(play_w);
			o["script_height"] = static_cast<int64_t>(play_h);

			json::Array styles;
			for (auto const& s : c->ass->GetStyles())
				styles.push_back(json::String(s));
			o["styles"] = std::move(styles);

			json::Object script_info;
			for (auto const& info : c->ass->Info)
				script_info[std::string(info.Key())] = std::string(info.Value());
			o["script_info"] = std::move(script_info);

			json::Array sel_rows;
			int64_t active_row = 0;
			auto active = c->selectionController ? c->selectionController->GetActiveLine() : nullptr;
			auto const& sel = c->selectionController ? c->selectionController->GetSelectedSet() : Selection{};
			int64_t idx = 0;
			for (auto const& d : c->ass->Events) {
				++idx;
				if (&d == active) active_row = idx;
				if (sel.find(const_cast<AssDialogue*>(&d)) != sel.end())
					sel_rows.push_back(json::Integer(idx));
			}
			o["active_row"] = active_row;
			o["selected_rows"] = std::move(sel_rows);

			bool has_video = c->project && c->project->VideoProvider();
			o["video_loaded"] = has_video;
			if (has_video) {
				auto vp = c->project->VideoProvider();
				int frame = c->videoController ? c->videoController->GetFrameN() : 0;
				o["video_width"] = static_cast<int64_t>(vp->GetWidth());
				o["video_height"] = static_cast<int64_t>(vp->GetHeight());
				o["video_frame_count"] = static_cast<int64_t>(vp->GetFrameCount());
				o["video_frame"] = static_cast<int64_t>(frame);
				o["video_time_ms"] = static_cast<int64_t>(c->project->Timecodes().TimeAtFrame(frame));
				o["video_fps"] = c->project->Timecodes().FPS();
			}
			o["audio_loaded"] = static_cast<bool>(c->project && c->project->AudioProvider());

			json::Object ai_info;
			ai_info["base_url"] = OPT_GET("Tool/AI Analysis/Base URL")->GetString();
			ai_info["model"] = OPT_GET("Tool/AI Analysis/Model")->GetString();
			ai_info["target_language"] = OPT_GET("Tool/AI Analysis/Target Language")->GetString();
			o["ai"] = std::move(ai_info);
			return o;
		});
	}

	json::Object HandleLinesList(json::Object const& body) {
		int64_t from_row = std::max<int64_t>(1, json_get_int(body, "from", 1));
		int64_t to_row = json_get_int(body, "to", 0);
		int64_t limit = json_get_int(body, "limit", 500);
		std::string style_filter = json_get_string(body, "style");
		std::string search = boost::algorithm::to_lower_copy(json_get_string(body, "search"));
		bool include_comments = json_get_bool(body, "include_comments", true);
		bool selected_only = json_get_bool(body, "selected_only", false);

		return RunOnMain([=](Context *c) {
			auto const& sel = c->selectionController ? c->selectionController->GetSelectedSet() : Selection{};
			json::Array lines;
			int64_t row = 0;
			int64_t total_matched = 0;
			for (auto const& d : c->ass->Events) {
				++row;
				if (row < from_row) continue;
				if (to_row > 0 && row > to_row) break;
				if (!include_comments && d.Comment) continue;
				if (selected_only && sel.find(const_cast<AssDialogue*>(&d)) == sel.end()) continue;
				if (!style_filter.empty() && d.Style.get() != style_filter) continue;
				if (!search.empty()) {
					std::string hay = boost::algorithm::to_lower_copy(d.Text.get());
					if (hay.find(search) == std::string::npos) continue;
				}
				++total_matched;
				if (limit > 0 && static_cast<int64_t>(lines.size()) >= limit) continue;
				lines.push_back(dialogue_to_json(d, static_cast<int>(row)));
			}
			json::Object o;
			o["ok"] = true;
			o["total_lines"] = static_cast<int64_t>(c->ass->Events.size());
			o["matched"] = total_matched;
			o["lines"] = std::move(lines);
			return o;
		});
	}

	json::Object HandleLinesBatchEdit(json::Object& body) {
		if (!json_has(body, "ops"))
			return make_error("Missing 'ops' array.");
		json::Array ops;
		try { ops = std::move(static_cast<json::Array&>(body.at("ops"))); }
		catch (...) { return make_error("'ops' must be an array."); }
		std::string commit_msg = json_get_string(body, "commit_message", "CLI/MCP batch edit");

		return RunOnMain([ops_ptr = std::make_shared<json::Array>(std::move(ops)), commit_msg](Context *c) {
			int commit_flags = 0;
			int64_t updated = 0, inserted = 0, deleted = 0, shifted = 0;
			std::vector<AssDialogue*> to_delete;

			for (auto const& item : *ops_ptr) {
				json::Object const* op_ptr = nullptr;
				try { op_ptr = &static_cast<json::Object const&>(item); }
				catch (...) { continue; }
				auto const& op_obj = *op_ptr;
				std::string op = boost::algorithm::to_lower_copy(json_get_string(op_obj, "op"));

				if (op == "update") {
					auto *d = find_dialogue(c->ass.get(), json_get_int(op_obj, "id", 0), json_get_int(op_obj, "row", 0));
					if (!d) continue;
					if (json_has(op_obj, "text")) {
						d->Text = json_get_string(op_obj, "text");
						commit_flags |= AssFile::COMMIT_DIAG_TEXT;
					}
					if (json_has(op_obj, "start_ms")) {
						d->Start = agi::Time(static_cast<int>(std::max<int64_t>(0, json_get_int(op_obj, "start_ms", 0))));
						commit_flags |= AssFile::COMMIT_DIAG_TIME;
					}
					if (json_has(op_obj, "end_ms")) {
						d->End = agi::Time(static_cast<int>(std::max<int64_t>(0, json_get_int(op_obj, "end_ms", 0))));
						commit_flags |= AssFile::COMMIT_DIAG_TIME;
					}
					if (json_has(op_obj, "style")) {
						d->Style = json_get_string(op_obj, "style", "Default");
						commit_flags |= AssFile::COMMIT_DIAG_META;
					}
					if (json_has(op_obj, "actor")) {
						d->Actor = json_get_string(op_obj, "actor");
						commit_flags |= AssFile::COMMIT_DIAG_META;
					}
					if (json_has(op_obj, "effect")) {
						d->Effect = json_get_string(op_obj, "effect");
						commit_flags |= AssFile::COMMIT_DIAG_META;
					}
					if (json_has(op_obj, "layer")) {
						d->Layer = static_cast<int>(json_get_int(op_obj, "layer", 0));
						commit_flags |= AssFile::COMMIT_DIAG_META;
					}
					if (json_has(op_obj, "comment")) {
						d->Comment = json_get_bool(op_obj, "comment", false);
						commit_flags |= AssFile::COMMIT_DIAG_META;
					}
					++updated;
				}
				else if (op == "insert") {
					auto *d = new AssDialogue;
					d->Start = agi::Time(static_cast<int>(std::max<int64_t>(0, json_get_int(op_obj, "start_ms", 0))));
					d->End = agi::Time(static_cast<int>(std::max<int64_t>(static_cast<int>(d->Start), json_get_int(op_obj, "end_ms", static_cast<int>(d->Start) + 2000))));
					d->Style = json_get_string(op_obj, "style", "Default");
					d->Actor = json_get_string(op_obj, "actor");
					d->Effect = json_get_string(op_obj, "effect");
					d->Layer = static_cast<int>(json_get_int(op_obj, "layer", 0));
					d->Comment = json_get_bool(op_obj, "comment", false);
					d->Text = json_get_string(op_obj, "text");

					int64_t before_row = json_get_int(op_obj, "before_row", 0);
					if (before_row > 0) {
						auto it = c->ass->Events.begin();
						int64_t idx = 1;
						while (it != c->ass->Events.end() && idx < before_row) { ++it; ++idx; }
						c->ass->Events.insert(it, *d);
					}
					else {
						c->ass->Events.push_back(*d);
					}
					commit_flags |= AssFile::COMMIT_DIAG_ADDREM;
					++inserted;
				}
				else if (op == "delete") {
					auto *d = find_dialogue(c->ass.get(), json_get_int(op_obj, "id", 0), json_get_int(op_obj, "row", 0));
					if (d && std::find(to_delete.begin(), to_delete.end(), d) == to_delete.end())
						to_delete.push_back(d);
				}
				else if (op == "shift") {
					int64_t delta_ms = json_get_int(op_obj, "delta_ms", 0);
					bool sel_only = json_get_bool(op_obj, "selected_only", false);
					int64_t target_row = json_get_int(op_obj, "row", 0);
					int64_t target_id = json_get_int(op_obj, "id", 0);
					auto const& sel = c->selectionController ? c->selectionController->GetSelectedSet() : Selection{};
					int64_t idx = 0;
					for (auto& d : c->ass->Events) {
						++idx;
						if (target_id > 0 && d.Id != target_id) continue;
						if (target_row > 0 && idx != target_row) continue;
						if (sel_only && sel.find(&d) == sel.end()) continue;
						int64_t ns = std::max<int64_t>(0, static_cast<int64_t>(static_cast<int>(d.Start)) + delta_ms);
						int64_t ne = std::max<int64_t>(ns, static_cast<int64_t>(static_cast<int>(d.End)) + delta_ms);
						d.Start = agi::Time(static_cast<int>(ns));
						d.End = agi::Time(static_cast<int>(ne));
						++shifted;
					}
					if (shifted > 0)
						commit_flags |= AssFile::COMMIT_DIAG_TIME;
				}
			}

			for (auto *d : to_delete) {
				auto it = c->ass->iterator_to(*d);
				c->ass->Events.erase_and_dispose(it, [](AssDialogue *e) { delete e; });
				++deleted;
				commit_flags |= AssFile::COMMIT_DIAG_ADDREM;
			}

			if (commit_flags != 0)
				c->ass->Commit(to_wx(commit_msg), commit_flags);

			json::Object o;
			o["ok"] = true;
			o["updated"] = updated;
			o["inserted"] = inserted;
			o["deleted"] = deleted;
			o["shifted"] = shifted;
			o["line_count"] = static_cast<int64_t>(c->ass->Events.size());
			return o;
		});
	}

	json::Object HandleSelect(json::Object const& body) {
		int64_t active_row = json_get_int(body, "active_row", 0);
		std::vector<int64_t> rows;
		if (json_has(body, "rows")) {
			try {
				for (auto const& el : static_cast<json::Array const&>(body.at("rows"))) {
					rows.push_back(static_cast<json::Integer const&>(el));
				}
			} catch (...) {}
		}
		if (rows.empty() && active_row > 0)
			rows.push_back(active_row);

		return RunOnMain([rows = std::move(rows), active_row](Context *c) {
			if (!c->selectionController) return make_error("SelectionController unavailable.");
			Selection sel;
			AssDialogue *active = nullptr;
			int64_t idx = 0;
			for (auto& d : c->ass->Events) {
				++idx;
				if (std::find(rows.begin(), rows.end(), idx) != rows.end()) {
					sel.insert(&d);
					if (!active) active = &d;
				}
				if (idx == active_row) active = &d;
			}
			if (active) {
				c->selectionController->SetSelectionAndActive(std::move(sel), active);
			}
			json::Object o;
			o["ok"] = true;
			o["selected_count"] = static_cast<int64_t>(c->selectionController->GetSelectedSet().size());
			return o;
		});
	}

	json::Object HandleStylesList() {
		return RunOnMain([](Context *c) {
			json::Array arr;
			for (auto const& st : c->ass->Styles) {
				json::Object so;
				so["name"] = st.name;
				so["font"] = st.font;
				so["fontsize"] = st.fontsize;
				so["bold"] = st.bold;
				so["italic"] = st.italic;
				so["alignment"] = static_cast<int64_t>(st.alignment);
				so["outline_w"] = st.outline_w;
				so["shadow_w"] = st.shadow_w;
				so["primary"] = st.primary.GetAssStyleFormatted();
				so["secondary"] = st.secondary.GetAssStyleFormatted();
				so["outline"] = st.outline.GetAssStyleFormatted();
				so["shadow"] = st.shadow.GetAssStyleFormatted();
				arr.push_back(std::move(so));
			}
			json::Object o;
			o["ok"] = true;
			o["styles"] = std::move(arr);
			return o;
		});
	}

	json::Object HandleStyleUpsert(json::Object& body) {
		std::string name = json_get_string(body, "name");
		if (name.empty()) return make_error("Missing style 'name'.");
		auto body_ptr = std::make_shared<json::Object>(std::move(body));
		return RunOnMain([body_ptr, name](Context *c) {
			auto const& body = *body_ptr;
			AssStyle *st = c->ass->GetStyle(name);
			bool created = false;
			if (!st) {
				st = new AssStyle;
				st->name = name;
				c->ass->Styles.push_back(*st);
				created = true;
			}
			if (json_has(body, "font")) st->font = json_get_string(body, "font", st->font);
			if (json_has(body, "fontsize")) st->fontsize = json_get_double(body, "fontsize", st->fontsize);
			if (json_has(body, "bold")) st->bold = json_get_bool(body, "bold", st->bold);
			if (json_has(body, "italic")) st->italic = json_get_bool(body, "italic", st->italic);
			if (json_has(body, "alignment")) st->alignment = static_cast<int>(json_get_int(body, "alignment", st->alignment));
			if (json_has(body, "outline_w")) st->outline_w = json_get_double(body, "outline_w", st->outline_w);
			if (json_has(body, "shadow_w")) st->shadow_w = json_get_double(body, "shadow_w", st->shadow_w);
			if (json_has(body, "primary")) st->primary = agi::Color(json_get_string(body, "primary"));
			if (json_has(body, "secondary")) st->secondary = agi::Color(json_get_string(body, "secondary"));
			if (json_has(body, "outline")) st->outline = agi::Color(json_get_string(body, "outline"));
			if (json_has(body, "shadow")) st->shadow = agi::Color(json_get_string(body, "shadow"));
			st->UpdateData();
			c->ass->Commit(_("CLI/MCP style update"), AssFile::COMMIT_STYLES);
			json::Object o;
			o["ok"] = true;
			o["created"] = created;
			o["name"] = name;
			return o;
		});
	}

	json::Object HandleScriptInfoSet(json::Object& body) {
		auto body_ptr = std::make_shared<json::Object>(std::move(body));
		return RunOnMain([body_ptr](Context *c) {
			int64_t count = 0;
			for (auto const& [k, v] : *body_ptr) {
				try {
					std::string val = static_cast<json::String const&>(v);
					c->ass->SetScriptInfo(k, val);
					++count;
				} catch (...) {}
			}
			if (count > 0)
				c->ass->Commit(_("CLI/MCP script info update"), AssFile::COMMIT_SCRIPTINFO);
			json::Object o;
			o["ok"] = true;
			o["updated"] = count;
			return o;
		});
	}

	json::Object HandleFileOpen(json::Object const& body) {
		std::string path = json_get_string(body, "path");
		if (path.empty()) return make_error("Missing 'path'.");
		return RunOnMain([path](Context *c) {
			agi::fs::path p(path);
			if (!agi::fs::FileExists(p))
				return make_error("File does not exist: " + path);
			c->project->LoadList({p});
			json::Object o;
			o["ok"] = true;
			o["path"] = p.string();
			o["line_count"] = static_cast<int64_t>(c->ass->Events.size());
			return o;
		});
	}

	json::Object HandleFileSave(json::Object const& body) {
		std::string path = json_get_string(body, "path");
		std::string encoding = json_get_string(body, "encoding", "UTF-8");
		return RunOnMain([path, encoding](Context *c) {
			agi::fs::path target = path.empty() ? c->subsController->Filename() : agi::fs::path(path);
			if (target.empty())
				return make_error("No file path specified and current file is untitled.");
			std::string ext = boost::algorithm::to_lower_copy(target.extension().string());
			if (ext == ".ass" || ext == ".ssa") {
				c->subsController->Save(target, encoding.c_str());
			}
			else {
				const SubtitleFormat *writer = SubtitleFormat::GetWriter(target);
				writer->WriteFile(c->ass.get(), target, c->project->Timecodes(), encoding.c_str());
			}
			json::Object o;
			o["ok"] = true;
			o["path"] = target.string();
			return o;
		});
	}

	json::Object HandleUndoRedo(bool is_redo) {
		return RunOnMain([is_redo](Context *c) {
			if (!c->subsController) return make_error("SubsController unavailable.");
			if (is_redo) c->subsController->Redo();
			else c->subsController->Undo();
			json::Object o;
			o["ok"] = true;
			o["line_count"] = static_cast<int64_t>(c->ass->Events.size());
			return o;
		});
	}

	json::Object HandleVideoSeek(json::Object const& body) {
		bool has_frame = json_has(body, "frame");
		bool has_time = json_has(body, "time_ms");
		int frame = static_cast<int>(json_get_int(body, "frame", 0));
		int time_ms = static_cast<int>(json_get_int(body, "time_ms", 0));
		return RunOnMain([has_frame, has_time, frame, time_ms](Context *c) {
			if (!c->project || !c->project->VideoProvider())
				return make_error("No video is currently loaded.");
			if (has_frame)
				c->videoController->JumpToFrame(frame);
			else if (has_time)
				c->videoController->JumpToTime(time_ms);
			else
				return make_error("Provide 'frame' or 'time_ms'.");
			int cur = c->videoController->GetFrameN();
			json::Object o;
			o["ok"] = true;
			o["frame"] = static_cast<int64_t>(cur);
			o["time_ms"] = static_cast<int64_t>(c->project->Timecodes().TimeAtFrame(cur));
			return o;
		});
	}

	json::Object HandleVideoCapture(json::Object const& body) {
		std::string output_path = json_get_string(body, "output_path");
		bool has_frame = json_has(body, "frame");
		bool has_time = json_has(body, "time_ms");
		int req_frame = static_cast<int>(json_get_int(body, "frame", 0));
		int req_time = static_cast<int>(json_get_int(body, "time_ms", 0));
		bool raw = json_get_bool(body, "raw", false);
		bool subs_only = json_get_bool(body, "subs_only", false);

		return RunOnMain([=](Context *c) {
			if (!c->project || !c->project->VideoProvider())
				return make_error("No video is currently loaded.");
			if (has_frame) c->videoController->JumpToFrame(req_frame);
			else if (has_time) c->videoController->JumpToTime(req_time);

			int cur_frame = c->videoController->GetFrameN();
			int cur_ms = c->project->Timecodes().TimeAtFrame(cur_frame);
			wxImage img = subs_only
				? GetImageWithAlpha(c->project->VideoProvider()->GetSubtitles(cur_ms))
				: GetImage(*c->project->VideoProvider()->GetFrame(cur_frame, cur_ms, raw));

			if (!img.IsOk())
				return make_error("Failed to render video frame.");

			agi::fs::path out_p = output_path.empty()
				? (c->path->Decode("?temp") / ("aegisub_frame_" + std::to_string(cur_frame) + ".png"))
				: agi::fs::path(output_path);
			if (out_p.has_parent_path())
				agi::fs::CreateDirectory(out_p.parent_path());

			if (!img.SaveFile(to_wx(out_p.string()), wxBITMAP_TYPE_PNG))
				return make_error("Failed to save PNG file: " + out_p.string());

			json::Object o;
			o["ok"] = true;
			o["path"] = out_p.string();
			o["frame"] = static_cast<int64_t>(cur_frame);
			o["time_ms"] = static_cast<int64_t>(cur_ms);
			o["width"] = static_cast<int64_t>(img.GetWidth());
			o["height"] = static_cast<int64_t>(img.GetHeight());
			return o;
		});
	}

	json::Object HandleQaCheck(json::Object const& body) {
		double max_cps = json_get_double(body, "max_cps", 22.0);
		int64_t min_dur_ms = json_get_int(body, "min_dur_ms", 500);
		int64_t max_dur_ms = json_get_int(body, "max_dur_ms", 7000);
		bool check_overlaps = json_get_bool(body, "check_overlaps", true);

		return RunOnMain([=](Context *c) {
			json::Array issues;
			struct RowRef { int row; const AssDialogue *d; };
			std::vector<RowRef> active_rows;

			int row = 0;
			for (auto const& d : c->ass->Events) {
				++row;
				if (d.Comment) continue;
				int64_t dur = static_cast<int>(d.End) - static_cast<int>(d.Start);
				std::string stripped = d.GetStrippedText();
				boost::trim(stripped);

				auto push_issue = [&](std::string const& kind, std::string const& detail) {
					json::Object iss;
					iss["row"] = static_cast<int64_t>(row);
					iss["id"] = static_cast<int64_t>(d.Id);
					iss["kind"] = kind;
					iss["detail"] = detail;
					issues.push_back(std::move(iss));
				};

				if (stripped.empty())
					push_issue("empty_text", "Dialogue line has no visible text.");
				if (dur <= 0)
					push_issue("invalid_duration", "End time <= Start time (" + std::to_string(dur) + " ms).");
				else if (dur < min_dur_ms)
					push_issue("too_short", "Duration " + std::to_string(dur) + " ms < " + std::to_string(min_dur_ms) + " ms.");
				else if (dur > max_dur_ms)
					push_issue("too_long", "Duration " + std::to_string(dur) + " ms > " + std::to_string(max_dur_ms) + " ms.");

				if (dur > 0 && !stripped.empty()) {
					// UTF-8 codepoint count for accurate CJK + Latin CPS
					size_t chars = 0;
					for (unsigned char ch : stripped)
						if ((ch & 0xC0) != 0x80) ++chars;
					double cps = static_cast<double>(chars) * 1000.0 / static_cast<double>(dur);
					if (cps > max_cps) {
						char buf[64];
						std::snprintf(buf, sizeof(buf), "CPS %.1f > %.1f (%zu chars / %lld ms)", cps, max_cps, chars, static_cast<long long>(dur));
						push_issue("high_cps", buf);
					}
				}
				if (check_unbalanced_braces(d.Text.get()))
					push_issue("unbalanced_tags", "Unbalanced '{' or '}' in ASS override tags.");

				active_rows.push_back({row, &d});
			}

			if (check_overlaps && active_rows.size() > 1) {
				std::stable_sort(active_rows.begin(), active_rows.end(), [](RowRef const& a, RowRef const& b) {
					return a.d->Start < b.d->Start;
				});
				for (size_t i = 0; i + 1 < active_rows.size(); ++i) {
					if (active_rows[i].d->Style == active_rows[i + 1].d->Style
						&& active_rows[i].d->Actor == active_rows[i + 1].d->Actor
						&& active_rows[i].d->End > active_rows[i + 1].d->Start) {
						json::Object iss;
						iss["row"] = static_cast<int64_t>(active_rows[i].row);
						iss["id"] = static_cast<int64_t>(active_rows[i].d->Id);
						iss["kind"] = "overlap";
						iss["detail"] = "Overlaps with row " + std::to_string(active_rows[i + 1].row);
						issues.push_back(std::move(iss));
					}
				}
			}

			json::Object o;
			o["ok"] = true;
			o["issue_count"] = static_cast<int64_t>(issues.size());
			o["issues"] = std::move(issues);
			return o;
		});
	}

	json::Object HandleAiTranslate(json::Object const& body) {
		std::string target_lang = json_get_string(body, "target_language", "Simplified Chinese");
		std::string source_lang = json_get_string(body, "source_language", "Auto-detect");
		std::string base_url = json_get_string(body, "base_url");
		std::string model = json_get_string(body, "model");
		std::string api_key = json_get_string(body, "api_key");
		std::string output_mode_str = boost::algorithm::to_lower_copy(json_get_string(body, "output_mode", "replace"));
		std::string dual_style = json_get_string(body, "dual_style", "Default");
		std::string glossary = json_get_string(body, "glossary");
		bool preserve_tags = json_get_bool(body, "preserve_tags", true);
		bool selected_only = json_get_bool(body, "selected_only", false);
		bool dry_run = json_get_bool(body, "dry_run", false);
		int64_t batch_size = std::clamp<int64_t>(json_get_int(body, "batch_size", 20), 1, 50);

		struct RowItem { int id; std::string lead; std::string plain; std::string actor; };
		std::vector<RowItem> rows;
		std::string eff_url = base_url;
		std::string eff_model = model;
		double eff_temp = 0.7;
		int eff_max_tokens = 2048;
		bool eff_thinking = false;

		auto snap = RunOnMain([&](Context *c) {
			if (eff_url.empty()) eff_url = OPT_GET("Tool/AI Analysis/Base URL")->GetString();
			if (eff_model.empty()) eff_model = OPT_GET("Tool/AI Analysis/Model")->GetString();
			eff_model = agi::ai::SanitizeModelId(eff_model);
			eff_temp = OPT_GET("Tool/AI Analysis/Temperature")->GetDouble();
			eff_max_tokens = std::max(1200, static_cast<int>(OPT_GET("Tool/AI Analysis/Max Tokens")->GetInt()));
			eff_thinking = OPT_GET("Tool/AI Analysis/Thinking")->GetBool();

			auto const& sel = c->selectionController ? c->selectionController->GetSelectedSet() : Selection{};
			for (auto const& d : c->ass->Events) {
				if (d.Comment) continue;
				if (selected_only && sel.find(const_cast<AssDialogue*>(&d)) == sel.end()) continue;
				std::string lead, plain;
				bool seen_plain = false;
				for (auto const& blk : d.ParseTags()) {
					if ((blk->GetType() == AssBlockType::OVERRIDE || blk->GetType() == AssBlockType::COMMENT) && !seen_plain && preserve_tags)
						lead += blk->GetText();
					else if (blk->GetType() == AssBlockType::PLAIN) {
						seen_plain = true;
						plain += blk->GetText();
					}
				}
				boost::trim(plain);
				if (!plain.empty())
					rows.push_back({d.Id, std::move(lead), std::move(plain), d.Actor.get()});
			}
			json::Object o;
			o["ok"] = true;
			return o;
		});
		if (!json_get_bool(snap, "ok", false)) return snap;
		if (rows.empty()) return make_error("No translatable lines found.");

		std::map<int, std::string> translated;
		bool any_fallback = false;
		std::string fallback_notes;

		for (size_t off = 0; off < rows.size(); off += static_cast<size_t>(batch_size)) {
			size_t end = std::min(rows.size(), off + static_cast<size_t>(batch_size));
			std::ostringstream up;
			up << "Source language: " << source_lang << "\nTarget language: " << target_lang << "\nTranslate ONLY these lines and return STRICT JSON {\"translations\":[{\"id\":1,\"text\":\"...\"}]}:\n[";
			for (size_t i = off; i < end; ++i) {
				if (i > off) up << ",";
				up << "{\"id\":" << rows[i].id << ",\"text\":\"" << agi::ai::JsonEscape(rows[i].plain) << "\"}";
			}
			up << "]";

			std::string sys = "You are a professional subtitle translator. Translate each item into " + target_lang
				+ ". Return STRICT JSON ONLY: {\"translations\":[{\"id\":123,\"text\":\"...\"}]}.";
			if (!glossary.empty()) sys += "\nGlossary: " + glossary;

			agi::ai::ChatRequest req;
			req.base_url = eff_url;
			req.api_key = api_key;
			req.model = eff_model;
			req.temperature = eff_temp;
			req.max_tokens = eff_max_tokens;
			req.thinking = eff_thinking;
			req.json_mode = true;
			req.strip_thinking_tags = true;
			req.timeout_seconds = 120;
			req.messages = { { "system", sys }, { "user", up.str() } };

			agi::ai::ChatResponse resp;
			std::string err;
			if (!agi::ai::ChatCompletion(req, resp, err))
				return make_error(err);

			if (resp.used_compat_fallback) {
				any_fallback = true;
				fallback_notes += resp.compat_note;
			}

			// Parse JSON {"translations":[{"id":...,"text":...}]}
			std::string cleaned = resp.content;
			boost::trim(cleaned);
			if (cleaned.rfind("```", 0) == 0) {
				size_t nl = cleaned.find('\n');
				if (nl != std::string::npos) cleaned.erase(0, nl + 1);
				size_t ef = cleaned.rfind("```");
				if (ef != std::string::npos) cleaned.erase(ef);
			}
			size_t s0 = cleaned.find('{'), s1 = cleaned.rfind('}');
			if (s0 != std::string::npos && s1 != std::string::npos && s1 > s0)
				cleaned = cleaned.substr(s0, s1 - s0 + 1);

			try {
				std::istringstream iss(cleaned);
				json::UnknownElement root;
				json::Reader::Read(root, iss);
				auto const& ro = static_cast<json::Object const&>(root);
				auto const& arr = static_cast<json::Array const&>(ro.at("translations"));
				for (auto const& el : arr) {
					auto const& item = static_cast<json::Object const&>(el);
					int id = static_cast<int>(json_get_int(item, "id", -1));
					std::string txt = json_get_string(item, "text");
					if (txt.empty()) txt = json_get_string(item, "translation");
					boost::replace_all(txt, "\r\n", "\\N");
					boost::replace_all(txt, "\n", "\\N");
					boost::trim(txt);
					if (id >= 0 && !txt.empty())
						translated[id] = std::move(txt);
				}
			} catch (...) {
				return make_error("Failed to parse AI translation JSON: " + resp.content.substr(0, 300));
			}
		}

		if (dry_run) {
			json::Array preview;
			for (auto const& r : rows) {
				auto it = translated.find(r.id);
				json::Object po;
				po["id"] = static_cast<int64_t>(r.id);
				po["original"] = r.plain;
				po["translation"] = it != translated.end() ? it->second : "";
				preview.push_back(std::move(po));
			}
			json::Object o;
			o["ok"] = true;
			o["dry_run"] = true;
			o["translated_count"] = static_cast<int64_t>(translated.size());
			o["used_compat_fallback"] = any_fallback;
			o["compat_note"] = fallback_notes;
			o["results"] = std::move(preview);
			return o;
		}

		return RunOnMain([&](Context *c) {
			std::map<int, RowItem const*> by_id;
			for (auto const& r : rows) by_id[r.id] = &r;

			int64_t applied = 0;
			bool is_dual = (output_mode_str == "dual_track" || output_mode_str == "dual");
			for (auto it = c->ass->Events.begin(); it != c->ass->Events.end(); ) {
				auto cur = it++;
				auto tr = translated.find(cur->Id);
				if (tr == translated.end()) continue;
				auto mi = by_id.find(cur->Id);
				std::string lead = (preserve_tags && mi != by_id.end()) ? mi->second->lead : "";
				std::string orig = mi != by_id.end() ? mi->second->plain : cur->GetStrippedText();

				if (output_mode_str == "bilingual_trans_top")
					cur->Text = lead + tr->second + "\\N" + orig;
				else if (output_mode_str == "bilingual_orig_top")
					cur->Text = lead + orig + "\\N" + tr->second;
				else if (is_dual) {
					auto dup = new AssDialogue(*cur);
					dup->Id = 0;
					dup->SyncUid = 0;
					if (!dual_style.empty()) dup->Style = dual_style;
					if (dup->Actor.get().empty()) dup->Actor = "translation";
					dup->Text = lead + tr->second;
					c->ass->Events.insert(it, *dup);
				}
				else
					cur->Text = lead + tr->second;
				++applied;
			}
			if (applied > 0) {
				c->ass->Commit(_("AI translate subtitles"), is_dual
					? (AssFile::COMMIT_DIAG_ADDREM | AssFile::COMMIT_DIAG_FULL)
					: AssFile::COMMIT_DIAG_TEXT);
			}
			json::Object o;
			o["ok"] = true;
			o["applied"] = applied;
			o["used_compat_fallback"] = any_fallback;
			o["compat_note"] = fallback_notes;
			o["line_count"] = static_cast<int64_t>(c->ass->Events.size());
			return o;
		});
	}

	http::response<http::string_body> RouteRequest(http::request<http::string_body> const& req) {
		auto make_resp = [&](http::status st, json::Object payload) {
			http::response<http::string_body> res{st, req.version()};
			res.set(http::field::server, "Aegisub-ControlBridge");
			res.set(http::field::content_type, "application/json; charset=utf-8");
			res.keep_alive(false);
			res.body() = serialize_json(std::move(payload));
			res.prepare_payload();
			return res;
		};

		std::string target(req.target());
		if (target == "/health") {
			json::Object o;
			o["ok"] = true;
			o["app"] = "Aegisub";
			o["auth_required"] = true;
			o["pid"] = static_cast<int64_t>(AEGISUB_GETPID());
			return make_resp(http::status::ok, std::move(o));
		}

		// Bearer token check
		std::string expected = "Bearer " + token;
		auto auth_it = req.find(http::field::authorization);
		if (auth_it == req.end() || std::string(auth_it->value()) != expected)
			return make_resp(http::status::unauthorized, make_error("Unauthorized: missing or invalid Bearer token."));

		json::Object body;
		if (!req.body().empty()) {
			try {
				std::istringstream iss(req.body());
				json::UnknownElement parsed;
				json::Reader::Read(parsed, iss);
				body = std::move(static_cast<json::Object&>(parsed));
			} catch (...) {
				return make_resp(http::status::bad_request, make_error("Invalid JSON request body."));
			}
		}

		json::Object result;
		if (target == "/api/status") result = HandleStatus();
		else if (target == "/api/lines/list") result = HandleLinesList(body);
		else if (target == "/api/lines/batch_edit") result = HandleLinesBatchEdit(body);
		else if (target == "/api/lines/select") result = HandleSelect(body);
		else if (target == "/api/styles/list") result = HandleStylesList();
		else if (target == "/api/styles/upsert") result = HandleStyleUpsert(body);
		else if (target == "/api/script_info/set") result = HandleScriptInfoSet(body);
		else if (target == "/api/file/open") result = HandleFileOpen(body);
		else if (target == "/api/file/save") result = HandleFileSave(body);
		else if (target == "/api/undo") result = HandleUndoRedo(false);
		else if (target == "/api/redo") result = HandleUndoRedo(true);
		else if (target == "/api/video/seek") result = HandleVideoSeek(body);
		else if (target == "/api/video/capture") result = HandleVideoCapture(body);
		else if (target == "/api/qa/check") result = HandleQaCheck(body);
		else if (target == "/api/ai/translate") result = HandleAiTranslate(body);
		else return make_resp(http::status::not_found, make_error("Unknown endpoint: " + target));

		bool ok = json_get_bool(result, "ok", false);
		return make_resp(ok ? http::status::ok : http::status::bad_request, std::move(result));
	}

	void HandleClient(tcp::socket sock) {
		try {
			beast::flat_buffer buf;
			http::request_parser<http::string_body> parser;
			parser.body_limit(16 * 1024 * 1024);
			beast::error_code ec;
			http::read(sock, buf, parser, ec);
			if (ec) return;
			auto res = RouteRequest(parser.get());
			http::write(sock, res, ec);
			sock.shutdown(tcp::socket::shutdown_send, ec);
		} catch (...) {}
	}

	void DoAccept() {
		if (!acceptor || stopping.load()) return;
		auto self = shared_from_this();
		acceptor->async_accept([self](beast::error_code ec, tcp::socket sock) {
			if (!ec && !self->stopping.load()) {
				// Spawn short-lived detached worker per request so slow calls (like AI translate)
				// never block concurrent status/health polls.
				std::thread([self, s = std::move(sock)]() mutable {
					self->HandleClient(std::move(s));
				}).detach();
			}
			if (!self->stopping.load())
				self->DoAccept();
		});
	}

	void WriteInfoFile() {
		if (!context || !context->path) return;
		try {
			agi::fs::path target_path;
#ifdef _WIN32
			char *env_buf = nullptr;
			size_t env_len = 0;
			if (_dupenv_s(&env_buf, &env_len, "AEGISUB_CONTROL_FILE") == 0 && env_buf) {
				if (*env_buf) target_path = agi::fs::path(env_buf);
				std::free(env_buf);
			}
#else
			if (const char *env_val = std::getenv("AEGISUB_CONTROL_FILE"); env_val && *env_val)
				target_path = agi::fs::path(env_val);
#endif
			if (!target_path.empty()) {
				if (target_path.has_parent_path())
					agi::fs::CreateDirectory(target_path.parent_path());
				info_path = target_path;
			}
			else {
				auto user_dir = context->path->Decode("?user");
				agi::fs::CreateDirectory(user_dir);
				info_path = user_dir / "control_bridge.json";
			}

			json::Object info;
			info["pid"] = static_cast<int64_t>(AEGISUB_GETPID());
			info["port"] = static_cast<int64_t>(port);
			info["host"] = "127.0.0.1";
			info["url"] = "http://127.0.0.1:" + std::to_string(port);
			info["token"] = token;
			info["version"] = std::string(GetAegisubLongVersionString());

			std::ofstream ofs(info_path, std::ios::binary | std::ios::trunc);
			if (ofs) {
				ofs << serialize_json(std::move(info));
				ofs.close();
			}
		} catch (...) {}
	}

	void RemoveInfoFile() {
		if (info_path.empty()) return;
		try {
			// Only remove if it still belongs to our PID
			if (agi::fs::FileExists(info_path)) {
				std::ifstream ifs(info_path, std::ios::binary);
				json::UnknownElement parsed;
				json::Reader::Read(parsed, ifs);
				ifs.close();
				auto const& o = static_cast<json::Object const&>(parsed);
				if (json_get_int(o, "pid", -1) == static_cast<int64_t>(AEGISUB_GETPID()))
					agi::fs::Remove(info_path);
			}
		} catch (...) {}
	}
};

ControlBridge::ControlBridge(Context *context)
: impl(std::make_shared<Impl>(context))
{
}

ControlBridge::~ControlBridge() {
	Stop();
}

bool ControlBridge::Start(uint16_t preferred_port) {
	if (impl->running.load()) return true;
	impl->stopping.store(false);
	impl->token = generate_random_token();

	try {
		impl->ioc.restart();
		tcp::endpoint ep(asio::ip::make_address_v4("127.0.0.1"), preferred_port);
		impl->acceptor = std::make_unique<tcp::acceptor>(impl->ioc);
		impl->acceptor->open(ep.protocol());
		impl->acceptor->set_option(asio::socket_base::reuse_address(true));
		impl->acceptor->bind(ep);
		impl->acceptor->listen(asio::socket_base::max_listen_connections);
		impl->port = impl->acceptor->local_endpoint().port();
		impl->running.store(true);
		impl->WriteInfoFile();
		impl->DoAccept();
		impl->worker = std::thread([p = impl.get()] {
			try { p->ioc.run(); } catch (...) {}
		});
		LOG_I("control_bridge") << "Local control bridge listening on http://127.0.0.1:" << impl->port;
		return true;
	}
	catch (std::exception const& e) {
		LOG_E("control_bridge") << "Failed to start local control bridge: " << e.what();
		impl->running.store(false);
		return false;
	}
}

void ControlBridge::Stop() {
	if (!impl) return;
	impl->stopping.store(true);
	if (impl->acceptor) {
		beast::error_code ec;
		impl->acceptor->close(ec);
	}
	impl->ioc.stop();
	if (impl->worker.joinable())
		impl->worker.join();
	impl->acceptor.reset();
	impl->RemoveInfoFile();
	impl->running.store(false);
	impl->port = 0;
}

bool ControlBridge::IsRunning() const { return impl && impl->running.load(); }
uint16_t ControlBridge::Port() const { return impl ? impl->port : 0; }
std::string ControlBridge::Token() const { return impl ? impl->token : std::string(); }
std::string ControlBridge::InfoFilePath() const { return impl ? impl->info_path.string() : std::string(); }
std::string ControlBridge::BaseUrl() const {
	if (!IsRunning()) return {};
	return "http://127.0.0.1:" + std::to_string(impl->port);
}

} // namespace agi

void ShowControlBridgeDialog(agi::Context *c) {
	if (!c || !c->controlBridge) return;

	wxDialog dlg(c->parent, -1, _("Local Control Bridge (CLI / MCP)"), wxDefaultPosition, c->parent ? c->parent->FromDIP(wxSize(680, 460)) : wxSize(680, 460), wxDEFAULT_DIALOG_STYLE | wxRESIZE_BORDER);

	auto *enabled_cb = new wxCheckBox(&dlg, -1, _("Enable local loopback control bridge (127.0.0.1 only)"));
	enabled_cb->SetValue(OPT_GET("Tool/Control Bridge/Enabled")->GetBool());

	auto *port_spin = new wxSpinCtrl(&dlg, -1, "", wxDefaultPosition, wxDefaultSize, wxSP_ARROW_KEYS, 0, 65535,
		static_cast<int>(OPT_GET("Tool/Control Bridge/Port")->GetInt()));

	auto *status_lbl = new wxStaticText(&dlg, -1, "");
	auto *snippet = new wxTextCtrl(&dlg, -1, "", wxDefaultPosition, wxDefaultSize, wxTE_MULTILINE | wxTE_READONLY);

	auto refresh = [&]() {
		bool running = c->controlBridge->IsRunning();
		if (running) {
			status_lbl->SetLabel(wxString::Format(_("Running on %s  |  Discovery file: %s"),
				to_wx(c->controlBridge->BaseUrl()), to_wx(c->controlBridge->InfoFilePath())));
		}
		else {
			status_lbl->SetLabel(_("Stopped (CLI/MCP live GUI control disabled)."));
		}

		std::string mcp_json =
			"{\n"
			"  \"mcpServers\": {\n"
			"    \"aegisub\": {\n"
			"      \"command\": \"aegisub-cli\",\n"
			"      \"args\": [\"mcp\"]\n"
			"    }\n"
			"  }\n"
			"}\n\n"
			"# CLI examples:\n"
			"#   aegisub-cli status\n"
			"#   aegisub-cli lines list --from 1 --to 20\n"
			"#   aegisub-cli lines shift --ms 150\n"
			"#   aegisub-cli qa\n"
			"#   aegisub-cli capture --output frame.png\n"
			"#   aegisub-cli convert input.ttml output.ass\n";
		snippet->SetValue(to_wx(mcp_json));
	};

	auto *apply_btn = new wxButton(&dlg, -1, _("Apply / Restart Bridge"));
	auto *copy_btn = new wxButton(&dlg, -1, _("Copy MCP Config"));
	auto *close_btn = new wxButton(&dlg, wxID_CLOSE, _("Close"));

	auto *port_row = new wxBoxSizer(wxHORIZONTAL);
	port_row->Add(new wxStaticText(&dlg, -1, _("Preferred port (0 = auto):")), wxSizerFlags().Center().Border(wxRIGHT, 6));
	port_row->Add(port_spin, wxSizerFlags(0).Center());

	auto *btn_row = new wxBoxSizer(wxHORIZONTAL);
	btn_row->Add(apply_btn, wxSizerFlags().Border(wxRIGHT, 6));
	btn_row->Add(copy_btn, wxSizerFlags().Border(wxRIGHT, 6));
	btn_row->AddStretchSpacer();
	btn_row->Add(close_btn);

	auto *main = new wxBoxSizer(wxVERTICAL);
	main->Add(enabled_cb, wxSizerFlags().Expand().Border());
	main->Add(port_row, wxSizerFlags().Expand().Border(wxLEFT | wxRIGHT | wxBOTTOM));
	main->Add(status_lbl, wxSizerFlags().Expand().Border(wxLEFT | wxRIGHT | wxBOTTOM));
	main->Add(new wxStaticText(&dlg, -1, _("MCP & CLI quick setup:")), wxSizerFlags().Border(wxLEFT | wxRIGHT));
	main->Add(snippet, wxSizerFlags(1).Expand().Border(wxLEFT | wxRIGHT | wxBOTTOM));
	main->Add(btn_row, wxSizerFlags().Expand().Border(wxLEFT | wxRIGHT | wxBOTTOM));
	dlg.SetSizer(main);
	dlg.CenterOnParent();
	refresh();

	apply_btn->Bind(wxEVT_BUTTON, [&](wxCommandEvent&) {
		bool want = enabled_cb->GetValue();
		int port = port_spin->GetValue();
		OPT_SET("Tool/Control Bridge/Enabled")->SetBool(want);
		OPT_SET("Tool/Control Bridge/Port")->SetInt(port);
		c->controlBridge->Stop();
		if (want)
			c->controlBridge->Start(static_cast<uint16_t>(std::clamp(port, 0, 65535)));
		refresh();
	});
	copy_btn->Bind(wxEVT_BUTTON, [&](wxCommandEvent&) {
		if (wxTheClipboard->Open()) {
			wxTheClipboard->SetData(new wxTextDataObject(snippet->GetValue()));
			wxTheClipboard->Close();
		}
	});
	dlg.Bind(wxEVT_BUTTON, [&](wxCommandEvent&) { dlg.EndModal(wxID_CLOSE); }, wxID_CLOSE);
	dlg.ShowModal();
}
