#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace agi::collab {

struct TransportCallbacks {
	std::function<void()> on_connected;
	std::function<void(std::string const& reason)> on_disconnected;
	/// Server mode only: fired when a LAN/direct peer connects/disconnects.
	std::function<void(uint32_t peer_id)> on_peer_connected;
	std::function<void(uint32_t peer_id)> on_peer_disconnected;
	/// peer_id == 0 when coming from relay/host in client mode; >= 2 in LAN server mode.
	std::function<void(uint32_t peer_id, std::string const& text)> on_text;
	std::function<void(uint32_t peer_id, std::vector<uint8_t> const& data)> on_binary;
	std::function<void(std::string const& error)> on_error;
};

class ISyncTransport {
public:
	virtual ~ISyncTransport() = default;
	virtual bool Start(TransportCallbacks callbacks, std::string &err_out) = 0;
	virtual void Stop() = 0;
	/// target_peer_id == 0 means send to server (client mode) or broadcast to all peers (server mode).
	virtual void SendText(uint32_t target_peer_id, std::string text) = 0;
	virtual void SendBinary(uint32_t target_peer_id, std::vector<uint8_t> data) = 0;
	virtual void DisconnectPeer(uint32_t peer_id) = 0;
	virtual bool IsRunning() const = 0;
	virtual uint16_t BoundPort() const { return 0; }
};

/// Embedded Boost.Beast WebSocket server for Direct / LAN Host mode.
std::unique_ptr<ISyncTransport> CreateLanHostTransport(std::string bind_address, uint16_t port);

/// Plain ws:// client using Boost.Beast (Direct / LAN Join or non-TLS self-hosted relay).
std::unique_ptr<ISyncTransport> CreateDirectWsClientTransport(std::string host, uint16_t port, std::string path, std::string bearer_token = "");

/// TLS wss:// (or ws:// fallback) client for Public / Self-hosted Relay servers.
std::unique_ptr<ISyncTransport> CreateRelayClientTransport(std::string url, std::string bearer_token = "");

/// Lightweight HTTPS/HTTP POST/DELETE helper for creating/revoking single-use invites on a relay server.
bool RelayHttpJsonRequest(std::string const& method,
                          std::string const& url,
                          std::string const& bearer_token,
                          std::string const& json_body,
                          long &http_status,
                          std::string &response_body,
                          std::string &err_out);

/// Returns local non-loopback IPv4 addresses for displaying LAN share address to the host.
std::vector<std::string> GetLocalLanIPs();

struct DiscoveredLanRoom {
	std::string ip;
	uint16_t port = 36921;
	std::string room_name;
	std::string host_name;
	uint32_t peer_count = 1;
	uint32_t max_peers = 16;
	bool encrypted = true;
	int64_t last_seen_ms = 0;
};

/// UDP broadcast LAN room discovery (port 36922).
class LanDiscovery {
public:
	static constexpr uint16_t kDefaultDiscoveryPort = 36922;

	LanDiscovery();
	~LanDiscovery();

	/// Start broadcasting a hosted LAN room every 2 seconds.
	bool StartAnnouncing(uint16_t ws_port, std::string room_name, std::string host_name,
	                     std::function<uint32_t()> peer_count_fn, uint32_t max_peers, bool encrypted);
	/// Start listening for hosted LAN rooms on the local subnet.
	bool StartListening(std::function<void(DiscoveredLanRoom const&)> on_found);
	void Stop();

private:
	struct Impl;
	std::unique_ptr<Impl> impl;
};

} // namespace agi::collab
