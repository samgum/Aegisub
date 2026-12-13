#!/usr/bin/env python3
"""Source-tree regression checks for:
- LRC & TTML export, bilingual LRC fix, Apple Music TTML metadata, OS file associations, edit-box drag/drop, LRC/TTML editor
- Shared AI model compatibility client + AI Subtitle Translation tool
- Embedded Local Control Bridge + native C++ aegisub-cli & MCP stdio server
"""
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


def test_lrc_ttml_upgrades_and_associations():
    lrc_cpp = (ROOT / "src" / "subtitle_format_lrc.cpp").read_text(encoding="utf-8")
    ttml_cpp = (ROOT / "src" / "subtitle_format_ttml.cpp").read_text(encoding="utf-8")
    iss = (ROOT / "packages" / "win_installer" / "fragment_associations.iss").read_text(encoding="utf-8")
    rc = (ROOT / "src" / "res" / "strings.rc").read_text(encoding="utf-8")
    desktop = (ROOT / "packages" / "desktop" / "aegisub.desktop.in.in").read_text(encoding="utf-8")
    edit_ctrl = (ROOT / "src" / "subs_edit_ctrl.cpp").read_text(encoding="utf-8")
    editor_dlg = (ROOT / "src" / "dialog_lrc_ttml_editor.cpp").read_text(encoding="utf-8")

    # LRC write + bilingual same-timestamp fix + metadata + colon centiseconds
    assert "LrcSubtitleFormat::GetWriteWildcards()" in lrc_cpp
    assert "LrcSubtitleFormat::WriteFile(" in lrc_cpp
    assert "next_distinct" in lrc_cpp
    assert "LRC Artist" in lrc_cpp
    assert "second_colon" in lrc_cpp

    # TTML write + Apple Music agents/songPart/translations/transliterations
    assert "TTMLSubtitleFormat::GetWriteWildcards()" in ttml_cpp
    assert "TTMLSubtitleFormat::WriteFile(" in ttml_cpp
    assert "agent_names" in ttml_cpp
    assert "aux_by_key" in ttml_cpp
    assert "songPart" in ttml_cpp

    # OS associations: Windows ISS + string table + Linux desktop
    for ext in [".lrc", ".ttml", ".dfxp"]:
        assert f'ValueName: "{ext}"' in iss
    assert "Aegisub.LRC.1" in iss
    assert "Aegisub.TTML.1" in iss
    assert "10111" in rc and "10112" in rc
    assert "text/x-lrc" in desktop and "application/ttml+xml" in desktop

    # Full-window drag & drop over edit box
    assert "EditBoxDropTarget" in edit_ctrl
    assert "wxDF_FILENAME" in edit_ctrl

    # Integrated LRC / TTML Editor dialog
    assert "ShowLrcTtmlEditorDialog" in editor_dlg
    assert "is_genius_section_marker_line" in editor_dlg


def test_ai_model_compat_and_translator():
    ai_h = (ROOT / "src" / "ai_client.h").read_text(encoding="utf-8")
    ai_cpp = (ROOT / "src" / "ai_client.cpp").read_text(encoding="utf-8")
    tr_cpp = (ROOT / "src" / "dialog_ai_translate.cpp").read_text(encoding="utf-8")
    an_cpp = (ROOT / "src" / "dialog_ai_analysis.cpp").read_text(encoding="utf-8")
    cfg = (ROOT / "src" / "libresrc" / "default_config.json").read_text(encoding="utf-8")

    assert "FetchModels(" in ai_h and "TestConnection(" in ai_h and "ChatCompletion(" in ai_h
    assert "IsLocalEndpoint(" in ai_cpp
    assert "max_completion_tokens" in ai_cpp
    assert "StripThinkBlocks" in ai_cpp
    assert "CURLOPT_SSL_SESSIONID_CACHE" in ai_cpp
    assert "enable_thinking" in ai_cpp
    assert "Ollama (Local)" in ai_cpp
    assert "deepseek-flash" in ai_cpp
    assert "deepseek-v4-pro" in ai_cpp
    assert "gemini-4-neon" in ai_cpp
    assert "gpt-transcribe" in ai_cpp
    assert "gpt-6.3-astra" in ai_cpp
    assert "grok-4.7" in ai_cpp
    assert "qwen3.8-max" in ai_cpp
    assert "gemini-2.5-flash" not in cfg
    assert "gemini-4-argon" not in cfg
    assert "deepseek-chat" not in cfg

    assert "ShowAITranslateDialog" in tr_cpp
    assert "parse_translation_batch" in tr_cpp
    assert "AI translate subtitles" in tr_cpp
    assert "Fetch Models" in an_cpp


def test_control_bridge_and_native_cli_mcp():
    bridge_h = (ROOT / "src" / "control_bridge.h").read_text(encoding="utf-8")
    bridge_cpp = (ROOT / "src" / "control_bridge.cpp").read_text(encoding="utf-8")
    cli_cpp = (ROOT / "src" / "cli_main.cpp").read_text(encoding="utf-8")
    root_meson = (ROOT / "meson.build").read_text(encoding="utf-8")
    menu = (ROOT / "src" / "libresrc" / "default_menu.json").read_text(encoding="utf-8")
    tool_cmd = (ROOT / "src" / "command" / "tool.cpp").read_text(encoding="utf-8")

    # Loopback-only binding + bearer token + discovery file
    assert "127.0.0.1" in bridge_cpp
    assert "Authorization" not in bridge_h  # implementation detail stays in cpp
    assert "Bearer " in bridge_cpp
    assert "control_bridge.json" in bridge_cpp
    for ep in [
        "/health",
        "/api/status",
        "/api/lines/list",
        "/api/lines/batch_edit",
        "/api/video/capture",
        "/api/qa/check",
        "/api/ai/translate",
    ]:
        assert ep in bridge_cpp

    # Native C++ CLI + MCP stdio JSON-RPC server
    assert "executable('aegisub-cli'" in root_meson
    assert "win_subsystem: 'console'" in root_meson
    assert "run_mcp_server" in cli_cpp
    assert '"protocolVersion"' in cli_cpp
    assert '"tools/list"' in cli_cpp
    assert '"tools/call"' in cli_cpp
    assert "aegisub_ai_translate" in cli_cpp
    assert "aegisub_convert_file" in cli_cpp

    # Menu & commands registered
    for cmd_name in [
        "tool/ai/translate",
        "tool/ai/review",
        "tool/ai/timing",
        "tool/lyrics/lrc_ttml_editor",
        "tool/control_bridge",
    ]:
        assert cmd_name in menu
        assert cmd_name in tool_cmd


def test_ai_timing_review_and_lrc_workbench():
    chunk_h = (ROOT / "src" / "audio_chunker.h").read_text(encoding="utf-8")
    chunk_cpp = (ROOT / "src" / "audio_chunker.cpp").read_text(encoding="utf-8")
    timing_cpp = (ROOT / "src" / "dialog_ai_timing.cpp").read_text(encoding="utf-8")
    review_cpp = (ROOT / "src" / "dialog_ai_review.cpp").read_text(encoding="utf-8")
    tr_cpp = (ROOT / "src" / "dialog_ai_translate.cpp").read_text(encoding="utf-8")
    ai_cpp = (ROOT / "src" / "ai_client.cpp").read_text(encoding="utf-8")
    lrc_wb = (ROOT / "src" / "dialog_lrc_ttml_editor.cpp").read_text(encoding="utf-8")
    cfg = (ROOT / "src" / "libresrc" / "default_config.json").read_text(encoding="utf-8")

    # Long-movie silence-aware audio chunker
    assert "PlanSilenceAwareChunks" in chunk_h and "ExtractMono16kWav" in chunk_h
    assert "find_quietest_split_ms" in chunk_cpp
    assert "BuildWavFromMonoPcm" in chunk_cpp

    # AI Audio engines & stale model migration
    assert "TranscribeAudioWhisper(" in ai_cpp
    assert "ChatCompletionWithAudio(" in ai_cpp
    assert "RunLocalForcedAligner(" in ai_cpp
    assert "SanitizeModelId(" in ai_cpp

    # AI Auto-Timing & Forced Alignment dialog (incl. partial-range timing)
    assert "ShowAITimingDialog" in timing_cpp
    assert "align_script_to_whisper_words" in timing_cpp
    assert "PlanSilenceAwareChunks" in timing_cpp
    assert "Replace ONLY lines inside this time range" in timing_cpp
    assert '"AI Timing"' in cfg

    # AI Review dialog & upgraded AI Translate placeholder guard
    assert "ShowAIReviewDialog" in review_cpp
    assert "protect_ass_tags" in review_cpp
    assert "build_protected_line" in tr_cpp
    assert "SanitizeModelId" in tr_cpp

    # Upgraded LRC/TTML Workbench utilities
    for sym in ["scan_lrc_timing_issues", "repair_lrc_syntax", "transform_lrc_times", "apply_translation_to_lrc", "split_bilingual_lrc", "convert_case_protecting_lrc"]:
        assert sym in lrc_wb


def main():
    tests = [
        test_lrc_ttml_upgrades_and_associations,
        test_ai_model_compat_and_translator,
        test_control_bridge_and_native_cli_mcp,
        test_ai_timing_review_and_lrc_workbench,
    ]
    for fn in tests:
        fn()
    print(f"{len(tests)} AI translator, LRC/TTML upgrade, and CLI/MCP tests passed")


if __name__ == "__main__":
    main()
