#include "libaegisub/collab/transport.h"
#include "libaegisub/collab/crypto.h"

#if defined(WITH_LIBCURL) || defined(WITH_UPDATE_CHECKER)
#include <curl/curl.h>
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstring>
#include <deque>
#include <mutex>
#include <sstream>
#include <thread>

namespace agi::collab {
namespace {

bool parse_ws_url(std::string const& url, bool &is_tls, std::string &host, uint16_t &port, std::string &path) {
	is_tls = false;
	size_t start = 0;
	if (url.rfind("wss://", 0) == 0) {
		is_tls = true;
		start = 6;
		port = 443;
	} else if (url.rfind("ws://", 0) == 0) {
		is_tls = false;
		start = 5;
		port = 80;
	} else {
		return false;
	}
	size_t slash = url.find('/', start);
	std::string auth = (slash == std::string::npos) ? url.substr(start) : url.substr(start, slash - start);
	path = (slash == std::string::npos) ? "/" : url.substr(slash);
	if (size_t colon = auth.rfind(':'); colon != std::string::npos) {
		host = auth.substr(0, colon);
		try { port = static_cast<uint16_t>(std::stoi(auth.substr(colon + 1))); } catch (...) {}
	} else {
		host = auth;
	}
	return !host.empty();
}

#if defined(WITH_LIBCURL) || defined(WITH_UPDATE_CHECKER)

// Minimal RFC 3174 SHA-1 used solely to validate RFC 6455 Sec-WebSocket-Accept.
std::array<uint8_t, 20> sha1_rfc6455(std::string_view input) {
	auto rotl32 = [](uint32_t x, unsigned n) -> uint32_t {
		return (x << n) | (x >> (32 - n));
	};
	uint32_t h0 = 0x67452301, h1 = 0xEFCDAB89, h2 = 0x98BADCFE, h3 = 0x10325476, h4 = 0xC3D2E1F0;
	std::vector<uint8_t> msg(input.begin(), input.end());
	uint64_t bit_len = static_cast<uint64_t>(msg.size()) * 8;
	msg.push_back(0x80);
	while ((msg.size() % 64) != 56) msg.push_back(0);
	for (int s = 56; s >= 0; s -= 8) msg.push_back(static_cast<uint8_t>((bit_len >> s) & 0xFF));

	for (size_t off = 0; off < msg.size(); off += 64) {
		uint32_t w[80];
		for (int i = 0; i < 16; ++i) {
			w[i] = (uint32_t(msg[off + i * 4]) << 24) |
			       (uint32_t(msg[off + i * 4 + 1]) << 16) |
			       (uint32_t(msg[off + i * 4 + 2]) << 8) |
			       uint32_t(msg[off + i * 4 + 3]);
		}
		for (int i = 16; i < 80; ++i)
			w[i] = rotl32(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);

		uint32_t a = h0, b = h1, c = h2, d = h3, e = h4;
		for (int i = 0; i < 80; ++i) {
			uint32_t f, k;
			if (i < 20)      { f = (b & c) | ((~b) & d); k = 0x5A827999; }
			else if (i < 40) { f = b ^ c ^ d;            k = 0x6ED9EBA1; }
			else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8F1BBCDC; }
			else             { f = b ^ c ^ d;            k = 0xCA62C1D6; }
			uint32_t temp = rotl32(a, 5) + f + e + k + w[i];
			e = d; d = c; c = rotl32(b, 30); b = a; a = temp;
		}
		h0 += a; h1 += b; h2 += c; h3 += d; h4 += e;
	}

	std::array<uint8_t, 20> out{};
	uint32_t hs[5] = {h0, h1, h2, h3, h4};
	for (int i = 0; i < 5; ++i) {
		out[i * 4]     = static_cast<uint8_t>((hs[i] >> 24) & 0xFF);
		out[i * 4 + 1] = static_cast<uint8_t>((hs[i] >> 16) & 0xFF);
		out[i * 4 + 2] = static_cast<uint8_t>((hs[i] >> 8) & 0xFF);
		out[i * 4 + 3] = static_cast<uint8_t>(hs[i] & 0xFF);
	}
	return out;
}

std::string find_http_header_ci(std::string const& headers, std::string_view name) {
	size_t pos = 0;
	while (pos < headers.size()) {
		size_t eol = headers.find("\r\n", pos);
		std::string_view line(headers.data() + pos, (eol == std::string::npos ? headers.size() : eol) - pos);
		pos = (eol == std::string::npos) ? headers.size() : eol + 2;
		size_t colon = line.find(':');
		if (colon == std::string_view::npos || colon != name.size()) continue;
		bool match = true;
		for (size_t i = 0; i < name.size(); ++i) {
			if (std::tolower(static_cast<unsigned char>(line[i])) != std::tolower(static_cast<unsigned char>(name[i]))) {
				match = false;
				break;
			}
		}
		if (!match) continue;
		std::string_view val = line.substr(colon + 1);
		while (!val.empty() && (val.front() == ' ' || val.front() == '\t')) val.remove_prefix(1);
		while (!val.empty() && (val.back() == ' ' || val.back() == '\t')) val.remove_suffix(1);
		return std::string(val);
	}
	return {};
}

std::string base64_std_encode(const uint8_t *data, size_t len) {
	static constexpr char kTab[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
	std::string out;
	out.reserve(((len + 2) / 3) * 4);
	size_t i = 0;
	while (i + 3 <= len) {
		uint32_t v = (uint32_t(data[i]) << 16) | (uint32_t(data[i + 1]) << 8) | uint32_t(data[i + 2]);
		out.push_back(kTab[(v >> 18) & 63]);
		out.push_back(kTab[(v >> 12) & 63]);
		out.push_back(kTab[(v >> 6) & 63]);
		out.push_back(kTab[v & 63]);
		i += 3;
	}
	if (i + 1 == len) {
		uint32_t v = uint32_t(data[i]) << 16;
		out.push_back(kTab[(v >> 18) & 63]);
		out.push_back(kTab[(v >> 12) & 63]);
		out.push_back('=');
		out.push_back('=');
	} else if (i + 2 == len) {
		uint32_t v = (uint32_t(data[i]) << 16) | (uint32_t(data[i + 1]) << 8);
		out.push_back(kTab[(v >> 18) & 63]);
		out.push_back(kTab[(v >> 12) & 63]);
		out.push_back(kTab[(v >> 6) & 63]);
		out.push_back('=');
	}
	return out;
}

std::vector<uint8_t> build_rfc6455_client_frame(uint8_t opcode, const uint8_t *payload, size_t len) {
	std::vector<uint8_t> frame;
	frame.reserve(14 + len);
	frame.push_back(static_cast<uint8_t>(0x80 | (opcode & 0x0F))); // FIN=1
	if (len <= 125) {
		frame.push_back(static_cast<uint8_t>(0x80 | len)); // MASK=1
	} else if (len <= 65535) {
		frame.push_back(static_cast<uint8_t>(0x80 | 126));
		frame.push_back(static_cast<uint8_t>((len >> 8) & 0xFF));
		frame.push_back(static_cast<uint8_t>(len & 0xFF));
	} else {
		frame.push_back(static_cast<uint8_t>(0x80 | 127));
		uint64_t l64 = static_cast<uint64_t>(len);
		for (int s = 56; s >= 0; s -= 8)
			frame.push_back(static_cast<uint8_t>((l64 >> s) & 0xFF));
	}
	auto mask = RandomBytes(4);
	frame.insert(frame.end(), mask.begin(), mask.end());
	size_t start = frame.size();
	frame.resize(start + len);
	for (size_t i = 0; i < len; ++i)
		frame[start + i] = payload[i] ^ mask[i & 3];
	return frame;
}

struct CurlOutMsg {
	bool binary = false;
	std::string text;
	std::vector<uint8_t> bytes;
};

// Native TLS WebSocket client using libcurl:
// - Uses libcurl native WebSocket API (CURLOPT_CONNECT_ONLY=2L) where supported (Windows Schannel / Linux OpenSSL).
// - Automatically falls back to raw TLS socket (CURLOPT_CONNECT_ONLY=1L over https:// with HTTP/1.1 ALPN)
//   + RFC 6455 framing on macOS Apple libcurl (which disables ws/wss protocol) or older libcurl builds.
class CurlWssTransport final : public ISyncTransport {
	std::string url;
	std::string bearer_token;
	TransportCallbacks cb;
	std::atomic<bool> running{false};
	std::atomic<bool> stop_requested{false};
	std::atomic<bool> queue_overflowed{false};

	std::mutex send_mu;
	std::deque<CurlOutMsg> send_q;
	std::thread worker;

	bool raw_send_all(CURL *curl, const uint8_t *data, size_t len, std::string &err_out) {
		size_t sent_total = 0;
		auto last_progress = std::chrono::steady_clock::now();
		while (sent_total < len && !stop_requested.load()) {
			size_t sent = 0;
			CURLcode sc = curl_easy_send(curl, data + sent_total, len - sent_total, &sent);
			if (sc == CURLE_AGAIN) {
				if (std::chrono::steady_clock::now() - last_progress > std::chrono::seconds(25)) {
					err_out = "write timeout";
					return false;
				}
				std::this_thread::sleep_for(std::chrono::milliseconds(5));
				continue;
			}
			if (sc != CURLE_OK) {
				err_out = curl_easy_strerror(sc);
				return false;
			}
			if (sent > 0) {
				sent_total += sent;
				last_progress = std::chrono::steady_clock::now();
			} else {
				std::this_thread::sleep_for(std::chrono::milliseconds(5));
			}
		}
		return sent_total == len;
	}

	void run_raw_tls_ws() {
		bool is_tls = true;
		std::string host, path;
		uint16_t port = 443;
		if (!parse_ws_url(url, is_tls, host, port, path)) {
			running = false;
			if (cb.on_error) cb.on_error("Invalid WebSocket URL");
			if (cb.on_disconnected) cb.on_disconnected("invalid url");
			return;
		}

		std::string https_url = (is_tls ? "https://" : "http://") + host;
		if ((is_tls && port != 443) || (!is_tls && port != 80))
			https_url += ":" + std::to_string(port);
		https_url += path;

		CURL *curl = curl_easy_init();
		if (!curl) {
			running = false;
			if (cb.on_error) cb.on_error("Failed to initialize libcurl");
			if (cb.on_disconnected) cb.on_disconnected("libcurl init failed");
			return;
		}

		curl_easy_setopt(curl, CURLOPT_URL, https_url.c_str());
		curl_easy_setopt(curl, CURLOPT_CONNECT_ONLY, 1L);
		curl_easy_setopt(curl, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_1_1);
		curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 15L);
		curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
		curl_easy_setopt(curl, CURLOPT_USERAGENT, "Aegisub-Collab/1");
		// Disable TLS session cache on CONNECT_ONLY handles: in libcurl 8.12.x,
		// Windows Schannel (SEC_I_RENEGOTIATE on TLS 1.3 NewSessionTicket) and OpenSSL
		// attempt to store session tickets during curl_easy_recv() after curl_easy_perform()
		// has detached the internal multi handle, returning CURLE_BAD_FUNCTION_ARGUMENT.
		curl_easy_setopt(curl, CURLOPT_SSL_SESSIONID_CACHE, 0L);

		CURLcode rc = curl_easy_perform(curl);
		if (rc != CURLE_OK) {
			std::string err = curl_easy_strerror(rc);
			curl_easy_cleanup(curl);
			running = false;
			if (cb.on_error) cb.on_error("WSS TLS connect failed: " + err);
			if (cb.on_disconnected) cb.on_disconnected(err);
			return;
		}

		// Extend connect timeout post-handshake (7 days, fits safely in 32-bit Windows long ms)
		// so Schannel TLS 1.3 key updates / SEC_I_RENEGOTIATE during curl_easy_recv() never hit
		// Curl_timeleft() expiry on long-lived WebSocket sessions.
		curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 604800L);

		// Perform RFC 6455 HTTP/1.1 Upgrade handshake over the established TLS connection
		auto key_bytes = RandomBytes(16);
		std::string ws_key = base64_std_encode(key_bytes.data(), key_bytes.size());
		std::string host_hdr = host;
		if ((is_tls && port != 443) || (!is_tls && port != 80))
			host_hdr += ":" + std::to_string(port);

		std::ostringstream req;
		req << "GET " << path << " HTTP/1.1\r\n"
		    << "Host: " << host_hdr << "\r\n"
		    << "Upgrade: websocket\r\n"
		    << "Connection: Upgrade\r\n"
		    << "Sec-WebSocket-Key: " << ws_key << "\r\n"
		    << "Sec-WebSocket-Version: 13\r\n"
		    << "User-Agent: Aegisub-Collab/1\r\n";
		if (!bearer_token.empty())
			req << "Authorization: Bearer " << bearer_token << "\r\n";
		req << "\r\n";

		std::string req_str = req.str();
		std::string disconnect_reason = "closed";
		if (!raw_send_all(curl, reinterpret_cast<const uint8_t *>(req_str.data()), req_str.size(), disconnect_reason)) {
			curl_easy_cleanup(curl);
			running = false;
			if (cb.on_error) cb.on_error("WSS handshake write failed: " + disconnect_reason);
			if (cb.on_disconnected) cb.on_disconnected(disconnect_reason);
			return;
		}

		// Read HTTP response headers until \r\n\r\n
		std::vector<uint8_t> rx_buf;
		std::vector<uint8_t> tmp(65536);
		size_t hdr_end = std::string::npos;
		auto hs_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
		while (!stop_requested.load()) {
			size_t nread = 0;
			CURLcode rec = curl_easy_recv(curl, tmp.data(), tmp.size(), &nread);
			if (rec == CURLE_AGAIN) {
				if (std::chrono::steady_clock::now() > hs_deadline) {
					disconnect_reason = "handshake timeout";
					break;
				}
				std::this_thread::sleep_for(std::chrono::milliseconds(5));
				continue;
			}
			if (rec != CURLE_OK || nread == 0) {
				disconnect_reason = (rec != CURLE_OK) ? curl_easy_strerror(rec) : "handshake closed";
				break;
			}
			rx_buf.insert(rx_buf.end(), tmp.begin(), tmp.begin() + nread);
			std::string_view sv(reinterpret_cast<const char *>(rx_buf.data()), rx_buf.size());
			hdr_end = sv.find("\r\n\r\n");
			if (hdr_end != std::string::npos) break;
			if (rx_buf.size() > 32768) {
				disconnect_reason = "handshake header too large";
				break;
			}
		}

		if (hdr_end == std::string::npos) {
			curl_easy_cleanup(curl);
			running = false;
			if (!stop_requested.load()) {
				if (cb.on_error) cb.on_error("WSS handshake failed: " + disconnect_reason);
				if (cb.on_disconnected) cb.on_disconnected(disconnect_reason);
			}
			return;
		}

		std::string resp_hdr(reinterpret_cast<const char *>(rx_buf.data()), hdr_end);
		rx_buf.erase(rx_buf.begin(), rx_buf.begin() + static_cast<ptrdiff_t>(hdr_end + 4));
		size_t first_eol = resp_hdr.find("\r\n");
		std::string status_line = (first_eol == std::string::npos) ? resp_hdr : resp_hdr.substr(0, first_eol);
		if (status_line.find(" 101") == std::string::npos) {
			curl_easy_cleanup(curl);
			running = false;
			if (!stop_requested.load()) {
				if (cb.on_error) cb.on_error("WSS upgrade rejected: " + status_line);
				if (cb.on_disconnected) cb.on_disconnected(status_line);
			}
			return;
		}

		// RFC 6455 §4.2.2: verify Sec-WebSocket-Accept matches our Sec-WebSocket-Key
		auto accept_hash = sha1_rfc6455(ws_key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11");
		std::string expected_accept = base64_std_encode(accept_hash.data(), accept_hash.size());
		std::string actual_accept = find_http_header_ci(resp_hdr, "Sec-WebSocket-Accept");
		if (actual_accept != expected_accept) {
			curl_easy_cleanup(curl);
			running = false;
			if (!stop_requested.load()) {
				if (cb.on_error) cb.on_error("WSS upgrade failed: invalid Sec-WebSocket-Accept header");
				if (cb.on_disconnected) cb.on_disconnected("invalid websocket accept");
			}
			return;
		}

		if (cb.on_connected) cb.on_connected();

		std::vector<uint8_t> msg_accum;
		bool accum_binary = false;
		auto last_ping = std::chrono::steady_clock::now();
		bool loop_alive = true;
		static constexpr size_t kMaxMessageBytes = 16 * 1024 * 1024;

		while (loop_alive && !stop_requested.load()) {
			if (queue_overflowed.load()) {
				disconnect_reason = "outbound queue overflow";
				loop_alive = false;
				break;
			}
			// 1. Drain outbound queue (single clean RFC 6455 frame of any size up to 16MB — avoids libcurl 64KB CURLWS_CONT bugs)
			for (;;) {
				CurlOutMsg out;
				{
					std::lock_guard<std::mutex> lk(send_mu);
					if (send_q.empty()) break;
					out = std::move(send_q.front());
					send_q.pop_front();
				}
				const uint8_t *ptr = out.binary
					? out.bytes.data()
					: reinterpret_cast<const uint8_t *>(out.text.data());
				size_t len = out.binary ? out.bytes.size() : out.text.size();
				auto frame = build_rfc6455_client_frame(out.binary ? 0x02 : 0x01, ptr, len);
				if (!raw_send_all(curl, frame.data(), frame.size(), disconnect_reason)) {
					loop_alive = false;
					break;
				}
			}
			if (!loop_alive || stop_requested.load()) break;

			// 2. Periodic keepalive ping every 20s
			auto now = std::chrono::steady_clock::now();
			if (now - last_ping >= std::chrono::seconds(20)) {
				auto ping = build_rfc6455_client_frame(0x09, nullptr, 0);
				if (!raw_send_all(curl, ping.data(), ping.size(), disconnect_reason)) {
					loop_alive = false;
					break;
				}
				last_ping = now;
			}

			// 3. Parse any complete RFC 6455 frames already in rx_buf
			bool parsed_any = false;
			while (rx_buf.size() >= 2 && loop_alive && !stop_requested.load()) {
				bool fin = (rx_buf[0] & 0x80) != 0;
				uint8_t opcode = rx_buf[0] & 0x0F;
				bool masked = (rx_buf[1] & 0x80) != 0;
				uint64_t plen = rx_buf[1] & 0x7F;
				size_t off = 2;
				if (plen == 126) {
					if (rx_buf.size() < 4) break;
					plen = (uint64_t(rx_buf[2]) << 8) | uint64_t(rx_buf[3]);
					off = 4;
				} else if (plen == 127) {
					if (rx_buf.size() < 10) break;
					plen = 0;
					for (int i = 0; i < 8; ++i)
						plen = (plen << 8) | uint64_t(rx_buf[2 + i]);
					off = 10;
				}
				if (plen > kMaxMessageBytes) {
					disconnect_reason = "frame too large";
					loop_alive = false;
					break;
				}
				size_t mask_len = masked ? 4 : 0;
				if (rx_buf.size() < off + mask_len + plen) break;

				std::vector<uint8_t> payload(static_cast<size_t>(plen));
				if (plen > 0) {
					std::memcpy(payload.data(), rx_buf.data() + off + mask_len, static_cast<size_t>(plen));
					if (masked) {
						const uint8_t *mk = rx_buf.data() + off;
						for (size_t i = 0; i < payload.size(); ++i)
							payload[i] ^= mk[i & 3];
					}
				}
				rx_buf.erase(rx_buf.begin(), rx_buf.begin() + static_cast<ptrdiff_t>(off + mask_len + plen));
				parsed_any = true;

				if (opcode == 0x08) { // Close
					if (payload.size() >= 2) {
						uint16_t code = (uint16_t(payload[0]) << 8) | uint16_t(payload[1]);
						std::string why(payload.begin() + 2, payload.end());
						disconnect_reason = "closed (" + std::to_string(code) + (why.empty() ? ")" : (": " + why + ")"));
					} else {
						disconnect_reason = "peer closed connection";
					}
					loop_alive = false;
					break;
				}
				if (opcode == 0x09) { // Ping -> Pong
					auto pong = build_rfc6455_client_frame(0x0A, payload.data(), payload.size());
					if (!raw_send_all(curl, pong.data(), pong.size(), disconnect_reason)) {
						loop_alive = false;
						break;
					}
					continue;
				}
				if (opcode == 0x0A) continue; // Pong

				if (opcode == 0x01 || opcode == 0x02) {
					msg_accum.clear();
					accum_binary = (opcode == 0x02);
				}
				if (!payload.empty()) {
					if (msg_accum.size() + payload.size() > kMaxMessageBytes) {
						disconnect_reason = "message too large";
						loop_alive = false;
						break;
					}
					msg_accum.insert(msg_accum.end(), payload.begin(), payload.end());
				}
				if (fin) {
					if (accum_binary) {
						if (cb.on_binary) cb.on_binary(0, msg_accum);
					} else {
						if (cb.on_text) cb.on_text(0, std::string(msg_accum.begin(), msg_accum.end()));
					}
					msg_accum.clear();
				}
			}
			if (!loop_alive || stop_requested.load()) break;

			// 4. Non-blocking TLS read
			size_t nread = 0;
			CURLcode rec = curl_easy_recv(curl, tmp.data(), tmp.size(), &nread);
			if (rec == CURLE_AGAIN) {
				if (!parsed_any)
					std::this_thread::sleep_for(std::chrono::milliseconds(6));
				continue;
			}
			if (rec != CURLE_OK) {
				disconnect_reason = curl_easy_strerror(rec);
				break;
			}
			if (nread == 0) {
				disconnect_reason = "peer closed connection";
				break;
			}
			rx_buf.insert(rx_buf.end(), tmp.begin(), tmp.begin() + nread);
		}

		auto close_fr = build_rfc6455_client_frame(0x08, nullptr, 0);
		std::string ignored;
		raw_send_all(curl, close_fr.data(), close_fr.size(), ignored);
		curl_easy_cleanup(curl);

		running = false;
		if (!stop_requested.load() && cb.on_disconnected)
			cb.on_disconnected(disconnect_reason);
	}

	void run_loop() {
		// Unified RFC 6455 over libcurl raw TLS (CURLOPT_CONNECT_ONLY=1L + HTTP/1.1):
		// Works identically across Windows Schannel, macOS SecureTransport/LibreSSL, and Linux OpenSSL,
		// and handles arbitrary frame sizes up to 16 MB cleanly without libcurl's 64 KB curl_ws_send fragmentation pitfalls.
		run_raw_tls_ws();
	}

public:
	CurlWssTransport(std::string u, std::string tok)
	: url(std::move(u)), bearer_token(std::move(tok)) {}

	~CurlWssTransport() override { Stop(); }

	static constexpr size_t kMaxSendQueue = 1024;

	bool Start(TransportCallbacks callbacks, std::string &err_out) override {
		if (running) return true;
		if (worker.joinable()) worker.join();
		{
			std::lock_guard<std::mutex> lk(send_mu);
			send_q.clear();
		}
		cb = std::move(callbacks);
		stop_requested = false;
		queue_overflowed = false;
		running = true;
		worker = std::thread([this]() { run_loop(); });
		(void)err_out;
		return true;
	}

	void Stop() override {
		stop_requested = true;
		running = false;
		if (worker.joinable()) worker.join();
	}

	void SendText(uint32_t, std::string text) override {
		std::lock_guard<std::mutex> lk(send_mu);
		if (send_q.size() >= kMaxSendQueue) {
			queue_overflowed = true;
			return;
		}
		CurlOutMsg m; m.binary = false; m.text = std::move(text);
		send_q.push_back(std::move(m));
	}

	void SendBinary(uint32_t, std::vector<uint8_t> data) override {
		std::lock_guard<std::mutex> lk(send_mu);
		if (send_q.size() >= kMaxSendQueue) {
			queue_overflowed = true;
			return;
		}
		CurlOutMsg m; m.binary = true; m.bytes = std::move(data);
		send_q.push_back(std::move(m));
	}

	void DisconnectPeer(uint32_t) override { Stop(); }
	bool IsRunning() const override { return running.load(); }
};

size_t write_string_cb(char *ptr, size_t size, size_t nmemb, void *userdata) {
	auto *out = static_cast<std::string *>(userdata);
	out->append(ptr, size * nmemb);
	return size * nmemb;
}
#endif

} // namespace

std::unique_ptr<ISyncTransport> CreateRelayClientTransport(std::string url, std::string bearer_token) {
	bool is_tls = false;
	std::string host, path;
	uint16_t port = 80;
	if (parse_ws_url(url, is_tls, host, port, path) && !is_tls) {
		return CreateDirectWsClientTransport(host, port, path, std::move(bearer_token));
	}
#if defined(WITH_LIBCURL) || defined(WITH_UPDATE_CHECKER)
	return std::make_unique<CurlWssTransport>(std::move(url), std::move(bearer_token));
#else
	return nullptr;
#endif
}

bool RelayHttpJsonRequest(std::string const& method,
                          std::string const& url,
                          std::string const& bearer_token,
                          std::string const& json_body,
                          long &http_status,
                          std::string &response_body,
                          std::string &err_out) {
#if defined(WITH_LIBCURL) || defined(WITH_UPDATE_CHECKER)
	CURL *curl = curl_easy_init();
	if (!curl) {
		err_out = "Failed to initialize libcurl";
		return false;
	}
	curl_slist *headers = nullptr;
	headers = curl_slist_append(headers, "Content-Type: application/json");
	headers = curl_slist_append(headers, "Accept: application/json");
	if (!bearer_token.empty()) {
		std::string auth = "Authorization: Bearer " + bearer_token;
		headers = curl_slist_append(headers, auth.c_str());
	}

	curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
	curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, method.c_str());
	curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
	if (!json_body.empty()) {
		curl_easy_setopt(curl, CURLOPT_POSTFIELDS, json_body.c_str());
		curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, static_cast<long>(json_body.size()));
	}
	curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_string_cb);
	curl_easy_setopt(curl, CURLOPT_WRITEDATA, &response_body);
	curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 10L);
	curl_easy_setopt(curl, CURLOPT_TIMEOUT, 20L);
	curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
	curl_easy_setopt(curl, CURLOPT_USERAGENT, "Aegisub-Collab/1");

	CURLcode rc = curl_easy_perform(curl);
	curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_status);
	curl_slist_free_all(headers);
	curl_easy_cleanup(curl);

	if (rc != CURLE_OK) {
		err_out = curl_easy_strerror(rc);
		return false;
	}
	return http_status >= 200 && http_status < 300;
#else
	(void)method; (void)url; (void)bearer_token; (void)json_body;
	http_status = 0;
	err_out = "Built without libcurl support";
	return false;
#endif
}

} // namespace agi::collab
