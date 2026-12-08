"""在 WSL 回环接口上用普通 UDP/TCP socket 验证 guest，pcap 留作对照。"""
import os
import re
import selectors
import socket
import struct
import subprocess
import sys
import tempfile
import time
from pathlib import Path

build = Path("build/kernel")
capture = build / "echo.pcap"
local = "127.0.0.1"


def free_port(kind):
    with socket.socket(type=kind) as sock:
        sock.bind((local, 0))
        return sock.getsockname()[1]


class Console:
    def __init__(self, machine):
        self.machine = machine
        self.log = bytearray()
        self.cursor = 0

    def expect(self, text, timeout=12):
        end = time.monotonic() + timeout
        with selectors.DefaultSelector() as sel:
            sel.register(self.machine.stdout, selectors.EVENT_READ)
            while text not in self.log[self.cursor:]:
                if not sel.select(max(0, end - time.monotonic())):
                    raise RuntimeError(f"serial timeout waiting for {text!r}")
                chunk = os.read(self.machine.stdout.fileno(), 4096)
                if not chunk:
                    raise RuntimeError(f"QEMU exited before {text!r}")
                self.log.extend(chunk)
            self.cursor = self.log.index(text, self.cursor) + len(text)

    def command(self, line):
        self.machine.stdin.write(line + b"\n")
        self.machine.stdin.flush()


def stats(console):
    start = console.cursor
    console.command(b"iostat")
    console.expect(b"os> ")
    values = dict(re.findall(rb"(\w+)=(\d+)", console.log[start:console.cursor]))
    return {key.decode(): int(value) for key, value in values.items()}


def exercise(console, udp_port, tcp_port, polling):
    console.expect(b"os> ")
    initial = stats(console)
    time.sleep(0.2)
    idle = stats(console)
    assert idle["frames"] == initial["frames"]
    empty = idle["empty"] - initial["empty"]
    assert (empty > 0) if polling else (empty == 0)
    console.command(b"pair_demo")
    console.expect(b"last close -> EOF")
    console.expect(b"os> ")
    with socket.socket(type=socket.SOCK_DGRAM) as server:
        server.bind((local, 0))
        server.settimeout(6)
        console.command(f"netecho probe {server.getsockname()[1]}".encode())
        ping, sender = server.recvfrom(128)
        assert ping == b"ping"
        server.sendto(ping, sender)
        console.expect(b"guest received host UDP echo")
        console.expect(b"os> ")
    console.command(b"netecho udp")
    console.expect(b"UDP ready")
    with socket.socket(type=socket.SOCK_DGRAM) as a, socket.socket(type=socket.SOCK_DGRAM) as b:
        for sock in (a, b):
            sock.connect((local, udp_port))
            sock.settimeout(5)
        # 同一服务接收两个来源；数据报保留边界和返回地址。
        messages = (b"a\x00b", bytes(range(256)) * 2)
        a.send(messages[0])
        b.send(messages[1])
        assert b.recv(1024) == messages[1] and a.recv(1024) == messages[0]
        a.send(b"quit")
        assert a.recv(1024) == b"quit"
    console.expect(b"os> ")
    before_single = stats(console)
    console.command(b"netecho udp")
    console.expect(b"UDP ready")
    with socket.socket(type=socket.SOCK_DGRAM) as client:
        client.settimeout(5)
        client.sendto(b"quit", (local, udp_port))
        assert client.recv(16) == b"quit"
    console.expect(b"os> ")
    single = stats(console)
    assert single["frames"] > before_single["frames"]
    # 发给已关闭的 guest 端口，让网卡处理突发，避开应用层 UDP 队列容量的影响。
    with socket.socket(type=socket.SOCK_DGRAM) as client:
        for i in range(48):
            client.sendto(bytes([i]), (local, udp_port))
    # 等 RX 计数稳定，两个接收策略都能跑完多个批次再对照。
    end = time.monotonic() + 3
    last_frames, stable = single["frames"], 0
    while True:
        time.sleep(0.05)
        burst = stats(console)
        stable = stable + 1 if burst["frames"] == last_frames else 0
        last_frames = burst["frames"]
        if (last_frames > single["frames"] and stable >= 3) or time.monotonic() >= end:
            break
    assert burst["frames"] - single["frames"] >= 8
    assert 0 < burst["max_batch"] <= burst["budget"]
    assert (burst["irqs"] == 0) if polling else (burst["irqs"] > 0)
    print(f"{'tick' if polling else 'IRQ'} idle empty +{empty}, "
          f"single frames +{single['frames'] - before_single['frames']}, "
          f"burst frames +{burst['frames'] - single['frames']}, max batch {burst['max_batch']}")
    console.command(b"netecho tcp")
    console.expect(b"TCP ready")
    with socket.create_connection((local, tcp_port), timeout=8) as client:
        # 首段回显故意丢失。等待期间客户端不发新数据，定时器必须独立推进。
        first = b"hello"
        client.sendall(first)
        assert client.recv(len(first), socket.MSG_WAITALL) == first
        # 长度大于 guest 接收窗口和发送 MSS，包含零字节；半关闭后继续读。
        rest = bytes(range(251)) * 19
        client.sendall(rest)
        client.shutdown(socket.SHUT_WR)
        echoed = bytearray()
        while data := client.recv(1024):
            echoed.extend(data)
        assert echoed == rest, f"echo length {len(echoed)}, expected {len(rest)}"
    console.expect(b"TCP application saw EOF")
    console.expect(b"os> ")
    console.command(b"poll_demo net")
    console.expect(b"network poll ready")
    with socket.create_connection((local, tcp_port), timeout=5) as stream:
        stream.sendall(b"X")
        assert stream.recv(1) == b"X"
        # TCP 保持打开但空闲时，另一个 fd 的 UDP 数据必须能立即唤醒同一进程。
        with socket.socket(type=socket.SOCK_DGRAM) as udp:
            udp.settimeout(5)
            udp.sendto(b"Y", (local, udp_port))
            assert udp.recv(8) == b"Y"
        stream.shutdown(socket.SHUT_WR)
        assert stream.recv(1) == b""
    console.expect(b"os> ")
    console.command(b"exit")
    console.expect(b"user exit 0")
    for expected in (b"withheld first TCP data", b"timer retransmitted data", b"replayed incoming TCP data"):
        assert expected in console.log, expected


def check_capture(path):
    # QEMU filter-dump 生成标准 pcap。区分 guest 视角的握手方向和双方 FIN。
    raw = path.read_bytes()
    order = {b"\xd4\xc3\xb2\xa1": "<", b"\xa1\xb2\xc3\xd4": ">"}[raw[:4]]
    offset = 24
    events = []
    while offset < len(raw):
        _, _, size, _ = struct.unpack_from(order + "IIII", raw, offset)
        frame = raw[offset + 16:offset + 16 + size]
        offset += 16 + size
        if frame[12:14] == b"\x08\x06":
            events.append(("arp", int.from_bytes(frame[20:22], "big")))
        if frame[12:14] != b"\x08\x00" or frame[23] != 6:
            continue
        tcp = 14 + 4 * (frame[14] & 15)
        direction = "guest" if frame[26:30] == b"\x0a\x00\x02\x0f" else "peer"
        events.append((direction, frame[tcp + 13] & 0x17))
    cursor = 0
    for evt in (("arp", 1), ("arp", 2), ("peer", 2), ("guest", 18), ("peer", 16),
                ("peer", 17), ("guest", 17), ("peer", 16)):
        cursor = events.index(evt, cursor) + 1


def run(polling):
    udp_port, tcp_port = free_port(socket.SOCK_DGRAM), free_port(socket.SOCK_STREAM)
    slirp = (f"user,id=lab,ipv6=off,hostfwd=udp:{local}:{udp_port}-10.0.2.15:7000,"
             f"hostfwd=tcp:{local}:{tcp_port}-10.0.2.15:7000")
    with tempfile.TemporaryDirectory(dir=build) as work:
        disk = Path(work) / "disk.raw"
        trace = Path(work) / "echo.pcap"
        with disk.open("wb") as image:
            image.truncate(2 << 20)
        command = sys.argv[1:] + ["-drive", f"file={disk},format=raw,if=ide",
                                  "-device", "e1000,netdev=lab", "-netdev", slirp, "-object",
                                  f"filter-dump,id=trace,netdev=lab,file={trace}"]
        if polling:
            command[command.index("-smbios") + 1] += " netpoll"
        with subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                              stderr=subprocess.STDOUT) as machine:
            console = Console(machine)
            try:
                exercise(console, udp_port, tcp_port, polling)
                assert machine.wait(timeout=3) == 1
            finally:
                if machine.poll() is None:
                    machine.terminate()
                    machine.wait(timeout=3)
                console.log.extend(machine.stdout.read())
                print(console.log.decode(errors="replace"))
        check_capture(trace)
        output = capture.with_name("echo-poll.pcap") if polling else capture
        trace.replace(output)
    print(f"socketpair, UDP, TCP retransmission/duplicate suppression/half-close OK; {output}")


if __name__ == "__main__":
    run(False)
    run(True)
