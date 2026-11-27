import json
import pathlib
import random
import select
import socket
import struct
import subprocess
import tempfile
import time
import zlib

PORT = 0
THRESHOLD = 32


def vint(number):
    number &= 0xFFFFFFFF
    result = bytearray()
    while number > 127:
        result.append((number & 127) | 128)
        number >>= 7
    result.append(number)
    return bytes(result)


def text(value):
    data = value.encode()
    return vint(len(data)) + data


def exact(sock, size):
    result = bytearray()
    while len(result) < size:
        data = sock.recv(size - len(result))
        if not data:
            raise EOFError("peer disconnected")
        result.extend(data)
    return bytes(result)


def number(reader):
    value = 0
    for shift in range(0, 35, 7):
        byte = reader(1)[0]
        value |= (byte & 127) << shift
        if byte < 128:
            return value
    raise ValueError("excessive varint")


def split(data):
    offset = 0

    def reader(size):
        nonlocal offset
        value = data[offset:offset + size]
        offset += size
        return value

    return number(reader), data[offset:]


def wire(packet_id, data=b"", compression=THRESHOLD):
    plain = vint(packet_id) + data
    if compression < 0:
        payload = plain
    elif len(plain) < compression:
        payload = b"\0" + plain
    else:
        payload = vint(len(plain)) + zlib.compress(plain)
    return vint(len(payload)) + payload


def read(sock, compression=THRESHOLD):
    data = exact(sock, number(lambda n: exact(sock, n)))
    if compression >= 0:
        length, data = split(data)
        if length:
            data = zlib.decompress(data)
            assert len(data) == length
    return split(data)


def expect(sock, packet_id, data=None, compression=THRESHOLD):
    actual_id, payload = read(sock, compression)
    assert actual_id == packet_id, (packet_id, actual_id, payload[:12])
    if data is not None:
        assert payload == data, (packet_id, len(data), len(payload))
    return payload


def handshake(version, state):
    return wire(0, vint(version) + text("localhost") + struct.pack(">H", PORT) + vint(state), -1)


def client_socket():
    client = socket.create_connection(("127.0.0.1", PORT), timeout=6)
    return client


def status():
    with client_socket() as client:
        client.sendall(handshake(774, 1) + wire(0, compression=-1))
        raw = expect(client, 0, compression=-1)
        _, data = split(raw)
        description = json.loads(data)
        payload = b"12345678"
        client.sendall(wire(1, payload, -1))
        expect(client, 1, payload, -1)
        return description


def takeover(login, configuration, chunks, expected_x, deltas):
    client = client_socket()
    client.sendall(handshake(774, 2) + wire(0, text("LocalPlayer") + bytes(16), -1))
    expect(client, 3, vint(THRESHOLD), -1)
    expect(client, 2, login)
    client.sendall(wire(3))
    for packet_id, payload in configuration:
        expect(client, packet_id, payload)
    expect(client, 3)
    client.sendall(wire(3))
    expect(client, 48, b"world")
    expect(client, 93, vint(16))
    expect(client, 92, b"\0\0")
    teleport = expect(client, 70)
    teleport_id, position = split(teleport)
    assert teleport_id == 0
    assert struct.unpack_from(">d", position)[0] == expected_x
    expect(client, 38, b"\x0d" + bytes(4))
    expect(client, 12, b"")
    for expected_chunk in chunks:
        expect(client, 44, expected_chunk)
    expect(client, 11, vint(len(chunks)))
    for delta in deltas:
        expect(client, 8, delta)
    client.sendall(wire(0, b"\0") + wire(10, struct.pack(">f", 1)) + wire(43))
    return client


def wait_ready():
    for _ in range(30):
        time.sleep(0.05)
        if "ready for takeover" in status()["description"]["text"]:
            return
    raise AssertionError("bot session did not become ready again")


def map_chunk():
    def section(bits, palette, state):
        if not bits:
            return bytes(2) + b"\0" + vint(palette[0]) + bytes(2)
        data = bytearray(bytes(2) + bytes([bits]))
        if palette:
            data += vint(len(palette)) + b"".join(map(vint, palette))
        per_word = 64 // bits
        for start in range(0, 4096, per_word):
            word = sum(state(i) << ((i - start) * bits)
                       for i in range(start, min(4096, start + per_word)))
            data += struct.pack(">Q", word)
        return data + bytes(2)  # Uniform biome.

    slabs = section(0, [23], None)
    slabs += section(4, [30, 31, 32], lambda i: i % 3)
    slabs += section(15, None, lambda i: 8000 + i % 37)
    slabs += section(0, [0], None) * 21
    return struct.pack(">ii", -4, -4) + b"\0" + vint(len(slabs)) + slabs


def run(upstream_server, command):
    upstream, _ = upstream_server.accept()
    with upstream:
        upstream.settimeout(6)
        expect(upstream, 0, compression=-1)
        expect(upstream, 0, compression=-1)
        upstream.sendall(wire(3, vint(THRESHOLD), -1))
        login = bytes(range(16)) + text("FixtureBot") + b"\0"
        upstream.sendall(wire(2, login))
        expect(upstream, 3)
        expect(upstream, 2)
        expect(upstream, 0)

        upstream.sendall(wire(14, b"\0"))
        expect(upstream, 7, b"\0")
        configuration = [(7, b"registry" * 70), (12, b"feature"), (13, b"tags")]
        upstream.sendall(b"".join(wire(*packet) for packet in configuration) + wire(3))
        expect(upstream, 3)
        position = struct.pack(">ddddddffi", 1.5, 64, 2.5, 0, 0, 0, 0, 0, 0)
        chunk = struct.pack(">ii", 0, 0) + b"\0\0" + bytes(127000)
        block = struct.pack(">q", (1 << 38) | (2 << 12) | 64)
        deltas = [block + vint(value) for value in range(40)]
        upstream.sendall(wire(48, b"world") + wire(70, b"\x11" + position))
        expect(upstream, 43)
        expect(upstream, 8)
        expect(upstream, 30)
        expect(upstream, 0, b"\x11")
        assert "Waiting for the chunk at the upstream player position" in status()["description"]["text"]

        # Some servers send far more chunks than the requested view distance.
        nearby_ring = [struct.pack(">ii", x, 0) + chunk[8:] for x in (3, 5, 8, 12)]
        nearby_ring.insert(1, map_chunk())
        distant_flood = [struct.pack(">ii", x, 0) + chunk[8:] for x in range(13, 660)]
        replayed_chunks = [chunk, *nearby_ring]
        upstream.sendall(wire(12) + wire(44, chunk) + b"".join(
            wire(44, item) for item in (*reversed(nearby_ring), *distant_flood)
        ) + b"".join(wire(8, delta) for delta in deltas) + wire(11, vint(1 + len(nearby_ring) + len(distant_flood))))
        expect(upstream, 10)
        assert command("chunk-map") == "map ok"

        with socket.socket() as unauthorized:
            unauthorized.bind(("127.0.0.2", 0))
            unauthorized.settimeout(6)
            unauthorized.connect(("127.0.0.1", PORT))
            assert unauthorized.recv(1) == b""

        assert "ready for takeover" in status()["description"]["text"]
        with client_socket() as obsolete:
            obsolete.sendall(handshake(773, 2) + wire(0, text("OldClient") + bytes(16), -1))
            assert b"1.21.11" in expect(obsolete, 0, compression=-1)

        with takeover(login, configuration, replayed_chunks, 1.5, deltas[-32:]) as client:
            assert command() == "blocked"
            keepalive = struct.pack(">q", 123456789)
            upstream.sendall(wire(43, keepalive) + wire(119, b'live-update' * 9))
            expect(upstream, 27, keepalive)
            expect(client, 43, keepalive)
            expect(client, 119, b'live-update' * 9)
            client.sendall(wire(27, keepalive))
            movement = struct.pack(">dddffB", 5.5, 64, 2.5, 90, 5, 1)
            frame = wire(30, movement)
            client.sendall(frame[:4])
            time.sleep(0.08)
            client.sendall(frame[4:])
            expect(upstream, 30, movement)

            ping = struct.pack(">i", -742)
            upstream.sendall(wire(59, ping))
            expect(client, 59, ping)
            assert not select.select([upstream], [], [], 0.1)[0], "proxy answered before the client"
            client.sendall(wire(42, b"\x00") + wire(44, ping) + wire(12))
            expect(upstream, 42, b"\x00")
            expect(upstream, 44, ping)
            expect(upstream, 12)

            position = struct.pack(">ddddddffi", 5.5, 64, 2.5, 0, 0, 0, 90, 5, 0)
            upstream.sendall(wire(70, b"\x47" + position))
            expect(client, 70, b"\x47" + position)
            assert not select.select([upstream], [], [], 0.1)[0], "proxy confirmed before client teleport"
            client.sendall(wire(0, b"\x47") + wire(30, movement))
            expect(upstream, 0, b"\x47")
            expect(upstream, 30, movement)

            query = struct.pack(">q", -(1 << 60))
            client.sendall(wire(37, query))
            expect(upstream, 37, query)
            time.sleep(0.27)
            upstream.sendall(wire(60, query))
            expect(client, 60, query)
            count, wait_us, ack_us, gap_us = map(int, command("latency").split())
            assert count == 1 and wait_us >= 250_000
            assert (ack_us, gap_us) == (-1, -1)  # The host fixture uses native TCP.

        wait_ready()
        assert command() == "sent"
        expect(upstream, 6, text("fixture"))
        with takeover(login, configuration, replayed_chunks, 5.5, deltas[-32:]) as client:
            ping = struct.pack(">i", -743)
            upstream.sendall(wire(59, ping) + wire(70, b"\x48" + position))
            expect(client, 59, ping)
            expect(client, 70, b"\x48" + position)
            data = random.Random(74).randbytes(550 * 1024)
            upstream.sendall(wire(119, data))
            assert client.recv(1) == b""
            expect(upstream, 44, ping)
            expect(upstream, 0, b"\x48")
            expect(upstream, 30, movement)
            upstream.sendall(wire(43, b"bot-aliv"))
            expect(upstream, 27, b"bot-aliv")
        wait_ready()

        with takeover(login, configuration, replayed_chunks, 5.5, deltas[-32:]) as client:
            upstream.sendall(wire(116))
            assert client.recv(1) == b""
            expect(upstream, 15)
            upstream.sendall(wire(4, b"reconfig"))
            expect(upstream, 4, b"reconfig")

        print("PASS: source IP, protocol gate, radius-4 chunk map, configuration/large-chunk replay, bidirectional relay,"
              " takeover/rejoin, congestion recovery, and upstream reconfiguration")


def main():
    global PORT
    fixture = pathlib.Path(__file__).resolve().parent / "proxy_host"
    root = fixture.parents[1]
    with tempfile.TemporaryDirectory() as directory:
        binary = pathlib.Path(directory) / "proxy_fixture"
        sources = [root / "main" / name for name in (
            "proxy/mc_proxy.cpp", "proxy/mc_proxy_latency.cpp", "proxy/mc_proxy_transport.cpp",
            "protocol/mc_wire.cpp", "protocol/tcp_socket.cpp", "protocol/chunk_palette.cpp",
            "protocol/entity_tracker.cpp", "protocol/mc_connection.cpp",
            "protocol/slot_reader.cpp", "protocol/text_component.cpp",
        )]
        subprocess.run([
            "g++", "-std=c++20", "-O2", "-pthread", "-Wall", "-Wextra",
            "-I", str(root / "main"), "-I", str(fixture),
            *map(str, sources), str(fixture / "host_main.cpp"), "-lz", "-o", str(binary)
        ], check=True)
        with socket.socket() as reservation:
            reservation.bind(("127.0.0.1", 0))
            PORT = reservation.getsockname()[1]
        with socket.socket() as server, tempfile.TemporaryFile(mode="w+") as log:
            server.bind(("127.0.0.1", 0))
            server.listen()
            server.settimeout(6)
            process = subprocess.Popen(
                [str(binary), str(server.getsockname()[1]), str(PORT)],
                stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=log, text=True,
            )

            def command(text="fixture"):
                process.stdin.write(text + "\n")
                process.stdin.flush()
                assert select.select([process.stdout], [], [], 6)[0], "bot control did not respond"
                return process.stdout.readline().strip()

            try:
                run(server, command)
            except BaseException:
                log.seek(0)
                print(log.read())
                raise
            finally:
                process.terminate()
                process.wait(timeout=4)


if __name__ == "__main__":
    main()
