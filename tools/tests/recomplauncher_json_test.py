"""recomplauncher.json agrees with the runtime and the kit.

A frontend reads it, nothing here does: a wrong save folder or settings key
would only show as saves that aren't backed up, or a switch that does nothing.
"""
import json
import pathlib
import re
import sys

root = pathlib.Path(__file__).resolve().parents[2]
manifest = json.loads((root / "recomplauncher.json").read_text(encoding="utf-8"))
games_sh = (root / "tools/player-kit/games.sh").read_text(encoding="utf-8")
settings = (root / "recomp/runtime/platform/settings.cpp").read_text(encoding="utf-8")
failed = []


def check(ok, what):
    if not ok:
        failed.append(what)


game = re.search(r"^game=(\S+)", games_sh, re.M)[1]
title = re.search(r'FULL_TITLE="([^"]+)"', games_sh)[1]
check(manifest["name"] == title, f"the name isn't the kit's ({title})")
inputs = {i["id"]: i for i in manifest["inputs"] if i["role"] == "game"}
check(list(inputs) == ["game"], f"asks for {sorted(inputs)}, not for the game")
formats = inputs["game"]["formats"] if inputs else []
check(any(f["type"] == "folder" for f in formats), "the game's folder can't be chosen")
check(any(f["type"] == "file" and f.get("extensions") == ["exe"] for f in formats), "Pirates!.exe can't be chosen")
check(any("{input:game}" in a for a in manifest["prepare"]["args"]), "the game isn't passed to the setup")
check(manifest.get("saves") == ["{data}/documents"], "the saves aren't the game's documents")
text = json.dumps(manifest)
check(f"{game}.ini" in text, "the settings file isn't the game's")
for entry in manifest.get("config", []):
    for section, key in re.findall(r'"(\w+)/(\w+)"', json.dumps(entry)):
        check(re.search(rf'\b{key}\b', settings) is not None, f"no setting is called {key} in [{section}]")
for line in failed:
    print("recomplauncher.json:", line)
sys.exit(1 if failed else 0)
