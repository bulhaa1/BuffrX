//! A direct way between a PC behind a strict router and one behind an ordinary router, with no server's help.
//!
//! A strict router gives every destination another outside port, so the port the relay saw is no use to the friend, and iroh
//! falls back to the free relay (about 0.05 MB/s). Here the strict side opens `DOORS` sockets towards the friend, and the
//! friend knocks on ports of the strict side's address until one of them answers. Both sides then carry the bytes between
//! that pair of sockets and iroh's own on this PC, so iroh does all the encryption and all the checking of who is who.
//!
//! Everything is agreed over the connection the two already have (through the relay), after the link's token was checked.
//! Whatever fails here fails quietly: the share goes on over the relay.

use std::{
    net::{IpAddr, Ipv4Addr, SocketAddr},
    sync::{
        atomic::{AtomicBool, AtomicUsize, Ordering},
        Arc,
    },
    time::{Duration, Instant},
};

use iroh::{
    endpoint::{Connection, PortmapperConfig, RecvStream, SendStream},
    Endpoint, EndpointAddr, EndpointId, RelayMode, SecretKey, Watcher as _,
};
use serde_json::{json, Value};
use tokio::{net::UdpSocket, sync::Notify, task::JoinSet, time::timeout};

/// Sockets the strict side opens. Knocking on 1,536 of its 64,512 ports then misses all of them once in 450 tries.
const DOORS: usize = 256;
/// Many routers number their outside ports in a row: a step of half a row finds that row at once.
const STEP: usize = DOORS / 2;
const KNOCKS: usize = 1536;
/// 500 a second: a cheap router remembers each one for a while and must not run out of room.
const KNOCKS_AT_ONCE: usize = 10;
const KNOCK_PAUSE: Duration = Duration::from_millis(20);
/// The whole attempt, from the first question to the open way.
const PATIENCE: Duration = Duration::from_secs(14);
/// A way nothing has used for this long is closed. iroh itself says something every few seconds.
const QUIET: Duration = Duration::from_secs(60);
/// Sharer-side carrier tasks allowed at once, matching the server's connection cap so a peer cannot leak sockets.
const MAX_CARRIERS: usize = 16;
const NONCE: usize = 16;
const KNOCK: u8 = 0;
const ANSWER: u8 = 1;

/// What this PC needs to open a way: its endpoint, and how to make another one on the same network.
pub struct Net {
    pub endpoint: Endpoint,
    pub secret: SecretKey,
    pub builder: Box<dyn Fn() -> iroh::endpoint::Builder + Send + Sync>,
    /// "Hide my address" is on: no direct way is ever looked for.
    pub hidden: bool,
    pub busy: AtomicBool,
    pub carriers: AtomicUsize,
}

struct CarrierSlot(Arc<Net>);

impl CarrierSlot {
    fn take(net: &Arc<Net>) -> Option<Self> {
        let mut current = net.carriers.load(Ordering::SeqCst);
        loop {
            if current >= MAX_CARRIERS {
                return None;
            }
            match net.carriers.compare_exchange(current, current + 1, Ordering::SeqCst, Ordering::SeqCst) {
                Ok(_) => return Some(CarrierSlot(net.clone())),
                Err(seen) => current = seen,
            }
        }
    }
}

impl Drop for CarrierSlot {
    fn drop(&mut self) {
        self.0.carriers.fetch_sub(1, Ordering::SeqCst);
    }
}

struct Busy<'a>(&'a AtomicBool);

impl<'a> Busy<'a> {
    fn take(flag: &'a AtomicBool) -> Option<Self> {
        (!flag.swap(true, Ordering::SeqCst)).then_some(Busy(flag))
    }
}

impl Drop for Busy<'_> {
    fn drop(&mut self) {
        self.0.store(false, Ordering::SeqCst);
    }
}

#[derive(Clone, Copy, Debug, PartialEq)]
enum Role {
    Strict,
    Open,
}

/// One strict router and one ordinary one is the only pair this helps: two ordinary ones meet by themselves, and two
/// strict ones would have to guess both ports at once. A side that does not know yet (one relay of the two did not answer)
/// is taken for the kind that explains why the two have not met.
fn role(mine: Option<bool>, theirs: Option<bool>) -> Option<Role> {
    match (mine, theirs) {
        (Some(true), Some(false) | None) | (None, Some(false)) => Some(Role::Strict),
        (Some(false), Some(true) | None) | (None, Some(true)) => Some(Role::Open),
        _ => None,
    }
}

/// Only an address on the open internet is ever knocked on: the other side names it, and must not point us at our own home.
fn on_the_internet(ip: Ipv4Addr) -> bool {
    let [a, b, ..] = ip.octets();
    !(ip.is_private() || ip.is_loopback() || ip.is_link_local() || ip.is_unspecified() || ip.is_documentation() || a == 0 || a >= 224 || (a == 100 && (64..128).contains(&b)))
}

/// The ports to knock on, each once: first a comb over the whole range, then ports picked at random.
fn ports(seed: u64) -> Vec<u16> {
    const FIRST: usize = 1024;
    const COUNT: usize = 65536 - FIRST;
    let mut state = seed | 1;
    let mut random = move |below: usize| {
        state ^= state << 13;
        state ^= state >> 7;
        state ^= state << 17;
        (state % below as u64) as usize
    };
    let mut seen = vec![false; COUNT];
    let start = random(STEP);
    let mut order: Vec<usize> = (start..COUNT).step_by(STEP).collect();
    for i in (1..order.len()).rev() {
        order.swap(i, random(i + 1));
    }
    for &port in &order {
        seen[port] = true;
    }
    while order.len() < KNOCKS {
        let port = random(COUNT);
        if !std::mem::replace(&mut seen[port], true) {
            order.push(port);
        }
    }
    order.into_iter().map(|port| (port + FIRST) as u16).collect()
}

async fn say(send: &mut SendStream, value: Value) -> Option<()> {
    let text = serde_json::to_vec(&value).ok()?;
    send.write_all(&(text.len() as u16).to_be_bytes()).await.ok()?;
    send.write_all(&text).await.ok()
}

async fn hear(recv: &mut RecvStream) -> Option<Value> {
    let mut length = [0u8; 2];
    recv.read_exact(&mut length).await.ok()?;
    let length = u16::from_be_bytes(length) as usize;
    if length > 1024 {
        return None;
    }
    let mut text = vec![0u8; length];
    recv.read_exact(&mut text).await.ok()?;
    serde_json::from_slice(&text).ok()
}

/// This PC's outside address and whether its router is strict. The second needs answers from two relays, so it waits a moment.
async fn network(endpoint: &Endpoint) -> (Option<Ipv4Addr>, Option<bool>) {
    let mut watcher = endpoint.net_report();
    let mut report = watcher.get();
    let _ = timeout(Duration::from_secs(3), async {
        while report.as_ref().is_none_or(|r| r.mapping_varies_by_dest_ipv4.is_none()) {
            match watcher.updated().await {
                Ok(new) => report = new,
                Err(_) => break,
            }
        }
    })
    .await;
    report.map_or((None, None), |r| (r.global_v4.map(|a| *a.ip()), r.mapping_varies_by_dest_ipv4))
}

fn packet(nonce: &[u8; NONCE], kind: u8) -> [u8; NONCE + 1] {
    let mut packet = [kind; NONCE + 1];
    packet[..NONCE].copy_from_slice(nonce);
    packet
}

/// Waits for a packet that carries this attempt's number. Windows reports a closed port of an earlier packet as an error of
/// the next read: it means nothing here.
async fn listen(socket: &UdpSocket, nonce: &[u8; NONCE]) -> (SocketAddr, u8) {
    let mut buffer = [0u8; 64];
    loop {
        match socket.recv_from(&mut buffer).await {
            Ok((length, from)) if length == NONCE + 1 && buffer[..NONCE] == nonce[..] => return (from, buffer[NONCE]),
            Ok(_) => {}
            Err(_) => tokio::time::sleep(Duration::from_millis(1)).await,
        }
    }
}

/// The strict side: many sockets, all aimed at the friend, until a knock lands on one of them.
async fn open_doors(peer: SocketAddr, nonce: [u8; NONCE]) -> Option<JoinSet<(UdpSocket, SocketAddr)>> {
    let mut doors = JoinSet::new();
    for number in 0..DOORS {
        let Ok(socket) = UdpSocket::bind((Ipv4Addr::UNSPECIFIED, 0)).await else { continue };
        let _ = socket.send_to(&packet(&nonce, KNOCK), peer).await;
        doors.spawn(async move {
            loop {
                // Again now and then: the first may have been lost, and some routers forget within seconds.
                match timeout(Duration::from_millis(1000), listen(&socket, &nonce)).await {
                    Ok((from, _)) if from == peer => return (socket, from),
                    Ok(_) => {}
                    Err(_) => {
                        let _ = socket.send_to(&packet(&nonce, KNOCK), peer).await;
                    }
                }
            }
        });
        if number % 16 == 15 {
            tokio::time::sleep(Duration::from_millis(5)).await;
        }
    }
    (!doors.is_empty()).then_some(doors)
}

/// The ordinary side: one socket, knocking on the friend's address until a door says it heard.
async fn knock(socket: &UdpSocket, address: Ipv4Addr, ports: &[u16], nonce: &[u8; NONCE]) -> SocketAddr {
    let knocking = async {
        for some in ports.chunks(KNOCKS_AT_ONCE) {
            for &port in some {
                let _ = socket.send_to(&packet(nonce, KNOCK), (address, port)).await;
            }
            tokio::time::sleep(KNOCK_PAUSE).await;
        }
        std::future::pending::<()>().await
    };
    let answering = async {
        loop {
            let (from, kind) = listen(socket, nonce).await;
            let _ = socket.send_to(&packet(nonce, ANSWER), from).await;
            if kind == ANSWER {
                return from;
            }
        }
    };
    tokio::select! { _ = knocking => unreachable!(), from = answering => from }
}

/// A socket and the address the internet sees it at. An endpoint of its own asks the relays, as iroh does for its own
/// socket; the port is then taken over while the router still remembers it.
async fn seen_from_outside(net: &Net) -> Option<(UdpSocket, SocketAddr)> {
    let asking = (net.builder)()
        .secret_key(SecretKey::generate())
        .alpns(vec![])
        .clear_address_lookup()
        .portmapper_config(PortmapperConfig::Disabled)
        .clear_ip_transports()
        .bind_addr((Ipv4Addr::UNSPECIFIED, 0))
        .ok()?
        .bind()
        .await
        .ok()?;
    let inside = asking.bound_sockets().into_iter().find(|a| a.is_ipv4())?.port();
    let mut watcher = asking.net_report();
    let outside = timeout(Duration::from_secs(4), async {
        loop {
            if let Some(address) = watcher.get().and_then(|r| r.global_v4) {
                return Some(address);
            }
            watcher.updated().await.ok()?;
        }
    })
    .await;
    let _ = timeout(Duration::from_secs(1), asking.close()).await;
    drop(asking);
    let outside = outside.ok()??;
    for _ in 0..50 {
        if let Ok(socket) = UdpSocket::bind((Ipv4Addr::UNSPECIFIED, inside)).await {
            return Some((socket, SocketAddr::V4(outside)));
        }
        tokio::time::sleep(Duration::from_millis(20)).await;
    }
    None
}

/// Both sides of the talk after they told each other who they are: the pair of sockets that can hear each other.
async fn meet(net: &Net, role: Role, theirs: Ipv4Addr, nonce: [u8; NONCE], send: &mut SendStream, recv: &mut RecvStream) -> Option<(UdpSocket, SocketAddr)> {
    match role {
        Role::Open => {
            let mine = seen_from_outside(net).await;
            say(send, json!({"at": mine.as_ref().map(|(_, at)| at.to_string())})).await?;
            let (socket, _) = mine?;
            hear(recv).await?["open"].as_bool().filter(|open| *open)?;
            let seed = u64::from_be_bytes(nonce[..8].try_into().unwrap());
            let peer = timeout(Duration::from_secs(7), knock(&socket, theirs, &ports(seed), &nonce)).await.ok()?;
            Some((socket, peer))
        }
        Role::Strict => {
            let peer: SocketAddr = hear(recv).await?["at"].as_str()?.parse().ok()?;
            match peer.ip() {
                IpAddr::V4(ip) if on_the_internet(ip) && peer.port() >= 1024 => {}
                _ => return None,
            }
            let doors = open_doors(peer, nonce).await;
            say(send, json!({"open": doors.is_some()})).await?;
            let (socket, peer) = timeout(Duration::from_secs(8), doors?.join_next()).await.ok()??.ok()?;
            for _ in 0..6 {
                let _ = socket.send_to(&packet(&nonce, ANSWER), peer).await;
                tokio::time::sleep(Duration::from_millis(30)).await;
            }
            Some((socket, peer))
        }
    }
}

/// Carries packets between the friend and iroh's own socket on this PC until the way falls quiet or the link stops.
async fn carry(outside: UdpSocket, peer: SocketAddr, inside: UdpSocket, iroh: SocketAddr, nonce: [u8; NONCE], stop: Option<(Arc<Notify>, Arc<AtomicBool>)>) {
    for socket in [&outside, &inside] {
        let socket = socket2::SockRef::from(socket);
        let _ = socket.set_recv_buffer_size(4 << 20);
        let _ = socket.set_send_buffer_size(4 << 20);
    }
    let (mut from_friend, mut from_iroh) = ([0u8; 2048], [0u8; 2048]);
    let mut used = Instant::now();
    loop {
        if stop.as_ref().is_some_and(|(_, stopped)| stopped.load(Ordering::SeqCst)) {
            return;
        }
        let read = tokio::select! {
            read = outside.recv_from(&mut from_friend) => read.map(|(length, from)| (length, from, true)),
            read = inside.recv_from(&mut from_iroh) => read.map(|(length, from)| (length, from, false)),
            _ = async {
                match &stop {
                    Some((cancel, _)) => cancel.notified().await,
                    None => std::future::pending::<()>().await,
                }
            } => return,
            _ = tokio::time::sleep(QUIET) => return,
        };
        match read {
            Ok((length, from, true)) if from == peer && !(length == NONCE + 1 && from_friend[..NONCE] == nonce) => {
                used = Instant::now();
                let _ = inside.send_to(&from_friend[..length], iroh).await;
            }
            Ok((length, from, false)) if from == iroh => {
                let _ = outside.send_to(&from_iroh[..length], peer).await;
            }
            Ok(_) => {}
            Err(_) => tokio::time::sleep(Duration::from_millis(1)).await,
        }
        // iroh keeps asking a friend who left: only what the friend sends counts.
        if used.elapsed() > QUIET {
            return;
        }
    }
}

/// The receiver's end of an open way: an endpoint of its own that knows no other road, and the carrier under it.
pub struct Way {
    endpoint: Endpoint,
    carrier: tokio::task::AbortHandle,
}

impl Drop for Way {
    /// The sharer is told that the connection ended before the road under it goes away.
    fn drop(&mut self) {
        let (endpoint, carrier) = (self.endpoint.clone(), self.carrier.clone());
        tokio::spawn(async move {
            let _ = timeout(Duration::from_secs(3), endpoint.close()).await;
            carrier.abort();
        });
    }
}

/// The receiver asks. `hello` is the link's own request, so the sharer checks the token before anything else.
/// The error says whether the routers were the right pair and only luck was missing, so that another try is worth it.
pub async fn ask(net: &Net, connection: &Connection, sharer: EndpointId, hello: &[u8], alpn: &[u8], transport: iroh::endpoint::QuicTransportConfig) -> Result<(Connection, Way), bool> {
    let Some(_busy) = Busy::take(&net.busy) else { return Err(false) };
    let mut again = false;
    timeout(PATIENCE, async {
        let (mine, strict) = network(&net.endpoint).await;
        let mine = mine?;
        let (mut send, mut recv) = connection.open_bi().await.ok()?;
        send.write_all(hello).await.ok()?;
        say(&mut send, json!({"v4": mine.to_string(), "strict": strict})).await?;
        let answer = hear(&mut recv).await?;
        let theirs = answer["v4"].as_str()?.parse().ok().filter(|ip| on_the_internet(*ip))?;
        let nonce = crate::hex_array::<NONCE>(answer["nonce"].as_str()?)?;
        let role = role(strict, answer["strict"].as_bool())?;
        again = true;
        let found = meet(net, role, theirs, nonce, &mut send, &mut recv).await;
        crate::log(format!("a direct way past the strict router: {}", if found.is_some() { "open" } else { "not found" }));
        let (outside, peer) = found?;
        let endpoint = Endpoint::builder(iroh::endpoint::presets::Minimal)
            .secret_key(net.secret.clone())
            .relay_mode(RelayMode::Disabled)
            .portmapper_config(PortmapperConfig::Disabled)
            .transport_config(transport)
            .clear_ip_transports()
            .bind_addr((Ipv4Addr::LOCALHOST, 0))
            .ok()?
            .bind()
            .await
            .ok()?;
        let iroh = endpoint.bound_sockets().into_iter().find(|a| a.is_ipv4())?;
        let inside = UdpSocket::bind((Ipv4Addr::LOCALHOST, 0)).await.ok()?;
        let door = inside.local_addr().ok()?;
        let carrier = tokio::spawn(carry(outside, peer, inside, iroh, nonce, None)).abort_handle();
        let way = Way { endpoint, carrier };
        hear(&mut recv).await?["ready"].as_bool().filter(|ready| *ready)?;
        let connection = timeout(Duration::from_secs(5), way.endpoint.connect(EndpointAddr::new(sharer).with_ip_addr(door), alpn)).await.ok()?.ok()?;
        Some((connection, way))
    })
    .await
    .ok()
    .flatten()
    .ok_or(again)
}

/// The sharer answers, once the token was checked.
pub async fn answer(net: &Arc<Net>, mut send: SendStream, mut recv: RecvStream, cancel: Arc<Notify>, stopped: Arc<AtomicBool>) {
    let _ = timeout(PATIENCE, async {
        let asked = hear(&mut recv).await?;
        let theirs: Ipv4Addr = asked["v4"].as_str()?.parse().ok().filter(|ip| on_the_internet(*ip))?;
        let busy = if net.hidden || stopped.load(Ordering::SeqCst) { None } else { Busy::take(&net.busy) };
        let slot = busy.as_ref().and_then(|_| CarrierSlot::take(net));
        if busy.is_none() || slot.is_none() {
            return say(&mut send, json!({})).await;
        }
        let (mine, strict) = network(&net.endpoint).await;
        let nonce: [u8; NONCE] = SecretKey::generate().to_bytes()[..NONCE].try_into().unwrap();
        say(&mut send, json!({"v4": mine.map(|ip| ip.to_string()), "strict": strict, "nonce": hex::encode(nonce)})).await?;
        let role = role(strict, asked["strict"].as_bool())?;
        mine?;
        let (outside, peer) = meet(net, role, theirs, nonce, &mut send, &mut recv).await?;
        if stopped.load(Ordering::SeqCst) {
            return None;
        }
        let iroh = net.endpoint.bound_sockets().into_iter().find(|a| a.is_ipv4())?.port();
        let inside = UdpSocket::bind((Ipv4Addr::LOCALHOST, 0)).await.ok()?;
        let slot = slot?;
        tokio::spawn(async move {
            let _slot = slot;
            carry(outside, peer, inside, SocketAddr::from((Ipv4Addr::LOCALHOST, iroh)), nonce, Some((cancel, stopped))).await;
        });
        say(&mut send, json!({"ready": true})).await
    })
    .await;
    let _ = send.finish();
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn only_a_strict_and_an_ordinary_router_need_a_knock() {
        for (strict, open) in [(Some(true), Some(false)), (Some(true), None), (None, Some(false))] {
            assert_eq!((role(strict, open), role(open, strict)), (Some(Role::Strict), Some(Role::Open)), "{strict:?} {open:?}");
        }
        for both in [Some(true), Some(false), None] {
            assert_eq!(role(both, both), None);
        }
    }

    #[test]
    fn no_address_at_home_is_ever_knocked_on() {
        for ip in ["10.0.0.1", "192.168.1.1", "172.16.0.9", "127.0.0.1", "169.254.1.1", "100.64.0.1", "0.0.0.0", "224.0.0.1", "255.255.255.255", "240.1.1.1"] {
            assert!(!on_the_internet(ip.parse().unwrap()), "{ip}");
        }
        assert!(on_the_internet("81.1.1.2".parse().unwrap()));
        assert!(on_the_internet("100.128.0.1".parse().unwrap()));
    }

    #[test]
    fn a_row_of_ports_is_found_by_the_comb_and_scattered_ones_by_luck() {
        let mut missed = 0;
        for seed in 1..=300u64 {
            let order = ports(seed.wrapping_mul(0x9E3779B97F4A7C15));
            assert_eq!(order.len(), KNOCKS);
            let mut unique = order.clone();
            unique.sort();
            unique.dedup();
            assert_eq!(unique.len(), KNOCKS, "no port is knocked on twice");
            assert!(order.iter().all(|port| *port >= 1024));
            // A router that counts: wherever its row lies, the comb touches it.
            let comb = &order[..(65536 - 1024) / STEP];
            let row = 1024 + (seed as usize * 211) % (65536 - 1024 - DOORS);
            assert!(comb.iter().any(|port| (row..row + DOORS).contains(&(*port as usize))), "row at {row}");
            // A router that picks at random.
            let mut state = seed.wrapping_mul(6364136223846793005) | 1;
            let doors: std::collections::HashSet<u16> = (0..DOORS)
                .map(|_| {
                    state ^= state << 13;
                    state ^= state >> 7;
                    state ^= state << 17;
                    (1024 + state % 64512) as u16
                })
                .collect();
            missed += usize::from(!order.iter().any(|port| doors.contains(port)));
        }
        assert!(missed <= 5, "{missed} of 300 missed");
    }

    #[tokio::test]
    async fn a_door_and_a_knock_find_each_other_and_carry_bytes_both_ways() {
        let nonce = [7u8; NONCE];
        let knocker = UdpSocket::bind((Ipv4Addr::LOCALHOST, 0)).await.unwrap();
        let mut doors = open_doors(knocker.local_addr().unwrap(), nonce).await.unwrap();
        assert!(doors.len() > DOORS / 2);
        let strict = tokio::spawn(async move {
            let (socket, peer) = doors.join_next().await.unwrap().unwrap();
            for _ in 0..6 {
                socket.send_to(&packet(&nonce, ANSWER), peer).await.unwrap();
                tokio::time::sleep(Duration::from_millis(10)).await;
            }
            (socket, peer)
        });
        // On one PC every door is in reach already: its own packets lead the way.
        let peer = timeout(Duration::from_secs(5), knock(&knocker, Ipv4Addr::LOCALHOST, &[], &nonce)).await.unwrap();
        let (door, knocker_at) = strict.await.unwrap();
        assert_eq!(peer.port(), door.local_addr().unwrap().port());

        let (left, right) = (UdpSocket::bind((Ipv4Addr::LOCALHOST, 0)).await.unwrap(), UdpSocket::bind((Ipv4Addr::LOCALHOST, 0)).await.unwrap());
        let (left_in, right_in) = (UdpSocket::bind((Ipv4Addr::LOCALHOST, 0)).await.unwrap(), UdpSocket::bind((Ipv4Addr::LOCALHOST, 0)).await.unwrap());
        let (left_door, right_door) = (left_in.local_addr().unwrap(), right_in.local_addr().unwrap());
        tokio::spawn(carry(knocker, peer, left_in, left.local_addr().unwrap(), nonce, None));
        tokio::spawn(carry(door, knocker_at, right_in, right.local_addr().unwrap(), nonce, None));
        let mut buffer = [0u8; 2048];
        left.send_to(&[1u8; 1400], left_door).await.unwrap();
        let (length, from) = timeout(Duration::from_secs(2), right.recv_from(&mut buffer)).await.unwrap().unwrap();
        assert_eq!((length, from), (1400, right_door), "what iroh sends comes out at the other PC, and no knock does");
        right.send_to(b"back", right_door).await.unwrap();
        let (length, from) = timeout(Duration::from_secs(2), left.recv_from(&mut buffer)).await.unwrap().unwrap();
        assert_eq!((&buffer[..length], from), (&b"back"[..], left_door));
    }

    #[tokio::test]
    async fn stopping_a_link_ends_its_carrier_immediately() {
        let cancel = Arc::new(Notify::new());
        let stopped = Arc::new(AtomicBool::new(false));
        let outside = UdpSocket::bind((Ipv4Addr::LOCALHOST, 0)).await.unwrap();
        let inside = UdpSocket::bind((Ipv4Addr::LOCALHOST, 0)).await.unwrap();
        let peer = outside.local_addr().unwrap();
        let task = tokio::spawn(carry(outside, peer, inside, peer, [3u8; NONCE], Some((cancel.clone(), stopped.clone()))));
        tokio::time::sleep(Duration::from_millis(20)).await;
        stopped.store(true, Ordering::SeqCst);
        cancel.notify_waiters();
        timeout(Duration::from_secs(1), task).await.expect("carrier ends when link stops").unwrap();
    }
}
