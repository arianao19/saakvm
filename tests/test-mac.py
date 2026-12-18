import os
import stat
import struct
import subprocess
import tempfile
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


# A first frame that starts after a long wait for the peer gets its own second to complete.
with subprocess.Popen(
    ["./saakvm", "trace"], stdin=subprocess.PIPE,
    stdout=subprocess.PIPE, stderr=subprocess.PIPE,
) as process:
    time.sleep(1.2)
    process.stdin.write(frame(5, x=2, y=2)[:5])
    process.stdin.flush()
    time.sleep(0.3)
    process.stdin.write(frame(5, x=2, y=2)[5:])
    process.stdin.close()
    assert process.wait(timeout=3) == 0
    assert process.stdout.read() == b"5 0 2 2\n"


def cli(*args, env=None):
    return subprocess.run(["./saakvm", *args], capture_output=True, check=False, timeout=5, env=env)


# The commands a GUI or a user runs to set up: a lost or half-written config or key would
# leave the machine without its keyboard and mouse.
with tempfile.TemporaryDirectory() as tmp:
    key, conf = os.path.join(tmp, "key"), os.path.join(tmp, "a", "b", "saakvm.conf")
    assert cli("keygen", key).returncode == 0
    assert os.stat(key).st_size == 32 and stat.S_IMODE(os.stat(key).st_mode) == 0o600
    with open(key, "rb") as f:
        first = f.read()
    result = cli("keygen", key)  # never overwrites a key the peers already share
    assert result.returncode == 1 and b"cannot generate key" in result.stderr
    with open(key, "rb") as f:
        assert f.read() == first

    want = ("mode = server\nlisten = 4000\nkey = %s\ntoggle_key = f8\nquit_key = f12\n"
            "screen = right 1 0\n" % key).encode()
    result = cli("config", "-f", conf, "-m", "server", "-l", "4000", "-k", key, "-s", "right 1 0", "-w")
    assert (result.returncode, result.stdout, result.stderr) == (0, want, b""), result
    with open(conf, "rb") as f:
        assert f.read() == want
    assert stat.S_IMODE(os.stat(conf).st_mode) == 0o600
    for d in (os.path.dirname(conf), os.path.dirname(os.path.dirname(conf))):
        assert stat.S_IMODE(os.stat(d).st_mode) == 0o700
    assert os.listdir(os.path.dirname(conf)) == ["saakvm.conf"]  # no .tmp left behind
    assert cli("config", "-f", conf).stdout == want

    # -w keeps what it does not change.
    result = cli("config", "-f", conf, "-l", "4001", "-w")
    assert result.returncode == 0
    with open(conf, "rb") as f:
        assert f.read() == want.replace(b"4000", b"4001")

    bad = os.path.join(tmp, "bad.conf")
    with open(bad, "w") as f:
        f.write("mode = sideways\n")
    usage = b"usage: saakvm run|config"
    for args, err in [(("run", "-w"), usage), (("config", "-f", conf, "x"), usage),
                      (("config", "-x"), usage), (("bogus",), b"usage: saakvm run|config|"),
                      (("config", "-f", os.path.join(tmp, "missing")), b"No such file"),
                      (("config", "-f", conf, "-l", "0"), b"listen: port must be 1-65535"),
                      (("config", "-f", "/dev/null", "-m", "client"), b"client needs connect"),
                      (("config", "-f", bad), b"bad.conf:1:")]:
        result = cli(*args)
        assert result.returncode == 2 and not result.stdout and err in result.stderr, (args, result)
    result = cli("config", env={k: v for k, v in os.environ.items() if k != "HOME"})
    assert result.returncode == 2 and b"cannot find config path" in result.stderr, result

    # A relative path with one directory, as `-f conf/saakvm.conf` gives.
    result = subprocess.run([os.path.abspath("saakvm"), "config", "-f", os.path.join("c", "s.conf"),
                             "-m", "server", "-k", key, "-w"],
                            cwd=tmp, capture_output=True, check=False, timeout=5)
    assert result.returncode == 0 and os.path.exists(os.path.join(tmp, "c", "s.conf")), result

    # A config directory that cannot be written: an error, and the old file stays.
    os.chmod(os.path.dirname(conf), 0o500)
    try:
        result = cli("config", "-f", conf, "-l", "4002", "-w")
        if os.geteuid() != 0:  # root writes anyway
            assert result.returncode == 1 and b"cannot write" in result.stderr, result
            with open(conf, "rb") as f:
                assert f.read() == want.replace(b"4000", b"4001")
    finally:
        os.chmod(os.path.dirname(conf), 0o700)

# Started by a GUI that is no longer its parent: refuse to run on as an orphan.
result = cli("version", env=dict(os.environ, SAAKVM_PARENT="1"))
assert result.returncode == 1 and not result.stdout, result
result = cli("version")
assert result.returncode == 0 and result.stdout.startswith(b"saakvm ") and result.stdout.endswith(b"\n")

print("fragmented frames, EOF, reset, invalid frames, watchdog, idle peer, stall recovery and CLI tests passed")
