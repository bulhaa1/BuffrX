//! A bounded pool for the media scheme handlers (Phase 3.6). A request used to start a thread of its own, so a scrub or a
//! Timeline seek that asks for many byte ranges started many threads at once. Here the requests queue behind a few workers.

use std::sync::{mpsc, Arc, Mutex, OnceLock};

type Job = Box<dyn FnOnce() + Send + 'static>;

/// Four workers: enough that a seek and a thumbnail do not wait on each other, few enough that a scrub never starts a crowd.
const WORKERS: usize = 4;

type Lane = OnceLock<Mutex<mpsc::Sender<Job>>>;

static VIDEO: Lane = OnceLock::new();
static IMAGES: Lane = OnceLock::new();

/// Runs `job` on one of the video workers, in the order the requests arrived.
pub fn run(job: impl FnOnce() + Send + 'static) {
    send(&VIDEO, WORKERS, Box::new(job));
}

/// Stills and thumbnails have a queue of their own, so a filmstrip never stands in front of the video.
pub fn run_image(job: impl FnOnce() + Send + 'static) {
    send(&IMAGES, 2, Box::new(job));
}

fn send(lane: &Lane, workers: usize, job: Job) {
    let sender = lane.get_or_init(|| {
        let (sender, receiver) = mpsc::channel::<Job>();
        let receiver = Arc::new(Mutex::new(receiver));
        for _ in 0..workers {
            let receiver = receiver.clone();
            std::thread::spawn(move || loop {
                // The lock is released as soon as a job is taken, so the other workers wait only for the hand-over.
                let next = match receiver.lock() {
                    Ok(guard) => guard.recv(),
                    Err(_) => break,
                };
                match next {
                    Ok(job) => job(),
                    Err(_) => break,
                }
            });
        }
        Mutex::new(sender)
    });
    if let Ok(sender) = sender.lock() {
        let _ = sender.send(job);
    }
}
