// Minimal open-source reference Relay Protocol v1 server for community self-hosting.
// Zero-knowledge: forwards opaque E2EE binary frames without inspecting ASS content.
package main

import (
	"crypto/rand"
	"encoding/binary"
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
	magicByte  = 0xA5
	headerSize = 16
	alphabet   = "23456789ABCDEFGHJKMNPQRSTUVWXYZ"
)

type ctrlMsg struct {
	Type        string   `json:"t"`
	RoomCode    string   `json:"room_code,omitempty"`
	AccessToken string   `json:"access_token,omitempty"`
	HostSecret  string   `json:"host_secret,omitempty"`
	PeerID      uint32   `json:"peer_id,omitempty"`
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

func norm(s string) string {
	return strings.ReplaceAll(strings.ToUpper(strings.TrimSpace(s)), "-", "")
}

func handleWS(w http.ResponseWriter, r *http.Request) {
	conn, err := upgrader.Upgrade(w, r, nil)
	if err != nil {
		return
	}
	conn.SetReadLimit(4 * 1024 * 1024)
	p := &peer{conn: conn}
	defer func() {
		if p.room != nil {
			p.room.mu.Lock()
			delete(p.room.peers, p.id)
			empty := len(p.room.peers) == 0
			for _, o := range p.room.peers {
				o.sendJSON(ctrlMsg{Type: "peer_left", PeerID: p.id})
			}
			p.room.mu.Unlock()
			if empty {
				roomsMu.Lock()
				delete(rooms, norm(p.room.code))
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
		if mt == websocket.TextMessage {
			var m ctrlMsg
			if json.Unmarshal(data, &m) != nil {
				continue
			}
			switch m.Type {
			case "ping":
				p.sendJSON(ctrlMsg{Type: "pong"})
			case "create_room":
				if createToken != "" && m.AccessToken != createToken {
					p.sendJSON(ctrlMsg{Type: "error", Code: "AUTH_REQUIRED", Message: "Access token required"})
					continue
				}
				code := genCode()
				rm := &room{code: code, hostID: 1, nextPeerID: 2, peers: map[uint32]*peer{1: p}}
				roomsMu.Lock()
				rooms[norm(code)] = rm
				roomsMu.Unlock()
				p.id, p.isHost, p.room = 1, true, rm
				p.sendJSON(ctrlMsg{Type: "room_created", RoomCode: code, PeerID: 1, HostPeerID: 1})
			case "join_room":
				roomsMu.RLock()
				rm := rooms[norm(m.RoomCode)]
				roomsMu.RUnlock()
				if rm == nil {
					p.sendJSON(ctrlMsg{Type: "error", Code: "ROOM_NOT_FOUND", Message: "Room not found"})
					continue
				}
				rm.mu.Lock()
				pid := rm.nextPeerID
				rm.nextPeerID++
				rm.peers[pid] = p
				p.id, p.room = pid, rm
				ids := make([]uint32, 0, len(rm.peers))
				for k := range rm.peers {
					ids = append(ids, k)
				}
				for k, o := range rm.peers {
					if k != pid {
						o.sendJSON(ctrlMsg{Type: "peer_joined", PeerID: pid})
					}
				}
				rm.mu.Unlock()
				p.sendJSON(ctrlMsg{Type: "room_joined", RoomCode: rm.code, PeerID: pid, HostPeerID: rm.hostID, Peers: ids})
			}
		} else if mt == websocket.BinaryMessage && p.room != nil && len(data) >= headerSize && data[0] == magicByte {
			out := append([]byte(nil), data...)
			binary.BigEndian.PutUint32(out[2:6], p.id) // Anti-spoofing stamp
			toID := binary.BigEndian.Uint32(out[6:10])
			excludeSelf := (out[1] & 0x02) != 0
			p.room.mu.Lock()
			if toID != 0 {
				if t := p.room.peers[toID]; t != nil {
					t.sendBin(out)
				}
			} else {
				for pid, o := range p.room.peers {
					if excludeSelf && pid == p.id {
						continue
					}
					o.sendBin(out)
				}
			}
			p.room.mu.Unlock()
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
