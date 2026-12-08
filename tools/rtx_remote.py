#!/usr/bin/env python
"""Remote test harness for the RTX PC: copy, launch, collect, clean up.

The RTX machine is someone's personal PC, reached over SSH with a key. The rules this script
enforces, so no caller can break them by accident:

- Everything stays under one folder (the configured "root"). Nothing is installed, no setting
  (system, driver, security) is touched; only portable files are copied.
- No window opens on the user's screen unless the caller passes --window-ok (or sets
  LU_RTX_WINDOW_OK=1), which it may only do after the user has been told and agreed ("WINDOW OK").
  Without it every Godot run must be --headless, and the probe creates no surface.
- A windowed run is short (at most WINDOW_MAX_SECONDS, then it is stopped), opens a normal window
  that does not take the keyboard focus, and only starts when the PC looks idle: `preflight` checks
  the GPU load and, inside the user's session, whether a fullscreen app is in front and whether a
  known game is running, and refuses otherwise. Nothing about what the user is doing leaves that
  PC: the check itself reduces what it sees to those two yes/no answers (no process, app or window
  name is returned, printed or logged). Every windowed run is logged in docs/RTX_WINDOWED_RUNS.md
  (when, what, how long, outcome, the preflight's answers).
- Every process this script starts runs from inside the folder; `cleanup` stops exactly those
  (matched by executable path) and removes the scheduled tasks it created (name prefix below).

Configuration: tools/.rtx_remote.json (git-ignored), every value required, e.g.
    {"host": "rtx-pc.example", "user": "tester", "key": "~/.ssh/id_rtx_test",
     "root": "C:\\\\Users\\\\tester\\\\rtx-test"}
or the environment variables LU_RTX_HOST, LU_RTX_USER, LU_RTX_KEY and LU_RTX_ROOT. "root" is the
one folder on the remote PC this script works in; there is no default, so it is never guessed.

Commands:
    status                       read-only: GPU, driver, load, logged-on sessions, free space, our
                                 folder, our processes and tasks
    deploy [--godot] [--validation-layer]
                                 copy the project (demo, tests, addon with its DLLs and, when fetched,
                                 the NVIDIA runtime in bin/nvidia/) and the tools (vk_probe.exe,
                                 unit_tests.exe, sl_probe.exe and medium_launcher.exe if built);
                                 --godot also copies Godot; --validation-layer copies the Khronos
                                 validation layer (DLL + manifest, portable files) from the local
                                 Vulkan SDK into tools/vklayer/
    probe                        run vk_probe.exe, sl_probe.exe (Streamline's DLSS verdict and
                                 requirements, if deployed) and the unit tests over SSH (no window)
    run NAME [--env K=V]... -- ARGS...
                                 run Godot over SSH (a non-interactive session; ARGS must include
                                 --headless); log and exit code in runs\\NAME\\
    session NAME [--env K=V]... -- ARGS...
                                 run Godot inside the user's interactive desktop session through a
                                 one-shot scheduled task (needed for a real swapchain). Hidden
                                 launcher, no console. --headless required unless --window-ok; with
                                 --window-ok: preflight first, a normal window without focus, at
                                 most WINDOW_MAX_SECONDS, logged in docs/RTX_WINDOWED_RUNS.md.
                                 --medium-integrity starts Godot through medium_launcher.exe at
                                 medium integrity: UAC is off on that PC, so every process is
                                 elevated and the Vulkan loader would ignore VK_ADD_LAYER_PATH;
                                 --validation adds that for tools/vklayer/ (and --gpu-validation)
    preflight                    read-only: is the PC idle enough for a short window? (GPU load,
                                 fullscreen app in front yes/no, known game running yes/no)
    push LOCAL SUBDIR            copy a local folder -- an exported game -- into the test folder's
                                 SUBDIR (replacing it), each file checked by SHA-256 after the copy;
                                 portable files only, nothing is installed
    session NAME --exe SUBDIR\\GAME.exe ...
                                 the same session run, of that executable (an exported game) instead of
                                 the editor binary: no --path; every rule above applies unchanged
    collect NAME                 fetch runs\\NAME\\ (log, exit code, PNG captures) to build/rtx/NAME/
    cleanup [--purge]            stop our processes, delete our tasks; --purge removes the folder
    selftest                     all of the above without a window (deploy, probe, SSH and session
                                 runs, capture collection, window refusal, nothing left running)

Screenshots come from inside Godot (a test script saves viewport captures into its run folder),
never from the user's desktop.
"""
from __future__ import annotations

import base64
import hashlib
import json
import os
import shutil
import subprocess
import sys
import tarfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
CONFIG = Path(__file__).with_name(".rtx_remote.json")
LOCAL_OUT = ROOT / "build" / "rtx"
STAGE = ROOT / "build" / "rtx_stage"
TASK_PREFIX = "claude-rtx-test-"
WINDOW_MAX_SECONDS = 120  # the user's condition for windowed runs: brief, at most about two minutes
WINDOW_LOG = ROOT / "docs" / "RTX_WINDOWED_RUNS.md"
GPU_BUSY_PERCENT = 25  # average GPU load above this: someone is using the GPU (a game, a render)
# Known games: running at all means "the user is playing". Known launchers count only when in front
# (they idle in the background on many PCs). The preflight compares against these lists on the PC
# and returns only the yes/no answer.
GAME_PROCESSES = [
    "minecraft", "minecraft.windows", "robloxplayerbeta", "fortniteclient-win64-shipping", "valorant-win64-shipping",
    "cs2", "dota2", "gta5", "gta5_enhanced", "rdr2", "eldenring", "overwatch", "r5apex", "leagueoflegends",
]
LAUNCHER_PROCESSES = [
    "steam", "steamwebhelper", "epicgameslauncher", "battle.net", "galaxyclient", "riotclientservices", "leagueclient",
    "origin", "eadesktop", "ubisoftconnect", "upc", "xboxapp",
]
# The only fields the preflight may return from the user's session.
PREFLIGHT_FIELDS = {"fullscreen_in_front", "game_running"}
GODOT_EXES = ["Godot_v4.7.2-stable_win64.exe", "Godot_v4.7.2-stable_win64_console.exe"]


def load_config() -> dict:
    cfg = {}
    if CONFIG.exists():
        cfg.update(json.loads(CONFIG.read_text(encoding="utf-8")))
    required = ("host", "user", "key", "root")
    for key in required:
        env = os.environ.get(f"LU_RTX_{key.upper()}")
        if env:
            cfg[key] = env
    missing = [k for k in required if not str(cfg.get(k) or "").strip()]
    if missing:
        sys.exit(f"rtx_remote: missing {', '.join(missing)} in tools/{CONFIG.name} (or LU_RTX_HOST/USER/KEY/ROOT); "
                 "see the example at the top of tools/rtx_remote.py")
    cfg["key"] = str(Path(os.path.expanduser(cfg["key"])))
    return cfg


class Remote:
    def __init__(self, cfg: dict):
        self.cfg = cfg
        self.root = cfg["root"].rstrip("\\")
        self.target = f"{cfg['user']}@{cfg['host']}"
        self.base = ["-i", cfg["key"], "-o", "BatchMode=yes", "-o", "ConnectTimeout=20", "-o", "LogLevel=ERROR"]

    def ps(self, script: str, timeout: int = 120, check: bool = True) -> tuple[int, str]:
        """Runs a PowerShell script remotely (encoded, so no quoting issues)."""
        script = "$ProgressPreference = 'SilentlyContinue'\n" + script  # no CLIXML progress records
        encoded = base64.b64encode(script.encode("utf-16-le")).decode("ascii")
        cmd = ["ssh"] + self.base + [self.target, f"powershell -NoProfile -NonInteractive -EncodedCommand {encoded}"]
        try:
            p = subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=timeout)
        except subprocess.TimeoutExpired:
            if check:
                sys.exit("rtx_remote: remote command timed out")
            return 124, ""
        out = (p.stdout + p.stderr).replace("\r\n", "\n")
        # PowerShell serialises stray progress/error records onto stderr as CLIXML.
        out = "\n".join(line for line in out.split("\n") if not line.startswith(("#< CLIXML", "<Objs ")))
        if check and p.returncode != 0:
            sys.exit(f"rtx_remote: remote command failed ({p.returncode}):\n{out}")
        return p.returncode, out

    def scp_to(self, local: Path, remote_path: str, timeout: int = 1800) -> None:
        dest = f"{self.target}:{remote_path.replace(chr(92), '/')}"
        p = subprocess.run(["scp"] + self.base + [str(local), dest], capture_output=True, text=True, timeout=timeout)
        if p.returncode != 0:
            sys.exit(f"rtx_remote: copy failed: {p.stderr.strip()}")

    def scp_from(self, remote_path: str, local: Path, timeout: int = 600) -> bool:
        local.parent.mkdir(parents=True, exist_ok=True)
        src = f"{self.target}:{remote_path.replace(chr(92), '/')}"
        p = subprocess.run(["scp", "-r"] + self.base + [src, str(local)], capture_output=True, text=True, timeout=timeout)
        return p.returncode == 0


def q(path: str) -> str:
    """PowerShell single-quoted literal."""
    return "'" + path.replace("'", "''") + "'"


# --- commands ------------------------------------------------------------------------------------

def cmd_status(r: Remote) -> int:
    _, out = r.ps(f"""
$ErrorActionPreference = 'SilentlyContinue'
'host: ' + $env:COMPUTERNAME
'gpu: ' + (& nvidia-smi --query-gpu=name,driver_version,utilization.gpu,memory.used --format=csv,noheader)
'interactive session: ' + $(if ((& query user) -match 'Active') {{ 'yes' }} else {{ 'no' }})
'free C: GB: ' + [math]::Round((Get-PSDrive C).Free / 1GB, 1)
$root = {q(r.root)}
'folder: ' + $(if (Test-Path $root) {{ $root + ' (' + [math]::Round(((Get-ChildItem $root -Recurse -File | Measure-Object Length -Sum).Sum) / 1MB, 1) + ' MB)' }} else {{ 'absent' }})
'our processes:'; Get-CimInstance Win32_Process | Where-Object {{ $_.ExecutablePath -like ($root + '\\*') -or $_.CommandLine -like ('*' + $root + '*') }} | ForEach-Object {{ '  ' + $_.ProcessId + ' ' + $_.Name }}
'our tasks:'; Get-ScheduledTask -TaskName '{TASK_PREFIX}*' | ForEach-Object {{ '  ' + $_.TaskName + ' ' + $_.State }}
""")
    print(out.strip())
    return 0


def vulkan_sdk_bin() -> Path:
    """The local Vulkan SDK's Bin folder (VULKAN_SDK or tools/.vulkan_sdk_path, as tests/run_all.py)."""
    configured = os.environ.get("VULKAN_SDK") or ""
    path_file = ROOT / "tools" / ".vulkan_sdk_path"
    if not configured and path_file.exists():
        configured = path_file.read_text(encoding="utf-8").strip()
    sdk_bin = Path(configured) / "Bin"
    if not configured or not (sdk_bin / "VkLayer_khronos_validation.json").exists():
        sys.exit("rtx_remote: no Vulkan SDK with the validation layer: set VULKAN_SDK or tools/.vulkan_sdk_path")
    return sdk_bin


def stage_project(validation_layer: bool = False) -> list[Path]:
    """Build the tarballs to copy: the project (always) and the tools."""
    if STAGE.exists():
        shutil.rmtree(STAGE)
    project = STAGE / "project"
    project.mkdir(parents=True)
    for name in ("project.godot", "icon.svg"):
        if (ROOT / name).exists():
            shutil.copy2(ROOT / name, project / name)
    ignore = shutil.ignore_patterns("*.lib", "*.exp", "*.pdb", "~*", "*.import")
    shutil.copytree(ROOT / "demo", project / "demo", ignore=ignore)
    shutil.copytree(ROOT / "tests", project / "tests", ignore=shutil.ignore_patterns("unit", "__pycache__", "*.py"))
    shutil.copytree(ROOT / "addons" / "latency_upscaling", project / "addons" / "latency_upscaling", ignore=ignore)
    tools = STAGE / "tools"
    tools.mkdir()
    for exe in (ROOT / "build" / "tools" / "vk_probe.exe", ROOT / "build" / "unit_tests" / "unit_tests.exe"):
        if not exe.exists():
            sys.exit(f"rtx_remote: {exe.relative_to(ROOT)} missing: build it (tools/build.py vk_probe tests)")
        shutil.copy2(exe, tools / exe.name)
    for optional in ("sl_probe.exe", "medium_launcher.exe"):
        exe = ROOT / "build" / "tools" / optional
        if exe.exists():
            shutil.copy2(exe, tools / exe.name)
    if validation_layer:
        sdk_bin = vulkan_sdk_bin()
        layer = tools / "vklayer"
        layer.mkdir()
        for name in ("VkLayer_khronos_validation.dll", "VkLayer_khronos_validation.json"):
            shutil.copy2(sdk_bin / name, layer / name)
    out = STAGE / "project_and_tools.tar.gz"
    with tarfile.open(out, "w:gz") as tar:
        tar.add(project, arcname="project")
        tar.add(tools, arcname="tools")
    return [out]


def stage_godot() -> Path:
    godot_dir = Path((ROOT / "tools" / ".godot_path").read_text(encoding="utf-8").strip()).parent
    out = STAGE / "godot.tar.gz"
    with tarfile.open(out, "w:gz") as tar:
        for exe in GODOT_EXES:
            tar.add(godot_dir / exe, arcname=f"godot/{exe}")
    return out


def cmd_deploy(r: Remote, with_godot: bool, validation_layer: bool = False) -> int:
    archives = stage_project(validation_layer)
    _, out = r.ps(f"$r = {q(r.root)}; if (Test-Path (Join-Path $r 'godot\\{GODOT_EXES[0]}')) {{ 'yes' }} else {{ 'no' }}")
    if with_godot or out.strip() != "yes":
        archives.append(stage_godot())
    r.ps(f"New-Item -ItemType Directory -Force -Path {q(r.root)}, {q(r.root + chr(92) + 'runs')} | Out-Null\n"
         f"foreach ($p in @({q(r.root + chr(92) + 'project')}, {q(r.root + chr(92) + 'tools')})) "
         "{ if (Test-Path $p) { Remove-Item -Recurse -Force $p } }\nexit 0")
    for archive in archives:
        size = archive.stat().st_size / 1e6
        print(f"copying {archive.name} ({size:.1f} MB)...", flush=True)
        remote_archive = f"{r.root}\\{archive.name}"
        r.scp_to(archive, remote_archive)
        r.ps(f"tar -xzf {q(remote_archive)} -C {q(r.root)}; if ($LASTEXITCODE) {{ exit $LASTEXITCODE }}; Remove-Item {q(remote_archive)}", timeout=600)
    shutil.rmtree(STAGE)
    print(f"deployed to {r.cfg['host']}:{r.root}")
    # A fresh project has no .godot/extension_list.cfg yet: without an import the addon is not loaded.
    code = cmd_run(r, "import", ["--headless", "--import"], False, 300)
    print("project imported" if code == 0 else f"rtx_remote: the headless import failed ({code})")
    return code


def cmd_probe(r: Remote) -> int:
    runtime = r.root + r"\project\addons\latency_upscaling\bin\nvidia"
    # sl_probe runs with a time limit and is stopped when it exceeds it (its progress goes to stderr).
    sl_run = (f"$exe = Join-Path $t 'sl_probe.exe'; if (Test-Path $exe) {{ "
              f"$o = Join-Path $t 'sl_probe.out'; $e = Join-Path $t 'sl_probe.err'; "
              f"$p = Start-Process -FilePath $exe -ArgumentList ('\"' + {q(runtime)} + '\"'), '--verbose' -NoNewWindow -PassThru "
              f"-RedirectStandardOutput $o -RedirectStandardError $e; "
              f"if (-not $p.WaitForExit(90000)) {{ Stop-Process -Id $p.Id -Force; 'STDERR sl_probe: stopped after 90 s' }}; "
              f"Get-Content $o; Get-Content $e | ForEach-Object {{ 'STDERR ' + $_ }}; Remove-Item $o, $e }} "
              f"else {{ '{{\"skipped\": \"sl_probe.exe not deployed\"}}' }}")
    code, out = r.ps(f"$t = {q(r.root + chr(92) + 'tools')}; & (Join-Path $t 'vk_probe.exe'); '---SL---'; {sl_run}; "
                     "'---UNIT---'; & (Join-Path $t 'unit_tests.exe') | Select-Object -Last 3",
                     timeout=400, check=False)
    LOCAL_OUT.mkdir(parents=True, exist_ok=True)
    (LOCAL_OUT / "probe.txt").write_text(out, encoding="utf-8")
    probe, _, rest = out.partition("---SL---")
    sl, _, unit = rest.partition("---UNIT---")
    for line in sl.splitlines():
        if line.startswith("STDERR ") and not line.startswith("STDERR sl_probe:"):
            continue  # Streamline's own console chatter
        if line.startswith("STDERR sl_probe:"):
            print(line[len("STDERR "):])
    for part in (probe, sl):
        # The JSON object is the last line starting with "{" (sl_probe's signature check prints first).
        lines = [line for line in part.strip().splitlines() if line.startswith("{")]
        try:
            print(json.dumps(json.loads(lines[-1]), indent=2))
        except (IndexError, json.JSONDecodeError):
            print(part.strip())
    print(unit.strip())
    return code


PREFLIGHT_PS = r"""
Add-Type @'
using System;
using System.Runtime.InteropServices;
public static class LuWin {
    [StructLayout(LayoutKind.Sequential)] public struct RECT { public int L, T, R, B; }
    [StructLayout(LayoutKind.Sequential)] public struct MONITORINFO { public int cbSize; public RECT rcMonitor, rcWork; public int dwFlags; }
    [DllImport("user32.dll")] public static extern IntPtr GetForegroundWindow();
    [DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr h, out RECT r);
    [DllImport("user32.dll")] public static extern uint GetWindowThreadProcessId(IntPtr h, out uint pid);
    [DllImport("user32.dll")] public static extern IntPtr MonitorFromWindow(IntPtr h, uint flags);
    [DllImport("user32.dll")] public static extern bool GetMonitorInfo(IntPtr m, ref MONITORINFO i);
}
'@
# Everything below stays on this PC: names are compared here and only two yes/no answers are
# written out (no process, app or window name).
$games = @(__GAMES__)
$launchers = @(__LAUNCHERS__)
$shell = @('explorer', 'shellexperiencehost', 'searchhost', 'startmenuexperiencehost', 'lockapp')
$fullscreen = $false
$launcherInFront = $false
$h = [LuWin]::GetForegroundWindow()
if ($h -ne [IntPtr]::Zero) {
    $procId = 0; [void][LuWin]::GetWindowThreadProcessId($h, [ref]$procId)
    $p = Get-Process -Id $procId -ErrorAction SilentlyContinue
    $front = if ($p) { $p.ProcessName.ToLower() } else { '' }
    $r = New-Object LuWin+RECT; [void][LuWin]::GetWindowRect($h, [ref]$r)
    $mi = New-Object LuWin+MONITORINFO; $mi.cbSize = [Runtime.InteropServices.Marshal]::SizeOf($mi)
    [void][LuWin]::GetMonitorInfo([LuWin]::MonitorFromWindow($h, 2), [ref]$mi)
    $m = $mi.rcMonitor
    $fullscreen = ($r.L -le $m.L -and $r.T -le $m.T -and $r.R -ge $m.R -and $r.B -ge $m.B) -and ($shell -notcontains $front)
    $launcherInFront = $launchers -contains $front
    $front = $null; $p = $null
}
$gameRunning = @(Get-Process -ErrorAction SilentlyContinue | Where-Object { $games -contains $_.ProcessName.ToLower() }).Count -gt 0
@{ fullscreen_in_front = [bool]$fullscreen; game_running = [bool]($gameRunning -or $launcherInFront) } |
    ConvertTo-Json -Compress | Set-Content -Path (Join-Path $env:LU_RUN_DIR 'preflight.json') -Encoding UTF8
"""


def preflight_script() -> str:
    """The check that runs inside the user's session, with the game and launcher lists filled in."""
    listed = lambda names: ", ".join("'" + n.replace("'", "") + "'" for n in names)  # noqa: E731
    return PREFLIGHT_PS.replace("__GAMES__", listed(GAME_PROCESSES)).replace("__LAUNCHERS__", listed(LAUNCHER_PROCESSES))


def preflight_answers(raw: str) -> dict | None:
    """The preflight's JSON reduced to the allowed fields, or None when it holds anything else
    (then nothing of it is shown or logged)."""
    try:
        answers = json.loads(raw.strip().splitlines()[-1].lstrip("\ufeff"))
    except (json.JSONDecodeError, IndexError):
        return None
    if not isinstance(answers, dict) or set(answers) != PREFLIGHT_FIELDS or not all(isinstance(v, bool) for v in answers.values()):
        return None
    return answers


def preflight_summary(gpu_load: float, answers: dict) -> tuple[list[str], str]:
    """(problems, summary) for the log: the GPU load and the two yes/no answers, nothing else."""
    problems = []
    if gpu_load < 0:
        problems.append("GPU load unknown")
    elif gpu_load > GPU_BUSY_PERCENT:
        problems.append("GPU busy")
    if answers["fullscreen_in_front"]:
        problems.append("fullscreen app in front")
    if answers["game_running"]:
        problems.append("game running")
    load = f"GPU {gpu_load:.0f} %" if gpu_load >= 0 else "GPU load unknown"
    summary = (f"{load}, {'a' if answers['fullscreen_in_front'] else 'no'} fullscreen app in front, "
               f"{'a' if answers['game_running'] else 'no'} game running")
    return problems, summary


def cmd_preflight(r: Remote, quiet: bool = False) -> tuple[bool, str]:
    """Is the PC idle enough for a short window? Read-only. Returns (ok, summary)."""
    # GPU load over a few seconds (over SSH: nvidia-smi sees every session).
    _, gpu = r.ps("$v = @(); 1..5 | ForEach-Object { $v += [int](nvidia-smi --query-gpu=utilization.gpu --format=csv,noheader,nounits); "
                  "Start-Sleep -Milliseconds 600 }; ($v | Measure-Object -Average).Average", check=False)
    try:
        gpu_load = float(gpu.strip().splitlines()[-1])
    except (ValueError, IndexError):
        gpu_load = -1.0
    # The foreground window can only be seen from inside the user's session: a hidden one-shot task.
    d = run_dir(r, "preflight")
    task = TASK_PREFIX + "preflight"
    # The check script is copied over (a command line through SSH is limited to 8191 characters).
    r.ps(f"$d = {q(d)}; Remove-Item -Recurse -Force -ErrorAction SilentlyContinue $d; New-Item -ItemType Directory -Force -Path $d | Out-Null")
    STAGE.mkdir(parents=True, exist_ok=True)
    local_ps1 = STAGE / "preflight.ps1"
    local_ps1.write_text(preflight_script(), encoding="utf-8-sig")
    ps1 = d + "\\preflight.ps1"
    r.scp_to(local_ps1, ps1)
    local_ps1.unlink()
    # VBScript: runs the check hidden (window style 0) inside the user's session and waits for it.
    vbs = (f'Set sh = CreateObject("WScript.Shell")\r\n'
           f'sh.Environment("Process")("LU_RUN_DIR") = "{d}"\r\n'
           f'sh.Run "powershell.exe -NoProfile -NonInteractive -ExecutionPolicy Bypass -File ""{ps1}""", 0, True\r\n')
    code, out = r.ps(f"""
$d = {q(d)}
if (-not ((& query user) -match 'Active')) {{ 'NO_INTERACTIVE_SESSION'; exit 3 }}
Set-Content -Path (Join-Path $d 'preflight.vbs') -Value {q(vbs)} -Encoding ASCII
$action = New-ScheduledTaskAction -Execute 'wscript.exe' -Argument ('//B //NoLogo "' + (Join-Path $d 'preflight.vbs') + '"')
$principal = New-ScheduledTaskPrincipal -UserId $env:USERNAME -LogonType Interactive
Register-ScheduledTask -TaskName {q(task)} -Action $action -Principal $principal -Force | Out-Null
Start-ScheduledTask -TaskName {q(task)}
$deadline = (Get-Date).AddSeconds(30)
while (-not (Test-Path (Join-Path $d 'preflight.json')) -and (Get-Date) -lt $deadline) {{ Start-Sleep -Milliseconds 500 }}
Unregister-ScheduledTask -TaskName {q(task)} -Confirm:$false
if (Test-Path (Join-Path $d 'preflight.json')) {{ Get-Content (Join-Path $d 'preflight.json') -Raw }} else {{ 'NO_RESULT' }}
Remove-Item -Recurse -Force $d
""", timeout=90, check=False)
    def refuse(reason: str) -> tuple[bool, str]:
        if not quiet:
            print("BUSY  " + reason)
        return False, reason

    if "NO_INTERACTIVE_SESSION" in out:
        return refuse("nobody is logged on interactively")
    answers = preflight_answers(out)
    if answers is None:
        return refuse("the preflight gave no usable answer")  # its output is never echoed
    problems, summary = preflight_summary(gpu_load, answers)
    if not quiet:
        print(("OK    " if not problems else "BUSY  ") + summary + ("" if not problems else "; " + "; ".join(problems)))
    # The return (used for the run-log row and the "not idle" message) is always the clean
    # summary -- the GPU load + the two yes/no answers, nothing else. The problems are only
    # annotated on the console line above, never written to the repository log.
    return not problems, summary


def log_windowed_run(name: str, args: list[str], when: str, seconds: str, outcome: str, preflight: str) -> None:
    if not WINDOW_LOG.exists():
        WINDOW_LOG.write_text(
            "# Windowed runs on the RTX test PC\n\n"
            "Every run that opened a window on the user's RTX 5080 PC (after the user's \"WINDOW OK\"), written by\n"
            "`tools/rtx_remote.py session --window-ok`. Runs are short (at most "
            f"{WINDOW_MAX_SECONDS} s), in a normal window that does not take the\n"
            "keyboard focus, and start only when `preflight` finds the PC idle (GPU load, no fullscreen app or game in front).\n\n"
            "| Start (the RTX PC's local time) | Run | What | Duration | Outcome | PC state before |\n"
            "|---|---|---|---|---|---|\n", encoding="utf-8", newline="\n")
    what = " ".join(a for a in args if not a.startswith("--log-file")).replace("|", "\\|")
    with WINDOW_LOG.open("a", encoding="utf-8", newline="\n") as f:
        f.write(f"| {when} | {name} | `{what}` | {seconds} s | {outcome} | {preflight.replace('|', '/')} |\n")


def godot_args_ok(args: list[str], window_ok: bool) -> None:
    if "--headless" not in args and not window_ok:
        sys.exit("rtx_remote: refusing a Godot run that would open a window on the user's screen. Add --headless, "
                 "or pass --window-ok only after the user has agreed (\"WINDOW OK\").")


def run_dir(r: Remote, name: str) -> str:
    if not name.replace("_", "").replace("-", "").isalnum():
        sys.exit("rtx_remote: run names may only contain letters, digits, - and _")
    return f"{r.root}\\runs\\{name}"


def env_ok(env: dict[str, str]) -> None:
    for key, value in env.items():
        if not key.replace("_", "").isalnum() or '"' in value or "'" in value:
            sys.exit(f"rtx_remote: unsupported environment entry {key}={value}")


def cmd_run(r: Remote, name: str, args: list[str], window_ok: bool, timeout: int, env: dict[str, str] | None = None) -> int:
    godot_args_ok(args, window_ok)
    d = run_dir(r, name)
    exe = f"{r.root}\\godot\\{GODOT_EXES[1]}"  # console wrapper: output reaches the log file
    arglist = ", ".join(q(a) for a in ["--path", f"{r.root}\\project", "--log-file", f"{d}\\godot.log"] + args)
    code, out = r.ps(f"""
$d = {q(d)}; Remove-Item -Recurse -Force -ErrorAction SilentlyContinue $d; New-Item -ItemType Directory -Force -Path $d | Out-Null
$env:LU_RUN_DIR = $d  # test scripts save their captures here (tests/remote_capture.gd)
{"".join(f"$env:{k} = {q(v)}" + chr(10) for k, v in (env or {}).items())}
$p = Start-Process -FilePath {q(exe)} -ArgumentList @({arglist}) -WorkingDirectory $d -PassThru -NoNewWindow `
     -RedirectStandardOutput (Join-Path $d 'stdout.txt') -RedirectStandardError (Join-Path $d 'stderr.txt')
$null = $p.Handle  # without a cached handle ExitCode stays empty after the process exits
if (-not $p.WaitForExit({timeout * 1000})) {{
    Get-CimInstance Win32_Process | Where-Object {{ $_.ExecutablePath -like ({q(r.root)} + '\\*') }} | ForEach-Object {{ Stop-Process -Id $_.ProcessId -Force }}
    'timeout' | Out-File (Join-Path $d 'exit.txt'); 'TIMEOUT'; exit 124
}}
$p.ExitCode | Out-File (Join-Path $d 'exit.txt'); 'exit ' + $p.ExitCode
""", timeout=timeout + 60, check=False)
    print(out.strip())
    return cmd_collect(r, name) if code == 0 else code


def exe_in_root(r: Remote, exe_rel: str) -> str:
    """The absolute path of an executable inside the test folder (`push`ed there), or exit."""
    parts = exe_rel.replace("/", "\\").split("\\")
    if not exe_rel.lower().endswith(".exe") or ":" in exe_rel or any(not part or part == ".." for part in parts):
        sys.exit(f"rtx_remote: --exe must name an .exe inside the test folder, got {exe_rel}")
    return r.root + "\\" + "\\".join(parts)


def cmd_session(r: Remote, name: str, args: list[str], window_ok: bool, timeout: int, env: dict[str, str] | None = None,
                medium: bool = False, validation: bool = False, exe_rel: str = "", force_window: bool = False) -> int:
    godot_args_ok(args, window_ok)
    env = dict(env or {})
    if validation:
        # The layer copied by `deploy --validation-layer`; the loader only honours the path in a
        # process below high integrity, hence the launcher.
        medium = True
        env["VK_ADD_LAYER_PATH"] = f"{r.root}\\tools\\vklayer"
        if "--gpu-validation" not in args:
            args = ["--gpu-validation"] + args
    env_ok(env)
    windowed = "--headless" not in args
    preflight = ""
    if windowed:
        ok, preflight = cmd_preflight(r)
        if not ok and not force_window:
            print("rtx_remote: not opening a window now: the PC looks busy. Try again later.")
            return 4
        if not ok:
            # --force-window: the user granted a durable OK to run a short window alongside other
            # programs. The preflight still ran (its GPU load + yes/no answers are logged as always);
            # the only change is that a non-idle result no longer aborts. Every other guard stays:
            # a short run (capped below), a non-focus-stealing window (SW_SHOWNOACTIVATE), and the log.
            print("rtx_remote: preflight not idle (" + preflight + "); proceeding anyway (--force-window).")
        timeout = min(timeout, WINDOW_MAX_SECONDS)
    d = run_dir(r, name)
    exe = f"{r.root}\\godot\\{GODOT_EXES[0]}"  # GUI subsystem: no console window
    project = ["--path", f"{r.root}\\project"]
    if exe_rel:
        # An exported game: its own executable, which carries its project (no --path).
        exe = exe_in_root(r, exe_rel)
        project = []
    # VBScript string: double quotes doubled. The launcher waits for Godot. Window style: hidden for
    # headless runs; 4 (SW_SHOWNOACTIVATE) for windowed ones: a normal window that does not take the
    # keyboard focus from whatever the user is doing.
    launcher = [f"{r.root}\\tools\\medium_launcher.exe"] if medium else []
    cmdline = " ".join('""' + a + '""' for a in launcher + [exe] + project + ["--log-file", f"{d}\\godot.log"] + args)
    vbs = (f'Set sh = CreateObject("WScript.Shell")\r\n'
           f'sh.Environment("Process")("LU_RUN_DIR") = "{d}"\r\n'
           + "".join(f'sh.Environment("Process")("{k}") = "{v}"\r\n' for k, v in env.items()) +
           f'rc = sh.Run("{cmdline}", {4 if windowed else 0}, True)\r\n'
           f'Set f = CreateObject("Scripting.FileSystemObject").CreateTextFile("{d}\\exit.txt", True)\r\n'
           f'f.WriteLine rc\r\nf.Close\r\n')
    task = TASK_PREFIX + name
    code, out = r.ps(f"""
$d = {q(d)}; Remove-Item -Recurse -Force -ErrorAction SilentlyContinue $d; New-Item -ItemType Directory -Force -Path $d | Out-Null
$active = (& query user) -match 'Active'
if (-not $active) {{ 'NO_INTERACTIVE_SESSION'; exit 3 }}
Set-Content -Path (Join-Path $d 'launch.vbs') -Value {q(vbs)} -Encoding ASCII
$action = New-ScheduledTaskAction -Execute 'wscript.exe' -Argument ('//B //NoLogo "' + (Join-Path $d 'launch.vbs') + '"')
$principal = New-ScheduledTaskPrincipal -UserId $env:USERNAME -LogonType Interactive
Register-ScheduledTask -TaskName {q(task)} -Action $action -Principal $principal -Force | Out-Null
$t0 = Get-Date
Start-ScheduledTask -TaskName {q(task)}
$deadline = (Get-Date).AddSeconds({timeout})
while (-not (Test-Path (Join-Path $d 'exit.txt')) -and (Get-Date) -lt $deadline) {{ Start-Sleep -Seconds 2 }}
$result = if (Test-Path (Join-Path $d 'exit.txt')) {{ 'exit ' + (Get-Content (Join-Path $d 'exit.txt') -Raw).Trim() }} else {{ 'TIMEOUT' }}
'START ' + $t0.ToString('yyyy-MM-dd HH:mm:ss') + ' ' + [int]((Get-Date) - $t0).TotalSeconds
if ($result -eq 'TIMEOUT') {{
    Get-CimInstance Win32_Process | Where-Object {{ $_.ExecutablePath -like ({q(r.root)} + '\\*') -or ($_.Name -eq 'wscript.exe' -and $_.CommandLine -like ('*' + $d + '*')) }} | ForEach-Object {{ Stop-Process -Id $_.ProcessId -Force }}
}}
Unregister-ScheduledTask -TaskName {q(task)} -Confirm:$false
$result
""", timeout=timeout + 120, check=False)
    print(out.strip())
    if "NO_INTERACTIVE_SESSION" in out:
        print("rtx_remote: nobody is logged on interactively; a session run is not possible now")
        return 3
    if windowed:
        lines = out.strip().splitlines()
        start = next((line.split() for line in lines if line.startswith("START ")), ["START", "?", "?", "?"])
        result = next((line for line in lines if line.startswith(("exit ", "TIMEOUT"))), "no result")
        log_windowed_run(name, [f"{k}={v}" for k, v in env.items()] + (["(medium integrity)"] if medium else [])
                         + ([exe_rel] if exe_rel else []) + args,
                         " ".join(start[1:3]), start[3],
                         "stopped at the time limit" if result == "TIMEOUT" else result, preflight)
    return cmd_collect(r, name) if "exit" in out else 124


def cmd_push(r: Remote, local: Path, subdir: str) -> int:
    """Copies a local folder (an exported game) into the test folder's SUBDIR, replacing it, and checks
    every file's SHA-256 there against the local one."""
    if not subdir.replace("_", "").replace("-", "").isalnum():
        sys.exit("rtx_remote: SUBDIR may only contain letters, digits, - and _")
    if not local.is_dir():
        sys.exit(f"rtx_remote: {local} is not a folder")
    dest = f"{r.root}\\{subdir}"
    files = sorted(path for path in local.rglob("*") if path.is_file())
    folders = sorted({str(path.parent.relative_to(local)) for path in files} - {"."})
    r.ps(f"$d = {q(dest)}; if (Test-Path $d) {{ Remove-Item -Recurse -Force $d }}; New-Item -ItemType Directory -Force -Path $d | Out-Null\n"
         + "".join(f"New-Item -ItemType Directory -Force -Path {q(dest + chr(92) + f)} | Out-Null\n" for f in folders) + "exit 0")
    local_sha = {}
    for path in files:
        rel = str(path.relative_to(local)).replace("/", "\\")
        print(f"copying {rel} ({path.stat().st_size / 1e6:.1f} MB)...", flush=True)
        r.scp_to(path, f"{dest}\\{rel}", timeout=3600)
        digest = hashlib.sha256()
        with open(path, "rb") as f:
            for block in iter(lambda: f.read(1 << 20), b""):
                digest.update(block)
        local_sha[rel.lower()] = digest.hexdigest()
    # A virus scanner may still hold a file it has just seen arrive: the check is tried again.
    # A just-written large file can hash wrong while the OS or a virus scanner is still flushing or
    # reading it, so a mismatch (not only a failed command) is retried after a settle before it counts.
    remote_sha = {}
    for attempt in range(4):
        code, out = r.ps(f"$d = {q(dest)}; Get-ChildItem -Recurse -File $d | ForEach-Object {{ "
                         "$_.FullName.Substring($d.Length + 1) + '|' + (Get-FileHash -Algorithm SHA256 $_.FullName).Hash }}",
                         timeout=900, check=False)
        remote_sha = {}
        for line in out.strip().splitlines():
            rel, _, sha = line.strip().rpartition("|")
            if rel:
                remote_sha[rel.lower()] = sha.lower()
        if code == 0 and remote_sha == local_sha:
            break
        if attempt < 3:
            time.sleep(20)
    if remote_sha != local_sha:
        bad = sorted(set(local_sha.items()) ^ set(remote_sha.items()))
        print(f"rtx_remote: the copy in {dest} differs from {local} after {attempt + 1} checks: {bad[:6]}")
        return 1
    print(f"pushed {len(files)} file(s) to {r.cfg['host']}:{dest}, every SHA-256 checked")
    return 0


def cmd_collect(r: Remote, name: str) -> int:
    local = LOCAL_OUT / name
    if local.exists():
        shutil.rmtree(local)
    if not r.scp_from(run_dir(r, name), local):
        print(f"rtx_remote: nothing to collect for {name}")
        return 1
    files = sorted(p.relative_to(local) for p in local.rglob("*") if p.is_file())
    print(f"collected {len(files)} file(s) into {local.relative_to(ROOT)}: {', '.join(map(str, files))}")
    return 0


def cmd_cleanup(r: Remote, purge: bool) -> int:
    _, out = r.ps(f"""
$root = {q(r.root)}
$procs = Get-CimInstance Win32_Process | Where-Object {{ $_.ExecutablePath -like ($root + '\\*') -or ($_.Name -eq 'wscript.exe' -and $_.CommandLine -like ('*' + $root + '*')) }}
foreach ($p in $procs) {{ Stop-Process -Id $p.ProcessId -Force -ErrorAction SilentlyContinue; 'stopped ' + $p.ProcessId + ' ' + $p.Name }}
foreach ($t in (Get-ScheduledTask -TaskName '{TASK_PREFIX}*' -ErrorAction SilentlyContinue)) {{ Unregister-ScheduledTask -TaskName $t.TaskName -Confirm:$false; 'removed task ' + $t.TaskName }}
{"if (Test-Path $root) { Remove-Item -Recurse -Force $root; 'removed ' + $root }" if purge else ""}
'clean'
""")
    print(out.strip())
    return 0


def cmd_selftest(r: Remote) -> int:
    """The whole harness, without a window: deploy, probe, SSH run, session run, collect, cleanup."""
    results = []

    def check(name: str, ok: bool) -> None:
        results.append(ok)
        print(f"{'PASS' if ok else 'FAIL'}  {name}", flush=True)

    check("deploy", cmd_deploy(r, False) == 0)
    check("probe (vk_probe + unit tests, no surface)", cmd_probe(r) == 0)
    check("headless import over SSH", cmd_run(r, "selftest_import", ["--headless", "--import"], False, 300) == 0)
    for mode, fn in (("SSH", cmd_run), ("interactive session", cmd_session)):
        name = "selftest_" + mode.split()[0].lower()
        ok = fn(r, name, ["--headless", "--script", "res://tests/remote_capture.gd", "--", "--frames=5"], False, 180) == 0
        capture = LOCAL_OUT / name / "capture.json"
        ok = ok and capture.exists() and json.loads(capture.read_text(encoding="utf-8")).get("error") == 0
        check(f"headless capture via {mode}, collected", ok and (LOCAL_OUT / name / "frame.png").exists())
    check("window refused without --window-ok", subprocess.run(
        [sys.executable, __file__, "session", "selftest_refuse", "--", "--script", "res://tests/remote_capture.gd"],
        capture_output=True).returncode != 0)
    cmd_cleanup(r, False)
    _, out = r.ps(f"$root = {q(r.root)}; @(Get-CimInstance Win32_Process | Where-Object {{ $_.ExecutablePath -like ($root + '\\*') }}).Count; "
                  f"@(Get-ScheduledTask -TaskName '{TASK_PREFIX}*' -ErrorAction SilentlyContinue).Count")
    counts = [line.strip() for line in out.strip().splitlines() if line.strip()]
    check("no process or task of ours left", counts == ["0", "0"])
    print(f"\nrtx selftest: {sum(results)} passed, {len(results) - sum(results)} failed")
    return 0 if all(results) else 1


def main(argv: list[str]) -> int:
    if not argv or argv[0] in ("-h", "--help"):
        print(__doc__)
        return 0
    command, rest = argv[0], argv[1:]
    window_ok = "--window-ok" in rest or os.environ.get("LU_RTX_WINDOW_OK") == "1"
    env: dict[str, str] = {}
    while "--env" in rest:
        i = rest.index("--env")
        key, _, value = rest[i + 1].partition("=")
        env[key] = value
        del rest[i:i + 2]
    rest = [a for a in rest if a != "--window-ok"]
    exe_rel = ""
    if "--exe" in rest:
        i = rest.index("--exe")
        exe_rel = rest[i + 1]
        del rest[i:i + 2]
    timeout = 600
    if "--timeout" in rest:
        i = rest.index("--timeout")
        timeout = int(rest[i + 1])
        del rest[i:i + 2]
    godot_args: list[str] = []
    if "--" in rest:
        i = rest.index("--")
        rest, godot_args = rest[:i], rest[i + 1:]
    r = Remote(load_config())
    if command == "status":
        return cmd_status(r)
    if command == "deploy":
        return cmd_deploy(r, "--godot" in rest, "--validation-layer" in rest)
    if command == "probe":
        return cmd_probe(r)
    if command == "preflight":
        return 0 if cmd_preflight(r)[0] else 4
    if command == "session" and rest:
        return cmd_session(r, rest[0], godot_args, window_ok, timeout, env, "--medium-integrity" in rest, "--validation" in rest,
                           exe_rel, "--force-window" in rest)
    if command == "push" and len(rest) == 2:
        return cmd_push(r, Path(rest[0]), rest[1])
    if command == "run" and rest:
        return cmd_run(r, rest[0], godot_args, window_ok, timeout, env)
    if command == "collect" and rest:
        return cmd_collect(r, rest[0])
    if command == "cleanup":
        return cmd_cleanup(r, "--purge" in rest)
    if command == "selftest":
        return cmd_selftest(r)
    print(__doc__)
    return 2


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
