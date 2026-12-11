"""
Zero-dependency mDNS (RFC 6762) & DNS-SD (RFC 6763) Advertiser for GD32F470 HostComputer.

Advertises:
- Service Type : _dyno-host._tcp.local.
- Instance Name: GD32-Dyno-Host._dyno-host._tcp.local.
- Hostname     : dyno-host.local.
- Port         : TCP_PORT (default 8080)

Allows GD32F470 dynamometer nodes on any LAN to discover the Host Computer IP & port
automatically without hardcoding the server IP address in firmware.
"""

from __future__ import annotations

import socket
import struct
import threading
import time
from typing import Iterable

MDNS_ADDR = "224.0.0.251"
MDNS_PORT = 5353

DNS_TYPE_A = 1
DNS_TYPE_PTR = 12
DNS_TYPE_TXT = 16
DNS_TYPE_SRV = 33
DNS_TYPE_ANY = 255

DNS_CLASS_IN = 1
DNS_CLASS_IN_FLUSH = 0x8001


def encode_dns_name(name: str) -> bytes:
    """Encode a domain name (e.g. 'dyno-host.local.') into DNS wire format."""
    parts = [p for p in name.strip(".").split(".") if p]
    out = bytearray()
    for part in parts:
        raw = part.encode("utf-8")
        out.append(len(raw))
        out.extend(raw)
    out.append(0)
    return bytes(out)


def decode_dns_name(data: bytes, offset: int) -> tuple[str, int]:
    """Decode a DNS name with pointer compression support."""
    labels: list[str] = []
    jumped = False
    orig_offset = offset
    seen: set[int] = set()

    while offset < len(data):
        if offset in seen:
            break
        seen.add(offset)
        length = data[offset]
        if length == 0:
            if not jumped:
                orig_offset = offset + 1
            break
        if (length & 0xC0) == 0xC0:
            if offset + 1 >= len(data):
                break
            ptr = ((length & 0x3F) << 8) | data[offset + 1]
            if not jumped:
                orig_offset = offset + 2
            jumped = True
            offset = ptr
        else:
            offset += 1
            if offset + length > len(data):
                break
            labels.append(data[offset : offset + length].decode("utf-8", errors="ignore"))
            offset += length

    return ".".join(labels).lower(), orig_offset


def get_local_ipv4_addresses() -> list[str]:
    """Return all non-loopback local IPv4 addresses on this host."""
    ips: list[str] = []
    seen: set[str] = set()

    try:
        hostname = socket.gethostname()
        for info in socket.getaddrinfo(hostname, None, socket.AF_INET):
            ip = info[4][0]
            if ip and not ip.startswith("127.") and ip not in seen:
                seen.add(ip)
                ips.append(ip)
    except OSError:
        pass

    # Fallback probe via default route if getaddrinfo returned nothing
    if not ips:
        try:
            with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
                s.connect(("10.255.255.255", 1))
                ip = s.getsockname()[0]
                if ip and not ip.startswith("127."):
                    ips.append(ip)
        except OSError:
            pass

    return ips


def _ipv4_to_int(ip: str) -> int:
    return struct.unpack("!I", socket.inet_aton(ip))[0]


def pick_best_local_ip(peer_ip: str, local_ips: Iterable[str]) -> str | None:
    """Pick the local IPv4 address sharing the longest prefix with peer_ip."""
    candidates = list(local_ips)
    if not candidates:
        return None
    try:
        peer_val = _ipv4_to_int(peer_ip)
    except OSError:
        return candidates[0]

    best_ip = candidates[0]
    best_score = -1
    for ip in candidates:
        try:
            val = _ipv4_to_int(ip)
        except OSError:
            continue
        xor = peer_val ^ val
        # Count leading matching bits
        score = 32 - xor.bit_length()
        if score > best_score:
            best_score = score
            best_ip = ip
    return best_ip


def _pack_rr(name: str, rtype: int, rclass: int, ttl: int, rdata: bytes) -> bytes:
    return encode_dns_name(name) + struct.pack("!HHIH", rtype, rclass, ttl, len(rdata)) + rdata


class DynoMdnsAdvertiser:
    """Background mDNS responder & announcer for the Dynamometer Host Computer."""

    SERVICE_TYPE = "_dyno-host._tcp.local."
    INSTANCE_NAME = "GD32-Dyno-Host._dyno-host._tcp.local."
    HOSTNAME = "dyno-host.local."

    def __init__(self, tcp_port: int = 8080, ttl: int = 120) -> None:
        self.tcp_port = tcp_port
        self.ttl = ttl
        self._sock: socket.socket | None = None
        self._stop_event = threading.Event()
        self._rx_thread: threading.Thread | None = None
        self._announce_thread: threading.Thread | None = None
        self._joined_ips: set[str] = set()

    def start(self) -> None:
        if self._sock is not None:
            return
        self._stop_event.clear()

        sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM, socket.IPPROTO_UDP)
        sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        if hasattr(socket, "SO_REUSEPORT"):
            try:
                sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEPORT, 1)
            except OSError:
                pass

        sock.bind(("", MDNS_PORT))
        sock.setsockopt(socket.IPPROTO_IP, socket.IP_MULTICAST_TTL, 255)
        sock.setsockopt(socket.IPPROTO_IP, socket.IP_MULTICAST_LOOP, 1)
        sock.settimeout(0.5)

        self._sock = sock
        self._refresh_multicast_memberships()

        self._rx_thread = threading.Thread(target=self._rx_loop, name="mdns-rx", daemon=True)
        self._rx_thread.start()

        self._announce_thread = threading.Thread(
            target=self._announce_loop, name="mdns-announce", daemon=True
        )
        self._announce_thread.start()

        ips = get_local_ipv4_addresses()
        print(f"[mDNS] Advertising {self.INSTANCE_NAME} on port {self.tcp_port} (IPs: {ips})")

    def stop(self) -> None:
        self._stop_event.set()
        if self._sock is not None:
            try:
                for ip in get_local_ipv4_addresses():
                    pkt = self._build_response_packet(ip, ttl=0)
                    self._send_multicast(pkt, iface_ip=ip)
            except OSError:
                pass
            try:
                self._sock.close()
            except OSError:
                pass
            self._sock = None
        if self._rx_thread is not None:
            self._rx_thread.join(timeout=1.5)
            self._rx_thread = None
        if self._announce_thread is not None:
            self._announce_thread.join(timeout=1.5)
            self._announce_thread = None
        self._joined_ips.clear()

    def _refresh_multicast_memberships(self) -> None:
        if self._sock is None:
            return
        mcast_bytes = socket.inet_aton(MDNS_ADDR)
        for ip in get_local_ipv4_addresses():
            if ip in self._joined_ips:
                continue
            try:
                mreq = struct.pack("4s4s", mcast_bytes, socket.inet_aton(ip))
                self._sock.setsockopt(socket.IPPROTO_IP, socket.IP_ADD_MEMBERSHIP, mreq)
                self._joined_ips.add(ip)
            except OSError:
                pass

    def _build_response_packet(self, ip_addr: str, ttl: int | None = None) -> bytes:
        eff_ttl = self.ttl if ttl is None else ttl
        header = struct.pack("!HHHHHH", 0, 0x8400, 0, 4, 0, 0)

        ptr_rdata = encode_dns_name(self.INSTANCE_NAME)
        rr_ptr = _pack_rr(self.SERVICE_TYPE, DNS_TYPE_PTR, DNS_CLASS_IN, eff_ttl, ptr_rdata)

        srv_rdata = struct.pack("!HHH", 0, 0, self.tcp_port) + encode_dns_name(self.HOSTNAME)
        rr_srv = _pack_rr(self.INSTANCE_NAME, DNS_TYPE_SRV, DNS_CLASS_IN_FLUSH, eff_ttl, srv_rdata)

        txt_item = b"proto=v2"
        txt_rdata = bytes([len(txt_item)]) + txt_item
        rr_txt = _pack_rr(self.INSTANCE_NAME, DNS_TYPE_TXT, DNS_CLASS_IN_FLUSH, eff_ttl, txt_rdata)

        a_rdata = socket.inet_aton(ip_addr)
        rr_a = _pack_rr(self.HOSTNAME, DNS_TYPE_A, DNS_CLASS_IN_FLUSH, eff_ttl, a_rdata)

        return header + rr_ptr + rr_srv + rr_txt + rr_a

    def _send_multicast(self, pkt: bytes, iface_ip: str | None = None) -> None:
        if self._sock is None:
            return
        if iface_ip:
            try:
                self._sock.setsockopt(
                    socket.IPPROTO_IP, socket.IP_MULTICAST_IF, socket.inet_aton(iface_ip)
                )
            except OSError:
                pass
        self._sock.sendto(pkt, (MDNS_ADDR, MDNS_PORT))

    def _announce_loop(self) -> None:
        # Initial burst (3 announcements, 1s apart) then periodic refresh every 20s
        burst_count = 0
        while not self._stop_event.is_set():
            self._refresh_multicast_memberships()
            for ip in get_local_ipv4_addresses():
                try:
                    pkt = self._build_response_packet(ip)
                    self._send_multicast(pkt, iface_ip=ip)
                except OSError:
                    pass
            burst_count += 1
            wait_sec = 1.0 if burst_count < 3 else 20.0
            self._stop_event.wait(wait_sec)

    def _rx_loop(self) -> None:
        while not self._stop_event.is_set() and self._sock is not None:
            try:
                data, addr = self._sock.recvfrom(2048)
            except socket.timeout:
                continue
            except OSError:
                break

            if len(data) < 12:
                continue

            _txid, flags, qdcount, _ancount, _nscount, _arcount = struct.unpack("!HHHHHH", data[:12])
            # Only process queries (QR bit == 0)
            if (flags & 0x8000) != 0 or qdcount == 0:
                continue

            offset = 12
            matched = False
            unicast_reply = False

            for _ in range(qdcount):
                if offset >= len(data):
                    break
                qname, offset = decode_dns_name(data, offset)
                if offset + 4 > len(data):
                    break
                qtype, qclass = struct.unpack("!HH", data[offset : offset + 4])
                offset += 4

                norm_qname = qname.rstrip(".") + "."
                if norm_qname in (
                    self.SERVICE_TYPE,
                    self.INSTANCE_NAME.lower(),
                    self.HOSTNAME,
                ) and qtype in (DNS_TYPE_PTR, DNS_TYPE_SRV, DNS_TYPE_A, DNS_TYPE_TXT, DNS_TYPE_ANY):
                    matched = True
                    if (qclass & 0x8000) != 0:
                        unicast_reply = True

            if not matched:
                continue

            local_ips = get_local_ipv4_addresses()
            best_ip = pick_best_local_ip(addr[0], local_ips)
            if not best_ip:
                continue

            pkt = self._build_response_packet(best_ip)
            try:
                if unicast_reply:
                    self._sock.sendto(pkt, addr)
                else:
                    self._send_multicast(pkt, iface_ip=best_ip)
            except OSError:
                pass
