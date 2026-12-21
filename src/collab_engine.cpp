// Copyright (c) 2026
//
// Permission to use, copy, modify, and distribute this software for any
// purpose with or without fee is hereby granted, provided that the above
// copyright notice and this permission notice appear in all copies.

#include "collab_engine.h"

#include <algorithm>
#include <unordered_set>

namespace agi::collab {
namespace {

void apply_fields_shadow(DialogueSnapshot &dst, DialogueSnapshot const& src, uint32_t mask) {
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

bool fields_equal_on_mask(DialogueSnapshot const& a, DialogueSnapshot const& b, uint32_t mask) {
	if ((mask & FIELD_COMMENT) && a.comment != b.comment) return false;
	if ((mask & FIELD_LAYER) && a.layer != b.layer) return false;
	if ((mask & FIELD_MARGIN) && a.margin != b.margin) return false;
	if ((mask & FIELD_START) && a.start_ms != b.start_ms) return false;
	if ((mask & FIELD_END) && a.end_ms != b.end_ms) return false;
	if ((mask & FIELD_STYLE) && a.style != b.style) return false;
	if ((mask & FIELD_ACTOR) && a.actor != b.actor) return false;
	if ((mask & FIELD_EFFECT) && a.effect != b.effect) return false;
	if ((mask & FIELD_TEXT) && a.text != b.text) return false;
	if ((mask & FIELD_EXTRADATA) && a.extradata_ids != b.extradata_ids) return false;
	return true;
}

std::string clip_preview(std::string const& s, size_t max_len = 80) {
	return s.size() <= max_len ? s : (s.substr(0, max_len) + "...");
}

std::string format_snapshot_preview(DialogueSnapshot const& d, uint32_t mask) {
	if (mask & FIELD_TEXT)
		return clip_preview(d.text);
	if (mask & (FIELD_START | FIELD_END))
		return std::to_string(d.start_ms) + "ms-" + std::to_string(d.end_ms) + "ms";
	if (mask & FIELD_STYLE)
		return d.style;
	if (mask & FIELD_LAYER)
		return "Layer " + std::to_string(d.layer);
	if (mask & FIELD_ACTOR)
		return d.actor;
	return clip_preview(d.text);
}

int role_failover_priority(Role r) {
	switch (r) {
		case Role::Host: return 4;
		case Role::CoHost: return 3;
		case Role::Editor:
		case Role::Translator:
		case Role::Timer:
			return 2;
		case Role::Viewer:
		default:
			return 1;
	}
}

} // namespace

void ApplyOpsToShadow(SyncShadowState &shadow, std::vector<SyncOp> const& ops) {
	for (auto const& op : ops) {
		switch (op.kind) {
		case SyncOpKind::LineInsert: {
			if (shadow.lines.find(op.uid) != shadow.lines.end())
				break;
			DialogueSnapshot copy = op.line;
			copy.uid = op.uid;
			shadow.lines[op.uid] = copy;
			if (op.after_uid == 0) {
				shadow.line_order.insert(shadow.line_order.begin(), op.uid);
			} else {
				auto it = std::find(shadow.line_order.begin(), shadow.line_order.end(), op.after_uid);
				if (it != shadow.line_order.end())
					shadow.line_order.insert(it + 1, op.uid);
				else
					shadow.line_order.push_back(op.uid);
			}
			break;
		}
		case SyncOpKind::LineDelete: {
			shadow.lines.erase(op.uid);
			shadow.line_order.erase(
				std::remove(shadow.line_order.begin(), shadow.line_order.end(), op.uid),
				shadow.line_order.end());
			break;
		}
		case SyncOpKind::LinePatch: {
			auto it = shadow.lines.find(op.uid);
			if (it != shadow.lines.end())
				apply_fields_shadow(it->second, op.line, op.field_mask);
			break;
		}
		case SyncOpKind::LineOrder: {
			std::vector<uint64_t> next_order;
			next_order.reserve(shadow.line_order.size());
			std::unordered_set<uint64_t> placed;
			for (uint64_t u : op.order) {
				if (shadow.lines.find(u) != shadow.lines.end() && placed.insert(u).second)
					next_order.push_back(u);
			}
			for (uint64_t u : shadow.line_order) {
				if (shadow.lines.find(u) != shadow.lines.end() && placed.insert(u).second)
					next_order.push_back(u);
			}
			shadow.line_order = std::move(next_order);
			break;
		}
		case SyncOpKind::StylesReplace:
			shadow.styles_raw = op.styles_raw;
			break;
		case SyncOpKind::InfoReplace:
			shadow.info = op.info;
			break;
		case SyncOpKind::ExtradataReplace:
			shadow.extradata = op.extradata;
			shadow.next_extradata_id = op.next_extradata_id;
			break;
		}
	}
}

std::string DescribeFieldMask(uint32_t field_mask) {
	std::vector<std::string> parts;
	if (field_mask & FIELD_TEXT) parts.push_back("Text");
	if (field_mask & (FIELD_START | FIELD_END)) parts.push_back("Timing");
	if (field_mask & FIELD_STYLE) parts.push_back("Style");
	if (field_mask & FIELD_LAYER) parts.push_back("Layer");
	if (field_mask & FIELD_COMMENT) parts.push_back("Comment");
	if (field_mask & FIELD_MARGIN) parts.push_back("Margin");
	if (field_mask & FIELD_ACTOR) parts.push_back("Actor");
	if (field_mask & FIELD_EFFECT) parts.push_back("Effect");
	if (field_mask & FIELD_EXTRADATA) parts.push_back("Extradata");
	std::string out;
	for (size_t i = 0; i < parts.size(); ++i) {
		if (i > 0) out += ", ";
		out += parts[i];
	}
	return out.empty() ? "Fields" : out;
}

bool ValidateOpsAgainstPolicyAndLocks(
	PeerIdentity const& member,
	RoomPolicy const& policy,
	std::unordered_map<uint64_t, uint32_t> const& line_locks,
	std::vector<SyncOp> const& ops,
	std::string &reason_out)
{
	size_t line_count = ops.size();
	for (auto const& op : ops) {
		OpPermissionKind pk = OpPermissionKind::EditMeta;
		switch (op.kind) {
		case SyncOpKind::LineInsert:
		case SyncOpKind::LineDelete:
			pk = OpPermissionKind::AddDelLines;
			break;
		case SyncOpKind::LineOrder:
			pk = OpPermissionKind::ReorderLines;
			break;
		case SyncOpKind::StylesReplace:
			pk = OpPermissionKind::EditStyles;
			break;
		case SyncOpKind::InfoReplace:
			pk = OpPermissionKind::EditScriptInfo;
			break;
		case SyncOpKind::ExtradataReplace:
			pk = OpPermissionKind::EditMeta;
			break;
		case SyncOpKind::LinePatch: {
			if (op.field_mask & FIELD_TEXT) {
				auto r = CheckOpAllowed(member.role, member.perm_mask, OpPermissionKind::EditText, line_count, policy);
				if (!r.allowed) { reason_out = r.reason; return false; }
			}
			if (op.field_mask & (FIELD_START | FIELD_END)) {
				auto r = CheckOpAllowed(member.role, member.perm_mask, OpPermissionKind::EditTime, line_count, policy);
				if (!r.allowed) { reason_out = r.reason; return false; }
			}
			if (op.field_mask & (FIELD_COMMENT | FIELD_LAYER | FIELD_MARGIN | FIELD_STYLE | FIELD_ACTOR | FIELD_EFFECT | FIELD_EXTRADATA)) {
				auto r = CheckOpAllowed(member.role, member.perm_mask, OpPermissionKind::EditMeta, line_count, policy);
				if (!r.allowed) { reason_out = r.reason; return false; }
			}
			if (auto lit = line_locks.find(op.uid); lit != line_locks.end()) {
				if (!CanModifyLockedLine(member.peer_id, member.role, member.perm_mask, lit->second)) {
					reason_out = "Line is locked by another collaborator";
					return false;
				}
			}
			continue;
		}
		}
		auto r = CheckOpAllowed(member.role, member.perm_mask, pk, line_count, policy);
		if (!r.allowed) {
			reason_out = r.reason;
			return false;
		}
		if (op.kind == SyncOpKind::LineDelete) {
			if (auto lit = line_locks.find(op.uid); lit != line_locks.end()) {
				if (!CanModifyLockedLine(member.peer_id, member.role, member.perm_mask, lit->second)) {
					reason_out = "Cannot delete a line locked by another collaborator";
					return false;
				}
			}
		}
	}
	return true;
}

MergeResolution ResolveProposalWith3WayMerge(
	SyncShadowState const& current_shadow,
	uint64_t current_rev,
	std::deque<RevisionRecord> const& rev_history,
	PeerIdentity const& proposer,
	RoomPolicy const& policy,
	std::unordered_map<uint64_t, uint32_t> const& line_locks,
	uint64_t base_rev,
	std::vector<SyncOp> const& proposed_ops)
{
	MergeResolution res;
	if (proposed_ops.empty()) {
		res.accepted = true;
		return res;
	}

	// Step 1: Mandatory permission & line-lock enforcement
	std::string deny_reason;
	if (!ValidateOpsAgainstPolicyAndLocks(proposer, policy, line_locks, proposed_ops, deny_reason)) {
		res.accepted = false;
		res.conflict_kind = ConflictKind::PermissionOrLockDenied;
		res.reason = deny_reason;
		return res;
	}

	// Step 2: Fast-path when client is up-to-date (or legacy client with base_rev == 0)
	if (base_rev == 0 || base_rev >= current_rev) {
		res.accepted = true;
		res.resolved_ops = proposed_ops;
		return res;
	}

	// Step 3: Check whether revision history still covers (base_rev, current_rev]
	if (rev_history.empty() || rev_history.front().rev > base_rev + 1) {
		res.accepted = false;
		res.conflict_kind = ConflictKind::StaleBaseRev;
		res.reason = "Your local revision (" + std::to_string(base_rev)
			+ ") is too far behind host revision (" + std::to_string(current_rev)
			+ "); resyncing latest document.";
		return res;
	}

	// Collect intervening edits made by OTHER peers in (base_rev, current_rev]
	struct LineIntervening {
		uint32_t touched_fields = FIELD_NONE;
		bool deleted = false;
		uint32_t last_author = 0;
		uint64_t last_rev = 0;
	};
	std::unordered_map<uint64_t, LineIntervening> by_line;
	bool other_reordered = false;
	bool other_styles = false;
	bool other_info = false;
	bool other_extradata = false;
	uint32_t other_table_author = 0;
	uint64_t other_table_rev = 0;
	bool any_other_commit = false;

	for (auto const& rec : rev_history) {
		if (rec.rev <= base_rev) continue;
		if (rec.author_peer_id == proposer.peer_id) continue;
		any_other_commit = true;
		for (auto const& iop : rec.ops) {
			switch (iop.kind) {
			case SyncOpKind::LinePatch: {
				auto &st = by_line[iop.uid];
				st.touched_fields |= iop.field_mask;
				st.last_author = rec.author_peer_id;
				st.last_rev = rec.rev;
				break;
			}
			case SyncOpKind::LineDelete: {
				auto &st = by_line[iop.uid];
				st.deleted = true;
				st.last_author = rec.author_peer_id;
				st.last_rev = rec.rev;
				break;
			}
			case SyncOpKind::LineOrder:
				other_reordered = true;
				other_table_author = rec.author_peer_id;
				other_table_rev = rec.rev;
				break;
			case SyncOpKind::StylesReplace:
				other_styles = true;
				other_table_author = rec.author_peer_id;
				other_table_rev = rec.rev;
				break;
			case SyncOpKind::InfoReplace:
				other_info = true;
				other_table_author = rec.author_peer_id;
				other_table_rev = rec.rev;
				break;
			case SyncOpKind::ExtradataReplace:
				other_extradata = true;
				other_table_author = rec.author_peer_id;
				other_table_rev = rec.rev;
				break;
			case SyncOpKind::LineInsert:
				break;
			}
		}
	}

	if (!any_other_commit) {
		res.accepted = true;
		res.resolved_ops = proposed_ops;
		return res;
	}

	// Step 4: Evaluate each proposed op with field-level 3-way merge & conflict detection
	std::vector<SyncOp> merged_ops;
	merged_ops.reserve(proposed_ops.size());
	bool did_merge = false;

	for (auto const& op : proposed_ops) {
		switch (op.kind) {
		case SyncOpKind::LinePatch: {
			auto cur_it = current_shadow.lines.find(op.uid);
			auto inv_it = by_line.find(op.uid);
			if (cur_it == current_shadow.lines.end()) {
				res.conflict_kind = ConflictKind::DeletedRemotely;
				FieldConflict fc;
				fc.uid = op.uid;
				fc.conflicting_fields = op.field_mask;
				if (inv_it != by_line.end()) {
					fc.other_author_id = inv_it->second.last_author;
					fc.other_rev = inv_it->second.last_rev;
				}
				fc.local_preview = format_snapshot_preview(op.line, op.field_mask);
				fc.remote_preview = "(deleted)";
				res.conflicts.push_back(std::move(fc));
				res.reason = "Conflict: line was deleted by another collaborator before your edit arrived.";
				return res;
			}

			if (inv_it != by_line.end()) {
				uint32_t overlap = op.field_mask & inv_it->second.touched_fields;
				if (overlap == FIELD_NONE) {
					// Disjoint fields modified concurrently -> lossless 3-way merge!
					did_merge = true;
					merged_ops.push_back(op);
				} else if (fields_equal_on_mask(cur_it->second, op.line, overlap)) {
					// Convergent identical edit on overlapping fields -> strip redundant bits, keep disjoint bits
					uint32_t remaining = op.field_mask & ~overlap;
					did_merge = true;
					if (remaining != FIELD_NONE) {
						SyncOp narrowed = op;
						narrowed.field_mask = remaining;
						merged_ops.push_back(std::move(narrowed));
					}
				} else {
					// Genuine same-field concurrent conflict! Do NOT silently overwrite.
					res.conflict_kind = ConflictKind::SameFieldConcurrentEdit;
					FieldConflict fc;
					fc.uid = op.uid;
					fc.conflicting_fields = overlap;
					fc.other_author_id = inv_it->second.last_author;
					fc.other_rev = inv_it->second.last_rev;
					fc.local_preview = format_snapshot_preview(op.line, overlap);
					fc.remote_preview = format_snapshot_preview(cur_it->second, overlap);
					res.reason = "Edit conflict on " + DescribeFieldMask(overlap)
						+ " (rev #" + std::to_string(fc.other_rev)
						+ " by Peer #" + std::to_string(fc.other_author_id)
						+ "): remote=\"" + fc.remote_preview
						+ "\" vs yours=\"" + fc.local_preview + "\"";
					res.conflicts.push_back(std::move(fc));
					return res;
				}
			} else {
				merged_ops.push_back(op);
			}
			break;
		}
		case SyncOpKind::LineDelete: {
			auto inv_it = by_line.find(op.uid);
			if (inv_it != by_line.end() && inv_it->second.touched_fields != FIELD_NONE && !inv_it->second.deleted) {
				res.conflict_kind = ConflictKind::ModifiedRemotelyBeforeDelete;
				FieldConflict fc;
				fc.uid = op.uid;
				fc.conflicting_fields = inv_it->second.touched_fields;
				fc.other_author_id = inv_it->second.last_author;
				fc.other_rev = inv_it->second.last_rev;
				fc.local_preview = "(delete)";
				if (auto cur_it = current_shadow.lines.find(op.uid); cur_it != current_shadow.lines.end())
					fc.remote_preview = format_snapshot_preview(cur_it->second, inv_it->second.touched_fields);
				res.reason = "Delete conflict: line was just modified by Peer #" + std::to_string(fc.other_author_id)
					+ " (" + DescribeFieldMask(fc.conflicting_fields) + ").";
				res.conflicts.push_back(std::move(fc));
				return res;
			}
			// Deleting an already-deleted line is idempotent
			if (current_shadow.lines.find(op.uid) != current_shadow.lines.end())
				merged_ops.push_back(op);
			else
				did_merge = true;
			break;
		}
		case SyncOpKind::LineInsert: {
			// Concurrent inserts commute cleanly; if anchor after_uid was deleted, fall back to end of file
			SyncOp adj = op;
			if (adj.after_uid != 0 && current_shadow.lines.find(adj.after_uid) == current_shadow.lines.end()) {
				adj.after_uid = current_shadow.line_order.empty() ? 0 : current_shadow.line_order.back();
				did_merge = true;
			}
			merged_ops.push_back(std::move(adj));
			did_merge = true;
			break;
		}
		case SyncOpKind::LineOrder:
			if (other_reordered) {
				res.conflict_kind = ConflictKind::ConcurrentTableEdit;
				res.reason = "Conflict: line order was concurrently modified by Peer #" + std::to_string(other_table_author)
					+ " at rev #" + std::to_string(other_table_rev) + ".";
				return res;
			}
			merged_ops.push_back(op);
			break;
		case SyncOpKind::StylesReplace:
			if (other_styles) {
				res.conflict_kind = ConflictKind::ConcurrentTableEdit;
				res.reason = "Conflict: styles were concurrently modified by Peer #" + std::to_string(other_table_author)
					+ " at rev #" + std::to_string(other_table_rev) + ".";
				return res;
			}
			merged_ops.push_back(op);
			break;
		case SyncOpKind::InfoReplace:
			if (other_info) {
				res.conflict_kind = ConflictKind::ConcurrentTableEdit;
				res.reason = "Conflict: script info was concurrently modified by Peer #" + std::to_string(other_table_author)
					+ " at rev #" + std::to_string(other_table_rev) + ".";
				return res;
			}
			merged_ops.push_back(op);
			break;
		case SyncOpKind::ExtradataReplace:
			if (other_extradata) {
				res.conflict_kind = ConflictKind::ConcurrentTableEdit;
				res.reason = "Conflict: extradata was concurrently modified by Peer #" + std::to_string(other_table_author)
					+ " at rev #" + std::to_string(other_table_rev) + ".";
				return res;
			}
			merged_ops.push_back(op);
			break;
		}
	}

	res.accepted = true;
	res.auto_merged = did_merge;
	res.resolved_ops = std::move(merged_ops);
	return res;
}

// ============================================================================
// HostFailoverMachine — Epoch Fencing & Deterministic Failover Election
// ============================================================================

void HostFailoverMachine::Reset(uint32_t host_peer_id, uint64_t initial_epoch) {
	host_peer_id_ = host_peer_id;
	host_epoch_ = initial_epoch == 0 ? 1 : initial_epoch;
	host_offline_ = false;
	host_disconnected_at_ms_ = 0;
	grace_window_ms_ = 30000;
	last_claim_sent_ms_ = 0;
	claim_attempts_ = 0;
}

bool HostFailoverMachine::AcceptAuthorityMessage(uint64_t msg_epoch, uint32_t sender_peer_id) const {
	// Legacy peers/hosts that omit epoch (msg_epoch == 0) are accepted only if sender matches current host.
	if (msg_epoch != 0 && msg_epoch < host_epoch_)
		return false;
	if (msg_epoch == host_epoch_ && sender_peer_id != 0 && host_peer_id_ != 0 && sender_peer_id != host_peer_id_)
		return false;
	return true;
}

void HostFailoverMachine::OnHostDisconnected(int64_t now_ms, int grace_sec) {
	host_offline_ = true;
	host_disconnected_at_ms_ = now_ms;
	grace_window_ms_ = static_cast<int64_t>(std::max(1, grace_sec)) * 1000;
	last_claim_sent_ms_ = 0;
	claim_attempts_ = 0;
}

bool HostFailoverMachine::OnHostReconnected(uint32_t host_peer_id, uint64_t msg_epoch) {
	if (msg_epoch != 0 && msg_epoch < host_epoch_)
		return false;
	if (msg_epoch > host_epoch_)
		host_epoch_ = msg_epoch;
	if (host_peer_id != 0)
		host_peer_id_ = host_peer_id;
	host_offline_ = false;
	last_claim_sent_ms_ = 0;
	claim_attempts_ = 0;
	return true;
}

bool HostFailoverMachine::OnHostChanged(uint32_t new_host_peer_id, uint64_t msg_epoch) {
	if (new_host_peer_id == 0)
		return false;
	// Strictly require epoch >= current; if epoch == 0 (legacy relay), bump monotonically.
	if (msg_epoch != 0 && msg_epoch < host_epoch_)
		return false;
	if (msg_epoch > host_epoch_)
		host_epoch_ = msg_epoch;
	else
		++host_epoch_;
	host_peer_id_ = new_host_peer_id;
	host_offline_ = false;
	last_claim_sent_ms_ = 0;
	claim_attempts_ = 0;
	return true;
}

std::vector<uint32_t> HostFailoverMachine::RankFailoverCandidates(
	std::vector<PeerIdentity> const& members,
	uint32_t dead_host_id)
{
	std::vector<PeerIdentity> eligible;
	eligible.reserve(members.size());
	for (auto const& m : members) {
		if (m.peer_id == 0 || m.peer_id == dead_host_id) continue;
		if (m.is_host || m.pending_approval) continue;
		eligible.push_back(m);
	}
	std::sort(eligible.begin(), eligible.end(), [](PeerIdentity const& a, PeerIdentity const& b) {
		int pa = role_failover_priority(a.role);
		int pb = role_failover_priority(b.role);
		if (pa != pb) return pa > pb;
		return a.peer_id < b.peer_id;
	});
	std::vector<uint32_t> ranked;
	ranked.reserve(eligible.size());
	for (auto const& m : eligible)
		ranked.push_back(m.peer_id);
	return ranked;
}

HostFailoverMachine::ElectionAction HostFailoverMachine::Tick(
	int64_t now_ms,
	uint32_t self_peer_id,
	std::vector<PeerIdentity> const& members,
	bool relay_signaled_timeout,
	int64_t retry_interval_ms)
{
	ElectionAction action;
	if (self_peer_id == 0 || self_peer_id == host_peer_id_)
		return action;

	if (relay_signaled_timeout && !host_offline_) {
		host_offline_ = true;
		host_disconnected_at_ms_ = now_ms - grace_window_ms_;
	}
	if (!host_offline_)
		return action;

	int64_t deadline = host_disconnected_at_ms_ + grace_window_ms_;
	if (!relay_signaled_timeout && now_ms < deadline)
		return action;

	auto ranked = RankFailoverCandidates(members, host_peer_id_);
	int rank = -1;
	for (size_t i = 0; i < ranked.size(); ++i) {
		if (ranked[i] == self_peer_id) {
			rank = static_cast<int>(i);
			break;
		}
	}
	if (rank < 0)
		return action;

	int64_t retry_ms = std::max<int64_t>(500, retry_interval_ms);
	// Rank 0 claims immediately at deadline; rank k escalates after k * retry_ms if earlier candidates are dead.
	int64_t my_turn_ms = deadline + static_cast<int64_t>(rank) * retry_ms;
	if (!relay_signaled_timeout && now_ms < my_turn_ms)
		return action;
	if (relay_signaled_timeout && rank > 0 && now_ms < my_turn_ms)
		return action;

	// Throttle repeated claims to once per retry_ms (max 5 attempts)
	if (claim_attempts_ >= 5)
		return action;
	if (last_claim_sent_ms_ != 0 && (now_ms - last_claim_sent_ms_) < retry_ms)
		return action;

	last_claim_sent_ms_ = now_ms;
	++claim_attempts_;
	action.should_claim_host = true;
	action.expected_epoch = host_epoch_;
	action.proposed_epoch = host_epoch_ + 1;
	action.candidate_rank = rank;
	return action;
}

} // namespace agi::collab
