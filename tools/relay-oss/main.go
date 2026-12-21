// Minimal open-source reference Relay Protocol v1 server for community self-hosting.
// Zero-knowledge: forwards opaque E2EE binary frames without inspecting ASS content.
package main

import (
	"crypto/rand"
	"crypto/subtle"
	"encoding/binary"
	"encoding/hex"
	"encoding/json"
	"flag"
	"log"
	"math/big"
	"net/http"
	"strings"
	"sync"
	"time"

	"github.com/gorilla/websocket"
)

const (
	magicByte       = 0xA5
	headerSize      = 16
	alphabet        = "23456789ABCDEFGHJKMNPQRSTUVWXYZ"
	maxMessageBytes = 16 * 1024 * 1024 // 16 MB, matches client kMaxMessageBytes
	maxRooms        = 256
	maxPeersPerRoom = 64
	readIdleTimeout = 90 * time.Second
)

type ctrlMsg struct {
	Type        string   `json:"t"`
	RoomCode    string   `json:"room_code,omitempty"`
	AccessToken string   `json:"access_token,omitempty"`
	HostSecret  string   `json:"host_secret,omitempty"`
	PeerID      uint32   `json:"peer_id,omitempty"`
	TargetPeer  uint32   `json:"target_peer_id,omitempty"`
	HostPeerID  uint32   `json:"host_peer_id,omitempty"`
	Peers       []uint32 `json:"peers,omitempty"`
	Code        string   `json:"code,omitempty"`
	Message     string   `json:"message,omitempty"`
}

type peer struct {
	conn   *websocket.Conn
	mu     sync.Mutex
	id     uint32
	isHost bool
	room   *room
}

func (p *peer) sendJSON(m ctrlMsg) {
	p.mu.Lock()
	defer p.mu.Unlock()
	_ = p.conn.SetWriteDeadline(time.Now().Add(10 * time.Second))
	_ = p.conn.WriteJSON(m)
}

func (p *peer) sendBin(b []byte) {
	p.mu.Lock()
	defer p.mu.Unlock()
	_ = p.conn.SetWriteDeadline(time.Now().Add(10 * time.Second))
	_ = p.conn.WriteMessage(websocket.BinaryMessage, b)
}

type room struct {
	mu         sync.Mutex
	code       string
	hostSecret string
	hostID     uint32
	nextPeerID uint32
	peers      map[uint32]*peer
}

var (
	roomsMu     sync.RWMutex
	rooms       = map[string]*room{}
	createToken string
	upgrader    = websocket.Upgrader{CheckOrigin: func(*http.Request) bool { return true }}
)

func genCode() string {
	b := make([]byte, 8)
	for i := range b {
		n, _ := rand.Int(rand.Reader, big.NewInt(int64(len(alphabet))))
		b[i] = alphabet[n.Int64()]
	}
	return string(b[:4]) + "-" + string(b[4:])
}

func genSecret() string {
	b := make([]byte, 24)
	_, _ = rand.Read(b)
	return hex.EncodeToString(b)
}

func norm(s string) string {
	return strings.ReplaceAll(strings.ToUpper(strings.TrimSpace(s)), "-", "")
}

func snapshotPeers(rm *room, excludeID uint32) []*peer {
	out := make([]*peer, 0, len(rm.peers))
	for pid, o := range rm.peers {
		if excludeID != 0 && pid == excludeID {
			continue
		}
		out = append(out, o)
	}
	return out
}

func handleWS(w http.ResponseWriter, r *http.Request) {
	conn, err := upgrader.Upgrade(w, r, nil)
	if err != nil {
		return
	}
	conn.SetReadLimit(maxMessageBytes)
	_ = conn.SetReadDeadline(time.Now().Add(readIdleTimeout))
	conn.SetPongHandler(func(string) error {
		_ = conn.SetReadDeadline(time.Now().Add(readIdleTimeout))
		return nil
	})
	p := &peer{conn: conn}
	defer func() {
		if p.room != nil {
			rm := p.room
			rm.mu.Lock()
			delete(rm.peers, p.id)
			if rm.hostID == p.id {
				rm.hostID = 0
			}
			empty := len(rm.peers) == 0
			others := snapshotPeers(rm, 0)
			rm.mu.Unlock()

			// Send outside rm.mu so one slow/stalled peer never blocks the room.
			for _, o := range others {
				o.sendJSON(ctrlMsg{Type: "peer_left", PeerID: p.id})
			}
			if empty {
				roomsMu.Lock()
				delete(rooms, norm(rm.code))
				roomsMu.Unlock()
			}
		}
		_ = conn.Close()
	}()

	for {
		mt, data, err := conn.ReadMessage()
		if err != nil {
			return
		}
		_ = conn.SetReadDeadline(time.Now().Add(readIdleTimeout))
		if mt == websocket.TextMessage {
			var m ctrlMsg
			if json.Unmarshal(data, &m) != nil {
				continue
			}
			switch m.Type {
			case "ping":
				p.sendJSON(ctrlMsg{Type: "pong"})
			case "create_room":
				if createToken != "" && subtle.ConstantTimeCompare([]byte(m.AccessToken), []byte(createToken)) != 1 {
					p.sendJSON(ctrlMsg{Type: "error", Code: "AUTH_REQUIRED", Message: "Access token required"})
					continue
				}
				roomsMu.Lock()
				if len(rooms) >= maxRooms {
					roomsMu.Unlock()
					p.sendJSON(ctrlMsg{Type: "error", Code: "SERVER_FULL", Message: "Room limit reached"})
					continue
				}
				code := genCode()
				secret := genSecret()
				rm := &room{code: code, hostSecret: secret, hostID: 1, nextPeerID: 2, peers: map[uint32]*peer{1: p}}
				rooms[norm(code)] = rm
				roomsMu.Unlock()
				p.id, p.isHost, p.room = 1, true, rm
				p.sendJSON(ctrlMsg{Type: "room_created", RoomCode: code, HostSecret: secret, PeerID: 1, HostPeerID: 1})
			case "reconnect_host":
				roomsMu.RLock()
				rm := rooms[norm(m.RoomCode)]
				roomsMu.RUnlock()
				if rm == nil {
					p.sendJSON(ctrlMsg{Type: "error", Code: "ROOM_NOT_FOUND", Message: "Room not found"})
					continue
				}
				if subtle.ConstantTimeCompare([]byte(m.HostSecret), []byte(rm.hostSecret)) != 1 {
					p.sendJSON(ctrlMsg{Type: "error", Code: "AUTH_FAILED", Message: "Invalid host secret"})
					continue
				}
				rm.mu.Lock()
				rm.hostID = 1
				rm.peers[1] = p
				p.id, p.isHost, p.room = 1, true, rm
				ids := make([]uint32, 0, len(rm.peers))
				for k := range rm.peers {
					ids = append(ids, k)
				}
				others := snapshotPeers(rm, 1)
				rm.mu.Unlock()
				p.sendJSON(ctrlMsg{Type: "host_attached", RoomCode: rm.code, PeerID: 1, HostPeerID: 1, Peers: ids})
				for _, o := range others {
					o.sendJSON(ctrlMsg{Type: "peer_joined", PeerID: 1})
				}
			case "transfer_host":
				if p.room == nil || !p.isHost {
					continue
				}
				rm := p.room
				targetID := m.TargetPeer
				if targetID == 0 {
					targetID = m.PeerID
				}
				rm.mu.Lock()
				target := rm.peers[targetID]
				if target == nil {
					rm.mu.Unlock()
					continue
				}
				p.isHost = false
				target.isHost = true
				rm.hostID = targetID
				all := snapshotPeers(rm, 0)
				rm.mu.Unlock()
				for _, o := range all {
					o.sendJSON(ctrlMsg{Type: "host_transferred", HostPeerID: targetID})
				}
			case "join_room":
				roomsMu.RLock()
				rm := rooms[norm(m.RoomCode)]
				roomsMu.RUnlock()
				if rm == nil {
					p.sendJSON(ctrlMsg{Type: "error", Code: "ROOM_NOT_FOUND", Message: "Room not found"})
					continue
				}
				rm.mu.Lock()
				if len(rm.peers) >= maxPeersPerRoom {
					rm.mu.Unlock()
					p.sendJSON(ctrlMsg{Type: "error", Code: "ROOM_FULL", Message: "Room peer limit reached"})
					continue
				}
				pid := rm.nextPeerID
				rm.nextPeerID++
				rm.peers[pid] = p
				p.id, p.room = pid, rm
				ids := make([]uint32, 0, len(rm.peers))
				for k := range rm.peers {
					ids = append(ids, k)
				}
				others := snapshotPeers(rm, pid)
				hostID := rm.hostID
				code := rm.code
				rm.mu.Unlock()
				for _, o := range others {
					o.sendJSON(ctrlMsg{Type: "peer_joined", PeerID: pid})
				}
				p.sendJSON(ctrlMsg{Type: "room_joined", RoomCode: code, PeerID: pid, HostPeerID: hostID, Peers: ids})
			}
		} else if mt == websocket.BinaryMessage && p.room != nil && len(data) >= headerSize && data[0] == magicByte {
			out := append([]byte(nil), data...)
			binary.BigEndian.PutUint32(out[2:6], p.id) // Anti-spoofing stamp
			toID := binary.BigEndian.Uint32(out[6:10])
			excludeSelf := (out[1] & 0x02) != 0

			rm := p.room
			rm.mu.Lock()
			var targets []*peer
			if toID != 0 {
				if t := rm.peers[toID]; t != nil {
					targets = []*peer{t}
				}
			} else {
				exclude := uint32(0)
				if excludeSelf {
					exclude = p.id
				}
				targets = snapshotPeers(rm, exclude)
			}
			rm.mu.Unlock()

			// Forward outside rm.mu so one slow connection cannot stall the entire room.
			for _, t := range targets {
				t.sendBin(out)
			}
		}
	}
}

func main() {
	listen := flag.String("listen", "0.0.0.0:8765", "Listen address")
	flag.StringVar(&createToken, "token", "", "Optional room creation access token")
	flag.Parse()

	http.HandleFunc("/healthz", func(w http.ResponseWriter, _ *http.Request) {
		w.Header().Set("Content-Type", "application/json")
		_, _ = w.Write([]byte(`{"ok":true,"protocol":1}`))
	})
	http.HandleFunc("/ws", handleWS)
	log.Printf("aegisub-relay-oss listening on %s", *listen)
	log.Fatal(http.ListenAndServe(*listen, nil))
}
