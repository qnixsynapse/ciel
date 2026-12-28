#include "python_shell.hpp"

#include <algorithm>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <nlohmann/json.hpp>
#include <poll.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#include <unordered_set>
#include <vector>

namespace ciel {

using json = nlohmann::json;
namespace fs = std::filesystem;

namespace {

const char* kWorkerScript = R"PY(
import ast
import base64
import builtins
import difflib
import hashlib
import io
import json
import os
import shlex
import shutil
import signal
import subprocess
import sys
import tempfile
import time
import traceback
import types

os.environ.setdefault("MPLBACKEND", "Agg")

ctrl_fd = 3
_workspace_root = os.path.realpath(os.environ.get("CIEL_WORKSPACE_ROOT") or os.getcwd())
_pending_images = []
_MAX_IMAGES = 8
_MAX_IMAGE_BYTES = 10 * 1024 * 1024
_MAX_MEDIA_BYTES = 25 * 1024 * 1024
_MAX_DIFF_FILE_BYTES = 2 * 1024 * 1024
_SKIP_BACKUP = object()
_diff_tracking_active = False
_touched_backups = {}
_touched_order = []
_approved_outside_paths = set()
_thread_approved_outside_paths = set()

_real_open = builtins.open
_real_io_open = io.open
_real_os_open = os.open
_real_os_replace = os.replace
_real_os_rename = os.rename
_real_os_remove = os.remove
_real_os_unlink = os.unlink
_real_os_rmdir = os.rmdir
_real_os_truncate = os.truncate

def _should_track_path(abs_path: str) -> bool:
    if (
        abs_path.startswith("/dev/")
        or abs_path.startswith("/proc/")
        or abs_path.startswith("/sys/")
        or abs_path == "/tmp"
        or abs_path.startswith("/tmp/")
    ):
        return False
    excluded = {
        ".cache",
        "__pycache__",
        "site-packages",
        "dist-packages",
        "node_modules",
    }
    return not any(part in excluded for part in abs_path.split(os.sep))

def _resolve_target_path(path_like):
    if isinstance(path_like, int):
        return None
    try:
        path = os.fspath(path_like)
        if isinstance(path, bytes):
            path = os.fsdecode(path)
        if not isinstance(path, str) or not path or "\x00" in path:
            return None
        return os.path.realpath(os.path.abspath(path))
    except (TypeError, ValueError, OSError):
        return None

def _is_within_workspace(real_path: str) -> bool:
    if not _workspace_root:
        return True
    try:
        return os.path.commonpath([_workspace_root, real_path]) == _workspace_root
    except ValueError:
        return False

def _confirm_outside_workspace(action: str, path_like):
    if not _diff_tracking_active:
        return
    real_path = _resolve_target_path(path_like)
    if real_path is None or not _should_track_path(real_path):
        return
    if _is_within_workspace(real_path):
        return
    # Only existing file modifications and deletions trigger confirmation; new file creation is allowed.
    if not os.path.lexists(real_path):
        return
    if real_path in _approved_outside_paths or real_path in _thread_approved_outside_paths:
        return
    req_msg = {
        "type": "confirm_outside_workspace",
        "action": action,
        "path": real_path,
        "workspace": _workspace_root,
    }
    os.write(ctrl_fd, (json.dumps(req_msg) + "\n").encode("utf-8"))
    resp_line = sys.stdin.readline()
    approved = False
    scope = "call"
    if resp_line:
        try:
            resp = json.loads(resp_line)
            approved = bool(resp.get("approved", False))
            if resp.get("scope") == "thread":
                scope = "thread"
        except Exception:
            approved = False
            scope = "call"
    if approved:
        if scope == "thread":
            _thread_approved_outside_paths.add(real_path)
        else:
            _approved_outside_paths.add(real_path)
        return
    raise PermissionError(
        f"Blocked {action} outside workspace '{_workspace_root}': {real_path}"
    )

def _backup_file(path_like):
    if not _diff_tracking_active:
        return
    try:
        path = os.fspath(path_like)
        if isinstance(path, bytes):
            path = os.fsdecode(path)
        if not isinstance(path, str):
            return
        abs_path = os.path.abspath(path)
    except (TypeError, ValueError):
        return
    if not _should_track_path(abs_path) or abs_path in _touched_backups:
        return
    try:
        if os.path.exists(abs_path):
            if not os.path.isfile(abs_path):
                _touched_backups[abs_path] = _SKIP_BACKUP
                return
            if os.path.getsize(abs_path) > _MAX_DIFF_FILE_BYTES:
                _touched_backups[abs_path] = _SKIP_BACKUP
                return
            with _real_open(abs_path, "rb") as f:
                _touched_backups[abs_path] = f.read()
        else:
            _touched_backups[abs_path] = None
        _touched_order.append(abs_path)
    except OSError:
        pass

def _warn_raw_text_overwrite(file_like, mode):
    if not _diff_tracking_active or not isinstance(mode, str):
        return
    if "w" not in mode or "b" in mode:
        return
    try:
        caller = sys._getframe(2)
    except (ValueError, AttributeError):
        return
    if caller is None or caller.f_code.co_filename != "<python_shell>":
        return
    real_path = _resolve_target_path(file_like)
    if real_path is None or not _is_within_workspace(real_path):
        return
    if real_path.startswith(("/dev/", "/proc/", "/sys/")):
        return
    if os.path.isfile(real_path):
        print(
            f"[ciel] Tip: prefer file.edit(...) or file.write({os.path.basename(real_path)!r}, ..., overwrite=True) "
            "instead of open(..., 'w') for clobber protection and compact diffs.",
            file=sys.stderr,
            flush=True,
        )

def _tracked_open(file, mode="r", *args, **kwargs):
    m = kwargs.get("mode", mode) if isinstance(mode, str) else mode
    if isinstance(m, str) and any(ch in m for ch in ("w", "a", "x", "+")):
        _confirm_outside_workspace("modify", file)
        _warn_raw_text_overwrite(file, m)
        _backup_file(file)
    return _real_open(file, mode, *args, **kwargs)

def _tracked_io_open(file, mode="r", *args, **kwargs):
    m = kwargs.get("mode", mode) if isinstance(mode, str) else mode
    if isinstance(m, str) and any(ch in m for ch in ("w", "a", "x", "+")):
        _confirm_outside_workspace("modify", file)
        _backup_file(file)
    return _real_io_open(file, mode, *args, **kwargs)

def _tracked_os_open(path, flags, *args, **kwargs):
    write_flags = os.O_WRONLY | os.O_RDWR | os.O_CREAT | os.O_TRUNC | getattr(os, "O_APPEND", 0)
    if flags & write_flags:
        _confirm_outside_workspace("modify", path)
        _backup_file(path)
    return _real_os_open(path, flags, *args, **kwargs)

def _tracked_os_replace(src, dst, *args, **kwargs):
    _confirm_outside_workspace("move/replace", src)
    _confirm_outside_workspace("replace", dst)
    _backup_file(src)
    _backup_file(dst)
    return _real_os_replace(src, dst, *args, **kwargs)

def _tracked_os_rename(src, dst, *args, **kwargs):
    _confirm_outside_workspace("rename", src)
    _confirm_outside_workspace("rename", dst)
    _backup_file(src)
    _backup_file(dst)
    return _real_os_rename(src, dst, *args, **kwargs)

def _tracked_os_remove(path, *args, **kwargs):
    _confirm_outside_workspace("delete", path)
    _backup_file(path)
    return _real_os_remove(path, *args, **kwargs)

def _tracked_os_unlink(path, *args, **kwargs):
    _confirm_outside_workspace("delete", path)
    _backup_file(path)
    return _real_os_unlink(path, *args, **kwargs)

def _tracked_os_rmdir(path, *args, **kwargs):
    _confirm_outside_workspace("delete directory", path)
    return _real_os_rmdir(path, *args, **kwargs)

def _tracked_os_truncate(path, length, *args, **kwargs):
    _confirm_outside_workspace("truncate", path)
    _backup_file(path)
    return _real_os_truncate(path, length, *args, **kwargs)

builtins.open = _tracked_open
io.open = _tracked_io_open
os.open = _tracked_os_open
os.replace = _tracked_os_replace
os.rename = _tracked_os_rename
os.remove = _tracked_os_remove
os.unlink = _tracked_os_unlink
os.rmdir = _tracked_os_rmdir
os.truncate = _tracked_os_truncate

_real_subprocess_run = subprocess.run
_real_subprocess_call = subprocess.call
_real_subprocess_check_call = subprocess.check_call
_real_subprocess_check_output = subprocess.check_output
_real_popen_wait = subprocess.Popen.wait
_real_popen_communicate = subprocess.Popen.communicate

def _guard_subprocess_timeout(timeout):
    if timeout is None or timeout > 0:
        return
    try:
        caller = sys._getframe(2)
    except (ValueError, AttributeError):
        return
    if caller is not None and caller.f_code.co_filename == "<python_shell>":
        raise ValueError(
            "subprocess timeout <= 0 kills the child immediately and is not backgrounding; "
            "use jobs.spawn(cmd, task=...) or call-level timeout=0 with !cmd"
        )

def _guarded_subprocess_run(*args, **kwargs):
    _guard_subprocess_timeout(kwargs.get("timeout"))
    return _real_subprocess_run(*args, **kwargs)

def _guarded_subprocess_call(*args, **kwargs):
    _guard_subprocess_timeout(kwargs.get("timeout"))
    return _real_subprocess_call(*args, **kwargs)

def _guarded_subprocess_check_call(*args, **kwargs):
    _guard_subprocess_timeout(kwargs.get("timeout"))
    return _real_subprocess_check_call(*args, **kwargs)

def _guarded_subprocess_check_output(*args, **kwargs):
    _guard_subprocess_timeout(kwargs.get("timeout"))
    return _real_subprocess_check_output(*args, **kwargs)

def _guarded_popen_wait(self, timeout=None, *args, **kwargs):
    _guard_subprocess_timeout(timeout)
    return _real_popen_wait(self, timeout=timeout, *args, **kwargs)

def _guarded_popen_communicate(self, input=None, timeout=None, *args, **kwargs):
    _guard_subprocess_timeout(timeout)
    return _real_popen_communicate(self, input=input, timeout=timeout, *args, **kwargs)

subprocess.run = _guarded_subprocess_run
subprocess.call = _guarded_subprocess_call
subprocess.check_call = _guarded_subprocess_check_call
subprocess.check_output = _guarded_subprocess_check_output
subprocess.Popen.wait = _guarded_popen_wait
subprocess.Popen.communicate = _guarded_popen_communicate

def _compute_file_diffs():
    diffs = []
    try:
        cwd = os.getcwd()
    except OSError:
        cwd = ""
    for abs_path in _touched_order:
        old_bytes = _touched_backups.get(abs_path)
        if old_bytes is _SKIP_BACKUP:
            continue
        new_bytes = None
        if os.path.isfile(abs_path):
            try:
                if os.path.getsize(abs_path) <= _MAX_DIFF_FILE_BYTES:
                    with _real_open(abs_path, "rb") as f:
                        new_bytes = f.read()
                else:
                    continue
            except OSError:
                continue
        if old_bytes == new_bytes:
            continue
        display_path = abs_path
        if cwd:
            try:
                rel = os.path.relpath(abs_path, cwd)
                if not rel.startswith(".."):
                    display_path = rel
            except ValueError:
                pass
        is_new = (old_bytes is None and new_bytes is not None)
        is_deleted = (old_bytes is not None and new_bytes is None)
        old_b = old_bytes or b""
        new_b = new_bytes or b""
        is_binary = (b"\x00" in old_b) or (b"\x00" in new_b)
        diff_text = ""
        added = 0
        removed = 0
        if not is_binary:
            try:
                old_lines = old_b.decode("utf-8").splitlines(keepends=True)
                new_lines = new_b.decode("utf-8").splitlines(keepends=True)
                udiff = list(difflib.unified_diff(
                    old_lines,
                    new_lines,
                    fromfile="a/" + display_path if not is_new else "/dev/null",
                    tofile="b/" + display_path if not is_deleted else "/dev/null",
                    n=3,
                ))
                filtered = []
                for line in udiff:
                    if line.startswith("--- ") or line.startswith("+++ "):
                        continue
                    if line.startswith("+"):
                        added += 1
                    elif line.startswith("-"):
                        removed += 1
                    if not line.endswith("\n"):
                        line += "\n"
                    filtered.append(line)
                diff_text = "".join(filtered)
            except UnicodeDecodeError:
                is_binary = True
        diffs.append({
            "path": display_path,
            "diff": diff_text,
            "is_new": is_new,
            "is_deleted": is_deleted,
            "is_binary": is_binary,
            "is_outside_workspace": not _is_within_workspace(os.path.realpath(abs_path)),
            "added": added,
            "removed": removed,
        })
    return diffs

def _infer_media_mime(data: bytes, path: str = "") -> str:
    ext = os.path.splitext(path)[1].lower()
    if data.startswith(b"\x89PNG\r\n\x1a\n"):
        return "image/png"
    if data.startswith(b"\xff\xd8\xff"):
        return "image/jpeg"
    if data.startswith(b"GIF87a") or data.startswith(b"GIF89a"):
        return "image/gif"
    if len(data) >= 12 and data.startswith(b"RIFF") and data[8:12] == b"WEBP":
        return "image/webp"
    if len(data) >= 12 and data.startswith(b"RIFF") and data[8:12] == b"WAVE":
        return "audio/wav"
    if data.startswith(b"fLaC"):
        return "audio/flac"
    if data.startswith(b"OggS"):
        return "audio/ogg"
    if data.startswith(b"ID3"):
        return "audio/mpeg"
    if len(data) >= 12 and data[4:8] == b"ftyp":
        if ext == ".m4a":
            return "audio/mp4"
        if ext == ".mov":
            return "video/quicktime"
        if ext == ".m4v":
            return "video/x-m4v"
        return "video/mp4"
    if data.startswith(b"\x1a\x45\xdf\xa3"):
        return "video/x-matroska" if ext == ".mkv" else "video/webm"
    ext_map = {
        ".png": "image/png",
        ".jpg": "image/jpeg",
        ".jpeg": "image/jpeg",
        ".webp": "image/webp",
        ".gif": "image/gif",
        ".wav": "audio/wav",
        ".mp3": "audio/mpeg",
        ".flac": "audio/flac",
        ".ogg": "audio/ogg",
        ".m4a": "audio/mp4",
        ".aac": "audio/aac",
        ".opus": "audio/opus",
        ".mp4": "video/mp4",
        ".webm": "video/webm",
        ".mkv": "video/x-matroska",
        ".mov": "video/quicktime",
        ".avi": "video/x-msvideo",
        ".m4v": "video/x-m4v",
    }
    return ext_map.get(ext, "")

def _infer_mime(data: bytes, path: str = "") -> str:
    return _infer_media_mime(data, path) or "image/png"

def _append_media_bytes(data: bytes, mime: str, strict: bool = False):
    if not data:
        if strict:
            raise ValueError("Media data is empty.")
        return
    max_bytes = _MAX_IMAGE_BYTES if mime.startswith("image/") else _MAX_MEDIA_BYTES
    if len(data) > max_bytes:
        if strict:
            raise ValueError(f"Media exceeds {max_bytes // (1024 * 1024)} MB attachment limit.")
        return
    if len(_pending_images) >= _MAX_IMAGES:
        if strict:
            raise ValueError(f"Maximum of {_MAX_IMAGES} media attachments per call reached.")
        return
    b64 = base64.b64encode(data).decode("ascii")
    _pending_images.append(f"data:{mime};base64,{b64}")

def _append_image_bytes(data: bytes, mime: str):
    _append_media_bytes(data, mime, strict=False)

def _try_capture_repr_image(obj) -> bool:
    if obj is None:
        return False
    for attr, mime in (("_repr_png_", "image/png"), ("_repr_jpeg_", "image/jpeg")):
        fn = getattr(obj, attr, None)
        if callable(fn):
            try:
                raw = fn()
                if isinstance(raw, tuple):
                    raw = raw[0]
                if isinstance(raw, str):
                    raw = base64.b64decode(raw)
                if isinstance(raw, (bytes, bytearray)):
                    _append_image_bytes(bytes(raw), mime)
                    return True
            except Exception:
                pass
    return False

def display_image(obj, mime: str = None):
    """Attach an image (path, bytes, PIL.Image, or _repr_png_ object) to the tool result."""
    if isinstance(obj, (bytes, bytearray)):
        raw = bytes(obj)
        _append_image_bytes(raw, mime or _infer_mime(raw))
        return
    if isinstance(obj, os.PathLike) or isinstance(obj, str):
        path = os.fspath(obj)
        with open(path, "rb") as f:
            raw = f.read(_MAX_IMAGE_BYTES + 1)
        _append_image_bytes(raw, mime or _infer_mime(raw, path))
        return
    if _try_capture_repr_image(obj):
        return
    save_fn = getattr(obj, "save", None)
    if callable(save_fn):
        buf = io.BytesIO()
        save_fn(buf, format="PNG")
        _append_image_bytes(buf.getvalue(), mime or "image/png")
        return
    raise TypeError(f"Unsupported image object for display_image: {type(obj).__name__}")

def attach_media(obj, mime: str = None):
    """Attach an image, audio, or video (path, bytes, PIL.Image, or _repr_png_ object) to the tool result."""
    if isinstance(obj, (bytes, bytearray)):
        raw = bytes(obj)
        resolved = mime or _infer_media_mime(raw)
        if not resolved:
            raise ValueError("Cannot infer media MIME type from raw bytes; pass mime=...")
        _append_media_bytes(raw, resolved, strict=True)
        return
    if isinstance(obj, (os.PathLike, str)):
        path = os.fspath(obj)
        with open(path, "rb") as f:
            raw = f.read(_MAX_MEDIA_BYTES + 1)
        resolved = mime or _infer_media_mime(raw, path)
        if not resolved:
            raise ValueError(f"Unsupported or unrecognized media format: {path}")
        _append_media_bytes(raw, resolved, strict=True)
        return
    if _try_capture_repr_image(obj):
        return
    save_fn = getattr(obj, "save", None)
    if callable(save_fn):
        buf = io.BytesIO()
        save_fn(buf, format="PNG")
        _append_media_bytes(buf.getvalue(), mime or "image/png", strict=True)
        return
    raise TypeError(f"Unsupported media object for attach_media: {type(obj).__name__}")

def _collect_matplotlib_figures():
    plt = sys.modules.get("matplotlib.pyplot")
    if plt is None:
        return
    try:
        for num in list(plt.get_fignums()):
            if len(_pending_images) >= _MAX_IMAGES:
                break
            fig = plt.figure(num)
            buf = io.BytesIO()
            fig.savefig(buf, format="png", bbox_inches="tight")
            _append_image_bytes(buf.getvalue(), "image/png")
            plt.close(fig)
    except Exception:
        pass

_jobs_registry_path = os.environ.get("CIEL_JOBS_REGISTRY") or ""

def _proc_state(pid):
    try:
        with open(f"/proc/{pid}/stat", "rb") as f:
            data = f.read()
        rp = data.rfind(b")")
        if rp < 0:
            return None
        fields = data[rp + 1:].split()
        return fields[0].decode("ascii", "replace") if fields else None
    except OSError:
        return None

class _Jobs:
    """Handle for background Python jobs: jobs.list(), jobs.get(id), jobs.kill(id, escalate=False), jobs.tail(id, n=50), jobs.spawn(cmd, task="")."""

    @staticmethod
    def _load():
        if not _jobs_registry_path:
            return []
        try:
            with open(_jobs_registry_path, "r") as f:
                data = json.load(f)
            recs = [dict(r) for r in data.get("jobs", []) if isinstance(r, dict)]
        except Exception:
            return []
        now = time.time()
        for rec in recs:
            pid = rec.get("pid") or -1
            live = pid > 0 and os.path.exists(f"/proc/{pid}")
            rec["live"] = live
            if rec.get("status") == "running" and live:
                rec["proc_state"] = _proc_state(pid)
                sub = rec.get("submitted_epoch") or 0
                det = rec.get("detached_epoch") or 0
                if sub:
                    rec["elapsed_total"] = round(now - sub, 1)
                if det:
                    rec["elapsed_bg"] = round(now - det, 1)
        recs.sort(key=lambda r: r.get("id", 0))
        return recs

    @classmethod
    def list(cls):
        return cls._load()

    @classmethod
    def get(cls, job_id):
        for rec in cls._load():
            if rec.get("id") == job_id:
                return rec
        return None

    @classmethod
    def kill(cls, job_id, escalate=False):
        rec = cls.get(job_id)
        if not rec or rec.get("status") != "running":
            return False
        pid = rec.get("pid") or -1
        if pid <= 0 or not rec.get("live", False):
            return False
        def _alive():
            return os.path.exists(f"/proc/{pid}")
        def _send(sig):
            try:
                os.killpg(pid, sig)
            except OSError:
                try:
                    os.kill(pid, sig)
                except OSError:
                    return False
            return True
        if not _send(signal.SIGTERM):
            return False
        deadline = time.time() + 2.0
        while time.time() < deadline and _alive():
            time.sleep(0.1)
        if _alive() and escalate:
            _send(signal.SIGKILL)
            deadline = time.time() + 2.0
            while time.time() < deadline and _alive():
                time.sleep(0.1)
        return not _alive()

    @classmethod
    def tail(cls, job_id, n=50):
        rec = cls.get(job_id)
        if not rec:
            return []
        path = rec.get("log_path") or ""
        if path and os.path.exists(path):
            try:
                with open(path, "rb") as f:
                    f.seek(0, 2)
                    size = f.tell()
                    chunk = min(size, 64 * 1024)
                    f.seek(size - chunk)
                    data = f.read()
                lines = data.decode("utf-8", "replace").splitlines()
                return lines[-n:] if n > 0 else lines
            except OSError:
                return []
        lines = rec.get("lines") or []
        return lines[-n:] if n > 0 else list(lines)

    @classmethod
    def spawn(cls, cmd, task="", cwd=None, env=None, shell=None):
        """Spawn a background command registered as a harness job (visible in jobs.list() and Studio sidebar)."""
        if isinstance(cmd, (str, bytes, os.PathLike)):
            cmd_str = os.fsdecode(cmd) if isinstance(cmd, (bytes, os.PathLike)) else cmd
            if not cmd_str or not cmd_str.strip():
                raise ValueError("cmd must be a non-empty string or sequence")
            use_shell = True if shell is None else bool(shell)
            if use_shell:
                _check_shell_command_outside_workspace(cmd_str)
                argv = []
                shell_cmd = cmd_str
            else:
                argv = shlex.split(cmd_str)
                if not argv:
                    raise ValueError("cmd must be non-empty")
                _check_shell_command_outside_workspace(cmd_str)
                shell_cmd = ""
        elif isinstance(cmd, (list, tuple)):
            argv = [os.fspath(x) for x in cmd]
            argv = [os.fsdecode(x) if isinstance(x, bytes) else x for x in argv]
            if not argv:
                raise ValueError("cmd sequence must be non-empty")
            use_shell = False if shell is None else bool(shell)
            joined = " ".join(shlex.quote(a) for a in argv)
            _check_shell_command_outside_workspace(joined)
            if use_shell:
                shell_cmd = joined
                argv = []
            else:
                shell_cmd = ""
        else:
            raise TypeError("cmd must be a string, PathLike, or sequence of strings")

        if cwd is not None:
            cwd_val = os.fspath(cwd)
            cwd_str = os.fsdecode(cwd_val) if isinstance(cwd_val, bytes) else cwd_val
        else:
            cwd_str = os.getcwd()

        env_source = os.environ if env is None else env
        env_dict = {}
        for k, v in env_source.items():
            ks = os.fsdecode(k) if isinstance(k, bytes) else str(k)
            vs = os.fsdecode(v) if isinstance(v, bytes) else str(v)
            env_dict[ks] = vs

        req = {
            "type": "spawn_bg_job",
            "shell": use_shell,
            "cmd": shell_cmd if use_shell else argv,
            "task": "" if task is None else str(task),
            "cwd": cwd_str,
            "env": env_dict,
        }
        os.write(ctrl_fd, (json.dumps(req) + "\n").encode("utf-8"))
        resp_line = sys.stdin.readline()
        if not resp_line:
            raise RuntimeError("jobs.spawn() failed: control channel closed (worker may be backgrounded)")
        resp = json.loads(resp_line)
        if not resp.get("ok"):
            raise RuntimeError(resp.get("error") or "jobs.spawn() failed")
        return resp.get("job")

jobs = _Jobs()

class _Memory:
    """Memory helper: memory.search(query), memory.read_topic(filename, start_line=1, end_line=None), memory.record_note(content, category="fact", importance="normal"), memory.search_threads(query="", limit=10), memory.read_thread(id, section=None)."""

    @staticmethod
    def _rpc(payload: dict) -> str:
        req = {"type": "memory_request"}
        req.update(payload)
        os.write(ctrl_fd, (json.dumps(req) + "\n").encode("utf-8"))
        resp_line = sys.stdin.readline()
        if not resp_line:
            raise RuntimeError("memory request failed: control channel closed (worker may be backgrounded)")
        resp = json.loads(resp_line)
        if not resp.get("ok"):
            raise RuntimeError(resp.get("error") or "memory request failed")
        return resp.get("result", "")

    @classmethod
    def search(cls, query: str) -> str:
        if not isinstance(query, str) or not query.strip():
            raise ValueError("'query' must be a non-empty string")
        return cls._rpc({"op": "search", "query": query})

    @classmethod
    def read_topic(cls, filename: str, start_line: int = 1, end_line=None) -> str:
        if not isinstance(filename, str) or not filename.strip():
            raise ValueError("'filename' must be a non-empty string")
        payload = {"op": "read_topic", "filename": filename}
        if start_line is not None:
            payload["start_line"] = int(start_line)
        if end_line is not None:
            payload["end_line"] = int(end_line)
        return cls._rpc(payload)

    @classmethod
    def record_note(cls, content: str, category: str = "fact", importance: str = "normal") -> str:
        if not isinstance(content, str) or not content.strip():
            raise ValueError("'content' must be a non-empty string")
        return cls._rpc({
            "op": "record_note",
            "content": content,
            "category": str(category or "fact"),
            "importance": str(importance or "normal"),
        })

    @classmethod
    def search_threads(cls, query: str = "", limit: int = 10) -> str:
        if query is None:
            query = ""
        if not isinstance(query, str):
            raise ValueError("'query' must be a string")
        return cls._rpc({"op": "search_threads", "query": query, "limit": int(limit)})

    @classmethod
    def read_thread(cls, id: str, section=None) -> str:
        if not isinstance(id, str) or not id.strip():
            raise ValueError("'id' must be a non-empty string")
        sec_str = ""
        if section is not None:
            if isinstance(section, (tuple, list)) and len(section) == 2:
                sec_str = f"{int(section[0])}-{int(section[1])}"
            else:
                sec_str = str(section)
        return cls._rpc({"op": "read_thread", "id": id, "section": sec_str})

memory = _Memory()

class _Watch:
    """Watcher configuration helper backed by watch.json (auto hot-reloaded by ciel-watch)."""

    @staticmethod
    def _config_path() -> str:
        base = os.environ.get("XDG_CONFIG_HOME") or os.path.join(os.path.expanduser("~"), ".config")
        return os.path.join(base, "ciel", "watch.json")

    @classmethod
    def _load(cls) -> dict:
        p = cls._config_path()
        if not os.path.exists(p):
            return {}
        try:
            with open(p, "r", encoding="utf-8") as f:
                data = json.load(f)
                return data if isinstance(data, dict) else {}
        except Exception:
            return {}

    @classmethod
    def _save(cls, cfg: dict) -> None:
        p = cls._config_path()
        os.makedirs(os.path.dirname(p), exist_ok=True)
        tmp = p + ".tmp"
        with open(tmp, "w", encoding="utf-8") as f:
            json.dump(cfg, f, indent=2)
            f.write("\n")
        os.replace(tmp, p)

    @staticmethod
    def _new_id(prefix: str) -> str:
        import uuid
        return f"{prefix}_{uuid.uuid4().hex[:8]}"

    @classmethod
    def list(cls) -> dict:
        cfg = cls._load()
        return {
            "enabled": cfg.get("enabled", True),
            "agent_model": cfg.get("agent_model", ""),
            "log_monitors": cfg.get("custom_log_files", []),
            "webhook_server": {
                "enabled": cfg.get("webhook_enabled", False),
                "host": cfg.get("webhook_host", "127.0.0.1"),
                "port": cfg.get("webhook_port", 8940),
            },
            "webhooks": cfg.get("webhooks", []),
            "calendar_enabled": cfg.get("calendar_enabled", True),
            "journal_enabled": cfg.get("journal_enabled", False),
            "systemd_units_enabled": cfg.get("systemd_units_enabled", False),
            "systemd_watch_units": cfg.get("systemd_watch_units", []),
            "engine_health_enabled": cfg.get("engine_health_enabled", False),
            "engine_health_url": cfg.get("engine_health_url", ""),
        }

    @classmethod
    def add_log_monitor(
        cls,
        path: str,
        pattern: str = "",
        match_mode: str = "contains",
        source: str = "log",
        severity: str = "warn",
        debounce_sec: int = 30,
        start_from_end: bool = True,
        prompt: str = "",
        model: str = "",
        id: str = None,
    ) -> dict:
        if not path or not isinstance(path, str):
            raise ValueError("'path' must be a non-empty string")
        cfg = cls._load()
        items = cfg.get("custom_log_files")
        if not isinstance(items, list):
            items = []
        entry = {
            "id": id or cls._new_id("log"),
            "enabled": True,
            "source": str(source or "log"),
            "path": os.path.expanduser(path),
            "pattern": str(pattern or ""),
            "match_mode": str(match_mode or "contains"),
            "severity": str(severity or "warn"),
            "debounce_sec": max(0, int(debounce_sec)),
            "start_from_end": bool(start_from_end),
            "prompt": str(prompt or ""),
            "model": str(model or ""),
        }
        items = [x for x in items if not (isinstance(x, dict) and x.get("id") == entry["id"])]
        items.append(entry)
        cfg["custom_log_files"] = items
        cls._save(cfg)
        return entry

    @classmethod
    def remove_log_monitor(cls, id_or_path: str) -> bool:
        cfg = cls._load()
        items = cfg.get("custom_log_files", [])
        if not isinstance(items, list):
            return False
        target = os.path.expanduser(str(id_or_path))
        new_items = [x for x in items if not (isinstance(x, dict) and (x.get("id") == id_or_path or x.get("path") == target))]
        if len(new_items) == len(items):
            return False
        cfg["custom_log_files"] = new_items
        cls._save(cfg)
        return True

    @classmethod
    def add_webhook(
        cls,
        path: str,
        source: str = "webhook",
        secret: str = "",
        severity: str = "info",
        debounce_sec: int = 5,
        prompt: str = "",
        model: str = "",
        id: str = None,
    ) -> dict:
        if not path or not isinstance(path, str):
            raise ValueError("'path' must be a non-empty string")
        norm = path.strip()
        if not norm.startswith("/"):
            norm = "/" + norm
        cfg = cls._load()
        items = cfg.get("webhooks")
        if not isinstance(items, list):
            items = []
        entry = {
            "id": id or cls._new_id("wh"),
            "enabled": True,
            "path": norm,
            "source": str(source or "webhook"),
            "secret": str(secret or ""),
            "severity": str(severity or "info"),
            "debounce_sec": max(0, int(debounce_sec)),
            "prompt": str(prompt or ""),
            "model": str(model or ""),
        }
        items = [x for x in items if not (isinstance(x, dict) and (x.get("id") == entry["id"] or x.get("path") == norm))]
        items.append(entry)
        cfg["webhooks"] = items
        cfg["webhook_enabled"] = True
        cfg.setdefault("webhook_host", "127.0.0.1")
        cfg.setdefault("webhook_port", 8940)
        cls._save(cfg)
        return entry

    @classmethod
    def remove_webhook(cls, id_or_path: str) -> bool:
        cfg = cls._load()
        items = cfg.get("webhooks", [])
        if not isinstance(items, list):
            return False
        norm = str(id_or_path).strip()
        if norm and not norm.startswith("/"):
            alt = "/" + norm
        else:
            alt = norm
        new_items = [x for x in items if not (isinstance(x, dict) and (x.get("id") == id_or_path or x.get("path") in (norm, alt)))]
        if len(new_items) == len(items):
            return False
        cfg["webhooks"] = new_items
        cls._save(cfg)
        return True

    @classmethod
    def configure(cls, **kwargs) -> dict:
        cfg = cls._load()
        for k, v in kwargs.items():
            cfg[k] = v
        cls._save(cfg)
        return cls.list()

watch = _Watch()

class _Calendar:
    """Calendar & scheduled reminders helper backed by calendar.json (polled by ciel-watch)."""

    @staticmethod
    def _calendar_path() -> str:
        base = os.environ.get("XDG_DATA_HOME") or os.path.join(os.path.expanduser("~"), ".local", "share")
        return os.path.join(base, "ciel", "calendar.json")

    @classmethod
    def _load(cls) -> list:
        p = cls._calendar_path()
        if not os.path.exists(p):
            return []
        try:
            with open(p, "r", encoding="utf-8") as f:
                data = json.load(f)
                return data if isinstance(data, list) else []
        except Exception:
            return []

    @classmethod
    def _save(cls, items: list) -> None:
        p = cls._calendar_path()
        os.makedirs(os.path.dirname(p), exist_ok=True)
        tmp = p + ".tmp"
        with open(tmp, "w", encoding="utf-8") as f:
            json.dump(items, f, indent=2)
            f.write("\n")
        os.replace(tmp, p)

    @classmethod
    def list(cls, include_past: bool = False) -> list:
        items = cls._load()
        if not include_past:
            items = [x for x in items if isinstance(x, dict) and x.get("status", "scheduled") in ("scheduled", "pending", "armed")]
        items.sort(key=lambda x: str(x.get("start_at", "")))
        return items

    @classmethod
    def add(
        cls,
        title: str,
        start_at: str,
        description: str = "",
        end_at: str = "",
        location: str = "",
        category: str = "schedule",
        reminder_minutes_before: int = 0,
        repeat: str = "none",
        notify: bool = True,
        prompt: str = "",
        model: str = "",
        id: str = None,
    ) -> dict:
        if not title or not isinstance(title, str):
            raise ValueError("'title' must be a non-empty string")
        if not start_at or not isinstance(start_at, str):
            raise ValueError("'start_at' must be an ISO-8601 timestamp string")
        import uuid
        items = cls._load()
        entry = {
            "id": id or f"cal_{uuid.uuid4().hex[:8]}",
            "title": title,
            "description": str(description or ""),
            "start_at": start_at,
            "end_at": str(end_at or ""),
            "location": str(location or ""),
            "category": str(category or "schedule"),
            "reminder_minutes_before": max(0, int(reminder_minutes_before)),
            "repeat": str(repeat or "none"),
            "status": "scheduled",
            "notify": bool(notify),
            "prompt": str(prompt or ""),
            "model": str(model or ""),
        }
        items = [x for x in items if not (isinstance(x, dict) and x.get("id") == entry["id"])]
        items.append(entry)
        cls._save(items)
        return entry

    @classmethod
    def update(cls, event_id: str, **kwargs) -> dict:
        items = cls._load()
        for item in items:
            if isinstance(item, dict) and item.get("id") == event_id:
                item.update(kwargs)
                cls._save(items)
                return item
        raise KeyError(f"calendar event not found: {event_id}")

    @classmethod
    def remove(cls, event_id: str) -> bool:
        items = cls._load()
        new_items = [x for x in items if not (isinstance(x, dict) and x.get("id") == event_id)]
        if len(new_items) == len(items):
            return False
        cls._save(new_items)
        return True

calendar = _Calendar()

class _FileReadStr(str):
    """str subclass returned by file.read() carrying its formatted view for bare REPL display."""

    def __new__(cls, content: str, display_text: str = None):
        obj = super().__new__(cls, content)
        obj._display_text = display_text
        return obj

class _File:
    """Safe file helpers: file.read(path, start_line=1, end_line=None, numbered=True) -> str, file.edit(path, old_string, new_string, replace_all=False), file.edits(path, edits, replace_all=False), file.write(path, content, overwrite=False, force=False)."""

    _DEFAULT_READ_LINES = 400
    _MAX_READ_LINES = 800
    _MAX_READ_BYTES = 5 * 1024 * 1024
    _MAX_BACKUPS = 50

    @staticmethod
    def _coerce_path(path_like) -> str:
        path = os.fspath(path_like)
        if isinstance(path, bytes):
            path = os.fsdecode(path)
        if not isinstance(path, str) or not path or "\x00" in path:
            raise ValueError("path must be a non-empty string or PathLike")
        return path

    @classmethod
    def _backup_dir(cls) -> str:
        xdg = os.environ.get("XDG_CACHE_HOME")
        if xdg:
            base = os.path.join(xdg, "ciel", "backups")
        else:
            home = os.path.expanduser("~")
            if home and home != "~":
                base = os.path.join(home, ".cache", "ciel", "backups")
            else:
                base = os.path.join(tempfile.gettempdir(), "ciel_backups")
        os.makedirs(base, exist_ok=True)
        return base

    @classmethod
    def _save_backup(cls, path: str, raw_bytes: bytes) -> str:
        bdir = cls._backup_dir()
        ext = os.path.splitext(path)[1]
        fd, bpath = tempfile.mkstemp(prefix="bak_", suffix=ext, dir=bdir)
        try:
            os.write(fd, raw_bytes)
        finally:
            os.close(fd)
        try:
            entries = [
                os.path.join(bdir, name)
                for name in os.listdir(bdir)
                if name.startswith("bak_")
            ]
            if len(entries) > cls._MAX_BACKUPS:
                entries.sort(key=lambda ep: os.path.getmtime(ep))
                for old_ep in entries[: len(entries) - cls._MAX_BACKUPS]:
                    try:
                        _real_os_remove(old_ep)
                    except OSError:
                        pass
        except OSError:
            pass
        return bpath

    @classmethod
    def _atomic_write_text(cls, path: str, content: str, newline: str = ""):
        _confirm_outside_workspace("modify", path)
        _backup_file(path)
        abs_p = os.path.abspath(path)
        parent = os.path.dirname(abs_p)
        if parent:
            os.makedirs(parent, exist_ok=True)
        exists = os.path.lexists(abs_p)
        fd, tmp_path = tempfile.mkstemp(prefix=".ciel_tmp_", dir=parent or ".")
        try:
            with os.fdopen(fd, "w", encoding="utf-8", newline=newline) as f:
                f.write(content)
                f.flush()
                os.fsync(f.fileno())
            if exists and os.path.isfile(abs_p):
                shutil.copymode(abs_p, tmp_path)
            _real_os_replace(tmp_path, abs_p)
        except Exception:
            try:
                if os.path.lexists(tmp_path):
                    _real_os_remove(tmp_path)
            except OSError:
                pass
            raise

    @staticmethod
    def _closest_match_hint(data: str, old_string: str) -> str:
        data_lines = data.splitlines()
        old_lines = old_string.splitlines()
        if not data_lines or not old_lines or len(data_lines) > 2500:
            return ""
        n = len(old_lines)
        stripped_old = [ln.strip() for ln in old_lines]
        for i in range(max(1, len(data_lines) - n + 1)):
            window = data_lines[i : i + n]
            if [ln.strip() for ln in window] == stripped_old:
                return f"\nClosest match near lines {i + 1}-{i + len(window)} (whitespace/indentation differs)."
        best_ratio = 0.0
        best_idx = -1
        for i in range(max(1, len(data_lines) - n + 1)):
            window = data_lines[i : i + n]
            sm = difflib.SequenceMatcher(None, window, old_lines)
            if sm.quick_ratio() <= best_ratio:
                continue
            r = sm.ratio()
            if r > best_ratio:
                best_ratio = r
                best_idx = i
        if best_idx >= 0 and best_ratio >= 0.45:
            snippet = "\n".join(
                f"  {best_idx + k + 1}: {ln}"
                for k, ln in enumerate(data_lines[best_idx : best_idx + min(n, 6)])
            )
            return f"\nClosest match near lines {best_idx + 1}-{best_idx + n} ({best_ratio:.0%} similar):\n{snippet}"
        return ""

    @classmethod
    def _format_edit_summary(
        cls,
        path: str,
        old_text: str,
        new_text: str,
        edit_count: int | None = None,
        is_new: bool = False,
        backup_path: str = "",
    ) -> str:
        old_lines = [] if is_new else old_text.splitlines(keepends=True)
        new_lines = new_text.splitlines(keepends=True)
        udiff = list(difflib.unified_diff(
            old_lines,
            new_lines,
            fromfile="/dev/null" if is_new else f"a/{path}",
            tofile=f"b/{path}",
            n=0,
        ))
        added = sum(1 for ln in udiff if ln.startswith("+") and not ln.startswith("+++ "))
        removed = sum(1 for ln in udiff if ln.startswith("-") and not ln.startswith("--- "))
        total_lines = len(new_lines)
        if edit_count is not None:
            summary = f"{path}: {edit_count} edit(s) applied ({total_lines} lines, +{added} -{removed})"
        else:
            summary = f"{path}: {total_lines} lines (+{added} -{removed})"
        if backup_path:
            summary += f" [backup: {backup_path}]"
        if not udiff:
            summary += " (no changes)"
        return summary

    @classmethod
    def _read_validated_text(cls, path) -> tuple[str, str]:
        p = cls._coerce_path(path)
        if not os.path.isfile(p):
            raise FileNotFoundError(f"No such file: {p}")
        fsize = os.path.getsize(p)
        if fsize > cls._MAX_READ_BYTES:
            raise ValueError(
                f"Refusing to read large file {p} ({fsize} bytes > {cls._MAX_READ_BYTES} bytes)"
            )
        with _real_open(p, "rb") as bf:
            head = bf.read(8192)
        if b"\x00" in head:
            raise ValueError(f"Refusing to read binary file {p}")
        with open(p, "r", encoding="utf-8", errors="replace", newline="") as f:
            return p, f.read()

    @classmethod
    def read(cls, path, start_line: int = 1, end_line=None, numbered: bool = True) -> str:
        """Return the unnumbered slice text ('' on empty/EOF) without printing.

        When evaluated as the last expression in a REPL cell, displays the formatted view.
        Note: end_line=None caps at 400 lines (800 max per call); use open(path).read() for uncapped full-file reads.
        """
        if not isinstance(start_line, int) or isinstance(start_line, bool) or start_line < 1:
            raise ValueError(f"start_line must be an int >= 1, got {start_line!r}")
        if end_line is not None:
            if not isinstance(end_line, int) or isinstance(end_line, bool) or end_line < start_line:
                raise ValueError(f"end_line must be an int >= start_line ({start_line}), got {end_line!r}")
        p, raw_text = cls._read_validated_text(path)

        all_lines = raw_text.splitlines()
        total_lines = len(all_lines)
        if total_lines == 0:
            return _FileReadStr("", f"{p}: 0 lines (empty file)")
        if start_line > total_lines:
            return _FileReadStr("", f"{p}: {total_lines} lines (start_line={start_line} > {total_lines})")

        if end_line is None:
            effective_end = min(total_lines, start_line + cls._DEFAULT_READ_LINES - 1)
            capped = (effective_end < total_lines)
        else:
            max_allowed_end = start_line + cls._MAX_READ_LINES - 1
            effective_end = min(total_lines, end_line, max_allowed_end)
            capped = (end_line > max_allowed_end and effective_end < total_lines)

        slice_lines = all_lines[start_line - 1 : effective_end]
        width = len(str(effective_end))
        header = f"{p}: lines {start_line}-{effective_end} of {total_lines}"
        if numbered:
            body = [f"{idx:>{width}}: {ln}" for idx, ln in enumerate(slice_lines, start=start_line)]
        else:
            body = list(slice_lines)
        if capped:
            body.append(
                f"... ({total_lines - effective_end} more lines; pass start_line={effective_end + 1} to continue)"
            )
        rendered = header + "\n" + "\n".join(body)

        if start_line == 1 and effective_end == total_lines:
            slice_raw = raw_text
        else:
            slice_raw = "".join(raw_text.splitlines(keepends=True)[start_line - 1 : effective_end])
        return _FileReadStr(slice_raw, rendered)

    @classmethod
    def write(cls, path, content: str, overwrite: bool = False, force: bool = False):
        p = cls._coerce_path(path)
        if not isinstance(content, str):
            raise TypeError(f"file.write content must be str, got {type(content).__name__}")
        if not content and not force:
            raise ValueError(f"Refusing to write empty payload to {p}; pass force=True to allow")

        exists = os.path.lexists(p)
        old_text = ""
        backup_path = ""
        if exists:
            if not overwrite:
                raise FileExistsError(
                    f"Refusing to clobber existing file {p}; pass overwrite=True or use file.edit(...)"
                )
            if os.path.isfile(p):
                with open(p, "r", encoding="utf-8", errors="replace", newline="") as f:
                    old_text = f.read()
                old_bytes = len(old_text.encode("utf-8", "replace"))
                new_bytes = len(content.encode("utf-8"))
                if not force and old_bytes >= 64 and new_bytes * 4 < old_bytes:
                    raise ValueError(
                        f"Refusing suspiciously truncated overwrite of {p} "
                        f"({new_bytes} bytes < 25% of existing {old_bytes} bytes); pass force=True to allow"
                    )
                with _real_open(p, "rb") as src:
                    raw_old = src.read()
                backup_path = cls._save_backup(p, raw_old)

        cls._atomic_write_text(p, content, newline="")
        print(cls._format_edit_summary(p, old_text, content, is_new=not exists, backup_path=backup_path), flush=True)

    @classmethod
    def edits(cls, path, edits, replace_all: bool = False):
        p = cls._coerce_path(path)
        if not isinstance(edits, (list, tuple)) or not edits:
            raise ValueError("edits must be a non-empty sequence of (old_string, new_string) pairs")
        parsed = []
        for idx, pair in enumerate(edits):
            if not isinstance(pair, (list, tuple)) or len(pair) != 2:
                raise ValueError(f"edits[{idx}] must be a (old_string, new_string) pair")
            old_s, new_s = pair
            if not isinstance(old_s, str):
                raise TypeError(f"edits[{idx}] old_string must be str, got {type(old_s).__name__}")
            if not isinstance(new_s, str):
                raise TypeError(f"edits[{idx}] new_string must be str, got {type(new_s).__name__}")
            if not old_s:
                raise ValueError(f"edits[{idx}] old_string must not be empty")
            parsed.append((old_s, new_s))

        if not os.path.isfile(p):
            raise FileNotFoundError(f"No such file: {p}")
        with open(p, "r", encoding="utf-8", newline="") as f:
            data = f.read()
        updated = data
        total_edits = 0
        for idx, (old_s, new_s) in enumerate(parsed):
            count = updated.count(old_s)
            if count == 0:
                hint = cls._closest_match_hint(updated, old_s)
                raise ValueError(f"file.edits[{idx}] failed: exact anchor block not found in {p}{hint}")
            if count > 1 and not replace_all:
                raise ValueError(
                    f"file.edits[{idx}] failed: anchor block matched {count} times in {p}; "
                    "include more surrounding lines for a unique match or pass replace_all=True"
                )
            total_edits += count if replace_all else 1
            updated = updated.replace(old_s, new_s) if replace_all else updated.replace(old_s, new_s, 1)
        cls._atomic_write_text(p, updated, newline="")
        print(cls._format_edit_summary(p, data, updated, edit_count=total_edits, is_new=False), flush=True)

    @classmethod
    def edit(cls, path, old_string: str, new_string: str, replace_all: bool = False):
        p = cls._coerce_path(path)
        if not isinstance(old_string, str):
            raise TypeError(f"old_string must be str, got {type(old_string).__name__}")
        if not isinstance(new_string, str):
            raise TypeError(f"new_string must be str, got {type(new_string).__name__}")
        if not old_string:
            raise ValueError("old_string must not be empty")
        if not os.path.isfile(p):
            raise FileNotFoundError(f"No such file: {p}")
        with open(p, "r", encoding="utf-8", newline="") as f:
            data = f.read()
        count = data.count(old_string)
        if count == 0:
            hint = cls._closest_match_hint(data, old_string)
            raise ValueError(f"file.edit failed: exact anchor block not found in {p}{hint}")
        if count > 1 and not replace_all:
            raise ValueError(
                f"file.edit failed: anchor block matched {count} times in {p}; "
                "include more surrounding lines for a unique match or pass replace_all=True"
            )
        applied_edits = count if replace_all else 1
        updated = data.replace(old_string, new_string) if replace_all else data.replace(old_string, new_string, 1)
        cls._atomic_write_text(p, updated, newline="")
        print(cls._format_edit_summary(p, data, updated, edit_count=applied_edits, is_new=False), flush=True)

file = _File()

_SKILLS_API_DOCS = {
    "file": {
        "summary": "Line-numbered reads, exact anchor-based edits, and atomic writes.",
        "description": (
            "file (preloaded global; no import needed)\n"
            "- file.read(path, start_line=1, end_line=None, numbered=True)\n"
            "  Line-numbered file read; returns an unnumbered str slice (or '' on empty/EOF) without printing.\n"
            "  Auto-displays a numbered view when it is the last expression of a cell.\n"
            "  Default cap 400 lines, max 800 per call.\n"
            "- file.edit(path, old_string, new_string, replace_all=False)\n"
            "  Exact anchor-based replacement; errors on 0 or >1 matches (unless replace_all=True).\n"
            "  Writes atomically and prints a single-line edit summary.\n"
            "- file.edits(path, [(old, new), ...], replace_all=False)\n"
            "  Applies multiple exact anchor-based replacements atomically.\n"
            "- file.write(path, content, overwrite=False, force=False)\n"
            "  Full-file write; refuses implicit clobbers and empty/truncated payloads unless explicit.\n"
            "  Snapshots previous bytes on overwrite and prints a single-line write summary."
        ),
    },
    "jobs": {
        "summary": "Managed background shell jobs that persist across context compaction.",
        "description": (
            "jobs (preloaded global; no import needed)\n"
            "- Avoid subprocess and bash overuse.\n"
            "- Job IDs persist across context compaction; call jobs.list() to re-orient.\n"
            "- jobs.list(): list active and recent background jobs.\n"
            "- jobs.spawn(cmd, task=..., cwd=None, env=None, shell=None): spawn a managed background job without detaching the REPL.\n"
            "- jobs.get(job_id): job dict (status, ok, lines, ...). jobs.tail(job_id, n=50): recent output lines.\n"
            "- jobs.kill(job_id, escalate=False): stop a job.\n"
            "- For long-running work, either use jobs.spawn(...) or pass call-level timeout=0 on python_shell with a plain blocking inner call (detaches the worker).\n"
            "- Never pass timeout<=0 to an inner subprocess call (blocked; CPython would kill the child with TimeoutExpired)."
        ),
    },
    "memory": {
        "summary": "Search topic pages, record episodic notes, and read past threads.",
        "description": (
            "memory (preloaded global; no import needed; core memory.md is already in the system prompt)\n"
            "- memory.search(query): searches across topic pages, active journal notes, and past conversation threads.\n"
            "- memory.read_topic(filename, start_line=1, end_line=None): reads a topic page from topics/.\n"
            "- memory.record_note(content, category='fact', importance='normal'): records an enduring fact, preference, project detail, instruction, or insight (importance: 'normal'|'high'|'critical') to the episodic journal for future dream consolidation.\n"
            "- memory.search_threads(query='', limit=10): lists recent threads or searches past conversation threads by keyword (returning thread IDs and matching [#msg] indices).\n"
            "- memory.read_thread(id, section=None): returns a compact, agent-friendly formatted thread (section: None/'overview', 'head', 'tail', 'compaction', '<start>-<end>', or '<idx>')."
        ),
    },
    "watch": {
        "summary": "Configure log monitors and webhook routes for ciel-watch.",
        "description": (
            "watch (preloaded global; no import needed; auto hot-reloaded by ciel-watch, optional per-monitor model override)\n"
            "- watch.list()\n"
            "- watch.configure(...)\n"
            "- watch.add_log_monitor(path, pattern='', match_mode='contains', source='log', severity='warn', debounce_sec=30, start_from_end=True, prompt='', model='')\n"
            "  match_mode: 'contains'|'icase'|'regex'\n"
            "- watch.remove_log_monitor(id_or_path)\n"
            "- watch.add_webhook(path, source='webhook', secret='', severity='info', debounce_sec=5, prompt='', model='')\n"
            "- watch.remove_webhook(id_or_path)"
        ),
    },
    "calendar": {
        "summary": "Schedule reminders and calendar events (auto hot-reloaded by ciel-watch).",
        "description": (
            "calendar (preloaded global; note: stdlib 'import calendar' is intentionally NOT shadowed)\n"
            "- calendar.list(include_past=False)\n"
            "- calendar.add(title, start_at, description='', end_at='', location='', category='schedule', reminder_minutes_before=0, repeat='none', notify=True, prompt='', model='')\n"
            "  repeat: 'none'|'daily'|'weekly'|'monthly'\n"
            "- calendar.update(id, ...)\n"
            "- calendar.remove(id)\n"
            "Note: if you run `import calendar`, Python loads the stdlib calendar module and replaces the global name in this cell; access Ciel's helper directly without importing."
        ),
    },
    "media": {
        "summary": "Attach images, audio, or video (when supported by active model).",
        "description": (
            "media helpers (preloaded globals; no import needed)\n"
            "- attach_media(path_or_bytes, mime=None): attaches supported media (image/audio/video) to the tool result.\n"
            "- display_image(path_or_bytes, ...): attaches an image to the tool result.\n"
            "- Objects implementing _repr_png_() / _repr_jpeg_() and matplotlib.pyplot.show() also attach images automatically when image input is supported."
        ),
    },
    "skills": {
        "summary": "Inspect harness helper APIs and documentation on demand.",
        "description": (
            "skills (preloaded global; no import needed)\n"
            "- skills.api.list(): list all available harness helpers with one-line summaries.\n"
            "- skills.api.description(target): return full API documentation for a helper object or name, e.g. skills.api.description(file) or skills.api.description('memory')."
        ),
    },
}

_SKILLS_API_ALIASES = {
    "attach_media": "media",
    "display_image": "media",
    "skills.api": "skills",
}

class _SkillDocStr(str):
    def __repr__(self):
        return str(self)

class _SkillsApi:
    @staticmethod
    def _resolve_name(target):
        if target is None:
            return None
        if isinstance(target, str):
            key = target.strip().lower()
            return _SKILLS_API_ALIASES.get(key, key)
        unwrapped = getattr(target, "_ciel_global_target", target)
        key = getattr(target, "_ciel_global_name", None) or getattr(unwrapped, "_ciel_global_name", None)
        if key:
            return _SKILLS_API_ALIASES.get(key, key)
        obj_id = id(unwrapped)
        for name, obj in _PRELOADED_GLOBAL_TARGETS.items():
            if id(obj) == obj_id:
                return _SKILLS_API_ALIASES.get(name, name)
        return None

    def list(self):
        lines = ["Available harness helper APIs (use skills.api.description(<name_or_obj>) for details):"]
        for name, entry in _SKILLS_API_DOCS.items():
            lines.append(f"- {name}: {entry['summary']}")
        return _SkillDocStr("\n".join(lines))

    def description(self, target):
        key = self._resolve_name(target)
        if key and key in _SKILLS_API_DOCS:
            return _SkillDocStr(_SKILLS_API_DOCS[key]["description"])
        available = ", ".join(_SKILLS_API_DOCS.keys())
        return _SkillDocStr(
            f"Unknown harness API {target!r}. Available: {available}. "
            "Use skills.api.list() to inspect all helpers."
        )

class _Skills:
    def __init__(self):
        self.api = _SkillsApi()

skills = _Skills()

_PRELOADED_GLOBAL_TARGETS = {
    "attach_media": attach_media,
    "display_image": display_image,
    "calendar": calendar,
    "file": file,
    "jobs": jobs,
    "memory": memory,
    "skills": skills,
    "watch": watch,
}

_IMPORT_PROXY_NAMES = ("file", "jobs", "memory", "watch", "skills")
_IMPORT_NOTE_EMITTED = set()
_real_import = builtins.__import__

def _make_global_proxy_module(name: str, target):
    mod = types.ModuleType(name)
    mod.__doc__ = _SKILLS_API_DOCS.get(name, {}).get("description", "")
    mod._ciel_global_name = name
    mod._ciel_global_target = target

    def _proxy_getattr(attr: str):
        return getattr(target, attr)

    def _proxy_dir():
        return sorted(set(dir(target)))

    mod.__getattr__ = _proxy_getattr
    mod.__dir__ = _proxy_dir
    return mod

def _guarded_import(name, globals=None, locals=None, fromlist=(), level=0):
    if level == 0 and isinstance(name, str):
        top = name.split(".", 1)[0]
        if top in _IMPORT_PROXY_NAMES and top in _PRELOADED_GLOBAL_TARGETS:
            if top not in _IMPORT_NOTE_EMITTED:
                _IMPORT_NOTE_EMITTED.add(top)
                print(f"note: '{top}' is a preloaded global; no import needed.", flush=True)
            return sys.modules[top]
    return _real_import(name, globals, locals, fromlist, level)

for _proxy_name in _IMPORT_PROXY_NAMES:
    sys.modules[_proxy_name] = _make_global_proxy_module(_proxy_name, _PRELOADED_GLOBAL_TARGETS[_proxy_name])
builtins.__import__ = _guarded_import

env_globals = {
    "__name__": "__main__",
    "attach_media": attach_media,
    "display_image": display_image,
    "calendar": calendar,
    "file": file,
    "jobs": jobs,
    "memory": memory,
    "skills": skills,
    "watch": watch,
}

def _check_shell_command_outside_workspace(cmd: str):
    try:
        tokens = shlex.split(cmd)
    except ValueError:
        tokens = cmd.split()
    if not tokens:
        return
    # Check shell redirections (> file, >> file, >| file)
    for i, tok in enumerate(tokens):
        if tok in (">", ">>", ">|") and i + 1 < len(tokens):
            _confirm_outside_workspace("shell:redirect", tokens[i + 1])
        elif tok.startswith(">>") and len(tok) > 2:
            _confirm_outside_workspace("shell:redirect", tok[2:])
        elif tok.startswith(">|") and len(tok) > 2:
            _confirm_outside_workspace("shell:redirect", tok[2:])
        elif tok.startswith(">") and len(tok) > 1 and not tok.startswith(">&"):
            _confirm_outside_workspace("shell:redirect", tok[1:])
    cmd_name = os.path.basename(tokens[0])
    args = [t for t in tokens[1:] if not t.startswith("-")]
    if cmd_name in ("rm", "rmdir", "unlink", "truncate", "touch", "chmod", "chown"):
        act = "shell:delete" if cmd_name in ("rm", "rmdir", "unlink") else f"shell:{cmd_name}"
        for arg in args:
            _confirm_outside_workspace(act, arg)
    elif cmd_name == "mv":
        for arg in args:
            _confirm_outside_workspace("shell:move", arg)
    elif cmd_name in ("cp", "tee"):
        if cmd_name == "cp" and len(args) >= 2:
            _confirm_outside_workspace("shell:copy", args[-1])
        elif cmd_name == "tee":
            for arg in args:
                _confirm_outside_workspace("shell:tee", arg)

def _find_unquoted_triple_quote(line: str, state):
    """Scan one line of Python code and return the updated triple-quote state (None, '\"\"\"', or \"'''\")."""
    i = 0
    n = len(line)
    while i < n:
        ch = line[i]
        if state is not None:
            if ch == "\\":
                i += 2
                continue
            if line.startswith(state, i):
                state = None
                i += 3
                continue
            i += 1
            continue
        if ch == "#":
            break
        if ch in ("'", '"'):
            if line.startswith(ch * 3, i):
                state = ch * 3
                i += 3
                continue
            quote = ch
            i += 1
            while i < n:
                c = line[i]
                if c == "\\":
                    i += 2
                    continue
                if c == quote:
                    i += 1
                    break
                i += 1
            continue
        i += 1
    return state

def _split_shell_magics(code: str):
    """Split code into ('py', ...) and ('shell', ...) segments, ignoring '!' lines inside triple-quoted strings."""
    segments = []
    py_buf = []
    quote_state = None
    for line in code.splitlines():
        if quote_state is None and line.lstrip().startswith("!"):
            if py_buf:
                segments.append(("py", "\n".join(py_buf)))
                py_buf.clear()
            segments.append(("shell", line.lstrip()[1:].strip()))
        else:
            py_buf.append(line)
            quote_state = _find_unquoted_triple_quote(line, quote_state)
    if py_buf:
        segments.append(("py", "\n".join(py_buf)))
    return segments

def run_code(code: str) -> bool:
    lines = code.splitlines()
    # Support mixed or pure `!shell` magic lines (e.g. `!pip install ...`),
    # ignoring `!` lines inside multiline string literals.
    if any(line.lstrip().startswith("!") for line in lines):
        segments = _split_shell_magics(code)
        if not any(kind == "shell" for kind, _ in segments):
            return exec_python(code)
        ok = True
        for kind, chunk in segments:
            if kind == "py":
                if not exec_python(chunk):
                    return False
            elif chunk:
                _check_shell_command_outside_workspace(chunk)
                proc = subprocess.run(chunk, shell=True, stdout=sys.stdout, stderr=sys.stderr)
                sys.stdout.flush()
                sys.stderr.flush()
                if proc.returncode != 0:
                    print(f"[exit code {proc.returncode}]", file=sys.stderr, flush=True)
                    ok = False
        return ok
    return exec_python(code)

def exec_python(code: str) -> bool:
    try:
        tree = ast.parse(code, mode="exec")
        if tree.body and isinstance(tree.body[-1], ast.Expr):
            last_expr = ast.Expression(body=tree.body.pop().value)
            if tree.body:
                exec(compile(tree, "<python_shell>", "exec"), env_globals)
            val = eval(compile(last_expr, "<python_shell>", "eval"), env_globals)
            if val is not None:
                if isinstance(val, _FileReadStr) and val._display_text is not None:
                    print(val._display_text, flush=True)
                else:
                    _try_capture_repr_image(val)
                    print(repr(val), flush=True)
        else:
            exec(compile(tree, "<python_shell>", "exec"), env_globals)
        sys.stdout.flush()
        sys.stderr.flush()
        return True
    except KeyboardInterrupt:
        print("KeyboardInterrupt", file=sys.stderr, flush=True)
        return False
    except Exception as exc:
        traceback.print_exc()
        cur = exc
        seen_exc = set()
        while cur is not None and id(cur) not in seen_exc:
            seen_exc.add(id(cur))
            if isinstance(cur, subprocess.TimeoutExpired) and cur.timeout is not None and cur.timeout <= 0:
                print(
                    "\n[ciel] Note: inner subprocess `timeout <= 0` uses standard CPython semantics "
                    "(kills the child immediately and raises TimeoutExpired) — it does NOT background the command. "
                    "For background execution, either pass `timeout=0` on the `python_shell` tool call with a "
                    "blocking inner call, or use `jobs.spawn(cmd, task=...)`.",
                    file=sys.stderr,
                )
                break
            cur = cur.__cause__ or cur.__context__
        sys.stderr.flush()
        return False

while True:
    raw = sys.stdin.readline()
    if not raw:
        break
    raw = raw.strip()
    if not raw:
        continue
    _pending_images.clear()
    _touched_backups.clear()
    _touched_order.clear()
    _approved_outside_paths.clear()
    ok = False
    try:
        req = json.loads(raw)
        if "set_workspace" in req:
            new_ws = req["set_workspace"]
            try:
                os.chdir(new_ws)
                _workspace_root = os.path.realpath(new_ws)
                ok = True
            except Exception:
                traceback.print_exc()
                sys.stderr.flush()
                ok = False
            os.write(ctrl_fd, (json.dumps({"ok": ok}) + "\n").encode("utf-8"))
            continue
        if req.get("clear_thread_approvals"):
            _thread_approved_outside_paths.clear()
            os.write(ctrl_fd, (json.dumps({"ok": True}) + "\n").encode("utf-8"))
            continue
        _diff_tracking_active = True
        code = req.get("code", "")
        ok = run_code(code)
    except Exception:
        traceback.print_exc()
        sys.stderr.flush()
        ok = False
    finally:
        _diff_tracking_active = False
    _collect_matplotlib_figures()
    _file_diffs = _compute_file_diffs()
    _touched_backups.clear()
    _touched_order.clear()
    sys.stdout.flush()
    sys.stderr.flush()
    payload = {"ok": ok}
    if _pending_images:
        payload["images"] = list(_pending_images)
    if _file_diffs:
        payload["file_diffs"] = _file_diffs
    os.write(ctrl_fd, (json.dumps(payload) + "\n").encode("utf-8"))
)PY";

std::string default_venv_dir() {
    const char* xdg = std::getenv("XDG_DATA_HOME");
    fs::path base;
    if (xdg && *xdg) {
        base = fs::path(xdg);
    } else {
        const char* home = std::getenv("HOME");
        base = home ? (fs::path(home) / ".local" / "share") : fs::temp_directory_path();
    }
    return (base / "ciel" / "venv").string();
}

void set_nonblocking(int fd) {
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags >= 0) {
        fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    }
}

void set_cloexec(int fd) {
    int flags = fcntl(fd, F_GETFD, 0);
    if (flags >= 0) {
        fcntl(fd, F_SETFD, flags | FD_CLOEXEC);
    }
}

void write_all_fd(int fd, const char* data, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t n = write(fd, data + off, len - off);
        if (n > 0) {
            off += static_cast<size_t>(n);
        } else if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) {
            continue;
        } else {
            break;
        }
    }
}

std::string sh_single_quote(const std::string& s) {
    std::string out = "'";
    for (char c : s) {
        if (c == '\'') {
            out += "'\\''";
        } else {
            out += c;
        }
    }
    out += "'";
    return out;
}

std::string merge_colon_paths(const std::string& primary, const std::string& secondary) {
    std::string result;
    std::unordered_set<std::string> seen;
    auto append_list = [&](const std::string& list) {
        size_t start = 0;
        while (start <= list.size()) {
            size_t end = list.find(':', start);
            std::string entry = (end == std::string::npos)
                ? list.substr(start)
                : list.substr(start, end - start);
            if (!entry.empty() && seen.insert(entry).second) {
                if (!result.empty()) result += ':';
                result += entry;
            }
            if (end == std::string::npos) break;
            start = end + 1;
        }
    };
    append_list(primary);
    append_list(secondary);
    return result;
}

const std::vector<std::pair<std::string, std::string>>& get_os_shell_env(const std::string& py_bin) {
    static std::once_flag once;
    static std::vector<std::pair<std::string, std::string>> cached;
    std::call_once(once, [&]() {
        std::string shell = "/bin/sh";
        const char* sh_env = std::getenv("SHELL");
        if (sh_env && *sh_env && access(sh_env, X_OK) == 0) {
            shell = sh_env;
        } else if (access("/bin/bash", X_OK) == 0) {
            shell = "/bin/bash";
        }

        int out_pipe[2]{-1, -1};
        if (pipe(out_pipe) != 0) {
            return;
        }

        pid_t pid = fork();
        if (pid < 0) {
            close(out_pipe[0]);
            close(out_pipe[1]);
            return;
        }
        if (pid == 0) {
            setsid();
            int devnull = open("/dev/null", O_RDWR);
            if (devnull >= 0) {
                dup2(devnull, STDIN_FILENO);
                dup2(devnull, STDERR_FILENO);
                if (devnull > STDERR_FILENO) close(devnull);
            }
            dup2(out_pipe[1], STDOUT_FILENO);
            close(out_pipe[0]);
            close(out_pipe[1]);
            std::string cmd = sh_single_quote(py_bin) +
                " -c 'import os,json; print(\"__CIEL_ENV__\"+json.dumps(dict(os.environ)))'";
            execl(shell.c_str(), shell.c_str(), "-ilc", cmd.c_str(), nullptr);
            _exit(127);
        }

        close(out_pipe[1]);
        set_nonblocking(out_pipe[0]);

        std::string stdout_buf;
        char buf[4096];
        auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(5000);
        bool timed_out = false;
        while (true) {
            auto now = std::chrono::steady_clock::now();
            if (now >= deadline) {
                timed_out = true;
                break;
            }
            int rem_ms = static_cast<int>(
                std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count()
            );
            struct pollfd pfd{out_pipe[0], POLLIN | POLLHUP, 0};
            int pr = poll(&pfd, 1, rem_ms);
            if (pr < 0) {
                if (errno == EINTR) continue;
                break;
            }
            if (pr == 0) {
                timed_out = true;
                break;
            }
            ssize_t n = read(out_pipe[0], buf, sizeof(buf));
            if (n > 0) {
                stdout_buf.append(buf, static_cast<size_t>(n));
            } else if (n == 0) {
                break;
            } else if (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK) {
                break;
            }
        }
        close(out_pipe[0]);
        if (timed_out) {
            kill(-pid, SIGKILL);
        }
        int st = 0;
        waitpid(pid, &st, 0);

        const std::string marker = "__CIEL_ENV__";
        size_t pos = stdout_buf.rfind(marker);
        if (pos == std::string::npos) {
            return;
        }
        size_t json_start = pos + marker.size();
        size_t json_end = stdout_buf.find('\n', json_start);
        std::string json_str = (json_end == std::string::npos)
            ? stdout_buf.substr(json_start)
            : stdout_buf.substr(json_start, json_end - json_start);
        if (!json_str.empty() && json_str.back() == '\r') {
            json_str.pop_back();
        }
        auto parsed = json::parse(json_str, nullptr, false);
        if (!parsed.is_object()) {
            return;
        }
        for (auto it = parsed.begin(); it != parsed.end(); ++it) {
            if (it.value().is_string()) {
                cached.emplace_back(it.key(), it.value().get<std::string>());
            }
        }
    });
    return cached;
}

constexpr size_t kMaxFinishedJobs = 100;

// Maps a steady_clock time point to unix epoch seconds using anchors captured at construction.
int64_t steady_epoch_sec(
    std::chrono::steady_clock::time_point tp,
    const std::chrono::steady_clock::time_point& anchor_tp,
    const std::chrono::system_clock::time_point& anchor_sys_tp) {
    auto base = std::chrono::duration_cast<std::chrono::seconds>(anchor_sys_tp.time_since_epoch()).count();
    auto delta = std::chrono::duration_cast<std::chrono::seconds>(tp - anchor_tp).count();
    return static_cast<int64_t>(base + delta);
}

} // namespace

struct PythonShell::BgJob {
    int id = 0;
    std::string task_description;
    std::string command;
    std::string status = "running"; // "running", "done", "error", "killed"
    bool ok = false;
    bool oom_killed = false;
    std::string termination_reason;
    std::chrono::steady_clock::time_point submitted_tp;
    std::chrono::steady_clock::time_point started_at; // detach time
    std::chrono::steady_clock::time_point ended_at;
    bool finished = false;

    int pid = -1;
    int out_fd = -1;
    int ctrl_fd = -1;
    std::string ctrl_buf;
    JobSandbox sandbox;

    std::deque<std::string> line_ring;
    std::string partial_line;
    size_t completed_lines = 0;
    std::string log_path;
    int log_fd = -1;

    void ensure_log_opened() {
        if (log_fd >= 0) return;
        std::string path = "/tmp/ciel-job-" + std::to_string(id) + "-" + std::to_string(getpid()) + ".log";
        int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd >= 0) {
            set_cloexec(fd);
            log_fd = fd;
            log_path = path;
            for (const auto& line : line_ring) {
                write_all_fd(fd, line.data(), line.size());
                write_all_fd(fd, "\n", 1);
            }
            if (!partial_line.empty()) {
                write_all_fd(fd, partial_line.data(), partial_line.size());
            }
        }
    }

    void append_output(const std::string& chunk) {
        if (chunk.empty()) return;
        bool wrote_to_log = false;
        if (log_fd >= 0) {
            write_all_fd(log_fd, chunk.data(), chunk.size());
            wrote_to_log = true;
        }
        size_t spill_from = chunk.size();
        for (size_t i = 0; i < chunk.size(); ++i) {
            char ch = chunk[i];
            if (ch == '\r') continue;
            if (ch == '\n') {
                line_ring.push_back(std::move(partial_line));
                partial_line.clear();
                ++completed_lines;
                if (log_fd < 0 && completed_lines > kMaxJobRingLines) {
                    ensure_log_opened();
                    spill_from = i + 1;
                }
                if (line_ring.size() > kMaxJobRingLines) {
                    line_ring.pop_front();
                }
            } else {
                partial_line.push_back(ch);
                if (log_fd < 0 && (completed_lines + 1) > kMaxJobRingLines) {
                    ensure_log_opened();
                    spill_from = i + 1;
                }
            }
        }
        if (!wrote_to_log && log_fd >= 0 && spill_from < chunk.size()) {
            write_all_fd(log_fd, chunk.data() + spill_from, chunk.size() - spill_from);
        }
    }

    BgJobSnapshot snapshot(
        const std::chrono::steady_clock::time_point& anchor_tp,
        const std::chrono::system_clock::time_point& anchor_sys_tp) const {
        BgJobSnapshot snap;
        snap.id = id;
        snap.task_description = task_description;
        snap.command = command;
        snap.status = status;
        snap.ok = ok;
        snap.oom_killed = oom_killed;
        snap.termination_reason = termination_reason;
        auto end_tp = finished ? ended_at : std::chrono::steady_clock::now();
        snap.elapsed_seconds = std::chrono::duration<double>(end_tp - submitted_tp).count();
        snap.bg_seconds = std::chrono::duration<double>(end_tp - started_at).count();
        snap.submitted_epoch = steady_epoch_sec(submitted_tp, anchor_tp, anchor_sys_tp);
        snap.detached_epoch = steady_epoch_sec(started_at, anchor_tp, anchor_sys_tp);
        snap.ended_epoch = finished ? steady_epoch_sec(ended_at, anchor_tp, anchor_sys_tp) : 0;
        snap.total_lines = completed_lines + (partial_line.empty() ? 0 : 1);
        snap.log_path = log_path;
        snap.lines.assign(line_ring.begin(), line_ring.end());
        if (!partial_line.empty()) {
            snap.lines.push_back(partial_line);
        }
        return snap;
    }
};

std::string format_bg_job_completion_event(const BgJobSnapshot& job) {
    int fg_sec = static_cast<int>(job.elapsed_seconds) - static_cast<int>(job.bg_seconds);
    if (fg_sec < 0) fg_sec = 0;
    std::string ev = "Background Python job #" + std::to_string(job.id) +
        " (" + job.task_description + ") finished with status=" + job.status;
    if (!job.termination_reason.empty()) {
        ev += " [" + job.termination_reason + "]";
    } else if (job.oom_killed) {
        ev += " [cgroup OOM: memory limit exceeded]";
    }
    ev += " in " + std::to_string(static_cast<int>(job.elapsed_seconds)) + "s total (" +
        std::to_string(fg_sec) + "s foreground, " +
        std::to_string(static_cast<int>(job.bg_seconds)) + "s backgrounded, " +
        std::to_string(job.total_lines) + " lines).";

    const size_t effective_lines = std::max(job.total_lines, job.lines.size());
    const bool inline_full = (effective_lines <= kMaxJobRingLines) && job.log_path.empty();
    if (inline_full) {
        if (job.lines.empty()) {
            ev += "\n(no output)";
        } else {
            ev += "\nFull output:\n";
            for (const auto& line : job.lines) {
                ev += line + "\n";
            }
        }
        return ev;
    }

    if (!job.log_path.empty()) {
        ev += "\nFull output log: " + job.log_path;
    }
    if (!job.lines.empty()) {
        const size_t start = job.lines.size() > 25 ? (job.lines.size() - 25) : 0;
        ev += "\nOutput tail:\n";
        for (size_t i = start; i < job.lines.size(); ++i) {
            ev += job.lines[i] + "\n";
        }
    } else {
        ev += "\n(no output)";
    }
    return ev;
}

std::string format_bg_job_watchdog_event(const BgJobSnapshot& job, const std::string& message) {
    return "⚠ Watchdog notice (background Python job #" + std::to_string(job.id) + "): " + message;
}

std::string resolve_jobs_registry_dir(const std::string& override_dir) {
    if (!override_dir.empty()) {
        return override_dir;
    }
    const char* xdg = std::getenv("XDG_DATA_HOME");
    fs::path base;
    if (xdg && *xdg) {
        base = fs::path(xdg);
    } else {
        const char* home = std::getenv("HOME");
        base = home ? (fs::path(home) / ".local" / "share") : fs::temp_directory_path();
    }
    return (base / "ciel" / "jobs").string();
}

std::string format_jobs_registry_listing(const std::string& registry_dir, int64_t now_epoch) {
    std::error_code ec;
    if (registry_dir.empty() || !fs::is_directory(registry_dir, ec)) {
        return "No background jobs in registry (" + registry_dir + ").\n";
    }
    if (now_epoch < 0) {
        now_epoch = std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
    }

    struct RegistryEntry {
        int id = 0;
        std::string status;
        std::string task;
        int64_t elapsed_sec = 0;
        int64_t bg_sec = 0;
        size_t total_lines = 0;
        std::string log_path;
    };
    struct HarnessGroup {
        int harness_pid = 0;
        std::vector<RegistryEntry> jobs;
    };

    std::vector<HarnessGroup> groups;
    for (const auto& entry : fs::directory_iterator(registry_dir, ec)) {
        if (ec || !entry.is_regular_file()) continue;
        std::string name = entry.path().filename().string();
        if (name.size() < 6 || name.compare(name.size() - 5, 5, ".json") != 0) continue;

        std::ifstream ifs(entry.path());
        if (!ifs.is_open()) continue;
        json j;
        try {
            j = json::parse(ifs);
        } catch (...) {
            continue;
        }
        if (!j.is_object() || !j.contains("jobs") || !j["jobs"].is_array()) continue;

        HarnessGroup grp;
        grp.harness_pid = j.value("harness_pid", 0);
        for (const auto& r : j["jobs"]) {
            if (!r.is_object()) continue;
            RegistryEntry re;
            re.id = r.value("id", 0);
            re.status = r.value("status", "unknown");
            std::string raw_task = r.value("task", "");
            for (char c : raw_task) {
                re.task.push_back((c == '\n' || c == '\r' || c == '\t') ? ' ' : c);
            }
            if (re.task.empty()) re.task = "(untitled)";
            int64_t submitted = r.value("submitted_epoch", int64_t{0});
            int64_t detached = r.value("detached_epoch", int64_t{0});
            int64_t ended = r.value("ended_epoch", int64_t{0});
            int64_t end_ref = ended > 0 ? ended : now_epoch;
            re.elapsed_sec = (submitted > 0 && end_ref >= submitted) ? (end_ref - submitted) : 0;
            re.bg_sec = (detached > 0 && end_ref >= detached) ? (end_ref - detached) : 0;
            re.total_lines = r.value("total_lines", size_t{0});
            re.log_path = r.value("log_path", "");
            grp.jobs.push_back(std::move(re));
        }
        if (!grp.jobs.empty()) {
            std::sort(grp.jobs.begin(), grp.jobs.end(), [](const RegistryEntry& a, const RegistryEntry& b) {
                return a.id < b.id;
            });
            groups.push_back(std::move(grp));
        }
    }

    if (groups.empty()) {
        return "No background jobs in registry (" + registry_dir + ").\n";
    }

    std::sort(groups.begin(), groups.end(), [](const HarnessGroup& a, const HarnessGroup& b) {
        return a.harness_pid < b.harness_pid;
    });

    std::ostringstream oss;
    for (const auto& grp : groups) {
        oss << "Harness PID " << grp.harness_pid << " (" << grp.jobs.size()
            << (grp.jobs.size() == 1 ? " job" : " jobs") << "):\n";
        for (const auto& job : grp.jobs) {
            oss << "  #" << job.id
                << " [" << job.status << "] "
                << job.elapsed_sec << "s (" << job.bg_sec << "s bg)"
                << " · " << job.total_lines << "L"
                << " · log: " << (job.log_path.empty() ? "(in-memory)" : job.log_path)
                << " · " << job.task << "\n";
        }
    }
    return oss.str();
}

std::string format_non_interactive_bg_jobs_summary(const std::vector<BgJobSnapshot>& jobs) {
    if (jobs.empty()) return "";
    std::ostringstream oss;
    for (const auto& job : jobs) {
        std::string task = job.task_description.empty() ? "Background Python job" : job.task_description;
        if (job.status == "running") {
            oss << "└ Detached background job #" << job.id << " (" << task << ") is still running"
                << "; exiting one-shot mode will terminate its process group (SIGTERM/SIGKILL via PythonShell::shutdown, marked \"killed\" in registry; any ungracefully orphaned jobs are likewise killed on next ciel startup)";
            if (!job.log_path.empty()) {
                oss << " · log: " << job.log_path;
            }
            oss << "\n";
        } else {
            oss << "└ Detached background job #" << job.id << " (" << task << ") finished with status="
                << job.status << " in " << static_cast<int>(job.elapsed_seconds) << "s total ("
                << static_cast<int>(job.bg_seconds) << "s bg, " << job.total_lines << "L)";
            if (!job.log_path.empty()) {
                oss << " · log: " << job.log_path;
            }
            oss << "\n";
        }
    }
    return oss.str();
}

PythonShell::PythonShell(std::string venv_dir)
    : venv_dir_(venv_dir.empty() ? default_venv_dir() : std::move(venv_dir)),
      construction_tp_(std::chrono::steady_clock::now()),
      construction_sys_tp_(std::chrono::system_clock::now()) {}

PythonShell::~PythonShell() {
    shutdown();
}

std::string PythonShell::initialize() {
    std::lock_guard<std::mutex> lock(mutex_);
    std::string err;
    if (!ensure_venv(err)) {
        return err;
    }
    {
        std::error_code ec;
        fs::create_directories(fs::path(registry_file_path()).parent_path(), ec);
    }
    recover_orphaned_jobs();
    if (pid_ < 0 && !start_worker(err)) {
        return err;
    }
    return "";
}

bool PythonShell::ensure_venv(std::string& err) {
    fs::path py_bin = fs::path(venv_dir_) / "bin" / "python";
    if (fs::exists(py_bin)) {
        return true;
    }
    std::error_code ec;
    fs::create_directories(fs::path(venv_dir_).parent_path(), ec);
    if (ec) {
        err = "Failed to create venv parent directory: " + ec.message();
        return false;
    }

    pid_t pid = fork();
    if (pid < 0) {
        err = "fork() failed creating venv";
        return false;
    }
    if (pid == 0) {
        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            dup2(devnull, STDOUT_FILENO);
            dup2(devnull, STDERR_FILENO);
            close(devnull);
        }
        execlp("python3", "python3", "-m", "venv", venv_dir_.c_str(), nullptr);
        _exit(127);
    }
    int status = 0;
    waitpid(pid, &status, 0);
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0 || !fs::exists(py_bin)) {
        err = "Failed to create Python venv at " + venv_dir_;
        return false;
    }
    return true;
}

bool PythonShell::start_worker(std::string& err) {
    stop_worker();

    int in_pipe[2]{-1, -1};
    int out_pipe[2]{-1, -1};
    int ctrl_pipe[2]{-1, -1};
    int sync_pipe[2]{-1, -1};

    if (pipe(in_pipe) != 0 || pipe(out_pipe) != 0 || pipe(ctrl_pipe) != 0 || pipe(sync_pipe) != 0) {
        err = "pipe() failed";
        for (int fd : {in_pipe[0], in_pipe[1], out_pipe[0], out_pipe[1], ctrl_pipe[0], ctrl_pipe[1], sync_pipe[0], sync_pipe[1]}) {
            if (fd >= 0) close(fd);
        }
        return false;
    }

    std::string bin_dir = (fs::path(venv_dir_) / "bin").string();
    std::string py_bin = (fs::path(bin_dir) / "python").string();
    const auto& os_shell_env = get_os_shell_env(py_bin);

    // Resolve in the parent: registry_file_path() is keyed on the harness PID,
    // but getpid() inside the forked child returns the worker PID.
    const std::string jobs_registry_path = registry_file_path();

    pid_t pid = fork();
    if (pid < 0) {
        err = "fork() failed starting Python worker";
        for (int fd : {in_pipe[0], in_pipe[1], out_pipe[0], out_pipe[1], ctrl_pipe[0], ctrl_pipe[1], sync_pipe[0], sync_pipe[1]}) {
            close(fd);
        }
        return false;
    }

    if (pid == 0) {
        setpgid(0, 0);
        // Wait until parent finishes attaching this PID to its isolated cgroup scope
        // (or closes sync_pipe[1] on fallback) before exec'ing Python.
        close(sync_pipe[1]);
        char sync_byte = 0;
        while (read(sync_pipe[0], &sync_byte, 1) < 0 && errno == EINTR) {}
        close(sync_pipe[0]);
        // Move source fds above 3 so dup2 onto 0..3 never clobbers another source fd,
        // and only close fds > 3 afterwards so fd 3 (ctrl_fd) stays open.
        auto move_above_3 = [](int fd) {
            if (fd > 3) return fd;
            int nfd = fcntl(fd, F_DUPFD, 4);
            return nfd >= 0 ? nfd : fd;
        };
        int in_r = move_above_3(in_pipe[0]);
        int out_w = move_above_3(out_pipe[1]);
        int ctrl_w = move_above_3(ctrl_pipe[1]);

        dup2(in_r, STDIN_FILENO);
        dup2(out_w, STDOUT_FILENO);
        dup2(out_w, STDERR_FILENO);
        dup2(ctrl_w, 3);

        if (in_r != in_pipe[0]) close(in_r);
        if (out_w != out_pipe[1]) close(out_w);
        if (ctrl_w != ctrl_pipe[1]) close(ctrl_w);
        for (int fd : {in_pipe[0], in_pipe[1], out_pipe[0], out_pipe[1], ctrl_pipe[0], ctrl_pipe[1]}) {
            if (fd > 3) close(fd);
        }

        std::string shell_path;
        for (const auto& [k, v] : os_shell_env) {
            if (k == "PATH") {
                shell_path = v;
                continue;
            }
            if (k == "VIRTUAL_ENV" || k == "PYTHONUNBUFFERED" || k == "CIEL_WORKSPACE_ROOT" ||
                k == "MPLBACKEND" || k == "SHLVL" || k == "_" || k == "PWD" ||
                k == "OLDPWD" || k == "PS1" || k == "PROMPT_COMMAND") {
                continue;
            }
            const char* cur = std::getenv(k.c_str());
            if (cur == nullptr || *cur == '\0') {
                setenv(k.c_str(), v.c_str(), 1);
            }
        }

        setenv("VIRTUAL_ENV", venv_dir_.c_str(), 1);
        const char* old_path = std::getenv("PATH");
        std::string base_path = merge_colon_paths(old_path ? old_path : "", shell_path);
        std::string new_path = merge_colon_paths(bin_dir, base_path);
        setenv("PATH", new_path.c_str(), 1);
        setenv("PYTHONUNBUFFERED", "1", 1);
        setenv("CIEL_JOBS_REGISTRY", jobs_registry_path.c_str(), 1);
        if (!workspace_dir_.empty()) {
            if (chdir(workspace_dir_.c_str()) == 0) {
                setenv("CIEL_WORKSPACE_ROOT", workspace_dir_.c_str(), 1);
            }
        } else {
            unsetenv("CIEL_WORKSPACE_ROOT");
        }

        execl(py_bin.c_str(), py_bin.c_str(), "-u", "-c", kWorkerScript, nullptr);
        _exit(127);
    }

    close(sync_pipe[0]);
    JobResourceLimits limits_copy;
    {
        std::lock_guard<std::mutex> lock(jobs_mutex_);
        limits_copy = resource_limits_;
    }
    (void)worker_sandbox_.attach_pid(pid, limits_copy, "python_shell worker");
    close(sync_pipe[1]);

    close(in_pipe[0]);
    close(out_pipe[1]);
    close(ctrl_pipe[1]);

    set_nonblocking(out_pipe[0]);
    set_nonblocking(ctrl_pipe[0]);
    set_cloexec(in_pipe[1]);
    set_cloexec(out_pipe[0]);
    set_cloexec(ctrl_pipe[0]);

    pid_ = pid;
    stdin_fd_ = in_pipe[1];
    out_fd_ = out_pipe[0];
    ctrl_fd_ = ctrl_pipe[0];
    return true;
}

void PythonShell::stop_worker() {
    if (stdin_fd_ >= 0) { close(stdin_fd_); stdin_fd_ = -1; }
    if (out_fd_ >= 0) { close(out_fd_); out_fd_ = -1; }
    if (ctrl_fd_ >= 0) { close(ctrl_fd_); ctrl_fd_ = -1; }
    if (pid_ > 0) {
        worker_sandbox_.terminate_tree(pid_);
        pid_ = -1;
    }
    worker_sandbox_.reset();
}

void PythonShell::set_resource_limits(const JobResourceLimits& limits) {
    std::lock_guard<std::mutex> lock(jobs_mutex_);
    resource_limits_ = limits;
}

JobResourceLimits PythonShell::resource_limits() const {
    std::lock_guard<std::mutex> lock(jobs_mutex_);
    return resource_limits_;
}

std::string PythonShell::workspace_dir() const {
    std::lock_guard<std::mutex> lock(confirm_mutex_);
    if (!workspace_dir_.empty()) {
        return workspace_dir_;
    }
    std::error_code ec;
    auto cwd = fs::current_path(ec);
    return ec ? std::string() : cwd.string();
}

void PythonShell::set_confirm_outside_workspace_callback(ConfirmOutsideWorkspaceCallback cb) {
    std::lock_guard<std::mutex> lock(confirm_mutex_);
    confirm_outside_workspace_cb_ = std::move(cb);
}

void PythonShell::set_memory_callback(MemoryRequestCallback cb) {
    std::lock_guard<std::mutex> lock(confirm_mutex_);
    memory_cb_ = std::move(cb);
}

bool PythonShell::send_worker_control(const std::string& req_line) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (pid_ <= 0 || stdin_fd_ < 0 || ctrl_fd_ < 0) {
        return true;
    }
    size_t written = 0;
    while (written < req_line.size()) {
        ssize_t n = write(stdin_fd_, req_line.data() + written, req_line.size() - written);
        if (n <= 0) return false;
        written += static_cast<size_t>(n);
    }
    std::string ack_buf;
    char buf[512];
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (std::chrono::steady_clock::now() < deadline) {
        struct pollfd pfd{ctrl_fd_, POLLIN, 0};
        int pr = poll(&pfd, 1, 50);
        if (pr > 0 && (pfd.revents & POLLIN)) {
            ssize_t n = read(ctrl_fd_, buf, sizeof(buf));
            if (n > 0) {
                ack_buf.append(buf, static_cast<size_t>(n));
                size_t nl = ack_buf.find('\n');
                if (nl != std::string::npos) {
                    try {
                        auto j = json::parse(ack_buf.substr(0, nl));
                        return j.value("ok", false);
                    } catch (...) {
                        return false;
                    }
                }
            }
        }
    }
    return false;
}

bool PythonShell::set_working_directory(const std::string& dir) {
    if (dir.empty()) return false;
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    std::filesystem::current_path(dir, ec);
    if (ec) return false;
    fs::path abs_dir = fs::weakly_canonical(dir, ec);
    if (ec) abs_dir = fs::absolute(dir, ec);
    {
        std::lock_guard<std::mutex> lock(confirm_mutex_);
        workspace_dir_ = abs_dir.empty() ? dir : abs_dir.string();
    }
    return send_worker_control(json({{"set_workspace", workspace_dir()}}).dump() + "\n");
}

bool PythonShell::clear_thread_outside_approvals() {
    return send_worker_control(json({{"clear_thread_approvals", true}}).dump() + "\n");
}

void PythonShell::shutdown() {
    stop_watcher();
    std::lock_guard<std::mutex> lock(mutex_);
    stop_worker();
    std::lock_guard<std::mutex> jlock(jobs_mutex_);
    for (auto& job : jobs_) {
        if (job->pid > 0) {
            int status = 0;
            pid_t wp = waitpid(job->pid, &status, WNOHANG);
            if (wp == 0) {
                kill(-job->pid, SIGTERM);
                usleep(50000);
                wp = waitpid(job->pid, &status, WNOHANG);
                if (wp == 0) {
                    kill(-job->pid, SIGKILL);
                    waitpid(job->pid, &status, 0);
                }
            }
            job->pid = -1;
            if (!job->finished) {
                job->finished = true;
                job->status = "killed";
                job->ended_at = std::chrono::steady_clock::now();
            }
        }
        if (job->out_fd >= 0) { close(job->out_fd); job->out_fd = -1; }
        if (job->ctrl_fd >= 0) { close(job->ctrl_fd); job->ctrl_fd = -1; }
        if (job->log_fd >= 0) { close(job->log_fd); job->log_fd = -1; }
    }
    if (!jobs_.empty()) {
        persist_registry_locked();
    }
}

void PythonShell::set_bg_callbacks(
    std::function<void(const BgJobSnapshot& job)> on_job_done,
    std::function<void()> on_jobs_changed,
    std::function<void(const BgJobSnapshot& job, const std::string& message)> on_job_notice
) {
    std::lock_guard<std::mutex> lock(jobs_mutex_);
    on_job_done_ = std::move(on_job_done);
    on_jobs_changed_ = std::move(on_jobs_changed);
    on_job_notice_ = std::move(on_job_notice);
}

void PythonShell::set_watchdog_limits(int stall_min, int max_runtime_sec, bool auto_kill) {
    std::lock_guard<std::mutex> lock(jobs_mutex_);
    bg_job_stall_min_ = stall_min;
    bg_job_max_runtime_sec_ = max_runtime_sec;
    bg_job_auto_kill_ = auto_kill;
}

void PythonShell::set_jobs_registry_dir(std::string dir) {
    jobs_registry_dir_ = std::move(dir);
}

std::vector<BgJobSnapshot> PythonShell::list_jobs() const {
    std::lock_guard<std::mutex> lock(jobs_mutex_);
    std::vector<BgJobSnapshot> out;
    out.reserve(jobs_.size());
    for (const auto& job : jobs_) {
        out.push_back(job->snapshot(construction_tp_, construction_sys_tp_));
    }
    return out;
}

int PythonShell::running_job_count() const {
    std::lock_guard<std::mutex> lock(jobs_mutex_);
    int cnt = 0;
    for (const auto& job : jobs_) {
        if (!job->finished) ++cnt;
    }
    return cnt;
}

bool PythonShell::kill_job(int job_id) {
    std::function<void()> changed_cb;
    bool killed = false;
    {
        std::lock_guard<std::mutex> lock(jobs_mutex_);
        for (auto& job : jobs_) {
            if (job->id == job_id && !job->finished) {
                if (job->pid > 0) {
                    job->sandbox.terminate_tree(job->pid);
                    job->pid = -1;
                }
                job->sandbox.reset();
                if (job->out_fd >= 0) { close(job->out_fd); job->out_fd = -1; }
                if (job->ctrl_fd >= 0) { close(job->ctrl_fd); job->ctrl_fd = -1; }
                if (job->log_fd >= 0) { close(job->log_fd); job->log_fd = -1; }
                job->finished = true;
                job->ok = false;
                job->status = "killed";
                job->ended_at = std::chrono::steady_clock::now();
                persist_registry_locked();
                killed = true;
                changed_cb = on_jobs_changed_;
                break;
            }
        }
    }
    if (killed) {
        notify_watcher();
        if (changed_cb) changed_cb();
    }
    return killed;
}

void PythonShell::ensure_watcher_started() {
    std::lock_guard<std::mutex> lock(jobs_mutex_);
    if (watcher_thread_.joinable()) return;
    if (pipe(wake_pipe_) == 0) {
        set_nonblocking(wake_pipe_[0]);
        set_nonblocking(wake_pipe_[1]);
        set_cloexec(wake_pipe_[0]);
        set_cloexec(wake_pipe_[1]);
    }
    watcher_stop_ = false;
    watcher_thread_ = std::thread([this]() { watcher_loop(); });
}

void PythonShell::stop_watcher() {
    {
        std::lock_guard<std::mutex> lock(jobs_mutex_);
        if (!watcher_thread_.joinable()) return;
        watcher_stop_ = true;
    }
    notify_watcher();
    if (watcher_thread_.joinable()) {
        watcher_thread_.join();
    }
    std::lock_guard<std::mutex> lock(jobs_mutex_);
    for (int i = 0; i < 2; ++i) {
        if (wake_pipe_[i] >= 0) {
            close(wake_pipe_[i]);
            wake_pipe_[i] = -1;
        }
    }
}

void PythonShell::notify_watcher() {
    if (wake_pipe_[1] >= 0) {
        char b = 1;
        ssize_t r = write(wake_pipe_[1], &b, 1);
        (void)r;
    }
}

std::string PythonShell::registry_file_path() const {
    const std::string dir = resolve_jobs_registry_dir(jobs_registry_dir_);
    return (fs::path(dir) / (std::to_string(static_cast<long>(getpid())) + ".json")).string();
}

void PythonShell::persist_registry_locked() {
    // Caller must hold jobs_mutex_. Atomic tmp+rename write of this harness's job registry.
    std::string path = registry_file_path();
    std::error_code ec;
    fs::path p(path);
    if (p.has_parent_path()) {
        fs::create_directories(p.parent_path(), ec);
    }
    json j;
    j["harness_pid"] = static_cast<long>(getpid());
    j["updated"] = steady_epoch_sec(std::chrono::steady_clock::now(), construction_tp_, construction_sys_tp_);
    j["jobs"] = json::array();
    for (const auto& job : jobs_) {
        json r;
        r["id"] = job->id;
        r["task"] = job->task_description;
        r["command"] = job->command;
        r["status"] = job->status;
        r["ok"] = job->ok;
        r["submitted_epoch"] = steady_epoch_sec(job->submitted_tp, construction_tp_, construction_sys_tp_);
        r["detached_epoch"] = steady_epoch_sec(job->started_at, construction_tp_, construction_sys_tp_);
        r["ended_epoch"] = job->finished
            ? steady_epoch_sec(job->ended_at, construction_tp_, construction_sys_tp_)
            : 0;
        r["pid"] = job->pid > 0 ? job->pid : 0;
        r["pgid"] = job->pid > 0 ? job->pid : 0;
        r["log_path"] = job->log_path;
        r["total_lines"] = job->completed_lines + (job->partial_line.empty() ? 0 : 1);
        if (job->log_path.empty()) {
            json lines_arr = json::array();
            for (const auto& line : job->line_ring) {
                lines_arr.push_back(line);
            }
            if (!job->partial_line.empty()) {
                lines_arr.push_back(job->partial_line);
            }
            r["lines"] = std::move(lines_arr);
        }
        j["jobs"].push_back(std::move(r));
    }
    std::string tmp = path + ".tmp." + std::to_string(static_cast<long>(getpid()));
    {
        std::ofstream ofs(tmp, std::ios::trunc);
        if (!ofs.is_open()) return;
        ofs << j.dump(2, ' ', false, json::error_handler_t::replace) << "\n";
        ofs.flush();
    }
    fs::rename(tmp, path, ec);
    if (ec) {
        std::error_code ec2;
        fs::remove(tmp, ec2);
    }
}

void PythonShell::recover_orphaned_jobs() {
    // Called from initialize(): scan registry files of other (dead) harness instances,
    // kill any still-running job process groups they owned, mark them killed, and
    // prune files whose jobs all finished or that are very old.
    std::string own_path = registry_file_path();
    std::error_code ec;
    fs::path dir(fs::path(own_path).parent_path());
    std::string own_name = fs::path(own_path).filename().string();
    if (!fs::is_directory(dir, ec)) return;
    int64_t now_epoch = std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    for (const auto& entry : fs::directory_iterator(dir, ec)) {
        if (ec || !entry.is_regular_file()) continue;
        std::string name = entry.path().filename().string();
        if (name == own_name || name.size() < 6 || name.compare(name.size() - 5, 5, ".json") != 0) continue;
        json j;
        {
            std::ifstream ifs(entry.path());
            try {
                j = json::parse(ifs);
            } catch (...) {
                continue;
            }
        }
        if (!j.is_object()) continue;
        int harness_pid = j.value("harness_pid", 0);
        if (harness_pid > 0 && fs::exists(fs::path("/proc") / std::to_string(harness_pid), ec)) {
            continue; // live harness still owns this registry
        }
        bool changed = false;
        bool any_running = false;
        if (j.contains("jobs") && j["jobs"].is_array()) {
            for (auto& r : j["jobs"]) {
                if (!r.is_object()) continue;
                if (r.value("status", "") != "running") continue;
                any_running = true;
                int pid = r.value("pid", 0);
                if (pid > 0 && fs::exists(fs::path("/proc") / std::to_string(pid), ec)) {
                    ::kill(-pid, SIGTERM);
                    usleep(50000);
                    if (fs::exists(fs::path("/proc") / std::to_string(pid), ec)) {
                        ::kill(-pid, SIGKILL);
                    }
                }
                r["status"] = "killed";
                r["ok"] = false;
                r["ended_epoch"] = now_epoch;
                changed = true;
            }
        }
        if (changed) {
            std::string tmp = entry.path().string() + ".tmp";
            {
                std::ofstream ofs(tmp, std::ios::trunc);
                ofs << j.dump(2) << "\n";
            }
            fs::rename(tmp, entry.path(), ec);
        }
        if (!any_running) {
            std::error_code rec;
            fs::remove(entry.path(), rec);
            continue;
        }
        auto mtime = fs::last_write_time(entry.path(), ec);
        if (!ec) {
            auto age = fs::file_time_type::clock::now() - mtime;
            if (age > std::chrono::hours(24 * 30)) {
                std::error_code rec;
                fs::remove(entry.path(), rec);
            }
        }
    }
}

void PythonShell::cap_finished_jobs_locked() {
    size_t finished_cnt = 0;
    for (const auto& j : jobs_) {
        if (j->finished) ++finished_cnt;
    }
    if (finished_cnt > kMaxFinishedJobs) {
        size_t to_remove = finished_cnt - kMaxFinishedJobs;
        std::vector<std::unique_ptr<BgJob>> kept;
        kept.reserve(jobs_.size());
        for (auto& j : jobs_) {
            if (j->finished && to_remove > 0) {
                --to_remove;
                continue;
            }
            kept.push_back(std::move(j));
        }
        jobs_ = std::move(kept);
    }
}

int PythonShell::detach_current_worker_as_job(
    const std::string& command,
    const std::string& task_description,
    const std::string& initial_output,
    std::chrono::steady_clock::time_point submitted_tp,
    int* out_pid,
    std::string* out_log_path
) {
    ensure_watcher_started();
    if (stdin_fd_ >= 0) {
        close(stdin_fd_);
        stdin_fd_ = -1;
    }
    int job_id = 0;
    std::function<void()> changed_cb;
    {
        std::lock_guard<std::mutex> lock(jobs_mutex_);
        auto job = std::make_unique<BgJob>();
        job_id = next_job_id_++;
        job->id = job_id;
        job->task_description = task_description.empty() ? "Background Python job" : task_description;
        job->command = command;
        job->submitted_tp = submitted_tp;
        job->started_at = std::chrono::steady_clock::now();
        job->pid = pid_;
        job->out_fd = out_fd_;
        job->ctrl_fd = ctrl_fd_;
        job->sandbox = std::move(worker_sandbox_);
        job->append_output(initial_output);
        if (out_pid) *out_pid = job->pid;
        if (out_log_path) *out_log_path = job->log_path;
        jobs_.push_back(std::move(job));
        cap_finished_jobs_locked();
        persist_registry_locked();
        changed_cb = on_jobs_changed_;
    }
    pid_ = -1;
    out_fd_ = -1;
    ctrl_fd_ = -1;
    notify_watcher();
    if (changed_cb) changed_cb();
    return job_id;
}

PythonShell::SpawnBgJobResult PythonShell::spawn_bg_job(
    const std::vector<std::string>& argv,
    const std::string& shell_cmd,
    bool use_shell,
    const std::string& task_description,
    const std::string& cwd,
    const std::vector<std::pair<std::string, std::string>>& env_vars,
    bool has_env
) {
    SpawnBgJobResult res;
    if (use_shell) {
        if (shell_cmd.empty()) {
            res.error = "Empty shell command";
            return res;
        }
    } else if (argv.empty() || argv[0].empty()) {
        res.error = "Empty command argv";
        return res;
    }

    if (!cwd.empty()) {
        std::error_code ec;
        if (!fs::is_directory(cwd, ec)) {
            res.error = "Working directory does not exist: " + cwd;
            return res;
        }
    }

    ensure_watcher_started();

    int out_pipe[2]{-1, -1};
    int sync_pipe[2]{-1, -1};
    if (pipe(out_pipe) != 0 || pipe(sync_pipe) != 0) {
        res.error = "pipe() failed spawning background job";
        for (int fd : {out_pipe[0], out_pipe[1], sync_pipe[0], sync_pipe[1]}) {
            if (fd >= 0) close(fd);
        }
        return res;
    }

    pid_t pid = fork();
    if (pid < 0) {
        res.error = std::string("fork() failed spawning background job: ") + std::strerror(errno);
        for (int fd : {out_pipe[0], out_pipe[1], sync_pipe[0], sync_pipe[1]}) {
            close(fd);
        }
        return res;
    }

    if (pid == 0) {
        setpgid(0, 0);
        close(sync_pipe[1]);
        char sync_byte = 0;
        while (read(sync_pipe[0], &sync_byte, 1) < 0 && errno == EINTR) {}
        close(sync_pipe[0]);

        int devnull = open("/dev/null", O_RDONLY);
        if (devnull >= 0) {
            dup2(devnull, STDIN_FILENO);
            if (devnull > STDERR_FILENO) close(devnull);
        }
        dup2(out_pipe[1], STDOUT_FILENO);
        dup2(out_pipe[1], STDERR_FILENO);
        close(out_pipe[0]);
        if (out_pipe[1] > STDERR_FILENO) close(out_pipe[1]);

        if (!cwd.empty() && chdir(cwd.c_str()) != 0) {
            const char* err_msg = std::strerror(errno);
            std::string full = "chdir(" + cwd + ") failed: " + (err_msg ? err_msg : "error") + "\n";
            write_all_fd(STDERR_FILENO, full.data(), full.size());
            _exit(127);
        }

        if (has_env) {
            clearenv();
            for (const auto& [k, v] : env_vars) {
                setenv(k.c_str(), v.c_str(), 1);
            }
        }

        if (use_shell) {
            execl("/bin/sh", "sh", "-c", shell_cmd.c_str(), nullptr);
        } else {
            std::vector<char*> arg_ptrs;
            arg_ptrs.reserve(argv.size() + 1);
            for (const auto& a : argv) {
                arg_ptrs.push_back(const_cast<char*>(a.c_str()));
            }
            arg_ptrs.push_back(nullptr);
            execvp(arg_ptrs[0], arg_ptrs.data());
        }
        const char* err_msg = std::strerror(errno);
        std::string full = "exec failed: " + std::string(err_msg ? err_msg : "error") + "\n";
        write_all_fd(STDERR_FILENO, full.data(), full.size());
        _exit(127);
    }

    close(sync_pipe[0]);
    JobResourceLimits limits_copy;
    {
        std::lock_guard<std::mutex> lock(jobs_mutex_);
        limits_copy = resource_limits_;
    }
    JobSandbox sandbox;
    (void)sandbox.attach_pid(pid, limits_copy, "python_shell spawned job");
    close(sync_pipe[1]);

    close(out_pipe[1]);
    set_nonblocking(out_pipe[0]);
    set_cloexec(out_pipe[0]);

    std::string cmd_display;
    if (use_shell) {
        cmd_display = shell_cmd;
    } else {
        for (size_t i = 0; i < argv.size(); ++i) {
            if (i > 0) cmd_display += ' ';
            cmd_display += argv[i];
        }
    }

    const auto now = std::chrono::steady_clock::now();
    std::function<void()> changed_cb;
    {
        std::lock_guard<std::mutex> lock(jobs_mutex_);
        auto job = std::make_unique<BgJob>();
        job->id = next_job_id_++;
        job->task_description = task_description.empty()
            ? (cmd_display.empty() ? "Background command" : cmd_display)
            : task_description;
        job->command = cmd_display;
        job->submitted_tp = now;
        job->started_at = now;
        job->pid = pid;
        job->out_fd = out_pipe[0];
        job->ctrl_fd = -1;
        job->sandbox = std::move(sandbox);
        res.snapshot = job->snapshot(construction_tp_, construction_sys_tp_);
        res.pid = pid;
        jobs_.push_back(std::move(job));
        cap_finished_jobs_locked();
        persist_registry_locked();
        changed_cb = on_jobs_changed_;
    }
    notify_watcher();
    if (changed_cb) changed_cb();
    res.ok = true;
    return res;
}

void PythonShell::watcher_loop() {
    char buf[4096];
    while (true) {
        std::vector<struct pollfd> pfds;
        struct FdTarget {
            int job_id = 0;
            bool is_ctrl = false;
        };
        std::vector<FdTarget> targets;
        int wake_r = -1;
        {
            std::lock_guard<std::mutex> lock(jobs_mutex_);
            if (watcher_stop_) break;
            wake_r = wake_pipe_[0];
            if (wake_r >= 0) {
                pfds.push_back({wake_r, POLLIN, 0});
                targets.push_back({0, false});
            }
            for (const auto& job : jobs_) {
                if (job->finished) continue;
                if (job->out_fd >= 0) {
                    pfds.push_back({job->out_fd, POLLIN, 0});
                    targets.push_back({job->id, false});
                }
                if (job->ctrl_fd >= 0) {
                    pfds.push_back({job->ctrl_fd, POLLIN, 0});
                    targets.push_back({job->id, true});
                }
            }
        }

        if (pfds.empty()) {
            usleep(50000);
            continue;
        }

        int pr = poll(pfds.data(), static_cast<nfds_t>(pfds.size()), 200);
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }

        if (wake_r >= 0 && (pfds[0].revents & POLLIN)) {
            while (read(wake_r, buf, sizeof(buf)) > 0) {}
        }

        std::vector<BgJobSnapshot> newly_done;
        std::vector<std::pair<BgJobSnapshot, std::string>> pending_notices;
        bool any_output = false;
        bool need_registry_persist = false;
        std::function<void(const BgJobSnapshot&)> done_cb;
        std::function<void()> changed_cb;
        std::function<void(const BgJobSnapshot&, const std::string&)> notice_cb;
        {
            std::lock_guard<std::mutex> lock(jobs_mutex_);
            if (watcher_stop_) break;
            done_cb = on_job_done_;
            changed_cb = on_jobs_changed_;
            notice_cb = on_job_notice_;

            auto find_job = [&](int id) -> BgJob* {
                for (auto& j : jobs_) {
                    if (j->id == id) return j.get();
                }
                return nullptr;
            };

            auto finalize_job_locked = [&](BgJob* job, bool wait_briefly, bool use_exit_status) {
                while (job->out_fd >= 0) {
                    ssize_t n = read(job->out_fd, buf, sizeof(buf));
                    if (n > 0) {
                        job->append_output(std::string(buf, static_cast<size_t>(n)));
                        any_output = true;
                    } else {
                        break;
                    }
                }

                bool oom_killed = job->sandbox.check_oom_killed();
                bool signaled_kill = oom_killed;
                bool proc_ok = false;
                if (job->pid > 0) {
                    int st = 0;
                    pid_t wp = waitpid(job->pid, &st, WNOHANG);
                    if (wp == 0 && wait_briefly) {
                        for (int retry = 0; retry < 25 && wp == 0; ++retry) {
                            usleep(2000);
                            wp = waitpid(job->pid, &st, WNOHANG);
                        }
                    }
                    if (wp == 0 && use_exit_status) {
                        // Process closed stdout/stderr but is still running; wait for actual exit.
                        return;
                    }
                    if (wp > 0) {
                        if (WIFEXITED(st)) {
                            proc_ok = (WEXITSTATUS(st) == 0);
                        } else if (WIFSIGNALED(st)) {
                            int sig = WTERMSIG(st);
                            if (sig == SIGTERM || sig == SIGKILL) {
                                signaled_kill = true;
                                if (sig == SIGKILL && !oom_killed) {
                                    oom_killed = job->sandbox.check_oom_killed();
                                }
                            }
                        }
                    }
                    if (wp > 0 || (wp < 0 && errno == ECHILD)) {
                        job->pid = -1;
                    }
                }

                if (job->out_fd >= 0) { close(job->out_fd); job->out_fd = -1; }
                if (job->ctrl_fd >= 0) { close(job->ctrl_fd); job->ctrl_fd = -1; }
                if (job->log_fd >= 0) { close(job->log_fd); job->log_fd = -1; }

                if (oom_killed) {
                    job->oom_killed = true;
                    const uint64_t lim = job->sandbox.memory_max_bytes();
                    job->termination_reason = "cgroup OOM: memory limit exceeded";
                    if (lim > 0 && lim != kJobMemoryUnlimited) {
                        job->termination_reason += " (" + format_bytes_human(lim) + ")";
                    }
                    signaled_kill = true;
                }
                job->sandbox.reset();
                job->finished = true;
                if (use_exit_status) {
                    job->ok = signaled_kill ? false : proc_ok;
                } else if (signaled_kill) {
                    job->ok = false;
                }
                job->status = signaled_kill ? "killed" : (job->ok ? "done" : "error");
                job->ended_at = std::chrono::steady_clock::now();
                persist_registry_locked();
                newly_done.push_back(job->snapshot(construction_tp_, construction_sys_tp_));
            };

            for (size_t i = (wake_r >= 0 ? 1 : 0); i < pfds.size(); ++i) {
                if (pfds[i].revents == 0) continue;
                BgJob* job = find_job(targets[i].job_id);
                if (!job || job->finished) continue;

                if (!targets[i].is_ctrl) {
                    if (pfds[i].revents & (POLLIN | POLLHUP)) {
                        while (job->out_fd >= 0) {
                            ssize_t n = read(job->out_fd, buf, sizeof(buf));
                            if (n > 0) {
                                bool had_log = !job->log_path.empty();
                                job->append_output(std::string(buf, static_cast<size_t>(n)));
                                if (!had_log || job->log_path.empty()) {
                                    need_registry_persist = true;
                                }
                                any_output = true;
                            } else {
                                break;
                            }
                        }
                    }
                    if (pfds[i].revents & (POLLHUP | POLLERR)) {
                        if (job->out_fd >= 0) { close(job->out_fd); job->out_fd = -1; }
                        if (job->ctrl_fd < 0) {
                            finalize_job_locked(job, true, true);
                        }
                    }
                } else {
                    bool ctrl_done = false;
                    if (pfds[i].revents & POLLIN) {
                        // Workers may emit control *requests* (spawn_bg_job,
                        // confirm_outside_workspace, memory_request) instead of a
                        // completion payload. Ignore those: the detached worker
                        // sees stdin closed and fails cleanly in-job (#14).
                        while (job->ctrl_fd >= 0 && !ctrl_done) {
                            ssize_t n = read(job->ctrl_fd, buf, sizeof(buf));
                            if (n <= 0) break;
                            job->ctrl_buf.append(buf, static_cast<size_t>(n));
                            size_t nl;
                            while ((nl = job->ctrl_buf.find('\n')) != std::string::npos) {
                                std::string line = job->ctrl_buf.substr(0, nl);
                                job->ctrl_buf.erase(0, nl + 1);
                                try {
                                    auto j = json::parse(line);
                                    std::string type = j.value("type", "");
                                    if (type == "confirm_outside_workspace" ||
                                        type == "spawn_bg_job" ||
                                        type == "memory_request") {
                                        continue;
                                    }
                                    job->ok = j.value("ok", false);
                                } catch (...) {
                                    job->ok = false;
                                }
                                ctrl_done = true;
                                break;
                            }
                        }
                    }
                    if (ctrl_done || (pfds[i].revents & (POLLHUP | POLLERR))) {
                        finalize_job_locked(job, !ctrl_done, false);
                    }
                }
            }
            // Check any spawned jobs (ctrl_fd < 0) whose out_fd already closed
            for (auto& job : jobs_) {
                if (!job->finished && job->ctrl_fd < 0 && job->out_fd < 0) {
                    finalize_job_locked(job.get(), false, true);
                }
            }
            // Reap any finished jobs that exited slightly after writing ctrl_fd
            for (auto& job : jobs_) {
                if (job->finished && job->pid > 0) {
                    int st = 0;
                    pid_t wp = waitpid(job->pid, &st, WNOHANG);
                    if (wp > 0 || (wp < 0 && errno == ECHILD)) {
                        job->pid = -1;
                    }
                }
            }

            // Periodic watchdog (~every 15s): D-state stall detection and background
            // runtime limits. Notifications fire at most once per job.
            auto now_tp = std::chrono::steady_clock::now();
            if (now_tp - last_watchdog_check_ >= std::chrono::seconds(15)) {
                last_watchdog_check_ = now_tp;
                for (auto& job : jobs_) {
                    if (job->finished || job->pid <= 0) continue;
                    WatchState& ws = watch_state_[job->id];
                    char state = 0;
                    {
                        std::ifstream statf(std::string("/proc/") + std::to_string(job->pid) + "/stat");
                        if (statf.is_open()) {
                            std::string statline;
                            std::getline(statf, statline);
                            size_t rp = statline.rfind(')');
                            if (rp != std::string::npos && rp + 2 < statline.size()) {
                                state = statline[rp + 2];
                            }
                        }
                    }
                    if (state == 0) continue; // process gone; pipe events will finalize it
                    if (state == 'D') {
                        if (bg_job_stall_min_ > 0 && !ws.stall_notified) {
                            if (!ws.in_d) {
                                ws.in_d = true;
                                ws.d_since = now_tp;
                            }
                            double d_min = std::chrono::duration<double>(now_tp - ws.d_since).count() / 60.0;
                            if (d_min >= static_cast<double>(bg_job_stall_min_)) {
                                ws.stall_notified = true;
                                if (notice_cb) {
                                    pending_notices.emplace_back(
                                        job->snapshot(construction_tp_, construction_sys_tp_),
                                        "Job #" + std::to_string(job->id) + " ('" + job->task_description +
                                        "') has been in uninterruptible sleep (state D) for ~" +
                                        std::to_string(static_cast<int>(d_min)) +
                                        " min; it may be stuck on I/O. Inspect with jobs.get(id)/jobs.tail(id) or stop it with jobs.kill(id)."
                                    );
                                }
                            }
                        }
                    } else {
                        ws.in_d = false;
                    }
                    if (bg_job_max_runtime_sec_ > 0 && !ws.runtime_notified) {
                        double bg_sec = std::chrono::duration<double>(now_tp - job->started_at).count();
                        if (bg_sec >= static_cast<double>(bg_job_max_runtime_sec_)) {
                            ws.runtime_notified = true;
                            if (bg_job_auto_kill_) {
                                job->sandbox.terminate_tree(job->pid);
                                job->sandbox.reset();
                                bool sig_kill = true;
                                if (job->out_fd >= 0) { close(job->out_fd); job->out_fd = -1; }
                                if (job->ctrl_fd >= 0) { close(job->ctrl_fd); job->ctrl_fd = -1; }
                                if (job->log_fd >= 0) { close(job->log_fd); job->log_fd = -1; }
                                job->pid = -1;
                                job->finished = true;
                                job->ok = false;
                                job->status = sig_kill ? "killed" : "error";
                                job->ended_at = now_tp;
                                persist_registry_locked();
                                newly_done.push_back(job->snapshot(construction_tp_, construction_sys_tp_));
                            } else if (notice_cb) {
                                pending_notices.emplace_back(
                                    job->snapshot(construction_tp_, construction_sys_tp_),
                                    "Job #" + std::to_string(job->id) + " ('" + job->task_description +
                                    "') has been running in background for " +
                                    std::to_string(static_cast<int>(bg_sec)) + "s, exceeding the configured limit of " +
                                    std::to_string(bg_job_max_runtime_sec_) + "s."
                                );
                            }
                        }
                    }
                }
            }
            if (need_registry_persist && newly_done.empty()) {
                persist_registry_locked();
            }
        }

        if ((any_output || !newly_done.empty()) && changed_cb) {
            changed_cb();
        }
        if (notice_cb) {
            for (const auto& [snap, msg] : pending_notices) {
                notice_cb(snap, msg);
            }
        }
        if (done_cb) {
            for (const auto& snap : newly_done) {
                done_cb(snap);
            }
        }
    }
}

ShellResult PythonShell::execute(
    const std::string& command,
    const std::function<void(const std::string& chunk)>& on_output,
    const std::function<bool()>& should_cancel,
    double timeout_seconds,
    const std::string& task_description
) {
    std::lock_guard<std::mutex> lock(mutex_);
    ShellResult result;

    std::string err;
    if (!ensure_venv(err)) {
        result.error = err;
        return result;
    }
    if (pid_ < 0 && !start_worker(err)) {
        result.error = err;
        return result;
    }

    // Check if worker is still alive
    int st = 0;
    if (waitpid(pid_, &st, WNOHANG) != 0) {
        pid_ = -1;
        if (!start_worker(err)) {
            result.error = err;
            return result;
        }
    }

    std::string req_line = json({{"code", command}}).dump() + "\n";
    size_t written = 0;
    while (written < req_line.size()) {
        ssize_t n = write(stdin_fd_, req_line.data() + written, req_line.size() - written);
        if (n <= 0) {
            // Worker died; respawn once
            if (!start_worker(err)) {
                result.error = err;
                return result;
            }
            written = 0;
            n = write(stdin_fd_, req_line.data(), req_line.size());
            if (n <= 0) {
                result.error = "Failed to write command to Python worker";
                return result;
            }
        }
        written += static_cast<size_t>(n);
    }

    std::string ctrl_buf;
    bool done = false;
    bool sent_sigint = false;
    char buf[4096];
    auto start_time = std::chrono::steady_clock::now();

    auto drain_out = [&]() {
        while (true) {
            ssize_t n = read(out_fd_, buf, sizeof(buf));
            if (n > 0) {
                std::string chunk(buf, static_cast<size_t>(n));
                result.output.append(chunk);
                if (on_output) {
                    on_output(chunk);
                }
            } else {
                break;
            }
        }
    };

    auto try_read_ctrl = [&]() -> bool {
        while (true) {
            ssize_t n = read(ctrl_fd_, buf, sizeof(buf));
            if (n > 0) {
                ctrl_buf.append(buf, static_cast<size_t>(n));
                while (true) {
                    size_t nl = ctrl_buf.find('\n');
                    if (nl == std::string::npos) break;
                    std::string line = ctrl_buf.substr(0, nl);
                    ctrl_buf.erase(0, nl + 1);
                    try {
                        auto j = json::parse(line);
                        if (j.value("type", "") == "confirm_outside_workspace") {
                            std::string action = j.value("action", "modify");
                            std::string path = j.value("path", "");
                            std::string workspace = j.value("workspace", "");
                            ConfirmOutsideWorkspaceCallback cb;
                            {
                                std::lock_guard<std::mutex> lock(confirm_mutex_);
                                cb = confirm_outside_workspace_cb_;
                            }
                            auto pause_start = std::chrono::steady_clock::now();
                            OutsideWorkspaceDecision decision = cb ? cb(action, path, workspace) : OutsideWorkspaceDecision{};
                            auto pause_end = std::chrono::steady_clock::now();
                            start_time += (pause_end - pause_start);

                            const char* scope_str =
                                (decision.scope == OutsideWorkspaceScope::Thread) ? "thread" : "call";
                            std::string resp_line = json({
                                {"approved", decision.approved},
                                {"scope", scope_str}
                            }).dump() + "\n";
                            size_t resp_written = 0;
                            while (resp_written < resp_line.size()) {
                                ssize_t wn = write(stdin_fd_, resp_line.data() + resp_written,
                                                   resp_line.size() - resp_written);
                                if (wn <= 0) break;
                                resp_written += static_cast<size_t>(wn);
                            }
                            continue;
                        }
                        if (j.value("type", "") == "spawn_bg_job") {
                            bool use_shell = j.value("shell", true);
                            std::string shell_cmd;
                            std::vector<std::string> argv;
                            if (use_shell) {
                                if (j.contains("cmd") && j["cmd"].is_string()) {
                                    shell_cmd = j["cmd"].get<std::string>();
                                }
                            } else if (j.contains("cmd") && j["cmd"].is_array()) {
                                for (const auto& item : j["cmd"]) {
                                    if (item.is_string()) {
                                        argv.push_back(item.get<std::string>());
                                    }
                                }
                            }
                            std::string task = j.value("task", "");
                            std::string cwd = j.value("cwd", "");
                            std::vector<std::pair<std::string, std::string>> env_vars;
                            bool has_env = false;
                            if (j.contains("env") && j["env"].is_object()) {
                                has_env = true;
                                for (auto it = j["env"].begin(); it != j["env"].end(); ++it) {
                                    if (it.value().is_string()) {
                                        env_vars.emplace_back(it.key(), it.value().get<std::string>());
                                    }
                                }
                            }
                            SpawnBgJobResult sp = spawn_bg_job(argv, shell_cmd, use_shell, task, cwd, env_vars, has_env);
                            json resp;
                            resp["ok"] = sp.ok;
                            if (sp.ok) {
                                resp["job"] = {
                                    {"id", sp.snapshot.id},
                                    {"task", sp.snapshot.task_description},
                                    {"command", sp.snapshot.command},
                                    {"status", sp.snapshot.status},
                                    {"ok", sp.snapshot.ok},
                                    {"pid", sp.pid},
                                    {"pgid", sp.pid},
                                    {"log_path", sp.snapshot.log_path},
                                    {"submitted_epoch", sp.snapshot.submitted_epoch},
                                    {"detached_epoch", sp.snapshot.detached_epoch},
                                    {"ended_epoch", sp.snapshot.ended_epoch},
                                    {"total_lines", sp.snapshot.total_lines},
                                    {"live", true}
                                };
                            } else {
                                resp["error"] = sp.error;
                            }
                            std::string resp_line = resp.dump() + "\n";
                            write_all_fd(stdin_fd_, resp_line.data(), resp_line.size());
                            continue;
                        }
                        if (j.value("type", "") == "memory_request") {
                            MemoryRequestCallback cb;
                            {
                                std::lock_guard<std::mutex> lock(confirm_mutex_);
                                cb = memory_cb_;
                            }
                            json resp = cb
                                ? cb(j)
                                : json{{"ok", false}, {"error", "memory service is not configured"}};
                            std::string resp_line = resp.dump(-1, ' ', false, json::error_handler_t::replace) + "\n";
                            write_all_fd(stdin_fd_, resp_line.data(), resp_line.size());
                            continue;
                        }
                        result.ok = j.value("ok", false);
                        if (j.contains("images") && j["images"].is_array()) {
                            for (const auto& img : j["images"]) {
                                if (img.is_string()) {
                                    result.images.push_back(img.get<std::string>());
                                }
                            }
                        }
                        if (j.contains("file_diffs") && j["file_diffs"].is_array()) {
                            for (const auto& fd_json : j["file_diffs"]) {
                                if (!fd_json.is_object()) continue;
                                FileDiff fd;
                                fd.path = fd_json.value("path", "");
                                fd.diff = fd_json.value("diff", "");
                                fd.is_new = fd_json.value("is_new", false);
                                fd.is_deleted = fd_json.value("is_deleted", false);
                                fd.is_binary = fd_json.value("is_binary", false);
                                fd.is_outside_workspace = fd_json.value("is_outside_workspace", false);
                                fd.added_lines = fd_json.value("added", 0);
                                fd.removed_lines = fd_json.value("removed", 0);
                                if (!fd.path.empty()) {
                                    result.file_diffs.push_back(std::move(fd));
                                }
                            }
                        }
                    } catch (...) {
                        result.ok = false;
                    }
                    return true;
                }
            } else {
                break;
            }
        }
        return false;
    };

    if (timeout_seconds == 0.0) {
        drain_out();
        if (try_read_ctrl()) {
            drain_out();
            return result;
        }
        result.bg_job_id = detach_current_worker_as_job(
            command, task_description, result.output, start_time, &result.bg_pid, &result.bg_log_path);
        result.backgrounded = true;
        result.ok = true;
        return result;
    }

    while (!done) {
        if (should_cancel && should_cancel() && !sent_sigint) {
            kill(-pid_, SIGINT);
            sent_sigint = true;
        }

        if (timeout_seconds > 0.0) {
            double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - start_time).count();
            if (elapsed >= timeout_seconds) {
                drain_out();
                if (try_read_ctrl()) {
                    done = true;
                    break;
                }
                result.bg_job_id = detach_current_worker_as_job(
                    command, task_description, result.output, start_time, &result.bg_pid, &result.bg_log_path);
                result.backgrounded = true;
                result.ok = true;
                return result;
            }
        }

        struct pollfd fds[2];
        fds[0].fd = out_fd_;
        fds[0].events = POLLIN;
        fds[1].fd = ctrl_fd_;
        fds[1].events = POLLIN;

        int pr = poll(fds, 2, 50);
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }

        if (fds[0].revents & (POLLIN | POLLHUP)) {
            drain_out();
        }
        if (fds[1].revents & POLLIN) {
            if (try_read_ctrl()) {
                done = true;
            }
        }
        if ((fds[1].revents & POLLHUP) && !done) {
            drain_out();
            result.ok = false;
            if (worker_sandbox_.check_oom_killed()) {
                result.oom_killed = true;
                const uint64_t lim = worker_sandbox_.memory_max_bytes();
                result.error = "Python worker killed by cgroup OOM (memory limit exceeded";
                if (lim > 0 && lim != kJobMemoryUnlimited) {
                    result.error += ": " + format_bytes_human(lim);
                }
                result.error += ")";
            } else {
                result.error = "Python worker exited unexpectedly";
            }
            stop_worker();
            break;
        }
    }

    // Final drain to capture any trailing stdout/stderr flushed right before ctrl write
    drain_out();
    return result;
}

} // namespace ciel
