#include <main.h>

#include "../../src/ass_dialogue.h"
#include "../../src/ass_file.h"
#include "../../src/ass_info.h"
#include "../../src/ass_style.h"
#include "../../src/collab_engine.h"
#include "../../src/collab_state.h"

#include <deque>
#include <string>
#include <unordered_map>
#include <vector>

using namespace agi::collab;

namespace {

// Lightweight multi-peer in-memory cluster harness exercising the real collab_engine + collab_state logic.
struct TestReplica {
	uint32_t peer_id = 0;
	uint64_t rev = 1;
	SyncShadowState shadow;
};

struct TestHostCluster {
	SyncShadowState shadow;
	uint64_t rev = 1;
	RoomPolicy policy;
	std::deque<RevisionRecord> history;
	std::unordered_map<uint64_t, uint32_t> locks;

	TestHostCluster() {
		DialogueSnapshot d1;
		d1.uid = 101;
		d1.start_ms = 1000;
		d1.end_ms = 4000;
		d1.style = "Default";
		d1.text = "Hello world";

		DialogueSnapshot d2;
		d2.uid = 102;
		d2.start_ms = 4500;
		d2.end_ms = 8000;
		d2.style = "Default";
		d2.text = "Second line";

		shadow.line_order = {101, 102};
		shadow.lines[101] = d1;
		shadow.lines[102] = d2;
		shadow.styles_raw = {"Style: Default,Arial,48,&H00FFFFFF,&H000000FF,&H00000000,&H00000000,0,0,0,0,100,100,0,0,1,2,2,2,10,10,10,1"};
		shadow.info = {{"Title", "Test Project"}};
	}

	MergeResolution Submit(PeerIdentity const& peer, uint64_t base_rev, std::vector<SyncOp> const& ops) {
		auto res = ResolveProposalWith3WayMerge(shadow, rev, history, peer, policy, locks, base_rev, ops);
		if (res.accepted) {
			if (!res.resolved_ops.empty())
				ApplyOpsToShadow(shadow, res.resolved_ops);
			++rev;
			history.push_back({rev, peer.peer_id, res.resolved_ops});
			if (history.size() > 500) history.pop_front();
		}
		return res;
	}
};

PeerIdentity MakePeer(uint32_t id, Role role, bool is_host = false, bool pending = false) {
	PeerIdentity p;
	p.peer_id = id;
	p.role = role;
	p.perm_mask = is_host ? PERM_ALL : DefaultPermMaskForRole(role);
	p.is_host = is_host;
	p.pending_approval = pending;
	return p;
}

SyncOp MakePatchOp(uint64_t uid, uint32_t mask, DialogueSnapshot const& snap) {
	SyncOp op;
	op.kind = SyncOpKind::LinePatch;
	op.uid = uid;
	op.field_mask = mask;
	op.line = snap;
	return op;
}

} // namespace

TEST(collab_sync_behavior, disjoint_field_concurrent_edit_auto_merges_losslessly) {
	TestHostCluster host;
	auto timer_peer = MakePeer(2, Role::Timer);
	auto trans_peer = MakePeer(3, Role::Translator);

	// Both peers start from rev 1 and concurrently edit line 101:
	// Peer 2 (Timer) changes Start/End; Peer 3 (Translator) changes Text.
	DialogueSnapshot time_snap = host.shadow.lines[101];
	time_snap.start_ms = 1250;
	time_snap.end_ms = 4350;
	auto op_time = MakePatchOp(101, FIELD_START | FIELD_END, time_snap);

	DialogueSnapshot text_snap = host.shadow.lines[101];
	text_snap.text = "你好，世界";
	auto op_text = MakePatchOp(101, FIELD_TEXT, text_snap);

	auto r1 = host.Submit(timer_peer, 1, {op_time});
	ASSERT_TRUE(r1.accepted);
	EXPECT_EQ(host.rev, 2u);

	// Peer 3's edit was based on stale base_rev=1, but touches disjoint FIELD_TEXT!
	auto r2 = host.Submit(trans_peer, 1, {op_text});
	ASSERT_TRUE(r2.accepted);
	EXPECT_TRUE(r2.auto_merged);
	EXPECT_EQ(r2.conflict_kind, ConflictKind::None);
	EXPECT_EQ(host.rev, 3u);

	// Both edits MUST survive intact on line 101!
	auto const& merged = host.shadow.lines.at(101);
	EXPECT_EQ(merged.start_ms, 1250);
	EXPECT_EQ(merged.end_ms, 4350);
	EXPECT_EQ(merged.text, "你好，世界");

	// Replicas replaying rev 2 & rev 3 converge to bit-identical document hash
	SyncShadowState replica_a = TestHostCluster().shadow;
	ApplyOpsToShadow(replica_a, r1.resolved_ops);
	ApplyOpsToShadow(replica_a, r2.resolved_ops);
	EXPECT_EQ(ComputeDocumentHash(replica_a), ComputeDocumentHash(host.shadow));
}

TEST(collab_sync_behavior, same_field_concurrent_edit_detects_conflict_without_silent_overwrite) {
	TestHostCluster host;
	auto alice = MakePeer(2, Role::Editor);
	auto bob = MakePeer(3, Role::Editor);

	// Both Alice and Bob edit line 101's TEXT concurrently from base_rev=1
	DialogueSnapshot alice_snap = host.shadow.lines[101];
	alice_snap.text = "Alice's polished translation";

	DialogueSnapshot bob_snap = host.shadow.lines[101];
	bob_snap.text = "Bob's competing translation";

	auto r_alice = host.Submit(alice, 1, {MakePatchOp(101, FIELD_TEXT, alice_snap)});
	ASSERT_TRUE(r_alice.accepted);
	EXPECT_EQ(host.rev, 2u);

	auto r_bob = host.Submit(bob, 1, {MakePatchOp(101, FIELD_TEXT, bob_snap)});
	EXPECT_FALSE(r_bob.accepted);
	EXPECT_EQ(r_bob.conflict_kind, ConflictKind::SameFieldConcurrentEdit);
	ASSERT_EQ(r_bob.conflicts.size(), 1u);
	EXPECT_EQ(r_bob.conflicts[0].uid, 101u);
	EXPECT_EQ(r_bob.conflicts[0].conflicting_fields, FIELD_TEXT);
	EXPECT_EQ(r_bob.conflicts[0].other_author_id, 2u);
	EXPECT_EQ(r_bob.conflicts[0].other_rev, 2u);
	EXPECT_EQ(r_bob.conflicts[0].remote_preview, "Alice's polished translation");
	EXPECT_EQ(r_bob.conflicts[0].local_preview, "Bob's competing translation");

	// Alice's committed edit MUST remain intact (no silent overwrite!)
	EXPECT_EQ(host.shadow.lines.at(101).text, "Alice's polished translation");
	EXPECT_EQ(host.rev, 2u);
}

TEST(collab_sync_behavior, convergent_identical_same_field_edit_does_not_false_conflict) {
	TestHostCluster host;
	auto alice = MakePeer(2, Role::Editor);
	auto bob = MakePeer(3, Role::Editor);

	DialogueSnapshot snap = host.shadow.lines[101];
	snap.text = "Fixed typo";
	ASSERT_TRUE(host.Submit(alice, 1, {MakePatchOp(101, FIELD_TEXT, snap)}).accepted);

	// Bob fixes the same typo to the exact same text AND also updates style from base_rev=1
	DialogueSnapshot bob_snap = snap;
	bob_snap.style = "Top";
	auto r_bob = host.Submit(bob, 1, {MakePatchOp(101, FIELD_TEXT | FIELD_STYLE, bob_snap)});
	ASSERT_TRUE(r_bob.accepted);
	EXPECT_TRUE(r_bob.auto_merged);
	EXPECT_EQ(host.shadow.lines.at(101).text, "Fixed typo");
	EXPECT_EQ(host.shadow.lines.at(101).style, "Top");
}

TEST(collab_sync_behavior, delete_vs_modify_and_modify_vs_delete_conflicts_blocked) {
	// Case A: Peer 2 deletes line 101, Peer 3 concurrently modifies line 101 from base_rev=1
	{
		TestHostCluster host;
		auto p2 = MakePeer(2, Role::Editor);
		auto p3 = MakePeer(3, Role::Editor);

		SyncOp del;
		del.kind = SyncOpKind::LineDelete;
		del.uid = 101;
		ASSERT_TRUE(host.Submit(p2, 1, {del}).accepted);

		DialogueSnapshot s3 = TestHostCluster().shadow.lines[101];
		s3.text = "Late edit on deleted line";
		auto r3 = host.Submit(p3, 1, {MakePatchOp(101, FIELD_TEXT, s3)});
		EXPECT_FALSE(r3.accepted);
		EXPECT_EQ(r3.conflict_kind, ConflictKind::DeletedRemotely);
	}

	// Case B: Peer 2 edits line 102, Peer 3 concurrently deletes line 102 from base_rev=1
	{
		TestHostCluster host;
		auto p2 = MakePeer(2, Role::Editor);
		auto p3 = MakePeer(3, Role::Editor);

		DialogueSnapshot s2 = host.shadow.lines[102];
		s2.text = "Important fresh edit";
		ASSERT_TRUE(host.Submit(p2, 1, {MakePatchOp(102, FIELD_TEXT, s2)}).accepted);

		SyncOp del;
		del.kind = SyncOpKind::LineDelete;
		del.uid = 102;
		auto r3 = host.Submit(p3, 1, {del});
		EXPECT_FALSE(r3.accepted);
		EXPECT_EQ(r3.conflict_kind, ConflictKind::ModifiedRemotelyBeforeDelete);
		ASSERT_TRUE(host.shadow.lines.count(102));
		EXPECT_EQ(host.shadow.lines.at(102).text, "Important fresh edit");
	}
}

TEST(collab_sync_behavior, concurrent_line_inserts_commute_and_survive_deleted_anchor) {
	TestHostCluster host;
	auto p2 = MakePeer(2, Role::Editor);
	auto p3 = MakePeer(3, Role::Editor);

	SyncOp ins2;
	ins2.kind = SyncOpKind::LineInsert;
	ins2.uid = 201;
	ins2.after_uid = 101;
	ins2.line.uid = 201;
	ins2.line.text = "Inserted by peer 2";

	SyncOp ins3;
	ins3.kind = SyncOpKind::LineInsert;
	ins3.uid = 301;
	ins3.after_uid = 101;
	ins3.line.uid = 301;
	ins3.line.text = "Inserted by peer 3";

	ASSERT_TRUE(host.Submit(p2, 1, {ins2}).accepted);
	auto r3 = host.Submit(p3, 1, {ins3});
	ASSERT_TRUE(r3.accepted);
	EXPECT_TRUE(r3.auto_merged);
	EXPECT_EQ(host.shadow.line_order.size(), 4u);
	EXPECT_TRUE(host.shadow.lines.count(201));
	EXPECT_TRUE(host.shadow.lines.count(301));

	// Now peer 2 deletes line 102, while peer 3 concurrently inserts after deleted anchor 102
	uint64_t snap_rev = host.rev;
	SyncOp del102;
	del102.kind = SyncOpKind::LineDelete;
	del102.uid = 102;
	ASSERT_TRUE(host.Submit(p2, snap_rev, {del102}).accepted);

	SyncOp ins_after_deleted;
	ins_after_deleted.kind = SyncOpKind::LineInsert;
	ins_after_deleted.uid = 302;
	ins_after_deleted.after_uid = 102;
	ins_after_deleted.line.uid = 302;
	ins_after_deleted.line.text = "Survived deleted anchor";
	auto r_surv = host.Submit(p3, snap_rev, {ins_after_deleted});
	ASSERT_TRUE(r_surv.accepted);
	EXPECT_TRUE(host.shadow.lines.count(302));
}

TEST(collab_sync_behavior, stale_base_rev_beyond_history_window_triggers_resync_reject) {
	TestHostCluster host;
	auto p2 = MakePeer(2, Role::Editor);
	auto p3 = MakePeer(3, Role::Editor);

	// Advance history past 505 commits so rev 1 is pruned
	for (int i = 0; i < 505; ++i) {
		DialogueSnapshot s = host.shadow.lines[102];
		s.text = "Commit #" + std::to_string(i);
		ASSERT_TRUE(host.Submit(p2, host.rev, {MakePatchOp(102, FIELD_TEXT, s)}).accepted);
	}
	ASSERT_GT(host.history.front().rev, 2u);

	DialogueSnapshot stale = host.shadow.lines[101];
	stale.text = "Very stale edit";
	auto r3 = host.Submit(p3, 1, {MakePatchOp(101, FIELD_TEXT, stale)});
	EXPECT_FALSE(r3.accepted);
	EXPECT_EQ(r3.conflict_kind, ConflictKind::StaleBaseRev);
}

TEST(collab_sync_behavior, mandatory_line_lock_mutex_and_role_permissions_enforced) {
	TestHostCluster host;
	auto host_peer = MakePeer(1, Role::Host, true);
	auto cohost = MakePeer(2, Role::CoHost);
	auto editor_owner = MakePeer(3, Role::Editor);
	auto editor_other = MakePeer(4, Role::Editor);
	auto timer = MakePeer(5, Role::Timer);

	// Peer 3 locks line 101
	host.locks[101] = 3;

	DialogueSnapshot s = host.shadow.lines[101];
	s.text = "Attempt by non-owner";
	auto r_blocked = host.Submit(editor_other, host.rev, {MakePatchOp(101, FIELD_TEXT, s)});
	EXPECT_FALSE(r_blocked.accepted);
	EXPECT_EQ(r_blocked.conflict_kind, ConflictKind::PermissionOrLockDenied);

	SyncOp del_blocked;
	del_blocked.kind = SyncOpKind::LineDelete;
	del_blocked.uid = 101;
	EXPECT_FALSE(host.Submit(editor_other, host.rev, {del_blocked}).accepted);

	// Lock owner succeeds
	s.text = "Allowed by lock owner";
	EXPECT_TRUE(host.Submit(editor_owner, host.rev, {MakePatchOp(101, FIELD_TEXT, s)}).accepted);

	// CoHost & Host can override locked lines
	s.text = "Override by CoHost";
	EXPECT_TRUE(host.Submit(cohost, host.rev, {MakePatchOp(101, FIELD_TEXT, s)}).accepted);
	s.text = "Override by Host";
	EXPECT_TRUE(host.Submit(host_peer, host.rev, {MakePatchOp(101, FIELD_TEXT, s)}).accepted);

	// Timer role cannot edit text on unlocked line 102, but can edit timing
	DialogueSnapshot s102 = host.shadow.lines[102];
	s102.text = "Timer illegal text";
	EXPECT_FALSE(host.Submit(timer, host.rev, {MakePatchOp(102, FIELD_TEXT, s102)}).accepted);

	s102 = host.shadow.lines[102];
	s102.start_ms = 5000;
	s102.end_ms = 8500;
	EXPECT_TRUE(host.Submit(timer, host.rev, {MakePatchOp(102, FIELD_START | FIELD_END, s102)}).accepted);
}

TEST(collab_sync_behavior, real_assfile_bulk_edit_serialization_and_file_switch_snapshot) {
	AssFile host_ass;
	host_ass.Info.emplace_back("Title", "Movie Ep 01");
	host_ass.Styles.push_back(*new AssStyle("Style: Default,Arial,48,&H00FFFFFF,&H000000FF,&H00000000,&H00000000,0,0,0,0,100,100,0,0,1,2,2,2,10,10,10,1"));

	for (int i = 0; i < 200; ++i) {
		auto *d = new AssDialogue;
		d->Start = i * 2000;
		d->End = i * 2000 + 1800;
		d->Style = "Default";
		d->Text = "Line #" + std::to_string(i + 1);
		host_ass.Events.push_back(*d);
	}

	uint64_t seq = 0;
	EnsureSyncUids(host_ass, 1, seq);
	SyncShadowState host_shadow = CaptureShadow(host_ass);
	ASSERT_EQ(host_shadow.line_order.size(), 200u);

	// Peer receives initial serialized full snapshot
	auto wire_snap = SerializeShadow(host_shadow);
	AssFile peer_ass;
	SyncShadowState peer_shadow;
	{
		AssFile keep_alive;
		ApplyFullSnapshotToAssFile(peer_ass, peer_shadow, DeserializeShadow(wire_snap), &keep_alive);
	}
	EXPECT_EQ(ComputeDocumentHash(host_shadow), ComputeDocumentHash(peer_shadow));
	EXPECT_EQ(peer_ass.Events.size(), 200u);

	// Bulk edit on Host: shift all 200 lines by +500ms and change Layer to 2
	for (auto &d : host_ass.Events) {
		d.Start = static_cast<int>(d.Start) + 500;
		d.End = static_cast<int>(d.End) + 500;
		d.Layer = 2;
	}
	auto ops = DiffAssFile(host_shadow, host_ass, AssFile::COMMIT_DIAG_FULL, nullptr);
	ASSERT_EQ(ops.size(), 200u);
	host_shadow = CaptureShadow(host_ass);

	// Serialize ops over JSON wire and apply to peer AssFile
	auto wire_ops = SerializeOps(ops);
	auto decoded_ops = DeserializeOps(wire_ops);
	{
		AssFile keep_alive;
		int commit_mask = ApplyOpsToAssFile(peer_ass, peer_shadow, decoded_ops, &keep_alive);
		EXPECT_NE(commit_mask, 0);
	}
	EXPECT_EQ(ComputeDocumentHash(host_shadow), ComputeDocumentHash(peer_shadow));
	EXPECT_EQ(peer_ass.Events.front().Layer, 2);
	EXPECT_EQ(static_cast<int>(peer_ass.Events.front().Start), 500);

	// Simulate switching to a brand new subtitle file via full snapshot (COMMIT_NEW path)
	AssFile switched_ass;
	switched_ass.Info.emplace_back("Title", "Movie Ep 02");
	auto *new_line = new AssDialogue;
	new_line->Start = 0;
	new_line->End = 3000;
	new_line->Text = "Brand new episode";
	switched_ass.Events.push_back(*new_line);
	EnsureSyncUids(switched_ass, 1, seq);
	SyncShadowState new_shadow = CaptureShadow(switched_ass);
	{
		AssFile keep_alive;
		ApplyFullSnapshotToAssFile(peer_ass, peer_shadow, DeserializeShadow(SerializeShadow(new_shadow)), &keep_alive);
	}
	EXPECT_EQ(peer_ass.Events.size(), 1u);
	EXPECT_EQ(peer_ass.Events.front().Text.get(), "Brand new episode");
	EXPECT_EQ(ComputeDocumentHash(new_shadow), ComputeDocumentHash(peer_shadow));
}

TEST(collab_sync_behavior, per_user_local_undo_does_not_clobber_teammate_edits) {
	TestHostCluster host;
	auto alice = MakePeer(2, Role::Editor);
	auto bob = MakePeer(3, Role::Editor);

	// Alice edits line 101 and saves inverse ops for local Undo
	SyncShadowState before_alice = host.shadow;
	DialogueSnapshot a_snap = host.shadow.lines[101];
	a_snap.text = "Alice edit";
	std::vector<SyncOp> alice_fwd = {MakePatchOp(101, FIELD_TEXT, a_snap)};
	std::vector<SyncOp> alice_inv = ComputeInverseOps(before_alice, alice_fwd);
	ASSERT_TRUE(host.Submit(alice, host.rev, alice_fwd).accepted);

	// Bob concurrently edits line 102
	DialogueSnapshot b_snap = host.shadow.lines[102];
	b_snap.text = "Bob edit must survive";
	ASSERT_TRUE(host.Submit(bob, host.rev, {MakePatchOp(102, FIELD_TEXT, b_snap)}).accepted);

	// Alice triggers Undo -> submits inverse ops cleanly
	ASSERT_TRUE(host.Submit(alice, host.rev, alice_inv).accepted);
	EXPECT_EQ(host.shadow.lines.at(101).text, "Hello world");
	EXPECT_EQ(host.shadow.lines.at(102).text, "Bob edit must survive");
}

TEST(collab_sync_behavior, host_failover_ranking_timeout_and_double_failure_escalation) {
	std::vector<PeerIdentity> members = {
		MakePeer(1, Role::Host, true),
		MakePeer(2, Role::Viewer),
		MakePeer(3, Role::Editor, false, true), // pending approval -> MUST be skipped!
		MakePeer(4, Role::Editor),
		MakePeer(5, Role::CoHost),
		MakePeer(6, Role::Translator),
	};

	auto ranked = HostFailoverMachine::RankFailoverCandidates(members, 1);
	// Expected priority: CoHost(5) > Editor/Translator(4, 6) > Viewer(2); pending(3) & dead host(1) excluded.
	ASSERT_EQ(ranked.size(), 4u);
	EXPECT_EQ(ranked[0], 5u);
	EXPECT_EQ(ranked[1], 4u);
	EXPECT_EQ(ranked[2], 6u);
	EXPECT_EQ(ranked[3], 2u);

	// Simulate grace timeout & double failure (CoHost #5 is also unresponsive -> Editor #4 escalates after 3s!)
	HostFailoverMachine peer4_fm;
	peer4_fm.Reset(1, 1);
	peer4_fm.OnHostDisconnected(10000, 30); // deadline = 40000ms

	// Before grace deadline: nobody claims
	EXPECT_FALSE(peer4_fm.Tick(39000, 4, members).should_claim_host);
	// At t=40000ms: rank 0 (Peer #5) has priority, so rank 1 (Peer #4) waits 1 * 3000ms
	EXPECT_FALSE(peer4_fm.Tick(40000, 4, members).should_claim_host);
	// At t=43000ms: Peer #5 did not take over -> Peer #4 escalates and claims epoch 2!
	auto act = peer4_fm.Tick(43000, 4, members);
	EXPECT_TRUE(act.should_claim_host);
	EXPECT_EQ(act.expected_epoch, 1u);
	EXPECT_EQ(act.proposed_epoch, 2u);
	EXPECT_EQ(act.candidate_rank, 1);
}

TEST(collab_sync_behavior, host_epoch_fencing_blocks_split_brain_old_host) {
	HostFailoverMachine peer_fm;
	peer_fm.Reset(1, 1);
	EXPECT_TRUE(peer_fm.AcceptAuthorityMessage(1, 1));
	// Non-host peer impersonating host at epoch 1 is rejected
	EXPECT_FALSE(peer_fm.AcceptAuthorityMessage(1, 4));

	// Host 1 disconnects -> Host 5 elected at epoch 2
	peer_fm.OnHostDisconnected(1000, 10);
	ASSERT_TRUE(peer_fm.OnHostChanged(5, 2));
	EXPECT_EQ(peer_fm.Epoch(), 2u);
	EXPECT_EQ(peer_fm.HostPeerId(), 5u);
	EXPECT_FALSE(peer_fm.IsHostOffline());

	// Partitioned old host #1 wakes up and sends stale epoch=1 commit or reconnect -> MUST BE FENCED OFF!
	EXPECT_FALSE(peer_fm.AcceptAuthorityMessage(1, 1));
	EXPECT_FALSE(peer_fm.OnHostReconnected(1, 1));
	EXPECT_FALSE(peer_fm.OnHostChanged(1, 1));

	// Authoritative new host #5 at epoch 2 is accepted
	EXPECT_TRUE(peer_fm.AcceptAuthorityMessage(2, 5));
}

TEST(collab_sync_behavior, concurrent_table_edits_on_styles_and_order_detected) {
	TestHostCluster host;
	auto p2 = MakePeer(2, Role::Editor);
	auto p3 = MakePeer(3, Role::Editor);

	SyncOp st2;
	st2.kind = SyncOpKind::StylesReplace;
	st2.styles_raw = {"Style: A"};

	SyncOp st3;
	st3.kind = SyncOpKind::StylesReplace;
	st3.styles_raw = {"Style: B"};

	ASSERT_TRUE(host.Submit(p2, 1, {st2}).accepted);
	auto r3 = host.Submit(p3, 1, {st3});
	EXPECT_FALSE(r3.accepted);
	EXPECT_EQ(r3.conflict_kind, ConflictKind::ConcurrentTableEdit);
}
