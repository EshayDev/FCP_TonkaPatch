"""Convert Wenja Domino entity templates and their keyboard bindings to TTFCB1."""

import itertools
import re
import struct
import xml.etree.ElementTree as ET


MAP = "generated/worlds/primal_main/primal_main.mapdata.fcb"
INPUT = "actionmaps/hidinputmap.xml"


def path_hash(path):
    # Same reflected CRC-64 as archive.cpp, stored little-endian in the entity.
    value = 0
    for byte in path.replace("/", "\\").lower().encode("ascii"):
        value ^= byte
        for _ in range(8):
            value = (value >> 1) ^ (0xd800000000000000 if value & 1 else 0)
    return struct.pack("<Q", value).hex().upper()


def binding_xml(node):
    # document() folds attribute names. Restore the game's case, omitting the
    # installer's addNode directive rather than passing it through to the game.
    attrs = dict(node.attrib)
    if (node.tag != "binding" or len(node) or (node.text or "").strip()
            or attrs.pop("addnode", None) != "1"
            or not re.fullmatch(r"KB_[A-Z0-9_]+", attrs.get("input", ""))
            or not re.fullmatch(r"[A-Za-z0-9_]+", attrs.get("signal", ""))
            or attrs.get("action") not in ("press", "holdrepeat")):
        raise ValueError("invalid script binding")
    if attrs["action"] == "holdrepeat":
        duration = attrs.pop("holdduration", "")
        if not re.fullmatch(r"[0-9]+(?:\.[0-9]+)?", duration):
            raise ValueError("invalid script hold duration")
        attrs["holdDuration"] = duration
    if attrs.keys() - {"input", "action", "signal", "holdDuration"}:
        raise ValueError("unsupported script binding attribute")
    return ET.tostring(ET.Element("Binding", attrs), encoding="utf-8")


def write_recipe(root, rows):
    """Write rows without a header, using the importer's normalized XML."""
    from import_a3 import check, hash_of, payload, relative

    def single(parent, tag, *attrs):
        if len(parent) != 1 or parent[0].tag != tag:
            raise ValueError(f"expected one {tag} in {parent.tag}")
        check(parent[0], *attrs)
        return parent[0]

    ids = itertools.count(1)

    def append_object(node, parent):
        check(node, "hash", "name")
        path = f"{parent}/{hash_of(node)}@{next(ids)}"
        # Emit the insertion even for empty children (e.g. 3D06591C).
        rows.write(f"{MAP}\t{path}\t+\t\n")
        for child in node:
            if child.tag == "object":
                append_object(child, path)
            elif child.tag == "field":
                if child.get("type", "").lower() == "computehash64":
                    check(child, "hash", "name", "type")
                    if len(child) or not child.text:
                        raise ValueError("invalid ComputeHash64 field")
                    data = path_hash(relative(child.text))
                else:
                    data = payload(child)
                rows.write(f"{MAP}\t{path}\t{hash_of(child)}\t{data}\n")
            else:
                raise ValueError(f"unsupported script template element: {child.tag}")

    if len(root.findall("templates")) != 1 or len(root.findall("replaces")) != 1:
        raise ValueError("expected one script template group and one replacement group")
    templates = root.find("templates")
    check(templates)
    template = single(templates, "template", "id")
    entity = single(template, "object", "hash", "name")
    if hash_of(entity) != "0984415E" or not len(entity):
        raise ValueError("expected a Domino entity template")

    group = root.find("replaces")
    check(group)
    pending = {MAP, INPUT}
    for edit in group:
        check(edit, "requiredfile")
        target = relative(edit.get("requiredfile", "")).lower()
        if edit.tag != "replace" or target not in pending:
            raise ValueError(f"unsupported or duplicate script target: {target}")
        pending.remove(target)
        if target == MAP:
            parent = single(edit, "object", "hash", "name")
            ref = single(parent, "template", "id")
            if (hash_of(parent) != "494C09F2" or len(ref) or not ref.get("id")
                    or ref.get("id") != template.get("id")):
                raise ValueError("invalid Domino template reference")
            append_object(entity, hash_of(parent))
        else:
            bindings = single(edit, "root")
            if not len(bindings):
                raise ValueError("missing script bindings")
            for binding in bindings:
                data = binding_xml(binding).hex().upper()
                rows.write(f"{INPUT}\tRoot\tAPPEND\t{data}\n")
    if pending:
        raise ValueError("incomplete script replacements")
