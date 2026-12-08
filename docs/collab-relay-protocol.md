# Aegisub Real-time Collaboration — Relay Protocol v1

This document defines the open, zero-knowledge relay protocol implemented by Aegisub's built-in collaboration module so that any community or fansub team can self-host a compatible relay server (see `tools/relay-oss/` for a minimal reference implementation).

## 1. Transport & Framing

- Endpoint: `wss://<host>/ws` (or `ws://<host>:<port>/ws` on trusted LANs)
- Optional Bearer token header: `Authorization: Bearer <token>` (for private/token-gated relays)
- Two WebSocket frame types are used:
  1. **Text JSON frames**: room creation, joining, single-use invite redemption, host failover, and error signaling.
  2. **Binary frames**: opaque end-to-end encrypted (AES-256-GCM) subtitle sync payloads prefixed with a 16-byte big-endian routing header.

### 16-Byte Binary Header Layout

| Offset | Size | Field | Description |
|--------|------|-------|-------------|
| 0 | 1B | `magic` | Must be `0xA5` |
| 1 | 1B | `flags` | Bit 0: Broadcast (`0x01`), Bit 1: ExcludeSelf (`0x02`), Bit 2: E2EE (`0x04`), Bit 3: Zlib (`0x08`) |
| 2 | 4B | `from_peer_id` | Authoritative sender peer ID (overwritten by relay to prevent spoofing) |
| 6 | 4B | `to_peer_id` | Target peer ID (`0` = broadcast to room) |
| 10 | 4B | `seq` | Monotonic per-sender sequence number |
| 14 | 2B | `reserved` | `0` |
| 16.. | N | `payload` | Optional AES-256-GCM (`nonce12 \|\| ciphertext \|\| tag16`) over optional zlib JSON |

## 2. Control Messages (Text JSON)

- `create_room` → `room_created` (`room_code`, `host_secret`, `peer_id`, `host_peer_id`)
- `join_room` (`room_code`, `nickname`, optional `join_pass`) → `room_joined` + `peer_joined`
- `redeem_invite` (`invite_code_hash = SHA256("idx:" + code)`, `nickname`) → `room_joined` (returns `wrapped_room_key`, `assigned_role`, `assigned_perm_mask`, `reconnect_token`)
- `reconnect_host` (`room_code`, `host_secret`) → `host_attached`
- `kick_peer`, `transfer_host`, `claim_host`, `update_room_policy`, `ping` / `pong`

## 3. Zero-Knowledge Single-Use Invite Key Wrap

When the Host issues a single-use invite code `C` for room `R` with 256-bit E2EE room key `K`:
1. `code_hash = hex(SHA256("idx:" || C))`
2. `wrap_key = HKDF-SHA256(ikm=C, salt="sgmy-invite-wrap:" || normalize(R), info="aegisub-sync-v1", len=32)`
3. `wrapped_room_key = base64url(nonce12 || AES-256-GCM(wrap_key, nonce12, K))`

Only `code_hash` and `wrapped_room_key` are sent to the relay server; the relay never sees `C` or `K`.

## 4. Custom URL Scheme (`aegisub-sync://`)

- Join via share link: `aegisub-sync://v1/join?relay=<wss>&room=<code >&nick=<nick>#k=<base64url-key>`
- Join via invite code: `aegisub-sync://v1/invite?relay=<wss>#code=<code>`
- Attach as Host: `aegisub-sync://v1/host?relay=<wss>&room=<code>&secret=<host_secret>#k=<base64url-key>`
