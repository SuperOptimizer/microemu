#!/usr/bin/env python3
"""net.py SOCKET static|dhcp|panic|tcp|offload [LOG]: the other end of microemu's -net cable, for tests/net.sh.

A machine at 192.0.2.2 on the guest's network, and the gateway to the rest. It answers ARP and echo requests, gives out
192.0.2.15 by DHCP, collects what the guest's network console sends (UDP to port 6666), and does to the guest what each
test is about. It ends when the guest has said its last line, or after two minutes; the last line it prints is
"peer: ok" or "peer: FAIL: ..." and what it collected goes to LOG.
  static  the guest has its address from the command line and runs /bin/tty: it is asked whose its address is and sent
          an echo request, then the terminal program is typed at through the console's port
  dhcp    the guest asks for an address, is given one for eight seconds and has to keep it; its four echo requests to
          a machine beyond the gateway are answered
  panic   the guest faults on purpose: the report has to arrive
  tcp     the guest runs /bin/net, which connects to port 7777 here, sends 300000 bytes and wants them back with every
          byte changed. Every fortieth segment of its data is thrown away the first time it comes, and one of ours is
          sent after the ones that follow it, so both ends have to send again. A datagram to port 7778 is answered,
          and a connection to port 7779 refused.
  offload the same with a guest that leaves TCP's checksums and the cutting into segments to its card: nothing that
          comes here may show it
"""
import os
import socket
import struct
import sys
import time

path, mode = sys.argv[1], sys.argv[2]
offload = mode == "offload"
mode = "tcp" if offload else mode
logfile = sys.argv[3] if len(sys.argv) > 3 else None
MAC, IP = bytes.fromhex("525400000002"), bytes([192, 0, 2, 2])
GUEST_MAC, GUEST_IP, FAR_IP, STRANGER_IP = bytes.fromhex("02006d656d75"), bytes([192, 0, 2, 15]), bytes([198, 51, 100, 9]), bytes([192, 0, 2, 99])
EVERYONE = b"\xff" * 6

sock = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
try:
    os.unlink(path + ".peer")
except FileNotFoundError:
    pass
sock.bind(path + ".peer")
sock.settimeout(0.1)
problems, seen, log = [], set(), b""


def csum(b):
    if len(b) & 1:
        b += b"\0"
    s = sum(struct.unpack(">%dH" % (len(b) // 2), b))
    while s >> 16:
        s = (s & 0xFFFF) + (s >> 16)
    return ~s & 0xFFFF


def send(dst, kind, payload):
    try:
        sock.sendto(dst + MAC + struct.pack(">H", kind) + payload, path)
    except OSError:
        pass  # the guest is gone


def ip(src, dst, proto, payload, flags=0, bad=False):
    h = struct.pack(">BBHHHBBH4s4s", 0x45, 0, 20 + len(payload), 7, flags, 64, proto, 0, src, dst)
    h = h[:10] + struct.pack(">H", csum(h) ^ (1 if bad else 0)) + h[12:]
    return h + payload


def udp(src, dst, sport, dport, data, bad=False):
    u = struct.pack(">HHHH", sport, dport, 8 + len(data), 0) + data
    c = csum(src + dst + struct.pack(">HH", 17, len(u)) + u) or 0xFFFF
    return ip(src, dst, 17, u[:6] + struct.pack(">H", c ^ (1 if bad else 0)) + u[8:])


def echo(kind, ident, seq, data):
    m = struct.pack(">BBHHH", kind, 0, 0, ident, seq) + data
    return m[:2] + struct.pack(">H", csum(m)) + m[4:]


def arp(op, tmac, tip):
    return struct.pack(">HHBBH", 1, 0x0800, 6, 4, op) + MAC + IP + tmac + tip


def dhcp_reply(req, kind, lease):
    m = struct.pack(">BBBBIHH4s4s4s4s", 2, 1, 6, 0, req["xid"], 0, 0, b"\0" * 4, GUEST_IP, IP, b"\0" * 4) + GUEST_MAC + b"\0" * 202
    m += bytes([99, 130, 83, 99, 53, 1, kind, 54, 4]) + IP + bytes([51, 4]) + struct.pack(">I", lease)
    return m + bytes([1, 4, 255, 255, 255, 0, 3, 4]) + IP + b"\xff"


def typed(text, src=IP):
    send(GUEST_MAC, 0x0800, udp(src, GUEST_IP, 6666, 6665, text))


PAYLOAD = bytes(range(64, 120))
M = 0xFFFFFFFF
T = None  # the one connection: what has come, what is going back


def tcp(sport, seq, ack, flags, data=b"", opts=b""):
    h = struct.pack(">HHIIBBHHH", 7777 if sport is None else sport[0], sport[1] if sport else T["port"], seq & M, ack & M,
                    (20 + len(opts)) // 4 << 4, flags, 65535, 0, 0) + opts
    c = csum(IP + GUEST_IP + struct.pack(">HH", 6, len(h) + len(data)) + h + data)
    send(GUEST_MAC, 0x0800, ip(IP, GUEST_IP, 6, h[:16] + struct.pack(">H", c) + h[18:] + data))


def tcp_pump():  # what goes back: sixteen segments ahead of what is acknowledged, and again from there after a silence
    if T is None or T["out"] is None or "tcp echoed" in seen:
        return
    out, start = T["out"], T["iss"] + 1
    if T["sent"] > T["acked"] and time.time() - T["progress"] > 0.3:
        T["sent"], T["progress"] = T["acked"], time.time()
        seen.add("we resent")
    while T["sent"] < len(out) and T["sent"] - T["acked"] < 16 * 1400:
        at = T["sent"]
        T["sent"] = min(at + 1400, len(out))
        if at == 5 * 1400 and "skipped" not in seen:
            seen.add("skipped")  # this one goes after those that follow it
            continue
        tcp(None, start + at, T["rcv_nxt"], 0x18, out[at : T["sent"]])
    if T["sent"] == len(out) and T["acked"] >= len(out) and time.time() - T["fin_at"] > 0.3:
        T["fin_at"] = time.time()
        tcp(None, start + len(out), T["rcv_nxt"], 0x11)


def tcp_in(sip, d):
    global T
    sport, dport, seq, ackn, off, flags = struct.unpack(">HHIIBB", d[:14])
    data = d[(off >> 4) * 4 :]
    if csum(sip + IP + struct.pack(">HH", 6, len(d)) + d):
        problems.append("a TCP checksum that does not add up")
        return
    if dport != 7777:
        if flags & 2:
            tcp((dport, sport), 0, seq + 1, 0x14)  # nobody here
            seen.add("refused")
        return
    if flags & 2:
        if T is None or T["irs"] != seq:
            T = {"port": sport, "irs": seq, "rcv_nxt": (seq + 1) & M, "iss": 5000, "data": bytearray(), "n": 0, "dropped": set(), "out": None,
                 "sent": 0, "acked": 0, "progress": time.time(), "fin_at": 0}
        tcp(None, T["iss"], T["rcv_nxt"], 0x12, opts=bytes([2, 4, 5, 180]))
        return
    if T is None or sport != T["port"]:
        return
    if flags & 4:
        problems.append("the guest reset the connection")
        return
    if flags & 16 and T["out"] is not None:
        acked = (ackn - T["iss"] - 1) & M
        if acked == len(T["out"]) + 1:
            seen.add("tcp echoed")
        elif T["acked"] < acked <= len(T["out"]):
            T["acked"], T["progress"] = acked, time.time()
    if data and seq == T["rcv_nxt"]:
        T["n"] += 1
        if T["n"] % 40 == 0 and seq not in T["dropped"]:
            T["dropped"].add(seq)  # lost, for all the guest can tell
            return
        if seq in T["dropped"]:
            seen.add("the guest resent")
        T["data"] += data
        T["rcv_nxt"] = (seq + len(data)) & M
    if flags & 1 and (seq + len(data)) & M == T["rcv_nxt"] and T["out"] is None:
        T["rcv_nxt"] = (T["rcv_nxt"] + 1) & M
        T["out"] = bytes(b ^ 0x5A for b in T["data"])
        if len(T["out"]) != 300000:
            problems.append("%d bytes came by TCP, not 300000" % len(T["out"]))
    if data or flags & 1:
        tcp(None, T["iss"] + 1 + T["sent"] if T["out"] is not None else T["iss"] + 1, T["rcv_nxt"], 0x10)
    tcp_pump()


def on_log_static():
    if b"tty: type a line" in log and "line" not in seen:
        seen.add("line")
        send(EVERYONE, 0x0806, arp(1, b"\0" * 6, GUEST_IP))  # whose is it?
        send(GUEST_MAC, 0x0800, ip(IP, GUEST_IP, 1, echo(8, 77, 1, PAYLOAD)))
        # what must be ignored: a stranger's keys, a datagram with a wrong checksum, a header with one, a piece of a
        # datagram, an echo request for somebody else, and a frame too short to be anything
        typed(b"not from the console\n", STRANGER_IP)
        send(GUEST_MAC, 0x0800, udp(IP, GUEST_IP, 6666, 6665, b"a wrong checksum\n", bad=True))
        send(GUEST_MAC, 0x0800, ip(IP, GUEST_IP, 17, struct.pack(">HHHH", 6666, 6665, 12, 0) + b"bad\n", bad=True))
        send(GUEST_MAC, 0x0800, ip(IP, GUEST_IP, 17, struct.pack(">HHHH", 6666, 6665, 12, 0) + b"cut\n", flags=0x2000))
        send(GUEST_MAC, 0x0800, ip(IP, STRANGER_IP, 1, echo(8, 78, 1, PAYLOAD)))
        send(GUEST_MAC, 0x0800, b"\x45\x00")
        typed(b"hello micros\n")
    if b"tty: type keys" in log and "keys" not in seen:
        seen.add("keys")
        typed(b"abc")


def frame(f):
    global log
    if len(f) < 14:
        problems.append("a frame of %d bytes" % len(f))
        return
    dst, src, kind = f[:6], f[6:12], struct.unpack(">H", f[12:14])[0]
    if src != GUEST_MAC:
        problems.append("a frame from " + src.hex())
    if len(f) < 60:
        problems.append("a frame of %d bytes, less than the least there may be" % len(f))
    if len(f) > 1514:
        problems.append("a frame of %d bytes, more than the most there may be" % len(f))
    p = f[14:]
    if kind == 0x0806:
        op, sha, spa, tpa = struct.unpack(">H", p[6:8])[0], p[8:14], p[14:18], p[24:28]
        if op == 1 and tpa == IP:
            send(sha, 0x0806, arp(2, sha, spa))
        if op == 1 and tpa == spa == GUEST_IP:
            seen.add("announced")
        if op == 2 and spa == GUEST_IP and sha == GUEST_MAC and dst == MAC:
            seen.add("arp answered")
        return
    if kind != 0x0800:
        return
    hl, total = (p[0] & 15) * 4, struct.unpack(">H", p[2:4])[0]
    if p[0] >> 4 != 4 or csum(p[:hl]) or total > len(p):
        problems.append("an IP header that does not add up")
        return
    proto, sip, dip, d = p[9], p[12:16], p[16:20], p[hl:total]
    if proto == 1:
        kind, _, _, ident, seq = struct.unpack(">BBHHH", d[:8])
        if csum(d):
            problems.append("an ICMP checksum that does not add up")
        elif kind == 8 and dip in (IP, FAR_IP):
            if dip == FAR_IP and dst != MAC:
                problems.append("a datagram for beyond the gateway that was not sent to the gateway")
            send(src, 0x0800, ip(dip, sip, 1, echo(0, ident, seq, d[8:])))
            seen.add("pinged %d" % seq if dip == FAR_IP else "pinged us")
        elif kind == 0 and ident == 77 and d[8:] == PAYLOAD and sip == GUEST_IP:
            seen.add("echo answered")
        elif kind == 0:
            problems.append("an echo reply nobody asked for")
        return
    if proto == 6 and mode == "tcp" and dip == IP:
        tcp_in(sip, d)
    if proto != 17:
        return
    sport, dport, ulen, c = struct.unpack(">HHHH", d[:8])
    if not c or csum(sip + dip + struct.pack(">HH", 17, ulen) + d[:ulen]):
        problems.append("a UDP checksum that is missing or does not add up (port %d)" % dport)
        return
    data = d[8:ulen]
    if dport == 6666 and sport == 6665 and dip == IP:
        log += data
        if mode == "static":
            on_log_static()
    elif dport == 7778 and data == b"marco":
        send(src, 0x0800, udp(IP, sip, 7778, sport, b"polo"))
        seen.add("udp answered")
    elif dport == 67 and sport == 68 and mode == "dhcp":
        opts, at = {}, 240
        while at < len(data) and data[at] != 255:
            opts[data[at]] = data[at + 2 : at + 2 + data[at + 1]]
            at += 2 + data[at + 1]
        req = {"xid": struct.unpack(">I", data[4:8])[0]}
        ciaddr, chaddr, kind = data[12:16], data[28:34], opts.get(53, b"\0")[0]
        if data[0] != 1 or chaddr != GUEST_MAC or data[236:240] != bytes([99, 130, 83, 99]) or len(data) < 300:
            problems.append("a DHCP message that is not one")
        elif kind == 1:
            if sip != b"\0" * 4 or dip != b"\xff" * 4 or dst != EVERYONE:
                problems.append("a DHCP discover that was not from nobody to everybody")
            seen.add("discover")
            send(GUEST_MAC, 0x0800, udp(IP, GUEST_IP, 67, 68, dhcp_reply(req, 2, 8)))  # to the address it does not have yet
        elif kind == 3 and ciaddr == b"\0" * 4:
            if opts.get(50) != GUEST_IP or opts.get(54) != IP:
                problems.append("a DHCP request that does not name the address and who offered it")
            seen.add("request")
            send(EVERYONE, 0x0800, udp(IP, b"\xff" * 4, 67, 68, dhcp_reply(req, 5, 8)))
        elif kind == 3:
            if ciaddr != GUEST_IP or sip != GUEST_IP or dip != IP or dst != MAC or 50 in opts:
                problems.append("a DHCP renewal that is not from the address to its giver")
            seen.add("renewed" if "renewed" not in seen else "renewed twice")
            send(GUEST_MAC, 0x0800, udp(IP, GUEST_IP, 67, 68, dhcp_reply(req, 5, 8)))


LAST = {"static": b"power: off", "dhcp": b"power: off", "panic": b"backtrace: ", "tcp": b"power: off"}[mode]
end, done = time.time() + 120, None
while time.time() < end and (done is None or time.time() < done):
    try:
        frame(sock.recv(65536))
    except socket.timeout:
        pass
    tcp_pump()
    if done is None and LAST in log and log.endswith(b"\n"):
        done = time.time() + 0.5  # and what comes after it

text = log.decode("latin-1")
if logfile:
    open(logfile, "w").write(text)
want = {
    "static": (["announced", "arp answered", "echo answered", "line", "keys"],
               ["] micros\n", "net0: 192.0.2.15/24, gateway 192.0.2.2 (from the command line)", "net0: link up, 5000 Mb/s", "netcon: the console goes to 192.0.2.2:6666",
                "tty: ok, a line and then the keys abc", "init: /bin/tty ended, exit status 0", "power: off"]),
    "dhcp": (["discover", "request", "renewed", "renewed twice", "pinged 1", "pinged 2", "pinged 3", "pinged 4", "announced"],
             ["net0: 192.0.2.15/24, gateway 192.0.2.2 (from 192.0.2.2 by DHCP, for 8 s)", "power: the power button", "power: off"]),
    "panic": ([], ["] micros\n", "panic: page fault", "backtrace: "]),
    "tcp": (["tcp echoed", "the guest resent", "skipped", "we resent", "udp answered", "refused"],
            ["net: wire ok", "init: /bin/net ended, exit status 0", "power: off"]),
}[mode]
problems += ["the guest never did this: " + s for s in want[0] if s not in seen]
problems += ["the console never said: " + s.strip() for s in want[1] if s not in text]
if mode == "dhcp" and text.count("ping: 198.51.100.9 answers in ") != 4:
    problems.append("%d of 4 echo requests were answered as far as the guest could tell" % text.count("ping: 198.51.100.9 answers in "))
if mode == "static" and ("not from the console" in text or "a wrong checksum" in text or "bad\n" in text or "cut\n" in text or "pinged us" in seen):
    problems.append("something that should have been ignored was not")
if offload and "RTL8126" in text and "are left to the card" not in text:
    problems.append("the guest leaves nothing to its card")
print("peer: " + ("FAIL: " + "; ".join(sorted(set(problems))) if problems else "ok"))
sys.exit(1 if problems else 0)
