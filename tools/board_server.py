#!/usr/bin/env python3
"""PaperColor Lab LAN status-board editor and atomic publishing server (stdlib only).

Features:
1. Preserves static file serving for the device (GET /manifest.json,
   /status-board.json, /wallpaper.jpg).
2. Serves a responsive 3-page editor (Today / Project / Journal) with
   approximate 400x600 single-screen previews (GET /).
3. Publishes atomically in strict order:
   write temp payload + fsync -> os.replace status-board.json ->
   increment revision -> write temp manifest + fsync -> os.replace manifest.json.
   This guarantees the device never fetches a partial payload or a bumped
   revision pointing to stale data.
"""

from __future__ import annotations

import argparse
import copy
import hashlib
import json
import mimetypes
import os
import socket
import sys
import threading
import time
from http import HTTPStatus
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from typing import Any
from urllib.parse import urlsplit

MAX_STATUS_BOARD_BYTES = 32 * 1024  # Matches firmware/firmware_config.h 32 KiB limit
MAX_WALLPAPER_BYTES = 128 * 1024  # Matches firmware/firmware_config.h 128 KiB limit
RESOURCE_MAX_BYTES = {
    "statusBoard": MAX_STATUS_BOARD_BYTES,
    "wallpaper": MAX_WALLPAPER_BYTES,
}
MAX_REQUEST_BODY_BYTES = 64 * 1024
UINT32_MAX = 0xFFFFFFFF
VALID_PROJECT_PROGRESS = ("Todo", "Doing", "Checking", "Done")
HEX_LOWER = frozenset("0123456789abcdef")

WRITE_LOCK = threading.Lock()


class ValidationError(ValueError):
    """Raised when request payload or on-disk data contract validation fails."""


class ConflictError(RuntimeError):
    """Raised when expectedRevision does not match the on-disk manifest revision."""

    def __init__(self, current_revision: int) -> None:
        super().__init__(
            f"Revision conflict: disk is at rev {current_revision}; reload before publishing"
        )
        self.current_revision = current_revision


def normalize_newlines(text: str) -> str:
    return text.replace("\r\n", "\n").replace("\r", "\n")


def is_valid_uint32_pos(value: Any) -> bool:
    return isinstance(value, int) and not isinstance(value, bool) and 1 <= value <= UINT32_MAX


def is_valid_sha256_hex(value: Any) -> bool:
    return isinstance(value, str) and len(value) == 64 and all(ch in HEX_LOWER for ch in value)


def compute_bytes_sha256(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def validate_manifest(manifest: Any) -> dict[str, Any]:
    if not isinstance(manifest, dict):
        raise ValidationError("manifest.json root must be a JSON object")
    epoch = manifest.get("epoch")
    if not is_valid_uint32_pos(epoch):
        raise ValidationError("manifest.json top-level 'epoch' must be a uint32 >= 1")
    resources = manifest.get("resources")
    if not isinstance(resources, dict):
        raise ValidationError("manifest.json missing 'resources' object")

    for name in ("statusBoard", "wallpaper"):
        res = resources.get(name)
        if not isinstance(res, dict):
            raise ValidationError(f"manifest.json missing resources.{name}")
        rev = res.get("revision")
        if not is_valid_uint32_pos(rev):
            raise ValidationError(
                f"manifest.json resources.{name}.revision must be a uint32 >= 1"
            )
        path = res.get("path")
        if not isinstance(path, str) or len(path) < 2 or not path.startswith("/"):
            raise ValidationError(
                f"manifest.json resources.{name}.path must be a non-empty string starting with '/'"
            )
        size = res.get("size")
        max_bytes = RESOURCE_MAX_BYTES[name]
        if not isinstance(size, int) or isinstance(size, bool) or size < 1 or size > max_bytes:
            raise ValidationError(
                f"manifest.json resources.{name}.size must be an integer in 1..{max_bytes}"
            )
        sha256 = res.get("sha256")
        if not is_valid_sha256_hex(sha256):
            raise ValidationError(
                f"manifest.json resources.{name}.sha256 must be a 64-char lowercase hex string"
            )
    return manifest


def validate_today_items(items: Any) -> list[dict[str, Any]]:
    if not isinstance(items, list):
        raise ValidationError("'today' must be an array")

    normalized: list[dict[str, Any]] = []
    for idx, item in enumerate(items):
        if not isinstance(item, dict):
            raise ValidationError(f"today[{idx}] must be an object")
        task = item.get("task")
        done = item.get("done")
        if not isinstance(task, str):
            raise ValidationError(f"today[{idx}].task must be a string")
        if not isinstance(done, bool):
            raise ValidationError(f"today[{idx}].done must be a boolean")
        normalized.append(
            {
                "task": normalize_newlines(task),
                "done": done,
            }
        )
    return normalized


def validate_project_items(items: Any) -> list[dict[str, Any]]:
    """Validate project items against firmware/board_data.cpp strict schema."""
    if not isinstance(items, list):
        raise ValidationError("'project' must be an array")

    normalized: list[dict[str, Any]] = []
    for idx, item in enumerate(items):
        if not isinstance(item, dict):
            raise ValidationError(f"project[{idx}] must be an object")

        title = item.get("title")
        progress = item.get("progress")
        next_action = item.get("nextAction")
        if not isinstance(title, str):
            raise ValidationError(f"project[{idx}].title must be a string")
        if not isinstance(progress, str) or progress not in VALID_PROJECT_PROGRESS:
            raise ValidationError(
                f"project[{idx}].progress must be one of {', '.join(VALID_PROJECT_PROGRESS)}"
            )
        if not isinstance(next_action, str):
            raise ValidationError(f"project[{idx}].nextAction must be a string")

        raw_notes = item.get("notes")
        if raw_notes is not None and not isinstance(raw_notes, str):
            raise ValidationError(f"project[{idx}].notes must be a string")
        notes = normalize_newlines(raw_notes) if isinstance(raw_notes, str) else ""

        raw_subtasks = item.get("subTasks")
        if raw_subtasks is not None and not isinstance(raw_subtasks, list):
            raise ValidationError(f"project[{idx}].subTasks must be an array")

        subtasks: list[dict[str, Any]] = []
        if isinstance(raw_subtasks, list):
            for s_idx, sub in enumerate(raw_subtasks):
                if not isinstance(sub, dict):
                    raise ValidationError(f"project[{idx}].subTasks[{s_idx}] must be an object")
                s_task = sub.get("task")
                s_done = sub.get("done")
                if not isinstance(s_task, str):
                    raise ValidationError(
                        f"project[{idx}].subTasks[{s_idx}].task must be a string"
                    )
                if not isinstance(s_done, bool):
                    raise ValidationError(
                        f"project[{idx}].subTasks[{s_idx}].done must be a boolean"
                    )
                subtasks.append(
                    {
                        "task": normalize_newlines(s_task),
                        "done": s_done,
                    }
                )

        entry: dict[str, Any] = {
            "title": normalize_newlines(title).replace("\n", " "),
            "progress": progress,
            "nextAction": normalize_newlines(next_action),
        }
        if subtasks:
            entry["subTasks"] = subtasks
        if notes:
            entry["notes"] = notes
        normalized.append(entry)

    return normalized


def validate_journal_items(items: Any) -> list[dict[str, str]]:
    if not isinstance(items, list):
        raise ValidationError("'journal' must be an array")

    normalized: list[dict[str, str]] = []
    for idx, item in enumerate(items):
        if not isinstance(item, dict):
            raise ValidationError(f"journal[{idx}] must be an object")
        catalogue = item.get("catalogue")
        text = item.get("text")
        if not isinstance(catalogue, str):
            raise ValidationError(f"journal[{idx}].catalogue must be a string")
        if not isinstance(text, str):
            raise ValidationError(f"journal[{idx}].text must be a string")
        normalized.append(
            {
                "catalogue": normalize_newlines(catalogue).replace("\n", " "),
                "text": normalize_newlines(text),
            }
        )
    return normalized


def validate_status_board_base(board: Any) -> dict[str, Any]:
    if not isinstance(board, dict):
        raise ValidationError("status-board.json root must be a JSON object")
    for key in ("today", "project", "journal"):
        if not isinstance(board.get(key), list):
            raise ValidationError(f"status-board.json missing array field '{key}'")
    validate_today_items(board["today"])
    validate_project_items(board["project"])
    validate_journal_items(board["journal"])
    return board


def read_json_file(path: Path) -> Any:
    try:
        raw = path.read_text(encoding="utf-8")
    except FileNotFoundError as exc:
        raise ValidationError(f"Missing data file: {path.name}") from exc
    except OSError as exc:
        raise ValidationError(f"Failed to read {path.name}: {exc}") from exc
    try:
        return json.loads(raw)
    except json.JSONDecodeError as exc:
        raise ValidationError(f"Invalid JSON in {path.name}: {exc}") from exc


def resolve_resource_file(data_dir: Path, resource_path: str) -> Path:
    """Safely resolve a manifest '/filename' path to a single file inside data_dir."""
    rel = resource_path.lstrip("/")
    if not rel or "/" in rel or "\\" in rel or rel in (".", ".."):
        raise ValidationError(f"Unsupported resource path: {resource_path}")
    return data_dir / rel


def atomic_write_bytes(target_path: Path, data: bytes) -> None:
    """Write to a same-volume .tmp file, fsync, and replace atomically."""
    tmp_path = target_path.with_name(f"{target_path.name}.tmp")
    try:
        with open(tmp_path, "wb") as f:
            f.write(data)
            f.flush()
            os.fsync(f.fileno())

        # Retry briefly on Windows if a concurrent device GET holds a transient read lock
        last_err: OSError | None = None
        for attempt in range(4):
            try:
                os.replace(tmp_path, target_path)
                last_err = None
                break
            except PermissionError as exc:
                last_err = exc
                if attempt < 3:
                    time.sleep(0.02)
        if last_err is not None:
            raise last_err
    except Exception:
        try:
            if tmp_path.exists():
                tmp_path.unlink()
        except OSError:
            pass
        raise


def sync_manifest_metadata(data_dir: Path, bump_epoch: bool = False) -> dict[str, Any]:
    """Recompute size and sha256 from on-disk payload files and ensure top-level epoch."""
    with WRITE_LOCK:
        manifest_path = data_dir / "manifest.json"
        raw_manifest = read_json_file(manifest_path)
        if not isinstance(raw_manifest, dict) or not isinstance(raw_manifest.get("resources"), dict):
            raise ValidationError("manifest.json missing root object or 'resources'")

        current_epoch = raw_manifest.get("epoch", 1)
        if not is_valid_uint32_pos(current_epoch):
            raise ValidationError("manifest.json 'epoch' must be a uint32 >= 1")
        if bump_epoch:
            if current_epoch >= UINT32_MAX:
                raise ValidationError("manifest.json 'epoch' reached uint32_t max")
            current_epoch += 1

        new_resources: dict[str, Any] = {}
        for name in ("statusBoard", "wallpaper"):
            res = raw_manifest["resources"].get(name)
            if not isinstance(res, dict):
                raise ValidationError(f"manifest.json missing resources.{name}")
            rev = res.get("revision")
            if not is_valid_uint32_pos(rev):
                raise ValidationError(f"manifest.json resources.{name}.revision must be a uint32 >= 1")
            path_str = res.get("path")
            if not isinstance(path_str, str) or len(path_str) < 2 or not path_str.startswith("/"):
                raise ValidationError(
                    f"manifest.json resources.{name}.path must be a non-empty string starting with '/'"
                )
            file_path = resolve_resource_file(data_dir, path_str)
            if not file_path.is_file():
                raise ValidationError(f"Payload file missing for {name}: {file_path.name}")
            data = file_path.read_bytes()
            max_bytes = RESOURCE_MAX_BYTES[name]
            if len(data) < 1 or len(data) > max_bytes:
                raise ValidationError(
                    f"{file_path.name} size ({len(data)} B) out of range (1..{max_bytes} B)"
                )
            new_resources[name] = {
                "revision": rev,
                "path": path_str,
                "size": len(data),
                "sha256": compute_bytes_sha256(data),
            }

        new_manifest = {
            "epoch": current_epoch,
            "resources": new_resources,
        }
        validate_manifest(new_manifest)
        manifest_bytes = (json.dumps(new_manifest, ensure_ascii=False, indent=2) + "\n").encode("utf-8")
        atomic_write_bytes(manifest_path, manifest_bytes)
        return new_manifest


def load_board_state(data_dir: Path) -> dict[str, Any]:
    manifest_path = data_dir / "manifest.json"
    manifest = validate_manifest(read_json_file(manifest_path))
    status_res = manifest["resources"]["statusBoard"]
    wall_res = manifest["resources"]["wallpaper"]
    status_path = resolve_resource_file(data_dir, status_res["path"])
    raw_bytes = status_path.read_bytes()
    board = validate_status_board_base(json.loads(raw_bytes.decode("utf-8")))

    projects_for_ui = []
    for item in validate_project_items(board["project"]):
        projects_for_ui.append(
            {
                "title": item["title"],
                "progress": item["progress"],
                "nextAction": item["nextAction"],
                "subTasks": item.get("subTasks", []),
                "notes": item.get("notes", ""),
            }
        )

    return {
        "epoch": manifest["epoch"],
        "statusBoardRevision": status_res["revision"],
        "statusBoardSize": status_res["size"],
        "statusBoardSha256": status_res["sha256"],
        "wallpaperRevision": wall_res["revision"],
        "wallpaperSize": wall_res["size"],
        "wallpaperSha256": wall_res["sha256"],
        "statusBoardPath": status_res["path"],
        "today": validate_today_items(board["today"]),
        "project": projects_for_ui,
        "journal": validate_journal_items(board["journal"]),
        "todayCount": len(board["today"]),
        "projectCount": len(board["project"]),
        "journalCount": len(board["journal"]),
        "payloadBytes": len(raw_bytes),
        "maxBytes": MAX_STATUS_BOARD_BYTES,
    }


def publish_board_sections(
    data_dir: Path,
    updates: dict[str, Any],
    expected_revision: int | None = None,
) -> dict[str, Any]:
    """Atomically publish one or more board sections: payload first, manifest last."""
    if not isinstance(updates, dict) or not updates:
        raise ValidationError("No board sections provided for publishing")

    allowed_keys = {"today", "project", "journal"}
    unknown = set(updates.keys()) - allowed_keys
    if unknown:
        raise ValidationError(f"Unsupported board section(s): {', '.join(sorted(unknown))}")

    normalized_updates: dict[str, Any] = {}
    if "today" in updates:
        normalized_updates["today"] = validate_today_items(updates["today"])
    if "project" in updates:
        normalized_updates["project"] = validate_project_items(updates["project"])
    if "journal" in updates:
        normalized_updates["journal"] = validate_journal_items(updates["journal"])

    with WRITE_LOCK:
        manifest_path = data_dir / "manifest.json"
        manifest = validate_manifest(read_json_file(manifest_path))
        status_res = manifest["resources"]["statusBoard"]
        current_rev: int = status_res["revision"]
        status_path = resolve_resource_file(data_dir, status_res["path"])

        if expected_revision is not None:
            if (
                not isinstance(expected_revision, int)
                or isinstance(expected_revision, bool)
                or expected_revision != current_rev
            ):
                raise ConflictError(current_rev)

        board = validate_status_board_base(read_json_file(status_path))
        current_normalized = {
            "today": validate_today_items(board["today"]),
            "project": validate_project_items(board["project"]),
            "journal": validate_journal_items(board["journal"]),
        }

        # Idempotency check: skip disk write and revision bump when all submitted sections match
        changed_sections = [
            key for key, value in normalized_updates.items() if current_normalized[key] != value
        ]
        if not changed_sections:
            existing_bytes = len(status_path.read_bytes())
            return {
                "changed": False,
                "changedSections": [],
                "revision": current_rev,
                "payloadBytes": existing_bytes,
                "maxBytes": MAX_STATUS_BOARD_BYTES,
                "message": "No changes detected; revision unchanged",
            }

        # Build updated board preserving untouched sections
        new_board = copy.deepcopy(board)
        for key, value in normalized_updates.items():
            new_board[key] = value
        board_bytes = (json.dumps(new_board, ensure_ascii=False, indent=2) + "\n").encode("utf-8")

        if len(board_bytes) > MAX_STATUS_BOARD_BYTES:
            raise ValidationError(
                f"status-board.json UTF-8 size ({len(board_bytes)} B) exceeds firmware limit ({MAX_STATUS_BOARD_BYTES} B)"
            )

        if current_rev >= UINT32_MAX:
            raise ValidationError("statusBoard.revision reached uint32_t max")

        new_rev = current_rev + 1
        board_sha256 = compute_bytes_sha256(board_bytes)
        new_manifest = copy.deepcopy(manifest)
        new_manifest["resources"]["statusBoard"]["revision"] = new_rev
        new_manifest["resources"]["statusBoard"]["size"] = len(board_bytes)
        new_manifest["resources"]["statusBoard"]["sha256"] = board_sha256
        manifest_bytes = (json.dumps(new_manifest, ensure_ascii=False, indent=2) + "\n").encode("utf-8")

        # Phase 1: atomically replace payload file status-board.json
        atomic_write_bytes(status_path, board_bytes)

        # Phase 2: atomically update single source of truth manifest.json (only after Phase 1 succeeds)
        atomic_write_bytes(manifest_path, manifest_bytes)

        return {
            "changed": True,
            "changedSections": changed_sections,
            "epoch": new_manifest["epoch"],
            "revision": new_rev,
            "payloadBytes": len(board_bytes),
            "sha256": board_sha256,
            "maxBytes": MAX_STATUS_BOARD_BYTES,
            "message": "Published, waiting for device sync",
        }


def publish_today(
    data_dir: Path,
    incoming_today: Any,
    expected_revision: int | None = None,
) -> dict[str, Any]:
    return publish_board_sections(data_dir, {"today": incoming_today}, expected_revision=expected_revision)


def publish_project(
    data_dir: Path,
    incoming_project: Any,
    expected_revision: int | None = None,
) -> dict[str, Any]:
    return publish_board_sections(data_dir, {"project": incoming_project}, expected_revision=expected_revision)


def publish_journal(
    data_dir: Path,
    incoming_journal: Any,
    expected_revision: int | None = None,
) -> dict[str, Any]:
    return publish_board_sections(data_dir, {"journal": incoming_journal}, expected_revision=expected_revision)


EDITOR_HTML = r"""<!doctype html>
<html lang="en">
<head>
  <meta charset="utf-8" />
  <meta name="viewport" content="width=device-width, initial-scale=1, viewport-fit=cover" />
  <title>PaperColor Board Publisher</title>
  <style>
    :root {
      --bg: #f4f5f7;
      --card: #ffffff;
      --text: #1c1f23;
      --muted: #606770;
      --border: #dcdfe4;
      --accent: #1d4ed8;
      --accent-hover: #1e40af;
      --accent-soft: #eff6ff;
      --danger: #b91c1c;
      --warn-bg: #fef3c7;
      --warn-text: #92400e;
      --ok-bg: #dcfce7;
      --ok-text: #166534;
      --err-bg: #fee2e2;
      --err-text: #991b1b;
    }
    * { box-sizing: border-box; }
    body {
      margin: 0;
      padding: 14px 12px 92px;
      font-family: -apple-system, BlinkMacSystemFont, "Segoe UI", "PingFang SC", "Microsoft YaHei", sans-serif;
      background: var(--bg);
      color: var(--text);
      line-height: 1.45;
    }
    .shell {
      max-width: 1120px;
      margin: 0 auto;
      display: grid;
      grid-template-columns: 1fr;
      gap: 12px;
    }
    @media (min-width: 900px) {
      .shell {
        grid-template-columns: 184px 1fr;
        align-items: start;
      }
    }
    .sidebar {
      background: var(--card);
      border: 1px solid var(--border);
      border-radius: 10px;
      padding: 8px;
      display: flex;
      flex-direction: row;
      gap: 6px;
      overflow-x: auto;
    }
    @media (min-width: 900px) {
      .sidebar {
        flex-direction: column;
        position: sticky;
        top: 14px;
      }
    }
    .nav-label {
      display: none;
      font-size: 11px;
      font-weight: 600;
      text-transform: uppercase;
      letter-spacing: 0.04em;
      color: var(--muted);
      padding: 4px 8px 2px;
    }
    @media (min-width: 900px) {
      .nav-label { display: block; }
    }
    .nav-btn {
      flex: 1 0 auto;
      display: flex;
      align-items: center;
      justify-content: space-between;
      gap: 8px;
      padding: 9px 12px;
      border-radius: 8px;
      border: 1px solid transparent;
      background: transparent;
      color: var(--text);
      font-size: 14px;
      font-weight: 500;
      text-align: left;
      cursor: pointer;
    }
    .nav-btn:hover {
      background: #f3f4f6;
    }
    .nav-btn.active {
      background: var(--accent-soft);
      border-color: #bfdbfe;
      color: var(--accent);
      font-weight: 600;
    }
    .nav-badge {
      font-size: 11px;
      color: var(--muted);
      display: inline-flex;
      align-items: center;
      gap: 5px;
    }
    .dirty-dot {
      width: 7px;
      height: 7px;
      border-radius: 50%;
      background: #d97706;
      display: none;
    }
    .dirty-dot.show { display: inline-block; }
    .main {
      min-width: 0;
    }
    header {
      background: var(--card);
      border: 1px solid var(--border);
      border-radius: 10px;
      padding: 12px 14px;
      margin-bottom: 12px;
    }
    .header-top {
      display: flex;
      align-items: center;
      justify-content: space-between;
      gap: 8px;
      flex-wrap: wrap;
    }
    h1 {
      font-size: 18px;
      margin: 0;
    }
    .meta {
      margin-top: 6px;
      font-size: 13px;
      color: var(--muted);
      display: flex;
      flex-wrap: wrap;
      gap: 10px;
    }
    .grid {
      display: grid;
      grid-template-columns: 1fr;
      gap: 12px;
    }
    @media (min-width: 820px) {
      .grid {
        grid-template-columns: 1.12fr 424px;
        align-items: start;
      }
    }
    .panel {
      background: var(--card);
      border: 1px solid var(--border);
      border-radius: 10px;
      padding: 12px;
    }
    .panel-title {
      font-size: 15px;
      font-weight: 600;
      margin: 0 0 10px;
      display: flex;
      align-items: center;
      justify-content: space-between;
    }
    .entry {
      border: 1px solid var(--border);
      border-radius: 8px;
      padding: 10px;
      margin-bottom: 10px;
      background: #fafafa;
    }
    .entry-head {
      display: flex;
      align-items: center;
      justify-content: space-between;
      gap: 6px;
      margin-bottom: 8px;
    }
    .entry-idx {
      font-size: 13px;
      font-weight: 600;
      color: var(--muted);
    }
    .entry-actions {
      display: flex;
      gap: 6px;
    }
    label {
      display: block;
      font-size: 12px;
      color: var(--muted);
      margin-bottom: 4px;
    }
    .check-row {
      display: flex;
      align-items: center;
      gap: 8px;
      margin-bottom: 8px;
      font-size: 14px;
      color: var(--text);
      cursor: pointer;
    }
    .check-row input[type="checkbox"] {
      width: 18px;
      height: 18px;
      margin: 0;
    }
    input[type="text"], textarea, select {
      width: 100%;
      border: 1px solid var(--border);
      border-radius: 6px;
      padding: 8px 10px;
      font-size: 15px;
      font-family: inherit;
      background: #fff;
      color: var(--text);
    }
    input[type="text"], select {
      margin-bottom: 8px;
    }
    textarea {
      min-height: 76px;
      resize: vertical;
      margin-bottom: 8px;
    }
    .subtasks-box {
      border: 1px dashed var(--border);
      border-radius: 6px;
      padding: 8px;
      margin: 4px 0 10px;
      background: #fff;
    }
    .subtask-row {
      display: flex;
      align-items: center;
      gap: 6px;
      margin-bottom: 6px;
    }
    .subtask-row input[type="checkbox"] {
      width: 18px;
      height: 18px;
      flex: 0 0 auto;
    }
    .subtask-row input[type="text"] {
      margin-bottom: 0;
      padding: 6px 8px;
      font-size: 14px;
      flex: 1 1 auto;
      min-width: 0;
    }
    button {
      border: 1px solid var(--border);
      background: #fff;
      color: var(--text);
      border-radius: 6px;
      padding: 6px 10px;
      font-size: 13px;
      cursor: pointer;
      touch-action: manipulation;
    }
    button:disabled {
      opacity: 0.45;
      cursor: not-allowed;
    }
    .btn-sm {
      padding: 4px 8px;
      font-size: 12px;
    }
    .btn-danger {
      color: var(--danger);
      border-color: #fecaca;
    }
    .btn-primary {
      background: var(--accent);
      border-color: var(--accent);
      color: #fff;
      font-size: 15px;
      font-weight: 600;
      padding: 10px 16px;
    }
    .btn-primary:hover:not(:disabled) {
      background: var(--accent-hover);
    }
    .btn-add {
      width: 100%;
      padding: 9px;
      font-size: 14px;
      border-style: dashed;
    }
    .preview-box {
      display: flex;
      flex-direction: column;
      align-items: center;
    }
    canvas#epdPreview {
      width: 100%;
      max-width: 400px;
      height: auto;
      aspect-ratio: 400 / 600;
      border: 2px solid #222;
      background: #fff;
      display: block;
    }
    .note {
      width: 100%;
      font-size: 12px;
      color: var(--muted);
      margin-top: 8px;
    }
    .banner {
      width: 100%;
      border-radius: 6px;
      padding: 8px 10px;
      font-size: 13px;
      margin-bottom: 10px;
      white-space: pre-line;
    }
    .banner.ok { background: var(--ok-bg); color: var(--ok-text); }
    .banner.warn { background: var(--warn-bg); color: var(--warn-text); }
    .banner.err { background: var(--err-bg); color: var(--err-text); }
    .footer-bar {
      position: fixed;
      left: 0;
      right: 0;
      bottom: 0;
      background: rgba(255, 255, 255, 0.96);
      border-top: 1px solid var(--border);
      padding: 10px 12px;
      z-index: 20;
    }
    .footer-inner {
      max-width: 1120px;
      margin: 0 auto;
      display: flex;
      align-items: center;
      justify-content: space-between;
      gap: 10px;
    }
    .status-text {
      font-size: 13px;
      color: var(--muted);
      flex: 1;
      min-width: 0;
    }
    .status-text.ok { color: var(--ok-text); font-weight: 600; }
    .status-text.err { color: var(--err-text); font-weight: 600; }
  </style>
</head>
<body>
  <div class="shell">
    <nav class="sidebar" aria-label="Board Pages">
      <div class="nav-label">Pages</div>
      <button id="nav-today" type="button" class="nav-btn active">
        <span>1. Today</span>
        <span class="nav-badge"><span id="dot-today" class="dirty-dot"></span><span id="nav-count-today">0</span></span>
      </button>
      <button id="nav-project" type="button" class="nav-btn">
        <span>2. Project</span>
        <span class="nav-badge"><span id="dot-project" class="dirty-dot"></span><span id="nav-count-project">0</span></span>
      </button>
      <button id="nav-journal" type="button" class="nav-btn">
        <span>3. Journal</span>
        <span class="nav-badge"><span id="dot-journal" class="dirty-dot"></span><span id="nav-count-journal">0</span></span>
      </button>
    </nav>

    <div class="main">
      <header>
        <div class="header-top">
          <h1>PaperColor Board Publisher</h1>
          <button id="reloadBtn" type="button">Reload</button>
        </div>
        <div class="meta">
          <span>Epoch: <strong id="epochText">-</strong></span>
          <span>Revision: <strong id="revText">-</strong></span>
          <span>Payload Size: <strong id="sizeText">-</strong></span>
          <span>Wallpaper: untouched (static serve only)</span>
        </div>
      </header>

      <div class="grid">
        <section class="panel">
          <div class="panel-title">
            <span id="editorHeading">Today Tasks</span>
            <span id="countText" style="font-size:12px;color:var(--muted);">0 items</span>
          </div>
          <div id="entries"></div>
          <button id="addBtn" type="button" class="btn-add">+ Add Task</button>
        </section>

        <section class="panel">
          <div class="panel-title">
            <span id="previewHeading">400 x 600 Preview (Today)</span>
            <span style="font-size:12px;color:var(--muted);">efontCN_24 approx.</span>
          </div>
          <div id="previewBanner" class="banner ok">Loading...</div>
          <div class="preview-box">
            <canvas id="epdPreview" width="400" height="600"></canvas>
            <div class="note" id="previewNote"></div>
          </div>
        </section>
      </div>
    </div>
  </div>

  <div class="footer-bar">
    <div class="footer-inner">
      <div id="publishStatus" class="status-text">Ready</div>
      <button id="publishBtn" type="button" class="btn-primary">Publish</button>
    </div>
  </div>

  <script>
    const EPD_W = 400;
    const EPD_H = 600;
    const LINE_HEIGHT = 32;
    const BOTTOM_LIMIT = EPD_H - 40; // 560 px
    const MAX_BYTES = 32768;
    const PROGRESS_OPTIONS = ["Todo", "Doing", "Checking", "Done"];

    // Device UI Chinese headings rendered by firmware/display_ui.cpp ProjectPage()
    const LBL_CURRENT_PROJECT = "\u5f53\u524d\u9879\u76ee\uff1a";
    const LBL_NEXT_ACTION = "\u4e0b\u4e00\u6b65\uff1a";
    const LBL_SUBTASKS = "\u5b50\u4efb\u52a1\uff1a";
    const LBL_NOTES = "\u5907\u6ce8\uff1a";

    let state = {
      activePage: "today",
      revision: null,
      today: [],
      project: [],
      journal: [],
      savedTodayJson: "[]",
      savedProjectJson: "[]",
      savedJournalJson: "[]",
      publishing: false,
    };

    const entriesEl = document.getElementById("entries");
    const epochTextEl = document.getElementById("epochText");
    const revTextEl = document.getElementById("revText");
    const sizeTextEl = document.getElementById("sizeText");
    const countTextEl = document.getElementById("countText");
    const editorHeadingEl = document.getElementById("editorHeading");
    const previewHeadingEl = document.getElementById("previewHeading");
    const previewNoteEl = document.getElementById("previewNote");
    const previewBannerEl = document.getElementById("previewBanner");
    const publishStatusEl = document.getElementById("publishStatus");
    const publishBtnEl = document.getElementById("publishBtn");
    const addBtnEl = document.getElementById("addBtn");
    const canvas = document.getElementById("epdPreview");
    const ctx = canvas.getContext("2d");

    function utf8Bytes(str) {
      return new TextEncoder().encode(str).length;
    }

    function setPublishStatus(text, kind) {
      publishStatusEl.textContent = text;
      publishStatusEl.className = "status-text" + (kind ? " " + kind : "");
    }

    function serializeProjectsForPayload(projects) {
      return projects.map((p) => {
        const entry = {
          title: (p.title || "").replace(/\r\n/g, "\n").replace(/\r/g, "\n").replace(/\n/g, " "),
          progress: PROGRESS_OPTIONS.includes(p.progress) ? p.progress : "Todo",
          nextAction: (p.nextAction || "").replace(/\r\n/g, "\n").replace(/\r/g, "\n"),
        };
        const subs = (p.subTasks || []).map((s) => ({
          task: (s.task || "").replace(/\r\n/g, "\n").replace(/\r/g, "\n"),
          done: Boolean(s.done),
        }));
        if (subs.length > 0) entry.subTasks = subs;
        const notes = (p.notes || "").replace(/\r\n/g, "\n").replace(/\r/g, "\n");
        if (notes.length > 0) entry.notes = notes;
        return entry;
      });
    }

    // Approximate efontCN_24 glyph advance: ASCII ~12 px, CJK/full-width ~24 px
    function approxCharWidth(ch) {
      const code = ch.codePointAt(0);
      if (code <= 0x7F) return 12;
      return 24;
    }

    function approxTextWidth(str) {
      let w = 0;
      for (const ch of str) w += approxCharWidth(ch);
      return w;
    }

    function truncateWithEllipsis(line, maxWidth) {
      const ellipsis = "...";
      const chars = Array.from(line);
      while (chars.length > 0 && approxTextWidth(chars.join("") + ellipsis) > maxWidth) {
        chars.pop();
      }
      const joined = chars.join("");
      return approxTextWidth(joined + ellipsis) <= maxWidth ? joined + ellipsis : joined;
    }

    // Mirrors firmware/display_ui.cpp drawWrappedText() behavior
    function layoutWrappedText(text, maxWidth, maxLines) {
      if (maxLines <= 0 || maxWidth <= 0 || text.length === 0) {
        return { lines: [], truncated: false };
      }
      const chars = Array.from(text.replace(/\r\n/g, "\n").replace(/\r/g, "\n"));
      const lines = [];
      let currentLine = "";
      let pos = 0;

      while (pos < chars.length) {
        const ch = chars[pos];
        if (ch === "\n") {
          pos += 1;
          const hasMore = pos < chars.length;
          if (lines.length === maxLines - 1 && hasMore) {
            lines.push(truncateWithEllipsis(currentLine, maxWidth));
            return { lines, truncated: true };
          }
          lines.push(currentLine);
          currentLine = "";
          if (lines.length >= maxLines) {
            return { lines, truncated: hasMore };
          }
          continue;
        }

        const candidate = currentLine + ch;
        if (approxTextWidth(candidate) <= maxWidth) {
          currentLine = candidate;
          pos += 1;
          continue;
        }

        if (currentLine.length === 0) {
          currentLine = candidate;
          pos += 1;
        }

        if (lines.length === maxLines - 1) {
          const truncated = pos < chars.length;
          lines.push(truncated ? truncateWithEllipsis(currentLine, maxWidth) : currentLine);
          return { lines, truncated };
        }

        lines.push(currentLine);
        currentLine = "";
      }

      if (currentLine.length > 0 && lines.length < maxLines) {
        lines.push(currentLine);
      }
      return { lines, truncated: false };
    }

    function updateNavBadges() {
      document.getElementById("nav-today").classList.toggle("active", state.activePage === "today");
      document.getElementById("nav-project").classList.toggle("active", state.activePage === "project");
      document.getElementById("nav-journal").classList.toggle("active", state.activePage === "journal");

      document.getElementById("nav-count-today").textContent = String(state.today.length);
      document.getElementById("nav-count-project").textContent = String(state.project.length);
      document.getElementById("nav-count-journal").textContent = String(state.journal.length);

      document.getElementById("dot-today").classList.toggle(
        "show",
        JSON.stringify(state.today) !== state.savedTodayJson
      );
      document.getElementById("dot-project").classList.toggle(
        "show",
        JSON.stringify(serializeProjectsForPayload(state.project)) !== state.savedProjectJson
      );
      document.getElementById("dot-journal").classList.toggle(
        "show",
        JSON.stringify(state.journal) !== state.savedJournalJson
      );
    }

    function updateSizeEstimate() {
      const fullPayload = {
        today: state.today,
        project: serializeProjectsForPayload(state.project),
        journal: state.journal,
      };
      const exactBytes = utf8Bytes(JSON.stringify(fullPayload, null, 2) + "\n");
      sizeTextEl.textContent = `${exactBytes} / ${MAX_BYTES} B`;
      const over = exactBytes > MAX_BYTES;
      sizeTextEl.style.color = over ? "#b91c1c" : "";
      publishBtnEl.disabled = state.publishing || over;
      return over;
    }

    function drawSafeBoundaryGuide(marginLeft, marginRight = 40) {
      ctx.strokeStyle = "#e5e7eb";
      ctx.setLineDash([4, 4]);
      ctx.beginPath();
      ctx.moveTo(marginLeft, BOTTOM_LIMIT);
      ctx.lineTo(EPD_W - marginRight, BOTTOM_LIMIT);
      ctx.stroke();
      ctx.setLineDash([]);
    }

    function drawFooterPage(label) {
      ctx.fillStyle = "#111111";
      ctx.font = "12px monospace";
      const pw = ctx.measureText(label).width;
      ctx.fillText(label, (EPD_W - pw) / 2, EPD_H - 30);
    }

    function renderTodayPreview() {
      previewHeadingEl.textContent = "400 x 600 Preview (Today)";
      previewNoteEl.innerHTML =
        "Note: Approximate preview using firmware <code>TodayPage</code> metrics (textX=66, rightMargin=40, text width 294 px, lineHeight=32, itemGap=16, bottomLimit=560). Final wrapping is determined on-device by <code>efontCN_24</code>.";

      ctx.fillStyle = "#ffffff";
      ctx.fillRect(0, 0, EPD_W, EPD_H);
      drawSafeBoundaryGuide(40);

      // Header: "Today" + sun icon
      ctx.fillStyle = "#111111";
      ctx.textBaseline = "top";
      ctx.font = "bold 30px monospace";
      const headerText = "Today";
      const textW = ctx.measureText(headerText).width;
      const iconGap = 12;
      const iconSize = 28;
      const textX = (EPD_W - (textW + iconGap + iconSize)) / 2;
      ctx.fillText(headerText, textX, 40);

      const sunX = textX + textW + iconGap + iconSize / 2;
      const sunY = 56;
      ctx.fillStyle = "#eab308";
      ctx.beginPath();
      ctx.arc(sunX, sunY, 7, 0, Math.PI * 2);
      ctx.fill();
      ctx.strokeStyle = "#dc2626";
      ctx.lineWidth = 2;
      ctx.beginPath();
      ctx.moveTo(sunX - 15, sunY); ctx.lineTo(sunX - 10, sunY);
      ctx.moveTo(sunX + 10, sunY); ctx.lineTo(sunX + 15, sunY);
      ctx.moveTo(sunX, sunY - 15); ctx.lineTo(sunX, sunY - 10);
      ctx.moveTo(sunX, sunY + 10); ctx.lineTo(sunX, sunY + 15);
      ctx.stroke();

      ctx.fillStyle = "#2563eb";
      ctx.fillRect(20, 85, EPD_W - 40, 3);
      ctx.fillStyle = "#16a34a";
      ctx.fillRect(40, 110, 100, 35);
      ctx.fillStyle = "#111111";
      ctx.font = "bold 20px monospace";
      ctx.fillText("TODO:", 48, 118);

      const itemGap = 16;
      const listTextX = 66;
      const maxWidth = EPD_W - listTextX - 40; // 294 px (symmetric 40 px left/right margin)
      ctx.font = '24px "Microsoft YaHei", "PingFang SC", "Noto Sans CJK SC", monospace';
      ctx.strokeStyle = "#111111";
      ctx.lineWidth = 1.5;

      let y = 170;
      const warnings = [];

      for (let i = 0; i < state.today.length; i++) {
        const item = state.today[i];
        const remainLines = Math.floor((BOTTOM_LIMIT - y) / LINE_HEIGHT);
        if (remainLines <= 0) {
          warnings.push(`Task #${i + 1} exceeds bottom limit (560 px) and will be skipped on-device.`);
          continue;
        }

        if (item.done) {
          ctx.fillStyle = "#111111";
          ctx.fillRect(40, y + 4, 16, 16);
        } else {
          ctx.strokeRect(40, y + 4, 16, 16);
        }

        const layout = layoutWrappedText(item.task || "", maxWidth, remainLines);
        if (layout.truncated) {
          warnings.push(`Task #${i + 1} is expected to truncate with '...' on the last line.`);
        }

        ctx.fillStyle = "#111111";
        for (let lineIdx = 0; lineIdx < layout.lines.length; lineIdx++) {
          ctx.fillText(layout.lines[lineIdx], listTextX, y + lineIdx * LINE_HEIGHT, maxWidth);
        }
        y += Math.max(1, layout.lines.length) * LINE_HEIGHT + itemGap;
      }

      drawFooterPage("1 / 3");
      return warnings;
    }

    function renderProjectPreview() {
      previewHeadingEl.textContent = "400 x 600 Preview (Project)";
      previewNoteEl.innerHTML =
        "Note: Approximate preview using firmware <code>ProjectPage</code> metrics (y=110, blockGap=14, rightMargin=40, bottomLimit=560). Final wrapping is determined on-device by <code>efontCN_24</code>.";

      ctx.fillStyle = "#ffffff";
      ctx.fillRect(0, 0, EPD_W, EPD_H);
      drawSafeBoundaryGuide(40);

      ctx.fillStyle = "#111111";
      ctx.textBaseline = "top";
      ctx.font = '24px "Microsoft YaHei", "PingFang SC", "Noto Sans CJK SC", monospace';

      const headerW = ctx.measureText(LBL_CURRENT_PROJECT).width;
      ctx.fillText(LBL_CURRENT_PROJECT, (EPD_W - headerW) / 2, 40);

      const blockGap = 14;
      const rightMargin = 40;
      let y = 110;
      const warnings = [];

      for (let i = 0; i < state.project.length; i++) {
        const item = state.project[i];
        if (y + LINE_HEIGHT + 40 > BOTTOM_LIMIT) {
          warnings.push(`Project #${i + 1} exceeds bottom limit (560 px) and will be skipped on-device.`);
          continue;
        }

        // Title (1 line max)
        const titleLayout = layoutWrappedText(item.title || "", EPD_W - 40 - rightMargin, 1);
        if (titleLayout.truncated) {
          warnings.push(`Project #${i + 1} title exceeds 1 line and will truncate with '...'.`);
        }
        if (titleLayout.lines.length > 0) {
          ctx.fillStyle = "#111111";
          ctx.fillText(titleLayout.lines[0], 40, y, EPD_W - 40 - rightMargin);
        }
        y += 40;

        // Green progress bar (width 300, height 30)
        const progLen = EPD_W - 100;
        const progX = (EPD_W - progLen) / 2;
        ctx.strokeStyle = "#16a34a";
        ctx.fillStyle = "#16a34a";
        ctx.lineWidth = 2;
        if (item.progress === "Todo") {
          ctx.strokeRect(progX, y, progLen, 30);
        } else if (item.progress === "Doing") {
          ctx.strokeRect(progX, y, progLen, 30);
          ctx.fillRect(progX, y, progLen / 3, 30);
        } else if (item.progress === "Checking") {
          ctx.strokeRect(progX, y, progLen, 30);
          ctx.fillRect(progX, y, (progLen * 2) / 3, 30);
        } else {
          ctx.fillRect(progX, y, progLen, 30);
        }
        y += 30 + blockGap;

        // Next action
        if (y + LINE_HEIGHT <= BOTTOM_LIMIT) {
          ctx.fillStyle = "#111111";
          ctx.fillText(LBL_NEXT_ACTION, 50, y);
          const nextX = 50 + approxTextWidth(LBL_NEXT_ACTION);
          const maxW = EPD_W - nextX - rightMargin;
          const maxLines = Math.floor((BOTTOM_LIMIT - y) / LINE_HEIGHT);
          const nextLayout = layoutWrappedText(item.nextAction || "", maxW, maxLines);
          if (nextLayout.truncated) {
            warnings.push(`Project #${i + 1} nextAction is expected to truncate with '...'.`);
          }
          for (let l = 0; l < nextLayout.lines.length; l++) {
            ctx.fillText(nextLayout.lines[l], nextX, y + l * LINE_HEIGHT, maxW);
          }
          y += Math.max(1, nextLayout.lines.length) * LINE_HEIGHT + blockGap;
        } else if (item.nextAction) {
          warnings.push(`Project #${i + 1} nextAction exceeds bottom limit and will be skipped.`);
        }

        // Subtasks
        const subs = item.subTasks || [];
        if (subs.length > 0) {
          if (y + LINE_HEIGHT <= BOTTOM_LIMIT) {
            ctx.fillStyle = "#111111";
            ctx.fillText(LBL_SUBTASKS, 50, y);
            y += LINE_HEIGHT + 6;
            const subMaxW = EPD_W - 86 - rightMargin;
            ctx.strokeStyle = "#111111";
            ctx.lineWidth = 1.5;
            for (let s = 0; s < subs.length; s++) {
              const remainLines = Math.floor((BOTTOM_LIMIT - y) / LINE_HEIGHT);
              if (remainLines <= 0) {
                warnings.push(`Project #${i + 1} subtask #${s + 1} exceeds bottom limit and will be skipped.`);
                continue;
              }
              if (subs[s].done) {
                ctx.fillStyle = "#111111";
                ctx.fillRect(60, y + 4, 16, 16);
              } else {
                ctx.strokeRect(60, y + 4, 16, 16);
              }
              const subLayout = layoutWrappedText(subs[s].task || "", subMaxW, remainLines);
              if (subLayout.truncated) {
                warnings.push(`Project #${i + 1} subtask #${s + 1} is expected to truncate with '...'.`);
              }
              ctx.fillStyle = "#111111";
              for (let l = 0; l < subLayout.lines.length; l++) {
                ctx.fillText(subLayout.lines[l], 86, y + l * LINE_HEIGHT, subMaxW);
              }
              y += Math.max(1, subLayout.lines.length) * LINE_HEIGHT + 10;
            }
            y += blockGap;
          } else {
            warnings.push(`Project #${i + 1} subTasks exceed bottom limit and will be skipped.`);
          }
        }

        // Notes
        const notes = item.notes || "";
        if (notes.length > 0) {
          if (y + LINE_HEIGHT * 2 <= BOTTOM_LIMIT) {
            ctx.fillStyle = "#111111";
            ctx.fillText(LBL_NOTES, 50, y);
            y += LINE_HEIGHT + 6;
            const notesMaxW = EPD_W - 60 - rightMargin;
            const maxLines = Math.floor((BOTTOM_LIMIT - y) / LINE_HEIGHT);
            const notesLayout = layoutWrappedText(notes, notesMaxW, maxLines);
            if (notesLayout.truncated) {
              warnings.push(`Project #${i + 1} notes are expected to truncate with '...'.`);
            }
            for (let l = 0; l < notesLayout.lines.length; l++) {
              ctx.fillText(notesLayout.lines[l], 60, y + l * LINE_HEIGHT, notesMaxW);
            }
            y += Math.max(1, notesLayout.lines.length) * LINE_HEIGHT + blockGap;
          } else {
            warnings.push(`Project #${i + 1} notes exceed bottom limit (need 64 px) and will be skipped.`);
          }
        }

        y += blockGap;
      }

      drawFooterPage("2 / 3");
      return warnings;
    }

    function renderJournalPreview() {
      previewHeadingEl.textContent = "400 x 600 Preview (Journal)";
      previewNoteEl.innerHTML =
        "Note: Approximate preview using firmware <code>JournalPage</code> metrics (marginX=32, text width 336 px, lineHeight=32, itemGap=20, bottomLimit=560). Final wrapping is determined on-device by <code>efontCN_24</code>.";

      const marginX = 32;
      const titleStep = 36;
      const itemGap = 20;
      const maxWidth = EPD_W - 2 * marginX; // 336 px

      ctx.fillStyle = "#ffffff";
      ctx.fillRect(0, 0, EPD_W, EPD_H);
      drawSafeBoundaryGuide(marginX, marginX);

      ctx.fillStyle = "#111111";
      ctx.textBaseline = "top";
      ctx.font = '24px "Microsoft YaHei", "PingFang SC", "Noto Sans CJK SC", monospace';

      let y = 40;
      const warnings = [];

      for (let i = 0; i < state.journal.length; i++) {
        const item = state.journal[i];
        if (y + titleStep + LINE_HEIGHT > BOTTOM_LIMIT) {
          warnings.push(`Entry #${i + 1} exceeds bottom limit (560 px) and will be skipped on-device.`);
          continue;
        }

        const title = item.catalogue || "";
        const titleW = approxTextWidth(title);
        const singleLineFits = !title.includes("\r") && !title.includes("\n") && titleW <= maxWidth;
        if (singleLineFits) {
          const drawnW = Math.min(maxWidth, ctx.measureText(title).width);
          ctx.fillText(title, (EPD_W - drawnW) / 2, y, maxWidth);
        } else {
          const titleLayout = layoutWrappedText(title, maxWidth, 1);
          if (titleLayout.truncated) {
            warnings.push(`Entry #${i + 1} title exceeds 1 line and will truncate with '...'.`);
          }
          if (titleLayout.lines.length > 0) {
            ctx.fillText(titleLayout.lines[0], marginX, y, maxWidth);
          }
        }
        y += titleStep;

        const maxLines = Math.floor((BOTTOM_LIMIT - y) / LINE_HEIGHT);
        const layout = layoutWrappedText(item.text || "", maxWidth, maxLines);
        if (layout.truncated) {
          warnings.push(`Entry #${i + 1} is expected to truncate with '...' on the last line.`);
        }

        for (let lineIdx = 0; lineIdx < layout.lines.length; lineIdx++) {
          ctx.fillText(layout.lines[lineIdx], marginX, y + lineIdx * LINE_HEIGHT, maxWidth);
        }
        y += layout.lines.length * LINE_HEIGHT + itemGap;
      }

      drawFooterPage("3 / 3");
      return warnings;
    }

    function renderPreview() {
      updateNavBadges();
      let warnings = [];
      if (state.activePage === "today") {
        warnings = renderTodayPreview();
      } else if (state.activePage === "project") {
        warnings = renderProjectPreview();
      } else {
        warnings = renderJournalPreview();
      }

      const overSize = updateSizeEstimate();
      if (overSize) {
        warnings.unshift("UTF-8 payload size exceeds the 32 KiB firmware limit; publishing is disabled.");
      }

      if (overSize) {
        previewBannerEl.className = "banner err";
        previewBannerEl.textContent = warnings.join("\n");
      } else if (warnings.length > 0) {
        previewBannerEl.className = "banner warn";
        previewBannerEl.textContent = warnings.join("\n");
      } else {
        previewBannerEl.className = "banner ok";
        previewBannerEl.textContent = "Preview OK: all items are expected to fit within 400 x 600.";
      }
    }

    function makeOrderActions(list, idx) {
      const actions = document.createElement("div");
      actions.className = "entry-actions";

      const upBtn = document.createElement("button");
      upBtn.type = "button";
      upBtn.className = "btn-sm";
      upBtn.textContent = "Up";
      upBtn.disabled = idx === 0;
      upBtn.onclick = () => {
        [list[idx - 1], list[idx]] = [list[idx], list[idx - 1]];
        renderEntries();
        renderPreview();
      };

      const downBtn = document.createElement("button");
      downBtn.type = "button";
      downBtn.className = "btn-sm";
      downBtn.textContent = "Down";
      downBtn.disabled = idx === list.length - 1;
      downBtn.onclick = () => {
        [list[idx], list[idx + 1]] = [list[idx + 1], list[idx]];
        renderEntries();
        renderPreview();
      };

      const delBtn = document.createElement("button");
      delBtn.type = "button";
      delBtn.className = "btn-sm btn-danger";
      delBtn.textContent = "Delete";
      delBtn.onclick = () => {
        list.splice(idx, 1);
        renderEntries();
        renderPreview();
      };

      actions.append(upBtn, downBtn, delBtn);
      return actions;
    }

    function renderTodayEntries() {
      editorHeadingEl.textContent = "Today Tasks";
      addBtnEl.textContent = "+ Add Task";
      countTextEl.textContent = `${state.today.length} item${state.today.length === 1 ? "" : "s"}`;
      entriesEl.innerHTML = "";

      if (state.today.length === 0) {
        const empty = document.createElement("div");
        empty.style.cssText = "font-size:13px;color:var(--muted);padding:12px 0;text-align:center;";
        empty.textContent = "No Today tasks yet. Click below to add one.";
        entriesEl.appendChild(empty);
        return;
      }

      state.today.forEach((item, idx) => {
        const card = document.createElement("div");
        card.className = "entry";

        const head = document.createElement("div");
        head.className = "entry-head";
        const idxLabel = document.createElement("span");
        idxLabel.className = "entry-idx";
        idxLabel.textContent = `Task #${idx + 1}`;
        head.append(idxLabel, makeOrderActions(state.today, idx));

        const checkLabel = document.createElement("label");
        checkLabel.className = "check-row";
        const cb = document.createElement("input");
        cb.type = "checkbox";
        cb.checked = Boolean(item.done);
        cb.onchange = (e) => {
          state.today[idx].done = e.target.checked;
          renderPreview();
        };
        const checkSpan = document.createElement("span");
        checkSpan.textContent = "Done";
        checkLabel.append(cb, checkSpan);

        const taskLabel = document.createElement("label");
        taskLabel.textContent = "Task text";
        const taskArea = document.createElement("textarea");
        taskArea.value = item.task;
        taskArea.placeholder = "Enter task description...";
        taskArea.oninput = (e) => {
          state.today[idx].task = e.target.value;
          renderPreview();
        };

        card.append(head, checkLabel, taskLabel, taskArea);
        entriesEl.appendChild(card);
      });
    }

    function renderProjectEntries() {
      editorHeadingEl.textContent = "Project Items";
      addBtnEl.textContent = "+ Add Project";
      countTextEl.textContent = `${state.project.length} item${state.project.length === 1 ? "" : "s"}`;
      entriesEl.innerHTML = "";

      if (state.project.length === 0) {
        const empty = document.createElement("div");
        empty.style.cssText = "font-size:13px;color:var(--muted);padding:12px 0;text-align:center;";
        empty.textContent = "No Project items yet. Click below to add one.";
        entriesEl.appendChild(empty);
        return;
      }

      state.project.forEach((item, idx) => {
        const card = document.createElement("div");
        card.className = "entry";

        const head = document.createElement("div");
        head.className = "entry-head";
        const idxLabel = document.createElement("span");
        idxLabel.className = "entry-idx";
        idxLabel.textContent = `Project #${idx + 1}`;
        head.append(idxLabel, makeOrderActions(state.project, idx));

        const titleLabel = document.createElement("label");
        titleLabel.textContent = "Title (single line on-device)";
        const titleInput = document.createElement("input");
        titleInput.type = "text";
        titleInput.value = item.title || "";
        titleInput.placeholder = "e.g., PaperColor Firmware";
        titleInput.oninput = (e) => {
          state.project[idx].title = e.target.value;
          renderPreview();
        };

        const progLabel = document.createElement("label");
        progLabel.textContent = "Progress";
        const progSelect = document.createElement("select");
        PROGRESS_OPTIONS.forEach((opt) => {
          const el = document.createElement("option");
          el.value = opt;
          el.textContent = opt;
          el.selected = item.progress === opt;
          progSelect.appendChild(el);
        });
        progSelect.onchange = (e) => {
          state.project[idx].progress = e.target.value;
          renderPreview();
        };

        const nextLabel = document.createElement("label");
        nextLabel.textContent = "Next Action (nextAction)";
        const nextArea = document.createElement("textarea");
        nextArea.value = item.nextAction || "";
        nextArea.placeholder = "Next concrete step...";
        nextArea.oninput = (e) => {
          state.project[idx].nextAction = e.target.value;
          renderPreview();
        };

        const subLabel = document.createElement("label");
        subLabel.textContent = "Subtasks (optional)";
        const subBox = document.createElement("div");
        subBox.className = "subtasks-box";

        if (!Array.isArray(item.subTasks)) item.subTasks = [];
        item.subTasks.forEach((sub, sIdx) => {
          const row = document.createElement("div");
          row.className = "subtask-row";

          const cb = document.createElement("input");
          cb.type = "checkbox";
          cb.checked = Boolean(sub.done);
          cb.onchange = (e) => {
            state.project[idx].subTasks[sIdx].done = e.target.checked;
            renderPreview();
          };

          const inp = document.createElement("input");
          inp.type = "text";
          inp.value = sub.task || "";
          inp.placeholder = `Subtask #${sIdx + 1}`;
          inp.oninput = (e) => {
            state.project[idx].subTasks[sIdx].task = e.target.value;
            renderPreview();
          };

          const delSub = document.createElement("button");
          delSub.type = "button";
          delSub.className = "btn-sm btn-danger";
          delSub.textContent = "x";
          delSub.onclick = () => {
            state.project[idx].subTasks.splice(sIdx, 1);
            renderEntries();
            renderPreview();
          };

          row.append(cb, inp, delSub);
          subBox.appendChild(row);
        });

        const addSubBtn = document.createElement("button");
        addSubBtn.type = "button";
        addSubBtn.className = "btn-sm";
        addSubBtn.textContent = "+ Add Subtask";
        addSubBtn.onclick = () => {
          state.project[idx].subTasks.push({ task: "", done: false });
          renderEntries();
          renderPreview();
        };
        subBox.appendChild(addSubBtn);

        const notesLabel = document.createElement("label");
        notesLabel.textContent = "Notes (optional)";
        const notesArea = document.createElement("textarea");
        notesArea.value = item.notes || "";
        notesArea.placeholder = "Additional notes...";
        notesArea.oninput = (e) => {
          state.project[idx].notes = e.target.value;
          renderPreview();
        };

        card.append(
          head,
          titleLabel,
          titleInput,
          progLabel,
          progSelect,
          nextLabel,
          nextArea,
          subLabel,
          subBox,
          notesLabel,
          notesArea
        );
        entriesEl.appendChild(card);
      });
    }

    function renderJournalEntries() {
      editorHeadingEl.textContent = "Journal Entries";
      addBtnEl.textContent = "+ Add Journal Entry";
      countTextEl.textContent = `${state.journal.length} item${state.journal.length === 1 ? "" : "s"}`;
      entriesEl.innerHTML = "";

      if (state.journal.length === 0) {
        const empty = document.createElement("div");
        empty.style.cssText = "font-size:13px;color:var(--muted);padding:12px 0;text-align:center;";
        empty.textContent = "No Journal entries yet. Click below to add one.";
        entriesEl.appendChild(empty);
        return;
      }

      state.journal.forEach((item, idx) => {
        const card = document.createElement("div");
        card.className = "entry";

        const head = document.createElement("div");
        head.className = "entry-head";
        const idxLabel = document.createElement("span");
        idxLabel.className = "entry-idx";
        idxLabel.textContent = `Entry #${idx + 1}`;
        head.append(idxLabel, makeOrderActions(state.journal, idx));

        const catLabel = document.createElement("label");
        catLabel.textContent = "Title (catalogue)";
        const catInput = document.createElement("input");
        catInput.type = "text";
        catInput.value = item.catalogue;
        catInput.placeholder = "e.g., 12/20 Notes";
        catInput.oninput = (e) => {
          state.journal[idx].catalogue = e.target.value;
          renderPreview();
        };

        const txtLabel = document.createElement("label");
        txtLabel.textContent = "Body (text, supports manual line breaks)";
        const txtArea = document.createElement("textarea");
        txtArea.value = item.text;
        txtArea.placeholder = "Enter journal body text...";
        txtArea.oninput = (e) => {
          state.journal[idx].text = e.target.value;
          renderPreview();
        };

        card.append(head, catLabel, catInput, txtLabel, txtArea);
        entriesEl.appendChild(card);
      });
    }

    function renderEntries() {
      if (state.activePage === "today") {
        renderTodayEntries();
      } else if (state.activePage === "project") {
        renderProjectEntries();
      } else {
        renderJournalEntries();
      }
    }

    function switchPage(page) {
      state.activePage = page;
      renderEntries();
      renderPreview();
    }

    async function loadBoard() {
      setPublishStatus("Loading current board...", "");
      try {
        const resp = await fetch("/api/board", { cache: "no-store" });
        const data = await resp.json();
        if (!resp.ok) throw new Error(data.error || `HTTP ${resp.status}`);

        state.revision = data.statusBoardRevision;
        state.today = data.today || [];
        state.project = data.project || [];
        state.journal = data.journal || [];
        state.savedTodayJson = JSON.stringify(state.today);
        state.savedProjectJson = JSON.stringify(serializeProjectsForPayload(state.project));
        state.savedJournalJson = JSON.stringify(state.journal);

        epochTextEl.textContent = `${data.epoch}`;
        revTextEl.textContent = `rev ${state.revision}`;
        renderEntries();
        renderPreview();
        setPublishStatus(`Loaded rev ${state.revision}`, "");
      } catch (err) {
        previewBannerEl.className = "banner err";
        previewBannerEl.textContent = `Load failed: ${err.message}`;
        setPublishStatus(`Load failed: ${err.message}`, "err");
      }
    }

    async function publishBoard() {
      if (state.publishing) return;
      state.publishing = true;
      publishBtnEl.disabled = true;
      setPublishStatus("Publishing atomically...", "");

      try {
        const payloadProjects = serializeProjectsForPayload(state.project);
        const resp = await fetch("/api/board", {
          method: "POST",
          headers: { "Content-Type": "application/json" },
          body: JSON.stringify({
            today: state.today,
            project: payloadProjects,
            journal: state.journal,
            expectedRevision: state.revision,
          }),
        });
        const data = await resp.json();
        if (!resp.ok) {
          throw new Error(data.error || `HTTP ${resp.status}`);
        }

        state.revision = data.revision;
        state.savedTodayJson = JSON.stringify(state.today);
        state.savedProjectJson = JSON.stringify(payloadProjects);
        state.savedJournalJson = JSON.stringify(state.journal);
        epochTextEl.textContent = `${data.epoch}`;
        revTextEl.textContent = `rev ${state.revision}`;
        updateNavBadges();

        if (data.changed) {
          const scope = (data.changedSections || []).join(", ");
          setPublishStatus(
            `${data.message} (rev ${data.revision}, updated: ${scope}, ${data.payloadBytes} B)`,
            "ok"
          );
        } else {
          setPublishStatus(`${data.message} (rev ${data.revision})`, "");
        }
      } catch (err) {
        setPublishStatus(`Publish failed: ${err.message}`, "err");
      } finally {
        state.publishing = false;
        updateSizeEstimate();
      }
    }

    document.getElementById("nav-today").onclick = () => switchPage("today");
    document.getElementById("nav-project").onclick = () => switchPage("project");
    document.getElementById("nav-journal").onclick = () => switchPage("journal");
    document.getElementById("addBtn").onclick = () => {
      if (state.activePage === "today") {
        state.today.push({ task: "", done: false });
      } else if (state.activePage === "project") {
        state.project.push({
          title: "",
          progress: "Todo",
          nextAction: "",
          subTasks: [],
          notes: "",
        });
      } else {
        state.journal.push({ catalogue: "", text: "" });
      }
      renderEntries();
      renderPreview();
    };
    document.getElementById("reloadBtn").onclick = loadBoard;
    publishBtnEl.onclick = publishBoard;

    loadBoard();
  </script>
</body>
</html>
"""


class BoardHTTPServer(ThreadingHTTPServer):
    allow_reuse_address = True
    daemon_threads = True

    def __init__(self, server_address: tuple[str, int], data_dir: Path) -> None:
        self.data_dir = data_dir
        super().__init__(server_address, BoardRequestHandler)


class BoardRequestHandler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def _send_bytes(
        self,
        status: int,
        body: bytes,
        content_type: str,
        head_only: bool = False,
    ) -> None:
        self.send_response(status)
        self.send_header("Content-Type", content_type)
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Cache-Control", "no-store")
        # Close each connection explicitly to avoid idle browser keep-alive sockets interfering with MCU fetches
        self.send_header("Connection", "close")
        self.end_headers()
        if not head_only and body:
            self.wfile.write(body)

    def _send_json(self, status: int, payload: dict[str, Any], head_only: bool = False) -> None:
        body = json.dumps(payload, ensure_ascii=False).encode("utf-8")
        self._send_bytes(status, body, "application/json; charset=utf-8", head_only=head_only)

    def _allowed_static_files(self) -> set[str]:
        allowed = {"manifest.json", "status-board.json", "wallpaper.jpg"}
        try:
            manifest = validate_manifest(read_json_file(self.server.data_dir / "manifest.json"))
            for key in ("statusBoard", "wallpaper"):
                path = resolve_resource_file(self.server.data_dir, manifest["resources"][key]["path"])
                allowed.add(path.name)
        except Exception:
            pass
        return allowed

    def _handle_get_or_head(self, head_only: bool) -> None:
        path = urlsplit(self.path).path

        if path in ("/", "/editor"):
            self._send_bytes(
                HTTPStatus.OK,
                EDITOR_HTML.encode("utf-8"),
                "text/html; charset=utf-8",
                head_only=head_only,
            )
            return

        if path == "/api/board":
            try:
                state = load_board_state(self.server.data_dir)
                self._send_json(HTTPStatus.OK, state, head_only=head_only)
            except ValidationError as exc:
                self._send_json(HTTPStatus.INTERNAL_SERVER_ERROR, {"error": str(exc)}, head_only=head_only)
            return

        # Static allowlist: expose only valid board files in data_dir, never .tmp or parent paths
        rel = path.lstrip("/")
        if rel and "/" not in rel and "\\" not in rel and rel in self._allowed_static_files():
            file_path = self.server.data_dir / rel
            if not file_path.is_file():
                self._send_json(HTTPStatus.NOT_FOUND, {"error": f"File not found: {rel}"}, head_only=head_only)
                return
            try:
                data = file_path.read_bytes()
            except OSError as exc:
                self._send_json(
                    HTTPStatus.INTERNAL_SERVER_ERROR,
                    {"error": f"Failed to read file: {exc}"},
                    head_only=head_only,
                )
                return
            ctype, _ = mimetypes.guess_type(str(file_path))
            if file_path.suffix.lower() == ".json":
                ctype = "application/json; charset=utf-8"
            elif not ctype:
                ctype = "application/octet-stream"
            self._send_bytes(HTTPStatus.OK, data, ctype, head_only=head_only)
            return

        self._send_json(HTTPStatus.NOT_FOUND, {"error": f"Not found: {path}"}, head_only=head_only)

    def do_GET(self) -> None:
        self._handle_get_or_head(head_only=False)

    def do_HEAD(self) -> None:
        self._handle_get_or_head(head_only=True)

    def do_POST(self) -> None:
        path = urlsplit(self.path).path
        if path not in ("/api/board", "/api/today", "/api/project", "/api/journal"):
            self._send_json(HTTPStatus.NOT_FOUND, {"error": f"Not found: {path}"})
            return

        try:
            content_length = int(self.headers.get("Content-Length", "0"))
        except ValueError:
            self._send_json(HTTPStatus.BAD_REQUEST, {"error": "Invalid Content-Length header"})
            return

        if content_length <= 0 or content_length > MAX_REQUEST_BODY_BYTES:
            self._send_json(
                HTTPStatus.REQUEST_ENTITY_TOO_LARGE,
                {"error": f"Request body size out of range (1..{MAX_REQUEST_BODY_BYTES} B)"},
            )
            return

        raw_body = self.rfile.read(content_length)
        try:
            body = json.loads(raw_body.decode("utf-8"))
        except (UnicodeDecodeError, json.JSONDecodeError) as exc:
            self._send_json(HTTPStatus.BAD_REQUEST, {"error": f"Invalid JSON body: {exc}"})
            return

        if not isinstance(body, dict):
            self._send_json(HTTPStatus.BAD_REQUEST, {"error": "Request body must be a JSON object"})
            return

        updates: dict[str, Any] = {}
        if path == "/api/today":
            if "today" not in body:
                self._send_json(HTTPStatus.BAD_REQUEST, {"error": "Request body must contain 'today'"})
                return
            updates["today"] = body["today"]
        elif path == "/api/project":
            if "project" not in body:
                self._send_json(HTTPStatus.BAD_REQUEST, {"error": "Request body must contain 'project'"})
                return
            updates["project"] = body["project"]
        elif path == "/api/journal":
            if "journal" not in body:
                self._send_json(HTTPStatus.BAD_REQUEST, {"error": "Request body must contain 'journal'"})
                return
            updates["journal"] = body["journal"]
        else:
            for key in ("today", "project", "journal"):
                if key in body:
                    updates[key] = body[key]
            if not updates:
                self._send_json(
                    HTTPStatus.BAD_REQUEST,
                    {"error": "Request body must contain at least one section ('today', 'project', or 'journal')"},
                )
                return

        try:
            result = publish_board_sections(
                self.server.data_dir,
                updates,
                expected_revision=body.get("expectedRevision"),
            )
            self._send_json(HTTPStatus.OK, result)
        except ConflictError as exc:
            self._send_json(
                HTTPStatus.CONFLICT,
                {"error": str(exc), "currentRevision": exc.current_revision},
            )
        except ValidationError as exc:
            self._send_json(HTTPStatus.BAD_REQUEST, {"error": str(exc)})
        except Exception as exc:
            self._send_json(HTTPStatus.INTERNAL_SERVER_ERROR, {"error": f"Write failed: {exc}"})

    def log_message(self, format: str, *args: Any) -> None:
        ts = time.strftime("%H:%M:%S")
        sys.stdout.write(f"[{ts}] {self.client_address[0]} - {format % args}\n")
        sys.stdout.flush()


def detect_lan_ip() -> str | None:
    try:
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
            s.connect(("192.168.1.1", 80))
            return s.getsockname()[0]
    except OSError:
        return None


def parse_args() -> argparse.Namespace:
    default_data_dir = Path(__file__).resolve().parent.parent / "firmware" / "data"
    parser = argparse.ArgumentParser(
        description="PaperColor Lab LAN status-board editor and atomic publisher"
    )
    parser.add_argument("--bind", default="0.0.0.0", help="Bind address (default: 0.0.0.0)")
    parser.add_argument("--port", type=int, default=8000, help="Listen port (default: 8000)")
    parser.add_argument(
        "--data-dir",
        type=Path,
        default=default_data_dir,
        help=f"Static data directory (default: {default_data_dir})",
    )
    parser.add_argument(
        "--sync-manifest",
        action="store_true",
        help="Recompute size/sha256 from on-disk payloads (and init epoch=1 if missing), then exit",
    )
    parser.add_argument(
        "--bump-epoch",
        action="store_true",
        help="Increment manifest.json epoch by 1 and refresh size/sha256, then exit",
    )
    return parser.parse_args()


def warn_if_disk_payload_differs(data_dir: Path) -> None:
    manifest = validate_manifest(read_json_file(data_dir / "manifest.json"))
    for name in ("statusBoard", "wallpaper"):
        res = manifest["resources"][name]
        file_path = resolve_resource_file(data_dir, res["path"])
        if not file_path.is_file():
            print(f"[WARN] Payload missing on disk: {file_path.name}", file=sys.stderr)
            continue
        raw = file_path.read_bytes()
        disk_size = len(raw)
        disk_sha = compute_bytes_sha256(raw)
        if disk_size != res["size"] or disk_sha != res["sha256"]:
            print(
                f"[WARN] On-disk {file_path.name} differs from manifest.json "
                f"(disk={disk_size} B {disk_sha[:12]}..., manifest={res['size']} B {res['sha256'][:12]}...)",
                file=sys.stderr,
            )


def main() -> int:
    args = parse_args()
    data_dir = args.data_dir.resolve()
    if not data_dir.is_dir():
        print(f"[ERROR] Data directory does not exist: {data_dir}", file=sys.stderr)
        return 1

    if args.sync_manifest or args.bump_epoch:
        try:
            updated = sync_manifest_metadata(data_dir, bump_epoch=args.bump_epoch)
        except Exception as exc:
            print(f"[ERROR] Failed to update manifest.json: {exc}", file=sys.stderr)
            return 1
        sb = updated["resources"]["statusBoard"]
        wp = updated["resources"]["wallpaper"]
        print("Updated manifest.json:")
        print(f"  epoch       : {updated['epoch']}")
        print(f"  statusBoard : rev={sb['revision']} size={sb['size']} sha256={sb['sha256']}")
        print(f"  wallpaper   : rev={wp['revision']} size={wp['size']} sha256={wp['sha256']}")
        return 0

    try:
        state = load_board_state(data_dir)
    except Exception as exc:
        print(f"[ERROR] Startup data contract validation failed: {exc}", file=sys.stderr)
        return 1

    warn_if_disk_payload_differs(data_dir)

    server = BoardHTTPServer((args.bind, args.port), data_dir)
    lan_ip = detect_lan_ip() if args.bind == "0.0.0.0" else args.bind
    print("PaperColor Board Server started")
    print(f"  Data dir  : {data_dir}")
    print(f"  Epoch     : {state['epoch']}")
    print(
        f"  Status    : rev={state['statusBoardRevision']}, "
        f"size={state['statusBoardSize']} B, sha256={state['statusBoardSha256'][:12]}..."
    )
    print(
        f"  Wallpaper : rev={state['wallpaperRevision']}, "
        f"size={state['wallpaperSize']} B, sha256={state['wallpaperSha256'][:12]}..."
    )
    print(f"  Local URL : http://127.0.0.1:{args.port}/")
    if lan_ip:
        print(f"  LAN URL   : http://{lan_ip}:{args.port}/")
        print(f"  Manifest  : http://{lan_ip}:{args.port}/manifest.json")
    print("Press Ctrl+C to stop.")

    try:
        server.serve_forever()
    except KeyboardInterrupt:
        print("\nStopping server...")
    finally:
        server.server_close()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
