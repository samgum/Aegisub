#pragma once

#include <libaegisub/cajun/elements.h>

#include <array>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

class AssDialogue;
class AssFile;
struct AssDialogueBase;

namespace agi::collab {

enum FieldMask : uint32_t {
	FIELD_NONE      = 0,
	FIELD_COMMENT   = 1u << 0,
	FIELD_LAYER     = 1u << 1,
	FIELD_MARGIN    = 1u << 2,
	FIELD_START     = 1u << 3,
	FIELD_END       = 1u << 4,
	FIELD_STYLE     = 1u << 5,
	FIELD_ACTOR     = 1u << 6,
	FIELD_EFFECT    = 1u << 7,
	FIELD_TEXT      = 1u << 8,
	FIELD_EXTRADATA = 1u << 9,
	FIELD_ALL       = 0x3FFu
};

struct DialogueSnapshot {
	uint64_t uid = 0;
	bool comment = false;
	int layer = 0;
	std::array<int, 3> margin = {{0, 0, 0}};
	int start_ms = 0;
	int end_ms = 5000;
	std::string style = "Default";
	std::string actor;
	std::string effect;
	std::string text;
	std::vector<uint32_t> extradata_ids;

	bool operator==(DialogueSnapshot const&) const = default;
};

struct ExtradataSnapshot {
	uint32_t id = 0;
	std::string key;
	std::string value;
	bool operator==(ExtradataSnapshot const&) const = default;
};

struct SyncShadowState {
	std::vector<std::pair<std::string, std::string>> info;
	std::vector<std::string> styles_raw; // AssStyle::GetEntryData()
	std::vector<uint64_t> line_order;
	std::unordered_map<uint64_t, DialogueSnapshot> lines;
	std::vector<ExtradataSnapshot> extradata;
	uint32_t next_extradata_id = 0;
};

enum class SyncOpKind {
	LineInsert,
	LineDelete,
	LinePatch,
	LineOrder,
	StylesReplace,
	InfoReplace,
	ExtradataReplace
};

struct SyncOp {
	SyncOpKind kind = SyncOpKind::LinePatch;
	uint64_t uid = 0;
	uint64_t after_uid = 0; // 0 = insert at beginning
	uint32_t field_mask = 0;
	DialogueSnapshot line;
	std::vector<uint64_t> order;
	std::vector<std::string> styles_raw;
	std::vector<std::pair<std::string, std::string>> info;
	std::vector<ExtradataSnapshot> extradata;
	uint32_t next_extradata_id = 0;
};

/// Assigns stable non-zero SyncUids to any lines currently lacking one.
void EnsureSyncUids(AssFile &ass, uint32_t local_peer_id, uint64_t &local_seq);

DialogueSnapshot SnapshotFromDialogue(AssDialogue const& d);
SyncShadowState CaptureShadow(AssFile const& ass);

/// Computes minimal ops turning `shadow` into `current` (fast-path when single_line != nullptr).
std::vector<SyncOp> DiffAssFile(SyncShadowState const& shadow,
                                AssFile const& current,
                                int commit_type,
                                const AssDialogue *single_line);

/// Computes inverse ops (for local per-user Undo) given pre-op shadow and forward ops.
std::vector<SyncOp> ComputeInverseOps(SyncShadowState const& before_shadow,
                                      std::vector<SyncOp> const& forward_ops);

/// Applies ops to `ass` and updates `shadow`, returning the combined AssFile::CommitType mask.
/// If `keep_alive` is non-null, removed AssDialogue/AssStyle nodes are spliced into it so callers
/// can keep old pointers alive until after AssFile::Commit and SelectionController updates.
int ApplyOpsToAssFile(AssFile &ass,
                      SyncShadowState &shadow,
                      std::vector<SyncOp> const& ops,
                      AssFile *keep_alive = nullptr);

/// Replaces `ass` completely from a full SyncShadowState snapshot.
/// If `keep_alive` is non-null, old Events/Styles are swapped into it to prevent use-after-free.
void ApplyFullSnapshotToAssFile(AssFile &ass,
                                SyncShadowState &shadow,
                                SyncShadowState const& incoming,
                                AssFile *keep_alive = nullptr);

/// Computes deterministic SHA-256 hex digest of the document for integrity checks.
std::string ComputeDocumentHash(SyncShadowState const& shadow);

// JSON serialization (cajun)
json::Array SerializeOps(std::vector<SyncOp> const& ops);
std::vector<SyncOp> DeserializeOps(json::Array const& arr);
json::Object SerializeShadow(SyncShadowState const& shadow);
SyncShadowState DeserializeShadow(json::Object const& obj);

} // namespace agi::collab
