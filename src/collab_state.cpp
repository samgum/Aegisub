#include "collab_state.h"

#include "ass_dialogue.h"
#include "ass_file.h"
#include "ass_info.h"
#include "ass_style.h"

#include <libaegisub/collab/crypto.h>

#include <algorithm>
#include <sstream>
#include <unordered_set>

namespace agi::collab {
namespace {

uint64_t make_uid(uint32_t peer_id, uint64_t &seq) {
	++seq;
	return (uint64_t(peer_id & 0xFFFFFFu) << 40) | (seq & 0xFFFFFFFFFFull);
}

void apply_fields_to_dialogue(AssDialogue &d, DialogueSnapshot const& s, uint32_t mask) {
	if (mask & FIELD_COMMENT)   d.Comment = s.comment;
	if (mask & FIELD_LAYER)     d.Layer = s.layer;
	if (mask & FIELD_MARGIN)    d.Margin = s.margin;
	if (mask & FIELD_START)     d.Start = s.start_ms;
	if (mask & FIELD_END)       d.End = s.end_ms;
	if (mask & FIELD_STYLE)     d.Style = s.style;
	if (mask & FIELD_ACTOR)     d.Actor = s.actor;
	if (mask & FIELD_EFFECT)    d.Effect = s.effect;
	if (mask & FIELD_TEXT)      d.Text = s.text;
	if (mask & FIELD_EXTRADATA) d.ExtradataIds = s.extradata_ids;
}

void apply_fields_to_snapshot(DialogueSnapshot &dst, DialogueSnapshot const& src, uint32_t mask) {
	if (mask & FIELD_COMMENT)   dst.comment = src.comment;
	if (mask & FIELD_LAYER)     dst.layer = src.layer;
	if (mask & FIELD_MARGIN)    dst.margin = src.margin;
	if (mask & FIELD_START)     dst.start_ms = src.start_ms;
	if (mask & FIELD_END)       dst.end_ms = src.end_ms;
	if (mask & FIELD_STYLE)     dst.style = src.style;
	if (mask & FIELD_ACTOR)     dst.actor = src.actor;
	if (mask & FIELD_EFFECT)    dst.effect = src.effect;
	if (mask & FIELD_TEXT)      dst.text = src.text;
	if (mask & FIELD_EXTRADATA) dst.extradata_ids = src.extradata_ids;
}

uint32_t diff_dialogue_fields(DialogueSnapshot const& a, DialogueSnapshot const& b) {
	uint32_t mask = FIELD_NONE;
	if (a.comment != b.comment) mask |= FIELD_COMMENT;
	if (a.layer != b.layer) mask |= FIELD_LAYER;
	if (a.margin != b.margin) mask |= FIELD_MARGIN;
	if (a.start_ms != b.start_ms) mask |= FIELD_START;
	if (a.end_ms != b.end_ms) mask |= FIELD_END;
	if (a.style != b.style) mask |= FIELD_STYLE;
	if (a.actor != b.actor) mask |= FIELD_ACTOR;
	if (a.effect != b.effect) mask |= FIELD_EFFECT;
	if (a.text != b.text) mask |= FIELD_TEXT;
	if (a.extradata_ids != b.extradata_ids) mask |= FIELD_EXTRADATA;
	return mask;
}

json::Object serialize_dialogue(DialogueSnapshot const& d) {
	json::Object o;
	o["uid"] = std::to_string(d.uid);
	o["comment"] = d.comment;
	o["layer"] = int64_t(d.layer);
	json::Array m;
	m.push_back(int64_t(d.margin[0]));
	m.push_back(int64_t(d.margin[1]));
	m.push_back(int64_t(d.margin[2]));
	o["margin"] = std::move(m);
	o["start"] = int64_t(d.start_ms);
	o["end"] = int64_t(d.end_ms);
	o["style"] = d.style;
	o["actor"] = d.actor;
	o["effect"] = d.effect;
	o["text"] = d.text;
	if (!d.extradata_ids.empty()) {
		json::Array ed;
		for (auto id : d.extradata_ids) ed.push_back(int64_t(id));
		o["ed"] = std::move(ed);
	}
	return o;
}

uint64_t read_u64(json::Object const& o, const char *key) {
	auto it = o.find(key);
	if (it == o.end()) return 0;
	try {
		return std::stoull(static_cast<std::string const&>(static_cast<json::String const&>(it->second)));
	} catch (...) {
		try {
			return static_cast<uint64_t>(static_cast<int64_t>(static_cast<json::Integer const&>(it->second)));
		} catch (...) {
			return 0;
		}
	}
}

int64_t read_i64(json::Object const& o, const char *key, int64_t def = 0) {
	auto it = o.find(key);
	if (it == o.end()) return def;
	try { return static_cast<int64_t>(static_cast<json::Integer const&>(it->second)); }
	catch (...) { return def; }
}

std::string read_str(json::Object const& o, const char *key) {
	auto it = o.find(key);
	if (it == o.end()) return {};
	try { return static_cast<std::string const&>(static_cast<json::String const&>(it->second)); }
	catch (...) { return {}; }
}

bool read_bool(json::Object const& o, const char *key, bool def = false) {
	auto it = o.find(key);
	if (it == o.end()) return def;
	try { return static_cast<bool>(static_cast<json::Boolean const&>(it->second)); }
	catch (...) { return def; }
}

DialogueSnapshot deserialize_dialogue(json::Object const& o) {
	DialogueSnapshot d;
	d.uid = read_u64(o, "uid");
	d.comment = read_bool(o, "comment");
	d.layer = static_cast<int>(read_i64(o, "layer"));
	if (auto it = o.find("margin"); it != o.end()) {
		try {
			auto const& arr = static_cast<json::Array const&>(it->second);
			for (size_t i = 0; i < std::min<size_t>(3, arr.size()); ++i)
				d.margin[i] = static_cast<int>(static_cast<int64_t>(static_cast<json::Integer const&>(arr[i])));
		} catch (...) {}
	}
	d.start_ms = static_cast<int>(read_i64(o, "start"));
	d.end_ms = static_cast<int>(read_i64(o, "end", 5000));
	d.style = read_str(o, "style");
	if (d.style.empty()) d.style = "Default";
	d.actor = read_str(o, "actor");
	d.effect = read_str(o, "effect");
	d.text = read_str(o, "text");
	if (auto it = o.find("ed"); it != o.end()) {
		try {
			auto const& arr = static_cast<json::Array const&>(it->second);
			for (auto const& el : arr)
				d.extradata_ids.push_back(static_cast<uint32_t>(static_cast<int64_t>(static_cast<json::Integer const&>(el))));
		} catch (...) {}
	}
	return d;
}

} // namespace

void EnsureSyncUids(AssFile &ass, uint32_t local_peer_id, uint64_t &local_seq) {
	std::unordered_set<uint64_t> seen;
	seen.reserve(ass.Events.size());
	for (auto &line : ass.Events) {
		if (line.SyncUid == 0 || !seen.insert(line.SyncUid).second) {
			line.SyncUid = make_uid(local_peer_id, local_seq);
			seen.insert(line.SyncUid);
		}
	}
}

DialogueSnapshot SnapshotFromDialogue(AssDialogue const& d) {
	DialogueSnapshot s;
	s.uid = d.SyncUid;
	s.comment = d.Comment;
	s.layer = d.Layer;
	s.margin = d.Margin;
	s.start_ms = static_cast<int>(d.Start);
	s.end_ms = static_cast<int>(d.End);
	s.style = d.Style.get();
	s.actor = d.Actor.get();
	s.effect = d.Effect.get();
	s.text = d.Text.get();
	s.extradata_ids = d.ExtradataIds.get();
	return s;
}

SyncShadowState CaptureShadow(AssFile const& ass) {
	SyncShadowState sh;
	sh.info.reserve(ass.Info.size());
	for (auto const& i : ass.Info)
		sh.info.emplace_back(i.Key(), i.Value());
	sh.styles_raw.reserve(ass.Styles.size());
	for (auto const& st : ass.Styles)
		sh.styles_raw.push_back(st.GetEntryData());
	sh.line_order.reserve(ass.Events.size());
	sh.lines.reserve(ass.Events.size());
	for (auto const& d : ass.Events) {
		sh.line_order.push_back(d.SyncUid);
		sh.lines[d.SyncUid] = SnapshotFromDialogue(d);
	}
	sh.extradata.reserve(ass.Extradata.size());
	for (auto const& e : ass.Extradata)
		sh.extradata.push_back({e.id, e.key, e.value});
	sh.next_extradata_id = ass.next_extradata_id;
	return sh;
}

std::vector<SyncOp> DiffAssFile(SyncShadowState const& shadow,
                                AssFile const& current,
                                int commit_type,
                                const AssDialogue *single_line) {
	std::vector<SyncOp> ops;

	// Fast path: single-line in-place field edit
	if (single_line && single_line->SyncUid != 0 &&
	    commit_type != AssFile::COMMIT_NEW &&
	    (commit_type & (AssFile::COMMIT_DIAG_ADDREM | AssFile::COMMIT_ORDER | AssFile::COMMIT_STYLES | AssFile::COMMIT_SCRIPTINFO | AssFile::COMMIT_EXTRADATA)) == 0) {
		auto it = shadow.lines.find(single_line->SyncUid);
		if (it != shadow.lines.end()) {
			auto cur = SnapshotFromDialogue(*single_line);
			uint32_t mask = diff_dialogue_fields(it->second, cur);
			if (mask != FIELD_NONE) {
				SyncOp op;
				op.kind = SyncOpKind::LinePatch;
				op.uid = cur.uid;
				op.field_mask = mask;
				op.line = std::move(cur);
				ops.push_back(std::move(op));
			}
			return ops;
		}
	}

	// 1. Script Info
	if (commit_type == AssFile::COMMIT_NEW || (commit_type & AssFile::COMMIT_SCRIPTINFO)) {
		std::vector<std::pair<std::string, std::string>> cur_info;
		cur_info.reserve(current.Info.size());
		for (auto const& i : current.Info) cur_info.emplace_back(i.Key(), i.Value());
		if (cur_info != shadow.info) {
			SyncOp op;
			op.kind = SyncOpKind::InfoReplace;
			op.info = std::move(cur_info);
			ops.push_back(std::move(op));
		}
	}

	// 2. Styles
	if (commit_type == AssFile::COMMIT_NEW || (commit_type & AssFile::COMMIT_STYLES)) {
		std::vector<std::string> cur_styles;
		cur_styles.reserve(current.Styles.size());
		for (auto const& st : current.Styles) cur_styles.push_back(st.GetEntryData());
		if (cur_styles != shadow.styles_raw) {
			SyncOp op;
			op.kind = SyncOpKind::StylesReplace;
			op.styles_raw = std::move(cur_styles);
			ops.push_back(std::move(op));
		}
	}

	// 3. Extradata
	if (commit_type == AssFile::COMMIT_NEW || (commit_type & AssFile::COMMIT_EXTRADATA)) {
		std::vector<ExtradataSnapshot> cur_ed;
		cur_ed.reserve(current.Extradata.size());
		for (auto const& e : current.Extradata) cur_ed.push_back({e.id, e.key, e.value});
		if (cur_ed != shadow.extradata || current.next_extradata_id != shadow.next_extradata_id) {
			SyncOp op;
			op.kind = SyncOpKind::ExtradataReplace;
			op.extradata = std::move(cur_ed);
			op.next_extradata_id = current.next_extradata_id;
			ops.push_back(std::move(op));
		}
	}

	// 4. Events: deletions, insertions, patches, reordering
	std::unordered_set<uint64_t> cur_uids;
	cur_uids.reserve(current.Events.size());
	std::vector<uint64_t> cur_order;
	cur_order.reserve(current.Events.size());
	for (auto const& d : current.Events) {
		cur_uids.insert(d.SyncUid);
		cur_order.push_back(d.SyncUid);
	}

	// Deleted lines
	for (uint64_t old_uid : shadow.line_order) {
		if (!cur_uids.count(old_uid)) {
			SyncOp op;
			op.kind = SyncOpKind::LineDelete;
			op.uid = old_uid;
			ops.push_back(std::move(op));
		}
	}

	// Inserted or patched lines
	uint64_t prev_uid = 0;
	bool had_insert_or_delete = !ops.empty();
	for (auto const& d : current.Events) {
		auto it = shadow.lines.find(d.SyncUid);
		auto snap = SnapshotFromDialogue(d);
		if (it == shadow.lines.end()) {
			SyncOp op;
			op.kind = SyncOpKind::LineInsert;
			op.uid = snap.uid;
			op.after_uid = prev_uid;
			op.field_mask = FIELD_ALL;
			op.line = std::move(snap);
			ops.push_back(std::move(op));
			had_insert_or_delete = true;
		} else {
			uint32_t mask = diff_dialogue_fields(it->second, snap);
			if (mask != FIELD_NONE) {
				SyncOp op;
				op.kind = SyncOpKind::LinePatch;
				op.uid = snap.uid;
				op.field_mask = mask;
				op.line = std::move(snap);
				ops.push_back(std::move(op));
			}
		}
		prev_uid = d.SyncUid;
	}

	// Check if remaining relative order changed
	if (commit_type == AssFile::COMMIT_NEW || (commit_type & AssFile::COMMIT_ORDER) || had_insert_or_delete) {
		std::vector<uint64_t> old_surviving;
		old_surviving.reserve(shadow.line_order.size());
		for (uint64_t u : shadow.line_order) {
			if (cur_uids.count(u)) old_surviving.push_back(u);
		}
		std::vector<uint64_t> new_surviving;
		new_surviving.reserve(cur_order.size());
		for (uint64_t u : cur_order) {
			if (shadow.lines.count(u)) new_surviving.push_back(u);
		}
		if (old_surviving != new_surviving) {
			SyncOp op;
			op.kind = SyncOpKind::LineOrder;
			op.order = std::move(cur_order);
			ops.push_back(std::move(op));
		}
	}

	return ops;
}

std::vector<SyncOp> ComputeInverseOps(SyncShadowState const& before_shadow,
                                      std::vector<SyncOp> const& forward_ops) {
	std::vector<SyncOp> inv;
	inv.reserve(forward_ops.size());
	for (auto it = forward_ops.rbegin(); it != forward_ops.rend(); ++it) {
		auto const& op = *it;
		switch (op.kind) {
		case SyncOpKind::LineInsert: {
			SyncOp rev;
			rev.kind = SyncOpKind::LineDelete;
			rev.uid = op.uid;
			inv.push_back(std::move(rev));
			break;
		}
		case SyncOpKind::LineDelete: {
			if (auto lit = before_shadow.lines.find(op.uid); lit != before_shadow.lines.end()) {
				SyncOp rev;
				rev.kind = SyncOpKind::LineInsert;
				rev.uid = op.uid;
				rev.field_mask = FIELD_ALL;
				rev.line = lit->second;
				// Find predecessor in before_shadow.line_order
				uint64_t prev = 0;
				for (uint64_t u : before_shadow.line_order) {
					if (u == op.uid) break;
					prev = u;
				}
				rev.after_uid = prev;
				inv.push_back(std::move(rev));
			}
			break;
		}
		case SyncOpKind::LinePatch: {
			if (auto lit = before_shadow.lines.find(op.uid); lit != before_shadow.lines.end()) {
				SyncOp rev;
				rev.kind = SyncOpKind::LinePatch;
				rev.uid = op.uid;
				rev.field_mask = op.field_mask;
				rev.line = lit->second;
				inv.push_back(std::move(rev));
			}
			break;
		}
		case SyncOpKind::LineOrder: {
			SyncOp rev;
			rev.kind = SyncOpKind::LineOrder;
			rev.order = before_shadow.line_order;
			inv.push_back(std::move(rev));
			break;
		}
		case SyncOpKind::StylesReplace: {
			SyncOp rev;
			rev.kind = SyncOpKind::StylesReplace;
			rev.styles_raw = before_shadow.styles_raw;
			inv.push_back(std::move(rev));
			break;
		}
		case SyncOpKind::InfoReplace: {
			SyncOp rev;
			rev.kind = SyncOpKind::InfoReplace;
			rev.info = before_shadow.info;
			inv.push_back(std::move(rev));
			break;
		}
		case SyncOpKind::ExtradataReplace: {
			SyncOp rev;
			rev.kind = SyncOpKind::ExtradataReplace;
			rev.extradata = before_shadow.extradata;
			rev.next_extradata_id = before_shadow.next_extradata_id;
			inv.push_back(std::move(rev));
			break;
		}
		}
	}
	return inv;
}

int ApplyOpsToAssFile(AssFile &ass,
                      SyncShadowState &shadow,
                      std::vector<SyncOp> const& ops,
                      AssFile *keep_alive) {
	int commit_type = 0;

	std::unordered_map<uint64_t, AssDialogue *> by_uid;
	by_uid.reserve(ass.Events.size());
	for (auto &d : ass.Events)
		by_uid[d.SyncUid] = &d;

	for (auto const& op : ops) {
		switch (op.kind) {
		case SyncOpKind::InfoReplace: {
			ass.Info.clear();
			for (auto const& kv : op.info)
				ass.Info.emplace_back(kv.first, kv.second);
			shadow.info = op.info;
			commit_type |= AssFile::COMMIT_SCRIPTINFO;
			break;
		}
		case SyncOpKind::StylesReplace: {
			if (keep_alive)
				keep_alive->Styles.splice(keep_alive->Styles.end(), ass.Styles);
			else
				ass.Styles.clear_and_dispose([](AssStyle *s) { delete s; });
			for (auto const& raw : op.styles_raw)
				ass.Styles.push_back(*new AssStyle(raw));
			if (ass.Styles.empty())
				ass.Styles.push_back(*new AssStyle);
			shadow.styles_raw = op.styles_raw;
			commit_type |= AssFile::COMMIT_STYLES;
			break;
		}
		case SyncOpKind::ExtradataReplace: {
			ass.Extradata.clear();
			for (auto const& e : op.extradata)
				ass.Extradata.push_back(ExtradataEntry{e.id, e.key, e.value});
			ass.next_extradata_id = op.next_extradata_id;
			shadow.extradata = op.extradata;
			shadow.next_extradata_id = op.next_extradata_id;
			commit_type |= AssFile::COMMIT_EXTRADATA;
			break;
		}
		case SyncOpKind::LineDelete: {
			if (auto it = by_uid.find(op.uid); it != by_uid.end()) {
				AssDialogue *ptr = it->second;
				if (keep_alive)
					keep_alive->Events.splice(keep_alive->Events.end(), ass.Events, ass.iterator_to(*ptr));
				else
					ass.Events.erase_and_dispose(ass.iterator_to(*ptr), [](AssDialogue *p) { delete p; });
				by_uid.erase(it);
				shadow.lines.erase(op.uid);
				shadow.line_order.erase(std::remove(shadow.line_order.begin(), shadow.line_order.end(), op.uid), shadow.line_order.end());
				commit_type |= AssFile::COMMIT_DIAG_ADDREM;
			}
			break;
		}
		case SyncOpKind::LineInsert: {
			if (by_uid.count(op.uid)) {
				// Already present -> apply as patch
				apply_fields_to_dialogue(*by_uid[op.uid], op.line, FIELD_ALL);
				shadow.lines[op.uid] = op.line;
				commit_type |= AssFile::COMMIT_DIAG_FULL;
				break;
			}
			auto *node = new AssDialogue();
			node->SyncUid = op.uid;
			apply_fields_to_dialogue(*node, op.line, FIELD_ALL);

			auto pos = ass.Events.end();
			if (op.after_uid == 0) {
				pos = ass.Events.begin();
			} else if (auto ait = by_uid.find(op.after_uid); ait != by_uid.end()) {
				pos = std::next(ass.iterator_to(*ait->second));
			}
			ass.Events.insert(pos, *node);
			by_uid[op.uid] = node;
			shadow.lines[op.uid] = op.line;
			if (op.after_uid == 0) {
				shadow.line_order.insert(shadow.line_order.begin(), op.uid);
			} else {
				auto oit = std::find(shadow.line_order.begin(), shadow.line_order.end(), op.after_uid);
				if (oit != shadow.line_order.end())
					shadow.line_order.insert(std::next(oit), op.uid);
				else
					shadow.line_order.push_back(op.uid);
			}
			commit_type |= AssFile::COMMIT_DIAG_ADDREM;
			break;
		}
		case SyncOpKind::LinePatch: {
			if (auto it = by_uid.find(op.uid); it != by_uid.end()) {
				apply_fields_to_dialogue(*it->second, op.line, op.field_mask);
				apply_fields_to_snapshot(shadow.lines[op.uid], op.line, op.field_mask);
				if (op.field_mask & FIELD_TEXT) commit_type |= AssFile::COMMIT_DIAG_TEXT;
				if (op.field_mask & (FIELD_START | FIELD_END)) commit_type |= AssFile::COMMIT_DIAG_TIME;
				if (op.field_mask & (FIELD_COMMENT | FIELD_LAYER | FIELD_MARGIN | FIELD_STYLE | FIELD_ACTOR | FIELD_EFFECT | FIELD_EXTRADATA))
					commit_type |= AssFile::COMMIT_DIAG_META;
			}
			break;
		}
		case SyncOpKind::LineOrder: {
			EntryList<AssDialogue> reordered;
			std::vector<uint64_t> new_order;
			new_order.reserve(ass.Events.size());
			for (uint64_t u : op.order) {
				if (auto it = by_uid.find(u); it != by_uid.end()) {
					auto eit = ass.iterator_to(*it->second);
					if (eit != ass.Events.end()) {
						reordered.splice(reordered.end(), ass.Events, eit);
						new_order.push_back(u);
					}
				}
			}
			// Append any remaining lines not listed in op.order (concurrent inserts)
			while (!ass.Events.empty()) {
				uint64_t u = ass.Events.front().SyncUid;
				reordered.splice(reordered.end(), ass.Events, ass.Events.begin());
				new_order.push_back(u);
			}
			ass.Events.swap(reordered);
			shadow.line_order = std::move(new_order);
			commit_type |= AssFile::COMMIT_ORDER;
			break;
		}
		}
	}

	if (ass.Events.empty()) {
		auto *blank = new AssDialogue();
		ass.Events.push_back(*blank);
	}
	int row = 0;
	for (auto &d : ass.Events)
		d.Row = row++;

	return commit_type;
}

void ApplyFullSnapshotToAssFile(AssFile &ass,
                                SyncShadowState &shadow,
                                SyncShadowState const& incoming,
                                AssFile *keep_alive) {
	ass.Info.clear();
	for (auto const& kv : incoming.info)
		ass.Info.emplace_back(kv.first, kv.second);

	if (keep_alive)
		keep_alive->Styles.splice(keep_alive->Styles.end(), ass.Styles);
	else
		ass.Styles.clear_and_dispose([](AssStyle *s) { delete s; });
	for (auto const& raw : incoming.styles_raw)
		ass.Styles.push_back(*new AssStyle(raw));
	if (ass.Styles.empty())
		ass.Styles.push_back(*new AssStyle);

	ass.Extradata.clear();
	for (auto const& e : incoming.extradata)
		ass.Extradata.push_back(ExtradataEntry{e.id, e.key, e.value});
	ass.next_extradata_id = incoming.next_extradata_id;

	if (keep_alive)
		keep_alive->Events.splice(keep_alive->Events.end(), ass.Events);
	else
		ass.Events.clear_and_dispose([](AssDialogue *d) { delete d; });
	int row = 0;
	for (uint64_t uid : incoming.line_order) {
		auto it = incoming.lines.find(uid);
		if (it == incoming.lines.end()) continue;
		auto *d = new AssDialogue();
		d->SyncUid = uid;
		d->Row = row++;
		apply_fields_to_dialogue(*d, it->second, FIELD_ALL);
		ass.Events.push_back(*d);
	}
	if (ass.Events.empty()) {
		auto *d = new AssDialogue();
		d->Row = 0;
		ass.Events.push_back(*d);
	}
	shadow = incoming;
}

std::string ComputeDocumentHash(SyncShadowState const& shadow) {
	std::ostringstream ss;
	for (auto const& kv : shadow.info)
		ss << "I:" << kv.first << "=" << kv.second << "\n";
	for (auto const& st : shadow.styles_raw)
		ss << "S:" << st << "\n";
	for (uint64_t uid : shadow.line_order) {
		auto it = shadow.lines.find(uid);
		if (it == shadow.lines.end()) continue;
		auto const& d = it->second;
		ss << "D:" << uid << "|" << d.comment << "|" << d.layer << "|"
		   << d.margin[0] << "," << d.margin[1] << "," << d.margin[2] << "|"
		   << d.start_ms << "|" << d.end_ms << "|" << d.style << "|"
		   << d.actor << "|" << d.effect << "|" << d.text << "\n";
	}
	return Sha256Hex(ss.str());
}

json::Array SerializeOps(std::vector<SyncOp> const& ops) {
	json::Array arr;
	for (auto const& op : ops) {
		json::Object o;
		switch (op.kind) {
		case SyncOpKind::LineInsert:
			o["k"] = "ins";
			o["uid"] = std::to_string(op.uid);
			o["after"] = std::to_string(op.after_uid);
			o["line"] = serialize_dialogue(op.line);
			break;
		case SyncOpKind::LineDelete:
			o["k"] = "del";
			o["uid"] = std::to_string(op.uid);
			break;
		case SyncOpKind::LinePatch:
			o["k"] = "pat";
			o["uid"] = std::to_string(op.uid);
			o["mask"] = int64_t(op.field_mask);
			o["line"] = serialize_dialogue(op.line);
			break;
		case SyncOpKind::LineOrder: {
			o["k"] = "ord";
			json::Array ord;
			for (uint64_t u : op.order) ord.push_back(std::to_string(u));
			o["order"] = std::move(ord);
			break;
		}
		case SyncOpKind::StylesReplace: {
			o["k"] = "sty";
			json::Array st;
			for (auto const& s : op.styles_raw) st.push_back(s);
			o["styles"] = std::move(st);
			break;
		}
		case SyncOpKind::InfoReplace: {
			o["k"] = "inf";
			json::Array inf;
			for (auto const& kv : op.info) {
				json::Array p;
				p.push_back(kv.first);
				p.push_back(kv.second);
				inf.push_back(std::move(p));
			}
			o["info"] = std::move(inf);
			break;
		}
		case SyncOpKind::ExtradataReplace: {
			o["k"] = "ext";
			o["next_id"] = int64_t(op.next_extradata_id);
			json::Array ed;
			for (auto const& e : op.extradata) {
				json::Object eo;
				eo["id"] = int64_t(e.id);
				eo["key"] = e.key;
				eo["val"] = e.value;
				ed.push_back(std::move(eo));
			}
			o["ed"] = std::move(ed);
			break;
		}
		}
		arr.push_back(std::move(o));
	}
	return arr;
}

std::vector<SyncOp> DeserializeOps(json::Array const& arr) {
	std::vector<SyncOp> ops;
	for (auto const& el : arr) {
		try {
			auto const& o = static_cast<json::Object const&>(el);
			std::string k = read_str(o, "k");
			SyncOp op;
			if (k == "ins") {
				op.kind = SyncOpKind::LineInsert;
				op.uid = read_u64(o, "uid");
				op.after_uid = read_u64(o, "after");
				op.field_mask = FIELD_ALL;
				if (auto it = o.find("line"); it != o.end())
					op.line = deserialize_dialogue(static_cast<json::Object const&>(it->second));
				op.line.uid = op.uid;
				ops.push_back(std::move(op));
			} else if (k == "del") {
				op.kind = SyncOpKind::LineDelete;
				op.uid = read_u64(o, "uid");
				ops.push_back(std::move(op));
			} else if (k == "pat") {
				op.kind = SyncOpKind::LinePatch;
				op.uid = read_u64(o, "uid");
				op.field_mask = static_cast<uint32_t>(read_i64(o, "mask"));
				if (auto it = o.find("line"); it != o.end())
					op.line = deserialize_dialogue(static_cast<json::Object const&>(it->second));
				op.line.uid = op.uid;
				ops.push_back(std::move(op));
			} else if (k == "ord") {
				op.kind = SyncOpKind::LineOrder;
				if (auto it = o.find("order"); it != o.end()) {
					for (auto const& u : static_cast<json::Array const&>(it->second))
						op.order.push_back(std::stoull(static_cast<std::string const&>(static_cast<json::String const&>(u))));
				}
				ops.push_back(std::move(op));
			} else if (k == "sty") {
				op.kind = SyncOpKind::StylesReplace;
				if (auto it = o.find("styles"); it != o.end()) {
					for (auto const& s : static_cast<json::Array const&>(it->second))
						op.styles_raw.push_back(static_cast<std::string const&>(static_cast<json::String const&>(s)));
				}
				ops.push_back(std::move(op));
			} else if (k == "inf") {
				op.kind = SyncOpKind::InfoReplace;
				if (auto it = o.find("info"); it != o.end()) {
					for (auto const& pair_el : static_cast<json::Array const&>(it->second)) {
						auto const& p = static_cast<json::Array const&>(pair_el);
						if (p.size() == 2) {
							op.info.emplace_back(
								static_cast<std::string const&>(static_cast<json::String const&>(p[0])),
								static_cast<std::string const&>(static_cast<json::String const&>(p[1]))
							);
						}
					}
				}
				ops.push_back(std::move(op));
			} else if (k == "ext") {
				op.kind = SyncOpKind::ExtradataReplace;
				op.next_extradata_id = static_cast<uint32_t>(read_i64(o, "next_id"));
				if (auto it = o.find("ed"); it != o.end()) {
					for (auto const& ed_el : static_cast<json::Array const&>(it->second)) {
						auto const& eo = static_cast<json::Object const&>(ed_el);
						op.extradata.push_back({static_cast<uint32_t>(read_i64(eo, "id")), read_str(eo, "key"), read_str(eo, "val")});
					}
				}
				ops.push_back(std::move(op));
			}
		} catch (...) {}
	}
	return ops;
}

json::Object SerializeShadow(SyncShadowState const& shadow) {
	json::Object o;
	json::Array inf;
	for (auto const& kv : shadow.info) {
		json::Array p; p.push_back(kv.first); p.push_back(kv.second);
		inf.push_back(std::move(p));
	}
	o["info"] = std::move(inf);

	json::Array st;
	for (auto const& s : shadow.styles_raw) st.push_back(s);
	o["styles"] = std::move(st);

	json::Array ev;
	for (uint64_t uid : shadow.line_order) {
		if (auto it = shadow.lines.find(uid); it != shadow.lines.end())
			ev.push_back(serialize_dialogue(it->second));
	}
	o["events"] = std::move(ev);

	json::Array ed;
	for (auto const& e : shadow.extradata) {
		json::Object eo;
		eo["id"] = int64_t(e.id); eo["key"] = e.key; eo["val"] = e.value;
		ed.push_back(std::move(eo));
	}
	o["extradata"] = std::move(ed);
	o["next_ed_id"] = int64_t(shadow.next_extradata_id);
	return o;
}

SyncShadowState DeserializeShadow(json::Object const& o) {
	SyncShadowState sh;
	if (auto it = o.find("info"); it != o.end()) {
		try {
			for (auto const& pair_el : static_cast<json::Array const&>(it->second)) {
				auto const& p = static_cast<json::Array const&>(pair_el);
				if (p.size() == 2) {
					sh.info.emplace_back(
						static_cast<std::string const&>(static_cast<json::String const&>(p[0])),
						static_cast<std::string const&>(static_cast<json::String const&>(p[1]))
					);
				}
			}
		} catch (...) {}
	}
	if (auto it = o.find("styles"); it != o.end()) {
		try {
			for (auto const& s : static_cast<json::Array const&>(it->second))
				sh.styles_raw.push_back(static_cast<std::string const&>(static_cast<json::String const&>(s)));
		} catch (...) {}
	}
	if (auto it = o.find("events"); it != o.end()) {
		try {
			for (auto const& ev : static_cast<json::Array const&>(it->second)) {
				auto d = deserialize_dialogue(static_cast<json::Object const&>(ev));
				sh.line_order.push_back(d.uid);
				sh.lines[d.uid] = std::move(d);
			}
		} catch (...) {}
	}
	if (auto it = o.find("extradata"); it != o.end()) {
		try {
			for (auto const& ed_el : static_cast<json::Array const&>(it->second)) {
				auto const& eo = static_cast<json::Object const&>(ed_el);
				sh.extradata.push_back({static_cast<uint32_t>(read_i64(eo, "id")), read_str(eo, "key"), read_str(eo, "val")});
			}
		} catch (...) {}
	}
	sh.next_extradata_id = static_cast<uint32_t>(read_i64(o, "next_ed_id"));
	return sh;
}

} // namespace agi::collab
