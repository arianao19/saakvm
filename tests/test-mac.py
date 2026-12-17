import struct
import subprocess
import time


def frame(kind, code=0, x=0, y=0, version=2):
    return struct.pack(">BBHii", version, kind, code, x, y)


def trace(payload):
    return subprocess.run(
        ["./saakvm", "trace"], input=payload, capture_output=True,
        check=False, timeout=3,
    )


events = frame(2, 56) + frame(6, 0) + frame(5, x=-1, y=2)
expected = b"2 56 0 0\n6 0 0 0\n5 0 -1 2\n3 56 0 0\n7 0 0 0\n"
# RESET releases what is held, then is passed on itself (libei ends its emulation there).
for suffix, status, out in [(b"", 0, expected), (frame(9), 0, expected + b"9 0 0 0\n"),
                            (frame(1, version=3), 1, expected), (b"\x01", 1, expected)]:
    result = trace(events + suffix)
    assert (result.returncode, result.stdout) == (status, out), result

with subprocess.Popen(
    ["./saakvm", "trace"], stdin=subprocess.PIPE,
    stdout=subprocess.PIPE, stderr=subprocess.PIPE,
) as process:
    for piece in (events[:1], events[1:13], events[13:]):
        process.stdin.write(piece)
        process.stdin.flush()
        time.sleep(0.025)
    assert process.wait(timeout=8) == 1
    assert process.stdout.read() == expected
    assert b"timeout" in process.stderr.read()

for head, status, out in [(b"", 0, expected), (events[:1], 1, b"")]:
    with subprocess.Popen(
        ["./saakvm", "trace"], stdin=subprocess.PIPE,
        stdout=subprocess.PIPE, stderr=subprocess.PIPE,
    ) as process:
        process.stdin.write(head)
        process.stdin.flush()
        time.sleep(1.5)
        if not head:
            process.stdin.write(events)
        process.stdin.close()
        assert process.wait(timeout=3) == status
        assert process.stdout.read() == out

# Silence releases held input after 1 s but keeps the session; later frames still apply.
with subprocess.Popen(
    ["./saakvm", "trace"], stdin=subprocess.PIPE,
    stdout=subprocess.PIPE, stderr=subprocess.PIPE,
) as process:
    process.stdin.write(frame(2, 56))
    process.stdin.flush()
    time.sleep(1.6)
    assert process.poll() is None
    process.stdin.write(frame(3, 56) + frame(5, x=-1, y=2))
    process.stdin.close()
    assert process.wait(timeout=3) == 0
    assert process.stdout.read() == b"2 56 0 0\n3 56 0 0\n5 0 -1 2\n"

print("fragmented frames, EOF, reset, invalid frames, watchdog, idle peer and stall recovery tests passed")
