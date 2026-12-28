"""Sends one file between two link helpers and reports speed, route, retries and the hash.

  py -I tools/share-bench.py --mb 100                                   both helpers on this PC
  python3 share-bench.py --mb 100 --send "ssh pc helper" --recv helper  a helper elsewhere: any command that runs it
The sender's and the receiver's files are made and checked with small Python commands run beside each helper
(--send-py / --recv-py), so a remote side needs nothing but Python. It retries like the engine does, but it
never gives up while bytes arrive. No BuffrX data is touched.
"""
import argparse, hashlib, json, os, queue, secrets, shlex, subprocess, sys, tempfile, threading, time

p = argparse.ArgumentParser()
p.add_argument("--mb", type=int, default=100)
p.add_argument("--send", default="")
p.add_argument("--recv", default="")
p.add_argument("--helper", default=os.path.join(os.path.dirname(__file__), "..", "runtime", "bin", "64bit", "buffrx-share.exe"))
p.add_argument("--send-py", default="")
p.add_argument("--recv-py", default="")
p.add_argument("--send-file", default=os.path.join(tempfile.gettempdir(), "bx-bench-src.bin"))
p.add_argument("--recv-file", default=os.path.join(tempfile.gettempdir(), "bx-bench-dst.bin"))
p.add_argument("--tries", type=int, default=30)
p.add_argument("--limit", type=float, default=600)
p.add_argument("--rate-kbps", type=int, default=0)
p.add_argument("--cut", type=int, default=0, help="break the download every this many MB")
p.add_argument("--quiet", action="store_true")
a = p.parse_args()
START = time.time()


def say(*words):
    print(f"{time.time() - START:7.2f}", *words, flush=True)


def argv(text):
    return shlex.split(text) if text else [a.helper]


class Helper:
    def __init__(self, name, command):
        self.name, self.q = name, queue.Queue()
        self.p = subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, encoding="utf-8")
        threading.Thread(target=self.read, daemon=True).start()
        self.tell(op="init", secret=secrets.token_hex(32), rate_kbps=a.rate_kbps, proxy="")

    def read(self):
        for line in self.p.stdout:
            try:
                self.q.put(json.loads(line))
            except ValueError:
                say(self.name, "says", line.strip()[:400])

    def tell(self, **command):
        self.p.stdin.write(json.dumps(command) + "\n")
        self.p.stdin.flush()

    def end(self):
        try:
            self.p.stdin.close()
            self.p.wait(10)
        except Exception:
            self.p.kill()


def py(prefix, code):
    command = shlex.split(prefix) if prefix else [sys.executable, "-I"]
    if prefix:
        code = shlex.quote(code)
    out = subprocess.run(command + ["-c", code], capture_output=True, text=True)
    if out.returncode:
        raise SystemExit(f"side command failed: {out.stderr[-400:]}")
    return out.stdout.strip()


HASH = "import hashlib;h=hashlib.sha256();f=open(%r,'rb')\nwhile True:\n b=f.read(1<<20)\n if not b: break\n h.update(b)\nprint(h.hexdigest())"
py(a.send_py, f"import os;f=open({a.send_file!r},'wb');[f.write(os.urandom(1<<20)) for _ in range({a.mb})];f.close()")
want = py(a.send_py, HASH % a.send_file)
py(a.recv_py, f"import os;os.path.exists({a.recv_file!r}) and os.remove({a.recv_file!r})")
size = a.mb << 20
share, token = secrets.token_hex(16), secrets.token_hex(16)
sender, receiver = Helper("send", argv(a.send)), Helper("recv", argv(a.recv))
ok = False
try:
    ready = sender.q.get(timeout=60)
    receiver.q.get(timeout=60)
    say("ready", ready.get("relay"))
    sender.tell(op="serve", share=share, token=token, path=a.send_file, name="bench.mp4", size=size, expires=int(time.time()) + 3600, max_active=4, max_total=1000)
    tag, tries, done, begun, last, seen, began_at = "", 0, 0, time.time(), 0.0, 0, 0
    while tries < a.tries and time.time() - begun < a.limit and not ok:
        tries += 1
        receiver.tell(op="fetch", id=f"f{tries}", endpoint=ready["endpoint"], relay=ready.get("relay", ""), share=share, token=token,
                      dest=a.recv_file, max_bytes=1 << 33, auto_bytes=1 << 33, resume_tag=tag)
        while True:
            for q in (sender.q,):
                while not q.empty():
                    e = q.get()
                    if e["ev"] != "viewer" or not a.quiet:
                        say("  send:", {k: v for k, v in e.items() if k != "share"})
            try:
                e = receiver.q.get(timeout=0.5)
            except queue.Empty:
                if time.time() - begun > a.limit:
                    break
                continue
            if e["ev"] == "progress":
                done = e["bytes"]
                if a.cut and done - began_at >= a.cut << 20:
                    began_at = size
                    receiver.tell(op="cancel", id=f"f{tries}")
                if time.time() - last >= 2 and not a.quiet:
                    say(f"  {done / 1048576:.1f} MB, {(done - seen) * 8 / 1e6 / max(time.time() - last, 0.001):.0f} Mbit/s" if last else f"  {done / 1048576:.1f} MB")
                    last, seen = time.time(), done
            elif e["ev"] == "meta":
                tag, began_at = e["tag"], e["offset"]
                say(f"try {tries}: from {e['offset'] / 1048576:.1f} MB via {e.get('via')}")
            elif e["ev"] == "done":
                ok = True
                took = time.time() - begun
                say(f"DONE {a.mb} MB in {took:.1f} s = {size * 8 / 1e6 / took:.0f} Mbit/s, {tries} tries, {e['path']}")
                break
            elif e["ev"] == "failed":
                say(f"try {tries} failed at {done / 1048576:.1f} MB:", {k: v for k, v in e.items() if k not in ("ev", "id")})
                time.sleep(0.2 if a.cut else 1)
                break
            else:
                say("  recv:", e)
    if ok and py(a.recv_py, HASH % a.recv_file) != want:
        ok = False
        say("HASH DIFFERS")
    time.sleep(1)
    while not sender.q.empty():
        say("  send:", {k: v for k, v in sender.q.get().items() if k != "share"})
finally:
    sender.end()
    receiver.end()
    for prefix, path in ((a.send_py, a.send_file), (a.recv_py, a.recv_file)):
        py(prefix, f"import os;os.path.exists({path!r}) and os.remove({path!r})")
print("PASS" if ok else "FAIL", flush=True)
sys.exit(0 if ok else 1)
