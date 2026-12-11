#
# OpenMCS Licence Information : AGPL-3.0-or-later
#

"""Scenarios S80 onwards: the MCData procedures of parity phase 4b (IP connectivity, enhanced status, the message
store, protected MSRP bodies, ad hoc and functional alias media), run by tests/scenarios.py as the others:

    tests/scenarios.py LAB S80 S81 ...

Each scenario is a function of the scenarios.py Lab; it only uses the lab's cmd, status, wait and check.
"""
from __future__ import annotations

import time

from androidlab import meta

A, B, C = "client-a", "client-b", "client-c"
MCDATA = {A: "sip:alice.mcdata@mcx.test", B: "sip:bob.mcdata@mcx.test", C: "sip:client-c.mcdata@mcx.test"}
GROUP = "sip:operations@mcx.test"
# The fixture's IP connectivity addresses (openmcs-server tools/provision.py, mcdata.ipconn.address).
IPCONN = {A: "10.77.0.1", B: "10.77.0.2", C: "10.77.0.3"}


def ipcon(lab, client: str) -> dict:
    return lab.cmd(client, "ipcon-status")


def s80_ip_connectivity(lab) -> None:
    """TS 24.282 clause 20.2.1 and 20.2.2, TS 24.582 clause 13: alice opens an IP connectivity session with bob; her
    ICMP echo requests cross the GRE-in-UDP tunnel the MCData server relays, bob's IP endpoint answers them, and his
    reach her; alice's BYE ends both legs."""
    for c in (A, B):
        if ipcon(lab, c)["state"] == "open":
            lab.cmd(c, "ipcon", "close", ok=False)
    s = lab.cmd(A, "ipcon", MCDATA[B], timeout=40)
    lab.check("alice's IP connectivity session is open", s["state"] == "open", session=s)
    b = lab.wait("bob's leg is open", lambda: (x := ipcon(lab, B))["state"] == "open" and x, timeout=15)
    lab.check("bob is told alice calls (clause 20.2.2 step 3)", b["from"] == MCDATA[A], session=b)
    lab.check("both tunnel ends are the MCData server's relay, not the other phone",
              s["peer"] != b["local"] and b["peer"] != s["local"], alice=s["peer"], bob=b["peer"])
    lab.cmd(A, "ipcon-ping", IPCONN[B], "3", "120")
    got = lab.wait("alice's three echo replies", lambda: len((x := ipcon(lab, A))["pings"]) >= 3 and x, timeout=15)
    lab.check("bob's IP endpoint answers alice's three pings through the tunnel",
              all(p["from"] == IPCONN[B] and p["bytes"] == 120 for p in got["pings"]), pings=got["pings"])
    lab.check("bob answered three echo requests", ipcon(lab, B)["echoes_answered"] >= 3)
    lab.cmd(B, "ipcon-ping", IPCONN[A], "2")
    back = lab.wait("bob's two echo replies", lambda: len((x := ipcon(lab, B))["pings"]) >= 2 and x, timeout=15)
    lab.check("alice answers bob's pings", all(p["from"] == IPCONN[A] for p in back["pings"]))
    lab.cmd(A, "ipcon", "close")
    end = lab.wait("bob's leg released", lambda: (x := ipcon(lab, B))["state"] == "closed" and x, timeout=15)
    lab.check("alice's BYE ends bob's leg", end["state"] == "closed")
    # TS 24.282 clause 20.3.2 (server): bob takes one-to-one communications from alice only, so client-c is refused.
    if C in lab.devices:
        r = lab.cmd(C, "ipcon", MCDATA[B], ok=False, timeout=40)
        lab.check("client-c's session with bob is refused 403 (bob receives from alice only)",
                  not r.get("ok") and "403" in r.get("error", ""), reply=r)


def s81_enhanced_status(lab) -> None:
    """TS 24.282 clause 14.2.1: the group's operational values from its document; alice sends "On scene" (id 1) as a
    group SDS of type ENHANCED STATUS, bob and client-c render it; an id the group does not know is discarded; a group
    without <mcdata-allow-enhanced-status> refuses the request before anything is sent."""
    values = lab.cmd(A, "sds-status-values", GROUP)
    lab.check("the group document allows enhanced status and has its operational values",
              values["allowed"] and {"1": "On scene", "2": "En route"}.items() <= {v["id"]: v["value"] for v in values["values"]}.items(),
              values=values)
    before = {c: len(lab.cmd(c, "sds-status-received")["received"]) for c in (B, C) if c in lab.devices}
    sent = lab.cmd(A, "sds-status", "delivery", GROUP, "1")
    lab.check("alice's enhanced status is accepted by the server", sent["status"] in (200, 202), sent=sent)
    for c in before:
        got = lab.wait(f"{c} renders it", lambda c=c: (r := lab.cmd(c, "sds-status-received")["received"][before[c]:]) and r[-1], timeout=15)
        lab.check(f"{c} renders alice's 'On scene' (clause 14.2.1.2 step 3)", got["value"] == "On scene" and got["from"] == MCDATA[A]
                  and got["group"] == GROUP, got=got)
    discarded = lab.cmd(B, "sds-status-received")["discarded"]
    inbox = len(lab.status(B)["inbox"])
    forced = lab.cmd(A, "sds-status", GROUP, "9", "force")
    lab.wait("bob discards id 9", lambda: lab.cmd(B, "sds-status-received")["discarded"] > discarded, timeout=15)
    lab.check("bob discards a value the group does not have, and does not deliver it",
              len(lab.status(B)["inbox"]) == inbox and all(m["message_id"] != forced["message_id"] for m in lab.status(B)["inbox"]))
    r = lab.cmd(A, "sds-status", "sip:operations-noemergency@mcx.test", "1", ok=False)
    lab.check("a group without <mcdata-allow-enhanced-status> refuses it locally (clause 14.2.1.1)", not r.get("ok")
              and "not allowed" in r.get("error", ""), reply=r)


def stored(lab, client: str, text: str):
    return next((o for o in lab.cmd(client, "msgstore", "status")["objects"] if o["text"] == text), None)


def s82_message_store(lab) -> None:
    """TS 24.282 clause 21.3.2.2: alice enables the storage of her private and group communications (client-c, without
    <allow-store-comms-in-msgstore>, is refused 403 warning 234); clause 21.2.19.1, 21.2.12A.1 and 21.2.22.1: her
    notification channel tells her of bob's SDS stored in her box; clause 21.2.1.1, 21.2.3.1, 21.2.4.1 and 21.2.17.1:
    she reads its attributes and payload, marks it seen and deletes it; then storage is disabled again."""
    stamp = time.strftime("%H%M%S")
    r = lab.cmd(A, "msgstore-ctrl", "enable", "all-private", "all-group")
    lab.check("alice's storage control is accepted (200)", r["status"] == 200, reply=r)
    if C in lab.devices:
        r = lab.cmd(C, "msgstore-ctrl", "enable", "all-private")
        lab.check("client-c may not store (403 warning 234)", r["status"] == 403 and "234" in (r.get("warning") or ""), reply=r)
    lab.cmd(A, "msgstore", "sync")
    if not lab.cmd(A, "msgstore", "status")["subscribed"]:
        lab.cmd(A, "msgstore", "subscribe")
    st = lab.cmd(A, "msgstore", "status")
    lab.check("alice's notification channel and subscription exist", st["subscribed"] and st["channel"] and st["subscription"], status=st)
    text = f"store me {stamp}"
    lab.cmd(B, "sds", MCDATA[A], text)
    o = lab.wait("the notification of the stored SDS", lambda: (x := stored(lab, A, text)) and x.get("from") and x, timeout=30)
    lab.check("alice is notified of bob's SDS stored in her box", o["notified"], obj=o)
    lab.check("the stored object says from bob, direction In", o["from"] == MCDATA[B] and o["direction"] == "In", obj=o)
    p = lab.cmd(A, "msgstore", "payload", o["id"])
    lab.check("its payload is retrieved with the text", p["status"] == 200 and p.get("text") == text, payload={k: p.get(k) for k in ("status", "bytes", "text")})
    lab.cmd(A, "msgstore", "flag", o["id"], "\\Seen")
    seen = lab.wait("the \\Seen flag", lambda: (x := stored(lab, A, text)) and "\\Seen" in x["flags"] and x, timeout=15)
    lab.check("alice marks it seen", "\\Seen" in seen["flags"])
    found = lab.cmd(A, "msgstore", "search", f"From={MCDATA[B]}")
    lab.check("a search by sender finds it", o["id"] in found, found=found)
    lab.cmd(A, "msgstore", "delete", o["id"])
    lab.cmd(A, "msgstore", "sync")
    lab.check("deleted, it is gone after a synchronisation", stored(lab, A, text) is None)
    lab.cmd(A, "msgstore", "unsubscribe")
    r = lab.cmd(A, "msgstore-ctrl", "disable", "all-private", "all-group")
    lab.check("alice disables storage again (200)", r["status"] == 200, reply=r)


def sealing(lab, client: str) -> tuple[int, int]:
    p = lab.cmd(client, "keys")["xml_protection"]
    return p["signalling_sealed"], p["signalling_opened"]


def s83_protected_msrp(lab) -> None:
    """TS 24.282 clause 6.6.3.2 with TS 33.180 clause 9.5.3 (a lab made with --protected): the MCData signalling bodies of
    the MSRP SENDs between each phone and the MCData server are sealed under the CSK, and opened: an SDS session's
    messages and its in-session notification, and a standalone SDS over the media plane, reach the other phone."""
    if not lab.protected:
        print("  [SKIP] S83 needs a protected lab (androidlab.py create --protected)"); lab.skipped.append("S83"); return
    stamp = time.strftime("%H%M%S")
    a0, b0 = sealing(lab, A), sealing(lab, B)
    lab.check("both phones protect their MCData signalling", lab.cmd(A, "keys")["xml_protection"]["signalling_protection"]
              and lab.cmd(B, "keys")["xml_protection"]["signalling_protection"])
    s = lab.cmd(A, "sds-session", MCDATA[B], timeout=40)
    lab.check("alice's SDS session with bob is open", s["state"] == "open", session=s)
    lab.wait("bob's leg open", lambda: any(c["kind"] == "session" and c["state"] == "open" for c in lab.status(B)["media"]), timeout=15)
    text = f"sealed {stamp}"
    sent = lab.cmd(A, "sds-session", "send", "delivery", text)
    got = lab.wait("bob receives it", lambda: next((m for m in lab.status(B)["inbox"] if m["text"] == text), None), timeout=15)
    lab.check("bob receives alice's message from the session (opened under his CSK)", got["plane"] == "session")
    note = lab.wait("alice's DELIVERED in the session", lambda: (m := next((m for m in lab.status(A)["outbox"]
                    if m["message_id"] == sent["message_id"]), None)) and m["notifications"] and m, timeout=15)
    lab.check("bob's in-session DELIVERED reaches alice (sealed by bob, opened by alice)", "DELIVERED" in note["notifications"].values(), note=note)
    lab.cmd(A, "sds-session", "close")
    long_text = f"{stamp} " + "sealed media " * 120
    lab.cmd(B, "sds", MCDATA[A], long_text, timeout=60)
    far = lab.wait("alice receives the long SDS", lambda: next((m for m in lab.status(A)["inbox"] if m["text"] == long_text), None), timeout=20)
    lab.check("bob's standalone SDS over the media plane reaches alice", far["plane"] == "media")
    a1, b1 = sealing(lab, A), sealing(lab, B)
    lab.check("alice sealed her session SEND and opened bob's notice and SDS", a1[0] > a0[0] and a1[1] >= a0[1] + 2, before=a0, after=a1)
    lab.check("bob opened alice's SEND and sealed his notice and SDS", b1[1] > b0[1] and b1[0] >= b0[0] + 2, before=b0, after=b1)


PATROL = "sip:patrol-car-12.fa@mcx.test"  # the MCData alias client-c (and client-d) may activate (--functional-alias)


def inbox(lab, client: str, text: str):
    return lab.wait(f"{client} receives '{text[:30]}'", lambda: next((m for m in lab.status(client)["inbox"] if m["text"] == text), None), timeout=20)


def s84_adhoc_and_alias_media(lab) -> None:
    """TS 24.282 clause 9.2.2.2.1 step 3A and clause 24.2.2.1.1: ad hoc group SDS on the signalling plane and over the
    media plane (standalone, session) and an ad hoc group FD over the media plane, the participants listed, the ad hoc
    group the server creates learned from its 2xx; clause 22 with 9.2.2.2.1 step 3A b ii: a functional alias among the
    participants reaches the user who activated it, told the alias called. A one-to-one media-plane communication to an
    alias goes to the server with <call-to-functional-alias-ind>; its 300 names the user to invite (clause 9.2.3.4.4)."""
    if C not in lab.devices:
        print("  [SKIP] S84 needs client-c"); lab.skipped.append("S84"); return
    stamp = time.strftime("%H%M%S")
    who = f"{MCDATA[B]},{MCDATA[C]}"
    text = f"adhoc signalling {stamp}"
    sent = lab.cmd(A, "sds-adhoc", who, text)
    lab.check("alice's ad hoc group SDS is accepted, its ad hoc group named by the server", sent["status"] in (200, 202)
              and sent["group"].startswith("sip:adhoc-"), sent=sent)
    for c in (B, C):
        m = inbox(lab, c, text)
        lab.check(f"{c} receives it on the ad hoc group", m["group"] == sent["group"] and m["sender"] == MCDATA[A], got=m)
    text = f"adhoc media {stamp} " + "x" * 1100
    lab.cmd(A, "sds-media", f"adhoc={who}", text, timeout=60)
    out = lab.wait("alice's ad hoc media SDS", lambda: next((x for x in reversed(lab.status(A)["media"]) if x["kind"] == "sds" and x["adhoc"]), None))
    lab.check("alice's ad hoc standalone SDS over the media plane is delivered, the ad hoc group learned",
              out["state"] == "delivered" and (out["group"] or "").startswith("sip:adhoc-"), communication=out)
    for c in (B, C):
        m = inbox(lab, c, text)
        lab.check(f"{c} receives it over the media plane", m["plane"] == "media" and m["group"] == out["group"], got={k: m[k] for k in ("plane", "group")})
    s = lab.cmd(A, "sds-session", f"adhoc={who}", timeout=40)
    lab.check("alice's ad hoc SDS session is open", s["state"] == "open" and s["adhoc"], session=s)
    for c in (B, C):
        lab.wait(f"{c} joins", lambda c=c: any(x["kind"] == "session" and x["state"] == "open" and x["adhoc"] for x in lab.status(c)["media"]), timeout=15)
    text = f"adhoc session {stamp}"
    lab.cmd(A, "sds-session", "send", text)
    for c in (B, C):
        lab.check(f"{c} receives alice's session message", inbox(lab, c, text)["plane"] == "session")
    lab.cmd(A, "sds-session", "close", "all")
    # The ad hoc group FD over the media plane.
    import tempfile, pathlib
    local = pathlib.Path(tempfile.gettempdir()) / f"p4b-adhoc-{stamp}.bin"
    local.write_bytes(b"a" * 900)
    remote = f"/data/local/tmp/{local.name}"
    lab.devices[A].adb("push", str(local), remote)
    lab.devices[A].adb("shell", "chmod", "644", remote)
    f = lab.cmd(A, "fd-media", f"adhoc={who}", remote, "name=adhoc.bin", "mandatory", timeout=60)
    lab.check("alice's ad hoc group file is sent", f["state"] == "delivered", file=f)
    for c in (B, C):
        got = lab.wait(f"{c} receives the file", lambda c=c: next((x for x in lab.status(c)["media"] if x["kind"] == "fd" and x["file"] == "adhoc.bin"
                       and x["state"] in ("received", "corrupt")), None), timeout=30)
        lab.check(f"{c} receives the ad hoc group file whole", got["state"] == "received" and got["size"] == 900 and got["adhoc"], got=got)
    # A functional alias among the participants (client-c activates patrol-car-12).
    lab.cmd(C, "mcdata-fa", "activate", PATROL, ok=False)
    lab.wait("client-c's alias active", lambda: PATROL in lab.status(C)["mcdata_functional_aliases"]["active"], timeout=20)
    text = f"to the patrol car {stamp} " + "y" * 1100
    lab.cmd(A, "sds-media", f"adhoc={PATROL}", text, timeout=60)
    m = inbox(lab, C, text)
    lab.check("the alias in an ad hoc list reaches client-c, told the alias called", m["called_alias"] == PATROL and m["plane"] == "media", got=m)
    # TS 24.282 §9.2.3.4.4 step 6a1: the server redirects a one-to-one media-plane SDS to an alias with 300, naming
    # the user who activated it; alice's app invites client-c, the alias called (fixed on openmcs-server branch
    # android-server-faults: it was refused 403 warning 229, the alias taken for a user).
    text = f"one-to-one to the alias {stamp} " + "z" * 1100
    r = lab.cmd(A, "sds-media", f"fa={PATROL}", text, ok=False, timeout=60)
    one = lab.wait("alice's alias communication ends", lambda: next((x for x in reversed(lab.status(A)["media"]) if x["kind"] == "sds" and not x["adhoc"]), None))
    lab.check("a one-to-one media-plane SDS to an alias is redirected (300) to client-c and delivered",
              one["state"] == "delivered" and one.get("peer") == MCDATA[C] and one.get("called_alias") == PATROL,
              reply=r, communication={k: one.get(k) for k in ("state", "status", "warning", "peer", "called_alias")})
    m = inbox(lab, C, text)
    # After the 300 the server passes alice's <called-functional-alias-URI> on in client-c's INVITE (openmcs-server
    # branch android-server-faults).
    lab.check("client-c receives it over the media plane, from alice, told the alias called",
              m["plane"] == "media" and m["sender"] == MCDATA[A] and m.get("called_alias") == PATROL,
              got={k: m.get(k) for k in ("plane", "sender", "called_alias")})
    lab.cmd(C, "mcdata-fa", "deactivate", PATROL, ok=False)


def adhoc_session(lab, client: str, group: str):
    """[client]'s open leg of an SDS session on the ad hoc group [group]."""
    return lab.last_media(client, "session", False, f"{client} joins the session on {group}",
                          lambda x: x["state"] == "open" and x["adhoc"] and x["group"] == group)


def close_sessions(lab, *clients) -> None:
    for c in clients:
        lab.cmd(c, "sds-session", "close", ok=False)


def pre_usable(lab, what: str) -> None:
    # An ad hoc group communication left ends with the REFER's 2xx: no re-INVITE "terminated" follows.
    lab.wait(what, lambda: (p := lab.pre(A)) and p.get("usable"), timeout=20)


def s100_adhoc_over_session(lab) -> None:
    """TS 24.282 clauses 24.2.2.2.1 and 24.2.3.2.1: alice's ad hoc group communications within her pre-established
    session, each by one REFER: a standalone SDS and an SDS session to bob and client-c, an SDS session to the users
    meeting criteria, and a file. The called users are invited on demand. Needs --mcdata-pre-established."""
    stamp = time.strftime("%H%M%S")
    who = f"{MCDATA[B]},{MCDATA[C]}"
    lab.pre_establish(A)
    text = f"adhoc over the session {stamp}"
    sent = lab.cmd(A, "sds-media", f"adhoc={who}", text, timeout=60)["communication"]
    lab.check("alice's ad hoc SDS is delivered within her session", sent["state"] == "delivered" and sent["pre_established"]
              and (sent["group"] or "").startswith("sip:adhoc-"), sent=sent)
    for c in (B, C):
        m = inbox(lab, c, text)
        lab.check(f"{c} receives it on the ad hoc group", m["group"] == sent["group"] and m["plane"] == "media", got=m)
    refer = lab.last_sent(A, "REFER ", "adhoc-group-sds-session") or ""
    lab.check("the REFER has the multiple-refer, the resource list and the MCData-Info as its own bodies",
              "multiple-refer" in refer and "resource-lists" in refer and "Target-Dialog:" in refer, found=bool(refer))
    pre_usable(lab, "alice's session free after the ad hoc SDS")
    for what, target in (("to two users", f"adhoc={who}"), ("by criteria", f"adhoc=criteria=affiliated:{GROUP}")):
        s = lab.cmd(A, "sds-session", target, timeout=40)
        lab.check(f"alice's ad hoc SDS session {what} goes over her session", s["state"] == "open" and s["adhoc"]
                  and s["pre_established"] and "mcdata-session" in (s["session_identity"] or ""), session=s)
        for c in (B, C):
            adhoc_session(lab, c, s["group"])
        text = f"adhoc session {what} {stamp}"
        lab.cmd(A, "sds-session", "send", text)
        for c in (B, C):
            lab.check(f"{c} receives alice's message ({what})", inbox(lab, c, text)["plane"] == "session")
        text = f"bob answers {what} {stamp}"
        lab.cmd(B, "sds-session", "send", text)
        lab.check(f"alice receives bob's answer ({what})", inbox(lab, A, text)["sender"] == MCDATA[B])
        lab.cmd(A, "sds-session", "close")
        pre_usable(lab, f"alice's session free after the session {what}")
        close_sessions(lab, B, C)
    import pathlib, tempfile
    with tempfile.TemporaryDirectory() as directory:
        local = pathlib.Path(directory) / f"s100-{stamp}.bin"
        local.write_bytes(b"s" * 900)
        remote = f"/data/local/tmp/{local.name}"
        lab.devices[A].adb("push", str(local), remote)
    lab.devices[A].adb("shell", "chmod", "644", remote)
    name = f"s100-{stamp}.bin"
    f = lab.cmd(A, "fd-media", f"adhoc={who}", remote, f"name={name}", "mandatory", timeout=60)
    lab.check("alice's ad hoc file is sent within her session", f["state"] == "delivered" and f["pre_established"], file=f)
    for c in (B, C):
        got = lab.wait(f"{c} receives the file", lambda c=c: next((x for x in lab.status(c)["media"] if x["kind"] == "fd"
                       and x["file"] == name and x["state"] in ("received", "corrupt")), None), timeout=30)
        lab.check(f"{c} receives the file whole", got["state"] == "received" and got["size"] == 900, got=got)
    lab.cmd(A, "mcdata-pre-release")


def s101_adhoc_rejoin(lab) -> None:
    """TS 24.282 clauses 24.2.4 and 24.2.5: alice leaves her ad hoc group SDS session and rejoins it, on demand (an
    INVITE to the MCData session identity, clause 24.2.5.1.1), then within her pre-established session (a REFER to it,
    clause 24.2.5.2.1). The OpenMCS server takes a rejoin as a communication anew on the same ad hoc group."""
    stamp = time.strftime("%H%M%S")
    for pre in (False, True):
        how = "within the pre-established session" if pre else "on demand"
        if pre:
            lab.pre_establish(A)
        s = lab.cmd(A, "sds-session", f"adhoc={MCDATA[B]},{MCDATA[C]}", timeout=40)
        lab.check(f"alice's ad hoc session is open {how}", s["state"] == "open" and bool(s["pre_established"]) == pre
                  and s["session_identity"], session=s)
        for c in (B, C):
            adhoc_session(lab, c, s["group"])
        r = lab.cmd(A, "sds-session", "rejoin", ok=False)
        lab.check(f"a rejoin of the session alice is in is refused here ({how})", not r.get("ok"), reply=r)
        lab.cmd(A, "sds-session", "close")
        if pre:
            pre_usable(lab, "alice's session free after leaving")
        again = lab.cmd(A, "sds-session", "rejoin", timeout=40)
        lab.check(f"alice rejoins the ad hoc group {how}", again["state"] == "open" and again["adhoc"]
                  and again["group"] == s["group"] and bool(again["pre_established"]) == pre, session=again)
        request = lab.last_sent(A, "REFER " if pre else "INVITE ", "adhoc-group-sds-session") or ""
        lab.check(f"the rejoin names the MCData session identity ({how})", s["session_identity"].split("sip:")[-1] in request,
                  identity=s["session_identity"])
        text = f"rejoined {how} {stamp}"
        lab.cmd(A, "sds-session", "send", text)
        for c in (B, C):
            lab.check(f"{c} receives alice's message after the rejoin {how}", inbox(lab, c, text)["plane"] == "session")
        lab.cmd(A, "sds-session", "close", "all")
        close_sessions(lab, B, C)
    lab.cmd(A, "mcdata-pre-release")


def raise_adhoc_alert(lab, scenario: str):
    """alice's MCData ad hoc group emergency alert; its ad hoc group, or None (the scenario skipped) when her MCData user
    profile does not grant it: the fixture's site.json must give her "mcdata" "adhoc_alert" and "adhoc_alert_cancel"."""
    lab.cmd(A, "location-position", "48.85", "2.35", ok=False)
    r = lab.cmd(A, "adhoc-alert", f"affiliated:{GROUP}", "mcdata")
    if "not allowed for this user" in r["result"]:
        print(f"  [SKIP] {scenario} needs <allow-activate-adhoc-group-emergency-alert> in alice's MCData user profile")
        lab.skipped_parts.append(f"{scenario} (no MCData ad hoc alert right)")
        return None
    return lab.wait("the alert's ad hoc group, from the receipt", lambda: ((lab.alerts(A)["adhoc"].get("mcdata") or {}).get("group")
                    or None), timeout=15)


def alerted(lab, client: str) -> dict:
    return lab.wait(f"{client} receives alice's ad hoc alert", lambda: lab.alert_from(client, "alice"), timeout=20)


def cancel_adhoc_alert(lab) -> None:
    lab.cmd(A, "adhoc-alert", "cancel")
    lab.wait("alice's alert state settles", lambda: "AH-MEA 1" in (lab.alerts(A)["mcdata_adhoc_alert_state"] or ""), timeout=15)
    lab.check("alice's MCData ad hoc alert has ended", "mcdata" not in lab.alerts(A)["adhoc"])


def s102_mcdata_adhoc_alert(lab) -> None:
    """TS 24.282 clause 16.2A.1: alice's MCData ad hoc group emergency alert raised (16.2A.1.1, "AH-MEA 3" with the
    receipt), received by bob and client-c (16.2A.1.3), its criteria modified (16.2A.1.4), and cancelled (16.2A.1.2)."""
    group = raise_adhoc_alert(lab, "S102")
    if group is None:
        return
    try:
        lab.check("the server names the alert's ad hoc group", group.startswith("sip:adhoc-"), group=group)
        lab.wait("alice's alert is initiated", lambda: "AH-MEA 3" in (lab.alerts(A)["mcdata_adhoc_alert_state"] or ""), timeout=15)
        for c in (B, C):
            got = alerted(lab, c)
            lab.check(f"{c} shows the MCData ad hoc alert with its criteria", got["adhoc"] and got["services"] == ["mcdata"]
                      and got["criteria"] == f"affiliated:{GROUP}", got=got)
        lab.cmd(A, "adhoc-alert", "modify", f"member:{GROUP}", "mcdata")
        own = lab.wait("the modified criteria", lambda: (x := lab.alerts(A)["adhoc"].get("mcdata") or {}) and x["criteria"] == f"member:{GROUP}" and x,
                       timeout=15)
        lab.check("alice's alert has its new criteria and ad hoc group", own["group"].startswith("sip:adhoc-"), own=own)
    finally:
        cancel_adhoc_alert(lab)
    for c in (B, C):
        lab.wait(f"the alert leaves {c}", lambda c=c: lab.alert_from(c, "alice") is None, timeout=20)
    lab.check("the alert is withdrawn from bob and client-c", True)


def s103_on_the_alerts_group(lab) -> None:
    """TS 24.282 clauses 9.2.2.2.1 3A), 24.2.2.1.1 and 24.2.2.2.1 10): communications on the ad hoc group of alice's ad hoc
    group emergency alert, its participants the alert's: an SDS on the signalling plane, bob's answer on the group of the
    alert he received, an SDS session on demand, and one within alice's pre-established session."""
    stamp = time.strftime("%H%M%S")
    group = raise_adhoc_alert(lab, "S103")
    if group is None:
        return
    try:
        for c in (B, C):
            alerted(lab, c)
        text = f"on the alert's group {stamp}"
        sent = lab.cmd(A, "sds-adhoc", "alert", text)
        lab.check("alice's SDS on her alert's ad hoc group is accepted", sent["status"] in (200, 202) and sent["group"] == group, sent=sent)
        for c in (B, C):
            lab.check(f"{c} receives it on that group", inbox(lab, c, text)["group"] == group)
        text = f"bob on the alert's group {stamp}"
        lab.cmd(B, "sds-adhoc", "alert", text)
        lab.check("alice receives bob's answer on the alert's group", inbox(lab, A, text)["group"] == group)
        for pre in (False, True):
            how = "within the pre-established session" if pre else "on demand"
            if pre:
                lab.pre_establish(A)
            s = lab.cmd(A, "sds-session", "adhoc=alert", timeout=40)
            lab.check(f"alice's session on the alert's group is open {how}", s["state"] == "open" and s["group"] == group
                      and bool(s["pre_established"]) == pre, session=s)
            request = lab.last_sent(A, "REFER " if pre else "INVITE ", "adhoc-group-sds-session") or ""
            lab.check(f"the request says it follows the alert ({how})", "adhoc-grp-emg-alert-grp-ind" in request, found=bool(request))
            for c in (B, C):
                adhoc_session(lab, c, group)
            text = f"session on the alert's group {how} {stamp}"
            lab.cmd(A, "sds-session", "send", text)
            for c in (B, C):
                inbox(lab, c, text)
            lab.cmd(A, "sds-session", "close", "all")
            close_sessions(lab, B, C)
        lab.cmd(A, "mcdata-pre-release")
    finally:
        cancel_adhoc_alert(lab)


def s104_group_dynamic_data(lab) -> None:
    """TS 24.282 clause 8.2.7: alice's subscription to the dynamic data of the group for MCData, refreshed and ended."""
    r = lab.cmd(A, "mcdata-gdd-subscribe", GROUP)
    lab.check("alice's MCData group dynamic data subscription is accepted", r["status"] == 200, result=r)
    data = lab.wait("the data notified", lambda: (x := lab.cmd(A, "mcdata-gdd").get(GROUP)) and x["notifications"] >= 1 and x, timeout=15)
    lab.check("its affiliated members include alice and bob", {MCDATA[A], MCDATA[B]} <= set(data["members"]), data=data)
    r = lab.cmd(A, "mcdata-gdd-resubscribe", GROUP)
    lab.check("the subscription is refreshed", r["status"] == 200, result=r)
    r = lab.cmd(A, "mcdata-gdd-unsubscribe", GROUP)
    lab.check("the subscription ends", r["status"] == 200 and not (lab.cmd(A, "mcdata-gdd").get(GROUP) or {}).get("subscribed"), result=r)


SECURITY = "sip:adhoc-security@mcx.test"  # the fixture's --mcdata-adhoc-security group


def linux(lab, command: str) -> str:
    """One mcx-client command on the Linux reference client client-d."""
    from androidlab import compose
    return compose(lab.name, "exec", "-T", "client-d", "mcx-client", "--config", "/config/client-d.json", "--command", command,
                   capture=True).stdout


def linux_status(lab) -> dict:
    import json
    from androidlab import RUNS
    try:
        return json.loads((RUNS / lab.name / "fixture" / "artifacts" / "client-d" / "status.json").read_text())
    except (FileNotFoundError, ValueError):
        return {}


def linux_id(lab) -> str:
    import json
    from androidlab import RUNS
    return json.loads((RUNS / lab.name / "fixture" / "generated" / "client-d.json").read_text())["mcdata"]["user_id"]


def linux_text(lab, key: str, text: str):
    return lab.wait(f"client-d receives '{text[:30]}'", lambda: next((m for m in linux_status(lab).get(key) or []
                    if any(p.get("text") == text for p in m.get("payloads") or [])), None), timeout=25)


def s109_adhoc_security_and_alias(lab) -> None:
    """TS 24.282 clause 24.1, 24.2.2.1.1, 24.2.2.1.2, 24.2.7.2 and 9.2.2.2.1 3A), TS 33.180 clause 8.4 (a lab made with
    --protected --fixture-arg=--mcdata-adhoc-security --reference-client client-d): the payloads of MCData ad hoc group
    communications protected end to end under the GMK of the preconfigured group the server names, between the
    phones and the Linux reference client both ways: signalling-plane SDS, media-plane SDS and FD over the media plane.
    Then TS 24.282 clause 9.2.2.2.1 2)c) with the 300 of 9.2.2.4.2 5)b)ii) and 9.2.3.4.4: one-to-one SDS to a functional
    alias, protected with a PCK for the user the server selects, from a phone and from the Linux client."""
    refs = meta(lab.name).get("reference_clients") or []
    if not lab.protected or "client-d" not in refs or C not in lab.devices:
        print("  [SKIP] S109 needs --protected, --reference-client client-d and client-c"); lab.skipped.append("S109"); return
    stamp = time.strftime("%H%M%S")
    D = linux_id(lab)
    keys = {c: lab.wait(f"{c} holds the GMK of {SECURITY}", lambda c=c: (lab.cmd(c, "keys")["mcdata_protection"].get("adhoc_key_ids") or {}).get(SECURITY),
                        timeout=60) for c in (A, B, C)}
    keys["client-d"] = lab.wait("client-d holds it", lambda: (linux_status(lab).get("mcdata_adhoc_key_ids") or {}).get(SECURITY), timeout=60)
    lab.check("every client holds the GMK of the configured preconfigured group, the same one", len(set(keys.values())) == 1, keys=keys)
    gmk = keys[A]
    who = f"{MCDATA[B]},{D}"
    # Android to Linux: the signalling plane, after the ad hoc group determination (clause 24.2.7.2).
    text = f"protected adhoc {stamp}"
    sent = lab.cmd(A, "sds-adhoc", who, text, timeout=40)
    lab.check("alice's ad hoc group SDS goes under the GMK of the preconfigured group", sent["status"] in (200, 202)
              and sent.get("key_group") == SECURITY and sent.get("dppk_id") == gmk and (sent.get("group") or "").startswith("sip:adhoc-"), sent=sent)
    m = inbox(lab, B, text)
    lab.check("bob opens it, told the preconfigured group", m["protected"] and m["key_group"] == SECURITY and m["group"] == sent["group"], got=m)
    d = linux_text(lab, "mcdata_inbox", text)
    lab.check("client-d (Linux) opens it, told the preconfigured group", d.get("protected") is True and d.get("key_group") == SECURITY
              and d.get("dppk_id") == gmk and d.get("group") == sent["group"], got=d)
    # Android to Linux: the media plane, a standalone SDS and a file.
    text = f"protected adhoc media {stamp} " + "m" * 1100
    lab.cmd(A, "sds-media", f"adhoc={who}", text, timeout=60)
    out = lab.wait("alice's ad hoc media SDS", lambda: next((x for x in reversed(lab.status(A)["media"]) if x["kind"] == "sds" and x["adhoc"]), None))
    lab.check("alice's ad hoc media-plane SDS is delivered under the GMK of the preconfigured group",
              out["state"] == "delivered" and out["key_group"] == SECURITY and out["dppk_id"] == gmk, communication=out)
    m = inbox(lab, B, text)
    lab.check("bob opens it over the media plane", m["plane"] == "media" and m["protected"] and m["key_group"] == SECURITY,
              got={k: m.get(k) for k in ("plane", "protected", "key_group")})
    d = linux_text(lab, "mcdata_media_received", text)
    lab.check("client-d (Linux) opens it over the media plane", d.get("protected") is True and d.get("key_group") == SECURITY and d.get("dppk_id") == gmk,
              got={k: d.get(k) for k in ("protected", "key_group", "dppk_id", "group")})
    import tempfile, pathlib
    local = pathlib.Path(tempfile.gettempdir()) / f"sec-adhoc-{stamp}.bin"
    local.write_bytes(bytes(range(256)) * 4)
    remote = f"/data/local/tmp/{local.name}"
    lab.devices[A].adb("push", str(local), remote)
    lab.devices[A].adb("shell", "chmod", "644", remote)
    name = f"sec-{stamp}.bin"
    f = lab.cmd(A, "fd-media", f"adhoc={who}", remote, f"name={name}", "mandatory", timeout=60)
    lab.check("alice's ad hoc group file goes under the GMK", f["state"] == "delivered" and f["key_group"] == SECURITY and f["dppk_id"] == gmk, file=f)
    got = lab.wait("bob receives the file", lambda: next((x for x in lab.status(B)["media"] if x["kind"] == "fd" and x["file"] == name
                   and x["state"] in ("received", "corrupt", "undecryptable")), None), timeout=30)
    lab.check("bob opens the ad hoc group file whole", got["state"] == "received" and got["size"] == 1024 and got["key_group"] == SECURITY, got=got)
    d = lab.wait("client-d receives the file", lambda: next((x for x in linux_status(lab).get("mcdata_media_files") or []
                 if x.get("name") == name and x.get("state") not in (None, "offered", "accepted")), None), timeout=30)
    from androidlab import RUNS
    stored = RUNS / lab.name / "fixture" / "artifacts" / "client-d" / "media-files" / name
    # The file itself: TS 33.180 table 8.5.4.1-1 NOTE 2 defines no length field in the series (an Android client that
    # framed it with 8 octets left the Linux client a file 8 octets too long, its transfer hash verified all the same).
    lab.check("client-d (Linux) opens the ad hoc group file whole", d.get("state") == "received" and d.get("protected") is True
              and d.get("hash_verified") is True and stored.exists() and stored.read_bytes() == local.read_bytes(), file=d)
    # Linux to Android: the signalling plane, the media plane and a file (to alice and client-c: bob takes MCData from
    # alice only).
    text = f"from linux adhoc {stamp}"
    linux(lab, f"sds-adhoc {MCDATA[A]},{MCDATA[C]} {text}")
    for c in (A, C):
        m = inbox(lab, c, text)
        lab.check(f"{c} opens client-d's ad hoc group SDS under the GMK of the named group",
                  m["protected"] and m["dppk_id"] == gmk and m["key_group"] == SECURITY and m["sender"] == D, got=m)
    text = f"from linux adhoc media {stamp} " + "l" * 1100
    linux(lab, f"sds-media adhoc={MCDATA[A]},{MCDATA[C]} {text}")
    for c in (A, C):
        m = inbox(lab, c, text)
        lab.check(f"{c} opens client-d's ad hoc media-plane SDS", m["plane"] == "media" and m["protected"] and m["key_group"] == SECURITY,
                  got={k: m.get(k) for k in ("plane", "protected", "key_group", "dppk_id")})
    from androidlab import compose
    lname = f"linux-{stamp}.bin"
    compose(lab.name, "exec", "-T", "client-d", "sh", "-c", f"head -c 1500 /dev/urandom > /tmp/{lname}", capture=True)
    linux(lab, f"fd-media mandatory adhoc={MCDATA[A]},{MCDATA[C]} /tmp/{lname}")
    for c in (A, C):
        got = lab.wait(f"{c} receives client-d's file", lambda c=c: next((x for x in lab.status(c)["media"] if x["kind"] == "fd" and x["file"] == lname
                       and x["state"] in ("received", "corrupt", "undecryptable", "failed")), None), timeout=40)
        lab.check(f"{c} opens client-d's ad hoc group file whole", got["state"] == "received" and got["size"] == 1500 and got["key_group"] == SECURITY, got=got)
    # A functional alias under protection: client-c activates patrol-car-12; the 300 names her.
    lab.cmd(C, "mcdata-fa", "activate", PATROL, ok=False)
    lab.wait("client-c's alias active", lambda: PATROL in lab.status(C)["mcdata_functional_aliases"]["active"], timeout=20)
    text = f"protected to the alias {stamp}"
    # From bob: the server checks alice's MCData target list against the alias URI itself on the
    # signalling plane (403 warning 229), before resolving it.
    sent = lab.cmd(B, "sds-fa", PATROL, text, timeout=40)
    m = inbox(lab, C, text)
    lab.check("bob's SDS to the alias reaches client-c protected with a PCK", m["protected"] and m["sender"] == MCDATA[B]
              and m["dppk_id"] == sent.get("dppk_id") and (m["dppk_id"] or 0) >> 28 == 1, sent=sent, got=m)
    text = f"protected media to the alias {stamp} " + "p" * 1100
    lab.cmd(A, "sds-media", f"fa={PATROL}", text, ok=False, timeout=60)
    one = lab.wait("alice's alias communication ends", lambda: next((x for x in reversed(lab.status(A)["media"]) if x["kind"] == "sds"
                   and not x["adhoc"] and x.get("called_alias") == PATROL), None))
    lab.check("alice's media-plane SDS to the alias goes to client-c under a PCK", one["state"] == "delivered" and one.get("peer") == MCDATA[C]
              and (one.get("dppk_id") or 0) >> 28 == 1, communication=one)
    m = inbox(lab, C, text)
    lab.check("client-c opens it", m["plane"] == "media" and m["protected"] and m["dppk_id"] == one["dppk_id"], got=m)
    text = f"linux to the alias {stamp}"
    linux(lab, f"sds-fa {PATROL} {text}")
    m = inbox(lab, C, text)
    lab.check("client-d's (Linux) SDS to the alias reaches client-c protected with a PCK", m["protected"] and m["sender"] == D
              and (m["dppk_id"] or 0) >> 28 == 1, got=m)
    lab.cmd(C, "mcdata-fa", "deactivate", PATROL, ok=False)


def s94_adhoc_end_to_end_security(lab) -> None:
    """TS 24.282 clauses 24.1, 24.2.2.1.1, 24.2.2.1.2, 24.2.7.2 and 9.2.2.2.1 step 3A with TS 33.180 clause 8.4 (a lab made
    with --protected, --fixture-arg=--mcdata-adhoc-security and --reference-client client-c): the payloads of ad hoc
    group data communications are protected end to end under the GMK of the preconfigured group the MCData server
    names. Alice and bob are the Android clients, client-c the Linux client. The ad hoc group determination; an ad hoc
    group SDS (preceded by the determination) and bob's reply to the group; a standalone SDS, an SDS session (bob and the
    Linux client send in it too) and a file over the media plane, each asking for
    <end-to-end-security> and keyed with the group the 2xx or the invitation names."""
    from androidlab import RUNS, compose_bin, meta
    import hashlib, json, pathlib, subprocess, tempfile
    m = meta(lab.name)
    if not lab.protected or "client-c" not in (m.get("reference_clients") or []):
        print("  [SKIP] S94 needs a protected lab with --reference-client client-c and --fixture-arg=--mcdata-adhoc-security")
        lab.skipped.append("S94"); return
    fixture = RUNS / lab.name / "fixture"
    key_group = (json.loads((fixture / "generated" / "client-c.json").read_text())["mcdata"].get("adhoc_security_groups") or [None])[0]
    if not key_group:
        print("  [SKIP] S94 needs --fixture-arg=--mcdata-adhoc-security"); lab.skipped.append("S94"); return
    linux = json.loads((fixture / "generated" / "client-c.json").read_text())["mcdata"]["user_id"]
    compose = [*compose_bin(pathlib.Path(m["openmcx"])), "-p", m["project"], "-f", str(RUNS / lab.name / "compose.json")]

    def ref() -> dict:
        try:
            return json.loads((fixture / "artifacts" / "client-c" / "status.json").read_text())
        except (FileNotFoundError, json.JSONDecodeError):
            return {}

    def ref_command(text: str) -> None:
        out = subprocess.run([*compose, "exec", "-T", "client-c", "mcx-client", "--config", "/config/client-c.json", "--command", text],
                             capture_output=True, text=True, timeout=20)
        if out.returncode:
            raise RuntimeError(f"client-c {text}: {out.stderr.strip()[-300:] or out.stdout.strip()[-300:]}")

    def ref_inbox(text: str, key: str = "mcdata_inbox"):
        return lab.wait(f"client-c (Linux) receives '{text[:30]}'", lambda: next((x for x in ref().get(key) or []
                        if any(p.get("text") == text for p in x.get("payloads", []))), None), timeout=20)

    def keys(client: str) -> dict:
        return lab.cmd(client, "keys")["mcdata_protection"].get("adhoc_key_ids") or {}

    stamp = time.strftime("%H%M%S")
    who = f"{MCDATA[B]},{linux}"
    # The GMK of the preconfigured group, held by the three clients from the start.
    gmk = lab.wait("alice holds the GMK of the preconfigured group", lambda: keys(A).get(key_group), timeout=40)
    lab.wait("bob and client-c hold it", lambda: keys(B).get(key_group) == gmk
             and (ref().get("mcdata_adhoc_key_ids") or {}).get(key_group) == gmk, timeout=40)
    group_gmk = lab.cmd(A, "keys")["group_keys"].get(GROUP)
    lab.check("the three clients hold the GMK of the preconfigured group, another key than the prearranged group's",
              gmk >> 28 == 0 and gmk != group_gmk, gmk=gmk, group_gmk=group_gmk)
    failures = {c: lab.cmd(c, "keys")["mcdata_protection"]["failures"] for c in (A, B)}
    ref_failures = (ref().get("mcdata_protection") or {}).get("failures", 0)

    # The ad hoc group determination (clause 24.2.7.2).
    d = lab.cmd(A, "mcdata-adhoc-determine", who)
    lab.check("alice's determination is answered 200 with an ad hoc group and the preconfigured group",
              d["status"] == 200 and (d["group"] or "").startswith("sip:adhoc-") and d["preconfigured_group"] == key_group, determined=d)
    determined = d["group"]
    lab.check("alice keeps the preconfigured group of the ad hoc group", lab.cmd(A, "keys")["mcdata_protection"]["adhoc_security"].get(determined) == key_group)

    # An ad hoc group SDS to the determined group (clause 9.2.2.2.1 step 3A).
    text = f"adhoc determined {stamp}"
    sent = lab.cmd(A, "sds-adhoc", f"group={determined}", text)
    lab.check("alice's SDS to the ad hoc group is protected with the GMK of the preconfigured group",
              sent["status"] in (200, 202) and sent["dppk_id"] == gmk and sent["key_group"] == key_group and sent["group"] == determined, sent=sent)
    got = inbox(lab, B, text)
    lab.check("bob (Android) is told the preconfigured group and decrypts with its GMK",
              got["protected"] and got.get("dppk_id") == gmk and got.get("key_group") == key_group and got.get("group") == determined,
              got={k: got.get(k) for k in ("protected", "dppk_id", "key_group", "group")})
    got = ref_inbox(text)
    lab.check("client-c (Linux) is told the preconfigured group and decrypts with its GMK",
              got.get("protected") and got.get("dppk_id") == gmk and got.get("key_group") == key_group and got.get("group") == determined,
              got={k: got.get(k) for k in ("protected", "dppk_id", "key_group", "group")})

    # The replies of the participants, with the preconfigured group they were told.
    text = f"adhoc reply {stamp}"
    reply = lab.cmd(B, "sds-adhoc", f"group={determined}", text)
    lab.check("bob's reply to the ad hoc group is under the same GMK", reply["dppk_id"] == gmk and reply["key_group"] == key_group, reply=reply)
    lab.check("alice decrypts bob's reply", inbox(lab, A, text).get("dppk_id") == gmk)
    lab.check("client-c (Linux) decrypts bob's reply", ref_inbox(text).get("dppk_id") == gmk)
    # (The fixture lets client-c take part in ad hoc groups but not start a communication on one, warning 238: the
    # Linux client sends on the ad hoc group in the SDS session below.)

    # An ad hoc group SDS to users: the determination first, then the SDS to the determined group.
    text = f"adhoc list {stamp}"
    listed = lab.cmd(A, "sds-adhoc", who, text)
    lab.check("alice's SDS to users went to a new determined ad hoc group, protected",
              (listed["group"] or "").startswith("sip:adhoc-") and listed["group"] != determined and listed["dppk_id"] == gmk, sent=listed)
    lab.check("bob decrypts it", inbox(lab, B, text).get("dppk_id") == gmk)
    lab.check("client-c (Linux) decrypts it", ref_inbox(text).get("dppk_id") == gmk)

    # A standalone SDS over the media plane (clause 24.2.2.1.1 step 5).
    text = f"adhoc media {stamp} " + "x" * 1100
    lab.cmd(A, "sds-media", f"adhoc={who}", text, timeout=60)
    out = lab.wait("alice's ad hoc media SDS", lambda: next((x for x in reversed(lab.status(A)["media"]) if x["kind"] == "sds" and x["adhoc"]), None))
    lab.check("alice's standalone SDS over the media plane is delivered under the GMK of the group the 200 (OK) names",
              out.get("state") == "delivered" and (out.get("group") or "").startswith("sip:adhoc-") and out.get("key_group") == key_group
              and out.get("dppk_id") == gmk, communication={k: out.get(k) for k in ("state", "group", "key_group", "dppk_id", "error")})
    got = inbox(lab, B, text)
    lab.check("bob decrypts it from the media plane", got.get("plane") == "media" and got.get("dppk_id") == gmk and got.get("key_group") == key_group
              and got.get("group") == out.get("group"), got={k: got.get(k) for k in ("plane", "dppk_id", "key_group", "group")})
    got = ref_inbox(text, "mcdata_media_received")
    lab.check("client-c (Linux) decrypts the MSRP payload", got.get("protected") and got.get("dppk_id") == gmk and got.get("key_group") == key_group,
              got={k: got.get(k) for k in ("protected", "dppk_id", "key_group")})

    # An ad hoc group SDS session (step 7): every participant sends under the GMK of the preconfigured group.
    lab.wait("client-c (Linux) is idle on the media plane", lambda: not ref().get("mcdata_media_session"), timeout=30)
    s = lab.cmd(A, "sds-session", f"adhoc={who}", timeout=40)
    lab.check("alice's ad hoc SDS session is open, keyed with the preconfigured group",
              s["state"] == "open" and s["adhoc"] and s.get("key_group") == key_group and s.get("dppk_id") == gmk, session=s)
    leg = lab.wait("bob joins", lambda: next((x for x in lab.status(B)["media"] if x["kind"] == "session" and x["state"] == "open" and x["adhoc"]), None), timeout=15)
    lab.check("bob's leg is keyed with the group the invitation names", leg.get("key_group") == key_group and leg.get("dppk_id") == gmk,
              leg={k: leg.get(k) for k in ("key_group", "dppk_id")})
    lab.wait("client-c (Linux) joins", lambda: ref().get("mcdata_media_session"), timeout=15)
    text = f"adhoc session {stamp}"
    lab.cmd(A, "sds-session", "send", text)
    got = inbox(lab, B, text)
    lab.check("bob decrypts alice's session message", got.get("plane") == "session" and got.get("dppk_id") == gmk, got={k: got.get(k) for k in ("plane", "dppk_id")})
    lab.check("client-c (Linux) decrypts alice's session message", ref_inbox(text, "mcdata_media_received").get("dppk_id") == gmk)
    text = f"adhoc-session-linux-{stamp}"
    ref_command(f"sds-session send {text}")
    for c in (A, B):
        got = inbox(lab, c, text)
        lab.check(f"{c} decrypts the Linux client's session message", got.get("plane") == "session" and got.get("dppk_id") == gmk
                  and got.get("sender") == linux, got={k: got.get(k) for k in ("plane", "dppk_id", "sender")})
    text = f"adhoc session bob {stamp}"
    lab.cmd(B, "sds-session", "send", text)
    lab.check("alice decrypts bob's session message", inbox(lab, A, text).get("dppk_id") == gmk)
    lab.check("client-c (Linux) decrypts bob's session message", ref_inbox(text, "mcdata_media_received").get("dppk_id") == gmk)
    lab.cmd(A, "sds-session", "close", "all")
    lab.wait("client-c (Linux) leaves the session", lambda: not ref().get("mcdata_media_session"), timeout=30)

    # A file over the media plane (step 6): a series of Protected Payload messages under the same GMK.
    contents = (f"adhoc file {stamp} ".encode() * 80)[:900]
    local = pathlib.Path(tempfile.gettempdir()) / f"b8-adhoc-{stamp}.bin"
    local.write_bytes(contents)
    remote = f"/data/local/tmp/{local.name}"
    lab.devices[A].adb("push", str(local), remote)
    lab.devices[A].adb("shell", "chmod", "644", remote)
    f = lab.cmd(A, "fd-media", f"adhoc={who}", remote, "name=adhoc-protected.bin", "mandatory", timeout=60)
    lab.check("alice's ad hoc group file is sent as a protected series under the GMK of the preconfigured group",
              f.get("state") == "delivered" and f.get("key_group") == key_group and f.get("dppk_id") == gmk and (f.get("transferred_size") or 0) > 900,
              file={k: f.get(k) for k in ("state", "key_group", "dppk_id", "size", "transferred_size", "error")})
    got = lab.wait("bob receives the file", lambda: next((x for x in lab.status(B)["media"] if x["kind"] == "fd"
                   and x["file"] == "adhoc-protected.bin" and x["state"] in ("received", "corrupt", "undecryptable")), None), timeout=30)
    digest = hashlib.sha256(contents).hexdigest()
    lab.check("bob decrypts the file and keeps the original", got.get("state") == "received" and got.get("size") == 900 and got.get("sha256") == digest
              and got.get("key_group") == key_group, got={k: got.get(k) for k in ("state", "size", "sha256", "key_group")})
    got = lab.wait("client-c (Linux) receives the file", lambda: next((x for x in ref().get("mcdata_media_files") or []
                   if x.get("plain_sha256") == digest and x.get("state") == "received"), None), timeout=40)
    lab.check("client-c (Linux) decrypts the file and stores the original", bool(got.get("protected")), file=got)
    lab.check("no payload of the ad hoc groups failed to open",
              all(lab.cmd(c, "keys")["mcdata_protection"]["failures"] == failures[c] for c in (A, B))
              and (ref().get("mcdata_protection") or {}).get("failures", 0) == ref_failures)


SCENARIOS = {"S100": s100_adhoc_over_session, "S101": s101_adhoc_rejoin, "S102": s102_mcdata_adhoc_alert,
             "S103": s103_on_the_alerts_group, "S104": s104_group_dynamic_data, "S80": s80_ip_connectivity, "S81": s81_enhanced_status, "S82": s82_message_store, "S83": s83_protected_msrp,
             "S84": s84_adhoc_and_alias_media, "S94": s94_adhoc_end_to_end_security,
             "S109": s109_adhoc_security_and_alias}
