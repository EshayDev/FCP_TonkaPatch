"""Convert Far Cry Primal A3 archives and A2 replacement XML to TonkaTools packs.

    python import_a3.py _FCP_Wenja.bin --list
    python import_a3.py _FCP_Wenja.bin -o staging --only "Free Skills.a3"
    python import_a3.py _FCP_Wenja.bin -o staging --only "Viewmodel FOV.a2" --viewmodel-fov 90
    python import_a3.py example.a3 -o staging

Bulk imports use the collection defaults. Explicit selections are enabled.
Review pack order and mutually exclusive choices before installing.
"""

import argparse
import io
import re
import shutil
import struct
import sys
import tempfile
import xml.etree.ElementTree as ET
import zlib
from pathlib import Path, PureWindowsPath
from zipfile import BadZipFile, ZipFile


def cstring(stream):
    data = bytearray()
    while len(data) < 4096:
        char = stream.read(1)
        if char == b"\0":
            return data.decode("utf-8")
        if not char:
            break
        data.extend(char)
    raise ValueError("invalid IMCF string")


def entries(path):
    size = path.stat().st_size
    if path.suffix.lower() in (".a3", ".a2"):
        return [(path.name, 0, size)]
    with path.open("rb") as stream:
        if stream.read(7) != b"IMCF\x05\x02\x00":
            raise ValueError("expected a Primal IMCF v2 collection, .a3 or .a2")
        cstring(stream)  # collection title
        count, = struct.unpack("<I", stream.read(4))
        index = []
        for _ in range(count):
            name = cstring(stream)
            offset, length = struct.unpack("<16xQQ", stream.read(32))
            if offset + length > size:
                raise ValueError(f"{name}: truncated IMCF entry")
            index.append((name, offset, length))
        if any(offset < stream.tell() for _, offset, _ in index):
            raise ValueError("IMCF payload overlaps directory")
        return index


def relative(name):
    name = name.replace("\\", "/")
    for part in name.split("/"):
        if (not part or part.endswith((" ", ".")) or PureWindowsPath(part).is_reserved()
                or re.search(r'[<>:"|?*\x00-\x1f]', part)):
            raise ValueError(f"unsafe path: {name!r}")
    return name


def line(value):
    return " ".join(re.sub(r"\[/?\w+[^\]]*\]", "", value).split())


def check(node, *allowed):
    for key in node.attrib:
        if key not in allowed and not (node.tag == "field" and key.startswith("value-")):
            raise ValueError(f"unsupported {node.tag} attribute: {key}")
    if node.tag != "field" and (node.text or "").strip():
        raise ValueError(f"unexpected text in {node.tag}")
    if any((child.tail or "").strip() for child in node):
        raise ValueError(f"unexpected content in {node.tag}")


def hash_of(node):
    value = node.get("hash", "")
    if not re.fullmatch("[0-9a-fA-F]{8}", value):
        raise ValueError(f"invalid {node.tag} hash: {value!r}")
    return value.upper()


def payload(node):
    check(node, "hash", "name", "type")
    if len(node):
        raise ValueError(f"unsupported nested {node.tag} content")
    kind = node.get("type", "BinHex").lower()
    text = node.text or ""
    formats = {"int32": "i", "enum": "i", "id64": "Q", "float32": "f", "vector3": "3f"}
    try:
        if kind == "binhex" and text.strip():
            data = bytes.fromhex(text)
        elif kind == "string":
            data = text.encode("utf-8") + b"\0"
        elif kind == "computehash32":
            data = struct.pack("<I", zlib.crc32(text.encode("utf-8")))
        elif kind == "boolean" and text.strip().lower() in ("true", "false", "0", "1"):
            data = bytes([text.strip().lower() in ("true", "1")])
        elif kind in formats:
            values = [float(v) for v in text.split(",")] if kind in ("float32", "vector3") else [int(text)]
            data = struct.pack("<" + formats[kind], *values)
        else:
            raise ValueError
    except (ValueError, OverflowError, struct.error):
        raise ValueError(f"invalid or unsupported {kind} value: {text[:60]!r}") from None
    return data.hex().upper()


def name_id(name):
    # Match the native NDB reader's internal case-insensitive FNV-1a IDs.
    value = 2166136261
    for byte in name.lower().encode("ascii"):
        value = ((value ^ byte) * 16777619) & 0xffffffff
    return f"{value:08X}"


NDB_FIELDS = {
    "generated/databases/generic/hudproperties_default.ndb":
        (("epilepsywarningscreen",), "epilepsywarningtimer"),
    "generated/databases/generic/craftingrecipe.ndb":
        (("villagerequirements", "villagerequirement"), "buildinglevel"),
}


def write_recipe(root, rows):
    def emit(path, field, data):
        rows.write(f"{target}\t{'/'.join(path)}\t{field}\t{data}\n")

    def visit(node, parent):
        if node.tag != "object" or not len(node):
            raise ValueError(f"expected nonempty FCB object, got {node.tag}")
        check(node, "hash", "name")
        path = parent + [hash_of(node)]
        for child in node:
            if child.tag == "field":
                emit(path, hash_of(child), payload(child))
            else:
                visit(child, path)

    def database(edit):
        if target not in NDB_FIELDS:
            raise ValueError(f"unsupported NDB target: {target}")
        names, field = NDB_FIELDS[target]
        node = edit
        for name in names:
            if len(node) != 1 or node[0].tag != name:
                raise ValueError(f"expected NDB element: {name}")
            node = node[0]
            check(node, *([field] if name == names[-1] else []))
        value = node.get(field, "")
        if len(node) or not re.fullmatch("[0-9]+", value):
            raise ValueError(f"unsupported NDB edit: {field}")
        emit(list(map(name_id, names)), name_id(field), value.encode().hex())

    for group in root.findall("replaces"):
        check(group)
        if not len(group):
            raise ValueError("empty Replaces")
        for edit in group:
            check(edit, "requiredfile")
            if edit.tag != "replace" or not len(edit):
                raise ValueError("expected nonempty Replace")
            for item in edit.get("requiredfile", "").split(","):
                target = relative(item.strip()).lower()
                if target.endswith(".ndb"):
                    database(edit)
                elif target.endswith(".fcb") and "/" in target and not target.startswith("__unknown/"):
                    for node in edit:
                        visit(node, [])
                else:
                    raise ValueError(f"unsupported replacement target: {target}")


def document(data, fov):
    root = ET.fromstring(data)
    for node in root.iter():
        node.tag = node.tag.lower()
        attrs = {key.lower(): value for key, value in node.attrib.items()}
        if len(attrs) != len(node.attrib):
            raise ValueError(f"duplicate {node.tag} attribute")
        node.attrib = attrs
    check(root)
    games = root.findall("games/game")
    if root.find("games") is not None and not any(g.text == "FCP" for g in games):
        raise ValueError("not a Primal package")
    for node in root:
        if node.tag not in ("name", "description", "games", "category", "owncategory",
                            "defaultinclude", "parentdir", "onlyones", "headerpicture1",
                            "headerpicture2", "headerpicture3", "replaces", "pairs", "options",
                            "dependencies", "templates"):
            raise ValueError(f"unsupported installer section: {node.tag}")
    options = root.findall("options")
    if options:
        if (len(options) != 1 or len(options[0]) != 1 or options[0][0].tag != "option"
                or options[0][0].get("id") != "WpnFOV"):
            raise ValueError("unsupported installer options")
        if fov is None:
            raise ValueError("specify --viewmodel-fov to select a weapon FOV")
        if str(fov) not in [item.get("value") for item in options[0][0].findall("option")]:
            raise ValueError("invalid weapon FOV for this package")
        fields = root.findall(".//field[@modinstalleroption]")
        if not fields:
            raise ValueError("missing weapon FOV field")
        for field in fields:
            if field.attrib.pop("modinstalleroption") != "WpnFOV" or field.get("type") != "Float32":
                raise ValueError("unsupported field option")
            field.text = str(fov)
    return root


def convert(archive, destination, fallback, selected, fov, xml=None, data_dir=None):
    files = {}
    for entry in archive.infolist() if archive else ():
        if entry.is_dir():
            continue
        key = relative(entry.filename).casefold()
        if key in files:
            raise ValueError(f"duplicate member: {key}")
        files[key] = entry
    documents = {}
    if xml is not None:
        documents["info_replace.xml"] = document(xml, fov)
    for key in list(files):
        name = key.split("/")[-1]
        if not re.fullmatch(r"info(_.*)?\.xml", name):
            continue
        if name not in ("info.xml", "info_replace.xml") or name in documents:
            raise ValueError(f"requires installer processing: {key}")
        documents[name] = document(archive.read(files.pop(key)), fov)
    if not documents:
        raise ValueError("missing info.xml or info_replace.xml")
    root = documents["info.xml"] if "info.xml" in documents else documents["info_replace.xml"]
    if not any(doc.find("games/game") is not None for doc in documents.values()):
        raise ValueError("missing Primal game declaration")
    if "info.xml" in documents and root.find("replaces") is not None:
        raise ValueError("unexpected replacements in info.xml")
    replacement = documents.get("info_replace.xml")
    if replacement is not None and (replacement.find("replaces") is None or replacement.find("pairs") is not None):
        raise ValueError("expected replacements only in info_replace.xml")

    script = replacement is not None and replacement.find("templates") is not None
    languages = replacement is not None and any(
        item.get("requiredfile", "").strip().lower().endswith("oasisstrings.oasis.bin")
        for item in replacement.findall("replaces/replace"))
    dependencies = root.findall("dependencies")
    if script or dependencies:
        if not (script and len(dependencies) == 1 and len(dependencies[0]) == 1 and
                dependencies[0][0].tag == "dependency" and dependencies[0][0].get("action") == "and" and
                len(dependencies[0][0]) == 1 and
                dependencies[0][0].findtext("package") == "Languages Wenja.a3"):
            raise ValueError("unsupported script dependency")
    if any((doc is not root and doc.find("dependencies") is not None) or
           (doc is not replacement and doc.find("templates") is not None) for doc in documents.values()):
        raise ValueError("unexpected dependencies or templates")
    mappings = []
    sources = set()
    for group in root.findall("pairs"):
        check(group)
        for pair in group:
            check(pair)
            if (pair.tag != "pair" or sorted(child.tag for child in pair) not in
                    (["source", "target"], ["fromdatfile", "source", "target"])):
                raise ValueError("unsupported file mapping")
            if (pair.findtext("fromdatfile") or "").strip():
                raise ValueError("requires original game data")
            source = relative(pair.findtext("source", "").strip()).casefold()
            if source not in files:
                raise ValueError(f"missing source: {source}")
            sources.add(source)
            mappings.append((files[source], relative(pair.findtext("target", "").strip())))
    # A3s may combine explicit renames with a game-relative tree.
    for key, entry in files.items():
        if "/" in key and key not in sources and not key.endswith((".bak", "_decompiled.lua", ".arkc.xml")):
            mappings.append((entry, relative(entry.filename)))
    if not mappings and replacement is None:
        raise ValueError("no game files")

    # Only publish complete packs. Never merge with a previous import.
    with tempfile.TemporaryDirectory(dir=destination.parent) as temp:
        stage = Path(temp) / "pack"
        stage.mkdir()
        generated = 0
        if languages:
            import a3_assets
            import a3_oasis
            if not data_dir or not (data_dir / "patch.fat").is_file():
                raise ValueError("pass --data-dir pointing to Primal's data_win32 folder")
            generated = a3_oasis.convert(replacement, stage, a3_assets.reader(data_dir))
            if not generated:
                raise ValueError("no language files converted")
        elif replacement is not None:
            with (stage / ".tonka-fcb").open("x", encoding="utf-8", newline="\n") as output:
                output.write("TTFCB1\n")
                if script:
                    import a3_scripts
                    a3_scripts.write_recipe(replacement, output)
                else:
                    write_recipe(replacement, output)
            generated = 1
        title = line(root.findtext("name", "")) or fallback
        if root.find("options") is not None:
            title += f" ({fov})"
        description = line(root.findtext("description", ""))
        # Collections can contain mutually exclusive variants.
        default = root.findtext("defaultinclude", "false").strip().lower() == "true"
        enabled = selected or (default and root.find("onlyones") is None)
        requirement = "Requires=languages_wenja\n" if script else ""
        (stage / "pack.ini").write_text(
            f"[Pack]\nName={title}\nDescription={description}\n{requirement}Enabled={str(enabled).lower()}\n",
            encoding="utf-8")
        seen = set()
        for entry, target in mappings:
            key = target.casefold()
            # FCMI groups unnamed assets by extension. TonkaTools reads
            # their archive IDs directly, without the extra directory.
            if key.startswith("__unknown/"):
                raw = re.fullmatch(r"__unknown/(?:[a-z0-9_]+/)?([0-9a-f]{16})(\.[a-z0-9_.]+)?", key)
                if not raw:
                    raise ValueError(f"invalid raw asset ID: {target}")
                key = "__unknown/" + raw[1]
                target = key + (raw[2] or "")
            if "/" not in key or key in seen:
                raise ValueError(f"unsupported or duplicate target: {target}")
            seen.add(key)
            path = stage / target
            path.parent.mkdir(parents=True, exist_ok=True)
            with archive.open(entry) as src, path.open("xb") as dst:
                shutil.copyfileobj(src, dst)
        if destination.exists():
            raise ValueError(f"already exists: {destination}")
        stage.rename(destination)
    return len(mappings) + generated


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("input", type=Path)
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--list", action="store_true", help="list original package names")
    mode.add_argument("-o", "--output", type=Path, help="parent directory for converted packs")
    parser.add_argument("--only", action="append", help="exact package filename (repeatable)")
    parser.add_argument("--data-dir", type=Path, help="Primal data_win32 folder for language files")
    parser.add_argument("--viewmodel-fov", type=int, choices=range(75, 121, 5))
    args = parser.parse_args()
    index = entries(args.input)
    if args.only:
        wanted = {name.casefold() for name in args.only}
        if (wanted & {"script loader.a3", "spawner.a3", "time scale changer.a3"} and
                not (args.output / "languages_wenja").exists() and
                any(name.casefold() == "languages wenja.a3" for name, _, _ in index)):
            wanted.add("languages wenja.a3")
        index = [item for item in index if item[0].casefold() in wanted]
        missing = wanted.difference(name.casefold() for name, _, _ in index)
        if missing:
            parser.error("not found: " + ", ".join(sorted(missing)))
    if args.list:
        for name, _, _ in index:
            print(name)
        return 0
    args.output.mkdir(parents=True, exist_ok=True)
    imported = 0
    with args.input.open("rb") as stream:
        for name, offset, length in index:
            try:
                suffix = Path(name).suffix.lower()
                if suffix not in (".a3", ".a2"):
                    raise ValueError("not A3 or A2")
                stem = relative(name)[:-3]
                pack_id = relative(re.sub("[^a-z0-9]+", "_", stem.lower()).strip("_"))
                selected = bool(args.only) or args.input.suffix.lower() in (".a3", ".a2")
                destination = args.output / pack_id
                stream.seek(offset)
                data = stream.read(length)
                if suffix == ".a2":
                    count = convert(None, destination, stem, selected, args.viewmodel_fov, data)
                else:
                    with ZipFile(io.BytesIO(data)) as archive:
                        count = convert(archive, destination, stem, selected, args.viewmodel_fov,
                                        data_dir=args.data_dir or args.output.resolve().parent)
                print(f"{name} -> {pack_id} ({count} {'file' if count == 1 else 'files'})")
                imported += 1
            except (BadZipFile, ET.ParseError, LookupError, OSError, RuntimeError, ValueError) as error:
                print(f"Skipped {name}: {error}", file=sys.stderr)
    print(f"Imported {imported} of {len(index)} packages.")
    return 0 if imported and (not args.only or imported == len(index)) else 1


if __name__ == "__main__":
    try:
        sys.exit(main())
    except (OSError, ValueError, struct.error) as error:
        sys.exit(str(error))
