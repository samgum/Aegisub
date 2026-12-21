#!/usr/bin/env python3
"""Verify 100% zh_CN.po localization coverage, zero duplicate msgids, and FromDIP HiDPI usage."""
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
ZH_PO = ROOT / "po" / "zh_CN.po"

TARGET_DIALOGS = [
    ROOT / "src" / "dialog_lrc_ttml_editor.cpp",
    ROOT / "src" / "dialog_ai_translate.cpp",
    ROOT / "src" / "dialog_ai_review.cpp",
    ROOT / "src" / "dialog_ai_timing.cpp",
    ROOT / "src" / "dialog_ai_analysis.cpp",
    ROOT / "src" / "control_bridge.cpp",
]

EXTRA_DYNAMIC_KEYS = [
    "Auto-detect",
    "Chinese",
    "Simplified Chinese",
    "Traditional Chinese",
    "English",
    "Japanese",
    "Korean",
    "French",
    "German",
    "Spanish",
    "Russian",
]


def parse_po_msgids(po_path: Path):
    text = po_path.read_text(encoding="utf-8")
    seen = {}
    duplicates = []
    # Parse msgid + msgstr pairs block by block
    blocks = re.split(r"\r?\n\r?\n+", text)
    for block in blocks:
        lines = [ln for ln in block.splitlines() if not ln.lstrip().startswith("#")]
        if not lines:
            continue
        joined = "\n".join(lines)
        m_id = re.search(r'^msgid\s+((?:"(?:[^"\\]|\\.)*"\s*\n?)+)', joined, re.M)
        if not m_id:
            continue
        m_str = re.search(r'^msgstr\s+((?:"(?:[^"\\]|\\.)*"\s*\n?)+)', joined, re.M)
        m_ctxt = re.search(r'^msgctxt\s+((?:"(?:[^"\\]|\\.)*"\s*\n?)+)', joined, re.M)
        mid = "".join(re.findall(r'"((?:[^"\\]|\\.)*)"', m_id.group(1)))
        mstr = "".join(re.findall(r'"((?:[^"\\]|\\.)*)"', m_str.group(1))) if m_str else ""
        ctxt = "".join(re.findall(r'"((?:[^"\\]|\\.)*)"', m_ctxt.group(1))) if m_ctxt else ""
        key = (ctxt, mid)
        if mid and key in seen:
            duplicates.append(mid)
        seen[key] = mstr
    return seen, duplicates


def extract_dialog_strings():
    strings = []
    patterns = [
        re.compile(r'(?<![A-Za-z0-9_])_\("((?:[^"\\]|\\.)*)"\)'),
        re.compile(r'fmt_tl\("((?:[^"\\]|\\.)*)"'),
    ]
    for path in TARGET_DIALOGS:
        src = path.read_text(encoding="utf-8")
        for pat in patterns:
            for m in pat.finditer(src):
                s = m.group(1)
                if s and s not in strings:
                    strings.append(s)

    tool_cpp = (ROOT / "src" / "command" / "tool.cpp").read_text(encoding="utf-8")
    start = tool_cpp.find("tool_ai_analysis_settings")
    end = tool_cpp.find("tool_text_furigana")
    if start != -1 and end != -1:
        for m in re.finditer(r'STR_(?:MENU|DISP|HELP)\("((?:[^"\\]|\\.)*)"\)', tool_cpp[start:end]):
            s = m.group(1)
            if s and s not in strings:
                strings.append(s)

    for s in EXTRA_DYNAMIC_KEYS:
        if s not in strings:
            strings.append(s)
    return strings


def test_hidpi_fromdip_usage():
    for path in TARGET_DIALOGS:
        src = path.read_text(encoding="utf-8")
        assert "FromDIP(" in src, f"{path.name} must use FromDIP(...) for HiDPI layout scaling"


def test_zh_cn_completeness():
    entries, duplicates = parse_po_msgids(ZH_PO)
    assert not duplicates, f"Duplicate msgids in po/zh_CN.po: {duplicates[:10]}"

    required = extract_dialog_strings()
    missing = [s for s in required if ("", s) not in entries or not entries[("", s)].strip()]
    if missing:
        print(f"Missing or empty zh_CN translations ({len(missing)}/{len(required)}):")
        for s in missing:
            print(f"  MISSING: {s!r}")
        raise AssertionError(f"{len(missing)} strings missing zh_CN translation")

    # Verify printf/agi::format specifier parity on all required entries
    spec_re = re.compile(r'%(?:\.\d+)?(?:zu|[sdufx])')
    for s in required:
        tr = entries[("", s)]
        src_specs = spec_re.findall(s)
        tr_specs = spec_re.findall(tr)
        assert src_specs == tr_specs, f"Format specifier mismatch for {s!r}: {src_specs} vs {tr_specs} in {tr!r}"


    # Verify Menu bar context entries introduced by upstream v3.5.1
    for menu_label in ("&Tools", "&Collaboration", "Window"):
        assert ("Menu bar", menu_label) in entries and entries[("Menu bar", menu_label)].strip(), (
            f"Missing msgctxt 'Menu bar' zh_CN translation for {menu_label!r}"
        )

    # Verify bundled MoonScript preserves legacy literal fallback for non-expression #{...} patterns (e.g. a-mo.TrimHandler)
    moon_src = (ROOT / "automation" / "include" / "moonscript.lua").read_text(encoding="utf-8")
    assert "(inner - interp) ^ 1" in moon_src, "moonscript.lua must keep legacy (inner - interp) fallback for Aegisub-Motion/TrimHandler"


def main():
    test_hidpi_fromdip_usage()
    test_zh_cn_completeness()
    print(f"i18n & HiDPI completeness OK ({len(extract_dialog_strings())} strings verified in po/zh_CN.po)")


if __name__ == "__main__":
    main()
