"""The in-process fake server behind the Server interface."""
import re
import sys
import threading
from datetime import date, timedelta
from pathlib import Path
from typing import Optional

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))
from fakeimap import FakeImapServer, Store  # noqa: E402
from fakeimap.smtp import FakeSmtpServer  # noqa: E402
from fakeimap.graph import FakeGraphServer  # noqa: E402
from fakedav import FakeDavServer  # noqa: E402
from ..tls import local_tls, untrusted_server_context
from .base import Server


def _generated_events(count: int) -> list:
    """`count` one-off daily events from 2026-10-16, for scenarios about how many are read at once."""
    events = []
    for i in range(1, count + 1):
        day = (date(2026, 10, 15) + timedelta(days=i)).isoformat()
        events.append({"id": f"AAMkEvGen{i:02d}=", "changeKey": f"ck-gen-{i}", "iCalUId": f"uid-gen-{i:02d}",
                       "type": "singleInstance", "subject": f"Generated {i}", "isAllDay": False,
                       "start": {"dateTime": f"{day}T09:00:00.0000000", "timeZone": "Pacific Standard Time"},
                       "end": {"dateTime": f"{day}T09:30:00.0000000", "timeZone": "Pacific Standard Time"},
                       "originalStartTimeZone": "Pacific Standard Time",
                       "lastModifiedDateTime": "2026-10-01T12:00:00Z"})
    return events


class FakeServer(Server):
    kind = "fake"

    def __init__(self, personality: str = "dovecot", log_path: Optional[str] = None, smtp: bool = False,
                 email: str = "test@example.test", reject_non_fqdn_helo: bool = False,
                 smtp_sent_copy: Optional[str] = None, smtp_sent_copy_delay: float = 0,
                 smtp_rewrite_message_id: bool = False,
                 smtp_auth_response: Optional[str] = None, graph: bool = False, graph_send: bool = True,
                 graph_consented: bool = True, graph_consent_refusals: int = 0,
                 graph_aliases: Optional[list] = None, graph_drop_token: bool = False, graph_sent_copy: Optional[str] = "Sent Items",
                 graph_sent_copy_delay: float = 0, graph_failures: Optional[list] = None,
                 graph_honors_delete_after_submit: bool = True, graph_token_lifetime: int = 3599,
                 graph_drop_token_after: Optional[int] = None,
                 graph_calendars: Optional[list] = None, graph_calendars_consented: bool = True,
                 graph_calendars_page_size: int = 0, graph_calendars_delay: float = 0,
                 graph_shared_mailbox_owner: Optional[str] = None,
                 graph_events: Optional[dict] = None, graph_events_page_size: int = 0,
                 graph_generated_events: int = 0, graph_provider: str = "office365",
                 graph_contact_folders: Optional[list] = None, graph_contacts: Optional[list] = None,
                 graph_contacts_consented: bool = True, graph_contacts_page_size: int = 0,
                 dav: Optional[str] = None, dav_url: Optional[str] = None,
                 separate_dav: Optional[dict] = None, dav_calendar: Optional[bool] = None, **kw):
        self.personality_name = personality
        self.imap = FakeImapServer(personality, log_path=log_path, credentials=(self.username, self.password), **kw)
        self.gmail = self.imap.personality.gmail
        self.store: Store = self.imap.store
        self.email = email
        # Mail the user sends to themself is delivered back into INBOX, as a real MTA would.
        # `smtp_sent_copy` names a mailbox every submitted message is filed into as well
        # (Gmail's submission service saves sent mail under \Sent by itself);
        # `smtp_rewrite_message_id` replaces the Message-ID of what the server files and
        # delivers, as Outlook.com does.
        self.smtp = FakeSmtpServer(credentials=(self.username, self.password), reject_non_fqdn_helo=reject_non_fqdn_helo,
                                   deliver_to=(self.store, "INBOX", email),
                                   sent_copy=(self.store, smtp_sent_copy) if smtp_sent_copy else None,
                                   sent_copy_delay=smtp_sent_copy_delay,
                                   rewrite_message_id=smtp_rewrite_message_id,
                                   auth_response=smtp_auth_response) if smtp else None
        # `graph: true` makes the account a Microsoft OAuth account: IMAP and SMTP take the
        # fake's mail-scoped access tokens, and with `graph_send` (the default) mail goes out
        # through the fake Graph API, which files its Sent Items copy in `graph_sent_copy` unless
        # the draft is marked delete-after-submit and `graph_honors_delete_after_submit` (default).
        # `graph_shared_mailbox_owner` makes it a shared mailbox signed in as that address, and
        # `graph_provider: outlook` an Outlook.com account rather than Office 365.
        self.graph_send = graph and graph_send
        self.graph_shared_mailbox_owner = graph_shared_mailbox_owner
        self.graph_provider = graph_provider
        self.graph = FakeGraphServer(graph_consented=graph_consented, consent_refusals=graph_consent_refusals,
                                     mailbox=email, aliases=graph_aliases or [], drop_graph_token=graph_drop_token,
                                     sent_copy=(self.store, graph_sent_copy) if graph_sent_copy else None,
                                     sent_copy_delay=graph_sent_copy_delay, failures=graph_failures,
                                     honors_delete_after_submit=graph_honors_delete_after_submit,
                                     token_lifetime=graph_token_lifetime, drop_graph_token_after=graph_drop_token_after,
                                     deliver_to=(self.store, "INBOX", email), calendars=graph_calendars,
                                     calendars_consented=graph_calendars_consented,
                                     calendars_page_size=graph_calendars_page_size,
                                     calendars_delay=graph_calendars_delay, events=graph_events,
                                     events_page_size=graph_events_page_size,
                                     contact_folders=graph_contact_folders, contacts=graph_contacts,
                                     contacts_consented=graph_contacts_consented,
                                     contacts_page_size=graph_contacts_page_size) if graph else None
        if self.graph and graph_generated_events:
            calendar_id = graph_calendars[0]["id"]
            self.graph.events.setdefault(calendar_id, []).extend(_generated_events(graph_generated_events))
        if self.graph:
            self.imap.oauth_tokens = self.graph.mail_tokens
            if self.smtp:
                self.smtp.oauth_tokens = self.graph.mail_tokens

        # `dav: <personality>` gives the account a CalDAV and CardDAV host, holding the scenario's
        # `calendars` and `address_books`.
        if dav and graph:
            raise ValueError("`dav` and `graph` each stand in for the identity server; use one")
        self.dav = FakeDavServer(dav, self.username, self.password, local_tls().server_context) if dav else None
        # The account's own `dav_url` setting; {host} is the DAV server, {port} its port alone.
        self.dav_url = dav_url
        # The account's `dav_calendar`: false is the client's unticked Calendar box.
        self.dav_calendar = dav_calendar
        # `separate_dav: {personality, username, password}` is a DAV server of its own, apart
        # from the mail host, that accepts only that login: the account gets its address as
        # `dav_url` and the login as `dav_username` and `dav_password`. A missing username
        # is the mail username, which the account then leaves out. It holds the scenario's
        # `calendars` and `address_books`; `calendar: false` or `contacts: false`, the client's
        # unticked boxes, leaves those on `dav` and sets `dav_calendar` or `dav_contacts`.
        self.separate_dav = None
        self.separate_dav_path = ""
        self.separate_dav_login = None
        self.separate_dav_kinds = set()
        if separate_dav:
            if not dav:
                raise ValueError("`separate_dav` needs `dav`, which stands in for the identity server")
            login = (separate_dav.get("username"), separate_dav["password"])
            # `self_signed: true` serves a certificate the engine doesn't trust.
            context = untrusted_server_context() if separate_dav.get("self_signed") else local_tls().server_context
            self.separate_dav = FakeDavServer(separate_dav.get("personality", "radicale"), login[0] or self.username,
                                              login[1], context)
            # `path: /dav/` is entered after its host.
            self.separate_dav_path = separate_dav.get("path", "")
            # `entered_password:` is what the account holds instead, a mistyped one.
            self.separate_dav_login = (login[0], separate_dav.get("entered_password", login[1]))
            self.separate_dav_kinds = {kind for kind, key in (("calendar", "calendar"), ("address_book", "contacts"))
                                       if separate_dav.get(key, True)}

    def start(self):
        self.imap.start()
        self.port = self.imap.port
        if self.smtp:
            self.smtp.start()
        if self.graph:
            self.graph.start()
        if self.dav:
            self.dav.start()
        if self.separate_dav:
            self.separate_dav.start()
        return self

    def stop(self):
        self.imap.stop()
        if self.smtp:
            self.smtp.stop()
        if self.graph:
            self.graph.stop()
        if self.dav:
            self.dav.stop()
        if self.separate_dav:
            self.separate_dav.stop()

    def account_kwargs(self) -> dict:
        kw = super().account_kwargs()
        kw["email"] = self.email
        if self.smtp:
            kw["smtp_host"], kw["smtp_port"] = "127.0.0.1", self.smtp.port
        if self.graph:
            kw["provider"] = self.graph_provider
            # Microsoft onboarding uses the address as both usernames; XOAUTH2 checks only the token.
            kw["username"] = self.email
            kw["extra_settings"] = {
                "refresh_client_id": "harness-client-id",
                "refresh_token": self.graph.refresh_token,
                "graph_send": self.graph_send,
            }
            if self.graph_shared_mailbox_owner:
                kw["extra_settings"]["smtp_username"] = self.graph_shared_mailbox_owner
        if self.dav_url:
            kw["extra_settings"] = {"dav_url": self.dav_url.format(host=self.dav.host, port=self.dav.port)}
        if self.separate_dav:
            username, password = self.separate_dav_login
            kw["extra_settings"] = {
                **kw.get("extra_settings", {}),
                "dav_url": self.separate_dav.host + self.separate_dav_path,
                "dav_password": password,
                **({"dav_username": username} if username else {}),
                **({} if "calendar" in self.separate_dav_kinds else {"dav_calendar": False}),
                **({} if "address_book" in self.separate_dav_kinds else {"dav_contacts": False}),
            }
        if self.dav_calendar is not None:
            kw["extra_settings"] = {**kw.get("extra_settings", {}), "dav_calendar": self.dav_calendar}
        return kw

    def engine_env(self) -> dict:
        if self.dav:
            return {"IDENTITY_SERVER": self.dav.identity_url, **local_tls().engine_env}
        if not self.graph:
            return {}
        return {"MS_GRAPH_URL": self.graph.url, "MS_OAUTH_TOKEN_URL": self.graph.token_url,
                "IDENTITY_SERVER": self.graph.identity_url}

    def sent_messages(self) -> list:
        return list(self.smtp.messages) if self.smtp else []

    def create_mailbox(self, name, special_use=None):
        self.store.create(name, [special_use] if special_use else [])

    def delete_mailbox(self, name):
        self.store.delete(name)

    def append(self, mailbox, raw, flags=("\\Seen",)):
        return self.store.append(mailbox, raw, flags).uid

    def _as_client(self, mailbox):
        # The Dovecot adapter performs mutations through a client session that SELECTs the
        # mailbox, which claims its \Recent messages; mirror that so both behave alike.
        self.store.get(mailbox).recent.clear()

    def expunge(self, mailbox, uids):
        self._as_client(mailbox)
        self.store.expunge(mailbox, list(uids))

    def set_flags(self, mailbox, uids, add=(), remove=(), per_message=False):
        self._as_client(mailbox)
        if add:
            self.store.store_flags(mailbox, list(uids), "add", list(add), per_message=per_message)
        if remove:
            self.store.store_flags(mailbox, list(uids), "remove", list(remove), per_message=per_message)

    def set_labels(self, mailbox, uids, add=(), remove=()):
        self._as_client(mailbox)
        if add:
            self.store.set_labels(mailbox, list(uids), "add", list(add))
        if remove:
            self.store.set_labels(mailbox, list(uids), "remove", list(remove))

    def move(self, mailbox, uids, dest):
        self._as_client(mailbox)
        self.store.move(mailbox, list(uids), dest)

    def copy(self, mailbox, uids, dest):
        self._as_client(mailbox)
        self.store.copy(mailbox, list(uids), dest)

    def set_uidvalidity(self, mailbox, value):
        self.store.set_uidvalidity(mailbox, value)

    def set_uidnext(self, mailbox, value):
        self.store.set_uidnext(mailbox, value)

    def duplicate(self, mailbox, uids, dest):
        self.store.duplicate(mailbox, list(uids), dest)

    def drop_connections(self):
        for s in list(self.imap.sessions):
            self.drop_session(s)

    def drop_session(self, s):
        if not s.closed:
            try:
                s.connection.shutdown(2)
                s.connection.close()
            except OSError:
                pass

    def truth(self):
        # The store is the truth; reading it back over IMAP is what the conformance suite
        # does to prove the two agree.
        t = self.store.truth()
        from .base import normalize_message_id
        return {mb: {uid: {**v, "message_id": normalize_message_id(v["message_id"])} for uid, v in uids.items()}
                for mb, uids in t.items()}

    # fake-only scripting
    def clear_hooks(self):
        self.imap.clear_hooks()

    def at(self, hook: str, fn, once: bool = True, session: Optional[str] = None,
           command: Optional[str] = None, mailbox: Optional[str] = None, nth: int = 1):
        """Run fn(session) at a protocol moment: idle_start, idle_tick, before_fetch_body,
        before_command, after_command. Filters narrow which occasion counts: `session` is
        "foreground" (a connection that has idled - the engine's IDLE worker) or "background"
        (one that never has), `command` a regex on the command line (e.g. "UID FETCH 1:\\*")
        for before/after_command, `mailbox` the session's selected mailbox, and `nth` skips the
        first nth-1 occasions that pass the other filters (e.g. the third LOGIN)."""
        rx = re.compile(command) if command else None
        # A once-hook is removed only after fn returns, and fn may hold its session (`delay`),
        # so another session's matching occasion must not run it again meanwhile.
        claim = threading.Lock()
        seen = [0]

        def wrapped(sess, a, b):
            if session == "foreground" and not sess.has_idled:
                return False
            if session == "background" and sess.has_idled:
                return False
            if mailbox is not None and sess.selected != mailbox:
                return False
            if rx is not None:
                line = a if isinstance(a, str) else ""
                if isinstance(b, bytes):
                    line += " " + b.decode("utf-8", "replace").strip()
                if not rx.search(line):
                    return False
            seen[0] += 1
            if seen[0] < nth:
                return False
            if once and not claim.acquire(blocking=False):
                return False
            fn(sess)
            return True
        self.imap.add_hook(hook, wrapped, once=once)
