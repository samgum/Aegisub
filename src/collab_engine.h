// Copyright (c) 2026
//
// Permission to use, copy, modify, and distribute this software for any
// purpose with or without fee is hereby granted, provided that the above
// copyright notice and this permission notice appear in all copies.

#pragma once

#include "collab_state.h"

#include <libaegisub/collab/permissions.h>

#include <cstdint>
#include <deque>
#include <string>
#include <unordered_map>
#include <vector>

namespace agi::collab {

enum class ConflictKind {
	None = 0,
	PermissionOrLockDenied,
	StaleBaseRev,
	DeletedRemotely,
	ModifiedRemotelyBeforeDelete,
	SameFieldConcurrentEdit,
	ConcurrentTableEdit
};

struct FieldConflict {
	uint64_t uid = 0;
	uint32_t conflicting_fields = FIELD_NONE;
	uint32_t other_author_id = 0;
	uint64_t other_rev = 0;
	std::string local_preview;
	std::string remote_preview;
};

struct RevisionRecord {
	uint64_t rev = 0;
	uint32_t author_peer_id = 0;
	std::vector<SyncOp> ops;
};

struct PeerIdentity {
	uint32_t peer_id = 0;
	Role role = Role::Viewer;
	uint32_t perm_mask = PERM_NONE;
	bool is_host = false;
	bool pending_approval = false;
};

struct MergeResolution {
	bool accepted = false;
	bool auto_merged = false; // True when concurrent non-overlapping ops were merged losslessly
	ConflictKind conflict_kind = ConflictKind::None;
	std::string reason;
	std::vector<SyncOp> resolved_ops;
	std::vector<FieldConflict> conflicts;
};

/// Pure shadow-state applier (updates SyncShadowState without requiring an AssFile or wxWidgets).
void ApplyOpsToShadow(SyncShadowState &shadow, std::vector<SyncOp> const& ops);

/// Format a bitmask of FieldMask flags into readable field names (e.g. "Text, Start/End").
std::string DescribeFieldMask(uint32_t field_mask);

/// Validate ops against role permissions and mandatory line locks (UI-free, shared by Host and tests).
bool ValidateOpsAgainstPolicyAndLocks(
	PeerIdentity const& member,
	RoomPolicy const& policy,
	std::unordered_map<uint64_t, uint32_t> const& line_locks,
	std::vector<SyncOp> const& ops,
	std::string &reason_out);

/// Resolve a peer's proposed batch against authoritative host state and recent revision history:
/// - Enforces permissions & mandatory line locks.
/// - Auto-merges disjoint field edits on the same line (e.g. timing vs text) losslessly.
/// - Auto-merges convergent identical edits & concurrent line insertions.
/// - Explicitly detects and rejects same-field concurrent conflicts, delete-vs-edit conflicts,
///   and stale base_rev instead of silently overwriting a collaborator's work.
MergeResolution ResolveProposalWith3WayMerge(
	SyncShadowState const& current_shadow,
	uint64_t current_rev,
	std::deque<RevisionRecord> const& rev_history,
	PeerIdentity const& proposer,
	RoomPolicy const& policy,
	std::unordered_map<uint64_t, uint32_t> const& line_locks,
	uint64_t base_rev,
	std::vector<SyncOp> const& proposed_ops);

/// Deterministic failover & epoch-fencing state machine preventing split-brain during host outages.
class HostFailoverMachine {
public:
	struct ElectionAction {
		bool should_claim_host = false;
		uint64_t expected_epoch = 0;
		uint64_t proposed_epoch = 0;
		int candidate_rank = -1;
	};

	void Reset(uint32_t host_peer_id, uint64_t initial_epoch = 1);

	uint64_t Epoch() const { return host_epoch_; }
	uint32_t HostPeerId() const { return host_peer_id_; }
	bool IsHostOffline() const { return host_offline_; }
	int64_t GraceDeadlineMs() const { return host_disconnected_at_ms_ + grace_window_ms_; }

	/// Check whether an incoming authoritative host message is valid for the current epoch & host.
	/// Rejects stale-epoch messages from a partitioned old host (split-brain fencing).
	bool AcceptAuthorityMessage(uint64_t msg_epoch, uint32_t sender_peer_id) const;

	/// Record host disconnect and start local grace countdown.
	void OnHostDisconnected(int64_t now_ms, int grace_sec = 30);

	/// Record host reconnection; returns false if the reconnect carries a stale epoch.
	bool OnHostReconnected(uint32_t host_peer_id, uint64_t msg_epoch);

	/// Record authoritative host transfer / failover result; returns false if msg_epoch is stale.
	bool OnHostChanged(uint32_t new_host_peer_id, uint64_t msg_epoch);

	/// Increment epoch when this node locally initiates a manual host transfer or new session.
	uint64_t BumpEpoch() { return ++host_epoch_; }

	/// Deterministic failover ranking: CoHost > active editing roles > Viewer, tie-broken by lowest peer_id.
	/// Excludes dead_host_id and pending_approval peers.
	static std::vector<uint32_t> RankFailoverCandidates(
		std::vector<PeerIdentity> const& members,
		uint32_t dead_host_id);

	/// Periodic tick on non-host peers while host is offline.
	/// Rank 0 claims immediately upon grace timeout; rank k claims after k * retry_interval_ms
	/// if higher-ranked candidates also failed, preventing double-failure deadlock.
	ElectionAction Tick(
		int64_t now_ms,
		uint32_t self_peer_id,
		std::vector<PeerIdentity> const& members,
		bool relay_signaled_timeout = false,
		int64_t retry_interval_ms = 3000);

private:
	uint64_t host_epoch_ = 1;
	uint32_t host_peer_id_ = 0;
	bool host_offline_ = false;
	int64_t host_disconnected_at_ms_ = 0;
	int64_t grace_window_ms_ = 30000;
	int64_t last_claim_sent_ms_ = 0;
	int claim_attempts_ = 0;
};

} // namespace agi::collab
