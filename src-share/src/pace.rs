//! BBR, with a way out of the one place it gets stuck.
//!
//! BBR takes more than 2% of lost packets for a full line, sends less, and is told less by what then arrives. On bad Wi-Fi
//! packets are lost while the line is nearly empty, and about one share in five then sank to a tenth of the line's speed or
//! less (tools/share-netlab.py, "bad Wi-Fi"). A full line also makes packets wait. So while packets are lost and none waits
//! long, no less is sent than what lately did arrive, with a try at more now and then.

use std::{
    any::Any,
    sync::Arc,
    time::{Duration, Instant},
};

use noq_proto::{
    congestion::{Bbr3Config, Controller, ControllerFactory, ControllerMetrics},
    RttEstimator,
};

/// A try at more, and how much more has to arrive for the next try to follow at once.
const TRY: f64 = 1.25;
const WORTH: f64 = 1.08;
/// Looks between tries that brought nothing.
const REST: u32 = 6;
/// Looks the best rate is remembered for: about 2 s on a usual line.
const REMEMBER: usize = 8;
/// Packets wait when even the quickest round trip of late is this much longer than the shortest ever: half of it, or this.
/// On Wi-Fi each packet takes its own time without any queue, so less says nothing.
const WAITING: Duration = Duration::from_millis(40);
/// Less lost than this is what BBR handles well; more is a full line whatever the round trip says, as on one without a queue.
const SOME_LOST: f64 = 0.005;
const TOO_MUCH_LOST: f64 = 0.10;
const HOLD: Duration = Duration::from_secs(2);

#[derive(Debug, Default)]
pub struct Steady(Arc<Bbr3Config>);

impl ControllerFactory for Steady {
    fn build(self: Arc<Self>, now: Instant, mtu: u16) -> Box<dyn Controller> {
        Box::new(Pace { bbr: self.0.clone().build(now, mtu), floor: Floor::new(now) })
    }
}

/// The rate below which nothing is sent, in bytes a second. Zero leaves everything to BBR.
#[derive(Debug, Clone)]
struct Floor {
    rate: f64,
    arrivals: [f64; REMEMBER],
    looks: usize,
    rest: u32,
    hold: Instant,
    losing: f64,
    trying: bool,
    // Since the last look
    since: Instant,
    arrived: u64,
    lost: u64,
    idle: bool,
    trip: Duration,
    quickest: Duration,
    shortest: Duration,
}

impl Floor {
    fn new(now: Instant) -> Self {
        Floor {
            rate: 0.0,
            arrivals: [0.0; REMEMBER],
            looks: 0,
            rest: 0,
            hold: now,
            losing: 0.0,
            trying: false,
            since: now,
            arrived: 0,
            lost: 0,
            idle: false,
            trip: Duration::ZERO,
            quickest: Duration::MAX,
            shortest: Duration::ZERO,
        }
    }

    fn look(&mut self, now: Instant) {
        let passed = now.saturating_duration_since(self.since);
        // Four round trips: what the last look changed has come back by then.
        if passed < (4 * self.trip).max(Duration::from_millis(100)) || self.arrived == 0 {
            return;
        }
        let arrival = self.arrived as f64 / passed.as_secs_f64();
        let lost = self.lost as f64 / (self.arrived + self.lost) as f64;
        // What a try at more loses is the try's own doing, and says nothing about the line.
        if !std::mem::take(&mut self.trying) {
            self.losing += (lost - self.losing) / 4.0;
        }
        let before = self.arrivals.iter().copied().fold(0.0, f64::max);
        self.arrivals[self.looks % REMEMBER] = arrival;
        self.looks += 1;
        let best = self.arrivals.iter().copied().fold(0.0, f64::max);
        let waiting = self.quickest.saturating_sub(self.shortest) > (self.shortest / 2).max(WAITING);
        if waiting || self.losing > TOO_MUCH_LOST {
            self.rate = 0.0;
            self.arrivals = [0.0; REMEMBER];
            self.hold = now + HOLD;
        } else if self.idle || self.losing < SOME_LOST || now < self.hold {
            self.rate = 0.0;
        } else {
            self.rest = if arrival > before * WORTH { 0 } else { self.rest.saturating_sub(1) };
            self.trying = self.rest == 0;
            if self.trying {
                self.rest = REST;
            }
            self.rate = best * if self.trying { TRY } else { 1.0 } / (1.0 - self.losing);
        }
        (self.since, self.arrived, self.lost, self.idle, self.quickest) = (now, 0, 0, false, Duration::MAX);
    }

    /// Two round trips' worth, so that a late answer does not stop the sender.
    fn window(&self) -> u64 {
        (self.rate * 2.0 * self.trip.as_secs_f64()) as u64
    }
}

#[derive(Debug)]
struct Pace {
    bbr: Box<dyn Controller>,
    floor: Floor,
}

impl Controller for Pace {
    fn on_sent(&mut self, now: Instant, bytes: u64, largest_pn: u64) {
        self.bbr.on_sent(now, bytes, largest_pn);
    }

    fn on_packet_sent(&mut self, now: Instant, bytes: u16, pn: u64) {
        self.bbr.on_packet_sent(now, bytes, pn);
    }

    fn on_cwnd_limited(&mut self) {
        self.bbr.on_cwnd_limited();
    }

    fn on_ack(&mut self, now: Instant, sent: Instant, bytes: u64, pn: u64, app_limited: bool, rtt: &RttEstimator) {
        self.floor.arrived += bytes;
        self.floor.idle |= app_limited;
        self.floor.quickest = self.floor.quickest.min(now.saturating_duration_since(sent));
        (self.floor.trip, self.floor.shortest) = (rtt.get(), rtt.min());
        self.bbr.on_ack(now, sent, bytes, pn, app_limited, rtt);
    }

    fn on_end_acks(&mut self, now: Instant, in_flight: u64, app_limited: bool, largest_packet_num_acked: Option<u64>) {
        self.floor.look(now);
        self.bbr.on_end_acks(now, in_flight, app_limited, largest_packet_num_acked);
    }

    fn on_congestion_event(&mut self, now: Instant, sent: Instant, is_persistent_congestion: bool, is_ecn: bool, lost_bytes: u64, largest_lost_pn: u64) {
        self.bbr.on_congestion_event(now, sent, is_persistent_congestion, is_ecn, lost_bytes, largest_lost_pn);
    }

    fn on_packet_lost(&mut self, lost_bytes: u16, pn: u64, now: Instant) {
        self.floor.lost += u64::from(lost_bytes);
        self.bbr.on_packet_lost(lost_bytes, pn, now);
    }

    fn on_spurious_congestion_event(&mut self) {
        self.bbr.on_spurious_congestion_event();
    }

    fn on_mtu_update(&mut self, new_mtu: u16) {
        self.bbr.on_mtu_update(new_mtu);
    }

    fn on_ack_frequency_update(&mut self, ack_eliciting_threshold: u64, requested_max_ack_delay: Duration) {
        self.bbr.on_ack_frequency_update(ack_eliciting_threshold, requested_max_ack_delay);
    }

    fn window(&self) -> u64 {
        self.bbr.window().max(self.floor.window())
    }

    fn metrics(&self) -> ControllerMetrics {
        let mut metrics = self.bbr.metrics();
        metrics.congestion_window = self.window();
        metrics.pacing_rate = metrics.pacing_rate.map(|rate| rate.max(self.floor.rate as u64));
        metrics
    }

    fn clone_box(&self) -> Box<dyn Controller> {
        Box::new(Pace { bbr: self.bbr.clone_box(), floor: self.floor.clone() })
    }

    fn initial_window(&self) -> u64 {
        self.bbr.initial_window()
    }

    fn into_any(self: Box<Self>) -> Box<dyn Any> {
        self
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    /// A line that carries `line` bytes a second and loses `share` of them, given `bbr` by BBR: what is sent in the end.
    fn after(looks: u32, line: f64, share: f64, wait: Duration, bbr: impl Fn(u32) -> f64) -> f64 {
        let mut now = Instant::now();
        let mut floor = Floor::new(now);
        for look in 0..looks {
            now += Duration::from_millis(400);
            let sent = bbr(look).max(floor.rate);
            let through = (sent * (1.0 - share)).min(line);
            (floor.trip, floor.quickest, floor.shortest) = (Duration::from_millis(90) + wait, Duration::from_millis(68) + wait, Duration::from_millis(45));
            floor.arrived = (through * 0.4) as u64;
            floor.lost = ((sent - through) * 0.4) as u64;
            floor.look(now);
        }
        bbr(looks).max(floor.rate)
    }

    #[test]
    fn a_lossy_line_keeps_its_speed_when_bbr_sinks() {
        let sinking = |look: u32| 3e6 * 0.8f64.powi(look as i32);
        assert!(after(60, 5e6, 0.03, Duration::ZERO, sinking) > 4e6);
        assert!(after(60, 5e6, 0.03, Duration::ZERO, |_| 3e5) > 4e6, "and climbs out when it starts low");
    }

    #[test]
    fn bbr_is_left_alone_without_loss_or_when_packets_wait_or_too_many_are_lost() {
        for (share, wait) in [(0.0, 0), (0.03, 60), (0.2, 0)] {
            assert_eq!(after(60, 5e6, share, Duration::from_millis(wait), |_| 3e5), 3e5);
        }
    }

    #[test]
    fn a_full_line_is_pushed_only_now_and_then() {
        let mut most = 0;
        for looks in 40..70 {
            most += u32::from(after(looks, 5e6, 0.03, Duration::ZERO, |_| 5e6) > 5.4e6);
        }
        assert!(most <= 6, "{most} of 30 looks");
    }
}
