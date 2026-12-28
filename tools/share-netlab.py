"""Share links on made-up networks: two homes behind their own routers, relays between them, and everything that goes
wrong on a real line. Linux only, no root and no internet: it all lives in network namespaces that end with it.

  cargo build --release --features lab          in src-share: a helper that may use the lab's own relays
  cargo install iroh-relay --features server    the relay, the version src-share/Cargo.lock names
  python3 tools/share-netlab.py --helper target/release/buffrx-share --relay iroh-relay [--only name,name]

Every case sends a file from A to B through the real helper, retries the way the engine does, checks the hash, and
compares the route and the time with what is expected. It ends with "N of N passed" and exit code 0 or 1.
"""
import argparse, hashlib, json, os, queue, secrets, signal, subprocess, sys, tempfile, threading, time

p = argparse.ArgumentParser()
p.add_argument("--helper", required=True)
p.add_argument("--receiver", default="", help="another build of the helper for the receiving side")
p.add_argument("--relay", required=True)
p.add_argument("--only", default="")
p.add_argument("--repeat", type=int, default=1)
p.add_argument("--talk", action="store_true", help="print every event")
a = p.parse_args()
if os.environ.get("BUFFRX_NETLAB") != "1":
    os.environ["BUFFRX_NETLAB"] = "1"
    os.execvp("unshare", ["unshare", "-nmpf" if os.geteuid() == 0 else "-Urnmpf", "--mount-proc", "--kill-child", sys.executable, os.path.abspath(__file__), *sys.argv[1:]])

HELPER, RECEIVER, RELAY = (os.path.abspath(x) for x in (a.helper, a.receiver or a.helper, a.relay))
WORK = tempfile.mkdtemp(prefix="buffrx-netlab-")
START = time.time()


def say(*words):
    print(f"{time.time() - START:8.2f}", *words, flush=True)


def sh(command, check=True):
    done = subprocess.run(command, shell=True, capture_output=True, text=True)
    if check and done.returncode:
        raise SystemExit(f"{command}\n{done.stderr}")
    return done.stdout


sh("mount -t tmpfs tmpfs /run && mkdir -p /run/netns && ip link set lo up")
sh(f"cd {WORK} && openssl req -x509 -newkey rsa:2048 -nodes -days 2 -subj /CN=lab -keyout ca.key -out ca.crt && openssl x509 -in ca.crt -outform DER -out ca.der && "
   "openssl req -newkey rsa:2048 -nodes -subj /CN=relay -keyout default.key -out r.csr && printf 'subjectAltName=IP:45.10.0.2,IP:45.20.0.2' > san && "
   "openssl x509 -req -in r.csr -CA ca.crt -CAkey ca.key -CAcreateserial -days 2 -extfile san -out default.crt")


class World:
    """inet joins everything. ra and rb are the routers of A and B, rc is another network a PC can move to."""

    def __init__(self, nat_a="easy", nat_b="easy", line="delay 20ms", up="50mbit", relay_rate=0, cgnat="", v6=False, mtu=1500, ports=""):
        self.relays = {}
        self.processes = []
        for name in ("inet", "r1", "r2", "ra", "rb", "rc", "a", "b", "cg"):
            sh(f"ip netns del {name}", check=False)
            sh(f"ip netns add {name}")
            sh(f"ip -n {name} link set lo up")
            sh(f"ip netns exec {name} sysctl -qw net.ipv4.ip_forward=1 net.ipv6.conf.all.forwarding={int(name not in 'ab')}")
        self.wire("inet", "r1", "45.10.0")
        self.wire("inet", "r2", "45.20.0")
        self.wire("inet", "ra", "81.1.1")
        self.wire("inet", "rc", "83.3.3")
        if cgnat:  # the provider's own NAT in front of B's router
            self.wire("inet", "cg", "82.2.2")
            self.wire("cg", "rb", "100.64.0")
            self.nat("cg", "inet", cgnat)
        else:
            self.wire("inet", "rb", "82.2.2")
        self.wire("ra", "a", "192.168.1", v6 and "2a01:a")
        self.wire("rb", "b", "192.168.1", v6 and "2a01:b", host=20)  # the same home addresses on both sides, as in real life
        self.wire("rc", "b", "10.0.5", host=20, up=False)
        if v6:
            for router, net in (("ra", "2a01:a"), ("rb", "2a01:b")):
                far = {"ra": "2a01:f1", "rb": "2a01:f2"}[router]
                sh(f"ip -n inet addr add {far}::1/64 dev to_{router} nodad; ip -n {router} addr add {far}::2/64 dev to_inet nodad")
                sh(f"ip -n {router} -6 route add default via {far}::1; ip -n inet -6 route add {net}::/64 via {far}::2")
        up_a = "cg" if cgnat else "inet"
        self.nat("ra", "inet", nat_a)
        self.nat("rb", up_a, nat_b)
        self.nat("rc", "inet", "easy")
        for router in ("ra", "rb"):
            wan = "inet" if router == "ra" else up_a
            sh(f"ip netns exec {router} tc qdisc replace dev to_{wan} root netem {line} rate {up} limit 400")
            if mtu != 1500:
                # A tunnel that drops what is too long and tells nobody. TCP is told in time, as every such router does; UDP is not.
                sh(f"ip netns exec {router} nft add table inet mtu")
                sh(f"ip netns exec {router} nft 'add chain inet mtu forward {{ type filter hook forward priority -10 ; }}'")
                sh(f"ip netns exec {router} nft add rule inet mtu forward tcp flags syn tcp option maxseg size set {mtu - 40}")
                sh(f"ip netns exec {router} nft add rule inet mtu forward meta length gt {mtu} drop")
        if ports:
            self.spawn("ra", [sys.executable, "-c", {"upnp": UPNP, "nat-pmp": NAT_PMP}[ports], "81.1.1.2"])
        for name, address in (("r1", "45.10.0.2"), ("r2", "45.20.0.2")):
            limits = f"\n[limits.client.rx]\nbytes_per_second = {relay_rate}\nmax_burst_bytes = {relay_rate}\n" if relay_rate else ""
            with open(f"{WORK}/{name}.toml", "w") as f:
                f.write(f'http_bind_addr = "{address}:80"\nenable_metrics = false\nenable_quic_addr_discovery = true\n[tls]\ncert_mode = "Manual"\ncert_dir = "{WORK}"\n{limits}')
            self.start_relay(name)
        time.sleep(0.5)

    def wire(self, left, right, net, v6="", host=2, up=True):
        """A cable between two places; each end is named after where it leads: to_ra, to_inet."""
        sh(f"ip link add x type veth peer name y")
        sh(f"ip link set x netns {left} name to_{right}; ip link set y netns {right} name to_{left}")
        sh(f"ip -n {left} addr add {net}.1/24 dev to_{right}; ip -n {right} addr add {net}.{host}/24 dev to_{left}")
        # One packet at a time, as on a real cable: a bundle of forty would be dropped or counted as one.
        sh(f"ip -n {left} link set to_{right} gso_max_segs 1; ip -n {right} link set to_{left} gso_max_segs 1")
        sh(f"ip -n {left} link set to_{right} up")
        if v6:
            sh(f"ip -n {left} addr add {v6}::1/64 dev to_{right} nodad; ip -n {right} addr add {v6}::{host}/64 dev to_{left} nodad")
        if up:
            sh(f"ip -n {right} link set to_{left} up; ip -n {right} route add default via {net}.1")
            if v6:
                sh(f"ip -n {right} -6 route add default via {v6}::1")

    def nat(self, router, wan, kind):
        """easy: one outside port for each inside port. hard: another for every destination, so the port a relay sees is
        no use to a friend. noudp: a school or an office that lets only the web through."""
        n = f"ip netns exec {router} nft"
        sh(f"{n} flush ruleset; {n} add table ip nat; {n} add table inet fw")
        sh(f"{n} 'add chain ip nat pre {{ type nat hook prerouting priority -100 ; }}'")
        sh(f"{n} 'add chain ip nat post {{ type nat hook postrouting priority 100 ; }}'")
        sh(f"{n} add rule ip nat post oifname to_{wan} masquerade {'fully-random' if kind == 'hard' else ''}")
        sh(f"{n} 'add chain inet fw forward {{ type filter hook forward priority 0 ; }}'")
        # Dropped before it is remembered, as home routers do: an answered stray packet would take the port the friend needs.
        sh(f"{n} 'add chain inet fw input {{ type filter hook input priority 0 ; }}'")
        sh(f"{n} add rule inet fw input ct state established,related accept; {n} add rule inet fw input meta l4proto ipv6-icmp accept; {n} add rule inet fw input iifname to_{wan} drop")
        if kind == "noudp":
            sh(f"{n} add rule inet fw forward meta l4proto udp drop")
        sh(f"{n} add rule inet fw forward ct state established,related accept; {n} add rule inet fw forward ct status dnat accept")
        sh(f"{n} add rule inet fw forward iifname to_{wan} drop")

    def spawn(self, name, command, **more):
        process = subprocess.Popen(["ip", "netns", "exec", name, *command], **more)
        self.processes.append(process)
        return process

    def start_relay(self, name):
        with open(f"{WORK}/{name}.log", "ab") as log:
            self.relays[name] = self.spawn(name, [RELAY, "--config-path", f"{WORK}/{name}.toml"], stdout=log, stderr=log)

    def stop_relay(self, name):
        self.relays[name].kill()
        self.relays[name].wait()

    def line(self, router, state):
        """Pulls a home's cable out, or puts it back."""
        for wan in ("inet", "cg"):
            sh(f"ip -n {router} link set to_{wan} {state}", check=False)
        if state == "up":
            for net in ("81.1.1", "82.2.2", "100.64.0"):
                sh(f"ip -n {router} route add default via {net}.1", check=False)

    def move_b(self):
        """B leaves its Wi-Fi for another network: a new address, a new router, nothing in common with the old one."""
        sh("ip -n b link set to_rb down; ip -n b link set to_rc up; ip -n b route add default via 10.0.5.1")

    def end(self):
        for process in self.processes:
            process.kill()
            process.wait()


# Routers that open a port when asked: UPnP, as most home routers do, and NAT-PMP (RFC 6886).
UPNP = r"""
import http.server, re, socket, struct, subprocess, sys, threading
SERVICE = "urn:schemas-upnp-org:service:WANIPConnection:1"
DEVICE = f'''<?xml version="1.0"?><root xmlns="urn:schemas-upnp-org:device-1-0"><device><deviceType>urn:schemas-upnp-org:device:InternetGatewayDevice:1</deviceType>
<deviceList><device><deviceType>urn:schemas-upnp-org:device:WANDevice:1</deviceType><deviceList><device><deviceType>urn:schemas-upnp-org:device:WANConnectionDevice:1</deviceType>
<serviceList><service><serviceType>{SERVICE}</serviceType><serviceId>urn:upnp-org:serviceId:WANIPConn1</serviceId><controlURL>/ctl</controlURL><eventSubURL>/evt</eventSubURL><SCPDURL>/scpd.xml</SCPDURL></service></serviceList>
</device></deviceList></device></deviceList></device></root>'''
def action(name, *arguments):
    return f"<action><name>{name}</name><argumentList>" + "".join(f"<argument><name>{x}</name><direction>in</direction></argument>" for x in arguments) + "</argumentList></action>"
SCPD = '''<?xml version="1.0"?><scpd xmlns="urn:schemas-upnp-org:service-1-0"><actionList>''' + action("GetExternalIPAddress") + action("DeletePortMapping", "NewRemoteHost", "NewExternalPort", "NewProtocol") + action(
    "AddPortMapping", "NewRemoteHost", "NewExternalPort", "NewProtocol", "NewInternalPort", "NewInternalClient", "NewEnabled", "NewPortMappingDescription", "NewLeaseDuration") + "</actionList></scpd>"
class Web(http.server.BaseHTTPRequestHandler):
    def log_message(self, *a): pass
    def answer(self, text):
        self.send_response(200); self.send_header("Content-Type", "text/xml"); self.send_header("Content-Length", str(len(text))); self.end_headers(); self.wfile.write(text.encode())
    def do_GET(self): self.answer(SCPD if "scpd" in self.path else DEVICE)
    def do_POST(self):
        body = self.rfile.read(int(self.headers["Content-Length"])).decode(); what = self.headers["SOAPAction"].strip('"').split("#")[1]
        value = lambda key: re.search(f"<{key}>(.*?)</{key}>", body).group(1)
        inner = f"<NewExternalIPAddress>{sys.argv[1]}</NewExternalIPAddress>" if what == "GetExternalIPAddress" else ""
        if what == "AddPortMapping":
            subprocess.run(f"nft add rule ip nat pre iifname to_inet udp dport {value('NewExternalPort')} dnat to {value('NewInternalClient')}:{value('NewInternalPort')}", shell=True)
        self.answer(f'<?xml version="1.0"?><s:Envelope xmlns:s="http://schemas.xmlsoap.org/soap/envelope/"><s:Body><u:{what}Response xmlns:u="{SERVICE}">{inner}</u:{what}Response></s:Body></s:Envelope>')
threading.Thread(target=http.server.ThreadingHTTPServer(("192.168.1.1", 5000), Web).serve_forever, daemon=True).start()
s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM); s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1); s.bind(("", 1900))
s.setsockopt(socket.IPPROTO_IP, socket.IP_ADD_MEMBERSHIP, socket.inet_aton("239.255.255.250") + socket.inet_aton("192.168.1.1"))
while True:
    data, who = s.recvfrom(2000)
    if data.startswith(b"M-SEARCH"):
        s.sendto(b"HTTP/1.1 200 OK\r\nCACHE-CONTROL: max-age=120\r\nST: urn:schemas-upnp-org:device:InternetGatewayDevice:1\r\nUSN: uuid:1\r\nEXT:\r\nLOCATION: http://192.168.1.1:5000/device.xml\r\n\r\n", who)
"""
NAT_PMP = r"""
import socket, struct, subprocess, sys, time
s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM); s.bind(("192.168.1.1", 5351)); born = time.time()
while True:
    data, who = s.recvfrom(100)
    if len(data) < 2 or data[0] != 0: continue
    if data[1] == 0:
        s.sendto(struct.pack("!BBHI4s", 0, 128, 0, int(time.time() - born), socket.inet_aton(sys.argv[1])), who)
    elif len(data) >= 12:
        inside, outside, life = struct.unpack("!HHI", data[4:12]); outside = outside or inside
        if life: subprocess.run(f"nft add rule ip nat pre iifname to_inet udp dport {outside} dnat to {who[0]}:{inside}", shell=True)
        s.sendto(struct.pack("!BBHIHHI", 0, data[1] + 128, 0, int(time.time() - born), inside, outside, life), who)
"""


class Helper:
    def __init__(self, world, place, program, rate_kbps=0, hides=False):
        self.events, self.place = queue.Queue(), place
        env = dict(os.environ, BUFFRX_LAB_RELAYS="https://45.10.0.2,https://45.20.0.2", BUFFRX_LAB_CA=f"{WORK}/ca.der", BUFFRX_SHARE_RELAY_ONLY=str(int(hides)))
        self.process = world.spawn(place, [program], stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=open(f"/tmp/netlab-{place}.log", "w") if os.environ.get("RUST_LOG") else subprocess.DEVNULL, env=env, text=True)
        threading.Thread(target=self.read, daemon=True).start()
        self.secret, self.rate = secrets.token_hex(32), rate_kbps
        self.tell(op="init", secret=self.secret, rate_kbps=rate_kbps, proxy="")
        self.ready = self.events.get(timeout=60)

    def read(self):
        for line in self.process.stdout:
            event = json.loads(line)
            if a.talk or event["ev"] == "log":
                say("   ", self.place, {k: v for k, v in event.items() if k not in ("share", "poster", "sha256")})
            if event["ev"] != "log":
                self.events.put(event)

    def tell(self, **command):
        self.process.stdin.write(json.dumps(command) + "\n")
        self.process.stdin.flush()

    def freeze(self, seconds):
        """The PC sleeps. The engine tells the helper when it is awake again."""
        pid = int(sh(f"pgrep -P {self.process.pid}", check=False).split()[0]) if sh(f"pgrep -P {self.process.pid}", check=False).strip() else self.process.pid
        os.kill(pid, signal.SIGSTOP)
        time.sleep(seconds)
        os.kill(pid, signal.SIGCONT)
        self.tell(op="network")


def sha(path):
    digest = hashlib.sha256()
    with open(path, "rb") as f:
        while block := f.read(1 << 20):
            digest.update(block)
    return digest.hexdigest()


BACKOFF = (1, 3, 8, 15, 30)


def run(name, mb=20, want="direct", within=60, at=None, act=None, first=None, limit=240, one_try=False, hides="", most=0.25, **network):
    """at: the share of the file (0 to 1) after which `act(world, a, b)` breaks something, on its own thread."""
    say(f"{name}")
    world = World(**network)
    source, target = f"{WORK}/source.bin", f"{WORK}/target.bin"
    with open(source, "wb") as f:
        for _ in range(mb):
            f.write(os.urandom(1 << 20))
    if os.path.exists(target):
        os.remove(target)
    size, share, token = mb << 20, secrets.token_hex(16), secrets.token_hex(16)
    try:
        sender, receiver = Helper(world, "a", HELPER, hides=hides == "a"), Helper(world, "b", RECEIVER, hides=hides == "b")
        sender.tell(op="serve", share=share, token=token, path=source, name="lab.mp4", size=size, expires=int(time.time()) + 3600, max_active=4, max_total=25)
        time.sleep(0.5)
        if first:
            first(world, sender, receiver)
        begun, tag, attempts, dry, kept, done, via, route, reason, broke = time.time(), "", 0, 0, 0, 0, "", "", "", None
        ways, jump = {}, 0
        while time.time() - begun < limit:
            attempts += 1
            receiver.tell(op="fetch", id=f"f{attempts}", endpoint=sender.ready["endpoint"], relay=sender.ready["relay"], share=share, token=token,
                          dest=target, max_bytes=1 << 33, auto_bytes=1 << 33, resume_tag=tag)
            quiet = time.time()
            reason = ""
            while not reason:
                try:
                    event = receiver.events.get(timeout=0.5)
                except queue.Empty:
                    event = {"ev": "none"}
                if event["ev"] == "meta":
                    tag, quiet = event["tag"], time.time()
                elif event["ev"] == "progress":
                    if event["bytes"] > done or event.get("checking"):
                        quiet = time.time()
                    if not event.get("checking"):
                        ways[event["via"]] = ways.get(event["via"], 0) + max(0, event["bytes"] - done)
                        jump = max(jump, event["bytes"] - done)
                        done = max(done, event["bytes"])
                    if act and broke is None and done >= at * size:
                        broke = threading.Thread(target=act, args=(world, sender, receiver), daemon=True)
                        broke.start()
                        say(f"    broken at {done / size:.0%}")
                elif event["ev"] == "done":
                    reason, route = "done", event["path"]
                elif event["ev"] == "failed" and event["id"] == f"f{attempts}":
                    reason = event["reason"]
                if time.time() - quiet > 45:  # the engine's own watchdog
                    receiver.tell(op="cancel", id=f"f{attempts}")
                    reason = "unresponsive"
                if time.time() - begun > limit:
                    reason = reason or "time"
            if reason == "done":
                break
            dry = 1 if done > kept else dry + 1
            kept = done
            say(f"    try {attempts} ended: {reason} at {done / 1048576:.1f} MB")
            time.sleep(BACKOFF[min(dry, 5) - 1])
        took = time.time() - begun
        whole = reason == "done" and sha(source) == sha(target)
        # What has a hole before it is lost when the line drops, and the bar stands still meanwhile.
        steady = jump <= size * most
        good = whole and steady and (attempts == 1 or not one_try) and took <= within and (want == "any" or route == want)
        say(f"  {'ok  ' if good else 'FAIL'} {name}: {'whole' if whole else reason}, {route or '-'} (wanted {want}), {took:.1f} s of {within}, "
            f"{size * 8 / 1e6 / took:.1f} Mbit/s, {attempts} tries, largest jump {jump / size:.0%}, " + ", ".join(f"{v / 1048576:.1f} MB {k}" for k, v in ways.items()))
        return good
    finally:
        world.end()


def cut(router, seconds):
    def act(world, *_):
        world.line(router, "down")
        time.sleep(seconds)
        world.line(router, "up")
    return act


def hush(router, seconds):
    """Nothing direct gets through for a while; the web still does."""
    def act(*_):
        n = f"ip netns exec {router} nft"
        sh(f"{n} add table inet hush; {n} 'add chain inet hush forward {{ type filter hook forward priority -5 ; }}'; {n} add rule inet hush forward meta l4proto udp drop")
        time.sleep(seconds)
        sh(f"{n} delete table inet hush")
    return act


CASES = {
    # Who can reach whom
    "two homes": dict(within=20),
    "strict router at B": dict(nat_b="hard", relay_rate=60_000, within=30),  # as slow as the free relays: the two agree over it
    "strict router at A": dict(nat_a="hard", relay_rate=60_000, within=30),
    "strict routers at both": dict(nat_a="hard", nat_b="hard", want="relay", within=30),
    "provider NAT at B": dict(cgnat="easy", within=20),
    "strict provider NAT at B": dict(cgnat="hard", within=30),
    "strict router at B, A hides its address": dict(nat_b="hard", hides="a", want="relay", within=30),
    "strict router at B, B hides its address": dict(nat_b="hard", hides="b", want="relay", within=30),
    "strict at both, A's router has UPnP": dict(nat_a="hard", nat_b="hard", ports="upnp", within=20),
    "strict at both, A's router has NAT-PMP": dict(nat_a="hard", nat_b="hard", ports="nat-pmp", within=20),
    "strict at both, both have IPv6": dict(nat_a="hard", nat_b="hard", v6=True, within=20),
    "only the web at B": dict(nat_b="noudp", want="relay", within=40),
    "only the web at both": dict(nat_a="noudp", nat_b="noudp", want="relay", within=40),
    "free relay speed": dict(nat_a="noudp", nat_b="noudp", want="relay", mb=8, relay_rate=60_000, within=180, one_try=True),
    # Bad lines
    # A hole here takes half a second to mend, and the line carries 3 MB meanwhile: twice that is still one mended hole.
    "far away": dict(line="delay 120ms 10ms", within=20, most=0.35),
    "bad Wi-Fi": dict(line="delay 30ms 15ms loss 3%", within=15),
    "slow upload": dict(up="8mbit", mb=10, within=30),
    "VPN with small packets": dict(mtu=1300, within=30),
    # Things that happen during a share
    "B offline for 10 s": dict(up="20mbit", at=0.3, act=cut("rb", 10), within=60),
    "A offline for 45 s": dict(up="20mbit", at=0.3, act=cut("ra", 45), within=110),
    "B offline for 90 s": dict(up="20mbit", at=0.3, act=cut("rb", 90), within=170),
    # What was under way on the old network is sent again only once that road is given up, seconds later.
    "B changes network": dict(up="20mbit", relay_rate=60_000, most=0.5, at=0.3, act=lambda w, *_: w.move_b(), within=60),
    # Lost for a moment, the direct way has to be found again: the relay alone needs four minutes for the rest.
    "no direct way for 15 s": dict(up="20mbit", relay_rate=60_000, most=0.5, at=0.3, act=hush("rb", 15), within=60),
    "strict router at B, B offline for 10 s": dict(nat_b="hard", up="20mbit", at=0.3, act=cut("rb", 10), within=75, want="any"),
    "strict router at A, B changes network": dict(nat_a="hard", up="20mbit", at=0.3, act=lambda w, *_: w.move_b(), within=45),
    "strict router at A, A sleeps for 60 s": dict(nat_a="hard", up="20mbit", at=0.3, act=lambda w, s, r: s.freeze(60), within=150),
    "strict router at B, bad Wi-Fi": dict(nat_b="hard", line="delay 30ms 15ms loss 3%", within=25),
    "the relay dies, direct": dict(up="20mbit", at=0.3, act=lambda w, *_: w.stop_relay("r1"), within=30, want="any"),
    "the relay dies, no direct way": dict(nat_a="noudp", nat_b="noudp", up="20mbit", at=0.3, want="relay",
                                          act=lambda w, *_: (w.stop_relay("r1"), time.sleep(20), w.start_relay("r1")), within=90),
    "A sleeps for 60 s": dict(up="20mbit", at=0.3, act=lambda w, s, r: s.freeze(60), within=130),
    "B sleeps for 60 s": dict(up="20mbit", at=0.3, act=lambda w, s, r: r.freeze(60), within=130),
}

chosen = [name for name in CASES if not a.only or any(part.strip().lower() in name.lower() for part in a.only.split(","))]
results = {}
for name in chosen * a.repeat:
    try:
        results[name] = run(name, **CASES[name]) and results.get(name, True)
    except Exception as error:  # one broken case must not hide the others
        say(f"  FAIL {name}: {type(error).__name__} {error}")
        results[name] = False
sh(f"rm -rf {WORK}", check=False)
print(f"{sum(results.values())} of {len(results)} passed" + "".join(f"\n  failed: {name}" for name, good in results.items() if not good))
sys.exit(0 if all(results.values()) else 1)
