"""Checks the Sim-QVFR mod's mod.json, settings.json and layout.json (when it has one) against the SDK's schemas and the rules the
launcher applies on top of them (Sim-QVFR SDK AGENTS.md, "Your settings" and "Your game's tabs"), without packages:
a JSON Schema check of the keywords those schemas use, failing on any keyword it doesn't know.

mod.json's importIni is checked against settings.json and the standalone proxy: each target a setting the launcher
can import into, each source a qvfr.ini key the proxy reads (src/proxy/ini_config.cpp), and the default qvfr.ini
(src/proxy/default_ini.inc) bringing nothing but the settings' own defaults.

mod.json's release keys are checked against the repository: updates matching the mod's zip of tools/package.ps1 and no
other zip of the release, from the source's repository; the issue form in .github/ISSUE_TEMPLATE; the icon a PNG beside
mod.json; openvr's provide the OpenComposite file of the mod's zip; each text of openvr's accept an export of the
standalone proxy (src/proxy/exports.cpp), so the launcher accepts that proxy and no other file.

Usage: python tools/sqvfr_json_check.py [--sdk <sdk folder>] [--mod <folder with the three files>] [--selftest]
--selftest also breaks copies of the files in known ways and expects each to fail.
"""
import argparse
import copy
import json
import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
KNOWN = {"$schema", "$defs", "$ref", "title", "description", "type", "required", "properties", "additionalProperties",
         "pattern", "minLength", "maxLength", "minimum", "exclusiveMinimum", "enum", "const", "items", "minItems", "maxItems",
         "minProperties", "maxProperties", "propertyNames", "if", "then"}
TYPES = {"object": dict, "array": list, "string": str, "boolean": bool}
OPENVR_FILE = "openvr_api.dll"  # the pinned OpenComposite in the mod's zip (tools/package.ps1)


def is_type(v, t):
    if t == "integer":
        return isinstance(v, int) and not isinstance(v, bool)
    if t == "number":
        return isinstance(v, (int, float)) and not isinstance(v, bool)
    return isinstance(v, TYPES[t]) and not (t != "boolean" and isinstance(v, bool))


def check(root, s, v, path, errs):
    if "$ref" in s:
        ref = s["$ref"]
        if not ref.startswith("#/$defs/"):
            errs.append(f"{path}: $ref {ref!r} not supported here")
            return
        s = dict(root["$defs"][ref[len("#/$defs/"):]], **{k: x for k, x in s.items() if k != "$ref"})
    unknown = set(s) - KNOWN
    if unknown:
        errs.append(f"{path}: schema keyword(s) not supported here: {sorted(unknown)}")
    if "type" in s:
        types = s["type"] if isinstance(s["type"], list) else [s["type"]]
        if not any(is_type(v, t) for t in types):
            errs.append(f"{path}: {v!r} is not {' or '.join(types)}")
            return
    if "const" in s and v != s["const"]:
        errs.append(f"{path}: {v!r} is not {s['const']!r}")
    if "enum" in s and v not in s["enum"]:
        errs.append(f"{path}: {v!r} not in {s['enum']}")
    if isinstance(v, str):
        if "pattern" in s and not re.search(s["pattern"], v):
            errs.append(f"{path}: {v!r} does not match {s['pattern']}")
        if "minLength" in s and len(v) < s["minLength"]:
            errs.append(f"{path}: shorter than {s['minLength']}")
        if "maxLength" in s and len(v) > s["maxLength"]:
            errs.append(f"{path}: longer than {s['maxLength']}")
    if is_type(v, "number"):
        if "minimum" in s and v < s["minimum"]:
            errs.append(f"{path}: below {s['minimum']}")
        if "exclusiveMinimum" in s and v <= s["exclusiveMinimum"]:
            errs.append(f"{path}: not above {s['exclusiveMinimum']}")
    if isinstance(v, list):
        if "minItems" in s and len(v) < s["minItems"]:
            errs.append(f"{path}: fewer than {s['minItems']} items")
        if "maxItems" in s and len(v) > s["maxItems"]:
            errs.append(f"{path}: more than {s['maxItems']} items")
        if "items" in s:
            for i, item in enumerate(v):
                check(root, s["items"], item, f"{path}[{i}]", errs)
    if isinstance(v, dict):
        for r in s.get("required", []):
            if r not in v:
                errs.append(f"{path}: missing {r!r}")
        if "minProperties" in s and len(v) < s["minProperties"]:
            errs.append(f"{path}: fewer than {s['minProperties']} properties")
        if "maxProperties" in s and len(v) > s["maxProperties"]:
            errs.append(f"{path}: more than {s['maxProperties']} properties")
        props = s.get("properties", {})
        for k, x in v.items():
            if "propertyNames" in s:
                check(root, dict(s["propertyNames"], type="string"), k, f"{path}.<{k}>", errs)
            if k in props:
                check(root, props[k], x, f"{path}.{k}", errs)
            else:
                extra = s.get("additionalProperties", True)
                if extra is False:
                    errs.append(f"{path}: unexpected key {k!r}")
                elif isinstance(extra, dict):
                    check(root, extra, x, f"{path}.{k}", errs)
    if "if" in s:
        probe = []
        check(root, s["if"], v, path, probe)
        if not probe and "then" in s:
            check(root, s["then"], v, path, errs)


def check_settings_rules(settings, errs):
    """The launcher's rules for settings.json beyond the schema."""
    entries = settings.get("settings", [])
    by_key, sections = {}, set()
    for i, e in enumerate(entries):
        where = f"$.settings[{i}]"
        t = e.get("type")
        if t in ("section", "text", "image"):
            if t == "section":
                if "label" not in e:
                    errs.append(f"{where}: a section needs a label")
                if "id" in e:
                    if e["id"] in sections:
                        errs.append(f"{where}: section id {e['id']!r} twice")
                    sections.add(e["id"])
        elif "key" not in e:
            errs.append(f"{where}: a {t} needs a key")
        if "key" in e:
            if e["key"] in by_key:
                errs.append(f"{where}: key {e['key']!r} twice")
            by_key[e["key"]] = e
        values = [o["value"] for o in e.get("options", [])]
        if len(set(values)) != len(values):
            errs.append(f"{where}: an option value twice")
        if t == "toggle" and "default" in e and not isinstance(e["default"], bool):
            errs.append(f"{where}: a toggle's default is true or false")
        if t == "choice":
            if not 2 <= len(values) <= 8:
                errs.append(f"{where}: a choice has 2 to 8 options")
            if "default" in e and e["default"] not in values:
                errs.append(f"{where}: default {e['default']!r} is none of the options")
        if t != "preset" and any("set" in o for o in e.get("options", [])):
            errs.append(f"{where}: only a preset's options set others")
    for i, e in enumerate(entries):
        for cond in ("show_if", "enable_if"):
            c = e.get(cond)
            if not c:
                continue
            where = f"$.settings[{i}].{cond}"
            other = by_key.get(c["key"])
            if other is None or other.get("type") not in ("toggle", "choice", "slider", "number"):
                errs.append(f"{where}: {c['key']!r} is no toggle, choice, slider or number")
                continue
            for op, x in c.items():
                if op == "key":
                    continue
                for value in x if op == "in" else [x]:
                    if other["type"] == "toggle" and not isinstance(value, bool):
                        errs.append(f"{where}: {c['key']!r} is a toggle: compare with true or false")
                    if other["type"] == "choice" and value not in [o["value"] for o in other.get("options", [])]:
                        errs.append(f"{where}: {value!r} is none of {c['key']!r}'s options")
    return sections


def proxy_ini_keys():
    """The "section.key" names the standalone proxy reads from qvfr.ini."""
    text = open(os.path.join(ROOT, "src", "proxy", "ini_config.cpp"), encoding="utf-8").read()
    return {f"{a}.{b}" for a, b in re.findall(r'Ini[A-Za-z]*\(\s*ini\s*,\s*L"([a-z_]+)"\s*,\s*L"([a-z0-9_]+)"', text)}


def default_ini():
    """The default qvfr.ini's values by "section.key" (the C string literals of default_ini.inc)."""
    text = open(os.path.join(ROOT, "src", "proxy", "default_ini.inc"), encoding="utf-8").read()
    body = "".join(bytes(m, "utf-8").decode("unicode_escape") for m in re.findall(r'^\s*"((?:[^"\\]|\\.)*)"', text, re.M))
    values, section = {}, ""
    for line in body.splitlines():
        line = line.strip()
        if line.startswith("[") and line.endswith("]"):
            section = line[1:-1]
        elif line and not line.startswith(";") and "=" in line:
            k, v = line.split("=", 1)
            values[f"{section}.{k.strip()}"] = v.strip()
    return values


def proxy_exports():
    """The names the standalone proxy's openvr_api.dll exports beyond OpenVR's VR_* (Valve's file has those too)."""
    text = open(os.path.join(ROOT, "src", "proxy", "exports.cpp"), encoding="utf-8").read()
    names = re.findall(r'__declspec\(dllexport\)[^(;]*?\b([A-Za-z_][A-Za-z0-9_]*)\s*\(', text)
    return {n for n in names if not n.startswith("VR_")}


def import_value(entry, text):
    """The launcher's conversion of an ini value for a setting (None: skipped)."""
    t, low = entry.get("type"), text.strip().lower()
    if t == "toggle":
        return {"1": True, "true": True, "on": True, "yes": True, "0": False, "false": False, "off": False,
                "no": False}.get(low)
    if t == "choice":
        for o in entry.get("options", []):
            if low in (o["value"].lower(), o.get("label", "").lower()):
                return o["value"]
        return None
    try:
        x = float(text)
    except ValueError:
        return None
    return x if entry.get("min", x) <= x <= entry.get("max", x) else None


def check_import_rules(mod, settings, errs, ini_keys, defaults):
    imp = mod.get("importIni")
    if not imp:
        return
    by_key = {e["key"]: e for e in settings.get("settings", []) if "key" in e}
    for source, target in imp.get("map", {}).items():
        where = f"$.importIni.map.{source}"
        e = by_key.get(target)
        if e is None or e.get("type") not in ("toggle", "choice", "slider", "number"):
            errs.append(f"{where}: {target!r} is no toggle, choice, slider or number of settings.json")
            continue
        if source not in ini_keys:
            errs.append(f"{where}: the proxy doesn't read {source!r} from qvfr.ini")
        if source in defaults:
            got = import_value(e, defaults[source])
            if got is not None and got != e.get("default"):
                errs.append(f"{where}: the default qvfr.ini's {defaults[source]!r} imports as {got!r}, not the "
                            f"setting's default {e.get('default')!r}")


def png_size(path):
    """(width, height) of a PNG, or None when the file isn't one."""
    with open(path, "rb") as f:
        head = f.read(24)
    if len(head) < 24 or head[:8] != b"\x89PNG\r\n\x1a\n" or head[12:16] != b"IHDR":
        return None
    return int.from_bytes(head[16:20], "big"), int.from_bytes(head[20:24], "big")


def check_release_rules(mod, errs, mod_dir):
    """The release keys against what tools/package.ps1 makes and the repository holds."""
    from fnmatch import fnmatchcase
    upd = mod.get("updates")
    if upd:
        asset = upd.get("asset", "")
        # tools/package.ps1's zips: the mod's must match, the standalone release's and the symbols' must not.
        if not fnmatchcase("ams2-sim-qvfr-0.9.0.zip", asset):
            errs.append(f"$.updates.asset: {asset!r} doesn't match the mod's zip ams2-sim-qvfr-<version>.zip")
        for other in ("ams2-qvfr-0.9.0.zip", "ams2-qvfr-pdb-0.9.0.zip"):
            if fnmatchcase(other, asset):
                errs.append(f"$.updates.asset: {asset!r} also matches {other} of the same release")
        m = re.match(r"https://github\.com/([^/]+/[^/]+?)/?$", mod.get("source", ""))
        repo = re.sub(r"^https://github\.com/|/$", "", upd.get("repo", ""))
        if not m or repo.lower() != m.group(1).lower():
            errs.append(f"$.updates.repo: {repo!r} isn't the source's repository")
    template = mod.get("issues", {}).get("template")
    if template and not os.path.exists(os.path.join(ROOT, ".github", "ISSUE_TEMPLATE", template)):
        errs.append(f"$.issues.template: no .github/ISSUE_TEMPLATE/{template}")
    for g, game in enumerate(mod.get("games", [])):
        icon = game.get("icon")
        if icon:
            path = os.path.join(mod_dir, icon)
            size = png_size(path) if os.path.exists(path) else None
            if size is None:
                errs.append(f"$.games[{g}].icon: {icon} isn't a PNG beside mod.json")
            elif max(size) > 1024 or os.path.getsize(path) > 1 << 20:
                errs.append(f"$.games[{g}].icon: over 1024 x 1024 or 1 MB")
        # Launch checks' fix copies the mod's own OpenComposite; tools/package.ps1 ships it under this name.
        provide = game.get("openvr", {}).get("provide")
        if provide is not None and provide != OPENVR_FILE:
            errs.append(f"$.games[{g}].openvr.provide: {provide!r}, not {OPENVR_FILE!r} of the mod's zip")
        # Launch checks leave a file with one of these texts as it is: only the standalone proxy may have them.
        for a, entry in enumerate(game.get("openvr", {}).get("accept", [])):
            if entry.get("contains") not in proxy_exports():
                errs.append(f"$.games[{g}].openvr.accept[{a}].contains: {entry.get('contains')!r} isn't an export of the "
                            "standalone proxy (src/proxy/exports.cpp)")


def check_layout_rules(layout, sections, errs):
    seen = set()
    for p, page in enumerate(layout.get("pages", [])):
        for c, card in enumerate(page.get("cards", [])):
            where = f"$.pages[{p}].cards[{c}]"
            name = json.dumps(card, sort_keys=True)
            if name in seen:
                errs.append(f"{where}: {name} twice")
            seen.add(name)
            if "mod" in card and card["mod"] not in sections:
                errs.append(f"{where}: no section {card['mod']!r} in settings.json")
    ids = [page.get("id") for page in layout.get("pages", [])]
    if len(set(ids)) != len(ids):
        errs.append("$.pages: a page id twice")


def check_mod(sdk, docs, ini_keys=None, defaults=None, mod_dir=None):
    """docs: {"mod.json": ..., "settings.json": ..., "layout.json": ...} (any may be missing). Errors by file."""
    out = {}
    sections = set()
    for name in ("mod.json", "settings.json", "layout.json"):
        if name not in docs:
            continue
        schema = json.load(open(os.path.join(sdk, "schemas", name.replace(".json", ".schema.json")), encoding="utf-8"))
        errs = []
        check(schema, schema, docs[name], "$", errs)
        if name == "settings.json":
            sections = check_settings_rules(docs[name], errs)
        if name == "layout.json":
            check_layout_rules(docs[name], sections, errs)
        out[name] = errs
    if "mod.json" in docs and "settings.json" in docs:
        check_import_rules(docs["mod.json"], docs["settings.json"], out["mod.json"],
                           proxy_ini_keys() if ini_keys is None else ini_keys,
                           default_ini() if defaults is None else defaults)
    if "mod.json" in docs:
        check_release_rules(docs["mod.json"], out["mod.json"],
                            mod_dir if mod_dir is not None else os.path.join(ROOT, "src", "sqvfr_mod"))
    return out


def report(label, results):
    bad = 0
    for name, errs in results.items():
        print(f"{label}{name}: {'valid' if not errs else 'INVALID'}")
        for e in errs:
            print(f"  {e}")
        bad += bool(errs)
    return bad


def breakages(docs):
    """Copies of the files each broken in one way: (what, file, docs)."""
    def broken(what, name, change):
        d = copy.deepcopy(docs)
        change(d[name])
        return what, name, d

    def first(d, key):
        return next(e for e in d["settings"] if e.get("key") == key)

    layout = [
        broken("a card of no section", "layout.json", lambda l: l["pages"][0]["cards"].append({"mod": "nothing"})),
        broken("an unknown core card", "layout.json", lambda l: l["pages"][0]["cards"].append({"core": "dlss5"})),
        broken("a tab name over 16 characters", "layout.json",
               lambda l: l["pages"][0].__setitem__("label", "Picture and upscaling")),
        broken("six tabs", "layout.json", lambda l: l["pages"].extend(copy.deepcopy(l["pages"][:1]) * 4)),
    ] if "layout.json" in docs else []
    return layout + [
        broken("a section on a tab there isn't", "settings.json",
               lambda s: next(e for e in s["settings"] if e.get("type") == "section").__setitem__("tab", "rendering")),
        broken("a choice's default not among its options", "settings.json",
               lambda s: first(s, "upscaler").__setitem__("default", "xess")),
        broken("a key twice", "settings.json", lambda s: s["settings"].append(copy.deepcopy(first(s, "upscaler")))),
        broken("show_if naming no setting", "settings.json",
               lambda s: first(s, "focus_mode").__setitem__("show_if", {"key": "nothing", "equals": True})),
        broken("enable_if with a value no option has", "settings.json",
               lambda s: first(s, "focus_preset").__setitem__("enable_if", {"key": "upscaler", "equals": "xess"})),
        broken("an option label over 24 characters", "settings.json",
               lambda s: first(s, "focus_mode")["options"][0].__setitem__("label", "x" * 25)),
        broken("an unknown entry type", "settings.json", lambda s: first(s, "upscaling").__setitem__("type", "switch")),
        broken("a key with a capital", "settings.json", lambda s: first(s, "upscaling").__setitem__("key", "Upscaling")),
        broken("patchesGameCode as text", "mod.json", lambda m: m.__setitem__("patchesGameCode", "yes")),
        broken("an import into no setting", "mod.json", lambda m: m["importIni"]["map"].__setitem__("dlaa.preset", "nothing")),
        broken("an import into a status line", "mod.json", lambda m: m["importIni"]["map"].__setitem__("dlaa.preset", "state")),
        broken("an import from a key the proxy doesn't read", "mod.json",
               lambda m: m["importIni"]["map"].__setitem__("dlaa.sharpness", "upscaler")),
        broken("the default qvfr.ini importing other than the default", "mod.json",
               lambda m: m["importIni"]["map"].__setitem__("dlaa.mip_bias", "upscaling")),
        broken("a feature the core doesn't know", "mod.json",
               lambda m: m["games"][0]["features"].__setitem__("visor", True)),
        broken("a feature as text", "mod.json", lambda m: m["games"][0]["features"].__setitem__("fovCrop", "on")),
        broken("an update pattern the symbols' zip matches too", "mod.json",
               lambda m: m["updates"].__setitem__("asset", "ams2-*.zip")),
        broken("an update pattern the mod's zip doesn't match", "mod.json",
               lambda m: m["updates"].__setitem__("asset", "sqvfr-mod-ams2-qvfr-*.zip")),
        broken("updates from another repository", "mod.json", lambda m: m["updates"].__setitem__("repo", "someone/else")),
        broken("an issue form the repository lacks", "mod.json",
               lambda m: m["issues"].__setitem__("template", "missing.yml")),
        broken("an icon the mod's folder lacks", "mod.json", lambda m: m["games"][0].__setitem__("icon", "missing.png")),
        broken("an OpenComposite file the mod's zip lacks", "mod.json",
               lambda m: m["games"][0]["openvr"].__setitem__("provide", "opencomposite-openvr_api.dll")),
        broken("OpenComposite the player downloads", "mod.json",
               lambda m: m["games"][0]["openvr"].__setitem__("provide", "opencomposite")),
        broken("an accepted text the proxy doesn't export", "mod.json",
               lambda m: m["games"][0]["openvr"]["accept"][0].__setitem__("contains", "OpenComposite")),
        broken("an accepted text Valve's file has too", "mod.json",
               lambda m: m["games"][0]["openvr"]["accept"][0].__setitem__("contains", "VR_GetStringForHmdError")),
        broken("an accepted text under 8 characters", "mod.json",
               lambda m: m["games"][0]["openvr"]["accept"][0].__setitem__("contains", "ams2")),
        broken("five accepted files", "mod.json",
               lambda m: m["games"][0]["openvr"]["accept"].extend(copy.deepcopy(m["games"][0]["openvr"]["accept"]) * 4)),
        broken("an accepted file by name", "mod.json",
               lambda m: m["games"][0]["openvr"]["accept"][0].__setitem__("name", "openvr_api.dll")),
    ]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--sdk", default=os.path.join(ROOT, "third_party", "sqvfr-sdk-2.0.6"))
    ap.add_argument("--mod", default=os.path.join(ROOT, "src", "sqvfr_mod"))
    ap.add_argument("--selftest", action="store_true")
    args = ap.parse_args()
    docs = {}
    for name in ("mod.json", "settings.json", "layout.json"):
        path = os.path.join(args.mod, name)
        if os.path.exists(path):
            docs[name] = json.load(open(path, encoding="utf-8"))
    bad = report("", check_mod(args.sdk, docs, mod_dir=args.mod))
    if args.selftest:
        for what, name, broken in breakages(docs):
            errs = check_mod(args.sdk, broken, mod_dir=args.mod)[name]
            print(f"broken ({what}): {'refused' if errs else 'NOT REFUSED'}{': ' + errs[0] if errs else ''}")
            bad += not errs
    print("sqvfr_json_check: " + ("PASS" if not bad else f"FAIL ({bad})"))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
