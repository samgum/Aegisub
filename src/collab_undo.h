#pragma once

#include "collab_state.h"

#include <deque>
#include <optional>
#include <wx/string.h>

namespace agi::collab {

struct CollabUndoEntry {
	wxString description;
	std::vector<SyncOp> inverse_ops;
	std::vector<SyncOp> forward_ops;
};

/// Per-user inverse-operation Undo/Redo stack used while a collaboration session is active.
/// Pressing Ctrl+Z only reverts the local user's own operations without touching teammates' edits.
class CollabUndoStack {
	std::deque<CollabUndoEntry> undo_stack;
	std::deque<CollabUndoEntry> redo_stack;
	size_t max_depth = 100;

public:
	void Clear() {
		undo_stack.clear();
		redo_stack.clear();
	}

	void SetMaxDepth(size_t depth) {
		max_depth = depth < 2 ? 2 : depth;
		while (undo_stack.size() > max_depth)
			undo_stack.pop_front();
	}

	void Push(wxString desc, std::vector<SyncOp> inverse_ops, std::vector<SyncOp> forward_ops) {
		if (forward_ops.empty()) return;
		redo_stack.clear();
		undo_stack.push_back({std::move(desc), std::move(inverse_ops), std::move(forward_ops)});
		while (undo_stack.size() > max_depth)
			undo_stack.pop_front();
	}

	bool CanUndo() const { return !undo_stack.empty(); }
	bool CanRedo() const { return !redo_stack.empty(); }

	wxString GetUndoDescription() const {
		return undo_stack.empty() ? wxString() : undo_stack.back().description;
	}
	wxString GetRedoDescription() const {
		return redo_stack.empty() ? wxString() : redo_stack.back().description;
	}

	std::optional<CollabUndoEntry> PopUndo() {
		if (undo_stack.empty()) return std::nullopt;
		auto e = std::move(undo_stack.back());
		undo_stack.pop_back();
		redo_stack.push_back(e);
		return e;
	}

	std::optional<CollabUndoEntry> PopRedo() {
		if (redo_stack.empty()) return std::nullopt;
		auto e = std::move(redo_stack.back());
		redo_stack.pop_back();
		undo_stack.push_back(e);
		return e;
	}
};

} // namespace agi::collab
