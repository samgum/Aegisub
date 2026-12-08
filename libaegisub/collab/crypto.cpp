#include "libaegisub/collab/crypto.h"

#include <algorithm>
#include <cstring>
#include <stdexcept>

#ifdef _WIN32
#include <windows.h>
#include <bcrypt.h>
#elif defined(__APPLE__)
#include <stdlib.h>
#else
#include <fstream>
#include <sys/random.h>
#endif

namespace agi::collab {
namespace {

inline uint32_t rotr32(uint32_t x, unsigned n) {
	return (x >> n) | (x << (32 - n));
}

inline uint32_t load_be32(const uint8_t *p) {
	return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3]);
}

inline void store_be32(uint8_t *p, uint32_t v) {
	p[0] = uint8_t(v >> 24);
	p[1] = uint8_t(v >> 16);
	p[2] = uint8_t(v >> 8);
	p[3] = uint8_t(v);
}

inline void store_be64(uint8_t *p, uint64_t v) {
	for (int i = 7; i >= 0; --i) {
		p[i] = uint8_t(v & 0xFF);
		v >>= 8;
	}
}

// --- SHA-256 (FIPS 180-4) ---
constexpr uint32_t kSha256K[64] = {
	0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
	0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
	0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
	0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
	0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
	0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
	0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
	0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2
};

struct Sha256Ctx {
	uint32_t state[8] = {
		0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
		0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19
	};
	uint8_t buf[64]{};
	size_t buf_len = 0;
	uint64_t total_bits = 0;

	void compress(const uint8_t block[64]) {
		uint32_t w[64];
		for (int i = 0; i < 16; ++i)
			w[i] = load_be32(block + i * 4);
		for (int i = 16; i < 64; ++i) {
			uint32_t s0 = rotr32(w[i - 15], 7) ^ rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3);
			uint32_t s1 = rotr32(w[i - 2], 17) ^ rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10);
			w[i] = w[i - 16] + s0 + w[i - 7] + s1;
		}
		uint32_t a = state[0], b = state[1], c = state[2], d = state[3];
		uint32_t e = state[4], f = state[5], g = state[6], h = state[7];
		for (int i = 0; i < 64; ++i) {
			uint32_t S1 = rotr32(e, 6) ^ rotr32(e, 11) ^ rotr32(e, 25);
			uint32_t ch = (e & f) ^ ((~e) & g);
			uint32_t temp1 = h + S1 + ch + kSha256K[i] + w[i];
			uint32_t S0 = rotr32(a, 2) ^ rotr32(a, 13) ^ rotr32(a, 22);
			uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
			uint32_t temp2 = S0 + maj;
			h = g; g = f; f = e; e = d + temp1;
			d = c; c = b; b = a; a = temp1 + temp2;
		}
		state[0] += a; state[1] += b; state[2] += c; state[3] += d;
		state[4] += e; state[5] += f; state[6] += g; state[7] += h;
	}

	void update(const uint8_t *data, size_t len) {
		total_bits += uint64_t(len) * 8;
		while (len > 0) {
			size_t take = std::min(len, size_t(64) - buf_len);
			std::memcpy(buf + buf_len, data, take);
			buf_len += take;
			data += take;
			len -= take;
			if (buf_len == 64) {
				compress(buf);
				buf_len = 0;
			}
		}
	}

	std::array<uint8_t, 32> finish() {
		buf[buf_len++] = 0x80;
		if (buf_len > 56) {
			std::memset(buf + buf_len, 0, 64 - buf_len);
			compress(buf);
			buf_len = 0;
		}
		std::memset(buf + buf_len, 0, 56 - buf_len);
		store_be64(buf + 56, total_bits);
		compress(buf);
		std::array<uint8_t, 32> out{};
		for (int i = 0; i < 8; ++i)
			store_be32(out.data() + i * 4, state[i]);
		return out;
	}
};

// --- AES-256 (FIPS 197) + GHASH (NIST SP 800-38D) ---
constexpr uint8_t kSbox[256] = {
	0x63,0x7c,0x77,0x7b,0xf2,0x6b,0x6f,0xc5,0x30,0x01,0x67,0x2b,0xfe,0xd7,0xab,0x76,
	0xca,0x82,0xc9,0x7d,0xfa,0x59,0x47,0xf0,0xad,0xd4,0xa2,0xaf,0x9c,0xa4,0x72,0xc0,
	0xb7,0xfd,0x93,0x26,0x36,0x3f,0xf7,0xcc,0x34,0xa5,0xe5,0xf1,0x71,0xd8,0x31,0x15,
	0x04,0xc7,0x23,0xc3,0x18,0x96,0x05,0x9a,0x07,0x12,0x80,0xe2,0xeb,0x27,0xb2,0x75,
	0x09,0x83,0x2c,0x1a,0x1b,0x6e,0x5a,0xa0,0x52,0x3b,0xd6,0xb3,0x29,0xe3,0x2f,0x84,
	0x53,0xd1,0x00,0xed,0x20,0xfc,0xb1,0x5b,0x6a,0xcb,0xbe,0x39,0x4a,0x4c,0x58,0xcf,
	0xd0,0xef,0xaa,0xfb,0x43,0x4d,0x33,0x85,0x45,0xf9,0x02,0x7f,0x50,0x3c,0x9f,0xa8,
	0x51,0xa3,0x40,0x8f,0x92,0x9d,0x38,0xf5,0xbc,0xb6,0xda,0x21,0x10,0xff,0xf3,0xd2,
	0xcd,0x0c,0x13,0xec,0x5f,0x97,0x44,0x17,0xc4,0xa7,0x7e,0x3d,0x64,0x5d,0x19,0x73,
	0x60,0x81,0x4f,0xdc,0x22,0x2a,0x90,0x88,0x46,0xee,0xb8,0x14,0xde,0x5e,0x0b,0xdb,
	0xe0,0x32,0x3a,0x0a,0x49,0x06,0x24,0x5c,0xc2,0xd3,0xac,0x62,0x91,0x95,0xe4,0x79,
	0xe7,0xc8,0x37,0x6d,0x8d,0xd5,0x4e,0xa9,0x6c,0x56,0xf4,0xea,0x65,0x7a,0xae,0x08,
	0xba,0x78,0x25,0x2e,0x1c,0xa6,0xb4,0xc6,0xe8,0xdd,0x74,0x1f,0x4b,0xbd,0x8b,0x8a,
	0x70,0x3e,0xb5,0x66,0x48,0x03,0xf6,0x0e,0x61,0x35,0x57,0xb9,0x86,0xc1,0x1d,0x9e,
	0xe1,0xf8,0x98,0x11,0x69,0xd9,0x8e,0x94,0x9b,0x1e,0x87,0xe9,0xce,0x55,0x28,0xdf,
	0x8c,0xa1,0x89,0x0d,0xbf,0xe6,0x42,0x68,0x41,0x99,0x2d,0x0f,0xb0,0x54,0xbb,0x16
};

constexpr uint8_t kRcon[10] = {0x01,0x02,0x04,0x08,0x10,0x20,0x40,0x80,0x1b,0x36};

inline uint8_t xtime(uint8_t x) {
	return uint8_t((x << 1) ^ ((x & 0x80) ? 0x1b : 0x00));
}

struct Aes256 {
	uint8_t rk[240]{}; // 15 round keys * 16 bytes

	explicit Aes256(Key256 const& key) {
		std::memcpy(rk, key.data(), 32);
		size_t bytes = 32;
		int rcon_i = 0;
		uint8_t tmp[4];
		while (bytes < 240) {
			std::memcpy(tmp, rk + bytes - 4, 4);
			if (bytes % 32 == 0) {
				uint8_t t = tmp[0];
				tmp[0] = kSbox[tmp[1]] ^ kRcon[rcon_i++];
				tmp[1] = kSbox[tmp[2]];
				tmp[2] = kSbox[tmp[3]];
				tmp[3] = kSbox[t];
			} else if (bytes % 32 == 16) {
				for (int i = 0; i < 4; ++i)
					tmp[i] = kSbox[tmp[i]];
			}
			for (int i = 0; i < 4; ++i) {
				rk[bytes] = rk[bytes - 32] ^ tmp[i];
				++bytes;
			}
		}
	}

	void encrypt_block(const uint8_t in[16], uint8_t out[16]) const {
		uint8_t s[16];
		for (int i = 0; i < 16; ++i)
			s[i] = in[i] ^ rk[i];

		for (int round = 1; round <= 14; ++round) {
			for (int i = 0; i < 16; ++i)
				s[i] = kSbox[s[i]];

			// ShiftRows
			uint8_t t = s[1]; s[1] = s[5]; s[5] = s[9]; s[9] = s[13]; s[13] = t;
			std::swap(s[2], s[10]); std::swap(s[6], s[14]);
			t = s[15]; s[15] = s[11]; s[11] = s[7]; s[7] = s[3]; s[3] = t;

			if (round < 14) {
				// MixColumns
				for (int c = 0; c < 4; ++c) {
					uint8_t *col = s + c * 4;
					uint8_t a0 = col[0], a1 = col[1], a2 = col[2], a3 = col[3];
					uint8_t xr = a0 ^ a1 ^ a2 ^ a3;
					col[0] ^= xr ^ xtime(a0 ^ a1);
					col[1] ^= xr ^ xtime(a1 ^ a2);
					col[2] ^= xr ^ xtime(a2 ^ a3);
					col[3] ^= xr ^ xtime(a3 ^ a0);
				}
			}

			const uint8_t *rkey = rk + round * 16;
			for (int i = 0; i < 16; ++i)
				s[i] ^= rkey[i];
		}
		std::memcpy(out, s, 16);
	}
};

void gf_mul(const uint8_t X[16], const uint8_t Y[16], uint8_t out[16]) {
	uint8_t Z[16]{};
	uint8_t V[16];
	std::memcpy(V, Y, 16);
	for (int i = 0; i < 128; ++i) {
		if ((X[i >> 3] >> (7 - (i & 7))) & 1) {
			for (int j = 0; j < 16; ++j)
				Z[j] ^= V[j];
		}
		bool lsb = (V[15] & 1) != 0;
		for (int j = 15; j > 0; --j)
			V[j] = uint8_t((V[j] >> 1) | ((V[j - 1] & 1) << 7));
		V[0] >>= 1;
		if (lsb)
			V[0] ^= 0xe1;
	}
	std::memcpy(out, Z, 16);
}

void ghash_update(uint8_t tag[16], const uint8_t H[16], const uint8_t *data, size_t len) {
	while (len > 0) {
		size_t take = std::min(len, size_t(16));
		for (size_t i = 0; i < take; ++i)
			tag[i] ^= data[i];
		uint8_t next[16];
		gf_mul(tag, H, next);
		std::memcpy(tag, next, 16);
		data += take;
		len -= take;
	}
}

void inc32(uint8_t counter[16]) {
	uint32_t v = load_be32(counter + 12) + 1;
	store_be32(counter + 12, v);
}

std::string normalize_room_for_wrap(std::string_view room_code) {
	std::string out;
	out.reserve(room_code.size());
	for (char c : room_code) {
		if (c == '-' || c == ' ') continue;
		if (c >= 'a' && c <= 'z') c = char(c - 'a' + 'A');
		out.push_back(c);
	}
	return out;
}

} // namespace

std::vector<uint8_t> RandomBytes(size_t count) {
	std::vector<uint8_t> out(count);
	if (count == 0) return out;
#ifdef _WIN32
	if (BCryptGenRandom(nullptr, out.data(), static_cast<ULONG>(count), BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0)
		throw std::runtime_error("BCryptGenRandom failed");
#elif defined(__APPLE__)
	arc4random_buf(out.data(), count);
#else
	size_t done = 0;
	while (done < count) {
		ssize_t r = getrandom(out.data() + done, count - done, 0);
		if (r > 0) {
			done += static_cast<size_t>(r);
		} else {
			std::ifstream ur("/dev/urandom", std::ios::binary);
			ur.read(reinterpret_cast<char *>(out.data() + done), static_cast<std::streamsize>(count - done));
			if (!ur) throw std::runtime_error("urandom read failed");
			break;
		}
	}
#endif
	return out;
}

Key256 GenerateRoomKey() {
	auto r = RandomBytes(32);
	Key256 k{};
	std::memcpy(k.data(), r.data(), 32);
	return k;
}

std::array<uint8_t, 32> Sha256(const uint8_t *data, size_t len) {
	Sha256Ctx ctx;
	if (len > 0) ctx.update(data, len);
	return ctx.finish();
}

std::array<uint8_t, 32> Sha256(std::string_view data) {
	return Sha256(reinterpret_cast<const uint8_t *>(data.data()), data.size());
}

std::string ToHex(const uint8_t *data, size_t len) {
	static constexpr char kHex[] = "0123456789abcdef";
	std::string out;
	out.reserve(len * 2);
	for (size_t i = 0; i < len; ++i) {
		out.push_back(kHex[data[i] >> 4]);
		out.push_back(kHex[data[i] & 0x0F]);
	}
	return out;
}

std::string Sha256Hex(std::string_view data) {
	auto d = Sha256(data);
	return ToHex(d.data(), d.size());
}

std::array<uint8_t, 32> HmacSha256(const uint8_t *key, size_t key_len,
                                   const uint8_t *data, size_t data_len) {
	uint8_t kblock[64]{};
	if (key_len > 64) {
		auto kh = Sha256(key, key_len);
		std::memcpy(kblock, kh.data(), 32);
	} else if (key_len > 0) {
		std::memcpy(kblock, key, key_len);
	}

	uint8_t ipad[64], opad[64];
	for (int i = 0; i < 64; ++i) {
		ipad[i] = kblock[i] ^ 0x36;
		opad[i] = kblock[i] ^ 0x5c;
	}

	Sha256Ctx inner;
	inner.update(ipad, 64);
	if (data_len > 0) inner.update(data, data_len);
	auto inner_hash = inner.finish();

	Sha256Ctx outer;
	outer.update(opad, 64);
	outer.update(inner_hash.data(), 32);
	return outer.finish();
}

std::vector<uint8_t> HkdfSha256(const uint8_t *ikm, size_t ikm_len,
                                std::string_view salt,
                                std::string_view info,
                                size_t out_len) {
	uint8_t zero_salt[32]{};
	const uint8_t *salt_ptr = salt.empty() ? zero_salt : reinterpret_cast<const uint8_t *>(salt.data());
	size_t salt_len = salt.empty() ? 32 : salt.size();

	auto prk = HmacSha256(salt_ptr, salt_len, ikm, ikm_len);

	std::vector<uint8_t> okm;
	okm.reserve(out_len);
	std::array<uint8_t, 32> prev{};
	size_t prev_len = 0;
	uint8_t counter = 1;
	while (okm.size() < out_len) {
		std::vector<uint8_t> msg;
		msg.reserve(prev_len + info.size() + 1);
		if (prev_len > 0) msg.insert(msg.end(), prev.begin(), prev.end());
		msg.insert(msg.end(), reinterpret_cast<const uint8_t *>(info.data()),
		           reinterpret_cast<const uint8_t *>(info.data()) + info.size());
		msg.push_back(counter++);
		prev = HmacSha256(prk.data(), prk.size(), msg.data(), msg.size());
		prev_len = 32;
		size_t take = std::min(size_t(32), out_len - okm.size());
		okm.insert(okm.end(), prev.begin(), prev.begin() + take);
	}
	return okm;
}

std::vector<uint8_t> Aes256GcmEncrypt(Key256 const& key,
                                      Nonce96 const& nonce,
                                      const uint8_t *plaintext, size_t pt_len,
                                      const uint8_t *aad, size_t aad_len) {
	Aes256 aes(key);
	uint8_t zero[16]{};
	uint8_t H[16];
	aes.encrypt_block(zero, H);

	uint8_t j0[16]{};
	std::memcpy(j0, nonce.data(), 12);
	j0[15] = 1;

	uint8_t ctr[16];
	std::memcpy(ctr, j0, 16);

	std::vector<uint8_t> out(pt_len + 16);
	uint8_t stream[16];
	size_t offset = 0;
	while (offset < pt_len) {
		inc32(ctr);
		aes.encrypt_block(ctr, stream);
		size_t take = std::min(size_t(16), pt_len - offset);
		for (size_t i = 0; i < take; ++i)
			out[offset + i] = plaintext[offset + i] ^ stream[i];
		offset += take;
	}

	uint8_t ghash[16]{};
	if (aad && aad_len > 0)
		ghash_update(ghash, H, aad, aad_len);
	if (pt_len > 0)
		ghash_update(ghash, H, out.data(), pt_len);

	uint8_t len_block[16];
	store_be64(len_block, uint64_t(aad_len) * 8);
	store_be64(len_block + 8, uint64_t(pt_len) * 8);
	ghash_update(ghash, H, len_block, 16);

	uint8_t s_j0[16];
	aes.encrypt_block(j0, s_j0);
	for (int i = 0; i < 16; ++i)
		out[pt_len + i] = ghash[i] ^ s_j0[i];
	return out;
}

std::optional<std::vector<uint8_t>> Aes256GcmDecrypt(Key256 const& key,
                                                     Nonce96 const& nonce,
                                                     const uint8_t *ct_and_tag, size_t len,
                                                     const uint8_t *aad, size_t aad_len) {
	if (len < 16) return std::nullopt;
	size_t ct_len = len - 16;

	Aes256 aes(key);
	uint8_t zero[16]{};
	uint8_t H[16];
	aes.encrypt_block(zero, H);

	uint8_t j0[16]{};
	std::memcpy(j0, nonce.data(), 12);
	j0[15] = 1;

	uint8_t ghash[16]{};
	if (aad && aad_len > 0)
		ghash_update(ghash, H, aad, aad_len);
	if (ct_len > 0)
		ghash_update(ghash, H, ct_and_tag, ct_len);

	uint8_t len_block[16];
	store_be64(len_block, uint64_t(aad_len) * 8);
	store_be64(len_block + 8, uint64_t(ct_len) * 8);
	ghash_update(ghash, H, len_block, 16);

	uint8_t s_j0[16];
	aes.encrypt_block(j0, s_j0);
	uint8_t diff = 0;
	for (int i = 0; i < 16; ++i)
		diff |= uint8_t((ghash[i] ^ s_j0[i]) ^ ct_and_tag[ct_len + i]);
	if (diff != 0) return std::nullopt;

	std::vector<uint8_t> pt(ct_len);
	uint8_t ctr[16];
	std::memcpy(ctr, j0, 16);
	uint8_t stream[16];
	size_t offset = 0;
	while (offset < ct_len) {
		inc32(ctr);
		aes.encrypt_block(ctr, stream);
		size_t take = std::min(size_t(16), ct_len - offset);
		for (size_t i = 0; i < take; ++i)
			pt[offset + i] = ct_and_tag[offset + i] ^ stream[i];
		offset += take;
	}
	return pt;
}

std::vector<uint8_t> SealPayload(Key256 const& key,
                                 const uint8_t *plaintext, size_t len,
                                 const uint8_t *aad, size_t aad_len) {
	auto r = RandomBytes(12);
	Nonce96 nonce{};
	std::memcpy(nonce.data(), r.data(), 12);
	auto ct = Aes256GcmEncrypt(key, nonce, plaintext, len, aad, aad_len);
	std::vector<uint8_t> out;
	out.reserve(12 + ct.size());
	out.insert(out.end(), nonce.begin(), nonce.end());
	out.insert(out.end(), ct.begin(), ct.end());
	return out;
}

std::optional<std::vector<uint8_t>> OpenPayload(Key256 const& key,
                                                const uint8_t *sealed, size_t len,
                                                const uint8_t *aad, size_t aad_len) {
	if (len < 28) return std::nullopt;
	Nonce96 nonce{};
	std::memcpy(nonce.data(), sealed, 12);
	return Aes256GcmDecrypt(key, nonce, sealed + 12, len - 12, aad, aad_len);
}

std::string Base64UrlEncode(const uint8_t *data, size_t len) {
	static constexpr char kTab[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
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
	} else if (i + 2 == len) {
		uint32_t v = (uint32_t(data[i]) << 16) | (uint32_t(data[i + 1]) << 8);
		out.push_back(kTab[(v >> 18) & 63]);
		out.push_back(kTab[(v >> 12) & 63]);
		out.push_back(kTab[(v >> 6) & 63]);
	}
	return out;
}

std::optional<std::vector<uint8_t>> Base64UrlDecode(std::string_view encoded) {
	auto val = [](char c) -> int {
		if (c >= 'A' && c <= 'Z') return c - 'A';
		if (c >= 'a' && c <= 'z') return c - 'a' + 26;
		if (c >= '0' && c <= '9') return c - '0' + 52;
		if (c == '-' || c == '+') return 62;
		if (c == '_' || c == '/') return 63;
		return -1;
	};
	std::vector<uint8_t> out;
	out.reserve((encoded.size() * 3) / 4);
	uint32_t acc = 0;
	int bits = 0;
	for (char c : encoded) {
		if (c == '=' || c == '\r' || c == '\n' || c == ' ') continue;
		int v = val(c);
		if (v < 0) return std::nullopt;
		acc = (acc << 6) | uint32_t(v);
		bits += 6;
		if (bits >= 8) {
			bits -= 8;
			out.push_back(uint8_t((acc >> bits) & 0xFF));
		}
	}
	return out;
}

std::string InviteCodeIndexHash(std::string_view invite_code) {
	std::string s = "idx:";
	s.append(invite_code);
	return Sha256Hex(s);
}

std::string WrapRoomKeyForInvite(std::string_view invite_code,
                                 std::string_view room_code,
                                 Key256 const& room_key) {
	std::string salt = "sgmy-invite-wrap:" + normalize_room_for_wrap(room_code);
	auto wk = HkdfSha256(reinterpret_cast<const uint8_t *>(invite_code.data()), invite_code.size(),
	                     salt, "aegisub-sync-v1", 32);
	Key256 wrap_key{};
	std::memcpy(wrap_key.data(), wk.data(), 32);
	auto sealed = SealPayload(wrap_key, room_key.data(), room_key.size());
	return Base64UrlEncode(sealed.data(), sealed.size());
}

std::optional<Key256> UnwrapRoomKeyFromInvite(std::string_view invite_code,
                                              std::string_view room_code,
                                              std::string_view wrapped_b64u) {
	auto raw = Base64UrlDecode(wrapped_b64u);
	if (!raw) return std::nullopt;
	std::string salt = "sgmy-invite-wrap:" + normalize_room_for_wrap(room_code);
	auto wk = HkdfSha256(reinterpret_cast<const uint8_t *>(invite_code.data()), invite_code.size(),
	                     salt, "aegisub-sync-v1", 32);
	Key256 wrap_key{};
	std::memcpy(wrap_key.data(), wk.data(), 32);
	auto plain = OpenPayload(wrap_key, raw->data(), raw->size());
	if (!plain || plain->size() != 32) return std::nullopt;
	Key256 rk{};
	std::memcpy(rk.data(), plain->data(), 32);
	return rk;
}

} // namespace agi::collab
