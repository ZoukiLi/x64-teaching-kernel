import os
import re
import selectors
import subprocess
import sys
import time


def boot(command, scripts, expected):
    with subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                          stderr=subprocess.STDOUT) as machine:
        transcript = bytearray()
        sent = 0
        next_prompt = 0
        deadline = time.monotonic() + 20
        try:
            with selectors.DefaultSelector() as channel:
                channel.register(machine.stdout, selectors.EVENT_READ)
                while time.monotonic() < deadline:
                    if not channel.select(max(0, deadline - time.monotonic())):
                        break
                    data = os.read(machine.stdout.fileno(), 4096)
                    if not data:
                        break
                    transcript.extend(data)
                    prompt = transcript.find(b"os> ", next_prompt)
                    while sent < len(scripts) and prompt >= 0:
                        machine.stdin.write(scripts[sent])
                        machine.stdin.flush()
                        sent += 1
                        next_prompt = prompt + len(b"os> ")
                        prompt = transcript.find(b"os> ", next_prompt)
            status = machine.wait(timeout=1)
        finally:
            if machine.poll() is None:
                machine.kill()
                machine.wait()
            print(transcript.decode(errors="replace"), end="")
        if status != 1 or sent != len(scripts):
            raise RuntimeError(f"QEMU exited with status {status}")
        for text in expected:
            if text not in transcript:
                raise RuntimeError(f"missing shell output {text!r}")
        if b"sh: command failed" in transcript or b"sh: builtin failed" in transcript:
            raise RuntimeError("shell command failed")
        if b"ATA sector read/write/flush ok" in transcript or b"pmm cross-cpu allocation/free ok" in transcript:
            raise RuntimeError("interactive boot ran the kernel self-tests")
        return transcript


command = sys.argv[1:]
boot(command, [b"mkdir /play\ncd /play\necho persistent >note\necho more >>note\ncat <note | wc\nls\nexit\n"],
     [b"\n16\n", b"\nnote\n", b"user exit 0\n"])
transcript = boot(command, [b"cat /play/note\n", b"uptime\n", b"ps\n", b"futex_demo\n",
                            b"sync_demo\n", b"mmap_demo /play/note\n", b"pair_demo\n", b"poll_demo\n",
                            b"cache_demo /play/note\n", b"exit\n"],
                  [b"\npersistent\nmore\n", b"\nticks: ", b"PID TID CPU STATE CYCLES IO_BLOCK IO_WAKE COMMAND\n",
                   b"consumer received 42\n", b"mutex: 3 blocked, counter=768\n",
                   b"cond: predicate rechecked, signal=1, broadcast=2\n", b"first byte after close: 112\n",
                   b"socketpair: ping -> pong, last close -> EOF\n", b"second fd ready, blocks +1 wakes +1",
                   b"two independent mappings, one fill, one hit; survives child exit", b"user exit 0\n"])
# 其他核上的 shell 此时可能尚未来得及 wait；ps 自己正在处理取样请求。
if not re.search(rb"^1 \d+ \d+ (ready|running|child) \d+ \d+ \d+ sh$", transcript, re.MULTILINE):
    raise RuntimeError("ps did not report the shell")
if not re.search(rb"^\d+ \d+ \d+ running \d+ \d+ \d+ ps$", transcript, re.MULTILINE):
    raise RuntimeError("ps did not report its running task")
print("ELF exec, interrupt-driven shell, ps, futex demo, pipeline and persistent file ok")
