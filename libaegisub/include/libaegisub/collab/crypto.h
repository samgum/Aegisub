#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace agi::collab {

using Key256 = std::array<uint8_t, 32>;
using Nonce96 = std::array<uint8_t, 12>;

std::vector<uint8_t> RandomBytes(size_t count);
Key256 GenerateRoomKey();

std::array<uint8_t, 32> Sha256(const uint8_t *data, size_t len);
std::array<uint8_t, 32> Sha256(std::string_view data);
std::string Sha256Hex(std::string_view data);
std::string ToHex(const uint8_t *data, size_t len);

std::array<uint8_t, 32> HmacSha256(const uint8_t *key, size_t key_len,
                                   const uint8_t *data, size_t data_len);

std::vector<uint8_t> HkdfSha256(const uint8_t *ikm, size_t ikm_len,
                                std::string_view salt,
                                std::string_view info,
                                size_t out_len);

/// AES-256-GCM encryption: returns ciphertext || 16-byte authentication tag.
std::vector<uint8_t> Aes256GcmEncrypt(Key256 const& key,
                                      Nonce96 const& nonce,
                                      const uint8_t *plaintext, size_t pt_len,
                                      const uint8_t *aad = nullptr, size_t aad_len = 0);

/// AES-256-GCM decryption: expects ciphertext || 16-byte tag; returns std::nullopt on auth failure.
std::optional<std::vector<uint8_t>> Aes256GcmDecrypt(Key256 const& key,
                                                     Nonce96 const& nonce,
                                                     const uint8_t *ct_and_tag, size_t len,
                                                     const uint8_t *aad = nullptr, size_t aad_len = 0);

/// Encrypts payload with a fresh random 12-byte nonce, returning nonce || ciphertext || tag.
std::vector<uint8_t> SealPayload(Key256 const& key,
                                 const uint8_t *plaintext, size_t len,
                                 const uint8_t *aad = nullptr, size_t aad_len = 0);

/// Decrypts nonce || ciphertext || tag produced by SealPayload.
std::optional<std::vector<uint8_t>> OpenPayload(Key256 const& key,
                                                const uint8_t *sealed, size_t len,
                                                const uint8_t *aad = nullptr, size_t aad_len = 0);

std::string Base64UrlEncode(const uint8_t *data, size_t len);
std::optional<std::vector<uint8_t>> Base64UrlDecode(std::string_view encoded);

/// Computes the server-side zero-knowledge lookup index hash SHA256("idx:" + code).
std::string InviteCodeIndexHash(std::string_view invite_code);

/// Wraps a 32-byte room key using HKDF-SHA256(invite_code, "sgmy-invite-wrap:" + normalized_room, "aegisub-sync-v1").
/// Interoperable with the web dashboard WebCrypto wrapRoomKey() implementation.
std::string WrapRoomKeyForInvite(std::string_view invite_code,
                                 std::string_view room_code,
                                 Key256 const& room_key);

/// Unwraps a 32-byte room key from base64url(nonce12 || ct32 || tag16).
std::optional<Key256> UnwrapRoomKeyFromInvite(std::string_view invite_code,
                                              std::string_view room_code,
                                              std::string_view wrapped_b64u);

} // namespace agi::collab
