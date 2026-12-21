#pragma once

#include "collab_engine.h"
#include "collab_state.h"
#include "collab_undo.h"

#include <libaegisub/collab/crypto.h>
#include <libaegisub/collab/permissions.h>
#include <libaegisub/collab/protocol.h>
#include <libaegisub/collab/transport.h>
#include <libaegisub/signal.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <deque>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <wx/colour.h>
#include <wx/string.h>
#include <wx/timer.h>

namespace agi { struct Context; }
class AssDialogue;

namespace agi::collab {

enum class SessionMode {
	Offline,
	LanHost,
	RelayHost,
	LanPeer,
	RelayPeer
};

enum class ConnectionState {
	Disconnected,
	Connecting,
	Connected,
	Reconnecting
};

struct CollabMember {
	uint32_t peer_id = 0;
	std::string nickname;
	wxColour color;
	Role role = Role::Viewer;
	uint32_t perm_mask = PERM_NONE;
	uint64_t active_uid = 0;
	int active_row = -1;
	int video_ms = -1;
	bool is_self = false;
	bool is_host = false;
	bool pending_approval = false;
	int64_t invite_id = 0;
};

struct ChatMessage {
	uint32_t sender_peer_id = 0;
	std::string sender_name;
	std::string text;
	bool is_system = false;
	int64_t timestamp = 0;
	uint64_t image_id = 0;
};

struct ChatImageRecord {
	uint64_t id = 0;
	uint32_t sender_peer_id = 0;
	std::string sender_name;
	int width = 0;
	int height = 0;
	int64_t timestamp = 0;
	std::vector<uint8_t> jpeg_bytes;
};

struct CollabEditRecord {
	uint64_t rev = 0;
	uint32_t author_peer_id = 0;
	std::string author_name;
	uint64_t line_uid = 0;
	int row_index = -1;
	std::string change_type;    // e.g. "Text", "Time", "Insert", "Delete", "Style"
	std::string before_preview;
	std::string after_preview;
	int64_t timestamp = 0;
};

struct LocalInviteRecord {
	int64_t id = 0;
	std::string code_hint;
	std::string label;
	Role role = Role::Editor;
	uint32_t perm_mask = PERM_NONE;
	int max_uses = 1;
	int used_count = 0;
	bool revoked = false;
	std::string code_hash;
	std::string wrapped_room_key;
};

class CollabController : private agi::signal::ConnectionScope {
public:
	explicit CollabController(agi::Context *context);
	~CollabController();

	/// Compile-time default relay (if injected via -Dcollab_default_relay=...) or user preference.
	static std::string GetDefaultRelayUrl();
	static std::string GetDefaultNickname();

	// Lifecycle
	bool StartLanHost(std::string const& project_name, uint16_t port, bool enable_discovery, RoomPolicy const& policy, std::string &err_out);
	bool StartRelayHost(std::string const& relay_url, std::string const& access_token, std::string const& project_name, RoomPolicy const& policy, std::string &err_out);
	bool AttachRelayHost(std::string const& relay_url, std::string const& room_code, std::string const& host_secret, Key256 const& room_key, std::string &err_out);
	bool JoinTarget(std::string const& raw_input, std::string const& relay_override, std::string const& nickname, std::string &err_out);
	bool HandleSyncUri(std::string const& uri, std::string &err_out);
	void Leave(std::string const& reason = "");

	// State queries
	bool IsActive() const { return mode_ != SessionMode::Offline; }
	bool IsHost() const { return mode_ == SessionMode::LanHost || mode_ == SessionMode::RelayHost; }
	bool IsApplyingRemote() const { return applying_remote_; }
	SessionMode Mode() const { return mode_; }
	ConnectionState State() const { return state_; }
	uint32_t SelfPeerId() const { return self_peer_id_; }
	uint32_t HostPeerId() const { return host_peer_id_; }
	uint64_t HostEpoch() const { return failover_.Epoch(); }
	uint64_t Revision() const { return rev_; }
	std::string const& RoomCode() const { return room_code_; }
	std::string const& ProjectName() const { return project_name_; }
	std::string GetShareWebLink() const;
	std::string GetShareProtocolUri() const;
	std::string GetVoiceRoomUrl() const;
	std::string GetLanAddress() const;
	wxString GetStatusBarText() const;

	// Permissions & policy
	Role SelfRole() const;
	uint32_t SelfPermMask() const;
	bool CanLocalEditText() const;
	bool CanLocalEditTime() const;
	bool CanLocalEditMeta() const;
	RoomPolicy const& Policy() const { return policy_; }
	std::vector<CollabMember> Members() const;
	std::unordered_map<uint64_t, uint32_t> const& LineLocks() const { return line_locks_; }
	std::vector<ChatMessage> const& ChatHistory() const { return chat_history_; }
	std::deque<ChatImageRecord> const& SharedImages() const { return shared_images_; }
	size_t UnreadMessageCount() const { return unread_messages_; }
	void ClearUnreadMessages();
	std::string ActiveVoiceSpeaker() const;
	std::vector<CollabEditRecord> const& EditHistory() const { return edit_history_; }
	std::vector<CollabEditRecord> EditHistoryForPeer(uint32_t peer_id) const;
	std::vector<LocalInviteRecord> const& IssuedInvites() const { return issued_invites_; }

	/// Jump subtitle grid selection to a line by its SyncUid.
	bool JumpToLineUid(uint64_t uid);

	/// Export a clean local .ass copy at any time (available to all collaborators including Viewers).
	bool SaveLocalCopy(std::string const& file_path, std::string &err_out) const;

	// Host management controls
	void SetMemberRoleAndPerms(uint32_t peer_id, Role role, uint32_t perm_mask);
	void SetGlobalFrozen(bool frozen);
	void SetLinkEnabled(bool enabled);
	void SetApprovalRequired(bool required);
	void SetBulkOpThreshold(uint32_t threshold);
	void ApprovePendingPeer(uint32_t peer_id, bool accept);
	void KickMember(uint32_t peer_id);
	void TransferHost(uint32_t target_peer_id);
	bool IssueSingleUseInvite(std::string const& label, std::string const& custom_code,
	                          Role role, uint32_t perm_mask, int max_uses, int expires_minutes,
	                          std::string &out_plain_code, std::string &err_out);
	bool RevokeSingleUseInvite(int64_t invite_id, std::string &err_out);

	// Line locks & presence
	void LockSelectedLines();
	void UnlockSelectedLines();
	void ForceUnlockLines(std::vector<uint64_t> const& uids);
	uint32_t GetLineLockOwner(uint64_t uid) const;
	std::vector<CollabMember> GetPeersOnLine(uint64_t uid) const;
	void JumpToPeer(uint32_t peer_id);
	void SetFollowPeer(uint32_t peer_id);
	uint32_t FollowedPeerId() const { return follow_peer_id_; }
	void SendChat(std::string const& text);
	bool SendChatImage(std::string const& file_path, std::string &err_out);

	// Per-user local Undo/Redo integration for SubsController
	bool CanUndo() const { return local_undo_.CanUndo(); }
	bool CanRedo() const { return local_undo_.CanRedo(); }
	wxString GetUndoDescription() const { return local_undo_.GetUndoDescription(); }
	wxString GetRedoDescription() const { return local_undo_.GetRedoDescription(); }
	void Undo();
	void Redo();

	// Signals (always emitted on main UI thread)
	agi::signal::Signal<> StateChanged;
	agi::signal::Signal<> PresenceChanged;
	agi::signal::Signal<ChatMessage const&> ChatReceived;

	DEFINE_SIGNAL_ADDERS(StateChanged, AddStateListener)
	DEFINE_SIGNAL_ADDERS(PresenceChanged, AddPresenceListener)
	DEFINE_SIGNAL_ADDERS(ChatReceived, AddChatListener)

private:
	struct PendingLanAuth {
		bool authenticated = false;
	};

	agi::Context *context_;
	std::shared_ptr<std::atomic<bool>> alive_ = std::make_shared<std::atomic<bool>>(true);

	SessionMode mode_ = SessionMode::Offline;
	ConnectionState state_ = ConnectionState::Disconnected;
	std::unique_ptr<ISyncTransport> transport_;
	std::unique_ptr<LanDiscovery> lan_discovery_;

	std::string relay_url_;
	std::string relay_access_token_;
	std::string room_code_;
	std::string project_name_;
	std::string host_secret_;
	std::string nickname_;
	std::string pending_invite_code_;
	std::string pending_join_pass_;
	std::string peer_reconnect_token_;
	std::string lan_host_;
	uint16_t lan_port_ = 36921;
	bool has_room_key_ = false;
	Key256 room_key_{};

	bool intentional_leave_ = false;
	int reconnect_attempts_ = 0;
	wxTimer reconnect_timer_;
	wxTimer presence_timer_;
	wxTimer failover_timer_;
	bool presence_dirty_ = false;
	uint64_t last_sent_presence_uid_ = 0;
	int last_sent_presence_video_ms_ = -2;
	std::chrono::steady_clock::time_point last_presence_sent_{};
	std::chrono::steady_clock::time_point last_resync_req_{};

	size_t unread_messages_ = 0;
	uint64_t next_image_id_ = 1;
	std::deque<ChatImageRecord> shared_images_;
	std::unordered_map<uint32_t, std::string> voice_speakers_;

	uint32_t self_peer_id_ = 0;
	uint32_t host_peer_id_ = 0;
	uint32_t follow_peer_id_ = 0;
	uint64_t local_uid_seq_ = 0;
	uint64_t rev_ = 0;
	uint32_t tx_seq_ = 0;
	uint64_t client_op_seq_ = 0;
	bool applying_remote_ = false;
	bool document_synced_ = false;
	int64_t next_local_invite_id_ = 1;

	RoomPolicy policy_;
	SyncShadowState shadow_;
	CollabUndoStack local_undo_;
	HostFailoverMachine failover_;
	std::deque<RevisionRecord> rev_history_;
	std::unordered_map<uint32_t, CollabMember> members_;
	std::unordered_map<uint64_t, uint32_t> line_locks_; // line_uid -> owner peer_id
	std::vector<ChatMessage> chat_history_;
	std::vector<CollabEditRecord> edit_history_;
	std::vector<LocalInviteRecord> issued_invites_;
	std::unordered_set<std::string> seen_e2ee_nonces_;
	std::deque<std::string> seen_e2ee_nonce_order_;

	agi::signal::Connection commit_conn_;
	agi::signal::Connection active_line_conn_;
	agi::signal::Connection video_seek_conn_;

	// Signal handlers
	void OnLocalAssCommit(int type, const AssDialogue *single_line);
	void OnLocalActiveLineChanged(AssDialogue *line);
	void OnLocalVideoSeek(int frame);

	// Transport callbacks (dispatched to main thread)
	void HandleTransportConnected();
	void HandleTransportDisconnected(std::string const& reason);
	void HandleTransportText(uint32_t peer_id, std::string const& text);
	void HandleTransportBinary(uint32_t peer_id, std::vector<uint8_t> const& data);
	void HandleLanPeerConnected(uint32_t peer_id);
	void HandleLanPeerDisconnected(uint32_t peer_id);

	// Protocol dispatch
	void HandleControlJson(uint32_t from_peer, json::Object const& msg);
	void HandleEncryptedAppMessage(uint32_t from_peer, json::Object const& msg);

	// Sending & resilience helpers
	TransportCallbacks MakeTransportCallbacks();
	void ScheduleReconnect(std::string const& reason);
	void AttemptReconnect();
	void SchedulePresenceBroadcast();
	void FlushPresenceBroadcast();
	void OnFailoverTick(bool relay_timeout = false);
	std::vector<PeerIdentity> SnapshotPeerIdentities() const;
	void SendControlJson(uint32_t target_peer, json::Object const& obj);
	void SendAppMessage(uint32_t target_peer, json::Object const& obj, bool broadcast = false, bool exclude_self = true);
	void SendFullSnapshotTo(uint32_t target_peer);
	void BroadcastFullSnapshot(std::string const& note = "");
	void ApplyIncomingSnapshot(json::Object const& msg);
	void RequestResyncFromHost();
	void BroadcastRoomState();
	void BroadcastPresence();
	void PushSystemChat(std::string const& text);
	static std::string SanitizePlainChatText(std::string const& raw, size_t max_bytes = 4000);

	// Authority helpers
	bool ValidateOpsForPeer(CollabMember const& member, std::vector<SyncOp> const& ops, std::string &reason_out) const;
	void RecordEditHistory(uint64_t rev, uint32_t author_peer_id, SyncShadowState const& before_shadow, std::vector<SyncOp> const& ops);
	void ApplyRemoteOpsToContext(std::vector<SyncOp> const& ops);
	void SubmitLocalOps(wxString const& desc, std::vector<SyncOp> const& forward_ops, std::vector<SyncOp> const& inverse_ops, bool record_undo);
	void RevertLocalToShadow(std::string const& reason);
	static wxColour ColorForPeer(uint32_t peer_id);
	std::string RelayHttpOrigin() const;
	void NotifyStatusBar(wxString const& msg);
};

} // namespace agi::collab
