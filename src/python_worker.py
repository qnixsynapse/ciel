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
# Mirrors ciel::kMaxDiffLines: cap emitted diff text so GUI diff rendering
# stays bounded; added/removed counts remain exact and truncation is noticed.
_MAX_DIFF_LINES = 600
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
        # Resolve symlinks so backup tracking keys match _confirm_outside_workspace
        # and _is_within_workspace (both operate on realpath-resolved targets).
        abs_path = os.path.realpath(os.path.abspath(path))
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
        _warn_raw_text_overwrite(file, m)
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
                truncated = 0
                for line in udiff:
                    if line.startswith("--- ") or line.startswith("+++ "):
                        continue
                    if line.startswith("+"):
                        added += 1
                    elif line.startswith("-"):
                        removed += 1
                    if len(filtered) >= _MAX_DIFF_LINES:
                        truncated += 1
                        continue
                    if not line.endswith("\n"):
                        line += "\n"
                    filtered.append(line)
                if truncated:
                    filtered.append("[... %d more lines not shown ...]\n" % truncated)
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
        _append_media_bytes(raw, mime or _infer_mime(raw), strict=True)
        return
    if isinstance(obj, os.PathLike) or isinstance(obj, str):
        path = os.fspath(obj)
        with open(path, "rb") as f:
            raw = f.read(_MAX_IMAGE_BYTES + 1)
        _append_media_bytes(raw, mime or _infer_mime(raw, path), strict=True)
        return
    if _try_capture_repr_image(obj):
        return
    save_fn = getattr(obj, "save", None)
    if callable(save_fn):
        buf = io.BytesIO()
        save_fn(buf, format="PNG")
        _append_media_bytes(buf.getvalue(), mime or "image/png", strict=True)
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
            state = _proc_state(pid)
            # Missing /proc entry or zombie (exited but unreaped) both mean dead.
            return state is not None and state != "Z"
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

class _Helper:
    """Background ACP helper control: helper.spawn(prompt, ...), helper.steer(id, message, mode=...), helper.stop(id)."""

    @staticmethod
    def _rpc(payload: dict) -> dict:
        os.write(ctrl_fd, (json.dumps(payload) + "\n").encode("utf-8"))
        resp_line = sys.stdin.readline()
        if not resp_line:
            raise RuntimeError("helper RPC failed: control channel closed (worker may be backgrounded)")
        resp = json.loads(resp_line)
        if not resp.get("ok"):
            raise RuntimeError(resp.get("error") or "helper RPC failed")
        return resp

    @classmethod
    def spawn(cls, prompt: str, agent=None, task: str = "", cwd=None, model=None, env=None) -> dict:
        """Spawn a background ACP agent helper and return its snapshot dict (id, status, log_path, ...).

        `agent` selects a configured ACP agent profile by name/id; omit (or "ciel") for the local ciel agent.
        """
        if not isinstance(prompt, str) or not prompt.strip():
            raise ValueError("'prompt' must be a non-empty string")
        req = {"type": "helper_spawn", "prompt": prompt, "task": "" if task is None else str(task)}
        if agent is not None:
            req["agent"] = str(agent)
        if cwd is not None:
            cwd_val = os.fspath(cwd)
            req["cwd"] = os.fsdecode(cwd_val) if isinstance(cwd_val, bytes) else cwd_val
        if model:
            req["model"] = str(model)
        if env:
            env_dict = {}
            for k, v in env.items():
                ks = os.fsdecode(k) if isinstance(k, bytes) else str(k)
                vs = os.fsdecode(v) if isinstance(v, bytes) else str(v)
                env_dict[ks] = vs
            req["env"] = env_dict
        return cls._rpc(req).get("helper")

    @classmethod
    def steer(cls, helper_id: int, message: str, mode: str = "cancel_and_reprompt") -> dict:
        """Steer a running helper on the same ACP session.

        mode "cancel_and_reprompt" (default): cancel the in-flight turn, then prompt with `message`.
        mode "queue": run `message` right after the current turn finishes.
        """
        if mode not in ("cancel_and_reprompt", "queue"):
            raise ValueError("mode must be 'cancel_and_reprompt' or 'queue'")
        if not isinstance(message, str) or not message.strip():
            raise ValueError("'message' must be a non-empty string")
        resp = cls._rpc({"type": "helper_steer", "id": int(helper_id), "message": message, "mode": mode})
        return resp.get("helper")

    @classmethod
    def stop(cls, helper_id: int) -> dict:
        """Cancel and terminate a background helper; returns its final snapshot."""
        resp = cls._rpc({"type": "helper_stop", "id": int(helper_id)})
        return resp.get("helper")

class _Helpers:
    """Background ACP helper monitoring: helpers.monitor(helper_id=None, tail=20, include_finished=True)."""

    @staticmethod
    def _rpc(payload: dict) -> dict:
        return _Helper._rpc(payload)

    @classmethod
    def monitor(cls, helper_id=None, tail: int = 20, include_finished: bool = True) -> list:
        """Return live snapshot dicts for helpers (one if `helper_id` given), each with an output `tail`."""
        req = {"type": "helpers_monitor", "tail": int(tail), "include_finished": bool(include_finished)}
        if helper_id is not None:
            req["id"] = int(helper_id)
        return cls._rpc(req).get("helpers")

helper = _Helper()
helpers = _Helpers()
helper.monitor = helpers.monitor  # convenience alias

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
        parent = os.path.dirname(p) or "."
        os.makedirs(parent, exist_ok=True)
        fd, tmp = tempfile.mkstemp(prefix=".ciel_watch_tmp_", dir=parent)
        try:
            with os.fdopen(fd, "w", encoding="utf-8") as f:
                json.dump(cfg, f, indent=2)
                f.write("\n")
            _real_os_replace(tmp, p)
        except Exception:
            try:
                if os.path.lexists(tmp):
                    _real_os_remove(tmp)
            except OSError:
                pass
            raise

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
        parent = os.path.dirname(p) or "."
        os.makedirs(parent, exist_ok=True)
        fd, tmp = tempfile.mkstemp(prefix=".ciel_calendar_tmp_", dir=parent)
        try:
            with os.fdopen(fd, "w", encoding="utf-8") as f:
                json.dump(items, f, indent=2)
                f.write("\n")
            _real_os_replace(tmp, p)
        except Exception:
            try:
                if os.path.lexists(tmp):
                    _real_os_remove(tmp)
            except OSError:
                pass
            raise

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
        if "id" in kwargs:
            raise ValueError("calendar.update: 'id' cannot be overwritten; remove, add, or update fields only")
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
                with _real_open(p, "rb") as src:
                    raw_old = src.read()
                old_text = raw_old.decode("utf-8", "replace")
                old_bytes = len(raw_old)
                new_bytes = len(content.encode("utf-8"))
                if not force and old_bytes >= 64 and new_bytes * 4 < old_bytes:
                    raise ValueError(
                        f"Refusing suspiciously truncated overwrite of {p} "
                        f"({new_bytes} bytes < 25% of existing {old_bytes} bytes); pass force=True to allow"
                    )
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
    "helper": {
        "summary": "Spawn, steer, and stop background ACP helper agents.",
        "description": (
            "helper (preloaded global; no import needed; background ACP subagents)\n"
            "- helper.spawn(prompt, agent=None, task='', cwd=None, model=None, env=None): spawns a background ACP agent helper (agent = configured profile name/id; omit for local ciel) and returns its snapshot dict (id, status, log_path, ...).\n"
            "- helper.steer(helper_id, message, mode='cancel_and_reprompt'): redirects an in-flight helper turn on the same ACP session (mode 'queue' runs the message after the current turn).\n"
            "- helper.stop(helper_id): cancels and terminates a helper.\n"
            "- helper.monitor(helper_id=None, tail=20, include_finished=True): alias of helpers.monitor."
        ),
    },
    "helpers": {
        "summary": "Monitor background ACP helpers (status snapshots + output tails).",
        "description": (
            "helpers (preloaded global; no import needed)\n"
            "- helpers.monitor(helper_id=None, tail=20, include_finished=True): returns snapshot dicts for helpers (all, or one by id), each with status, elapsed_seconds, last_thought, last_tool, last_message, total_events, log_path, and a recent output `tail`."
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
        # Bound/unbound methods and aliases (e.g. helper.monitor -> helpers.monitor):
        # resolve through the owning object or class.
        for attr in ("__self__", "__func__"):
            owner = getattr(target, attr, None)
            if owner is None:
                continue
            for name, obj in _PRELOADED_GLOBAL_TARGETS.items():
                if obj is owner or (isinstance(owner, type) and isinstance(obj, owner)):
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
    "helper": helper,
    "helpers": helpers,
    "jobs": jobs,
    "memory": memory,
    "skills": skills,
    "watch": watch,
}

_IMPORT_PROXY_NAMES = ("file", "helper", "helpers", "jobs", "memory", "watch", "skills")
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

env_globals = {"__name__": "__main__", **_PRELOADED_GLOBAL_TARGETS}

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
