#!/usr/bin/env python3
"""
ClaudeDesk companion - envia o estado do Claude Code para o ClaudeDesk.

Le os ficheiros de sessao locais do Claude Code (~/.claude/projects/**/*.jsonl),
calcula:
  - estado dos agentes (Working / Done / Idle) por sessao (inclui subagentes)
  - uso da janela de 5 horas (tokens, % face ao limite, tempo ate ao reset)
  - tarefas concluidas hoje e progresso da lista de TODOs ativa
e envia tudo para o ClaudeDesk por HTTP (POST /api/claude) ou UDP (porta 4210).

So usa a biblioteca padrao do Python 3.8+. Nada e enviado para fora da rede local.

Uso:
  python claudedesk_companion.py                 # encontra o ClaudeDesk sozinho
  python claudedesk_companion.py --host 192.168.1.50
  python claudedesk_companion.py --limit 2000000 # define o limite de tokens por janela de 5h
  python claudedesk_companion.py --dry-run       # so mostra os dados, nao envia
  python claudedesk_companion.py --no-update     # nao se atualiza sozinho a partir da TV

Atualiza-se sozinho: de 6 em 6 horas compara a sua versao com a que a TV serve em
/companion.py (que vem com cada firmware novo). Se a da TV for mais recente, valida-a,
guarda a atual como .bak, troca o ficheiro e reinicia.

A forma mais facil de instalar: abre http://claudedesk.local no computador e segue
as instrucoes para macOS, Windows ou Linux (arranca sozinho com o computador).
"""

import argparse
import glob
import json
import os
import re
import shutil
import socket
import subprocess
import sys
import time
import urllib.request
from datetime import datetime, timedelta, timezone

COMPANION_VERSION = "2.4.1"
UDP_PORT = 4210
LOCK_PORT = 4211             # localhost UDP port used as a "single instance" lock
# Quando o script e descarregado da propria TV (http://claudedesk.local/companion.py),
# a TV troca o marcador abaixo pelo seu IP. Se o IP mudar, o script volta a procurar.
DEFAULT_HOST = "__CLAUDEDESK_IP__"
BLOCK = timedelta(hours=5)
HISTORY = timedelta(days=8)
WORKING_STALE = 300          # s: a session "working" with no writes for this long counts as idle
DONE_WINDOW = 15 * 60        # s: a finished session shows as "done" for this long, then "idle"
# "atencao": o Claude pediu uma ferramenta e nao ha resposta (normalmente a espera de autorizacao)
ASK_TOOLS = ("AskUserQuestion", "ExitPlanMode")   # perguntas ao utilizador: aviso imediato
NO_ATTN_TOOLS = ("Task", "Agent")                 # subagentes: demoram, mas nao esperam por ti
SHELL_TOOLS = ("Bash", "PowerShell")              # comandos: se ja ha uma shell a correr, nao e espera
ATTN_AFTER = 10              # s sem resposta (e sem escrita no ficheiro) ate contar como "a espera"
ATTN_MAX = 20 * 60           # s: depois disto desiste (sessao provavelmente abandonada)
UPDATE_EVERY = 6 * 3600      # s entre verificacoes de versao nova do companion na TV


# --------------------------------------------------------------------------- helpers
def claude_dirs():
    dirs = []
    env = os.environ.get("CLAUDE_CONFIG_DIR")
    if env:
        dirs += [p.strip() for p in env.split(",") if p.strip()]
    home = os.path.expanduser("~")
    dirs += [os.path.join(home, ".claude"), os.path.join(home, ".config", "claude")]
    out = []
    for d in dirs:
        p = os.path.join(d, "projects")
        if os.path.isdir(p) and p not in out:
            out.append(p)
    return out


def parse_ts(s):
    if not s:
        return None
    try:
        return datetime.fromisoformat(s.replace("Z", "+00:00"))
    except ValueError:
        return None


def short_model(m):
    if not m or m.startswith("<"):
        return ""
    m = m.replace("claude-", "")
    parts = m.split("-")
    if parts and len(parts[-1]) == 8 and parts[-1].isdigit():  # drop date suffix
        parts = parts[:-1]
    return "-".join(parts)[:22]


def is_tool_result(msg):
    c = msg.get("content")
    return isinstance(c, list) and any(isinstance(b, dict) and b.get("type") == "tool_result" for b in c)


def text_of(msg):
    c = msg.get("content")
    if isinstance(c, str):
        return c
    if isinstance(c, list):
        return " ".join(b.get("text", "") for b in c if isinstance(b, dict) and b.get("type") == "text")
    return ""


# --------------------------------------------------------------------------- transcript tracking
class Session:
    def __init__(self, path):
        self.path = path
        self.offset = 0
        self.partial = b""
        self.is_sub = os.sep + "subagents" + os.sep in path
        self.last_kind = None        # "prompt" | "tool_result" | "tool_use" | "text" | "interrupt"
        self.last_tool = ""
        self.tool_ts = None          # when the last tool_use was written
        self.last_ts = None
        self.project = ""
        self.model = ""
        self.todos = None
        self.prompts = []            # timestamps of user prompts

    def feed(self, usage):
        try:
            size = os.path.getsize(self.path)
        except OSError:
            return
        if size < self.offset:       # file rewritten
            self.offset, self.partial = 0, b""
        if size == self.offset:
            return
        with open(self.path, "rb") as f:
            f.seek(self.offset)
            data = f.read()
        self.offset += len(data)
        data = self.partial + data
        lines = data.split(b"\n")
        self.partial = lines.pop()   # incomplete last line (if any)
        for raw in lines:
            if raw.strip():
                try:
                    self._entry(json.loads(raw), usage)
                except (ValueError, AttributeError, TypeError):
                    pass

    def _entry(self, e, usage):
        t = e.get("type")
        if t not in ("user", "assistant"):
            return
        ts = parse_ts(e.get("timestamp"))
        msg = e.get("message") or {}
        if e.get("cwd"):
            self.project = os.path.basename(e["cwd"].rstrip("/\\"))
        if t == "assistant":
            u = msg.get("usage")
            if u and ts:
                key = (msg.get("id") or "") + ":" + (e.get("requestId") or "")
                usage[key] = (ts, u)
            if msg.get("model"):
                sm = short_model(msg["model"])
                if sm:
                    self.model = sm
            content = msg.get("content") or []
            tools = [b for b in content if isinstance(b, dict) and b.get("type") == "tool_use"]
            for b in tools:
                if b.get("name") == "TodoWrite":
                    todos = (b.get("input") or {}).get("todos")
                    if isinstance(todos, list):
                        self.todos = todos
            if tools:
                self.last_kind, self.last_tool = "tool_use", tools[-1].get("name", "")
                self.tool_ts = ts
            elif any(isinstance(b, dict) and b.get("type") == "text" for b in content):
                self.last_kind = "text"
        else:
            if e.get("isMeta"):
                return
            if is_tool_result(msg):
                self.last_kind = "tool_result"
            else:
                txt = text_of(msg).strip()
                if txt.startswith("[Request interrupted"):
                    self.last_kind = "interrupt"
                elif txt.startswith("<command-") or txt.startswith("<local-command"):
                    return       # slash command bookkeeping, not a prompt
                else:
                    self.last_kind = "prompt"
                    if ts and not self.is_sub:
                        self.prompts.append(ts)
        if ts:
            self.last_ts = ts

    def state(self, now):
        try:
            age = now.timestamp() - os.path.getmtime(self.path)
        except OSError:
            return "idle"
        if self.last_kind in ("prompt", "tool_result", "tool_use"):
            return "working" if age < WORKING_STALE else "idle"
        if self.last_kind in ("text", "interrupt"):
            if age < 4:  # still streaming text
                return "working"
            return "done" if age < DONE_WINDOW else "idle"
        return "idle"

    def waiting(self, now):
        """Seconds this session has been waiting on a tool with no answer (None = not waiting)."""
        if self.last_kind != "tool_use" or not self.tool_ts or self.last_tool in NO_ATTN_TOOLS:
            return None
        try:
            quiet = now.timestamp() - os.path.getmtime(self.path)
        except OSError:
            return None
        pending = (now - self.tool_ts).total_seconds()
        need = 1 if self.last_tool in ASK_TOOLS else ATTN_AFTER
        if pending >= need and quiet >= need and pending < ATTN_MAX:
            # a long command looks exactly like a permission prompt in the transcript; tell them
            # apart by the process list: an approved command runs in a shell started by Claude Code
            if self.last_tool in SHELL_TOOLS and shell_running_since(self.tool_ts.timestamp()):
                return None
            return int(pending)
        return None


# --------------------------------------------------------------------------- running commands
SHELLS = {"bash", "zsh", "sh", "dash", "fish", "ksh", "cmd", "powershell", "pwsh"}
_proc_cache = [0.0, None]


def _base(path):
    b = os.path.basename(path.strip().strip('"')).lower()
    return b[:-4] if b.endswith(".exe") else b


def _procs_posix():
    """[(pid, ppid, start_epoch, is_claude, is_shell)] from ps (macOS and Linux)."""
    out = subprocess.run(["ps", "-A", "-o", "pid=,ppid=,etime=,args="], capture_output=True, text=True,
                         timeout=5, env=dict(os.environ, LC_ALL="C")).stdout
    now, procs = time.time(), []
    for line in out.splitlines():
        f = line.split(None, 3)
        if len(f) < 4:
            continue
        et, secs = f[2], 0
        days = 0
        if "-" in et:
            d, et = et.split("-", 1)
            days = int(d)
        for part in et.split(":"):
            secs = secs * 60 + int(part)
        args = f[3]
        first = _base(args.split()[0]) if args.split() else ""
        is_claude = first == "claude" or any(_base(a) == "claude" for a in args.split()[1:3]) \
            or "@anthropic-ai/claude-code" in args
        procs.append((int(f[0]), int(f[1]), now - days * 86400 - secs, is_claude, first.lstrip("-") in SHELLS))
    return procs


def _procs_windows():
    import ctypes
    from ctypes import wintypes
    k32 = ctypes.windll.kernel32

    class PE(ctypes.Structure):
        _fields_ = [("dwSize", wintypes.DWORD), ("cntUsage", wintypes.DWORD), ("pid", wintypes.DWORD),
                    ("heap", ctypes.c_size_t), ("mod", wintypes.DWORD), ("threads", wintypes.DWORD),
                    ("ppid", wintypes.DWORD), ("prio", ctypes.c_long), ("flags", wintypes.DWORD),
                    ("exe", ctypes.c_wchar * 260)]
    k32.CreateToolhelp32Snapshot.restype = wintypes.HANDLE
    k32.OpenProcess.restype = wintypes.HANDLE
    snap = k32.CreateToolhelp32Snapshot(2, 0)   # TH32CS_SNAPPROCESS
    if not snap or snap == wintypes.HANDLE(-1).value:
        raise OSError("snapshot")
    rows = []
    try:
        e = PE()
        e.dwSize = ctypes.sizeof(PE)
        ok = k32.Process32FirstW(snap, ctypes.byref(e))
        while ok:
            rows.append((e.pid, e.ppid, _base(e.exe)))
            ok = k32.Process32NextW(snap, ctypes.byref(e))
    finally:
        k32.CloseHandle(snap)

    def started(pid):
        h = k32.OpenProcess(0x1000, False, pid)   # PROCESS_QUERY_LIMITED_INFORMATION
        if not h:
            return 0.0
        try:
            c, x, kt, ut = (wintypes.FILETIME() for _ in range(4))
            if not k32.GetProcessTimes(h, ctypes.byref(c), ctypes.byref(x), ctypes.byref(kt), ctypes.byref(ut)):
                return 0.0
            return ((c.dwHighDateTime << 32) | c.dwLowDateTime) / 1e7 - 11644473600
        finally:
            k32.CloseHandle(h)
    # claude.exe (native install) or node.exe (npm install, command line not readable cheaply)
    return [(pid, ppid, started(pid) if name in SHELLS else 0.0, name in ("claude", "node"), name in SHELLS)
            for pid, ppid, name in rows]


def shell_running_since(ts):
    """True if a shell started by Claude Code (up to 3 levels down) began at/after ts."""
    now = time.time()
    if now - _proc_cache[0] > 4:
        try:
            _proc_cache[1] = _procs_windows() if os.name == "nt" else _procs_posix()
        except Exception:
            _proc_cache[1] = None
        _proc_cache[0] = now
    procs = _proc_cache[1]
    if not procs:
        return False   # unknown: keep the warning (old behaviour)
    parent = {p[0]: p[1] for p in procs}
    claude = {p[0] for p in procs if p[3]}
    for pid, ppid, start, _, is_shell in procs:
        if not is_shell or start < ts - 3:
            continue
        a = ppid
        for _ in range(3):
            if a in claude:
                return True
            a = parent.get(a)
            if a is None:
                break
    return False


class Tracker:
    def __init__(self, dirs, include_cache_reads=False):
        self.dirs = dirs
        self.sessions = {}
        self.usage = {}  # dedupe key -> (ts, usage dict)
        self.include_cache_reads = include_cache_reads

    def scan(self):
        cutoff = time.time() - HISTORY.total_seconds()
        for d in self.dirs:
            for p in glob.glob(os.path.join(d, "**", "*.jsonl"), recursive=True):
                try:
                    if os.path.getmtime(p) < cutoff:
                        continue
                except OSError:
                    continue
                s = self.sessions.get(p)
                if s is None:
                    s = self.sessions[p] = Session(p)
                s.feed(self.usage)
        # prune old usage
        old = datetime.now(timezone.utc) - HISTORY
        for k in [k for k, (ts, _) in self.usage.items() if ts < old]:
            del self.usage[k]

    def tokens_of(self, u):
        n = (u.get("input_tokens") or 0) + (u.get("output_tokens") or 0) + (u.get("cache_creation_input_tokens") or 0)
        if self.include_cache_reads:
            n += u.get("cache_read_input_tokens") or 0
        return n

    def blocks(self):
        """5-hour usage windows: starts at the hour of the first message, lasts 5h."""
        entries = sorted((ts, self.tokens_of(u)) for ts, u in self.usage.values())
        blocks = []
        for ts, n in entries:
            if not blocks or ts >= blocks[-1]["start"] + BLOCK:
                start = ts.replace(minute=0, second=0, microsecond=0)
                blocks.append({"start": start, "tokens": 0, "last": ts})
            blocks[-1]["tokens"] += n
            blocks[-1]["last"] = ts
        return blocks

    def snapshot(self, limit=None):
        now = datetime.now(timezone.utc)
        counts = {"working": 0, "done": 0, "idle": 0}
        latest_work = None
        latest_any = None
        todo = None
        todo_ts = None
        model = ""
        today = datetime.now().astimezone().date()
        per_day = {}             # local date -> finished prompts (main sessions)
        attn = None              # (seconds waiting, session)
        prompts, running = set(), set()
        recent = now - timedelta(hours=24)
        for s in self.sessions.values():
            if not s.last_ts:
                continue
            st = s.state(now)
            # only show sessions touched in the last 24h as agents
            if s.last_ts >= recent or st != "idle":
                counts[st] += 1
            if st == "working" and (latest_work is None or s.last_ts > latest_work.last_ts):
                latest_work = s
            if latest_any is None or s.last_ts > latest_any.last_ts:
                latest_any = s
            if s.todos is not None and (todo_ts is None or s.last_ts > todo_ts) and not s.is_sub:
                todo, todo_ts = s.todos, s.last_ts
            # tasks = prompts whose turn already finished; resumed sessions copy the old
            # transcript into a new file, so prompts are de-duplicated by timestamp
            prompts.update(s.prompts)
            if st == "working" and s.prompts:
                running.add(s.prompts[-1])
            w = s.waiting(now)
            if w is not None and (attn is None or w < attn[0]):
                attn = (w, s)
        for p in prompts - running:
            d = p.astimezone().date()
            per_day[d] = per_day.get(d, 0) + 1
        tasks = per_day.get(today, 0)
        # streak: consecutive days with Claude Code use, ending today (or yesterday, still alive)
        active_today = per_day.get(today, 0) > 0
        day = today if active_today else today - timedelta(days=1)
        streak = 0
        while per_day.get(day, 0) > 0:
            streak += 1
            day -= timedelta(days=1)
        best = max(per_day.values(), default=0)
        if latest_any:
            model = latest_any.model

        activity = ""
        project = latest_any.project if latest_any else ""
        if latest_work:
            project = latest_work.project
            if latest_work.last_kind == "tool_use" and latest_work.last_tool:
                activity = f"{latest_work.last_tool} - {latest_work.project}"
            else:
                activity = f"A pensar - {latest_work.project}"
        elif latest_any and latest_any.state(now) == "done":
            activity = f"Feito: {latest_any.project}"
        if attn:
            project = attn[1].project or project
            activity = f"Espera: {attn[1].last_tool} - {attn[1].project}"

        blocks = self.blocks()
        tokens = 0
        reset_min = -1
        block_pct = 0
        cur = blocks[-1] if blocks else None
        if cur and now < cur["start"] + BLOCK:
            tokens = cur["tokens"]
            left = (cur["start"] + BLOCK - now).total_seconds()
            reset_min = int(left // 60)
            block_pct = int(100 - left * 100 / BLOCK.total_seconds())
            past = blocks[:-1]
        else:
            past = blocks
        if not limit:
            limit = max((b["tokens"] for b in past), default=0)  # auto: best previous window
        pct = int(tokens * 100 / limit) if limit else -1

        todo_done = todo_total = 0
        if todo and any(t.get("status") != "completed" for t in todo if isinstance(t, dict)):
            todo_total = len(todo)
            todo_done = sum(1 for t in todo if isinstance(t, dict) and t.get("status") == "completed")

        return {
            "working": counts["working"],
            "done": counts["done"],
            "idle": counts["idle"],
            "tokens": tokens,
            "limit": limit,
            "pct": min(pct, 999),
            "block_pct": block_pct,
            "reset_min": reset_min,
            "tasks": tasks,
            "todo_done": todo_done,
            "todo_total": todo_total,
            "model": model,
            "project": project[:30],
            "activity": activity[:46],
            "attn": 1 if attn else 0,
            "attn_s": attn[0] if attn else 0,
            "today": today.isoformat(),
            "active_today": 1 if active_today else 0,
            "streak": streak,
            "best": best,
            "input_idle": input_idle_seconds(),
            "cv": COMPANION_VERSION,
        }


# --------------------------------------------------------------------------- computer activity
_idle_cache = [0.0, -1]


def _input_idle_now():
    if sys.platform == "darwin":
        # HIDIdleTime (ns) from the IOKit HID system: no permissions needed
        out = subprocess.run(["ioreg", "-c", "IOHIDSystem", "-d", "4"], capture_output=True,
                             text=True, timeout=5).stdout
        m = re.search(r'"HIDIdleTime"\s*=\s*(\d+)', out)
        return int(m.group(1)) // 1_000_000_000 if m else -1
    if os.name == "nt":
        import ctypes

        class LASTINPUTINFO(ctypes.Structure):
            _fields_ = [("cbSize", ctypes.c_uint), ("dwTime", ctypes.c_uint)]
        li = LASTINPUTINFO()
        li.cbSize = ctypes.sizeof(li)
        if not ctypes.windll.user32.GetLastInputInfo(ctypes.byref(li)):
            return -1
        return max(0, (ctypes.windll.kernel32.GetTickCount() - li.dwTime) & 0xFFFFFFFF) // 1000
    return -1


def input_idle_seconds():
    """Seconds since the last keyboard/mouse input on this computer (-1 = unknown)."""
    now = time.time()
    if now - _idle_cache[0] >= 10:   # ioreg is cheap, but no need to run it every 2 s
        try:
            _idle_cache[1] = _input_idle_now()
        except Exception:
            _idle_cache[1] = -1
        _idle_cache[0] = now
    return _idle_cache[1]


# --------------------------------------------------------------------------- network
def is_claudedesk(host, timeout=2.0):
    try:
        with urllib.request.urlopen(f"http://{host}/api/status", timeout=timeout) as r:
            return json.loads(r.read().decode("utf-8", "replace")).get("device") == "claudedesk"
    except (OSError, ValueError):
        return False


def discover(timeout=2.0):
    # 0) the IP baked in when this script was downloaded from the TV
    if DEFAULT_HOST and not DEFAULT_HOST.startswith("__") and is_claudedesk(DEFAULT_HOST):
        return DEFAULT_HOST
    # 1) mDNS name (Windows 10+, macOS; Linux with avahi)
    try:
        ip = socket.gethostbyname("claudedesk.local")
        if ip:
            return ip
    except OSError:
        pass
    # 2) UDP broadcast
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.setsockopt(socket.SOL_SOCKET, socket.SO_BROADCAST, 1)
    s.settimeout(0.5)
    end = time.time() + timeout
    try:
        while time.time() < end:
            try:
                s.sendto(b"CLAUDEDESK?", ("255.255.255.255", UDP_PORT))
            except OSError:
                pass
            try:
                data, addr = s.recvfrom(128)
                if data.startswith(b"CLAUDEDESK "):
                    return addr[0]
            except socket.timeout:
                pass
    finally:
        s.close()
    return None


def send_http(host, payload):
    req = urllib.request.Request(
        f"http://{host}/api/claude",
        data=json.dumps(payload).encode(),
        headers={"Content-Type": "application/json"},
        method="POST",
    )
    with urllib.request.urlopen(req, timeout=3) as r:
        return r.status == 200


def send_udp(host, payload):
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        s.sendto(json.dumps(payload, separators=(",", ":")).encode(), (host, UDP_PORT))
    finally:
        s.close()
    return True


# --------------------------------------------------------------------------- self update
def ver_tuple(v):
    return tuple(int(x) for x in re.findall(r"\d+", v)[:3])


def update_disabled_reason(script):
    d = os.path.dirname(script)
    if os.path.exists(os.path.join(d, ".git")) or os.path.exists(os.path.join(d, "..", ".git")):
        return "copia de desenvolvimento (repositorio git)"
    if not os.access(script, os.W_OK) or not os.access(d, os.W_OK):
        return "sem permissao para escrever"
    return None


def fetch_update(host, script):
    """Download /companion.py from the TV; install it if newer and valid. Returns the new version or None."""
    with urllib.request.urlopen(f"http://{host}/companion.py", timeout=8) as r:
        data = r.read()
    text = data.decode("utf-8")
    m = re.search(r'^COMPANION_VERSION = "([0-9.]+)"', text, re.M)
    if not m or ver_tuple(m.group(1)) <= ver_tuple(COMPANION_VERSION):
        return None
    # validation: complete Python file that compiles and really is the ClaudeDesk companion
    compile(text, script, "exec")
    if "ClaudeDesk companion" not in text or "def main(" not in text or 'if __name__ == "__main__":' not in text:
        raise ValueError("ficheiro da TV nao parece o companion")
    new = script + ".new"
    with open(new, "wb") as f:
        f.write(data)
    shutil.copy2(script, script + ".bak")
    os.replace(new, script)
    return m.group(1)


def supervised():
    """True when a service manager restarts us after a non-zero exit (macOS LaunchAgent, systemd)."""
    if sys.platform == "darwin":
        return "claudedesk" in os.environ.get("XPC_SERVICE_NAME", "") or os.getppid() == 1
    return bool(os.environ.get("INVOCATION_ID"))   # systemd --user (Restart=on-failure)


def restart(lock):
    print("A reiniciar com a versao nova...", flush=True)
    if lock:
        lock.close()
    if supervised():
        sys.exit(75)               # LaunchAgent / systemd start us again (non-zero exit)
    flags = 0
    if os.name == "nt":
        flags = subprocess.DETACHED_PROCESS | subprocess.CREATE_NEW_PROCESS_GROUP
    subprocess.Popen([sys.executable, os.path.abspath(sys.argv[0])] + sys.argv[1:], close_fds=True,
                     creationflags=flags, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                     stderr=subprocess.DEVNULL, start_new_session=(os.name != "nt"))
    sys.exit(0)


# --------------------------------------------------------------------------- main
def main():
    ap = argparse.ArgumentParser(description="Envia o estado do Claude Code para o ClaudeDesk")
    ap.add_argument("--host", help="IP ou nome do ClaudeDesk (por omissao: descobre sozinho)")
    ap.add_argument("--interval", type=float, default=2.0, help="segundos entre leituras (2)")
    ap.add_argument("--limit", type=int, default=0,
                    help="limite de tokens por janela de 5h (por omissao: o maior valor de uma janela anterior)")
    ap.add_argument("--include-cache-reads", action="store_true", help="contar tambem tokens lidos de cache")
    ap.add_argument("--udp", action="store_true", help="enviar por UDP em vez de HTTP")
    ap.add_argument("--dry-run", action="store_true", help="nao envia, so mostra os dados")
    ap.add_argument("--once", action="store_true", help="enviar uma vez e sair")
    ap.add_argument("--log", help="escrever as mensagens neste ficheiro (usado no arranque automatico)")
    ap.add_argument("--no-update", action="store_true", help="nao se atualizar sozinho a partir da TV")
    args = ap.parse_args()

    if args.log:
        try:
            if os.path.getsize(args.log) > 1_000_000:
                os.remove(args.log)
        except OSError:
            pass
        sys.stdout = sys.stderr = open(args.log, "a", buffering=1, encoding="utf-8")

    lock = None
    if not args.dry_run and not args.once:
        lock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        for attempt in range(8):     # a few tries: after an update the old process may still be exiting
            try:
                lock.bind(("127.0.0.1", LOCK_PORT))
                break
            except OSError:
                if attempt == 7:
                    print("O companion do ClaudeDesk ja esta a correr neste computador.")
                    return 0
                time.sleep(2)

    dirs = claude_dirs()
    if not dirs:
        print("Nao encontrei a pasta do Claude Code (~/.claude/projects). Ja usaste o Claude Code neste PC?")
        if args.dry_run or args.once:
            return 1
        print("Fico a espera que apareca...", flush=True)
        while not dirs:
            time.sleep(30)
            dirs = claude_dirs()
    tracker = Tracker(dirs, args.include_cache_reads)

    host = args.host
    if not host and not args.dry_run:
        print("A procurar o ClaudeDesk na rede...", flush=True)
        host = discover()
        if not host and args.once:
            print("Nao encontrei o ClaudeDesk. Confirma que esta ligado ao mesmo Wi-Fi, ou usa --host <IP>")
            print("(o IP aparece no ecra de arranque e em http://claudedesk.local)")
            return 1
        if not host:
            print("Ainda nao encontrei o ClaudeDesk (esta ligado e no mesmo Wi-Fi?). Tento de 20 em 20 s...", flush=True)
        while not host:
            time.sleep(20)
            host = discover()
    if host:
        print(f"ClaudeDesk: {host}", flush=True)

    sender = send_udp if args.udp else send_http
    last_sent, last_time, fails = None, 0.0, 0
    last_cmp = None
    script = os.path.abspath(sys.argv[0])
    no_update = args.no_update or args.dry_run or args.once or update_disabled_reason(script)
    if no_update and not (args.dry_run or args.once):
        print(f"Atualizacao automatica desligada ({no_update if isinstance(no_update, str) else '--no-update'}).", flush=True)
    next_update = time.time() + 30
    print(f"Companion {COMPANION_VERSION}", flush=True)
    while True:
        if not no_update and host and time.time() >= next_update:
            next_update = time.time() + UPDATE_EVERY
            try:
                nv = fetch_update(host, script)
                if nv:
                    print(f"Companion atualizado {COMPANION_VERSION} -> {nv} (copia anterior em {script}.bak)", flush=True)
                    restart(lock)
            except (OSError, ValueError, SyntaxError, UnicodeDecodeError) as e:
                print(f"Nao consegui atualizar o companion: {e}", flush=True)
                next_update = time.time() + 3600
        tracker.scan()
        snap = tracker.snapshot(args.limit)
        line = (f"W{snap['working']} D{snap['done']} I{snap['idle']} | "
                f"{snap['tokens']:,} tok ({snap['pct']}%) reset {snap['reset_min']}m | "
                f"tarefas {snap['tasks']} streak {snap['streak']} | "
                f"{'ATENCAO ' if snap['attn'] else ''}{snap['activity']}")
        if args.dry_run:
            print(json.dumps(snap, indent=2) if args.once else line)
        elif {k: v for k, v in snap.items() if k not in ("input_idle", "attn_s")} != last_cmp or time.time() - last_time > 10:
            try:
                sender(host, snap)
                last_sent, last_time, fails = snap, time.time(), 0
                last_cmp = {k: v for k, v in snap.items() if k not in ("input_idle", "attn_s")}
                print(time.strftime("%H:%M:%S"), line, flush=True)
            except OSError as e:
                fails += 1
                print(f"Falha a enviar ({e}).", flush=True)
                if fails >= 3 and not args.host:
                    new = discover()
                    if new:
                        host, fails = new, 0
                        print(f"ClaudeDesk encontrado em {host}", flush=True)
                    else:
                        time.sleep(10)   # TV desligada: nao insistir tanto
        if args.once:
            return 0
        time.sleep(args.interval)


if __name__ == "__main__":
    try:
        sys.exit(main())
    except KeyboardInterrupt:
        pass
