"""Two real localhost TCP listeners, real C client, deterministic grant clock."""
from contextlib import ExitStack
from pathlib import Path
import socket
import subprocess
import tempfile


def listen(stack, port=0):
    server = stack.enter_context(socket.socket())
    server.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    server.settimeout(2)
    server.bind(("127.0.0.1", port))
    server.listen(1)
    return server


def receive(sock, size):
    data = b""
    while len(data) < size:
        fragment = sock.recv(size - len(data))
        if not fragment:
            raise EOFError("unexpected disconnect")
        data += fragment
    return data


def exercise(client, stack):
    servers = [listen(stack), listen(stack)]
    pairs = [None, None]
    successes = [0, 0]

    def grant(i, now, op="-", data=b""):
        client.stdin.write(f"{i} {now} {op}" + (f" {len(data)} {data.hex()}" if data else "") + "\n")
        client.stdin.flush()
        action, event, *body = client.stdout.readline().split()
        if event == "1":
            successes[i] += 1
        return action, int(event), body

    def connect(i, now):
        assert grant(i, now)[:2] == ("C", 0)
        sock = stack.enter_context(socket.create_connection(servers[i].getsockname(), timeout=2))
        peer = stack.enter_context(servers[i].accept()[0])
        peer.settimeout(2)
        pairs[i] = sock, peer
        assert grant(i, now+1, "C")[1] == 0

    def request(i, now):
        sock, peer = pairs[i]
        action, event, body = grant(i, now)
        assert action == "W" and not event
        sock.sendall(bytes.fromhex(body[0]))
        frame = receive(peer, 12)
        assert frame[2:] == bytes.fromhex("00000006ff0300640001")
        return frame[:2] + bytes.fromhex("00000005ff0302002a")

    def read(i, now):
        sock, peer = pairs[i]
        response = request(i, now)
        for part, event in ((response[:4], 0), (response[4:], 1)):
            peer.sendall(part)
            assert grant(i, now+1, "R", receive(sock, len(part)))[1] == event

    for i in range(2):
        connect(i, 0)
        read(i, 5)
    sock, peer = pairs[1]
    late = request(1, 10)
    read(0, 100)
    assert grant(1, 130)[:2] == ("X", 3)
    peer.sendall(late)
    sock.close()
    peer.close()
    assert grant(1, 629)[0] == "-"
    connect(1, 630)
    read(1, 635)
    for cycle in range(10):
        now = 700 + 600*cycle
        sock, peer = pairs[1]
        peer.sendall(request(1, now)[:5])
        assert grant(1, now+1, "R", receive(sock, 5))[1] == 0
        port = servers[1].getsockname()[1]
        servers[1].close()
        peer.close()
        assert not sock.recv(1)
        sock.close()
        assert grant(1, now+2, "X")[1] == 4
        read(0, now+50)
        servers[1] = listen(stack, port)
        connect(1, now+502)
        read(1, now+505)
    for i in range(2):
        assert grant(i, 6800, "L")[1] == 7
        for sock in pairs[i]:
            sock.close()
        connect(i, 7300)
        read(i, 7310)
    assert successes == [13, 13]
    print("loopback PASS: 26 valid replies, 1 timeout, 10 server restarts, simulated link recovery")


def main():
    root = Path(__file__).resolve().parents[2]
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "loopback.exe"
        subprocess.run(["gcc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-Idrivers/include",
                        "drivers/src/modbus_registers.c", "drivers/src/modbus_tcp.c",
                        "drivers/src/modbus_tcp_client.c", "static/tests/modbus_tcp/loopback.c",
                        "-o", str(exe)], cwd=root, check=True)
        with subprocess.Popen([exe], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True) as client:
            try:
                with ExitStack() as stack:
                    exercise(client, stack)
            finally:
                client.stdin.close()
                assert client.wait(timeout=5) == 0


if __name__ == "__main__":
    main()
