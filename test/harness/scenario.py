"""
Scenario files describe a server state, a sequence of things that happen while mailsync
runs against it, and what must be true afterwards. See test/README.md for the vocabulary.

    name: qresync-bulk-expunge-during-idle
    source: Mailspring-Sync PR #141
    servers: [{fake: dovecot}, {dovecot: qresync}]
    mailboxes:
      INBOX: {messages: 200}
    steps:
      - wait: quiescent
      - server.expunge: {mailbox: INBOX, uids: "140:195"}
      - sync: pass
    expect:
      db_matches_server: {}
      stable: {passes: 1}
"""
import email
import email.utils
import hashlib
import itertools
import json
import os
import random
import re
import shutil
import socket
import sqlite3
import sys
import time
from dataclasses import dataclass, field
from pathlib import Path
from typing import Optional
from urllib.parse import unquote

import yaml
from datetime import datetime, timedelta

from fakedav import event_ics, get_personality, vcard

from . import db as dbmod
from . import invariants
from . import mailgen
from .assertions import TRACKED_FLAGS, compare_placements, placement_changes
from .mailsync import MailsyncError, MailsyncProcess, account_json, describe_exit
from .servers.base import Server, normalize_message_id

TEST_DIR = Path(__file__).resolve().parents[1]
# Each process gets its own artifacts directory so concurrent sessions (two agents, or ab.py
# recordings of two binaries) never delete each other's runs. HARNESS_RUNS_DIR overrides it.
RUNS_DIR = Path(os.environ.get("HARNESS_RUNS_DIR") or TEST_DIR / "runs" / f"session-{os.getpid()}")



_attachment_request_numbers = itertools.count(1)

class ScenarioFailure(AssertionError):
    pass


class ScenarioSkipped(Exception):
    pass


SERVER_KINDS = ("fake", "dovecot", "cyrus")


@dataclass
class ServerSpec:
    kind: str          # fake | dovecot | cyrus
    profile: str       # personality name, or the dovecot / cyrus profile name
    options: dict = field(default_factory=dict)

    @classmethod
    def parse(cls, entry) -> "ServerSpec":
        if isinstance(entry, str):
            kind, _, profile = entry.partition(":")
            return cls(kind, profile or "dovecot")
        (kind, profile), = [(k, v) for k, v in entry.items() if k in SERVER_KINDS]
        options = {k: v for k, v in entry.items() if k not in SERVER_KINDS}
        return cls(kind, profile, options)

    @property
    def id(self) -> str:
        dav = f"+dav:{self.options['dav']}" if self.options.get("dav") else ""
        return f"{self.kind}:{self.profile}{dav}"


def load_scenario(path: Path) -> dict:
    with open(path) as f:
        sc = yaml.safe_load(f)
    sc.setdefault("name", path.stem)
    sc["_path"] = str(path)
    sc.setdefault("servers", [{"fake": "dovecot"}])
    return sc


def make_server(spec: ServerSpec, log_path: Optional[str]) -> Server:
    if spec.kind == "fake":
        from .servers.fake import FakeServer
        opts = {k: v for k, v in spec.options.items() if k != "imap_host"}
        return FakeServer(spec.profile, log_path=log_path, **opts)
    # `smtp: true` on a real server is attached after it starts (ScenarioRun.setup).
    opts = {k: v for k, v in spec.options.items() if k != "smtp"}
    if spec.kind == "dovecot":
        from .servers.dovecot import DovecotServer
        return DovecotServer(spec.profile, **opts)
    if spec.kind == "cyrus":
        from .servers.cyrus import CyrusServer
        return CyrusServer(spec.profile, log_path=log_path, **opts)
    raise ValueError(f"unknown server kind {spec.kind}")


def parse_uids(spec) -> list:
    if isinstance(spec, int):
        return [spec]
    if isinstance(spec, list):
        out = []
        for s in spec:
            out += parse_uids(s)
        return out
    out = []
    for part in str(spec).split(","):
        if ":" in part:
            a, b = part.split(":")
            out += list(range(int(a), int(b) + 1))
        else:
            out.append(int(part))
    return out


class ScenarioRun:
    """One scenario against one server. Artifacts land in test/runs/<name>-<server>/."""

    def __init__(self, scenario: dict, spec: ServerSpec, binary: Optional[Path] = None, keep: bool = False):
        self.sc = scenario
        self.spec = spec
        self.binary = binary            # the build under test (--mailsync / MAILSYNC_BIN / auto)
        self.keep = keep or bool(os.environ.get("HARNESS_KEEP"))
        self.name = f"{scenario['name']}-{spec.id}".replace("/", "_").replace(":", "-")
        self.work = RUNS_DIR / self.name
        self.server: Optional[Server] = None
        self.ms: Optional[MailsyncProcess] = None
        self.earlier_deltas: list = []  # deltas from engine processes a `restart` stopped
        self.msg_counter = 1
        self.labels: dict = {}          # step labels -> values (task ids, snapshots)
        self.queued_tasks: dict = {}    # task id -> the task as queued
        self.snapshots: dict = {}
        self.ignore_busy = (scenario.get("quiescence") or {}).get("ignore_busy", [])
        self.report: list = []          # human-readable trail of what happened
        self.failures: list = []
        self.xfails: list = []          # expectations that failed and were expected to (known engine bugs)
        self.xpasses: list = []         # expectations marked xfail that passed: remove the marker

    # -- setup --------------------------------------------------------------------------------

    def _manual_attachment_downloads(self) -> bool:
        """`attachment_downloads: manual` at the scenario's top level launches the engine with
        automatic attachment downloads off (the client's preference set to off)."""
        return self.sc.get("attachment_downloads") == "manual"

    def _note(self, msg: str):
        self.report.append(f"[{self.ms.elapsed() if self.ms else 0:6.1f}s] {msg}")

    def _next_messages(self, spec) -> list:
        """Build messages from a count or a dict of mailgen options; ids never repeat within a run."""
        if isinstance(spec, int):
            spec = {"count": spec}
        count = int(spec.get("count", 1))
        kw = {k: v for k, v in spec.items() if k not in ("count", "self_addressed", "thread")}
        if "attachment" in kw:
            kw["attachment"] = tuple(kw["attachment"])
        if "inline_image" in kw:
            kw["inline_image"] = tuple(kw["inline_image"])
        out = []
        for _ in range(count):
            n = self.msg_counter
            if spec.get("thread"):
                msgs = mailgen.thread(n, int(spec["thread"]), **kw)
                self.msg_counter += 1
            elif spec.get("self_addressed"):
                msgs = [mailgen.self_addressed(n, **kw)]
                self.msg_counter += 1
            else:
                msgs = [mailgen.message(n, **kw)]
                self.msg_counter += 1
            out += msgs
        return out

    def _check_host_alias(self):
        host = self.spec.options.get("imap_host")
        if not host or host in ("127.0.0.1", "localhost"):
            return
        try:
            resolved = socket.gethostbyname(host)
        except socket.gaierror:
            resolved = None
        if resolved != "127.0.0.1":
            raise ScenarioSkipped(
                f"{self.sc['name']} needs {host} to resolve to 127.0.0.1 (the engine gates this "
                f"behaviour on the hostname). Add `127.0.0.1 {host}` to /etc/hosts to enable it."
            )

    def _check_sasl_plugins(self):
        """libetpan authenticates SMTP through Cyrus SASL, which loads PLAIN/LOGIN from plugin
        files (libsasl2-modules on Debian/Ubuntu). Without them the engine never sends AUTH and
        every send fails with "ErrorAuthentication LibEtPan code: 296", which reads like a
        credentials or TLS problem rather than a missing package."""
        if not sys.platform.startswith("linux") or "SendDraftTask" not in json.dumps(self.sc.get("steps") or []):
            return
        dirs = [Path(d) for d in os.environ.get("SASL_PATH", "").split(":") if d]
        dirs += [Path("/usr/lib/sasl2"), Path("/usr/lib64/sasl2"), Path("/usr/local/lib/sasl2")]
        dirs += list(Path("/usr/lib").glob("*/sasl2"))
        if not any(next(d.glob(f"lib{mech}.so*"), None) for d in dirs for mech in ("plain", "login")):
            raise ScenarioFailure(
                "no Cyrus SASL PLAIN/LOGIN plugin found (searched SASL_PATH and /usr/lib*/sasl2), so "
                "the engine cannot AUTH to SMTP and every send fails with ErrorAuthentication. "
                "Install libsasl2-modules (apt) or cyrus-sasl-plain (dnf)."
            )

    def _initial_binary(self) -> Optional[Path]:
        """A scenario may start on another build (`binary: ab/mailsync-0df7864`, relative to
        test/) and `restart` onto the build under test, which is how a database written by
        an older engine is handed to the current one."""
        if not self.sc.get("binary"):
            return self.binary
        path = self._binary_path(self.sc["binary"])
        if not path.is_file():
            raise ScenarioSkipped(
                f"{self.sc['name']} starts on {self.sc['binary']}, which is not at {path}. "
                f"Build it first (docs/handoff-refactor-regression.md 4 for a baseline build)."
            )
        return path

    @staticmethod
    def _binary_path(value: str) -> Path:
        path = Path(value).expanduser()
        return path if path.is_absolute() else TEST_DIR / path

    def setup(self):
        self._check_host_alias()
        self._check_sasl_plugins()
        if self.work.exists():
            shutil.rmtree(self.work)
        self.work.mkdir(parents=True)
        self.server = make_server(self.spec, str(self.work / "server.log"))
        self.server.start()
        if self.spec.kind != "fake" and self.spec.options.get("smtp"):
            self.server.attach_smtp()
        self.ignore_busy = [self.server.server_path(p) for p in self.ignore_busy]
        existing = set(self.server.mailboxes())
        for name, mspec in (self.sc.get("mailboxes") or {}).items():
            mspec = mspec or {}
            if name not in existing:
                self.server.create_mailbox(name, mspec.get("special_use"))
            if mspec.get("messages"):
                flags = mspec.get("flags", ["\\Seen"])
                self.server.populate(name, self._next_messages(mspec["messages"]), flags)
            if mspec.get("duplicate_of"):
                d = mspec["duplicate_of"]
                self.server.duplicate(d["mailbox"], parse_uids(d["uids"]), name)
        for kind, key in (("calendar", "calendars"), ("address_book", "address_books")):
            for slug, collection in (self.sc.get(key) or {}).items():
                self._dav(kind).store.add(kind, slug, collection or {})
        for step in self.sc.get("setup") or []:
            self.run_step(step, allow_client=False)
        kw = self.server.account_kwargs()
        if self.spec.options.get("imap_host"):
            kw["imap_host"] = self.spec.options["imap_host"]
        if self.sc.get("account"):
            kw.update(self.sc["account"])
        account = account_json(**kw)
        self.ms = MailsyncProcess(account, self.work, binary=self._initial_binary(), identity=self.sc.get("identity"),
                                  verbose=True, env=self._engine_env(),
                                  manual_attachment_downloads=self._manual_attachment_downloads())
        self.ms.note = self._note

    def _engine_env(self) -> dict:
        """A scenario's top-level `env:` is added to the engine's environment, for the knobs the
        engine reads from it (e.g. ORPHAN_SWEEP_MAX_WAIT)."""
        env = self.server.engine_env() if self.server else {}
        env.update({k: str(v) for k, v in (self.sc.get("env") or {}).items()})
        return env

    def teardown(self):
        if self.ms:
            code = self.ms.stop()
            self._note(f"mailsync stopped ({describe_exit(code)})")
        if self.server:
            self.server.stop()
            if hasattr(self.server, "detach_smtp"):
                self.server.detach_smtp()
        if self.work.exists():
            if getattr(self.server, "dav", None):
                (self.work / "dav.log").write_text(self.server.dav.transcript())
            if getattr(self.server, "separate_dav", None):
                (self.work / "separate-dav.log").write_text(self.server.separate_dav.transcript())
            (self.work / "report.txt").write_text("\n".join(self.report) + "\n")
        if not self.keep and not self.failures and not self.xfails and self.work.exists():
            shutil.rmtree(self.work, ignore_errors=True)
            try:
                self.work.parent.rmdir()   # the session dir, once its last run is gone
            except OSError:
                pass

    # -- steps --------------------------------------------------------------------------------

    def run(self) -> list:
        """Runs the whole scenario; returns the list of failures (empty = pass)."""
        started = False
        try:
            self.setup()
            self.ms.start()
            started = True
            self._note(f"mailsync {self.ms.binary.resolve().name} started against {self.spec.id} on port {self.server.port}; migrate said: {self.ms.migrate_output}")
            for step in self.sc.get("steps") or []:
                self.run_step(step)
            self.check_expectations(self._final_expectations())
        except ScenarioSkipped:
            raise
        except ScenarioFailure as e:
            self.failures.append(str(e))
        except MailsyncError as e:
            if not started:
                raise   # could not even launch: a harness/binary problem, not an engine verdict
            # The process died mid-scenario. Still evaluate the expectations so that a
            # scenario whose `running`/`db_matches_server` are xfail'd for a known crash is
            # reported as xfail rather than as an error.
            self._note(f"mailsync died: {e}")
            try:
                self.check_expectations(self._final_expectations())
            except ScenarioFailure as e2:
                self.failures.append(str(e2))
            except MailsyncError as e2:
                self.failures.append(f"mailsync died: {e2}\n{self.ms.stderr_tail() if self.ms else ''}")
        except Exception as e:
            self._note(f"{type(e).__name__}: {e}")
            if self.ms:
                self._note(self.ms.describe())
            self.failures.append(f"{type(e).__name__}: {e}")
        finally:
            self.failures += self._dav_problems()
            self.teardown()
        return self.failures

    def _dav_problems(self) -> list:
        """Checked after every scenario with a DAV server, like the invariants: the engine never
        makes a DAV request in cleartext, where its Authorization header would be readable, and
        names itself in every one (a missing User-Agent gets IPs banned by some hosts), and never sends
        the mail password to a separate DAV server that has a login of its own."""
        problems = []
        for dav in filter(None, [getattr(self.server, "dav", None), getattr(self.server, "separate_dav", None)]):
            cleartext = [r for r in dav.requests if r.scheme == "http"]
            if cleartext:
                problems.append(f"{len(cleartext)} cleartext DAV requests, {sum(r.authorized for r in cleartext)} with the "
                                f"password: {[str(r) for r in cleartext]}")
            unnamed = [r for r in dav.requests if r.user_agent != "Mailspring"]
            if unnamed:
                problems.append(f"{len(unnamed)} DAV requests without the Mailspring User-Agent, first "
                                f"{unnamed[0]} with {unnamed[0].user_agent!r}")
            if self.failures and dav.tls_failures:
                problems.append(f"TLS handshakes failed ({dav.tls_failures[0]}): the engine does not trust the test CA. "
                                "macOS ignores harness/tls's preload for a binary signed with the hardened runtime.")
        separate_dav = getattr(self.server, "separate_dav", None)
        if separate_dav and self.server.password in separate_dav.passwords_sent():
            problems.append("the mail password was sent to the separate DAV server, which has a login of its own")
        return problems

    def run_step(self, step, allow_client: bool = True):
        if isinstance(step, str):
            step = {step: {}}
        (verb, arg), = [(k, v) for k, v in step.items() if k not in ("as", "note")]
        label = step.get("as")
        self._note(f"step {verb} {json.dumps(arg) if not isinstance(arg, str) else arg}")
        result = None
        if verb == "wait":
            result = self._wait(arg)
        elif verb == "sync":
            result = self.ms.sync_pass(timeout=float(arg.get("timeout", 180)) if isinstance(arg, dict) else 180,
                                       ignore_busy=self.ignore_busy)
        elif verb == "snapshot":
            result = self._snapshot(arg if isinstance(arg, str) else label or "snapshot")
        elif verb == "restart":
            result = self._restart(arg or {})
        elif verb == "force_scans":
            result = self._force_scans(arg or {})
        elif verb == "db.sql":
            result = self._db_sql(arg)
        elif verb == "assert":
            self.check_expectations(arg)
        elif verb.startswith("server."):
            result = self._server_step(verb[len("server."):], arg or {})
        elif verb.startswith("client."):
            if not allow_client:
                raise ScenarioFailure(f"{verb} is not allowed in setup (mailsync is not running yet)")
            result = self._client_step(verb[len("client."):], arg or {})
        else:
            raise ScenarioFailure(f"unknown step {verb!r}")
        if label:
            self.labels[label] = result
        return result

    def _wait(self, arg):
        if arg == "quiescent" or arg is None:
            self.ms.wait_quiescent(timeout=180, ignore_busy=self.ignore_busy)
            return
        if isinstance(arg, (int, float)):
            time.sleep(float(arg))
            return
        if "seconds" in arg:
            time.sleep(float(arg["seconds"]))
        if "quiescent" in arg:
            self.ms.wait_quiescent(timeout=float(arg.get("timeout", 180)), settle=float(arg.get("settle", 2.0)),
                                   ignore_busy=self.ignore_busy)
        if "log" in arg and "count" in arg:
            # The nth match, for a line the engine logs again on each pass (an idle disconnect).
            n = int(arg["count"])
            self.ms.wait_for(lambda: len(self.ms.grep(arg["log"])) >= n, float(arg.get("timeout", 60)),
                             f"{n} log lines /{arg['log']}/")
        elif "log" in arg:
            self.ms.wait_for_log(arg["log"], timeout=float(arg.get("timeout", 60)))
        if "counts" in arg:
            self.ms.wait_for(lambda: not self.expect_counts(arg["counts"]), float(arg.get("timeout", 60)),
                             f"placement counts {arg['counts']}")
        if "expect" in arg:
            self.ms.wait_for(lambda: not self._problems_with(arg["expect"]), float(arg.get("timeout", 60)),
                             f"expectations {json.dumps(arg['expect'])}")
        if "task" in arg:
            task_id = self.labels[arg["task"]]
            self._wait_task(task_id, float(arg.get("timeout", 60)))
        if "attachment" in arg:
            self._wait_attachment(self.labels[arg["attachment"]], float(arg.get("timeout", 60)))
        if "idle" in arg and self.spec.kind == "fake":
            self.server.imap.wait_for_idle(float(arg.get("timeout", 60)))

    def _problems_with(self, expect: dict) -> list:
        return [p for key, arg in expect.items() for p in getattr(self, f"expect_{key}")(arg)]

    def _wait_attachment(self, request_id: str, timeout: float):
        def done():
            result = self.ms.attachment_result(request_id)
            return result is not None and result.get("status") in ("complete", "failed")
        self.ms.wait_for(done, timeout, f"attachment request {request_id} to finish")

    def _wait_task(self, task_id: str, timeout: float):
        def done():
            with self.ms.db() as c:
                row = c.execute("SELECT status FROM Task WHERE id = ?", (task_id,)).fetchone()
            return row is not None and row[0] in ("complete", "cancelled")
        self.ms.wait_for(done, timeout, f"task {task_id} to complete")
        with self.ms.db() as c:
            row = c.execute("SELECT data FROM Task WHERE id = ?", (task_id,)).fetchone()
        data = json.loads(row[0])
        if data.get("error"):
            self._note(f"task {task_id} finished with error {json.dumps(data['error'])}")

    def _named(self, by_path: dict) -> dict:
        """Re-key a {Folder.path: ...} map from the engine's database by scenario mailbox name."""
        return {self.server.scenario_name(path): v for path, v in by_path.items()}

    def _snapshot(self, name: str):
        with self.ms.db() as c:
            snap = self._named(dbmod.placements(c))
        self.snapshots[name] = snap
        return snap

    def _restart(self, arg: dict):
        code = self.ms.stop()
        self.earlier_deltas += self.ms.deltas()
        self._note(f"mailsync stopped for restart (exit {code})")
        # Steps in `before:` run while the engine is down - the honest way to build up server
        # state the engine did not watch happen (e.g. thousands of flag changes that make one
        # large modseq gap, as when the app was closed for a long time).
        for step in arg.get("before") or []:
            self.run_step(step, allow_client=False)
        account = self.ms.account
        # `settings:` changes the account's settings, as "Update Settings..." in the app does;
        # a null removes one.
        for key, value in (arg.get("settings") or {}).items():
            if value is None:
                account["settings"].pop(key, None)
            else:
                account["settings"][key] = value
        # Without `binary:` the restart lands on the build under test, whatever the scenario
        # started on. Relative paths resolve against test/, like the top-level `binary:`.
        binary = self._binary_path(arg["binary"]) if arg.get("binary") else self.binary
        self.ms = MailsyncProcess(account, self.work, binary=binary, identity=self.sc.get("identity"), verbose=True,
                                  env=self._engine_env(),
                                  manual_attachment_downloads=self._manual_attachment_downloads())
        self.ms.note = self._note
        self.ms.start()
        self._note(f"mailsync {self.ms.binary.resolve().name} restarted; migrate said: {self.ms.migrate_output}")
        if arg.get("wait", True):
            self.ms.wait_quiescent(timeout=float(arg.get("timeout", 180)), ignore_busy=self.ignore_busy)

    def _force_scans(self, arg: dict):
        """Stopgap until the engine reads scan intervals from the environment: backdate the
        folders' last deep/shallow scan so the next pass takes the scan branch, then wake."""
        keys = arg.get("keys", ["lastDeep", "lastShallow", "lastCleanup"])
        conn = sqlite3.connect(str(self.ms.db_path), timeout=30)
        try:
            for key in keys:
                conn.execute(f"UPDATE Folder SET data = json_set(data, '$.localStatus.{key}', 0)")
            conn.commit()
        finally:
            conn.close()
        self._note(f"backdated {keys} on every folder")
        if arg.get("sync", True):
            self.ms.sync_pass(timeout=float(arg.get("timeout", 180)), ignore_busy=self.ignore_busy)

    def _db_sql(self, statements) -> int:
        """Writes the engine's database while it is stopped (`restart: {before: [...]}`): how a
        scenario reproduces a stored state that users' databases carry when the engine path
        that produced it is unknown. Every derived layer must be written consistently, or the
        invariants report the scenario's own edit."""
        if self.ms.running:
            raise ScenarioFailure("db.sql writes a stopped engine's database; use it under restart: {before: [...]}")
        conn = sqlite3.connect(str(self.ms.db_path), timeout=30)
        try:
            changed = sum(conn.execute(sql).rowcount for sql in ([statements] if isinstance(statements, str) else statements))
            conn.commit()
        finally:
            conn.close()
        self._note(f"db.sql changed {changed} rows")
        return changed

    def _resolve_messages(self, sel: dict) -> list:
        """{mailbox, uids} -> engine message ids, via the placements view; or
        {header_message_ids: [...]} for rows that have no server placement yet (a draft the
        client saved locally sits at UID 0 and is invisible to the placements view)."""
        if "header_message_ids" in sel:
            wanted = [h.strip("<>") for h in sel["header_message_ids"]]
            with self.ms.db() as c:
                rows = c.execute("SELECT id, headerMessageId FROM Message").fetchall()
            by_hmid = {(r["headerMessageId"] or "").strip("<>"): r["id"] for r in rows}
            missing = [h for h in wanted if h not in by_hmid]
            if missing:
                raise ScenarioFailure(f"messages with Message-ID {missing} are not in the engine's database")
            return [by_hmid[h] for h in wanted]
        with self.ms.db() as c:
            pl = self._named(dbmod.placements(c))
        folder = pl.get(sel["mailbox"], {})
        uids = parse_uids(sel["uids"]) if "uids" in sel else sorted(folder)
        missing = [u for u in uids if u not in folder]
        if missing:
            raise ScenarioFailure(f"messages {sel['mailbox']} UIDs {missing} are not in the engine's database")
        return [folder[u].message_id for u in uids]

    def _resolve_threads(self, sel: dict) -> list:
        ids = self._resolve_messages(sel)
        with self.ms.db() as c:
            rows = c.execute(f"SELECT DISTINCT threadId FROM Message WHERE id IN ({','.join('?' * len(ids))})", ids).fetchall()
        return [r[0] for r in rows if r[0]]

    def _folder_json(self, path: str) -> dict:
        """Folder (or, on Gmail, Label) JSON as the client would pass it in a task."""
        with self.ms.db() as c:
            path = self.server.server_path(path)
            row = c.execute("SELECT data FROM Folder WHERE path = ?", (path,)).fetchone()
            if row is None:
                row = c.execute("SELECT data FROM Label WHERE path = ?", (path,)).fetchone()
        if row is None:
            raise ScenarioFailure(f"folder/label {path!r} is not in the engine's database")
        return json.loads(row[0])

    def _server_step(self, op: str, arg: dict):
        at = arg.pop("at", None)
        if at and self.spec.kind == "fake":
            # Defer until the protocol moment; the fake runs the hook on the session's thread.
            # `at: name` fires on whichever session gets there first; `at: {hook, session,
            # command, mailbox}` narrows it (e.g. the background worker's next UID FETCH of
            # INBOX while the foreground idles).
            spec = {"hook": at} if isinstance(at, str) else dict(at)
            hook = spec.pop("hook")
            # `delay` holds the hooked session's thread after the change, i.e. the server
            # answers that session's command late - long enough for another connection to
            # act on the change first.
            delay = float(spec.pop("delay", 0))
            # `every: true` keeps the hook armed, e.g. to fail a folder's STATUS on every pass.
            once = not spec.pop("every", False)

            def fire(session):
                self._note(f"hook {hook} {spec or ''} fired on session {session.sid} "
                           f"({'foreground' if session.has_idled else 'background'}, {session.selected} selected): "
                           f"server.{op} {json.dumps(arg)}")
                if op == "reject":   # `close: true` ends the session after the NO, as a server does after a rejected login
                    session.reject_next = (arg.get("code"), arg.get("text", "Command failed."), bool(arg.get("close")))
                elif op == "desync":
                    session.desynced = True
                elif op == "garble":
                    session.garble_next = True
                elif op == "drop_connection":   # this connection only, closed before it answers
                    self.server.drop_session(session)
                else:
                    self._server_op(op, arg)
                if delay:
                    time.sleep(delay)
            self.server.at(hook, fire, once=once, **spec)
            return
        if at:
            self._note(f"(server {self.spec.kind} has no hook {at}; applying server.{op} immediately)")
        return self._server_op(op, arg)

    def _server_op(self, op: str, arg: dict):
        s = self.server
        if op == "expunge":
            s.expunge(arg["mailbox"], parse_uids(arg["uids"]))
        elif op == "flags":
            s.set_flags(arg["mailbox"], parse_uids(arg["uids"]), add=arg.get("add", []), remove=arg.get("remove", []),
                        per_message=bool(arg.get("per_message", False)))
        elif op == "labels":
            s.set_labels(arg["mailbox"], parse_uids(arg["uids"]), add=arg.get("add", []), remove=arg.get("remove", []))
        elif op == "move":
            s.move(arg["mailbox"], parse_uids(arg["uids"]), arg["to"])
        elif op == "copy":
            s.copy(arg["mailbox"], parse_uids(arg["uids"]), arg["to"])
        elif op == "duplicate":
            s.duplicate(arg["mailbox"], parse_uids(arg["uids"]), arg["to"])
        elif op == "append":
            raws = self._next_messages(arg.get("messages", 1))
            return s.populate(arg["mailbox"], raws, arg.get("flags", ["\\Seen"]))
        elif op == "create_mailbox":
            s.create_mailbox(arg["name"], arg.get("special_use"))
        elif op == "delete_mailbox":
            s.delete_mailbox(arg["name"])
        elif op == "set_uidvalidity":
            s.set_uidvalidity(arg["mailbox"], int(arg["value"]))
        elif op == "set_uidnext":
            s.set_uidnext(arg["mailbox"], int(arg["value"]))
        elif op == "drop_connections":
            s.drop_connections()
        elif op == "drop_connection":
            s.drop_connections()  # without a hook (or off the fake) there is no one connection to pick
        elif op == "index":
            s.index()
        elif op == "pause":
            pass  # with `at` + `delay`: holds one reply without changing the server
        elif op == "reject":
            pass  # only meaningful with `at` on the fake, which answers the hooked command NO
        elif op == "clear_hooks":
            s.clear_hooks()
        elif op == "desync":
            pass  # only meaningful with `at` on the fake: that session answers every further command BAD
        elif op == "smtp_hold":
            self._smtp().hold()
        elif op == "smtp_release":
            self._note(f"released {self._smtp().release()} held SMTP deliveries")
        elif op == "graph_calendars":
            self._graph().set_calendars(arg["calendars"])
        elif op == "graph_failures":
            self._graph().set_failures(arg["failures"])
        elif op == "graph_events":
            self._graph().set_events(arg["calendar"], arg["events"])
        elif op == "graph_events_delay":
            self._graph().events_delay = float(arg["seconds"])
        elif op == "graph_contact":   # {contact: Graph fields, with `id` to change one} - another client's edit
            self._graph().contacts.put(arg["contact"])
        elif op == "graph_contact_delete":
            self._graph().contacts.delete(arg["id"])
        elif op == "graph_contact_folders":
            self._graph().contacts.set_folders(arg["folders"])
        elif op == "graph_contacts_page_delay":
            self._graph().contacts_page_delay = float(arg["seconds"])
        elif op == "graph_contacts_expire_delta":
            self._graph().contacts.expire_delta_links()
        elif op.startswith("dav_"):
            self._dav_op(op[len("dav_"):], arg)
        else:
            raise ScenarioFailure(f"unknown server op {op!r}")

    def _dav(self, kind: str = ""):
        """The DAV server holding `kind` ("calendar" or "address_book"): `separate_dav`, when the
        server entry has one that holds it."""
        if kind in getattr(self.server, "separate_dav_kinds", ()):
            return self.server.separate_dav
        dav = getattr(self.server, "dav", None)
        if dav is None:
            raise ScenarioFailure("this scenario needs a DAV server: add `dav: radicale` to the server entry")
        return dav

    def _dav_op(self, op: str, arg: dict):
        """What another client, or the server's administrator, does to a calendar or address book."""
        if op == "personality":   # {name, kind}: from now on the server answers as that personality
            self._dav(arg.get("kind", "")).personality = get_personality(arg["name"])
            return
        if op == "password":      # {password, kind}: the password is changed on the server
            self._dav(arg.get("kind", "")).set_password(arg["password"])
            return
        store = self._dav().store
        separate_dav = getattr(self.server, "separate_dav", None)
        if separate_dav and arg.get("collection") in separate_dav.store.collections:
            store = separate_dav.store
        with store.lock:
            if op == "put":   # {collection, resource, data: text, or the arguments of event_ics / vcard}
                collection = store.collections[arg["collection"]]
                build = event_ics if collection.kind == "calendar" else vcard
                data = arg["data"]
                collection.put(arg["resource"], data if isinstance(data, str) else build(**data))
            elif op == "delete":
                store.collections[arg["collection"]].delete(arg["resource"])
            elif op == "create_calendar":
                store.add("calendar", arg["collection"], {k: v for k, v in arg.items() if k != "collection"})
            elif op == "delete_collection":
                store.remove(arg["collection"])
            elif op == "expire_sync_tokens":
                store.collections[arg["collection"]].expire_tokens()
            else:
                raise ScenarioFailure(f"unknown server op 'dav_{op}'")

    def _graph(self):
        graph = getattr(self.server, "graph", None)
        if graph is None:
            raise ScenarioFailure("this step needs Graph: add `graph: true` to the server entry")
        return graph

    def _smtp(self):
        smtp = getattr(self.server, "smtp", None)
        if smtp is None:
            raise ScenarioFailure("this step needs SMTP: add `smtp: true` to the server entry")
        return smtp

    def _event_json(self, key: str, replacements: list) -> dict:
        """The Event row `<icsuid>|<recurrenceId>`, its ICS with each [from, to] replaced once,
        as the client edits the stored copy."""
        with self.ms.db() as c:
            rows = [json.loads(r[0]) for r in c.execute("SELECT data FROM Event").fetchall()]
        by_key = {f"{r.get('icsuid')}|{r.get('rid', '')}": r for r in rows}
        if key not in by_key:
            raise ScenarioFailure(f"no Event row {key}; rows: {sorted(by_key)}")
        return self._edited_event(by_key[key], replacements, f"event {key}'s")

    def _edited_event(self, event: dict, replacements: list, whose: str) -> dict:
        event["ics"] = self._replaced_once(event["ics"], replacements, f"{whose} ICS")
        return event

    @staticmethod
    def _replaced_once(text: str, replacements: list, whose: str) -> str:
        for old, new in replacements:
            if text.count(old) != 1:
                raise ScenarioFailure(f"{old!r} is in {whose} {text.count(old)} times, not once")
            text = text.replace(old, new)
        return text

    def _card_json(self, contact_id: str, replacements: list) -> dict:
        """The address-book Contact row `contact_id`, its vCard with each [from, to] replaced once."""
        with self.ms.db() as c:
            row = c.execute("SELECT data FROM Contact WHERE source = 'carddav' AND id = ?", (contact_id,)).fetchone()
        if row is None:
            raise ScenarioFailure(f"no address-book contact {contact_id!r}")
        contact = json.loads(row[0])
        contact["info"]["vcf"] = self._replaced_once(contact["info"]["vcf"], replacements, f"contact {contact_id}'s vCard")
        return contact

    def _graph_contact_json(self, graph_id: str, info_set: dict) -> dict:
        """The Contact row Graph id `graph_id` is stored in, as the client sends it: `info_set`
        replaces fields of its info (null drops one), and its name and email follow, as the client's
        editor sets them."""
        with self.ms.db() as c:
            row = dbmod.graph_contact(c, graph_id)
        if row is None:
            raise ScenarioFailure(f"no Contact row for Graph contact {graph_id!r}")
        contact = row["json"]
        for name, value in info_set.items():
            if value is None:
                contact["info"].pop(name, None)
            else:
                contact["info"][name] = value
        if "displayName" in info_set:
            contact["name"] = info_set["displayName"] or ""
        if "emailAddresses" in info_set:
            contact["email"] = ((info_set["emailAddresses"] or [{}])[0]).get("address", "")
        return contact

    def _calendar_json(self, name: str) -> dict:
        with self.ms.db() as c:
            rows = [json.loads(r[0]) for r in c.execute("SELECT data FROM Calendar").fetchall()]
        row = next((r for r in rows if r.get("name") == name), None)
        if row is None:
            raise ScenarioFailure(f"no calendar named {name!r}")
        return row

    def _client_step(self, op: str, arg: dict):
        if op == "wake":
            self.ms.wake()
            return
        if op == "sync_calendar":
            self.ms.sync_calendar()
            return
        if op == "close_stdin":
            self.ms.close_stdin()
            return
        if op == "task":
            task = dict(arg)
            if "messages" in task:
                task["messageIds"] = self._resolve_messages(task.pop("messages"))
            if "threads" in task:   # {mailbox, uids} -> the distinct threadIds of those messages
                task["threadIds"] = self._resolve_threads(task.pop("threads"))
            if task.get("__cls") == "DestroyCategoryTask":   # the engine DELETEs this path
                task["path"] = self._folder_json(task["path"])["path"]
            if isinstance(task.get("folder"), str):
                task["folder"] = self._folder_json(task["folder"])
            if "event_of" in task:   # "<icsuid>|<recurrenceId>": that row as the client sends it, its ICS edited
                task["event"] = self._event_json(task.pop("event_of"), task.pop("ics_replace", []))
                task.setdefault("calendarId", task["event"]["cid"])
            if "event_like" in task:   # the event an earlier task sent, its ICS edited, as Undo sends its snapshot
                earlier = self.queued_tasks[self.labels[task.pop("event_like")]]
                task["event"] = self._edited_event(dict(earlier["event"]), task.pop("ics_replace", []), "the earlier task's")
                task.setdefault("calendarId", earlier["calendarId"])
            if "calendar_of" in task:   # a new event on the calendar with this name
                calendar = self._calendar_json(task.pop("calendar_of"))
                task["calendarId"] = calendar["id"]
                task["event"] = {"__cls": "Event", "aid": self.ms.account["id"], "cid": calendar["id"], **task.get("event", {})}
            if "contact_of" in task:   # that Graph contact's row as the client sends it, `info_set` fields changed
                task["contact"] = self._graph_contact_json(task.pop("contact_of"), task.pop("info_set", {}))
            if "contacts_of" in task:   # DestroyContactTask's rows
                task["contacts"] = [self._graph_contact_json(graph_id, {}) for graph_id in task.pop("contacts_of")]
            if "card_of" in task:   # that address-book contact's row as the client sends it, its vCard edited
                task["contact"] = self._card_json(task.pop("card_of"), task.pop("vcf_replace", []))
            if "cards_of" in task:   # DestroyContactTask's rows
                task["contacts"] = [self._card_json(contact_id, []) for contact_id in task.pop("cards_of")]
            if isinstance(task.get("contact"), dict) and "id" not in task["contact"]:   # a new contact
                task["contact"] = {"__cls": "Contact", "aid": self.ms.account["id"], "v": 0, **task["contact"]}
            if "events_of" in task:   # DestroyEventTask's rows
                task["events"] = [self._event_json(key, []) for key in task.pop("events_of")]
            if "sourceFolders" in task:   # the perspective's folders, as paths -> sourceFolderIds
                task["sourceFolderIds"] = [self._folder_json(p)["id"] for p in task.pop("sourceFolders")]
            for key in ("labelsToAdd", "labelsToRemove"):
                if key in task:
                    task[key] = [self._folder_json(l) if isinstance(l, str) else l for l in task[key]]
            if isinstance(task.get("draft"), dict):
                # the client serializes these on every Message; the engine reads them unguarded
                draft = task["draft"]
                draft.setdefault("aid", self.ms.account["id"])
                draft.setdefault("v", 0)
                draft.setdefault("date", int(time.time()))
                draft.setdefault("__cls", "Message")
                draft["files"] = [self._attachment_file(f) for f in draft.get("files") or []]
            task_id = self.ms.queue_task(task)
            self.queued_tasks[task_id] = task
            self._note(f"queued {task['__cls']} as {task_id}")
            return task_id
        if op == "undo_task":
            return self._undo_task(arg)
        if op == "need_bodies":
            self.ms.need_bodies(self._resolve_messages(arg["messages"]))
            return
        if op == "search":
            return self._search(arg)
        if op == "search_cancel":   # {of: label} or {searchId: id}
            search_id = self.labels[arg["of"]] if "of" in arg else arg["searchId"]
            self.ms.send({"type": "search-remote-cancel", "searchId": search_id})
            return None
        if op == "search_without_id":
            self.ms.send({"type": "search-remote", "criteria": ["all"]})
            return None
        if op == "send":   # a packet exactly as given, for requests the client would never form
            self.ms.send(dict(arg))
            return None
        if op == "cache_delete_lock":
            self._cache_delete_lock = sqlite3.connect(self.ms.config_dir / "attachment-cache-lock.sqlite", timeout=0)
            self._cache_delete_lock.execute("BEGIN EXCLUSIVE")
            return
        if op == "cache_delete_unlock":
            self._cache_delete_lock.close()
            return
        if op == "attachment_fetch":
            return self._attachment_fetch(arg)
        if op == "replace_attachment_file":
            directory = self._attachment_dir(arg)
            if not directory.exists():
                raise ScenarioFailure(f"attachment directory {directory} does not exist")
            (directory / arg["filename"]).write_text(arg["contents"])
            return
        if op == "delete_attachment_file":
            directory = self._attachment_dir(arg)
            if not directory.exists():
                raise ScenarioFailure(f"attachment directory {directory} does not exist")
            shutil.rmtree(directory)
            return
        raise ScenarioFailure(f"unknown client op {op!r}")

    def _file_id_for(self, arg: dict) -> str:
        """{messages: {mailbox, uids}, filename}: the id of that attachment's File row."""
        (message_id,) = self._resolve_messages(arg["messages"])
        with self.ms.db() as c:
            rows = c.execute("SELECT id, data FROM File").fetchall()
        for file_id, data in rows:
            file_json = json.loads(data)
            if file_json.get("messageId") == message_id and file_json.get("filename") == arg["filename"]:
                return file_id
        raise ScenarioFailure(f"no attachment {arg['filename']!r} on {message_id} in the engine's database")

    def _attachment_dir(self, arg: dict) -> Path:
        file_id = self._file_id_for(arg).lower()
        return self.ms.config_dir / "files" / file_id[0:2] / file_id[2:4] / file_id

    def _attachment_fetch(self, arg: dict) -> str:
        """Asks the engine for one attachment's bytes the way the client does. Returns the request
        id; `as: label` then `wait: {attachment: label}` waits for its final result."""
        file_id = self._file_id_for(arg)
        request_id = f"req-{file_id[:12]}-{next(_attachment_request_numbers)}"
        self.ms.attachment_fetch(request_id, file_id)
        self._note(f"queued attachment fetch {request_id} for file {file_id}")
        return request_id

    def _search(self, arg: dict) -> str:
        """`search-remote` on stdin, as the client sends it for a submitted query: `criteria`
        and `gmailRaw` pass through, `folders` (scenario paths) become `folderIds`. Waits for
        the final ProcessSearchResult unless `wait: false`; returns the search id for `expect: search`."""
        search_id = f"search-{int(time.time() * 1000)}-{len(self.labels)}"
        packet = {"type": "search-remote", "searchId": search_id}
        for key in ("criteria", "gmailRaw", "limit", "fetchLimit"):
            if key in arg:
                packet[key] = arg[key]
        for key in ("criteria", "gmailRaw"):
            if key in packet:
                packet[key] = self._resolve_search_dates(packet[key])
        if "folders" in arg:
            packet["folderIds"] = [self._folder_json(p)["id"] for p in arg["folders"]]
        self.ms.send(packet)
        if arg.get("wait", True):
            self.ms.wait_for(lambda: self._search_result(search_id) is not None,
                             float(arg.get("timeout", 60)), f"search {search_id} to finish")
        return search_id

    def _resolve_search_dates(self, criteria):
        """`@today`, `@today-3`, `@today+1` -> YYYY-MM-DD in the engine's local zone, because a
        server stamps APPENDed mail with the time it arrived; `@repeat:a:1025` -> "aaa..."."""
        if isinstance(criteria, list):
            return [self._resolve_search_dates(c) for c in criteria]
        if isinstance(criteria, str) and criteria.startswith("@repeat:"):   # @repeat:<text>:<count>
            _, text, count = criteria.split(":")
            return text * int(count)
        m = re.match(r"^@today([+-]\d+)?$", criteria) if isinstance(criteria, str) else None
        if not m:
            return criteria
        return (datetime.now() + timedelta(days=int(m.group(1) or 0))).strftime("%Y-%m-%d")

    def _search_result(self, search_id: str, done: bool = True):
        """The last ProcessSearchResult the engine emitted for this search (the final one when `done`)."""
        found = [m for d in self.ms.deltas("ProcessSearchResult") for m in d.models
                 if m.get("id") == search_id and (m.get("done") or not done)]
        return found[-1] if found else None

    def _attachment_file(self, spec: dict) -> dict:
        """A draft attachment given as {filename, bytes, localFilename?, onDisk?, contentType?, contentId?}:
        write that many pseudo-random bytes in the file's directory under `localFilename` (the
        name the client records for what it wrote), else `onDisk` (the name the engine must
        derive, when it isn't `filename`), else `filename`, and return the File JSON the client
        would send."""
        if "bytes" not in spec:
            return spec
        file_id = spec.get("id") or hashlib.sha1(spec["filename"].encode()).hexdigest()[:24]
        folder = self.ms.config_dir / "files" / file_id[0:2] / file_id[2:4] / file_id
        folder.mkdir(parents=True, exist_ok=True)
        data = random.Random(file_id).randbytes(int(spec["bytes"]))
        (folder / spec.get("localFilename", spec.get("onDisk", spec["filename"]))).write_bytes(data)
        out = {"id": file_id, "__cls": "File", "aid": self.ms.account["id"], "v": 0,
               "filename": spec["filename"], "size": len(data),
               "contentType": spec.get("contentType", "application/octet-stream")}
        if "localFilename" in spec:
            out["localFilename"] = spec["localFilename"]
        if spec.get("contentId"):
            out["contentId"] = spec["contentId"]
        return out

    def _undo_task(self, arg: dict):
        """{of: label}: queue the undo of a completed task the way UndoRedoStore does
        (Task.createIdenticalTask + ChangeFolderTask.createUndoTasks): same class and item
        ids, isUndo, and for a ChangeFolderTask the engine-written `undoPlacements` copied to
        `restorePlacements`, `sourceFolderIds` set to the original destination and `folder`
        to the first recorded source folder."""
        original_id = self.labels[arg["of"]]
        with self.ms.db() as c:
            row = c.execute("SELECT data FROM Task WHERE id = ?", (original_id,)).fetchone()
        if row is None:
            raise ScenarioFailure(f"task {original_id} is not in the engine's database")
        data = json.loads(row[0])
        undo = {k: v for k, v in data.items() if k not in ("id", "status", "v", "error", "undoPlacements", "createdAt")}
        undo["isUndo"] = True
        if data.get("__cls") == "ChangeFolderTask":
            placements = data.get("undoPlacements") or {}
            if not placements:
                raise ScenarioFailure(f"task {original_id} recorded no undoPlacements; the engine's local phase did not run")
            undo["restorePlacements"] = placements
            undo["sourceFolderIds"] = [data["folder"]["id"]]
            first = next((entry["folderId"] for entries in placements.values() for entry in entries), None)
            with self.ms.db() as c:
                frow = c.execute("SELECT data FROM Folder WHERE id = ?", (first,)).fetchone()
            if frow is not None:
                undo["folder"] = json.loads(frow[0])
        elif "unread" in undo:
            undo["unread"] = not undo["unread"]
        elif "starred" in undo:
            undo["starred"] = not undo["starred"]
        task_id = self.ms.queue_task(undo)
        self._note(f"queued undo of {original_id} ({undo['__cls']}) as {task_id}: restorePlacements={json.dumps(undo.get('restorePlacements'))}")
        return task_id

    # -- expectations ---------------------------------------------------------------------------

    def _final_expectations(self) -> dict:
        """The scenario's `expect`, with `invariants` appended last unless it is `false`, so
        every scenario ends with the derived-state consistency check."""
        expect = dict(self.sc.get("expect") or {})
        inv = expect.pop("invariants", {})
        if inv is not False:
            expect["invariants"] = inv
        return expect

    def check_expectations(self, expect: dict):
        problems = []
        crash_expected = False
        for key, arg in expect.items():
            arg = dict(arg) if isinstance(arg, dict) else (arg or {})
            xfail = self._xfail_reason(arg.pop("xfail", None)) if isinstance(arg, dict) else None
            if key == "running" and xfail:
                crash_expected = True
            checker = getattr(self, f"expect_{key}", None)
            if checker is None:
                raise ScenarioFailure(f"unknown expectation {key!r}")
            try:
                found = checker(arg)
            except MailsyncError as e:
                found = [f"{key}: {e}"]   # the process died while checking; still subject to xfail
            if xfail:
                # A known engine bug: failing is expected and recorded, passing means the
                # marker can be removed. Neither fails the scenario.
                if found:
                    self.xfails.append(f"{key}: {xfail}")
                    self._note(f"XFAIL {key} ({xfail}): " + "; ".join(found[:3]))
                else:
                    self.xpasses.append(f"{key}: {xfail}")
                    self._note(f"XPASS {key} - passes now, remove xfail: {xfail}")
                continue
            problems += found
        if self.ms and self.ms.exit_code is not None and not expect.get("exit") and not crash_expected:
            problems.append(f"mailsync stopped ({describe_exit(self.ms.exit_code)})\n{self.ms.stderr_tail()}")
        for p in problems:
            self._note("FAIL " + p)
        if problems:
            raise ScenarioFailure("\n".join(problems))

    def _xfail_reason(self, xfail):
        """`xfail: reason` applies to every server; `xfail: {dovecot: reason, "fake:plain": reason}`
        only to the matching server kind or kind:profile."""
        if not xfail or isinstance(xfail, str):
            return xfail
        for key in (self.spec.id, self.spec.kind):
            if key in xfail:
                return xfail[key]
        return None

    def expect_db_matches_server(self, arg: dict) -> list:
        with self.ms.db() as c:
            local = self._named(dbmod.placements(c))
        truth = self.server.truth()
        return compare_placements(local, truth, mailboxes=arg.get("mailboxes"),
                                  check_flags=arg.get("flags", True), check_labels=arg.get("labels", False))

    def expect_invariants(self, arg: dict) -> list:
        """Derived state (message snapshots, thread refcounts, ThreadCategory, ThreadCounts)
        recomputed from the canonical tables; see harness/invariants.py. `skip: [names]`
        disables individual checks. Several derived layers are written in separate
        transactions, so the check waits for quiescence first."""
        if self.ms.running:
            try:
                self.ms.wait_quiescent(timeout=60, ignore_busy=self.ignore_busy)
            except TimeoutError:
                self._note(f"invariants: engine not quiescent after 60s ({getattr(self.ms, 'wait_reason', '')}); checking anyway")
        with self.ms.db() as c:
            return invariants.check(c, skip=arg.get("skip") or [])

    def expect_migrate_output(self, pattern) -> list:
        """The last `--mode migrate` stdout, whitespace collapsed, matches `pattern`. The
        client opens its progress window on "Running Migration"."""
        out = self.ms.migrate_output or ""
        return [] if re.search(pattern, out) else [f"migrate said {out!r}, expected /{pattern}/"]

    def expect_counts(self, arg: dict) -> list:
        with self.ms.db() as c:
            counts = {mb: len(uids) for mb, uids in self._named(dbmod.placements(c)).items()}
            total = dbmod.message_count(c)
        out = []
        for mb, n in arg.items():
            if mb == "total":
                if total != n:
                    out.append(f"expected {n} Message rows, found {total}")
            elif counts.get(mb, 0) != n:
                out.append(f"expected {n} messages in {mb}, found {counts.get(mb, 0)}")
        return out

    def expect_shown(self, arg: dict) -> list:
        with self.ms.db() as c:
            shown = self._named(dbmod.shown_counts_by_folder(c))
        return [f"expected {n} messages shown in {mb}, found {shown.get(mb, 0)}"
                for mb, n in arg.items() if shown.get(mb, 0) != n]

    def expect_stable(self, arg: dict) -> list:
        """The flapping detector: N further passes must not change any placement."""
        passes = int(arg.get("passes", 2))
        out = []
        with self.ms.db() as c:
            before = self._named(dbmod.placements(c))
        for i in range(passes):
            t = self.ms.sync_pass(timeout=float(arg.get("timeout", 180)), ignore_busy=self.ignore_busy)
            with self.ms.db() as c:
                after = self._named(dbmod.placements(c))
            changes = placement_changes(before, after)
            if changes:
                out.append(f"pass {i + 1}: {len(changes)} placement changes on an idle mailbox: "
                           + "; ".join(changes[:6]))
            # Deleting a message that was still placed at the start of the pass is churn; the
            # engine's deferred deletion of already-unlinked rows is not.
            placed = {pl.message_id for uids in before.values() for pl in uids.values()}
            gone = [mid for d in self.ms.deltas("Message", since=t) if d.type == "unpersist" for mid in d.ids() if mid in placed]
            if gone:
                out.append(f"pass {i + 1}: {len(gone)} placed messages were deleted on an idle mailbox")
            before = after
        return out

    def expect_log_absent(self, patterns) -> list:
        out = []
        for p in patterns:
            hits = self.ms.grep(p)
            if hits:
                out.append(f"log contains /{p}/ ({len(hits)}x): {hits[0].msg[:160]}")
        return out

    def expect_log_present(self, patterns) -> list:
        return [f"log does not contain /{p}/" for p in patterns if not self.ms.grep(p)]

    def expect_log_order(self, patterns) -> list:
        """[regex, ...]: a line matching each pattern, each after the line the one before matched,
        e.g. the order of the commands a loop sends."""
        lines = [l.msg for l in self.ms.log()]
        i = 0
        for n, pattern in enumerate(patterns):
            rx = re.compile(pattern)
            while i < len(lines) and not rx.search(lines[i]):
                i += 1
            if i == len(lines):
                return [f"log order: no /{pattern}/ after /{patterns[n - 1]}/" if n else f"log order: no /{pattern}/"]
            i += 1
        return []

    def expect_attachment_files(self, arg: dict) -> list:
        """{messages: {mailbox, uids}, bodyContains?, bodyStored?, files: {filename: {size?, contentId?, onDisk?}}}:
        the File rows the engine recorded for one message, and whether each file's bytes are on disk.
        `size` is compared exactly; `onDisk` checks the file at its MailUtils::pathForFile location."""
        (message_id,) = self._resolve_messages(arg["messages"])
        out = []
        with self.ms.db() as c:
            rows = {}
            for file_id, data in c.execute("SELECT id, data FROM File").fetchall():
                row = json.loads(data)
                if row.get("messageId") == message_id:
                    rows[row.get("filename")] = (file_id, row)
            body = c.execute("SELECT value FROM MessageBody WHERE id = ?", (message_id,)).fetchone()
        if "bodyStored" in arg and bool(body is not None and body[0] is not None) != arg["bodyStored"]:
            out.append(f"body of {message_id} stored: expected {arg['bodyStored']}")
        if "bodyContains" in arg:
            text = body[0] if body and body[0] else ""
            needles = arg["bodyContains"]
            for needle in [needles] if isinstance(needles, str) else needles:
                if needle not in text:
                    out.append(f"body of {message_id} does not contain {needle!r}")
        if "messageFields" in arg:
            with self.ms.db() as c:
                message_data = json.loads(c.execute("SELECT data FROM Message WHERE id = ?", (message_id,)).fetchone()[0])
            for key, value in arg["messageFields"].items():
                if message_data.get(key) != value:
                    out.append(f"message {key}: {message_data.get(key)!r}, expected {value!r}")
        for filename, want in arg.get("files", {}).items():
            if filename not in rows:
                out.append(f"no File row named {filename!r} on {message_id}")
                continue
            file_id, row = rows[filename]
            if "size" in want and row.get("size") != want["size"]:
                out.append(f"{filename}: size {row.get('size')}, expected {want['size']}")
            if "contentId" in want and row.get("contentId") != want["contentId"]:
                out.append(f"{filename}: contentId {row.get('contentId')!r}, expected {want['contentId']!r}")
            if "onDisk" in want:
                disk_id = file_id.lower()
                on_disk = (self.ms.config_dir / "files" / disk_id[:2] / disk_id[2:4] / disk_id
                           / row.get("localFilename", filename)).is_file()
                if on_disk != want["onDisk"]:
                    out.append(f"{filename}: on disk {on_disk}, expected {want['onDisk']}")
        return out

    def expect_attachment_results(self, arg: dict) -> list:
        """{label: {status, errorKind?, retryable?, contents?, partials?}}: the final result of an
        attachment request (`as: label` on client.attachment_fetch). `contents` is what the file
        at the reported path must hold; `partials: false` forbids an unfinished download beside it."""
        out = []
        for label, want in arg.items():
            result = self.ms.attachment_result(self.labels.get(label)) if label in self.labels else None
            if result is None:
                out.append(f"attachment {label}: no result arrived")
                continue
            if result.get("status") != want["status"]:
                out.append(f"attachment {label}: status {result.get('status')!r}, expected {want['status']!r} "
                           f"({result.get('message')})")
                continue
            for key in ("errorKind", "retryable"):
                if key in want and result.get(key) != want[key]:
                    out.append(f"attachment {label}: {key} {result.get(key)!r}, expected {want[key]!r}")
            path = result.get("path")
            if "contents" in want:
                if not path or not os.path.isfile(path):
                    out.append(f"attachment {label}: no file at reported path {path!r}")
                else:
                    with open(path, "rb") as f:
                        actual = f.read().decode("utf-8")
                    if actual != want["contents"]:
                        out.append(f"attachment {label}: file holds {actual!r}, expected {want['contents']!r}")
            if want.get("partials") is False and path:
                leftovers = [n for n in os.listdir(os.path.dirname(path)) if n.startswith(".partial-")]
                if leftovers:
                    out.append(f"attachment {label}: unfinished downloads left beside the file: {leftovers}")
        return out

    def expect_log_count(self, arg: dict) -> list:
        """{regex: n} or {regex: {min: a, max: b}}: how many log lines match, which bounds a
        loop the engine is meant to take a known number of times (e.g. a draining backlog)."""
        out = []
        for pattern, want in arg.items():
            n = len(self.ms.grep(pattern))
            lo, hi = (want, want) if isinstance(want, int) else (want.get("min", 0), want.get("max"))
            if n < lo or (hi is not None and n > hi):
                out.append(f"log matches /{pattern}/ {n}x, expected {want}")
        return out

    def expect_running(self, arg) -> list:
        return [] if self.ms.running else [f"mailsync is not running ({describe_exit(self.ms.exit_code)})"]

    def expect_exit(self, arg) -> list:
        code = self.ms.exit_code
        want = arg.get("code") if isinstance(arg, dict) else arg
        if code is None:
            return [f"expected mailsync to exit with {want}, but it is still running"]
        if want is not None and code != want:
            return [f"expected exit code {want}, got {describe_exit(code)}"]
        return []

    def expect_folder_status(self, arg: dict) -> list:
        status = self._named(self.ms.db_folders())
        out = []
        for path, wanted in arg.items():
            ls = status.get(path, {}).get("localStatus")
            if ls is None:
                out.append(f"folder {path} missing")
                continue
            for k, v in wanted.items():
                if isinstance(v, dict):
                    # {min: a, max: b}: a bound, for values the server picks (HIGHESTMODSEQ)
                    got = ls.get(k)
                    lo, hi = v.get("min"), v.get("max")
                    if not isinstance(got, (int, float)) or (lo is not None and got < lo) or (hi is not None and got > hi):
                        out.append(f"{path}.localStatus.{k} = {got!r}, expected {v!r}")
                elif ls.get(k) != v:
                    out.append(f"{path}.localStatus.{k} = {ls.get(k)!r}, expected {v!r}")
        return out

    def expect_folder_roles(self, arg: dict) -> list:
        """{mailbox: role}: the role of that Folder or Label; "" for none, null for no row."""
        roles = self._named(self.ms.db_roles())
        return [f"folder {path} has role {roles.get(path)!r}, expected {role!r}"
                for path, role in arg.items() if roles.get(path) != role]

    def expect_server_counts(self, arg: dict) -> list:
        truth = self.server.truth()
        return [f"server has {len(truth.get(mb, {}))} in {mb}, expected {n}" for mb, n in arg.items()
                if len(truth.get(mb, {})) != n]

    def expect_server_uids(self, arg: dict) -> list:
        truth = self.server.truth()
        return [f"server has UIDs {sorted(truth.get(mb, {}))} in {mb}, expected {sorted(uids)}" for mb, uids in arg.items()
                if sorted(truth.get(mb, {})) != sorted(uids)]

    def expect_server_has(self, arg: dict) -> list:
        """{mailbox: [Message-ID | {message_id, flags, labels}]}: each message is in that mailbox
        on the server, whatever the engine believes - what proves a task moved the message it was
        asked to. With `flags`, some copy there carries exactly those tracked flags, which is
        what tells a message's copies apart when they differ only in unread or starred. With
        `labels` (Gmail), some copy carries at least those X-GM-LABELS, which is how to tell a
        message is in a label hidden from IMAP."""
        truth = self.server.truth()
        problems = []
        for mb, wanted in arg.items():
            held = list(truth.get(mb, {}).values())
            for want in wanted:
                mid = normalize_message_id(want if isinstance(want, str) else want["message_id"])
                copies = [set(v["flags"]) & TRACKED_FLAGS for v in held if v["message_id"] == mid]
                if not copies:
                    problems.append(f"server has no {mid} in {mb}")
                elif isinstance(want, dict) and "flags" in want and set(want["flags"]) not in copies:
                    problems.append(f"server has {mid} in {mb} with flags {[sorted(c) for c in copies]}, "
                                    f"expected {sorted(want['flags'])}")
                elif isinstance(want, dict) and "labels" in want:
                    labelled = [set(v.get("labels", ())) for v in held if v["message_id"] == mid]
                    if not any(set(want["labels"]) <= l for l in labelled):
                        problems.append(f"server has {mid} in {mb} with labels {[sorted(l) for l in labelled]}, "
                                        f"expected {sorted(want['labels'])}")
        return problems

    def expect_bodies(self, arg: dict) -> list:
        """{mailbox: {Message-ID: {contains: [...], lacks: [...]}}}: every server copy of that
        message in that mailbox, and the body the engine stored for it, contain and lack those
        strings - what tells the sender's copy of a tracked message from the recipients' (fake
        servers only)."""
        store = getattr(self.server, "store", None)
        if store is None:
            return ["bodies needs a fake server"]
        out = []
        for mb, messages in arg.items():
            box = store.get(mb)
            for mid, want in messages.items():
                mid = normalize_message_id(mid)
                copies = [m for m in (box.messages if box else []) if normalize_message_id(m.message_id) == mid]
                if not copies:
                    out.append(f"server has no {mid} in {mb}")
                with self.ms.db() as c:
                    row = c.execute("SELECT b.value FROM Message m JOIN MessageBody b ON b.id = m.id "
                                    "WHERE m.headerMessageId = ?", (mid,)).fetchone()
                if row is None:
                    out.append(f"no stored body for {mid}")
                texts = [(f"{mb} UID {m.uid}", m.raw.decode("utf-8", "replace")) for m in copies]
                texts += [("stored body", row[0] or "")] if row else []
                for where, text in texts:
                    out += [f"{mid} {where} lacks {s!r}" for s in want.get("contains", []) if s not in text]
                    out += [f"{mid} {where} contains {s!r}" for s in want.get("lacks", []) if s in text]
        return out

    def expect_attachment_filenames(self, arg: dict) -> list:
        """Check attachment filenames by message subject."""
        out = []

        with self.ms.db() as c:
            messages = [
                json.loads(row[0])
                for row in c.execute("SELECT data FROM Message")
            ]

        for subject, expected in arg.items():
            matches = [
                m for m in messages
                if m.get("subject") == subject
            ]

            if len(matches) != 1:
                out.append(
                    f"{subject!r}: expected one message, "
                    f"found {len(matches)}"
                )
                continue

            files = matches[0].get("files") or []
            actual = [f["filename"] for f in files]

            if actual != expected:
                out.append(
                    f"{subject!r}: attachment filenames "
                    f"{actual!r}, expected {expected!r}"
                )

        return out

    def expect_files(self, arg: dict) -> list:
        """{mailbox: {uid: bool}}: whether every attachment file of that message is on disk, in
        the files/<id[0:2]>/<id[2:4]>/<id>/ directory MailUtils::pathForFile writes and the
        client's AttachmentStore reads."""
        out = []
        for mb, wanted in arg.items():
            uids = list(wanted)
            for uid, mid in zip(uids, self._resolve_messages({"mailbox": mb, "uids": uids})):
                with self.ms.db() as c:
                    files = json.loads(c.execute("SELECT data FROM Message WHERE id = ?", (mid,)).fetchone()["data"]).get("files") or []
                if not files:
                    out.append(f"{mb} UID {uid} has no attachment to check")
                for f in files:
                    fid = f["id"].lower()   # pathForFile lowercases the id
                    folder = self.ms.config_dir / "files" / fid[0:2] / fid[2:4] / fid
                    present = folder.is_dir() and any(folder.iterdir())
                    if present != bool(wanted[uid]):
                        out.append(f"{mb} UID {uid} {f['filename']}: {'present' if present else 'missing'}, "
                                   f"expected {'present' if wanted[uid] else 'missing'}")
        return out

    def expect_unfetched_bodies(self, arg: dict) -> list:
        """{max: n}: at most n messages hold the empty MessageBody row that reserves a body
        fetch (SyncWorker::syncMessageBodies). A row left behind is never fetched again
        unless the client asks for that body."""
        with self.ms.db() as c:
            found = c.execute("SELECT COUNT(*) FROM MessageBody WHERE value IS NULL").fetchone()[0]
        return [f"{found} unfetched bodies, expected at most {arg['max']}"] if found > arg["max"] else []

    def expect_local_search(self, arg: dict) -> list:
        """{FTS5 query: [thread subjects]}: the threads a local search finds, matched against
        ThreadSearch as the client's search-query-backend-local does."""
        out = []
        with self.ms.db() as c:
            for query, want in arg.items():
                found = sorted(r[0] for r in c.execute(
                    "SELECT Thread.subject FROM ThreadSearch JOIN Thread ON Thread.id = ThreadSearch.content_id "
                    "WHERE ThreadSearch MATCH ?", (query,)))
                if found != sorted(want):
                    out.append(f"local search {query!r} found {found}, expected {sorted(want)}")
        return out

    def expect_unchanged_since(self, arg) -> list:
        name = arg if isinstance(arg, str) else arg["snapshot"]
        with self.ms.db() as c:
            now = self._named(dbmod.placements(c))
        changes = placement_changes(self.snapshots[name], now)
        return [f"placements changed since snapshot {name}: " + "; ".join(changes[:6])] if changes else []

    def expect_smtp(self, arg: dict) -> list:
        """What the fake SMTP server received: count, recipients, headers, and `attachments`
        ({filename: decoded size}, every MIME part that names a file)."""
        smtp = getattr(self.server, "smtp", None)
        if smtp is None:
            return ["scenario expects SMTP but the server has no SMTP endpoint"]
        out = []
        msgs = list(smtp.messages)
        if "count" in arg and len(msgs) != arg["count"]:
            out.append(f"expected {arg['count']} messages over SMTP, got {len(msgs)}")
        for i, want in enumerate(arg.get("messages", [])):
            if i >= len(msgs):
                out.append(f"SMTP message {i} missing")
                continue
            m = msgs[i]
            if "recipients" in want and sorted(m.recipients) != sorted(want["recipients"]):
                out.append(f"SMTP message {i} recipients {m.recipients} != {want['recipients']}")
            for h, v in (want.get("headers") or {}).items():
                if m.header(h) != v:
                    out.append(f"SMTP message {i} header {h} = {m.header(h)!r}, expected {v!r}")
            if "attachments" in want:
                got = {}
                for part in email.message_from_bytes(m.raw).walk():
                    # Not get_filename(): it strips whitespace, which hides a trailing space the engine sent.
                    raw = part.get_param("filename", None, "content-disposition") or part.get_param("name")
                    if raw:
                        got[email.utils.collapse_rfc2231_value(raw)] = len(part.get_payload(decode=True) or b"")
                if got != want["attachments"]:
                    out.append(f"SMTP message {i} attachments {got} != {want['attachments']}")
        return out

    def expect_graph(self, arg: dict) -> list:
        """What the fake Graph server sent: `count`; per message `recipients` (To, Cc and the
        draft's bccRecipients), `headers` (null for one that must be absent), `body_contains` /
        `body_lacks` strings, `attachments` (file names, wherever they ended up) and `calendar`
        (`method`, the text/calendar part's method parameter, and `ics_has`, lines its decoded
        iCalendar holds); `drafts` unsent drafts left on the
        server; `upload_sessions` attachments that went through an upload session;
        `graph_mail_token_requests` / `graph_calendar_token_requests` refreshes that asked for
        Graph mail / calendar scopes; `distinct_tokens` two path regexes whose requests used
        different access tokens; `requests: {regex: n}` requests whose unescaped path matches;
        `max_request_bytes` the largest request body the engine sent."""
        graph = getattr(self.server, "graph", None)
        if graph is None:
            return ["scenario expects Graph but the server has no `graph: true`"]
        out = []
        sent = list(graph.sent)
        if "count" in arg and len(sent) != arg["count"]:
            out.append(f"expected {arg['count']} messages sent through Graph, got {len(sent)}")
        for i, want in enumerate(arg.get("messages", [])):
            if i >= len(sent):
                out.append(f"Graph message {i} missing")
                continue
            m = sent[i]
            if "recipients" in want and sorted(m.recipients()) != sorted(want["recipients"]):
                out.append(f"Graph message {i} recipients {m.recipients()} != {want['recipients']}")
            for h, v in (want.get("headers") or {}).items():
                if m.header(h) != v:
                    out.append(f"Graph message {i} header {h} = {m.header(h)!r}, expected {v!r}")
            sent_mime = m.mime.decode("utf-8", "replace")
            out += [f"Graph message {i} lacks {s!r}" for s in want.get("body_contains", []) if s not in sent_mime]
            out += [f"Graph message {i} contains {s!r}" for s in want.get("body_lacks", []) if s in sent_mime]
            if "attachments" in want and m.attachment_names() != sorted(want["attachments"]):
                out.append(f"Graph message {i} attachments {m.attachment_names()} != {sorted(want['attachments'])}")
            if "calendar" in want:
                parts = [p for p in m.parsed.walk() if p.get_content_type() == "text/calendar"]
                if len(parts) != 1:
                    out.append(f"Graph message {i} has {len(parts)} text/calendar parts, expected 1")
                else:
                    if parts[0].get_param("method") != want["calendar"]["method"]:
                        out.append(f"Graph message {i} calendar method {parts[0].get_param('method')!r}, "
                                   f"expected {want['calendar']['method']!r}")
                    lines = parts[0].get_payload(decode=True).decode("utf-8").split("\r\n")
                    out += [f"Graph message {i}: no ICS line {line!r} in {lines}" for line in want["calendar"].get("ics_has", [])
                            if line not in lines]
        if "drafts" in arg and len(graph.drafts()) != arg["drafts"]:
            out.append(f"expected {arg['drafts']} unsent Graph drafts, found {len(graph.drafts())}")
        if "upload_sessions" in arg and len(graph.uploads) != arg["upload_sessions"]:
            out.append(f"expected {arg['upload_sessions']} upload sessions, saw {len(graph.uploads)}")
        if "graph_mail_token_requests" in arg:
            got = sum(1 for scope in graph.token_scopes if "graph.microsoft.com/Mail." in scope)
            if got != arg["graph_mail_token_requests"]:
                out.append(f"expected {arg['graph_mail_token_requests']} Graph mail token requests, saw {got}")
        if "graph_contact_token_requests" in arg:
            got = sum(1 for scope in graph.token_scopes if "graph.microsoft.com/Contacts." in scope)
            if got != arg["graph_contact_token_requests"]:
                out.append(f"expected {arg['graph_contact_token_requests']} Graph contact token requests, saw {got}")
        if "contact_writes" in arg:
            # [[method, Graph id, [fields sent]], ...], in order: every contact POST, PATCH and DELETE
            got = [[w["method"], w["id"], w["fields"]] for w in graph.contacts.writes]
            want = [[w[0], w[1], sorted(w[2])] for w in arg["contact_writes"]]
            if got != want:
                out.append(f"Graph contact writes {got}, expected {want}")
        for graph_id, want in (arg.get("contacts_on_server") or {}).items():
            have = graph.contacts.contacts.get(graph_id)
            if want is None:
                if have is not None:
                    out.append(f"Graph contact {graph_id} is still on the server")
            elif have is None:
                out.append(f"Graph contact {graph_id} is not on the server")
            else:
                out += [f"Graph contact {graph_id}: {k} {have.get(k)!r}, expected {v!r}" for k, v in want.items() if have.get(k) != v]
        if "graph_calendar_token_requests" in arg:
            got = sum(1 for scope in graph.token_scopes if "graph.microsoft.com/Calendars." in scope)
            if got != arg["graph_calendar_token_requests"]:
                out.append(f"expected {arg['graph_calendar_token_requests']} Graph calendar token requests, saw {got}")
        if "created_subjects" in arg and graph.created_subjects != arg["created_subjects"]:
            out.append(f"expected events created with subjects {arg['created_subjects']}, saw {graph.created_subjects}")
        if "responses_sent" in arg and graph.responses_sent != arg["responses_sent"]:
            out.append(f"expected {arg['responses_sent']} responses sent to organizers, saw {graph.responses_sent}")
        if "event_writes" in arg:
            # [[method, route regex, [fields sent]], ...], in order: every event POST, PATCH and DELETE
            got = [[w["method"], w["route"], w["fields"]] for w in graph.event_writes]
            want = arg["event_writes"]
            if len(got) != len(want) or any(g[0] != w[0] or not re.search(w[1], g[1]) or g[2] != sorted(w[2])
                                            for g, w in zip(got, want)):
                out.append(f"Graph event writes {got}, expected {want}")
        for pattern, want in (arg.get("requests") or {}).items():
            got = sum(1 for r in graph.requests if re.search(pattern, unquote(r["path"])))
            if got != want:
                out.append(f"expected {want} Graph requests matching /{pattern}/, saw {got}")
        if "distinct_tokens" in arg:
            # [regex, regex]: the requests matching each path regex were made with different tokens
            def tokens(rx):
                return {r["headers"].get("authorization") for r in graph.requests
                        if r["method"] != "GET" and re.search(rx, r["path"])}
            first, second = (tokens(rx) for rx in arg["distinct_tokens"])
            if not first or not second or first & second:
                out.append(f"expected different tokens for {arg['distinct_tokens']}, saw {first} and {second}")
        if "max_request_bytes" in arg:
            largest = max((r["bytes"] for r in graph.requests), default=0)
            if largest > arg["max_request_bytes"]:
                out.append(f"largest Graph request was {largest} bytes, over {arg['max_request_bytes']}")
        return out

    def expect_test_auth(self, arg: dict) -> list:
        """Run `--mode test` (the client's account-add check) and compare its JSON: `error` (the
        error code, or null), `error_service`, and `log` / `log_absent` regexes on its log."""
        imap = getattr(self.server, "imap", None)
        accepted = len(imap.sessions) if imap else 0
        started = time.monotonic()
        r = self.ms.run_mode("test")
        took = time.monotonic() - started
        try:
            resp = json.loads(r.stdout.strip().splitlines()[-1])
        except (IndexError, json.JSONDecodeError):
            return [f"--mode test printed no JSON (exit {r.returncode}): {r.stdout[-300:]} {r.stderr[-300:]}"]
        accepted_note = f"; fake IMAP connections accepted meanwhile: {len(imap.sessions) - accepted}" if imap else ""
        self._note(f"--mode test said: error={resp.get('error')!r} service={resp.get('error_service')!r} "
                   f"after {took:.1f}s{accepted_note}")
        out = []
        if "error" in arg and resp.get("error") != arg["error"]:
            out.append(f"--mode test error {resp.get('error')!r}, expected {arg['error']!r}: {resp.get('log', '')[-300:]}")
        if "error_service" in arg and resp.get("error_service") != arg["error_service"]:
            out.append(f"--mode test error_service {resp.get('error_service')!r}, expected {arg['error_service']!r}")
        log = resp.get("log") or ""
        for pattern in arg.get("log", []):
            if not re.search(pattern, log):
                out.append(f"--mode test log has no match for {pattern!r}")
        for pattern in arg.get("log_absent", []):
            if re.search(pattern, log):
                out.append(f"--mode test log matches {pattern!r}")
        return out

    def expect_task_error(self, arg: dict) -> list:
        """{label: error key, or null for success, or {key, debuginfo: regex}}: how each
        labelled task finished."""
        out = []
        for label, want in arg.items():
            with self.ms.db() as c:
                row = c.execute("SELECT data FROM Task WHERE id = ?", (self.labels[label],)).fetchone()
            error = (json.loads(row[0]).get("error") or {}) if row else {}
            got = error.get("key") if error else None
            want_key = want.get("key") if isinstance(want, dict) else want
            if got != want_key:
                out.append(f"task {label} finished with error {got!r} ({error.get('debuginfo', '')}), expected {want_key!r}")
            elif isinstance(want, dict) and "debuginfo" in want and not re.search(want["debuginfo"], error.get("debuginfo", "")):
                out.append(f"task {label} error debuginfo {error.get('debuginfo', '')!r} does not match {want['debuginfo']!r}")
        return out

    def expect_rules_ready(self, arg: dict) -> list:
        """The one-shot `rulesReady` flag the client's mail rules run on. No message may carry
        it on more than one delta, counting every engine process the scenario ran, and every
        such delta must carry the body. `total: n` is how many messages carried it.
        `messages: {Message-ID or subject: n | {count, folders, fetched, metadata}}` pins one
        message: how many deltas carried it (0 or 1); mailboxes its `folders` snapshot must
        list on that delta; whether that delta is the one that fetched the body
        (fullSyncComplete) rather than one that read it back; and plugin ids whose metadata
        rode on it, which a later save of the same message can only have put there by being
        coalesced into the same delta."""
        with self.ms.db() as c:
            paths = {r[0]: r[1] for r in c.execute("SELECT id, path FROM Folder")}
        flagged, subjects = {}, {}
        for d in self.earlier_deltas + self.ms.deltas("Message"):
            if d.model_class != "Message" or d.type != "persist":
                continue
            for m in d.models:
                mid = normalize_message_id(m.get("hMsgId"))
                subjects[m.get("subject")] = mid
                if m.get("rulesReady"):
                    flagged.setdefault(mid, []).append(m)
        out = [f"{mid} carried rulesReady on {len(ms)} deltas" for mid, ms in flagged.items() if len(ms) > 1]
        out += [f"{mid}: rulesReady delta has no body" for mid, ms in flagged.items() if not ms[0].get("body")]
        if "total" in arg and len(flagged) != arg["total"]:
            out.append(f"expected {arg['total']} messages to carry rulesReady, saw {len(flagged)}: "
                       + ", ".join(f"{mid} ({ms[0].get('subject')})" for mid, ms in flagged.items()))
        for mid, want in (arg.get("messages") or {}).items():
            want = want if isinstance(want, dict) else {"count": want}
            key = normalize_message_id(mid) if "@" in mid else subjects.get(mid)
            if key is None:
                out.append(f"no message with subject {mid!r} was ever streamed")
                continue
            got = flagged.get(key, [])
            if "count" in want and len(got) != want["count"]:
                out.append(f"{mid}: expected rulesReady on {want['count']} deltas, saw {len(got)}")
            if not got:
                continue
            m = got[0]
            folders = sorted(self.server.scenario_name(paths.get(fid, fid)) for fid in (m.get("folders") or {}))
            missing = sorted(set(want.get("folders") or []) - set(folders))
            if missing:
                out.append(f"{mid}: rulesReady delta listed folders {folders}, missing {missing}")
            if "fetched" in want and bool(m.get("fullSyncComplete")) != bool(want["fetched"]):
                out.append(f"{mid}: rulesReady delta {'lacked' if want['fetched'] else 'carried'} fullSyncComplete")
            plugins = {e.get("pluginId") for e in m.get("metadata") or []}
            for plugin in want.get("metadata") or []:
                if plugin not in plugins:
                    out.append(f"{mid}: rulesReady delta has no {plugin} metadata (plugins: {sorted(plugins)})")
        if out:
            for d in self.earlier_deltas + self.ms.deltas("Message"):
                for m in d.models if d.model_class == "Message" else []:
                    if m.get("rulesReady") or "body" in m or m.get("metadata"):
                        self._note(f"Message delta at {d.t:.2f}s: {m.get('subject')!r} folders={sorted(m.get('folders') or {})} "
                                   f"rulesReady={bool(m.get('rulesReady'))} body={'body' in m} "
                                   f"fullSyncComplete={bool(m.get('fullSyncComplete'))} "
                                   f"metadata={[e.get('pluginId') for e in m.get('metadata') or []]} v={m.get('v')}")
        return out

    def expect_calendars_match_server(self, arg: dict) -> list:
        """Every VEVENT calendar on the DAV server has its Calendar row and every resource in it its
        Event rows, with the server's etag, and nothing else is stored. `missing: [hrefs]` names
        resources the engine rightly leaves out, such as those outside its sync window."""
        with self.ms.db() as c:
            return dbmod.compare_dav(self._dav("calendar").truth("calendar"), dbmod.dav_events(c), arg.get("missing") or [])

    def expect_contacts_match_server(self, arg: dict) -> list:
        """As calendars_match_server, for the cards of the address book the engine syncs."""
        with self.ms.db() as c:
            return dbmod.compare_dav(self._dav("address_book").truth("address_book"), dbmod.dav_contacts(c), arg.get("missing") or [])

    def expect_dav(self, arg: dict) -> list:
        """What the DAV server was asked and holds. `requests: {regex: n or {min, max}}` https
        requests by `METHOD [report] path`;
        `holds: {collection: {resource: {has: [lines], lacks: [text]} or null}}`;
        `server: calendar` checks the server holding the calendars, when it is a separate one."""
        dav = self._dav(arg.get("server", ""))
        out = []
        for pattern, want in (arg.get("requests") or {}).items():
            got = len([r for r in dav.requests if r.scheme == "https" and re.search(pattern, str(r))])
            low, high = (want.get("min", 0), want.get("max", got)) if isinstance(want, dict) else (want, want)
            if not low <= got <= high:
                out.append(f"{got} DAV requests match /{pattern}/, expected {want}")
        for slug, resources in (arg.get("holds") or {}).items():
            held = dav.store.collections[slug].resources
            for name, want in resources.items():
                if (name in held) != (want is not None):
                    out.append(f"{slug}/{name} is {'' if name in held else 'not '}on the server; it holds {sorted(held)}")
                    continue
                data = held[name].data if want is not None else ""
                out += [f"{slug}/{name}: no line {line!r} in {data!r}" for line in (want or {}).get("has", [])
                        if line not in data.splitlines()]
                out += [f"{slug}/{name} holds {text!r}: {data!r}" for text in (want or {}).get("lacks", []) if text in data]
        return out

    def expect_calendars(self, arg: dict) -> list:
        """Calendar rows, by name, and no others: `{name: {key: value}}` checks keys of the
        row's JSON (`path`, `color`, `read_only`, `owner`)."""
        with self.ms.db() as c:
            rows = [json.loads(r[0]) for r in c.execute("SELECT data FROM Calendar").fetchall()]
        by_name = {row.get("name"): row for row in rows}
        out = []
        names = sorted(row.get("name") for row in rows)
        if names != sorted(arg):
            out.append(f"calendars {names}, expected {sorted(arg)}")
        for name, want in arg.items():
            row = by_name.get(name)
            for key, value in ((want or {}).items() if row else []):
                if row.get(key) != value:
                    out.append(f"calendar {name!r}: {key} {row.get(key)!r}, expected {value!r}")
        return out

    def expect_events(self, arg: dict) -> list:
        """Event rows, and no others: `{"<icsuid>|<recurrenceId>": {key: value, ics_has: [lines], ics_lacks: [text]}}`
        checks keys of the row's JSON (`href`, `etag`, `status`), lines its ICS must hold and text it must not."""
        with self.ms.db() as c:
            rows = [json.loads(r[0]) for r in c.execute("SELECT data FROM Event").fetchall()]
        keys = sorted(f"{row.get('icsuid')}|{row.get('rid', '')}" for row in rows)
        out = []
        if keys != sorted(arg):
            out.append(f"events {keys}, expected {sorted(arg)}")
        by_key = {f"{row.get('icsuid')}|{row.get('rid', '')}": row for row in rows}
        for key, want in arg.items():
            row = by_key.get(key)
            if row is None:
                continue
            want = dict(want or {})
            lines = (row.get("ics") or "").splitlines()   # XML parsing turns CalDAV's CRLF into LF
            for line in want.pop("ics_has", []):
                if line not in lines:
                    out.append(f"event {key}: no ICS line {line!r} in {lines}")
            for text in want.pop("ics_lacks", []):
                if text in (row.get("ics") or ""):
                    out.append(f"event {key}: ICS holds {text!r}: {lines}")
            for k, v in want.items():
                if row.get(k) != v:
                    out.append(f"event {key}: {k} {row.get(k)!r}, expected {v!r}")
        return out

    def expect_event_count(self, arg) -> list:
        """How many Event rows the engine holds."""
        with self.ms.db() as c:
            got = c.execute("SELECT count(*) FROM Event").fetchone()[0]
        return [] if got == arg else [f"expected {arg} Event rows, found {got}"]

    def expect_contacts(self, arg: dict) -> list:
        """Contact rows. `mail: {email: name}` checks found-in-mail contacts by email (`null`:
        there must be none); `carddav: {id: {email, name}}` checks address-book contacts by id;
        `graph: {Graph id: {email, name, hidden, info: {field: value}}}` Graph contacts by their
        Graph id, `graph_count` how many there are, and `books: {source: n}` the ContactBooks.
        A dict value may also check `refs` (the autocomplete score) and `hidden`. Each contact
        found must have the ContactSearch row the engine indexes for it (email with `@` as a
        space, then name), which is what composer autocomplete matches."""
        out = []

        def check(label, row, want):
            if want is None:
                if row:
                    out.append(f"contact {label}: expected none, found one named {row['name']!r}")
                return
            if not row:
                out.append(f"contact {label}: missing")
                return
            for key, value in (want if isinstance(want, dict) else {"name": want}).items():
                if row[key] != value:
                    out.append(f"contact {label}: {key} {row[key]!r}, expected {value!r}")
            indexed = row["email"].replace("@", " ", 1) + " " + row["name"]
            if row["search"] != indexed:
                out.append(f"contact {label}: ContactSearch holds {row['search']!r}, expected {indexed!r}")

        with self.ms.db() as c:
            for email, want in (arg.get("mail") or {}).items():
                check(email, dbmod.contact(c, "mail", email=email), want)
            for cid, want in (arg.get("carddav") or {}).items():
                check(cid, dbmod.contact(c, "carddav", id=cid), want)
            for graph_id, want in (arg.get("graph") or {}).items():
                row = dbmod.graph_contact(c, graph_id)
                want = dict(want) if isinstance(want, dict) else want
                info_want = want.pop("info", {}) if isinstance(want, dict) else {}
                check(graph_id, row, want)
                for key, value in info_want.items():
                    if row and row["json"]["info"].get(key) != value:
                        out.append(f"contact {graph_id}: info.{key} {row['json']['info'].get(key)!r}, expected {value!r}")
            if "graph_count" in arg:
                got = c.execute("SELECT COUNT(*) FROM Contact WHERE source = 'graph'").fetchone()[0]
                if got != arg["graph_count"]:
                    names = [r[0] for r in c.execute("SELECT json_extract(data, '$.name') FROM Contact WHERE source = 'graph'")]
                    out.append(f"expected {arg['graph_count']} Graph contacts, found {got}: {names}")
            for source, want in (arg.get("books") or {}).items():
                got = c.execute("SELECT COUNT(*) FROM ContactBook WHERE json_extract(data, '$.source') = ?", (source,)).fetchone()[0]
                if got != want:
                    out.append(f"expected {want} {source} ContactBooks, found {got}")
        return out

    def expect_connection_error(self, arg: dict) -> list:
        """The ProcessState deltas from beginConnectionError / endConnectionError, which drive
        the client's offline banner. `reported: true` needs a connectionError: true among
        them, `cleared: true` needs the last one to be false."""
        states = [m.get("connectionError") for d in self.ms.deltas("ProcessState") for m in d.models]
        out = []
        if "reported" in arg and (True in states) != bool(arg["reported"]):
            out.append(f"expected connectionError {'to be' if arg['reported'] else 'never to be'} reported, "
                       f"ProcessState deltas were {states}")
        if arg.get("cleared") and (not states or states[-1] is not False):
            out.append(f"expected the connection error to be cleared, ProcessState deltas were {states}")
        return out

    def expect_search(self, arg: dict) -> list:
        """{label: {message_ids: [Message-ID headers], error, folder_errors}}: the final
        ProcessSearchResult for the search labelled `label` holds exactly those messages' threads."""
        out = []
        for label, want in arg.items():
            got = self._search_result(self.labels[label])
            if got is None:
                out.append(f"search {label}: no final ProcessSearchResult")
                continue
            if got.get("error") != want.get("error"):
                out.append(f"search {label}: error {got.get('error')!r}, expected {want.get('error')!r}")
            if "message_ids" in want:
                # The engine answers with threads; every scenario message is its own thread,
                # so the expected threads are those of the named messages.
                wanted = [h.strip("<>") for h in want["message_ids"]]
                with self.ms.db() as c:
                    rows = c.execute("SELECT headerMessageId, threadId FROM Message").fetchall()
                thread_of = {(r["headerMessageId"] or "").strip("<>"): r["threadId"] for r in rows}
                missing = [h for h in wanted if h not in thread_of]
                if missing:
                    out.append(f"search {label}: messages {missing} are not in the engine's database")
                expected = sorted({thread_of[h] for h in wanted if h in thread_of})
                got_threads = got.get("threadIds", [])
                if len(set(got_threads)) != len(got_threads):
                    out.append(f"search {label}: threadIds repeat: {got_threads}")
                if sorted(set(got_threads)) != expected:
                    names = {v: k for k, v in thread_of.items()}
                    out.append(f"search {label}: matched {sorted(names.get(t, t) for t in got_threads)}, expected {sorted(wanted)}")
            if "folder_errors" in want and len(got.get("errors", [])) != want["folder_errors"]:
                out.append(f"search {label}: folder errors {got.get('errors')}, expected {want['folder_errors']}")
            # The candidate fetch's final counts: matched messages kept after the cap, those
            # whose body is stored, and those skipped (over the size limit, or gone).
            for key in ("candidates", "fetched", "skipped", "phase"):
                if key in want and got.get(key) != want[key]:
                    out.append(f"search {label}: {key} {got.get(key)!r}, expected {want[key]!r}")
            # Progress results in the fetching phase: one when the search phase ends, then one
            # per batch. Results of one search share an id, so those queued before the stream
            # flushes merge into the latest (DeltaStreamItem::upsertModelJSON): a minimum.
            if "fetch_events" in want:
                events = [m for d in self.ms.deltas("ProcessSearchResult") for m in d.models
                          if m.get("id") == self.labels[label] and m.get("phase") == "fetching" and not m.get("done")]
                if len(events) < want["fetch_events"]["min"]:
                    out.append(f"search {label}: {len(events)} fetching results, expected at least {want['fetch_events']['min']}")
                if any(e.get("fetched", 0) > got.get("fetched", 0) for e in events):
                    out.append(f"search {label}: a progress result counted more fetched than the final one")
        return out

    def expect_no_search_without_id(self, arg) -> list:
        """A request without a searchId is never answered: no ProcessSearchResult has an empty id."""
        stray = [m for d in self.ms.deltas("ProcessSearchResult") for m in d.models if not m.get("id")]
        return [f"cancel produced results {stray}"] if stray else []

    def expect_search_superseded(self, labels) -> list:
        """[label, ...]: those searches were superseded or cancelled, so their one final
        ProcessSearchResult reports `error: "superseded"`."""
        out = []
        for label in labels:
            got = self._search_result(self.labels[label])
            if got is None or got.get("error") != "superseded":
                out.append(f"search {label}: final result {got}, expected error 'superseded'")
        return out

    def expect_search_done_once(self, arg) -> list:
        """Every search the scenario sent shows `done` exactly once in the streamed output.
        This checks the stream, not how often the engine emitted: results of one search queued
        before the stream flushes merge into one (DeltaStreamItem::upsertModelJSON), so two
        terminal results close together would show as one. It catches a search that never
        reports done, or one that reports it in two flushes."""
        out = []
        for label, search_id in self.labels.items():
            if not isinstance(search_id, str) or not search_id.startswith("search-"):
                continue
            n = sum(1 for d in self.ms.deltas("ProcessSearchResult") for m in d.models
                    if m.get("id") == search_id and m.get("done"))
            if n != 1:
                out.append(f"search {label}: reported done {n} times")
        return out

    def expect_deltas(self, arg: dict) -> list:
        out = []
        for cls, wants in arg.items():
            for typ, n in wants.items():
                got = sum(len(d.models) for d in self.ms.deltas(cls) if d.type == typ)
                if got != n:
                    out.append(f"expected {n} {cls} {typ} deltas, saw {got}")
        return out


def discover(scenarios_dir: Path) -> list:
    return sorted(scenarios_dir.glob("*.yaml"))


def available_server_kinds() -> set:
    kinds = {"fake"}
    env = os.environ.get("HARNESS_SERVERS")
    if env:
        return set(env.split(","))
    try:
        from .servers.dovecot import docker_available
        if docker_available():
            kinds.update({"dovecot", "cyrus"})
    except Exception:
        pass
    return kinds
