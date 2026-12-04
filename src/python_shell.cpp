#include "python_shell.hpp"

#include <csignal>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <nlohmann/json.hpp>
#include <poll.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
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
import io
import json
import os
import subprocess
import sys
import traceback

os.environ.setdefault("MPLBACKEND", "Agg")

ctrl_fd = 3
_pending_images = []
_MAX_IMAGES = 8
_MAX_IMAGE_BYTES = 10 * 1024 * 1024
_MAX_DIFF_FILE_BYTES = 2 * 1024 * 1024
_SKIP_BACKUP = object()
_diff_tracking_active = False
_touched_backups = {}
_touched_order = []

_real_open = builtins.open
_real_io_open = io.open
_real_os_open = os.open
_real_os_replace = os.replace
_real_os_rename = os.rename
_real_os_remove = os.remove
_real_os_unlink = os.unlink

def _should_track_path(abs_path: str) -> bool:
    return not (
        abs_path.startswith("/dev/")
        or abs_path.startswith("/proc/")
        or abs_path.startswith("/sys/")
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

def _tracked_open(file, mode="r", *args, **kwargs):
    m = kwargs.get("mode", mode) if isinstance(mode, str) else mode
    if isinstance(m, str) and any(ch in m for ch in ("w", "a", "x", "+")):
        _backup_file(file)
    return _real_open(file, mode, *args, **kwargs)

def _tracked_io_open(file, mode="r", *args, **kwargs):
    m = kwargs.get("mode", mode) if isinstance(mode, str) else mode
    if isinstance(m, str) and any(ch in m for ch in ("w", "a", "x", "+")):
        _backup_file(file)
    return _real_io_open(file, mode, *args, **kwargs)

def _tracked_os_open(path, flags, *args, **kwargs):
    write_flags = os.O_WRONLY | os.O_RDWR | os.O_CREAT | os.O_TRUNC | getattr(os, "O_APPEND", 0)
    if flags & write_flags:
        _backup_file(path)
    return _real_os_open(path, flags, *args, **kwargs)

def _tracked_os_replace(src, dst, *args, **kwargs):
    _backup_file(src)
    _backup_file(dst)
    return _real_os_replace(src, dst, *args, **kwargs)

def _tracked_os_rename(src, dst, *args, **kwargs):
    _backup_file(src)
    _backup_file(dst)
    return _real_os_rename(src, dst, *args, **kwargs)

def _tracked_os_remove(path, *args, **kwargs):
    _backup_file(path)
    return _real_os_remove(path, *args, **kwargs)

def _tracked_os_unlink(path, *args, **kwargs):
    _backup_file(path)
    return _real_os_unlink(path, *args, **kwargs)

builtins.open = _tracked_open
io.open = _tracked_io_open
os.open = _tracked_os_open
os.replace = _tracked_os_replace
os.rename = _tracked_os_rename
os.remove = _tracked_os_remove
os.unlink = _tracked_os_unlink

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
            "added": added,
            "removed": removed,
        })
    return diffs

def _infer_mime(data: bytes, path: str = "") -> str:
    if data.startswith(b"\x89PNG\r\n\x1a\n"):
        return "image/png"
    if data.startswith(b"\xff\xd8\xff"):
        return "image/jpeg"
    if data.startswith(b"GIF87a") or data.startswith(b"GIF89a"):
        return "image/gif"
    if data.startswith(b"RIFF") and data[8:12] == b"WEBP":
        return "image/webp"
    ext = os.path.splitext(path)[1].lower()
    if ext in (".jpg", ".jpeg"):
        return "image/jpeg"
    if ext == ".webp":
        return "image/webp"
    if ext == ".gif":
        return "image/gif"
    return "image/png"

def _append_image_bytes(data: bytes, mime: str):
    if not data or len(data) > _MAX_IMAGE_BYTES or len(_pending_images) >= _MAX_IMAGES:
        return
    b64 = base64.b64encode(data).decode("ascii")
    _pending_images.append(f"data:{mime};base64,{b64}")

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

env_globals = {
    "__name__": "__main__",
    "display_image": display_image,
}

def run_code(code: str) -> bool:
    lines = code.splitlines()
    # Support mixed or pure `!shell` magic lines (e.g. `!pip install ...`)
    if any(line.lstrip().startswith("!") for line in lines):
        py_buf = []
        ok = True
        for line in lines:
            stripped = line.lstrip()
            if stripped.startswith("!"):
                if py_buf:
                    if not exec_python("\n".join(py_buf)):
                        return False
                    py_buf.clear()
                cmd = stripped[1:].strip()
                if cmd:
                    proc = subprocess.run(cmd, shell=True, stdout=sys.stdout, stderr=sys.stderr)
                    sys.stdout.flush()
                    sys.stderr.flush()
                    if proc.returncode != 0:
                        print(f"[exit code {proc.returncode}]", file=sys.stderr, flush=True)
                        ok = False
            else:
                py_buf.append(line)
        if py_buf:
            if not exec_python("\n".join(py_buf)):
                return False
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
    except Exception:
        traceback.print_exc()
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
    ok = False
    _diff_tracking_active = True
    try:
        req = json.loads(raw)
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

} // namespace

PythonShell::PythonShell(std::string venv_dir)
    : venv_dir_(venv_dir.empty() ? default_venv_dir() : std::move(venv_dir)) {}

PythonShell::~PythonShell() {
    shutdown();
}

std::string PythonShell::initialize() {
    std::lock_guard<std::mutex> lock(mutex_);
    std::string err;
    if (!ensure_venv(err)) {
        return err;
    }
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

    if (pipe(in_pipe) != 0 || pipe(out_pipe) != 0 || pipe(ctrl_pipe) != 0) {
        err = "pipe() failed";
        for (int fd : {in_pipe[0], in_pipe[1], out_pipe[0], out_pipe[1], ctrl_pipe[0], ctrl_pipe[1]}) {
            if (fd >= 0) close(fd);
        }
        return false;
    }

    pid_t pid = fork();
    if (pid < 0) {
        err = "fork() failed starting Python worker";
        for (int fd : {in_pipe[0], in_pipe[1], out_pipe[0], out_pipe[1], ctrl_pipe[0], ctrl_pipe[1]}) {
            close(fd);
        }
        return false;
    }

    if (pid == 0) {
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

        std::string bin_dir = (fs::path(venv_dir_) / "bin").string();
        setenv("VIRTUAL_ENV", venv_dir_.c_str(), 1);
        const char* old_path = std::getenv("PATH");
        std::string new_path = bin_dir + (old_path ? (std::string(":") + old_path) : "");
        setenv("PATH", new_path.c_str(), 1);
        setenv("PYTHONUNBUFFERED", "1", 1);

        std::string py_bin = (fs::path(bin_dir) / "python").string();
        execl(py_bin.c_str(), py_bin.c_str(), "-u", "-c", kWorkerScript, nullptr);
        _exit(127);
    }

    close(in_pipe[0]);
    close(out_pipe[1]);
    close(ctrl_pipe[1]);

    set_nonblocking(out_pipe[0]);
    set_nonblocking(ctrl_pipe[0]);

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
        kill(pid_, SIGTERM);
        int status = 0;
        if (waitpid(pid_, &status, WNOHANG) == 0) {
            usleep(50000);
            if (waitpid(pid_, &status, WNOHANG) == 0) {
                kill(pid_, SIGKILL);
                waitpid(pid_, &status, 0);
            }
        }
        pid_ = -1;
    }
}

void PythonShell::shutdown() {
    std::lock_guard<std::mutex> lock(mutex_);
    stop_worker();
}

ShellResult PythonShell::execute(
    const std::string& command,
    const std::function<void(const std::string& chunk)>& on_output,
    const std::function<bool()>& should_cancel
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

    while (!done) {
        if (should_cancel && should_cancel() && !sent_sigint) {
            kill(pid_, SIGINT);
            sent_sigint = true;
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
            while (true) {
                ssize_t n = read(ctrl_fd_, buf, sizeof(buf));
                if (n > 0) {
                    ctrl_buf.append(buf, static_cast<size_t>(n));
                    size_t nl = ctrl_buf.find('\n');
                    if (nl != std::string::npos) {
                        std::string line = ctrl_buf.substr(0, nl);
                        try {
                            auto j = json::parse(line);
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
                        done = true;
                        break;
                    }
                } else {
                    break;
                }
            }
        }
        if ((fds[1].revents & POLLHUP) && !done) {
            drain_out();
            result.ok = false;
            result.error = "Python worker exited unexpectedly";
            stop_worker();
            break;
        }
    }

    // Final drain to capture any trailing stdout/stderr flushed right before ctrl write
    drain_out();
    return result;
}

} // namespace ciel
