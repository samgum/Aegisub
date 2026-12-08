#include "libaegisub/collab/protocol.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <unicode/uchar.h>
#include <unicode/utf8.h>
#include <zlib.h>

namespace agi::collab {
namespace {

uint32_t read_be32(const uint8_t *p) {
	return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3]);
}
uint16_t read_be16(const uint8_t *p) {
	return uint16_t((uint16_t(p[0]) << 8) | uint16_t(p[1]));
}
void write_be32(uint8_t *p, uint32_t v) {
	p[0] = uint8_t(v >> 24);
	p[1] = uint8_t(v >> 16);
	p[2] = uint8_t(v >> 8);
	p[3] = uint8_t(v);
}
void write_be16(uint8_t *p, uint16_t v) {
	p[0] = uint8_t(v >> 8);
	p[1] = uint8_t(v);
}

std::string trim_sv(std::string_view s) {
	size_t a = 0, b = s.size();
	while (a < b && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
	while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
	return std::string(s.substr(a, b - a));
}

void parse_query_kv(std::string_view q, auto&& cb) {
	size_t pos = 0;
	while (pos < q.size()) {
		size_t amp = q.find('&', pos);
		auto part = (amp == std::string_view::npos) ? q.substr(pos) : q.substr(pos, amp - pos);
		size_t eq = part.find('=');
		if (eq != std::string_view::npos) {
			cb(UrlDecode(part.substr(0, eq)), UrlDecode(part.substr(eq + 1)));
		} else if (!part.empty()) {
			cb(UrlDecode(part), std::string());
		}
		if (amp == std::string_view::npos) break;
		pos = amp + 1;
	}
}

std::optional<Key256> decode_key256(std::string_view b64u) {
	auto raw = Base64UrlDecode(b64u);
	if (!raw || raw->size() != 32) return std::nullopt;
	Key256 k{};
	std::memcpy(k.data(), raw->data(), 32);
	return k;
}

} // namespace

std::optional<BinaryHeader> ParseBinaryHeader(const uint8_t *data, size_t len) {
	if (!data || len < kBinaryHeaderSize || data[0] != kBinaryMagic)
		return std::nullopt;
	BinaryHeader h;
	h.magic = data[0];
	h.flags = data[1];
	h.from_peer_id = read_be32(data + 2);
	h.to_peer_id = read_be32(data + 6);
	h.seq = read_be32(data + 10);
	h.reserved = read_be16(data + 14);
	return h;
}

std::vector<uint8_t> EncodeBinaryFrame(BinaryHeader const& hdr, const uint8_t *payload, size_t len) {
	std::vector<uint8_t> out(kBinaryHeaderSize + len);
	out[0] = kBinaryMagic;
	out[1] = hdr.flags;
	write_be32(out.data() + 2, hdr.from_peer_id);
	write_be32(out.data() + 6, hdr.to_peer_id);
	write_be32(out.data() + 10, hdr.seq);
	write_be16(out.data() + 14, hdr.reserved);
	if (payload && len > 0)
		std::memcpy(out.data() + kBinaryHeaderSize, payload, len);
	return out;
}

std::vector<uint8_t> ZlibCompress(const uint8_t *data, size_t len) {
	uLongf bound = compressBound(static_cast<uLong>(len));
	std::vector<uint8_t> out(bound);
	uLongf dest_len = bound;
	if (compress2(out.data(), &dest_len, data, static_cast<uLong>(len), Z_DEFAULT_COMPRESSION) != Z_OK)
		return {};
	out.resize(dest_len);
	return out;
}

std::optional<std::vector<uint8_t>> ZlibDecompress(const uint8_t *data, size_t len, size_t max_output) {
	z_stream strm{};
	strm.next_in = const_cast<Bytef *>(data);
	strm.avail_in = static_cast<uInt>(len);
	if (inflateInit(&strm) != Z_OK) return std::nullopt;

	std::vector<uint8_t> out;
	uint8_t chunk[16384];
	int ret = Z_OK;
	while (ret == Z_OK) {
		strm.next_out = chunk;
		strm.avail_out = sizeof(chunk);
		ret = inflate(&strm, Z_NO_FLUSH);
		if (ret != Z_OK && ret != Z_STREAM_END) {
			inflateEnd(&strm);
			return std::nullopt;
		}
		size_t produced = sizeof(chunk) - strm.avail_out;
		if (out.size() + produced > max_output) {
			inflateEnd(&strm);
			return std::nullopt;
		}
		out.insert(out.end(), chunk, chunk + produced);
	}
	inflateEnd(&strm);
	return out;
}

std::string NormalizeRoomCode(std::string_view raw) {
	std::string out;
	for (char c : raw) {
		if (c == '-' || c == ' ') continue;
		if (c >= 'a' && c <= 'z') c = char(c - 'a' + 'A');
		out.push_back(c);
	}
	return out;
}

std::string FormatRoomCode(std::string_view normalized) {
	std::string n = NormalizeRoomCode(normalized);
	if (n.size() == 8)
		return n.substr(0, 4) + "-" + n.substr(4);
	return n;
}

std::string UrlEncode(std::string_view s) {
	static constexpr char kHex[] = "0123456789ABCDEF";
	std::string out;
	out.reserve(s.size() * 2);
	for (unsigned char c : s) {
		if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
			out.push_back(static_cast<char>(c));
		} else {
			out.push_back('%');
			out.push_back(kHex[c >> 4]);
			out.push_back(kHex[c & 0x0F]);
		}
	}
	return out;
}

std::string UrlDecode(std::string_view s) {
	auto hexv = [](char c) -> int {
		if (c >= '0' && c <= '9') return c - '0';
		if (c >= 'a' && c <= 'f') return c - 'a' + 10;
		if (c >= 'A' && c <= 'F') return c - 'A' + 10;
		return -1;
	};
	std::string out;
	out.reserve(s.size());
	for (size_t i = 0; i < s.size(); ++i) {
		if (s[i] == '%' && i + 2 < s.size()) {
			int hi = hexv(s[i + 1]), lo = hexv(s[i + 2]);
			if (hi >= 0 && lo >= 0) {
				out.push_back(static_cast<char>((hi << 4) | lo));
				i += 2;
				continue;
			}
		} else if (s[i] == '+') {
			out.push_back(' ');
			continue;
		}
		out.push_back(s[i]);
	}
	return out;
}

ParsedSyncTarget ParseSyncTarget(std::string_view raw_input, std::string_view default_relay_url) {
	ParsedSyncTarget res;
	std::string s = trim_sv(raw_input);
	if (s.empty()) return res;

	std::string fragment;
	if (size_t hash_pos = s.find('#'); hash_pos != std::string::npos) {
		fragment = s.substr(hash_pos + 1);
		s = s.substr(0, hash_pos);
	}
	parse_query_kv(fragment, [&](std::string const& k, std::string const& v) {
		if (k == "k" && !v.empty()) {
			res.room_key = decode_key256(v);
		} else if (k == "code" && !v.empty()) {
			res.invite_code = v;
		}
	});

	// 1. aegisub-sync://v1/(join|host|invite)?...
	if (s.rfind("aegisub-sync://", 0) == 0) {
		std::string rest = s.substr(15);
		std::string path = rest;
		std::string query;
		if (size_t qpos = rest.find('?'); qpos != std::string::npos) {
			path = rest.substr(0, qpos);
			query = rest.substr(qpos + 1);
		}
		parse_query_kv(query, [&](std::string const& k, std::string const& v) {
			if (k == "relay") res.relay_url = v;
			else if (k == "room") res.room_code = FormatRoomCode(v);
			else if (k == "secret") res.host_secret = v;
			else if (k == "code") res.invite_code = v;
			else if (k == "nick") res.nickname = v;
			else if (k == "pass") res.join_pass = v;
		});
		if (res.relay_url.empty()) res.relay_url = std::string(default_relay_url);

		if (path.find("host") != std::string::npos && !res.room_code.empty() && !res.host_secret.empty()) {
			res.mode = ParsedSyncTarget::Mode::RelayHostAttach;
		} else if (path.find("invite") != std::string::npos && !res.invite_code.empty()) {
			res.mode = ParsedSyncTarget::Mode::RelayInviteCode;
		} else if (!res.room_code.empty()) {
			res.mode = ParsedSyncTarget::Mode::RelayJoin;
		}
		return res;
	}

	// 2. https://domain/join/<room_code>
	if (s.rfind("https://", 0) == 0 || s.rfind("http://", 0) == 0) {
		bool is_https = s.rfind("https://", 0) == 0;
		size_t host_start = is_https ? 8 : 7;
		size_t slash = s.find('/', host_start);
		if (slash != std::string::npos) {
			std::string authority = s.substr(host_start, slash - host_start);
			std::string path = s.substr(slash);
			if (size_t qpos = path.find('?'); qpos != std::string::npos)
				path = path.substr(0, qpos);
			const std::string prefix = "/join/";
			if (path.rfind(prefix, 0) == 0 && path.size() > prefix.size()) {
				res.room_code = FormatRoomCode(UrlDecode(path.substr(prefix.size())));
				res.relay_url = (is_https ? "wss://" : "ws://") + authority + "/ws";
				res.mode = ParsedSyncTarget::Mode::RelayJoin;
				return res;
			}
		}
		return res;
	}

	// 3. Direct ws://host:port
	if (s.rfind("ws://", 0) == 0) {
		std::string rest = s.substr(5);
		if (size_t slash = rest.find('/'); slash != std::string::npos)
			rest = rest.substr(0, slash);
		size_t colon = rest.rfind(':');
		if (colon != std::string::npos) {
			res.host = rest.substr(0, colon);
			try { res.port = static_cast<uint16_t>(std::stoi(rest.substr(colon + 1))); } catch (...) { res.port = 36921; }
		} else {
			res.host = rest;
		}
		if (!res.host.empty())
			res.mode = ParsedSyncTarget::Mode::DirectWS;
		return res;
	}

	// 4. Plain IP:Port (e.g. 192.168.1.50:36921)
	if (size_t colon = s.rfind(':'); colon != std::string::npos && s.find('/') == std::string::npos) {
		std::string port_s = s.substr(colon + 1);
		bool all_digits = !port_s.empty() && std::all_of(port_s.begin(), port_s.end(), [](unsigned char c) { return std::isdigit(c); });
		if (all_digits) {
			res.host = s.substr(0, colon);
			try { res.port = static_cast<uint16_t>(std::stoi(port_s)); } catch (...) { res.port = 36921; }
			res.mode = ParsedSyncTarget::Mode::DirectWS;
			return res;
		}
	}

	// 5. Short room code (8 alphanumeric chars with optional hyphen) vs Single-use invite code
	std::string norm = NormalizeRoomCode(s);
	if (norm.size() == 8 && !default_relay_url.empty() && s.rfind("SGMY-", 0) != 0) {
		res.relay_url = std::string(default_relay_url);
		res.room_code = FormatRoomCode(norm);
		res.mode = ParsedSyncTarget::Mode::RelayJoin;
		return res;
	}

	// Otherwise treat as single-use invite code
	res.relay_url = std::string(default_relay_url);
	res.invite_code = s;
	res.mode = ParsedSyncTarget::Mode::RelayInviteCode;
	return res;
}

bool IsValidCollabNickname(std::string_view utf8_nick, std::string *err_out) {
	std::string trimmed = trim_sv(utf8_nick);
	if (trimmed.empty()) {
		if (err_out) *err_out = "Nickname cannot be empty.";
		return false;
	}
	const int32_t len = static_cast<int32_t>(trimmed.size());
	int32_t i = 0;
	size_t cp_count = 0;
	bool prev_space = false;
	while (i < len) {
		UChar32 cp = 0;
		U8_NEXT(trimmed.data(), i, len, cp);
		if (cp < 0) {
			if (err_out) *err_out = "Nickname contains invalid UTF-8 bytes.";
			return false;
		}
		++cp_count;
		if (cp_count > 32) {
			if (err_out) *err_out = "Nickname must be at most 32 characters.";
			return false;
		}
		bool allowed = u_isalpha(cp) || u_isdigit(cp) ||
		               cp == '_' || cp == '-' || cp == ' ' ||
		               cp == 0x00B7 || cp == 0x30FB; // '·' / '・'
		if (!allowed) {
			if (err_out) *err_out = "Nickname may only contain letters (any language), digits, '_', '-', space, or '·' (no code symbols).";
			return false;
		}
		if (cp == ' ') {
			if (prev_space) {
				if (err_out) *err_out = "Nickname cannot contain consecutive spaces.";
				return false;
			}
			prev_space = true;
		} else {
			prev_space = false;
		}
	}
	return true;
}

} // namespace agi::collab
