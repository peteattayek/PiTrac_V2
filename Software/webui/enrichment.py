# SPDX-FileCopyrightText: 2026 PiTrac contributors
# SPDX-License-Identifier: AGPL-3.0-or-later
"""Safe meta.json enrichment and dual-camera thumbnail serving with bounded LRU caches."""

from __future__ import annotations

import io
import json
import math
import re
import struct
import zlib
from collections import OrderedDict
from pathlib import Path
from threading import Lock
from typing import Any

try:
    from .config import iter_bundle_meta
except ImportError:
    from config import iter_bundle_meta

try:
    from PIL import Image as PILImage  # type: ignore[import-untyped]
except ImportError:
    PILImage = None

_SAFE_KEY_RE = re.compile(r"^[A-Za-z0-9_-]{1,160}$")
_ALLOWED_IMAGE_EXTS = frozenset({".jpg", ".jpeg", ".png", ".webp"})
_MAX_PGM_PIXELS = 16_000_000
_THUMB_MAX_WIDTH = 800


def sanitize_event_key(event_key: str) -> str:
    """Mirror C++ SanitizeEventKeyForFilename while rejecting traversal inputs."""
    if not isinstance(event_key, str):
        return ""
    if not event_key or "\x00" in event_key or "/" in event_key or "\\" in event_key or ".." in event_key:
        return ""
    chars = [
        ch if ("a" <= ch <= "z" or "A" <= ch <= "Z" or "0" <= ch <= "9" or ch in ("_", "-")) else "_"
        for ch in event_key
    ]
    safe = "".join(chars)
    if not safe or len(safe) > 160 or not _SAFE_KEY_RE.fullmatch(safe):
        return ""
    return safe


def _is_contained(candidate: Path, root: Path) -> bool:
    """Strict path containment via Path.resolve().is_relative_to()."""
    try:
        root_resolved = root.resolve(strict=False)
        cand_resolved = candidate.resolve(strict=False)
        return cand_resolved.is_relative_to(root_resolved)
    except (OSError, ValueError, RuntimeError):
        return False


def _finite_float(val: Any) -> float | None:
    if val is None or isinstance(val, bool):
        return None
    try:
        f = float(val)
    except (TypeError, ValueError):
        return None
    return f if math.isfinite(f) else None


def _finite_int(val: Any) -> int | None:
    f = _finite_float(val)
    return int(round(f)) if f is not None else None


def _first_finite(sources: list[dict[str, Any]], keys: tuple[str, ...]) -> float | None:
    for src in sources:
        if not isinstance(src, dict):
            continue
        for k in keys:
            val = _finite_float(src.get(k))
            if val is not None:
                return val
    return None


def _extract_detector(meta: dict[str, Any], pr: dict[str, Any], pc: dict[str, Any]) -> str:
    dets = meta.get("detections")
    candidates = [
        pr.get("detector"),
        pr.get("detector_used"),
        meta.get("detector"),
        dets.get("detector") if isinstance(dets, dict) else None,
    ]
    for c in candidates:
        if isinstance(c, str) and c.strip():
            return c.strip()
    for mode in (pc.get("detector_mode"), pc.get("detector")):
        if isinstance(mode, str) and mode.strip():
            return f"{mode.strip()} (configured)"
    return ""


def _extract_exposure_mode(meta: dict[str, Any], pr: dict[str, Any], pc: dict[str, Any]) -> str:
    rep = meta.get("report") if isinstance(meta.get("report"), dict) else {}
    sf = meta.get("shot_frames") if isinstance(meta.get("shot_frames"), dict) else {}
    for c in (meta.get("exposure_mode"), pr.get("exposure_mode"), rep.get("exposure_mode"), pc.get("exposure_mode")):
        if isinstance(c, str) and c.strip():
            return c.strip().lower()
    hold0 = _finite_int(sf.get("hold0_us"))
    hold_rest = _finite_int(sf.get("hold_rest_us"))
    if hold_rest is not None and 110 <= hold_rest <= 500 and hold0 is not None and 0 < hold0 <= 2500:
        return "outdoor"
    if hold_rest is not None and hold_rest > 500:
        return "indoor"
    return ""


def _extract_pgm_filename(meta: dict[str, Any], cam: str) -> str:
    frames = meta.get("frames")
    if isinstance(frames, dict):
        cam_entry = frames.get(cam)
        if isinstance(cam_entry, dict):
            g = cam_entry.get("grey8_file")
            if isinstance(g, str) and g.strip():
                return g.strip()
    sf = meta.get("shot_frames")
    if isinstance(sf, dict) and isinstance(sf.get("frames"), list):
        for entry in sf["frames"]:
            if isinstance(entry, dict):
                g = entry.get(f"{cam}_grey8")
                if isinstance(g, str) and g.strip():
                    return g.strip()
    return ""


def _parse_p5_pgm(raw: bytes) -> tuple[int, int, bytes]:
    """Parse binary P5 8-bit PGM bytes with comment support."""
    n = len(raw)
    pos = 0
    tokens: list[bytes] = []
    while len(tokens) < 4 and pos < n:
        ch = raw[pos : pos + 1]
        if ch in b" \t\r\n":
            pos += 1
            continue
        if ch == b"#":
            nl = raw.find(b"\n", pos)
            pos = n if nl < 0 else nl + 1
            continue
        start = pos
        while pos < n and raw[pos : pos + 1] not in b" \t\r\n#":
            pos += 1
        tokens.append(raw[start:pos])
    if len(tokens) != 4 or tokens[0] != b"P5":
        raise ValueError("Unsupported PGM magic; expected P5")
    width = int(tokens[1])
    height = int(tokens[2])
    maxval = int(tokens[3])
    if width <= 0 or height <= 0 or width * height > _MAX_PGM_PIXELS:
        raise ValueError("Invalid PGM dimensions")
    if maxval != 255:
        raise ValueError("Unsupported PGM maxval; expected 255")
    # Exactly one whitespace byte separates maxval from raster bytes in P5.
    if pos >= n or raw[pos : pos + 1] not in b" \t\r\n":
        raise ValueError("Malformed PGM header terminator")
    pos += 1
    expected = width * height
    if n - pos < expected:
        raise ValueError("Truncated PGM pixel payload")
    return width, height, raw[pos : pos + expected]


def _encode_grayscale_png(width: int, height: int, pixels: bytes) -> bytes:
    """Zero-dependency valid 8-bit grayscale PNG encoder fallback."""

    def chunk(tag: bytes, data: bytes) -> bytes:
        crc = zlib.crc32(tag + data) & 0xFFFFFFFF
        return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", crc)

    rows = bytearray()
    for y in range(height):
        rows.append(0)  # Filter type None
        row_start = y * width
        rows.extend(pixels[row_start : row_start + width])
    ihdr = struct.pack(">IIBBBBB", width, height, 8, 0, 0, 0, 0)
    idat = zlib.compress(bytes(rows), level=6)
    return b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", ihdr) + chunk(b"IDAT", idat) + chunk(b"IEND", b"")


def _convert_pgm_bytes(raw: bytes) -> tuple[bytes, str]:
    width, height, pixels = _parse_p5_pgm(raw)
    if PILImage is not None:
        img = PILImage.frombytes("L", (width, height), pixels)
        if width > _THUMB_MAX_WIDTH:
            new_h = max(1, int(round(height * (_THUMB_MAX_WIDTH / width))))
            img = img.resize((_THUMB_MAX_WIDTH, new_h), PILImage.Resampling.BILINEAR)
        out = io.BytesIO()
        img.save(out, format="JPEG", quality=82, optimize=True)
        return out.getvalue(), "image/jpeg"
    return _encode_grayscale_png(width, height, pixels), "image/png"


class BundleEnricher:
    """Resolves meta.json enrichments and dual-cam thumbnails under PITRAC_SHOTS_DIR / PITRAC_IMAGES_DIR."""

    def __init__(
        self,
        shots_dir: Path,
        images_dir: Path,
        *,
        meta_cache_size: int = 512,
        image_cache_size: int = 64,
    ) -> None:
        self.shots_dir = Path(shots_dir)
        self.images_dir = Path(images_dir)
        self._meta_cache_size = max(16, meta_cache_size)
        self._image_cache_size = max(8, image_cache_size)
        self._meta_cache: OrderedDict[str, tuple[str, int, dict[str, Any]]] = OrderedDict()
        self._meta_lock = Lock()
        self._image_cache: OrderedDict[tuple[str, int], tuple[bytes, str]] = OrderedDict()

    def bundle_index(self) -> dict[str, list[tuple[int, Path]]]:
        """One request-local scan, not one full walk per historical shot."""
        index: dict[str, list[tuple[int, Path]]] = {}
        for path in iter_bundle_meta(self.shots_dir):
            # Archive names are <compact UTC>_<safe key>[_<collision number>].
            key = path.parent.name.partition("_")[2]
            if not key:
                continue
            try:
                item = (path.stat().st_mtime_ns, path.parent)
            except OSError:
                continue
            index.setdefault(key, []).append(item)
            base, _, suffix = key.rpartition("_")
            if base and suffix.isdigit():
                index.setdefault(base, []).append(item)
        return index

    def _find_bundle_dir_by_safe_key(
        self, safe_key: str, expected_event_key: str | None = None,
        index: dict[str, list[tuple[int, Path]]] | None = None,
    ) -> Path | None:
        if not safe_key or not _SAFE_KEY_RE.fullmatch(safe_key):
            return None
        if index is None:
            index = self.bundle_index()
        for _, bundle_dir in sorted(index.get(safe_key, []), reverse=True):
            meta_p = bundle_dir / "meta.json"
            if not _is_contained(meta_p, self.shots_dir):
                continue
            try:
                meta = json.loads(meta_p.read_text(encoding="utf-8", errors="replace"))
            except (OSError, ValueError):
                continue
            if not isinstance(meta, dict):
                continue
            ek = meta.get("event_key")
            if sanitize_event_key(ek) == safe_key and (expected_event_key is None or ek == expected_event_key):
                return bundle_dir
        return None

    def _resolve_bundle_pgm(self, bundle_dir: Path, meta: dict[str, Any], cam: str) -> Path | None:
        if cam not in ("cam0", "cam1"):
            return None
        root_resolved = self.shots_dir.resolve()
        bundle_resolved = bundle_dir.resolve()
        if not _is_contained(bundle_resolved, root_resolved):
            return None

        names: list[str] = []
        listed = _extract_pgm_filename(meta, cam)
        if listed:
            names.append(listed)
        names.extend([f"{cam}_grey8.pgm", f"{cam}_f0_grey8.pgm"])

        for fname in names:
            if not fname or "/" in fname or "\\" in fname or ".." in fname or "\x00" in fname:
                continue
            cand = bundle_resolved / fname
            if cand.is_file() and _is_contained(cand, bundle_resolved) and _is_contained(cand, root_resolved):
                return cand.resolve()
        return None

    def _parse_enrichment(self, bundle_dir: Path, meta_path: Path, safe_key: str) -> dict[str, Any]:
        meta = json.loads(meta_path.read_text(encoding="utf-8", errors="replace"))
        if not isinstance(meta, dict):
            return {}
        pr = meta.get("pipeline_result") if isinstance(meta.get("pipeline_result"), dict) else {}
        pc = meta.get("pipeline_config") if isinstance(meta.get("pipeline_config"), dict) else {}
        timing_sources = [
            meta.get("timing") if isinstance(meta.get("timing"), dict) else {},
            pr.get("timing") if isinstance(pr.get("timing"), dict) else {},
            pr,
            meta,
        ]
        mv = pr.get("metric_validity") if isinstance(pr.get("metric_validity"), dict) else {}
        spin_ok = mv.get("spin", True)

        total_spin = _finite_float(pr.get("total_spin_rpm")) if spin_ok else None
        rifle_spin = _finite_int(pr.get("rifle_spin_rpm")) if spin_ok else None
        spin_source = str(pr.get("spin_source") or "").strip()
        trajectory_model = str(pr.get("trajectory_model") or "").strip()
        matched_3d = _finite_int(pr.get("matched_stereo_points"))
        detector = _extract_detector(meta, pr, pc)
        exposure_mode = _extract_exposure_mode(meta, pr, pc)
        e2e_ms = _first_finite(timing_sources, ("e2e_ms", "total_ms"))
        detect_ms = _first_finite(timing_sources, ("detect_ms",))
        spin_ms = _first_finite(timing_sources, ("spin_ms", "spin_solve_ms"))

        raw_tag = meta.get("tag")
        if isinstance(raw_tag, str) and raw_tag.strip():
            dataset_tag = raw_tag.strip()
        elif bundle_dir.parent.resolve() != self.shots_dir.resolve():
            dataset_tag = bundle_dir.parent.name
        else:
            dataset_tag = ""

        cam0_pgm = self._resolve_bundle_pgm(bundle_dir, meta, "cam0")
        cam1_pgm = self._resolve_bundle_pgm(bundle_dir, meta, "cam1")

        return {
            "total_spin": total_spin,
            "rifle_spin": rifle_spin,
            "spin_source": spin_source,
            "detector": detector,
            "e2e_ms": e2e_ms,
            "detect_ms": detect_ms,
            "spin_ms": spin_ms,
            "dataset_tag": dataset_tag,
            "exposure_mode": exposure_mode,
            "trajectory_model": trajectory_model,
            "matched_3d": matched_3d,
            "safe_event_key": safe_key,
            "bundle_cam0_available": cam0_pgm is not None,
            "bundle_cam1_available": cam1_pgm is not None,
        }

    def get_enrichment(
        self, event_key: str | None, index: dict[str, list[tuple[int, Path]]] | None = None,
    ) -> dict[str, Any]:
        if not event_key:
            return {}
        safe_key = sanitize_event_key(event_key)
        if not safe_key:
            return {}

        # History and CSV run off the async status/control loop.
        with self._meta_lock:
            cached = self._meta_cache.get(event_key)
            if cached is not None:
                self._meta_cache.move_to_end(event_key)
        if cached is not None:
            cached_path_str, cached_mtime, cached_data = cached
            p = Path(cached_path_str)
            try:
                if p.is_file() and _is_contained(p, self.shots_dir) and p.stat().st_mtime_ns == cached_mtime:
                    return dict(cached_data)
            except OSError:
                pass

        bundle_dir = self._find_bundle_dir_by_safe_key(safe_key, expected_event_key=event_key, index=index)
        if bundle_dir is None:
            return {}
        meta_path = bundle_dir / "meta.json"
        if not _is_contained(meta_path, self.shots_dir):
            return {}
        try:
            mtime_ns = meta_path.stat().st_mtime_ns
            data = self._parse_enrichment(bundle_dir, meta_path, safe_key)
        except (OSError, ValueError):
            return {}

        with self._meta_lock:
            self._meta_cache[event_key] = (str(meta_path), mtime_ns, data)
            self._meta_cache.move_to_end(event_key)
            while len(self._meta_cache) > self._meta_cache_size:
                self._meta_cache.popitem(last=False)
        return dict(data)

    def resolve_legacy_image_path(self, filename: str) -> Path | None:
        if not isinstance(filename, str) or not filename:
            return None
        if "/" in filename or "\\" in filename or ".." in filename or "\x00" in filename:
            return None
        if Path(filename).suffix.lower() not in _ALLOWED_IMAGE_EXTS:
            return None
        if not self.images_dir.is_dir():
            return None
        cand = self.images_dir / filename
        if not _is_contained(cand, self.images_dir):
            return None
        if not cand.is_file():
            return None
        return cand.resolve()

    def render_bundle_image(self, safe_key: str, cam: str) -> tuple[bytes, str] | None:
        if cam not in ("cam0", "cam1"):
            return None
        if not isinstance(safe_key, str) or not _SAFE_KEY_RE.fullmatch(safe_key):
            return None
        bundle_dir = self._find_bundle_dir_by_safe_key(safe_key)
        if bundle_dir is None:
            return None
        meta_path = bundle_dir / "meta.json"
        try:
            meta = json.loads(meta_path.read_text(encoding="utf-8", errors="replace"))
        except (OSError, ValueError):
            meta = {}
        if not isinstance(meta, dict):
            meta = {}
        pgm_path = self._resolve_bundle_pgm(bundle_dir, meta, cam)
        if pgm_path is None:
            return None
        try:
            mtime_ns = pgm_path.stat().st_mtime_ns
        except OSError:
            return None
        cache_key = (str(pgm_path), mtime_ns)
        cached = self._image_cache.get(cache_key)
        if cached is not None:
            self._image_cache.move_to_end(cache_key)
            return cached
        try:
            raw = pgm_path.read_bytes()
            encoded = _convert_pgm_bytes(raw)
        except (OSError, ValueError):
            return None
        self._image_cache[cache_key] = encoded
        self._image_cache.move_to_end(cache_key)
        while len(self._image_cache) > self._image_cache_size:
            self._image_cache.popitem(last=False)
        return encoded

    def enrich_shot(
        self, shot: dict[str, Any], index: dict[str, list[tuple[int, Path]]] | None = None,
    ) -> dict[str, Any]:
        """Merge meta.json enrichment and safe dual-cam thumbnail URLs onto a shot dict."""
        out = dict(shot)
        ek = out.get("event_key")
        enr = self.get_enrichment(str(ek) if ek else None, index)

        mv = out.get("metric_validity") if isinstance(out.get("metric_validity"), dict) else {}
        spin_valid = mv.get("spin", True)

        total_spin = enr.get("total_spin")
        if total_spin is None and spin_valid:
            total_spin = _finite_float(out.get("total_spin"))
        rifle_spin = enr.get("rifle_spin")
        if rifle_spin is None and spin_valid:
            rifle_spin = _finite_int(out.get("rifle_spin"))

        if total_spin is None and spin_valid:
            bs = _finite_float(out.get("back_spin"))
            ss = _finite_float(out.get("side_spin"))
            if bs is not None and ss is not None and rifle_spin is not None:
                # Without rifle spin the norm is only effective 2D spin, not total.
                total_spin = round(math.hypot(bs, ss, rifle_spin), 1)

        out["total_spin"] = total_spin if spin_valid else None
        out["rifle_spin"] = rifle_spin if spin_valid else None
        out["spin_source"] = enr.get("spin_source") or str(out.get("spin_source") or "")
        out["detector"] = enr.get("detector") or str(out.get("detector") or "")
        out["e2e_ms"] = enr.get("e2e_ms") if enr.get("e2e_ms") is not None else _finite_float(out.get("e2e_ms"))
        out["detect_ms"] = enr.get("detect_ms") if enr.get("detect_ms") is not None else _finite_float(out.get("detect_ms"))
        out["spin_ms"] = enr.get("spin_ms") if enr.get("spin_ms") is not None else _finite_float(out.get("spin_ms"))
        out["dataset_tag"] = enr.get("dataset_tag") or str(out.get("dataset_tag") or "")
        out["exposure_mode"] = enr.get("exposure_mode") or str(out.get("exposure_mode") or "")
        out["trajectory_model"] = enr.get("trajectory_model") or str(out.get("trajectory_model") or "")
        out["matched_3d"] = enr.get("matched_3d") if enr.get("matched_3d") is not None else _finite_int(out.get("matched_3d"))

        # Resolve dual-cam thumbnails from PITRAC_IMAGES_DIR first, then archived PGM bundle fallback.
        cam0_url: str | None = None
        cam1_url: str | None = None
        valid_urls: list[str] = []
        unlabeled: list[str] = []
        raw_images = out.get("images") if isinstance(out.get("images"), list) else []
        for entry in raw_images:
            fname = Path(str(entry)).name if entry else ""
            if not fname:
                continue
            if self.resolve_legacy_image_path(fname) is not None:
                url = f"/api/images/{fname}"
                valid_urls.append(url)
                lo = fname.lower()
                if "cam0" in lo or "camera1" in lo:
                    cam0_url = cam0_url or url
                elif "cam1" in lo or "camera2" in lo:
                    cam1_url = cam1_url or url
                else:
                    unlabeled.append(url)

        if cam0_url is None and cam1_url is None and unlabeled:
            cam0_url = unlabeled[0]
            cam1_url = next((u for u in unlabeled if u != cam0_url), None)

        safe_key = enr.get("safe_event_key") or ""
        if cam0_url is None and safe_key and enr.get("bundle_cam0_available"):
            cam0_url = f"/api/shots/bundle-image/{safe_key}/cam0"
            valid_urls.append(cam0_url)
        if cam1_url is None and safe_key and enr.get("bundle_cam1_available"):
            cam1_url = f"/api/shots/bundle-image/{safe_key}/cam1"
            valid_urls.append(cam1_url)

        out["cam0_image_url"] = cam0_url
        out["cam1_image_url"] = cam1_url
        out["image_urls"] = valid_urls
        return out
