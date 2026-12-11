#!/usr/bin/env python3
#
# OpenMCS Licence Information : AGPL-3.0-or-later
#

"""End-to-end scenarios between Android clients (docs/android/PLAN.md, "Scenarios").

    tests/scenarios.py a1 [S1 S2 ...]

Every client is the Android app on a redroid container of an androidlab.py lab. The
scenarios drive them through the debug control endpoint and check what each reports.
Speech is checked end to end: the talker's AMR-WB payload hashes must arrive, in order
and unchanged, at every listener.
"""
from __future__ import annotations

import json
import re
import subprocess
from collections import Counter
import sys
import threading
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "lab"))
from androidlab import ADB, FILES, PACKAGE, Device, meta  # noqa: E402
import mcdata_extras  # noqa: E402  (S80 onwards)

A, B, C = "client-a", "client-b", "client-c"
FGS_PHONE_CALL, FGS_MICROPHONE, FGS_SPECIAL_USE = 0x4, 0x80, 0x40000000  # ServiceInfo.FOREGROUND_SERVICE_TYPE_*
MCPTT = {A: "sip:alice.mcptt@mcx.test", B: "sip:bob.mcptt@mcx.test", C: "sip:client-c.mcptt@mcx.test"}
MCDATA = {A: "sip:alice.mcdata@mcx.test", B: "sip:bob.mcdata@mcx.test", C: "sip:client-c.mcdata@mcx.test"}
GROUP = "sip:operations@mcx.test"
# The preconfigured group whose GMK keys an end-to-end protected ad hoc call on a protected lab (openmcs-server
# tools/prepare-prearranged-test.py add_adhoc_security; TS 24.379 clause 17.4.2.2 step 11).
ADHOC_SECURITY = "sip:adhoc-security@mcx.test"
SPEECH = {A: f"{FILES}/speech/alpha.wav", B: f"{FILES}/speech/bravo.wav", C: f"{FILES}/speech/charlie.wav"}


class Failed(Exception):
    pass


class Lab:
    def __init__(self, name: str) -> None:
        self.name = name
        m = meta(name)
        clients = list(m["clients"])
        # Phone mode: each installed phone plays its client's part.
        clients += [role for role, phone in (m.get("phones") or {}).items() if phone.get("serial")]
        self.devices = {c: Device(name, c) for c in sorted(clients)}
        self.meta = m
        self.protected = bool(m.get("protected"))
        self.results: list[dict] = []
        self.scenario = ""
        self.skipped: list[str] = []
        self.skipped_parts: list[str] = []  # parts of a scenario skipped for a missing client, the rest still run

    def cmd(self, client: str, *args: str, ok: bool = True, timeout: float = 60):
        r = self.devices[client].control(*args, timeout=timeout)
        if not ok:
            return r  # the whole reply: {"ok": …, "result"|"error": …}
        if not r.get("ok"):
            raise Failed(f"{client} {' '.join(args)}: {r.get('error')}")
        return r.get("result")

    def status(self, client: str) -> dict:
        return self.cmd(client, "status")

    def wait(self, what: str, predicate, timeout: float = 15.0):
        deadline = time.monotonic() + timeout
        last = None
        while time.monotonic() < deadline:
            last = predicate()
            if last:
                return last
            time.sleep(0.3)
        raise Failed(f"timed out waiting for {what}")

    def check(self, name: str, condition: bool, **detail) -> bool:
        self.results.append({"scenario": self.scenario, "check": name, "ok": bool(condition), **detail})
        print(f"  [{'PASS' if condition else 'FAIL'}] {name}" + (f"  {json.dumps(detail)}" if detail and not condition else ""))
        return bool(condition)

    def call(self, client: str) -> dict | None:
        calls = self.status(client)["calls"]
        return calls[0] if calls else None

    def last_released(self, client: str) -> dict | None:
        history = self.status(client)["history"]
        return history[-1] if history else None

    def established(self, client: str) -> dict:
        return self.wait(f"{client} established", lambda: (c := self.call(client)) and c.get("state") == "established" and c)

    def idle_everywhere(self, clients) -> None:
        for c in clients:
            self.wait(f"{c} has no call", lambda c=c: self.call(c) is None, timeout=10)

    def group_call_over(self) -> None:
        """The two phones a scenario checks have left the group call. The others may still be answering the MCPTT
        server's BYE: a new call for the group then gets a new session (TS 24.379 §10.1.1.4.2 steps 9 and 14; fixed on
        openmcs-server branch android-server-faults, where it joined the session being released, see TEST_REPORT.md
        "S16"), so they need not be waited for."""
        self.idle_everywhere([A, B])

    # Speech: talk and verify every listener got the talker's payloads unchanged.
    def talk_and_verify(self, talker: str, listeners: list[str], seconds: float = 3.0) -> None:
        before = {l: len(self.call(l)["bursts"]) for l in listeners}
        result = self.cmd(talker, "ptt", SPEECH[talker], str(seconds), timeout=seconds + 20)
        if not self.check(f"{talker} granted the floor", result.get("granted"), result=result):
            return
        sent = [b for b in self.call(talker)["bursts"] if b["direction"] == "sent"][-1]
        self.check(f"{talker} sent speech", sent["frames"] >= int(seconds * 50) - 10, frames=sent["frames"])
        for l in listeners:
            def received(l=l):
                c = self.call(l)
                bursts = [b for b in c["bursts"][before[l]:] if b["direction"] == "received" and b["ssrc"] == sent["ssrc"]]
                return bursts[-1] if bursts and bursts[-1]["frames"] >= sent["frames"] else None
            try:
                got = self.wait(f"{l} receives the burst", received, timeout=5)
            except Failed:
                got = next((b for b in self.call(l)["bursts"] if b["ssrc"] == sent["ssrc"]), None)
            same = got is not None and got["hashes"] == sent["hashes"]
            missing = [i for i, h in enumerate(sent["hashes"]) if got is None or h not in set(got["hashes"])]
            self.check(f"{l} received {talker}'s speech unchanged", same, sent=sent["frames"],
                       received=got and got["frames"], common=got and len(set(got["hashes"]) & set(sent["hashes"])),
                       missing=missing[:10])
        for c in [talker, *listeners]:
            self.wait(f"{c} floor idle", lambda c=c: (x := self.call(c)) and x.get("floor") == "NO_PERMISSION", timeout=5)

    def hangup(self, client: str) -> None:
        self.cmd(client, "hangup")

    # Scenarios.

    def s1_startup(self) -> None:
        for c in self.devices:
            s = self.wait(f"{c} ready", lambda c=c: (s := self.status(c))["phase"] == "ready" and s, timeout=60)
            self.check(f"{c} registered", s["registered"])
            for service in ("mcptt", "mcdata"):
                self.check(f"{c} {service} authorised", s[service]["authorised"])
                self.check(f"{c} {service} affiliated to {GROUP}", s[service]["affiliations"].get(GROUP) == "affiliated")

    def s2_private_automatic(self) -> None:
        call = self.cmd(A, "private", MCPTT[B], "auto")
        self.check("alice's private call is established", call["state"] == "established")
        bob = self.established(B)
        self.check("bob sees alice as the caller", bob["peer"] == MCPTT[A], peer=bob["peer"])
        self.check("bob's call is private", bob["type"] == "private")
        self.talk_and_verify(A, [B])
        self.talk_and_verify(B, [A])
        self.hangup(A)
        self.idle_everywhere([A, B])
        self.check("bob's call was released by the server", self.last_released(B)["state"] == "released")

    def s3_private_manual(self) -> None:
        self.cmd(B, "answer-mode", "manual")
        try:
            # Decline.
            result: dict = {}
            t = threading.Thread(target=lambda: result.update(r=self.cmd(A, "private", MCPTT[B], "manual", ok=False, timeout=40)))
            t.start()
            ringing = self.wait("bob rings", lambda: (c := self.call(B)) and c["state"] == "ringing" and c)
            self.check("bob's phone rings for alice", ringing["peer"] == MCPTT[A])
            self.cmd(B, "reject")
            t.join(30)
            r = result.get("r", {})
            self.check("alice's call is declined", not r.get("ok") and "480" in (r.get("error") or ""), error=r.get("error"))
            self.idle_everywhere([A, B])
            # Answer.
            t = threading.Thread(target=lambda: result.update(r=self.cmd(A, "private", MCPTT[B], "manual", ok=False, timeout=40)))
            t.start()
            self.wait("bob rings", lambda: (c := self.call(B)) and c["state"] == "ringing")
            time.sleep(1)
            self.cmd(B, "answer")
            t.join(30)
            r = result.get("r", {})
            self.check("alice's call is answered", r.get("ok") and r["result"]["state"] == "established", error=r.get("error"))
            self.established(B)
            self.talk_and_verify(A, [B])
            self.hangup(B)
            self.idle_everywhere([A, B])
        finally:
            self.cmd(B, "answer-mode", "automatic")
        # Forced commencement overrides bob's manual setting (§11.1.1.2.1.2 step 9).
        self.cmd(B, "answer-mode", "manual")
        try:
            r = self.cmd(A, "private", MCPTT[B], "force", ok=False, timeout=40)
            if r.get("ok"):
                self.check("forced call is answered automatically", self.established(B)["state"] == "established")
                self.hangup(A)
            else:
                # The a1 fixture does not grant alice force_auto_answer (contract: 403 warning 143).
                self.check("forced call refused by policy (403 143)", "403" in r.get("error", "") and "143" in r.get("error", ""),
                           error=r.get("error"))
            self.idle_everywhere([A, B])
        finally:
            self.cmd(B, "answer-mode", "automatic")

    def s4_group(self) -> None:
        call = self.cmd(A, "group", GROUP)
        self.check("alice's group call is established", call["state"] == "established")
        for c in (B, C):
            got = self.established(c)
            self.check(f"{c} joined the group call", got["type"] == "prearranged" and got["group"] == GROUP, call=got)
        self.conference_of_group_call()
        self.talk_and_verify(A, [B, C])
        self.talk_and_verify(B, [A, C])
        self.talk_and_verify(C, [A, B])
        # Contention: bob holds the floor while client-c asks (queueing is off in a1: Deny cause 1).
        holder = threading.Thread(target=lambda: self.cmd(B, "ptt", SPEECH[B], "4", timeout=30))
        holder.start()
        self.wait("bob holds the floor", lambda: self.call(B).get("floor") == "HAS_PERMISSION", timeout=5)
        denied = self.cmd(C, "ptt", SPEECH[C], "2", timeout=30)
        self.check("client-c is denied while bob talks", not denied.get("granted"), result=denied)
        self.check("client-c learns it was denied", any("denied" in e for e in self.call(C)["floor_events"]))
        holder.join()
        self.hangup(A)
        self.idle_everywhere([A, B, C])

    def conference_of_group_call(self) -> None:
        """TS 24.379 §10.1.3.2 in the group call of alice, bob and client-c: each client subscribed to the conference
        event package of the group session once its call was set up (`mcptt.conference_auto_subscribe`, the default) and
        the notifications (RFC 4575) name the three participants; alice's SUBSCRIBE has the Request-URI of the MCPTT
        session identity, Expires 4294967295, the Accept and the mcptt-info with the group (steps 2 to 8); bob fetches the
        state (step 6) and ends his subscription (Expires 0 in its dialog), and takes it up again."""
        everyone = sorted(MCPTT[c] for c in (A, B, C))
        conference = lambda c: (self.call(c) or {}).get("conference") or {}
        for c in (A, B, C):
            try:
                got = self.wait(f"{c}'s conference notification names the three participants",
                                lambda c=c: (x := conference(c)).get("subscribed") and sorted(x.get("participants", {})) == everyone and x,
                                timeout=15)
            except Failed:
                got = conference(c)
            self.check(f"{c} subscribed to the conference event package and knows the three participants (§10.1.3.2)",
                       bool(got.get("subscribed")) and sorted(got.get("participants", {})) == everyone
                       and all(v == "connected" for v in got["participants"].values()), conference=got)
        subscribe = self.last_sent(A, "SUBSCRIBE ", "Event: conference") or ""
        session = (self.call(A) or {}).get("session_uri") or ""
        first = subscribe.split("\n", 2)[1] if subscribe.count("\n") > 1 else ""
        self.check("alice's SUBSCRIBE: the session identity, Expires 4294967295, Accept conference-info, the group in the mcptt-info",
                   first.startswith("SUBSCRIBE sip:") and (not session or first.split()[1] == session)
                   and re.search(r"(?mi)^Expires:\s*4294967295\s*$", subscribe) is not None
                   and re.search(r"(?mi)^Accept:\s*application/conference-info\+xml\s*$", subscribe) is not None
                   and re.search(r"(?mi)^P-Preferred-Service:\s*urn:urn-7:3gpp-service\.ims\.icsi\.mcptt\s*$", subscribe) is not None
                   # (under XML confidentiality protection the group is encrypted in <mcptt-request-uri>)
                   and (GROUP in subscribe or self.protected) and "mcptt-request-uri" in subscribe, subscribe=subscribe[:1500], session=session)
        notify = next(iter(reversed(self.received_all(A, "NOTIFY ", "conference-info"))), "")
        self.check("alice's NOTIFY carries a conference-info document of the group", "Event: conference" in notify
                   and "application/conference-info+xml" in notify and (GROUP in notify or self.protected), notify=notify[:1500])
        before = conference(B).get("notifications", 0)
        r = self.cmd(B, "conference-subscribe", "fetch")
        try:
            self.wait("bob's fetch is notified", lambda: conference(B).get("notifications", 0) > before, timeout=10)
        except Failed:
            pass
        fetch = self.last_sent(B, "SUBSCRIBE ", "Event: conference") or ""
        self.check("bob fetches the state: a SUBSCRIBE with Expires 0, accepted and notified (step 6)", r.get("status") in (200, 202)
                   and re.search(r"(?mi)^Expires:\s*0\s*$", fetch) is not None and conference(B).get("notifications", 0) > before
                   and conference(B).get("subscribed") is True, result=r, conference=conference(B))
        r = self.cmd(B, "conference-unsubscribe")
        self.check("bob ends his subscription (Expires 0 in its dialog)", r.get("status") == 200 and conference(B).get("subscribed") is False,
                   result=r, conference=conference(B))
        r = self.cmd(B, "conference-subscribe")
        try:
            got = self.wait("bob's new subscription is notified", lambda: (x := conference(B)).get("subscribed")
                            and sorted(x.get("participants", {})) == everyone and x, timeout=10)
        except Failed:
            got = conference(B)
        self.check("bob subscribes again at his request and has the participants", r.get("status") in (200, 202)
                   and sorted(got.get("participants", {})) == everyone, result=r, conference=got)

    def s5_adhoc(self) -> None:
        """TS 24.379 §17.2.2.1.1, §17.2.2.1.2: an ad hoc call to listed users. On a protected lab end-to-end protected
        (step 10 c) iii), 2xx step 3, §17.2.2.1.2 step 7; TS 33.180 §5.7, §7.3): every participant keys the speech with the
        GMK of the preconfigured group the server names in <preconfigured-group-id>, and the speech arrives unchanged."""
        call = self.cmd(A, "adhoc", MCPTT[B], MCPTT[C])
        self.check("alice's ad hoc call is established", call["state"] == "established")
        group = call.get("group") or ""
        self.check("alice learns the ad hoc group identity", group.startswith("sip:adhoc-"), group=group)
        for c in (B, C):
            got = self.established(c)
            self.check(f"{c} joined the ad hoc call", got["type"] == "adhoc" and got.get("group") == group, call=got)
        # §17.2.2.1.1 2xx step 5: the conference event package of the ad hoc group session.
        everyone = sorted(MCPTT[c] for c in (A, B, C))
        try:
            got = self.wait("alice's conference notification names the ad hoc participants", lambda: (x := (self.call(A) or {}).get("conference") or {})
                            .get("subscribed") and sorted(x.get("participants", {})) == everyone and x, timeout=15)
        except Failed:
            got = (self.call(A) or {}).get("conference")
        self.check("alice knows the ad hoc call's participants from the conference event package (§17.2.2.1.1 2xx 5))",
                   bool(got) and sorted(got.get("participants", {})) == everyone, conference=got)
        if meta(self.name).get("protected"):
            for c in (A, B, C):
                got = self.call(c)
                self.check(f"{c}'s ad hoc speech is protected under the GMK of {ADHOC_SECURITY}",
                           got.get("protected") is True and got.get("security_group") == ADHOC_SECURITY and got.get("gmk_id"),
                           call={k: got.get(k) for k in ("protected", "security_group", "gmk_id")})
        self.talk_and_verify(A, [B, C], seconds=2)
        self.talk_and_verify(C, [A, B], seconds=2)
        self.hangup(A)
        self.idle_everywhere([A, B, C])

    def inbox_message(self, client: str, text: str) -> dict:
        return self.wait(f"{client} receives '{text}'",
                         lambda: next((m for m in self.status(client)["inbox"] if m["text"] == text), None), timeout=10)

    def notifications(self, client: str, message_id: str, count: int) -> dict:
        return self.wait(f"{client} gets {count} notification(s) for {message_id}",
                         lambda: (m := next((m for m in self.status(client)["outbox"] if m["message_id"] == message_id), None))
                         and len(m["notifications"]) >= count and m["notifications"], timeout=20)

    def s6_sds(self) -> None:
        stamp = time.strftime("%H%M%S")
        # One-to-one, delivery and read: bob reads within TDU1, so one DELIVERED AND READ comes back (§9.2.1.3).
        text = f"Hello Bob {stamp}"
        sent = self.cmd(A, "sds", MCDATA[B], text, "--disposition", "delivery-read")
        self.check("alice's SDS to bob is accepted (202)", sent["status"] == 202, sent=sent)
        got = self.inbox_message(B, text)
        self.check("bob sees alice as the sender", got["sender"] == MCDATA[A], sender=got["sender"])
        self.check("bob's copy is one-to-one", got.get("group") is None)
        self.check("bob's copy has alice's message ID", got["message_id"] == sent["message_id"])
        self.cmd(B, "display", got["message_id"])
        n = self.notifications(A, sent["message_id"], 1)
        self.check("alice learns bob delivered and read it", n.get(MCDATA[B]) == "DELIVERED_AND_READ", notifications=n)
        # One-to-one the other way, delivery only.
        text = f"Hello Alice {stamp}"
        sent = self.cmd(B, "sds", MCDATA[A], text, "--disposition", "delivery")
        got = self.inbox_message(A, text)
        self.check("alice receives bob's SDS", got["sender"] == MCDATA[B])
        n = self.notifications(B, sent["message_id"], 1)
        self.check("bob learns alice delivered it", n.get(MCDATA[A]) == "DELIVERED", notifications=n)
        # Group, delivery: every other affiliated member gets it; the sender gets no copy.
        text = f"Hello all {stamp}"
        sent = self.cmd(A, "sds-group", GROUP, text, "--disposition", "delivery")
        self.check("alice's group SDS is accepted (202)", sent["status"] == 202, sent=sent)
        for c in (B, C):
            got = self.inbox_message(c, text)
            self.check(f"{c} receives the group SDS from alice on {GROUP}", got["sender"] == MCDATA[A] and got["group"] == GROUP, got=got)
        time.sleep(1)
        self.check("alice gets no copy of her own group SDS", not any(m["text"] == text for m in self.status(A)["inbox"]))
        n = self.notifications(A, sent["message_id"], 2)
        self.check("alice learns bob and client-c delivered it",
                   n.get(MCDATA[B]) == "DELIVERED" and n.get(MCDATA[C]) == "DELIVERED", notifications=n)
        # Group, read only: a read notification after the display indication. (client-c may not
        # transmit on the group in the a1 fixture: the group document grants it no
        # <mcdata-allow-transmit-data-in-this-group>, so the client refuses it itself, TS 24.282 clause 11.1 2);
        # the server's 403 warning 201 when the document cannot be read.)
        refused = self.cmd(C, "sds-group", GROUP, f"Not allowed {stamp}", ok=False)
        error = refused.get("error") or ""
        self.check("client-c's group SDS is refused by policy (11.1 2), or 403 201)",
                   "mcdata-allow-transmit-data-in-this-group" in error or ("403" in error and "201" in error), error=error)
        text = f"Status report {stamp}"
        sent = self.cmd(B, "sds-group", GROUP, text, "--disposition", "read")
        got = self.inbox_message(A, text)
        self.inbox_message(C, text)
        self.cmd(A, "display", got["message_id"])
        n = self.notifications(B, sent["message_id"], 1)
        self.check("bob learns alice read it", n.get(MCDATA[A]) == "READ", notifications=n)
        time.sleep(1)
        n = self.notifications(B, sent["message_id"], 1)
        self.check("client-c has not read it, so sent nothing", MCDATA[C] not in n, notifications=n)

    # Lab-side controls (root adb shell on the redroid clients).

    def leave_clean(self) -> None:
        """Hang up what a scenario that stopped half-way left, and give up its functional aliases, for the next
        scenario (an alias held on the server outlives the run: a later activation of it is then refused)."""
        for c in self.devices:
            try:
                if self.call(c):
                    self.cmd(c, "hangup", ok=False)
            except Exception:
                pass
            try:
                if self.cmd(c, "sds-session", ok=False).get("result"):
                    self.cmd(c, "sds-session", "close", ok=False)
            except Exception:
                pass
            try:
                # A pre-established session left by a scenario would carry the next scenarios' SDS.
                pre = (self.cmd(c, "mcdata-pre-session", ok=False).get("result") or {})
                if pre.get("state") in ("established", "suspended", "establishing"):
                    self.cmd(c, "mcdata-pre-release", ok=False)
                mpre = (self.cmd(c, "pre-session", ok=False).get("result") or {})
                if mpre.get("state") in ("established", "suspended", "establishing", "replaced"):
                    self.cmd(c, "pre-session-release", ok=False)
            except Exception:
                pass
            try:
                vpre = (self.cmd(c, "video-pre-session", ok=False).get("result") or {})
                if vpre.get("state") in ("established", "suspended", "establishing", "replaced"):
                    self.cmd(c, "video-pre-release", ok=False)
            except Exception:
                pass
            try:
                if self.cmd(c, "video-status", ok=False).get("result", {}).get("active"):
                    self.cmd(c, "video-hangup", ok=False)
            except Exception:
                pass
        self.release_aliases(list(self.devices))

    def release_aliases(self, clients) -> None:
        """Stop presenting and deactivate every functional alias these clients hold (S17 starts from none)."""
        for c in clients:
            try:
                held = self.status(c).get("functional_aliases", {}).get("active") or []
                if held:
                    self.cmd(c, "fa", "use", "none", ok=False)
                for alias in held:
                    self.cmd(c, "fa", "deactivate", alias, ok=False)
            except Exception:
                pass

    def kill_app(self, client: str, pid: int) -> None:
        """End the app's process as a crash would: the app kills itself (debug control die, SIGKILL), so that a phone
        needs no root; as root for an app built before that command."""
        if not self.cmd(client, "die", ok=False).get("ok"):
            self.root_shell(client, f"kill -9 {pid}")

    def root_shell(self, client: str, command: str) -> str:
        device = self.devices[client]
        if device.adb("shell", "id", "-u").strip() != "0":
            subprocess.run([str(ADB), "-s", device.serial, "root"], capture_output=True)
            time.sleep(2)
            device.connect()
        return device.adb("shell", command, check=False)

    def net(self, client: str, script: str) -> str:
        """Run [script] with nft and tc in the client's network namespace (lab/nettools)."""
        container = f"{meta(self.name)['project']}-{client}-1"
        out = subprocess.run(["docker", "run", "--rm", "--net", f"container:{container}", "--cap-add", "NET_ADMIN",
                              "mcx-nettools:1", "sh", "-c", script], capture_output=True, text=True)
        return out.stdout + out.stderr

    def ready(self, client: str, timeout: float = 90) -> dict:
        return self.wait(f"{client} ready", lambda: (s := self.status(client))["phase"] == "ready" and s, timeout=timeout)

    def group_call_reaches(self, caller: str, members: list[str], talker: str | None = None) -> None:
        self.cmd(caller, "group", GROUP)
        for m in members:
            self.check(f"{m} joins {caller}'s group call", bool(self.established(m)))
        talker = talker or caller
        self.talk_and_verify(talker, [c for c in [caller, *members] if c != talker], seconds=2)
        self.hangup(caller)
        self.idle_everywhere([caller, *members])

    def s7_refresh_and_recovery(self) -> None:
        # Refreshes on their timers take up to an hour; force each one now.
        before = self.status(A)
        for what in ("register", "subscription", "token"):
            self.cmd(A, "refresh", what, timeout=60)
            s = self.status(A)
            self.check(f"alice stays ready after a {what} refresh", s["phase"] == "ready")
            self.check(f"alice stays affiliated after a {what} refresh",
                       s["mcptt"]["affiliations"].get(GROUP) == "affiliated" and s["mcdata"]["affiliations"].get(GROUP) == "affiliated")
        self.check("the token was renewed", self.status(A)["token_expires_at"] > before["token_expires_at"])
        self.check("the flow was kept through the refreshes", self.status(A)["flow"] == before["flow"])
        self.group_call_reaches(A, [B, C])
        # Flow lost at the UE: a new flow, a new registration, and calls reach it again.
        old = self.status(B)["flow"]
        self.cmd(B, "drop-flow")
        s = self.wait("bob on a new flow", lambda: (s := self.status(B))["phase"] == "ready" and s["flow"] != old and s, timeout=60)
        self.check("bob re-registered on a new flow", s["flow"] != old, old=old, new=s["flow"])
        self.cmd(A, "private", MCPTT[B], "auto")
        self.check("alice's call reaches bob on his new flow", bool(self.established(B)))
        self.talk_and_verify(A, [B], seconds=2)
        self.hangup(A)
        self.idle_everywhere([A, B])
        # Coverage lost: all traffic to and from the SIP core dropped. The keepalive notices
        # (no pong in 10 s), the client retries until coverage returns, then comes back.
        self.net(C, 'nft add table inet mcxlab && nft add chain inet mcxlab out "{ type filter hook output priority 0; }" && '
                    'nft add chain inet mcxlab in "{ type filter hook input priority 0; }" && '
                    'nft add rule inet mcxlab out tcp dport 5061 drop && nft add rule inet mcxlab in tcp sport 5061 drop')
        lost = time.monotonic()
        try:
            self.wait("client-c notices the outage", lambda: self.status(C)["phase"] != "ready", timeout=60)
            self.check("client-c noticed the lost flow (keepalive)", True, seconds=round(time.monotonic() - lost, 1))
            time.sleep(10)
        finally:
            self.net(C, "nft delete table inet mcxlab")
        restored = time.monotonic()
        self.ready(C, timeout=90)
        self.check("client-c is ready again after the outage", True, seconds=round(time.monotonic() - restored, 1))
        self.group_call_reaches(A, [B, C], talker=C)
        # A long call: bob's leg is terminating, so bob refreshes it with UPDATE every 45 s (RFC 4028);
        # without that the server's session timer would end it at about 60 s. A talk burst every
        # 40 s keeps the server's 60 s inactivity timer from ending it.
        self.cmd(A, "private", MCPTT[B], "auto")
        self.established(B)
        started = time.monotonic()
        for at in (0, 40):
            time.sleep(max(0, at - (time.monotonic() - started)))
            self.talk_and_verify(A, [B], seconds=2)
        time.sleep(max(0, 80 - (time.monotonic() - started)))
        refreshes = [e for e in self.cmd(B, "events", "400") if "session refresh" in e]
        self.check("bob refreshed the session with UPDATE", any(e.endswith("refresh 200") for e in refreshes), refreshes=refreshes[-3:])
        self.check("the call is still up after 80 s", (self.call(A) or {}).get("state") == "established"
                   and (self.call(B) or {}).get("state") == "established")
        self.hangup(A)
        self.idle_everywhere([A, B])

    def s8_lifecycle(self) -> None:
        # Doze: with the foreground service and the flow's keepalive, calls still arrive.
        self.root_shell(B, "dumpsys deviceidle enable; dumpsys deviceidle force-idle")
        try:
            self.check("bob is in deep Doze", self.root_shell(B, "dumpsys deviceidle get deep").strip() == "IDLE")
            time.sleep(30)
            self.check("bob is still ready after 30 s in Doze", self.status(B)["phase"] == "ready")
            self.cmd(A, "private", MCPTT[B], "auto")
            self.check("alice's call reaches bob in Doze", bool(self.established(B)))
            self.talk_and_verify(A, [B], seconds=2)
            self.talk_and_verify(B, [A], seconds=2)
            self.hangup(A)
            self.idle_everywhere([A, B])
        finally:
            self.root_shell(B, "dumpsys deviceidle unforce")
        # Process death: Android restarts the sticky foreground service, which starts over.
        pid = self.status(C)["pid"]
        self.kill_app(C, pid)
        killed = time.monotonic()
        s = self.wait("client-c restarted", lambda: (s := self.status_or_none(C)) and s.get("pid") != pid and s["phase"] == "ready" and s,
                      timeout=120)
        self.check("client-c is ready again after being killed", s["pid"] != pid,
                   seconds=round(time.monotonic() - killed, 1))
        self.group_call_reaches(A, [B, C], talker=C)

    def status_or_none(self, client: str) -> dict | None:
        try:
            return self.status(client)
        except Exception:
            return None

    def s9_impaired(self) -> None:
        # 5% loss and 40±20 ms delay on alice's outgoing traffic (sch_netem on the host).
        out = self.net(A, "tc qdisc replace dev eth0 root netem loss 5% delay 40ms 20ms distribution normal")
        if "No such file" in out or "RTNETLINK" in out:
            self.check("netem available (host: sudo modprobe sch_netem)", False, output=out.strip())
            return
        try:
            self.cmd(A, "group", GROUP)
            for m in (B, C):
                self.established(m)
            before = {l: len(self.call(l)["bursts"]) for l in (B, C)}
            result = self.cmd(A, "ptt", SPEECH[A], "5", timeout=40)
            self.check("alice gets the floor despite loss (retransmission)", result.get("granted"), result=result)
            sent = [b for b in self.call(A)["bursts"] if b["direction"] == "sent"][-1]
            for l in (B, C):
                time.sleep(1)
                got = next((b for b in self.call(l)["bursts"][before[l]:] if b["ssrc"] == sent["ssrc"]), None)
                received = got["hashes"] if got else []
                # Delay jitter reorders packets; the jitter buffer puts them back by timestamp.
                position = {h: i for i, h in enumerate(sent["hashes"])}
                reordered = sum(1 for x, y in zip(received, received[1:]) if position.get(y, 0) < position.get(x, 0))
                unchanged = not (Counter(received) - Counter(sent["hashes"]))
                ratio = len(received) / max(1, len(sent["hashes"]))
                self.check(f"{l} receives most of the speech ({ratio:.0%})", 0.85 <= ratio < 1.0 or ratio == 1.0,
                           ratio=round(ratio, 3), concealed=got and got["concealed"])
                self.check(f"{l} receives every payload unchanged ({reordered} reordered in transit)", unchanged, reordered=reordered)
                self.check(f"{l} concealed the lost frames", got is not None and (got["concealed"] > 0 or ratio == 1.0),
                           concealed=got and got["concealed"], late=got and got["late"])
            self.hangup(A)
            self.idle_everywhere([A, B, C])
        finally:
            self.net(A, "tc qdisc del dev eth0 root")

    def s10_latency(self) -> None:
        # The redroid clients share the host clock, so their timestamps compare directly.
        self.cmd(A, "group", GROUP)
        for m in (B, C):
            self.established(m)
        access, transit, mouth_to_ear = [], [], []
        for _ in range(3):
            self.cmd(A, "ptt", SPEECH[A], "2", timeout=30)
            time.sleep(1)
            sent = [b for b in self.call(A)["bursts"] if b["direction"] == "sent"][-1]
            access.append(sent["granted_at"] - sent["requested_at"])
            for l in (B, C):
                got = next(b for b in self.call(l)["bursts"] if b["ssrc"] == sent["ssrc"])
                transit.append(got["started_at"] - sent["started_at"])
                # + 20 ms: the first frame is captured before it is sent.
                mouth_to_ear.append(got["first_playout_at"] - sent["started_at"] + 20)
        self.hangup(A)
        self.idle_everywhere([A, B, C])
        kpi = {"access_ms": access, "transit_ms": transit, "mouth_to_ear_ms": mouth_to_ear}
        print(f"  latency {json.dumps(kpi)}")
        self.check("MCPTT access time under 300 ms (TS 22.179 KPI 1)", max(access) < 300, **kpi)
        self.check("mouth-to-ear under 300 ms (TS 22.179 KPI 3), excluding the audio device", max(mouth_to_ear) < 300)

    def s11_product(self) -> None:
        # A hardware PTT key with no call: the selected group is called and the floor requested.
        self.cmd(A, "audio-next", SPEECH[A])
        self.devices[A].adb("shell", "am", "broadcast", "-a", "android.intent.action.PTT.down", "-p", "org.openmcx.client")
        call = self.wait("alice's PTT key starts a group call", lambda: (c := self.call(A)) and c.get("floor") == "HAS_PERMISSION" and c,
                         timeout=15)
        self.check("the PTT key called the selected group and got the floor", call["type"] == "prearranged" and call["group"] == GROUP)
        for m in (B, C):
            self.established(m)
        # Telecom knows about the call (self-managed), and the service declares phoneCall.
        for c in (A, B):
            telecom = self.devices[c].adb("shell", "dumpsys", "telecom", check=False)
            # Recorded, not asserted: redroid has no telephony service or InCallService, and its Telecom
            # leaves self-managed calls in CONNECTING at random. The telecom lifecycle is asserted by
            # the instrumented TelecomTest on an AVD.
            listed = self.telecom_call_listed(telecom)
            print(f"  [INFO] {c}'s call in telecom: {'ACTIVE' if listed else 'not active (redroid Telecom)'}")
            types = self.fgs_types(c)
            self.check(f"{c}'s service declares phoneCall and microphone during the call",
                       types & FGS_PHONE_CALL and types & FGS_MICROPHONE and types & self.special_use(c) == self.special_use(c),
                       types=hex(types))
        time.sleep(2)
        self.devices[A].adb("shell", "am", "broadcast", "-a", "android.intent.action.PTT.up", "-p", "org.openmcx.client")
        self.wait("alice releases with the key", lambda: self.call(A).get("floor") == "NO_PERMISSION", timeout=5)
        sent = [b for b in self.call(A)["bursts"] if b["direction"] == "sent"][-1]
        got = next((b for b in self.call(B)["bursts"] if b["ssrc"] == sent["ssrc"]), None)
        self.check("bob heard the key-triggered burst unchanged", got is not None and got["hashes"] == sent["hashes"],
                   sent=sent["frames"], received=got and got["frames"])
        self.hangup(A)
        self.idle_everywhere([A, B, C])
        types = self.fgs_types(A)
        # The microphone type stays (held from the service's start, for a remotely initiated ambient listening call,
        # TS 24.379 §11.1.6.2.1.2); phoneCall goes.
        self.check("alice's service is back to special use (and the microphone) after the call",
                   types & ~FGS_MICROPHONE == self.special_use(A), types=hex(types))
        # A message notification, and history that outlives the process.
        text = f"Notify me {time.strftime('%H%M%S')}"
        self.cmd(A, "sds", MCDATA[B], text)
        self.inbox_message(B, text)
        notes = self.devices[B].adb("shell", "dumpsys", "notification", "--noredact", check=False)
        self.check("bob gets a notification for the message", text in notes)
        pid = self.status(B)["pid"]
        self.kill_app(B, pid)
        self.wait("bob restarted", lambda: (s := self.status_or_none(B)) and s.get("pid") != pid and s, timeout=120)
        history = self.cmd(B, "history", "50")
        self.check("bob's history keeps the message after a restart", any(h["summary"] == text for h in history))
        self.check("bob's history keeps the group call", any(h["kind"] == "call" and h.get("group") == GROUP for h in history))
        self.ready(B)

    @staticmethod
    def telecom_call_listed(dump: str) -> bool:
        calls = dump.split("mCalls:", 1)[1].split("mCallAudioManager", 1)[0] if "mCalls:" in dump else ""
        return any("org.openmcx.client" in l and "state=ACTIVE" in l and "self_mng" in l for l in calls.splitlines())

    def special_use(self, client: str) -> int:
        """The special use type, which the idle service holds: from Android 14 (API 34); before, Android drops it and
        the idle service has no type."""
        sdk = int(self.devices[client].adb("shell", "getprop", "ro.build.version.sdk").strip() or 0)
        return FGS_SPECIAL_USE if sdk >= 34 else 0

    def fgs_types(self, client: str) -> int:
        """The foreground service types of the app's notification-bearing service: as Android reports them, or, where
        dumpsys does not print them (Android 13), as the app reports them (status fgs_types)."""
        dump = self.devices[client].adb("shell", "dumpsys", "activity", "services", "org.openmcx.client", check=False)
        for line in dump.splitlines():
            m = re.search(r"isForeground=true foregroundId=1 types=(0x[0-9A-Fa-f]+)", line)
            if m:
                return int(m.group(1), 16)
        return self.status(client).get("fgs_types") or 0

    def s12_private_no_floor(self) -> None:
        """TS 24.379 §11.1.2: a private call without floor control; both parties speak at once, no floor message."""
        for c in (A, B):
            self.cmd(c, "audio-next", SPEECH[c])  # each side's microphone reads its own speech file
        call = self.cmd(A, "private", MCPTT[B], "auto", "no-floor", timeout=30)
        self.check("alice's call without floor control is established", call["state"] == "established" and call["floor_control"] is False,
                   call={k: call.get(k) for k in ("state", "floor_control")})
        bob = self.established(B)
        self.check("bob's call is private, without floor control", bob["type"] == "private" and bob["floor_control"] is False)
        time.sleep(7.5)  # the speech files last six seconds
        calls = {c: self.call(c) for c in (A, B)}
        sent = {c: next((b for b in calls[c]["bursts"] if b["direction"] == "sent"), None) for c in (A, B)}
        for c in (A, B):
            self.check(f"{c} spoke at once, without asking for the floor", sent[c] is not None and sent[c]["frames"] >= 250,
                       frames=sent[c] and sent[c]["frames"])
        if sent[A] and sent[B]:
            self.check("both spoke at the same time", abs(sent[A]["started_at"] - sent[B]["started_at"]) < 2000,
                       apart_ms=sent[A]["started_at"] - sent[B]["started_at"])
        for talker, listener in ((A, B), (B, A)):
            got = next((b for b in calls[listener]["bursts"] if b["direction"] == "received" and sent[talker] and b["ssrc"] == sent[talker]["ssrc"]), None)
            same = got is not None and got["hashes"] == sent[talker]["hashes"]
            self.check(f"{listener} received {talker}'s speech unchanged while speaking", same, sent=sent[talker] and sent[talker]["frames"],
                       received=got and got["frames"], common=got and len(set(got["hashes"]) & set(sent[talker]["hashes"])),
                       missing=[i for i, h in enumerate(sent[talker]["hashes"]) if got is None or h not in set(got["hashes"])][:20])
        for c in (A, B):
            self.check(f"{c} exchanged no floor message", not calls[c]["floor_events"], events=calls[c]["floor_events"])
        self.hangup(A)
        self.idle_everywhere([A, B])

    def location_of(self, client: str, service: str = "mcptt") -> dict:
        return next(s for s in self.cmd(client, "location") if s["service"] == service)

    @staticmethod
    def metres(a: dict, b: dict) -> float:
        import math
        p1, p2 = math.radians(a["lat"]), math.radians(b["lat"])
        h = math.sin((p2 - p1) / 2) ** 2 + math.cos(p1) * math.cos(p2) * math.sin(math.radians(b["lon"] - a["lon"]) / 2) ** 2
        return 6371008.8 * 2 * math.asin(math.sqrt(h))

    def s13_location(self) -> None:
        """TS 24.379 clause 13 (and its MCData and MCVideo counterparts) on a lab made with --location. No coordinate
        is recorded: only whether a report carried one, and distances between reports."""
        for c in (A, B):
            for service in ("mcptt", "mcdata", "mcvideo"):
                loc = self.wait(f"{c} {service} location configured", lambda c=c, s=service: (x := self.location_of(c, s))["configured"] and x, timeout=30)
                logon = self.wait(f"{c} {service} log-on report", lambda c=c, s=service: next(
                    (r for r in self.location_of(c, s)["sent"] if r.get("triggers")), None), timeout=30)
                self.check(f"{c} {service}: configured by the server, and reported at log-on with its position",
                           len(loc["triggers"]) >= 1 and logon.get("coordinate") is True and logon.get("timestamp") is not None,
                           triggers=len(loc["triggers"]), coordinate=logon.get("coordinate"))
                events = self.location_of(c, service)["events"]
                self.check(f"{c} {service}: the server accepted the reports", any(e.startswith("report") and e.endswith(": 200") for e in events))
        # alice may request others' locations; bob shares his with everyone.
        before = self.location_of(B)["sent"]
        previous = self.cmd(A, "located").get("mcptt", {}).get(MCPTT[B], {}).get("timestamp")
        time.sleep(1.1)  # report timestamps are in whole seconds
        asked = self.cmd(A, "location-request", "mcptt", MCPTT[B])
        self.check("alice's location request for bob is accepted", asked["result"] == "200", result=asked["result"])
        got = self.wait("alice receives bob's fresh location", lambda: (x := self.cmd(A, "located").get("mcptt", {}).get(MCPTT[B])) and
                        x.get("timestamp") != previous and x, timeout=15)
        answer = next((r for r in self.location_of(B)["sent"] if r not in before and r.get("id")), None)
        self.check("bob's phone answered the server's request at once, with its position", answer is not None and answer.get("coordinate") is True)
        if answer and got.get("lat") is not None:
            self.check("alice's copy of bob's position is bob's report", self.metres(got, answer) < 1, metres=round(self.metres(got, answer), 2))
        refused = self.cmd(B, "location-request", "mcptt", MCPTT[A])
        self.check("bob, without the right, is refused (403, warning 193)", refused["result"].startswith("403") and "193" in refused["result"],
                   result=refused["result"])
        # A group call fires GroupCallNonEmergency at both phones.
        counts = {c: len(self.location_of(c)["sent"]) for c in (A, B)}
        self.cmd(A, "group", GROUP, timeout=30)
        self.established(B)
        for c in (A, B):
            new = self.wait(f"{c} reports the group call", lambda c=c: [r for r in self.location_of(c)["sent"][counts[c]:] if r.get("triggers")] or None, timeout=15)
            self.check(f"{c}: a group call's start is reported (GroupCallNonEmergency)", bool(new), triggers=new[-1].get("triggers"))
        self.hangup(A)
        self.idle_everywhere([A, B])

    def alerts(self, client: str) -> dict:
        return self.cmd(client, "alerts")

    def alert_from(self, client: str, person: str) -> dict | None:
        return next((a for a in self.alerts(client)["received"] if a["person"] == person), None)

    def s14_emergency_alerts(self) -> None:
        """Emergency alerts on a lab made with --location --priority --mcvideo: the Call tab's single alert through MCPTT
        (TS 24.379 §12.1), MCData (TS 24.282 §16.2) and MCVideo (TS 24.281 §11.2), the ad hoc group emergency alert
        (§12.1A), and the alert an emergency alert area raises (§12.1.1.6). alice may cancel alerts, bob may not; bob's
        MCData alerts are for another group only (the fixture's alert_groups), so the server refuses them here."""
        every = ["mcdata", "mcptt", "mcvideo"]
        r = self.cmd(A, "alert", "on")
        self.check("alice's alert goes through MCPTT, MCData and video", r["result"].startswith("Emergency alert sent") and
                   sorted(r["state"]["own"]) == every, result=r["result"])
        got = self.wait("bob receives alice's alert on every service", lambda: (x := self.alert_from(B, "alice")) and len(x["services"]) == 3 and x)
        self.check("bob shows alice's alert once, on the group, with her position", got["group"] == GROUP and got["lat"] is not None and not got["adhoc"],
                   services=got["services"])
        refused = self.cmd(B, "alert-cancel-of", "alice")
        self.check("bob may not cancel alice's alert", "not allowed" in refused["result"] and "cancelled (" not in refused["result"] and
                   self.alert_from(B, "alice") is not None, result=refused["result"])
        r = self.cmd(A, "alert", "off")
        # An alert ends with the server's receipt, after the 2xx (MCVideo: TS 24.281 §11.2.1.2).
        self.wait("alice's own alert is down", lambda: not self.alerts(A)["own"])
        self.check("alice cancels her alert everywhere", r["result"].startswith("Emergency alert cancelled"), result=r["result"])
        self.wait("alice's alert leaves bob's phone", lambda: self.alert_from(B, "alice") is None)
        self.check("bob no longer shows alice's alert", True)
        # bob raises one; alice, authorised, cancels it for him.
        r = self.cmd(B, "alert", "on")
        self.check("bob's alert goes through MCPTT and video, and says MCData refused it", sorted(r["state"]["own"]) == ["mcptt", "mcvideo"] and
                   "MCData: not allowed" in r["result"], result=r["result"])
        self.wait("alice receives bob's alert", lambda: (x := self.alert_from(A, "bob")) and len(x["services"]) == 2 and x)
        r = self.cmd(A, "alert-cancel-of", "bob")
        self.check("alice cancels bob's alert on both services", r["result"].startswith("Bob's alert cancelled"), result=r["result"])
        self.wait("bob's own alert is down", lambda: not self.alerts(B)["own"])
        self.check("bob's phone shows his alert cancelled by alice", True)
        # One service only.
        r = self.cmd(A, "alert", "on", "mcdata")
        self.check("an MCData-only alert", list(r["state"]["own"]) == ["mcdata"], result=r["result"])
        got = self.wait("bob receives the MCData alert", lambda: self.alert_from(B, "alice"))
        self.check("bob shows it as MCData only", got["services"] == ["mcdata"], services=got["services"])
        self.cmd(A, "alert", "off")
        self.wait("the MCData alert leaves bob's phone", lambda: self.alert_from(B, "alice") is None)
        # Ad hoc group emergency alert to everyone affiliated to the group.
        r = self.cmd(A, "adhoc-alert", f"affiliated:{GROUP}")
        self.check("alice's ad hoc alert goes through MCPTT and video", r["result"].startswith("Ad hoc alert sent") and
                   sorted(r["state"]["adhoc"]) == ["mcptt", "mcvideo"], result=r["result"])
        got = self.wait("bob receives the ad hoc alert", lambda: (x := self.alert_from(B, "alice")) and len(x["services"]) == 2 and x)
        self.check("bob shows it as ad hoc, with its criteria", got["adhoc"] and got["criteria"] == f"affiliated:{GROUP}", criteria=got["criteria"])
        self.cmd(A, "adhoc-alert", "cancel")
        self.wait("the ad hoc alert leaves bob's phone", lambda: self.alert_from(B, "alice") is None)
        self.check("the ad hoc alert is withdrawn", True)
        # alice walks into the emergency alert area: the server says so, and her phone raises an alert in every service
        # (MCPTT, MCData and, since the MCVideo suite fixes, MCVideo: TS 24.281 §11.2.1.5 as TS 24.379 §12.1.1.6).
        try:
            self.cmd(A, "location-position", "48.05", "2.05")
            notice = self.wait("alice's area notice", lambda: next((n for n in self.alerts(A)["notices"] if n["alert_area"] and n["entered"]), None), timeout=30)
            self.check("alice is told she entered the emergency alert area", notice is not None, notice=notice)
            own = self.wait("alice's area alert is up", lambda: (x := self.alerts(A)["own"]) and all(s in x for s in every) and x, timeout=15)
            self.check("the area raised alice's alert on MCPTT, MCData and MCVideo", sorted(own) == every, own=own)
            got = self.wait("bob receives alice's area alert", lambda: (x := self.alert_from(B, "alice")) and len(x["services"]) == len(every) and x)
            self.check("bob sees it with alice's position in the area", abs(got["lat"] - 48.05) < 0.001 and abs(got["lon"] - 2.05) < 0.001)
            self.cmd(A, "alert", "off")
            self.wait("alice's area alert leaves bob's phone", lambda: self.alert_from(B, "alice") is None)
        finally:
            self.cmd(A, "location-position", "clear", ok=False)
        left = self.wait("alice's notice of leaving the area", lambda: next((n for n in self.alerts(A)["notices"] if n["alert_area"] and not n["entered"]), None), timeout=30)
        self.check("back at her position, alice is told she left the area", left is not None)

    def s15_server_address(self) -> None:
        """The server address edited in Settings (a phone profile from lab/run/<lab>/phone): a copy of bob's profile with
        a stale address cannot reach the servers; setting the host's address in the app brings everything up with the
        profile's certificates unchanged; resetting goes back to the profile's address; the real profile is restored."""
        dev = self.devices[B]
        real = json.loads((Path(__file__).resolve().parents[1] / "lab" / "run" / self.name / "phone" / f"{B}.mcxprov").read_text())
        host = {v.rsplit(":", 1)[0] for v in real["bundle"]["endpoints"].values()}.pop()
        stale = "192.0.2.10"  # TEST-NET-1: never assigned, as a lost DHCP lease
        copy = json.loads(json.dumps(real))
        copy["bundle"]["endpoints"] = {k: f"{stale}:{v.rsplit(':', 1)[1]}" for k, v in real["bundle"]["endpoints"].items()}
        local = Path(__file__).resolve().parents[1] / "lab" / "run" / self.name / "stale.mcxprov"
        local.write_text(json.dumps(copy))
        for path, name in ((local, "stale.mcxprov"), (Path(__file__).resolve().parents[1] / "lab" / "run" / self.name / "phone" / f"{B}.mcxprov", "real.mcxprov")):
            dev.adb("push", str(path), f"/data/local/tmp/{name}")
            dev.adb("shell", "chmod", "644", f"/data/local/tmp/{name}")
        try:
            self.cmd(B, "import", "/data/local/tmp/stale.mcxprov")
            time.sleep(15)
            s = self.status(B)
            self.check("with the stale address bob cannot register", not s["registered"], phase=s["phase"])
            r = self.cmd(B, "server-address", host)
            self.check("the address is set in the app, the profile's kept", r["current"] == host and r["profile"] == stale and r["edited"], result=r)
            s = self.wait("bob ready at the edited address", lambda: (x := self.status(B))["phase"] == "ready" and x, timeout=90)
            self.check("bob registers, with the profile's certificates", s["registered"])
            for service in ("mcptt", "mcdata"):
                self.check(f"bob {service} authorised and affiliated", s[service]["authorised"] and s[service]["affiliations"].get(GROUP) == "affiliated")
            self.cmd(A, "group", GROUP, timeout=30)
            self.established(B)
            self.check("a group call from alice reaches bob", True)
            self.hangup(A)
            self.idle_everywhere([A, B])
            r = self.cmd(B, "server-address", "reset")
            self.check("reset goes back to the profile's address", r["current"] == stale and not r["edited"], result=r)
        finally:
            self.cmd(B, "import", "/data/local/tmp/real.mcxprov", ok=False)
            dev.adb("shell", "rm", "-f", "/data/local/tmp/stale.mcxprov", "/data/local/tmp/real.mcxprov", check=False)
            local.unlink(missing_ok=True)
        s = self.wait("bob ready with his real profile", lambda: (x := self.status(B))["phase"] == "ready" and x, timeout=90)
        r = self.cmd(B, "server-address", "reset")
        self.check("importing a profile clears the edited address", not r["edited"] and r["current"] == host, result=r)
        self.wait("bob ready again", lambda: (x := self.status(B))["phase"] == "ready" and x, timeout=90)

    def s16_emergency_calls(self) -> None:
        """MCPTT emergency and imminent peril calls (TS 24.379 §6.2.8) on a lab made with --priority: emergency and imminent
        peril group calls, raising and cancelling in the call by re-INVITE, the state followed at the other phone, an
        emergency private call, and the emergency location triggers meanwhile."""
        priority = lambda c: (self.call(c) or {}).get("priority")
        self.cmd(A, "group", GROUP, "emergency", timeout=30)
        self.established(B)
        self.check("alice's emergency group call is up as an emergency", priority(A) == "emergency", priority=priority(A))
        self.wait("bob's phone shows the emergency", lambda: priority(B) == "emergency")
        self.check("bob's phone shows the emergency", True)
        self.check("alice's MCPTT location reporting is in emergency", self.location_of(A)["emergency"] is True)
        self.talk_and_verify(A, [B])
        self.cmd(A, "priority", "emergency", "off")
        self.wait("bob's phone shows the emergency cancelled", lambda: priority(B) == "normal")
        self.check("alice cancels the emergency in the call; bob's phone follows", priority(A) == "normal")
        self.check("alice's location reporting is back to normal", self.location_of(A)["emergency"] is False)
        first = self.call(A) or {}
        self.hangup(A)
        # A quick new call for the group, while the server may still be releasing the last one (its BYEs to bob and
        # client-c not all answered): it gets a new session (§10.1.1.4.2 steps 9 and 14), and alice no BYE.
        self.idle_everywhere([A])
        self.cmd(A, "group", GROUP, "imminent", timeout=30)
        again = self.call(A) or {}
        self.check("the quick new group call is a new session", again.get("state") == "established"
                   and again.get("id") != first.get("id") and again.get("session_uri") != first.get("session_uri"),
                   first=first.get("session_uri"), again=again.get("session_uri"))
        self.wait("bob joins the imminent peril call", lambda: (c := self.call(B)) and c.get("state") == "established"
                  and c.get("priority") == "imminent", timeout=20)
        self.check("an imminent peril group call reaches bob as one", priority(A) == "imminent")
        time.sleep(2)
        still = self.call(A) or {}
        self.check("alice's new call is not ended by the server (no BYE)", still.get("id") == again.get("id")
                   and still.get("state") == "established" and (self.last_released(A) or {}).get("id") == first.get("id"),
                   call=still, released=self.last_released(A))
        self.cmd(B, "priority", "emergency", "on")
        self.wait("alice's phone shows bob's emergency", lambda: priority(A) == "emergency")
        self.check("bob raises an emergency in the call; alice's phone follows", priority(B) == "emergency")
        self.talk_and_verify(B, [A])
        self.cmd(B, "priority", "emergency", "off")
        self.wait("the emergency ends at alice's phone", lambda: priority(A) == "normal")
        self.check("bob cancels it", priority(B) == "normal")
        self.hangup(A)
        self.group_call_over()
        self.cmd(A, "private", MCPTT[B], "auto", "emergency", timeout=30)
        self.established(B)
        self.wait("bob's phone shows the emergency private call", lambda: priority(B) == "emergency")
        self.check("an emergency private call reaches bob as one", priority(A) == "emergency")
        self.talk_and_verify(A, [B])
        self.hangup(A)
        self.idle_everywhere([A, B])

    def s18_floor_queue(self) -> None:
        """Queued floor requests (TS 24.380 §6.2.4.9), as Unit Test Tutorial 2 runs them with the Linux client: a request
        queued while alice talks, its position asked, the queue left, a queued grant accepted, one let lapse (T132), and
        the hold-to-talk grant taken at once. Needs a lab made with --floor-queue."""
        if not meta(self.name).get("floor_queue"):
            print("  [SKIP] S18 needs a lab made with --floor-queue")
            self.skipped.append("S18")
            return
        call = self.cmd(A, "group", GROUP)
        self.check("alice's group call is established", call["state"] == "established")
        for c in (B, C):
            self.established(c)

        def alice_talks():
            holder = threading.Thread(target=lambda: self.cmd(A, "ptt", SPEECH[A], "6", timeout=30))
            holder.start()
            self.wait("alice holds the floor", lambda: self.call(A).get("floor") == "HAS_PERMISSION", timeout=5)
            return holder

        def queued(c):
            return (x := self.call(c)) and x.get("floor") == "QUEUED" and not x.get("pending_floor_confirmation") and x

        # 1. Queued, asked, left (§6.2.4.4.9, §6.2.4.9.9, §6.2.4.9.6), then queued again and accepted (§6.2.4.9.12).
        holder = alice_talks()
        self.cmd(B, "floor", "queue", SPEECH[B])
        got = self.wait("bob queued", lambda: queued(B), timeout=5)
        self.check("bob's request is queued at position 1, not denied", got.get("queue_position") == 1, call=got)
        before = sum("queued position" in e for e in got["floor_events"])
        self.cmd(B, "queue-status")
        again = self.wait("a fresh Floor Queue Position Info",
                          lambda: (x := self.call(B)) and sum("queued position" in e for e in x["floor_events"]) > before and x, timeout=5)
        self.check("bob asks for his position and is told 1", again.get("queue_position") == 1 and again.get("floor") == "QUEUED")
        self.cmd(B, "floor", "release")
        left = self.wait("bob left the queue", lambda: (x := self.call(B)) and x.get("floor") == "NO_PERMISSION" and x, timeout=5)
        self.check("bob leaves the queue; alice still talks", left.get("queue_position") is None
                   and self.call(A).get("floor") == "HAS_PERMISSION")
        self.cmd(B, "floor", "queue", SPEECH[B])
        self.wait("bob queued again", lambda: queued(B), timeout=5)
        holder.join()
        offered = self.wait("the floor offered to bob", lambda: (x := self.call(B)) and x.get("pending_floor_confirmation") and x, timeout=8)
        self.check("alice's release grants the floor to bob's queued request, awaiting his acceptance",
                   offered.get("floor") == "QUEUED", call=offered)
        self.cmd(B, "floor-confirm")
        self.check("bob accepts and talks", self.wait("bob talks", lambda: self.call(B).get("floor") == "HAS_PERMISSION", timeout=3))
        self.check("alice and client-c are told bob talks",
                   self.wait("taken by bob", lambda: all((self.call(c) or {}).get("talker") == MCPTT[B] for c in (A, C)), timeout=5))
        self.cmd(B, "floor", "release")
        for c in (A, B, C):
            self.wait(f"{c} floor idle", lambda c=c: (x := self.call(c)) and x.get("floor") == "NO_PERMISSION", timeout=5)

        # 2. A queued grant the user never accepts: T132 runs out, bob gives the floor back (§6.2.4.9.13).
        sent_before = sum(b["direction"] == "sent" for b in self.call(B)["bursts"])
        holder = alice_talks()
        self.cmd(B, "floor", "queue", SPEECH[B])
        self.wait("bob queued", lambda: queued(B), timeout=5)
        holder.join()
        self.wait("the floor offered to bob", lambda: (x := self.call(B)) and x.get("pending_floor_confirmation"), timeout=8)
        lapsed = self.wait("bob's grant lapses", lambda: (x := self.call(B)) and x.get("floor") == "NO_PERMISSION" and x, timeout=5)
        self.check("without acceptance the grant lapses after T132 and bob sends no speech",
                   any("lapsed" in e for e in lapsed["floor_events"])
                   and sum(b["direction"] == "sent" for b in lapsed["bursts"]) == sent_before, events=lapsed["floor_events"][-4:])
        for c in (A, C):
            self.wait(f"{c} floor idle", lambda c=c: (x := self.call(c)) and x.get("floor") == "NO_PERMISSION", timeout=8)

        # 3. Hold to talk: the user still holds PTT, so the queued grant is taken at once (§6.2.4.9.12).
        holder = alice_talks()
        self.cmd(B, "floor", SPEECH[B])
        self.wait("bob queued", lambda: (x := self.call(B)) and x.get("floor") == "QUEUED", timeout=5)
        holder.join()
        self.check("holding PTT, bob gets the floor as soon as alice releases",
                   self.wait("bob talks", lambda: self.call(B).get("floor") == "HAS_PERMISSION", timeout=8))
        self.cmd(B, "floor", "release")
        self.hangup(A)
        self.idle_everywhere([A, B, C])

    def s17_functional_aliases(self) -> None:
        """MCPTT functional aliases (TS 24.379 clause 9A) on a lab made with --functional-alias: "duty-officer" for alice
        and bob (one activation at a time, bob may take it over), "incident-commander" for alice. Activation answered 200 with the
        outcome by NOTIFY (9A.2.1.2, 9A.2.1.3), the take-over offered then done, a private call to the alias reaching
        whoever holds it (11.1.1.2.1.1 step 14c, 300 then the call), and an alias presented on alice's calls."""
        fa = lambda c: self.status(c)["functional_aliases"]
        alias = lambda c, name: next((x for x in fa(c)["available"] if x.startswith(f"sip:{name}.alias@")), None)
        duty_officer, incident_commander = alias(A, "duty-officer"), alias(A, "incident-commander")
        if not self.check("alice may use duty-officer and incident-commander", bool(duty_officer and incident_commander), available=fa(A)["available"]):
            return
        # Start from no alias held: one left active on the server by an earlier run would make alice's activation of
        # duty-officer refused (one user at a time).
        self.release_aliases([A, B])
        self.wait("alice and bob hold no alias", lambda: not fa(A)["active"] and not fa(B)["active"])
        # Each PUBLISH lists every alias wanted active (9A.2.1.2 step 6 a; the server replaces the set, 9A.2.2.2.3
        # steps 12 to 14): a second activation keeps the first, a deactivation lists the alias that stays.
        self.cmd(A, "fa", "activate", duty_officer)
        self.wait("alice holds duty-officer", lambda: duty_officer in fa(A)["active"])
        self.cmd(A, "fa", "activate", incident_commander)
        self.wait("alice holds duty-officer and incident-commander", lambda: {duty_officer, incident_commander} <= set(fa(A)["active"]))
        self.cmd(A, "fa", "deactivate", duty_officer)
        self.wait("alice gives duty-officer up and keeps incident-commander",
                  lambda: duty_officer not in fa(A)["active"] and incident_commander in fa(A)["active"])
        self.cmd(A, "fa", "activate", duty_officer)
        self.wait("alice holds both again", lambda: {duty_officer, incident_commander} <= set(fa(A)["active"]))
        self.check("alice's activation is answered 200, the outcome by NOTIFY", fa(A)["last_status"] == 200, last=fa(A))
        self.cmd(B, "fa", "activate", duty_officer)
        self.wait("bob is offered duty-officer for take-over", lambda: duty_officer in fa(B)["take_over_possible"])
        self.check("bob's activation beyond the limit: 200, then take-over-possible", duty_officer not in fa(B)["active"], last=fa(B))
        self.cmd(B, "fa", "takeover", duty_officer)
        self.wait("bob holds duty-officer", lambda: duty_officer in fa(B)["active"])
        self.wait("alice is told she no longer holds duty-officer", lambda: duty_officer not in fa(A)["active"])
        self.check("bob takes duty-officer over; alice keeps incident-commander", incident_commander in fa(A)["active"])
        # A private call to the alias reaches whoever holds it: bob.
        third = next((c for c in self.devices if c not in (A, B)), None)
        if third is None:
            # A two-phone lab: the calls need a third client to call the alias and to be called by alice.
            print(f"  [SKIP] {self.scenario}: the calls to and from an alias need a third client (create the lab without --phones-only)")
            self.skipped_parts.append(f"{self.scenario} calls")
        else:
            self.cmd(third, "private-fa", duty_officer, "auto", timeout=30)
            bob = self.established(B)
            self.check("a call to duty-officer reaches bob", bob["peer"] == MCPTT[third], peer=bob["peer"])
            self.check("bob sees the call was to duty-officer", bob.get("called_alias") == duty_officer, called=bob.get("called_alias"))
            self.talk_and_verify(third, [B])
            self.hangup(third)
            self.idle_everywhere([third, B])
            # Alice presents incident-commander on her calls.
            self.cmd(A, "fa", "use", incident_commander)
            self.cmd(A, "private", MCPTT[third], "auto", timeout=30)
            other = self.established(third)
            self.check(f"{third} sees alice's call from incident-commander", other.get("calling_alias") == incident_commander, calling=other.get("calling_alias"))
            self.hangup(A)
            self.idle_everywhere([A, third])
            # §10.1.1.2.1.1 14) e): her group call presents it too, in the INVITE's <functional-alias-URI>.
            self.cmd(A, "group", GROUP)
            invite = self.last_sent(A, "INVITE ", "<session-type>prearranged</session-type>") or ""
            self.check("alice's group call INVITE presents incident-commander",
                       f"<functional-alias-URI type=\"Normal\"><mcpttURI>{incident_commander}</mcpttURI>" in invite)
            self.hangup(A)
            self.group_call_over()
        self.cmd(A, "fa", "use", "none")
        self.cmd(A, "fa", "deactivate", incident_commander)
        self.cmd(B, "fa", "deactivate", duty_officer)
        self.wait("the aliases are deactivated", lambda: incident_commander not in fa(A)["active"] and duty_officer not in fa(B)["active"])
        self.check("alice and bob deactivate their aliases", True)

    # The reg event package (openmcs-server docs/USAGE.md: the operator commands of the SIP core).
    def sip_core(self, *command: str) -> str:
        container = f"{meta(self.name)['project']}-sip-core-1"
        out = subprocess.run(["docker", "exec", container, *command], capture_output=True, text=True, timeout=60)
        return (out.stdout + out.stderr).strip()

    def events_after(self, client: str, marker: str) -> list[str] | None:
        """The client's events after the last one containing [marker]; None when there is none."""
        events = self.cmd(client, "events", "400")
        at = max((i for i, e in enumerate(events) if marker in e), default=None)
        return None if at is None else events[at + 1:]

    def s19_reg_event(self) -> None:
        # TS 24.229 §5.1.1.3: subscribed to its own reg event once registered.
        for c in (A, B):
            self.ready(c)
            ok = bool(self.wait(f"{c} reg event subscription", lambda c=c: self.status(c).get("reg_subscribed"), timeout=30))
            self.check(f"{c} holds its reg event subscription", ok)
        # §5.1.1.5A: alice's 3600 s registration shortened to 120 s is renewed at once (600 s before an expiry 120 s away).
        # The SIP core's reginfo.shorten names the private user identity that registered the contact (TS 24.229
        # §5.4.1.6): the Authorization username, the provisioned SIP username.
        impi = json.loads((Path(__file__).resolve().parents[1] / "lab" / "run" / self.name / "fixture" / "generated"
                           / f"{A}.json").read_text())["sip"]["username"]
        out = self.sip_core("/opt/kamailio/sbin/kamcmd", "-s", "unix:/tmp/kamailio_ctl", "reginfo.shorten", "location",
                            "alice@mcx.test", impi, "120")
        self.check("the SIP core shortened alice's registration", "shortened" in out, out=out)
        try:
            after = self.wait("alice reregisters", lambda: (e := self.events_after(A, "registration shortened")) is not None
                              and any("registered for" in x for x in e) and e, timeout=30)
        except Failed:
            after = None
        self.check("alice reregistered after the shortening", after is not None,
                   events=[e for e in self.cmd(A, "events", "400") if "shortened" in e or "registered for" in e][-4:])
        self.check("alice stays ready after the shortening", self.status(A)["phase"] == "ready")
        # §5.1.1.7 "rejected" during a call: no call left, alice off (shown) until she logs on.
        self.cmd(A, "private", MCPTT[B], "auto")
        self.established(B)
        out = self.sip_core("sipcore-deregister", "alice@mcx.test", "rejected")
        try:
            s = self.wait("alice deregistered (rejected)", lambda: (s := self.status(A))["logged_off"]
                          and s.get("network_deregistered") == "rejected" and s, timeout=30)
        except Failed:
            s = self.status(A)
        self.check("alice is off after 'rejected', with the reason", s["logged_off"] and s.get("network_deregistered") == "rejected",
                   status={k: s.get(k) for k in ("phase", "logged_off", "network_deregistered", "registered")}, core=out)
        self.check("alice's services are no longer authorised", not s["mcptt"]["authorised"] and not s["mcdata"]["authorised"])
        self.idle_everywhere([A, B])
        self.check("no call left after 'rejected'", self.call(A) is None and self.call(B) is None)
        time.sleep(5)
        self.check("alice stays off until she logs on", self.status(A)["phase"] == "logged-off")
        self.cmd(A, "log-on")
        s = self.ready(A)
        self.wait("alice reg event subscription again", lambda: self.status(A).get("reg_subscribed"), timeout=30)
        self.check("alice is back after log-on", s["registered"] and self.status(A).get("network_deregistered") is None)
        # §5.1.1.7 "deactivated": bob's TLS session goes, then an initial registration on a new flow, services back.
        old = self.status(B)["flow"]
        out = self.sip_core("sipcore-deregister", "bob@mcx.test", "deactivated")
        try:
            s = self.wait("bob registered again on a new flow", lambda: (s := self.status(B))["phase"] == "ready"
                          and s["flow"] != old and s.get("reg_subscribed") and s, timeout=90)
        except Failed:
            s = self.status(B)
        self.check("bob registered again on a new flow after 'deactivated'", s["phase"] == "ready" and s["flow"] != old,
                   old=old, new=s["flow"], core=out)
        self.check("bob's services are authorised and affiliated again", s["mcptt"]["authorised"]
                   and s["mcptt"]["affiliations"].get(GROUP) == "affiliated")
        self.cmd(A, "private", MCPTT[B], "auto")
        self.check("alice's call reaches bob after his new registration", bool(self.established(B)))
        self.hangup(A)
        self.idle_everywhere([A, B])


    # Phases 0 and 1 of docs/PARITY_PLAN.md.

    def sip_trace(self, client: str) -> str:
        """The app's SIP trace (debug builds write every message to files/sip-trace.log)."""
        return self.devices[client].adb("shell", "run-as", PACKAGE, "cat", "files/sip-trace.log", check=False)

    def last_sent(self, client: str, start: str, containing: str = "", excluding: str = "") -> str | None:
        """The last message [client] sent whose start line begins with [start] (and that contains [containing], and not
        [excluding]), from its SIP trace."""
        blocks = [b for b in self.sip_trace(client).split("----- ") if " send\n" in b.split("\n", 1)[0] + "\n"]
        found = [b for b in blocks if b.split("\n", 1)[1].startswith(start) and containing in b
                 and not (excluding and excluding in b)] if blocks else []
        return found[-1] if found else None

    def procedures(self, client: str) -> dict:
        return self.cmd(client, "procedures")

    def s20_implicit_floor(self) -> None:
        # TS 24.380 §14.2.5, §6.2.4.2.2: the initial INVITE requests the floor implicitly; the server accepts it and
        # grants the floor by Floor Granted, and the talk burst reaches the other members unchanged.
        for granted in (False, True):
            label = "with mc_granted" if granted else "without mc_granted"
            args = ["group", GROUP, "implicit", SPEECH[A]] + (["granted"] if granted else [])
            call = self.cmd(A, *args)
            self.check(f"alice's implicit floor request call is established ({label})", call["state"] == "established", call=call)
            self.check(f"the call's offer had mc_granted only when asked ({label})", call.get("granted_offered") == granted)
            invite = self.last_sent(A, "INVITE ") or ""
            fmtp = next((l for l in invite.splitlines() if l.startswith("a=fmtp:MCPTT")), "")
            self.check(f"the INVITE's offer has mc_implicit_request ({label})", "mc_implicit_request" in fmtp, fmtp=fmtp)
            self.check(f"mc_granted is in the offer only next to it ({label})", ("mc_granted" in fmtp) == granted, fmtp=fmtp)
            # The OpenMCS controlling function accepts the request and does not use mc_granted (TS 24.380 §14.3.4):
            # the floor comes by Floor Granted, once.
            self.check(f"the server accepted the implicit request ({label})",
                       call.get("implicit_floor_request") == "accepted", implicit=call.get("implicit_floor_request"))
            for c in (B, C):
                self.established(c)
            try:
                sent = self.wait("alice's implicit talk burst", lambda: next((b for b in (self.call(A) or {}).get("bursts", [])
                                 if b["direction"] == "sent" and b["frames"] > 100), None), timeout=15)
            except Failed:
                sent = None
            self.check(f"alice talks on the implicit grant ({label})", sent is not None, call=self.call(A))
            grants = [e for e in (self.call(A) or {}).get("floor_events", []) if e.startswith("granted")]
            self.check(f"one floor grant only ({label})", len(grants) == 1, events=(self.call(A) or {}).get("floor_events"))
            if sent:
                self.wait("alice's burst ends", lambda: (x := self.call(A)) and x.get("floor") == "NO_PERMISSION", timeout=20)
                sent = [b for b in self.call(A)["bursts"] if b["direction"] == "sent"][-1]
                # The burst starts with the call, while the other members' legs are still being set up: a listener may
                # miss its first frames (at most half a second); what it gets is the rest of the burst, unchanged.
                for l in (B, C):
                    got = next((b for b in self.call(l)["bursts"] if b["ssrc"] == sent["ssrc"]), None)
                    tail = got is not None and got["hashes"] == sent["hashes"][len(sent["hashes"]) - len(got["hashes"]):]
                    self.check(f"{l} received alice's implicit burst unchanged, but for its first frames ({label})",
                               tail and got["frames"] >= sent["frames"] - 25, sent=sent["frames"], received=got and got["frames"])
            # TS 24.380 §6.2.4.3.5: the Floor Release of a normal call carries bit A (0x8000) in its Floor Indicator.
            self.hangup(A)
            self.idle_everywhere([A, B, C])
        # The explicit request afterwards: no mc_implicit_request in the offer.
        self.cmd(A, "group", GROUP, "explicit")
        invite = self.last_sent(A, "INVITE ") or ""
        self.check("an explicit call's offer has no mc_implicit_request", "mc_implicit_request" not in invite)
        self.hangup(A)
        self.idle_everywhere([A, B, C])

    def s21_service_settings(self) -> None:
        if self.procedures(A)["settings_subscribed"]:  # left by an earlier run
            self.cmd(A, "settings-unsubscribe", ok=False)
        self.cmd(A, "answer-mode", "automatic")  # the provisioned mode, whatever an earlier run left
        # TS 24.379 §7.2.4: subscribe to this user's service settings; the NOTIFY gives this client's answer mode.
        r = self.cmd(A, "settings-subscribe")
        self.check("alice's settings subscription is accepted", r["status"] == 200, result=r)
        own = lambda p: next((v for v in p["service_settings"].values() if v.get("own")), None)
        try:
            p = self.wait("alice's own settings notified", lambda: (p := self.procedures(A)) and own(p) and p, timeout=15)
        except Failed:
            p = self.procedures(A)
        self.check("the notified settings name alice's client with its answer mode", own(p) is not None
                   and own(p).get("answer_mode") == "automatic", settings=p.get("service_settings"))
        # §7.2.3: the answer mode changed; the settings-only PUBLISH; the subscription notifies the new one.
        r = self.cmd(A, "answer-mode", "manual")
        self.check("alice's settings PUBLISH with the manual answer mode is accepted",
                   (r.get("settings_publication") or {}).get("status") == 200, result=r)
        publish = self.last_sent(A, "PUBLISH ", "Event: poc-settings") or ""
        self.check("the settings PUBLISH carries no access token, the client ID and SIP-If-Match",
                   "<mcptt-access-token" not in publish and "<mcptt-client-id " in publish and "SIP-If-Match:" in publish
                   and "<answer-mode>manual</answer-mode>" in publish, publish=publish[-1500:])
        try:
            p = self.wait("the manual answer mode notified", lambda: (p := self.procedures(A)) and (own(p) or {}).get("answer_mode") == "manual" and p, timeout=15)
            ok = True
        except Failed:
            p, ok = self.procedures(A), False
        self.check("the subscription notifies the new answer mode", ok, settings=p.get("service_settings"))
        # With the manual answer mode an automatic private call to alice rings (§11.1.1.2.1.2); she declines it.
        caller = threading.Thread(target=lambda: self.cmd(B, "private", MCPTT[A], "auto", ok=False, timeout=60))
        caller.start()
        try:
            ringing = self.wait("alice rings", lambda: (c := self.call(A)) and c["state"] == "ringing" and c, timeout=15)
        except Failed:
            ringing = None
        self.check("a private call to alice rings after the manual answer mode", ringing is not None, call=self.call(A))
        self.cmd(A, "reject", ok=False)
        caller.join()
        self.idle_everywhere([A, B])
        r = self.cmd(A, "answer-mode", "automatic")
        self.check("the automatic answer mode published again", (r.get("settings_publication") or {}).get("status") == 200, result=r)
        r = self.cmd(A, "settings-subscribe", "fetch")
        self.check("a settings fetch (Expires 0) is accepted", r["status"] == 200, result=r)
        r = self.cmd(A, "settings-resubscribe")
        self.check("the settings subscription is refreshed", r["status"] == 200, result=r)
        r = self.cmd(A, "settings-unsubscribe")
        self.check("the settings subscription ends", r["status"] == 200 and not self.procedures(A)["settings_subscribed"], result=r)
        # §7.2.3 with Expires 0: the settings removed, which logs alice off MCPTT (§7.2.1A NOTE 3); log-off and log-on
        # bring her back.
        r = self.cmd(B, "settings-publish", "remove")
        self.check("bob's settings removal is accepted", r["status"] == 200, result=r)
        self.check("bob is no longer authorised for MCPTT", not self.status(B)["mcptt"]["authorised"])
        self.cmd(B, "log-off")
        self.cmd(B, "log-on")
        s = self.ready(B)
        self.check("bob is authorised again after log-on", s["mcptt"]["authorised"] and s["mcptt"]["affiliations"].get(GROUP) == "affiliated")

    def s22_monitor(self) -> None:
        monitor = GROUP.replace("operations", "monitor")
        p = self.procedures(A)
        if monitor not in p.get("monitorable_groups", []):
            print(f"  [SKIP] S22 needs {monitor} in the user profile (create the lab with --monitor-group)")
            self.skipped_parts.append("S22 (no --monitor-group)")
            return
        # TS 24.379 §9.2.1.2: alice and bob monitor the second group; the PUBLISH names both groups.
        for c in (A, B):
            r = self.cmd(c, "monitor", monitor)
            self.check(f"{c} monitors {monitor}", monitor in r["monitored_groups"])
            s = self.wait(f"{c} affiliated to both", lambda c=c: (s := self.status(c)) and s["mcptt"]["affiliations"].get(monitor) == "affiliated"
                          and s["mcptt"]["affiliations"].get(GROUP) == "affiliated" and s, timeout=15)
            self.check(f"{c} is affiliated to {GROUP} and {monitor}", bool(s))
        self.check("client-c does not monitor it", monitor not in self.status(C)["mcptt"]["affiliations"])
        # A call on the monitored group reaches alice, not client-c.
        call = self.cmd(B, "group", monitor)
        self.check("bob's call on the monitored group is established", call["state"] == "established")
        got = self.established(A)
        self.check("alice joins the call on the monitored group", got["group"] == monitor, call=got)
        time.sleep(1)
        self.check("client-c, not monitoring, gets no call", self.call(C) is None)
        self.talk_and_verify(B, [A])
        self.hangup(B)
        self.idle_everywhere([A, B])
        for c in (A, B):
            r = self.cmd(c, "monitor", "none")
            ok = self.wait(f"{c} left {monitor}", lambda c=c: not (s := self.status(c))["mcptt"]["affiliations"].get(monitor)
                           or s["mcptt"]["affiliations"].get(monitor) in ("deaffiliating", "deaffiliated"), timeout=15)
            self.check(f"{c} no longer monitors {monitor}", bool(ok) and r["monitored_groups"] == [])
            self.check(f"{c} stays affiliated to {GROUP}", self.status(c)["mcptt"]["affiliations"].get(GROUP) == "affiliated")

    def s23_remote_affiliation(self) -> None:
        # TS 24.379 §9.2.1.3: the affiliation of another user. With --fixture-arg=--remote-affiliation alice's profile has
        # <allow-request-affiliated-groups> and <allow-request-to-affiliate-other-users>: the participating function
        # grants her bob's affiliation status (§9.2.2.2.4 step 4) and relays her negotiated-mode request to bob
        # (§9.2.2.2.8); without them, the subscription to bob is refused (403). Each subscription has its own dialog
        # (§9.2.2.2.5): alice's own is accepted and notified as well.
        rights = "--remote-affiliation" in (self.meta.get("fixture_args") or [])
        r = self.cmd(A, "affiliation-subscribe", MCPTT[B])
        bob_groups = lambda: [g for v in (self.procedures(A)["target_affiliations"].get(MCPTT[B]) or {}).get("clients", {}).values()
                              for g, st in v.items() if st == "affiliated"]
        if rights:
            self.check("the subscription to bob's affiliation is accepted (200)", r["status"] == 200, result=r)
            try:
                self.wait("bob's affiliation notified", lambda: GROUP in bob_groups(), timeout=15)
            except Failed:
                pass
            self.check("the NOTIFY lists bob's client affiliated to the group", GROUP in bob_groups(),
                       target=self.procedures(A)["target_affiliations"].get(MCPTT[B]))
        else:
            self.check("the subscription to bob's affiliation is refused by the server (403, no right)", r["status"] == 403, result=r)
        r = self.cmd(A, "affiliation-subscribe", MCPTT[A])
        self.check("alice's subscription to her own affiliation is accepted", r["status"] == 200, result=r)
        groups = lambda: [g for v in (self.procedures(A)["target_affiliations"].get(MCPTT[A]) or {}).get("clients", {}).values()
                          for g, st in v.items() if st == "affiliated"]
        self.wait("alice's own affiliation notified", lambda: GROUP in groups(), timeout=15)
        self.check("the notification lists alice's client affiliated to the group", GROUP in groups())
        # §9.2.1.2 in mandatory mode, targeted at alice's own client: de-affiliate, then affiliate again.
        r = self.cmd(A, "affiliate-remote", MCPTT[A], GROUP, "deaffiliate", "mandatory")
        self.check("the mandatory-mode de-affiliation is accepted", r["status"] == 200, result=r)
        try:
            self.wait("alice de-affiliated", lambda: GROUP not in groups(), timeout=15)
            ok = True
        except Failed:
            ok = False
        self.check("the server de-affiliated alice's client", ok, target=self.procedures(A)["target_affiliations"])
        publish = self.last_sent(A, "PUBLISH ") or ""
        self.check("the de-affiliation PUBLISH has Expires 0 and no PIDF (§9.2.1.2 step 4)",
                   "Expires: 0" in publish and "application/pidf+xml" not in publish)
        r = self.cmd(A, "affiliate-remote", MCPTT[A], GROUP, "affiliate", "mandatory")
        self.check("the mandatory-mode affiliation is accepted", r["status"] == 200, result=r)
        self.wait("alice affiliated again", lambda: GROUP in groups(), timeout=15)
        publish = self.last_sent(A, "PUBLISH ") or ""
        self.check("the affiliation PUBLISH names the targeted client, no status attribute, a p-id",
                   "urn:uuid:" in publish and "<mcpttPI10:p-id>" in publish and 'status="' not in publish.split("application/pidf+xml", 1)[-1])
        r = self.cmd(A, "affiliation-unsubscribe", MCPTT[A])
        self.check("alice's subscription to her own affiliation ends", r["status"] == 200, result=r)
        if rights:
            r = self.cmd(A, "affiliation-unsubscribe", MCPTT[B])
            self.check("alice's subscription to bob's affiliation ends", r["status"] == 200, result=r)
        # §9.2.1.4 negotiated mode: the MESSAGE with the affiliation command, relayed to bob's client (§9.2.2.2.8), the
        # requester named in <mcptt-calling-user-id>; bob declines it (§9.2.1.5) and stays affiliated.
        r = self.cmd(A, "affiliate-remote", MCPTT[B], GROUP, "deaffiliate", "negotiated")
        message = self.last_sent(A, "MESSAGE ", excluding="location-info+xml") or ""
        self.check("the MESSAGE carries the affiliation command naming bob",
                   "application/vnd.3gpp.mcptt-affiliation-command+xml" in message and "<de-affiliate><group>" in message
                   and f"<mcpttURI>{MCPTT[B]}</mcpttURI>" in message, message=message[-1200:])
        if rights:
            self.check("the negotiated-mode request reaches a client of bob (2xx)", 200 <= r["status"] < 300, result=r)
            try:
                got = self.wait("bob's request", lambda: self.procedures(B)["affiliation_command"], timeout=15)
            except Failed:
                got = None
            self.check("bob gets the request from alice (<mcptt-calling-user-id>), to leave the group",
                       bool(got) and got["from"] == MCPTT[A] and got["de-affiliate"] == [GROUP], request=got)
            received = self.last_received(B, "MESSAGE ", "affiliation-command") or ""
            self.check("bob's MESSAGE names alice in <mcptt-calling-user-id>",
                       f"<mcptt-calling-user-id><mcpttURI>{MCPTT[A]}</mcpttURI>" in received.replace(" ", "").replace("\n", "")
                       or (MCPTT[A] in received and "mcptt-calling-user-id" in received))
            if got:
                self.cmd(B, "affiliation-decline")
            self.check("bob declines; he stays affiliated", self.status(B)["mcptt"]["affiliations"].get(GROUP) == "affiliated")
        else:
            self.check("the negotiated-mode MESSAGE gets a final answer", r["status"] >= 200, result=r)
        s = self.status(A)
        self.check("alice is still affiliated to the group", s["mcptt"]["affiliations"].get(GROUP) == "affiliated")

    def s24_group_dynamic_data(self) -> None:
        # TS 24.379 §9.2.1.6: the subscription with the per-group filter; the NOTIFY's dynamic data.
        r = self.cmd(A, "gdd-subscribe", GROUP)
        self.check("alice's group dynamic data subscription is accepted", r["status"] == 200, result=r)
        gdd = lambda: self.procedures(A)["group_dynamic_data"].get(GROUP) or {}
        try:
            self.wait("dynamic data notified", lambda: gdd().get("notifications", 0) >= 1, timeout=15)
        except Failed:
            pass
        g = gdd()
        self.check("the dynamic data is notified", g.get("notifications", 0) >= 1, gdd=g)
        members = {m["id"] for m in g.get("members", [])}
        self.check("its affiliated members include alice and bob", {MCPTT[A], MCPTT[B]} <= members, members=sorted(members))
        before = g.get("notifications", 0)
        self.cmd(B, "group", GROUP)
        self.established(A)
        try:
            self.wait("call ongoing notified", lambda: gdd().get("call_ongoing") is True, timeout=15)
        except Failed:
            pass
        self.check("a call on the group is notified as ongoing", gdd().get("call_ongoing") is True,
                   gdd=gdd(), notifications_before=before)
        self.hangup(B)
        self.idle_everywhere([A, B, C])
        r = self.cmd(A, "gdd-resubscribe", GROUP)
        self.check("the dynamic data subscription is refreshed", r["status"] == 200, result=r)
        r = self.cmd(A, "gdd-unsubscribe", GROUP)
        self.check("the dynamic data subscription ends", r["status"] == 200 and not gdd().get("subscribed"), result=r)
        r = self.cmd(A, "gdd-subscribe", GROUP, "fetch", "call")
        self.check("a dynamic data fetch with an item filter is accepted", r["status"] == 200, result=r)

    # Phase 2: MCPTT call types, floor priority and pre-emption, regroups and temporary groups (S25 to S31).

    CHAT = "sip:operations-chat@mcx.test"
    NORTH, SOUTH = "sip:operations-north@mcx.test", "sip:operations-south@mcx.test"
    PRECONF = "sip:operations-preconf@mcx.test"

    def needs(self, flag: str, scenario: str) -> bool:
        """The lab was made with the androidlab.py option this scenario needs; else it is skipped."""
        if self.meta.get(flag):
            return True
        print(f"  [SKIP] {scenario} needs a lab made with --{flag.replace('_', '-')}")
        self.skipped_parts.append(f"{scenario} (no --{flag.replace('_', '-')})")
        return False

    def ringing(self, client: str) -> dict:
        return self.wait(f"{client} rings", lambda: (c := self.call(client)) and c.get("state") == "ringing" and c, timeout=15)

    # Phase 3: MCPTT call services (TS 24.379 V19.7.0 §10.1.5, §11.1.5 to §11.1.9), on a lab made with
    # --private-services (and --priority for S36's imminent peril notification).

    def last_received(self, client: str, start: str, containing: str = "") -> str | None:
        """The last message [client] received whose start line begins with [start] (and that contains [containing])."""
        blocks = [b for b in self.sip_trace(client).split("----- ") if " recv\n" in b.split("\n", 1)[0] + "\n"]
        found = [b for b in blocks if b.split("\n", 1)[1].startswith(start) and containing in b] if blocks else []
        return found[-1] if found else None

    def services(self, client: str) -> dict:
        return self.cmd(client, "call-services")

    def all_calls(self, client: str) -> list:
        return self.status(client)["calls"]

    def call_threaded(self, client: str, *args: str, timeout: float = 40) -> tuple[threading.Thread, dict]:
        result: dict = {}
        t = threading.Thread(target=lambda: result.update(r=self.cmd(client, *args, ok=False, timeout=timeout)))
        t.start()
        return t, result

    def received_burst_from(self, listener: str, talker: str, timeout: float = 15) -> tuple[dict | None, dict | None]:
        """The talker's last sent burst, and the listener's burst with its SSRC once it has as many frames."""
        def both():
            talking = self.call(talker) or {}
            sent = [b for b in (talking.get("bursts") or []) if b["direction"] == "sent"]
            # The burst is over (the WAV ended and the floor was released) before it is compared.
            if not sent or sent[-1]["frames"] <= 50 or talking.get("floor") == "HAS_PERMISSION":
                return None
            got = next((b for b in (self.call(listener) or {}).get("bursts", []) if b["ssrc"] == sent[-1]["ssrc"]), None)
            return (sent[-1], got) if got and got["frames"] >= sent[-1]["frames"] else None
        try:
            return self.wait(f"{listener} hears {talker}", both, timeout=timeout)
        except Failed:
            sent = [b for b in ((self.call(talker) or {}).get("bursts") or []) if b["direction"] == "sent"]
            return (sent[-1] if sent else None), None

    def reached(self, client: str, manual: bool) -> dict:
        """The forwarded call that reaches [client], checked: the server passes <call-forwarding-ind> on to the target
        (TS 24.379 §6.3.3.1.2 step 11) and gives it the caller's answer mode (§11.1.1.3.1.1 step 18): with [manual] the
        target rings and is answered here, else it connects at once."""
        call = self.wait(f"{client} gets the call", lambda: (c := self.call(client)) and c.get("state") in ("ringing", "established") and c,
                         timeout=15)
        invite = self.last_received(client, "INVITE ", "call-forwarding-ind") or ""
        self.check(f"{client}'s INVITE carries <call-forwarding-ind>", "<call-forwarding-ind>true</call-forwarding-ind>" in invite)
        if manual:
            self.check(f"{client} rings (manual commencement)", call["state"] == "ringing", call=call)
            if call["state"] == "ringing":
                self.cmd(client, "answer")
        else:
            self.check(f"{client} answers at once (automatic commencement)", call["state"] == "established", call=call)
        return self.established(client)

    def hang_up_all(self, clients) -> None:
        for c in clients:
            if self.call(c):
                self.cmd(c, "hangup", ok=False)

    def hidden_call(self, client: str) -> dict | None:
        return next((c for c in self.all_calls(client) if c.get("hidden")), None)

    def s32_ambient_remote(self) -> None:
        # TS 24.379 §11.1.6.2.1.1 (remote-init): alice listens to bob with bob's screen off; §11.1.6.2.1.2: bob's app answers
        # at once and tells bob nothing, takes the floor the server grants (§6.4) and sends the microphone (here a WAV),
        # with the foreground service's microphone type; alice receives the speech unchanged and may release the call.
        if not self.needs("private_services", "S32"):
            return
        self.devices[B].adb("shell", "input", "keyevent", "KEYCODE_SLEEP", check=False)
        try:
            self.cmd(B, "ambient-source", SPEECH[B])
            call = self.cmd(A, "ambient", "remote", MCPTT[B])
            self.check("alice's ambient listening call is established", call["state"] == "established"
                       and call["ambient_role"] == "listening", call=call)
            invite = self.last_sent(A, "INVITE ", "ambient-listening") or ""
            self.check("alice's INVITE: session type ambient-listening, remote-init, Priv-Answer-Mode Auto, recvonly",
                       "<ambient-listening-type>remote-init</ambient-listening-type>" in invite and "Priv-Answer-Mode: Auto" in invite
                       and "a=recvonly" in invite and MCPTT[B] in invite)
            self.check("the server gives alice the release capability (annex D.3)", call["may_release"], call=call)
            hidden = self.wait("bob's hidden call", lambda: (h := self.hidden_call(B)) and h["state"] == "established" and h, timeout=15)
            self.check("bob's call is the hidden listened-to side", hidden["ambient_role"] == "listened-to", call=hidden)
            self.check("bob's app shows no call (no active call)", self.call(B) is None or self.call(B).get("hidden"))
            received = self.last_received(B, "INVITE ", "ambient-listening") or ""
            self.check("bob's INVITE came with a null alert", "Alert-Info: <file:///dev/null>" in received)
            call_id = next((l.split(":", 1)[1].strip() for l in received.splitlines() if l.lower().startswith("call-id:")), "?")
            answered = self.last_sent(B, "SIP/2.0 200", "a=sendonly")
            self.check("bob answered at once (200, no 180), sendonly", answered is not None and call_id in answered
                       and self.last_sent(B, "SIP/2.0 180", call_id) is None)
            types = self.fgs_types(B)
            self.check("bob's service holds the microphone type with the screen off", bool(types & FGS_MICROPHONE), types=hex(types))
            notes = self.devices[B].adb("shell", "dumpsys", "notification", "--noredact", check=False)
            self.check("bob gets no call notification", "Ambient" not in notes and MCPTT[A].split("@")[0].removeprefix("sip:") not in notes.lower())
            sent, got = self.received_burst_from(A, B, timeout=20)
            self.check("bob was granted the floor without a request and sent speech", sent is not None and sent["frames"] > 50,
                       sent=sent and sent["frames"])
            self.check("alice heard bob's speech unchanged", got is not None and got["hashes"] == sent["hashes"],
                       sent=sent and sent["frames"], received=got and got["frames"])
            self.hangup(A)
            self.wait("bob's hidden call ends", lambda: self.hidden_call(B) is None, timeout=10)
            self.idle_everywhere([A, B])
            # bob may not listen to alice remotely (no <allow-request-remote-initiated-ambient-listening>): 403.
            r = self.cmd(B, "ambient", "remote", MCPTT[A], ok=False, timeout=30)
            self.check("bob's remote-init ambient listening call is refused", not r.get("ok"), result=r)
            self.idle_everywhere([A, B])
        finally:
            self.devices[B].adb("shell", "input", "keyevent", "KEYCODE_WAKEUP", check=False)

    def s33_ambient_local(self) -> None:
        # TS 24.379 §11.1.6.2.1.1 (local-init): bob lets alice listen; his offer is sendonly and his implicit floor request;
        # alice's app answers automatically (Priv-Answer-Mode Auto) and is told (the listening user); the speech arrives.
        if not self.needs("private_services", "S33"):
            return
        self.cmd(B, "ambient-source", SPEECH[B])
        call = self.cmd(B, "ambient", "local", MCPTT[A])
        # §11.1.6.2.1.1 (200 (OK)) 3), §11.1.6.2.0: bob asked for it, yet his phone gives no indication of it: the call
        # is hidden (no call screen, notification or Telecom call), still his to release (§11.1.6.2.1.3).
        self.check("bob's local-init ambient listening call is established, hidden from bob", call["state"] == "established"
                   and call["ambient_role"] == "listened-to" and call["hidden"], call=call)
        invite = self.last_sent(B, "INVITE ", "ambient-listening") or ""
        self.check("bob's INVITE: local-init, sendonly, an implicit floor request",
                   "<ambient-listening-type>local-init</ambient-listening-type>" in invite and "a=sendonly" in invite and "mc_implicit_request" in invite)
        alice = self.established(A)
        self.check("alice is the listening user, shown the call", alice["ambient_role"] == "listening" and not alice["hidden"], call=alice)
        sent, got = self.received_burst_from(A, B, timeout=20)
        self.check("alice heard bob's speech unchanged", got is not None and sent is not None and got["hashes"] == sent["hashes"],
                   sent=sent and sent["frames"], received=got and got["frames"])
        # §11.1.6.4.2: the server gives the listening invitee the release capability.
        self.check("alice may release the call", alice["may_release"], call=alice)
        self.hangup(A)
        self.idle_everywhere([A, B])

    def s34_call_back(self) -> None:
        # TS 24.379 §11.1.5.2.1: alice asks bob to call back (urgency high); §11.1.5.2.2: bob stores it and confirms;
        # §11.1.5.2.3: bob calls back with manual commencement, which fulfils it at both ends; a second request is withdrawn.
        if not self.needs("private_services", "S34"):
            return
        self.cmd(A, "callback", MCPTT[B], "high")
        message = self.last_sent(A, "MESSAGE ", "private-call-call-back-request") or ""
        self.check("alice's MESSAGE: the request, urgency, time of request, bob listed",
                   "<urgency-ind>high</urgency-ind>" in message and "<time-of-request>" in message and MCPTT[B] in message)
        stored = self.wait("bob stores the request", lambda: self.services(B)["callbacks_received"].get(MCPTT[A]), timeout=10)
        self.check("bob has alice's request with its urgency", stored["urgency"] == "high", stored=stored)
        self.wait("alice's request is confirmed", lambda: "PCCB-I3" in self.services(A)["callbacks_sent"].get(MCPTT[B], ""), timeout=10)
        self.check("alice's request is confirmed (PCCB-I3)", True)
        t, result = self.call_threaded(B, "callback-fulfil", MCPTT[A])
        ring = self.ringing(A)
        self.check("bob's call back rings at alice (manual commencement)", ring["peer"] == MCPTT[B], call=ring)
        self.cmd(A, "answer")
        t.join(30)
        self.check("the call back is established", (result.get("r") or {}).get("ok"), result=result.get("r"))
        self.established(B)
        self.talk_and_verify(B, [A], seconds=2)
        self.check("both call-back entries are gone", not self.services(A)["callbacks_sent"] and not self.services(B)["callbacks_received"])
        self.hangup(B)
        self.idle_everywhere([A, B])
        self.cmd(A, "callback", MCPTT[C])
        self.wait("client-c stores it", lambda: MCPTT[A] in self.services(C)["callbacks_received"], timeout=10)
        self.cmd(A, "callback-cancel", MCPTT[C])
        self.wait("client-c's entry is withdrawn", lambda: MCPTT[A] not in self.services(C)["callbacks_received"], timeout=10)
        self.wait("alice's request is gone", lambda: MCPTT[C] not in self.services(A)["callbacks_sent"], timeout=10)
        self.check("the cancelled request is gone at both ends", True)
        r = self.cmd(B, "callback", MCPTT[A], ok=False)
        self.check("bob may not ask for call-backs", not r.get("ok"), result=r)

    def s35_remote_private(self) -> None:
        # TS 24.379 §11.1.7.2.1: alice asks bob's phone to call client-c, silently and with automatic commencement;
        # §11.1.7.2.2: bob's app places the call with <remotely-initiated-call-request-ind> and reports the success to
        # alice; with alice as the target, the call is the outcome and no report follows (NOTE).
        if not self.needs("private_services", "S35"):
            return
        self.cmd(A, "remote-call", MCPTT[B], MCPTT[C], "auto", "silent")
        bob = self.established(B)
        self.check("bob's phone called client-c", bob["peer"] == MCPTT[C] and bob["outgoing"] and bob["service"] == "remote", call=bob)
        invite = self.last_sent(B, "INVITE ", MCPTT[C]) or ""
        self.check("bob's INVITE: <remotely-initiated-call-request-ind>, Answer-Mode Auto",
                   "remotely-initiated-call-request-ind" in invite and "Answer-Mode: Auto" in invite)
        self.established(C)
        handled = self.services(B)["handled"][-1]
        self.check("bob was not told (notify-remote-user false)", handled["notify"] is False, handled=handled)
        outcome = self.wait("alice learns the outcome", lambda: next((o for o in self.services(A)["outcomes"]
                            if o["type"] == "remotely-initiated-private-call-response"), None), timeout=15)
        self.check("alice is told of the success", outcome["outcome"] == "success" and outcome["target"] == MCPTT[C], outcome=outcome)
        self.talk_and_verify(C, [B], seconds=2)
        self.hangup(B)
        self.idle_everywhere([A, B, C])
        before = len(self.services(A)["outcomes"])
        self.cmd(A, "remote-call", MCPTT[B], MCPTT[A])
        alice = self.established(A)
        self.check("bob's phone called alice herself", alice["peer"] == MCPTT[B], call=alice)
        time.sleep(3)
        self.check("no report when alice is the one called", len(self.services(A)["outcomes"]) == before)
        self.hangup(A)
        self.idle_everywhere([A, B])
        r = self.cmd(B, "remote-call", MCPTT[A], MCPTT[C], ok=False)
        self.check("bob may not ask for remotely initiated calls", not r.get("ok"), result=r)

    def s36_remote_group(self) -> None:
        # TS 24.379 §10.1.5.2.1: alice asks bob's phone to call the group; §10.1.5.2.2: bob's app calls it and reports.
        # TS 24.379 §12.1.1.3: client-c, out of the call, gets the imminent peril notification MESSAGE when alice raises
        # it, and answers 200 (the app answered 488 before).
        if not self.needs("private_services", "S36"):
            return
        self.cmd(A, "remote-group-call", MCPTT[B], GROUP)
        bob = self.established(B)
        self.check("bob's phone called the group", bob["group"] == GROUP and bob["outgoing"], call=bob)
        for c in (A, C):
            self.established(c)
        outcome = self.wait("alice learns the outcome", lambda: next((o for o in self.services(A)["outcomes"]
                            if o["type"] == "remotely-initiated-group-call-response"), None), timeout=15)
        self.check("alice is told of the success for the group", outcome["outcome"] == "success" and outcome["target"] == GROUP, outcome=outcome)
        self.talk_and_verify(B, [A, C], seconds=2)
        if self.meta.get("priority"):
            self.hangup(C)
            self.wait("client-c left", lambda: self.call(C) is None, timeout=10)
            self.cmd(A, "priority", "imminent", "on")
            state = self.wait("client-c is told of the imminent peril", lambda: self.services(C)["group_states"].get(GROUP), timeout=15)
            self.check("client-c keeps the group's imminent peril state", state.get("imminent_peril"), state=state)
            notice = self.last_received(C, "MESSAGE ", "imminentperil-ind") or ""
            call_id = next((l.split(":", 1)[1].strip() for l in notice.splitlines() if l.lower().startswith("call-id:")), "?")
            self.check("client-c answered the notification 200, not 488", self.last_sent(C, "SIP/2.0 200", call_id) is not None
                       and self.last_sent(C, "SIP/2.0 488", call_id) is None)
            self.cmd(A, "priority", "imminent", "off")
            self.wait("client-c is told of the cancellation", lambda: GROUP not in self.services(C)["group_states"], timeout=15)
            self.check("the cancellation clears client-c's imminent peril state", True)
        else:
            print("  [SKIP] S36's imminent peril notification needs a lab made with --priority")
            self.skipped_parts.append("S36 imminent peril notification (no --priority)")
        self.hang_up_all([B, A, C])
        self.idle_everywhere([A, B, C])

    def s37_transfer(self) -> None:
        # TS 24.379 §11.1.8.2.1: alice transfers her call with bob to client-c; §11.1.8.2.2: bob's app keeps the call with
        # alice, calls client-c with <call-transfer-ind> and the Priv-Answer-Mode of the call transferred, and reports;
        # on the success alice's app ends her call with bob.
        if not self.needs("private_services", "S37"):
            return
        self.cmd(A, "private", MCPTT[B], "auto")
        self.established(B)
        self.cmd(A, "transfer", MCPTT[C])
        carol = self.established(C)
        self.check("client-c gets the transferred call from bob", carol["peer"] == MCPTT[B], call=carol)
        # TS 24.379 §6.3.3.1.2 step 11: the server passes <call-transfer-ind> on to the target.
        got = self.last_received(C, "INVITE ", "call-transfer-ind") or ""
        self.check("client-c's INVITE carries <call-transfer-ind>", "<call-transfer-ind>true</call-transfer-ind>" in got)
        invite = self.last_sent(B, "INVITE ", MCPTT[C]) or ""
        self.check("bob's INVITE: <call-transfer-ind> true, Priv-Answer-Mode Auto",
                   "<call-transfer-ind>true</call-transfer-ind>" in invite and "Priv-Answer-Mode: Auto" in invite)
        self.wait("alice's call ends", lambda: self.call(A) is None, timeout=15)
        outcome = next((o for o in self.services(A)["outcomes"] if o["type"] == "transfer-private-call-response"), None)
        self.check("alice is told of the success", outcome is not None and outcome["outcome"] == "success", outcome=outcome)
        bob = self.wait("bob's one call is with client-c", lambda: (cs := self.all_calls(B)) and len(cs) == 1 and cs[0]["peer"] == MCPTT[C] and cs[0], timeout=10)
        self.check("bob is left in the call with client-c", bob["state"] == "established", call=bob)
        self.talk_and_verify(B, [C], seconds=2)
        self.talk_and_verify(C, [B], seconds=2)
        self.hangup(B)
        self.idle_everywhere([A, B, C])
        self.cmd(B, "private", MCPTT[A], "auto")
        r = self.cmd(B, "transfer", MCPTT[C], ok=False)
        self.check("bob may not transfer", not r.get("ok"), result=r)
        self.hangup(B)
        self.idle_everywhere([A, B])

    def s38_forward_manual(self) -> None:
        # TS 24.379 §11.1.9.2.1: alice's call rings at bob, who forwards it to client-c; the server asks alice's app to
        # call client-c (§11.1.9.2.2) with <call-forwarding-ind>, the sequence number one higher and alice's answer mode
        # (Manual) in Priv-Answer-Mode; bob's INVITE is declined with 480 and warning 175.
        if not self.needs("private_services", "S38"):
            return
        t, result = self.call_threaded(A, "private", MCPTT[B], "manual")
        self.ringing(B)
        self.cmd(B, "forward", MCPTT[C])
        decline = self.wait("bob declines with 175", lambda: self.last_sent(B, "SIP/2.0 480", "175"), timeout=10)
        self.check("bob's INVITE is answered 480 with warning 175", decline is not None)
        message = self.last_sent(B, "MESSAGE ", "forward-private-call-request") or ""
        self.check("bob's request: manual-input, forwarded by bob, client-c the target",
                   "<forwarding-reason>manual-input</forwarding-reason>" in message and MCPTT[C] in message)
        t.join(30)
        carol = self.reached(C, manual=True)
        self.check("alice's forwarded call reaches client-c", carol["peer"] == MCPTT[A], call=carol)
        invite = self.last_sent(A, "INVITE ", "call-forwarding-ind") or ""
        self.check("alice's INVITE: <call-forwarding-ind>, sequence number 1, Priv-Answer-Mode Manual",
                   "<forwarding-sequence-number>1</forwarding-sequence-number>" in invite and "Priv-Answer-Mode: Manual" in invite)
        alice = self.established(A)
        self.check("alice's call is the forwarded one", alice["service"] == "forwarding" and alice["peer"] == MCPTT[C], call=alice)
        self.talk_and_verify(A, [C], seconds=2)
        outcome = self.wait("bob learns the outcome", lambda: next((o for o in self.services(B)["outcomes"]
                            if o["type"] == "forward-private-call-response"), None), timeout=15)
        self.check("bob is told the forwarding succeeded", outcome["outcome"] == "success", outcome=outcome)
        self.hangup(A)
        self.idle_everywhere([A, B, C])

    def s39_forward_by_server(self) -> None:
        # TS 24.379 §6.3.2.5, §11.1.1.3.2 steps 6 and 11: the server forwards a private call to client-c that is not
        # answered within 4 s, and one to the unregistered "offline" at once, to bob; each time alice's app gets the
        # forwarding request and calls bob (§11.1.9.2.2) and reports to the forwarding user.
        if not self.needs("private_services", "S39"):
            return
        t, result = self.call_threaded(A, "private", MCPTT[C], "manual")
        self.ringing(C)
        t.join(30)
        r = result.get("r") or {}
        self.check("alice's call to client-c ends with 480 and warning 175 after 4 s", not r.get("ok") and "480" in (r.get("error") or ""), result=r)
        bob = self.reached(B, manual=True)
        self.check("the forwarded call reaches bob", bob["peer"] == MCPTT[A], call=bob)
        alice = self.established(A)
        self.check("alice's call to bob is the forwarded one", alice["service"] == "forwarding" and alice["peer"] == MCPTT[B], call=alice)
        self.talk_and_verify(A, [B], seconds=2)
        self.hangup(A)
        self.idle_everywhere([A, B, C])
        offline = MCPTT[A].replace("alice", "offline")
        r = self.cmd(A, "private", offline, "auto", ok=False, timeout=30)
        self.check("alice's call to offline is forwarded at once", not r.get("ok") and "480" in (r.get("error") or ""), result=r)
        bob = self.reached(B, manual=False)
        self.check("alice's forwarded call reaches bob", bob["peer"] == MCPTT[A], call=bob)
        invite = self.last_sent(A, "INVITE ", "call-forwarding-ind") or ""
        self.check("alice's INVITE to bob: Priv-Answer-Mode Auto, sequence number 1",
                   "Priv-Answer-Mode: Auto" in invite and "<forwarding-sequence-number>1</forwarding-sequence-number>" in invite)
        self.hangup(A)
        self.idle_everywhere([A, B, C])

    def s25_first_to_answer(self) -> None:
        # TS 24.379 §11.1.1.2.1.1 steps 10 a) and 15, §11.1.1.2.1.2 step 8: both invitees ring (the server sets
        # Priv-Answer-Mode Manual), the first to answer takes the call, the other is cancelled. TS 37.579-2 6.2.21 had
        # the app answer the first-to-answer INVITE with 400.
        if not self.needs("priority", "S25"):
            return
        for winner, loser in ((B, C), (C, B)):
            result: dict = {}
            t = threading.Thread(target=lambda: result.update(r=self.cmd(A, "first-to-answer", MCPTT[B], MCPTT[C], ok=False, timeout=40)))
            t.start()
            rings = {c: self.ringing(c) for c in (B, C)}
            for c, call in rings.items():
                self.check(f"{c} rings for the first-to-answer call (not 400)", call["first_to_answer"] and call["peer"] == MCPTT[A], call=call)
            invite = self.last_sent(A, "INVITE ") or ""
            self.check("alice's INVITE has session type first-to-answer and both invitees, no Answer-Mode",
                       "<session-type>first-to-answer</session-type>" in invite and MCPTT[B] in invite and MCPTT[C] in invite
                       and "\nAnswer-Mode:" not in invite and "forwarding-sequence-number" not in invite)
            self.cmd(winner, "answer")
            t.join()
            r = result.get("r") or {}
            self.check(f"alice's call is established with {winner}", r.get("ok") and r["result"]["peer"] == MCPTT[winner], result=r)
            self.established(winner)
            self.wait(f"{loser} is no longer ringing", lambda: self.call(loser) is None, timeout=10)
            released = self.last_released(loser) or {}
            self.check(f"{loser}'s invitation ends (cancelled or not selected)", released.get("reason") in
                       ("cancelled", "not answered", "not selected for call", "released by the server"), released=released)
            self.talk_and_verify(A, [winner], seconds=2)
            self.talk_and_verify(winner, [A], seconds=2)
            self.hangup(A)
            self.idle_everywhere([A, B, C])
        # §11.1.1.2.1.1 step 2 and the server's 156: bob has no first-to-answer right.
        r = self.cmd(B, "first-to-answer", MCPTT[A], MCPTT[C], ok=False, timeout=30)
        self.check("bob's first-to-answer call is refused (no right)", not r.get("ok"), result=r)
        self.idle_everywhere([A, B, C])

    def s26_chat(self) -> None:
        # TS 24.379 §10.1.2.2.1.1: alice and bob join the chat group call (session type chat); the server invites nobody,
        # so client-c is not in it; bob leaves (BYE, §10.1.2.2.3.1) and joins again.
        if not self.needs("chat", "S26"):
            return
        call = self.cmd(A, "chat", self.CHAT)
        self.check("alice joins the chat group call", call["state"] == "established" and call["type"] == "chat", call=call)
        invite = self.last_sent(A, "INVITE ") or ""
        self.check("the INVITE has session type chat and the group", "<session-type>chat</session-type>" in invite and self.CHAT in invite)
        time.sleep(2)
        self.check("client-c is not invited to the chat call", self.call(C) is None)
        bob = self.cmd(B, "chat", self.CHAT)
        self.check("bob joins the same chat call", bob["state"] == "established" and bob["group"] == self.CHAT, call=bob)
        carol = self.cmd(C, "chat", self.CHAT)
        self.check("client-c joins too", carol["state"] == "established", call=carol)
        self.talk_and_verify(A, [B, C], seconds=2)
        # The server ends a chat call when one participant remains (§6.3.8.1 item 2): three are in it, so bob may leave.
        self.hangup(B)
        self.wait("bob left", lambda: self.call(B) is None, timeout=10)
        time.sleep(1)
        self.check("alice and client-c are still in the chat call after bob left",
                   (self.call(A) or {}).get("state") == "established" and (self.call(C) or {}).get("state") == "established")
        again = self.cmd(B, "rejoin", "chat")
        self.check("bob rejoins the chat call", again["state"] == "established" and again["type"] == "chat", call=again)
        self.talk_and_verify(B, [A, C], seconds=2)
        self.hangup(B)
        self.hangup(C)
        self.wait("the chat call ends with one participant left", lambda: self.call(A) is None, timeout=10)
        self.idle_everywhere([A, B, C])
        # The group list shows it, joined rather than called: it is a chat group of the user profile.
        doc = self.cmd(A, "group-document", self.CHAT)
        self.check("the chat group's document says chat", doc and doc["type"] == "chat", doc=doc)

    def s27_broadcast(self) -> None:
        # TS 24.379 §6.2.8.2: <broadcast-ind> in the INVITE; every member receives it as a broadcast call; a receiver's
        # floor request is denied (receive only, cause 5); the call ends with the initiator's transmission.
        if not self.needs("broadcast", "S27"):
            return
        call = self.cmd(A, "broadcast", GROUP)
        self.check("alice's broadcast call is established", call["state"] == "established" and call["broadcast"], call=call)
        invite = self.last_sent(A, "INVITE ") or ""
        self.check("the INVITE has <broadcast-ind> true", "<broadcast-ind>true</broadcast-ind>" in invite)
        for c in (B, C):
            got = self.established(c)
            self.check(f"{c} receives a broadcast group call", got["broadcast"] and got["group"] == GROUP, call=got)
        denied = self.cmd(B, "ptt", SPEECH[B], "1", timeout=30)
        self.check("bob, a receiver, is denied the floor", not denied.get("granted"), result=denied)
        self.check("bob is told the floor was denied (receive only)", any("denied cause 5" in e for e in self.call(B)["floor_events"]),
                   events=self.call(B)["floor_events"])
        before = {l: len(self.call(l)["bursts"]) for l in (B, C)}
        r = self.cmd(A, "ptt", SPEECH[A], "2", timeout=30)
        self.check("alice is granted the floor", r.get("granted"), result=r)
        # The server ends a broadcast call when the initiator's transmission ends.
        self.idle_everywhere([A, B, C])
        for l in (B, C):
            history = self.last_released(l) or {}
            got = [b for b in history.get("bursts", [])[before[l]:] if b["direction"] == "received"]
            self.check(f"{l} received alice's broadcast", any(b["frames"] >= 80 for b in got), bursts=[b["frames"] for b in got])
        self.check("the call ended with the transmission", (self.last_released(A) or {}).get("state") == "released")

    def s28_adhoc_criteria(self) -> None:
        # TS 24.379 §17.2.2.1.1 step 12: an ad hoc call by criteria (the users affiliated to the group); §17.2.6.1.1:
        # its participant list modified (client-c removed, then added again) and its criteria changed; §17.2.4.1.1 and
        # §17.2.5.1.1: bob leaves and rejoins by the session identity.
        call = self.cmd(A, "adhoc", "criteria", f"affiliated:{GROUP}")
        self.check("alice's ad hoc call by criteria is established", call["state"] == "established", call=call)
        invite = self.last_sent(A, "INVITE ") or ""
        self.check("the INVITE has the criteria and no resource list",
                   f"<call-participants-criterias>affiliated:{GROUP}</call-participants-criterias>" in invite
                   and "resource-lists+xml" not in invite)
        group = call.get("group") or ""
        for c in (B, C):
            got = self.established(c)
            self.check(f"{c} is called by the criteria", got["type"] == "adhoc" and got["group"] == group, call=got)
        self.talk_and_verify(A, [B, C], seconds=2)
        r = self.cmd(A, "adhoc-modify", "remove", MCPTT[C], ok=False)
        self.check("the removal of client-c is accepted", r.get("ok"), result=r)
        reinvite = self.last_sent(A, "INVITE ") or ""
        self.check("the re-INVITE names client-c with method BYE", f"{MCPTT[C]};method=BYE" in reinvite)
        try:
            self.wait("client-c leaves", lambda: self.call(C) is None, timeout=10)
        except Failed:
            pass
        self.check("client-c is removed from the call", self.call(C) is None)
        r = self.cmd(A, "adhoc-modify", "add", MCPTT[C], ok=False)
        self.check("adding client-c again is accepted", r.get("ok"), result=r)
        try:
            self.established(C)
        except Failed:
            pass
        self.check("client-c is in the call again", (self.call(C) or {}).get("state") == "established")
        r = self.cmd(A, "adhoc-modify", "criteria", f"member:{GROUP}", ok=False)
        self.check("the criteria change gets a final answer", r.get("ok") or "error" in r, result=r)
        reinvite = self.last_sent(A, "INVITE ") or ""
        self.check("the re-INVITE carries the new criteria and no list",
                   f"member:{GROUP}" in reinvite and "resource-lists+xml" not in reinvite.split("\r\n\r\n", 1)[-1])
        self.cmd(B, "adhoc-leave")
        self.wait("bob left", lambda: self.call(B) is None, timeout=10)
        r = self.cmd(B, "rejoin", "adhoc", ok=False, timeout=30)
        self.check("bob rejoins the ad hoc call by its session identity", r.get("ok") and r["result"]["group"] == group, result=r)
        if r.get("ok"):
            self.talk_and_verify(B, [A], seconds=2)
        self.cmd(A, "adhoc-release")
        self.idle_everywhere([A, B, C])

    def s29_floor_priority(self) -> None:
        # TS 24.380 §14.3.3: the floor priority offered (bob 90, alice 10, from the provisioning) and negotiated; §4.1.1.4
        # and the server's policy (bob may pre-empt at 75 or more): bob's request revokes alice, who releases
        # (§6.2.4.5.4) and sees bob take the floor.
        if not self.needs("priority", "S29"):
            return
        call = self.cmd(B, "group", GROUP)
        offer = self.last_sent(B, "INVITE ") or ""
        self.check("bob's offer has mc_priority 90", "mc_priority=90" in offer)
        self.check("bob's negotiated floor priority is 90", call.get("floor_priority") == 90, call=call)
        self.established(A)
        holder = threading.Thread(target=lambda: self.cmd(A, "ptt", SPEECH[A], "6", timeout=40))
        holder.start()
        self.wait("alice holds the floor", lambda: self.call(A).get("floor") == "HAS_PERMISSION", timeout=8)
        time.sleep(1)
        r = self.cmd(B, "ptt", SPEECH[B], "2", timeout=30)
        self.check("bob pre-empts alice and is granted the floor", r.get("granted"), result=r)
        holder.join()
        events = self.call(A)["floor_events"]
        self.check("alice's permission is revoked", any(e.startswith("revoked") for e in events), events=events)
        self.check("alice then sees bob take the floor", any(f"taken by {MCPTT[B]}" in e for e in events), events=events)
        self.hangup(B)
        self.idle_everywhere([A, B, C])
        # A lower priority request does not pre-empt: client-c (10) is denied while alice (10) talks.
        self.cmd(A, "group", GROUP)
        self.established(C)
        holder = threading.Thread(target=lambda: self.cmd(A, "ptt", SPEECH[A], "4", timeout=30))
        holder.start()
        self.wait("alice holds the floor", lambda: self.call(A).get("floor") == "HAS_PERMISSION", timeout=8)
        denied = self.cmd(C, "ptt", SPEECH[C], "1", timeout=30)
        self.check("client-c, of no higher priority, does not pre-empt", not denied.get("granted"), result=denied)
        holder.join()
        self.check("alice was not revoked", not any(e.startswith("revoked") for e in self.call(A)["floor_events"]))
        self.hangup(A)
        self.idle_everywhere([A, B, C])

    def regroups(self, client: str) -> dict:
        return self.cmd(client, "regroups")

    def s30_regroup(self) -> None:
        # TS 24.379 §16.2.1.1: alice regroups north (alice, bob) and south (client-c) with the preconfigured group;
        # §16.2.1.3: every member is told; a call on the regroup names the caller's constituent group (§10.1.1.2.1.1
        # step 14 d)) and reaches both groups; north is regrouped (148); §16.2.1.2 the removal frees it. On a protected
        # lab (TS 33.180 §7.3.11): every member holds the preconfigured group's GMK and keys the call with it, never the
        # regroup's own, and the speech arrives decrypted unchanged.
        if not self.needs("regroup", "S30"):
            return
        for c in self.devices:
            self.wait(f"{c} ready", lambda c=c: self.status(c)["phase"] == "ready", timeout=90)
        rg = "sip:operations-regroup-a1@mcx.test"
        r = self.cmd(B, "regroup", "create", rg, self.PRECONF, f"{self.NORTH},{self.SOUTH}")
        self.check("bob may not regroup (403, warning 160)", r["status"] == 403 and "160" in (r["warning"] or ""), result=r)
        r = self.cmd(A, "regroup", "create", rg, self.PRECONF, f"{self.NORTH},{self.SOUTH}")
        self.check("alice's regroup is created", r["status"] == 200, result=r)
        message = self.last_sent(A, "MESSAGE ", excluding="location-info+xml") or ""
        self.check("the request carries the regroup document", "application/vnd.3gpp.mcptt-regroup+xml" in message
                   and "<regroup-action>create</regroup-action>" in message and self.SOUTH in message)
        for c in (A, B, C):
            try:
                self.wait(f"{c} told of the regroup", lambda c=c: rg in self.regroups(c)["regroups"], timeout=15)
            except Failed:
                pass
            got = self.regroups(c)["regroups"].get(rg) or {}
            self.check(f"{c} is told of the regroup with both groups", set(got.get("groups", [])) == {self.NORTH, self.SOUTH}, got=got)
        refused = self.cmd(A, "group", self.NORTH, ok=False)
        self.check("a call on north, now regrouped, is refused (148)", not refused.get("ok") and "148" in refused.get("error", ""), result=refused)
        self.idle_everywhere([A, B, C])
        protected = bool(meta(self.name).get("protected"))
        gmks = {}
        if protected:
            for c in (A, B, C):
                try:
                    self.wait(f"{c} holds the GMK of {self.PRECONF}",
                              lambda c=c: self.PRECONF in self.cmd(c, "keys")["group_keys"], timeout=20)
                except Failed:
                    pass
                held = self.cmd(c, "keys")["group_keys"]
                gmks[c] = held.get(self.PRECONF)
                self.check(f"{c} obtained the preconfigured group's GMK on the notice, none of the regroup",
                           gmks[c] is not None and rg not in held, group_keys=held)
        call = self.cmd(A, "group", rg)
        self.check("alice's call on the regroup is established", call["state"] == "established", call=call)
        invite = self.last_sent(A, "INVITE ") or ""
        self.check("the INVITE names alice's constituent group (associated-group-id)",
                   f"<associated-group-id type=\"Normal\"><mcpttURI>{self.NORTH}</mcpttURI>" in invite)
        for c in (B, C):
            got = self.established(c)
            self.check(f"{c} is in the call on the regroup", got["group"] == rg, call=got)
        if protected:
            for c in (A, B, C):
                got = self.call(c)
                self.check(f"{c}'s speech on the regroup is protected under the GMK of {self.PRECONF}",
                           got.get("protected") is True and got.get("security_group") == self.PRECONF
                           and got.get("gmk_id") is not None and got.get("gmk_id") == gmks.get(c),
                           call={k: got.get(k) for k in ("protected", "security_group", "gmk_id")}, gmk=gmks.get(c))
        self.talk_and_verify(A, [B, C], seconds=2)
        self.talk_and_verify(C, [A, B], seconds=2)
        self.hangup(A)
        self.idle_everywhere([A, B, C])
        r = self.cmd(A, "regroup", "remove", rg)
        self.check("alice removes the regroup", r["status"] == 200, result=r)
        for c in (A, B, C):
            try:
                self.wait(f"{c} told of the removal", lambda c=c: rg not in self.regroups(c)["regroups"], timeout=15)
            except Failed:
                pass
            self.check(f"{c} forgets the regroup", rg not in self.regroups(c)["regroups"])
        call = self.cmd(A, "group", self.NORTH)
        self.check("north carries a call again", call["state"] == "established", call=call)
        self.established(B)
        self.hangup(A)
        self.idle_everywhere([A, B, C])

    def s31_temporary_group(self) -> None:
        # TS 24.481 §6.3.14.2: alice forms a temporary group of north and south at the GMS; the servers notify the
        # members; a group call on it reaches both groups; §6.3.15.2 the tear down.
        if not self.needs("regroup", "S31"):
            return
        for c in self.devices:
            self.wait(f"{c} ready", lambda c=c: self.status(c)["phase"] == "ready", timeout=90)
        tg = "sip:operations-temp-a1@mcx.test"
        doc = "temp-a1"
        r = self.cmd(B, "temporary-create", doc, tg, f"{self.NORTH},{self.SOUTH}")
        self.check("bob may not form a temporary group (403)", r["status"] == 403, result=r)
        r = self.cmd(A, "temporary-create", doc, tg, f"{self.NORTH},{self.SOUTH}")
        self.check("alice's temporary group is formed (200)", r["status"] == 200, result=r)
        for c in (A, B, C):
            try:
                self.wait(f"{c} told of the temporary group", lambda c=c: tg in self.regroups(c)["regroups"], timeout=20)
            except Failed:
                pass
            got = self.regroups(c)["regroups"].get(tg) or {}
            self.check(f"{c} is told of the temporary group", got.get("temporary") is True, got=got)
        d = self.cmd(A, "group-document", tg)
        self.check("the temporary group's document lists both constituents",
                   d and set(d["temporary_constituents"]) == {self.NORTH, self.SOUTH}, doc=d)
        call = self.cmd(A, "group", tg)
        self.check("alice's call on the temporary group is established", call["state"] == "established", call=call)
        for c in (B, C):
            got = self.established(c)
            self.check(f"{c} is in the call on the temporary group", got["group"] == tg, call=got)
        self.talk_and_verify(A, [B, C], seconds=2)
        self.hangup(A)
        self.idle_everywhere([A, B, C])
        r = self.cmd(A, "temporary-delete", doc)
        self.check("alice tears the temporary group down (200)", r["status"] == 200, result=r)
        for c in (A, B, C):
            try:
                self.wait(f"{c} told of the tear down", lambda c=c: tg not in self.regroups(c)["regroups"], timeout=20)
            except Failed:
                pass
            self.check(f"{c} forgets the temporary group", tg not in self.regroups(c)["regroups"])

    # MCVideo (TS 24.281, TS 24.581) on redroid: no camera there, so these check the signalling, transmission and
    # reception control, not pictures (tests/video.py checks the pictures on phones).

    def video(self, client: str) -> dict | None:
        return self.cmd(client, "video-status").get("active")

    def video_events(self, client: str) -> list:
        return (self.video(client) or {}).get("events") or []

    def video_idle(self, clients) -> None:
        for c in clients:
            self.wait(f"{c} has no video call", lambda c=c: self.video(c) is None, timeout=15)

    def video_hangup(self, client: str) -> None:
        if self.video(client):
            self.cmd(client, "video-hangup", ok=False)

    def v1_transmission_control(self) -> None:
        """TS 24.581 §6.2.4 and §6.2.5 with §11: the transmission ends by Transmission end request and its response
        (§6.2.4.5.3, §6.2.4.6.4), never Transmission Release; no counter reaches its limit; a receiver stops receiving
        (§6.2.5.5.3, T104); the transmission and reception priorities offered from the MCVideo user profile, negotiated
        and requested (§14.2.3, §14.3.3, §6.2.4.3.2; a lab made with --mcvideo-priority client-a=7:4); an implicit request
        with the group call setup (TS 24.281 §6.4) granted without a Transmission Request. On a lab made with --protected
        --xml-protection --integrity-protection, the MCVideo signalling is XML protected (TS 33.180 §9.3) with nothing refused."""
        m = meta(self.name)
        keys = {c: self.cmd(c, "keys")["xml_protection"] for c in (A, B)}
        xml = all((k["services"].get("mcvideo") or {}).get("confidentiality") and (k["services"].get("mcvideo") or {}).get("integrity")
                  for k in keys.values())
        if xml:
            self.check("MCVideo XML confidentiality and integrity required by the service configuration, both with an MCVideo CSK",
                       all(k["services"]["mcvideo"]["csk_id"] for k in keys.values()))
        call = self.cmd(A, "video-call", "sip:bob.mcvideo@mcx.test", timeout=30)
        self.check("a private video call with transmission control is established", call["state"] == "established", call=call)
        self.wait("bob's call is up", lambda: (v := self.video(B)) and v["state"] == "established")
        r = self.cmd(A, "video-transmit", "2", timeout=30)
        self.check("alice is granted the transmission", r.get("granted") is True, result=r)
        self.wait("alice's transmission ends with the end response", lambda: "transmission ended" in self.video_events(A))
        ev = self.video_events(B)
        self.check("bob is told alice transmits and receives it", "taken by sip:alice.mcvideo@mcx.test" in ev and "receiving" in ev, events=ev)
        a = self.video(A)
        self.check("alice's end request is answered (T101 stopped, no timeout), back to no permission",
                   a["transmission"] == "NO_PERMISSION" and not a.get("timeouts"), call=a)
        # Reception end while alice transmits.
        done = {}
        t = threading.Thread(target=lambda: done.update(r=self.cmd(A, "video-transmit", "4", timeout=40)))
        t.start()
        # Not the reception state: the permission of the first transmission outlasts its Idle (TS 24.581 §6.2.5).
        self.wait("bob receives alice's second transmission", lambda: (v := self.video(B)) and v["receiving"])
        r = self.cmd(B, "video-reception-end")
        self.check("bob sends a Media reception end request", r["sent"] is True)
        self.wait("bob's reception ends with the response (T104 stopped)", lambda: (v := self.video(B)) and v["reception"] == "TERMINATED")
        self.check("bob no longer receives, without a timeout", not self.video(B).get("timeouts"))
        t.join()
        self.cmd(A, "video-hangup")
        self.video_idle([A, B])
        # Implicit transmission request with the group call setup.
        call = self.cmd(A, "video-group", "implicit", timeout=30)
        got = self.wait("alice is granted without pressing Transmit", lambda: (v := self.video(A)) and v["transmission"] == "HAS_PERMISSION" and v)
        self.check("an implicit request in the group call's offer is granted (T100 of the implicit request stopped)",
                   not got.get("timeouts") and "granted" in " ".join(got["events"]), events=got["events"])
        if m.get("mcvideo_priority"):
            self.check("alice offered her profile priority 7 and the server capped it: the request carries the negotiated 4",
                       got.get("negotiated_priority") == 4 and got.get("request_priority") == 4,
                       negotiated=got.get("negotiated_priority"), request=got.get("request_priority"))
        self.cmd(A, "video-release")
        self.wait("the implicit transmission ends with the end response", lambda: "transmission ended" in self.video_events(A))
        self.check("the implicitly granted transmission ends", True)
        self.cmd(A, "video-hangup")
        self.video_idle([A, B])
        if xml:
            after = {c: self.cmd(c, "keys")["xml_protection"] for c in (A, B)}
            self.check("the calls' MCVideo signalling was encrypted, signed, verified and decrypted, nothing refused",
                       all(after[c]["encrypted"] > keys[c]["encrypted"] and after[c]["decrypted"] > keys[c]["decrypted"] and
                           after[c]["verified"] > keys[c]["verified"] and after[c]["refused"] == 0 and after[c]["not_sent"] == 0 for c in (A, B)),
                       before=keys, after=after)

    def v2_adhoc(self) -> None:
        """TS 24.281 §22: an ad hoc group video call to listed users (§22.2.2.1.1 step 11), the server naming the ad hoc
        group; bob leaves (§22.2.4.1.1) and re-joins at the session identity (§22.2.5.1.1); alice releases it for
        everyone (§22.2.3.1.1, Reason "User requested release"). Then emergency and imminent peril ad hoc group calls
        (§6.2.8.1.19, §6.2.8.1.23, <adhoc-emergency-ind>, <imminentperil-ind>) that bob receives as such. client-c, when the lab has the reference client, is the third participant."""
        # A third participant (client-c: the reference client or the redroid one), so that the call outlives bob's
        # leaving (TS 24.281 §6.3.8.1 item 2: a group call with one participant left is released).
        third = bool(meta(self.name).get("reference_clients")) or C in self.devices
        others = ["sip:bob.mcvideo@mcx.test"] + (["sip:client-c.mcvideo@mcx.test"] if third else [])
        android = [c for c in (A, B, C) if c in self.devices]
        call = self.cmd(A, "video-adhoc", *others, timeout=30)
        group = call["group"] or ""
        self.check("alice's ad hoc group video call is up, and the server names its ad hoc group",
                   call["state"] == "established" and call["session_type"] == "adhoc" and group.startswith("sip:"), call=call)
        b = self.wait("bob is in the ad hoc call", lambda: (v := self.video(B)) and v["state"] == "established" and v)
        self.check("bob's call is the same ad hoc group", b["session_type"] == "adhoc" and b["group"] == group, group=b["group"])
        self.wait("alice lists every participant", lambda: len((self.video(A) or {}).get("participants") or {}) == len(others) + 1)
        protected = bool(meta(self.name).get("protected"))
        if protected:
            # §22.2.2.1.1 2xx step 3, §22.2.2.1.2 step 8 (TS 33.180 §5.7, §7.3): the media under the GMK of the
            # preconfigured group the server names in <preconfigured-group-id>.
            for c in [x for x in (A, B) if x in self.devices]:
                v = self.video(c) or {}
                self.check(f"{c}'s ad hoc video is protected under the GMK of {ADHOC_SECURITY}",
                           v.get("protected") is True and v.get("security_group") == ADHOC_SECURITY and v.get("gmk_id"),
                           call={k: v.get(k) for k in ("protected", "security_group", "gmk_id")})
        seen = (self.video(B) or {}).get("pictures_received") or 0
        r = self.cmd(A, "video-transmit", "2", timeout=30)
        self.check("alice transmits in the ad hoc call (transmission control under the CSK on a protected lab)", r.get("granted") is True, result=r)
        # A camera that sends pictures (a phone; redroid has none, its transmissions carry no picture): bob decodes them
        # under the preconfigured group's GMK.
        if protected and (r.get("pictures") or 0) > 0:
            self.wait("bob decodes alice's protected ad hoc video",
                      lambda: ((self.video(B) or {}).get("pictures_received") or 0) > seen, timeout=10)
            self.check("bob decodes alice's protected ad hoc video", True)
        self.cmd(B, "video-hangup")
        rejoin = self.cmd(B, "video-rejoinable")
        self.check("bob leaves; the ad hoc session can be re-joined", rejoin["type"] == "adhoc" and rejoin["group"] == group, rejoin=rejoin)
        self.wait("alice sees bob leave", lambda: (self.video(A) or {}).get("participants", {}).get("sip:bob.mcvideo@mcx.test") != "connected")
        again = self.cmd(B, "video-rejoin", timeout=30)
        self.check("bob re-joins the ad hoc session at its identity", again["state"] == "established" and again["group"] == group, call=again)
        self.wait("alice sees bob back", lambda: (self.video(A) or {}).get("participants", {}).get("sip:bob.mcvideo@mcx.test") == "connected")
        self.cmd(A, "video-adhoc-release")
        self.video_idle([A])
        released = self.cmd(A, "video-status")["history"][-1]
        self.check("alice releases the ad hoc call (BYE with Reason \"User requested release\")",
                   released["reason"] == "released for everyone", reason=released["reason"])
        # TS 24.379 clause 6.3.3.2.4 3A), which the OpenMCS MCVideo server applies to MCVideo too: an authorised user's
        # BYE with the Reason "User requested release" releases the ad hoc call for every participant (clause 6.3.3.1.5),
        # whatever the release policy of clause 6.3.8.1 says.
        self.video_idle(android)
        self.check("the MCVideo server releases the ad hoc call for the others (clause 6.3.3.2.4 3A))", True)
        if not meta(self.name).get("priority"):
            return
        for level in ("emergency", "imminent"):
            call = self.cmd(A, "video-adhoc", *others, level, timeout=30)
            self.check(f"an {level} ad hoc group video call is up as one", call["state"] == "established" and call["priority"] == level, call=call)
            self.wait(f"bob's ad hoc call shows {level}", lambda level=level: (v := self.video(B)) and v["priority"] == level)
            self.check(f"bob receives the {level} ad hoc group call as such", True)
            # The OpenMCS server's ad hoc re-INVITE changes the participants only (adhoc_modify), not the priority:
            # the emergency ends with the call (TS 24.281 clause 6.2.8.1.25).
            self.cmd(A, "video-adhoc-release")
            self.video_idle([A])
            self.video_hangup(B)
            self.video_idle(android)

    def v3_priority_extras(self) -> None:
        """On a lab made with --priority: an authorised user cancels another user's emergency alert with the emergency
        in a call (TS 24.281 §6.2.8.1.14 step 3: <alert-ind> "false", <originated-by>); a group's imminent peril state
        cancelled without a call (§9.2.5.2.1, MESSAGE with <imminentperil-ind> "false")."""
        if not meta(self.name).get("priority"):
            print("  [SKIP] needs a lab made with --priority"); return
        self.cmd(B, "video-alert", "on", "48.85", "2.35")
        self.wait("alice receives bob's video alert", lambda: "sip:bob.mcvideo@mcx.test" in self.cmd(A, "video-alerts"))
        self.cmd(A, "video-group", "emergency", timeout=30)
        self.wait("bob's call shows the emergency", lambda: (v := self.video(B)) and v["priority"] == "emergency")
        self.cmd(A, "video-emergency", "off", "alert=sip:bob.mcvideo@mcx.test")
        self.check("alice cancels the emergency and bob's alert with it", self.video(A)["priority"] == "normal" and
                   "sip:bob.mcvideo@mcx.test" not in self.cmd(A, "video-alerts"))
        self.wait("bob's own alert is cancelled", lambda: not self.cmd(B, "video-status").get("alerting"))
        self.check("bob is told his alert was cancelled", True)
        self.cmd(A, "video-hangup")
        self.video_idle([A, B])
        self.cmd(A, "video-group", "imminent", timeout=30)
        self.wait("bob's call shows imminent peril", lambda: (v := self.video(B)) and v["priority"] == "imminent")
        self.cmd(A, "video-hangup")
        self.video_idle([A, B])
        r = self.cmd(A, "video-imminent-cancel", ok=False)
        self.check("alice cancels the group's imminent peril without a call (MVIG 1 on the 2xx)",
                   r.get("ok") and r["result"]["state"] == "MVIG 1: no-imminent-peril", reply=r)

    def v4_settings_and_gdd(self) -> None:
        """TS 24.281 §7.2.3: the MCVideo settings-only PUBLISH, then its modification (SIP-If-Match); §8.2.1.6: the group
        dynamic data subscription of the group: its members and their clients, the call ongoing during a group call (a
        re-subscription brings the full state), and the de-subscription."""
        self.check("alice publishes her MCVideo service settings", self.cmd(A, "video-settings-publish")["status"] == 200)
        self.check("and publishes them again, as a modification", self.cmd(A, "video-settings-publish")["status"] == 200)
        self.check("alice subscribes to the group's dynamic data", self.cmd(A, "video-gdd-subscribe", GROUP)["status"] == 200)
        gdd = lambda: self.cmd(A, "video-gdd", GROUP).get(GROUP)
        got = self.wait("the group's dynamic data", lambda: (d := gdd()) and d)
        ids = {m["id"] for m in got["members"]}
        self.check("it lists alice and bob with their clients", {"sip:alice.mcvideo@mcx.test", "sip:bob.mcvideo@mcx.test"} <= ids and
                   all(m["clients"] for m in got["members"]), members=got["members"])
        self.cmd(B, "video-group", timeout=30)
        self.wait("alice's call is up", lambda: (v := self.video(A)) and v["state"] == "established")
        self.cmd(A, "video-gdd-resubscribe", GROUP)
        self.wait("the group's call is ongoing", lambda: (d := gdd()) and d.get("call_ongoing") is True, timeout=10)
        self.check("during bob's group call the dynamic data says a call is ongoing", True)
        self.cmd(B, "video-hangup")
        self.video_idle([A, B])
        self.check("alice ends her subscription", self.cmd(A, "video-gdd-unsubscribe", GROUP)["status"] == 200)

    def v5_kms(self) -> None:
        """On a --protected lab: a private video call's PCK keyed to the KMS of the called user from the MCVideo user
        profile's <PrivateCallKMSURI> (TS 24.281 §6.2.8.3.9 1) a)); a PCK naming another receiver KMS is answered 488
        with a KMS Redirect Response, and the call is keyed again to the receiver KMS it lists (TS 33.180 §5.2.8.2.5)."""
        if not self.protected:
            print("  [SKIP] needs a lab made with --protected"); return
        call = self.cmd(A, "video-call", "sip:bob.mcvideo@mcx.test", timeout=30)
        self.check("the PCK is keyed to bob's KMS from alice's user profile", call["state"] == "established" and call.get("protected") and
                   call.get("kms_source") == "user-profile" and call.get("kms_uri"), call={k: call.get(k) for k in ("state", "kms_uri", "kms_source")})
        self.cmd(A, "video-hangup")
        self.video_idle([A, B])
        self.cmd(A, "video-pck-kms", "https://kms-elsewhere.mcx.test")
        call = self.cmd(A, "video-call", "sip:bob.mcvideo@mcx.test", timeout=30)
        krr = call.get("krr") or {}
        self.check("a PCK for another KMS gets a KMS Redirect Response naming bob's KMS", krr.get("receiver_kms") == "https://kms-elsewhere.mcx.test"
                   and krr.get("receiver_list") == [call.get("kms_uri")], krr=krr)
        self.check("the call is keyed again to that KMS and set up", call["state"] == "established" and call.get("kms_source") == "kms-redirect")
        self.wait("bob's protected call is up", lambda: (v := self.video(B)) and v["state"] == "established" and v.get("pck_id") == call.get("pck_id"))
        self.check("bob holds the PCK of the redirected call", True)
        self.cmd(A, "video-hangup")
        self.video_idle([A, B])

    def v6_affiliation(self) -> None:
        """TS 24.281 §8.2.1.2: de-affiliation from one MCVideo group (video-deaffiliate <group>; the last group: Expires 0
        and no PIDF, step 4) and affiliation again; §8.2.1.3: this user's own MCVideo affiliation subscribed to; §8.2.1.4:
        a negotiated-mode request (MESSAGE with the MCVideo affiliation command) to bob, who accepts it for the group
        named (§8.2.1.5, video-affiliation-accept <group>); the server passes it on when alice has the right
        (--fixture-arg=--remote-affiliation)."""
        alice, bob = "sip:alice.mcvideo@mcx.test", "sip:bob.mcvideo@mcx.test"
        video_groups = lambda c: self.status(c)["mcvideo"]["affiliations"]
        self.check("alice is affiliated to the MCVideo group", video_groups(A).get(GROUP) == "affiliated", groups=video_groups(A))
        r = self.cmd(A, "video-deaffiliate", GROUP, timeout=30)
        self.check("alice de-affiliates from that one group", r["affiliations"].get(GROUP) != "affiliated" and GROUP not in r["wanted_groups"], result=r)
        publish = self.last_sent(A, "PUBLISH sip:mcvideo", "Event: presence") or ""
        self.check("the PUBLISH has Expires 0 and names no group (§8.2.1.2 step 4)", "Expires: 0" in publish and f'group="{GROUP}"' not in publish)
        r = self.cmd(A, "video-deaffiliate", GROUP, ok=False)
        self.check("de-affiliating again is refused: not affiliated", not r.get("ok") and "not affiliated" in (r.get("error") or ""), reply=r)
        r = self.cmd(A, "video-affiliate", GROUP, timeout=30)
        self.check("alice affiliates to the group again", r["affiliations"].get(GROUP) == "affiliated", result=r)
        publish = self.last_sent(A, "PUBLISH sip:mcvideo", "Event: presence") or ""
        # On a protected lab the trace holds the bodies as sent, encrypted: their content is checked unprotected only.
        self.check("the PUBLISH carries the MCVideo PIDF" + ("" if self.protected else " naming the group"),
                   "Expires: 4294967295" in publish and "application/pidf+xml" in publish and
                   (self.protected or (GROUP in publish and "urn:3gpp:ns:mcvideoPresInfo" in publish)))
        r = self.cmd(A, "video-affiliation-subscribe", alice)
        self.check("alice's subscription to her own MCVideo affiliation is accepted", r["status"] == 200, result=r)
        groups = lambda: [g for v in (self.cmd(A, "video-procedures")["target_affiliations"].get(alice) or {}).get("clients", {}).values()
                          for g, st in v.items() if st == "affiliated"]
        try:
            self.wait("alice's own MCVideo affiliation notified", lambda: GROUP in groups(), timeout=15)
            ok = True
        except Failed:
            ok = False
        self.check("the notification lists alice's client affiliated to the group", ok, target=self.cmd(A, "video-procedures")["target_affiliations"])
        self.cmd(A, "video-affiliation-unsubscribe", alice)
        # With --fixture-arg=--remote-affiliation alice may change bob's affiliation: the server relays her negotiated-
        # mode request to bob (TS 24.281 §8.2.2.2.8), naming her in <mcvideo-calling-user-id>.
        rights = "--remote-affiliation" in (self.meta.get("fixture_args") or [])
        r = self.cmd(A, "video-affiliate-remote", bob, GROUP, "deaffiliate", "negotiated")
        self.check("the negotiated-mode MESSAGE gets " + ("a 2xx (relayed to bob)" if rights else "a final answer"),
                   (200 <= r["status"] < 300) if rights else r["status"] >= 200, result=r)
        message = self.last_sent(A, "MESSAGE sip:mcvideo", excluding="location-info+xml") or ""
        self.check("the MESSAGE carries the MCVideo affiliation command" + ("" if self.protected else " naming bob"),
                   "application/vnd.3gpp.mcvideo-affiliation-command+xml" in message and
                   (self.protected or ("<de-affiliate><group>" in message and bob in message)), message=message[-1200:])
        if rights:
            try:
                pending = self.wait("bob's request", lambda: self.cmd(B, "video-procedures")["affiliation_command"], timeout=15)
            except Failed:
                pending = None
            self.check("bob gets alice's request", bool(pending) and pending["from"] == alice, request=pending)
        else:
            time.sleep(2)
            pending = self.cmd(B, "video-procedures")["affiliation_command"]
        if pending is None:
            self.check("bob got no request" + (" (server without --remote-affiliation rights)" if not rights else ""), not rights)
        else:
            r = self.cmd(B, "video-affiliation-accept", GROUP, timeout=30)
            self.check("bob accepts it for the group and de-affiliates", r["last_affiliation_answer"] == "accepted" and
                       r["affiliations"].get(GROUP) != "affiliated", result=r)
            self.cmd(B, "video-affiliate", GROUP, timeout=30)
        r = self.cmd(B, "video-affiliation-accept", ok=False)
        self.check("with no request pending, video-affiliation-accept is refused", not r.get("ok"), reply=r)
        self.check("alice and bob are affiliated to the MCVideo group at the end",
                   video_groups(A).get(GROUP) == "affiliated" and video_groups(B).get(GROUP) == "affiliated")

    # MCVideo functional alias binding and remote group selection (the rights of the fixture's --mcvideo), and the MCVideo
    # pre-established session (a lab made with --mcvideo-pre-established).

    def v7_alias_binding(self) -> None:
        """TS 24.281 §20.4.2.1: bob, with <allow-functional-alias-binding-with-group>, binds his MCVideo alias to the group
        (§20.4.2.1.2) and unbinds it (§20.4.2.1.3), as the server's MV-FA-07; another alias while one is bound is refused
        (warning 178); alice, without the right, sends nothing."""
        alias, other = "sip:control-room.alias@mcx.test", "sip:patrol-car-12-camera.alias@mcx.test"
        active = lambda c, a: a in (self.cmd(c, "mcvideo-fa", "use", "none")["active"] or [])
        try:
            for a in (alias, other):
                self.cmd(B, "mcvideo-fa", "activate", a)
                self.wait(f"bob's {a} is active", lambda a=a: active(B, a))
            r = self.cmd(B, "mcvideo-fa", "bind", alias, GROUP)
            self.check("bob binds his alias to the group", r["status"] == 200, result=r)
            sent = self.last_sent(B, "MESSAGE sip:mcvideo") or ""
            self.check("the binding MESSAGE goes to the MCVideo PSI" + ("" if self.protected else " with the alias and the group"),
                       bool(sent) and (self.protected or ("fa-group-binding-req" in sent and alias in sent and GROUP in sent)), message=sent[-1200:])
            r = self.cmd(B, "mcvideo-fa", "bind", other, GROUP, ok=False)
            self.check("another alias is refused while one is bound (warning 178)", not r.get("ok") and "403" in r["error"] and "178" in r["error"], reply=r)
            r = self.cmd(B, "mcvideo-fa", "unbind", alias, GROUP)
            self.check("bob unbinds his alias", r["status"] == 200, result=r)
            r = self.cmd(A, "mcvideo-fa", "bind", alias, GROUP, ok=False)
            self.check("alice, without the right, sends no binding", not r.get("ok") and not self.last_sent(A, "MESSAGE sip:mcvideo", "fa-group-binding"), reply=r)
        finally:
            for a in (alias, other):
                self.cmd(B, "mcvideo-fa", "deactivate", a, ok=False)

    def v8_remote_group_selection(self) -> None:
        """TS 24.281 §9.2.4, as the server's MV-SG-01 to MV-SG-03: alice changes bob's selected group to one he is not
        affiliated to: he affiliates, selects it and reports success; his next call is on it; she changes it back. bob,
        without a <RemoteGroupSelectionURIList>, sends no request."""
        field = "sip:video-field@mcx.test"
        bob = "sip:bob.mcvideo@mcx.test"
        selection = lambda c: self.cmd(c, "video-selection")
        outcome = lambda c, key, group: (o := selection(c)[key]) and o["outcome"] == "success" and o["target"] in (group, None) and o
        if selection(B)["selected_group"] != GROUP:
            self.cmd(B, "video-select", GROUP)
        try:
            r = self.cmd(A, "video-remote-select", bob, field, timeout=30)
            self.check("alice's request for bob is accepted", r["status"] == 200, result=r)
            self.wait("bob's selected group is changed", lambda: selection(B)["selected_group"] == field, timeout=20)
            self.check("bob handled the request with success", bool(outcome(B, "handled", field)), selection=selection(B))
            self.check("bob is affiliated to the new group", self.status(B)["mcvideo"]["affiliations"].get(field) == "affiliated",
                       groups=self.status(B)["mcvideo"]["affiliations"])
            first = self.wait("alice is told of the success", lambda: outcome(A, "outcome", field))
            self.cmd(A, "video-affiliate", field, timeout=30)
            call = self.cmd(B, "video-group", timeout=30)
            self.check("bob's next group call is on it", call["state"] == "established" and call["group"] == field, call=call)
            self.wait("alice is in bob's call", lambda: (v := self.video(A)) and v["state"] == "established" and v["group"] == field)
            self.cmd(B, "video-hangup")
            self.video_hangup(A)
            self.video_idle([A, B])
            self.cmd(A, "video-remote-select", bob, GROUP, timeout=30)
            self.wait("bob's selected group is changed back", lambda: selection(B)["selected_group"] == GROUP, timeout=20)
            self.wait("alice is told again", lambda: (o := selection(A)["outcome"]) and o["at"] != first["at"] and o["outcome"] == "success")
            self.check("the change back succeeds", True)
            r = self.cmd(B, "video-remote-select", "sip:alice.mcvideo@mcx.test", field, ok=False)
            self.check("bob, without the right, sends no request", not r.get("ok") and selection(A)["selected_group"] != field, reply=r)
        finally:
            for c in (A, B):
                self.cmd(c, "video-deaffiliate", field, ok=False, timeout=30)

    def video_pre(self, client: str) -> dict:
        return self.cmd(client, "video-pre-session") or {}

    def video_pre_establish(self, client: str) -> dict:
        p = self.video_pre(client)
        if p.get("state") != "established":
            p = self.cmd(client, "video-pre-establish", timeout=30)
        self.check(f"{client}'s MCVideo pre-established session is established", p["state"] == "established" and p["usable"], pre=p)
        return p

    def video_pre_free(self, client: str, what: str) -> dict:
        return self.wait(what, lambda: (p := self.video_pre(client)) and p.get("usable") and p, timeout=20)

    def v9_pre_session_ambient(self) -> None:
        """TS 24.281 §8 and §15.2.2: alice's ambient viewing calls over her pre-established session by REFER (§15.2.2.1),
        left by REFER "BYE" (§15.2.2.3), the session kept; bob, with a session of his own, gets an INVITE with Replaces
        naming it (RFC 3891), which is made again after the call; a private call stays on demand."""
        if not self.needs("mcvideo_pre_established", "V9"):
            return
        bob = "sip:bob.mcvideo@mcx.test"
        p = self.video_pre_establish(A)
        for kind in ("remote", "local"):
            call = self.cmd(A, "video-ambient", bob, *(["local"] if kind == "local" else []), timeout=30)
            self.check(f"alice's {kind}-init ambient viewing call goes over her session",
                       call["state"] == "established" and call["pre_established"] and call["ambient_type"] == f"{kind}-init", call=call)
            b = self.wait("bob is in it", lambda: (v := self.video(B)) and v["state"] == "established" and v)
            self.check("bob's call is on demand", not b["pre_established"] and b["ambient_type"] == f"{kind}-init", call=b)
            talker = B if kind == "remote" else A
            self.wait(f"{talker} transmits by the implicit request", lambda: (self.video(talker) or {}).get("transmission") == "HAS_PERMISSION")
            # local-init: the viewing user has the release capability or alice has (annex D.3), as the server says.
            self.cmd(A if call["may_release"] else B, "video-hangup")
            self.video_idle([A, B])
            q = self.video_pre_free(A, "alice's session free again")
            self.check("alice's session stays after the call", q["call_id"] == p["call_id"], pre=q)
        call = self.cmd(A, "video-call", bob, timeout=30)
        self.check("a private call is on demand", call["state"] == "established" and not call["pre_established"], call=call)
        self.cmd(A, "video-hangup")
        self.video_idle([A, B])
        before = self.video_pre_establish(B)
        self.cmd(A, "video-ambient", bob, timeout=30)
        b = self.wait("bob is in alice's call", lambda: (v := self.video(B)) and v["state"] == "established" and v)
        self.wait("the call replaced bob's session", lambda: self.video_pre(B)["state"] == "replaced")
        self.check("bob's call came by an INVITE, not over his session", not b["pre_established"], call=b)
        self.cmd(A, "video-hangup")
        self.video_idle([A, B])
        after = self.video_pre_free(B, "bob's session made again")
        self.check("bob's session is a new one", after["call_id"] != before["call_id"] and after["reestablished"] >= 1, pre=after)
        for c in (A, B):
            r = self.cmd(c, "video-pre-release", timeout=30)
            self.check(f"{c} releases the session", r["state"] == "released", pre=r)

    def v10_pre_session_adhoc(self) -> None:
        """TS 24.281 §22.2.2.2: alice's ad hoc group video call over her pre-established session by REFER (§22.2.2.2.1);
        bob, with a session, is invited to a normal call by re-INVITE in it (§22.2.2.2.2; mcvideo.pre_session_adhoc_reinvite); alice
        releases the call for everyone by REFER (§22.2.3.2.1). With --priority, an emergency one, whose priority the
        server's re-INVITE grants (§6.2.8.1.24). A call the network ends takes bob's session with it."""
        if not self.needs("mcvideo_pre_established", "V10"):
            return
        others = ["sip:bob.mcvideo@mcx.test", "sip:client-c.mcvideo@mcx.test"]
        for level in ["normal"] + (["emergency"] if self.meta.get("priority") else []):
            self.video_pre_establish(A)
            self.video_pre_establish(B)
            call = self.cmd(A, "video-adhoc", *others, *([level] if level != "normal" else []), timeout=30)
            self.check(f"alice's {level} ad hoc call goes over her session", call["state"] == "established" and call["pre_established"]
                       and (call["group"] or "").startswith("sip:") and call["priority"] == level, call=call)
            b = self.wait("bob is in the ad hoc call", lambda: (v := self.video(B)) and v["state"] == "established" and v)
            # §6.3.2.2.6.1 1): an emergency call is not offered over the session.
            self.check("bob's call came by re-INVITE in his session" if level == "normal" else "bob's emergency call came on demand",
                       b["pre_established"] == (level == "normal") and b["session_type"] == "adhoc" and b["priority"] == level, call=b)
            if level == "emergency":
                self.wait("the re-INVITE grants the emergency (MVEAGC 3)", lambda: "MVEAGC 3" in json.dumps((self.video(A) or {}).get("states")))
            r = self.cmd(A, "video-transmit", "2", timeout=30)
            self.check("alice transmits on the session's ports", r.get("granted") is True, result=r)
            self.wait("bob is told alice transmits", lambda: "taken by sip:alice.mcvideo@mcx.test" in self.video_events(B))
            self.cmd(A, "video-adhoc-release")
            self.video_idle([A, B])
            self.video_pre_free(A, "alice's session free again")
            self.check("alice's session stays after the call", True)
        for c in (A, B):
            self.cmd(c, "video-pre-release", ok=False, timeout=30)

    # Phase 6: location rules, group geographic areas and SEAL location reporting, on a lab made with
    # --location --functional-alias --location-rules (androidlab.location_rules: the areas below).
    HOME = ("48.0", "2.0")              # where every client starts (the fixture's positions)
    ALIAS_AREA = ("48.03", "1.97")      # RULES_ALIAS_AREA: incident-commander activated inside
    RULE_AREA = ("48.03", "2.03")       # RULES_AFFILIATION_AREA: alice's group left inside, affiliated on leaving
    OUTSIDE = ("48.2", "2.0")           # outside the group's mandatory area RULES_MANDATORY_AREA
    GROUP_AREA = ("48.02", "2.02")      # the server's group geographic area (6.3.2.4 notices)
    HAZARD = ("48.05", "2.05")          # the server's emergency alert area

    def rules(self, client: str = A) -> dict:
        return self.cmd(client, "location-rules")

    def move(self, client: str, where) -> None:
        self.cmd(client, "location-position", *where)

    def rules_home(self) -> dict:
        """alice at home with her rules read (the first position only places her: no area is crossed)."""
        r = self.wait("alice's location rules read", lambda: (x := self.rules(A)) and x["mcptt"]["loaded"] and x["mcdata"]["loaded"] and x, timeout=30)
        self.move(A, self.HOME)
        time.sleep(2)
        return r

    def affiliated(self, client: str, service: str) -> bool:
        return self.status(client)[service]["affiliations"].get(GROUP) == "affiliated"

    def s40_location_aliases(self) -> None:
        """TS 24.379 9A.2.1.4 and TS 24.282 22.2.1.4: entering the area of incident-commander's
        <LocationCriteriaForActivation> activates it on MCPTT and MCData (9A.2.1.2 / 22.2.1.2), leaving the area of its
        <LocationCriteriaForDeactivation> deactivates it; meanwhile the profile's lock refuses the user's deactivation."""
        r = self.rules_home()
        ic = next((a for a in r["mcptt"]["functional_aliases"] if a.startswith("sip:incident-commander.")), None)
        icd = next((a for a in r["mcdata"]["functional_aliases"] if a.startswith("sip:incident-commander.")), None)
        if not self.check("alice's MCPTT and MCData profiles give incident-commander location criteria", ic is not None and icd is not None, rules=r):
            return
        self.release_aliases([A])
        try:
            self.move(A, self.ALIAS_AREA)
            got = self.wait("incident-commander active on MCPTT and MCData", lambda: (x := self.rules(A)) and ic in x["mcptt"]["active_aliases"] and icd in x["mcdata"]["active_aliases"] and x, timeout=20)
            self.check("entering the area activates incident-commander on MCPTT and MCData", True)
            self.check("the app says it was activated by location", ic in got["mcptt"]["aliases_by_location"] and icd in got["mcdata"]["aliases_by_location"])
            refused = self.cmd(A, "fa", "deactivate", ic, ok=False)
            self.check("the user's deactivation is refused while the location criterion holds it (9A.2.1.2)", not refused["ok"] and "not allowed" in refused["error"], reply=refused)
            self.move(A, self.HOME)
            self.wait("incident-commander inactive", lambda: (x := self.rules(A)) and ic not in x["mcptt"]["active_aliases"] and icd not in x["mcdata"]["active_aliases"], timeout=20)
            self.check("leaving the area deactivates it on both services", True)
        finally:
            self.move(A, self.HOME)

    def s41_rules_affiliation(self) -> None:
        """TS 24.379 9.2.1.7.2 and TS 24.282 8.2.6.2: alice's <RulesForDeaffiliation> (entering the rule area) leaves her
        group on MCPTT and MCData (9.2.1.2 / 8.2.2), her <RulesForAffiliation> (leaving it) affiliates again; while that
        rule holds the group, the profile's <manual-deaffiliation-not-allowed-if-affiliation-rules-are-met> refuses
        her de-affiliation."""
        r = self.rules_home()
        self.check("alice's profiles carry the affiliation rules", r["mcptt"]["affiliation_rules"] == 2 and r["mcdata"]["affiliation_rules"] == 2
                   and GROUP in r["mcptt"]["locked"], rules=r)
        try:
            self.move(A, self.RULE_AREA)
            self.wait("alice leaves the group on both services", lambda: not self.affiliated(A, "mcptt") and not self.affiliated(A, "mcdata"), timeout=30)
            self.check("entering the area de-affiliates alice from the group (MCPTT and MCData)", True)
            # Not affiliated, so a group call of bob's does not reach her.
            self.cmd(B, "group", GROUP, timeout=30)
            self.established(B)
            time.sleep(3)
            self.check("bob's group call does not reach alice meanwhile", self.call(A) is None)
            self.hangup(B)
            self.idle_everywhere([A, B])
            self.move(A, self.HOME)
            self.wait("alice affiliated again on both services", lambda: self.affiliated(A, "mcptt") and self.affiliated(A, "mcdata"), timeout=30)
            got = self.rules(A)
            self.check("leaving the area affiliates her again, by the rule", GROUP in got["mcptt"]["rule_affiliated"], rules=got["mcptt"])
            refused = self.cmd(A, "deaffiliate", GROUP, ok=False)
            self.check("her de-affiliation is refused while the rule holds the group (9.2.1.2)", not refused["ok"] and "not allowed" in refused["error"], reply=refused)
            self.check("and she stays affiliated", self.affiliated(A, "mcptt"))
        finally:
            self.move(A, self.HOME)
            self.wait("alice affiliated", lambda: self.affiliated(A, "mcptt") and self.affiliated(A, "mcdata"), timeout=30)

    def s42_group_mandatory_area(self) -> None:
        """TS 24.379 9.2.1.7.3: outside the group's <mandatory-geographic-area> alice de-affiliates; there an affiliation
        is refused; back inside she affiliates again."""
        r = self.rules_home()
        self.check("the app read the group's geographic area", GROUP in r["mcptt"]["group_areas"], rules=r["mcptt"])
        try:
            self.move(A, self.OUTSIDE)
            self.wait("alice leaves the group", lambda: not self.affiliated(A, "mcptt"), timeout=30)
            got = self.rules(A)
            self.check("outside the mandatory area alice de-affiliates", GROUP in got["mcptt"]["area_left"], rules=got["mcptt"])
            refused = self.cmd(A, "affiliate", GROUP, ok=False)
            self.check("an affiliation outside the area is refused", not refused["ok"] and "outside" in refused["error"], reply=refused)
            self.move(A, self.HOME)
            self.wait("alice affiliated again", lambda: self.affiliated(A, "mcptt"), timeout=30)
            self.check("back inside she affiliates again", GROUP not in self.rules(A)["mcptt"]["area_left"])
        finally:
            self.move(A, self.HOME)
            self.wait("alice affiliated", lambda: self.affiliated(A, "mcptt"), timeout=30)

    def s43_group_geographic_area(self) -> None:
        """TS 24.379 12.1.1.4 and TS 24.282 16.2.1.4: the server's notice of leaving the group geographic area
        (<group-geo-area-ind> false, <associated-group-id>) de-affiliates alice from that group, on MCPTT and MCData;
        the notice of entering it affiliates her again."""
        self.rules_home()
        since = lambda t: [n for n in self.alerts(A)["notices"] if not n["alert_area"] and n["at"] >= t]
        try:
            t0 = time.time() * 1000
            self.move(A, self.GROUP_AREA)
            got = self.wait("the notices of entering the group area", lambda: (x := since(t0)) and {n["service"] for n in x if n["entered"]} >= {"mcptt", "mcdata"} and x, timeout=30)
            self.check("alice is told she entered the group's area, on MCPTT and MCData, naming the group",
                       all(n["group"] for n in got), notices=got)
            self.check("she stays affiliated", self.affiliated(A, "mcptt") and self.affiliated(A, "mcdata"))
            t1 = time.time() * 1000
            self.move(A, self.HOME)
            got = self.wait("the notices of leaving it", lambda: (x := since(t1)) and {n["service"] for n in x if not n["entered"]} >= {"mcptt", "mcdata"} and x, timeout=30)
            self.check("the notices of leaving name the group", all(n["group"] == GROUP for n in got if not n["entered"]), notices=got)
            self.wait("alice de-affiliated on both services", lambda: not self.affiliated(A, "mcptt") and not self.affiliated(A, "mcdata"), timeout=30)
            self.check("leaving the area de-affiliates her from the group (MCPTT and MCData)", True)
            self.move(A, self.GROUP_AREA)
            self.wait("alice affiliated again on both services", lambda: self.affiliated(A, "mcptt") and self.affiliated(A, "mcdata"), timeout=30)
            self.check("entering it again affiliates her again", True)
        finally:
            # Back home the notice of leaving de-affiliates her again: she affiliates by hand (9.2.1.2, 8.2.2).
            self.move(A, self.HOME)
            time.sleep(6)
            for service in ("mcptt", "mcdata"):
                if not self.affiliated(A, service):
                    self.cmd(A, "affiliate", GROUP, service, ok=False)
            self.wait("alice affiliated", lambda: self.affiliated(A, "mcptt") and self.affiliated(A, "mcdata"), timeout=30)

    def s44_emergency_alert_area(self) -> None:
        """TS 24.379 12.1.1.6 (TS 37.579-2 6.6.4): on the server's notice of entering an emergency alert area the phone
        raises the alert itself, with no user request; the notice of leaving does not cancel it."""
        self.rules_home()
        t0 = time.time() * 1000
        try:
            self.move(A, self.HAZARD)
            notice = self.wait("alice's notice", lambda: next((n for n in self.alerts(A)["notices"] if n["at"] >= t0 and n["alert_area"] and n["entered"] and n["service"] == "mcptt"), None), timeout=30)
            self.check("the MCPTT notice of entering the emergency alert area", notice is not None)
            own = self.wait("the automatic alert", lambda: (x := self.alerts(A)["own"]) and "mcptt" in x and x, timeout=15)
            self.check("alice's alert is raised automatically on MCPTT, on the selected group (12.1.1.6 1)a)ii))", own["mcptt"] == [GROUP], own=own)
            got = self.wait("bob receives it", lambda: self.alert_from(B, "alice"))
            self.check("bob receives the automatic alert with alice's position", got is not None and abs(got["lat"] - 48.05) < 0.001)
            t1 = time.time() * 1000
            self.move(A, self.HOME)
            self.wait("the notice of leaving", lambda: next((n for n in self.alerts(A)["notices"] if n["at"] >= t1 and n["alert_area"] and not n["entered"]), None), timeout=30)
            self.check("leaving the area leaves the alert up (12.1.1.6 NOTE)", "mcptt" in self.alerts(A)["own"])
        finally:
            self.cmd(A, "alert", "off", ok=False)
            self.move(A, self.HOME)

    def s45_seal_location(self) -> None:
        """TS 24.545 6.2.2.2.1, 6.2.2.2.2 and 6.2.20.2: the configuration from the location management server, periodic
        reports of the position, positions stored while offline and sent back in a history location result report."""
        self.rules_home()
        r = self.cmd(A, "seal", "start")
        self.check("the SEAL configuration is read: a periodic trigger and a report URI", r["started"] and r["periodic"] > 0 and r["report_uri"], seal=r)
        try:
            got = self.wait("two periodic reports accepted", lambda: (x := self.cmd(A, "seal", "status"))["reports_sent"] >= 2 and x, timeout=30)
            self.check("the periodic reports are accepted (200)", got["last_status"] == 200, seal=got)
            self.cmd(A, "seal", "offline")
            got = self.wait("positions stored offline", lambda: (x := self.cmd(A, "seal", "status"))["stored"] >= 2 and x, timeout=30)
            self.check("offline, the positions are stored", got["stored"] >= 2, seal=got)
            r = self.cmd(A, "seal", "online")
            self.check("back online, they go in a history location result report, accepted", r["history_sent"] >= 2 and r["stored"] == 0 and r["last_status"] == 200, seal=r)
        finally:
            self.cmd(A, "seal", "stop", ok=False)

    # The MCData media plane (MSRP; docs/CONFORMANCE.md "MCData media plane"). The phone is the active endpoint: it
    # connects to the MCData server's stream. The a1-style fixture's MCData policy (prepare-prearranged-test.py --mcdata):
    # alice may send one-to-one up to 300 bytes, bob without a limit; bob receives from alice only; the group takes 400
    # byte SDS and 2000 byte files, client-c may not transmit on it; bob may release any user's communication.

    def media(self, client: str, kind: str | None = None, outgoing: bool | None = None) -> list[dict]:
        return [c for c in self.status(client)["media"] if (kind is None or c["kind"] == kind)
                and (outgoing is None or c["outgoing"] == outgoing)]

    def last_media(self, client: str, kind: str, outgoing: bool, what: str, predicate=lambda c: True, timeout: float = 15) -> dict:
        return self.wait(what, lambda: next((c for c in reversed(self.media(client, kind, outgoing)) if predicate(c)), None), timeout=timeout)

    def notification_sent(self, client: str, message_id: str, kind: str) -> None:
        """The client sent its notification by SIP MESSAGE and the server accepted it: 202 (Accepted) from the controlling
        MCData function (TS 24.282 §12.2.3), on either plane (a media-plane SDS's was refused 403 216 before the fix on
        openmcs-server branch android-server-faults), or 200."""
        line = self.wait(f"{client} sends {kind} for {message_id}", lambda: next((e for e in self.cmd(client, "events", "200")
                         if f"sent {kind} for {message_id}" in e), None), timeout=20)
        answer = line.rsplit(": ", 1)[-1]
        self.check(f"{client} sends the {kind} notification by MESSAGE (the server answers {answer})", answer in ("200", "202"), event=line)

    def s60_long_sds(self) -> None:
        stamp = time.strftime("%H%M%S")
        # TS 24.282 §9.2.1.1: above the signalling-plane limit (1000 octets) the SDS goes over the media plane (§9.2.3).
        text = f"{stamp} " + "media plane " * 250
        sent = self.cmd(B, "sds", MCDATA[A], text, "--disposition", "delivery", timeout=60)
        out = self.status(B)["outbox"]
        self.check("bob's long SDS went over the media plane", any(m["message_id"] == sent["message_id"] and m["plane"] == "media" for m in out))
        sds = self.last_media(B, "sds", True, "bob's media communication")
        self.check("bob's standalone SDS was delivered and released", sds["state"] == "delivered", communication=sds["state"])
        got = self.inbox_message(A, text)
        self.check("alice receives it whole over the media plane", got["plane"] == "media" and got["length"] == len(text), plane=got["plane"], length=got["length"])
        self.check("alice sees bob as the sender", got["sender"] == MCDATA[B])
        self.check("alice's copy has bob's message ID", got["message_id"] == sent["message_id"])
        # §9.2.1.3: the DELIVERED notification goes by SIP MESSAGE (the standalone session is over); the server
        # correlates it with the SDS it relayed over MSRP (§12.2.3 step 5) and accepts it.
        self.notification_sent(A, sent["message_id"], "DELIVERED")
        n = self.notifications(B, sent["message_id"], 1)
        self.check("bob learns alice delivered it", n.get(MCDATA[A]) == "DELIVERED", notifications=n)
        a = self.last_media(A, "sds", False, "alice's terminating leg released", lambda c: c["state"] == "released")
        self.check("alice's terminating leg is released by the server", a["state"] == "released")

    def mcdata_lab(self, words: str) -> None:
        """One lab-only command to the MCData server's control FIFO ("lab <words>", openmcs-server
        src/mcdata/lab_hooks.hpp), refused unless the lab was made with --mcdata-lab-hooks."""
        container = f"{self.meta['project']}-mcdata-server-1"
        r = subprocess.run(["docker", "exec", container, "openmcx-mcdata-server", "--config", "/config/mcdata-server.json",
                            "--command", f"lab {words}"], capture_output=True, text=True, timeout=30)
        if r.returncode != 0:
            raise Failed(f"lab {words}: {(r.stdout + r.stderr).strip()[:200]}")

    def s68_media_server_active(self) -> None:
        """TS 24.582 §6.1.1.2.1 2.b, §6.1.2.2.1 2.b, §7.1.2.1 2)b) (RFC 6135 §4, RFC 4145 §4): the MCData server answers
        alice's media plane INVITE "a=setup:active" (its lab hook msrp-active) and connects to the MSRP URI of her
        "actpass" offer; alice is the passive endpoint: she takes the server's binding SEND, then sends her standalone
        SDS, her file and the messages of her SDS session on the server's connection. Bob receives each."""
        if not self.needs("mcdata_lab_hooks", "S68"):
            return
        stamp = time.strftime("%H%M%S")
        alice = MCDATA[A]

        def armed(what: str) -> int:
            before = len([e for e in self.server_events("mcdata_lab_reaction", "mcdata-server") if e.get("reaction") == "msrp-active"])
            self.mcdata_lab(f"msrp-active {alice}")
            return before

        def taken(what: str, before: int) -> None:
            reactions = [e for e in self.server_events("mcdata_lab_reaction", "mcdata-server") if e.get("reaction") == "msrp-active"]
            self.check(f"the server answered alice's {what} a=setup:active", len(reactions) > before and reactions[-1].get("user_id") == alice,
                       reactions=reactions[-1:] if reactions else None)
            failed = self.server_events("mcdata_lab_msrp_active_failed", "mcdata-server")
            self.check(f"the server connected to alice for the {what}", not failed, failed=failed[-1:] if failed else None)

        # A standalone SDS (TS 24.582 §6.1.1.2.1 2.b).
        before = armed("standalone SDS")
        text = f"Server connects {stamp}"
        sent = self.cmd(A, "sds-media", MCDATA[B], text, "--disposition", "delivery", timeout=60)
        c = sent["communication"]
        self.check("alice's SDS answered active is delivered", c["state"] == "delivered", communication=c)
        self.check("alice was the passive MSRP endpoint", c.get("msrp_role") == "passive", communication=c)
        taken("standalone SDS", before)
        got = self.inbox_message(B, text)
        self.check("bob receives it whole over the media plane", got["plane"] == "media" and got["sender"] == alice, got=got)
        # A group file (TS 24.582 §7.1.2.1 2)b)); alice's one-to-one data limit is below a file, the group takes 2000 bytes.
        local = Path("/tmp") / f"s68-{stamp}.bin"
        local.write_bytes(bytes((i * 17) % 256 for i in range(1500)))
        remote = f"/data/local/tmp/{local.name}"
        self.devices[A].adb("push", str(local), remote)
        self.devices[A].adb("shell", "chmod", "644", remote)
        import hashlib
        sha = hashlib.sha256(local.read_bytes()).hexdigest()
        before = armed("file")
        fd = self.cmd(A, "fd-media", f"group={GROUP}", remote, "name=active.bin", "mandatory", timeout=60)
        self.check("alice's file answered active is sent", fd["state"] == "delivered", sent=fd)
        f = self.last_media(A, "fd", True, "alice's file", lambda m: m["file"] == "active.bin")
        self.check("alice was the passive MSRP endpoint of the file", f.get("msrp_role") == "passive", communication=f)
        taken("file", before)
        rx = self.last_media(B, "fd", False, "bob receives the file", lambda m: m["file"] == "active.bin" and m["state"] in ("received", "corrupt", "failed"), timeout=30)
        self.check(f"bob receives the file whole on {GROUP}", rx["state"] == "received" and rx["sha256"] == sha and rx["group"] == GROUP, got=rx)
        # An SDS session (TS 24.582 §6.1.2.2.1 2.b): both directions on the server's connection.
        before = armed("SDS session")
        opened = self.cmd(A, "sds-session", MCDATA[B])
        self.check("alice's SDS session answered active is open", opened["state"] == "open", session=opened)
        self.check("alice is the passive MSRP endpoint of the session", opened.get("msrp_role") == "passive", session=opened)
        taken("SDS session", before)
        self.last_media(B, "session", False, "bob's session open", lambda m: m["state"] == "open")
        said = f"In the server's connection {stamp}"
        self.cmd(A, "sds-session", "send", said)
        got = self.inbox_message(B, said)
        self.check("bob receives alice's message in the session", got["plane"] == "session" and got["sender"] == alice, got=got)
        reply = f"Reply on the server's connection {stamp}"
        self.cmd(B, "sds-session", "send", reply)
        got = self.inbox_message(A, reply)
        self.check("alice receives bob's reply on the connection the server opened", got["plane"] == "session" and got["sender"] == MCDATA[B], got=got)
        self.cmd(A, "sds-session", "close")
        self.last_media(B, "session", False, "bob's session released", lambda m: m["state"] == "released")

    def s69_media_msrps(self) -> None:
        """RFC 4975 §14 (msrps) with TS 24.282 §9.2.3.2.1 and TS 24.582 §6.1.1.2.1: alice asks for MSRP over TLS
        (mcdata-msrps on): her offers are TCP/TLS/MSRP with her certificate's a=fingerprint (RFC 4975 §14.4). The MCData
        server answers in kind: listening with TLS (alice connects, the TLS client), and, with its lab hook msrp-active,
        connecting to alice as the TLS client (TS 24.582 §6.1.1.2.1 2.b), alice's certificate checked against her SDP
        fingerprint. Her standalone SDS and the messages of her SDS session go over TLS either way; bob receives them."""
        if not self.needs("mcdata_lab_hooks", "S69"):
            return
        stamp = time.strftime("%H%M%S")
        alice = MCDATA[A]
        setting = self.cmd(A, "mcdata-msrps", "on")
        self.check("alice asks for msrps and has her certificate's fingerprint", setting["msrps"] and
                   str(setting.get("fingerprint") or "").startswith("sha-256 "), setting=setting)
        try:
            # The server listens with TLS; alice connects as the TLS client.
            text = f"Over TLS to the server {stamp}"
            sent = self.cmd(A, "sds-media", MCDATA[B], text, "--disposition", "delivery", timeout=60)
            c = sent["communication"]
            self.check("alice's msrps SDS is delivered, alice the active endpoint over TLS",
                       c["state"] == "delivered" and c.get("msrp_role") == "active" and bool(c.get("security")), communication=c)
            got = self.inbox_message(B, text)
            self.check("bob receives it whole", got["plane"] == "media" and got["sender"] == alice, got=got)
            # The server connects as the TLS client (msrp-active).
            def reactions():
                return [e for e in self.server_events("mcdata_lab_reaction", "mcdata-server") if e.get("reaction") == "msrp-active"]
            before = len(reactions())
            self.mcdata_lab(f"msrp-active {alice}")
            text = f"The server connects over TLS {stamp}"
            sent = self.cmd(A, "sds-media", MCDATA[B], text, "--disposition", "delivery", timeout=60)
            c = sent["communication"]
            self.check("alice's msrps SDS answered active is delivered on the server's TLS connection",
                       c["state"] == "delivered" and c.get("msrp_role") == "passive" and bool(c.get("security")), communication=c)
            now = reactions()
            self.check("the server answered a=setup:active to alice's msrps offer and connected with TLS",
                       len(now) > before and now[-1].get("user_id") == alice and now[-1].get("tls") is True, reactions=now[-1:])
            failed = self.server_events("mcdata_lab_msrp_active_failed", "mcdata-server")
            self.check("the server's TLS connection to alice did not fail", not failed, failed=failed[-1:])
            got = self.inbox_message(B, text)
            self.check("bob receives the SDS alice sent on the server's TLS connection", got["sender"] == alice, got=got)
            # An SDS session on the server's TLS connection, both directions.
            self.mcdata_lab(f"msrp-active {alice}")
            opened = self.cmd(A, "sds-session", MCDATA[B])
            self.check("alice's msrps SDS session answered active is open over TLS", opened["state"] == "open" and
                       opened.get("msrp_role") == "passive" and bool(opened.get("security")), session=opened)
            self.last_media(B, "session", False, "bob's session open", lambda m: m["state"] == "open")
            said = f"In the server's TLS connection {stamp}"
            self.cmd(A, "sds-session", "send", said)
            self.check("bob receives alice's message", self.inbox_message(B, said)["sender"] == alice)
            reply = f"Reply over the server's TLS connection {stamp}"
            self.cmd(B, "sds-session", "send", reply)
            self.check("alice receives bob's reply on the TLS connection", self.inbox_message(A, reply)["sender"] == MCDATA[B])
            self.cmd(A, "sds-session", "close")
            self.last_media(B, "session", False, "bob's session released", lambda m: m["state"] == "released")
        finally:
            self.cmd(A, "mcdata-msrps", "off")

    def s89_pre_session_server_active(self) -> None:
        """TS 24.582 §12 (§12.2 with §6.2, §12.1 with §6.1.1.2.1 2.b) and TS 24.282 §18.3.2.2: the MCData server answers
        alice's pre-established session "a=setup:active" (its lab hook msrp-active-pre) and connects to the session's
        MSRP URI, alice's listener, for each communication over the session: her standalone SDS and group SDS (REFER,
        §9.2.5.2.1.1, §9.2.5.3.1.1) and bob's SDS session offered over her session (§9.2.5.2.1.2), whose messages go both
        ways on that connection. Then the same over TLS: alice's msrps session, the server the TLS client."""
        if not self.needs("mcdata_lab_hooks", "S89"):
            return
        stamp = time.strftime("%H%M%S")
        alice = MCDATA[A]

        def fresh_active(what: str) -> dict:
            if self.pre(A).get("state") == "established":
                self.cmd(A, "mcdata-pre-release")
                self.wait("alice's session released", lambda: self.pre(A).get("state") != "established", timeout=20)
            self.mcdata_lab(f"msrp-active-pre {alice}")
            p = self.cmd(A, "mcdata-pre-establish")
            self.check(f"alice's {what} pre-established session is answered a=setup:active", p["state"] == "established"
                       and p["setup"] == "active", pre=p)
            self.wait(f"alice's {what} session usable", lambda: self.pre(A).get("usable"), timeout=20)
            return self.pre(A)

        def connects() -> int:
            return len([e for e in self.server_events("mcdata_pre_session_msrp_connect", "mcdata-server") if e.get("user_id") == alice])

        try:
            p = fresh_active("plain")
            before = connects()
            text = f"Server connects to the session {stamp}"
            sent = self.cmd(A, "sds-media", MCDATA[B], text, timeout=60)
            c = sent["communication"]
            self.check("alice's SDS over the session is delivered on the server's connection", c["state"] == "delivered"
                       and c["pre_established"] and c.get("msrp_role") == "passive", sent=sent)
            self.check("bob receives it", self.inbox_message(B, text)["sender"] == alice)
            q = self.pre_free(A, "alice's session free again", p["terminated"] + 1)
            gtext = f"Group over the active session {stamp}"
            sent = self.cmd(A, "sds-media", f"group={GROUP}", gtext, timeout=60)
            self.check("alice's group SDS over the session is delivered on a new connection",
                       sent["communication"]["state"] == "delivered" and sent["communication"]["pre_established"], sent=sent)
            for c in (B, C):
                self.check(f"{c} receives the group SDS", self.inbox_message(c, gtext)["group"] == GROUP)
            self.check("the server connected to alice's session once per communication", connects() >= before + 2,
                       connects=connects() - before)
            q = self.pre_free(A, "alice's session free after the group SDS", q["terminated"] + 1)
            # Bob's SDS session offered over alice's session: the server connects to her listener.
            opened = self.cmd(B, "sds-session", MCDATA[A])
            self.check("bob's SDS session is open", opened["state"] == "open", session=opened)
            leg = self.last_media(A, "session", False, "alice's leg over her session", lambda m: m["state"] == "open")
            self.check("alice's leg is over her session, the server's connection", leg["pre_established"] and
                       leg.get("msrp_role") == "passive", leg=leg)
            said = f"Bob to alice's active session {stamp}"
            self.cmd(B, "sds-session", "send", said)
            self.check("alice receives bob's message", self.inbox_message(A, said)["sender"] == MCDATA[B])
            reply = f"Alice replies on the server's connection {stamp}"
            self.cmd(A, "sds-session", "send", reply)
            self.check("bob receives alice's reply", self.inbox_message(B, reply)["sender"] == alice)
            self.cmd(B, "sds-session", "close")
            self.last_media(A, "session", False, "alice's leg released", lambda m: m["state"] == "released")
            self.pre_free(A, "alice's session free after bob's session", q["terminated"] + 1)
            failed = self.server_events("mcdata_pre_session_msrp_connect_failed", "mcdata-server")
            self.check("no connection of the server to alice's session failed", not failed, failed=failed[-1:])
            # The same over TLS.
            self.cmd(A, "mcdata-msrps", "on")
            p = fresh_active("msrps")
            before = len([e for e in self.server_events("mcdata_pre_session_msrp_connect", "mcdata-server") if e.get("tls")])
            text = f"Server connects to the msrps session {stamp}"
            sent = self.cmd(A, "sds-media", MCDATA[B], text, timeout=60)
            c = sent["communication"]
            self.check("alice's SDS over the msrps session is delivered on the server's TLS connection", c["state"] == "delivered"
                       and c["pre_established"] and c.get("msrp_role") == "passive" and bool(c.get("security")), sent=sent)
            self.check("bob receives it", self.inbox_message(B, text)["sender"] == alice)
            after = len([e for e in self.server_events("mcdata_pre_session_msrp_connect", "mcdata-server") if e.get("tls")])
            self.check("the server connected to alice's msrps session with TLS", after > before, connects=after - before)
            self.pre_free(A, "alice's msrps session free again", p["terminated"] + 1)
        finally:
            self.cmd(A, "mcdata-msrps", "off")
            if self.pre(A).get("state") == "established":
                self.cmd(A, "mcdata-pre-release")

    def s61_media_group_sds(self) -> None:
        stamp = time.strftime("%H%M%S")
        # TS 24.282 §9.2.3: a group standalone SDS over the media plane (sds-media forces it; the group allows 400 bytes).
        text = f"Group media {stamp}"
        sent = self.cmd(A, "sds-media", f"group={GROUP}", text, "--disposition", "delivery")
        self.check("alice's group SDS over the media plane is delivered", sent["communication"]["state"] == "delivered", sent=sent)
        for c in (B, C):
            got = self.inbox_message(c, text)
            self.check(f"{c} receives it on {GROUP} over the media plane", got["plane"] == "media" and got["group"] == GROUP
                       and got["sender"] == MCDATA[A], got=got)
        for c in (B, C):
            self.notification_sent(c, sent["message_id"], "DELIVERED")
        n = self.notifications(A, sent["message_id"], 2)
        self.check("alice learns bob and client-c delivered it", n.get(MCDATA[B]) == "DELIVERED" and n.get(MCDATA[C]) == "DELIVERED", notifications=n)
        # Above the group's 400 byte limit, the server discards it (TS 24.582 §6.3.1.3 step 2, 217): nobody receives it.
        big = f"Too big {stamp} " + "x" * 600
        self.cmd(A, "sds-media", f"group={GROUP}", big, ok=False)  # the server may end the leg before its 200
        time.sleep(2)
        self.check("an SDS above the group's limit is not delivered", not any(m["text"] == big for m in self.status(B)["inbox"]))

    def s62_one_to_one_session(self) -> None:
        stamp = time.strftime("%H%M%S")
        # TS 24.282 §9.2.4: alice opens a one-to-one SDS session with bob; both send in it.
        opened = self.cmd(A, "sds-session", MCDATA[B])
        self.check("alice's SDS session is open", opened["state"] == "open", session=opened)
        bob = self.last_media(B, "session", False, "bob's session open", lambda c: c["state"] == "open")
        self.check("bob's session is from alice", bob["peer"] == MCDATA[A])
        text = f"In session {stamp}"
        sent = self.cmd(A, "sds-session", "send", "delivery", text)
        got = self.inbox_message(B, text)
        self.check("bob receives it in the session", got["plane"] == "session" and got["sender"] == MCDATA[A], got=got)
        # TS 24.582 §6.1.2.5.1: bob's DELIVERED goes in the session.
        n = self.notifications(A, sent["message_id"], 1)
        self.check("alice learns bob delivered it (in the session)", n.get(MCDATA[B]) == "DELIVERED", notifications=n)
        self.check("bob sent it in the session, not by MESSAGE", any("in the SDS session" in e for e in self.cmd(B, "events", "80")))
        reply = f"Reply in session {stamp}"
        self.cmd(B, "sds-session", "send", reply)
        got = self.inbox_message(A, reply)
        self.check("alice receives bob's reply in the session", got["plane"] == "session" and got["sender"] == MCDATA[B], got=got)
        self.cmd(A, "sds-session", "close")
        self.last_media(B, "session", False, "bob's session released", lambda c: c["state"] == "released")
        self.check("closing it releases bob's leg too", True)

    def s63_group_session(self) -> None:
        stamp = time.strftime("%H%M%S")
        # TS 24.282 §9.2.4: a group SDS session; the server relays every message to the other legs (TS 24.582 §6.3.2.3).
        opened = self.cmd(A, "sds-session", f"group={GROUP}")
        self.check("alice's group SDS session is open", opened["state"] == "open", session=opened)
        for c in (B, C):
            leg = self.last_media(c, "session", False, f"{c}'s session open", lambda x: x["state"] == "open")
            self.check(f"{c} joins the session on {GROUP}", leg["group"] == GROUP and leg["peer"] == MCDATA[A], leg=leg)
        text = f"Group session {stamp}"
        self.cmd(A, "sds-session", "send", text)
        for c in (B, C):
            got = self.inbox_message(c, text)
            self.check(f"{c} receives alice's message in the session", got["plane"] == "session" and got["group"] == GROUP, got=got)
        reply = f"Bob to the group {stamp}"
        self.cmd(B, "sds-session", "send", reply)
        for c in (A, C):
            got = self.inbox_message(c, reply)
            self.check(f"{c} receives bob's message, bob named by the Sender IE", got["sender"] == MCDATA[B] and got["plane"] == "session", got=got)
        self.cmd(A, "sds-session", "close")
        for c in (B, C):
            self.last_media(c, "session", False, f"{c}'s session released", lambda x: x["state"] == "released", timeout=20)
        self.check("the session ends for everyone when alice, the originator, leaves", True)

    def s64_media_fd(self) -> None:
        # TS 24.282 §10.2.5: files over the media plane. Bob may send one-to-one without a limit (the service: 4000 bytes).
        local = Path("/tmp") / f"p4-media-{time.strftime('%H%M%S')}.bin"
        local.write_bytes(bytes((i * 31) % 256 for i in range(3500)))
        remote = f"/data/local/tmp/{local.name}"
        for c in (A, B):
            self.devices[c].adb("push", str(local), remote)
            self.devices[c].adb("shell", "chmod", "644", remote)
        import hashlib
        sha = hashlib.sha256(local.read_bytes()).hexdigest()
        sent = self.cmd(B, "fd-media", MCDATA[A], remote, "name=report.bin", "mandatory", "completed", timeout=60)
        self.check("bob's file over the media plane is sent", sent["state"] == "delivered", sent=sent)
        got = self.last_media(A, "fd", False, "alice receives the file", lambda c: c["state"] in ("received", "corrupt", "failed"), timeout=30)
        # The size and hash reported are of alice's file, in the clear. On a protected lab (--protected) the file selector
        # and what went over MSRP are the protected series (RFC 5547, TS 33.180 §8.5.4), longer than the file.
        self.check("alice receives the mandatory file whole", got["state"] == "received" and got["sha256"] == sha and got["size"] == 3500, got=got)
        self.check("the series transferred is " + ("the protected one" if self.protected else "the file itself"),
                   (got.get("transferred_size") or 0) > 3500 and got.get("transferred_sha256") != sha if self.protected
                   else got.get("transferred_size") == 3500 and got.get("transferred_sha256") == sha, got=got)
        self.check("alice's copy is stored", bool(got["path"]))
        # Non-mandatory: the user decides (§10.2.5.2.4 7)); alice declines, then defers.
        self.cmd(A, "fd-media-policy", "ask")
        try:
            for decision, state in (("decline", "declined"), ("defer", "deferred")):
                # The server holds bob's INVITE until alice decides (TS 24.282 §10.2.5.3): bob's command waits.
                result: dict = {}
                sender = threading.Thread(target=lambda: result.update(self.cmd(B, "fd-media", MCDATA[A], remote, f"name={decision}.bin",
                                                                                ok=False, timeout=90)))
                sender.start()
                offer = self.last_media(A, "fd", False, f"alice is offered {decision}.bin", lambda c: c["state"] == "offered" and c["file"] == f"{decision}.bin")
                # Offered, only the selector is known: the protected series' size on a protected lab.
                self.check(f"alice is asked about {decision}.bin", offer["size"] > 3500 if self.protected else offer["size"] == 3500, offer=offer)
                self.cmd(A, "fd-media-answer", decision)
                done = self.last_media(A, "fd", False, f"{decision}.bin {state}", lambda c: c["file"] == f"{decision}.bin" and c["state"] == state)
                self.check(f"alice's {decision} is applied", done["state"] == state)
                sender.join(100)
                out = self.last_media(B, "fd", True, f"bob's {decision}.bin ends", lambda c: c["file"] == f"{decision}.bin" and c["state"] != "inviting")
                # TS 24.282 §10.2.5.4.4: alice's 480 and its warning (110 declined, 231 deferred) answer bob's INVITE
                # (fixed on openmcs-server branch android-server-faults; it was 487, the warning not passed on).
                code = "110" if decision == "decline" else "231"
                self.check(f"bob's file is refused with alice's 480 and warning {code}", out["state"] == "refused"
                           and out.get("status") == 480 and code in (out.get("warning") or ""), out=out)
        finally:
            self.cmd(A, "fd-media-policy", "accept", ok=False)
        # A group file, mandatory (the group takes 2000 bytes).
        small = local.with_name(local.stem + "-group.bin")
        small.write_bytes(b"g" * 1500)
        remote_small = f"/data/local/tmp/{small.name}"
        self.devices[A].adb("push", str(small), remote_small)
        self.devices[A].adb("shell", "chmod", "644", remote_small)
        sent = self.cmd(A, "fd-media", f"group={GROUP}", remote_small, "name=group.bin", "mandatory", timeout=60)
        self.check("alice's group file over the media plane is sent", sent["state"] == "delivered", sent=sent)
        for c in (B, C):
            got = self.last_media(c, "fd", False, f"{c} receives the group file", lambda x: x["file"] == "group.bin" and x["state"] in ("received", "corrupt"), timeout=30)
            self.check(f"{c} receives the group file on {GROUP}", got["state"] == "received" and got["group"] == GROUP and got["size"] == 1500, got=got)
        # FD over HTTP, released by its originator (TS 24.282 §6.2.2.4): the FD HTTP TERMINATION and the server's answer (§6.3.6.1).
        http = self.cmd(B, "fd-send", MCDATA[A], remote, "http.bin", "application/octet-stream", timeout=120)
        self.check("bob's file over HTTP is sent", http["state"] == "sent", http=http)
        self.cmd(B, "fd-terminate", http["id"])
        done = self.wait("bob's release answered", lambda: next((r for r in self.cmd(B, "fd-files") if r["id"] == http["id"]
                         and r.get("release") in ("terminated", "termination failed")), None), timeout=20)
        self.check("the server terminates bob's distribution", done["release"] == "terminated", record=done)

    def s65_media_priority(self) -> None:
        # TS 24.282 §6.2.8.1.1: an emergency group SDS session; §6.2.8.1.3: its cancel by re-INVITE. Needs --priority.
        opened = self.cmd(A, "sds-session", f"group={GROUP}", "emergency")
        self.check("alice's emergency group session is open", opened["state"] == "open" and opened["emergency"], session=opened)
        for c in (B, C):
            leg = self.last_media(c, "session", False, f"{c}'s session open", lambda x: x["state"] == "open")
            self.check(f"{c} learns the group's emergency", leg["emergency"], leg=leg)
        cancelled = self.cmd(A, "sds-session-priority", "emergency", "off")
        self.check("alice cancels the group's emergency", not cancelled["emergency"], session=cancelled)
        for c in (B, C):
            leg = self.last_media(c, "session", False, f"{c} learns the cancel", lambda x: x["state"] == "open" and not x["emergency"])
            self.check(f"{c} learns the emergency is cancelled", not leg["emergency"])
        # §6.2.8.1.9: the imminent peril of the group in the same session.
        r = self.cmd(A, "sds-session-priority", "imminent", "on")
        self.check("alice raises the group's imminent peril", r["imminent_peril"], session=r)
        self.cmd(A, "sds-session", "close")
        # TS 24.282 §6.2.8.3.2: an emergency one-to-one session with bob.
        opened = self.cmd(A, "sds-session", MCDATA[B], "emergency")
        self.check("alice's emergency one-to-one session is open", opened["emergency"], session=opened)
        leg = self.last_media(B, "session", False, "bob's emergency session", lambda x: x["state"] == "open")
        self.check("bob's session is an emergency one", leg["emergency"], leg=leg)
        self.cmd(A, "sds-session", "close")
        refused = self.cmd(A, "sds-session", MCDATA[B], "imminent", ok=False)
        self.check("imminent peril is refused for a one-to-one session", not refused.get("ok"), refused=refused)

    def s66_media_release(self) -> None:
        # TS 24.282 §13.2.6: bob (release_any_user) announces the release of alice's group session, asking for the
        # remaining data; alice answers (§13.2.4.2.1 step 2c) and asks for an extension, bob grants it; then bob releases it.
        self.cmd(A, "sds-session", f"group={GROUP}")
        self.last_media(B, "session", False, "bob's session open", lambda x: x["state"] == "open")
        self.last_media(C, "session", False, "client-c's session open", lambda x: x["state"] == "open")
        r = self.cmd(B, "mcdata-release", "intent", "query", "shift change")
        self.check("bob's intent to release is accepted", r["status"] == 200, result=r)
        a = self.last_media(A, "session", True, "alice is told of the release", lambda x: (x.get("release") or "").startswith("release pending"))
        self.check("alice learns the release is pending, with bob's reason", "shift change" in a["release"], release=a["release"])
        b = self.last_media(B, "session", False, "bob gets alice's remaining data", lambda x: (x.get("release") or "").startswith("remaining data"))
        self.check("bob learns alice's remaining data", b["release"] == "remaining data: 0", release=b["release"])
        r = self.cmd(A, "mcdata-release", "extend")
        self.check("alice's extension request is accepted", r["status"] == 200, result=r)
        self.last_media(B, "session", False, "bob is asked for an extension", lambda x: x.get("release") == "extension requested")
        self.cmd(B, "mcdata-release", "accept")
        a = self.last_media(A, "session", True, "alice's extension granted", lambda x: x.get("release") == "extended")
        self.check("alice's session is extended", a["state"] == "open")
        # Client-c may not release another user's communication: 403.
        refused = self.cmd(C, "mcdata-release", "now", ok=False)
        self.check("client-c's release is refused (403)", "403" in json.dumps(refused) or (refused.get("result") or {}).get("status") == 403, refused=refused)
        r = self.cmd(B, "mcdata-release", "now", "end of incident")
        self.check("bob's release is accepted", r["status"] == 200, result=r)
        for c in (A, C):
            self.last_media(c, "session", c == A, f"{c}'s leg released", lambda x: x["state"] == "released", timeout=20)
        self.check("every leg is released", True)

    def s67_media_reference_client(self) -> None:
        """Interoperation with the Linux client (--reference-client client-d), which listens where Android connects: it
        receives the Android client's media-plane SDS, session messages and files (it may not transmit in the fixture)."""
        refs = meta(self.name).get("reference_clients") or []
        if "client-d" not in refs:
            print("  [SKIP] S67 needs --reference-client client-d"); self.skipped.append("S67"); return
        from androidlab import RUNS, compose_bin
        status_file = RUNS / self.name / "fixture" / "artifacts" / "client-d" / "status.json"
        def received(text):
            return self.wait(f"client-d receives '{text}'", lambda: next((m for m in json.loads(status_file.read_text()).get("mcdata_media_received") or []
                             if any(p.get("text") == text for p in m.get("payloads", []))), None), timeout=15)
        stamp = time.strftime("%H%M%S")
        text = f"To the Linux client {stamp}"
        self.cmd(A, "sds-media", f"group={GROUP}", text)
        got = received(text)
        self.check("client-d (Linux) receives alice's media-plane group SDS", got["from"] == MCDATA[A] and got["group"] == GROUP, got=got)
        self.cmd(A, "sds-session", f"group={GROUP}")
        time.sleep(2)
        text = f"Session to the Linux client {stamp}"
        self.cmd(A, "sds-session", "send", text)
        got = received(text)
        self.check("client-d (Linux) receives alice's message in the group session", got["from"] == MCDATA[A], got=got)
        self.cmd(A, "sds-session", "close")
        local = Path("/tmp") / f"p4-ref-{stamp}.bin"
        local.write_bytes(b"r" * 1200)
        remote = f"/data/local/tmp/{local.name}"
        self.devices[A].adb("push", str(local), remote)
        self.devices[A].adb("shell", "chmod", "644", remote)
        self.cmd(A, "fd-media", f"group={GROUP}", remote, f"name=ref-{stamp}.bin", "mandatory", timeout=60)
        f = self.wait("client-d receives the file", lambda: next((x for x in json.loads(status_file.read_text()).get("mcdata_media_files") or []
                      if x.get("name") == f"ref-{stamp}.bin" and x.get("state") not in (None, "offered")), None), timeout=30)
        self.check("client-d (Linux) receives alice's group file whole", f.get("state") == "received" and f.get("hash_verified") is True, file=f)

    # Parity phase 5: MCData pre-established sessions (TS 24.282 §18.3, §9.2.5; TS 24.582 §12). The lab needs
    # --mcdata-pre-established (mcdata.resource_sharing "rx"); S72 also --priority.

    def pre(self, client: str) -> dict:
        return self.cmd(client, "mcdata-pre-session") or {}

    def pre_establish(self, client: str) -> dict:
        p = self.pre(client)
        if p.get("state") != "established":
            p = self.cmd(client, "mcdata-pre-establish")
        self.check(f"{client}'s MCData pre-established session is established, the server passive",
                   p["state"] == "established" and p["setup"] == "passive" and "mcdata-pre-session" in (p.get("uri") or ""), pre=p)
        return p

    def pre_free(self, client: str, what: str, terminated: int) -> dict:
        return self.wait(what, lambda: (p := self.pre(client)) and p.get("usable") and p["terminated"] >= terminated and p, timeout=20)

    def s70_pre_session_sds(self) -> None:
        stamp = time.strftime("%H%M%S")
        p = self.pre_establish(A)
        # TS 24.282 §9.2.5.2.1.1: a standalone SDS over the media plane goes by REFER over the session.
        text = f"Over the pre-established session {stamp}"
        sent = self.cmd(A, "sds-media", MCDATA[B], text)
        self.check("alice's standalone SDS is delivered over the session", sent["communication"]["state"] == "delivered"
                   and sent["communication"]["pre_established"] and sent["plane"] == "pre-established", sent=sent)
        got = self.inbox_message(B, text)
        self.check("bob receives it over the media plane", got["plane"] == "media" and got["sender"] == MCDATA[A], got=got)
        events = self.cmd(A, "events", "120")
        self.check("alice sent a REFER, not an INVITE of its own", any("REFER over the pre-established session" in e for e in events))
        # §9.2.5.4.1.1: alice leaves by REFER "BYE"; the re-INVITE "terminated" (or "terminate-request") frees the session.
        q = self.pre_free(A, "alice's session free again", p["terminated"] + 1)
        self.check("alice's session is free again, the communication counted", q["established"] >= p["established"] + 1
                   and q["last_state"] in ("terminated", "terminate-request"), pre=q)
        # TS 24.582 §12.1: the next communication connects anew to the same MSRP listener; a group one.
        gtext = f"Group over the session {stamp}"
        sent = self.cmd(A, "sds-media", f"group={GROUP}", gtext)
        self.check("alice's group SDS goes over the session too", sent["communication"]["pre_established"] and sent["communication"]["state"] == "delivered", sent=sent)
        for c in (B, C):
            got = self.inbox_message(c, gtext)
            self.check(f"{c} receives the group SDS on {GROUP}", got["group"] == GROUP and got["sender"] == MCDATA[A], got=got)
        self.pre_free(A, "alice's session free after the group SDS", q["terminated"] + 1)
        self.cmd(A, "mcdata-pre-release")

    def s71_pre_session_offered(self) -> None:
        stamp = time.strftime("%H%M%S")
        # TS 24.282 §9.2.5.2.1.2: bob holds a session; alice's SDS session to him is offered over it (re-INVITE
        # "establish-request"); bob answers active and connects (TS 24.582 §12.1).
        p = self.pre_establish(B)
        opened = self.cmd(A, "sds-session", MCDATA[B])
        self.check("alice's SDS session (on demand) is open", opened["state"] == "open" and not opened["pre_established"], session=opened)
        leg = self.last_media(B, "session", False, "bob's session over his pre-established session", lambda c: c["state"] == "open")
        self.check("bob's leg arrived over his pre-established session", leg["pre_established"], leg=leg)
        self.check("bob's session records the offered communication", self.pre(B)["communication"] == "established", pre=self.pre(B))
        text = f"To bob's pre-established session {stamp}"
        self.cmd(A, "sds-session", "send", text)
        got = self.inbox_message(B, text)
        self.check("bob receives alice's message in the session", got["plane"] == "session", got=got)
        reply = f"Bob replies over it {stamp}"
        self.cmd(B, "sds-session", "send", reply)
        got = self.inbox_message(A, reply)
        self.check("alice receives bob's reply", got["sender"] == MCDATA[B], got=got)
        # §9.2.5.4.1.2: alice ends it; the server's re-INVITE "terminate-request" releases bob's leg, the session stays.
        self.cmd(A, "sds-session", "close")
        self.last_media(B, "session", False, "bob's leg released", lambda c: c["state"] == "released")
        q = self.pre_free(B, "bob's session free again", p["terminated"] + 1)
        self.check("bob's pre-established session stays, terminate-request", q["state"] == "established" and q["last_state"] == "terminate-request", pre=q)
        # §9.2.5.3.1.1 within bob's session, his own group SDS session; alice and client-c join on demand.
        opened = self.cmd(B, "sds-session", f"group={GROUP}")
        self.check("bob's group session goes over his pre-established session", opened["pre_established"] and opened["state"] == "open", session=opened)
        for c in (A, C):
            self.last_media(c, "session", False, f"{c} joins bob's group session", lambda x: x["state"] == "open" and x["group"] == GROUP)
        gtext = f"Bob's group session over the pre-established one {stamp}"
        self.cmd(B, "sds-session", "send", gtext)
        for c in (A, C):
            self.check(f"{c} receives bob's message", self.inbox_message(c, gtext)["sender"] == MCDATA[B])
        self.cmd(B, "sds-session", "close")
        r = self.pre_free(B, "bob's session free after his group session", q["terminated"] + 1)
        self.check("bob left by REFER BYE, the server's re-INVITE terminated", r["last_state"] in ("terminated", "terminate-request"), pre=r)
        self.cmd(B, "mcdata-pre-release")

    def s72_pre_session_priority(self) -> None:
        # TS 24.282 §9.2.5.3.1.1 3A)-3D) with §6.2.8.1.1: an emergency group session with an alert over alice's session;
        # the location of the alert in the REFER's body (§6.2.8.1.1 3)b)); then its cancel by re-INVITE in the
        # session's dialog (§6.2.8.1.3), which ends her alert too (3)b): the user's alert would otherwise stay up, and
        # with it her emergency state, for the sessions below and the scenarios that follow). Needs --priority.
        self.cmd(A, "location-position", "48.85", "2.35", ok=False)
        p = self.pre_establish(A)
        opened = self.cmd(A, "sds-session", f"group={GROUP}", "emergency", "alert")
        self.check("alice's emergency group session goes over her session", opened["pre_established"] and opened["emergency"], session=opened)
        for c in (B, C):
            leg = self.last_media(c, "session", False, f"{c} joins the emergency session", lambda x: x["state"] == "open")
            self.check(f"{c} learns the group's emergency", leg["emergency"], leg=leg)
        cancelled = self.cmd(A, "sds-session-priority", "emergency", "off", "alert")
        self.check("alice cancels the emergency within the session", not cancelled["emergency"], session=cancelled)
        up = lambda: GROUP in (self.alerts(A)["mea"].get("mcdata") or {}) or self.alerts(A)["emergency_state"].get("mcdata")
        self.wait("alice's alert ends with the emergency", lambda: not up(), timeout=15)
        self.check("alice's alert and emergency state end with the emergency", not up(), alerts=self.alerts(A)["mea"])
        for c in (B, C):
            self.last_media(c, "session", False, f"{c} learns the cancel", lambda x: x["state"] == "open" and not x["emergency"])
        self.cmd(A, "sds-session", "close")
        q = self.pre_free(A, "alice's session free after the emergency session", p["terminated"] + 1)
        # §9.2.5.3.1.1 with §6.2.8.1.9: imminent peril over the session.
        opened = self.cmd(A, "sds-session", f"group={GROUP}", "imminent")
        self.check("alice's imminent peril session goes over her session", opened["pre_established"] and (opened["imminent_peril"] or opened["emergency"]), session=opened)
        self.cmd(A, "sds-session", "close")
        self.pre_free(A, "alice's session free after imminent peril", q["terminated"] + 1)
        # §9.2.5.2.1.1 1a): an emergency one-to-one session over it.
        opened = self.cmd(A, "sds-session", MCDATA[B], "emergency")
        self.check("alice's emergency one-to-one session goes over her session", opened["pre_established"] and opened["emergency"], session=opened)
        leg = self.last_media(B, "session", False, "bob's emergency session", lambda x: x["state"] == "open")
        self.check("bob's session is an emergency one", leg["emergency"], leg=leg)
        self.cmd(A, "sds-session", "close")
        self.cmd(A, "mcdata-pre-release")

    def s73_pre_session_release(self) -> None:
        stamp = time.strftime("%H%M%S")
        # TS 24.282 §18.3.3.1.1: the user's release (BYE); then SDS go on demand again.
        self.pre_establish(A)
        r = self.cmd(A, "mcdata-pre-release")
        self.check("alice's release ends the session", r["state"] == "released" and r["release_reason"] == "released by the user", pre=r)
        text = f"On demand again {stamp}"
        sent = self.cmd(A, "sds-media", MCDATA[B], text)
        self.check("the next SDS goes on demand (its own INVITE)", not sent["communication"]["pre_established"] and sent["plane"] == "media", sent=sent)
        self.inbox_message(B, text)
        # §18.3.2.1 again, then §18.3.3.1.2: the session released while a communication is offered over it ends both.
        self.pre_establish(A)
        p = self.pre(A)
        self.check("a second session has a new dialog", p["call_id"] != r["call_id"], pre=p)
        self.cmd(A, "mcdata-pre-release")

    def s74_pre_session_flow_loss(self) -> None:
        stamp = time.strftime("%H%M%S")
        # The session survives the loss of the flow: once MCData is authorised on the new registration, the dialog is
        # refreshed with the new Contact (RFC 3261 §12.2) or a new session is made (TS 24.282 §18.3.2.1).
        p = self.pre_establish(A)
        self.cmd(A, "drop-flow")
        q = self.wait("alice's session back after the new registration",
                      lambda: (x := self.pre(A)) and x["state"] == "established" and (x["resumed"] + x["reestablished"]) > (p["resumed"] + p["reestablished"]) and x,
                      timeout=90)
        self.check("alice's session is kept or made anew after the new registration", True, pre=q)
        text = f"After the flow loss {stamp}"
        sent = self.cmd(A, "sds-media", MCDATA[B], text)
        self.check("an SDS goes over the session after the flow loss", sent["communication"]["pre_established"] and sent["communication"]["state"] == "delivered", sent=sent)
        self.inbox_message(B, text)
        self.cmd(A, "mcdata-pre-release")

    # Parity phase 5: MCPTT pre-established sessions (TS 24.379 §8, TS 24.380 §9). The lab needs --pre-established.

    def mcptt_pre(self, client: str) -> dict:
        return self.cmd(client, "pre-session") or {}

    def mcptt_pre_establish(self, client: str, *args: str) -> dict:
        p = self.mcptt_pre(client)
        if p.get("state") != "established":
            p = self.cmd(client, "pre-establish", *args)
        self.check(f"{client}'s MCPTT pre-established session is established, not in use",
                   p["state"] == "established" and p["control"] == "not-in-use" and "mcptt-pre-session" in (p.get("uri") or ""), pre=p)
        return p

    def mcptt_pre_free(self, client: str, what: str) -> dict:
        return self.wait(what, lambda: (p := self.mcptt_pre(client)) and p.get("usable") and p, timeout=20)

    def s75_pre_group_call(self) -> None:
        # TS 24.379 §10.1.1.2.2.1: alice's group call over her pre-established session: REFER, then the Connect
        # (TS 24.380 §9.2.2.4.2); speech and floor control on the session's ports.
        p = self.mcptt_pre_establish(A)
        call = self.cmd(A, "group", GROUP)
        self.check("alice's group call is established over her session", call["state"] == "established" and call["pre_established"], call=call)
        self.check("the call has its own MCPTT session identity", bool(call.get("session_uri")) and call["session_uri"] != p["uri"], call=call)
        self.check("alice's session is in use", self.mcptt_pre(A)["control"] == "in-use", pre=self.mcptt_pre(A))
        for c in (B, C):
            got = self.established(c)
            self.check(f"{c} joined the group call", got["group"] == GROUP, call=got)
        self.talk_and_verify(A, [B, C])
        self.talk_and_verify(B, [A, C])
        # TS 24.379 §6.2.4.2: alice leaves by REFER "BYE"; the session stays.
        self.hangup(A)
        self.idle_everywhere([A, B, C])
        q = self.mcptt_pre_free(A, "alice's session free again")
        self.check("alice's session stays after the call, the same ports", q["audio_port"] == p["audio_port"] and q["call_id"] == p["call_id"], pre=q)
        call = self.cmd(A, "group", GROUP)
        self.check("a second call goes over the same session", call["pre_established"] and call["state"] == "established", call=call)
        self.established(B)
        self.talk_and_verify(A, [B])
        self.hangup(A)
        self.idle_everywhere([A, B, C])
        self.cmd(A, "pre-session-release")

    def s95_pre_conference(self) -> None:
        # TS 24.379 §10.1.3.2 over the pre-established session: the conference event package of alice's group call over
        # her session and of bob's leg, received by Connect over his: the SUBSCRIBE goes to the MCPTT session identity
        # the Connect names (TS 24.380 §8.3.3.2); 2) the notifications list the participants and the functional alias
        # alice presents in the REFER (§10.1.1.2.2.1 step 13 e)), which the controlling function gives as hers
        # (§6.3.3.4, the <functional-alias> of §10.1.3.6.1).
        fa = lambda c: self.status(c)["functional_aliases"]
        alias = next((x for x in fa(A)["available"] if x.startswith("sip:incident-commander.alias@")), None)
        if not self.check("alice may use incident-commander (a lab made with --functional-alias)", alias is not None,
                          available=fa(A)["available"]):
            return
        self.release_aliases([A, B])
        activated = self.cmd(A, "fa", "activate", alias, ok=False)
        try:
            self.wait("alice holds incident-commander", lambda: alias in fa(A)["active"], timeout=30)
        except Failed:
            self.check("alice holds incident-commander", False, activate=activated, state=fa(A))
            return
        self.cmd(A, "fa", "use", alias)
        try:
            self.mcptt_pre_establish(A)
            self.mcptt_pre_establish(B)
            call = self.cmd(A, "group", GROUP)
            self.check("alice's group call goes over her session", call["state"] == "established" and call["pre_established"], call=call)
            got = self.established(B)
            self.check("bob's leg arrived by Connect over his session", got["pre_established"] and got.get("session_uri"), call=got)
            self.established(C)
            everyone = {MCPTT[A], MCPTT[B], MCPTT[C]}
            for c in (A, B):
                conference = self.wait(f"{c}'s conference subscription lists the three participants and alice's alias",
                    lambda c=c: (k := (self.call(c) or {}).get("conference") or {}) and k.get("subscribed")
                    and everyone <= set(k.get("participants") or {}) and (k.get("participant_aliases") or {}).get(MCPTT[A]) == alias and k,
                    timeout=20)
                self.check(f"{c}'s participants", True, conference=conference)
                uri = (self.call(c) or {}).get("session_uri") or ""
                subscribe = self.last_sent(c, "SUBSCRIBE ", "Event: conference") or ""
                self.check(f"{c}'s SUBSCRIBE goes to the call's MCPTT session identity (the Connect's)",
                           bool(uri) and subscribe.split("\n", 2)[1].startswith(f"SUBSCRIBE {uri.split(';')[0]}"), uri=uri,
                           start=subscribe.split("\n", 2)[1] if subscribe else None)
            self.talk_and_verify(A, [B, C])
            self.hangup(A)
            self.idle_everywhere([A, B, C])
        finally:
            self.cmd(A, "fa", "use", "none", ok=False)
            self.cmd(A, "fa", "deactivate", alias, ok=False)
            for c in (A, B):
                self.cmd(c, "pre-session-release", ok=False)

    def s76_pre_connect(self) -> None:
        # TS 24.379 §10.1.1.2.2.2 by Connect (automatic commencement, TS 24.380 §9.2.2.3.2): bob holds a session; alice's
        # on-demand group call reaches him over it; the call's end is a Disconnect (§9.2.2.4.5).
        self.mcptt_pre_establish(B)
        call = self.cmd(A, "group", GROUP)
        self.check("alice's group call (on demand) is established", call["state"] == "established" and not call["pre_established"], call=call)
        got = self.established(B)
        self.check("bob's leg arrived by Connect over his session", got["pre_established"] and got["group"] == GROUP, call=got)
        self.check("bob's session is in use", self.mcptt_pre(B)["control"] == "in-use")
        self.established(C)
        self.talk_and_verify(A, [B, C])
        self.talk_and_verify(B, [A, C])
        self.hangup(A)
        self.idle_everywhere([A, B, C])
        q = self.mcptt_pre_free(B, "bob's session free after the Disconnect")
        self.check("bob's session was told by Disconnect", "Disconnect" in (q.get("last_control") or ""), pre=q)
        self.cmd(B, "pre-session-release")

    def s130_pre_ice(self) -> None:
        # TS 24.379 §8.2.1 with RFC 8445 (as the Linux client): each client's pre-established session runs ICE as the
        # controlling agent; the participating function's agent (controlled) completes, and so does the client's. The
        # calls over the sessions then go on the selected pairs.
        before = len(self.server_events("pre_established_session_ice"))
        for c in (A, B):
            self.mcptt_pre_establish(c)
        for c in (A, B):
            p = self.wait(f"{c}'s session ICE completed", lambda c=c: (p := self.mcptt_pre(c)).get("ice") == "completed" and p, timeout=20)
            self.check(f"{c}'s ICE selected the server's speech address", bool(p.get("ice_selected")) and not p.get("ice_needs_updated_offer"), pre=p)
        users = {MCPTT[A], MCPTT[B]}
        done = self.wait("the server's ICE completed for both sessions", lambda: (
            e := [x for x in self.server_events("pre_established_session_ice")[before:] if x.get("user_id") in users])
            and {x["user_id"] for x in e if x.get("state") == "completed"} == users and e, timeout=20)
        self.check("the server's pre-established session ICE is completed, never failed",
                   all(x.get("state") == "completed" for x in done), events=done)
        call = self.cmd(A, "group", GROUP)
        self.check("alice's group call goes over her session", call["state"] == "established" and call["pre_established"], call=call)
        got = self.established(B)
        self.check("bob's leg arrived over his session", got["pre_established"], call=got)
        self.established(C)
        self.talk_and_verify(A, [B, C])
        self.talk_and_verify(B, [A, C])
        self.hangup(A)
        self.idle_everywhere([A, B, C])
        for c in (A, B):
            p = self.mcptt_pre_free(c, f"{c}'s session free after the call")
            self.check(f"{c}'s ICE stays completed after the call (keep-alives)", p.get("ice") == "completed", pre=p)
            self.cmd(c, "pre-session-release")

    def s131_pre_ice_nat(self) -> None:
        # RFC 8445 behind a NAT (a lab made with --nat-client client-a: alice's phone on its own network, mapped by a
        # router with MASQUERADE): her session's SDP names her private address, which the server cannot reach. ICE
        # completes all the same: the server learns her mapped address as a peer-reflexive candidate (§7.3.1.3) and
        # her agent its own (§7.2.5.3.1). Her call over the session then has speech and floor control both ways,
        # sent by the server to the selected pair (no latching on these legs).
        if not self.needs("nat_clients", "S131"):
            return
        nat = self.meta["nat_clients"].get(A)
        self.check("alice is the client behind the NAT", bool(nat), nat=self.meta["nat_clients"])
        before = len(self.server_events("pre_established_session_ice"))
        self.mcptt_pre_establish(A)
        p = self.wait("alice's session ICE completed", lambda: (p := self.mcptt_pre(A)).get("ice") == "completed" and p, timeout=25)
        self.check("alice's nominated local candidate is the NAT's mapping, not her SDP's address (RFC 8445 §8.1.2)",
                   p.get("ice_needs_updated_offer") is True, pre=p)
        done = self.wait("the server's ICE completed for alice's session", lambda: (
            e := [x for x in self.server_events("pre_established_session_ice")[before:] if x.get("user_id") == MCPTT[A]]) and e,
            timeout=20)
        self.check("the server's ICE of alice's session is completed", [x.get("state") for x in done] == ["completed"], events=done)
        call = self.cmd(A, "group", GROUP)
        self.check("alice's group call goes over her session", call["state"] == "established" and call["pre_established"], call=call)
        self.established(B)
        self.talk_and_verify(A, [B])
        self.talk_and_verify(B, [A])
        self.hangup(A)
        self.idle_everywhere([A, B, C])
        q = self.mcptt_pre_free(A, "alice's session free after the call")
        self.check("alice's ICE stays completed", q.get("ice") == "completed", pre=q)
        self.cmd(A, "pre-session-release")

    def s77_pre_private(self) -> None:
        # TS 24.379 §11.1.1.2.2.1: alice's private call over her session (Answer-Mode Auto in the entry).
        self.mcptt_pre_establish(A)
        call = self.cmd(A, "private", MCPTT[B])
        self.check("alice's private call goes over her session", call["pre_established"] and call["state"] == "established", call=call)
        self.established(B)
        self.talk_and_verify(A, [B])
        self.hangup(A)
        self.idle_everywhere([A, B])
        self.mcptt_pre_free(A, "alice's session free after the private call")
        # §11.1.1.2.2.2: bob holds a session and answers by hand: the call is offered by re-INVITE in it.
        self.mcptt_pre_establish(B)
        self.cmd(B, "answer-mode", "manual")
        try:
            result: dict = {}
            # Alice's manual call goes over her own session too (Answer-Mode Manual in the REFER's entry).
            t = threading.Thread(target=lambda: result.update(r=self.cmd(A, "private", MCPTT[B], "manual", ok=False, timeout=40)))
            t.start()
            ringing = self.wait("bob rings over his session", lambda: (c := self.call(B)) and c["state"] == "ringing" and c)
            self.check("bob's ringing call is over his session", ringing["pre_established"], call=ringing)
            time.sleep(1)
            self.cmd(B, "answer")
            t.join(30)
            r = result.get("r", {})
            self.check("alice's call is answered", r.get("ok") and r["result"]["state"] == "established" and r["result"]["pre_established"], error=r.get("error"))
            got = self.established(B)
            self.check("bob's answered call is over his session", got["pre_established"] and got.get("session_uri"), call=got)
            self.talk_and_verify(A, [B])
            self.talk_and_verify(B, [A])
            self.hangup(A)
            self.idle_everywhere([A, B])
            self.mcptt_pre_free(B, "bob's session free after the private call")
        finally:
            self.cmd(B, "answer-mode", "automatic", ok=False)
        self.cmd(A, "pre-session-release")
        self.cmd(B, "pre-session-release")

    def s78_pre_modify_release(self) -> None:
        # TS 24.379 §8.3.1.1: the user's modification (implicit floor request, by re-INVITE and by UPDATE); §8.4.1.1 the release.
        self.mcptt_pre_establish(A)
        m = self.cmd(A, "pre-session-modify", "implicit")
        self.check("alice's session now asks for implicit floor control", m["implicit"] and m["modified"] >= 1, pre=m)
        m = self.cmd(A, "pre-session-modify", "explicit", "update")
        self.check("and no longer, by UPDATE", not m["implicit"] and m["modified"] >= 2, pre=m)
        r = self.cmd(A, "pre-session-release")
        self.check("alice's release ends the session", r["state"] == "released" and r["release_reason"] == "released by the user", pre=r)
        call = self.cmd(A, "group", GROUP)
        self.check("the next call goes on demand", not call["pre_established"] and call["state"] == "established", call=call)
        self.hangup(A)
        self.idle_everywhere([A, B, C])

    def s79_pre_flow_loss(self) -> None:
        # The session survives the loss of the flow: refreshed with the new Contact once MCPTT is authorised again.
        p = self.mcptt_pre_establish(A)
        self.cmd(A, "drop-flow")
        q = self.wait("alice's MCPTT session back after the new registration",
                      lambda: (x := self.mcptt_pre(A)) and x["state"] == "established" and
                      (x["resumed"] + x["reestablished"]) > (p["resumed"] + p["reestablished"]) and x, timeout=90)
        self.check("alice's MCPTT session is kept or made anew", True, pre=q)
        call = self.cmd(A, "group", GROUP)
        self.check("a call goes over the session after the flow loss", call["pre_established"] and call["state"] == "established", call=call)
        self.established(B)
        self.talk_and_verify(A, [B])
        self.hangup(A)
        self.idle_everywhere([A, B, C])
        self.cmd(A, "pre-session-release")

    def s85_pre_replaces(self) -> None:
        # TS 24.379 §6.3.2.2.5.3 step 1: an emergency call reaches a member holding a session by an on-demand INVITE with
        # Replaces naming it (RFC 3891); the member ends the session once the call is accepted, and makes it again after.
        # Then §10.1.2.2.2.1 / §6.2.8.1.16: alice's own emergency group call over her session. Needs --priority.
        p = self.mcptt_pre_establish(B)
        self.cmd(A, "group", GROUP, "emergency", timeout=30)
        got = self.established(B)
        self.check("bob's emergency call came on demand, not over his session", not got["pre_established"], call=got)
        q = self.wait("bob's session replaced", lambda: (x := self.mcptt_pre(B)) and x["state"] == "replaced" and x)
        self.check("bob's session was replaced by the call (RFC 3891)", "replaced" in (q.get("release_reason") or ""), pre=q)
        self.talk_and_verify(A, [B])
        # The call took over the session's floor port (§6.2.3.1.1 6)): bob gets the floor after a quiet spell on it.
        self.talk_and_verify(B, [A])
        self.cmd(A, "priority", "emergency", "off")
        self.hangup(A)
        self.idle_everywhere([A, B, C])
        r = self.wait("bob's session made again after the call", lambda: (x := self.mcptt_pre(B)) and x["state"] == "established" and x, timeout=30)
        self.check("bob's session is made again after the call, a new dialog", r["call_id"] != p["call_id"] and r["reestablished"] >= 1, pre=r)
        self.cmd(B, "pre-session-release")
        self.mcptt_pre_establish(A)
        call = self.cmd(A, "group", GROUP, "emergency", timeout=30)
        self.check("alice's emergency group call goes over her session", call["pre_established"] and call["priority"] == "emergency", call=call)
        self.wait("bob's phone shows the emergency", lambda: (self.call(B) or {}).get("priority") == "emergency")
        self.check("bob's phone shows alice's emergency", True)
        self.cmd(A, "priority", "emergency", "off")
        self.hangup(A)
        self.idle_everywhere([A, B, C])
        self.cmd(A, "pre-session-release")

    # TS 24.379 annex G at the server and the other party (S86, S87): the in-progress imminent peril state of a group
    # cancelled with no call ongoing, and the emergency alert of an emergency private call raised and cancelled with it.

    def received_all(self, client: str, start: str, containing: str = "") -> list[str]:
        """Every message [client] received whose start line begins with [start] (and that contains [containing])."""
        blocks = [b for b in self.sip_trace(client).split("----- ") if " recv\n" in b.split("\n", 1)[0] + "\n"]
        return [b for b in blocks if b.split("\n", 1)[1].startswith(start) and containing in b]

    @staticmethod
    def call_id_of(message: str | None) -> str:
        return next((l.split(":", 1)[1].strip() for l in (message or "").splitlines() if l.lower().startswith("call-id:")), "?")

    @staticmethod
    def mcptt_bool(message: str | None, element: str) -> bool | None:
        """The value of an mcpttBoolean element of the message's MCPTT-Info (<emergency-ind>, <alert-ind>, ...); None
        when it has none."""
        m = re.search(rf"<(?:[\w-]+:)?{element}(?:\s[^>]*)?>\s*(?:<(?:[\w-]+:)?mcpttBoolean(?:\s[^>]*)?>\s*)?(true|false)", message or "")
        return None if m is None else m.group(1) == "true"

    def server_events(self, kind: str, server: str | None = None) -> list[dict]:
        """The MCPTT server's events of [kind] (the JSON lines it writes on its standard output), oldest first; or
        those of another [server] of the lab (mcdata-server, mcvideo-server)."""
        container = f"{self.meta['project']}-{server or self.meta.get('mcptt_server') or 'mcptt-server'}-1"
        out = subprocess.run(["docker", "logs", container], capture_output=True, text=True, timeout=60)
        events = []
        for line in out.stdout.splitlines():
            if line.startswith("{") and f'"{kind}"' in line:
                try:
                    e = json.loads(line)
                except ValueError:
                    continue
                if e.get("event") == kind:
                    events.append(e)
        return events

    def gdd_fetch(self, client: str, group: str = GROUP) -> dict:
        """The group's dynamic data as the server has it now (TS 24.379 §9.2.1.6, a fetch: Expires 0, one NOTIFY)."""
        entry = lambda: self.procedures(client)["group_dynamic_data"].get(group) or {}
        before = entry().get("notifications", 0)
        r = self.cmd(client, "gdd-subscribe", group, "fetch")
        if r.get("status") != 200:
            raise Failed(f"{client}'s group dynamic data fetch of {group}: {r}")
        return self.wait(f"{client} gets the dynamic data of {group}", lambda: (g := entry()).get("notifications", 0) > before and g,
                         timeout=15)

    def s86_imminent_state_cancel(self) -> None:
        """TS 24.379 §10.1.6.2.1 on a lab made with --priority and without --chat (which gives client-c
        <allow-cancel-imminent-peril>): after alice's imminent peril group call, the group stays in
        imminent peril at the server (its dynamic data says "in-peril", §9.2.1.6) and at every phone ("MIG 2", annex
        G.7). client-c, without <allow-cancel-imminent-peril> (§6.2.8.1.10), may not cancel it. alice cancels it with no
        call ongoing by an out-of-dialog MESSAGE (<imminentperil-ind> "false", the group, her client ID); the 2xx sets
        "MIG 1". The server clears the state (§10.1.6.3.1.1, §10.1.6.4.1.1: no "in-peril", its priority_changed event)
        and tells bob, client-c and alice herself in MESSAGEs that they answer 200 ("MIG 1", §12.1.1.3 6)); a new
        group call is then a normal one."""
        if not self.needs("priority", "S86"):
            return
        mig = lambda c: (self.services(c)["group_states"].get(GROUP) or {}).get("mig", "MIG 1: no-imminent-peril")
        others = [B, C]
        events_before = len(self.server_events("priority_changed"))
        self.cmd(A, "group", GROUP, "imminent", timeout=30)
        for c in others:
            self.wait(f"{c} joins the imminent peril call", lambda c=c: (x := self.call(c)) and x.get("state") == "established"
                      and x.get("priority") == "imminent", timeout=20)
        self.check("alice's imminent peril group call reaches bob and client-c as one", True)
        self.hangup(A)
        self.idle_everywhere([A, *others])
        cancelled = False
        try:
            g = self.gdd_fetch(A)
            self.check("after the call the server keeps the group in imminent peril, set by alice (dynamic data)",
                       g.get("group_status") == "in-peril" and g.get("modified_by") == MCPTT[A] and g.get("call_ongoing") is False, gdd=g)
            for c in (A, *others):
                self.check(f"{c}'s app keeps the group's imminent peril state (MIG 2)", mig(c) == "MIG 2: in-progress", mig=mig(c))
            refused = self.cmd(C, "imminent-state-cancel", GROUP, ok=False)
            self.check("client-c may not cancel the imminent peril state", not refused.get("ok"), reply=refused)
            g = self.gdd_fetch(A)
            self.check("the group is still in imminent peril at the server after client-c's attempt", g.get("group_status") == "in-peril", gdd=g)
            notices = {c: len(self.received_all(c, "MESSAGE ", "imminentperil-ind")) for c in (A, *others)}
            r = self.cmd(A, "imminent-state-cancel", GROUP, timeout=30)
            cancelled = True
            self.check("alice cancels it with no call ongoing; the 2xx sets MIG 1",
                       r.get("in_call") is False and r.get("mig") == "MIG 1: no-imminent-peril", result=r)
            message = self.last_sent(A, "MESSAGE ", "imminentperil-ind") or ""
            self.check("alice's MESSAGE: <imminentperil-ind> false, the group, her client ID, no emergency or alert",
                       self.mcptt_bool(message, "imminentperil-ind") is False and GROUP in message and "mcptt-client-id" in message
                       and self.mcptt_bool(message, "emergency-ind") is None and self.mcptt_bool(message, "alert-ind") is None)
            self.check("the server accepted it (200)", self.last_received(A, "SIP/2.0 200", self.call_id_of(message)) is not None)
            g = self.gdd_fetch(A)
            self.check("the server no longer has the group in imminent peril (dynamic data)", g.get("group_status") is None, gdd=g)
            changed = [e for e in self.server_events("priority_changed")[events_before:] if e.get("group_id") == GROUP]
            self.check("the server's last priority change of the group is alice's, to normal",
                       bool(changed) and changed[-1].get("priority") == "normal" and changed[-1].get("user_id") == MCPTT[A],
                       events=changed[-3:])
            for c in (*others, A):
                who = "alice herself" if c == A else c
                try:
                    got = self.wait(f"{c} is told of the cancellation", lambda c=c: next((m for m in self.received_all(c, "MESSAGE ", "imminentperil-ind")[notices[c]:]
                                    if self.mcptt_bool(m, "imminentperil-ind") is False), None), timeout=15)
                except Failed:
                    got = None
                self.check(f"{who} gets the server's MESSAGE with <imminentperil-ind> false and answers 200",
                           got is not None and self.last_sent(c, "SIP/2.0 200", self.call_id_of(got)) is not None)
                if c != A:
                    try:
                        self.wait(f"{c} is back to MIG 1", lambda c=c: mig(c) == "MIG 1: no-imminent-peril", timeout=10)
                    except Failed:
                        pass
                    self.check(f"{c}'s app clears the group's imminent peril state (MIG 1)", mig(c) == "MIG 1: no-imminent-peril", mig=mig(c))
            self.cmd(B, "group", GROUP, timeout=30)
            got = self.established(A)
            self.check("a new group call on the group is a normal one at both ends",
                       got.get("priority") == "normal" and (self.call(B) or {}).get("priority") == "normal", call=got)
            self.hangup(B)
            self.idle_everywhere([A, *others])
        finally:
            if not cancelled:
                # Leave the group as the next scenarios expect it.
                self.cmd(A, "imminent-state-cancel", GROUP, ok=False, timeout=30)

    def s87_private_emergency_alert(self) -> None:
        """TS 24.379 §6.2.8.3 on a lab made with --private-services --priority: alice's emergency private call to bob with
        her emergency alert (§11.1.1.2.1.1 step 10 a), §6.2.8.3.2 3)): the INVITE carries <emergency-ind> and <alert-ind>
        "true" with her Emergency location report; the 2xx gives "MEPC 3", "MEPP 2", "MPEA 3" (§6.2.8.3.4) and the MCPTT
        emergency state. bob's INVITE from the server carries alice's emergency and alert ("MEPP 2"). alice cancels the
        emergency with her alert (§6.2.8.3.6 third case, §11.1.1.2.1.4: <emergency-ind> and <alert-ind> "false", "MPEA
        4", then on the 2xx "MPEA 1", "MEPP 1", "MEPC 1", the emergency state cleared); the server drops her alert (its
        private_priority_changed event) and re-INVITEs bob with both "false" (§11.1.1.4.5, §11.1.1.2.1.3: "MEPP 1")."""
        if not self.needs("private_services", "S87"):
            return
        states = lambda c: (self.call(c) or {}).get("annex_g") or {}
        priority = lambda c: (self.call(c) or {}).get("priority")
        emergency_state = lambda c: self.alerts(c).get("emergency_state", {}).get("mcptt")
        # The alert's Emergency location report (§6.2.9.1) needs a position: a fixed one, as a GPS fix.
        self.cmd(A, "location-position", "48.8566", "2.3522")
        try:
            invites = len(self.received_all(B, "INVITE ", "emergency-ind"))
            call = self.cmd(A, "private", MCPTT[B], "auto", "emergency", "alert", timeout=30)
            self.check("alice's emergency private call with her alert is established, on demand", call["state"] == "established"
                       and call["priority"] == "emergency" and not call["pre_established"], call=call)
            invite = self.last_sent(A, "INVITE ", "alert-ind") or ""
            self.check("alice's INVITE: <emergency-ind> and <alert-ind> true, with her Emergency location report",
                       self.mcptt_bool(invite, "emergency-ind") is True and self.mcptt_bool(invite, "alert-ind") is True
                       and "application/vnd.3gpp.mcptt-location-info+xml" in invite)
            try:
                own = self.wait("alice's alert initiated (MPEA 3)", lambda: (s := states(A)).get("mpea") == "MPEA 3: emergency-alert-initiated" and s, timeout=10)
            except Failed:
                own = states(A)
            self.check("the 2xx: MEPC 3, MEPP 2, MPEA 3 at alice", own == {"mepc": "MEPC 3: emergency-pc-granted",
                       "mepp": "MEPP 2: in-progress", "mpea": "MPEA 3: emergency-alert-initiated"}, states=own)
            self.check("alice is in the MCPTT emergency state", emergency_state(A) is True)
            self.established(B)
            self.wait("bob's phone shows the emergency private call", lambda: priority(B) == "emergency")
            got = self.wait("bob receives the INVITE", lambda: (x := self.received_all(B, "INVITE ", "emergency-ind")[invites:]) and x[0])
            self.check("bob's INVITE from the server carries alice's emergency and her alert",
                       self.mcptt_bool(got, "emergency-ind") is True and self.mcptt_bool(got, "alert-ind") is True and MCPTT[A] in got)
            self.check("bob's app has the call's emergency in progress (MEPP 2)", states(B).get("mepp") == "MEPP 2: in-progress", states=states(B))
            invites = len(self.received_all(B, "INVITE ", "emergency-ind"))
            events_before = len(self.server_events("private_priority_changed"))
            r = self.cmd(A, "priority", "emergency", "off", "alert", timeout=30)
            self.check("alice cancels the emergency with her alert", r == "normal", result=r)
            reinvite = self.last_sent(A, "INVITE ", "emergency-ind") or ""
            self.check("alice's re-INVITE: <emergency-ind> and <alert-ind> false",
                       self.mcptt_bool(reinvite, "emergency-ind") is False and self.mcptt_bool(reinvite, "alert-ind") is False)
            try:
                own = self.wait("alice's alert cancelled (MPEA 1)", lambda: (s := states(A)).get("mpea") == "MPEA 1: no-alert" and s, timeout=10)
            except Failed:
                own = states(A)
            self.check("the 2xx: MEPC 1, MEPP 1, MPEA 1 at alice", own == {"mepc": "MEPC 1: emergency-pc-capable",
                       "mepp": "MEPP 1: no-emergency", "mpea": "MPEA 1: no-alert"}, states=own)
            self.check("alice is out of the MCPTT emergency state", emergency_state(A) is False)
            changed = [e for e in self.server_events("private_priority_changed")[events_before:] if e.get("user_id") == MCPTT[A]]
            self.check("the server ends the call's emergency and drops alice's alert",
                       bool(changed) and changed[-1].get("priority") == "normal" and changed[-1].get("alerts") == [], events=changed[-3:])
            self.wait("bob's phone shows the emergency cancelled", lambda: priority(B) == "normal")
            got = self.wait("bob receives the re-INVITE", lambda: (x := self.received_all(B, "INVITE ", "emergency-ind")[invites:]) and x[-1])
            self.check("bob's re-INVITE from the server cancels alice's emergency and her alert",
                       self.mcptt_bool(got, "emergency-ind") is False and self.mcptt_bool(got, "alert-ind") is False)
            self.check("bob's app has the call's emergency over (MEPP 1)", states(B).get("mepp") == "MEPP 1: no-emergency", states=states(B))
            self.hangup(A)
            self.idle_everywhere([A, B])
        finally:
            self.cmd(A, "location-position", "clear", ok=False)

    def s88_adhoc_priority_states(self) -> None:
        """TS 24.379 annex G.15 to G.20 on a lab made with --priority (alice has the fixture's ad hoc priority and alert
        rights): alice's emergency ad hoc call to bob and client-c (§6.2.8.1.21: <adhoc-emergency-ind>, "MEAGC 2", "MEAG
        4"; its 2xx §6.2.8.1.22: "MEAGC 3", "MEAG 2"; the MCPTT emergency state set); bob, invited, "MEAG 2"
        (§17.2.2.1.2 4)); alice's release for all ("MEAG 3", then §6.2.8.1.27 and G.15 "MEAG 1", the emergency state
        cleared, G.1); bob's call released by the server ("MEAG 1"). An imminent peril ad hoc call (§6.2.8.1.25,
        §6.2.8.1.22 2): "MIAGC 3", "MIAG 2"; bob "MIAG 2"). alice's ad hoc emergency alert (§12.1A.1.1: "AH-MEA 3", the
        emergency state set); in that state a normal ad hoc call is an emergency one (§17.2.2.1.1 15)), and its release
        leaves the state set (G.1: an ad hoc alert outstanding); the alert's cancellation ("AH-MEA 4", the receipt "AH-MEA
        1", §12.1A.1.2) clears it."""
        if not self.needs("priority", "S88"):
            return
        states = lambda c: (self.call(c) or {}).get("annex_g") or {}
        released = lambda c: (self.last_released(c) or {}).get("annex_g") or {}
        emergency_state = lambda c: self.alerts(c).get("emergency_state", {}).get("mcptt")
        adhoc_alert = lambda c: self.alerts(c).get("adhoc_alert_state")
        initial = {"meag": "MEAG 1: no-emergency", "meagc": "MEAGC 1: emergency-gc-capable",
                   "miag": "MIAG 1: no-imminent-peril", "miagc": "MIAGC 1: imminent-peril-gc-capable"}
        # 1. The emergency ad hoc call.
        call = self.cmd(A, "adhoc", "emergency", MCPTT[B], MCPTT[C], timeout=30)
        self.check("alice's emergency ad hoc call is established", call["state"] == "established" and call["priority"] == "emergency", call=call)
        invite = self.last_sent(A, "INVITE ", "adhoc-emergency-ind") or ""
        self.check("alice's INVITE carries <adhoc-emergency-ind> true and a Resource-Priority",
                   self.mcptt_bool(invite, "adhoc-emergency-ind") is True and "Resource-Priority:" in invite)
        self.check("the 2xx: MEAGC 3, MEAG 2 at alice (§6.2.8.1.22)", states(A) == {**initial, "meag": "MEAG 2: in-progress",
                   "meagc": "MEAGC 3: emergency-call-granted"}, states=states(A))
        self.check("alice is in the MCPTT emergency state (§6.2.8.1.21 1))", emergency_state(A) is True)
        self.established(B)
        got = self.wait("bob's call shows the ad hoc group's emergency (MEAG 2)",
                        lambda: (s := states(B)).get("meag") == "MEAG 2: in-progress" and s, timeout=10)
        self.check("bob, invited, has MEAG 2 and the call as an emergency (§17.2.2.1.2 4))",
                   got == {**initial, "meag": "MEAG 2: in-progress"} and (self.call(B) or {}).get("priority") == "emergency", states=got)
        self.check("bob is not in the MCPTT emergency state", emergency_state(B) is False)
        self.talk_and_verify(A, [B], seconds=2)
        self.cmd(A, "adhoc-release")
        self.idle_everywhere([A, B, C])
        bye = self.last_sent(A, "BYE ") or ""
        self.check("alice releases it for all (BYE with Reason User requested release)", "User requested release" in bye)
        self.check("alice's released call: MEAG 1, MEAGC 1 (§6.2.8.1.27, G.15)", released(A) == initial, states=released(A))
        self.check("alice's emergency state cleared with her release (G.1)", emergency_state(A) is False)
        self.check("bob's call released by the server: MEAG 1 (G.15)", released(B) == initial, states=released(B))
        # 2. The imminent peril ad hoc call.
        call = self.cmd(A, "adhoc", "imminent", MCPTT[B], timeout=30)
        invite = self.last_sent(A, "INVITE ", "imminentperil-ind") or ""
        self.check("alice's imminent peril ad hoc call: <imminentperil-ind> true", call["state"] == "established"
                   and self.mcptt_bool(invite, "imminentperil-ind") is True and self.mcptt_bool(invite, "adhoc-emergency-ind") is None)
        self.check("the 2xx: MIAGC 3, MIAG 2 at alice (§6.2.8.1.22 2))", states(A) == {**initial, "miag": "MIAG 2: in-progress",
                   "miagc": "MIAGC 3: imminent-peril-call-granted"}, states=states(A))
        self.established(B)
        got = self.wait("bob's call shows the imminent peril (MIAG 2)", lambda: (s := states(B)).get("miag") == "MIAG 2: in-progress" and s, timeout=10)
        self.check("bob, invited, has MIAG 2 (§17.2.2.1.2 5))", got == {**initial, "miag": "MIAG 2: in-progress"}, states=got)
        self.cmd(A, "adhoc-release")
        self.idle_everywhere([A, B])
        self.check("alice's released imminent peril call: MIAG 1, MIAGC 1", released(A) == initial, states=released(A))
        self.check("alice is still out of the MCPTT emergency state", emergency_state(A) is False)
        # 3. The ad hoc emergency alert, and an ad hoc call in the emergency state it sets.
        self.cmd(A, "location-position", "48.8566", "2.3522")
        try:
            r = self.cmd(A, "adhoc-alert", f"affiliated:{GROUP}", "mcptt")
            self.check("alice's ad hoc alert is sent", r["result"].startswith("Ad hoc alert sent"), result=r["result"])
            st = self.wait("alice's ad hoc alert initiated (AH-MEA 3)",
                           lambda: adhoc_alert(A) == "AH-MEA 3: adhoc-emergency-alert-initiated" or None, timeout=10)
            self.check("AH-MEA 3 at alice, in the MCPTT emergency state (§12.1A.1.1, G.1)", st is True and emergency_state(A) is True,
                       state=adhoc_alert(A))
            self.wait("bob receives the ad hoc alert", lambda: (x := self.alert_from(B, "alice")) and x["adhoc"] and x)
            call = self.cmd(A, "adhoc", MCPTT[B], timeout=30)
            invite = self.last_sent(A, "INVITE ", "session-type>adhoc") or ""
            self.check("in the emergency state, alice's ad hoc call is an emergency one (§17.2.2.1.1 15))",
                       call["priority"] == "emergency" and self.mcptt_bool(invite, "adhoc-emergency-ind") is True, call=call)
            self.check("its states: MEAGC 3, MEAG 2", states(A).get("meagc") == "MEAGC 3: emergency-call-granted", states=states(A))
            self.established(B)
            self.cmd(A, "adhoc-release")
            self.idle_everywhere([A, B])
            self.check("its release leaves the emergency state set: the ad hoc alert is outstanding (G.1)", emergency_state(A) is True)
            # The call that follows the ad hoc group emergency alert (§17.2.2.1.1 step 10 b) NOTE 1, d) iv)): to the
            # alert's ad hoc group, with <adhoc-grp-emg-alert-grp-ind>, no list and no criteria; an emergency ad hoc
            # group call in the emergency state the alert set (step 15, G.20); the server invites the alert's
            # participants (§17.4.2.2 12) d)): bob and client-c, affiliated to the group of the criteria.
            alert_group = ((self.alerts(A).get("adhoc") or {}).get("mcptt") or {}).get("group") or ""
            call = self.cmd(A, "adhoc", "alert-group", timeout=30)
            invite = self.last_sent(A, "INVITE ", "adhoc-grp-emg-alert-grp-ind") or ""
            self.check("alice's call following her ad hoc alert names the alert's ad hoc group with <adhoc-grp-emg-alert-grp-ind> true",
                       alert_group.startswith("sip:") and call["state"] == "established" and call.get("group") == alert_group
                       and self.mcptt_bool(invite, "adhoc-grp-emg-alert-grp-ind") is True
                       and re.search(rf"mcptt-request-uri[^>]*>\s*(?:<[^>]*>)?\s*{re.escape(alert_group)}", invite) is not None,
                       group=alert_group, call=call, invite=invite[-1500:])
            self.check("it carries no resource list and no criteria (NOTE 6), and is an emergency ad hoc group call (step 15)",
                       "resource-lists" not in invite and "call-participants-criteria" not in invite
                       and self.mcptt_bool(invite, "adhoc-emergency-ind") is True and "Resource-Priority:" in invite
                       and call["priority"] == "emergency" and self.mcptt_bool(invite, "adhoc-alert-ind") is None, call=call)
            for c in (B, C):
                try:
                    got = self.established(c)
                except Failed:
                    got = self.call(c) or {}
                self.check(f"{c}, a participant of the alert, is invited to the alert's ad hoc group call (§17.4.2.2 12) d))",
                           got.get("type") == "adhoc" and got.get("group") == alert_group and got.get("priority") == "emergency", call=got)
            self.talk_and_verify(A, [B, C], seconds=2)
            self.cmd(A, "adhoc-release")
            self.idle_everywhere([A, B, C])
            # A receiver of the alert calls its ad hoc group the same way (the group learned in §12.1A.1.3).
            received = (self.alert_from(B, "alice") or {}).get("group")
            call = self.cmd(B, "adhoc", "alert-group", timeout=30)
            invite = self.last_sent(B, "INVITE ", "adhoc-grp-emg-alert-grp-ind") or ""
            self.check("bob, who received the alert, calls its ad hoc group", received == alert_group and call["state"] == "established"
                       and call.get("group") == alert_group and self.mcptt_bool(invite, "adhoc-grp-emg-alert-grp-ind") is True,
                       received=received, call=call)
            try:
                got = self.established(A)
            except Failed:
                got = self.call(A) or {}
            self.check("alice is invited to bob's call of her alert's ad hoc group", got.get("type") == "adhoc" and got.get("group") == alert_group, call=got)
            self.cmd(B, "adhoc-release")
            self.idle_everywhere([A, B, C])
            self.check("the emergency state is still set after the calls: the alert is outstanding (G.1)", emergency_state(A) is True)
            self.cmd(A, "adhoc-alert", "cancel")
            got = self.wait("alice's ad hoc alert ended by the receipt (AH-MEA 1)",
                            lambda: adhoc_alert(A) == "AH-MEA 1: no-adhoc-alert" or None, timeout=15)
            events = [e for e in self.alerts(A)["events"] if "own ad hoc alert" in e]
            self.check("the cancellation went through AH-MEA 4 to AH-MEA 1 on the receipt (§12.1A.1.2)", got is True and
                       any("AH-MEA 4" in e for e in events) and any("receipt" in e and "AH-MEA 1" in e for e in events), events=events[-6:])
            self.check("alice is out of the MCPTT emergency state", emergency_state(A) is False)
            self.wait("the ad hoc alert leaves bob's phone", lambda: self.alert_from(B, "alice") is None)
        finally:
            self.cmd(A, "location-position", "clear", ok=False)

    def s120_acknowledged_call(self) -> None:
        """TS 24.379 §6.3.3.3 on a lab made with --fixture-arg=--acknowledged-groups (openmcs-server
        tools/prepare-prearranged-test.py add_acknowledged_groups): the groups <group>-ackproceed and <group>-ackabandon
        have bob as their required member (<on-network-required>), timer TNG1 of 4 s and one member enough to start;
        alice's user profile has <allow-to-receive-non-acknowledged-users-information>. Bob answers manually and stays
        silent. "proceed": alice's call is answered 200 (OK) with warning 111 once TNG1 expires, shown as proceeded
        without all required members, and the SIP INFO request that follows its ACK lists bob in <non-acknowledged-user>,
        answered 200 (OK) and shown with the call; client-c is in the call. "abandon": alice's call fails with 480 and
        warning 112, shown as abandoned."""
        if "--acknowledged-groups" not in (self.meta.get("fixture_args") or []):
            print("  [SKIP] S120 needs a lab made with --fixture-arg=--acknowledged-groups")
            self.skipped_parts.append("S120 (no --fixture-arg=--acknowledged-groups)")
            return
        proceed, abandon = GROUP.replace("@", "-ackproceed@"), GROUP.replace("@", "-ackabandon@")
        clients = (A, B, C)
        for c in clients:
            self.cmd(c, "monitor", proceed, abandon)
            s = self.wait(f"{c} affiliated to the acknowledged groups", lambda c=c: (s := self.status(c)) and all(
                s["mcptt"]["affiliations"].get(g) == "affiliated" for g in (proceed, abandon)) and s, timeout=20)
            self.check(f"{c} is affiliated to {proceed} and {abandon}", bool(s))
        self.cmd(B, "answer-mode", "manual")
        try:
            started = time.monotonic()
            call = self.cmd(A, "group", proceed, timeout=40)
            took = time.monotonic() - started
            ack = call.get("acknowledged_call") or {}
            self.check("alice's call on the 'proceed' group is established", call["state"] == "established", call=call["state"])
            self.check("its 200 (OK) waited for TNG1 (4 s) while bob stayed silent", took >= 3.5, seconds=round(took, 1))
            self.check("alice is shown the call proceeded without all required members (warning 111, §6.3.3.3 1) a) ii))",
                       ack.get("proceeded_without_required") is True, acknowledged_call=ack)
            got = self.wait("the <non-acknowledged-user> list", lambda: (c := self.call(A)) and
                            (c.get("acknowledged_call") or {}).get("non_acknowledged_users") and c, timeout=10)
            users = got["acknowledged_call"]["non_acknowledged_users"]
            self.check("the SIP INFO request's <non-acknowledged-user> list names bob, shown with alice's call (§6.3.3.3)",
                       users == [MCPTT[B]], users=users)
            info = [b for b in self.sip_trace(A).split("----- ") if " send" in b.split("\n", 1)[0]
                    and b.split("\n", 1)[-1].startswith("SIP/2.0 200")
                    and "CSeq:" in b and " INFO" in b.split("CSeq:", 1)[1].split("\n", 1)[0]]
            self.check("alice answered the SIP INFO request 200 (OK) (RFC 6086)", bool(info))
            self.check("client-c is in the call", bool(self.established(C)))
            ringing = self.call(B)
            self.check("bob was invited and has not answered", bool(ringing) and ringing["state"] == "ringing", call=ringing)
            if ringing:
                self.cmd(B, "reject", ok=False)
            self.hangup(A)
            self.idle_everywhere([A, B, C])
            r = self.cmd(A, "group", abandon, ok=False, timeout=40)
            self.check("alice's call on the 'abandon' group fails with 480 and warning 112 (§6.3.3.3 2) a))",
                       not r.get("ok") and "480" in (r.get("error") or "") and "112" in (r.get("error") or ""), error=r.get("error"))
            last = self.last_released(A) or {}
            self.check("alice is shown the call was abandoned", (last.get("acknowledged_call") or {}).get("outcome") == "abandoned",
                       acknowledged_call=last.get("acknowledged_call"))
            self.idle_everywhere([A, B, C])
        finally:
            self.cmd(B, "answer-mode", "automatic", ok=False)
            for c in clients:
                self.cmd(c, "monitor", "none", ok=False)

    def s93_register_authorisation(self) -> None:
        """TS 24.379, TS 24.281 and TS 24.282 §7.2.1 with §7.3.2 on a lab made with --fixture-arg=--register-auth
        (`mcptt.authorise_by_register` for every client): each service is authorised by a REGISTER on the client's
        registration that carries the service's info body with the access token and the client ID, which the SIP core
        passes to the service's server in a third-party REGISTER (TS 24.229 §5.4.1.7); no poc-settings PUBLISH carries
        a token (§7.2.2); the MCPTT and MCVideo service settings go by the PUBLISH of §7.2.3. The servers authorised the
        users from the third-party REGISTERs. A log-off (the settings removed, then the de-registration) and a log-on
        authorise by REGISTER again, and a group call reaches everyone."""
        if "--register-auth" not in (self.meta.get("fixture_args") or []):
            print("  [SKIP] S93 needs a lab made with --fixture-arg=--register-auth")
            self.skipped_parts.append("S93 (no --fixture-arg=--register-auth)")
            return
        services = [s for s in ("mcptt", "mcdata", "mcvideo") if s in self.status(A)]
        for c in self.devices:
            s = self.ready(c)
            for service in services:
                self.check(f"{c} {service} authorised by REGISTER", s[service]["authorised"] and s[service].get("by_register") is True,
                           state=s[service])
        sent = lambda c: [b for b in self.sip_trace(c).split("----- ") if " send\n" in b.split("\n", 1)[0] + "\n"]
        for c in self.devices:
            blocks = sent(c)
            registers = [b for b in blocks if b.split("\n", 1)[1].startswith("REGISTER ")]
            ids = {self.call_id_of(b) for b in registers}
            for service in services:
                body = [b for b in registers if f"application/vnd.3gpp.{service}-info+xml" in b]
                self.check(f"{c} sent a REGISTER with the {service}-info: the access token and the client ID (§7.2.1 1), 2))",
                           bool(body) and f"{service}-access-token" in body[-1] and f"{service}-client-id" in body[-1]
                           and "poc-settings" not in body[-1], count=len(body), register=(body[-1] if body else "")[:1200])
            self.check(f"{c}'s REGISTERs are on one registration (one Call-ID)", len(ids) == 1, call_ids=sorted(ids))
            publishes = [b for b in blocks if b.split("\n", 1)[1].startswith("PUBLISH ") and "poc-settings" in b]
            self.check(f"{c} sent no poc-settings PUBLISH with an access token (§7.2.2 not used)",
                       not any("access-token" in b for b in publishes), count=len(publishes))
            settings = [e for e in self.cmd(c, "events", "400") if "service settings after the authorisation by REGISTER" in e]
            self.check(f"{c} set the MCPTT and MCVideo service settings by PUBLISH after it (§7.2.3)",
                       any("MCPTT" in e and e.rstrip().endswith("200") for e in settings)
                       and ("mcvideo" not in services or any("MCVIDEO" in e and e.rstrip().endswith("200") for e in settings)),
                       events=settings[-6:])
        # The servers: each authorised the users from the SIP core's third-party REGISTERs (§7.3.2).
        # (the events name the public user identity, the To of the third-party REGISTER, §7.3.2 1)).
        users = lambda events: {e.get("user") for e in events}
        impu = {c: self.status(c)["user"] for c in self.devices}
        got = users(self.server_events("service_authorized_by_register"))
        self.check("the MCPTT server authorised alice, bob and client-c from third-party REGISTERs (§7.3.2)",
                   set(impu.values()) <= got, users=sorted(u for u in got if u))
        for service, server, kind in (("mcdata", "mcdata-server", "mcdata_authorised_by_register"),
                                      ("mcvideo", "mcvideo-server", "service_authorized_by_register")):
            if service not in services:
                continue
            got = users(self.server_events(kind, server))
            self.check(f"the {service} server authorised the three users from third-party REGISTERs", set(impu.values()) <= got,
                       users=sorted(u for u in got if u))
        # Log-off and log-on: by REGISTER again.
        before = len([e for e in self.server_events("service_authorized_by_register") if e.get("user") == impu[B]])
        off = self.cmd(B, "log-off", timeout=90)
        self.check("bob logs off: the settings publications removed, then the de-registration",
                   off.get("logged_off") is True and off.get("deregistered") == 200
                   and all(v == 200 for v in (off.get("log_off") or {}).values()) and "mcptt" in (off.get("log_off") or {}), status=
                   {k: off.get(k) for k in ("logged_off", "log_off", "deregistered")})
        self.check("bob's services are no longer authorised", not any(off[s]["authorised"] for s in services))
        self.cmd(B, "log-on")
        s = self.wait("bob is ready after the log-on", lambda: (s := self.status(B))["phase"] == "ready" and all(
            s[x]["authorised"] for x in services) and s["mcptt"]["affiliations"].get(GROUP) == "affiliated" and s, timeout=90)
        self.check("bob is authorised by REGISTER again after the log-on, and affiliated",
                   all(s[x].get("by_register") is True for x in services), mcptt=s["mcptt"])
        after = self.wait("the MCPTT server authorises bob again", lambda: (n := len(
            [e for e in self.server_events("service_authorized_by_register") if e.get("user") == impu[B]])) > before and n, timeout=15)
        self.check("the MCPTT server authorised bob again from a third-party REGISTER", after > before, before=before, after=after)
        self.group_call_reaches(A, [B, C])

    # The announced private call transfer (TS 24.379 §11.1.8.2.3, §11.1.8.2.2, §11.1.1.2.1.3 5A)): to a user the
    # requester is already in a call with (S90), and with the calls over pre-established sessions (S91). The lab needs
    # --private-services; S91 also --pre-established.

    def end_calls(self, clients) -> None:
        """Every call of [clients] ended (an announced transfer leaves two at the requester)."""
        for c in clients:
            for _ in range(3):
                if not self.call(c):
                    break
                self.cmd(c, "hangup", ok=False)

    def announced_complete(self, held_peer: str, target: str) -> None:
        """alice completes her announced transfer of [held_peer] to [target]: the transferred user calls the target, that
        call takes the place of alice's (RFC 3891, the target's dialog named) or reaches the target, alice is told of
        the success and both her calls end (§11.1.8.2.1 2), 2) a)); the two others are left talking."""
        self.cmd(A, "transfer", MCPTT[target], "complete")
        got = self.wait(f"{target} is in a call with {held_peer}", lambda: (cs := self.all_calls(target)) and len(cs) == 1
                        and cs[0]["peer"] == MCPTT[held_peer] and cs[0]["state"] == "established" and cs[0], timeout=20)
        self.check(f"{target}'s one call is with {held_peer}", True, call=got)
        self.wait("alice's calls end", lambda: not self.all_calls(A), timeout=20)
        outcome = next((o for o in reversed(self.services(A)["outcomes"]) if o["type"] == "transfer-private-call-response"), None)
        self.check("alice is told of the success", outcome is not None and outcome["outcome"] == "success", outcome=outcome)
        bob = self.wait(f"{held_peer}'s one call is with {target}", lambda: (cs := self.all_calls(held_peer)) and len(cs) == 1
                        and cs[0]["peer"] == MCPTT[target] and cs[0], timeout=15)
        self.check(f"{held_peer} is left in the call with {target}", bob["state"] == "established", call=bob)
        self.talk_and_verify(held_peer, [target], seconds=2)
        self.talk_and_verify(target, [held_peer], seconds=2)

    def s90_announced_transfer_existing(self) -> None:
        """alice, in a call with client-c, announces the transfer of client-c to bob (§11.1.8.2.3 1), 2)): client-c
        held, bob called with <transfer-announced-ind>, bob's 200 (OK) naming his dialog (§6.2.3.1.1 7a)), passed on by
        the server. Then she transfers bob to client-c instead, client-c being already in a call with her (step 3)): bob
        is held and client-c's call re-INVITEd with <transfer-announced-ind> and its media as established. The server
        passes the re-INVITE on to client-c (§11.1.1.3.1.3, §6.3.2.1.9), whose 200 (OK) names its dialog (§11.1.1.2.1.3
        5A)); the <replaces-header-value> comes back to alice (3) c)), who completes the transfer: bob, the transferred
        user (the one allowed to force automatic commencement in this lab), calls client-c with Replaces (§11.1.8.2.2
        3), §11.1.1.2.1.1 14) b1)), which takes alice's call's place at client-c (RFC 3891)."""
        if not self.needs("private_services", "S90"):
            return
        try:
            self.cmd(A, "private", MCPTT[C], "auto")
            self.established(C)
            placed = self.cmd(A, "transfer", MCPTT[B], "announced")
            self.check("alice's call to bob is established", placed["state"] == "established" and placed["peer"] == MCPTT[B], call=placed)
            held = next((c for c in self.all_calls(A) if c["peer"] == MCPTT[C]), {})
            self.check("alice's call with client-c is on hold (RFC 5359 §2.1)", held.get("held"), call=held)
            invite = self.last_sent(A, "INVITE ", "<transfer-announced-ind>true</transfer-announced-ind>") or ""
            to_b = self.call_id_of(invite)
            self.check("alice's INVITE to bob carries <transfer-announced-ind> true", MCPTT[B] in invite)
            named = self.last_sent(B, "SIP/2.0 200", "replaces-header-value") or ""
            self.check("bob's 200 (OK) names his dialog (<replaces-header-value>, §6.2.3.1.1 7a))", bool(named))
            announced = self.services(A)["announced_transfer"] or {}
            self.check("alice has bob's dialog, passed on by the server (§11.1.8.2.3 2) b))",
                       announced.get("state") == "announcing" and bool(announced.get("replaces")), announced=announced)
            # Step 3): bob to client-c, alice being in a call with client-c already.
            r = self.cmd(A, "transfer", MCPTT[C], "announced", ok=False)
            sent = [b for b in self.sip_trace(A).split("----- ") if " send\n" in b.split("\n", 1)[0] + "\n"
                    and b.split("\n", 1)[1].startswith("INVITE ") and "<transfer-announced-ind>true</transfer-announced-ind>" in b]
            reinvite = sent[-1] if sent else ""
            c_call = self.call_id_of(reinvite)
            self.check("alice re-INVITEs client-c's call with <transfer-announced-ind> true (§11.1.8.2.3 3) a))",
                       len(sent) >= 2 and c_call != to_b and "a=sendonly" in reinvite, call_id=c_call)
            self.check("step 3) c): the transfer to client-c is announced", r.get("ok") is True, result=r)
            passed = self.last_received(C, "INVITE ", "transfer-announced-ind>true<") or ""
            self.check("the server passes the re-INVITE on to client-c (§11.1.1.3.1.3, §6.3.2.1.9)", bool(passed),
                       call_id=self.call_id_of(passed))
            c_named = self.last_sent(C, "SIP/2.0 200", "replaces-header-value") or ""
            self.check("client-c's 200 (OK) names its dialog (§11.1.1.2.1.3 5A))",
                       bool(c_named) and self.call_id_of(c_named) == self.call_id_of(passed))
            answered = self.last_received(A, "SIP/2.0 200", "replaces-header-value") or ""
            self.check("alice's re-INVITE is answered 200 (OK) with client-c's <replaces-header-value>",
                       self.call_id_of(answered) == c_call, call_id=self.call_id_of(answered))
            announced = self.services(A)["announced_transfer"] or {}
            self.check("the announced transfer is now of bob to client-c", announced.get("transferred") == MCPTT[B]
                       and announced.get("target") == MCPTT[C] and announced.get("existing") and bool(announced.get("replaces")),
                       announced=announced)
            m = re.search(r"<(?:[\w-]+:)?replaces-header-value>([^;<]+);", c_named)
            c_dialog = m.group(1) if m else "?"
            self.announced_complete(B, C)
            # The server's leg to client-c is a dialog of its own: the Replaces names the one client-c's 200 (OK) named.
            replacing = self.last_sent(B, "INVITE ", "Replaces:") or ""
            self.check("bob's INVITE to client-c carries Replaces naming client-c's dialog",
                       any(l.lower().startswith("replaces:") and c_dialog in l for l in replacing.splitlines()), call_id=c_dialog)
            got = self.last_received(C, "INVITE ", "Replaces:") or ""
            self.check("client-c gets the call with Replaces naming its dialog (RFC 3891)",
                       any(l.lower().startswith("replaces:") and c_dialog in l for l in got.splitlines()))
        finally:
            self.end_calls([B, C, A])
            self.cmd(A, "transfer", MCPTT[C], "cancel", ok=False)
        self.idle_everywhere([A, B, C])

    def s91_announced_transfer_pre(self) -> None:
        """The announced transfer with calls over pre-established sessions (TS 24.379 §8), as the Linux client:
        1) alice's call with bob over her session: the hold is a re-INVITE in her session's dialog with the call's
           MCPTT-Info, which the server applies to the call; the call to client-c goes on demand; once the transfer
           succeeds alice leaves the held call by REFER "BYE" and keeps her session;
        2) bob, the transferred user, has his call with alice over his session (Connect): his call to client-c goes on
           demand with Replaces, his session is free again once alice has ended her call;
        3) client-c, the target, holds a session: alice's announcing call reaches it by Connect, so the server, which
           answers for it, names the session's dialog (§6.2.3.1.1 7a)) in the 200 (OK) to alice (§11.1.8.2.3 2) b));
           bob's call with Replaces naming that dialog reaches client-c by an on-demand INVITE, and client-c ends the
           call over its session by REFER "BYE" (RFC 3891) and keeps the session;
        4) alice, the requester, in an on-demand call with bob, announces over her own session (REFER): the REFER's 200
           (OK), the one "received for the MCPTT call" over the session, waits for client-c's answer and carries its
           <replaces-header-value>."""
        if not self.needs("private_services", "S91") or not self.needs("pre_established", "S91"):
            return
        try:
            # 1) alice over her session.
            p = self.mcptt_pre_establish(A)
            call = self.cmd(A, "private", MCPTT[B], "auto")
            self.check("alice's call with bob goes over her session", call["pre_established"] and call["state"] == "established", call=call)
            self.established(B)
            placed = self.cmd(A, "transfer", MCPTT[C], "announced")
            self.check("alice's call to client-c goes on demand (her session is the held call's)", not placed["pre_established"], call=placed)
            hold = self.last_sent(A, "INVITE ", p["call_id"]) or ""
            self.check("alice holds bob in her session's dialog: sendonly, with the MCPTT-Info", "a=sendonly" in hold and
                       "mcptt-info" in hold, call_id=p["call_id"])
            held = next((c for c in self.all_calls(A) if c["peer"] == MCPTT[B]), {})
            self.check("alice's call with bob over her session is on hold", held.get("held") and held.get("pre_established"), call=held)
            self.check("client-c's dialog reaches alice", bool((self.services(A)["announced_transfer"] or {}).get("replaces")))
            self.announced_complete(B, C)
            q = self.mcptt_pre_free(A, "alice's session free after the transfer")
            self.check("alice left the held call by REFER \"BYE\" and kept her session", q["call_id"] == p["call_id"]
                       and self.last_sent(A, "REFER ", "method=BYE") is not None, pre=q)
            self.end_calls([B, C])
            self.idle_everywhere([A, B, C])
            self.cmd(A, "pre-session-release")
            # 2) bob, the transferred user, over his session.
            self.mcptt_pre_establish(B)
            self.cmd(A, "private", MCPTT[B], "auto")
            got = self.established(B)
            self.check("bob's call with alice came over his session (Connect)", got["pre_established"], call=got)
            self.cmd(A, "transfer", MCPTT[C], "announced")
            self.announced_complete(B, C)
            replacing = self.last_sent(B, "INVITE ", "Replaces:") or ""
            self.check("bob's call to client-c goes on demand with Replaces", "<call-transfer-ind>true</call-transfer-ind>" in replacing)
            self.mcptt_pre_free(B, "bob's session free once alice ended her call")
            self.check("bob's session is free again", True)
            self.end_calls([B, C])
            self.idle_everywhere([A, B, C])
            self.cmd(B, "pre-session-release")
            # 3) client-c, the target, over its session.
            pc = self.mcptt_pre_establish(C)
            self.cmd(A, "private", MCPTT[B], "auto")
            self.established(B)
            self.cmd(A, "transfer", MCPTT[C], "announced")
            got = self.established(C)
            self.check("alice's announcing call reaches client-c over its session (Connect)", got["pre_established"], call=got)
            announced = self.services(A)["announced_transfer"] or {}
            self.check("the server names client-c's session's dialog to alice (§11.1.8.2.3 2) b), §6.2.3.1.1 7a))",
                       pc["call_id"] in (announced.get("replaces") or ""), announced=announced, session=pc["call_id"])
            self.announced_complete(B, C)
            request = self.last_sent(A, "MESSAGE ", "transfer-private-call-request") or ""
            self.check("alice's transfer request carries client-c's session's dialog", pc["call_id"] in request)
            replacing = self.last_sent(B, "INVITE ", "Replaces:") or ""
            self.check("bob's call names client-c's session in Replaces",
                       any(l.lower().startswith("replaces:") and pc["call_id"] in l for l in replacing.splitlines()))
            got = self.last_received(C, "INVITE ", "Replaces:") or ""
            self.check("client-c gets bob's call on demand with that Replaces, not refused 481",
                       any(l.lower().startswith("replaces:") and pc["call_id"] in l for l in got.splitlines())
                       and self.call_id_of(got) != pc["call_id"])
            q = self.mcptt_pre_free(C, "client-c's session free after the call over it was replaced")
            self.check("client-c left the replaced call by REFER \"BYE\" and kept its session", q["call_id"] == pc["call_id"]
                       and self.last_sent(C, "REFER ", "method=BYE") is not None, pre=q)
            self.end_calls([B, C])
            self.idle_everywhere([A, B, C])
            self.cmd(C, "pre-session-release")
            # 4) alice announces over her own session: her call with bob on demand, the session established during it.
            self.cmd(A, "private", MCPTT[B], "auto")
            self.established(B)
            pa = self.mcptt_pre_establish(A)
            placed = self.cmd(A, "transfer", MCPTT[C], "announced")
            self.check("alice's announcing call goes over her session (REFER)", placed["pre_established"], call=placed)
            refer = self.last_sent(A, "REFER ", "transfer-announced-ind") or ""
            answer = self.last_received(A, "SIP/2.0 200", "replaces-header-value") or ""
            self.check("the REFER's 200 (OK) carries client-c's <replaces-header-value> (§11.1.8.2.3 2) b))",
                       bool(refer) and self.call_id_of(answer) == self.call_id_of(refer), refer=self.call_id_of(refer))
            announced = self.services(A)["announced_transfer"] or {}
            self.check("alice has client-c's dialog", bool(announced.get("replaces")), announced=announced)
            self.announced_complete(B, C)
            q = self.mcptt_pre_free(A, "alice's session free after the transfer")
            self.check("alice kept her session", q["call_id"] == pa["call_id"], pre=q)
        finally:
            self.end_calls([B, C, A])
            self.cmd(A, "transfer", MCPTT[C], "cancel", ok=False)
            for c in (A, B, C):
                self.cmd(c, "pre-session-release", ok=False)
        self.idle_everywhere([A, B, C])

    def mcptt_csk(self, client: str) -> dict:
        """The client's MCPTT CSK: its CSK-ID, Expiry time (Unix seconds) and the CSK it replaced, while still accepted,
        with the XML protection its MCPTT service configuration asks for."""
        keys = self.cmd(client, "keys")
        service = keys["xml_protection"]["services"]["mcptt"]
        return {"id": keys.get("csk_id"), "expiry": keys.get("csk_expiry") or 0, "replaced": service.get("replaced_csk_id"),
                "confidentiality": service.get("confidentiality"), "refused": keys["xml_protection"]["refused"]}

    def mcdata_csk(self, client: str) -> dict:
        """The client's MCData CSK (none without MCData signalling or XML protection): its CSK-ID, Expiry time and the
        CSK it replaced, while still accepted."""
        service = self.cmd(client, "keys")["xml_protection"]["services"].get("mcdata") or {}
        return {"id": service.get("csk_id"), "expiry": service.get("csk_expiry") or 0, "replaced": service.get("replaced_csk_id")}

    def s92_csk_renewal(self) -> None:
        """CSK renewal on a lab with a two-minute KMS key period (--protected and --xml-protection or
        --integrity-protection, --fixture-arg=--kms-key-period=120), where each CSK expires at the end of the period
        (TS 33.180 annex E.6.10):
        1) a protected private call with floor control is set up shortly before the CSKs are renewed, and alice talks;
           the CSKs are then renewed during the call: with confidentiality protection by the server's key download (TS
           24.379 clause 7.3.7, TS 33.180 clause 9.2.1.4), with integrity protection only by the clients' own renewal
           30 s before the Expiry time (a service authorisation with a new CSK, clause 7.2.2 step 3); the floor control
           of the call goes on under the new CSKs (RFC 3711 section 3.4): both talk again, the floor granted and the
           speech received; the MCData CSKs are renewed by the clients' own renewal in both labs (TS 24.282 clause
           7.2.2 step 3: the MCData server sends no key download), and SDS messages pass both ways under the new ones;
        2) a renewal of the access token renews the service authorisations with a new CSK each (clause 7.2.2 step 3):
           the PUBLISH carries an application/mikey body, the server accepts it, and a new protected call and an SDS
           message work under them;
        no received XML content was refused."""
        if not self.protected:
            print("  [SKIP] needs a lab made with --protected"); return
        first = self.mcptt_csk(A)
        if not first["expiry"] or first["expiry"] - time.time() > 300:
            print("  [SKIP] needs a lab made with --fixture-arg=--kms-key-period=120"); return
        download = bool(first["confidentiality"])
        # The server renews min(600 s, half the period) before the Expiry time; the client 30 s before it.
        lead = 60 if download else 30
        refused = {c: self.mcptt_csk(c)["refused"] for c in (A, B)}

        def renewed(c, old):
            return (k := self.mcptt_csk(c))["id"] not in (None, old["id"]) and k["expiry"] > old["expiry"] and k

        # 1) The call starts about 20 s before the renewal: a renewal due sooner is waited for, and the next one used.
        old = {c: self.mcptt_csk(c) for c in (A, B)}
        if old[A]["expiry"] - lead - time.time() < 20:
            for c in (A, B):
                self.wait(f"{c}'s CSK renewed", lambda c=c: renewed(c, old[c]), timeout=lead + 40)
            old = {c: self.mcptt_csk(c) for c in (A, B)}
        time.sleep(max(0.0, old[A]["expiry"] - lead - 20 - time.time()))
        data_old = {c: self.mcdata_csk(c) for c in (A, B)}
        call = self.cmd(A, "private", MCPTT[B], "auto")
        self.check("alice's protected private call with floor control is established", call["state"] == "established")
        self.established(B)
        self.talk_and_verify(A, [B])
        new = {}
        for c in (A, B):
            try:
                new[c] = self.wait(f"{c}'s CSK renewed", lambda c=c: renewed(c, old[c]), timeout=lead + 30)
            except Failed:
                new[c] = None
            self.check(f"{c}'s MCPTT CSK renewed during the call, to one that outlives the old", bool(new[c]),
                       old=old[c], now=self.mcptt_csk(c))
        how = "CSK key download" if download else "with the service authorisation"
        for c in (A, B):
            events = self.cmd(c, "events", "400")
            self.check(f"{c} took the new CSK by " + ("the server's key download" if download else "its own renewal"),
                       any(how in e for e in events) and (download or any("renewal before its Expiry time" in e for e in events)))
            self.check(f"{c} re-keyed the call's floor control to the new CSK",
                       any("floor control re-keyed to the CSK" in e for e in events))
        self.check("the call is still up", (self.call(A) or {}).get("state") == "established")
        self.talk_and_verify(A, [B])
        self.talk_and_verify(B, [A])
        self.hangup(A)
        self.idle_everywhere([A, B])
        # The MCData CSKs: renewed by the clients, 30 s before the Expiry time, with the MCData service authorisation.
        if data_old[A]["id"] is not None:
            def data_renewed(c):
                return (k := self.mcdata_csk(c))["id"] not in (None, data_old[c]["id"]) and k["expiry"] > data_old[c]["expiry"] and k
            for c in (A, B):
                try:
                    k = self.wait(f"{c}'s MCData CSK renewed", lambda c=c: data_renewed(c),
                                  timeout=max(10.0, data_old[c]["expiry"] - time.time() + 10))
                except Failed:
                    k = None
                self.check(f"{c}'s MCData CSK renewed, to one that outlives the old", bool(k),
                           old=data_old[c], now=self.mcdata_csk(c))
                events = self.cmd(c, "events", "400")
                self.check(f"{c} renewed its MCData CSK itself, with the service authorisation",
                           any("MCDATA CSK" in e and "renewal before its Expiry time" in e for e in events)
                           and any("MCDATA new CSK" in e for e in events))
                self.check(f"{c} is still authorised for MCData", self.status(c)["mcdata"]["authorised"])
            publish = self.last_sent(A, "PUBLISH sip:mcdata", "Event: poc-settings") or ""
            self.check("the MCData renewal PUBLISH carries an application/mikey body", "application/mikey" in publish)
            stamp = time.strftime("%H%M%S")
            for sender, receiver in ((A, B), (B, A)):
                text = f"After the CSK renewal {sender} {stamp}"
                sent = self.cmd(sender, "sds", MCDATA[receiver], text)
                self.check(f"{sender}'s SDS under the new MCData CSK is accepted (202)", sent["status"] == 202, sent=sent)
                got = self.inbox_message(receiver, text)
                self.check(f"{receiver} receives it", got["sender"] == MCDATA[sender])
        # 2) The access token renewed: a new CSK with the service authorisation.
        before = self.mcptt_csk(A)
        data_before = self.mcdata_csk(A)
        r = self.cmd(A, "refresh", "token", ok=False, timeout=60)
        self.check("the token renewal renewed the service authorisations", bool(r.get("ok")), reply=r)
        after = self.mcptt_csk(A)
        if data_before["id"] is not None:
            data_after = self.mcdata_csk(A)
            self.check("the renewed MCData service authorisation carries a new MCData CSK, which outlives the old",
                       data_after["id"] not in (None, data_before["id"]) and data_after["expiry"] >= data_before["expiry"],
                       before=data_before, after=data_after)
            self.check("the replaced MCData CSK is still accepted for what is received, for a short time",
                       data_after["replaced"] == data_before["id"], after=data_after)
            self.check("alice is still authorised for MCData", self.status(A)["mcdata"]["authorised"])
            text = f"After the token renewal {time.strftime('%H%M%S')}"
            sent = self.cmd(B, "sds", MCDATA[A], text)
            self.check("bob's SDS to alice is accepted (202)", sent["status"] == 202, sent=sent)
            self.check("alice receives it under her new MCData CSK", self.inbox_message(A, text)["sender"] == MCDATA[B])
        self.check("the renewed service authorisation carries a new MCPTT CSK", after["id"] not in (None, before["id"]),
                   before=before, after=after)
        publish = self.last_sent(A, "PUBLISH sip:mcptt", "Event: poc-settings") or ""
        self.check("the renewal PUBLISH carries an application/mikey body", "application/mikey" in publish)
        self.check("the server accepted it, and no CSK is pending", self.status(A)["mcptt"]["authorised"] and after["replaced"] is None,
                   after=after)
        self.check("the new CSK outlives the one it replaced", after["expiry"] >= before["expiry"], before=before, after=after)
        call = self.cmd(A, "private", MCPTT[B], "auto")
        self.check("a protected call under the new CSK is established", call["state"] == "established")
        self.established(B)
        self.talk_and_verify(B, [A])
        self.hangup(A)
        self.idle_everywhere([A, B])
        for c in (A, B):
            self.check(f"{c} refused no received XML content", self.mcptt_csk(c)["refused"] == refused[c],
                       before=refused[c], now=self.mcptt_csk(c)["refused"])

    def s105_pre_adhoc_after_alert(self) -> None:
        """TS 24.379 §17.2.2.2.1 9) on a lab made with --pre-established and --priority (alice has the fixture's ad hoc
        priority and alert rights): alice's ad hoc group emergency alert (§12.1A.1.1), then her call that follows it,
        over her pre-established session: a REFER whose resource list has the alert's ad hoc group as its single entry
        (9) a)-c)) and whose MCPTT-Info has <adhoc-grp-emg-alert-grp-ind> "true" (9) d)), no list of users and no
        criteria (NOTE 5); an emergency ad hoc group call in the emergency state the alert set (10), §6.2.8.1.21). The
        server invites the alert's participants (§17.4.2.2 12) d)); the call ends by REFER "BYE" and the session stays."""
        if not self.needs("priority", "S105") or not self.needs("pre_established", "S105"):
            return
        self.cmd(A, "location-position", "48.8566", "2.3522")
        try:
            r = self.cmd(A, "adhoc-alert", f"affiliated:{GROUP}", "mcptt")
            self.check("alice's ad hoc alert is sent", r["result"].startswith("Ad hoc alert sent"), result=r["result"])
            self.wait("alice's ad hoc alert initiated (AH-MEA 3)",
                      lambda: self.alerts(A).get("adhoc_alert_state") == "AH-MEA 3: adhoc-emergency-alert-initiated" or None, timeout=10)
            self.wait("bob receives the ad hoc alert", lambda: (x := self.alert_from(B, "alice")) and x["adhoc"] and x)
            alert_group = ((self.alerts(A).get("adhoc") or {}).get("mcptt") or {}).get("group") or ""
            p = self.mcptt_pre_establish(A)
            # Alice's MCPTT INVITEs following an alert (S103's MCData ones on demand carry the indication too).
            invites = lambda: sum(1 for b in self.sip_trace(A).split("----- ") if "\n" in b and b.split("\n", 1)[0].endswith(" send")
                                  and b.split("\n", 1)[1].startswith("INVITE ") and "adhoc-grp-emg-alert-grp-ind" in b and "mcptt-info" in b)
            before = invites()
            call = self.cmd(A, "adhoc", "alert-group", timeout=30)
            refer = self.last_sent(A, "REFER ", "adhoc-grp-emg-alert-grp-ind") or ""
            self.check("alice's call following her alert goes over her pre-established session",
                       call["state"] == "established" and call["pre_established"] and call.get("group") == alert_group
                       and alert_group.startswith("sip:"), call=call, group=alert_group)
            entries = re.findall(r'<entry\s+uri="([^"?]*)', refer)
            self.check("its REFER names the alert's ad hoc group as the single resource-list entry, <adhoc-grp-emg-alert-grp-ind> "
                       "true (§17.2.2.2.1 9))", entries == [alert_group] and self.mcptt_bool(refer, "adhoc-grp-emg-alert-grp-ind") is True
                       and "Refer-To: <cid:" in refer and "multiple-refer" in refer, entries=entries, refer=refer[-1500:])
            self.check("no criteria, an emergency ad hoc group call (10))", "call-participants-criteria" not in refer
                       and self.mcptt_bool(refer, "adhoc-emergency-ind") is True and call["priority"] == "emergency", call=call)
            self.check("no MCPTT INVITE on demand for it", invites() == before, before=before, after=invites())
            for c in (B, C):
                try:
                    got = self.established(c)
                except Failed:
                    got = self.call(c) or {}
                self.check(f"{c}, a participant of the alert, is invited (§17.4.2.2 12) d))",
                           got.get("type") == "adhoc" and got.get("group") == alert_group, call=got)
            self.talk_and_verify(A, [B, C], seconds=2)
            self.talk_and_verify(B, [A, C], seconds=2)
            self.cmd(A, "adhoc-release")
            self.idle_everywhere([A, B, C])
            q = self.mcptt_pre_free(A, "alice's session free after the call")
            self.check("the session stays after the call", q["call_id"] == p["call_id"], pre=q)
            self.cmd(A, "pre-session-release")
            self.cmd(A, "adhoc-alert", "cancel")
            self.wait("alice's ad hoc alert ended (AH-MEA 1)",
                      lambda: self.alerts(A).get("adhoc_alert_state") == "AH-MEA 1: no-adhoc-alert" or None, timeout=15)
        finally:
            self.cmd(A, "location-position", "clear", ok=False)

    def gms_rekey(self, group: str) -> bool:
        """The lab's GMS starts a new GMK epoch for [group] (TS 33.180 §5.7.2): it keeps the current epoch of each group in
        its data directory (group-key-<SHA-256 of the group ID>.json) and makes a new one, activation time now, at its
        next GKTP request once that is gone; the MCPTT server polls it and NOTIFYs the subscribers (TS 24.481
        §6.3.13.3.3), as the conformance suite's gmk_rekey."""
        import hashlib
        container = f"{meta(self.name)['project']}-gms-1"
        name = "group-key-" + hashlib.sha256(group.encode()).hexdigest() + ".json"
        out = subprocess.run(["docker", "exec", container, "rm", f"/data/{name}"], capture_output=True, text=True, timeout=60)
        return out.returncode == 0

    def s106_gmk_rekey_in_call(self) -> None:
        """TS 33.180 §5.7.1, §5.7.2, §7.4.2 and TS 24.380 §13.3.3 1. A) on a lab made with --protected: a new GMK of the
        group (the GMS's new epoch, notified by GKTP NOTIFY) during a protected group call re-keys it at every member:
        the call holds both GMKs and sends under the new one from its Activation time; the speech and floor control go
        on across the change; received speech under either GMK is opened (no growing protection failures)."""
        if not self.needs("protected", "S106"):
            return
        call = self.cmd(A, "group", GROUP)
        self.check("alice's protected group call is established", call["state"] == "established" and call.get("protected") is True, call=call)
        for c in (B, C):
            self.established(c)
        self.talk_and_verify(A, [B, C], seconds=2)
        before = {c: self.call(c) for c in (A, B, C)}
        old = {c: before[c].get("gmk_id") for c in (A, B, C)}
        self.check("every member keys the call with the group's GMK", None not in old.values() and len(set(old.values())) == 1, gmk=old)
        self.check("the lab's GMS starts a new GMK epoch for the group", self.gms_rekey(GROUP))
        for c in (A, B, C):
            got = self.wait(f"{c}'s call is re-keyed with the new GMK", lambda c=c: (x := self.call(c)) and len(x.get("gmk_ids") or []) >= 2
                            and x.get("gmk_id") not in (None, old[c]) and x, timeout=30)
            self.check(f"{c} holds both GMKs and sends under the new one", got["gmk_ids"][0] == old[c] and got["gmk_id"] == got["gmk_ids"][-1],
                       gmk_ids=got.get("gmk_ids"), gmk_id=got.get("gmk_id"))
        new = {c: self.call(c).get("gmk_id") for c in (A, B, C)}
        self.check("the members agree on the new GMK", len(set(new.values())) == 1, gmk=new)
        self.check("the call is still established at every member", all(self.call(c)["state"] == "established" for c in (A, B, C)))
        failures = {c: self.call(c).get("protection_failures") or 0 for c in (A, B, C)}
        self.talk_and_verify(B, [A, C], seconds=2)
        self.talk_and_verify(A, [B, C], seconds=2)
        self.talk_and_verify(C, [A, B], seconds=2)
        after = {c: self.call(c).get("protection_failures") or 0 for c in (A, B, C)}
        self.check("no speech packet failed to open after the change", after == failures, before=failures, after=after)
        self.hangup(A)
        self.idle_everywhere([A, B, C])
        # The next call is keyed with the new GMK from the start (TS 33.180 §5.7.1).
        call = self.cmd(A, "group", GROUP)
        self.check("the next call uses the new GMK", call.get("gmk_id") == new[A], call={k: call.get(k) for k in ("gmk_id", "gmk_ids")})
        self.established(B)
        self.talk_and_verify(A, [B], seconds=2)
        self.hangup(A)
        self.idle_everywhere([A, B, C])

    def s107_pre_protected_connect(self) -> None:
        """TS 24.380 §9.2.2.3.2 with TS 33.180 §7.3 and §7.2.1 (as the Linux client) on a lab made with --pre-established
        --protected: bob holds a pre-established session (offered RTP/SAVP); alice's protected group call reaches him by
        Connect over it, keyed with the group's GMK; her protected private call reaches him by Connect carrying her PCK in
        the PCK I_MESSAGE field, which he authenticates as from alice and keys the call with. The speech is opened at
        each end; the calls end by Disconnect, leaving the session free."""
        if not self.needs("protected", "S107") or not self.needs("pre_established", "S107"):
            return
        self.mcptt_pre_establish(B)
        call = self.cmd(A, "group", GROUP)
        self.check("alice's protected group call (on demand) is established",
                   call["state"] == "established" and call.get("protected") is True and not call["pre_established"], call=call)
        got = self.established(B)
        self.check("bob's leg arrived by Connect over his session, keyed with the group's GMK",
                   got["pre_established"] and got["group"] == GROUP and got.get("protected") is True and got.get("gmk_id") == call.get("gmk_id"),
                   call={k: got.get(k) for k in ("pre_established", "group", "protected", "gmk_id")}, alice_gmk=call.get("gmk_id"))
        self.check("bob's session is in use", self.mcptt_pre(B)["control"] == "in-use")
        self.established(C)
        self.talk_and_verify(A, [B, C])
        self.talk_and_verify(B, [A, C])
        self.check("bob opened every speech packet", not (self.call(B).get("protection_failures") or 0), call=self.call(B))
        self.hangup(A)
        self.idle_everywhere([A, B, C])
        self.mcptt_pre_free(B, "bob's session free after the group call")
        call = self.cmd(A, "private", MCPTT[B])
        self.check("alice's protected private call (on demand) is established",
                   call["state"] == "established" and call.get("protected") is True and not call["pre_established"], call=call)
        got = self.established(B)
        self.check("bob's private call arrived by Connect over his session, keyed with alice's PCK",
                   got["pre_established"] and got.get("protected") is True and got.get("pck_id") is not None,
                   call={k: got.get(k) for k in ("pre_established", "protected", "type", "pck_id")})
        self.talk_and_verify(A, [B])
        self.talk_and_verify(B, [A])
        self.check("bob opened every speech packet", not (self.call(B).get("protection_failures") or 0), call=self.call(B))
        self.hangup(A)
        self.idle_everywhere([A, B])
        self.mcptt_pre_free(B, "bob's session free after the private call")
        self.cmd(B, "pre-session-release")

    def s108_pre_protected_originated(self) -> None:
        """On a lab made with --pre-established --protected, as the Linux client: protected calls this client originates go
        over its pre-established session (TS 24.379 §10.1.1.2.2.1, §11.1.1.2.2.1): a group call under the group's GMK; a
        private call whose PCK is in the REFER entry's SDP offer (step 8 c) i)); a first-to-answer call keyed by the
        participating function's re-INVITE with the PCK of the invitee that answered (re-INVITE step 1) a)). And a
        protected private call offered by re-INVITE in the called user's session (manual commencement, §11.1.1.2.2.2) is
        keyed with the caller's PCK of the offer. The speech is opened at each end."""
        if not self.needs("protected", "S108") or not self.needs("pre_established", "S108"):
            return
        self.mcptt_pre_establish(A)
        call = self.cmd(A, "group", GROUP)
        self.check("alice's protected group call goes over her session, keyed with the group's GMK",
                   call["state"] == "established" and call["pre_established"] and call.get("protected") is True and call.get("gmk_id"),
                   call={k: call.get(k) for k in ("state", "pre_established", "protected", "gmk_id")})
        for c in (B, C):
            got = self.established(c)
            self.check(f"{c} keys it with the same GMK", got.get("gmk_id") == call.get("gmk_id"), gmk=got.get("gmk_id"))
        self.talk_and_verify(A, [B, C])
        self.talk_and_verify(B, [A, C])
        self.hangup(A)
        self.idle_everywhere([A, B, C])
        self.mcptt_pre_free(A, "alice's session free after the group call")
        call = self.cmd(A, "private", MCPTT[B])
        self.check("alice's protected private call goes over her session", call["state"] == "established" and call["pre_established"]
                   and call.get("protected") is True, call={k: call.get(k) for k in ("state", "pre_established", "protected")})
        import urllib.parse
        refer = urllib.parse.unquote(self.last_sent(A, "REFER ", MCPTT[B].split("@")[0].split(":")[1]) or "")
        self.check("the REFER entry's SDP offer carries the PCK (RTP/SAVP, a=key-mgmt)", "key-mgmt:mikey" in refer and "RTP/SAVP" in refer)
        got = self.established(B)
        self.check("bob's call is keyed with alice's PCK", got.get("protected") is True and got.get("pck_id") is not None, call=got.get("pck_id"))
        self.talk_and_verify(A, [B])
        self.talk_and_verify(B, [A])
        self.check("bob opened every speech packet", not (self.call(B).get("protection_failures") or 0))
        self.hangup(A)
        self.idle_everywhere([A, B])
        self.mcptt_pre_free(A, "alice's session free after the private call")
        # First-to-answer over alice's session: the PCK of the invitee that answered comes in a re-INVITE.
        result: dict = {}
        t = threading.Thread(target=lambda: result.update(r=self.cmd(A, "first-to-answer", MCPTT[B], MCPTT[C], ok=False, timeout=40)))
        t.start()
        for c in (B, C):
            self.ringing(c)
        # TS 33.180 §7.2.4.2: the REFER names the invitees and carries no key material.
        refer = self.last_sent(A, "REFER ", "<cid:") or ""
        self.check("alice's first-to-answer call is a REFER over her session, without a=key-mgmt",
                   bool(refer) and MCPTT[B] in refer and MCPTT[C] in refer and "key-mgmt" not in refer
                   and not self.last_sent(A, "INVITE ", "<session-type>first-to-answer"))
        self.cmd(B, "answer")
        t.join()
        r = result.get("r") or {}
        fta = r.get("result") or {}
        self.check("alice's protected first-to-answer call goes over her session and is established with bob",
                   r.get("ok") and fta.get("pre_established") and fta.get("peer") == MCPTT[B] and fta.get("protected") is True, result=r)
        self.check("it is keyed with bob's PCK from the participating function's re-INVITE",
                   fta.get("pck_id") is not None and "first-to-answer key re-INVITE" in " ".join(self.cmd(A, "events", "200")), pck=fta.get("pck_id"))
        got = self.established(B)
        self.check("bob's PCK is the one alice took from the re-INVITE", got.get("pck_id") is not None
                   and fta.get("pck_id") == got.get("pck_id"), alice=fta.get("pck_id"), bob=got.get("pck_id"))
        self.wait("carol is no longer ringing", lambda: self.call(C) is None, timeout=15)
        self.talk_and_verify(A, [B])
        self.talk_and_verify(B, [A])
        self.hangup(A)
        self.idle_everywhere([A, B, C])
        self.mcptt_pre_free(A, "alice's session free after the first-to-answer call")
        self.cmd(A, "pre-session-release")
        # Manual commencement over bob's session: the call offered by re-INVITE with alice's PCK.
        self.mcptt_pre_establish(B)
        self.cmd(B, "answer-mode", "manual")
        try:
            result = {}
            t = threading.Thread(target=lambda: result.update(r=self.cmd(A, "private", MCPTT[B], "manual", ok=False, timeout=40)))
            t.start()
            ringing = self.wait("bob rings over his session", lambda: (c := self.call(B)) and c["state"] == "ringing" and c)
            self.check("bob's ringing protected call is over his session", ringing["pre_established"], call=ringing)
            self.cmd(B, "answer")
            t.join(30)
            r = result.get("r") or {}
            self.check("alice's call is answered", r.get("ok") and r["result"]["state"] == "established", error=r.get("error"))
            got = self.established(B)
            self.check("bob's call offered by re-INVITE is keyed with alice's PCK", got["pre_established"] and got.get("protected") is True
                       and got.get("pck_id") is not None, call={k: got.get(k) for k in ("pre_established", "protected", "pck_id")})
            self.talk_and_verify(A, [B])
            self.talk_and_verify(B, [A])
            self.check("bob opened every speech packet", not (self.call(B).get("protection_failures") or 0))
            self.hangup(A)
            self.idle_everywhere([A, B])
            self.mcptt_pre_free(B, "bob's session free after the manual call")
        finally:
            self.cmd(B, "answer-mode", "automatic")
            self.cmd(B, "pre-session-release")

    def v11_gmk_rekey_in_call(self) -> None:
        """TS 33.180 §5.7.1, §5.7.2, §7.4.2 with TS 24.581 §13.3.3 on a lab made with --protected --mcvideo: a new GMK of the
        group (the GMS's new epoch, notified by GKTP NOTIFY) during a protected MCVideo group call re-keys it at both
        members (as the Linux client's mcvideo/service.cpp): the call holds both GMKs and sends under the new one; the
        transmission control goes on across the change; the next call is keyed with the new GMK."""
        if not self.needs("protected", "V11"):
            return
        self.cmd(A, "video-group", GROUP, timeout=30)
        got = {}
        for c in (A, B):
            got[c] = self.wait(f"{c}'s protected video group call is up", lambda c=c: (v := self.video(c)) and v["state"] == "established" and v)
        old = {c: got[c].get("gmk_id") for c in (A, B)}
        self.check("both members key the video call with the group's GMK", all(got[c].get("protected") for c in (A, B)) and
                   None not in old.values() and len(set(old.values())) == 1, gmk=old)
        self.check("the lab's GMS starts a new GMK epoch for the group", self.gms_rekey(GROUP))
        for c in (A, B):
            v = self.wait(f"{c}'s video call is re-keyed with the new GMK", lambda c=c: (x := self.video(c)) and len(x.get("gmk_ids") or []) >= 2
                          and x.get("gmk_id") not in (None, old[c]) and x, timeout=30)
            self.check(f"{c} holds both GMKs and sends under the new one", v["gmk_ids"][0] == old[c] and v["gmk_id"] == v["gmk_ids"][-1],
                       gmk_ids=v.get("gmk_ids"), gmk_id=v.get("gmk_id"))
        new = {c: self.video(c).get("gmk_id") for c in (A, B)}
        self.check("the members agree on the new GMK", len(set(new.values())) == 1, gmk=new)
        r = self.cmd(A, "video-transmit", "2", timeout=30)
        self.check("alice is granted a transmission after the change", r.get("granted") is True, result=r)
        self.wait("bob receives it", lambda: "taken by sip:alice.mcvideo@mcx.test" in " ".join(self.video_events(B)))
        self.check("the call is still established at both members", all(self.video(c)["state"] == "established" for c in (A, B)))
        self.cmd(A, "video-hangup")
        self.video_idle([A, B])
        call = self.cmd(A, "video-group", GROUP, timeout=30)
        self.check("the next video call uses the new GMK", call.get("gmk_id") == new[A], call={k: call.get(k) for k in ("gmk_id", "gmk_ids")})
        self.cmd(A, "video-hangup")
        self.video_idle([A, B])

    SCENARIOS = {"S1": s1_startup, "S2": s2_private_automatic, "S3": s3_private_manual, "S4": s4_group, "S5": s5_adhoc, "S6": s6_sds,
                 "S7": s7_refresh_and_recovery, "S8": s8_lifecycle, "S9": s9_impaired, "S10": s10_latency,
                 "S11": s11_product, "S12": s12_private_no_floor, "S13": s13_location,
                 "S14": s14_emergency_alerts,
                 "S15": s15_server_address,
                 "S16": s16_emergency_calls,
                 "S17": s17_functional_aliases,
                 "S18": s18_floor_queue,
                 "S19": s19_reg_event,
                 "S20": s20_implicit_floor, "S21": s21_service_settings, "S22": s22_monitor,
                 "S23": s23_remote_affiliation, "S24": s24_group_dynamic_data,
                 "V1": v1_transmission_control, "V2": v2_adhoc, "V3": v3_priority_extras, "V4": v4_settings_and_gdd, "V5": v5_kms,
                 "V6": v6_affiliation, "V7": v7_alias_binding, "V8": v8_remote_group_selection,
                 "V9": v9_pre_session_ambient, "V10": v10_pre_session_adhoc, "V11": v11_gmk_rekey_in_call, "S107": s107_pre_protected_connect, "S108": s108_pre_protected_originated,
                 "S40": s40_location_aliases, "S41": s41_rules_affiliation, "S42": s42_group_mandatory_area,
                 "S43": s43_group_geographic_area, "S44": s44_emergency_alert_area, "S45": s45_seal_location,
                 "S25": s25_first_to_answer, "S26": s26_chat, "S27": s27_broadcast, "S28": s28_adhoc_criteria,
                 "S29": s29_floor_priority, "S30": s30_regroup, "S31": s31_temporary_group,
                 "S60": s60_long_sds, "S61": s61_media_group_sds, "S62": s62_one_to_one_session, "S63": s63_group_session,
                 "S64": s64_media_fd, "S65": s65_media_priority, "S66": s66_media_release, "S67": s67_media_reference_client,
                 "S68": s68_media_server_active, "S69": s69_media_msrps, "S89": s89_pre_session_server_active,
                 "S32": s32_ambient_remote, "S33": s33_ambient_local, "S34": s34_call_back, "S35": s35_remote_private,
                 "S36": s36_remote_group, "S37": s37_transfer, "S38": s38_forward_manual, "S39": s39_forward_by_server,
                 "S70": s70_pre_session_sds, "S71": s71_pre_session_offered, "S72": s72_pre_session_priority,
                 "S73": s73_pre_session_release, "S74": s74_pre_session_flow_loss,
                 "S75": s75_pre_group_call, "S76": s76_pre_connect, "S77": s77_pre_private, "S78": s78_pre_modify_release,
                 "S79": s79_pre_flow_loss, "S85": s85_pre_replaces, "S130": s130_pre_ice, "S131": s131_pre_ice_nat,
                 "S86": s86_imminent_state_cancel, "S87": s87_private_emergency_alert,
                 "S88": s88_adhoc_priority_states,
                 "S90": s90_announced_transfer_existing, "S91": s91_announced_transfer_pre,
                 "S92": s92_csk_renewal, "S93": s93_register_authorisation, "S95": s95_pre_conference,
                 "S105": s105_pre_adhoc_after_alert, "S106": s106_gmk_rekey_in_call,
                 "S120": s120_acknowledged_call}


# S80 onwards (parity phase 4b): tests/mcdata_extras.py.
Lab.SCENARIOS.update(mcdata_extras.SCENARIOS)


def main() -> None:
    if len(sys.argv) < 2:
        sys.exit(__doc__)
    lab = Lab(sys.argv[1])
    wanted = sys.argv[2:] or list(Lab.SCENARIOS)
    for key in wanted:
        lab.scenario = key
        fn = Lab.SCENARIOS[key]
        print(f"{key} {fn.__name__}")
        try:
            fn(lab)
        except KeyError as e:
            if not (e.args and e.args[0] in (A, B, C) and e.args[0] not in lab.devices):
                lab.check(f"{key} completed", False, error=f"KeyError: {e}")
                lab.leave_clean()
                continue
            # A phones-only lab has no third client: create the lab without --phones-only, so that redroid
            # client-c joins the phones (the C++ reference client does not take the debug control commands).
            print(f"  [SKIP] {key} needs {e.args[0]}, which this lab does not have (create it without --phones-only)")
            lab.skipped.append(key)
            lab.results = [r for r in lab.results if r["scenario"] != key]
            lab.leave_clean()
        except Failed as e:
            lab.check(f"{key} completed", False, error=str(e))
            lab.leave_clean()
        except Exception as e:
            # A scenario that crashes fails, and what it left is cleaned up; the run goes on to the next scenario.
            lab.check(f"{key} completed", False, error=f"{type(e).__name__}: {e}")
            lab.leave_clean()
    passed = sum(r["ok"] for r in lab.results)
    print(f"\n{passed}/{len(lab.results)} checks passed" + (f"; skipped {' '.join(lab.skipped)} (no client-c)" if lab.skipped else "")
          + (f"; partly skipped: {', '.join(lab.skipped_parts)}" if lab.skipped_parts else ""))
    out = Path(__file__).resolve().parents[1] / "lab" / "run" / lab.name / "android-scenarios.json"
    out.write_text(json.dumps(lab.results, indent=2) + "\n")
    sys.exit(0 if passed == len(lab.results) else 1)


if __name__ == "__main__":
    main()
