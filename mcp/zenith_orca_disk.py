"""Edit an Orca project or user preset on disk.

Used only when OrcaSlicer is not listening. The caller must check that again
immediately before replacing a file, so an open window is never overwritten.
"""

import json
import os
import tempfile
import zipfile
import xml.etree.ElementTree as ET

PROJECT_CONFIG = "Metadata/project_settings.config"
MODEL_CONFIG = "Metadata/model_settings.config"
LAYER_CONFIG = "Metadata/layer_config_ranges.xml"

PLATE_FILE_KEYS = {
    "curr_bed_type": "bed_type",
    "bed_type": "bed_type",
    "print_sequence": "print_sequence",
    "spiral_mode": "spiral_mode",
    "first_layer_print_sequence": "first_layer_print_sequence",
    "other_layers_print_sequence": "other_layers_print_sequence",
    "other_layers_print_sequence_nums": "other_layers_print_sequence_nums",
}

HEADER_KEYS = {"version", "name", "from", "inherits"}
GCODE_MARK = "gcode"


def _store_value(previous, text):
    stripped = text.strip()
    if stripped.startswith("[") or stripped.startswith("{"):
        try:
            return json.loads(stripped)
        except json.JSONDecodeError:
            pass
    if isinstance(previous, list):
        return [text]
    return text


def _text(value):
    if isinstance(value, str):
        return value
    if isinstance(value, bool):
        return "1" if value else "0"
    return json.dumps(value)


def _is_gcode(key):
    return GCODE_MARK in key


def _children(parent, tag):
    return [child for child in list(parent) if child.tag == tag]


def _meta(parent, key):
    for node in _children(parent, "metadata"):
        if node.get("key") == key:
            return node
    return None


def _set_meta(parent, key, value):
    node = _meta(parent, key)
    if value is None:
        if node is not None:
            parent.remove(node)
        return
    if node is None:
        node = ET.Element("metadata", {"key": key, "value": value})
        insert_at = len(list(parent))
        for index, child in enumerate(list(parent)):
            if child.tag in ("part", "object"):
                insert_at = index
                break
        parent.insert(insert_at, node)
    else:
        node.set("value", value)


def _object_nodes(root):
    return _children(root, "object")


def _plate_nodes(root):
    return _children(root, "plate")


def _parse_xml(data):
    return ET.fromstring(data)


def _xml_bytes(root):
    return b'<?xml version="1.0" encoding="UTF-8"?>\n' + ET.tostring(root, encoding="utf-8")


def _replace_zip(path, replacements):
    directory = os.path.dirname(path) or "."
    handle = tempfile.NamedTemporaryFile(delete=False, dir=directory, suffix=".3mf")
    temporary = handle.name
    handle.close()
    try:
        with zipfile.ZipFile(path, "r") as source, zipfile.ZipFile(temporary, "w") as target:
            names = set(source.namelist())
            for item in source.infolist():
                key = item.filename.replace("\\", "/")
                payload = replacements.get(key)
                if payload is None:
                    target.writestr(item, source.read(item.filename))
                else:
                    target.writestr(key, payload)
            for name, payload in replacements.items():
                if name not in names and name.replace("/", "\\") not in names:
                    target.writestr(name, payload)
        os.replace(temporary, path)
    finally:
        if os.path.exists(temporary):
            os.remove(temporary)


def _member(archive, wanted):
    names = archive.namelist()
    if wanted in names:
        return wanted
    alternate = wanted.replace("/", "\\")
    if alternate in names:
        return alternate
    return None


def _read_zip(path, name):
    with zipfile.ZipFile(path, "r") as archive:
        member = _member(archive, name)
        if member is None:
            return None
        return archive.read(member)


def _preset_family_fields(family, name):
    if family == "filament":
        return {"filament_settings_id": [name]}
    if family == "printer":
        return {"printer_settings_id": name}
    return {"print_settings_id": name}


def _save_preset_file(folder, family, name, inherits, values):
    sub = {"process": "process", "filament": "filament", "printer": "machine"}.get(family)
    if not sub:
        return {"ok": False, "error": "family must be process, filament, or printer"}
    if not name:
        return {"ok": False, "error": "name is required"}
    for key in values:
        if _is_gcode(key):
            return {"ok": False, "error": "gcode settings are not changed from this channel"}
    target_dir = os.path.join(folder, sub)
    os.makedirs(target_dir, exist_ok=True)
    path = os.path.join(target_dir, name + ".json")
    document = {
        "version": "2.3.0",
        "name": name,
        "from": "User",
        "inherits": inherits,
    }
    document.update(_preset_family_fields(family, name))
    for key, value in values.items():
        if key in HEADER_KEYS:
            continue
        document[key] = value if isinstance(value, list) else _store_value(None, _text(value))
    with open(path, "w", encoding="utf-8", newline="\n") as handle:
        json.dump(document, handle, ensure_ascii=False, indent=4)
        handle.write("\n")
    return {"ok": True, "file": path, "name": name, "inherits": inherits}


def _edit_preset_json(path, command, key, value):
    with open(path, "r", encoding="utf-8") as handle:
        document = json.load(handle)
    if not isinstance(document, dict):
        return {"ok": False, "error": "preset file is not a JSON object"}
    if command == "get":
        present = key in document and key not in HEADER_KEYS
        stored = document.get(key, "")
        rendered = stored if isinstance(stored, str) else json.dumps(stored)
        return {"ok": True, "value": rendered if present else "", "overridden": present}
    if _is_gcode(key):
        return {"ok": False, "error": "gcode settings are not changed from this channel"}
    if command == "erase":
        document.pop(key, None)
    else:
        document[key] = _store_value(document.get(key), _text(value))
    with open(path, "w", encoding="utf-8", newline="\n") as handle:
        json.dump(document, handle, ensure_ascii=False, indent=4)
        handle.write("\n")
    after = "" if command == "erase" else document[key]
    return {"ok": True, "before": "", "after": after if isinstance(after, str) else json.dumps(after)}


def _project_document(raw):
    if raw is None:
        return {}
    document = json.loads(raw.decode("utf-8"))
    return document if isinstance(document, dict) else {}


def _edit_project_json(path, command, key, value):
    raw = _read_zip(path, PROJECT_CONFIG)
    document = _project_document(raw)
    if command == "get":
        present = key in document
        stored = document.get(key, "")
        rendered = stored if isinstance(stored, str) else json.dumps(stored)
        return {"ok": True, "value": rendered if present else "", "overridden": present}
    if _is_gcode(key):
        return {"ok": False, "error": "gcode settings are not changed from this channel"}
    before = document.get(key, "")
    if command == "erase":
        document.pop(key, None)
        after = ""
    else:
        document[key] = _store_value(document.get(key), _text(value))
        after = document[key]
    payload = json.dumps(document, ensure_ascii=False, indent=4).encode("utf-8")
    _replace_zip(path, {PROJECT_CONFIG: payload})
    return {"ok": True, "before": before if isinstance(before, str) else json.dumps(before), "after": after if isinstance(after, str) else json.dumps(after)}


def _edit_model(path, command, level, key, object_index, volume_index, plate_index, z_min, z_max, value):
    if level == "plate":
        file_key = PLATE_FILE_KEYS.get(key)
        if not file_key:
            return {"ok": False, "error": "this plate key is only applied while OrcaSlicer is open"}
        key = file_key
    raw = _read_zip(path, MODEL_CONFIG if level != "layer" else LAYER_CONFIG)
    if raw is None:
        if command == "get":
            return {"ok": True, "value": "", "overridden": False}
        root = ET.Element("config" if level != "layer" else "objects")
    else:
        root = _parse_xml(raw)
    if level == "layer":
        return _edit_layer(path, root, command, key, object_index, z_min, z_max, value)
    if level == "plate":
        nodes = _plate_nodes(root)
        label = "plate"
    else:
        nodes = _object_nodes(root)
        label = "object"
    if object_index < 0 and level != "plate":
        return {"ok": False, "error": "object index is required"}
    index = plate_index if level == "plate" else object_index
    if index < 0 or index >= len(nodes):
        return {"ok": False, "error": label + " index is out of range"}
    parent = nodes[index]
    if level == "volume":
        parts = _children(parent, "part")
        if volume_index < 0 or volume_index >= len(parts):
            return {"ok": False, "error": "volume index is out of range"}
        parent = parts[volume_index]
    node = _meta(parent, key)
    if command == "get":
        return {"ok": True, "value": "" if node is None else node.get("value", ""), "overridden": node is not None}
    if _is_gcode(key):
        return {"ok": False, "error": "gcode settings are not changed from this channel"}
    before = "" if node is None else node.get("value", "")
    _set_meta(parent, key, None if command == "erase" else _text(value))
    _replace_zip(path, {MODEL_CONFIG: _xml_bytes(root)})
    return {"ok": True, "before": before, "after": "" if command == "erase" else _text(value)}


def _edit_layer(path, root, command, key, object_index, z_min, z_max, value):
    if object_index < 0:
        return {"ok": False, "error": "object index is required"}
    wanted_id = str(object_index + 1)
    parent = None
    for node in _children(root, "object"):
        if node.get("id") == wanted_id:
            parent = node
            break
    if parent is None and command != "get":
        parent = ET.SubElement(root, "object", {"id": wanted_id})
    chosen = None
    if parent is not None:
        for node in _children(parent, "range"):
            try:
                same = abs(float(node.get("min_z", "nan")) - z_min) < 1e-4 and abs(float(node.get("max_z", "nan")) - z_max) < 1e-4
            except ValueError:
                same = False
            if same:
                chosen = node
                break
    if command == "get":
        if chosen is None:
            return {"ok": True, "value": "", "overridden": False}
        for option in _children(chosen, "option"):
            if option.get("opt_key") == key:
                return {"ok": True, "value": option.text or "", "overridden": True}
        return {"ok": True, "value": "", "overridden": False}
    if _is_gcode(key):
        return {"ok": False, "error": "gcode settings are not changed from this channel"}
    if chosen is None:
        if command == "erase":
            return {"ok": True, "before": "", "after": "", "unchanged": True}
        chosen = ET.SubElement(parent, "range", {"min_z": str(z_min), "max_z": str(z_max)})
    option = None
    for item in _children(chosen, "option"):
        if item.get("opt_key") == key:
            option = item
            break
    before = "" if option is None else (option.text or "")
    if command == "erase":
        if option is not None:
            chosen.remove(option)
        if not _children(chosen, "option"):
            parent.remove(chosen)
        after = ""
    else:
        if option is None:
            option = ET.SubElement(chosen, "option", {"opt_key": key})
        option.text = _text(value)
        after = option.text
    if not _children(parent, "range"):
        root.remove(parent)
    _replace_zip(path, {LAYER_CONFIG: _xml_bytes(root)})
    return {"ok": True, "before": before, "after": after}


def _list_objects(path):
    raw = _read_zip(path, MODEL_CONFIG)
    if raw is None:
        return {"ok": True, "objects": [], "plates": []}
    root = _parse_xml(raw)
    objects = []
    for index, node in enumerate(_object_nodes(root)):
        name = _meta(node, "name")
        volumes = []
        for volume_index, part in enumerate(_children(node, "part")):
            part_name = _meta(part, "name")
            volumes.append({
                "index": volume_index,
                "name": "" if part_name is None else part_name.get("value", ""),
                "kind": part.get("subtype", ""),
            })
        objects.append({
            "index": index,
            "name": "" if name is None else name.get("value", ""),
            "volumes": volumes,
        })
    plates = []
    for index, node in enumerate(_plate_nodes(root)):
        name = _meta(node, "plater_name")
        plates.append({"index": index, "name": "" if name is None else name.get("value", "")})
    return {"ok": True, "objects": objects, "plates": plates}


def apply_disk(payload):
    path = payload.get("path") or ""
    command = payload.get("cmd") or ""
    if not path:
        return {"ok": False, "error": "path is required when OrcaSlicer is closed"}
    if command == "save_preset":
        values = payload.get("values") if isinstance(payload.get("values"), dict) else {}
        return _save_preset_file(path, payload.get("family", "process"), payload.get("name", ""), payload.get("inherits", ""), values)
    if not os.path.isfile(path):
        return {"ok": False, "error": "file was not found"}
    if path.lower().endswith(".json"):
        if command == "list_objects":
            return {"ok": False, "error": "a preset file has no objects"}
        return _edit_preset_json(path, command, payload.get("key", ""), payload.get("value", ""))
    if not path.lower().endswith(".3mf"):
        return {"ok": False, "error": "path must be a .3mf project or a .json preset"}
    if command == "list_objects":
        return _list_objects(path)
    level = payload.get("level", "global")
    key = payload.get("key", "")
    if not key and command in ("get", "set", "erase"):
        return {"ok": False, "error": "key is required"}
    if level == "global":
        return _edit_project_json(path, command, key, payload.get("value", ""))
    return _edit_model(
        path, command, level, key,
        int(payload.get("object", -1)),
        int(payload.get("volume", -1)),
        int(payload.get("plate", -1)),
        float(payload.get("z_min", 0)),
        float(payload.get("z_max", 0)),
        payload.get("value", ""),
    )
