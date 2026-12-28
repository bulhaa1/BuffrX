"""One half of a share between two PCs that cannot talk to each other first: both derive the link from the same phrase.

  python tools/share-remote.py serve --helper path/buffrx-share --phrase something [--mb 50] [--minutes 10]
  python tools/share-remote.py fetch --helper path/buffrx-share --phrase something [--minutes 10]

The file is random bytes made from the phrase, so the receiver knows the right hash without being told. Whoever knows
the phrase can fetch those bytes while `serve` runs, and nothing else. .github/workflows/share-network.yml uses it to
send across the real internet, over the real relays.
"""
import argparse, hashlib, json, os, queue, subprocess, sys, tempfile, threading, time

p = argparse.ArgumentParser()
p.add_argument("half", choices=("serve", "fetch"))
p.add_argument("--helper", required=True)
p.add_argument("--phrase", required=True)
p.add_argument("--mb", type=int, default=50)
p.add_argument("--minutes", type=float, default=10)
p.add_argument("--relay-only", action="store_true")
p.add_argument("--stay", action="store_true", help="serve: go on after the first transfer, until the minutes are over")
a = p.parse_args()


def derive(what, size=32):
    return hashlib.sha256(f"buffrx share test {what} {a.phrase}".encode()).digest()[:size]


def public_key(secret):
    """The Ed25519 public key of a secret (RFC 8032), which is what a link names the sharer by."""
    q = 2**255 - 19
    d = -121665 * pow(121666, q - 2, q) % q

    def add(one, two):
        x1, y1, x2, y2 = *one, *two
        k = d * x1 * x2 * y1 * y2
        return (x1 * y2 + x2 * y1) * pow(1 + k, q - 2, q) % q, (y1 * y2 + x1 * x2) * pow(1 - k, q - 2, q) % q

    by = 4 * pow(5, q - 2, q) % q
    xx = (by * by - 1) * pow(d * by * by + 1, q - 2, q)
    bx = pow(xx, (q + 3) // 8, q)
    if (bx * bx - xx) % q:
        bx = bx * pow(2, (q - 1) // 4, q) % q
    if bx % 2:
        bx = q - bx
    scalar = int.from_bytes(hashlib.sha512(secret).digest()[:32], "little") & ((1 << 254) - 8) | (1 << 254)
    point, base = (0, 1), (bx, by)
    while scalar:
        if scalar & 1:
            point = add(point, base)
        base, scalar = add(base, base), scalar >> 1
    return (point[1] | (point[0] & 1) << 255).to_bytes(32, "little")


def content():
    """The same bytes on both sides, a megabyte at a time."""
    for i in range(a.mb):
        yield hashlib.shake_128(derive(f"block {i}")).digest(1 << 20)


START = time.time()
events = queue.Queue()
env = dict(os.environ, **({"BUFFRX_SHARE_RELAY_ONLY": "1"} if a.relay_only else {}))
helper = subprocess.Popen([a.helper], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True, encoding="utf-8", env=env)


def say(*words):
    print(f"{time.time() - START:7.1f}", *words, flush=True)


def tell(**command):
    helper.stdin.write(json.dumps(command) + "\n")
    helper.stdin.flush()


def read():
    for line in helper.stdout:
        event = json.loads(line)
        if event["ev"] == "log":
            say(event["msg"])
        else:
            events.put(event)


threading.Thread(target=read, daemon=True).start()
tell(op="init", secret=(derive("key") if a.half == "serve" else os.urandom(32)).hex(), rate_kbps=0, proxy="")
ready = events.get(timeout=60)
say("ready", ready["relay"], "online" if ready["online"] else "no relay")
end = START + a.minutes * 60
share, token = derive("share", 16).hex(), derive("token", 16).hex()
path = os.path.join(tempfile.mkdtemp(prefix="buffrx-remote-"), "clip.mp4")
good = False
if a.half == "serve":
    assert ready["endpoint"] == public_key(derive("key")).hex()
    with open(path, "wb") as f:
        for block in content():
            f.write(block)
    tell(op="serve", share=share, token=token, path=path, name="remote.mp4", size=a.mb << 20, expires=int(end) + 60, max_active=4, max_total=25)
    while time.time() < end:
        try:
            event = events.get(timeout=1)
        except queue.Empty:
            continue
        say({k: v for k, v in event.items() if k != "share"})
        good = good or event.get("state") == "done"
        if good and not a.stay:
            break
else:
    digest = hashlib.sha256()
    for block in content():
        digest.update(block)
    tag, tries, done, said = "", 0, 0, 0
    while time.time() < end and not good:
        tries += 1
        # No relay is named, so the sharer is found through the lookup alone; a real link carries both.
        tell(op="fetch", id=f"f{tries}", endpoint=public_key(derive("key")).hex(), relay="", share=share, token=token, dest=path,
             max_bytes=1 << 33, auto_bytes=1 << 33, resume_tag=tag)
        while time.time() < end:
            try:
                event = events.get(timeout=1)
            except queue.Empty:
                continue
            if event["ev"] == "meta":
                tag = event["tag"]
            elif event["ev"] == "progress":
                done = event["bytes"]
                if time.time() - said > 5:
                    said = time.time()
                    say(f"{done / 1048576:.1f} MB", event.get("via", ""))
            elif event["ev"] == "done":
                with open(path, "rb") as f:
                    good = hashlib.file_digest(f, "sha256").digest() == digest.digest()
                say("arrived", event["path"], "whole" if good else "DAMAGED", f"after {tries} tries")
                break
            elif event["ev"] == "failed":
                say("try", tries, event["reason"], f"at {done / 1048576:.1f} MB")
                time.sleep(5)
                break
helper.stdin.close()
helper.wait(20)
if os.path.exists(path):
    os.remove(path)
os.rmdir(os.path.dirname(path))
sys.exit(0 if good else 1)
