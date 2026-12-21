#!/usr/bin/env python3
"""Source regression checks for built-in real-time collaboration & open/private boundary."""

import pathlib
import sys

ROOT = pathlib.Path(__file__).resolve().parents[1]


def assert_contains(rel_path: str, needle: str):
    text = (ROOT / rel_path).read_text(encoding="utf-8")
    if needle not in text:
        raise AssertionError(f"{rel_path} is missing expected content: {needle!r}")


def assert_not_contains(rel_path: str, forbidden: str):
    text = (ROOT / rel_path).read_text(encoding="utf-8")
    if forbidden in text:
        raise AssertionError(f"{rel_path} must NOT contain private server detail: {forbidden!r}")


def main() -> int:
    # Core collab modules & build wiring
    assert_contains("meson_options.txt", "collab_default_relay")
    assert_contains("meson.build", "COLLAB_DEFAULT_RELAY_URL")
    assert_contains("libaegisub/meson.build", "collab/crypto.cpp")
    assert_contains("src/meson.build", "collab_controller.cpp")
    assert_contains("src/meson.build", "collab_engine.cpp")
    assert_contains("tests/meson.build", "collab-sync-tests")
    assert_contains("tests/tests/collab_sync_behavior.cpp", "disjoint_field_concurrent_edit_auto_merges_losslessly")
    assert_contains("tests/tests/collab_sync_behavior.cpp", "same_field_concurrent_edit_detects_conflict_without_silent_overwrite")
    assert_contains("tests/tests/collab_sync_behavior.cpp", "host_epoch_fencing_blocks_split_brain_old_host")
    assert_contains("src/collab_controller.cpp", "ResolveProposalWith3WayMerge")
    assert_contains("src/collab_controller.cpp", "AcceptAuthorityMessage")
    assert_contains("src/ass_dialogue.h", "uint64_t SyncUid = 0;")
    assert_contains("src/command/command.cpp", "init_collab();")

    # Cross-platform URL scheme registration
    assert_contains("packages/desktop/aegisub.desktop.in.in", "x-scheme-handler/aegisub-sync;")
    assert_contains("packages/osx_bundle/Contents/Info.plist", "<string>aegisub-sync</string>")
    assert_contains("packages/win_installer/fragment_associations.iss", r"SOFTWARE\Classes\aegisub-sync")

    # Strict open-source vs private boundary: no private domain hardcoded in open-source defaults
    assert_contains("meson_options.txt", "option('collab_default_relay', type: 'string', value: ''")
    assert_contains("src/libresrc/default_config.json", '"Relay URL" : ""')

    # Nickname global Unicode validation & edit history & local copy
    assert_contains("libaegisub/collab/protocol.cpp", "IsValidCollabNickname")
    assert_contains("src/collab_controller.cpp", "SaveLocalCopy")
    assert_contains("src/collab_controller.cpp", "EditHistoryForPeer")

    # Reliability, auto-reconnect, presence throttling, snapshot sync & image sharing
    assert_contains("src/collab_controller.cpp", "ScheduleReconnect")
    assert_contains("src/collab_controller.cpp", "SchedulePresenceBroadcast")
    assert_contains("src/collab_controller.cpp", "BroadcastFullSnapshot")
    assert_contains("src/collab_controller.cpp", "RequestResyncFromHost")
    assert_contains("src/collab_controller.cpp", "SendChatImage")
    assert_contains("libaegisub/collab/transport_wss.cpp", "CURLOPT_SSL_SESSIONID_CACHE, 0L")
    assert_contains("libaegisub/collab/transport_wss.cpp", "CURLOPT_CONNECTTIMEOUT, 604800L")
    assert_contains("src/libresrc/default_menu_platform.json", '"main/collaboration"')
    assert_contains("src/libresrc/osx/default_menu.json", '"main/collaboration"')
    assert_not_contains("src/collab_controller.cpp", "sgmy.org")
    assert_not_contains("src/dialog_collab_panel.cpp", "sgmy.org")

    print("collab_sync source regression checks passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
