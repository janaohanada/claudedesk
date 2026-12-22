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

A forma mais facil de instalar: abre http://claudedesk.local no computador e segue
as instrucoes para macOS, Windows ou Linux (arranca sozinho com o computador).
"""

import argparse
import glob
import json
import os
import socket
import sys
import time
import urllib.request
from datetime import datetime, timedelta, timezone

UDP_PORT = 4210
LOCK_PORT = 4211             # localhost UDP port used as a "single instance" lock
# Quando o script e descarregado da propria TV (http://claudedesk.local/companion.py),
# a TV troca o marcador abaixo pelo seu IP. Se o IP mudar, o script volta a procurar.
DEFAULT_HOST = "__CLAUDEDESK_IP__"
BLOCK = timedelta(hours=5)
HISTORY = timedelta(days=8)
WORKING_STALE = 300          # s: a session "working" with no writes for this long counts as idle
DONE_WINDOW = 15 * 60        # s: a finished session shows as "done" for this long, then "idle"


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
        tasks = 0
        today = datetime.now().astimezone().date()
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
            # tasks done today = prompts today whose turn already finished
            n_today = sum(1 for p in s.prompts if p.astimezone().date() == today)
            if st == "working" and s.prompts and s.prompts[-1].astimezone().date() == today:
                n_today -= 1
            tasks += max(0, n_today)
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
        }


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
        try:
            lock.bind(("127.0.0.1", LOCK_PORT))
        except OSError:
            print("O companion do ClaudeDesk ja esta a correr neste computador.")
            return 0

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
    while True:
        tracker.scan()
        snap = tracker.snapshot(args.limit)
        line = (f"W{snap['working']} D{snap['done']} I{snap['idle']} | "
                f"{snap['tokens']:,} tok ({snap['pct']}%) reset {snap['reset_min']}m | "
                f"tarefas {snap['tasks']} | {snap['activity']}")
        if args.dry_run:
            print(json.dumps(snap, indent=2) if args.once else line)
        elif snap != last_sent or time.time() - last_time > 10:
            try:
                sender(host, snap)
                last_sent, last_time, fails = snap, time.time(), 0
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
