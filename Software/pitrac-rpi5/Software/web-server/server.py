import asyncio
import hmac
import io
import json
import logging
import math
import os
import secrets
import shutil
import sqlite3
import subprocess
import tempfile
import threading
import time
from contextlib import asynccontextmanager
from dataclasses import replace
from datetime import datetime
from pathlib import Path
from typing import Any, Dict, List, Optional, Tuple, Union
from urllib.parse import urlsplit

from starlette.formparsers import MultiPartException, MultiPartParser

from fastapi import FastAPI, File, HTTPException, Request, UploadFile, WebSocket, WebSocketDisconnect
from fastapi.responses import (
    FileResponse,
    HTMLResponse,
    JSONResponse,
    Response,
    StreamingResponse,
)
from fastapi.staticfiles import StaticFiles
from fastapi.templating import Jinja2Templates

from calibration_manager import CalibrationManager
from retention import ImageRetention, _dir_bytes
from camera_detector import CameraDetector
from config_manager import ConfigurationManager
from constants import (
    DB_PATH,
    IMAGES_DIR,
    MPS_TO_MPH,
)
from db.database import Database
from log_files import (
    follow,
    latest_run_log,
    list_run_logs,
    prune_run_logs,
    read_chunk_before,
    tail_lines,
    truncate_if_over,
)
from db.repositories import (
    KeyValueRepository,
    SessionRepository,
    ShotRepository,
    SimDeliveryLedgerRepository,
    SimulatorRepository,
)
from hardware_profile import resolve_runtime_hardware_profile
from managers import ConnectionManager, ShotDataStore
from models import ShotData
from parsers import ShotDataParser
from pico_manager import (
    MAX_UF2_BYTES,
    UF2_MAGIC,
    UF2_MIN_BYTES,
    UPLOAD_CHUNK_BYTES,
    PicoManager,
)
from pitrac_manager import PiTracProcessManager
from shot_admission import InvalidShotPayloadError, admit_and_dispatch_hit
from sim_manager import SimManager, SimSettingsError, import_legacy_settings
from strobe_calibration_manager import StrobeCalibrationManager
from testing_tools_manager import TestingToolsManager
from update_manager import UpdateManager
from v2_board_manager import (
    BEAM_PATH_DEFAULT_MM,
    BEAM_PATH_MAX_MM,
    BEAM_PATH_MIN_MM,
    EXPOSURE_MODES,
    MAX_OTA_IMAGE_BYTES,
    OUTDOOR_HOLD_DEFAULT_US,
    OUTDOOR_HOLD_MAX_US,
    OUTDOOR_HOLD_MIN_US,
    OUTDOOR_MAX_HOLD0_DEFAULT_US,
    OUTDOOR_MAX_HOLD0_MAX_US,
    OUTDOOR_MAX_HOLD0_MIN_US,
    PIV_PERIOD_MAX_US,
    PIV_PERIOD_MIN_US,
    PLAY_MODES,
    SHOT_GAIN_ALLOWED,
    SHOT_GAIN_DEFAULT,
    STROBE_CAL_REUSE_TOL_A,
    TARGET_A_DEFAULT,
    BoardDaemonUnavailableError,
    V2BoardManager,
    recommended_piv_period_us_for_roi_height,
)
from v2_calibration_importer import (
    CalibrationValidationError,
    import_v2_intrinsics_through_config,
    import_v2_stereo_through_config,
    invalidate_all_v2_calibrations,
    is_v2_stereo_bound_to_active_mono,
)
from v2_camera_manager import V2CameraManager

logger = logging.getLogger(__name__)

MAX_TEST_IMAGE_BYTES = 20 * 1024 * 1024  # 20 MiB hard upload cap
MAX_TEST_IMAGE_DIM = 8192

_VALID_READY_GATES = ("p6_required", "mat_mark_bypass")
_MIN_BEHIND_SHEET_M_MIN = 0.015
_MIN_BEHIND_SHEET_M_MAX = 0.12
_MIN_BEHIND_SHEET_M_DEFAULT = 0.042


def _read_persisted_ready_gate(raw_sess: Dict[str, Any]) -> Tuple[str, bool]:
    # Old LM configs also used string/number booleans (v4_rig_loader::AsBool).
    # Show that bypass honestly on GET, but do not accept these forms on POST.
    if "ready_gate" not in raw_sess:
        legacy = raw_sess.get("require_ready_ball")
        if ((type(legacy) is str and legacy.lower() in ("0", "false", "no", "off"))
                or (type(legacy) in (int, float) and legacy == 0)):
            return "mat_mark_bypass", False
    try:
        return _parse_ready_gate_request(raw_sess)
    except ValueError:
        # Never promote an invalid or partially written pair via legacy false.
        return "p6_required", True


def _parse_ready_gate_request(body: Dict[str, Any]) -> Tuple[str, bool]:
    has_rg = "ready_gate" in body
    has_req = "require_ready_ball" in body
    if has_rg:
        rg = body["ready_gate"]
        if type(rg) is not str or rg not in _VALID_READY_GATES:
            raise ValueError("ready_gate must be 'p6_required' or 'mat_mark_bypass'")
        req = (rg == "p6_required")
        if has_req:
            raw_req = body["require_ready_ball"]
            if type(raw_req) is not bool:
                raise ValueError("require_ready_ball must be boolean")
            if raw_req is not req:
                raise ValueError("ready_gate and require_ready_ball must agree")
        return rg, req
    if has_req:
        raw_req = body["require_ready_ball"]
        if type(raw_req) is not bool:
            raise ValueError("require_ready_ball must be boolean")
        return ("p6_required" if raw_req else "mat_mark_bypass"), raw_req
    return "p6_required", True


def _read_persisted_min_behind_sheet_m(raw_sess: Dict[str, Any]) -> float:
    raw = raw_sess.get("min_behind_sheet_m", _MIN_BEHIND_SHEET_M_DEFAULT)
    if isinstance(raw, bool):
        return _MIN_BEHIND_SHEET_M_DEFAULT
    try:
        val = float(raw)
    except (TypeError, ValueError):
        return _MIN_BEHIND_SHEET_M_DEFAULT
    if not math.isfinite(val):
        return _MIN_BEHIND_SHEET_M_DEFAULT
    return max(_MIN_BEHIND_SHEET_M_MIN, min(_MIN_BEHIND_SHEET_M_MAX, val))


def _read_persisted_piv_period_us(raw_sess: Dict[str, Any]) -> Optional[int]:
    raw = raw_sess.get("piv_period_us")
    if raw is None or raw == "" or isinstance(raw, bool):
        return None
    if type(raw) is int and PIV_PERIOD_MIN_US <= raw <= PIV_PERIOD_MAX_US:
        return raw
    if isinstance(raw, str) and raw.strip().isdigit():
        val = int(raw.strip())
        if PIV_PERIOD_MIN_US <= val <= PIV_PERIOD_MAX_US:
            return val
    return None


def _read_persisted_beam_path_mm(raw_sess: Dict[str, Any]) -> float:
    raw = raw_sess.get("beam_path_mm", BEAM_PATH_DEFAULT_MM)
    if isinstance(raw, bool) or raw is None:
        return BEAM_PATH_DEFAULT_MM
    try:
        val = float(raw)
    except (TypeError, ValueError):
        return BEAM_PATH_DEFAULT_MM
    if not math.isfinite(val) or not (BEAM_PATH_MIN_MM <= val <= BEAM_PATH_MAX_MM):
        return BEAM_PATH_DEFAULT_MM
    return round(val, 2)


def _read_persisted_target_a(raw_sess: Dict[str, Any]) -> float:
    raw = raw_sess.get("target_a", TARGET_A_DEFAULT)
    if isinstance(raw, bool) or raw is None:
        return TARGET_A_DEFAULT
    try:
        val = float(raw)
    except (TypeError, ValueError):
        return TARGET_A_DEFAULT
    if not math.isfinite(val) or not (2.0 <= val <= 9.0):
        return TARGET_A_DEFAULT
    return round(val, 1)


def _normalize_play_mode(raw: Any) -> str:
    if isinstance(raw, str):
        val = raw.strip().lower()
        if val in PLAY_MODES:
            return val
    return "auto"


def _compute_effective_play_mode(play_mode: str, sim_club: Optional[str]) -> str:
    pm = _normalize_play_mode(play_mode)
    if pm == "putt":
        return "putt"
    if pm == "full_swing":
        return "full_swing"
    if isinstance(sim_club, str) and sim_club.strip().lower() in ("putter", "pt"):
        return "putt"
    return "full_swing"


def _read_persisted_exposure_settings(raw_sess: Dict[str, Any]) -> Tuple[str, int, int]:
    exp_raw = raw_sess.get("exposure_mode", "indoor")
    exp_mode = exp_raw.strip().lower() if isinstance(exp_raw, str) and exp_raw.strip().lower() in EXPOSURE_MODES else "indoor"
    hold_raw = raw_sess.get("outdoor_hold_us", OUTDOOR_HOLD_DEFAULT_US)
    hold_us = hold_raw if (type(hold_raw) is int and OUTDOOR_HOLD_MIN_US <= hold_raw <= OUTDOOR_HOLD_MAX_US) else OUTDOOR_HOLD_DEFAULT_US
    h0_raw = raw_sess.get("outdoor_max_hold0_us", OUTDOOR_MAX_HOLD0_DEFAULT_US)
    h0_us = h0_raw if (type(h0_raw) is int and OUTDOOR_MAX_HOLD0_MIN_US <= h0_raw <= OUTDOOR_MAX_HOLD0_MAX_US) else OUTDOOR_MAX_HOLD0_DEFAULT_US
    return exp_mode, hold_us, h0_us


def _parse_optional_piv_period_us(raw: Any) -> Optional[int]:
    if raw is None or raw == "":
        return None
    if type(raw) is not int or not (PIV_PERIOD_MIN_US <= raw <= PIV_PERIOD_MAX_US):
        raise ValueError(f"piv_period_us must be null or integer {PIV_PERIOD_MIN_US}..{PIV_PERIOD_MAX_US}")
    return raw


def _parse_beam_path_mm(raw: Any) -> float:
    if isinstance(raw, bool) or raw is None:
        raise ValueError(f"beam_path_mm must be a number within {BEAM_PATH_MIN_MM}..{BEAM_PATH_MAX_MM} mm")
    try:
        val = float(raw)
    except (TypeError, ValueError) as exc:
        raise ValueError(f"beam_path_mm must be a number within {BEAM_PATH_MIN_MM}..{BEAM_PATH_MAX_MM} mm") from exc
    if not math.isfinite(val) or not (BEAM_PATH_MIN_MM <= val <= BEAM_PATH_MAX_MM):
        raise ValueError(f"beam_path_mm must be within {BEAM_PATH_MIN_MM}..{BEAM_PATH_MAX_MM} mm")
    return round(val, 2)


def _parse_target_a(raw: Any) -> float:
    if isinstance(raw, bool) or raw is None:
        raise ValueError("target_a must be a number within 2.0..9.0 A")
    try:
        val = float(raw)
    except (TypeError, ValueError) as exc:
        raise ValueError("target_a must be a number within 2.0..9.0 A") from exc
    if not math.isfinite(val) or not (2.0 <= val <= 9.0):
        raise ValueError("target_a must be within 2.0..9.0 A")
    return round(val, 1)


def _effective_roi_height_from_profile(hardware_profile: Any) -> int:
    env_raw = os.environ.get("PITRAC_V4_ROI_HEIGHT")
    if env_raw is not None:
        s = env_raw.strip().strip('"').strip()
        if s.isascii() and s.isdecimal():
            val = int(s)
            if 64 <= val <= 1400 and (val % 4) == 0:
                return val
    prof_h = getattr(hardware_profile, "roi_height", 1400)
    if type(prof_h) is int and 64 <= prof_h <= 1400 and (prof_h % 4) == 0:
        return prof_h
    return 1400
_IMAGE_FORMAT_EXT = {"PNG": ".png", "JPEG": ".jpg", "BMP": ".bmp", "WEBP": ".webp"}
_STATE_CHANGING_METHODS = frozenset({"POST", "PUT", "DELETE", "PATCH"})
_MULTIPART_UPLOAD_PATHS = frozenset({"/api/testing/upload-image", "/api/pico/flash"})
_BINARY_UPLOAD_PATHS = frozenset({"/api/v2/board/ota/upload"})
_DEFAULT_OPERATOR_TOKEN_FILE = "/etc/pitrac/operator.token"
_DEFAULT_INTERNAL_TOKEN_FILE = "/etc/pitrac/internal.token"


def _load_secret_value(env_var: str, file_env_var: str, default_path: str) -> str:
    direct = os.environ.get(env_var, "").strip()
    if direct:
        return direct
    token_file = Path(os.environ.get(file_env_var) or default_path)
    try:
        if token_file.is_file() and not token_file.is_symlink():
            return token_file.read_text(encoding="utf-8").strip()
    except OSError:
        pass
    return ""


def _is_loopback_client(host: Optional[str], *, allow_testclient: bool) -> bool:
    if not host:
        return bool(allow_testclient)
    h = host.strip().lower()
    if h in ("127.0.0.1", "::1", "localhost", "::ffff:127.0.0.1"):
        return True
    if allow_testclient and h == "testclient":
        return True
    return False


def _extract_bearer_or_header_token(request: Request) -> str:
    hdr = request.headers.get("x-pitrac-token", "").strip()
    if hdr:
        return hdr
    auth = request.headers.get("authorization", "").strip()
    if auth.lower().startswith("bearer "):
        return auth[7:].strip()
    return ""


def _validate_and_identify_image(payload: bytes) -> str:
    """Validate actual image bytes (never trusting Content-Type) and return canonical extension."""
    try:
        from PIL import Image

        with Image.open(io.BytesIO(payload)) as img:
            fmt = (img.format or "").upper()
            width, height = img.size
            if fmt not in _IMAGE_FORMAT_EXT:
                raise ValueError(f"Unsupported image format '{fmt or 'unknown'}'")
            if width <= 0 or height <= 0 or width > MAX_TEST_IMAGE_DIM or height > MAX_TEST_IMAGE_DIM:
                raise ValueError(f"Image dimensions {width}x{height} outside allowed bounds")
            img.verify()
        with Image.open(io.BytesIO(payload)) as img:
            img.load()
        return _IMAGE_FORMAT_EXT[fmt]
    except ImportError as exc:
        raise ValueError("Image decoder unavailable") from exc


CHARUCO_SQUARES_X = 8
CHARUCO_SQUARES_Y = 11
CHARUCO_SQUARE_LENGTH = 0.023
CHARUCO_MARKER_LENGTH = 0.017

LENS_CALIBRATION_FEED = "lens calibration feed"
LENS_PREVIEW = "lens preview"

# Locked to defeat AE/AWB/tuning drift across calibration frames (sub-pixel
# corner bias). Tuning file matches production rcPi5GS.sh; shutter is shorter
# than production (11 vs 20 ms) to limit hand-tremor blur.
RPICAM_TUNING_FILE = "/usr/share/libcamera/ipa/rpi/pisp/imx296_noir.json"
RPICAM_CAL_SHUTTER_US = 11000
RPICAM_CAL_GAIN = 1.3


class RpicamVideoStream:
    """cv2.VideoCapture-compatible wrapper around rpicam-vid for Pi CSI cameras."""

    _MAX_BUF = 10 * 1024 * 1024  # 10 MB — far larger than any single JPEG frame

    def __init__(self, camera_index: int, width: int, height: int):
        import cv2
        import numpy as np
        self._cv2 = cv2
        self._np = np
        self._width = width
        self._height = height
        self._actual_width: Optional[int] = None
        self._actual_height: Optional[int] = None
        self._buf = bytearray()
        self._proc = subprocess.Popen(
            [
                "rpicam-vid", "--camera", str(camera_index),
                "--width", str(width), "--height", str(height),
                "--framerate", "15",
                "--codec", "mjpeg", "--quality", "100", "--output", "-",
                "--timeout", "0", "--nopreview",
                "--shutter", str(RPICAM_CAL_SHUTTER_US),
                "--gain", str(RPICAM_CAL_GAIN),
                "--awbgains", "1.0,1.0",
                "--denoise", "cdn_off",
                "--tuning-file", RPICAM_TUNING_FILE,
            ],
            stdout=subprocess.PIPE, stderr=subprocess.DEVNULL,
        )
        self._opened = self._proc.poll() is None

    def isOpened(self) -> bool:
        return self._opened and self._proc.poll() is None

    def read(self):
        """Read one JPEG frame, decode to BGR numpy array."""
        CHUNK = 65536
        while self.isOpened():
            data = self._proc.stdout.read(CHUNK)
            if not data:
                self._opened = False
                return False, None
            self._buf.extend(data)

            # Guard against unbounded growth from a corrupted stream
            if len(self._buf) > self._MAX_BUF:
                self._buf.clear()
                continue

            # Scan for a complete JPEG (SOI 0xFFD8 … EOI 0xFFD9)
            start = self._buf.find(b'\xff\xd8')
            if start < 0:
                self._buf.clear()
                continue
            end = self._buf.find(b'\xff\xd9', start + 2)
            if end < 0:
                continue
            jpeg = bytes(self._buf[start:end + 2])
            del self._buf[:end + 2]
            frame = self._cv2.imdecode(
                self._np.frombuffer(jpeg, self._np.uint8), self._cv2.IMREAD_COLOR)
            if frame is not None:
                if self._actual_width is None:
                    self._actual_height, self._actual_width = frame.shape[:2]
                return True, frame
        return False, None

    def set(self, prop_id, value):
        pass  # resolution is fixed at construction

    def get(self, prop_id):
        import cv2
        if prop_id == cv2.CAP_PROP_FRAME_WIDTH:
            return float(self._actual_width or self._width)
        if prop_id == cv2.CAP_PROP_FRAME_HEIGHT:
            return float(self._actual_height or self._height)
        return 0.0

    def release(self):
        if self._proc and self._proc.poll() is None:
            self._proc.terminate()
            try:
                self._proc.wait(timeout=3)
            except subprocess.TimeoutExpired:
                self._proc.kill()
        if self._proc and self._proc.stderr:
            try:
                err = self._proc.stderr.read()
                if err:
                    logger.debug(f"rpicam-vid stderr: {err.decode(errors='replace').strip()}")
            except Exception:
                pass
        self._opened = False

    def __del__(self):
        self.release()


def open_camera(camera_index: int, width: int = 1280, height: int = 720):
    """Open a camera, falling back to rpicam-vid for Pi CSI cameras."""
    import cv2
    cap = cv2.VideoCapture(camera_index)
    if cap.isOpened():
        # Validate with a test read — some V4L2 nodes report open but can't capture
        ret, frame = cap.read()
        if ret and frame is not None:
            cap.set(cv2.CAP_PROP_FRAME_WIDTH, width)
            cap.set(cv2.CAP_PROP_FRAME_HEIGHT, height)
            return cap
        logger.info(f"cv2.VideoCapture({camera_index}) opened but test read failed")
        cap.release()

    if shutil.which("rpicam-vid"):
        logger.info(f"cv2.VideoCapture({camera_index}) unusable, trying rpicam-vid")
        stream = RpicamVideoStream(camera_index, width, height)
        if stream.isOpened():
            ret, frame = stream.read()
            if ret and frame is not None:
                return stream
            logger.info(f"rpicam-vid started but no frames for camera {camera_index}")
        stream.release()

    return None


class PiTracServer:

    _BASE_DIR = Path(__file__).resolve().parent

    def __init__(self):
        self.app = FastAPI(title="PiTrac Dashboard", lifespan=self._lifespan)
        self.templates = Jinja2Templates(directory=str(self._BASE_DIR / "templates"))
        self.templates.env.globals["asset_version"] = str(int(time.time()))
        self.connection_manager = ConnectionManager()
        self.shot_store = ShotDataStore()
        self.parser = ShotDataParser()
        self.db = Database(DB_PATH)
        self.config_manager = ConfigurationManager(self.db)
        # M0/M1 INVARIANT (Rev 3.1 §2.1): Resolve and cross-check hardware profile BEFORE
        # initializing any hardware manager, process spawner, or SPI/GPIO routine.
        self.hardware_profile = resolve_runtime_hardware_profile(self.config_manager)
        self.config_manager.set_provisioned_hardware_profile(self.hardware_profile)

        # W2-2 Option A: Preserve Tailscale/LAN bind while enforcing Origin/Content-Type CSRF,
        # configured operator token/PIN for mutating operator routes, and loopback/token isolation
        # for /api/internal/*.
        self._testing_mode = os.environ.get("TESTING", "").strip().lower() == "true"
        self.operator_token = _load_secret_value(
            "PITRAC_OPERATOR_TOKEN", "PITRAC_OPERATOR_TOKEN_FILE", _DEFAULT_OPERATOR_TOKEN_FILE
        )
        self.internal_token = _load_secret_value(
            "PITRAC_INTERNAL_TOKEN", "PITRAC_INTERNAL_TOKEN_FILE", _DEFAULT_INTERNAL_TOKEN_FILE
        )
        self.require_operator_auth = bool(
            self.operator_token
            or os.environ.get("PITRAC_REQUIRE_OPERATOR_AUTH", "").strip() == "1"
            or not self._testing_mode
        )
        self.allowed_origins = {
            o.strip().lower()
            for o in os.environ.get("PITRAC_ALLOWED_ORIGINS", "").split(",")
            if o.strip()
        }

        self.v2_board_manager = V2BoardManager() if self.hardware_profile.is_board_v4 else None
        def _load_server_flash_timing_cal():
            cal_file = Path(os.environ.get("PITRAC_FLASH_TIMING_CAL_FILE") or "/etc/pitrac/flash-timing-cal.json")
            if cal_file.is_file():
                try:
                    loaded = json.loads(cal_file.read_text(encoding="utf-8"))
                    if isinstance(loaded, dict):
                        return loaded
                except (OSError, ValueError):
                    return None
            return self.config_manager.get_config("gs_config.board_v4.session.flash_timing_calibration")

        self.v2_camera_manager = (
            V2CameraManager(
                images_dir=str(IMAGES_DIR),
                swap_cameras_fn=lambda: bool(self.config_manager.get_config("gs_config.board_v4.session.swap_cameras")),
                flash_timing_calibration_fn=_load_server_flash_timing_cal,
            )
            if self.hardware_profile.is_board_v4
            else None
        )
        self.templates.env.globals["is_board_v4"] = self.hardware_profile.is_board_v4
        self.pitrac_manager = PiTracProcessManager(
            self.config_manager,
            board_v4_mode=self.hardware_profile.is_board_v4,
        )
        self.calibration_manager = CalibrationManager(
            self.config_manager,
            board_v4_mode=self.hardware_profile.is_board_v4,
        )
        self.testing_manager = TestingToolsManager(self.config_manager)
        self.pico_lock = asyncio.Lock()
        self.pico_manager = PicoManager(self.config_manager, self.pico_lock, pitrac_manager=self.pitrac_manager)
        self.strobe_calibration_manager = StrobeCalibrationManager(
            self.config_manager, self.pico_lock,
            serial_owner=self.pico_manager.serial_owner,
            pitrac_manager=self.pitrac_manager,
            v2_board_manager=self.v2_board_manager,
            board_v4_mode=self.hardware_profile.is_board_v4,
        )
        self.update_manager = UpdateManager()
        self.update_manager.set_broadcast_callback(self.connection_manager.broadcast)
        self.session_repo = SessionRepository(self.db)
        self._power_clock_fn = time.monotonic
        self._ssh_active_fn = self._detect_active_ssh_sessions
        self._last_power_activity_mono: float = self._power_clock_fn()
        self._last_power_activity_iso: str = datetime.now().isoformat()
        self._last_power_event: str = "startup"
        self._last_power_event_detail: str = ""
        self._sleep_state: str = "awake"
        self._wake_needs_live_rearm: bool = False
        self._auto_shutdown_triggered: bool = False
        self._auto_shutdown_uncertain: bool = False
        self._auto_shutdown_retry_after_mono: float = 0.0
        self._auto_shutdown_last_error: Optional[str] = None
        self.shot_repo = ShotRepository(self.db)
        self.sim_delivery_ledger = SimDeliveryLedgerRepository(self.db)
        self._active_lm_session_id: Optional[str] = None
        self._retired_lm_sessions: set[str] = set()
        self._session_epoch_retired_ms: Optional[int] = None
        metadata = self.config_manager.load_configurations_metadata()
        self.session_timeout_minutes = metadata.get("storage", {}).get("sessionTimeoutMinutes", {}).get("default", 30)
        self.image_cap_mb = metadata.get("storage", {}).get("imageStorageCapMB", {}).get("default", 5000)
        self.retention = ImageRetention(self.session_repo, self.shot_repo, IMAGES_DIR, self.image_cap_mb)
        self.sim_connection_manager = ConnectionManager()
        sim_repo = SimulatorRepository(self.db)
        if import_legacy_settings(KeyValueRepository(self.db, "settings"), sim_repo):
            self.config_manager.reload()
        self.sim_manager = SimManager(
            sim_repo, broadcast=self.sim_connection_manager.broadcast, on_result=self._store_sim_result
        )
        self.shutdown_flag = False
        self.background_tasks: set[asyncio.Task] = set()
        self._active_cameras: Dict[int, str] = {}  # camera_index -> endpoint name
        IMAGES_DIR.mkdir(parents=True, exist_ok=True)

        self.app.mount("/static", StaticFiles(directory=str(self._BASE_DIR / "static")), name="static")
        self.app.mount("/images", StaticFiles(directory=str(IMAGES_DIR)), name="images")

        self._setup_security_middleware()
        self._setup_routes()

    def _retire_active_lm_session(self) -> None:
        if self._active_lm_session_id:
            self._retired_lm_sessions.add(self._active_lm_session_id)
            self._active_lm_session_id = None
        if self._sleep_state in ("sleeping", "waking_rearming"):
            self._sleep_state = "awake"
        self._session_epoch_retired_ms = int(datetime.now().timestamp() * 1000)

    def _activate_lm_session(self, session_id: str) -> bool:
        sid = session_id.strip()
        if not sid or sid in self._retired_lm_sessions:
            return False
        if self._active_lm_session_id and self._active_lm_session_id != sid:
            self._retired_lm_sessions.add(self._active_lm_session_id)
        self._active_lm_session_id = sid
        self._session_epoch_retired_ms = None
        return True

    def _check_lm_session_current(self, shot: ShotData) -> Tuple[bool, str]:
        sid = getattr(shot, "session_id", None)
        if not sid:
            if self.hardware_profile.is_board_v4:
                return False, "MISSING_SESSION_ID"
            if (
                self._session_epoch_retired_ms is not None
                and getattr(shot, "captured_unix_ms", None) is not None
                and shot.captured_unix_ms <= self._session_epoch_retired_ms
            ):
                return False, "CROSS_SESSION_WITHHELD"
            return True, ""
        if sid in self._retired_lm_sessions:
            return False, "CROSS_SESSION_WITHHELD"
        if self._active_lm_session_id is not None:
            if sid != self._active_lm_session_id:
                return False, "CROSS_SESSION_WITHHELD"
            return True, ""
        if self._session_epoch_retired_ms is not None:
            # Post-retire orphaned hit without session_start registration for a newer session.
            return False, "CROSS_SESSION_WITHHELD"
        return True, ""

    def _is_origin_allowed(self, url_value: str, host_header: str, scheme: str) -> bool:
        try:
            parsed = urlsplit(url_value)
        except ValueError:
            return False
        if parsed.scheme not in ("http", "https") or not parsed.netloc:
            return False
        origin_norm = f"{parsed.scheme.lower()}://{parsed.netloc.lower()}"
        if origin_norm in self.allowed_origins:
            return True
        if host_header and parsed.scheme == scheme and parsed.netloc.lower() == host_header.strip().lower():
            return True
        return False

    def _setup_security_middleware(self) -> None:
        # Serialize role mutation/reset with capture admission and the entire
        # solve/import. Never queue a live start or put Stop behind this lock.
        raw12_operation = asyncio.Lock()

        @self.app.middleware("http")
        async def security_guard(request: Request, call_next):
            path = request.url.path
            method = request.method.upper()

            # 1) /api/internal/* -> loopback-only + optional internal token (no forwarded proxies)
            if path.startswith("/api/internal/"):
                client_host = request.client.host if request.client else None
                if request.headers.get("x-forwarded-for") or request.headers.get("forwarded"):
                    return JSONResponse(
                        status_code=403,
                        content={"ok": False, "error": "INTERNAL_LOOPBACK_ONLY", "message": "Forwarded requests forbidden on internal endpoints"},
                    )
                if not _is_loopback_client(client_host, allow_testclient=self._testing_mode):
                    return JSONResponse(
                        status_code=403,
                        content={"ok": False, "error": "INTERNAL_LOOPBACK_ONLY", "message": "Internal endpoints require loopback access"},
                    )
                if self.internal_token:
                    provided_int = request.headers.get("x-pitrac-internal-token", "").strip()
                    if not provided_int or not hmac.compare_digest(provided_int.encode(), self.internal_token.encode()):
                        return JSONResponse(
                            status_code=403,
                            content={"ok": False, "error": "INTERNAL_TOKEN_REQUIRED", "message": "Invalid or missing X-PiTrac-Internal-Token"},
                        )
                if method in _STATE_CHANGING_METHODS:
                    origin = request.headers.get("origin")
                    if (request.headers.get("sec-fetch-site") == "cross-site" or
                        (origin and not self._is_origin_allowed(origin, request.headers.get("host", ""), request.url.scheme))):
                        return JSONResponse(status_code=403, content={"error": "CSRF_BLOCKED"})
                    if request.headers.get("content-type", "").split(";", 1)[0].strip().lower() != "application/json":
                        return JSONResponse(status_code=415, content={"error": "UNSUPPORTED_MEDIA_TYPE"})
                return await call_next(request)

            # 2) State-changing operator API routes -> strict Origin/Referer + Content-Type CSRF + operator token
            privileged_read = path in {"/api/strobe-calibration/diagnostics", "/api/strobe-calibration/dac-start",
                                       "/api/v2/calibration/raw12/guided/status",
                                       "/api/pico/rms-stream", "/api/update/check", "/api/update/branches"}
            if path.startswith("/api/") and (method in _STATE_CHANGING_METHODS or privileged_read):
                sec_fetch = request.headers.get("sec-fetch-site", "").strip().lower()
                if sec_fetch == "cross-site":
                    return JSONResponse(
                        status_code=403,
                        content={"ok": False, "error": "CSRF_BLOCKED", "message": "Cross-site state-changing request rejected"},
                    )

                host_header = request.headers.get("host", "")
                origin = request.headers.get("origin", "").strip()
                referer = request.headers.get("referer", "").strip()
                if origin:
                    if not self._is_origin_allowed(origin, host_header, request.url.scheme):
                        return JSONResponse(
                            status_code=403,
                            content={"ok": False, "error": "CSRF_ORIGIN_MISMATCH", "message": "Origin header does not match server host"},
                        )
                elif referer:
                    if not self._is_origin_allowed(referer, host_header, request.url.scheme):
                        return JSONResponse(
                            status_code=403,
                            content={"ok": False, "error": "CSRF_REFERER_MISMATCH", "message": "Referer header does not match server host"},
                        )

                raw_ct = request.headers.get("content-type", "")
                media_type = raw_ct.split(";", 1)[0].strip().lower()
                if path in _BINARY_UPLOAD_PATHS:
                    if media_type != "application/octet-stream":
                        return JSONResponse(
                            status_code=415,
                            content={"ok": False, "error": "UNSUPPORTED_MEDIA_TYPE", "message": "Expected Content-Type: application/octet-stream"},
                        )
                elif path in _MULTIPART_UPLOAD_PATHS:
                    if media_type and media_type != "multipart/form-data":
                        return JSONResponse(
                            status_code=415,
                            content={"ok": False, "error": "UNSUPPORTED_MEDIA_TYPE", "message": "Expected Content-Type: multipart/form-data"},
                        )
                else:
                    # Reject simple form/text CSRF media types on JSON API routes
                    if media_type and media_type != "application/json":
                        return JSONResponse(
                            status_code=415,
                            content={"ok": False, "error": "UNSUPPORTED_MEDIA_TYPE", "message": "Expected Content-Type: application/json"},
                        )

                test_peer = self._testing_mode and _is_loopback_client(request.client.host if request.client else None, allow_testclient=True)
                if self.require_operator_auth or not test_peer:
                    if not self.operator_token:
                        return JSONResponse(
                            status_code=503,
                            content={
                                "ok": False,
                                "error": "OPERATOR_AUTH_NOT_CONFIGURED",
                                "message": (
                                    "Operator token/PIN is not configured on this host. "
                                    "Set PITRAC_OPERATOR_TOKEN or /etc/pitrac/operator.token."
                                ),
                            },
                        )
                    provided = _extract_bearer_or_header_token(request)
                    if not provided or not hmac.compare_digest(provided.encode(), self.operator_token.encode()):
                        return JSONResponse(
                            status_code=401,
                            content={
                                "ok": False,
                                "error": "OPERATOR_AUTH_REQUIRED",
                                "message": "Valid operator token/PIN required in X-PiTrac-Token header.",
                            },
                        )

                    if method in _STATE_CHANGING_METHODS:
                        if not origin and not referer:
                            return JSONResponse(status_code=403, content={"error": "CSRF_ORIGIN_REQUIRED"})
                        if not media_type:
                            return JSONResponse(status_code=415, content={"error": "UNSUPPORTED_MEDIA_TYPE"})

            if method == "POST" and path in {
                "/api/v2/cameras/swap", "/api/v2/session/config",
                "/api/v2/calibration/raw12/guided/start", "/api/v2/calibration/raw12/solve-all",
                "/api/v2/calibration/raw12/reset",
            }:
                if raw12_operation.locked():
                    return JSONResponse(status_code=409, content={"ok": False, "error": "CALIBRATION_BUSY"})
                async with raw12_operation:
                    return await call_next(request)
            return await call_next(request)

    @asynccontextmanager
    async def _lifespan(self, app: FastAPI):
        await self.startup_event()
        try:
            yield
        finally:
            await self.shutdown_event()

    def _setup_routes(self) -> None:

        @self.app.get("/", response_class=HTMLResponse)
        async def dashboard(request: Request) -> Response:
            return self.templates.TemplateResponse(
                request,
                "dashboard.html",
                context={"shot": self.shot_store.get().to_dict()},
            )

        @self.app.websocket("/ws")
        async def websocket_endpoint(websocket: WebSocket) -> None:
            await self.connection_manager.connect(websocket)

            await websocket.send_json(self.shot_store.get().to_dict())

            try:
                while True:
                    await websocket.receive_text()
            except WebSocketDisconnect:
                self.connection_manager.disconnect(websocket)
                logger.info("WebSocket client disconnected normally")
            except Exception as e:
                logger.error(f"WebSocket error: {e}")
                self.connection_manager.disconnect(websocket)

        @self.app.get("/api/shot")
        async def get_current_shot() -> Dict[str, Any]:
            return self.shot_store.get().to_dict()

        @self.app.get("/api/history")
        async def get_shot_history(limit: int = 10) -> list:
            return [shot.to_dict() for shot in self.shot_store.get_history(limit)]

        @self.app.get("/api/images/{filename:path}", response_model=None)
        async def get_image(filename: str):
            image_path = (IMAGES_DIR / filename).resolve()
            if not image_path.is_relative_to(IMAGES_DIR.resolve()):
                return {"error": "Image not found"}
            if image_path.exists() and image_path.is_file():
                return FileResponse(image_path)
            return {"error": "Image not found"}

        @self.app.post("/api/reset")
        async def reset_shot() -> Dict[str, Optional[str]]:
            shot_data = self.shot_store.reset()
            await self.connection_manager.broadcast(shot_data.to_dict())
            logger.info("Shot data reset via API")
            return {"status": "reset", "timestamp": shot_data.timestamp}

        def sim_error(e: Exception) -> JSONResponse:
            if isinstance(e, SimSettingsError):
                return JSONResponse(status_code=400, content={"error": str(e), "fields": e.fields})
            return JSONResponse(status_code=404, content={"error": "Unknown simulator"})

        async def json_body(request: Request) -> Any:
            try:
                return await request.json()
            except ValueError:
                return None

        @self.app.get("/api/sims/types")
        async def get_sim_types() -> List[Dict[str, Any]]:
            return self.sim_manager.types()

        @self.app.get("/api/sims")
        async def get_sims() -> List[Dict[str, Any]]:
            return self.sim_manager.status()

        @self.app.post("/api/sims")
        async def create_sim(request: Request):
            try:
                return self.sim_manager.create(await json_body(request))
            except SimSettingsError as e:
                return sim_error(e)

        @self.app.post("/api/sims/test")
        async def test_sim(request: Request):
            try:
                return await self.sim_manager.test_connection(await json_body(request))
            except SimSettingsError as e:
                return sim_error(e)

        @self.app.put("/api/sims/{sim_id}")
        async def update_sim(sim_id: str, request: Request):
            try:
                return self.sim_manager.update(sim_id, await json_body(request))
            except (SimSettingsError, KeyError) as e:
                return sim_error(e)

        @self.app.delete("/api/sims/{sim_id}")
        async def delete_sim(sim_id: str):
            try:
                self.sim_manager.delete(sim_id)
            except KeyError as e:
                return sim_error(e)
            return {"deleted": sim_id}

        @self.app.post("/api/sims/{sim_id}/{action}")
        async def sim_action(sim_id: str, action: str):
            if action not in ("connect", "disconnect") or self.sim_manager.repo.get(sim_id) is None:
                return JSONResponse(status_code=404, content={"error": "Unknown simulator"})
            try:
                await getattr(self.sim_manager, action)(sim_id)
            except KeyError:
                return JSONResponse(status_code=409, content={"error": "Turn this simulator on first"})
            return self.sim_manager.status()

        @self.app.websocket("/ws/sims")
        async def websocket_sims(websocket: WebSocket) -> None:
            await self.sim_connection_manager.connect(websocket)
            try:
                await websocket.send_json({"type": "sim_status", "sims": self.sim_manager.status()})
                while True:
                    await websocket.receive_text()
            except WebSocketDisconnect:
                self.sim_connection_manager.disconnect(websocket)
            except Exception:
                self.sim_connection_manager.disconnect(websocket)

        @self.app.post("/api/internal/shot-result")
        async def receive_shot_result(request: Request) -> Dict[str, Any]:
            """Receives shot results from the C++ pitrac_lm process via HTTP POST."""
            try:
                body = await request.json()
            except Exception as exc:
                raise HTTPException(status_code=400, detail=f"Invalid JSON payload: {exc}") from exc
            if not isinstance(body, dict):
                raise HTTPException(status_code=400, detail="Shot result body must be a JSON object")

            raw_rt = body.get("result_type", 0)
            if isinstance(raw_rt, bool):
                raise HTTPException(status_code=400, detail="Invalid result_type boolean")
            try:
                result_type_int = int(raw_rt or 0)
            except (TypeError, ValueError) as exc:
                raise HTTPException(status_code=400, detail="Invalid result_type") from exc
            result_type_str = self.parser._get_result_type_string(result_type_int)
            message = str(body.get("message") or "")

            # Club changes the C++ already applied; not for the dashboard, history or sims
            if result_type_str == "Control Message":
                return self._shot_result_reply()

            is_status = result_type_str in self.parser._get_status_message_strings()

            if is_status:
                shot_data = replace(
                    self.shot_store.get(),
                    result_type=result_type_str,
                    message=message,
                    timestamp=datetime.now().isoformat(),
                )
            elif result_type_str == "Hit":
                # Rev 3.1 §7 D1: Persist-first atomic admission keyed by UNIQUE(event_key)
                # BEFORE scheduling any simulator dispatch, preserving MetricValidity!
                if self.hardware_profile.is_board_v4 and not (isinstance(body.get("event_key"), str) and body["event_key"].strip()):
                    raise HTTPException(status_code=422, detail="Board v4 hit requires a stable producer event_key")
                raw_sess = body.get("session_id")
                incoming_sess = raw_sess.strip() if isinstance(raw_sess, str) and raw_sess.strip() else None
                # On a fresh boot only (no active session and no prior retire boundary), bind
                # first non-retired, non-stale session_id. Incoming hits NEVER displace or retire
                # an active LM session!
                if (
                    incoming_sess is not None
                    and incoming_sess not in self._retired_lm_sessions
                    and self._active_lm_session_id is None
                    and self._session_epoch_retired_ms is None
                    and body.get("stale_for_sim") is not True
                ):
                    self._active_lm_session_id = incoming_sess
                try:
                    admitted = await admit_and_dispatch_hit(
                        body=body,
                        result_type_str=result_type_str,
                        session_repo=self.session_repo,
                        shot_repo=self.shot_repo,
                        ledger_repo=self.sim_delivery_ledger,
                        sim_manager=self.sim_manager,
                        session_timeout_minutes=self.session_timeout_minutes,
                        background_scheduler=self._run_in_background,
                        strict_board_v4=self.hardware_profile.is_board_v4,
                        active_session_id=self._active_lm_session_id,
                        session_validator=self._check_lm_session_current,
                    )
                except InvalidShotPayloadError as exc:
                    raise HTTPException(status_code=400, detail=str(exc)) from exc
                if admitted["duplicate"]:
                    return self._shot_result_reply()
                self._record_power_activity("shot_result", str(body.get("event_key") or ""))
                shot_data = admitted["shot_data"]
            else:
                try:
                    speed_mps = float(body.get("speed_mps") or 0.0)
                    launch_angle = float(body.get("launch_angle") or 0.0)
                    side_angle = float(body.get("side_angle") or 0.0)
                    carry = float(body.get("carry") or 0.0)
                    back_spin = int(body.get("back_spin") or 0)
                    side_spin = int(body.get("side_spin") or 0)
                except (TypeError, ValueError) as exc:
                    raise HTTPException(status_code=400, detail=f"Invalid non-hit shot numeric field: {exc}") from exc
                speed_mph = speed_mps * MPS_TO_MPH
                shot_data = ShotData(
                    speed=round(speed_mph, 1),
                    carry=carry,
                    launch_angle=round(launch_angle, 1),
                    side_angle=round(side_angle, 1),
                    back_spin=back_spin,
                    side_spin=side_spin,
                    result_type=result_type_str,
                    message=message,
                    timestamp=datetime.now().isoformat(),
                )
                shot_data.shot_id = body.get("shot_id") or int(datetime.now().timestamp() * 1000)
                shot_data.images = list(body.get("images") or [])

            self.shot_store.update(shot_data)
            await self.connection_manager.broadcast(shot_data.to_dict())
            if is_status:
                self._run_in_background(self.sim_manager.on_status(result_type_str))
            return self._shot_result_reply()

        @self.app.post("/api/internal/image-ready")
        async def receive_image_ready(request: Request) -> Dict[str, str]:
            body = await request.json()
            filename = body.get("filename", "")
            if filename:
                await self.connection_manager.broadcast({
                    "type": "image_ready",
                    "filename": filename,
                })
            return {"status": "ok"}

        @self.app.get("/api/internal/config")
        async def internal_config() -> Dict[str, Any]:
            """Merged config consumed by pitrac_lm at startup (replaces the generated JSON file)."""
            return await asyncio.to_thread(self.config_manager.build_generated_config)

        @self.app.get("/api/internal/session-mode")
        async def internal_session_mode() -> Dict[str, Any]:
            """Read-only effective play mode polled by pitrac_lm for SW-1 Putt Mode switching."""
            play_mode = _normalize_play_mode(self.config_manager.get_config("gs_config.board_v4.play_mode"))
            sim_club = self.sim_manager.club
            effective_mode = _compute_effective_play_mode(play_mode, sim_club)
            return {
                "play_mode": play_mode,
                "sim_club": sim_club,
                "effective_mode": effective_mode,
            }

        # Operator auth status / verification helpers (never leak token value)
        @self.app.get("/api/auth/status")
        async def auth_status() -> Dict[str, Any]:
            return {
                "auth_required": self.require_operator_auth,
                "configured": bool(self.operator_token),
            }

        @self.app.post("/api/auth/verify")
        async def auth_verify() -> Dict[str, Any]:
            # Middleware already validated X-PiTrac-Token when require_operator_auth is True
            return {"ok": True, "auth_required": self.require_operator_auth}

        # Board v4 (PiTrac V2) RP2354B daemon, typed diagnostics, OTA, and validated calibration routes
        @self.app.get("/api/v2/board/status")
        async def v2_board_status() -> Dict[str, Any]:
            if self.v2_board_manager is None:
                return JSONResponse(status_code=400, content={"error": "Not a Board v4 host"})
            res = await asyncio.to_thread(self.v2_board_manager.get_status)
            if isinstance(res, dict):
                out = dict(res)
                out["sleep_state"] = self._sleep_state
                out["last_power_event"] = self._last_power_event
                out["wake_needs_live_rearm"] = self._wake_needs_live_rearm
                play_mode = _normalize_play_mode(self.config_manager.get_config("gs_config.board_v4.play_mode"))
                sim_club = self.sim_manager.club
                out["play_mode"] = play_mode
                out["sim_club"] = sim_club
                out["effective_mode"] = _compute_effective_play_mode(play_mode, sim_club)
                return out
            return res

        @self.app.post("/api/v2/board/play-mode")
        async def v2_board_play_mode(request: Request):
            if self.v2_board_manager is None:
                return JSONResponse(status_code=400, content={"error": "Not a Board v4 host"})
            body = await request.json() if await request.body() else {}
            if not isinstance(body, dict):
                return JSONResponse(status_code=400, content={"ok": False, "error": "INVALID_BODY"})
            raw_pm = body.get("play_mode")
            if not isinstance(raw_pm, str) or raw_pm.strip().lower() not in PLAY_MODES:
                return JSONResponse(
                    status_code=400,
                    content={
                        "ok": False,
                        "error": "INVALID_VALUE",
                        "message": "play_mode must be 'auto', 'full_swing', or 'putt'",
                    },
                )
            play_mode = raw_pm.strip().lower()
            ok_set, msg_set, _ = self.config_manager.set_config("gs_config.board_v4.play_mode", play_mode)
            if not ok_set:
                return JSONResponse(status_code=400, content={"ok": False, "error": "CONFIG_ERROR", "message": msg_set})
            sim_club = self.sim_manager.club
            effective_mode = _compute_effective_play_mode(play_mode, sim_club)
            self._record_power_activity("play_mode", f"play_mode={play_mode} effective={effective_mode}")
            return {
                "ok": True,
                "data": {
                    "play_mode": play_mode,
                    "sim_club": sim_club,
                    "effective_mode": effective_mode,
                },
            }

        @self.app.post("/api/v2/board/exposure-mode")
        async def v2_board_exposure_mode(request: Request):
            if self.v2_board_manager is None:
                return JSONResponse(status_code=400, content={"error": "Not a Board v4 host"})
            body = await request.json() if await request.body() else {}
            if not isinstance(body, dict):
                return JSONResponse(status_code=400, content={"ok": False, "error": "INVALID_BODY"})
            raw_sess = self.config_manager.get_config("gs_config.board_v4.session") or {}
            if not isinstance(raw_sess, dict):
                raw_sess = {}
            cur_exp, cur_hold, cur_h0 = _read_persisted_exposure_settings(raw_sess)
            raw_exp = body.get("exposure_mode", cur_exp)
            if not isinstance(raw_exp, str) or raw_exp.strip().lower() not in EXPOSURE_MODES:
                return JSONResponse(
                    status_code=400,
                    content={
                        "ok": False,
                        "error": "INVALID_VALUE",
                        "message": "exposure_mode must be 'indoor' or 'outdoor'",
                    },
                )
            exposure_mode = raw_exp.strip().lower()

            raw_hold = body.get("outdoor_hold_us", cur_hold)
            if type(raw_hold) is not int or not (OUTDOOR_HOLD_MIN_US <= raw_hold <= OUTDOOR_HOLD_MAX_US):
                return JSONResponse(
                    status_code=400,
                    content={
                        "ok": False,
                        "error": "INVALID_VALUE",
                        "message": f"outdoor_hold_us must be integer {OUTDOOR_HOLD_MIN_US}..{OUTDOOR_HOLD_MAX_US}",
                    },
                )
            raw_h0 = body.get("outdoor_max_hold0_us", cur_h0)
            if type(raw_h0) is not int or not (OUTDOOR_MAX_HOLD0_MIN_US <= raw_h0 <= OUTDOOR_MAX_HOLD0_MAX_US):
                return JSONResponse(
                    status_code=400,
                    content={
                        "ok": False,
                        "error": "INVALID_VALUE",
                        "message": f"outdoor_max_hold0_us must be integer {OUTDOOR_MAX_HOLD0_MIN_US}..{OUTDOOR_MAX_HOLD0_MAX_US}",
                    },
                )

            cur_gain_raw = raw_sess.get("shot_analogue_gain", SHOT_GAIN_DEFAULT)
            cur_gain = int(cur_gain_raw) if (type(cur_gain_raw) is int and cur_gain_raw in SHOT_GAIN_ALLOWED) else SHOT_GAIN_DEFAULT
            raw_gain = body.get("shot_gain", cur_gain)
            if type(raw_gain) is not int or raw_gain not in SHOT_GAIN_ALLOWED:
                return JSONResponse(
                    status_code=400,
                    content={
                        "ok": False,
                        "error": "INVALID_VALUE",
                        "message": "shot_gain must be integer 4 or 8",
                    },
                )

            try:
                res = await asyncio.to_thread(
                    self.v2_board_manager.set_exposure_mode,
                    exposure_mode=exposure_mode,
                    outdoor_hold_us=raw_hold,
                    outdoor_max_hold0_us=raw_h0,
                    shot_gain=raw_gain,
                )
            except BoardDaemonUnavailableError as exc:
                return JSONResponse(
                    status_code=503,
                    content={"ok": False, "error": "BOARD_UNAVAILABLE", "message": str(exc)},
                )
            if not isinstance(res, dict) or res.get("ok") is not True:
                if isinstance(res, dict) and res.get("error") == "BOARD_UNAVAILABLE":
                    return JSONResponse(status_code=503, content=res)
                return res

            old_persisted_gain = raw_sess.get("shot_analogue_gain", SHOT_GAIN_DEFAULT)
            updates = {
                "gs_config.board_v4.session.exposure_mode": exposure_mode,
                "gs_config.board_v4.session.outdoor_hold_us": raw_hold,
                "gs_config.board_v4.session.outdoor_max_hold0_us": raw_h0,
                "gs_config.board_v4.session.shot_analogue_gain": raw_gain,
            }
            for k, v in updates.items():
                ok_set, msg_set, _ = self.config_manager.set_config(k, v)
                if not ok_set:
                    return JSONResponse(status_code=500, content={"ok": False, "error": "CONFIG_ERROR", "message": msg_set})
            lm_status = await asyncio.to_thread(self.pitrac_manager.get_status)
            lm_running = bool(lm_status.get("is_running", False))
            self._record_power_activity(
                "exposure_mode",
                f"exposure_mode={exposure_mode} hold={raw_hold}us gain={raw_gain}x",
            )
            data = dict(res.get("data") or {})
            data["shot_analogue_gain"] = raw_gain
            data["lm_restart_required"] = bool(lm_running and old_persisted_gain != raw_gain)
            return {"ok": True, "data": data}

        @self.app.get("/api/v2/board/supervised/status")
        async def v2_board_supervised_status():
            if self.v2_board_manager is None:
                return JSONResponse(status_code=400, content={"error": "Not a Board v4 host"})
            try:
                return await asyncio.to_thread(self.v2_board_manager.get_sup_status)
            except BoardDaemonUnavailableError as exc:
                return JSONResponse(
                    status_code=503,
                    content={"ok": False, "error": "BOARD_UNAVAILABLE", "message": str(exc)},
                )

        @self.app.get("/api/v2/board/shot-ext")
        async def v2_board_shot_ext():
            if self.v2_board_manager is None:
                return JSONResponse(status_code=400, content={"error": "Not a Board v4 host"})
            try:
                return await asyncio.to_thread(self.v2_board_manager.get_shot_ext)
            except BoardDaemonUnavailableError as exc:
                return JSONResponse(
                    status_code=503,
                    content={"ok": False, "error": "BOARD_UNAVAILABLE", "message": str(exc)},
                )

        @self.app.post("/api/v2/board/supervised/cancel")
        async def v2_board_supervised_cancel(request: Request):
            if self.v2_board_manager is None:
                return JSONResponse(status_code=400, content={"error": "Not a Board v4 host"})
            raw_body = await request.body()
            if raw_body:
                try:
                    body = json.loads(raw_body.decode("utf-8"))
                except (json.JSONDecodeError, UnicodeDecodeError):
                    return JSONResponse(status_code=400, content={"ok": False, "error": "INVALID_BODY"})
            else:
                body = {}
            if not isinstance(body, dict):
                return JSONResponse(status_code=400, content={"ok": False, "error": "INVALID_BODY"})
            boot_id = body.get("boot_session_id", 0)
            sup_id = body.get("sup_session_id", 0)
            if (
                type(boot_id) is not int
                or boot_id < 0
                or type(sup_id) is not int
                or sup_id < 0
            ):
                return JSONResponse(
                    status_code=400,
                    content={
                        "ok": False,
                        "error": "INVALID_BODY",
                        "message": "boot_session_id and sup_session_id must be non-negative integers",
                    },
                )
            try:
                return await asyncio.to_thread(
                    self.v2_board_manager.sup_cancel,
                    boot_session_id=boot_id,
                    sup_session_id=sup_id,
                )
            except BoardDaemonUnavailableError as exc:
                return JSONResponse(
                    status_code=503,
                    content={"ok": False, "error": "BOARD_UNAVAILABLE", "message": str(exc)},
                )

        @self.app.get("/api/v2/board/gates")
        async def v2_board_gates() -> Dict[str, Any]:
            return await asyncio.to_thread(self.strobe_calibration_manager.is_strobe_safe)

        @self.app.post("/api/v2/board/reconcile")
        async def v2_board_reconcile() -> Dict[str, Any]:
            if self.v2_board_manager is None:
                return JSONResponse(status_code=400, content={"error": "Not a Board v4 host"})
            return await asyncio.to_thread(self.v2_board_manager.reconcile)

        @self.app.post("/api/v2/board/diagnostic")
        async def v2_board_diagnostic(request: Request):
            if self.v2_board_manager is None:
                return JSONResponse(status_code=400, content={"error": "Not a Board v4 host"})
            body = await request.json() if await request.body() else {}
            if not isinstance(body, dict):
                return JSONResponse(status_code=400, content={"ok": False, "error": "INVALID_BODY"})
            diagnostic = str(body.get("diagnostic", "")).strip()
            res = await asyncio.to_thread(self.v2_board_manager.run_typed_diagnostic, diagnostic)
            if not res.get("ok") and res.get("error") == "INVALID_DIAGNOSTIC":
                return JSONResponse(status_code=400, content=res)
            return res

        @self.app.post("/api/v2/board/configure-optical-pilot")
        async def v2_board_configure_optical_pilot(request: Request):
            if self.v2_board_manager is None:
                return JSONResponse(status_code=400, content={"error": "Not a Board v4 host"})
            raw_body = await request.body()
            if not raw_body:
                return JSONResponse(status_code=400, content={"ok": False, "error": "INVALID_BODY"})
            try:
                body = json.loads(raw_body.decode("utf-8"))
            except (json.JSONDecodeError, UnicodeDecodeError):
                return JSONResponse(status_code=400, content={"ok": False, "error": "INVALID_BODY"})
            if not isinstance(body, dict):
                return JSONResponse(status_code=400, content={"ok": False, "error": "INVALID_BODY"})
            if body.get("confirm_optical_pilot") is not True:
                return JSONResponse(
                    status_code=400,
                    content={"ok": False, "error": "CONFIRMATION_REQUIRED", "message": "confirm_optical_pilot=true required"},
                )
            saved = self.config_manager.get_config("gs_config.board_v4.session") or {}
            if not isinstance(saved, dict):
                saved = {}
            path_hmm = body.get("path_hundredths_mm", round(_read_persisted_beam_path_mm(saved) * 100))
            if type(path_hmm) is not int or not (1 <= path_hmm <= 100000):
                return JSONResponse(
                    status_code=400,
                    content={"ok": False, "error": "INVALID_PARAMS", "message": "path_hundredths_mm must be int 1..100000"},
                )
            gaps_preset = body.get("gaps_preset")
            if gaps_preset is not None and (
                not isinstance(gaps_preset, str)
                or gaps_preset not in ("default", "t1_opt", "wide_halfball", "alt_56", "alt_53")
            ):
                return JSONResponse(
                    status_code=400,
                    content={
                        "ok": False,
                        "error": "INVALID_PARAMS",
                        "message": "gaps_preset must be 'default', 't1_opt', 'wide_halfball', 'alt_56', or 'alt_53'",
                    },
                )
            pattern_mode = body.get("pattern_mode")
            if pattern_mode is not None and (not isinstance(pattern_mode, str) or pattern_mode not in ("lut", "short")):
                return JSONResponse(
                    status_code=400,
                    content={"ok": False, "error": "INVALID_PARAMS", "message": "pattern_mode must be 'lut' or 'short'"},
                )
            short_width_us = body.get("short_width_us")
            short_count = body.get("short_count")
            if pattern_mode != "short" and (short_width_us is not None or short_count is not None):
                return JSONResponse(
                    status_code=400,
                    content={"ok": False, "error": "INVALID_PARAMS", "message": "short_width_us and short_count require pattern_mode='short'"},
                )
            if short_width_us is not None and (type(short_width_us) is not int or not (5 <= short_width_us <= 100)):
                return JSONResponse(
                    status_code=400,
                    content={"ok": False, "error": "INVALID_PARAMS", "message": "short_width_us must be int 5..100"},
                )
            if short_count is not None and (type(short_count) is not int or not (2 <= short_count <= 10)):
                return JSONResponse(
                    status_code=400,
                    content={"ok": False, "error": "INVALID_PARAMS", "message": "short_count must be int 2..10"},
                )
            auto = body.get("auto_piv", False)
            if type(auto) is not bool or (auto and "piv_period_us" in body):
                return JSONResponse(status_code=400, content={"ok": False, "error": "INVALID_PARAMS"})
            piv_period_us = None if auto else body.get("piv_period_us", _read_persisted_piv_period_us(saved))
            if "piv_period_us" in body and (type(piv_period_us) is not int or not (4500 <= piv_period_us <= 25000)):
                return JSONResponse(
                    status_code=400,
                    content={"ok": False, "error": "INVALID_PARAMS", "message": "piv_period_us must be int 4500..25000"},
                )
            res = await asyncio.to_thread(
                self.v2_board_manager.configure_optical_pilot,
                path_hundredths_mm=path_hmm,
                confirm_optical_pilot=True,
                gaps_preset=gaps_preset,
                pattern_mode=pattern_mode,
                short_width_us=short_width_us,
                short_count=short_count,
                piv_period_us=piv_period_us,
                auto_piv_roi_height=_effective_roi_height_from_profile(self.hardware_profile) if piv_period_us is None else None,
            )
            if res.get("error") == "BOARD_UNAVAILABLE":
                return JSONResponse(status_code=503, content=res)
            if res.get("ok") is True:
                for key, value in (("beam_path_mm", round(path_hmm / 100.0, 2)), ("piv_period_us", piv_period_us)):
                    ok, msg, _ = self.config_manager.set_config("gs_config.board_v4.session." + key, value)
                    if not ok:
                        return JSONResponse(status_code=500, content={"ok": False, "error": "CONFIG_ERROR", "message": msg})
                self._record_power_activity("configure_optical_pilot", f"path_hmm={path_hmm}")
            return res

        @self.app.post("/api/v2/board/configure-mic-only")
        async def v2_board_configure_mic_only(request: Request):
            if self.v2_board_manager is None:
                return JSONResponse(status_code=400, content={"error": "Not a Board v4 host"})
            raw_body = await request.body()
            if not raw_body:
                return JSONResponse(status_code=400, content={"ok": False, "error": "INVALID_BODY"})
            try:
                body = json.loads(raw_body.decode("utf-8"))
            except (json.JSONDecodeError, UnicodeDecodeError):
                return JSONResponse(status_code=400, content={"ok": False, "error": "INVALID_BODY"})
            if not isinstance(body, dict):
                return JSONResponse(status_code=400, content={"ok": False, "error": "INVALID_BODY"})
            if body.get("confirm_mic_only") is not True:
                return JSONResponse(
                    status_code=400,
                    content={"ok": False, "error": "CONFIRMATION_REQUIRED", "message": "confirm_mic_only=true required"},
                )
            preset = body.get("preset", "t1_a")
            if not isinstance(preset, str) or preset not in ("t1_a", "t1_a_20us", "driver", "iron", "wedge", "short", "mixed", "putter"):
                return JSONResponse(
                    status_code=400,
                    content={"ok": False, "error": "INVALID_PARAMS", "message": "Unsupported mic_only preset"},
                )
            mdev = body.get("mic_min_dev")
            snr = body.get("mic_snr_mult")
            rise = body.get("mic_rise_max_us")
            for k, v, lo, hi in (
                ("mic_min_dev", mdev, 12, 2000),
                ("mic_snr_mult", snr, 3, 32),
                ("mic_rise_max_us", rise, 100, 20000),
            ):
                if v is not None and (type(v) is not int or not (lo <= v <= hi)):
                    return JSONResponse(
                        status_code=400,
                        content={"ok": False, "error": "INVALID_PARAMS", "message": f"{k} must be int {lo}..{hi}"},
                    )
            if (snr is not None and mdev is None) or (rise is not None and (mdev is None or snr is None)):
                return JSONResponse(
                    status_code=400,
                    content={"ok": False, "error": "INVALID_PARAMS", "message": "Thresholds must be supplied in order"},
                )
            res = await asyncio.to_thread(
                self.v2_board_manager.configure_mic_only,
                preset=preset,
                confirm_mic_only=True,
                mic_min_dev=mdev,
                mic_snr_mult=snr,
                mic_rise_max_us=rise,
            )
            if res.get("error") == "BOARD_UNAVAILABLE":
                return JSONResponse(status_code=503, content=res)
            if res.get("ok") is True:
                self._record_power_activity("configure_mic_only", f"preset={preset}")
            return res

        @self.app.post("/api/v2/board/supervised-cal")
        async def v2_board_supervised_cal(request: Request):
            if self.v2_board_manager is None:
                return JSONResponse(status_code=400, content={"error": "Not a Board v4 host"})
            body = await request.json() if await request.body() else {}
            if isinstance(body, dict) and "diagnostic" in body and "command" not in body:
                res = await asyncio.to_thread(
                    self.v2_board_manager.run_typed_diagnostic,
                    str(body.get("diagnostic", "")).strip(),
                )
                if not res.get("ok") and res.get("error") == "INVALID_DIAGNOSTIC":
                    return JSONResponse(status_code=400, content=res)
                return res
            return JSONResponse(
                status_code=403,
                content={
                    "ok": False,
                    "error": "FREEFORM_CLI_REMOVED",
                    "message": (
                        "Free-form CLI pass-through has been removed for safety. "
                        "Use /api/v2/board/diagnostic with an allowlisted diagnostic name, "
                        "or a guarded workflow endpoint (/api/v2/board/strobe-cal, /api/v2/board/strobe-prof)."
                    ),
                },
            )

        @self.app.post("/api/v2/board/strobe-cal")
        async def v2_board_strobe_cal(request: Request):
            if self.v2_board_manager is None:
                return JSONResponse(status_code=400, content={"error": "Not a Board v4 host"})
            body = await request.json() if await request.body() else {}
            if not isinstance(body, dict):
                return JSONResponse(status_code=400, content={"ok": False, "error": "INVALID_BODY"})
            res = await asyncio.to_thread(
                self.v2_board_manager.run_guided_strobe_calibration,
                confirm_live_cal=(body.get("confirm_live_cal") is True),
                target_amps=body.get("target_amps", 9.0),
                max_staircase_pct=int(body.get("max_staircase_pct", 36)),
            )
            if isinstance(res, dict) and res.get("ok"):
                try:
                    saved_a = _parse_target_a(body.get("target_amps", 9.0))
                    self.config_manager.set_config("gs_config.board_v4.session.target_a", saved_a)
                except ValueError:
                    pass
                self._record_power_activity("strobe_cal", f"target_amps={body.get('target_amps', 9.0)}")
            return res

        @self.app.post("/api/v2/board/live-once/{action}")
        async def v2_board_live_once(action: str, request: Request):
            if self.v2_board_manager is None or action not in ("calibrate", "confirm"):
                return JSONResponse(status_code=404, content={"ok": False, "error": "NOT_AVAILABLE"})
            try:
                body = await request.json()
            except (json.JSONDecodeError, UnicodeDecodeError):
                return JSONResponse(status_code=400, content={"ok": False, "error": "INVALID_BODY", "disarmed": False})
            confirmation = "confirm_live_cal" if action == "calibrate" else "confirm_one_shot"
            if (not isinstance(body, dict) or body.get(confirmation) is not True
                    or not isinstance(body.get("request_id"), str) or not body["request_id"]):
                return JSONResponse(status_code=400, content={"ok": False, "error": "CONFIRMATION_REQUIRED"})
            try:
                _, requested_p6 = _parse_ready_gate_request(body)
            except ValueError as exc:
                return JSONResponse(
                    status_code=400,
                    content={"ok": False, "error": "INVALID_READY_GATE", "message": str(exc)},
                )
            try:
                # LM registered an immutable policy (possibly from an environment
                # override). Neither the saved config nor the request can change it.
                status = await asyncio.to_thread(self.v2_board_manager.get_status)
                if status.get("reachable") is not True or status.get("stale") is not False:
                    return JSONResponse(status_code=503, content={
                        "ok": False, "error": "BOARD_UNAVAILABLE", "disarmed": False,
                    })
                run = status.get("live_once")
                if (not isinstance(run, dict) or run.get("request_id") != body["request_id"]
                        or run.get("phase") != ("waiting" if action == "calibrate" else "confirm")
                        or type(run.get("require_ready_ball")) is not bool):
                    return JSONResponse(status_code=409, content={
                        "ok": False, "error": "CONFIRMATION_REQUIRED", "disarmed": False,
                    })
                effective_p6 = run["require_ready_ball"]
                if ("ready_gate" in body or "require_ready_ball" in body) and requested_p6 != effective_p6:
                    return JSONResponse(status_code=409, content={
                        "ok": False, "error": "READY_GATE_MISMATCH", "disarmed": False,
                        "message": "Ready gate differs from the LM reservation. Stop LM before changing it.",
                    })
                if action == "calibrate":
                    res = await asyncio.to_thread(
                        self.v2_board_manager.run_guided_strobe_calibration,
                        confirm_live_cal=True, target_amps=body.get("target_amps"), live_once_id=body["request_id"],
                    )
                else:
                    res = await asyncio.to_thread(self.v2_board_manager.confirm_live_once, body["request_id"])
            except BoardDaemonUnavailableError as exc:
                return JSONResponse(status_code=503, content={
                    "ok": False, "error": "BOARD_UNAVAILABLE", "disarmed": False, "message": str(exc),
                })
            if res.get("error") == "BOARD_UNAVAILABLE":
                return JSONResponse(status_code=503, content=res)
            if res.get("ok") is True:
                self._record_power_activity("live_once", action)
                if isinstance(res.get("data"), dict):
                    return {**res, "data": {
                        **res["data"],
                        "ready_gate": "p6_required" if effective_p6 else "mat_mark_bypass",
                        "require_ready_ball": effective_p6,
                    }}
            return res

        # Stop must also cancel an arm still in progress, including the worker
        # running the calibration staircase. Never start LM after acknowledging Stop.
        live_control = asyncio.Lock()
        live_stop = threading.Event()

        async def verified_live_off() -> bool:
            try:
                res = await asyncio.to_thread(self.v2_board_manager.disarm_live_session)
            except BoardDaemonUnavailableError:
                return False
            return bool(isinstance(res, dict) and res.get("ok") is True
                        and (res.get("data") or {}).get("disarmed") is True)

        async def stop_lm_service():
            try:
                return await self.pitrac_manager.stop()
            except (OSError, subprocess.SubprocessError) as exc:
                # A systemd timeout does not prove the process stopped. Still try OFF.
                return {"status": "error", "message": f"LM stop not verified: {exc}"}

        @self.app.post("/api/v2/board/live-session/arm")
        async def v2_board_live_session_arm(request: Request):
            if live_control.locked():
                return JSONResponse(status_code=409, content={"ok": False, "error": "SESSION_BUSY"})
            async with live_control:
                live_stop.clear()
                try:
                    return await arm_continuous_live(request)
                except BoardDaemonUnavailableError as exc:
                    return JSONResponse(status_code=503, content={"ok": False, "error": "BOARD_UNAVAILABLE", "message": str(exc)})

        async def arm_continuous_live(request: Request):
            if self.v2_board_manager is None:
                return JSONResponse(status_code=400, content={"error": "Not a Board v4 host"})
            raw_body = await request.body()
            if not raw_body:
                return JSONResponse(status_code=400, content={"ok": False, "error": "INVALID_BODY"})
            try:
                body = json.loads(raw_body.decode("utf-8"))
            except (json.JSONDecodeError, UnicodeDecodeError):
                return JSONResponse(status_code=400, content={"ok": False, "error": "INVALID_BODY"})
            if not isinstance(body, dict):
                return JSONResponse(status_code=400, content={"ok": False, "error": "INVALID_BODY"})
            if body.get("confirm_live_cal") is not True or body.get("confirm_continuous_live") is not True:
                return JSONResponse(
                    status_code=400,
                    content={"ok": False, "error": "CONFIRMATION_REQUIRED", "message": "confirm_live_cal=true and confirm_continuous_live=true required"},
                )

            raw_force = body.get("force_recalibrate", False)
            if type(raw_force) is not bool:
                return JSONResponse(
                    status_code=400,
                    content={"ok": False, "error": "INVALID_VALUE", "message": "force_recalibrate must be boolean"},
                )
            force_recalibrate = raw_force

            raw_sess = self.config_manager.get_config("gs_config.board_v4.session") or {}
            if not isinstance(raw_sess, dict):
                raw_sess = {}

            default_target_a = _read_persisted_target_a(raw_sess)
            raw_amps = body["target_amps"] if "target_amps" in body else body.get("target_a", default_target_a)
            if isinstance(raw_amps, bool):
                return JSONResponse(status_code=400, content={"ok": False, "error": "INVALID_TARGET_AMPS"})
            try:
                target_amps = _parse_target_a(raw_amps)
            except ValueError:
                return JSONResponse(status_code=400, content={"ok": False, "error": "INVALID_TARGET_AMPS"})

            roi_h = _effective_roi_height_from_profile(self.hardware_profile)
            recommended_piv = recommended_piv_period_us_for_roi_height(roi_h)
            try:
                raw_duty = body.get("beam_duty_pct", raw_sess.get("beam_duty_pct", 25))
                if isinstance(raw_duty, bool):
                    raise ValueError("beam_duty_pct must be integer 2..25")
                beam_duty_pct = int(raw_duty)
                if not (2 <= beam_duty_pct <= 25):
                    raise ValueError("beam_duty_pct must be 2..25")
                if "ready_gate" in body or "require_ready_ball" in body:
                    ready_gate, require_ready_ball = _parse_ready_gate_request(body)
                else:
                    ready_gate, require_ready_ball = _parse_ready_gate_request(raw_sess)
                raw_gain = body.get("shot_analogue_gain", raw_sess.get("shot_analogue_gain", SHOT_GAIN_DEFAULT))
                if isinstance(raw_gain, bool):
                    raise ValueError("shot_analogue_gain must be int 1..8")
                gain = int(raw_gain)
                if not (1 <= gain <= 8):
                    raise ValueError("shot_analogue_gain must be 1..8")
                raw_sleep = body.get("idle_sleep_sec", raw_sess.get("idle_sleep_sec", 0))
                if isinstance(raw_sleep, bool):
                    raise ValueError("idle_sleep_sec must be int 0..3600")
                idle_sleep_sec = int(raw_sleep)
                if not (0 <= idle_sleep_sec <= 3600):
                    raise ValueError("idle_sleep_sec must be 0..3600")
                raw_sx = body.get("sheet_x_boundary_px", raw_sess.get("sheet_x_boundary_px", 0.0))
                if isinstance(raw_sx, bool):
                    raise ValueError("sheet_x_boundary_px must be number 0..1600")
                sheet_x = float(raw_sx)
                if not math.isfinite(sheet_x) or not (0.0 <= sheet_x <= 1600.0):
                    raise ValueError("sheet_x_boundary_px must be 0..1600")
                raw_tee = body.get("tee_side_is_left", raw_sess.get("tee_side_is_left", True))
                if type(raw_tee) is not bool:
                    raise ValueError("tee_side_is_left must be boolean")
                tee_left = raw_tee
                if "piv_period_us" in body:
                    piv_period_us = _parse_optional_piv_period_us(body["piv_period_us"])
                else:
                    piv_period_us = _read_persisted_piv_period_us(raw_sess)
                if "beam_path_mm" in body:
                    beam_path_mm = _parse_beam_path_mm(body["beam_path_mm"])
                else:
                    beam_path_mm = _read_persisted_beam_path_mm(raw_sess)
            except (TypeError, ValueError) as exc:
                return JSONResponse(status_code=400, content={"ok": False, "error": "INVALID_VALUE", "message": str(exc)})

            effective_piv_period_us = piv_period_us if piv_period_us is not None else recommended_piv
            effective_fps = round(1_000_000.0 / effective_piv_period_us, 1)

            safety = await asyncio.to_thread(self.strobe_calibration_manager.is_strobe_safe)
            if not safety["safe"]:
                return JSONResponse(status_code=409, content={"ok": False, "error": "BOARD_NOT_SAFE", "message": safety["reason"]})

            status = await asyncio.to_thread(self.v2_board_manager.get_status)
            gates = status.get("gates") or {}
            if (not status.get("reachable") or status.get("stale") or status.get("live_once")
                    or status.get("power_state") != "RUNNING" or status.get("fault_code", 0) != 0
                    or gates.get("reconcile_required")):
                return JSONResponse(
                    status_code=409,
                    content={"ok": False, "error": "SESSION_BUSY", "message": "Healthy idle RUNNING board without active LIVE once required"},
                )

            self._retire_active_lm_session()
            stopped = await stop_lm_service()
            if not isinstance(stopped, dict) or stopped.get("status") != "stopped" or live_stop.is_set():
                await verified_live_off()
                return JSONResponse(status_code=409, content={"ok": False, "error": "LM_STOP_FAILED", "message": str(stopped)})

            updates = {
                # Do not expose LIVE to LM on partial config writes or failed preflights.
                "gs_config.board_v4.session.mode": "standby",
                "gs_config.board_v4.session.ready_gate": ready_gate,
                "gs_config.board_v4.session.require_ready_ball": require_ready_ball,
                "gs_config.board_v4.session.shot_analogue_gain": gain,
                "gs_config.board_v4.session.sheet_x_boundary_px": sheet_x,
                "gs_config.board_v4.session.tee_side_is_left": tee_left,
                "gs_config.board_v4.session.beam_duty_pct": beam_duty_pct,
                "gs_config.board_v4.session.idle_sleep_sec": idle_sleep_sec,
                "gs_config.board_v4.session.piv_period_us": piv_period_us,
                "gs_config.board_v4.session.beam_path_mm": beam_path_mm,
                "gs_config.board_v4.session.target_a": target_amps,
            }
            for k, v in updates.items():
                ok_set, msg_set, _ = self.config_manager.set_config(k, v)
                if not ok_set:
                    return JSONResponse(status_code=400, content={"ok": False, "error": "CONFIG_ERROR", "message": msg_set})

            beam_sync = await asyncio.to_thread(self.v2_board_manager.set_beam_duty, beam_duty_pct)
            if not (isinstance(beam_sync, dict) and beam_sync.get("ok") is True):
                self.config_manager.set_config("gs_config.board_v4.session.mode", "standby")
                return JSONResponse(
                    status_code=502,
                    content={"ok": False, "error": "BEAM_DUTY_SYNC_FAILED", "message": (beam_sync or {}).get("message") or "beam duty sync failed"},
                )

            beam_sync_data = beam_sync.get("data") if isinstance(beam_sync.get("data"), dict) else {}
            live_rearm_required = bool(beam_sync_data.get("live_rearm_required", False))
            expected_mode, expected_hold, expected_h0 = _read_persisted_exposure_settings(raw_sess)

            def shutter_verified(receipt: Any) -> bool:
                if not isinstance(receipt, dict) or receipt.get("synced") is not True:
                    return False
                if receipt.get("exposure_mode") != expected_mode:
                    return False
                return expected_mode == "indoor" or (
                    receipt.get("skipped") is False
                    and receipt.get("outdoor_hold_us") == expected_hold
                    and receipt.get("outdoor_max_hold0_us") == expected_h0
                )

            cal_reused = False
            cal_res: Optional[Dict[str, Any]] = None

            if not force_recalibrate and not live_rearm_required:
                try:
                    reuse_res = await asyncio.to_thread(
                        self.v2_board_manager.try_reuse_live_session,
                        confirm_continuous_live=True,
                        target_amps=target_amps,
                        piv_period_us=piv_period_us,
                        beam_path_mm=beam_path_mm,
                        roi_height=roi_h,
                        exposure_mode=expected_mode,
                        outdoor_hold_us=expected_hold,
                        outdoor_max_hold0_us=expected_h0,
                        tolerance_amps=STROBE_CAL_REUSE_TOL_A,
                    )
                except BoardDaemonUnavailableError as exc:
                    return JSONResponse(status_code=503, content={"ok": False, "error": "BOARD_UNAVAILABLE",
                                                                 "message": str(exc), "disarmed": await verified_live_off()})
                if isinstance(reuse_res, dict) and reuse_res.get("ok") is True:
                    rdata = reuse_res.get("data") or {}
                    if rdata.get("reused") is True and rdata.get("live_session_armed") is True:
                        # Older daemons may reuse calibration but ignore the new shutter fields.
                        if not shutter_verified(rdata.get("exposure_sync")):
                            return JSONResponse(status_code=502, content={
                                "ok": False, "error": "OPTICAL_TIMING_SYNC_FAILED",
                                "message": "Reused LIVE session did not verify the requested shutter settings.",
                                "disarmed": await verified_live_off(),
                            })
                        cal_reused = True
                        cal_res = reuse_res
                else:
                    # The pending watchdog may already be armed if the RPC reply was lost.
                    err = reuse_res if isinstance(reuse_res, dict) else {"ok": False, "error": "INVALID_REUSE_REPLY"}
                    return JSONResponse(status_code=503 if err.get("error") == "BOARD_UNAVAILABLE" else 502,
                                        content={**err, "disarmed": await verified_live_off()})

            if not cal_reused:
                # If MCU already holds a LIVE state (e.g. force_recalibrate or changed target/path/duty),
                # disarm cleanly to DRY before applying detect path + running fresh calibration sweep.
                if not await verified_live_off():
                    return JSONResponse(status_code=502, content={
                        "ok": False, "error": "DISARM_UNVERIFIED", "message": "LIVE OFF not verified; no sweep started.",
                    })

                try:
                    timing_sync = await asyncio.to_thread(
                        self.v2_board_manager.sync_optical_timing,
                        piv_period_us=piv_period_us,
                        beam_path_mm=beam_path_mm,
                        roi_height=roi_h,
                        exposure_mode=expected_mode,
                        outdoor_hold_us=expected_hold,
                        outdoor_max_hold0_us=expected_h0,
                        apply_now=True,
                    )
                except BoardDaemonUnavailableError as exc:
                    self.config_manager.set_config("gs_config.board_v4.session.mode", "standby")
                    return JSONResponse(status_code=503, content={"ok": False, "error": "BOARD_UNAVAILABLE", "message": str(exc)})
                receipt = (timing_sync or {}).get("data") or {}
                piv_receipt = receipt.get("piv_sync") or {}
                path_receipt = receipt.get("beam_path_sync") or {}
                pattern_receipt = receipt.get("pattern_mode_sync") or {}
                exposure_receipt = receipt.get("exposure_sync") or {}
                if ((timing_sync or {}).get("ok") is not True
                        or piv_receipt.get("synced") is not True or piv_receipt.get("piv_period_us") != effective_piv_period_us
                        or pattern_receipt.get("synced") is not True
                        or not shutter_verified(exposure_receipt)
                        or path_receipt.get("synced") is not True or path_receipt.get("beam_path_mm") != beam_path_mm):
                    return JSONResponse(
                        status_code=502,
                        content={
                            "ok": False,
                            "error": "OPTICAL_TIMING_SYNC_FAILED",
                            "message": (timing_sync or {}).get("message") or "MCU timing, pattern, shutter or path not verified; no sweep started.",
                            "timing_sync": timing_sync,
                        },
                    )

                cal_res = await asyncio.to_thread(
                    self.v2_board_manager.run_guided_strobe_calibration,
                    confirm_live_cal=True,
                    target_amps=target_amps,
                    max_staircase_pct=36,
                    hold_for_live_session=True,
                    warm_rearm=(not force_recalibrate),
                    stop_requested=live_stop.is_set,
                )
                if not isinstance(cal_res, dict) or cal_res.get("ok") is not True:
                    self.config_manager.set_config("gs_config.board_v4.session.mode", "standby")
                    if isinstance(cal_res, dict) and cal_res.get("error") == "BOARD_UNAVAILABLE":
                        return JSONResponse(status_code=503, content=cal_res)
                    return cal_res

            start_res = None
            try:
                if live_stop.is_set():
                    raise RuntimeError("Stop LM requested")
                if ((cal_res or {}).get("data") or {}).get("beam_duty_pct") != beam_duty_pct:
                    raise RuntimeError("LIVE handover duty mismatch")
                ok_set, msg_set, _ = self.config_manager.set_config("gs_config.board_v4.session.mode", "live")
                if not ok_set:
                    raise RuntimeError(msg_set)
                start_res = await self.pitrac_manager.start()
            except Exception as exc:
                start_res = {"status": "error", "message": str(exc)}
            if not isinstance(start_res, dict) or start_res.get("status") != "started" or live_stop.is_set():
                # A failed or timed-out start can still have acquired SHOT_SESSION.
                await stop_lm_service()
                disarmed = await verified_live_off()
                self.config_manager.set_config("gs_config.board_v4.session.mode", "standby")
                return JSONResponse(
                    status_code=500,
                    content={
                        "ok": False,
                        "error": "LM_START_FAILED",
                        "message": f"Calibration succeeded but pitrac-lm failed to start: {start_res}",
                        "disarmed": disarmed,
                    },
                )

            self._sleep_state = "awake"
            self._wake_needs_live_rearm = False
            self._record_power_activity(
                "live_session_arm",
                f"amps={target_amps:.1f} duty={beam_duty_pct}% piv={effective_piv_period_us} path={beam_path_mm:.2f} reused={cal_reused} ready_gate={ready_gate}",
            )
            data_out = dict((cal_res or {}).get("data") or {})
            data_out.update(
                {
                    "lm_started": True,
                    "mode": "live",
                    "cal_reused": cal_reused,
                    "warm_rearm": bool(data_out.get("warm_rearm", False)),
                    "target_a": target_amps,
                    "beam_duty_pct": beam_duty_pct,
                    "piv_period_us": piv_period_us,
                    "recommended_piv_period_us": recommended_piv,
                    "effective_piv_period_us": effective_piv_period_us,
                    "effective_fps": effective_fps,
                    "roi_height": roi_h,
                    "beam_path_mm": beam_path_mm,
                    "ready_gate": ready_gate,
                    "require_ready_ball": require_ready_ball,
                }
            )
            return {"ok": True, "data": data_out}

        @self.app.post("/api/v2/board/strobe-prof")
        async def v2_board_strobe_prof(request: Request):
            if self.v2_board_manager is None:
                return JSONResponse(status_code=400, content={"error": "Not a Board v4 host"})
            body = await request.json() if await request.body() else {}
            return await asyncio.to_thread(
                self.v2_board_manager.preview_strobe_profile,
                mode=str(body.get("mode", "lut")),
                speed_mps=float(body.get("speed_mps", 40.0)),
                hand=str(body.get("hand", "rh")),
            )

        @self.app.post("/api/v2/board/verify-live-readiness")
        async def v2_board_verify_live_readiness():
            if self.v2_board_manager is None:
                return JSONResponse(status_code=400, content={"error": "Not a Board v4 host"})
            res = await asyncio.to_thread(self.v2_board_manager.verify_live_readiness)
            if isinstance(res, dict) and res.get("ok") and (res.get("data") or {}).get("attested") is True:
                self._sleep_state = "awake"
                self._wake_needs_live_rearm = False
                self._record_power_activity("verify_live_readiness", "attested=true")
            return res

        @self.app.get("/api/v2/board/ota/images")
        async def v2_board_ota_images():
            if self.v2_board_manager is None:
                return JSONResponse(status_code=400, content={"error": "Not a Board v4 host"})
            return await asyncio.to_thread(self.v2_board_manager.list_ota_images)

        @self.app.post("/api/v2/board/ota/upload")
        async def v2_board_ota_upload(request: Request):
            if self.v2_board_manager is None:
                return JSONResponse(status_code=400, content={"error": "Not a Board v4 host"})
            filename = request.headers.get("X-Firmware-Filename", "pitrac_upload.bin")
            cl_hdr = request.headers.get("content-length")
            if cl_hdr:
                try:
                    if int(cl_hdr) > MAX_OTA_IMAGE_BYTES:
                        return JSONResponse(
                            status_code=413,
                            content={
                                "ok": False,
                                "error": "PAYLOAD_TOO_LARGE",
                                "message": f"Firmware upload exceeds {MAX_OTA_IMAGE_BYTES} byte limit",
                            },
                        )
                except ValueError:
                    return JSONResponse(status_code=400, content={"ok": False, "error": "INVALID_CONTENT_LENGTH"})
            buf = bytearray()
            async for chunk in request.stream():
                if not chunk:
                    continue
                if len(buf) + len(chunk) > MAX_OTA_IMAGE_BYTES:
                    return JSONResponse(
                        status_code=413,
                        content={
                            "ok": False,
                            "error": "PAYLOAD_TOO_LARGE",
                            "message": f"Firmware upload exceeds {MAX_OTA_IMAGE_BYTES} byte limit",
                        },
                    )
                buf.extend(chunk)
            if not buf:
                return JSONResponse(
                    status_code=400,
                    content={"ok": False, "error": "INVALID_SIZE", "message": "Empty firmware upload"},
                )
            res = await asyncio.to_thread(
                self.v2_board_manager.save_uploaded_ota_image,
                filename,
                bytes(buf),
            )
            if not res.get("ok"):
                return JSONResponse(status_code=400, content=res)
            return res

        @self.app.post("/api/v2/board/ota/preflight")
        async def v2_board_ota_preflight(request: Request) -> Dict[str, Any]:
            if self.v2_board_manager is None:
                return JSONResponse(status_code=400, content={"error": "Not a Board v4 host"})
            body = await request.json()
            if not isinstance(body, dict):
                return JSONResponse(status_code=400, content={"ok": False, "error": "INVALID_BODY"})
            return await asyncio.to_thread(
                self.v2_board_manager.ota_preflight,
                str(body.get("image_path", "")),
                str(body.get("expected_sha256", "")),
                allow_non_newer=(body.get("allow_non_newer") is True),
            )

        @self.app.post("/api/v2/board/ota/apply")
        async def v2_board_ota_apply(request: Request) -> Dict[str, Any]:
            if self.v2_board_manager is None:
                return JSONResponse(status_code=400, content={"error": "Not a Board v4 host"})
            body = await request.json()
            if not isinstance(body, dict):
                return JSONResponse(status_code=400, content={"ok": False, "error": "INVALID_BODY"})
            return await asyncio.to_thread(
                self.v2_board_manager.ota_apply,
                str(body.get("image_path", "")),
                str(body.get("expected_sha256", "")),
                allow_non_newer=(body.get("allow_non_newer") is True),
                require_preflight_approval=True,
                confirm_ota_apply=(body.get("confirm_ota_apply") is True),
                confirm_sha256=str(body.get("confirm_sha256", "")),
            )

        @self.app.post("/api/v2/board/ota/abort")
        async def v2_board_ota_abort(request: Request) -> Dict[str, Any]:
            if self.v2_board_manager is None:
                return JSONResponse(status_code=400, content={"error": "Not a Board v4 host"})
            body = await request.json() if await request.body() else {}
            if not isinstance(body, dict):
                return JSONResponse(status_code=400, content={"ok": False, "error": "INVALID_BODY"})
            return await asyncio.to_thread(
                self.v2_board_manager.ota_abort,
                confirm_abort=(body.get("confirm_abort") is True),
            )

        @self.app.post("/api/v2/board/ota/reconcile")
        async def v2_board_ota_reconcile() -> Dict[str, Any]:
            if self.v2_board_manager is None:
                return JSONResponse(status_code=400, content={"error": "Not a Board v4 host"})
            return await asyncio.to_thread(self.v2_board_manager.ota_reconcile)

        @self.app.get("/board-v4", response_class=HTMLResponse)
        async def board_v4_page(request: Request) -> Response:
            """Serve Board v4 (PiTrac V2) RP2354B + dual-Mira220 cockpit page."""
            return self.templates.TemplateResponse(request, "board_v4.html")

        @self.app.get("/api/v2/board/info")
        async def v2_board_info():
            if self.v2_board_manager is None:
                return JSONResponse(status_code=400, content={"error": "Not a Board v4 host"})
            return await asyncio.to_thread(self.v2_board_manager.get_info)

        @self.app.get("/api/v2/board/hist")
        async def v2_board_hist():
            if self.v2_board_manager is None:
                return JSONResponse(status_code=400, content={"error": "Not a Board v4 host"})
            return await asyncio.to_thread(self.v2_board_manager.get_hist)

        @self.app.get("/api/v2/board/shutdown-check")
        async def v2_board_shutdown_check() -> Dict[str, Any]:
            if self.v2_board_manager is None:
                return JSONResponse(status_code=400, content={"error": "Not a Board v4 host"})
            return await asyncio.to_thread(self.v2_board_manager.check_shutdown_hook)

        @self.app.get("/api/v2/session/config")
        async def v2_get_session_config() -> Dict[str, Any]:
            if self.v2_board_manager is None:
                return JSONResponse(status_code=400, content={"error": "Not a Board v4 host"})
            raw_sess = self.config_manager.get_config("gs_config.board_v4.session") or {}
            if not isinstance(raw_sess, dict):
                raw_sess = {}
            c0 = self.config_manager.get_config("gs_config.board_v4.calibration.cam0.intrinsics")
            c1 = self.config_manager.get_config("gs_config.board_v4.calibration.cam1.intrinsics")
            st = self.config_manager.get_config("gs_config.board_v4.calibration.stereo")
            lm_status = await asyncio.to_thread(self.pitrac_manager.get_status)
            beam_duty = max(2, min(25, int(raw_sess.get("beam_duty_pct", 25))))
            idle_sleep = max(0, min(3600, int(raw_sess.get("idle_sleep_sec", 0))))
            standby_duty = max(2, min(25, int(raw_sess.get("standby_beam_duty_pct", 5))))
            wake_prompt = bool(raw_sess.get("wake_live_prompt_ui_only", False))
            ready_gate, require_ready_ball = _read_persisted_ready_gate(raw_sess)
            min_behind_sheet_m = _read_persisted_min_behind_sheet_m(raw_sess)
            roi_h = _effective_roi_height_from_profile(self.hardware_profile)
            recommended_piv = recommended_piv_period_us_for_roi_height(roi_h)
            piv_period_us = _read_persisted_piv_period_us(raw_sess)
            effective_piv_period_us = piv_period_us if piv_period_us is not None else recommended_piv
            beam_path_mm = _read_persisted_beam_path_mm(raw_sess)
            target_a = _read_persisted_target_a(raw_sess)
            play_mode = _normalize_play_mode(self.config_manager.get_config("gs_config.board_v4.play_mode"))
            sim_club = self.sim_manager.club
            effective_mode = _compute_effective_play_mode(play_mode, sim_club)
            exposure_mode, outdoor_hold_us, outdoor_max_hold0_us = _read_persisted_exposure_settings(raw_sess)
            return {
                "ok": True,
                "data": {
                    "mode": str(raw_sess.get("mode", "standby")).lower(),
                    "play_mode": play_mode,
                    "sim_club": sim_club,
                    "effective_mode": effective_mode,
                    "exposure_mode": exposure_mode,
                    "outdoor_hold_us": outdoor_hold_us,
                    "outdoor_max_hold0_us": outdoor_max_hold0_us,
                    "ready_gate": ready_gate,
                    "require_ready_ball": require_ready_ball,
                    "min_behind_sheet_m": min_behind_sheet_m,
                    "shot_analogue_gain": int(raw_sess.get("shot_analogue_gain", SHOT_GAIN_DEFAULT)),
                    "sheet_x_boundary_px": float(raw_sess.get("sheet_x_boundary_px", 0.0)),
                    "tee_side_is_left": bool(raw_sess.get("tee_side_is_left", True)),
                    "preview_exposure_us": int(raw_sess.get("preview_exposure_us", 25000)),
                    "swap_cameras": bool(raw_sess.get("swap_cameras", False)),
                    "beam_duty_pct": beam_duty,
                    "piv_period_us": piv_period_us,
                    "recommended_piv_period_us": recommended_piv,
                    "effective_piv_period_us": effective_piv_period_us,
                    "effective_fps": round(1_000_000.0 / effective_piv_period_us, 1),
                    "roi_height": roi_h,
                    "beam_path_mm": beam_path_mm,
                    "target_a": target_a,
                    "idle_sleep_sec": idle_sleep,
                    "standby_beam_duty_pct": standby_duty,
                    "wake_live_prompt_ui_only": wake_prompt,
                    "lm_running": bool(lm_status.get("is_running", False)),
                    "calibration": {
                        "cam0_validated": isinstance(c0, dict) and c0.get("status") == "validated",
                        "cam1_validated": isinstance(c1, dict) and c1.get("status") == "validated",
                        "stereo_registered": is_v2_stereo_bound_to_active_mono(c0, c1, st),
                    },
                },
            }

        @self.app.post("/api/v2/session/config")
        async def v2_set_session_config(request: Request):
            if live_control.locked():
                return JSONResponse(status_code=409, content={"ok": False, "error": "SESSION_BUSY"})
            if self.v2_board_manager is None:
                return JSONResponse(status_code=400, content={"error": "Not a Board v4 host"})
            body = await request.json() if await request.body() else {}
            if not isinstance(body, dict):
                return JSONResponse(status_code=400, content={"ok": False, "error": "INVALID_BODY"})

            raw_sess = self.config_manager.get_config("gs_config.board_v4.session") or {}
            if not isinstance(raw_sess, dict):
                raw_sess = {}

            mode = str(body.get("mode", "standby")).strip().lower()
            if mode not in ("standby", "dry", "live", "live_once"):
                return JSONResponse(
                    status_code=400,
                    content={"ok": False, "error": "INVALID_MODE", "message": "mode must be standby, dry, live, or live_once"},
                )
            try:
                ready_gate, require_ready_ball = _parse_ready_gate_request(body)
            except ValueError as exc:
                return JSONResponse(
                    status_code=400,
                    content={"ok": False, "error": "INVALID_READY_GATE", "message": str(exc)},
                )
            # A service environment override can start live_once independently of SQLite.
            status = await asyncio.to_thread(self.v2_board_manager.get_status)
            if not status.get("reachable") or status.get("stale") or status.get("live_once"):
                return JSONResponse(status_code=409, content={
                    "ok": False, "error": "SESSION_BUSY", "message": "Verify board availability and stop the single-shot LM before editing settings",
                })
            try:
                gain = max(1, min(8, int(body.get("shot_analogue_gain", raw_sess.get("shot_analogue_gain", SHOT_GAIN_DEFAULT)))))
                sheet_x = max(0.0, min(1600.0, float(body.get("sheet_x_boundary_px", 0.0))))
                preview_exp = max(1000, min(150000, int(body.get("preview_exposure_us", 25000))))
                if "min_behind_sheet_m" in body:
                    raw_min_behind = body["min_behind_sheet_m"]
                    if isinstance(raw_min_behind, bool):
                        raise ValueError("min_behind_sheet_m must be a number within 0.015..0.12")
                    min_behind_sheet_m = float(raw_min_behind)
                    if not math.isfinite(min_behind_sheet_m) or not (
                        _MIN_BEHIND_SHEET_M_MIN <= min_behind_sheet_m <= _MIN_BEHIND_SHEET_M_MAX
                    ):
                        raise ValueError("min_behind_sheet_m must be within 0.015..0.12 m")
                else:
                    min_behind_sheet_m = _read_persisted_min_behind_sheet_m(raw_sess)
                raw_beam_duty = body.get("beam_duty_pct", raw_sess.get("beam_duty_pct", 25))
                if isinstance(raw_beam_duty, bool):
                    raise ValueError("beam_duty_pct must be an integer within 2..25")
                beam_duty_pct = int(raw_beam_duty)
                if not (2 <= beam_duty_pct <= 25):
                    raise ValueError("beam_duty_pct must be within 2..25 (CR-12 operating limit)")
                raw_idle_sleep = body.get("idle_sleep_sec", raw_sess.get("idle_sleep_sec", 0))
                if isinstance(raw_idle_sleep, bool):
                    raise ValueError("idle_sleep_sec must be an integer within 0..3600")
                idle_sleep_sec = int(raw_idle_sleep)
                if not (0 <= idle_sleep_sec <= 3600):
                    raise ValueError("idle_sleep_sec must be within 0..3600")
                raw_standby_duty = body.get("standby_beam_duty_pct", raw_sess.get("standby_beam_duty_pct", 5))
                if isinstance(raw_standby_duty, bool):
                    raise ValueError("standby_beam_duty_pct must be an integer within 2..25")
                standby_beam_duty_pct = int(raw_standby_duty)
                if not (2 <= standby_beam_duty_pct <= 25):
                    raise ValueError("standby_beam_duty_pct must be within 2..25 (CR-12 operating limit)")
                if "piv_period_us" in body:
                    piv_period_us = _parse_optional_piv_period_us(body["piv_period_us"])
                else:
                    piv_period_us = _read_persisted_piv_period_us(raw_sess)
                if "beam_path_mm" in body:
                    beam_path_mm = _parse_beam_path_mm(body["beam_path_mm"])
                else:
                    beam_path_mm = _read_persisted_beam_path_mm(raw_sess)
                if "target_a" in body:
                    target_a = _parse_target_a(body["target_a"])
                elif "target_amps" in body:
                    target_a = _parse_target_a(body["target_amps"])
                else:
                    target_a = _read_persisted_target_a(raw_sess)
            except (TypeError, ValueError) as exc:
                return JSONResponse(status_code=400, content={"ok": False, "error": "INVALID_VALUE", "message": str(exc)})
            roi_h = _effective_roi_height_from_profile(self.hardware_profile)
            recommended_piv = recommended_piv_period_us_for_roi_height(roi_h)
            effective_piv_period_us = piv_period_us if piv_period_us is not None else recommended_piv
            effective_fps = round(1_000_000.0 / effective_piv_period_us, 1)
            tee_left = bool(body.get("tee_side_is_left", True))
            wake_prompt = bool(body.get("wake_live_prompt_ui_only", raw_sess.get("wake_live_prompt_ui_only", False)))
            old_swap = bool(self.config_manager.get_config("gs_config.board_v4.session.swap_cameras") or False)
            if "swap_cameras" in body:
                if not isinstance(body["swap_cameras"], bool):
                    return JSONResponse(
                        status_code=400,
                        content={"ok": False, "error": "INVALID_VALUE", "message": "swap_cameras must be a boolean"},
                    )
                swap_cameras = body["swap_cameras"]
            else:
                swap_cameras = old_swap

            if (swap_cameras != old_swap and self.v2_camera_manager is not None
                    and self.v2_camera_manager.is_guided_session_active()):
                return JSONResponse(status_code=409, content={"ok": False, "error": "GUIDED_SESSION_ACTIVE"})

            updates = {
                "gs_config.board_v4.session.mode": mode,
                "gs_config.board_v4.session.ready_gate": ready_gate,
                "gs_config.board_v4.session.require_ready_ball": require_ready_ball,
                "gs_config.board_v4.session.min_behind_sheet_m": min_behind_sheet_m,
                "gs_config.board_v4.session.shot_analogue_gain": gain,
                "gs_config.board_v4.session.sheet_x_boundary_px": sheet_x,
                "gs_config.board_v4.session.tee_side_is_left": tee_left,
                "gs_config.board_v4.session.preview_exposure_us": preview_exp,
                "gs_config.board_v4.session.swap_cameras": swap_cameras,
                "gs_config.board_v4.session.beam_duty_pct": beam_duty_pct,
                "gs_config.board_v4.session.piv_period_us": piv_period_us,
                "gs_config.board_v4.session.beam_path_mm": beam_path_mm,
                "gs_config.board_v4.session.target_a": target_a,
                "gs_config.board_v4.session.idle_sleep_sec": idle_sleep_sec,
                "gs_config.board_v4.session.standby_beam_duty_pct": standby_beam_duty_pct,
                "gs_config.board_v4.session.wake_live_prompt_ui_only": wake_prompt,
            }
            for k, v in updates.items():
                ok_set, msg_set, _ = self.config_manager.set_config(k, v)
                if not ok_set:
                    return JSONResponse(status_code=400, content={"ok": False, "error": "CONFIG_ERROR", "message": msg_set})

            # A persisted role swap invalidates the old rig even when the subsequent RPC fails.
            calibration_invalidated = False
            raw12_reset = False
            if swap_cameras != old_swap:
                calibration_invalidated = invalidate_all_v2_calibrations(
                    self.config_manager,
                    f"CAM0/CAM1 role swap changed ({old_swap} -> {swap_cameras})",
                )
                if self.v2_camera_manager is not None:
                    await asyncio.to_thread(self.v2_camera_manager.reset_charuco_session)
                    raw12_reset = True

            board_beam_sync = await asyncio.to_thread(self.v2_board_manager.set_beam_duty, beam_duty_pct)
            if not (isinstance(board_beam_sync, dict) and board_beam_sync.get("ok") is True):
                err_msg = (
                    board_beam_sync.get("message") or board_beam_sync.get("error")
                    if isinstance(board_beam_sync, dict)
                    else "pitrac-boardd set_beam_duty failed"
                )
                return JSONResponse(
                    status_code=502,
                    content={
                        "ok": False,
                        "error": "BEAM_DUTY_SYNC_FAILED",
                        "message": f"Session saved in DB, but pitrac-boardd failed to sync beam_duty_pct={beam_duty_pct}%: {err_msg}",
                        "board_beam_sync": board_beam_sync,
                    },
                )
            sync_data = board_beam_sync.get("data") if isinstance(board_beam_sync.get("data"), dict) else {}
            live_applied_duty = sync_data.get("live_applied_beam_duty_pct")
            live_rearm_required = bool(sync_data.get("live_rearm_required", False))
            board_timing_sync = None
            if "piv_period_us" in body or "beam_path_mm" in body:
                try:
                    board_timing_sync = await asyncio.to_thread(
                        self.v2_board_manager.sync_optical_timing,
                        piv_period_us=piv_period_us,
                        beam_path_mm=beam_path_mm,
                        roi_height=roi_h,
                        apply_now=True,
                    )
                except BoardDaemonUnavailableError as exc:
                    board_timing_sync = {"ok": False, "error": "BOARD_UNAVAILABLE", "message": str(exc)}
                if board_timing_sync.get("ok") is not True:
                    err_msg = board_timing_sync.get("message") or board_timing_sync.get("error") or "sync_optical_timing failed"
                    return JSONResponse(
                        status_code=502,
                        content={
                            "ok": False,
                            "error": "OPTICAL_TIMING_SYNC_FAILED",
                            "message": f"Session saved in DB, but pitrac-boardd failed to sync optical timing: {err_msg}",
                            "board_timing_sync": board_timing_sync,
                        },
                    )
            self._record_power_activity("session_config", f"mode={mode} beam_duty={beam_duty_pct}% piv={effective_piv_period_us} path={beam_path_mm:.2f} sleep={idle_sleep_sec}s")
            # Do NOT clear _wake_needs_live_rearm on config save alone; LIVE wake clears only
            # after verified live attestation (verify_live_readiness) or explicit operator dismiss.
            if mode == "dry":
                self._wake_needs_live_rearm = False
                if self._sleep_state == "needs_live_rearm":
                    self._sleep_state = "awake"

            restart_result = None
            if bool(body.get("restart_lm", False)):
                safety = await asyncio.to_thread(self.strobe_calibration_manager.is_strobe_safe)
                if not safety["safe"]:
                    return {"ok": False, "error": "BOARD_NOT_SAFE", "message": safety["reason"]}
                self._retire_active_lm_session()
                restart_result = await self.pitrac_manager.restart()

            return {
                "ok": True,
                "data": {
                    "mode": mode,
                    "ready_gate": ready_gate,
                    "require_ready_ball": require_ready_ball,
                    "min_behind_sheet_m": min_behind_sheet_m,
                    "shot_analogue_gain": gain,
                    "sheet_x_boundary_px": sheet_x,
                    "tee_side_is_left": tee_left,
                    "preview_exposure_us": preview_exp,
                    "swap_cameras": swap_cameras,
                    "beam_duty_pct": beam_duty_pct,
                    "piv_period_us": piv_period_us,
                    "recommended_piv_period_us": recommended_piv,
                    "effective_piv_period_us": effective_piv_period_us,
                    "effective_fps": effective_fps,
                    "roi_height": roi_h,
                    "beam_path_mm": beam_path_mm,
                    "target_a": target_a,
                    "live_applied_beam_duty_pct": live_applied_duty,
                    "live_rearm_required": live_rearm_required,
                    "idle_sleep_sec": idle_sleep_sec,
                    "standby_beam_duty_pct": standby_beam_duty_pct,
                    "wake_live_prompt_ui_only": wake_prompt,
                    "board_beam_sync": board_beam_sync,
                    "board_timing_sync": board_timing_sync,
                    "calibration_invalidated": calibration_invalidated,
                    "raw12_reset": raw12_reset,
                    "restart_result": restart_result,
                },
            }

        @self.app.get("/api/v2/power/policy")
        async def v2_get_power_policy():
            if self.v2_board_manager is None:
                return JSONResponse(status_code=400, content={"error": "Not a Board v4 host"})
            return {"ok": True, "data": self._build_power_policy_snapshot()}

        @self.app.post("/api/v2/power/policy")
        async def v2_set_power_policy(request: Request):
            if self.v2_board_manager is None:
                return JSONResponse(status_code=400, content={"error": "Not a Board v4 host"})
            body = await request.json() if await request.body() else {}
            if not isinstance(body, dict):
                return JSONResponse(status_code=400, content={"ok": False, "error": "INVALID_BODY"})

            cur = self._get_power_policy_config()
            updates: Dict[str, Any] = {}
            if "auto_shutdown_sec" in body:
                raw_sec = body["auto_shutdown_sec"]
                if isinstance(raw_sec, bool):
                    return JSONResponse(status_code=400, content={"ok": False, "error": "INVALID_VALUE", "message": "auto_shutdown_sec must be integer"})
                try:
                    sec = int(raw_sec)
                except (TypeError, ValueError):
                    return JSONResponse(status_code=400, content={"ok": False, "error": "INVALID_VALUE", "message": "auto_shutdown_sec must be integer"})
                if sec != 0 and not (300 <= sec <= 86400):
                    return JSONResponse(
                        status_code=400,
                        content={"ok": False, "error": "INVALID_VALUE", "message": "auto_shutdown_sec must be 0 or 300..86400"},
                    )
                updates["gs_config.board_v4.power.auto_shutdown_sec"] = sec
            if "debug_stay_on" in body:
                if not isinstance(body["debug_stay_on"], bool):
                    return JSONResponse(status_code=400, content={"ok": False, "error": "INVALID_VALUE", "message": "debug_stay_on must be boolean"})
                updates["gs_config.board_v4.power.debug_stay_on"] = body["debug_stay_on"]
            if "pause_on_ssh" in body:
                if not isinstance(body["pause_on_ssh"], bool):
                    return JSONResponse(status_code=400, content={"ok": False, "error": "INVALID_VALUE", "message": "pause_on_ssh must be boolean"})
                updates["gs_config.board_v4.power.pause_on_ssh"] = body["pause_on_ssh"]

            for k, v in updates.items():
                ok_set, msg_set, _ = self.config_manager.set_config(k, v)
                if not ok_set:
                    return JSONResponse(status_code=400, content={"ok": False, "error": "CONFIG_ERROR", "message": msg_set})

            if body.get("clear_wake_notice") is True:
                self._wake_needs_live_rearm = False
                if self._sleep_state == "needs_live_rearm":
                    self._sleep_state = "awake"
            if body.get("reset_timer", True) is True:
                self._record_power_activity("policy_updated", f"auto_shutdown_sec={updates.get('gs_config.board_v4.power.auto_shutdown_sec', cur['auto_shutdown_sec'])}")

            return {"ok": True, "data": self._build_power_policy_snapshot()}

        @self.app.post("/api/v2/power/heartbeat")
        async def v2_power_heartbeat(request: Request):
            if self.v2_board_manager is None:
                return JSONResponse(status_code=400, content={"error": "Not a Board v4 host"})
            body = await request.json() if await request.body() else {}
            if not isinstance(body, dict):
                body = {}
            reason = str(body.get("reason") or "operator_reset")[:64]
            if body.get("clear_wake_notice") is True:
                self._wake_needs_live_rearm = False
                if self._sleep_state == "needs_live_rearm":
                    self._sleep_state = "awake"
            self._record_power_activity("operator_heartbeat", reason)
            return {"ok": True, "data": self._build_power_policy_snapshot()}

        @self.app.post("/api/internal/power-heartbeat")
        async def internal_power_heartbeat(request: Request):
            body = await request.json() if await request.body() else {}
            if not isinstance(body, dict):
                body = {}
            ev = str(body.get("event") or "heartbeat").strip()[:64]
            detail = str(body.get("detail") or "").strip()[:200]
            if ev == "session_start" and detail:
                if self._activate_lm_session(detail):
                    self._sleep_state = "awake"
                    self._wake_needs_live_rearm = False
                    self._last_power_event = ev
                    self._last_power_event_detail = detail
            elif ev == "enter_sleep":
                # Entering 5% optical standby does NOT reset the 1-hr idle auto-shutoff clock!
                self._last_power_event = ev
                self._last_power_event_detail = detail
                self._sleep_state = "sleeping"
                self._wake_needs_live_rearm = False
            elif ev == "wake_rearming":
                self._record_power_activity(ev, detail)
                self._sleep_state = "waking_rearming"
                self._wake_needs_live_rearm = False
            elif ev == "wake_live_needs_rearm":
                self._record_power_activity(ev, detail)
                self._sleep_state = "needs_live_rearm"
                self._wake_needs_live_rearm = True
            elif ev in ("shot", "wake_dry_resumed", "wake_live_resumed"):
                self._record_power_activity(ev, detail)
                self._sleep_state = "awake"
                self._wake_needs_live_rearm = False
            else:
                self._record_power_activity(ev, detail)
            return {"ok": True, "data": self._build_power_policy_snapshot()}

        @self.app.get("/api/v2/cameras/status")
        async def v2_cameras_status():
            if self.v2_camera_manager is None:
                return JSONResponse(status_code=400, content={"error": "Not a Board v4 host"})
            return await asyncio.to_thread(self.v2_camera_manager.get_status)

        @self.app.post("/api/v2/cameras/swap")
        async def v2_cameras_swap(request: Request):
            if self.v2_camera_manager is None:
                return JSONResponse(status_code=400, content={"error": "Not a Board v4 host"})
            body = await request.json() if await request.body() else {}
            if not isinstance(body, dict) or not isinstance(body.get("swap_cameras"), bool):
                return JSONResponse(
                    status_code=400,
                    content={"ok": False, "error": "INVALID_VALUE", "message": "swap_cameras must be a literal boolean"},
                )
            new_swap = body["swap_cameras"]
            if self.v2_camera_manager.is_guided_session_active():
                return JSONResponse(status_code=409, content={"ok": False, "error": "GUIDED_SESSION_ACTIVE"})
            old_swap = bool(self.config_manager.get_config("gs_config.board_v4.session.swap_cameras") or False)
            ok_set, msg_set, _ = self.config_manager.set_config("gs_config.board_v4.session.swap_cameras", new_swap)
            if not ok_set:
                return JSONResponse(status_code=400, content={"ok": False, "error": "CONFIG_ERROR", "message": msg_set})
            calibration_invalidated = False
            raw12_reset = False
            if new_swap != old_swap:
                calibration_invalidated = invalidate_all_v2_calibrations(
                    self.config_manager,
                    f"CAM0/CAM1 role swap changed ({old_swap} -> {new_swap})",
                )
                await asyncio.to_thread(self.v2_camera_manager.reset_charuco_session)
                raw12_reset = True
            cam_status = await asyncio.to_thread(self.v2_camera_manager.get_status)
            lm_status = await asyncio.to_thread(self.pitrac_manager.get_status)
            return {
                "ok": True,
                "data": {
                    "swap_cameras": new_swap,
                    "changed": new_swap != old_swap,
                    "calibration_invalidated": calibration_invalidated,
                    "raw12_reset": raw12_reset,
                    "lm_running": bool(lm_status.get("is_running", False)),
                    "cameras": cam_status,
                },
            }

        @self.app.post("/api/v2/cameras/snapshot")
        async def v2_cameras_snapshot(request: Request):
            if self.v2_camera_manager is None:
                return JSONResponse(status_code=400, content={"error": "Not a Board v4 host"})
            body = await request.json() if await request.body() else {}
            return await asyncio.to_thread(
                self.v2_camera_manager.capture_snapshot,
                camera=str(body.get("camera", "both")),
                exposure_us=int(body.get("exposure_us", 25000)),
                yolo=bool(body.get("yolo", False)),
                quality=int(body.get("quality", 82)),
                full_frame=bool(body.get("full_frame", False)),
            )

        @self.app.post("/api/v2/cameras/ambient-health")
        async def v2_cameras_ambient_health(request: Request):
            if self.v2_camera_manager is None:
                return JSONResponse(status_code=400, content={"error": "Not a Board v4 host"})
            body = await request.json() if await request.body() else {}
            return await asyncio.to_thread(
                self.v2_camera_manager.check_ambient_nir_health,
                exposure_us=int(body.get("exposure_us", 25000)),
            )

        @self.app.post("/api/v2/cameras/flash-snapshot")
        async def v2_cameras_flash_snapshot(request: Request):
            if self.v2_camera_manager is None or self.v2_board_manager is None:
                return JSONResponse(status_code=400, content={"error": "Not a Board v4 host"})
            body = await request.json() if await request.body() else {}
            if not isinstance(body, dict):
                return JSONResponse(status_code=400, content={"ok": False, "error": "INVALID_BODY"})
            rig_snapshot = None
            if body.get("dataset_dir"):
                # Read ONE atomic deepcopy of the calibration subtree under ConfigurationManager._lock
                # so cam0, cam1, and stereo revisions cannot tear across a concurrent import.
                cal_tree = self.config_manager.get_config("gs_config.board_v4.calibration")
                if isinstance(cal_tree, dict):
                    rig_snapshot = {
                        "schema_version": 1,
                        "cam0": (cal_tree.get("cam0") or {}).get("intrinsics") if isinstance(cal_tree.get("cam0"), dict) else None,
                        "cam1": (cal_tree.get("cam1") or {}).get("intrinsics") if isinstance(cal_tree.get("cam1"), dict) else None,
                        "stereo": cal_tree.get("stereo"),
                    }
            return await asyncio.to_thread(
                self.v2_camera_manager.capture_guarded_flash_snapshot,
                self.v2_board_manager,
                confirm_live_flash=(body.get("confirm_live_flash") is True),
                target_amps=float(body.get("target_amps", 3.5)),
                pulse_us=int(body.get("pulse_us", 50)),
                exposure_us=int(body.get("exposure_us", 120000)),
                yolo=bool(body.get("yolo", True)),
                raw12=(body.get("raw12") is True),
                digital_gain=int(body.get("digital_gain") if body.get("digital_gain") is not None else 4),
                dataset_dir=body.get("dataset_dir"),
                dataset_tag=str(body.get("dataset_tag") or ""),
                rig_snapshot=rig_snapshot,
            )

        @self.app.post("/api/v2/cameras/raw12-ambient")
        async def v2_cameras_raw12_ambient(request: Request):
            if self.v2_camera_manager is None:
                return JSONResponse(status_code=400, content={"error": "Not a Board v4 host"})
            body = await request.json() if await request.body() else {}
            if not isinstance(body, dict):
                return JSONResponse(status_code=400, content={"ok": False, "error": "INVALID_BODY"})
            return await asyncio.to_thread(
                self.v2_camera_manager.capture_ambient_raw12_pair,
                dataset_dir=str(body.get("dataset_dir") or ""),
                dataset_tag=str(body.get("dataset_tag") or "dark"),
                exposure_us=int(body.get("exposure_us") if body.get("exposure_us") is not None else 25000),
            )

        @self.app.get("/api/v2/calibration/raw12/status")
        async def v2_raw12_status():
            if self.v2_camera_manager is None:
                return JSONResponse(status_code=400, content={"error": "Not a Board v4 host"})
            sess = await asyncio.to_thread(self.v2_camera_manager.get_charuco_session_status)
            sess["active_intrinsics"] = {
                "cam0": self.config_manager.get_config("gs_config.board_v4.calibration.cam0.intrinsics"),
                "cam1": self.config_manager.get_config("gs_config.board_v4.calibration.cam1.intrinsics"),
                "stereo": self.config_manager.get_config("gs_config.board_v4.calibration.stereo"),
            }
            return sess

        @self.app.post("/api/v2/calibration/raw12/capture")
        async def v2_raw12_capture(request: Request):
            if self.v2_camera_manager is None:
                return JSONResponse(status_code=400, content={"error": "Not a Board v4 host"})
            body = await request.json() if await request.body() else {}
            if not isinstance(body, dict):
                return JSONResponse(status_code=400, content={"ok": False, "error": "INVALID_BODY"})
            use_strobe = bool(body.get("use_strobe", False))
            default_exp = 120000 if use_strobe else 25000
            return await asyncio.to_thread(
                self.v2_camera_manager.capture_charuco_raw12_pair,
                exposure_us=int(body.get("exposure_us", default_exp)),
                use_strobe=use_strobe,
                board_manager=self.v2_board_manager if use_strobe else None,
                confirm_live_flash=(body.get("confirm_live_flash") is True),
                target_amps=float(body.get("target_amps", 4.0)),
                pulse_us=int(body.get("pulse_us", 70)),
            )

        @self.app.post("/api/v2/calibration/raw12/capture-world")
        async def v2_raw12_capture_world(request: Request):
            if self.v2_camera_manager is None:
                return JSONResponse(status_code=400, content={"error": "Not a Board v4 host"})
            body = await request.json() if await request.body() else {}
            if not isinstance(body, dict):
                return JSONResponse(status_code=400, content={"ok": False, "error": "INVALID_BODY"})
            use_strobe = bool(body.get("use_strobe", False))
            default_exp = 120000 if use_strobe else 25000
            return await asyncio.to_thread(
                self.v2_camera_manager.capture_world_pose_raw12_pair,
                exposure_us=int(body.get("exposure_us", default_exp)),
                use_strobe=use_strobe,
                board_manager=self.v2_board_manager if use_strobe else None,
                confirm_live_flash=(body.get("confirm_live_flash") is True),
                target_amps=float(body.get("target_amps", 4.0)),
                pulse_us=int(body.get("pulse_us", 70)),
            )

        @self.app.post("/api/v2/calibration/raw12/solve")
        async def v2_raw12_solve(request: Request):
            if self.v2_camera_manager is None:
                return JSONResponse(status_code=400, content={"error": "Not a Board v4 host"})
            body = await request.json() if await request.body() else {}
            if (not isinstance(body, dict) or not isinstance(body.get("focus_mark", ""), str)
                    or not isinstance(body.get("lens_id", "mira220-stock"), str)
                    or not body.get("lens_id", "mira220-stock").strip()):
                return JSONResponse(status_code=400, content={"error": "Invalid lens_id or focus_mark"})
            return await asyncio.to_thread(
                self.v2_camera_manager.solve_and_import_raw12,
                self.config_manager,
                lens_id=body.get("lens_id", "mira220-stock"),
                focus_mark=body.get("focus_mark", ""),
            )

        @self.app.post("/api/v2/calibration/raw12/solve-stereo")
        async def v2_raw12_solve_stereo(request: Request):
            if self.v2_camera_manager is None:
                return JSONResponse(status_code=400, content={"error": "Not a Board v4 host"})
            body = await request.json() if await request.body() else {}
            res = await asyncio.to_thread(
                self.v2_camera_manager.solve_and_import_stereo_and_world,
                self.config_manager,
                board_placement=str(body.get("board_placement", "vertical_facing_lm")),
            )
            if isinstance(res, dict) and res.get("ok"):
                lm_st = await asyncio.to_thread(self.pitrac_manager.get_status)
                res["lm_restart_required"] = bool(lm_st.get("is_running", False))
            return res

        @self.app.post("/api/v2/calibration/raw12/solve-world-only")
        async def v2_raw12_solve_world_only(request: Request):
            if self.v2_camera_manager is None:
                return JSONResponse(status_code=400, content={"error": "Not a Board v4 host"})
            body = await request.json() if await request.body() else {}
            res = await asyncio.to_thread(
                self.v2_camera_manager.solve_and_import_world_only,
                self.config_manager,
                board_placement=str(body.get("board_placement", "vertical_facing_lm")),
            )
            if isinstance(res, dict) and res.get("ok"):
                lm_st = await asyncio.to_thread(self.pitrac_manager.get_status)
                res["lm_restart_required"] = bool(lm_st.get("is_running", False))
            return res

        @self.app.post("/api/v2/calibration/raw12/reset")
        async def v2_raw12_reset():
            if self.v2_camera_manager is None:
                return JSONResponse(status_code=400, content={"error": "Not a Board v4 host"})
            return await asyncio.to_thread(self.v2_camera_manager.reset_charuco_session)

        @self.app.post("/api/v2/calibration/raw12/guided/start")
        async def v2_raw12_guided_start(request: Request):
            if self.v2_camera_manager is None:
                return JSONResponse(status_code=400, content={"error": "Not a Board v4 host"})
            body = await request.json() if await request.body() else {}
            if not isinstance(body, dict):
                return JSONResponse(status_code=400, content={"ok": False, "error": "INVALID_BODY"})
            use_strobe = body.get("use_strobe", False)
            if type(use_strobe) is not bool:
                return JSONResponse(status_code=400, content={"ok": False, "error": "INVALID_MODE"})
            ws_id = body.get("ws_id")
            if (use_strobe or ws_id is not None) and (not isinstance(ws_id, str) or not ws_id):
                return JSONResponse(status_code=400, content={"ok": False, "error": "GUIDED_WS_REQUIRED"})
            if use_strobe and self.v2_board_manager is None:
                return JSONResponse(
                    status_code=400,
                    content={"ok": False, "error": "BOARD_UNAVAILABLE", "message": "Board manager unavailable"},
                )
            kwargs: Dict[str, Any] = {
                "use_strobe": use_strobe,
                "ws_id": ws_id,
                "confirm_live_flash": (body.get("confirm_live_flash") is True),
                "target_amps": body.get("target_amps", 5.5),
                "pulse_us": body.get("pulse_us", 20),
                "fps": body.get("fps"),
                "exposure_us": body.get("exposure_us"),
                "digital_gain": body.get("digital_gain", 4),
                "max_frames": body.get("max_frames", 40),
                "max_cell_hits": body.get("max_cell_hits", 4),
                "max_duration_s": body.get("max_duration_s", 45.0),
                "resume": bool(body.get("resume", False)),
            }
            return await asyncio.to_thread(
                self.v2_camera_manager.start_guided_cal_session,
                self.v2_board_manager if use_strobe else None,
                **kwargs,
            )

        @self.app.post("/api/v2/calibration/raw12/guided/stop")
        async def v2_raw12_guided_stop(request: Request):
            if self.v2_camera_manager is None:
                return JSONResponse(status_code=400, content={"error": "Not a Board v4 host"})
            raw_body = await request.body()
            body = await request.json() if raw_body else {}
            reason = str(body.get("reason") or "USER_STOP") if isinstance(body, dict) else "USER_STOP"
            return await asyncio.to_thread(self.v2_camera_manager.stop_guided_cal_session, reason=reason)

        @self.app.post("/api/v2/calibration/raw12/guided/tag-world")
        async def v2_raw12_guided_tag_world(request: Request):
            if self.v2_camera_manager is None:
                return JSONResponse(status_code=400, content={"error": "Not a Board v4 host"})
            raw_body = await request.body()
            body = await request.json() if raw_body else {}
            timeout_s = 5.0
            if isinstance(body, dict) and body.get("timeout_s") is not None:
                try:
                    timeout_s = max(0.5, min(15.0, float(body["timeout_s"])))
                except (TypeError, ValueError):
                    return JSONResponse(status_code=400, content={"ok": False, "error": "INVALID_TIMEOUT"})
            return await asyncio.to_thread(self.v2_camera_manager.tag_current_frame_as_world, timeout_s=timeout_s)

        @self.app.get("/api/v2/calibration/raw12/guided/status")
        async def v2_raw12_guided_status():
            if self.v2_camera_manager is None:
                return JSONResponse(status_code=400, content={"error": "Not a Board v4 host"})
            return await asyncio.to_thread(self.v2_camera_manager.get_guided_cal_status)

        @self.app.post("/api/v2/calibration/raw12/solve-all")
        async def v2_raw12_solve_all(request: Request):
            if self.v2_camera_manager is None:
                return JSONResponse(status_code=400, content={"error": "Not a Board v4 host"})
            body = await request.json() if await request.body() else {}
            if not isinstance(body, dict):
                return JSONResponse(status_code=400, content={"ok": False, "error": "INVALID_BODY"})
            lens_id = body.get("lens_id", "mira220-stock")
            focus_mark = body.get("focus_mark", "")
            if (
                not isinstance(focus_mark, str)
                or not isinstance(lens_id, str)
                or not lens_id.strip()
            ):
                return JSONResponse(status_code=400, content={"ok": False, "error": "Invalid lens_id or focus_mark"})
            origin_raw = body.get("origin_offset_world_m", [0.0, 0.0, 0.0])
            if not isinstance(origin_raw, (list, tuple)) or len(origin_raw) != 3:
                return JSONResponse(
                    status_code=400,
                    content={"ok": False, "error": "origin_offset_world_m must be a 3-element list [x, y, z]"},
                )
            res = await asyncio.to_thread(
                self.v2_camera_manager.solve_and_import_all_raw12,
                self.config_manager,
                board_placement=str(body.get("board_placement", "vertical_facing_lm")),
                origin_offset_world_m=origin_raw,
                keep_intrinsics=bool(body.get("keep_intrinsics", False)),
                lens_id=lens_id,
                focus_mark=focus_mark,
            )
            if isinstance(res, dict) and res.get("ok"):
                lm_st = await asyncio.to_thread(self.pitrac_manager.get_status)
                res["lm_restart_required"] = bool(lm_st.get("is_running", False))
            return res

        @self.app.websocket("/ws/v2/calibration/guided")
        async def v2_guided_cal_ws(websocket: WebSocket) -> None:
            await websocket.accept()
            if self.v2_camera_manager is None:
                await websocket.send_json({"error": "Not a Board v4 host"})
                await websocket.close(code=1008)
                return

            try:
                hello = await asyncio.wait_for(websocket.receive_json(), timeout=10)
            except Exception:
                await websocket.close(code=1008)
                return

            test_peer = self._testing_mode and _is_loopback_client(
                websocket.client.host if websocket.client else None, allow_testclient=True
            )
            if self.require_operator_auth or not test_peer:
                origin = websocket.headers.get("origin", "")
                scheme = "https" if websocket.url.scheme == "wss" else "http"
                provided = hello.get("operator_token") if isinstance(hello, dict) else None
                if (
                    not self.operator_token
                    or not isinstance(provided, str)
                    or not hmac.compare_digest(provided.encode(), self.operator_token.encode())
                    or not self._is_origin_allowed(origin, websocket.headers.get("host", ""), scheme)
                ):
                    await websocket.close(code=1008)
                    return

            loop = asyncio.get_running_loop()
            queue: asyncio.Queue = asyncio.Queue(maxsize=4)
            sub_id = self.v2_camera_manager.register_guided_ws_subscriber(loop, queue)
            try:
                init_status = await asyncio.to_thread(self.v2_camera_manager.get_guided_cal_status)
                await websocket.send_json({"event": "status", "status": init_status, "ws_id": sub_id})

                async def _sender() -> None:
                    while True:
                        msg = await queue.get()
                        await websocket.send_json(msg)

                async def _receiver() -> None:
                    while True:
                        incoming = await websocket.receive_json()
                        if not isinstance(incoming, dict):
                            continue
                        cmd = incoming.get("cmd")
                        if cmd == "stop":
                            await asyncio.to_thread(
                                self.v2_camera_manager.stop_guided_cal_session,
                                reason="WS_CLIENT_STOP",
                            )
                        elif cmd == "tag_world":
                            tag_res = await asyncio.to_thread(
                                self.v2_camera_manager.tag_current_frame_as_world,
                                timeout_s=5.0,
                            )
                            await websocket.send_json({"event": "tag_world_result", "result": tag_res})
                        elif cmd == "ping":
                            await websocket.send_json({"event": "pong"})

                send_task = asyncio.create_task(_sender())
                recv_task = asyncio.create_task(_receiver())
                try:
                    done, pending = await asyncio.wait(
                        {send_task, recv_task},
                        return_when=asyncio.FIRST_COMPLETED,
                    )
                    for task in pending:
                        task.cancel()
                    await asyncio.gather(*done, *pending, return_exceptions=True)
                finally:
                    for task in (send_task, recv_task):
                        if not task.done():
                            task.cancel()
            except WebSocketDisconnect:
                pass
            except Exception as exc:
                logger.debug(f"Guided calibration WebSocket ended: {exc}")
            finally:
                self.v2_camera_manager.unregister_guided_ws_subscriber(sub_id)

        @self.app.post("/api/v2/calibration/import/{camera_role}")
        async def v2_import_calibration(camera_role: str, request: Request):
            try:
                payload = await request.json()
                imported = import_v2_intrinsics_through_config(self.config_manager, camera_role, payload)
                return {"ok": True, "calibration": imported}
            except CalibrationValidationError as exc:
                return JSONResponse(status_code=400, content={"ok": False, "error": str(exc)})

        @self.app.post("/api/v2/calibration/import-stereo")
        async def v2_import_stereo_calibration(request: Request):
            try:
                payload = await request.json()
                imported = import_v2_stereo_through_config(self.config_manager, payload)
                return {"ok": True, "calibration": imported}
            except CalibrationValidationError as exc:
                return JSONResponse(status_code=400, content={"ok": False, "error": str(exc)})

        @self.app.get("/health")
        async def health_check() -> Dict[str, Union[str, bool, int]]:
            pitrac_running = False
            try:
                result = await asyncio.to_thread(
                    subprocess.run,
                    ["pgrep", "-f", "pitrac_lm"],
                    capture_output=True,
                    text=True,
                    timeout=1,
                )
                pitrac_running = result.returncode == 0
            except Exception:
                pass

            return {
                "status": "healthy",
                "pitrac_running": pitrac_running,
                "websocket_clients": self.connection_manager.connection_count,
            }

        @self.app.get("/api/stats")
        async def get_stats() -> Dict[str, Any]:
            return {
                "websocket_connections": self.connection_manager.connection_count,
                "transport": "http",
                "shot_history_count": len(self.shot_store.get_history(100)),
            }

        # Configuration API endpoints
        @self.app.get("/config", response_class=HTMLResponse)
        async def config_page(request: Request) -> Response:
            """Serve configuration UI page"""
            return self.templates.TemplateResponse(request, "config.html")

        @self.app.get("/api/config")
        async def get_config(key: Optional[str] = None):
            """Get merged configuration or specific key"""
            config = self.config_manager.get_config(key)
            if config is None and key:
                return JSONResponse(
                    status_code=404,
                    content={"error": f"Configuration key '{key}' not found"},
                )
            return {"data": config}

        @self.app.get("/api/config/defaults")
        async def get_defaults(key: Optional[str] = None) -> Dict[str, Any]:
            """Get system default configuration"""
            if key:
                config = self.config_manager.get_default(key)
                if config is None:
                    return JSONResponse(
                        status_code=404,
                        content={"error": f"Configuration key '{key}' not found"}
                    )
                return {"data": config}
            else:
                config = self.config_manager.get_all_defaults_with_metadata()
                return {"data": config}

        @self.app.get("/api/config/user")
        async def get_user_settings() -> Dict[str, Any]:
            """Get user overrides only"""
            return {"data": self.config_manager.get_user_settings()}

        @self.app.get("/api/config/categories")
        async def get_categories() -> Dict[str, Dict[str, List[str]]]:
            """Get configuration organized by categories"""
            return self.config_manager.get_categories()

        @self.app.get("/api/config/metadata")
        async def get_config_metadata() -> Dict[str, Any]:
            """Get configuration metadata including descriptions"""
            metadata = self.config_manager.load_configurations_metadata()
            return metadata.get("settings", {})

        @self.app.get("/api/config/calibrated")
        async def get_calibrated_keys() -> List[str]:
            """Keys whose current value comes from the calibration layer"""
            return self.config_manager.get_calibrated_keys()

        @self.app.get("/api/config/diff")
        async def get_config_diff() -> Dict[str, Any]:
            """Get differences between user settings and defaults"""
            return {"data": self.config_manager.get_diff()}

        async def _apply_config_update(key: str, request: Request, *, internal: bool = False):
            try:
                if internal and (
                    key == "gs_config.board_v4"
                    or key.startswith("gs_config.board_v4.")
                    or key in {
                        "gs_config.strobing.kConnectionBoardVersion",
                        "gs_config.modes.kConnectionBoardVersion",
                        "kConnectionBoardVersion",
                    }
                ):
                    return JSONResponse(
                        status_code=403,
                        content={"error": "Board v4 calibration and hardware identity keys cannot be modified via internal config writes"},
                    )
                body = await request.json()
                value = body.get("value")

                # Check that the key exists in metadata
                metadata = self.config_manager.load_configurations_metadata()
                settings_metadata = metadata.get("settings", {})
                if key not in settings_metadata:
                    return JSONResponse(
                        status_code=400,
                        content={"error": "Unknown configuration key"},
                    )

                # Validate the value
                is_valid, error_msg = self.config_manager.validate_config(key, value)
                if not is_valid:
                    return JSONResponse(status_code=400, content={"error": error_msg})

                # Set the value
                success, message, requires_restart = self.config_manager.set_config(key, value)

                if success:
                    # Broadcast update to WebSocket clients
                    await self.connection_manager.broadcast(
                        {
                            "type": "config_update",
                            "key": key,
                            "value": value,
                            "requires_restart": requires_restart,
                        }
                    )

                    return {
                        "success": True,
                        "message": message,
                        "requires_restart": requires_restart,
                    }
                else:
                    return JSONResponse(status_code=500, content={"error": message})

            except Exception as e:
                logger.error(f"Failed to update config: {e}")
                return JSONResponse(status_code=500, content={"error": str(e)})

        @self.app.put("/api/internal/config/{key:path}")
        async def internal_update_config(key: str, request: Request):
            """Loopback-only config write used by legacy pitrac_lm auto-calibration."""
            return await _apply_config_update(key, request, internal=True)

        @self.app.put("/api/config/{key:path}")
        async def update_config(key: str, request: Request):
            """Update a configuration value"""
            return await _apply_config_update(key, request, internal=False)

        @self.app.post("/api/config/reset")
        async def reset_config():
            """Reset all user settings to defaults"""
            success, message = self.config_manager.reset_all()

            if success:
                await self.connection_manager.broadcast({"type": "config_reset"})
                return {"success": True, "message": message, "calibration_kept": True}

            return JSONResponse(status_code=500, content={"error": message})

        @self.app.post("/api/config/reload")
        async def reload_config():
            """Reload configuration from disk"""
            try:
                self.config_manager.reload()
                return {"status": "Configuration reloaded"}
            except Exception as e:
                logger.error(f"Failed to reload config: {e}")
                return JSONResponse(status_code=500, content={"error": str(e)})

        @self.app.get("/api/config/export")
        async def export_config() -> Dict[str, Any]:
            """Export configuration for backup/sharing"""
            return self.config_manager.export_config()

        @self.app.post("/api/config/import")
        async def import_config(request: Request):
            """Import configuration from exported data"""
            try:
                config_data = await request.json()
                success, message, skipped = self.config_manager.import_config(config_data)

                if success:
                    await self.connection_manager.broadcast({"type": "config_import"})
                    return {"success": True, "message": message, "skipped": skipped}

                return JSONResponse(status_code=400, content={"error": message})
            except Exception as e:
                logger.error(f"Failed to import config: {e}")
                return JSONResponse(status_code=500, content={"error": str(e)})

        # PiTrac process management endpoints
        @self.app.post("/api/pitrac/start")
        async def start_pitrac() -> Dict[str, Any]:
            """Start the PiTrac launch monitor process"""
            if live_control.locked():
                return {"status": "error", "message": "Session control already in progress"}
            safety = await asyncio.to_thread(self.strobe_calibration_manager.is_strobe_safe)
            if not safety["safe"]:
                return {"status": "error", "message": safety["reason"]}
            if refusal := self._testing_tool_refusal():
                return refusal
            # The LM drives the Pico over the same CDC port. Tear down the /pico mic
            # stream first (and wait for it) so a trailing EVENT RMS line can't poison
            # the LM's STATUS handshake into the silent legacy-strobe fallback.
            if not self.hardware_profile.is_board_v4:
                await self.pico_manager.stop_rms_stream()
            self._retire_active_lm_session()
            result = await self.pitrac_manager.start()
            logger.info(f"PiTrac start request: {result}")
            return result

        @self.app.post("/api/pitrac/stop")
        async def stop_pitrac() -> Dict[str, Any]:
            """Stop the PiTrac launch monitor process"""
            live_stop.set()
            async with live_control:
                self._retire_active_lm_session()
                result = await stop_lm_service()
                if self.v2_board_manager is not None and not await verified_live_off():
                    return {"status": "error", "message": "LIVE OFF not verified. Check MCU status and reconcile.",
                            "lm_stop": result, "disarmed": False}
                if self.v2_board_manager is not None and result.get("status") == "stopped":
                    # Replace any wake event received during stop, without resetting the idle clock.
                    self._sleep_state = "awake"
                    self._wake_needs_live_rearm = False
                    self._last_power_event = "session_stop"
                    self._last_power_event_detail = ""
            logger.info(f"PiTrac stop request: {result}")
            if result.get("status") == "stopped":
                self.session_repo.close_open(datetime.now().isoformat())
            return result

        @self.app.post("/api/pitrac/restart")
        async def restart_pitrac() -> Dict[str, Any]:
            """Restart the PiTrac launch monitor process"""
            if live_control.locked():
                return {"status": "error", "message": "Session control already in progress"}
            safety = await asyncio.to_thread(self.strobe_calibration_manager.is_strobe_safe)
            if not safety["safe"]:
                return {"status": "error", "message": safety["reason"]}
            if refusal := self._testing_tool_refusal():
                return refusal
            # Same port handoff as start: release the mic stream before the LM reclaims it.
            if not self.hardware_profile.is_board_v4:
                await self.pico_manager.stop_rms_stream()
            self._retire_active_lm_session()
            result = await self.pitrac_manager.restart()
            logger.info(f"PiTrac restart request: {result}")
            return result

        @self.app.get("/api/pitrac/status")
        async def pitrac_status() -> Dict[str, Any]:
            """Get the status of the PiTrac launch monitor process"""
            return await asyncio.to_thread(self.pitrac_manager.get_status)

        @self.app.get("/calibration", response_class=HTMLResponse)
        async def calibration_page(request: Request) -> Response:
            """Serve calibration UI page"""
            return self.templates.TemplateResponse(request, "calibration.html")

        @self.app.get("/api/calibration/status")
        async def calibration_status() -> Dict[str, Any]:
            """Get calibration status for all cameras"""
            return self.calibration_manager.get_status()

        @self.app.get("/api/calibration/data")
        async def get_calibration_data() -> Dict[str, Any]:
            """Get current calibration data"""
            return self.calibration_manager.get_calibration_data()

        @self.app.post("/api/calibration/ball-location/{camera}")
        async def check_ball_location(camera: str):
            """Check ball location for calibration setup"""
            if self.hardware_profile.is_board_v4:
                return JSONResponse(
                    status_code=400,
                    content={
                        "status": "error",
                        "error": "BOARD_V4_UNSUPPORTED",
                        "message": "Legacy ball-location tool is disabled on Board v4; use /board-v4 Mira220 preview instead.",
                    },
                )
            if camera not in ["camera1", "camera2"]:
                return {"status": "error", "message": "Invalid camera"}
            if self.calibration_manager.loop is None:
                return {"status": "error", "message": "Server still starting up, please retry in a moment"}
            await self.pico_manager.stop_rms_stream()  # free the Pico port before the LM grabs it
            return await self.calibration_manager.check_ball_location(camera)

        @self.app.post("/api/calibration/auto/{camera}")
        async def run_auto_calibration(camera: str):
            """Run automatic calibration for specified camera"""
            if self.hardware_profile.is_board_v4:
                return JSONResponse(
                    status_code=400,
                    content={
                        "status": "error",
                        "error": "BOARD_V4_UNSUPPORTED",
                        "message": "Legacy auto-calibration is disabled on Board v4; use /board-v4 RAW12 ChArUco workflow.",
                    },
                )
            if camera not in ["camera1", "camera2"]:
                return {"status": "error", "message": "Invalid camera"}
            safety = await asyncio.to_thread(self.strobe_calibration_manager.is_strobe_safe)
            if not safety["safe"]:
                return {"status": "error", "message": safety["reason"]}
            if self.calibration_manager.loop is None:
                return {"status": "error", "message": "Server still starting up, please retry in a moment"}
            if await asyncio.to_thread(self.pitrac_manager.is_running):
                return {"status": "error", "message": "Stop PiTrac before calibrating"}
            if reason := self._camera_busy(camera):
                return {"status": "error", "message": reason}
            # The LM grabs the Pico CDC port for cam2's strobe/XTR handshake. Stop the /pico
            # mic stream first (and wait) so a trailing EVENT RMS line can't shred the LM's
            # STATUS reply and drop it to legacy strobe, which never triggers cam2.
            await self.pico_manager.stop_rms_stream()
            return await self.calibration_manager.run_auto_calibration(camera)

        @self.app.post("/api/calibration/manual/{camera}")
        async def run_manual_calibration(camera: str):
            """Run manual calibration for specified camera"""
            if self.hardware_profile.is_board_v4:
                return JSONResponse(
                    status_code=400,
                    content={
                        "status": "error",
                        "error": "BOARD_V4_UNSUPPORTED",
                        "message": "Legacy manual calibration is disabled on Board v4; use /board-v4 RAW12 ChArUco workflow.",
                    },
                )
            if camera not in ["camera1", "camera2"]:
                return {"status": "error", "message": "Invalid camera"}
            safety = await asyncio.to_thread(self.strobe_calibration_manager.is_strobe_safe)
            if not safety["safe"]:
                return {"status": "error", "message": safety["reason"]}
            if self.calibration_manager.loop is None:
                return {"status": "error", "message": "Server still starting up, please retry in a moment"}
            await self.pico_manager.stop_rms_stream()  # free the Pico port before the LM grabs it
            return await self.calibration_manager.run_manual_calibration(camera)

        @self.app.post("/api/calibration/capture/{camera}")
        async def capture_still(camera: str):
            """Capture a still image for camera setup"""
            if self.hardware_profile.is_board_v4:
                return JSONResponse(
                    status_code=400,
                    content={
                        "status": "error",
                        "error": "BOARD_V4_UNSUPPORTED",
                        "message": "Legacy still capture is disabled on Board v4; use /api/v2/cameras/snapshot.",
                    },
                )
            if camera not in ["camera1", "camera2"]:
                return {"status": "error", "message": "Invalid camera"}
            if camera == "camera2":
                safety = await asyncio.to_thread(self.strobe_calibration_manager.is_strobe_safe)
                if not safety["safe"]:
                    return {"status": "error", "message": safety["reason"]}
            if self.calibration_manager.loop is None:
                return {"status": "error", "message": "Server still starting up, please retry in a moment"}
            await self.pico_manager.stop_rms_stream()  # free the Pico port before the LM grabs it
            return await self.calibration_manager.capture_still_image(camera)

        @self.app.get("/api/calibration/charuco-board")
        async def generate_charuco_board() -> Response:
            try:
                import cv2
                import numpy as np
            except ImportError as e:
                return Response(
                    content=json.dumps({"status": "error", "message": str(e)}),
                    media_type="application/json",
                    status_code=500,
                )

            # Match the board used by run_distortion_calibration
            aruco_dict = cv2.aruco.getPredefinedDictionary(cv2.aruco.DICT_4X4_50)
            board = cv2.aruco.CharucoBoard(
                (CHARUCO_SQUARES_X, CHARUCO_SQUARES_Y),
                CHARUCO_SQUARE_LENGTH, CHARUCO_MARKER_LENGTH, aruco_dict,
            )

            DPI = 300
            px_per_mm = DPI / 25.4
            square_px = round(CHARUCO_SQUARE_LENGTH * 1000 * px_per_mm)
            board_w = CHARUCO_SQUARES_X * square_px
            board_h = CHARUCO_SQUARES_Y * square_px
            board_img = board.generateImage((board_w, board_h), marginSize=0)

            a4_w, a4_h = round(210 * px_per_mm), round(297 * px_per_mm)
            page = np.full((a4_h, a4_w), 255, dtype=np.uint8)
            x_off = (a4_w - board_w) // 2
            y_off = (a4_h - board_h) // 2
            page[y_off:y_off + board_h, x_off:x_off + board_w] = board_img

            success, png_bytes = cv2.imencode(".png", page)
            if not success:
                return Response(
                    content=json.dumps({"status": "error", "message": "Failed to encode image"}),
                    media_type="application/json",
                    status_code=500,
                )

            return Response(
                content=png_bytes.tobytes(),
                media_type="image/png",
                headers={"Content-Disposition": "inline; filename=charuco_board_8x11.png"},
            )

        @self.app.websocket("/ws/distortion-feed")
        async def distortion_camera_feed(websocket: WebSocket) -> None:
            await websocket.accept()
            if self.hardware_profile.is_board_v4:
                await websocket.send_json({
                    "error": "Legacy distortion camera feed is disabled on Board v4; use /board-v4 RAW12 ChArUco workflow."
                })
                await websocket.close(code=1008)
                return
            cap = None
            camera_index = None
            try:
                import cv2
                import numpy as np
                from charuco_detector import CompatibleCharucoDetector

                data = await asyncio.wait_for(websocket.receive_json(), timeout=10)
                test_peer = self._testing_mode and _is_loopback_client(websocket.client.host if websocket.client else None, allow_testclient=True)
                if self.require_operator_auth or not test_peer:
                    origin = websocket.headers.get("origin", "")
                    scheme = "https" if websocket.url.scheme == "wss" else "http"
                    provided = data.get("operator_token") if isinstance(data, dict) else None
                    if (not self.operator_token or not isinstance(provided, str) or not hmac.compare_digest(provided.encode(), self.operator_token.encode())
                        or not self._is_origin_allowed(origin, websocket.headers.get("host", ""), scheme)):
                        await websocket.close(code=1008)
                        return
                camera = data.get("camera", "camera1")
                camera_index = 0 if camera == "camera1" else 1

                if camera_index in self._active_cameras:
                    await websocket.send_json({
                        "error": f"Camera {camera_index} is already in use "
                                 f"by {self._active_cameras[camera_index]}"
                    })
                    await websocket.close()
                    return

                detector = CompatibleCharucoDetector(
                    squares_x=CHARUCO_SQUARES_X, squares_y=CHARUCO_SQUARES_Y,
                    square_length=CHARUCO_SQUARE_LENGTH, marker_length=CHARUCO_MARKER_LENGTH,
                )

                await self.calibration_manager.request_free_running(camera_index)

                cap = await asyncio.to_thread(open_camera, camera_index, 1456, 1088)
                if cap is None:
                    await self.calibration_manager.release_free_running(camera_index)
                    await websocket.send_json({"error": f"Cannot open camera {camera_index}"})
                    await websocket.close()
                    return

                self._active_cameras[camera_index] = LENS_CALIBRATION_FEED

                # Read actual resolution after first frame (accurate for rpicam-vid)
                ret, first_frame = await asyncio.to_thread(cap.read)
                if ret and first_frame is not None:
                    actual_h, actual_w = first_frame.shape[:2]
                    logger.info(f"Distortion feed camera resolution: {actual_w}x{actual_h}")
                else:
                    actual_w = int(cap.get(cv2.CAP_PROP_FRAME_WIDTH))
                    actual_h = int(cap.get(cv2.CAP_PROP_FRAME_HEIGHT))

                STREAM_WIDTH = 960

                frame = first_frame
                while True:
                    if frame is None:
                        ret, frame = await asyncio.to_thread(cap.read)
                        if not ret:
                            await asyncio.sleep(0.1)
                            frame = None
                            continue

                    self.calibration_manager.set_shared_frame(camera_index, frame.copy())

                    scale = STREAM_WIDTH / frame.shape[1]
                    display = cv2.resize(frame, (STREAM_WIDTH, int(frame.shape[0] * scale)))

                    gray = cv2.cvtColor(display, cv2.COLOR_BGR2GRAY)
                    corners, ids, marker_corners, marker_ids = detector.detect_charuco_corners(gray)

                    if marker_corners and len(marker_corners) > 0:
                        cv2.aruco.drawDetectedMarkers(display, marker_corners, marker_ids)
                    if corners is not None and len(corners) > 0:
                        cv2.aruco.drawDetectedCornersCharuco(display, corners, ids)
                        quality = detector.assess_image_quality(gray, corners)
                        await websocket.send_json({
                            "type": "metrics",
                            "corners": int(quality["num_corners"]),
                            "blur": int(round(float(quality["blur_score"]))),
                            "is_good": bool(quality["is_good"]),
                        })
                    else:
                        await websocket.send_json({
                            "type": "metrics",
                            "corners": 0,
                            "blur": 0,
                            "is_good": False,
                        })

                    # Draw coverage grid overlay (single blend pass)
                    status = self.calibration_manager.distortion_status.get(camera, {})
                    cov = status.get("coverage")
                    if cov and cov.get("grid"):
                        dh, dw = display.shape[:2]
                        grid = cov["grid"]
                        rows, cols = len(grid), len(grid[0])
                        if any(grid[r][c] > 0 for r in range(rows) for c in range(cols)):
                            overlay = display.copy()
                            for r in range(rows):
                                for c in range(cols):
                                    if grid[r][c] > 0:
                                        x1 = int(c * dw / cols)
                                        y1 = int(r * dh / rows)
                                        x2 = int((c + 1) * dw / cols)
                                        y2 = int((r + 1) * dh / rows)
                                        cv2.rectangle(overlay, (x1, y1), (x2, y2), (0, 180, 0), -1)
                            cv2.addWeighted(overlay, 0.15, display, 0.85, 0, display)

                    _, jpg = cv2.imencode(".jpg", display, [cv2.IMWRITE_JPEG_QUALITY, 70])
                    await websocket.send_bytes(jpg.tobytes())
                    await asyncio.sleep(0.066)  # ~15 fps
                    frame = None  # read next frame on next iteration

            except WebSocketDisconnect:
                logger.debug("Distortion feed WebSocket disconnected")
            except Exception as e:
                logger.error(f"Distortion feed error: {e}")
                try:
                    await websocket.close()
                except Exception:
                    pass
            finally:
                if cap is not None:
                    await asyncio.to_thread(cap.release)
                if camera_index is not None:
                    self._active_cameras.pop(camera_index, None)
                    self.calibration_manager.clear_shared_frame(camera_index)
                    await self.calibration_manager.release_free_running(camera_index)

        @self.app.websocket("/ws/undistort-preview")
        async def undistort_preview_feed(websocket: WebSocket) -> None:
            await websocket.accept()
            if self.hardware_profile.is_board_v4:
                await websocket.send_json({
                    "error": "Legacy undistort preview feed is disabled on Board v4; use /board-v4 RAW12 ChArUco workflow."
                })
                await websocket.close(code=1008)
                return
            cap = None
            camera_index = None
            listener = None
            try:
                import cv2
                import numpy as np

                data = await asyncio.wait_for(websocket.receive_json(), timeout=10)
                test_peer = self._testing_mode and _is_loopback_client(websocket.client.host if websocket.client else None, allow_testclient=True)
                if self.require_operator_auth or not test_peer:
                    origin = websocket.headers.get("origin", "")
                    scheme = "https" if websocket.url.scheme == "wss" else "http"
                    provided = data.get("operator_token") if isinstance(data, dict) else None
                    if (not self.operator_token or not isinstance(provided, str) or not hmac.compare_digest(provided.encode(), self.operator_token.encode())
                        or not self._is_origin_allowed(origin, websocket.headers.get("host", ""), scheme)):
                        await websocket.close(code=1008)
                        return
                camera = data.get("camera", "camera1")
                camera_index = 0 if camera == "camera1" else 1

                # Load calibration data
                camera_num = "1" if camera == "camera1" else "2"
                matrix_key = f"gs_config.cameras.kCamera{camera_num}CalibrationMatrix"
                dist_key = f"gs_config.cameras.kCamera{camera_num}DistortionVector"
                matrix_data = self.config_manager.get_config(matrix_key)
                dist_data = self.config_manager.get_config(dist_key)

                if matrix_data is None or dist_data is None:
                    await websocket.send_json({"error": "No calibration data found for this camera"})
                    await websocket.close()
                    return

                camera_matrix = np.array(matrix_data, dtype=np.float64)
                dist_coeffs = np.array(dist_data, dtype=np.float64)

                if camera_index in self._active_cameras:
                    await websocket.send_json({
                        "error": f"Camera {camera_index} is already in use "
                                 f"by {self._active_cameras[camera_index]}"
                    })
                    await websocket.close()
                    return

                await self.calibration_manager.request_free_running(camera_index)

                cap = await asyncio.to_thread(open_camera, camera_index, 1456, 1088)
                if cap is None:
                    await self.calibration_manager.release_free_running(camera_index)
                    await websocket.send_json({"error": f"Cannot open camera {camera_index}"})
                    await websocket.close()
                    return

                self._active_cameras[camera_index] = LENS_PREVIEW

                # Read actual resolution and precompute undistort maps
                ret, first_frame = await asyncio.to_thread(cap.read)
                if not ret:
                    await websocket.send_json({"error": "Could not read from camera"})
                    await websocket.close()
                    return
                h, w = first_frame.shape[:2]
                new_matrix, roi = cv2.getOptimalNewCameraMatrix(
                    camera_matrix, dist_coeffs, (w, h), 1, (w, h)
                )
                map1, map2 = cv2.initUndistortRectifyMap(
                    camera_matrix, dist_coeffs, None, new_matrix, (w, h), cv2.CV_16SC2
                )

                mode = "side_by_side"  # or "raw" or "undistorted"

                # Listen for mode toggles in a background task
                mode_holder = {"mode": mode}

                async def listen_for_mode():
                    try:
                        while True:
                            msg = await websocket.receive_json()
                            mode_holder["mode"] = msg.get("mode", mode_holder["mode"])
                    except (WebSocketDisconnect, asyncio.CancelledError):
                        pass
                    except Exception as e:
                        logger.debug(f"Mode listener error: {e}")

                listener = asyncio.create_task(listen_for_mode())

                while True:
                    ret, frame = await asyncio.to_thread(cap.read)
                    if not ret:
                        await asyncio.sleep(0.1)
                        continue

                    mode = mode_holder["mode"]

                    if mode == "raw":
                        cv2.putText(frame, "RAW", (10, 30),
                                    cv2.FONT_HERSHEY_SIMPLEX, 0.8, (0, 0, 255), 2)
                        output = frame
                    elif mode == "undistorted":
                        output = cv2.remap(frame, map1, map2, cv2.INTER_LINEAR)
                        cv2.putText(output, "UNDISTORTED", (10, 30),
                                    cv2.FONT_HERSHEY_SIMPLEX, 0.8, (0, 255, 0), 2)
                    else:
                        undistorted = cv2.remap(frame, map1, map2, cv2.INTER_LINEAR)
                        # Scale both to half size for side-by-side (preserve aspect ratio)
                        half_w = w // 2
                        half_h = h // 2
                        left = cv2.resize(frame, (half_w, half_h))
                        right = cv2.resize(undistorted, (half_w, half_h))
                        cv2.putText(left, "RAW", (10, 30),
                                    cv2.FONT_HERSHEY_SIMPLEX, 0.7, (0, 0, 255), 2)
                        cv2.putText(right, "UNDISTORTED", (10, 30),
                                    cv2.FONT_HERSHEY_SIMPLEX, 0.7, (0, 255, 0), 2)
                        output = np.hstack([left, right])

                    _, jpg = cv2.imencode(".jpg", output, [cv2.IMWRITE_JPEG_QUALITY, 75])
                    await websocket.send_bytes(jpg.tobytes())
                    await asyncio.sleep(0.066)  # ~15 fps

            except WebSocketDisconnect:
                logger.debug("Undistort preview WebSocket disconnected")
            except Exception as e:
                logger.error(f"Undistort preview error: {e}")
                try:
                    await websocket.close()
                except Exception:
                    pass
            finally:
                if listener is not None:
                    listener.cancel()
                if cap is not None:
                    await asyncio.to_thread(cap.release)
                if camera_index is not None:
                    self._active_cameras.pop(camera_index, None)
                    await self.calibration_manager.release_free_running(camera_index)

        @self.app.post("/api/calibration/distortion/{camera}")
        async def run_distortion_calibration(camera: str, request: Request):
            """Start automated lens distortion calibration using ChArUco board"""
            if self.hardware_profile.is_board_v4:
                return JSONResponse(
                    status_code=400,
                    content={
                        "status": "error",
                        "error": "BOARD_V4_UNSUPPORTED",
                        "message": "Legacy distortion calibration is disabled on Board v4; use /board-v4 RAW12 ChArUco workflow.",
                    },
                )
            if camera not in ["camera1", "camera2"]:
                return {"status": "error", "message": "Invalid camera"}
            if self.calibration_manager.loop is None:
                return {"status": "error", "message": "Server still starting up, please retry in a moment"}
            if self.pitrac_manager.is_running():
                return {"status": "error", "message": "Stop PiTrac before running distortion calibration"}
            reason = self._camera_busy(camera, own_feed=LENS_CALIBRATION_FEED) or (
                self.calibration_manager.distortion_precheck(camera)
            )
            if reason:
                return {"status": "error", "message": reason}

            target_images = 40
            try:
                body = await request.json()
                target_images = body.get("target_images", 40)
            except Exception:
                pass  # No body or invalid JSON is fine, use default

            task = asyncio.create_task(
                self.calibration_manager.run_distortion_calibration(camera, target_images)
            )
            self.background_tasks.add(task)
            task.add_done_callback(self.background_tasks.discard)

            return {"status": "started", "message": f"Distortion calibration started for {camera}"}

        @self.app.post("/api/calibration/stop")
        async def stop_calibration(request: Request) -> Dict[str, Any]:
            """Stop running calibration jobs. Optional body {camera, kind} narrows which ones."""
            try:
                body = await request.json()
            except ValueError:
                body = None
            if not isinstance(body, dict):
                body = {}
            camera, kind = body.get("camera"), body.get("kind")
            if camera not in (None, "camera1", "camera2") or kind not in (None, "ball", "distortion"):
                return {"status": "error", "message": "Invalid camera or kind"}
            return await self.calibration_manager.stop_calibration(camera, kind)

        @self.app.get("/api/setup/status")
        async def setup_status() -> Dict[str, Any]:
            """What a new build still needs: strobe calibration and camera calibrations. Simulators are optional."""
            board_version = self.config_manager.get_config("gs_config.strobing.kConnectionBoardVersion")
            board_version = int(board_version) if board_version is not None else None
            safety = self.strobe_calibration_manager.is_strobe_safe()
            calibration = self.calibration_manager.get_calibration_data()
            updated_at = self.config_manager.calibration_updated_at
            cameras = {
                f"camera{n}": {
                    "type": self.config_manager.get_config(f"cameras.slot{n}.type"),
                    "lens_calibrated": calibration[f"camera{n}"]["lens_calibrated"],
                    "position_calibrated": calibration[f"camera{n}"]["position_calibrated"],
                    "lens_updated_at": updated_at(f"gs_config.cameras.kCamera{n}CalibrationMatrix"),
                    "position_updated_at": max(
                        filter(None, (updated_at(f"gs_config.cameras.kCamera{n}{key}") for key in ("FocalLength", "Angles"))),
                        default=None,
                    ),
                }
                for n in (1, 2)
            }
            sims = [{key: sim[key] for key in ("id", "name", "type", "on", "status")} for sim in self.sim_manager.status()]
            return {
                "board_version": board_version,
                "strobe": {
                    "required": board_version == 3,
                    "safe": safety["safe"],
                    "reason": safety.get("reason", ""),
                    "updated_at": updated_at(self.strobe_calibration_manager.DAC_CONFIG_KEY),
                },
                "cameras": cameras,
                "simulator": {"instances": sims, "connected": [sim["name"] for sim in sims if sim["status"] == "connected"]},
                "complete": safety["safe"]
                and all(c["lens_calibrated"] and c["position_calibrated"] for c in cameras.values()),
            }

        @self.app.get("/testing", response_class=HTMLResponse)
        async def testing_page(request: Request) -> Response:
            """Serve testing tools UI page"""
            return self.templates.TemplateResponse(request, "testing.html")

        @self.app.get("/api/testing/tools")
        async def get_testing_tools() -> Dict[str, Any]:
            """Get available testing tools organized by category"""
            return self.testing_manager.get_available_tools()

        @self.app.post("/api/testing/run/{tool_id}")
        async def run_testing_tool(tool_id: str) -> Dict[str, Any]:
            """Run a specific testing tool"""
            if tool_id not in self.testing_manager.tools:
                return {"status": "error", "message": f"Unknown tool: {tool_id}"}
            safety = await asyncio.to_thread(self.strobe_calibration_manager.is_strobe_safe)
            if not safety["safe"]:
                return {"status": "error", "message": safety["reason"]}
            if await asyncio.to_thread(self.pitrac_manager.is_running):
                return {
                    "status": "error",
                    "message": "Cannot run testing tools while PiTrac is running. Stop PiTrac first.",
                }

            self.testing_manager.last_results.pop(tool_id, None)
            task = asyncio.create_task(self._run_tool_async(tool_id))
            self.background_tasks.add(task)
            task.add_done_callback(self.background_tasks.discard)

            return {"status": "started", "message": f"Tool {tool_id} started", "tool_id": tool_id}

        @self.app.post("/api/testing/stop/{tool_id}")
        async def stop_testing_tool(tool_id: str) -> Dict[str, Any]:
            """Stop a running testing tool"""
            return await self.testing_manager.stop_tool(tool_id)

        @self.app.get("/api/testing/status")
        async def get_testing_status() -> Dict[str, Any]:
            """Get running testing tools and the last result of each tool"""
            return {
                "running": self.testing_manager.get_running_tools(),
                "elapsed": {t: int(time.time() - s) for t, s in self.testing_manager.started_at.items()},
                "results": self.testing_manager.last_results,
            }

        @self.app.post("/api/testing/upload-image")
        async def upload_test_image(request: Request):
            """Upload a test image for pipeline testing (stream-capped, validated, server-side filename)."""
            try:
                # Limit the entire multipart stream BEFORE Starlette spools any parts.
                # MultiPartException also makes the parser close partially written files.
                limit = MAX_TEST_IMAGE_BYTES + 65536
                async def bounded_body():
                    total = 0
                    async for chunk in request.stream():
                        total += len(chunk)
                        if total > limit:
                            raise MultiPartException("request too large")
                        yield chunk
                parser = MultiPartParser(request.headers, bounded_body(), max_files=1, max_fields=0)
                try:
                    form = await parser.parse()
                except MultiPartException as exc:
                    return JSONResponse(status_code=413 if exc.message == "request too large" else 400,
                                        content={"status": "error", "message": exc.message})
                try:
                    file = form.get("file")
                    if not getattr(file, "content_type", "") or not file.content_type.startswith("image/"):
                        return JSONResponse(status_code=400, content={"status": "error", "message": "File must be an image"})
                    buf = await file.read(MAX_TEST_IMAGE_BYTES + 1)
                finally:
                    await form.close()
                if len(buf) > MAX_TEST_IMAGE_BYTES:
                    return JSONResponse(status_code=413, content={"status": "error", "message": "Image exceeds upload limit"})
                if not buf:
                    return JSONResponse(status_code=400, content={"status": "error", "message": "Empty image upload"})

                payload = bytes(buf)
                try:
                    ext = await asyncio.to_thread(_validate_and_identify_image, payload)
                except Exception as exc:
                    return JSONResponse(
                        status_code=400,
                        content={"status": "error", "message": f"Invalid image content: {exc}"},
                    )

                # Always generate a server-side filename (eliminates path traversal via file.filename)
                test_images_dir = Path.home() / "LM_Shares/TestImages"
                test_images_dir.mkdir(parents=True, exist_ok=True)
                filename = f"test_{datetime.now().strftime('%Y%m%d_%H%M%S')}_{secrets.token_hex(6)}{ext}"
                file_path = (test_images_dir / filename).resolve()
                if not file_path.is_relative_to(test_images_dir.resolve()):
                    return JSONResponse(status_code=400, content={"status": "error", "message": "Invalid destination path"})

                def _write_atomic() -> None:
                    fd, tmp_name = tempfile.mkstemp(prefix=".upload_", suffix=ext, dir=str(test_images_dir))
                    tmp_p = Path(tmp_name)
                    try:
                        with os.fdopen(fd, "wb") as f:
                            f.write(payload)
                            f.flush()
                            os.fsync(f.fileno())
                        os.replace(tmp_p, file_path)
                    except BaseException:
                        tmp_p.unlink(missing_ok=True)
                        raise

                await asyncio.to_thread(_write_atomic)
                logger.info(f"Test image uploaded: {file_path}")

                return {
                    "status": "success",
                    "message": "Image uploaded successfully",
                    "filename": filename,
                    "path": str(file_path),
                }

            except Exception as e:
                logger.error(f"Error uploading test image: {e}")
                return JSONResponse(status_code=500, content={"status": "error", "message": str(e)})

        # Strobe safety check — used by frontend to gate strobe-triggering actions
        @self.app.get("/api/strobe-safety")
        async def strobe_safety() -> Dict[str, Any]:
            """Check if strobing is safe (V3 boards need DAC calibration first)"""
            return await asyncio.to_thread(self.strobe_calibration_manager.is_strobe_safe)

        # Strobe calibration endpoints
        @self.app.get("/api/strobe-calibration/status")
        async def strobe_calibration_status() -> Dict[str, Any]:
            """Get current strobe calibration status"""
            return self.strobe_calibration_manager.get_status()

        @self.app.get("/api/strobe-calibration/settings")
        async def strobe_calibration_settings() -> Dict[str, Any]:
            """Get saved strobe calibration settings"""
            return await self.strobe_calibration_manager.get_saved_settings()

        @self.app.post("/api/strobe-calibration/start")
        async def start_strobe_calibration(request: Request):
            """Start strobe calibration as a background task"""
            if self.v2_board_manager is not None:
                return JSONResponse(
                    status_code=400,
                    content={
                        "status": "error",
                        "error": "BOARD_V4_UNSUPPORTED",
                        "message": "Board v4 (PiTrac V2) forbids legacy SPI1 strobe calibration; use /api/v2/board/strobe-cal instead",
                    },
                )
            body = await request.json()
            led_type = body.get("led_type", "v3")
            target_current = body.get("target_current")
            overwrite = body.get("overwrite", False)

            task = asyncio.create_task(
                self.strobe_calibration_manager.start_calibration(
                    led_type=led_type,
                    target_current=target_current,
                    overwrite=overwrite,
                )
            )
            self.background_tasks.add(task)
            task.add_done_callback(self.background_tasks.discard)

            return {"status": "started"}

        @self.app.post("/api/strobe-calibration/cancel")
        async def cancel_strobe_calibration() -> Dict[str, Any]:
            """Cancel a running strobe calibration"""
            self.strobe_calibration_manager.cancel()
            return {"status": "ok"}

        @self.app.get("/api/strobe-calibration/diagnostics")
        async def strobe_calibration_diagnostics():
            """Read strobe hardware diagnostics"""
            if self.hardware_profile.is_board_v4:
                return JSONResponse(
                    status_code=400,
                    content={"status": "error", "error": "BOARD_V4_UNSUPPORTED", "message": "Legacy V3 strobe diagnostics disabled on Board v4"},
                )
            return await self.strobe_calibration_manager.read_diagnostics()

        @self.app.post("/api/strobe-calibration/set-dac")
        async def strobe_set_dac(request: Request):
            """Manually set the DAC value"""
            if self.hardware_profile.is_board_v4:
                return JSONResponse(
                    status_code=400,
                    content={"status": "error", "error": "BOARD_V4_UNSUPPORTED", "message": "Legacy V3 DAC control disabled on Board v4"},
                )
            body = await request.json()
            value = body.get("value")
            if value is None or not isinstance(value, int) or isinstance(value, bool):
                return {"status": "error", "message": "Integer 'value' is required"}
            return await self.strobe_calibration_manager.set_dac_manual(value)

        @self.app.get("/api/strobe-calibration/dac-start")
        async def strobe_dac_start():
            """Get the safe DAC starting value"""
            if self.hardware_profile.is_board_v4:
                return JSONResponse(
                    status_code=400,
                    content={"status": "error", "error": "BOARD_V4_UNSUPPORTED", "message": "Legacy V3 DAC start disabled on Board v4"},
                )
            return await self.strobe_calibration_manager.get_dac_start()

        @self.app.get("/api/cameras/detect")
        async def detect_cameras() -> Dict[str, Any]:
            """Auto-detect connected cameras"""
            logger.info("Camera auto-detection initiated")
            try:
                detector = CameraDetector()
                logger.info(f"Using detection tool: {detector.camera_cmd}, Pi model: {detector.pi_model}")

                result = detector.detect()

                if result.get("success"):
                    camera_count = len(result.get("cameras", []))
                    logger.info(f"Camera detection successful: {camera_count} camera(s) found")
                    if camera_count > 0:
                        for cam in result["cameras"]:
                            logger.info(
                                f"  - Camera {cam['index']}: {cam['model']} ({cam['sensor']}) on {cam['port']}, Type: {cam['pitrac_type']}"
                            )

                    config = result.get("configuration", {})
                    logger.info(
                        f"Recommended configuration - Slot1: Type {config.get('slot1', {}).get('type', 'N/A')}, Slot2: Type {config.get('slot2', {}).get('type', 'N/A')}"
                    )
                else:
                    logger.warning(
                        f"Camera detection completed with no cameras found: {result.get('message', 'Unknown error')}"
                    )
                    if result.get("warnings"):
                        for warning in result["warnings"]:
                            logger.warning(f"  Warning: {warning}")

                return result
            except Exception as e:
                logger.error(f"Camera detection failed with exception: {e}", exc_info=True)
                return {
                    "success": False,
                    "message": f"Detection failed: {str(e)}",
                    "cameras": [],
                    "configuration": {
                        "slot1": {"type": 4, "lens": 1},
                        "slot2": {"type": 4, "lens": 1},
                    },
                }

        # Shot history API
        @self.app.get("/api/sessions")
        async def list_sessions(limit: int = 50, offset: int = 0) -> Dict[str, Any]:
            rows = await asyncio.to_thread(self.session_repo.list, limit + 1, offset)
            return {"sessions": rows[:limit], "has_more": len(rows) > limit}

        @self.app.get("/api/sessions/{session_id}/shots")
        async def list_shots_for_session(session_id: int) -> list:
            session = await asyncio.to_thread(self.session_repo.get, session_id)
            if session is None:
                raise HTTPException(status_code=404, detail="Session not found")
            return await asyncio.to_thread(self.shot_repo.list_for_session, session_id)

        @self.app.get("/api/shots/{shot_id}")
        async def get_shot(shot_id: int) -> Dict[str, Any]:
            shot = await asyncio.to_thread(self.shot_repo.get, shot_id)
            if shot is None:
                raise HTTPException(status_code=404, detail="Shot not found")
            return shot

        @self.app.delete("/api/sessions/{session_id}")
        async def delete_session(session_id: int) -> Dict[str, Any]:
            session = await asyncio.to_thread(self.session_repo.get, session_id)
            if session is None:
                raise HTTPException(status_code=404, detail="Session not found")
            shot_ids = await asyncio.to_thread(self.shot_repo.shot_ids_for_session, session_id)
            await asyncio.to_thread(self.session_repo.delete, session_id)
            for shot_id in shot_ids:
                await asyncio.to_thread(self.retention.remove_shot_dir, shot_id)
            return {"status": "deleted", "session_id": session_id}

        @self.app.get("/api/storage/usage")
        async def storage_usage() -> Dict[str, Any]:
            shots_dir = IMAGES_DIR / "shots"
            used_bytes = await asyncio.to_thread(_dir_bytes, shots_dir)
            return {"used_mb": used_bytes // (1024 * 1024), "cap_mb": self.image_cap_mb}

        @self.app.get("/api/cameras/types")
        async def get_camera_types() -> Dict[str, Any]:
            """Get available camera types and their descriptions"""
            detector = CameraDetector()
            return {
                "camera_types": detector.get_camera_types(),
                "lens_types": detector.get_lens_types(),
            }

        @self.app.get("/update", response_class=HTMLResponse)
        async def update_page(request: Request) -> Response:
            return self.templates.TemplateResponse(request, "update.html")

        @self.app.get("/api/update/branches")
        async def get_branches() -> Dict[str, Any]:
            return await self.update_manager.get_branches()

        @self.app.get("/api/update/check")
        async def check_for_updates(branch: Optional[str] = None) -> Dict[str, Any]:
            return await self.update_manager.check_for_updates(branch=branch)

        @self.app.post("/api/update/start")
        async def start_update(request: Request) -> Dict[str, Any]:
            content_type = request.headers.get("content-type", "")
            body = await request.json() if "application/json" in content_type else {}
            force = bool(body.get("force", False))
            branch = body.get("branch")
            if branch is not None:
                branch = str(branch)
            result = await self.update_manager.start_update(force=force, branch=branch)

            task = self.update_manager.get_update_task()
            if task:
                self.background_tasks.add(task)
                task.add_done_callback(self.background_tasks.discard)

            return result

        @self.app.post("/api/update/cancel")
        async def cancel_update() -> Dict[str, Any]:
            return await self.update_manager.cancel_update()

        @self.app.get("/api/update/status")
        async def update_status() -> Dict[str, Any]:
            return self.update_manager.get_status()

        @self.app.get("/history", response_class=HTMLResponse)
        async def history_page(request: Request) -> Response:
            """Serve shot history page"""
            return self.templates.TemplateResponse(request, "history.html")

        @self.app.get("/logs", response_class=HTMLResponse)
        async def logs_page(request: Request) -> Response:
            """Serve logs viewer page"""
            return self.templates.TemplateResponse(request, "logs.html")

        @self.app.websocket("/ws/logs")
        async def websocket_logs(websocket: WebSocket) -> None:
            """WebSocket endpoint for streaming logs"""
            await websocket.accept()

            try:
                data = await websocket.receive_json()
                service = data.get("service", "pitrac")

                await self._stream_service_logs(websocket, service)

            except WebSocketDisconnect:
                logger.debug("Logs WebSocket client disconnected")
            except Exception as e:
                logger.error(f"Error in logs WebSocket: {e}")
                try:
                    await websocket.close()
                except Exception:
                    pass

        @self.app.get("/api/logs/services")
        async def get_log_services() -> Dict[str, List[Dict[str, Any]]]:
            """Get list of available services and their status"""
            services = []

            pitrac_status = await asyncio.to_thread(self.pitrac_manager.get_status)
            services.append(
                {
                    "id": "pitrac",
                    "name": "Launch monitor",
                    "status": "running" if pitrac_status["is_running"] else "stopped",
                    "pid": pitrac_status.get("pid"),
                }
            )

            services.append(
                {
                    "id": "pitrac-web",
                    "name": "PiTrac Web Server",
                    "status": "running",
                    "pid": os.getpid(),
                }
            )

            return {"services": services}

        @self.app.get("/api/logs/history")
        async def logs_history(
            service: str = "pitrac",
            file: Optional[str] = None,
            before: Optional[int] = None,
            lines: int = 200,
        ) -> Dict[str, Any]:
            """Scrollback for the per-run logs: page backwards across run files via a cursor."""
            lines = max(1, min(lines, 1000))

            # journald scrollback is out of scope; only the file-backed pitrac log pages.
            if service != "pitrac":
                return {"lines": [], "next": None}

            log_dir = self.pitrac_manager.log_dir
            run_logs = await asyncio.to_thread(list_run_logs, log_dir)  # oldest → newest
            if not run_logs:
                return {"lines": [], "next": None}

            by_name = {p.name: p for p in run_logs}
            if file is not None:
                path = by_name.get(file)
                if path is None:  # unknown name → don't serve (also blocks traversal)
                    return {"lines": [], "next": None}
            else:
                path = run_logs[-1]

            def _prev_cursor() -> Optional[Dict[str, Any]]:
                idx = run_logs.index(path)
                if idx == 0:
                    return None  # reached the very beginning
                prev = run_logs[idx - 1]
                return {"file": prev.name, "offset": prev.stat().st_size}

            if before is None:
                result_lines, offset = await asyncio.to_thread(tail_lines, path, lines)
                next_cursor = {"file": path.name, "offset": offset} if offset > 0 else _prev_cursor()
                return {"lines": result_lines, "next": next_cursor}

            # Stale cursor: the truncate backstop shrank the file under us; tell the client
            # to re-anchor from the tail rather than serving lines past the new end.
            size = await asyncio.to_thread(lambda: path.stat().st_size)
            if before > size:
                return {"lines": [], "next": {"file": path.name, "offset": size}, "reset": True}

            result_lines, new_offset = await asyncio.to_thread(read_chunk_before, path, before, lines)
            next_cursor = {"file": path.name, "offset": new_offset} if new_offset > 0 else _prev_cursor()
            return {"lines": result_lines, "next": next_cursor}

        # ---------------------------------------------------------------- Pico

        def _reject_pico_on_v4() -> Optional[JSONResponse]:
            if self.hardware_profile.is_board_v4:
                return JSONResponse(
                    status_code=400,
                    content={
                        "ok": False,
                        "error": "BOARD_V4_UNSUPPORTED",
                        "message": "Legacy Pico endpoints are disabled on Board v4 (RP2354B); use /board-v4.",
                    },
                )
            return None

        @self.app.get("/pico", response_class=HTMLResponse)
        async def pico_page(request: Request) -> Response:
            return self.templates.TemplateResponse(request, "pico.html")

        @self.app.get("/api/pico/status")
        async def get_pico_status() -> Response:
            if rej := _reject_pico_on_v4():
                return rej
            data = await self.pico_manager.status()
            if not data.get("present", False):
                return JSONResponse(status_code=503, content=data)
            return JSONResponse(data)

        @self.app.post("/api/pico/selftest")
        async def run_pico_selftest() -> Response:
            if rej := _reject_pico_on_v4():
                return rej
            data = await self.pico_manager.selftest()
            if not data.get("ok", False):
                return JSONResponse(status_code=503, content=data)
            return JSONResponse(data)

        @self.app.post("/api/pico/config")
        async def set_pico_config(request: Request) -> Response:
            if rej := _reject_pico_on_v4():
                return rej
            body = await request.json()
            applied: Dict[str, Any] = {}
            errors: Dict[str, str] = {}
            if "threshold" in body:
                try:
                    applied["threshold"] = await self.pico_manager.set_threshold(
                        int(body["threshold"])
                    )
                except (TypeError, ValueError) as exc:
                    errors["threshold"] = str(exc)
            if "putt_threshold" in body:
                try:
                    applied["putt_threshold"] = await self.pico_manager.set_putt_threshold(
                        int(body["putt_threshold"])
                    )
                except (TypeError, ValueError) as exc:
                    errors["putt_threshold"] = str(exc)
            if "armed" in body:
                applied["armed"] = await self.pico_manager.set_armed(
                    bool(body["armed"])
                )
            if "min_inter_shot_ms" in body:
                try:
                    applied["min_inter_shot_ms"] = await self.pico_manager.set_min_inter_shot(
                        int(body["min_inter_shot_ms"])
                    )
                except (TypeError, ValueError) as exc:
                    errors["min_inter_shot_ms"] = str(exc)
            if "cam_xtr_setup_us" in body:
                try:
                    applied["cam_xtr_setup_us"] = await self.pico_manager.set_cam_xtr_setup(
                        int(body["cam_xtr_setup_us"])
                    )
                except (TypeError, ValueError) as exc:
                    errors["cam_xtr_setup_us"] = str(exc)
            if "pulse_width_us" in body:
                try:
                    applied["pulse_width_us"] = await self.pico_manager.set_pulse_width_us(
                        int(body["pulse_width_us"])
                    )
                except (TypeError, ValueError) as exc:
                    errors["pulse_width_us"] = str(exc)
            if "pulse_intervals" in body:
                try:
                    applied["pulse_intervals"] = await self.pico_manager.set_pulse_intervals(
                        body["pulse_intervals"]
                    )
                except (TypeError, ValueError) as exc:
                    errors["pulse_intervals"] = str(exc)
            if errors:
                return JSONResponse(
                    status_code=400, content={"ok": False, "errors": errors, "applied": applied}
                )
            return JSONResponse({"ok": True, "applied": applied})

        @self.app.get("/api/pico/rms-stream")
        async def pico_rms_stream(hz: int = 20) -> Response:
            if rej := _reject_pico_on_v4():
                return rej
            stream = await self.pico_manager.start_rms_stream(hz)

            async def event_source():
                try:
                    async for evt in stream:
                        yield f"data: {json.dumps(evt)}\n\n".encode("utf-8")
                except asyncio.CancelledError:
                    raise
                finally:
                    await self.pico_manager.stop_rms_stream()
                    try:
                        await stream.aclose()
                    except Exception:
                        pass

            return StreamingResponse(
                event_source(),
                media_type="text/event-stream",
                headers={"Cache-Control": "no-cache", "X-Accel-Buffering": "no"},
            )

        @self.app.post("/api/pico/flash")
        async def pico_flash(uf2: UploadFile = File(...)) -> Response:
            if rej := _reject_pico_on_v4():
                return rej
            if not (uf2.filename or "").lower().endswith(".uf2"):
                return JSONResponse(
                    status_code=400,
                    content={"ok": False, "error": "upload must be a .uf2 file"},
                )

            tmp_dir = Path("/tmp")
            tmp_path = tmp_dir / f"pico_upload_{int(asyncio.get_event_loop().time() * 1000)}.uf2"

            # Stream to disk in chunks with a hard cap so a runaway upload can't
            # exhaust memory or fill /tmp; validate the UF2 magic before flashing.
            size = 0
            head = b""
            try:
                with tmp_path.open("wb") as fh:
                    while True:
                        chunk = await uf2.read(UPLOAD_CHUNK_BYTES)
                        if not chunk:
                            break
                        size += len(chunk)
                        if size > MAX_UF2_BYTES:
                            raise ValueError("upload exceeds firmware size limit")
                        if len(head) < 4:
                            head += chunk[: 4 - len(head)]
                        fh.write(chunk)
                if size < UF2_MIN_BYTES or head[:4] != UF2_MAGIC:
                    raise ValueError("file is not a valid UF2 image")
            except ValueError as exc:
                tmp_path.unlink(missing_ok=True)
                return JSONResponse(status_code=400, content={"ok": False, "error": str(exc)})
            except Exception as exc:
                tmp_path.unlink(missing_ok=True)
                logger.error("Pico upload failed: %s", exc)
                return JSONResponse(status_code=500, content={"ok": False, "error": str(exc)})

            try:
                self.config_manager.set_config("gs_config.pico.last_uf2_path", str(tmp_path))
            except Exception:
                logger.debug("Could not persist last_uf2_path", exc_info=True)

            queue: asyncio.Queue = asyncio.Queue()

            def on_progress(line: str) -> None:
                queue.put_nowait(line)

            async def run_flash() -> None:
                try:
                    result = await self.pico_manager.flash(str(tmp_path), on_progress=on_progress)
                    queue.put_nowait("DONE: ok" if result.get("ok") else "ERROR: picotool exit non-zero")
                except Exception as exc:
                    queue.put_nowait(f"ERROR: {exc}")
                finally:
                    tmp_path.unlink(missing_ok=True)
                    queue.put_nowait(None)

            task = asyncio.create_task(run_flash())
            self.background_tasks.add(task)
            task.add_done_callback(self.background_tasks.discard)

            async def progress_stream():
                while True:
                    item = await queue.get()
                    if item is None:
                        break
                    yield (item + "\n").encode("utf-8")

            return StreamingResponse(progress_stream(), media_type="text/plain")

        @self.app.post("/api/pico/flash-bundled")
        async def pico_flash_bundled(target: Optional[str] = None) -> Response:
            if rej := _reject_pico_on_v4():
                return rej
            fw_dir = (
                self.config_manager.get_config("gs_config.pico.bundled_fw_dir")
                or "/usr/share/pitrac/pico-firmware"
            )
            target_override = target or self.config_manager.get_config(
                "gs_config.pico.target_board"
            ) or None

            queue: asyncio.Queue = asyncio.Queue()

            def on_progress(line: str) -> None:
                queue.put_nowait(line)

            async def run() -> None:
                try:
                    result = await self.pico_manager.flash_bundled(
                        fw_dir, target=target_override, on_progress=on_progress
                    )
                    queue.put_nowait(
                        "DONE: ok" if result.get("ok") else "ERROR: flash_bundled exit non-zero"
                    )
                except Exception as exc:
                    queue.put_nowait(f"ERROR: {exc}")
                finally:
                    queue.put_nowait(None)

            asyncio.create_task(run())

            async def progress_stream():
                while True:
                    item = await queue.get()
                    if item is None:
                        break
                    yield (item + "\n").encode("utf-8")

            return StreamingResponse(progress_stream(), media_type="text/plain")

    async def _stream_service_logs(self, websocket: WebSocket, service: str) -> None:
        """Stream logs for a specific service via WebSocket"""
        try:
            if service == "pitrac":
                await self._stream_file_logs(websocket)
            elif service == "pitrac-web":
                await self._stream_systemd_logs(websocket, "pitrac-web")
            else:
                await websocket.send_json({"error": f"Unknown service: {service}"})

        except Exception as e:
            logger.error(f"Error streaming logs for {service}: {e}")
            try:
                await websocket.send_json({"error": f"Failed to stream logs: {str(e)}"})
            except Exception:
                pass

    async def _stream_systemd_logs(self, websocket: WebSocket, unit: str) -> None:
        """Stream systemd journal logs for a unit"""
        try:
            recent_proc = await asyncio.create_subprocess_exec(
                "journalctl",
                "-u",
                unit,
                "-n",
                "100",
                "--no-pager",
                "--output=json",
                stdout=subprocess.PIPE,
                stderr=subprocess.DEVNULL,
            )

            if recent_proc.stdout:
                async for line in recent_proc.stdout:
                    try:
                        log_entry = json.loads(line.decode("utf-8", errors="replace"))
                        await websocket.send_json(
                            {
                                "timestamp": log_entry.get("__REALTIME_TIMESTAMP", ""),
                                "message": log_entry.get("MESSAGE", ""),
                                "level": log_entry.get("PRIORITY", "6"),
                                "service": unit,
                                "historical": True,
                            }
                        )
                    except json.JSONDecodeError:
                        continue
                    except WebSocketDisconnect:
                        return

            await recent_proc.wait()

            follow_proc = await asyncio.create_subprocess_exec(
                "journalctl",
                "-u",
                unit,
                "-f",
                "--output=json",
                stdout=subprocess.PIPE,
                stderr=subprocess.DEVNULL,
            )

            if follow_proc.stdout:
                async for line in follow_proc.stdout:
                    try:
                        log_entry = json.loads(line.decode("utf-8", errors="replace"))
                        await websocket.send_json(
                            {
                                "timestamp": log_entry.get("__REALTIME_TIMESTAMP", ""),
                                "message": log_entry.get("MESSAGE", ""),
                                "level": log_entry.get("PRIORITY", "6"),
                                "service": unit,
                                "historical": False,
                            }
                        )
                    except json.JSONDecodeError:
                        continue
                    except WebSocketDisconnect:
                        follow_proc.terminate()
                        return

        except Exception as e:
            logger.error(f"Error streaming systemd logs: {e}")

    async def _stream_file_logs(self, websocket: WebSocket) -> None:
        """Stream the active per-run log: anchor + historical tail, then follow new lines.

        Tracks the latest run file rather than a fixed path — a pitrac restart rolls a new
        per-run log, so when latest_run_log changes mid-view we re-anchor on the new file.
        """
        log_dir = self.pitrac_manager.log_dir
        try:
            current = await asyncio.to_thread(latest_run_log, log_dir)
            if current is None:
                current = self.pitrac_manager.log_file
            if not current.exists():
                await websocket.send_json({"message": f"Log file not found: {current}", "level": "warning"})
                return

            # Outer loop: each pass anchors on `current`, then follows it until the
            # latest run file changes (restart) — then breaks out to re-resolve.
            poll = 0.5
            while True:
                lines, offset = await asyncio.to_thread(tail_lines, current, 100)
                await websocket.send_json({"type": "anchor", "file": current.name, "offset": offset})
                for line in lines:
                    await websocket.send_json({"message": line, "historical": True})

                follower = follow(current, poll_interval=poll)
                switched = False
                while not switched:
                    try:
                        # Bound the wait so an idle old file still lets us notice a restart.
                        line = await asyncio.wait_for(follower.__anext__(), timeout=poll + 0.25)
                        await websocket.send_json({"message": line, "historical": False})
                    except asyncio.TimeoutError:
                        pass
                    latest = await asyncio.to_thread(latest_run_log, log_dir)
                    if latest is not None and latest != current:
                        current = latest
                        switched = True
                await follower.aclose()

        except WebSocketDisconnect:
            return
        except Exception as e:
            logger.error(f"Error streaming file logs: {e}")

    async def _maintenance_loop(self) -> None:
        while not self.shutdown_flag:
            await asyncio.sleep(300)
            # Each backstop runs independently; one failing must not skip the others.
            try:
                await asyncio.to_thread(self.retention.prune)
            except Exception:
                logger.exception("retention prune failed; will retry next cycle")
            try:
                await asyncio.to_thread(
                    prune_run_logs, self.pitrac_manager.log_dir, self.pitrac_manager.log_dir_cap_bytes
                )
            except Exception:
                logger.exception("run-log dir prune failed; will retry next cycle")
            try:
                await asyncio.to_thread(
                    truncate_if_over, self.pitrac_manager.log_file, self.pitrac_manager.run_log_cap_bytes
                )
            except Exception:
                logger.exception("run-log truncate failed; will retry next cycle")

    async def startup_event(self) -> None:
        logger.info("Starting PiTrac Web Server...")
        loop = asyncio.get_event_loop()
        self.calibration_manager.loop = loop
        await self.calibration_manager._replay_pending_updates()

        # Convert any crashed in-flight DISPATCHING rows to UNKNOWN and stranded pre-crash
        # PENDING rows to WITHHELD so stale shots never sit stuck or auto-fire after restart.
        recovered = self.sim_delivery_ledger.recover_stranded_on_startup()
        if recovered["dispatching_to_unknown"] or recovered["pending_to_withheld"]:
            logger.warning(
                "Recovered stranded simulator delivery rows on startup: "
                f"DISPATCHING->UNKNOWN={recovered['dispatching_to_unknown']}, "
                f"PENDING->WITHHELD={recovered['pending_to_withheld']}"
            )

        # V3 boards: write calibrated DAC value to hardware before any strobe fires.
        # Board v4 skips legacy SPI1/GPIO10 completely.
        if not self.hardware_profile.is_board_v4:
            if not self.strobe_calibration_manager.apply_dac_setting():
                logger.warning(
                    "V3 DAC not initialized — strobe calibration required before PiTrac can run"
                )

        task = asyncio.create_task(self._maintenance_loop())
        self.background_tasks.add(task)
        task.add_done_callback(self.background_tasks.discard)

        if self.v2_board_manager is not None:
            pw_task = asyncio.create_task(self._power_watchdog_loop())
            self.background_tasks.add(pw_task)
            pw_task.add_done_callback(self.background_tasks.discard)

        task = asyncio.create_task(self._detect_cameras_if_unset())
        self.background_tasks.add(task)
        task.add_done_callback(self.background_tasks.discard)

        await self.sim_manager.start()

        logger.info("PiTrac Web Server ready — receiving results via HTTP POST")

    async def _detect_cameras_if_unset(self) -> None:
        if not self.db.created or self.config_manager.found_legacy_json:
            return
        try:
            result = await asyncio.to_thread(lambda: CameraDetector().detect())
        except Exception:
            logger.exception("Camera detection failed; using default camera settings")
            return
        cameras = result.get("cameras", [])
        if not cameras:
            logger.info("No cameras detected; using default camera settings")
            return
        for slot in range(1, min(len(cameras), 2) + 1):
            detected = result["configuration"][f"slot{slot}"]
            for field in ("type", "lens"):
                key, value = f"cameras.slot{slot}.{field}", str(detected[field])
                valid, _ = self.config_manager.validate_config(key, value)
                if valid:
                    self.config_manager.set_config(key, value)
                else:
                    logger.warning(f"Detected {key} = {value} is not a supported option; keeping the default")
        logger.info(f"Saved detected settings for {len(cameras)} camera(s)")

    def _camera_busy(self, camera: str, own_feed: Optional[str] = None) -> Optional[str]:
        if reason := self.calibration_manager.busy_reason(camera):
            return reason
        feed = self._active_cameras.get(0 if camera == "camera1" else 1)
        if feed and feed != own_feed:
            return f"{camera.replace('camera', 'Camera ')} is in use by the {feed}. Close it first."
        return None

    def _testing_tool_refusal(self) -> Optional[Dict[str, Any]]:
        running = self.testing_manager.get_running_tools()
        if not running:
            return None
        name = self.testing_manager.tools[running[0]]["name"]
        return {"status": "error", "message": f"{name} is running. Stop it before starting PiTrac."}

    async def _run_tool_async(self, tool_id: str) -> None:
        """Helper method to run a testing tool asynchronously"""
        try:
            result = await self.testing_manager.run_tool(tool_id)
            logger.info(f"Testing tool {tool_id} completed with status: {result.get('status')}")
        except Exception as e:
            logger.error(f"Error running testing tool {tool_id}: {e}")
            result = {"status": "error", "message": str(e)}
        self.testing_manager.last_results[tool_id] = result

    def _persist_shot(self, shot_id, shot_data, images):
        session_id = self.session_repo.ensure_open(shot_data.timestamp, self.session_timeout_minutes)
        self.shot_repo.add(shot_id, session_id, shot_data, images)

    async def _store_sim_result(
        self,
        sim_id: str,
        shot_id: int,
        data: Dict[str, Any],
        event_key: Optional[str] = None,
    ) -> None:
        try:
            stored = await asyncio.to_thread(
                self.shot_repo.add_sim_result,
                shot_id,
                sim_id,
                data,
                datetime.now().isoformat(),
                event_key=event_key,
            )
            if not stored:
                logger.warning(
                    f"Simulator {sim_id} result for shot {shot_id} (event={event_key}) did not match a surviving eligible shot, dropped"
                )
        except sqlite3.IntegrityError:
            logger.warning(f"Simulator result for shot {shot_id} has no saved shot to attach to, dropped")

    def _run_in_background(self, coro) -> None:
        task = asyncio.create_task(coro)
        self.background_tasks.add(task)
        task.add_done_callback(self.background_tasks.discard)

    def _shot_result_reply(self) -> Dict[str, Any]:
        reply: Dict[str, Any] = {"status": "ok", "armed": self.sim_manager.armed}
        if self.sim_manager.club:
            reply["club"] = self.sim_manager.club
        return reply

    @staticmethod
    def _detect_active_ssh_sessions() -> bool:
        """Detect active inbound SSH sessions (TCP port 22 ESTABLISHED) via /proc/net/tcp{,6}."""
        for proc_path in ("/proc/net/tcp", "/proc/net/tcp6"):
            try:
                with open(proc_path, "r", encoding="utf-8") as fh:
                    next(fh, None)  # header
                    for line in fh:
                        parts = line.split()
                        if len(parts) < 4:
                            continue
                        local_addr, state = parts[1], parts[3]
                        if state != "01":  # TCP_ESTABLISHED
                            continue
                        if ":" in local_addr and local_addr.rsplit(":", 1)[1].upper() == "0016":
                            return True
            except OSError:
                continue
        return False

    def _get_power_policy_config(self) -> Dict[str, Any]:
        raw = self.config_manager.get_config("gs_config.board_v4.power") or {}
        if not isinstance(raw, dict):
            raw = {}
        try:
            auto_sec = int(raw.get("auto_shutdown_sec", 3600))
        except (TypeError, ValueError):
            auto_sec = 3600
        if auto_sec != 0:
            auto_sec = max(300, min(86400, auto_sec))
        debug_stay_on = bool(raw.get("debug_stay_on", True))
        pause_on_ssh = bool(raw.get("pause_on_ssh", True))
        env_disabled = os.environ.get("PITRAC_DISABLE_AUTO_SHUTDOWN", "").strip().lower() in ("1", "true", "yes")
        return {
            "auto_shutdown_sec": auto_sec,
            "debug_stay_on": debug_stay_on,
            "pause_on_ssh": pause_on_ssh,
            "env_override_disabled": env_disabled,
        }

    def _record_power_activity(self, event: str, detail: str = "") -> None:
        self._last_power_activity_mono = float(self._power_clock_fn())
        self._last_power_activity_iso = datetime.now().isoformat()
        self._last_power_event = event
        self._last_power_event_detail = detail
        self._auto_shutdown_triggered = False
        self._auto_shutdown_uncertain = False
        self._auto_shutdown_last_error = None
        self._auto_shutdown_retry_after_mono = 0.0

    def _build_power_policy_snapshot(self) -> Dict[str, Any]:
        cfg = self._get_power_policy_config()
        now_mono = float(self._power_clock_fn())
        idle_sec = max(0.0, now_mono - self._last_power_activity_mono)
        try:
            ssh_active = bool(self._ssh_active_fn())
        except Exception:
            ssh_active = False

        pause_reason: Optional[str] = None
        if cfg["auto_shutdown_sec"] <= 0:
            pause_reason = "disabled"
        elif cfg["env_override_disabled"]:
            pause_reason = "env_override"
        elif cfg["debug_stay_on"]:
            pause_reason = "debug_stay_on"
        elif cfg["pause_on_ssh"] and ssh_active:
            pause_reason = "ssh_active"

        countdown_active = pause_reason is None
        remaining_sec: Optional[int] = None
        if cfg["auto_shutdown_sec"] > 0:
            remaining_sec = max(0, int(round(cfg["auto_shutdown_sec"] - idle_sec)))

        return {
            "auto_shutdown_sec": cfg["auto_shutdown_sec"],
            "debug_stay_on": cfg["debug_stay_on"],
            "pause_on_ssh": cfg["pause_on_ssh"],
            "env_override_disabled": cfg["env_override_disabled"],
            "ssh_active": ssh_active,
            "countdown_active": countdown_active,
            "pause_reason": pause_reason,
            "idle_sec": int(idle_sec),
            "remaining_sec": remaining_sec,
            "last_activity_iso": self._last_power_activity_iso,
            "last_event": self._last_power_event,
            "last_event_detail": self._last_power_event_detail,
            "sleep_state": self._sleep_state,
            "wake_needs_live_rearm": self._wake_needs_live_rearm,
            "auto_shutdown_triggered": self._auto_shutdown_triggered,
            "auto_shutdown_uncertain": self._auto_shutdown_uncertain,
            "auto_shutdown_last_error": self._auto_shutdown_last_error,
        }

    async def evaluate_power_watchdog_once(self) -> Dict[str, Any]:
        """Evaluate 1-hr idle auto-shutoff policy once; triggers orderly boardd poweroff only when due."""
        snap = self._build_power_policy_snapshot()
        now_mono = float(self._power_clock_fn())
        if (
            self.v2_board_manager is None
            or self._auto_shutdown_triggered
            or self._auto_shutdown_uncertain
            or now_mono < self._auto_shutdown_retry_after_mono
            or not snap["countdown_active"]
            or snap["auto_shutdown_sec"] <= 0
            or snap["idle_sec"] < snap["auto_shutdown_sec"]
        ):
            return {"triggered": False, "snapshot": snap}

        self._auto_shutdown_last_error = None
        logger.warning(
            "Board v4 idle auto-shutoff due (idle=%ds >= %ds); requesting orderly poweroff via pitrac-boardd",
            snap["idle_sec"],
            snap["auto_shutdown_sec"],
        )
        try:
            res = await asyncio.to_thread(
                self.v2_board_manager.request_idle_poweroff,
                confirm_poweroff=True,
            )
        except Exception as exc:
            self._auto_shutdown_triggered = False
            self._auto_shutdown_retry_after_mono = now_mono + 60.0
            self._auto_shutdown_last_error = str(exc)
            logger.exception("Idle auto-shutoff RPC raised exception")
            return {"triggered": False, "error": str(exc), "snapshot": self._build_power_policy_snapshot()}

        res_data = res.get("data") if isinstance(res, dict) and isinstance(res.get("data"), dict) else {}
        pw_status = str(res_data.get("poweroff_status") or ("requested" if res_data.get("poweroff_requested") else "failed"))
        if isinstance(res, dict) and res.get("ok") and pw_status == "uncertain":
            # The command may still complete. Don't issue another until new activity resets the timer.
            self._auto_shutdown_uncertain = True
            self._auto_shutdown_last_error = res_data.get("detail") or "Poweroff outcome unknown"
            logger.warning("Idle auto-shutoff uncertain: %s", self._auto_shutdown_last_error)
            return {"triggered": False, "result": res, "snapshot": self._build_power_policy_snapshot()}
        if not isinstance(res, dict) or not res.get("ok") or pw_status != "requested" or res_data.get("poweroff_requested") is not True:
            self._auto_shutdown_triggered = False
            self._auto_shutdown_retry_after_mono = now_mono + 60.0
            self._auto_shutdown_last_error = (
                res.get("message") or res.get("error") if isinstance(res, dict) else "poweroff RPC failed"
            )
            logger.error("Idle auto-shutoff refused/failed by pitrac-boardd: %s", self._auto_shutdown_last_error)
            return {"triggered": False, "result": res, "snapshot": self._build_power_policy_snapshot()}

        self._auto_shutdown_triggered = True
        return {"triggered": True, "result": res, "snapshot": self._build_power_policy_snapshot()}

    async def _power_watchdog_loop(self) -> None:
        while not self.shutdown_flag:
            await asyncio.sleep(15)
            try:
                await self.evaluate_power_watchdog_once()
            except Exception:
                logger.exception("Power watchdog evaluation failed; will retry next cycle")

    async def shutdown_event(self) -> None:
        logger.info("Shutting down PiTrac Web Server...")

        self.shutdown_flag = True

        if self.v2_camera_manager is not None:
            try:
                await asyncio.to_thread(
                    self.v2_camera_manager.stop_guided_cal_session,
                    reason="SERVER_SHUTDOWN",
                )
            except Exception as exc:
                logger.warning(f"Error stopping guided calibration session on shutdown: {exc}")

        await self.sim_manager.stop()

        loop = asyncio.get_event_loop()
        current_tasks = {t for t in self.background_tasks if t.get_loop() is loop}
        for task in current_tasks:
            if not task.done():
                task.cancel()

        if current_tasks:
            await asyncio.gather(*current_tasks, return_exceptions=True)

        for ws in self.connection_manager.connections:
            try:
                await ws.close()
            except Exception:
                pass


server = PiTracServer()
app = server.app
