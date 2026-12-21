#include "libaegisub/collab/transport.h"

#include <libaegisub/cajun/elements.h>
#include <libaegisub/cajun/reader.h>
#include <libaegisub/cajun/writer.h>

#include <boost/asio.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/websocket.hpp>

#include <atomic>
#include <chrono>
#include <deque>
#include <mutex>
#include <sstream>
#include <thread>
#include <unordered_map>

#ifdef _WIN32
#include <iphlpapi.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <ifaddrs.h>
#endif

namespace agi::collab {
namespace {

namespace asio = boost::asio;
namespace beast = boost::beast;
namespace websocket = beast::websocket;
using tcp = asio::ip::tcp;
using udp = asio::ip::udp;

struct OutMsg {
	bool binary = false;
	std::string text;
	std::vector<uint8_t> bytes;
};

// --- Embedded LAN/Direct WebSocket Server ---
class LanHostTransport final : public ISyncTransport {
	struct PeerSession : public std::enable_shared_from_this<PeerSession> {
		LanHostTransport *owner;
		uint32_t peer_id;
		websocket::stream<beast::tcp_stream> ws;
		beast::flat_buffer read_buf;
		std::deque<OutMsg> write_q;
		bool writing = false;
		bool closed = false;

		PeerSession(LanHostTransport *o, uint32_t id, tcp::socket &&sock)
		: owner(o), peer_id(id), ws(std::move(sock)) {
			ws.read_message_max(16 * 1024 * 1024);
		}

		void start() {
			auto opt = websocket::stream_base::timeout::suggested(beast::role_type::server);
			opt.idle_timeout = std::chrono::seconds(90);
			opt.keep_alive_pings = true;
			ws.set_option(opt);
			ws.async_accept([self = shared_from_this()](beast::error_code ec) {
				if (ec) {
					self->owner->on_peer_closed(self->peer_id);
					return;
				}
				self->owner->on_peer_ready(self);
				self->do_read();
			});
		}

		void enqueue(OutMsg msg) {
			asio::post(ws.get_executor(), [self = shared_from_this(), m = std::move(msg)]() mutable {
				if (self->closed) return;
				if (self->write_q.size() >= 1024) {
					self->close();
					return;
				}
				self->write_q.push_back(std::move(m));
				if (!self->writing)
					self->do_write();
			});
		}

		void close() {
			asio::post(ws.get_executor(), [self = shared_from_this()]() {
				if (self->closed) return;
				self->closed = true;
				beast::error_code ec;
				beast::get_lowest_layer(self->ws).socket().shutdown(tcp::socket::shutdown_both, ec);
				beast::get_lowest_layer(self->ws).socket().close(ec);
			});
		}

	private:
		void do_read() {
			ws.async_read(read_buf, [self = shared_from_this()](beast::error_code ec, std::size_t) {
				if (ec) {
					self->closed = true;
					self->owner->on_peer_closed(self->peer_id);
					return;
				}
				bool is_bin = self->ws.got_binary();
				auto cbuf = self->read_buf.data();
				if (is_bin) {
					std::vector<uint8_t> data(cbuf.size());
					asio::buffer_copy(asio::buffer(data), cbuf);
					self->read_buf.consume(cbuf.size());
					if (self->owner->cb.on_binary)
						self->owner->cb.on_binary(self->peer_id, data);
				} else {
					std::string text(cbuf.size(), '\0');
					asio::buffer_copy(asio::buffer(text), cbuf);
					self->read_buf.consume(cbuf.size());
					if (self->owner->cb.on_text)
						self->owner->cb.on_text(self->peer_id, text);
				}
				self->do_read();
			});
		}

		void do_write() {
			if (write_q.empty() || closed) {
				writing = false;
				return;
			}
			writing = true;
			auto const& front = write_q.front();
			ws.binary(front.binary);
			auto buf = front.binary ? asio::buffer(front.bytes) : asio::buffer(front.text);
			ws.async_write(buf, [self = shared_from_this()](beast::error_code ec, std::size_t) {
				if (ec) {
					self->closed = true;
					self->owner->on_peer_closed(self->peer_id);
					return;
				}
				self->write_q.pop_front();
				self->do_write();
			});
		}
	};

	std::string bind_addr;
	uint16_t req_port;
	std::atomic<uint16_t> bound_port{0};
	std::atomic<bool> running{false};
	TransportCallbacks cb;

	asio::io_context ioc;
	std::unique_ptr<tcp::acceptor> acceptor;
	std::thread io_thread;

	std::mutex peers_mu;
	std::unordered_map<uint32_t, std::shared_ptr<PeerSession>> peers;
	std::unordered_map<uint32_t, std::shared_ptr<PeerSession>> pending_peers;
	uint32_t next_peer_id = 2; // 1 is reserved for Host
	static constexpr size_t kMaxLanPeers = 64;

	void do_accept() {
		if (!running || !acceptor) return;
		acceptor->async_accept([this](beast::error_code ec, tcp::socket sock) {
			if (!ec && running) {
				uint32_t pid = 0;
				bool allow = false;
				{
					std::lock_guard<std::mutex> lk(peers_mu);
					if (peers.size() + pending_peers.size() < kMaxLanPeers) {
						pid = next_peer_id++;
						allow = true;
					}
				}
				if (allow) {
					auto sess = std::make_shared<PeerSession>(this, pid, std::move(sock));
					{
						std::lock_guard<std::mutex> lk(peers_mu);
						pending_peers[pid] = sess;
					}
					sess->start();
				} else {
					beast::error_code close_ec;
					sock.shutdown(tcp::socket::shutdown_both, close_ec);
					sock.close(close_ec);
				}
			}
			if (running) do_accept();
		});
	}

	void on_peer_ready(std::shared_ptr<PeerSession> const& sess) {
		{
			std::lock_guard<std::mutex> lk(peers_mu);
			pending_peers.erase(sess->peer_id);
			if (!running) {
				sess->close();
				return;
			}
			peers[sess->peer_id] = sess;
		}
		if (cb.on_peer_connected) cb.on_peer_connected(sess->peer_id);
	}

	void on_peer_closed(uint32_t peer_id) {
		bool existed = false;
		{
			std::lock_guard<std::mutex> lk(peers_mu);
			pending_peers.erase(peer_id);
			existed = peers.erase(peer_id) > 0;
		}
		if (existed && cb.on_peer_disconnected)
			cb.on_peer_disconnected(peer_id);
	}

public:
	LanHostTransport(std::string addr, uint16_t port)
	: bind_addr(std::move(addr)), req_port(port) {}

	~LanHostTransport() override { Stop(); }

	bool Start(TransportCallbacks callbacks, std::string &err_out) override {
		if (running) return true;
		cb = std::move(callbacks);
		try {
			ioc.restart();
			asio::ip::address addr = bind_addr.empty() ? asio::ip::address_v4::any() : asio::ip::make_address(bind_addr);
			tcp::endpoint ep(addr, req_port);
			acceptor = std::make_unique<tcp::acceptor>(ioc);
			acceptor->open(ep.protocol());
			acceptor->set_option(asio::socket_base::reuse_address(true));
			acceptor->bind(ep);
			acceptor->listen(asio::socket_base::max_listen_connections);
			bound_port = acceptor->local_endpoint().port();
			running = true;
			do_accept();
			io_thread = std::thread([this]() { ioc.run(); });
			if (cb.on_connected) cb.on_connected();
			return true;
		} catch (std::exception const& e) {
			err_out = e.what();
			running = false;
			return false;
		}
	}

	void Stop() override {
		if (!running.exchange(false)) {
			if (io_thread.joinable()) io_thread.join();
			return;
		}
		asio::post(ioc, [this]() {
			beast::error_code ec;
			if (acceptor) acceptor->close(ec);
			std::vector<std::shared_ptr<PeerSession>> all;
			{
				std::lock_guard<std::mutex> lk(peers_mu);
				for (auto const& kv : peers) all.push_back(kv.second);
				for (auto const& kv : pending_peers) all.push_back(kv.second);
				peers.clear();
				pending_peers.clear();
			}
			for (auto const& s : all) s->close();
		});
		if (io_thread.joinable()) io_thread.join();
	}

	void SendText(uint32_t target_peer_id, std::string text) override {
		OutMsg m;
		m.binary = false;
		m.text = std::move(text);
		dispatch_out(target_peer_id, std::move(m));
	}

	void SendBinary(uint32_t target_peer_id, std::vector<uint8_t> data) override {
		OutMsg m;
		m.binary = true;
		m.bytes = std::move(data);
		dispatch_out(target_peer_id, std::move(m));
	}

	void DisconnectPeer(uint32_t peer_id) override {
		std::shared_ptr<PeerSession> sess;
		{
			std::lock_guard<std::mutex> lk(peers_mu);
			if (auto it = peers.find(peer_id); it != peers.end())
				sess = it->second;
		}
		if (sess) sess->close();
	}

	bool IsRunning() const override { return running.load(); }
	uint16_t BoundPort() const override { return bound_port.load(); }

private:
	void dispatch_out(uint32_t target_peer_id, OutMsg m) {
		std::lock_guard<std::mutex> lk(peers_mu);
		if (target_peer_id != 0) {
			if (auto it = peers.find(target_peer_id); it != peers.end())
				it->second->enqueue(std::move(m));
		} else {
			for (auto const& kv : peers)
				kv.second->enqueue(m);
		}
	}
};

// --- Plain ws:// WebSocket Client (Boost.Beast) ---
class DirectWsClientTransport final : public ISyncTransport {
	std::string host;
	uint16_t port;
	std::string path;
	std::string bearer_token;
	TransportCallbacks cb;
	std::atomic<bool> running{false};

	asio::io_context ioc;
	tcp::resolver resolver{ioc};
	std::unique_ptr<websocket::stream<beast::tcp_stream>> ws;
	beast::flat_buffer read_buf;
	std::deque<OutMsg> write_q;
	bool writing = false;
	std::thread io_thread;

	void do_read() {
		if (!running || !ws) return;
		ws->async_read(read_buf, [this](beast::error_code ec, std::size_t) {
			if (ec) {
				bool was = running.exchange(false);
				if (was && cb.on_disconnected) cb.on_disconnected(ec.message());
				return;
			}
			bool is_bin = ws->got_binary();
			auto cbuf = read_buf.data();
			if (is_bin) {
				std::vector<uint8_t> data(cbuf.size());
				asio::buffer_copy(asio::buffer(data), cbuf);
				read_buf.consume(cbuf.size());
				if (cb.on_binary) cb.on_binary(0, data);
			} else {
				std::string text(cbuf.size(), '\0');
				asio::buffer_copy(asio::buffer(text), cbuf);
				read_buf.consume(cbuf.size());
				if (cb.on_text) cb.on_text(0, text);
			}
			do_read();
		});
	}

	void do_write() {
		if (write_q.empty() || !running || !ws) {
			writing = false;
			return;
		}
		writing = true;
		auto const& front = write_q.front();
		ws->binary(front.binary);
		auto buf = front.binary ? asio::buffer(front.bytes) : asio::buffer(front.text);
		ws->async_write(buf, [this](beast::error_code ec, std::size_t) {
			if (ec) {
				bool was = running.exchange(false);
				if (was && cb.on_disconnected) cb.on_disconnected(ec.message());
				return;
			}
			write_q.pop_front();
			do_write();
		});
	}

public:
	DirectWsClientTransport(std::string h, uint16_t p, std::string target_path, std::string tok)
	: host(std::move(h)), port(p), path(target_path.empty() ? "/" : std::move(target_path)), bearer_token(std::move(tok)) {}

	~DirectWsClientTransport() override { Stop(); }

	bool Start(TransportCallbacks callbacks, std::string &err_out) override {
		if (running) return true;
		if (io_thread.joinable()) io_thread.join();
		ioc.restart();
		write_q.clear();
		writing = false;
		cb = std::move(callbacks);
		ws = std::make_unique<websocket::stream<beast::tcp_stream>>(ioc);
		ws->read_message_max(16 * 1024 * 1024);
		running = true;

		resolver.async_resolve(host, std::to_string(port), [this](beast::error_code ec, tcp::resolver::results_type results) {
			if (ec) {
				running = false;
				if (cb.on_error) cb.on_error("Resolve failed: " + ec.message());
				if (cb.on_disconnected) cb.on_disconnected(ec.message());
				return;
			}
			beast::get_lowest_layer(*ws).expires_after(std::chrono::seconds(15));
			beast::get_lowest_layer(*ws).async_connect(results, [this](beast::error_code ec2, tcp::resolver::results_type::endpoint_type) {
				if (ec2) {
					running = false;
					if (cb.on_error) cb.on_error("Connect failed: " + ec2.message());
					if (cb.on_disconnected) cb.on_disconnected(ec2.message());
					return;
				}
				beast::get_lowest_layer(*ws).expires_never();
				auto opt = websocket::stream_base::timeout::suggested(beast::role_type::client);
				opt.idle_timeout = std::chrono::seconds(90);
				opt.keep_alive_pings = true;
				ws->set_option(opt);
				ws->set_option(websocket::stream_base::decorator([tok = bearer_token](websocket::request_type &req) {
					req.set(beast::http::field::user_agent, "Aegisub-Collab/1");
					if (!tok.empty())
						req.set(beast::http::field::authorization, "Bearer " + tok);
				}));
				std::string host_hdr = host + ":" + std::to_string(port);
				ws->async_handshake(host_hdr, path, [this](beast::error_code ec3) {
					if (ec3) {
						running = false;
						if (cb.on_error) cb.on_error("WebSocket handshake failed: " + ec3.message());
						if (cb.on_disconnected) cb.on_disconnected(ec3.message());
						return;
					}
					if (cb.on_connected) cb.on_connected();
					do_read();
				});
			});
		});

		io_thread = std::thread([this]() { ioc.run(); });
		(void)err_out;
		return true;
	}

	void Stop() override {
		if (!running.exchange(false)) {
			if (io_thread.joinable()) io_thread.join();
			return;
		}
		asio::post(ioc, [this]() {
			resolver.cancel();
			if (ws) {
				beast::error_code ec;
				beast::get_lowest_layer(*ws).socket().shutdown(tcp::socket::shutdown_both, ec);
				beast::get_lowest_layer(*ws).socket().close(ec);
			}
		});
		if (io_thread.joinable()) io_thread.join();
	}

	static constexpr size_t kMaxWriteQueue = 1024;

	void SendText(uint32_t, std::string text) override {
		OutMsg m; m.binary = false; m.text = std::move(text);
		asio::post(ioc, [this, msg = std::move(m)]() mutable {
			if (!running) return;
			if (write_q.size() >= kMaxWriteQueue) {
				if (ws) {
					beast::error_code ec;
					beast::get_lowest_layer(*ws).socket().shutdown(tcp::socket::shutdown_both, ec);
					beast::get_lowest_layer(*ws).socket().close(ec);
				}
				return;
			}
			write_q.push_back(std::move(msg));
			if (!writing) do_write();
		});
	}

	void SendBinary(uint32_t, std::vector<uint8_t> data) override {
		OutMsg m; m.binary = true; m.bytes = std::move(data);
		asio::post(ioc, [this, msg = std::move(m)]() mutable {
			if (!running) return;
			if (write_q.size() >= kMaxWriteQueue) {
				if (ws) {
					beast::error_code ec;
					beast::get_lowest_layer(*ws).socket().shutdown(tcp::socket::shutdown_both, ec);
					beast::get_lowest_layer(*ws).socket().close(ec);
				}
				return;
			}
			write_q.push_back(std::move(msg));
			if (!writing) do_write();
		});
	}

	void DisconnectPeer(uint32_t) override { Stop(); }
	bool IsRunning() const override { return running.load(); }
};

} // namespace

std::unique_ptr<ISyncTransport> CreateLanHostTransport(std::string bind_address, uint16_t port) {
	return std::make_unique<LanHostTransport>(std::move(bind_address), port);
}

std::unique_ptr<ISyncTransport> CreateDirectWsClientTransport(std::string host, uint16_t port, std::string path, std::string bearer_token) {
	return std::make_unique<DirectWsClientTransport>(std::move(host), port, std::move(path), std::move(bearer_token));
}

std::vector<std::string> GetLocalLanIPs() {
	std::vector<std::string> ips;
#ifdef _WIN32
	ULONG buf_len = 15000;
	std::vector<uint8_t> buf(buf_len);
	auto *addrs = reinterpret_cast<PIP_ADAPTER_ADDRESSES>(buf.data());
	if (GetAdaptersAddresses(AF_INET, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER, nullptr, addrs, &buf_len) == ERROR_BUFFER_OVERFLOW) {
		buf.resize(buf_len);
		addrs = reinterpret_cast<PIP_ADAPTER_ADDRESSES>(buf.data());
	}
	if (GetAdaptersAddresses(AF_INET, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER, nullptr, addrs, &buf_len) == NO_ERROR) {
		for (auto *a = addrs; a; a = a->Next) {
			if (a->OperStatus != IfOperStatusUp || a->IfType == IF_TYPE_SOFTWARE_LOOPBACK) continue;
			for (auto *u = a->FirstUnicastAddress; u; u = u->Next) {
				if (u->Address.lpSockaddr && u->Address.lpSockaddr->sa_family == AF_INET) {
					char str[INET_ADDRSTRLEN]{};
					auto *sin = reinterpret_cast<sockaddr_in *>(u->Address.lpSockaddr);
					if (inet_ntop(AF_INET, &sin->sin_addr, str, sizeof(str))) {
						std::string ip(str);
						if (ip.rfind("169.254.", 0) != 0 && ip != "127.0.0.1")
							ips.push_back(ip);
					}
				}
			}
		}
	}
#else
	struct ifaddrs *ifaddr = nullptr;
	if (getifaddrs(&ifaddr) == 0 && ifaddr) {
		for (auto *ifa = ifaddr; ifa; ifa = ifa->ifa_next) {
			if (!ifa->ifa_addr || ifa->ifa_addr->sa_family != AF_INET) continue;
			char str[INET_ADDRSTRLEN]{};
			auto *sin = reinterpret_cast<sockaddr_in *>(ifa->ifa_addr);
			if (inet_ntop(AF_INET, &sin->sin_addr, str, sizeof(str))) {
				std::string ip(str);
				if (ip != "127.0.0.1" && ip.rfind("169.254.", 0) != 0)
					ips.push_back(ip);
			}
		}
		freeifaddrs(ifaddr);
	}
#endif
	if (ips.empty()) ips.push_back("127.0.0.1");
	return ips;
}

// --- UDP LAN Discovery ---
struct LanDiscovery::Impl {
	std::atomic<bool> running{false};
	asio::io_context ioc;
	std::unique_ptr<udp::socket> sock;
	std::unique_ptr<asio::steady_timer> timer;
	std::thread worker;
	std::array<char, 2048> recv_buf{};
	udp::endpoint sender_ep;

	void stop() {
		if (!running.exchange(false)) {
			if (worker.joinable()) worker.join();
			return;
		}
		asio::post(ioc, [this]() {
			beast::error_code ec;
			if (timer) timer->cancel();
			if (sock) sock->close(ec);
		});
		if (worker.joinable()) worker.join();
	}
};

LanDiscovery::LanDiscovery() : impl(std::make_unique<Impl>()) {}
LanDiscovery::~LanDiscovery() { Stop(); }
void LanDiscovery::Stop() { impl->stop(); }

bool LanDiscovery::StartAnnouncing(uint16_t ws_port, std::string room_name, std::string host_name,
                                   std::function<uint32_t()> peer_count_fn, uint32_t max_peers, bool encrypted) {
	Stop();
	try {
		impl->ioc.restart();
		impl->sock = std::make_unique<udp::socket>(impl->ioc, udp::endpoint(udp::v4(), 0));
		impl->sock->set_option(asio::socket_base::broadcast(true));
		impl->timer = std::make_unique<asio::steady_timer>(impl->ioc);
		impl->running = true;

		auto schedule = std::make_shared<std::function<void()>>();
		*schedule = [this, ws_port, room_name, host_name, peer_count_fn, max_peers, encrypted, schedule]() {
			if (!impl->running) return;
			json::Object obj;
			obj["magic"] = "AEGISUB_SYNC_LAN_V1";
			obj["port"] = int64_t(ws_port);
			obj["room"] = room_name;
			obj["host"] = host_name;
			obj["peers"] = int64_t(peer_count_fn ? peer_count_fn() : 1);
			obj["max_peers"] = int64_t(max_peers);
			obj["enc"] = encrypted;
			std::ostringstream ss;
			agi::JsonWriter::Write(obj, ss);
			std::string payload = ss.str();

			beast::error_code ec;
			impl->sock->send_to(asio::buffer(payload), udp::endpoint(asio::ip::address_v4::broadcast(), kDefaultDiscoveryPort), 0, ec);

			impl->timer->expires_after(std::chrono::seconds(2));
			impl->timer->async_wait([schedule](beast::error_code tec) {
				if (!tec) (*schedule)();
			});
		};
		asio::post(impl->ioc, *schedule);
		impl->worker = std::thread([this]() { impl->ioc.run(); });
		return true;
	} catch (...) {
		impl->running = false;
		return false;
	}
}

bool LanDiscovery::StartListening(std::function<void(DiscoveredLanRoom const&)> on_found) {
	Stop();
	try {
		impl->ioc.restart();
		impl->sock = std::make_unique<udp::socket>(impl->ioc);
		impl->sock->open(udp::v4());
		impl->sock->set_option(asio::socket_base::reuse_address(true));
		impl->sock->bind(udp::endpoint(udp::v4(), kDefaultDiscoveryPort));
		impl->running = true;

		auto do_recv = std::make_shared<std::function<void()>>();
		*do_recv = [this, on_found, do_recv]() {
			if (!impl->running) return;
			impl->sock->async_receive_from(asio::buffer(impl->recv_buf), impl->sender_ep,
				[this, on_found, do_recv](beast::error_code ec, std::size_t n) {
					if (!ec && n > 0 && impl->running) {
						try {
							std::istringstream ss(std::string(impl->recv_buf.data(), n));
							json::UnknownElement root;
							json::Reader::Read(root, ss);
							auto const& obj = static_cast<json::Object const&>(root);
							auto it = obj.find("magic");
							if (it != obj.end() && static_cast<std::string const&>(static_cast<json::String const&>(it->second)) == "AEGISUB_SYNC_LAN_V1") {
								DiscoveredLanRoom r;
								r.ip = impl->sender_ep.address().to_string();
								if (auto p = obj.find("port"); p != obj.end())
									r.port = static_cast<uint16_t>(static_cast<int64_t>(static_cast<json::Integer const&>(p->second)));
								if (auto p = obj.find("room"); p != obj.end())
									r.room_name = static_cast<std::string const&>(static_cast<json::String const&>(p->second));
								if (auto p = obj.find("host"); p != obj.end())
									r.host_name = static_cast<std::string const&>(static_cast<json::String const&>(p->second));
								if (auto p = obj.find("peers"); p != obj.end())
									r.peer_count = static_cast<uint32_t>(static_cast<int64_t>(static_cast<json::Integer const&>(p->second)));
								if (auto p = obj.find("max_peers"); p != obj.end())
									r.max_peers = static_cast<uint32_t>(static_cast<int64_t>(static_cast<json::Integer const&>(p->second)));
								if (auto p = obj.find("enc"); p != obj.end())
									r.encrypted = static_cast<bool>(static_cast<json::Boolean const&>(p->second));
								r.last_seen_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
									std::chrono::steady_clock::now().time_since_epoch()).count();
								if (on_found) on_found(r);
							}
						} catch (...) {
						}
					}
					if (impl->running) (*do_recv)();
				});
		};
		asio::post(impl->ioc, *do_recv);
		impl->worker = std::thread([this]() { impl->ioc.run(); });
		return true;
	} catch (...) {
		impl->running = false;
		return false;
	}
}

} // namespace agi::collab
