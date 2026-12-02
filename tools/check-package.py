#!/usr/bin/env python3
"""Offline checks for standalone paths and the reviewed dependency pair."""
import ast
import re
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
ZMK = "4de313367288aad5aeaa1243890e40dc813f7008"
ZEPHYR = "10ba6d0cb38bc3d258775d27982f707599320085"


def check():
    manifest = (ROOT / "west.yml").read_text()
    kconfig = (ROOT / "Kconfig").read_text()
    docs = (ROOT / "docs/supported-zmk-revisions.md").read_text()
    for name, revision in (("zmk", ZMK), ("zephyr", ZEPHYR)):
        match = re.search(rf"^    - name: {name}\n(?:(?:      |        |          ).*\n)*?      revision: ([0-9a-f]+)$", manifest, re.M)
        assert match and match.group(1) == revision, f"incorrect {name} manifest revision"
        assert revision in kconfig and revision in docs, f"missing {name} revision"
        helper = (ROOT / f"tools/apply-adv360-{name}-patches.sh").read_text()
        guard = revision[:7 if name == "zmk" else 10]
        assert f'"{guard}"' in helper, f"incorrect {name} patch guard"
    for markdown in ROOT.rglob("*.md"):
        for target in re.findall(r"\]\(([^)]+)\)", markdown.read_text()):
            target = target.split("#", 1)[0]
            if target and "://" not in target and not target.startswith("mailto:"):
                assert (markdown.parent / target).exists(), f"{markdown}: missing {target}"
    for source in (ROOT / "tools").rglob("*.py"):
        ast.parse(source.read_text(), filename=str(source))
    for path in ("zephyr/module.yml", "CMakeLists.txt", "LICENSE", "THIRD_PARTY_NOTICES.md", "LICENSES/ZMK-MIT.txt", "LICENSES/Zephyr-Apache-2.0.txt", "VERSION", "flake.nix", "flake.lock", ".github/workflows/standalone.yml", "examples/consuming-config/left.conf", "examples/consuming-config/right.conf"):
        assert (ROOT / path).is_file(), f"missing {path}"
    print("standalone package: checks passed")


if __name__ == "__main__":
    check()
