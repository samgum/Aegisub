#include "libaegisub/collab/transport.h"

#ifdef WITH_UPDATE_CHECKER
#include <curl/curl.h>
#endif

#include <atomic>
#include <chrono>
#include <cstring>
#include <deque>
#include <mutex>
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

#if defined(WITH_UPDATE_CHECKER) && defined(WITH_CURL_WS)

struct CurlOutMsg {
	bool binary = false;
	std::string text;
	std::vector<uint8_t> bytes;
};

// Native TLS WebSocket client using libcurl 8.11+ WebSocket API
// (Windows: Schannel, macOS: SecureTransport, Linux: OpenSSL)
class CurlWssTransport final : public ISyncTransport {
	std::string url;
	std::string bearer_token;
	TransportCallbacks cb;
	std::atomic<bool> running{false};

	std::mutex send_mu;
	std::deque<CurlOutMsg> send_q;
	std::thread worker;

	void run_loop() {
		CURL *curl = curl_easy_init();
		if (!curl) {
			running = false;
			if (cb.on_error) cb.on_error("Failed to initialize libcurl");
			if (cb.on_disconnected) cb.on_disconnected("libcurl init failed");
			return;
		}

		curl_slist *headers = nullptr;
		if (!bearer_token.empty()) {
			std::string auth = "Authorization: Bearer " + bearer_token;
			headers = curl_slist_append(headers, auth.c_str());
		}

		curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
		curl_easy_setopt(curl, CURLOPT_CONNECT_ONLY, 2L); // WebSocket mode
		curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 15L);
		curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
		curl_easy_setopt(curl, CURLOPT_USERAGENT, "Aegisub-Collab/1");
		if (headers) curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);

		CURLcode rc = curl_easy_perform(curl);
		if (rc != CURLE_OK) {
			std::string err = curl_easy_strerror(rc);
			if (headers) curl_slist_free_all(headers);
			curl_easy_cleanup(curl);
			running = false;
			if (cb.on_error) cb.on_error("WSS connect failed: " + err);
			if (cb.on_disconnected) cb.on_disconnected(err);
			return;
		}

		if (cb.on_connected) cb.on_connected();

		std::vector<uint8_t> recv_chunk(65536);
		std::vector<uint8_t> msg_accum;
		bool accum_binary = false;
		auto last_ping = std::chrono::steady_clock::now();
		std::string disconnect_reason = "closed";

		while (running) {
			// 1. Drain outbound queue
			for (;;) {
				CurlOutMsg out;
				{
					std::lock_guard<std::mutex> lk(send_mu);
					if (send_q.empty()) break;
					out = std::move(send_q.front());
					send_q.pop_front();
				}
				const void *ptr = out.binary ? static_cast<const void *>(out.bytes.data()) : static_cast<const void *>(out.text.data());
				size_t total = out.binary ? out.bytes.size() : out.text.size();
				unsigned int flags = out.binary ? CURLWS_BINARY : CURLWS_TEXT;
				size_t sent_total = 0;
				while (sent_total < total && running) {
					size_t sent = 0;
					CURLcode sc = curl_ws_send(curl, static_cast<const char *>(ptr) + sent_total, total - sent_total, &sent, 0, flags);
					if (sc == CURLE_AGAIN) {
						std::this_thread::sleep_for(std::chrono::milliseconds(5));
						continue;
					}
					if (sc != CURLE_OK) {
						disconnect_reason = curl_easy_strerror(sc);
						running = false;
						break;
					}
					sent_total += sent;
					flags = CURLWS_CONT;
				}
			}

			if (!running) break;

			// 2. Periodic keepalive ping every 20s
			auto now = std::chrono::steady_clock::now();
			if (now - last_ping >= std::chrono::seconds(20)) {
				size_t sent = 0;
				curl_ws_send(curl, "", 0, &sent, 0, CURLWS_PING);
				last_ping = now;
			}

			// 3. Non-blocking receive
			size_t nread = 0;
			const curl_ws_frame *meta = nullptr;
			CURLcode rec = curl_ws_recv(curl, recv_chunk.data(), recv_chunk.size(), &nread, &meta);
			if (rec == CURLE_AGAIN) {
				std::this_thread::sleep_for(std::chrono::milliseconds(8));
				continue;
			}
			if (rec != CURLE_OK) {
				disconnect_reason = curl_easy_strerror(rec);
				break;
			}
			if (!meta) continue;

			if (meta->flags & CURLWS_CLOSE) {
				disconnect_reason = "peer closed connection";
				break;
			}
			if (meta->flags & CURLWS_PING) {
				size_t sent = 0;
				curl_ws_send(curl, recv_chunk.data(), nread, &sent, 0, CURLWS_PONG);
				continue;
			}
			if (meta->flags & CURLWS_PONG) continue;

			if (msg_accum.empty()) {
				accum_binary = (meta->flags & CURLWS_BINARY) != 0;
			}
			if (nread > 0) {
				if (msg_accum.size() + nread > 8 * 1024 * 1024) {
					disconnect_reason = "frame too large";
					break;
				}
				msg_accum.insert(msg_accum.end(), recv_chunk.begin(), recv_chunk.begin() + nread);
			}
			if (meta->bytesleft == 0 && (meta->flags & CURLWS_CONT) == 0) {
				if (accum_binary) {
					if (cb.on_binary) cb.on_binary(0, msg_accum);
				} else {
					if (cb.on_text) cb.on_text(0, std::string(msg_accum.begin(), msg_accum.end()));
				}
				msg_accum.clear();
			}
		}

		size_t sent = 0;
		curl_ws_send(curl, "", 0, &sent, 0, CURLWS_CLOSE);
		if (headers) curl_slist_free_all(headers);
		curl_easy_cleanup(curl);

		bool was_running = running.exchange(false);
		if (was_running && cb.on_disconnected)
			cb.on_disconnected(disconnect_reason);
	}

public:
	CurlWssTransport(std::string u, std::string tok)
	: url(std::move(u)), bearer_token(std::move(tok)) {}

	~CurlWssTransport() override { Stop(); }

	bool Start(TransportCallbacks callbacks, std::string &err_out) override {
		if (running) return true;
		cb = std::move(callbacks);
		running = true;
		worker = std::thread([this]() { run_loop(); });
		(void)err_out;
		return true;
	}

	void Stop() override {
		running = false;
		if (worker.joinable()) worker.join();
	}

	void SendText(uint32_t, std::string text) override {
		std::lock_guard<std::mutex> lk(send_mu);
		CurlOutMsg m; m.binary = false; m.text = std::move(text);
		send_q.push_back(std::move(m));
	}

	void SendBinary(uint32_t, std::vector<uint8_t> data) override {
		std::lock_guard<std::mutex> lk(send_mu);
		CurlOutMsg m; m.binary = true; m.bytes = std::move(data);
		send_q.push_back(std::move(m));
	}

	void DisconnectPeer(uint32_t) override { Stop(); }
	bool IsRunning() const override { return running.load(); }
};
#endif

#ifdef WITH_UPDATE_CHECKER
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
#if defined(WITH_UPDATE_CHECKER) && defined(WITH_CURL_WS)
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
#ifdef WITH_UPDATE_CHECKER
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
