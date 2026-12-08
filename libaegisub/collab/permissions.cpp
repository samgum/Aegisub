#include "libaegisub/collab/permissions.h"

#include <algorithm>
#include <cctype>

namespace agi::collab {

uint32_t DefaultPermMaskForRole(Role role) {
	switch (role) {
	case Role::Host:
		return PERM_ALL;
	case Role::CoHost:
		return PERM_EDIT_TEXT | PERM_EDIT_TIME | PERM_EDIT_META | PERM_ADD_DEL_LINES |
		       PERM_REORDER_LINES | PERM_EDIT_STYLES | PERM_EDIT_SCRIPTINFO |
		       PERM_BULK_OPS | PERM_LOCK_LINES | PERM_MANAGE_MEMBERS;
	case Role::Editor:
		return PERM_EDIT_TEXT | PERM_EDIT_TIME | PERM_EDIT_META | PERM_ADD_DEL_LINES |
		       PERM_REORDER_LINES | PERM_EDIT_STYLES | PERM_BULK_OPS | PERM_LOCK_LINES;
	case Role::Timer:
		return PERM_EDIT_TIME | PERM_EDIT_META | PERM_ADD_DEL_LINES |
		       PERM_REORDER_LINES | PERM_BULK_OPS | PERM_LOCK_LINES;
	case Role::Translator:
		return PERM_EDIT_TEXT | PERM_EDIT_META | PERM_LOCK_LINES;
	case Role::Typesetter:
		return PERM_EDIT_TEXT | PERM_EDIT_TIME | PERM_EDIT_META | PERM_ADD_DEL_LINES |
		       PERM_EDIT_STYLES | PERM_EDIT_SCRIPTINFO | PERM_BULK_OPS | PERM_LOCK_LINES;
	case Role::Viewer:
	default:
		return PERM_NONE;
	}
}

std::string RoleToString(Role role) {
	switch (role) {
	case Role::Host:       return "host";
	case Role::CoHost:     return "cohost";
	case Role::Editor:     return "editor";
	case Role::Timer:      return "timer";
	case Role::Translator: return "translator";
	case Role::Typesetter: return "typesetter";
	case Role::Viewer:     return "viewer";
	}
	return "viewer";
}

Role RoleFromString(std::string_view s) {
	std::string low(s);
	std::transform(low.begin(), low.end(), low.begin(),
	               [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
	if (low == "host") return Role::Host;
	if (low == "cohost" || low == "admin") return Role::CoHost;
	if (low == "editor") return Role::Editor;
	if (low == "timer") return Role::Timer;
	if (low == "translator" || low == "proofreader") return Role::Translator;
	if (low == "typesetter") return Role::Typesetter;
	return Role::Viewer;
}

PermissionCheckResult CheckOpAllowed(Role role,
                                     uint32_t perm_mask,
                                     OpPermissionKind kind,
                                     size_t affected_lines,
                                     RoomPolicy const& policy) {
	if (role == Role::Host)
		return {true, {}};

	if (policy.global_frozen && (perm_mask & PERM_MANAGE_MEMBERS) == 0)
		return {false, "Room is currently frozen by host"};

	uint32_t required = PERM_NONE;
	const char *label = "operation";
	switch (kind) {
	case OpPermissionKind::EditText:       required = PERM_EDIT_TEXT; label = "editing subtitle text"; break;
	case OpPermissionKind::EditTime:       required = PERM_EDIT_TIME; label = "editing timestamps"; break;
	case OpPermissionKind::EditMeta:       required = PERM_EDIT_META; label = "editing line metadata"; break;
	case OpPermissionKind::AddDelLines:    required = PERM_ADD_DEL_LINES; label = "adding or deleting lines"; break;
	case OpPermissionKind::ReorderLines:   required = PERM_REORDER_LINES; label = "reordering lines"; break;
	case OpPermissionKind::EditStyles:     required = PERM_EDIT_STYLES; label = "editing styles"; break;
	case OpPermissionKind::EditScriptInfo: required = PERM_EDIT_SCRIPTINFO; label = "editing script info"; break;
	case OpPermissionKind::ReplaceDoc:     required = PERM_REPLACE_DOC; label = "replacing the document"; break;
	}

	if ((perm_mask & required) == 0)
		return {false, std::string("No permission for ") + label};

	if (policy.bulk_op_threshold > 0 && affected_lines > policy.bulk_op_threshold &&
	    (perm_mask & PERM_BULK_OPS) == 0) {
		return {false, "Bulk edit exceeds your line limit (" + std::to_string(policy.bulk_op_threshold) + " lines)"};
	}

	return {true, {}};
}

bool CanModifyLockedLine(uint32_t actor_peer_id,
                         Role actor_role,
                         uint32_t actor_perm_mask,
                         uint32_t lock_owner_peer_id) {
	if (lock_owner_peer_id == 0) return true;
	if (actor_peer_id == lock_owner_peer_id) return true;
	if (actor_role == Role::Host || actor_role == Role::CoHost) return true;
	return (actor_perm_mask & PERM_MANAGE_MEMBERS) != 0;
}

} // namespace agi::collab
