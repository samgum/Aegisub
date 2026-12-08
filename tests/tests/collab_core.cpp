#include <main.h>

#include <libaegisub/collab/crypto.h>
#include <libaegisub/collab/permissions.h>
#include <libaegisub/collab/protocol.h>

#include <string>

using namespace agi::collab;

TEST(lagi_collab_crypto, sha256_known_vector) {
	EXPECT_EQ(Sha256Hex("abc"), "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
	EXPECT_EQ(Sha256Hex(""), "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
}

TEST(lagi_collab_crypto, aes256_gcm_roundtrip_and_tamper_detection) {
	Key256 key = GenerateRoomKey();
	std::string msg = "Dialogue: 0,0:00:01.00,0:00:05.00,Default,,0,0,0,,Hello 世界 こんにちは Привет";
	auto sealed = SealPayload(key, reinterpret_cast<const uint8_t *>(msg.data()), msg.size());
	ASSERT_GT(sealed.size(), msg.size() + 20);

	auto opened = OpenPayload(key, sealed.data(), sealed.size());
	ASSERT_TRUE(opened.has_value());
	EXPECT_EQ(std::string(opened->begin(), opened->end()), msg);

	// Flip one bit -> authentication must fail
	sealed.back() ^= 0x01;
	EXPECT_FALSE(OpenPayload(key, sealed.data(), sealed.size()).has_value());
}

TEST(lagi_collab_crypto, zero_knowledge_invite_key_wrap) {
	Key256 room_key = GenerateRoomKey();
	std::string wrapped = WrapRoomKeyForInvite("SGMY-7K9P-M4X2", "K7M9-P2X4", room_key);
	ASSERT_FALSE(wrapped.empty());

	auto unwrapped = UnwrapRoomKeyFromInvite("SGMY-7K9P-M4X2", "K7M9P2X4", wrapped);
	ASSERT_TRUE(unwrapped.has_value());
	EXPECT_EQ(*unwrapped, room_key);

	// Wrong invite code must fail decryption
	EXPECT_FALSE(UnwrapRoomKeyFromInvite("SGMY-WRONG-CODE", "K7M9-P2X4", wrapped).has_value());
}

TEST(lagi_collab_permissions, role_presets_and_enforcement) {
	RoomPolicy policy;
	policy.bulk_op_threshold = 50;

	// Timer can edit timestamps but NOT text
	uint32_t timer_mask = DefaultPermMaskForRole(Role::Timer);
	EXPECT_TRUE(CheckOpAllowed(Role::Timer, timer_mask, OpPermissionKind::EditTime, 1, policy).allowed);
	EXPECT_FALSE(CheckOpAllowed(Role::Timer, timer_mask, OpPermissionKind::EditText, 1, policy).allowed);

	// Translator can edit text, blocked on time & bulk > 50 lines
	uint32_t trans_mask = DefaultPermMaskForRole(Role::Translator);
	EXPECT_TRUE(CheckOpAllowed(Role::Translator, trans_mask, OpPermissionKind::EditText, 10, policy).allowed);
	EXPECT_FALSE(CheckOpAllowed(Role::Translator, trans_mask, OpPermissionKind::EditTime, 1, policy).allowed);
	EXPECT_FALSE(CheckOpAllowed(Role::Translator, trans_mask, OpPermissionKind::EditText, 60, policy).allowed);

	// Global freeze blocks Editor, allows Host & Co-Host
	policy.global_frozen = true;
	uint32_t editor_mask = DefaultPermMaskForRole(Role::Editor);
	EXPECT_FALSE(CheckOpAllowed(Role::Editor, editor_mask, OpPermissionKind::EditText, 1, policy).allowed);
	EXPECT_TRUE(CheckOpAllowed(Role::Host, PERM_ALL, OpPermissionKind::EditText, 1, policy).allowed);
	EXPECT_TRUE(CheckOpAllowed(Role::CoHost, DefaultPermMaskForRole(Role::CoHost), OpPermissionKind::EditText, 1, policy).allowed);

	// Line lock ownership
	EXPECT_FALSE(CanModifyLockedLine(3, Role::Editor, editor_mask, 2));
	EXPECT_TRUE(CanModifyLockedLine(2, Role::Editor, editor_mask, 2));
	EXPECT_TRUE(CanModifyLockedLine(1, Role::Host, PERM_ALL, 2));
}

TEST(lagi_collab_protocol, binary_frame_and_zlib_roundtrip) {
	BinaryHeader hdr;
	hdr.flags = kFlagBroadcast | kFlagEncryptedE2E;
	hdr.from_peer_id = 7;
	hdr.to_peer_id = 0;
	hdr.seq = 12345;

	std::string body(2000, 'A');
	auto comp = ZlibCompress(reinterpret_cast<const uint8_t *>(body.data()), body.size());
	ASSERT_LT(comp.size(), body.size());
	auto frame = EncodeBinaryFrame(hdr, comp.data(), comp.size());

	auto parsed = ParseBinaryHeader(frame.data(), frame.size());
	ASSERT_TRUE(parsed.has_value());
	EXPECT_EQ(parsed->from_peer_id, 7u);
	EXPECT_EQ(parsed->seq, 12345u);

	auto decomp = ZlibDecompress(frame.data() + kBinaryHeaderSize, frame.size() - kBinaryHeaderSize);
	ASSERT_TRUE(decomp.has_value());
	EXPECT_EQ(std::string(decomp->begin(), decomp->end()), body);
}

TEST(lagi_collab_protocol, parse_targets_and_global_unicode_nicknames) {
	Key256 k = GenerateRoomKey();
	std::string kb = Base64UrlEncode(k.data(), k.size());

	auto t1 = ParseSyncTarget("https://example.org/join/K7M9-P2X4#k=" + kb);
	EXPECT_EQ(t1.mode, ParsedSyncTarget::Mode::RelayJoin);
	EXPECT_EQ(t1.room_code, "K7M9-P2X4");
	EXPECT_EQ(t1.relay_url, "wss://example.org/ws");
	ASSERT_TRUE(t1.room_key.has_value());
	EXPECT_EQ(*t1.room_key, k);

	auto t2 = ParseSyncTarget("192.168.1.42:36921");
	EXPECT_EQ(t2.mode, ParsedSyncTarget::Mode::DirectWS);
	EXPECT_EQ(t2.host, "192.168.1.42");
	EXPECT_EQ(t2.port, 36921);

	auto t3 = ParseSyncTarget("SGMY-7K9P-M4X2", "wss://example.org/ws");
	EXPECT_EQ(t3.mode, ParsedSyncTarget::Mode::RelayInviteCode);
	EXPECT_EQ(t3.invite_code, "SGMY-7K9P-M4X2");

	// Global natural language nicknames MUST pass (Chinese, Japanese, Russian, Korean, English)
	EXPECT_TRUE(IsValidCollabNickname("Alex_01"));
	EXPECT_TRUE(IsValidCollabNickname("\xE6\x89\x93\xE8\xBD\xB4-\xE5\xB0\x8F\xE6\x9D\x8E")); // 打轴-小李
	EXPECT_TRUE(IsValidCollabNickname("\xE3\x81\x95\xE3\x81\x8F\xE3\x82\x89_\xE5\xAD\x97\xE5\xB9\x95")); // さくら_字幕
	EXPECT_TRUE(IsValidCollabNickname("\xD0\x9F\xD1\x80\xD0\xB8\xD0\xB2\xD0\xB5\xD1\x82_42")); // Привет_42
	EXPECT_TRUE(IsValidCollabNickname("\xED\x95\x9C\xEA\xB8\x80\xEC\x9E\x90\xEB\xA7\x89")); // 한글자막

	// Code-like / injection / overly long nicknames MUST be rejected
	EXPECT_FALSE(IsValidCollabNickname(""));
	EXPECT_FALSE(IsValidCollabNickname("<script>alert(1)</script>"));
	EXPECT_FALSE(IsValidCollabNickname("{\\pos(100,200)}hack"));
	EXPECT_FALSE(IsValidCollabNickname("admin'; DROP TABLE users;--"));
	EXPECT_FALSE(IsValidCollabNickname("foo() => bar"));
	EXPECT_FALSE(IsValidCollabNickname("123456789012345678901234567890123")); // 33 chars > 32
	EXPECT_FALSE(IsValidCollabNickname("bad  double  space"));
}
