# SPDX-FileCopyrightText: 2026 PiTrac contributors
# SPDX-License-Identifier: AGPL-3.0-or-later
"""Environment configuration and read-only active dataset discovery."""

from __future__ import annotations

import json
import os
import shlex
from collections.abc import Iterator
from dataclasses import dataclass
from pathlib import Path
from urllib.parse import urlsplit


def _parse_int_env(name: str, default: int, lo: int, hi: int) -> int:
    raw = os.environ.get(name, "").strip()
    if not raw:
        return default
    try:
        val = int(raw)
    except ValueError:
        return default
    return max(lo, min(hi, val))


def _parse_float_env(name: str, default: float, lo: float, hi: float) -> float:
    raw = os.environ.get(name, "").strip()
    if not raw:
        return default
    try:
        val = float(raw)
    except ValueError:
        return default
    if val != val:  # NaN guard
        return default
    return max(lo, min(hi, val))


def _parse_bool_env(name: str, default: bool) -> bool:
    raw = os.environ.get(name, "").strip().lower()
    if not raw:
        return default
    return raw not in {"0", "false", "no", "off"}


@dataclass(frozen=True)
class Settings:
    host: str = "0.0.0.0"
    port: int = 8081
    legacy_url: str = "http://127.0.0.1:8080"
    db_path: Path = Path("/var/lib/pitrac/pitrac.db")
    shots_dir: Path = Path("/var/lib/pitrac/shots")
    images_dir: Path = Path("/var/lib/pitrac/images")
    sidecar_db_path: Path = Path("/var/lib/pitrac/webui_notes.db")
    dataset_conf_path: Path = Path("/etc/systemd/system/pitrac-lm.service.d/dataset.conf")
    status_poll_interval_s: float = 2.0
    enable_background_bridge: bool = True

    @classmethod
    def from_env(cls) -> "Settings":
        legacy = os.environ.get("PITRAC_LEGACY_URL", "http://127.0.0.1:8080").strip().rstrip("/")
        if not legacy:
            legacy = "http://127.0.0.1:8080"
        return cls(
            host=os.environ.get("PITRAC_WEBUI_HOST", "0.0.0.0").strip() or "0.0.0.0",
            port=_parse_int_env("PITRAC_WEBUI_PORT", 8081, 1, 65535),
            legacy_url=legacy,
            db_path=Path(os.environ.get("PITRAC_DB_PATH", "/var/lib/pitrac/pitrac.db")),
            shots_dir=Path(os.environ.get("PITRAC_SHOTS_DIR", "/var/lib/pitrac/shots")),
            images_dir=Path(os.environ.get("PITRAC_IMAGES_DIR", "/var/lib/pitrac/images")),
            sidecar_db_path=Path(os.environ.get("PITRAC_WEBUI_SIDECAR_DB", "/var/lib/pitrac/webui_notes.db")),
            dataset_conf_path=Path(
                os.environ.get(
                    "PITRAC_DATASET_CONF_PATH",
                    "/etc/systemd/system/pitrac-lm.service.d/dataset.conf",
                )
            ),
            status_poll_interval_s=_parse_float_env("PITRAC_STATUS_POLL_SEC", 2.0, 0.1, 60.0),
            enable_background_bridge=_parse_bool_env("PITRAC_WEBUI_ENABLE_BRIDGE", True),
        )

    @property
    def legacy_origin(self) -> str:
        parsed = urlsplit(self.legacy_url)
        scheme = parsed.scheme or "http"
        netloc = parsed.netloc or "127.0.0.1:8080"
        return f"{scheme}://{netloc}"

    @property
    def legacy_ws_url(self) -> str:
        parsed = urlsplit(self.legacy_url)
        ws_scheme = "wss" if parsed.scheme == "https" else "ws"
        netloc = parsed.netloc or "127.0.0.1:8080"
        return f"{ws_scheme}://{netloc}/ws"


def _parse_dataset_conf(conf_path: Path) -> tuple[str, str]:
    """Read PITRAC_V4_DATASET_TAG and PITRAC_V4_DATASET_DIR from a systemd drop-in."""
    tag = ""
    dataset_dir = ""
    try:
        if not conf_path.is_file():
            return "", ""
        text = conf_path.read_text(encoding="utf-8", errors="replace")
    except OSError:
        return "", ""

    for raw_line in text.splitlines():
        line = raw_line.strip()
        if not line or line.startswith("#") or line.startswith(";"):
            continue
        if not line.startswith("Environment="):
            continue
        rhs = line.split("=", 1)[1].strip()
        try:
            tokens = shlex.split(rhs)
        except ValueError:
            tokens = [rhs.strip("\"'")]
        for tok in tokens:
            if "=" not in tok:
                continue
            key, val = tok.split("=", 1)
            key = key.strip()
            val = val.strip()
            if key == "PITRAC_V4_DATASET_TAG" and val:
                tag = val
            elif key == "PITRAC_V4_DATASET_DIR" and val:
                dataset_dir = val
    return tag, dataset_dir


def iter_bundle_meta(shots_dir: Path) -> Iterator[Path]:
    """Visit complete bundles directly under the root or one dataset deep."""
    try:
        root = shots_dir.resolve()
    except (OSError, RuntimeError):
        return

    def scan(parent: Path) -> Iterator[Path]:
        try:
            with os.scandir(parent) as entries:
                for entry in entries:
                    if entry.name.startswith(".") or entry.name == "rigs":
                        continue
                    try:
                        if not entry.is_dir(follow_symlinks=False):
                            continue
                        directory = Path(entry.path)
                        if not directory.resolve().is_relative_to(root):
                            continue
                        meta = directory / "meta.json"
                        if meta.is_file() and meta.resolve().is_relative_to(root):
                            yield meta
                        elif parent == root:
                            yield from scan(directory)
                    except (OSError, RuntimeError):
                        continue
        except OSError:
            return

    yield from scan(root)


def _infer_newest_dataset(shots_dir: Path) -> tuple[str, str]:
    """Rank actual bundles, not unrelated newer directories such as charuco_v4."""
    candidates: list[tuple[int, Path]] = []
    for path in iter_bundle_meta(shots_dir):
        try:
            candidates.append((path.stat().st_mtime_ns, path))
        except OSError:
            continue
    for _, path in sorted(candidates, reverse=True):
        try:
            meta = json.loads(path.read_text(encoding="utf-8", errors="replace"))
        except (OSError, ValueError):
            continue
        if not isinstance(meta, dict) or not meta.get("event_key"):
            continue
        dataset = path.parent.parent
        tag = meta.get("tag")
        return (tag.strip() if isinstance(tag, str) and tag.strip() else dataset.name), str(dataset)
    return "", ""


def read_active_dataset(conf_path: Path, shots_dir: Path) -> tuple[str, str]:
    """Return (dataset_tag, dataset_dir) from systemd drop-in or newest bundle dir."""
    tag, dataset_dir = _parse_dataset_conf(conf_path)
    if tag and dataset_dir:
        return tag, dataset_dir
    inf_tag, inf_dir = _infer_newest_dataset(shots_dir)
    if not tag:
        if dataset_dir:
            tag = Path(dataset_dir).name
        else:
            tag = inf_tag
    if not dataset_dir:
        dataset_dir = inf_dir
    return tag, dataset_dir
