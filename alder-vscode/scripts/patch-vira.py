#!/usr/bin/env python3
"""Add the Alder file icon to the locally installed Vira icon themes.

Vira has no setting for custom file icons, so this edits its installed files.
A Vira update replaces them: rerun this, then reload VS Code. Safe to run twice.
"""
import json
import os
import shutil
import sys
from pathlib import Path

ICON = Path(__file__).resolve().parent.parent / "icons" / "alder-dark.svg"
EXTENSIONS = Path.home() / ".vscode" / "extensions"


def patch(theme: Path) -> bool:
    data = json.loads(theme.read_text(encoding="utf-8"))
    before = json.dumps(data)
    data["iconDefinitions"]["_file_alder"] = {"iconPath": "../icons/files/alder.svg"}
    data.setdefault("fileExtensions", {})["adr"] = "_file_alder"
    data.setdefault("languageIds", {})["alder"] = "_file_alder"
    if json.dumps(data) == before:
        return False
    backup = theme.with_name(theme.name + ".bak")
    if not backup.exists():
        shutil.copy2(theme, backup)
    tmp = theme.with_name(theme.name + ".tmp")
    tmp.write_text(json.dumps(data, separators=(",", ":"), ensure_ascii=False), encoding="utf-8")
    os.replace(tmp, theme)
    return True


def main() -> int:
    installs = sorted(EXTENSIONS.glob("vira.vsc-vira-theme-*"))
    if not installs:
        print(f"Vira is not installed in {EXTENSIONS}", file=sys.stderr)
        return 1
    for install in installs:
        themes = sorted((install / "build" / "themes").glob("Vira-Icons-*.json"))
        if not themes:
            print(f"{install.name}: no icon themes found, layout may have changed", file=sys.stderr)
            return 1
        shutil.copyfile(ICON, install / "build" / "icons" / "files" / "alder.svg")
        changed = sum(patch(theme) for theme in themes)
        print(f"{install.name}: patched {changed} of {len(themes)} icon themes")
    return 0


if __name__ == "__main__":
    sys.exit(main())
