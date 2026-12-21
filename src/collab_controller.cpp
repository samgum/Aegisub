#include "collab_controller.h"

#include "ass_dialogue.h"
#include "ass_file.h"
#include "compat.h"
#include "frame_main.h"
#include "include/aegisub/context.h"
#include "options.h"
#include "project.h"
#include "selection_controller.h"
#include "subs_controller.h"
#include "subtitle_format.h"
#include "video_controller.h"

#include <libaegisub/cajun/reader.h>
#include <libaegisub/cajun/writer.h>
#include <libaegisub/dispatch.h>
#include <libaegisub/log.h>

#include <algorithm>
#include <chrono>
#include <ctime>
#include <sstream>

#include <wx/image.h>
#include <wx/intl.h>
#include <wx/mstream.h>
#include <wx/msgdlg.h>
#include <wx/utils.h>

#ifndef COLLAB_DEFAULT_RELAY_URL
#define COLLAB_DEFAULT_RELAY_URL ""
#endif

namespace agi::collab {
namespace {

std::string json_to_str(json::Object const& o) {
	std::ostringstream ss;
	agi::JsonWriter::Write(o, ss);
	return ss.str();
}

bool parse_json_obj(std::string_view text, json::Object &out) {
	try {
		std::istringstream ss{std::string(text)};
		json::UnknownElement root;
		json::Reader::Read(root, ss);
		out = std::move(static_cast<json::Object&>(root));
		return true;
	} catch (...) {
		return false;
	}
}

std::string jstr(json::Object const& o, const char *k) {
	if (auto it = o.find(k); it != o.end()) {
		try { return static_cast<std::string const&>(static_cast<json::String const&>(it->second)); }
		catch (...) {}
	}
	return {};
}

int64_t jint(json::Object const& o, const char *k, int64_t def = 0) {
	if (auto it = o.find(k); it != o.end()) {
		try { return static_cast<int64_t>(static_cast<json::Integer const&>(it->second)); }
		catch (...) {}
	}
	return def;
}

bool jbool(json::Object const& o, const char *k, bool def = false) {
	if (auto it = o.find(k); it != o.end()) {
		try { return static_cast<bool>(static_cast<json::Boolean const&>(it->second)); }
		catch (...) {}
	}
	return def;
}

std::string gen_random_invite_code() {
	static constexpr char kAlpha[] = "23456789ABCDEFGHJKMNPQRSTUVWXYZ";
	auto r = RandomBytes(8);
	std::string s;
	s.reserve(14);
	s += "SGMY-";
	for (int i = 0; i < 4; ++i) s.push_back(kAlpha[r[i] % (sizeof(kAlpha) - 1)]);
	s.push_back('-');
	for (int i = 4; i < 8; ++i) s.push_back(kAlpha[r[i] % (sizeof(kAlpha) - 1)]);
	return s;
}

} // namespace

CollabController::CollabController(agi::Context *context)
: context_(context)
{
	commit_conn_ = context_->ass->AddCommitListener(&CollabController::OnLocalAssCommit, this);
	reconnect_timer_.Bind(wxEVT_TIMER, [this](wxTimerEvent &) { AttemptReconnect(); });
	presence_timer_.Bind(wxEVT_TIMER, [this](wxTimerEvent &) { FlushPresenceBroadcast(); });
	failover_timer_.Bind(wxEVT_TIMER, [this](wxTimerEvent &) { OnFailoverTick(false); });
}

CollabController::~CollabController() {
	alive_->store(false);
	reconnect_timer_.Stop();
	presence_timer_.Stop();
	failover_timer_.Stop();
	intentional_leave_ = true;
	Leave();
}

TransportCallbacks CollabController::MakeTransportCallbacks() {
	auto alive = alive_;
	TransportCallbacks cbs;
	cbs.on_connected = [this, alive]() {
		agi::dispatch::Main().Async([this, alive]() { if (alive->load()) HandleTransportConnected(); });
	};
	cbs.on_disconnected = [this, alive](std::string const& reason) {
		agi::dispatch::Main().Async([this, alive, reason]() { if (alive->load()) HandleTransportDisconnected(reason); });
	};
	cbs.on_peer_connected = [this, alive](uint32_t pid) {
		agi::dispatch::Main().Async([this, alive, pid]() { if (alive->load()) HandleLanPeerConnected(pid); });
	};
	cbs.on_peer_disconnected = [this, alive](uint32_t pid) {
		agi::dispatch::Main().Async([this, alive, pid]() { if (alive->load()) HandleLanPeerDisconnected(pid); });
	};
	cbs.on_text = [this, alive](uint32_t pid, std::string const& t) {
		agi::dispatch::Main().Async([this, alive, pid, t]() { if (alive->load()) HandleTransportText(pid, t); });
	};
	cbs.on_binary = [this, alive](uint32_t pid, std::vector<uint8_t> const& b) {
		agi::dispatch::Main().Async([this, alive, pid, b]() { if (alive->load()) HandleTransportBinary(pid, b); });
	};
	cbs.on_error = [this, alive](std::string const& e) {
		agi::dispatch::Main().Async([this, alive, e]() {
			if (!alive->load()) return;
			PushSystemChat("Network error: " + e);
			NotifyStatusBar(to_wx(e));
			StateChanged();
		});
	};
	return cbs;
}

std::string CollabController::SanitizePlainChatText(std::string const& raw, size_t max_bytes) {
	std::string out;
	out.reserve(std::min(raw.size(), max_bytes));
	for (unsigned char c : raw) {
		if (c == '\r') continue;
		if (c == '\n' || c == '\t' || c >= 0x20) {
			if (c == 0x7F) continue;
			if (out.size() >= max_bytes) break;
			out.push_back(static_cast<char>(c));
		}
	}
	// Trim trailing incomplete UTF-8 continuation sequence if truncated
	while (!out.empty() && (static_cast<unsigned char>(out.back()) & 0xC0) == 0x80 && out.size() >= max_bytes - 4) {
		out.pop_back();
	}
	if (!out.empty() && (static_cast<unsigned char>(out.back()) & 0xC0) == 0xC0 && out.size() >= max_bytes - 4) {
		out.pop_back();
	}
	return out;
}

std::string CollabController::GetDefaultRelayUrl() {
	try {
		std::string opt = OPT_GET("Tool/Collaboration/Relay URL")->GetString();
		if (!opt.empty()) return opt;
	} catch (...) {}
	return std::string(COLLAB_DEFAULT_RELAY_URL);
}

std::string CollabController::GetDefaultNickname() {
	try {
		std::string opt = OPT_GET("Tool/Collaboration/Nickname")->GetString();
		if (!opt.empty()) return opt;
	} catch (...) {}
	wxString user = wxGetUserName();
	if (!user.empty()) return from_wx(user);
	return "AegisubUser";
}

wxColour CollabController::ColorForPeer(uint32_t peer_id) {
	static const wxColour kPalette[] = {
		wxColour(79, 140, 255),  // Blue
		wxColour(63, 185, 80),   // Green
		wxColour(240, 136, 62),  // Orange
		wxColour(188, 140, 255), // Purple
		wxColour(247, 120, 186), // Pink
		wxColour(57, 197, 207),  // Cyan
		wxColour(210, 153, 34),  // Gold
		wxColour(248, 81, 73),   // Red
	};
	return kPalette[peer_id % (sizeof(kPalette) / sizeof(kPalette[0]))];
}

std::string CollabController::RelayHttpOrigin() const {
	std::string u = relay_url_;
	if (u.rfind("wss://", 0) == 0) u = "https://" + u.substr(6);
	else if (u.rfind("ws://", 0) == 0) u = "http://" + u.substr(5);
	size_t scheme_end = u.find("://");
	if (scheme_end == std::string::npos) return {};
	size_t slash = u.find('/', scheme_end + 3);
	return (slash == std::string::npos) ? u : u.substr(0, slash);
}

void CollabController::NotifyStatusBar(wxString const& msg) {
	if (context_ && context_->frame)
		context_->frame->StatusTimeout(msg, 6000);
}

void CollabController::PushSystemChat(std::string const& text) {
	ChatMessage m;
	m.sender_peer_id = 0;
	m.sender_name = "System";
	m.text = text;
	m.is_system = true;
	m.timestamp = static_cast<int64_t>(std::time(nullptr));
	chat_history_.push_back(m);
	if (chat_history_.size() > 200) chat_history_.erase(chat_history_.begin());
	ChatReceived(m);
}

bool CollabController::StartLanHost(std::string const& project_name, uint16_t port, bool enable_discovery, RoomPolicy const& policy, std::string &err_out) {
	Leave();
	intentional_leave_ = false;
	mode_ = SessionMode::LanHost;
	state_ = ConnectionState::Connecting;
	project_name_ = project_name.empty() ? context_->subsController->Filename().filename().string() : project_name;
	nickname_ = GetDefaultNickname();
	policy_ = policy;
	lan_port_ = port == 0 ? 36921 : port;
	room_key_ = GenerateRoomKey();
	has_room_key_ = true;
	self_peer_id_ = 1;
	host_peer_id_ = 1;
	failover_.Reset(1, 1);
	rev_ = 1;
	document_synced_ = true;
	local_undo_.Clear();

	EnsureSyncUids(*context_->ass, self_peer_id_, local_uid_seq_);
	shadow_ = CaptureShadow(*context_->ass);

	CollabMember self;
	self.peer_id = 1;
	self.nickname = nickname_;
	self.color = ColorForPeer(1);
	self.role = Role::Host;
	self.perm_mask = PERM_ALL;
	self.is_self = true;
	self.is_host = true;
	members_[1] = self;

	transport_ = CreateLanHostTransport("", lan_port_);
	if (!transport_->Start(MakeTransportCallbacks(), err_out)) {
		Leave();
		return false;
	}
	lan_port_ = transport_->BoundPort();
	room_code_ = "LAN:" + std::to_string(lan_port_);
	state_ = ConnectionState::Connected;

	if (context_->selectionController)
		active_line_conn_ = context_->selectionController->AddActiveLineListener(&CollabController::OnLocalActiveLineChanged, this);
	if (context_->videoController)
		video_seek_conn_ = context_->videoController->AddSeekListener(&CollabController::OnLocalVideoSeek, this);

	if (enable_discovery) {
		lan_discovery_ = std::make_unique<LanDiscovery>();
		lan_discovery_->StartAnnouncing(
			lan_port_, project_name_, nickname_,
			[this]() -> uint32_t { return static_cast<uint32_t>(members_.size()); },
			16, true);
	}

	PushSystemChat("LAN collaboration room started on " + GetLanAddress());
	StateChanged();
	return true;
}

bool CollabController::StartRelayHost(std::string const& relay_url, std::string const& access_token, std::string const& project_name, RoomPolicy const& policy, std::string &err_out) {
	Leave();
	std::string url = relay_url.empty() ? GetDefaultRelayUrl() : relay_url;
	if (url.empty()) {
		err_out = "No relay server URL configured.";
		return false;
	}
	intentional_leave_ = false;
	mode_ = SessionMode::RelayHost;
	state_ = ConnectionState::Connecting;
	relay_url_ = url;
	relay_access_token_ = access_token;
	project_name_ = project_name.empty() ? context_->subsController->Filename().filename().string() : project_name;
	nickname_ = GetDefaultNickname();
	policy_ = policy;
	room_key_ = GenerateRoomKey();
	has_room_key_ = true;
	rev_ = 1;
	document_synced_ = true;
	local_undo_.Clear();

	EnsureSyncUids(*context_->ass, 1, local_uid_seq_);
	shadow_ = CaptureShadow(*context_->ass);

	transport_ = CreateRelayClientTransport(relay_url_, relay_access_token_);
	if (!transport_) {
		err_out = "WSS transport is unavailable in this build (libcurl WebSocket support required).";
		Leave();
		return false;
	}

	if (!transport_->Start(MakeTransportCallbacks(), err_out)) {
		Leave();
		return false;
	}

	if (context_->selectionController)
		active_line_conn_ = context_->selectionController->AddActiveLineListener(&CollabController::OnLocalActiveLineChanged, this);
	if (context_->videoController)
		video_seek_conn_ = context_->videoController->AddSeekListener(&CollabController::OnLocalVideoSeek, this);

	StateChanged();
	return true;
}

bool CollabController::AttachRelayHost(std::string const& relay_url, std::string const& room_code, std::string const& host_secret, Key256 const& room_key, std::string &err_out) {
	Leave();
	intentional_leave_ = false;
	mode_ = SessionMode::RelayHost;
	state_ = ConnectionState::Connecting;
	relay_url_ = relay_url.empty() ? GetDefaultRelayUrl() : relay_url;
	room_code_ = FormatRoomCode(room_code);
	host_secret_ = host_secret;
	room_key_ = room_key;
	has_room_key_ = true;
	nickname_ = GetDefaultNickname();
	rev_ = 1;
	document_synced_ = true;
	local_undo_.Clear();

	EnsureSyncUids(*context_->ass, 1, local_uid_seq_);
	shadow_ = CaptureShadow(*context_->ass);

	transport_ = CreateRelayClientTransport(relay_url_, relay_access_token_);
	if (!transport_) {
		err_out = "WSS transport unavailable";
		Leave();
		return false;
	}
	if (!transport_->Start(MakeTransportCallbacks(), err_out)) {
		Leave();
		return false;
	}
	if (context_->selectionController)
		active_line_conn_ = context_->selectionController->AddActiveLineListener(&CollabController::OnLocalActiveLineChanged, this);
	if (context_->videoController)
		video_seek_conn_ = context_->videoController->AddSeekListener(&CollabController::OnLocalVideoSeek, this);
	StateChanged();
	return true;
}

bool CollabController::JoinTarget(std::string const& raw_input, std::string const& relay_override, std::string const& nickname, std::string &err_out) {
	std::string def_relay = relay_override.empty() ? GetDefaultRelayUrl() : relay_override;
	auto parsed = ParseSyncTarget(raw_input, def_relay);
	if (parsed.mode == ParsedSyncTarget::Mode::Invalid) {
		err_out = "Could not parse share link, invite code, or LAN address.";
		return false;
	}
	if (parsed.mode == ParsedSyncTarget::Mode::RelayHostAttach) {
		if (!parsed.room_key) {
			err_out = "Host attach URI is missing E2EE key (#k=...).";
			return false;
		}
		return AttachRelayHost(parsed.relay_url, parsed.room_code, parsed.host_secret, *parsed.room_key, err_out);
	}

	Leave();
	intentional_leave_ = false;
	nickname_ = nickname.empty() ? (!parsed.nickname.empty() ? parsed.nickname : GetDefaultNickname()) : nickname;
	if (!IsValidCollabNickname(nickname_, &err_out)) {
		Leave();
		return false;
	}
	pending_join_pass_ = parsed.join_pass;
	local_undo_.Clear();
	document_synced_ = false;
	state_ = ConnectionState::Connecting;

	if (parsed.mode == ParsedSyncTarget::Mode::DirectWS) {
		mode_ = SessionMode::LanPeer;
		lan_host_ = parsed.host;
		lan_port_ = parsed.port;
		room_code_ = parsed.host + ":" + std::to_string(parsed.port);
		if (parsed.room_key) {
			room_key_ = *parsed.room_key;
			has_room_key_ = true;
		}
		pending_invite_code_ = parsed.invite_code;
		transport_ = CreateDirectWsClientTransport(parsed.host, parsed.port, "/");
	} else {
		mode_ = SessionMode::RelayPeer;
		relay_url_ = parsed.relay_url.empty() ? def_relay : parsed.relay_url;
		if (relay_url_.empty()) {
			err_out = "No relay server URL configured.";
			Leave();
			return false;
		}
		room_code_ = parsed.room_code;
		pending_invite_code_ = parsed.invite_code;
		if (parsed.room_key) {
			room_key_ = *parsed.room_key;
			has_room_key_ = true;
		}
		transport_ = CreateRelayClientTransport(relay_url_);
	}

	if (!transport_) {
		err_out = "WebSocket transport unavailable in this build.";
		Leave();
		return false;
	}

	if (!transport_->Start(MakeTransportCallbacks(), err_out)) {
		Leave();
		return false;
	}

	if (context_->selectionController)
		active_line_conn_ = context_->selectionController->AddActiveLineListener(&CollabController::OnLocalActiveLineChanged, this);
	if (context_->videoController)
		video_seek_conn_ = context_->videoController->AddSeekListener(&CollabController::OnLocalVideoSeek, this);

	StateChanged();
	return true;
}

bool CollabController::HandleSyncUri(std::string const& uri, std::string &err_out) {
	return JoinTarget(uri, "", GetDefaultNickname(), err_out);
}

void CollabController::Leave(std::string const& reason) {
	intentional_leave_ = true;
	reconnect_timer_.Stop();
	presence_timer_.Stop();
	reconnect_attempts_ = 0;
	presence_dirty_ = false;

	if (lan_discovery_) {
		lan_discovery_->Stop();
		lan_discovery_.reset();
	}
	if (transport_) {
		transport_->Stop();
		transport_.reset();
	}
	active_line_conn_.Disconnect();
	video_seek_conn_.Disconnect();

	bool was_active = mode_ != SessionMode::Offline;
	mode_ = SessionMode::Offline;
	state_ = ConnectionState::Disconnected;
	self_peer_id_ = 0;
	host_peer_id_ = 0;
	follow_peer_id_ = 0;
	rev_ = 0;
	document_synced_ = false;
	has_room_key_ = false;
	room_code_.clear();
	host_secret_.clear();
	pending_invite_code_.clear();
	pending_join_pass_.clear();
	peer_reconnect_token_.clear();
	lan_host_.clear();
	members_.clear();
	line_locks_.clear();
	rev_history_.clear();
	edit_history_.clear();
	issued_invites_.clear();
	seen_e2ee_nonces_.clear();
	seen_e2ee_nonce_order_.clear();
	shared_images_.clear();
	voice_speakers_.clear();
	failover_timer_.Stop();
	failover_.Reset(0, 1);
	unread_messages_ = 0;
	last_sent_presence_uid_ = 0;
	last_sent_presence_video_ms_ = -2;
	local_undo_.Clear();

	if (was_active) {
		if (!reason.empty()) PushSystemChat("Disconnected: " + reason);
		StateChanged();
		PresenceChanged();
	}
}

std::string CollabController::GetVoiceRoomUrl() const {
	if (mode_ != SessionMode::RelayHost && mode_ != SessionMode::RelayPeer) return {};
	std::string origin = RelayHttpOrigin();
	if (origin.empty() || room_code_.empty()) return {};
	std::string url = origin + "/voice/" + UrlEncode(room_code_);
	if (!nickname_.empty())
		url += "?nick=" + UrlEncode(nickname_);
	return url;
}

void CollabController::ClearUnreadMessages() {
	if (unread_messages_ != 0) {
		unread_messages_ = 0;
		StateChanged();
	}
}

std::string CollabController::ActiveVoiceSpeaker() const {
	if (voice_speakers_.empty()) return {};
	return voice_speakers_.begin()->second;
}

std::string CollabController::GetShareWebLink() const {
	if (mode_ == SessionMode::LanHost || mode_ == SessionMode::LanPeer) return GetShareProtocolUri();
	std::string origin = RelayHttpOrigin();
	if (origin.empty() || room_code_.empty()) return {};
	std::string link = origin + "/join/" + room_code_;
	if (has_room_key_)
		link += "#k=" + Base64UrlEncode(room_key_.data(), room_key_.size());
	return link;
}

std::string CollabController::GetShareProtocolUri() const {
	if (mode_ == SessionMode::LanHost) {
		std::string uri = "ws://" + GetLanAddress();
		if (has_room_key_)
			uri += "#k=" + Base64UrlEncode(room_key_.data(), room_key_.size());
		return uri;
	}
	if (mode_ == SessionMode::LanPeer) {
		return {};
	}
	if (relay_url_.empty() || room_code_.empty()) return {};
	std::string uri = "aegisub-sync://v1/join?relay=" + UrlEncode(relay_url_) + "&room=" + UrlEncode(room_code_);
	if (has_room_key_)
		uri += "#k=" + Base64UrlEncode(room_key_.data(), room_key_.size());
	return uri;
}

std::string CollabController::GetLanAddress() const {
	auto ips = GetLocalLanIPs();
	return (ips.empty() ? std::string("127.0.0.1") : ips.front()) + ":" + std::to_string(lan_port_);
}

wxString CollabController::GetStatusBarText() const {
	if (!IsActive()) return wxString();
	wxString mode_str = (mode_ == SessionMode::LanHost || mode_ == SessionMode::LanPeer) ? _("LAN") : _("Relay");
	wxString state_str;
	if (state_ == ConnectionState::Connected)
		state_str = wxString::FromUTF8("\xE2\x97\x8F ");
	else if (state_ == ConnectionState::Reconnecting)
		state_str = wxString::FromUTF8("\xE2\x9F\xB3 ") + _("Reconnecting") + " ";
	else
		state_str = wxString::FromUTF8("\xE2\x97\x8B ");
	wxString txt = state_str + mode_str +
	       (room_code_.empty() ? wxString() : (" | " + to_wx(room_code_))) +
	       wxString::Format(" | %zu ", members_.size()) + _("online") +
	       " | " + to_wx(RoleToString(SelfRole()));
	if (unread_messages_ > 0)
		txt += wxString::Format(" | [%zu ", unread_messages_) + _("new") + "]";
	if (std::string spk = ActiveVoiceSpeaker(); !spk.empty())
		txt += wxString::FromUTF8(" | \xF0\x9F\x8E\xA4 ") + to_wx(spk);
	return txt;
}

Role CollabController::SelfRole() const {
	if (auto it = members_.find(self_peer_id_); it != members_.end())
		return it->second.role;
	return IsHost() ? Role::Host : Role::Viewer;
}

uint32_t CollabController::SelfPermMask() const {
	if (auto it = members_.find(self_peer_id_); it != members_.end())
		return it->second.perm_mask;
	return IsHost() ? PERM_ALL : PERM_NONE;
}

bool CollabController::CanLocalEditText() const {
	if (!IsActive()) return true;
	return CheckOpAllowed(SelfRole(), SelfPermMask(), OpPermissionKind::EditText, 1, policy_).allowed;
}

bool CollabController::CanLocalEditTime() const {
	if (!IsActive()) return true;
	return CheckOpAllowed(SelfRole(), SelfPermMask(), OpPermissionKind::EditTime, 1, policy_).allowed;
}

bool CollabController::CanLocalEditMeta() const {
	if (!IsActive()) return true;
	return CheckOpAllowed(SelfRole(), SelfPermMask(), OpPermissionKind::EditMeta, 1, policy_).allowed;
}

std::vector<CollabMember> CollabController::Members() const {
	std::vector<CollabMember> out;
	out.reserve(members_.size());
	for (auto const& kv : members_) out.push_back(kv.second);
	std::sort(out.begin(), out.end(), [](auto const& a, auto const& b) {
		if (a.is_host != b.is_host) return a.is_host;
		return a.peer_id < b.peer_id;
	});
	return out;
}

void CollabController::HandleTransportConnected() {
	reconnect_timer_.Stop();
	reconnect_attempts_ = 0;

	if (mode_ == SessionMode::RelayHost) {
		json::Object msg;
		if (!host_secret_.empty() && !room_code_.empty()) {
			msg["t"] = "reconnect_host";
			msg["room_code"] = room_code_;
			msg["host_secret"] = host_secret_;
		} else {
			msg["t"] = "create_room";
			msg["project_name"] = project_name_;
			if (!relay_access_token_.empty()) msg["access_token"] = relay_access_token_;
			msg["link_enabled"] = policy_.link_enabled;
			msg["approval_required"] = policy_.approval_required;
			msg["default_join_role"] = RoleToString(policy_.default_join_role);
			msg["max_peers"] = int64_t(16);
		}
		SendControlJson(0, msg);
	} else if (mode_ == SessionMode::RelayPeer) {
		json::Object msg;
		msg["nickname"] = nickname_;
		if (!peer_reconnect_token_.empty() && !room_code_.empty()) {
			msg["t"] = "reconnect_peer";
			msg["room_code"] = room_code_;
			msg["reconnect_token"] = peer_reconnect_token_;
		} else if (!pending_invite_code_.empty()) {
			msg["t"] = "redeem_invite";
			msg["invite_code_hash"] = InviteCodeIndexHash(pending_invite_code_);
		} else {
			msg["t"] = "join_room";
			msg["room_code"] = room_code_;
			if (!pending_join_pass_.empty())
				msg["join_pass"] = pending_join_pass_;
		}
		SendControlJson(0, msg);
	} else if (mode_ == SessionMode::LanPeer) {
		state_ = ConnectionState::Connected;
		json::Object hello;
		hello["t"] = "lan_hello";
		hello["nickname"] = nickname_;
		if (!pending_invite_code_.empty())
			hello["invite_code_hash"] = InviteCodeIndexHash(pending_invite_code_);
		SendControlJson(0, hello);
	}
	StateChanged();
}

void CollabController::HandleTransportDisconnected(std::string const& reason) {
	if (!IsActive() || intentional_leave_) return;
	if (mode_ == SessionMode::LanHost) {
		Leave(reason);
		return;
	}
	ScheduleReconnect(reason);
}

void CollabController::ScheduleReconnect(std::string const& reason) {
	static constexpr int kMaxAttempts = 15;
	if (reconnect_attempts_ >= kMaxAttempts) {
		std::string full_msg = "Collaboration disconnected after retries: " + reason;
		Leave(full_msg);
		NotifyStatusBar(_("Collaboration disconnected: ") + to_wx(reason));
		if (context_ && context_->parent) {
			wxMessageBox(
				_("Lost connection to the collaboration room and automatic reconnection failed.\n\nReason: ") +
				to_wx(reason) +
				_("\n\nYour local subtitles are intact. You can re-host or re-join at any time."),
				_("Collaboration Disconnected"), wxOK | wxICON_WARNING, context_->parent);
		}
		return;
	}

	++reconnect_attempts_;
	state_ = ConnectionState::Reconnecting;
	int delay_ms = std::min(5000, 1000 * reconnect_attempts_);
	PushSystemChat("Connection interrupted (" + reason + "). Reconnecting in " +
		std::to_string(delay_ms / 1000) + "s (attempt " + std::to_string(reconnect_attempts_) + "/" + std::to_string(kMaxAttempts) + ")...");
	NotifyStatusBar(_("Collaboration connection interrupted, reconnecting..."));
	StateChanged();
	reconnect_timer_.StartOnce(delay_ms);
}

void CollabController::AttemptReconnect() {
	if (!IsActive() || intentional_leave_ || state_ != ConnectionState::Reconnecting) return;
	if (transport_) {
		transport_->Stop();
		transport_.reset();
	}

	std::string err;
	if (mode_ == SessionMode::LanPeer) {
		if (lan_host_.empty()) {
			Leave("Missing LAN host address");
			return;
		}
		transport_ = CreateDirectWsClientTransport(lan_host_, lan_port_, "/");
	} else if (mode_ == SessionMode::RelayHost) {
		transport_ = CreateRelayClientTransport(relay_url_, relay_access_token_);
	} else if (mode_ == SessionMode::RelayPeer) {
		transport_ = CreateRelayClientTransport(relay_url_);
	}

	if (!transport_ || !transport_->Start(MakeTransportCallbacks(), err)) {
		ScheduleReconnect(err.empty() ? "transport start failed" : err);
	}
}

void CollabController::HandleLanPeerConnected(uint32_t peer_id) {
	CollabMember m;
	m.peer_id = peer_id;
	m.nickname = "Peer #" + std::to_string(peer_id);
	m.color = ColorForPeer(peer_id);
	m.role = policy_.default_join_role;
	m.perm_mask = DefaultPermMaskForRole(m.role);
	m.pending_approval = policy_.approval_required;
	members_[peer_id] = m;
	StateChanged();
}

void CollabController::HandleLanPeerDisconnected(uint32_t peer_id) {
	std::string name = "Peer #" + std::to_string(peer_id);
	if (auto it = members_.find(peer_id); it != members_.end()) {
		name = it->second.nickname;
		members_.erase(it);
	}
	for (auto it = line_locks_.begin(); it != line_locks_.end(); ) {
		if (it->second == peer_id) it = line_locks_.erase(it);
		else ++it;
	}
	PushSystemChat(name + " left the room.");
	BroadcastRoomState();
	StateChanged();
	PresenceChanged();
}

void CollabController::HandleTransportText(uint32_t peer_id, std::string const& text) {
	json::Object obj;
	if (!parse_json_obj(text, obj)) return;
	HandleControlJson(peer_id, obj);
}

void CollabController::HandleControlJson(uint32_t from_peer, json::Object const& msg) {
	std::string t = jstr(msg, "t");
	if (t == "pong") return;

	if (t == "error") {
		std::string code = jstr(msg, "code");
		std::string m = jstr(msg, "message");
		PushSystemChat("Server error [" + code + "]: " + m);
		NotifyStatusBar(to_wx(m));
		if (code == "RECONNECT_DENIED" && mode_ == SessionMode::RelayPeer && !room_code_.empty()) {
			peer_reconnect_token_.clear();
			json::Object retry;
			retry["t"] = "join_room";
			retry["room_code"] = room_code_;
			retry["nickname"] = nickname_;
			SendControlJson(0, retry);
			return;
		}
		if (code == "AUTH_REQUIRED" || code == "ROOM_NOT_FOUND" ||
		    code == "INVITE_UNAVAILABLE" || code == "LINK_DISABLED" ||
		    code == "BANNED" || code == "UNAUTHORIZED") {
			Leave(m);
			if (context_ && context_->parent) {
				wxMessageBox(_("Collaboration ended: ") + to_wx(m), _("Collaboration"), wxOK | wxICON_WARNING, context_->parent);
			}
		}
		return;
	}

	if (t == "room_created" || t == "host_attached") {
		bool was_reattach = (t == "host_attached" && !members_.empty());
		room_code_ = jstr(msg, "room_code");
		if (std::string hs = jstr(msg, "host_secret"); !hs.empty())
			host_secret_ = hs;
		self_peer_id_ = static_cast<uint32_t>(jint(msg, "peer_id", 1));
		host_peer_id_ = self_peer_id_;
		uint64_t msg_epoch = static_cast<uint64_t>(jint(msg, "host_epoch", 0));
		if (was_reattach)
			failover_.OnHostReconnected(host_peer_id_, msg_epoch);
		else
			failover_.Reset(host_peer_id_, msg_epoch ? msg_epoch : 1);
		failover_timer_.Stop();
		state_ = ConnectionState::Connected;
		reconnect_attempts_ = 0;

		CollabMember self;
		self.peer_id = self_peer_id_;
		self.nickname = nickname_;
		self.color = ColorForPeer(self_peer_id_);
		self.role = Role::Host;
		self.perm_mask = PERM_ALL;
		self.is_self = true;
		self.is_host = true;
		members_[self_peer_id_] = self;

		PushSystemChat(was_reattach ? ("Reconnected as Host to room " + room_code_) : ("Relay room ready: " + room_code_));
		if (was_reattach) {
			BroadcastRoomState();
			BroadcastFullSnapshot();
		}
		StateChanged();
		return;
	}

	if (t == "host_reconnected" && !IsHost()) {
		uint32_t new_host = static_cast<uint32_t>(jint(msg, "host_peer_id", host_peer_id_));
		uint64_t msg_epoch = static_cast<uint64_t>(jint(msg, "host_epoch", 0));
		if (!failover_.OnHostReconnected(new_host, msg_epoch)) {
			// Ignore stale-epoch reconnect from an old partitioned host
			return;
		}
		failover_timer_.Stop();
		host_peer_id_ = failover_.HostPeerId();
		PushSystemChat("Host reconnected to room (epoch #" + std::to_string(failover_.Epoch()) + ").");
		NotifyStatusBar(_("Collaboration host reconnected."));
		// Re-announce hello so host syncs any missed changes cleanly
		json::Object hello;
		hello["t"] = "hello";
		hello["nickname"] = nickname_;
		hello["role"] = RoleToString(SelfRole());
		hello["perm_mask"] = int64_t(SelfPermMask());
		SendAppMessage(host_peer_id_, hello, false, false);
		StateChanged();
		return;
	}

	if (t == "voice_state") {
		uint32_t vpid = static_cast<uint32_t>(jint(msg, "peer_id"));
		std::string vnick = SanitizePlainChatText(jstr(msg, "nickname"), 64);
		bool speaking = jbool(msg, "speaking", false);
		if (vpid != 0) {
			if (speaking && !vnick.empty()) {
				voice_speakers_[vpid] = vnick;
				NotifyStatusBar(wxString::FromUTF8("\xF0\x9F\x8E\xA4 ") + to_wx(vnick) + " " + _("is speaking..."));
			} else {
				voice_speakers_.erase(vpid);
			}
			StateChanged();
		}
		return;
	}

	if (t == "voice_peer_joined") {
		std::string vnick = SanitizePlainChatText(jstr(msg, "nickname"), 64);
		if (!vnick.empty()) {
			PushSystemChat(vnick + " joined P2P voice channel.");
			NotifyStatusBar(wxString::FromUTF8("\xF0\x9F\x8E\xA4 ") + to_wx(vnick) + " " + _("joined voice"));
		}
		return;
	}

	if (t == "voice_peer_left") {
		uint32_t vpid = static_cast<uint32_t>(jint(msg, "peer_id"));
		voice_speakers_.erase(vpid);
		StateChanged();
		return;
	}

	if (t == "room_joined") {
		room_code_ = jstr(msg, "room_code");
		self_peer_id_ = static_cast<uint32_t>(jint(msg, "peer_id"));
		host_peer_id_ = static_cast<uint32_t>(jint(msg, "host_peer_id", 1));
		uint64_t joined_epoch = static_cast<uint64_t>(jint(msg, "host_epoch", 1));
		failover_.Reset(host_peer_id_, joined_epoch ? joined_epoch : 1);
		failover_timer_.Stop();
		peer_reconnect_token_ = jstr(msg, "reconnect_token");
		state_ = ConnectionState::Connected;

		// If joined via single-use invite, unwrap E2EE room key locally!
		std::string wrapped = jstr(msg, "wrapped_room_key");
		if (!wrapped.empty() && !pending_invite_code_.empty()) {
			auto unwrapped = UnwrapRoomKeyFromInvite(pending_invite_code_, room_code_, wrapped);
			if (unwrapped) {
				room_key_ = *unwrapped;
				has_room_key_ = true;
			} else {
				PushSystemChat("Failed to unwrap E2EE room key with invite code.");
			}
		}

		CollabMember self;
		self.peer_id = self_peer_id_;
		self.nickname = nickname_;
		self.color = ColorForPeer(self_peer_id_);
		self.role = RoleFromString(jstr(msg, "assigned_role"));
		uint32_t mask = static_cast<uint32_t>(jint(msg, "assigned_perm_mask"));
		self.perm_mask = mask != 0 ? mask : DefaultPermMaskForRole(self.role);
		self.is_self = true;
		self.is_host = (self_peer_id_ == host_peer_id_);
		members_[self_peer_id_] = self;

		// Send encrypted hello to host so host sends full snapshot
		json::Object hello;
		hello["t"] = "hello";
		hello["nickname"] = nickname_;
		hello["role"] = RoleToString(self.role);
		hello["perm_mask"] = int64_t(self.perm_mask);
		hello["invite_id"] = jint(msg, "invite_id");
		hello["invite_label"] = jstr(msg, "invite_label");
		SendAppMessage(host_peer_id_, hello, false, false);

		PushSystemChat("Joined room " + room_code_ + " as " + RoleToString(self.role));
		StateChanged();
		return;
	}

	if (t == "peer_joined" && IsHost()) {
		uint32_t pid = static_cast<uint32_t>(jint(msg, "peer_id"));
		if (pid == 0 || pid == self_peer_id_) return;
		CollabMember m;
		m.peer_id = pid;
		std::string lbl = jstr(msg, "invite_label");
		m.nickname = lbl.empty() ? ("Peer #" + std::to_string(pid)) : lbl;
		m.color = ColorForPeer(pid);
		std::string rstr = jstr(msg, "assigned_role");
		m.role = rstr.empty() ? policy_.default_join_role : RoleFromString(rstr);
		uint32_t pmask = static_cast<uint32_t>(jint(msg, "assigned_perm_mask"));
		m.perm_mask = (pmask != 0 || m.role == Role::Viewer) ? pmask : DefaultPermMaskForRole(m.role);
		m.invite_id = jint(msg, "invite_id");
		// Single-use invited members bypass waiting room approval automatically
		m.pending_approval = (m.invite_id == 0) && policy_.approval_required;
		members_[pid] = m;
		StateChanged();
		return;
	}

	if (t == "peer_left") {
		uint32_t pid = static_cast<uint32_t>(jint(msg, "peer_id"));
		if (auto it = members_.find(pid); it != members_.end()) {
			PushSystemChat(it->second.nickname + " left the room.");
			members_.erase(it);
		}
		for (auto it = line_locks_.begin(); it != line_locks_.end(); ) {
			if (it->second == pid) it = line_locks_.erase(it);
			else ++it;
		}
		if (IsHost()) BroadcastRoomState();
		StateChanged();
		PresenceChanged();
		return;
	}

	if (t == "kicked" || t == "room_closed") {
		std::string why = jstr(msg, "message");
		Leave(why);
		if (context_ && context_->parent && !why.empty()) {
			wxMessageBox(_("Collaboration session ended: ") + to_wx(why), _("Collaboration"), wxOK | wxICON_INFORMATION, context_->parent);
		}
		return;
	}

	if (t == "host_disconnected") {
		int grace_sec = static_cast<int>(jint(msg, "grace_sec", 30));
		int64_t now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
			std::chrono::steady_clock::now().time_since_epoch()).count();
		failover_.OnHostDisconnected(now_ms, grace_sec);
		if (!IsHost())
			failover_timer_.Start(1000);
		PushSystemChat("Host temporarily disconnected (grace window " + std::to_string(grace_sec) + "s)...");
		StateChanged();
		return;
	}

	if (t == "host_timeout" && !IsHost()) {
		OnFailoverTick(true);
		return;
	}

	if (t == "host_changed") {
		uint32_t new_host = static_cast<uint32_t>(jint(msg, "host_peer_id"));
		uint64_t msg_epoch = static_cast<uint64_t>(jint(msg, "host_epoch", 0));
		uint32_t prev_host = host_peer_id_;
		if (!failover_.OnHostChanged(new_host, msg_epoch)) {
			// Stale epoch host_changed ignored to prevent split-brain
			return;
		}
		failover_timer_.Stop();
		host_peer_id_ = failover_.HostPeerId();

		// Release any line locks previously held by the departed host
		if (prev_host != 0 && prev_host != new_host) {
			for (auto it = line_locks_.begin(); it != line_locks_.end(); ) {
				if (it->second == prev_host) it = line_locks_.erase(it);
				else ++it;
			}
		}

		for (auto &kv : members_) {
			kv.second.is_host = (kv.first == new_host);
			if (kv.first == new_host) {
				kv.second.role = Role::Host;
				kv.second.perm_mask = PERM_ALL;
			} else if (kv.first == prev_host && kv.second.role == Role::Host) {
				kv.second.role = Role::CoHost;
				kv.second.perm_mask = DefaultPermMaskForRole(Role::CoHost);
			}
		}
		if (new_host == self_peer_id_) {
			mode_ = SessionMode::RelayHost;
			host_secret_ = jstr(msg, "host_secret");
			rev_history_.clear();
			shadow_ = CaptureShadow(*context_->ass);
			++rev_;
			PushSystemChat("You are now the room Host (epoch #" + std::to_string(failover_.Epoch()) + ").");
			BroadcastRoomState();
			BroadcastFullSnapshot("Host failover completed (epoch #" + std::to_string(failover_.Epoch()) + ")");
		} else {
			if (IsHost()) {
				// Demote former partitioned host cleanly to peer to eliminate split-brain
				mode_ = SessionMode::RelayPeer;
				host_secret_.clear();
				PushSystemChat("Host authority moved to Peer #" + std::to_string(new_host)
					+ " (epoch #" + std::to_string(failover_.Epoch()) + "); demoted to Co-Host.");
				RequestResyncFromHost();
			} else {
				PushSystemChat("Host transferred to Peer #" + std::to_string(new_host)
					+ " (epoch #" + std::to_string(failover_.Epoch()) + ").");
			}
		}
		StateChanged();
		PresenceChanged();
		return;
	}

	// LAN direct handshake
	if (t == "lan_hello" && mode_ == SessionMode::LanHost && from_peer != 0) {
		std::string nick = jstr(msg, "nickname");
		std::string nick_err;
		if (!IsValidCollabNickname(nick, &nick_err)) {
			json::Object err;
			err["t"] = "error";
			err["code"] = "INVALID_NICKNAME";
			err["message"] = nick_err;
			SendControlJson(from_peer, err);
			transport_->DisconnectPeer(from_peer);
			return;
		}
		auto &m = members_[from_peer];
		m.peer_id = from_peer;
		m.nickname = nick;
		m.color = ColorForPeer(from_peer);

		std::string inv_hash = jstr(msg, "invite_code_hash");
		std::string wrapped_out;
		if (!inv_hash.empty()) {
			bool matched = false;
			for (auto &inv : issued_invites_) {
				if (!inv.revoked && inv.used_count < inv.max_uses && inv.code_hash == inv_hash) {
					inv.used_count++;
					m.role = inv.role;
					m.perm_mask = inv.perm_mask;
					m.invite_id = inv.id;
					m.pending_approval = false;
					if (!inv.label.empty()) m.nickname = inv.label;
					wrapped_out = inv.wrapped_room_key;
					matched = true;
					break;
				}
			}
			if (!matched) {
				json::Object err;
				err["t"] = "error";
				err["code"] = "INVITE_UNAVAILABLE";
				err["message"] = "LAN invite code is invalid, revoked, or already used";
				SendControlJson(from_peer, err);
				transport_->DisconnectPeer(from_peer);
				return;
			}
		}

		json::Object ack;
		ack["t"] = "lan_welcome";
		ack["peer_id"] = int64_t(from_peer);
		ack["host_peer_id"] = int64_t(1);
		ack["room_code"] = room_code_;
		ack["assigned_role"] = RoleToString(m.role);
		ack["assigned_perm_mask"] = int64_t(m.perm_mask);
		if (!wrapped_out.empty()) {
			ack["wrapped_room_key"] = wrapped_out;
		} else if (policy_.link_enabled && !m.pending_approval && has_room_key_) {
			// LAN direct discovery joins do not carry #k= in UDP beacons; share session key directly over LAN
			ack["lan_session_key"] = Base64UrlEncode(room_key_.data(), room_key_.size());
		}
		SendControlJson(from_peer, ack);

		if (!m.pending_approval) {
			SendFullSnapshotTo(from_peer);
			BroadcastRoomState();
			PushSystemChat(m.nickname + " joined the LAN room.");
		} else {
			PushSystemChat(m.nickname + " is waiting for Host approval.");
		}
		StateChanged();
		return;
	}

	if (t == "lan_welcome" && mode_ == SessionMode::LanPeer) {
		self_peer_id_ = static_cast<uint32_t>(jint(msg, "peer_id"));
		host_peer_id_ = static_cast<uint32_t>(jint(msg, "host_peer_id", 1));
		std::string rc = jstr(msg, "room_code");
		if (!rc.empty()) room_code_ = rc;
		std::string wrapped = jstr(msg, "wrapped_room_key");
		if (!wrapped.empty() && !pending_invite_code_.empty()) {
			if (auto unwrapped = UnwrapRoomKeyFromInvite(pending_invite_code_, room_code_, wrapped)) {
				room_key_ = *unwrapped;
				has_room_key_ = true;
			}
		} else if (!has_room_key_) {
			std::string lan_key_b64 = jstr(msg, "lan_session_key");
			if (!lan_key_b64.empty()) {
				if (auto raw = Base64UrlDecode(lan_key_b64); raw && raw->size() == 32) {
					std::memcpy(room_key_.data(), raw->data(), 32);
					has_room_key_ = true;
				}
			}
		}
		CollabMember self;
		self.peer_id = self_peer_id_;
		self.nickname = nickname_;
		self.color = ColorForPeer(self_peer_id_);
		self.role = RoleFromString(jstr(msg, "assigned_role"));
		self.perm_mask = static_cast<uint32_t>(jint(msg, "assigned_perm_mask"));
		self.is_self = true;
		members_[self_peer_id_] = self;
		PushSystemChat("Connected to LAN room " + room_code_);
		StateChanged();
		return;
	}

	if (t == "lan_key" && mode_ == SessionMode::LanPeer) {
		if (!has_room_key_) {
			std::string lan_key_b64 = jstr(msg, "lan_session_key");
			if (!lan_key_b64.empty()) {
				if (auto raw = Base64UrlDecode(lan_key_b64); raw && raw->size() == 32) {
					std::memcpy(room_key_.data(), raw->data(), 32);
					has_room_key_ = true;
				}
			}
		}
		return;
	}
}

void CollabController::HandleTransportBinary(uint32_t lan_peer_id, std::vector<uint8_t> const& data) {
	auto hdr = ParseBinaryHeader(data.data(), data.size());
	if (!hdr) return;

	uint32_t sender = (mode_ == SessionMode::LanHost && lan_peer_id != 0) ? lan_peer_id : hdr->from_peer_id;
	const uint8_t *payload_ptr = data.data() + kBinaryHeaderSize;
	size_t payload_len = data.size() - kBinaryHeaderSize;

	std::vector<uint8_t> plain;
	if (hdr->flags & kFlagEncryptedE2E) {
		if (!has_room_key_) {
			PushSystemChat("Received encrypted frame but room E2EE key is missing.");
			return;
		}
		auto dec = OpenPayload(room_key_, payload_ptr, payload_len);
		if (!dec) {
			PushSystemChat("Failed to decrypt frame (wrong room key or tampered frame).");
			return;
		}
		// Anti-replay: reject duplicate authenticated 96-bit GCM nonces within the session.
		if (payload_len >= 12) {
			std::string nonce_key(reinterpret_cast<const char *>(payload_ptr), 12);
			if (!seen_e2ee_nonces_.insert(nonce_key).second)
				return;
			seen_e2ee_nonce_order_.push_back(std::move(nonce_key));
			static constexpr size_t kMaxTrackedNonces = 8192;
			if (seen_e2ee_nonce_order_.size() > kMaxTrackedNonces) {
				seen_e2ee_nonces_.erase(seen_e2ee_nonce_order_.front());
				seen_e2ee_nonce_order_.pop_front();
			}
		}
		plain = std::move(*dec);
	} else {
		plain.assign(payload_ptr, payload_ptr + payload_len);
	}

	if (hdr->flags & kFlagCompressed) {
		auto inf = ZlibDecompress(plain.data(), plain.size());
		if (!inf) return;
		plain = std::move(*inf);
	}

	json::Object obj;
	if (!parse_json_obj(std::string_view(reinterpret_cast<const char *>(plain.data()), plain.size()), obj))
		return;
	HandleEncryptedAppMessage(sender, obj);
}

void CollabController::HandleEncryptedAppMessage(uint32_t from_peer, json::Object const& msg) {
	std::string t = jstr(msg, "t");

	if (t == "hello" && IsHost()) {
		std::string nick = jstr(msg, "nickname");
		if (!IsValidCollabNickname(nick)) {
			KickMember(from_peer);
			PushSystemChat("Blocked peer #" + std::to_string(from_peer) + " due to invalid nickname.");
			return;
		}
		auto &m = members_[from_peer];
		m.peer_id = from_peer;
		m.nickname = nick;
		m.color = ColorForPeer(from_peer);
		if (!m.pending_approval) {
			SendFullSnapshotTo(from_peer);
			BroadcastRoomState();
			PushSystemChat(m.nickname + " joined the room.");
		} else {
			PushSystemChat(m.nickname + " is requesting approval to join.");
		}
		StateChanged();
		return;
	}

	if (t == "resync_req" && IsHost()) {
		SendFullSnapshotTo(from_peer);
		return;
	}

	if (t == "snapshot_full" && !IsHost()) {
		uint64_t msg_epoch = static_cast<uint64_t>(jint(msg, "host_epoch", 0));
		if (!failover_.AcceptAuthorityMessage(msg_epoch, from_peer))
			return;
		if (msg_epoch > failover_.Epoch())
			failover_.OnHostChanged(from_peer ? from_peer : host_peer_id_, msg_epoch);
		ApplyIncomingSnapshot(msg);
		return;
	}

	if (t == "room_state" && !IsHost()) {
		uint64_t msg_epoch = static_cast<uint64_t>(jint(msg, "host_epoch", 0));
		if (!failover_.AcceptAuthorityMessage(msg_epoch, from_peer))
			return;
		policy_.global_frozen = jbool(msg, "frozen");
		policy_.link_enabled = jbool(msg, "link_enabled", true);
		policy_.approval_required = jbool(msg, "approval_required");
		policy_.bulk_op_threshold = static_cast<uint32_t>(jint(msg, "bulk_threshold", 50));

		if (auto it = msg.find("members"); it != msg.end()) {
			std::unordered_map<uint32_t, CollabMember> next;
			for (auto const& el : static_cast<json::Array const&>(it->second)) {
				auto const& mo = static_cast<json::Object const&>(el);
				CollabMember m;
				m.peer_id = static_cast<uint32_t>(jint(mo, "peer_id"));
				m.nickname = jstr(mo, "nickname");
				m.color = ColorForPeer(m.peer_id);
				m.role = RoleFromString(jstr(mo, "role"));
				m.perm_mask = static_cast<uint32_t>(jint(mo, "perm_mask"));
				m.is_host = jbool(mo, "is_host");
				m.is_self = (m.peer_id == self_peer_id_);
				m.pending_approval = jbool(mo, "pending");
				if (auto old = members_.find(m.peer_id); old != members_.end()) {
					m.active_uid = old->second.active_uid;
					m.active_row = old->second.active_row;
					m.video_ms = old->second.video_ms;
				}
				next[m.peer_id] = std::move(m);
			}
			members_ = std::move(next);
		}
		if (auto it = msg.find("locks"); it != msg.end()) {
			line_locks_.clear();
			for (auto const& el : static_cast<json::Array const&>(it->second)) {
				auto const& lo = static_cast<json::Object const&>(el);
				uint64_t uid = 0;
				try { uid = std::stoull(jstr(lo, "uid")); } catch (...) {}
				uint32_t owner = static_cast<uint32_t>(jint(lo, "owner"));
				if (uid != 0 && owner != 0) line_locks_[uid] = owner;
			}
		}
		StateChanged();
		PresenceChanged();
		return;
	}

	if (t == "op_propose" && IsHost()) {
		auto mit = members_.find(from_peer);
		if (mit == members_.end() || mit->second.pending_approval) return;

		auto ops_it = msg.find("ops");
		if (ops_it == msg.end()) return;
		auto ops = DeserializeOps(static_cast<json::Array const&>(ops_it->second));
		if (ops.empty()) return;

		uint64_t base_rev = static_cast<uint64_t>(jint(msg, "base_rev", 0));
		PeerIdentity proposer;
		proposer.peer_id = mit->second.peer_id;
		proposer.role = mit->second.role;
		proposer.perm_mask = mit->second.perm_mask;
		proposer.is_host = mit->second.is_host;
		proposer.pending_approval = mit->second.pending_approval;

		MergeResolution res = ResolveProposalWith3WayMerge(
			shadow_, rev_, rev_history_, proposer, policy_, line_locks_, base_rev, ops);

		if (!res.accepted) {
			// Reject with structured conflict details & send back authoritative snapshot so peer converges cleanly
			json::Object rej;
			rej["t"] = "op_reject";
			rej["host_epoch"] = int64_t(failover_.Epoch());
			rej["client_op_id"] = jstr(msg, "client_op_id");
			rej["reason"] = res.reason;
			rej["is_conflict"] = (res.conflict_kind != ConflictKind::PermissionOrLockDenied);
			if (!res.conflicts.empty()) {
				auto const& fc = res.conflicts.front();
				rej["conflict_uid"] = std::to_string(fc.uid);
				rej["conflict_fields"] = DescribeFieldMask(fc.conflicting_fields);
				rej["remote_preview"] = fc.remote_preview;
				rej["local_preview"] = fc.local_preview;
			}
			SendAppMessage(from_peer, rej, false, false);
			SendFullSnapshotTo(from_peer);
			if (res.conflict_kind != ConflictKind::PermissionOrLockDenied) {
				PushSystemChat("Blocked conflicting edit from " + mit->second.nickname + ": " + res.reason);
			}
			return;
		}

		// Authoritatively apply resolved (possibly 3-way merged) ops on Host
		SyncShadowState before = shadow_;
		if (!res.resolved_ops.empty())
			ApplyRemoteOpsToContext(res.resolved_ops);
		++rev_;
		RecordEditHistory(rev_, from_peer, before, res.resolved_ops);
		rev_history_.push_back({rev_, from_peer, res.resolved_ops});
		if (rev_history_.size() > 500) rev_history_.pop_front();

		json::Object commit;
		commit["t"] = "op_commit";
		commit["host_epoch"] = int64_t(failover_.Epoch());
		commit["rev"] = int64_t(rev_);
		commit["author_id"] = int64_t(from_peer);
		commit["client_op_id"] = jstr(msg, "client_op_id");
		commit["auto_merged"] = res.auto_merged;
		commit["ops"] = SerializeOps(res.resolved_ops);
		commit["hash"] = ComputeDocumentHash(shadow_);
		SendAppMessage(0, commit, true, false);
		return;
	}

	if (t == "op_commit" && !IsHost()) {
		uint64_t msg_epoch = static_cast<uint64_t>(jint(msg, "host_epoch", 0));
		if (!failover_.AcceptAuthorityMessage(msg_epoch, from_peer))
			return;
		uint64_t incoming_rev = static_cast<uint64_t>(jint(msg, "rev"));
		uint32_t author = static_cast<uint32_t>(jint(msg, "author_id"));
		bool auto_merged = jbool(msg, "auto_merged", false);
		bool rev_gap = (rev_ > 0 && incoming_rev > rev_ + 1);
		rev_ = incoming_rev;
		if (author != self_peer_id_) {
			if (auto it = msg.find("ops"); it != msg.end()) {
				auto ops = DeserializeOps(static_cast<json::Array const&>(it->second));
				SyncShadowState before = shadow_;
				ApplyRemoteOpsToContext(ops);
				RecordEditHistory(incoming_rev, author, before, ops);
			}
		} else if (auto_merged) {
			NotifyStatusBar(_("Concurrent edit auto-merged across different fields."));
		}
		std::string expected_hash = jstr(msg, "hash");
		if (rev_gap || (!expected_hash.empty() && ComputeDocumentHash(shadow_) != expected_hash)) {
			RequestResyncFromHost();
		}
		return;
	}

	if (t == "op_reject" && !IsHost()) {
		uint64_t msg_epoch = static_cast<uint64_t>(jint(msg, "host_epoch", 0));
		if (!failover_.AcceptAuthorityMessage(msg_epoch, from_peer))
			return;
		std::string reason = jstr(msg, "reason");
		bool is_conflict = jbool(msg, "is_conflict", false);
		if (is_conflict) {
			NotifyStatusBar(_("Edit conflict detected (reverted to host latest): ") + to_wx(reason));
			PushSystemChat("Conflict rejected (your text preserved in log): " + reason);
		} else {
			NotifyStatusBar(_("Edit rejected by host: ") + to_wx(reason));
			PushSystemChat("Edit rejected: " + reason);
		}
		return;
	}

	if (t == "presence") {
		uint32_t pid = static_cast<uint32_t>(jint(msg, "peer_id", from_peer));
		if (pid == self_peer_id_) return;
		if (auto it = members_.find(pid); it != members_.end()) {
			try { it->second.active_uid = std::stoull(jstr(msg, "uid")); } catch (...) {}
			it->second.video_ms = static_cast<int>(jint(msg, "video_ms", -1));
			it->second.active_row = -1;
			for (auto const& d : context_->ass->Events) {
				if (d.SyncUid == it->second.active_uid) {
					it->second.active_row = d.Row;
					break;
				}
			}
			// If host, rebroadcast presence to other peers on LAN
			if (mode_ == SessionMode::LanHost) {
				for (auto const& kv : members_) {
					if (kv.first != self_peer_id_ && kv.first != pid)
						SendAppMessage(kv.first, msg, false, false);
				}
			}
			// Follow mode
			if (follow_peer_id_ == pid) {
				JumpToPeer(pid);
			}
		}
		PresenceChanged();
		return;
	}

	if (t == "lock_req" && IsHost()) {
		auto mit = members_.find(from_peer);
		if (mit == members_.end() || (mit->second.perm_mask & PERM_LOCK_LINES) == 0) return;
		bool lock = jbool(msg, "lock", true);
		if (auto it = msg.find("uids"); it != msg.end()) {
			for (auto const& u : static_cast<json::Array const&>(it->second)) {
				uint64_t uid = 0;
				try { uid = std::stoull(static_cast<std::string const&>(static_cast<json::String const&>(u))); } catch (...) {}
				if (uid == 0) continue;
				if (lock) {
					auto lit = line_locks_.find(uid);
					if (lit == line_locks_.end() || CanModifyLockedLine(from_peer, mit->second.role, mit->second.perm_mask, lit->second))
						line_locks_[uid] = from_peer;
				} else {
					if (auto lit = line_locks_.find(uid); lit != line_locks_.end() &&
					    CanModifyLockedLine(from_peer, mit->second.role, mit->second.perm_mask, lit->second)) {
						line_locks_.erase(lit);
					}
				}
			}
			BroadcastRoomState();
			PresenceChanged();
		}
		return;
	}

	if (t == "chat") {
		ChatMessage cm;
		cm.sender_peer_id = static_cast<uint32_t>(jint(msg, "peer_id", from_peer));
		cm.sender_name = SanitizePlainChatText(jstr(msg, "name"), 64);
		cm.text = SanitizePlainChatText(jstr(msg, "text"), 4000);
		if (cm.text.empty()) return;
		cm.timestamp = jint(msg, "ts", static_cast<int64_t>(std::time(nullptr)));
		if (cm.sender_name.empty()) {
			if (auto it = members_.find(cm.sender_peer_id); it != members_.end())
				cm.sender_name = it->second.nickname;
		}
		chat_history_.push_back(cm);
		if (chat_history_.size() > 200) chat_history_.erase(chat_history_.begin());
		if (mode_ == SessionMode::LanHost && from_peer != self_peer_id_) {
			for (auto const& kv : members_) {
				if (kv.first != self_peer_id_ && kv.first != from_peer)
					SendAppMessage(kv.first, msg, false, false);
			}
		}
		if (cm.sender_peer_id != self_peer_id_) {
			++unread_messages_;
			std::string preview = cm.text.size() > 60 ? (cm.text.substr(0, 60) + "...") : cm.text;
			for (char &ch : preview) if (ch == '\n' || ch == '\t') ch = ' ';
			NotifyStatusBar("[" + _("Collab") + "] " + to_wx(cm.sender_name) + ": " + to_wx(preview));
			StateChanged();
		}
		ChatReceived(cm);
		return;
	}

	if (t == "chat_img") {
		uint32_t spid = static_cast<uint32_t>(jint(msg, "peer_id", from_peer));
		std::string sname = SanitizePlainChatText(jstr(msg, "name"), 64);
		if (sname.empty()) {
			if (auto it = members_.find(spid); it != members_.end())
				sname = it->second.nickname;
		}
		std::string b64 = jstr(msg, "b64");
		if (b64.empty() || b64.size() > 650000) return;
		auto raw = Base64UrlDecode(b64);
		if (!raw || raw->empty() || raw->size() > 450 * 1024) return;

		// Validate strictly as an image (never execute anything!)
		wxMemoryInputStream mis(raw->data(), raw->size());
		wxImage check;
		if (!check.LoadFile(mis, wxBITMAP_TYPE_JPEG) || !check.IsOk())
			return;

		ChatImageRecord rec;
		rec.id = next_image_id_++;
		rec.sender_peer_id = spid;
		rec.sender_name = sname;
		rec.width = check.GetWidth();
		rec.height = check.GetHeight();
		rec.timestamp = jint(msg, "ts", static_cast<int64_t>(std::time(nullptr)));
		rec.jpeg_bytes = std::move(*raw);
		shared_images_.push_back(std::move(rec));
		while (shared_images_.size() > 20)
			shared_images_.pop_front();

		ChatMessage cm;
		cm.sender_peer_id = spid;
		cm.sender_name = sname;
		cm.timestamp = shared_images_.back().timestamp;
		cm.image_id = shared_images_.back().id;
		cm.text = "[Image #" + std::to_string(cm.image_id) + " (" +
			std::to_string(shared_images_.back().width) + "x" +
			std::to_string(shared_images_.back().height) + ") - click View Images]";
		chat_history_.push_back(cm);
		if (chat_history_.size() > 200) chat_history_.erase(chat_history_.begin());

		if (mode_ == SessionMode::LanHost && from_peer != self_peer_id_) {
			for (auto const& kv : members_) {
				if (kv.first != self_peer_id_ && kv.first != from_peer)
					SendAppMessage(kv.first, msg, false, false);
			}
		}
		if (spid != self_peer_id_) {
			++unread_messages_;
			NotifyStatusBar("[" + _("Collab Image") + "] " + to_wx(sname) + " " + _("shared an image"));
			StateChanged();
		}
		ChatReceived(cm);
		return;
	}
}

bool CollabController::ValidateOpsForPeer(CollabMember const& member, std::vector<SyncOp> const& ops, std::string &reason_out) const {
	PeerIdentity pi;
	pi.peer_id = member.peer_id;
	pi.role = member.role;
	pi.perm_mask = member.perm_mask;
	pi.is_host = member.is_host;
	pi.pending_approval = member.pending_approval;
	return ValidateOpsAgainstPolicyAndLocks(pi, policy_, line_locks_, ops, reason_out);
}

std::vector<PeerIdentity> CollabController::SnapshotPeerIdentities() const {
	std::vector<PeerIdentity> out;
	out.reserve(members_.size());
	for (auto const& kv : members_) {
		out.push_back({
			kv.second.peer_id,
			kv.second.role,
			kv.second.perm_mask,
			kv.second.is_host,
			kv.second.pending_approval
		});
	}
	return out;
}

void CollabController::OnFailoverTick(bool relay_timeout) {
	if (!IsActive() || IsHost()) {
		failover_timer_.Stop();
		return;
	}
	int64_t now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
		std::chrono::steady_clock::now().time_since_epoch()).count();
	auto act = failover_.Tick(now_ms, self_peer_id_, SnapshotPeerIdentities(), relay_timeout);
	if (act.should_claim_host) {
		json::Object claim;
		claim["t"] = "claim_host";
		claim["expected_epoch"] = int64_t(act.expected_epoch);
		claim["proposed_epoch"] = int64_t(act.proposed_epoch);
		SendControlJson(0, claim);
		PushSystemChat("Claiming host authority (rank #" + std::to_string(act.candidate_rank)
			+ ", epoch #" + std::to_string(act.proposed_epoch) + ")...");
	}
}

void CollabController::ApplyRemoteOpsToContext(std::vector<SyncOp> const& ops) {
	if (ops.empty()) return;
	// Preserve active line by SyncUid across remote mutations
	uint64_t active_uid = 0;
	if (context_->selectionController) {
		if (auto *al = context_->selectionController->GetActiveLine())
			active_uid = al->SyncUid;
	}

	applying_remote_ = true;
	{
		AssFile keep_alive;
		int commit_type = ApplyOpsToAssFile(*context_->ass, shadow_, ops, &keep_alive);
		if (commit_type != 0) {
			context_->ass->Commit("", commit_type);
			if (context_->selectionController && (commit_type & AssFile::COMMIT_DIAG_ADDREM)) {
				AssDialogue *found = nullptr;
				for (auto &d : context_->ass->Events) {
					if (d.SyncUid == active_uid) { found = &d; break; }
				}
				if (!found && !context_->ass->Events.empty())
					found = &context_->ass->Events.front();
				if (found)
					context_->selectionController->SetSelectionAndActive({found}, found);
				else
					context_->selectionController->SetSelectionAndActive({}, nullptr);
			}
		}
	}
	applying_remote_ = false;
	PresenceChanged();
}

void CollabController::OnLocalAssCommit(int type, const AssDialogue *single_line) {
	if (!IsActive() || applying_remote_ || !document_synced_) return;

	EnsureSyncUids(*context_->ass, self_peer_id_ ? self_peer_id_ : 1, local_uid_seq_);

	// When Host opens a brand new subtitle file (COMMIT_NEW), immediately sync atomically
	// via a compressed full snapshot so every peer gets bit-exact Info, Styles, Extradata & Events.
	if (IsHost() && type == AssFile::COMMIT_NEW) {
		if (context_->subsController) {
			std::string fname = context_->subsController->Filename().filename().string();
			if (!fname.empty()) project_name_ = fname;
		}
		shadow_ = CaptureShadow(*context_->ass);
		++rev_;
		local_undo_.Clear();

		CollabEditRecord rec;
		rec.rev = rev_;
		rec.author_peer_id = self_peer_id_;
		rec.author_name = nickname_;
		rec.change_type = "New File";
		rec.after_preview = project_name_.empty() ? (std::to_string(shadow_.line_order.size()) + " lines") : project_name_;
		rec.timestamp = static_cast<int64_t>(std::time(nullptr));
		edit_history_.push_back(std::move(rec));
		if (edit_history_.size() > 2000) edit_history_.erase(edit_history_.begin());

		BroadcastFullSnapshot("Host switched subtitle file: " + (project_name_.empty() ? std::string("Untitled") : project_name_));
		StateChanged();
		return;
	}

	auto ops = DiffAssFile(shadow_, *context_->ass, type, single_line);
	if (ops.empty()) return;

	// Local permission pre-check
	CollabMember self;
	self.peer_id = self_peer_id_;
	self.role = SelfRole();
	self.perm_mask = SelfPermMask();
	std::string deny_reason;
	if (!ValidateOpsForPeer(self, ops, deny_reason)) {
		RevertLocalToShadow(deny_reason);
		return;
	}

	// For massive Host batch edits (large paste, full-file time shift, bulk layer changes > 120 ops),
	// broadcast one atomic zlib-compressed full snapshot instead of hundreds of individual JSON diff ops.
	if (IsHost() && ops.size() > 120) {
		auto inv = ComputeInverseOps(shadow_, ops);
		SyncShadowState before = shadow_;
		shadow_ = CaptureShadow(*context_->ass);
		++rev_;
		if (!inv.empty())
			local_undo_.Push(_("Collaborative bulk edit"), inv, ops);
		RecordEditHistory(rev_, self_peer_id_, before, ops);
		BroadcastFullSnapshot();
		return;
	}

	auto inv = ComputeInverseOps(shadow_, ops);
	SyncShadowState before = shadow_;
	shadow_ = CaptureShadow(*context_->ass);
	RecordEditHistory(rev_ + 1, self_peer_id_, before, ops);
	SubmitLocalOps(_("Collaborative edit"), ops, inv, true);
}

void CollabController::RecordEditHistory(uint64_t rev, uint32_t author_peer_id, SyncShadowState const& before_shadow, std::vector<SyncOp> const& ops) {
	if (ops.empty()) return;
	std::string author_name = "Peer #" + std::to_string(author_peer_id);
	if (auto it = members_.find(author_peer_id); it != members_.end())
		author_name = it->second.nickname;

	int64_t now = static_cast<int64_t>(std::time(nullptr));

	// Summarize large batch edits into a single history entry to keep the UI instant
	if (ops.size() > 40) {
		CollabEditRecord rec;
		rec.rev = rev;
		rec.author_peer_id = author_peer_id;
		rec.author_name = author_name;
		rec.row_index = -1;
		rec.timestamp = now;
		rec.change_type = "Batch";
		rec.after_preview = std::to_string(ops.size()) + " changes";
		edit_history_.push_back(std::move(rec));
		if (edit_history_.size() > 2000) edit_history_.erase(edit_history_.begin());
		StateChanged();
		return;
	}

	// Build O(N) uid -> row lookup once instead of O(N^2) linear scan per op
	std::unordered_map<uint64_t, int> row_by_uid;
	row_by_uid.reserve(context_->ass->Events.size());
	for (auto const& d : context_->ass->Events)
		row_by_uid[d.SyncUid] = d.Row;

	auto find_row = [&row_by_uid](uint64_t uid) -> int {
		auto it = row_by_uid.find(uid);
		return it != row_by_uid.end() ? it->second : -1;
	};
	auto clip = [](std::string const& s) -> std::string {
		return s.size() <= 80 ? s : (s.substr(0, 80) + "...");
	};

	for (auto const& op : ops) {
		CollabEditRecord rec;
		rec.rev = rev;
		rec.author_peer_id = author_peer_id;
		rec.author_name = author_name;
		rec.line_uid = op.uid;
		rec.row_index = op.uid ? find_row(op.uid) : -1;
		rec.timestamp = now;

		switch (op.kind) {
		case SyncOpKind::LineInsert:
			rec.change_type = "Insert";
			rec.after_preview = clip(op.line.text);
			break;
		case SyncOpKind::LineDelete:
			rec.change_type = "Delete";
			if (auto it = before_shadow.lines.find(op.uid); it != before_shadow.lines.end())
				rec.before_preview = clip(it->second.text);
			break;
		case SyncOpKind::LinePatch: {
			std::string kinds;
			if (op.field_mask & FIELD_TEXT) kinds += "Text ";
			if (op.field_mask & (FIELD_START | FIELD_END)) kinds += "Time ";
			if (op.field_mask & (FIELD_COMMENT | FIELD_LAYER | FIELD_MARGIN | FIELD_STYLE | FIELD_ACTOR | FIELD_EFFECT)) kinds += "Meta ";
			if (!kinds.empty() && kinds.back() == ' ') kinds.pop_back();
			rec.change_type = kinds.empty() ? "Edit" : kinds;
			if (auto it = before_shadow.lines.find(op.uid); it != before_shadow.lines.end()) {
				if (op.field_mask & FIELD_TEXT) {
					rec.before_preview = clip(it->second.text);
					rec.after_preview = clip(op.line.text);
				} else if (op.field_mask & (FIELD_START | FIELD_END)) {
					rec.before_preview = std::to_string(it->second.start_ms) + "ms -> " + std::to_string(it->second.end_ms) + "ms";
					rec.after_preview = std::to_string(op.line.start_ms) + "ms -> " + std::to_string(op.line.end_ms) + "ms";
				} else {
					rec.before_preview = it->second.style + " / " + it->second.actor;
					rec.after_preview = op.line.style + " / " + op.line.actor;
				}
			}
			break;
		}
		case SyncOpKind::LineOrder:
			rec.change_type = "Reorder";
			rec.after_preview = std::to_string(op.order.size()) + " lines";
			break;
		case SyncOpKind::StylesReplace:
			rec.change_type = "Styles";
			rec.after_preview = std::to_string(op.styles_raw.size()) + " styles";
			break;
		case SyncOpKind::InfoReplace:
			rec.change_type = "ScriptInfo";
			break;
		case SyncOpKind::ExtradataReplace:
			rec.change_type = "Extradata";
			break;
		}
		edit_history_.push_back(std::move(rec));
		if (edit_history_.size() > 2000)
			edit_history_.erase(edit_history_.begin());
	}
	StateChanged();
}

std::vector<CollabEditRecord> CollabController::EditHistoryForPeer(uint32_t peer_id) const {
	if (peer_id == 0) return edit_history_;
	std::vector<CollabEditRecord> out;
	for (auto const& r : edit_history_) {
		if (r.author_peer_id == peer_id) out.push_back(r);
	}
	return out;
}

bool CollabController::JumpToLineUid(uint64_t uid) {
	if (uid == 0 || !context_->selectionController) return false;
	for (auto &d : context_->ass->Events) {
		if (d.SyncUid == uid) {
			context_->selectionController->SetSelectionAndActive({&d}, &d);
			return true;
		}
	}
	return false;
}

bool CollabController::SaveLocalCopy(std::string const& file_path, std::string &err_out) const {
	try {
		agi::fs::path p(file_path);
		const SubtitleFormat *writer = SubtitleFormat::GetWriter(p);
		if (!writer) {
			err_out = "Unsupported subtitle file format.";
			return false;
		}
		AssFile copy(*context_->ass);
		copy.CleanExtradata();
		writer->WriteFile(&copy, p, 0, "");
		return true;
	} catch (agi::Exception const& e) {
		err_out = e.GetMessage();
		return false;
	} catch (std::exception const& e) {
		err_out = e.what();
		return false;
	}
}

void CollabController::SubmitLocalOps(wxString const& desc, std::vector<SyncOp> const& forward_ops, std::vector<SyncOp> const& inverse_ops, bool record_undo) {
	if (record_undo && !inverse_ops.empty())
		local_undo_.Push(desc, inverse_ops, forward_ops);

	if (IsHost()) {
		++rev_;
		rev_history_.push_back({rev_, self_peer_id_, forward_ops});
		if (rev_history_.size() > 500) rev_history_.pop_front();

		json::Object commit;
		commit["t"] = "op_commit";
		commit["host_epoch"] = int64_t(failover_.Epoch());
		commit["rev"] = int64_t(rev_);
		commit["author_id"] = int64_t(self_peer_id_);
		commit["ops"] = SerializeOps(forward_ops);
		commit["hash"] = ComputeDocumentHash(shadow_);
		SendAppMessage(0, commit, true, true);
	} else {
		json::Object prop;
		prop["t"] = "op_propose";
		prop["host_epoch"] = int64_t(failover_.Epoch());
		prop["base_rev"] = int64_t(rev_);
		prop["client_op_id"] = std::to_string(++client_op_seq_);
		prop["ops"] = SerializeOps(forward_ops);
		SendAppMessage(host_peer_id_, prop, false, false);
	}
}

void CollabController::RevertLocalToShadow(std::string const& reason) {
	applying_remote_ = true;
	{
		AssFile keep_alive;
		SyncShadowState snap = shadow_;
		ApplyFullSnapshotToAssFile(*context_->ass, shadow_, snap, &keep_alive);
		context_->ass->Commit("", AssFile::COMMIT_NEW);
		if (context_->selectionController) {
			if (!context_->ass->Events.empty()) {
				AssDialogue *first = &context_->ass->Events.front();
				context_->selectionController->SetSelectionAndActive({first}, first);
			} else {
				context_->selectionController->SetSelectionAndActive({}, nullptr);
			}
		}
	}
	applying_remote_ = false;
	NotifyStatusBar(_("Permission denied: ") + to_wx(reason));
}

void CollabController::Undo() {
	if (!IsActive()) return;
	auto entry = local_undo_.PopUndo();
	if (!entry) return;
	ApplyRemoteOpsToContext(entry->inverse_ops);
	SubmitLocalOps(entry->description, entry->inverse_ops, entry->forward_ops, false);
}

void CollabController::Redo() {
	if (!IsActive()) return;
	auto entry = local_undo_.PopRedo();
	if (!entry) return;
	ApplyRemoteOpsToContext(entry->forward_ops);
	SubmitLocalOps(entry->description, entry->forward_ops, entry->inverse_ops, false);
}

void CollabController::SendControlJson(uint32_t target_peer, json::Object const& obj) {
	if (!transport_) return;
	transport_->SendText(target_peer, json_to_str(obj));
}

void CollabController::SendAppMessage(uint32_t target_peer, json::Object const& obj, bool broadcast, bool exclude_self) {
	if (!transport_) return;
	std::string raw = json_to_str(obj);
	std::vector<uint8_t> payload(raw.begin(), raw.end());
	uint8_t flags = 0;
	if (broadcast) flags |= kFlagBroadcast;
	if (exclude_self) flags |= kFlagExcludeSelf;

	if (payload.size() > 512) {
		auto comp = ZlibCompress(payload.data(), payload.size());
		if (!comp.empty() && comp.size() < payload.size()) {
			payload = std::move(comp);
			flags |= kFlagCompressed;
		}
	}

	if (has_room_key_) {
		payload = SealPayload(room_key_, payload.data(), payload.size());
		flags |= kFlagEncryptedE2E;
	}

	BinaryHeader hdr;
	hdr.flags = flags;
	hdr.from_peer_id = self_peer_id_;
	hdr.to_peer_id = broadcast ? 0 : target_peer;
	hdr.seq = ++tx_seq_;

	auto frame = EncodeBinaryFrame(hdr, payload.data(), payload.size());
	transport_->SendBinary(broadcast ? 0 : target_peer, std::move(frame));
}

void CollabController::SendFullSnapshotTo(uint32_t target_peer) {
	json::Object msg;
	msg["t"] = "snapshot_full";
	msg["host_epoch"] = int64_t(failover_.Epoch());
	msg["rev"] = int64_t(rev_);
	msg["project_name"] = project_name_;
	msg["doc"] = SerializeShadow(shadow_);
	SendAppMessage(target_peer, msg, false, false);
}

void CollabController::BroadcastFullSnapshot(std::string const& note) {
	if (!IsHost()) return;
	json::Object msg;
	msg["t"] = "snapshot_full";
	msg["host_epoch"] = int64_t(failover_.Epoch());
	msg["rev"] = int64_t(rev_);
	msg["project_name"] = project_name_;
	if (!note.empty()) msg["note"] = note;
	msg["doc"] = SerializeShadow(shadow_);
	SendAppMessage(0, msg, true, true);
}

void CollabController::ApplyIncomingSnapshot(json::Object const& msg) {
	rev_ = static_cast<uint64_t>(jint(msg, "rev", 1));
	project_name_ = jstr(msg, "project_name");
	std::string note = jstr(msg, "note");
	if (auto it = msg.find("doc"); it != msg.end()) {
		auto incoming = DeserializeShadow(static_cast<json::Object const&>(it->second));
		uint64_t prev_active_uid = 0;
		if (context_->selectionController) {
			if (auto *al = context_->selectionController->GetActiveLine())
				prev_active_uid = al->SyncUid;
		}
		applying_remote_ = true;
		{
			// Keep old AssDialogue/AssStyle alive until AFTER Commit & SelectionController update
			AssFile keep_alive;
			ApplyFullSnapshotToAssFile(*context_->ass, shadow_, incoming, &keep_alive);
			context_->ass->Commit("", AssFile::COMMIT_NEW);
			if (context_->selectionController) {
				AssDialogue *target = nullptr;
				if (prev_active_uid != 0) {
					for (auto &d : context_->ass->Events) {
						if (d.SyncUid == prev_active_uid) { target = &d; break; }
					}
				}
				if (!target && !context_->ass->Events.empty())
					target = &context_->ass->Events.front();
				if (target)
					context_->selectionController->SetSelectionAndActive({target}, target);
				else
					context_->selectionController->SetSelectionAndActive({}, nullptr);
			}
		}
		applying_remote_ = false;
		document_synced_ = true;
		local_undo_.Clear();
	}
	if (!note.empty()) {
		PushSystemChat(note);
		NotifyStatusBar(to_wx(note));
	}
	StateChanged();
	PresenceChanged();
}

void CollabController::RequestResyncFromHost() {
	if (IsHost() || !IsActive() || state_ != ConnectionState::Connected) return;
	auto now = std::chrono::steady_clock::now();
	if (now - last_resync_req_ < std::chrono::seconds(2)) return;
	last_resync_req_ = now;
	json::Object req;
	req["t"] = "resync_req";
	SendAppMessage(host_peer_id_, req, false, false);
}

void CollabController::BroadcastRoomState() {
	if (!IsHost()) return;
	json::Object msg;
	msg["t"] = "room_state";
	msg["host_epoch"] = int64_t(failover_.Epoch());
	msg["frozen"] = policy_.global_frozen;
	msg["link_enabled"] = policy_.link_enabled;
	msg["approval_required"] = policy_.approval_required;
	msg["bulk_threshold"] = int64_t(policy_.bulk_op_threshold);

	json::Array marr;
	for (auto const& kv : members_) {
		json::Object mo;
		mo["peer_id"] = int64_t(kv.second.peer_id);
		mo["nickname"] = kv.second.nickname;
		mo["role"] = RoleToString(kv.second.role);
		mo["perm_mask"] = int64_t(kv.second.perm_mask);
		mo["is_host"] = kv.second.is_host;
		mo["pending"] = kv.second.pending_approval;
		marr.push_back(std::move(mo));
	}
	msg["members"] = std::move(marr);

	json::Array larr;
	for (auto const& kv : line_locks_) {
		json::Object lo;
		lo["uid"] = std::to_string(kv.first);
		lo["owner"] = int64_t(kv.second);
		larr.push_back(std::move(lo));
	}
	msg["locks"] = std::move(larr);

	SendAppMessage(0, msg, true, true);
}

void CollabController::SetMemberRoleAndPerms(uint32_t peer_id, Role role, uint32_t perm_mask) {
	if (!IsHost()) return;
	auto it = members_.find(peer_id);
	if (it == members_.end() || it->second.is_host) return;
	it->second.role = role;
	it->second.perm_mask = perm_mask;
	PushSystemChat("Updated " + it->second.nickname + " -> " + RoleToString(role));
	BroadcastRoomState();
	StateChanged();
}

void CollabController::SetGlobalFrozen(bool frozen) {
	if (!IsHost()) return;
	policy_.global_frozen = frozen;
	PushSystemChat(frozen ? "Host froze the document (read-only for non-admins)." : "Host unfroze the document.");
	BroadcastRoomState();
	StateChanged();
}

void CollabController::SetLinkEnabled(bool enabled) {
	if (!IsHost()) return;
	policy_.link_enabled = enabled;
	if (mode_ == SessionMode::RelayHost) {
		json::Object ctrl;
		ctrl["t"] = "update_room_policy";
		ctrl["link_enabled"] = enabled;
		SendControlJson(0, ctrl);
	}
	BroadcastRoomState();
	StateChanged();
}

void CollabController::SetApprovalRequired(bool required) {
	if (!IsHost()) return;
	policy_.approval_required = required;
	if (mode_ == SessionMode::RelayHost) {
		json::Object ctrl;
		ctrl["t"] = "update_room_policy";
		ctrl["approval_required"] = required;
		SendControlJson(0, ctrl);
	}
	BroadcastRoomState();
	StateChanged();
}

void CollabController::SetBulkOpThreshold(uint32_t threshold) {
	if (!IsHost()) return;
	policy_.bulk_op_threshold = threshold;
	BroadcastRoomState();
	StateChanged();
}

void CollabController::ApprovePendingPeer(uint32_t peer_id, bool accept) {
	if (!IsHost()) return;
	auto it = members_.find(peer_id);
	if (it == members_.end() || !it->second.pending_approval) return;
	if (!accept) {
		KickMember(peer_id);
		return;
	}
	it->second.pending_approval = false;
	if (mode_ == SessionMode::LanHost && has_room_key_) {
		json::Object key_msg;
		key_msg["t"] = "lan_key";
		key_msg["lan_session_key"] = Base64UrlEncode(room_key_.data(), room_key_.size());
		SendControlJson(peer_id, key_msg);
	}
	SendFullSnapshotTo(peer_id);
	BroadcastRoomState();
	PushSystemChat("Approved " + it->second.nickname + " to join.");
	StateChanged();
}

void CollabController::KickMember(uint32_t peer_id) {
	if (!IsHost() || peer_id == self_peer_id_) return;
	if (mode_ == SessionMode::LanHost) {
		json::Object k;
		k["t"] = "kicked";
		k["message"] = "Removed by host";
		SendControlJson(peer_id, k);
		transport_->DisconnectPeer(peer_id);
	} else if (mode_ == SessionMode::RelayHost) {
		json::Object k;
		k["t"] = "kick_peer";
		k["target_peer_id"] = int64_t(peer_id);
		SendControlJson(0, k);
	}
	members_.erase(peer_id);
	BroadcastRoomState();
	StateChanged();
}

void CollabController::TransferHost(uint32_t target_peer_id) {
	if (mode_ != SessionMode::RelayHost || target_peer_id == self_peer_id_) return;
	json::Object msg;
	msg["t"] = "transfer_host";
	msg["target_peer_id"] = int64_t(target_peer_id);
	msg["expected_epoch"] = int64_t(failover_.Epoch());
	msg["proposed_epoch"] = int64_t(failover_.Epoch() + 1);
	SendControlJson(0, msg);
}

bool CollabController::IssueSingleUseInvite(std::string const& label, std::string const& custom_code,
                                            Role role, uint32_t perm_mask, int max_uses, int expires_minutes,
                                            std::string &out_plain_code, std::string &err_out) {
	if (!IsHost()) {
		err_out = "Only the room host can issue invite codes.";
		return false;
	}
	std::string code = custom_code.empty() ? gen_random_invite_code() : custom_code;
	std::string code_hash = InviteCodeIndexHash(code);
	std::string hint = code.size() > 6 ? (code.substr(0, 4) + "-****-" + code.substr(code.size() - 2)) : "****";
	std::string wrapped = has_room_key_ ? WrapRoomKeyForInvite(code, room_code_, room_key_) : "";

	if (mode_ == SessionMode::RelayHost) {
		std::string origin = RelayHttpOrigin();
		if (origin.empty()) {
			err_out = "Invalid relay origin URL";
			return false;
		}
		json::Object body;
		body["code_hash"] = code_hash;
		body["code_hint"] = hint;
		body["label"] = label;
		body["role"] = RoleToString(role);
		body["perm_mask"] = int64_t(perm_mask);
		body["wrapped_room_key"] = wrapped;
		body["max_uses"] = int64_t(max_uses <= 0 ? 1 : max_uses);
		body["expires_minutes"] = int64_t(expires_minutes);

		long status = 0;
		std::string resp;
		std::string url = origin + "/api/v1/rooms/" + UrlEncode(room_code_) + "/invites";
		if (!RelayHttpJsonRequest("POST", url, relay_access_token_, json_to_str(body), status, resp, err_out)) {
			if (err_out.empty()) err_out = "HTTP " + std::to_string(status) + ": " + resp;
			return false;
		}
		json::Object parsed;
		int64_t server_id = next_local_invite_id_++;
		if (parse_json_obj(resp, parsed)) {
			if (auto it = parsed.find("invite"); it != parsed.end())
				server_id = jint(static_cast<json::Object const&>(it->second), "id", server_id);
		}
		issued_invites_.push_back({server_id, hint, label, role, perm_mask, max_uses <= 0 ? 1 : max_uses, 0, false, code_hash, wrapped});
	} else {
		// LAN Host local single-use invite table
		issued_invites_.push_back({next_local_invite_id_++, hint, label, role, perm_mask, max_uses <= 0 ? 1 : max_uses, 0, false, code_hash, wrapped});
	}

	out_plain_code = code;
	PushSystemChat("Issued single-use invite (" + hint + ") for " + (label.empty() ? RoleToString(role) : label));
	StateChanged();
	return true;
}

bool CollabController::RevokeSingleUseInvite(int64_t invite_id, std::string &err_out) {
	if (!IsHost()) {
		err_out = "Only host can revoke invites.";
		return false;
	}
	if (mode_ == SessionMode::RelayHost) {
		long status = 0;
		std::string resp;
		std::string url = RelayHttpOrigin() + "/api/v1/invites/" + std::to_string(invite_id);
		if (!RelayHttpJsonRequest("DELETE", url, relay_access_token_, "", status, resp, err_out)) {
			if (err_out.empty()) err_out = "HTTP " + std::to_string(status);
			return false;
		}
	}
	for (auto &inv : issued_invites_) {
		if (inv.id == invite_id) inv.revoked = true;
	}
	// Disconnect any live LAN peer bound to this invite
	if (mode_ == SessionMode::LanHost) {
		std::vector<uint32_t> to_kick;
		for (auto const& kv : members_) {
			if (kv.second.invite_id == invite_id) to_kick.push_back(kv.first);
		}
		for (uint32_t pid : to_kick) KickMember(pid);
	}
	StateChanged();
	return true;
}

void CollabController::LockSelectedLines() {
	if (!IsActive() || !context_->selectionController) return;
	if ((SelfPermMask() & PERM_LOCK_LINES) == 0 && !IsHost()) {
		NotifyStatusBar(_("You do not have permission to lock lines."));
		return;
	}
	json::Array uids;
	for (auto const *d : context_->selectionController->GetSelectedSet()) {
		if (d->SyncUid == 0) continue;
		if (IsHost()) {
			line_locks_[d->SyncUid] = self_peer_id_;
		} else {
			uids.push_back(std::to_string(d->SyncUid));
		}
	}
	if (IsHost()) {
		BroadcastRoomState();
		PresenceChanged();
	} else if (!uids.empty()) {
		json::Object req;
		req["t"] = "lock_req";
		req["lock"] = true;
		req["uids"] = std::move(uids);
		SendAppMessage(host_peer_id_, req, false, false);
	}
}

void CollabController::UnlockSelectedLines() {
	if (!IsActive() || !context_->selectionController) return;
	std::vector<uint64_t> uids;
	for (auto const *d : context_->selectionController->GetSelectedSet()) {
		if (d->SyncUid != 0) uids.push_back(d->SyncUid);
	}
	ForceUnlockLines(uids);
}

void CollabController::ForceUnlockLines(std::vector<uint64_t> const& uids) {
	if (!IsActive() || uids.empty()) return;
	if (IsHost()) {
		for (uint64_t u : uids) line_locks_.erase(u);
		BroadcastRoomState();
		PresenceChanged();
	} else {
		json::Array arr;
		for (uint64_t u : uids) arr.push_back(std::to_string(u));
		json::Object req;
		req["t"] = "lock_req";
		req["lock"] = false;
		req["uids"] = std::move(arr);
		SendAppMessage(host_peer_id_, req, false, false);
	}
}

uint32_t CollabController::GetLineLockOwner(uint64_t uid) const {
	if (auto it = line_locks_.find(uid); it != line_locks_.end())
		return it->second;
	return 0;
}

std::vector<CollabMember> CollabController::GetPeersOnLine(uint64_t uid) const {
	std::vector<CollabMember> out;
	if (!IsActive() || uid == 0) return out;
	for (auto const& kv : members_) {
		if (!kv.second.is_self && kv.second.active_uid == uid)
			out.push_back(kv.second);
	}
	return out;
}

void CollabController::JumpToPeer(uint32_t peer_id) {
	auto it = members_.find(peer_id);
	if (it == members_.end()) return;
	if (it->second.active_uid != 0 && context_->selectionController) {
		for (auto &d : context_->ass->Events) {
			if (d.SyncUid == it->second.active_uid) {
				context_->selectionController->SetSelectionAndActive({&d}, &d);
				break;
			}
		}
	}
	if (it->second.video_ms >= 0 && context_->project && context_->project->VideoProvider() && context_->videoController) {
		if (OPT_GET("Tool/Collaboration/Auto Follow Video")->GetBool() || follow_peer_id_ == peer_id)
			context_->videoController->JumpToTime(it->second.video_ms);
	}
}

void CollabController::SetFollowPeer(uint32_t peer_id) {
	follow_peer_id_ = (follow_peer_id_ == peer_id) ? 0 : peer_id;
	if (follow_peer_id_ != 0) JumpToPeer(follow_peer_id_);
	StateChanged();
}

void CollabController::SendChat(std::string const& text) {
	if (!IsActive() || state_ != ConnectionState::Connected) return;
	std::string clean = SanitizePlainChatText(text, 4000);
	if (clean.empty()) return;

	ChatMessage cm;
	cm.sender_peer_id = self_peer_id_;
	cm.sender_name = nickname_;
	cm.text = clean;
	cm.timestamp = static_cast<int64_t>(std::time(nullptr));
	chat_history_.push_back(cm);
	if (chat_history_.size() > 200) chat_history_.erase(chat_history_.begin());
	ChatReceived(cm);

	json::Object msg;
	msg["t"] = "chat";
	msg["peer_id"] = int64_t(self_peer_id_);
	msg["name"] = nickname_;
	msg["text"] = clean;
	msg["ts"] = cm.timestamp;
	SendAppMessage(IsHost() ? 0 : host_peer_id_, msg, mode_ != SessionMode::LanPeer, true);
}

bool CollabController::SendChatImage(std::string const& file_path, std::string &err_out) {
	if (!IsActive() || state_ != ConnectionState::Connected) {
		err_out = "Not connected to a collaboration room.";
		return false;
	}
	wxImage img;
	if (!img.LoadFile(to_wx(file_path)) || !img.IsOk()) {
		err_out = "Failed to decode image file (supported: PNG / JPEG).";
		return false;
	}
	int w = img.GetWidth();
	int h = img.GetHeight();
	static constexpr int kMaxDim = 1280;
	if (w > kMaxDim || h > kMaxDim) {
		double scale = std::min(double(kMaxDim) / double(w), double(kMaxDim) / double(h));
		w = std::max(1, static_cast<int>(w * scale));
		h = std::max(1, static_cast<int>(h * scale));
		img.Rescale(w, h, wxIMAGE_QUALITY_HIGH);
	}

	// Re-encode strictly as JPEG in memory (strips metadata / polyglots; zero server disk storage!)
	auto encode_jpeg = [&](int quality, std::vector<uint8_t> &out) -> bool {
		img.SetOption(wxIMAGE_OPTION_QUALITY, quality);
		wxMemoryOutputStream mos;
		if (!img.SaveFile(mos, wxBITMAP_TYPE_JPEG)) return false;
		size_t sz = mos.GetSize();
		if (sz == 0) return false;
		out.resize(sz);
		mos.CopyTo(out.data(), sz);
		return true;
	};

	std::vector<uint8_t> jpeg;
	if (!encode_jpeg(75, jpeg)) {
		err_out = "Failed to encode image as JPEG.";
		return false;
	}
	if (jpeg.size() > 350 * 1024) {
		encode_jpeg(55, jpeg);
	}
	if (jpeg.size() > 380 * 1024) {
		int sw = std::max(1, w * 2 / 3);
		int sh = std::max(1, h * 2 / 3);
		img.Rescale(sw, sh, wxIMAGE_QUALITY_HIGH);
		w = sw; h = sh;
		encode_jpeg(55, jpeg);
	}
	if (jpeg.size() > 420 * 1024) {
		err_out = "Image is still too large after compression (limit ~400 KB).";
		return false;
	}

	int64_t ts = static_cast<int64_t>(std::time(nullptr));
	std::string b64 = Base64UrlEncode(jpeg.data(), jpeg.size());

	ChatImageRecord rec;
	rec.id = next_image_id_++;
	rec.sender_peer_id = self_peer_id_;
	rec.sender_name = nickname_;
	rec.width = w;
	rec.height = h;
	rec.timestamp = ts;
	rec.jpeg_bytes = std::move(jpeg);
	shared_images_.push_back(std::move(rec));
	while (shared_images_.size() > 20)
		shared_images_.pop_front();

	ChatMessage cm;
	cm.sender_peer_id = self_peer_id_;
	cm.sender_name = nickname_;
	cm.timestamp = ts;
	cm.image_id = shared_images_.back().id;
	cm.text = "[Image #" + std::to_string(cm.image_id) + " (" + std::to_string(w) + "x" + std::to_string(h) + ") - click View Images]";
	chat_history_.push_back(cm);
	if (chat_history_.size() > 200) chat_history_.erase(chat_history_.begin());
	ChatReceived(cm);

	json::Object msg;
	msg["t"] = "chat_img";
	msg["peer_id"] = int64_t(self_peer_id_);
	msg["name"] = nickname_;
	msg["w"] = int64_t(w);
	msg["h"] = int64_t(h);
	msg["ts"] = ts;
	msg["b64"] = std::move(b64);
	SendAppMessage(IsHost() ? 0 : host_peer_id_, msg, mode_ != SessionMode::LanPeer, true);
	return true;
}

void CollabController::OnLocalActiveLineChanged(AssDialogue *) {
	SchedulePresenceBroadcast();
}

void CollabController::OnLocalVideoSeek(int) {
	SchedulePresenceBroadcast();
}

void CollabController::SchedulePresenceBroadcast() {
	if (!IsActive() || state_ != ConnectionState::Connected) return;
	auto now = std::chrono::steady_clock::now();
	auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - last_presence_sent_).count();
	if (elapsed_ms >= 120 && !presence_timer_.IsRunning()) {
		FlushPresenceBroadcast();
	} else {
		presence_dirty_ = true;
		if (!presence_timer_.IsRunning()) {
			int wait_ms = static_cast<int>(std::max<int64_t>(20, 120 - elapsed_ms));
			presence_timer_.StartOnce(wait_ms);
		}
	}
}

void CollabController::FlushPresenceBroadcast() {
	presence_dirty_ = false;
	BroadcastPresence();
}

void CollabController::BroadcastPresence() {
	if (!IsActive() || state_ != ConnectionState::Connected) return;
	uint64_t uid = 0;
	if (context_->selectionController) {
		if (auto *al = context_->selectionController->GetActiveLine())
			uid = al->SyncUid;
	}
	int video_ms = -1;
	if (context_->project && context_->project->VideoProvider() && context_->videoController)
		video_ms = context_->videoController->TimeAtFrame(context_->videoController->GetFrameN());

	if (uid == last_sent_presence_uid_ && video_ms == last_sent_presence_video_ms_)
		return;
	last_sent_presence_uid_ = uid;
	last_sent_presence_video_ms_ = video_ms;
	last_presence_sent_ = std::chrono::steady_clock::now();

	if (auto it = members_.find(self_peer_id_); it != members_.end()) {
		it->second.active_uid = uid;
		it->second.video_ms = video_ms;
	}

	json::Object msg;
	msg["t"] = "presence";
	msg["peer_id"] = int64_t(self_peer_id_);
	msg["uid"] = std::to_string(uid);
	msg["video_ms"] = int64_t(video_ms);
	SendAppMessage(IsHost() ? 0 : host_peer_id_, msg, mode_ != SessionMode::LanPeer, true);
}

} // namespace agi::collab
