"""MCP bridge for the Zenith config channel inside OrcaSlicer.

The slicer listens on 127.0.0.1:13620 and applies every change on its own UI
thread. This process only speaks MCP on stdin/stdout and forwards one JSON
line per call. Each line carries the token that the running slicer wrote to a
file only the current user can read.
"""

import json
import os
import socket
import sys
import time

from zenith_orca_disk import apply_disk

HOST = "127.0.0.1"
PORT = 13620

TOOLS = [
    {
        "name": "orca_ping",
        "description": "Check that the open OrcaSlicer is accepting configuration changes.",
        "inputSchema": {"type": "object", "properties": {}},
    },
    {
        "name": "orca_list_objects",
        "description": "List objects, parts, modifiers, height ranges, plates and filament slots. With Orca closed, pass path to a 3MF.",
        "inputSchema": {
            "type": "object",
            "properties": {"path": {"type": "string"}},
        },
    },
    {
        "name": "orca_get_setting",
        "description": "Read one setting. level is global, plate, object, volume, or layer. family is process, filament, or printer. Value text matches what Orca stores.",
        "inputSchema": {
            "type": "object",
            "properties": {
                "level": {"type": "string"},
                "family": {"type": "string"},
                "key": {"type": "string"},
                "object": {"type": "integer"},
                "volume": {"type": "integer"},
                "plate": {"type": "integer"},
                "slot": {"type": "integer"},
                "z_min": {"type": "number"},
                "z_max": {"type": "number"},
                "path": {"type": "string", "description": "3MF or preset JSON. Used only when OrcaSlicer is closed."},
            },
            "required": ["key"],
        },
    },
    {
        "name": "orca_set_setting",
        "description": "Change one setting in the open project. The value is the same text Orca stores.",
        "inputSchema": {
            "type": "object",
            "properties": {
                "level": {"type": "string"},
                "family": {"type": "string"},
                "key": {"type": "string"},
                "value": {"type": "string"},
                "object": {"type": "integer"},
                "volume": {"type": "integer"},
                "plate": {"type": "integer"},
                "slot": {"type": "integer"},
                "z_min": {"type": "number"},
                "z_max": {"type": "number"},
                "path": {"type": "string", "description": "3MF or preset JSON. Used only when OrcaSlicer is closed."},
            },
            "required": ["key", "value"],
        },
    },
    {
        "name": "orca_erase_setting",
        "description": "Remove an override so the setting falls back to the broader level.",
        "inputSchema": {
            "type": "object",
            "properties": {
                "level": {"type": "string"},
                "family": {"type": "string"},
                "key": {"type": "string"},
                "object": {"type": "integer"},
                "volume": {"type": "integer"},
                "plate": {"type": "integer"},
                "slot": {"type": "integer"},
                "z_min": {"type": "number"},
                "z_max": {"type": "number"},
                "path": {"type": "string", "description": "3MF or preset JSON. Used only when OrcaSlicer is closed."},
            },
            "required": ["key"],
        },
    },
    {
        "name": "orca_list_keys",
        "description": "List setting keys with type, unit, family and which levels accept them. Optional contains, family and level filters.",
        "inputSchema": {
            "type": "object",
            "properties": {
                "contains": {"type": "string"},
                "family": {"type": "string"},
                "level": {"type": "string"},
            },
        },
    },
    {
        "name": "orca_printer_info",
        "description": "Read the selected printer. Returns the preset name, model, nozzle diameter in millimeters, nozzle type, whether the frame is open, and whether it has air filtration, an auxiliary fan, or a heated chamber. Check this before changing temperatures or gcode.",
        "inputSchema": {"type": "object", "properties": {}},
    },
    {
        "name": "orca_list_presets",
        "description": "List visible process, filament or printer presets. Optional contains filter and limit.",
        "inputSchema": {
            "type": "object",
            "properties": {
                "family": {"type": "string"},
                "contains": {"type": "string"},
                "limit": {"type": "integer"},
            },
        },
    },
    {
        "name": "orca_open_project",
        "description": "Open a 3MF in the running OrcaSlicer. Unsaved project and preset edits are discarded and reported. Requires the window.",
        "inputSchema": {
            "type": "object",
            "properties": {"path": {"type": "string"}},
            "required": ["path"],
        },
    },
    {
        "name": "orca_select_preset",
        "description": "Switch the active process, filament, or printer preset. For filament, slot assigns that preset to a project slot. Requires the window.",
        "inputSchema": {
            "type": "object",
            "properties": {
                "family": {"type": "string"},
                "name": {"type": "string"},
                "slot": {"type": "integer"},
            },
            "required": ["name"],
        },
    },
    {
        "name": "orca_save_preset",
        "description": "Save the edited preset under a user name, inheriting its parent and storing only changed keys. Set rename true to change the current user preset's name and remove the previous name. With Orca closed, path is the user preset folder and values holds the changed keys.",
        "inputSchema": {
            "type": "object",
            "properties": {
                "family": {"type": "string"},
                "name": {"type": "string"},
                "inherits": {"type": "string"},
                "project": {"type": "boolean"},
                "rename": {"type": "boolean", "description": "Remove the previous user preset after saving under the new name."},
                "path": {"type": "string"},
                "values": {"type": "object"},
            },
            "required": ["name"],
        },
    },
    {
        "name": "orca_remove_preset",
        "description": "Delete a user preset from disk and from the open OrcaSlicer list. System presets cannot be removed. The previous name disappears from the filament, process, or printer selector.",
        "inputSchema": {
            "type": "object",
            "properties": {
                "family": {"type": "string"},
                "name": {"type": "string"},
            },
            "required": ["name"],
        },
    },
    {
        "name": "orca_slice",
        "description": "Slice the current plate in the open OrcaSlicer. Does not send anything to the printer. Returns whether slicing started, or the reason it did not.",
        "inputSchema": {
            "type": "object",
            "properties": {"restart": {"type": "boolean"}},
        },
    },
    {
        "name": "orca_slice_status",
        "description": "Read the current slice state. When finished, includes time, filament millimeters and weight in grams.",
        "inputSchema": {"type": "object", "properties": {}},
    },
    {
        "name": "orca_history",
        "description": "List assistant activity in this project session, including reads and other tool calls. Only entries with a before and after value can be reverted.",
        "inputSchema": {"type": "object", "properties": {}},
    },
    {
        "name": "orca_revert",
        "description": "Undo one assistant change by its history id.",
        "inputSchema": {
            "type": "object",
            "properties": {"change_id": {"type": "integer"}},
            "required": ["change_id"],
        },
    },
    {
        "name": "orca_revert_all",
        "description": "Undo every assistant change in this project session.",
        "inputSchema": {"type": "object", "properties": {}},
    },
]


def _token_path():
    # ZenithMcpChannel.hpp resolves the same path. Keep both in sync.
    if sys.platform == "win32":
        return os.path.join(os.environ.get("APPDATA", ""), "OrcaSlicer", "zenith_mcp_token")
    return os.path.join(os.path.expanduser("~"), ".zenith_orca_mcp_token")


def ask_once(payload):
    try:
        with socket.create_connection((HOST, PORT), timeout=120) as sock:
            # Read on every call: the token changes when OrcaSlicer restarts.
            try:
                with open(_token_path(), encoding="ascii") as file:
                    token = file.read().strip()
            except (OSError, UnicodeDecodeError) as exc:
                return {"ok": False, "error": f"could not read the OrcaSlicer access token ({exc})"}
            sock.sendall((json.dumps({**payload, "token": token}) + "\n").encode("utf-8"))
            data = b""
            while b"\n" not in data:
                chunk = sock.recv(65536)
                if not chunk:
                    break
                data += chunk
    except OSError as exc:
        return {"ok": False, "error": f"OrcaSlicer is not listening on {HOST}:{PORT} ({exc})"}
    line = data.split(b"\n", 1)[0]
    try:
        return json.loads(line.decode("utf-8"))
    except json.JSONDecodeError:
        return {"ok": False, "error": "OrcaSlicer returned a response that is not JSON"}


def ask_orca(payload):
    result = {"ok": False, "error": "no response"}
    for _ in range(8):
        result = ask_once(payload)
        if not result.get("retry"):
            break
        time.sleep(0.1)
    if result.get("ok") is False and "not listening" in str(result.get("error", "")) and payload.get("path") and payload.get("cmd") in {"get", "set", "erase", "list_objects", "save_preset"}:
        if _port_open():
            return {"ok": False, "error": "OrcaSlicer is open, so this file is left untouched"}
        return apply_disk(payload)
    return result


def _port_open():
    try:
        with socket.create_connection((HOST, PORT), timeout=0.3):
            return True
    except OSError:
        return False


def write_message(payload):
    body = json.dumps(payload, ensure_ascii=False).encode("utf-8")
    sys.stdout.buffer.write(body + b"\n")
    sys.stdout.buffer.flush()


def reply(message_id, result):
    write_message({"jsonrpc": "2.0", "id": message_id, "result": result})


def reply_error(message_id, text):
    write_message({
        "jsonrpc": "2.0",
        "id": message_id,
        "error": {"code": -32000, "message": text},
    })


def read_message():
    while True:
        line = sys.stdin.buffer.readline()
        if line == b"":
            return None
        stripped = line.strip()
        if not stripped:
            continue
        if stripped.lower().startswith(b"content-length:"):
            headers = {"content-length": stripped.split(b":", 1)[1].strip().decode("ascii")}
            while True:
                extra = sys.stdin.buffer.readline()
                if extra in (b"", b"\n", b"\r\n"):
                    break
                key, value = extra.decode("ascii").split(":", 1)
                headers[key.strip().lower()] = value.strip()
            length = int(headers.get("content-length", "0"))
            if length <= 0:
                continue
            return json.loads(sys.stdin.buffer.read(length).decode("utf-8"))
        return json.loads(stripped.decode("utf-8"))


def on_request(message):
    method = message.get("method", "")
    message_id = message.get("id")
    if method == "initialize":
        params = message.get("params") or {}
        reply(message_id, {
            "protocolVersion": params.get("protocolVersion") or "2025-03-26",
            "capabilities": {"tools": {}},
            "serverInfo": {"name": "zenith-orca-config", "version": "0.1.0"},
        })
        return
    if method == "ping" and message_id is not None:
        reply(message_id, {})
        return
    if method == "tools/list":
        reply(message_id, {"tools": TOOLS})
        return
    if method == "tools/call":
        params = message.get("params") or {}
        name = params.get("name", "")
        arguments = params.get("arguments") or {}
        command = {
            "orca_ping": "ping",
            "orca_list_objects": "list_objects",
            "orca_list_keys": "list_keys",
            "orca_printer_info": "printer_info",
            "orca_list_presets": "list_presets",
            "orca_open_project": "open_project",
            "orca_select_preset": "select_preset",
            "orca_save_preset": "save_preset",
            "orca_remove_preset": "remove_preset",
            "orca_get_setting": "get",
            "orca_set_setting": "set",
            "orca_erase_setting": "erase",
            "orca_slice": "slice",
            "orca_slice_status": "slice_status",
            "orca_history": "history",
            "orca_revert": "revert",
            "orca_revert_all": "revert_all",
        }.get(name)
        if not command:
            reply_error(message_id, f"unknown tool {name}")
            return
        payload = {"cmd": command, **arguments}
        if "change_id" in arguments:
            payload["change_id"] = arguments["change_id"]
        result = ask_orca(payload)
        reply(message_id, {"content": [{"type": "text", "text": json.dumps(result, ensure_ascii=False)}]})
        return
    if message_id is not None:
        reply_error(message_id, f"unsupported method {method}")


def main():
    while True:
        try:
            message = read_message()
        except Exception as exc:
            sys.stderr.write(f"zenith-orca read error: {exc}\n")
            sys.stderr.flush()
            return
        if message is None:
            return
        if "method" not in message:
            continue
        try:
            on_request(message)
        except Exception as exc:
            sys.stderr.write(f"zenith-orca error: {exc}\n")
            sys.stderr.flush()
            message_id = message.get("id")
            if message_id is not None:
                reply_error(message_id, str(exc))


if __name__ == "__main__":
    main()
