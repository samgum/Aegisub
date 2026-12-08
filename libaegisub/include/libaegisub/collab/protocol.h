#pragma once

#include "libaegisub/collab/crypto.h"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace agi::collab {

constexpr int kProtocolVersion = 1;
constexpr uint8_t kBinaryMagic = 0xA5;
constexpr size_t kBinaryHeaderSize = 16;

constexpr uint8_t kFlagBroadcast    = 0x01;
constexpr uint8_t kFlagExcludeSelf  = 0x02;
constexpr uint8_t kFlagEncryptedE2E = 0x04;
constexpr uint8_t kFlagCompressed   = 0x08;

struct BinaryHeader {
	uint8_t magic = kBinaryMagic;
	uint8_t flags = 0;
	uint32_t from_peer_id = 0;
	uint32_t to_peer_id = 0;
	uint32_t seq = 0;
	uint16_t reserved = 0;
};

std::optional<BinaryHeader> ParseBinaryHeader(const uint8_t *data, size_t len);
std::vector<uint8_t> EncodeBinaryFrame(BinaryHeader const& hdr, const uint8_t *payload, size_t len);

/// Zlib compress/decompress with decompression bomb guard (default 32 MiB cap).
std::vector<uint8_t> ZlibCompress(const uint8_t *data, size_t len);
std::optional<std::vector<uint8_t>> ZlibDecompress(const uint8_t *data, size_t len, size_t max_output = 32 * 1024 * 1024);

/// Parsed URL / invite input for joining or attaching to a collaboration room.
struct ParsedSyncTarget {
	enum class Mode {
		Invalid,
		RelayJoin,
		RelayHostAttach,
		RelayInviteCode,
		DirectWS
	};

	Mode mode = Mode::Invalid;
	std::string relay_url;     // e.g. wss://relay.example.com/ws
	std::string host;          // for DirectWS
	uint16_t port = 36921;     // for DirectWS
	std::string room_code;     // e.g. K7M9-P2X4
	std::string host_secret;   // for RelayHostAttach
	std::string invite_code;   // for RelayInviteCode
	std::string nickname;      // optional pre-verified nickname from web join
	std::string join_pass;     // optional server-issued signed join ticket
	std::optional<Key256> room_key;
};

/// Validates collaborator nickname across all global Unicode languages (Latin, CJK, Japanese,
/// Cyrillic/Russian, Korean, Arabic, etc.) plus digits, '_', '-', single space, '·', '・'.
/// Strictly rejects code/HTML/ASS-tag punctuation and control characters; length 1..32 code points.
bool IsValidCollabNickname(std::string_view utf8_nick, std::string *err_out = nullptr);

/// Parses:
/// - aegisub-sync://v1/join?relay=...&room=...#k=...
/// - aegisub-sync://v1/host?relay=...&room=...&secret=...#k=...
/// - aegisub-sync://v1/invite?relay=...#code=...
/// - https://host/join/XXXX-XXXX#k=...
/// - ws://ip:port[#k=...] or ip:port
/// - plain single-use invite code (e.g. SGMY-7K9P-M4X2)
ParsedSyncTarget ParseSyncTarget(std::string_view input, std::string_view default_relay_url = "");

std::string NormalizeRoomCode(std::string_view raw);
std::string FormatRoomCode(std::string_view normalized);

std::string UrlEncode(std::string_view s);
std::string UrlDecode(std::string_view s);

} // namespace agi::collab
