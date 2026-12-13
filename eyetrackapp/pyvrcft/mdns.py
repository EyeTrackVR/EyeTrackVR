"""Tiny one-shot mDNS resolver for VRChat's OSCQuery service.

VRChat advertises "VRChat-Client-XXXXXX._oscjson._tcp.local" over mDNS
(224.0.0.251:5353). We send a PTR query and scan responses for the SRV
record to learn the HTTP port of its OSCQuery server. VRChat always runs
on this machine's loopback for our use case, so we return 127.0.0.1.

Stdlib only with enough DNS packet parsing for PTR and SRV.
"""

from __future__ import annotations

import socket
import struct
import time

MDNS_GROUP = "224.0.0.251"
MDNS_PORT = 5353
SERVICE = "_oscjson._tcp.local"
_TYPE_PTR = 12
_TYPE_SRV = 33
# The largest mDNS message (RFC 6762 section 17). Windows fails the receive of
# a datagram that does not fit the buffer instead of truncating it.
_MAX_PACKET = 9000
# Failed receives one lookup puts up with before it gives up (a dead socket
# fails every time).
_MAX_RECV_ERRORS = 5


def _encode_name(name: str) -> bytes:
    out = b""
    for label in name.split("."):
        raw = label.encode("utf-8")
        out += bytes([len(raw)]) + raw
    return out + b"\x00"


def _build_query(service: str) -> bytes:
    header = struct.pack(">HHHHHH", 0, 0, 1, 0, 0, 0)
    return header + _encode_name(service) + struct.pack(">HH", _TYPE_PTR, 1)


def _decode_name(data: bytes, offset: int, depth: int = 0):
    """Decode a possibly-compressed DNS name. Returns (name, next_offset)."""
    labels = []
    jumped = False
    next_offset = offset
    while depth < 20:
        if offset >= len(data):
            break
        length = data[offset]
        if length == 0:
            offset += 1
            break
        if length & 0xC0 == 0xC0:  # compression pointer
            if offset + 1 >= len(data):
                break
            pointer = struct.unpack_from(">H", data, offset)[0] & 0x3FFF
            if not jumped:
                next_offset = offset + 2
                jumped = True
            offset = pointer
            depth += 1
            continue
        labels.append(data[offset + 1 : offset + 1 + length].decode("utf-8", errors="replace"))
        offset += 1 + length
    if not jumped:
        next_offset = offset
    return ".".join(labels), next_offset


def _parse_srv_records(data: bytes):
    """Yield (owner_name, port, target) for every SRV record in the packet."""
    try:
        _, flags, qd, an, ns, ar = struct.unpack_from(">HHHHHH", data, 0)
        offset = 12
        for _ in range(qd):  # skip questions
            _, offset = _decode_name(data, offset)
            offset += 4
        for _ in range(an + ns + ar):
            name, offset = _decode_name(data, offset)
            rtype, _rclass, _ttl, rdlen = struct.unpack_from(">HHIH", data, offset)
            offset += 10
            if rtype == _TYPE_SRV and rdlen >= 6:
                _prio, _weight, port = struct.unpack_from(">HHH", data, offset)
                target, _ = _decode_name(data, offset + 6)
                yield name, port, target
            offset += rdlen
    except (struct.error, IndexError):
        return


def candidate_interfaces() -> list[str]:
    """IPv4 interfaces to join the mDNS group on and send queries from: loopback,
    the OS default (0.0.0.0) and each address of this host. Some may be refused
    by the OS (an adapter without multicast, the default already joined);
    callers skip those one by one."""
    found = ["127.0.0.1", "0.0.0.0"]
    try:
        for info in socket.getaddrinfo(socket.gethostname(), None, socket.AF_INET):
            found.append(info[4][0])
    except OSError:
        pass
    return list(dict.fromkeys(found))


def _open_query_socket():
    """(socket, joined interfaces) for one discovery round, or None.

    Joins the group on every candidate interface rather than only the default
    one: with a VPN or virtual adapter as the default route, VRChat's answer
    arrives on loopback or the real NIC and a default-only join never sees it."""
    try:
        sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    except OSError:
        return None
    try:
        sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        if hasattr(socket, "SO_REUSEPORT"):
            try:
                sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEPORT, 1)
            except OSError:
                pass
        try:
            sock.bind(("", MDNS_PORT))
        except OSError:
            # Port busy without reuse working is rare, so fall back to an
            # ephemeral port; responders unicast-reply to such a legacy querier.
            sock.bind(("", 0))
    except OSError:
        sock.close()
        return None
    joined = []
    for iface in candidate_interfaces():
        try:
            membership = socket.inet_aton(MDNS_GROUP) + socket.inet_aton(iface)
            sock.setsockopt(socket.IPPROTO_IP, socket.IP_ADD_MEMBERSHIP, membership)
            joined.append(iface)
        except OSError:
            continue  # this adapter refuses it; the others still work
    try:
        sock.setsockopt(socket.IPPROTO_IP, socket.IP_MULTICAST_LOOP, 1)
    except OSError:
        pass
    return sock, joined


def _send_query(sock, interfaces) -> bool:
    """Send the PTR query out of each interface; True if any send succeeded.

    One adapter refusing IP_MULTICAST_IF or the send must not cost the others.
    With no joined interface the OS default route is used, as before."""
    query = _build_query(SERVICE)
    sent = False
    for iface in interfaces or [None]:
        try:
            if iface is not None:
                sock.setsockopt(socket.IPPROTO_IP, socket.IP_MULTICAST_IF, socket.inet_aton(iface))
            sock.sendto(query, (MDNS_GROUP, MDNS_PORT))
            sent = True
        except OSError:
            continue
    return sent


def discover_vrchat_oscquery(timeout: float = 3.0, instance_prefix: str = "VRChat-Client"):
    """Return (host, port) of VRChat's OSCQuery HTTP server, or None.

    VRChat advertises 127.0.0.1 in its A record and binds its OSCQuery HTTP
    server to loopback only, so we return loopback directly (matching VRCFT's
    local-client behavior). An answer from another machine is still loopback:
    that VRChat's OSCQuery cannot be reached from here at all.
    """
    opened = _open_query_socket()
    if opened is None:
        return None
    sock, interfaces = opened

    try:
        # Responders answer the same multicast question at most once a second
        # (RFC 6762 §6), so a single query sent right after another app's can
        # go unanswered. Ask again a little over a second later.
        start = time.monotonic()
        deadline = start + timeout
        resend_at = [start, start + 1.1, start + 2.2]
        recv_errors = 0
        while True:
            now = time.monotonic()
            remaining = deadline - now
            if remaining <= 0:
                return None
            while resend_at and resend_at[0] <= now:
                resend_at.pop(0)
                if not _send_query(sock, interfaces):
                    # Multicast refused everywhere (firewall, sandbox, no route):
                    # not found, rather than an exception that ends the caller's
                    # discovery thread.
                    return None
            sock.settimeout(min(remaining, (resend_at[0] - now) if resend_at else remaining))
            try:
                data, _addr = sock.recvfrom(_MAX_PACKET)
            except socket.timeout:
                continue
            except OSError:
                # One receive failing says nothing about the next: on Windows it
                # is another device's oversized packet (WSAEMSGSIZE) or the ICMP
                # rejection of an earlier send (WSAECONNRESET). Ending the lookup
                # here would drop VRChat's answer queued right behind it.
                recv_errors += 1
                if recv_errors >= _MAX_RECV_ERRORS:
                    return None
                continue
            for name, port, _target in _parse_srv_records(data):
                if name.startswith(instance_prefix) and SERVICE in name:
                    return "127.0.0.1", port
    finally:
        sock.close()
