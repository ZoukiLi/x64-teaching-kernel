"""Boot the real shell, edit and run BASIC, then reach the guest over HTTP."""
import socket
import subprocess
import sys
import tempfile
from pathlib import Path

from network import Console, free_port


def keys(console, data):
    console.machine.stdin.write(data)
    console.machine.stdin.flush()


def shell(console, command):
    start = console.cursor
    console.command(command)
    console.expect(b"os> ")
    output = bytes(console.log[start:console.cursor]).replace(b"\r", b"")
    assert b"sh: command failed" not in output, output
    return output


def http(port, method="GET", data=None, path="/"):
    args = ["curl", "--noproxy", "*", "--silent", "--show-error", "--max-time", "6",
            "-w", "\n%{http_code}", "-X", method]
    if data is not None:
        args += ["--data-binary", "@-"]
    response = subprocess.run(args + [f"http://127.0.0.1:{port}{path}"],
                              input=data, capture_output=True, check=True).stdout
    body, status = response.rsplit(b"\n", 1)
    return int(status), body


def edit_and_publish(console, port):
    console.command(b"kilo square.bas")
    console.expect(b"Ctrl-F = find")
    keys(console, b"10 for i = 1 to 3\r20 print i*i\r30 next i\r40 end\x13")
    console.expect(b"bytes written on disk")
    keys(console, b"\x11")
    console.expect(b"os> ")
    assert b"\n1\n4\n9\n" in shell(console, b"ubasic square.bas")

    # Open the saved file, find the loop bound, and change 3 to 4.
    console.command(b"kilo square.bas")
    console.expect(b"Ctrl-F = find")
    keys(console, b"\x063\r\x1b[C\x7f4\x13")
    console.expect(b"bytes written on disk")
    keys(console, b"\x11")
    console.expect(b"os> ")
    assert b"\n1\n4\n9\n16\n" in shell(console, b"ubasic square.bas")
    print("PASS Kilo create, save, reopen, search, edit; uBASIC loop and arithmetic")

    shell(console, b"echo '10 rem a comment' > sum.bas")
    shell(console, b"echo >> sum.bas")
    shell(console, b"echo '200 print 20*20' >> sum.bas")
    assert b"\n400\n" in shell(console, b"ubasic sum.bas")

    shell(console, b"ubasic square.bas > board.txt")
    console.command(b"guestbook board.txt")
    console.expect(b"q to quit)")
    initial = b"1\n4\n9\n16\n"
    assert http(port) == (200, initial)
    message = "WSL 发给 guest 的留言".encode()
    assert http(port, "POST", message) == (201, b"saved\n")
    assert http(port, "GET", path="/missing")[0] == 404
    assert http(port, "POST", b"x"*513)[0] == 413
    # Half-close mid-body. No partial line may be appended to the guest file.
    with socket.create_connection(("127.0.0.1", port), timeout=6) as client:
        client.sendall(b"POST / HTTP/1.0\r\nContent-Length: 8\r\n\r\nabc")
        client.shutdown(socket.SHUT_WR)
        response = client.makefile("rb").read()
        assert response.startswith(b"HTTP/1.0 400"), response
    # Split the header terminator and payload over separate sends.
    with socket.create_connection(("127.0.0.1", port), timeout=6) as client:
        for fragment in [b"POST / HTTP/1.0\r", b"\ncontent-length: 4\r\n\r", b"\ntw", b"o!"]:
            client.sendall(fragment)
        assert client.makefile("rb").read().startswith(b"HTTP/1.0 201")
    assert http(port) == (200, initial + message + b"\ntwo!\n")
    keys(console, b"q")
    console.expect(b"os> ")
    assert message + b"\ntwo!\n" in shell(console, b"cat board.txt")
    print("PASS host curl GET/POST, UTF-8, status codes, partial body, guest disk contents")


def persisted(console, port):
    assert b"\n1\n4\n9\n16\n" in shell(console, b"ubasic square.bas")
    console.command(b"guestbook board.txt")
    console.expect(b"q to quit)")
    assert http(port) == (200, "1\n4\n9\n16\nWSL 发给 guest 的留言\ntwo!\n".encode())
    keys(console, b"q")
    console.expect(b"os> ")
    print("PASS second boot, BASIC file and messages persisted")


def boot(disk, exercise):
    port = free_port(socket.SOCK_STREAM)
    args = sys.argv[1:] + ["-drive", f"file={disk},format=raw,if=ide",
                            "-device", "e1000,netdev=board", "-netdev",
                            f"user,id=board,hostfwd=tcp:127.0.0.1:{port}-10.0.2.15:7000"]
    with subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                          stderr=subprocess.STDOUT) as machine:
        console = Console(machine)
        try:
            console.expect(b"os> ", timeout=25)
            exercise(console, port)
            console.command(b"exit")
            console.expect(b"user exit 0")
            assert machine.wait(timeout=4) == 1
        except BaseException:
            print(repr(bytes(console.log[-1800:])), file=sys.stderr)
            raise
        finally:
            if machine.poll() is None:
                machine.kill()
                machine.wait()


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as tmp:
        disk = Path(tmp) / "guest.raw"
        with disk.open("wb") as out:
            out.truncate(2 << 20)
        boot(disk, edit_and_publish)
        boot(disk, persisted)
