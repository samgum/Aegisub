#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace agi::collab {

enum PermBit : uint32_t {
	PERM_NONE           = 0,
	PERM_EDIT_TEXT      = 1u << 0,
	PERM_EDIT_TIME      = 1u << 1,
	PERM_EDIT_META      = 1u << 2,
	PERM_ADD_DEL_LINES  = 1u << 3,
	PERM_REORDER_LINES  = 1u << 4,
	PERM_EDIT_STYLES    = 1u << 5,
	PERM_EDIT_SCRIPTINFO= 1u << 6,
	PERM_BULK_OPS       = 1u << 7,
	PERM_LOCK_LINES     = 1u << 8,
	PERM_MANAGE_MEMBERS = 1u << 9,
	PERM_REPLACE_DOC    = 1u << 10,
	PERM_ALL            = 0x7FFu
};

enum class Role {
	Host,
	CoHost,
	Editor,
	Timer,
	Translator,
	Typesetter,
	Viewer
};

enum class OpPermissionKind {
	EditText,
	EditTime,
	EditMeta,
	AddDelLines,
	ReorderLines,
	EditStyles,
	EditScriptInfo,
	ReplaceDoc
};

uint32_t DefaultPermMaskForRole(Role role);
std::string RoleToString(Role role);
Role RoleFromString(std::string_view s);

struct RoomPolicy {
	bool global_frozen = false;
	bool link_enabled = true;
	bool approval_required = false;
	Role default_join_role = Role::Editor;
	uint32_t bulk_op_threshold = 50;
};

struct PermissionCheckResult {
	bool allowed = false;
	std::string reason;
};

/// Evaluates whether an operation by a member with (role, perm_mask) is allowed under policy.
PermissionCheckResult CheckOpAllowed(Role role,
                                     uint32_t perm_mask,
                                     OpPermissionKind kind,
                                     size_t affected_lines,
                                     RoomPolicy const& policy);

/// Checks whether actor may modify a line locked by lock_owner_peer_id (0 = unlocked).
bool CanModifyLockedLine(uint32_t actor_peer_id,
                         Role actor_role,
                         uint32_t actor_perm_mask,
                         uint32_t lock_owner_peer_id);

} // namespace agi::collab
