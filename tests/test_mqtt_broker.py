#!/usr/bin/env python3
"""
Integration test suite for the embedded MQTT 3.1.1 broker on the WT32-ETH01 gateway.
Uses raw TCP sockets (no external dependencies required).

Tests:
  1. Wildcards '+' and '#' across multiple topic levels
  2. Retained messages (delivery on SUBSCRIBE + deletion with empty payload)
  3. Last Will and Testament (published on ungraceful drop)
  4. Authentication rejection on wrong password
  5. Protocol violation: PUBLISH without CONNECT disconnects client
  6. 4 simultaneous clients connected and receiving messages
"""

import argparse
import socket
import struct
import time


def encode_varlen(n: int) -> bytes:
    out = bytearray()
    while True:
        b = n % 128
        n //= 128
        if n > 0:
            b |= 0x80
        out.append(b)
        if n == 0:
            break
    return bytes(out)


def encode_str(s: str) -> bytes:
    b = s.encode("utf-8")
    return struct.pack("!H", len(b)) + b


def pkt_connect(client_id: str, user: str = "", password: str = "",
                will_topic: str = "", will_msg: str = "", will_retain: bool = False) -> bytes:
    flags = 0x02  # Clean session
    payload = bytearray(encode_str(client_id))
    if will_topic:
        flags |= 0x04
        if will_retain:
            flags |= 0x20
        payload += encode_str(will_topic)
        payload += encode_str(will_msg)
    if user:
        flags |= 0x80
        payload += encode_str(user)
    if password:
        flags |= 0x40
        payload += encode_str(password)

    var_hdr = encode_str("MQTT") + bytes([4, flags]) + struct.pack("!H", 30)
    body = var_hdr + bytes(payload)
    return bytes([0x10]) + encode_varlen(len(body)) + body


def pkt_publish(topic: str, msg: bytes, retain: bool = False) -> bytes:
    hdr0 = 0x30 | (0x01 if retain else 0x00)
    body = encode_str(topic) + msg
    return bytes([hdr0]) + encode_varlen(len(body)) + body


def pkt_subscribe(pid: int, topic_filter: str) -> bytes:
    body = struct.pack("!H", pid) + encode_str(topic_filter) + bytes([0x00])
    return bytes([0x82]) + encode_varlen(len(body)) + body


def pkt_disconnect() -> bytes:
    return b"\xE0\x00"


def recv_packet(sock: socket.socket, timeout: float = 2.0):
    sock.settimeout(timeout)
    hdr0 = sock.recv(1)
    if not hdr0:
        return None, b""
    rem_len = 0
    mult = 1
    while True:
        b = sock.recv(1)
        if not b:
            return None, b""
        val = b[0]
        rem_len += (val & 0x7F) * mult
        if (val & 0x80) == 0:
            break
        mult *= 128
    body = bytearray()
    while len(body) < rem_len:
        chunk = sock.recv(rem_len - len(body))
        if not chunk:
            return None, b""
        body.extend(chunk)
    return hdr0[0], bytes(body)


def parse_publish(body: bytes):
    tlen = struct.unpack("!H", body[:2])[0]
    topic = body[2:2 + tlen].decode("utf-8")
    payload = body[2 + tlen:]
    return topic, payload


def connect_client(host: str, port: int, cid: str, user: str = "", password: str = "",
                   will_topic: str = "", will_msg: str = "", will_retain: bool = False):
    s = socket.create_connection((host, port), timeout=3.0)
    s.sendall(pkt_connect(cid, user, password, will_topic, will_msg, will_retain))
    hdr0, body = recv_packet(s)
    assert hdr0 == 0x20 and len(body) == 2 and body[1] == 0x00, f"CONNACK failed: {hdr0}, {body}"
    return s


def test_wildcards(host: str, port: int, user: str, password: str):
    print("[1/6] Testing wildcards '+' and '#'...")
    sub = connect_client(host, port, "test_sub_wc", user, password)
    pub = connect_client(host, port, "test_pub_wc", user, password)

    sub.sendall(pkt_subscribe(1, "solplanet/+/pac"))
    hdr0, _ = recv_packet(sub)
    assert hdr0 == 0x90

    sub.sendall(pkt_subscribe(2, "solplanet/test/#"))
    hdr0, _ = recv_packet(sub)
    assert hdr0 == 0x90

    pub.sendall(pkt_publish("solplanet/asw2000/pac", b"1234"))
    pub.sendall(pkt_publish("solplanet/test/a/b/c", b"deep"))

    received = {}
    for _ in range(2):
        h, b = recv_packet(sub)
        assert (h >> 4) == 3
        t, p = parse_publish(b)
        received[t] = p

    assert received.get("solplanet/asw2000/pac") == b"1234"
    assert received.get("solplanet/test/a/b/c") == b"deep"

    sub.sendall(pkt_disconnect())
    pub.sendall(pkt_disconnect())
    sub.close()
    pub.close()
    print("  OK")


def test_retained(host: str, port: int, user: str, password: str):
    print("[2/6] Testing retained messages & deletion...")
    pub = connect_client(host, port, "test_pub_ret", user, password)
    pub.sendall(pkt_publish("solplanet/ret/val", b"42", retain=True))
    time.sleep(0.2)

    sub1 = connect_client(host, port, "test_sub_ret1", user, password)
    sub1.sendall(pkt_subscribe(1, "solplanet/ret/+"))
    h, _ = recv_packet(sub1)
    assert h == 0x90
    h, b = recv_packet(sub1)
    assert (h >> 4) == 3
    t, p = parse_publish(b)
    assert t == "solplanet/ret/val" and p == b"42"
    sub1.sendall(pkt_disconnect())
    sub1.close()

    # Delete retained message with empty payload
    pub.sendall(pkt_publish("solplanet/ret/val", b"", retain=True))
    time.sleep(0.2)

    sub2 = connect_client(host, port, "test_sub_ret2", user, password)
    sub2.sendall(pkt_subscribe(2, "solplanet/ret/+"))
    h, _ = recv_packet(sub2)
    assert h == 0x90
    try:
        h, b = recv_packet(sub2, timeout=0.5)
        assert False, f"Expected no retained message after deletion, got {h}"
    except socket.timeout:
        pass

    sub2.sendall(pkt_disconnect())
    pub.sendall(pkt_disconnect())
    sub2.close()
    pub.close()
    print("  OK")


def test_lwt(host: str, port: int, user: str, password: str):
    print("[3/6] Testing Last Will and Testament...")
    watcher = connect_client(host, port, "test_lwt_watch", user, password)
    watcher.sendall(pkt_subscribe(1, "solplanet/lwt/status"))
    h, _ = recv_packet(watcher)
    assert h == 0x90

    victim = connect_client(host, port, "test_lwt_victim", user, password,
                            will_topic="solplanet/lwt/status", will_msg="offline", will_retain=False)
    # Ungraceful close without DISCONNECT
    victim.close()

    h, b = recv_packet(watcher, timeout=3.0)
    assert (h >> 4) == 3
    t, p = parse_publish(b)
    assert t == "solplanet/lwt/status" and p == b"offline"

    watcher.sendall(pkt_disconnect())
    watcher.close()
    print("  OK")


def test_wrong_password(host: str, port: int, user: str):
    if not user:
        print("[4/6] Skipping wrong-password test (no MQTT username configured)")
        return
    print("[4/6] Testing wrong password rejection...")
    s = socket.create_connection((host, port), timeout=3.0)
    s.sendall(pkt_connect("test_bad_auth", user, "definitely_wrong_password_123"))
    h, b = recv_packet(s)
    assert h == 0x20 and len(b) == 2 and b[1] in (0x04, 0x05), f"Expected auth reject, got {h} {b}"
    s.close()
    print("  OK")


def test_publish_without_connect(host: str, port: int):
    print("[5/6] Testing PUBLISH without CONNECT...")
    s = socket.create_connection((host, port), timeout=3.0)
    s.sendall(pkt_publish("solplanet/bad", b"hack"))
    h, _ = recv_packet(s, timeout=2.0)
    assert h is None, f"Expected immediate disconnect, got packet {h}"
    s.close()
    print("  OK")


def test_four_clients(host: str, port: int, user: str, password: str):
    print("[6/6] Testing 4 simultaneous clients...")
    clients = [connect_client(host, port, f"test_multi_{i}", user, password) for i in range(4)]
    for i, c in enumerate(clients):
        c.sendall(pkt_subscribe(i + 1, "solplanet/multi/ping"))
        h, _ = recv_packet(c)
        assert h == 0x90

    clients[0].sendall(pkt_publish("solplanet/multi/ping", b"pong"))
    for c in clients:
        h, b = recv_packet(c)
        assert (h >> 4) == 3
        t, p = parse_publish(b)
        assert t == "solplanet/multi/ping" and p == b"pong"

    for c in clients:
        c.sendall(pkt_disconnect())
        c.close()
    print("  OK")


def main():
    parser = argparse.ArgumentParser(description="Test embedded MQTT broker")
    parser.add_argument("--host", required=True, help="Gateway IP or hostname")
    parser.add_argument("--port", type=int, default=1883, help="MQTT port (default 1883)")
    parser.add_argument("--user", default="", help="MQTT username (if configured)")
    parser.add_argument("--password", default="", help="MQTT password (if configured)")
    args = parser.parse_args()

    test_wildcards(args.host, args.port, args.user, args.password)
    test_retained(args.host, args.port, args.user, args.password)
    test_lwt(args.host, args.port, args.user, args.password)
    test_wrong_password(args.host, args.port, args.user)
    test_publish_without_connect(args.host, args.port)
    test_four_clients(args.host, args.port, args.user, args.password)
    print("\nAll MQTT broker tests passed!")


if __name__ == "__main__":
    main()
