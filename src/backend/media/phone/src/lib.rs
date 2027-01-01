//! Single-sender LAN capture. Only compressed access units cross into Live.
//! The capture owner joins both ingress workers before releasing its wake target.
mod certificates;
/// Serves the Phone camera client and negotiates a single active media session.
mod https;
/// Selects local IPv4 addresses and routes camera traffic from the chosen interface.
mod lan;

use std::collections::VecDeque;
use std::io;
use std::net::{Shutdown, SocketAddr, TcpStream, UdpSocket};
use std::os::fd::AsRawFd;
use std::os::unix::net::UnixStream;
use std::sync::{Arc, Mutex};
use std::thread::{self, JoinHandle};
use std::time::{Duration, Instant};
use str0m::change::SdpOffer;
use str0m::media::KeyframeRequestKind;
use str0m::net::{Protocol, Receive};
use str0m::{Candidate, Event, IceConnectionState, Input, Output, Rtc, RtcConfig};

/// Owned error type transferable between receiver and signaling tasks.
type Error = Box<dyn std::error::Error + Send + Sync>;
/// Native wakeup function called with the retained context when receiver state changes.
type Wake = extern "C" fn(usize);
/// Buffers up to eight encoded frames across short bursts before overflow invalidates decoder
/// continuity. Discard stale decoded pictures at delivery to preserve compressed dependencies.
const DEPTH: usize = 8;

/// C-compatible source dimensions and optional crop in camera pixels. An empty crop selects the
/// original camera track.
#[repr(C)]
#[derive(Default, Clone, Copy, PartialEq, Eq, Debug)]
pub struct View(
    /// Source width and height followed by crop origin and size, with a zero rectangle selecting
    /// the entire image.
    [u32; 6],
);

impl View {
    /// Parse six comma-separated integers, accepting up to 3840 by 2160 in either orientation and
    /// only in-bounds nonempty crops or full view.
    fn parse(text: &str) -> Option<Self> {
        let mut words = text.split(',');
        let mut values = [0u32; 6];
        for n in &mut values {
            *n = words.next()?.parse().ok()?;
        }
        let [width, height, x, y, w, h] = values;
        if words.next().is_some()
            || width.min(height) == 0
            || width.max(height) > 3840
            || width.min(height) > 2160
            || ([x, y, w, h] != [0; 4]
                && (w == 0 || h == 0 || x.checked_add(w)? > width || y.checked_add(h)? > height))
        {
            return None;
        }
        Some(Self(values))
    }
    /// Serialize the six geometry values as a JSON array for the crop control channel.
    fn command(self) -> String {
        let [sw, sh, x, y, w, h] = self.0;
        format!("[{sw}, {sh}, {x}, {y}, {w}, {h}]")
    }

    /// Canonicalize an uncropped view to zero so different source extents compare as full frame.
    fn selection(self) -> Self {
        if self.0[4] == 0 {
            Self::default()
        } else {
            self
        }
    }
}

/// Negotiated camera connection and image properties for one media configuration.
struct Feed {
    /// Local socket endpoint used as the destination of incoming WebRTC datagrams.
    destination: SocketAddr,
    /// Owns negotiated WebRTC state transferred to the media worker.
    rtc: Box<Rtc>,
    /// Camera-reported frames per second, capped at 60 with zero for missing data.
    fps: u32,
    /// Source geometry and transmitted crop declared with the camera offer.
    view: View,
}

/// Holds the current sender, orientation, control state and inactivity deadline.
struct ActiveFeed {
    /// Connection being serviced until replacement or disconnection.
    feed: Feed,
    /// Tracks the latest clockwise display rotation in quarter turns from the camera orientation
    /// extension.
    rotation: u32,
    /// Data channel used to request a replacement camera crop when open.
    control: Option<str0m::channel::ChannelId>,
    /// Last crop successfully sent or initially negotiated with this feed.
    sent: View,
    /// Allows ten seconds for initial media and three seconds after each received frame.
    expires: Instant,
}

impl Feed {
    /// Initialize a feed with its negotiated selection and a ten-second initial media deadline.
    fn bind(self) -> ActiveFeed {
        ActiveFeed {
            sent: self.view.selection(),
            feed: self,
            rotation: 0,
            control: None,
            expires: Instant::now() + Duration::from_secs(10),
        }
    }
}

/// Native frame metadata filled only when encoded bytes are successfully copied.
#[repr(C)]
#[derive(Default)]
pub struct Info {
    /// Elapsed nanoseconds since the media packet’s network timestamp.
    age_ns: u64,
    /// Cumulative frames discarded by this receiver through the current read.
    drops: u64,
    /// Reports clockwise display rotation in quarter turns.
    rotation: u32,
    /// Sender’s declared frame rate in frames per second.
    fps: u32,
    /// Nonzero on the keyframe that reestablishes decoder continuity.
    restart: u32,
    /// Camera geometry associated with this encoded frame.
    view: View,
}

const _: () = {
    use std::mem::{align_of, offset_of, size_of};
    assert!(size_of::<View>() == 24 && align_of::<View>() == 4);
    assert!(offset_of!(View, 0) == 0);
    assert!(size_of::<Info>() == 56 && align_of::<Info>() == 8);
    assert!(offset_of!(Info, age_ns) == 0);
    assert!(offset_of!(Info, drops) == 8);
    assert!(offset_of!(Info, rotation) == 16);
    assert!(offset_of!(Info, fps) == 20);
    assert!(offset_of!(Info, restart) == 24);
    assert!(offset_of!(Info, view) == 28);
};

/// Retains an encoded frame and its capture metadata until native delivery.
struct Frame {
    /// Shared H.264 bytes released after delivery or invalidation.
    data: Arc<[u8]>,
    /// Network receipt instant used to calculate age at read time.
    received: Instant,
    /// Metadata associated with this image before age and drop accounting.
    info: Info,
}

/// Bounded media queue coordinating decoder continuity and control requests.
#[derive(Default)]
struct Queue {
    /// Encoded frames awaiting native reads in delivery order.
    frames: VecDeque<Frame>,
    /// Count of queued or incoming images discarded since receiver startup.
    drops: u64,
    /// Requires a keyframe before accepting further video.
    need_key: bool,
    /// One-shot indication that the previous media worker exited.
    disconnected: bool,
    /// Sticky signaling server failure reported to native readers.
    failed: bool,
    /// Latest viewer crop to send over the active control channel.
    requested: View,
}

impl Queue {
    /// Account and discard queued images, requiring a fresh keyframe before delivery resumes.
    fn invalidate(&mut self) {
        self.drops += self.frames.len() as u64;
        self.frames.clear();
        self.need_key = true;
    }

    /// Reset on discontinuity or overflow, reject dependent frames while awaiting a keyframe and
    /// mark the restart image.
    fn push(&mut self, mut frame: Frame, contiguous: bool, key: bool) -> bool {
        if !contiguous || self.frames.len() == DEPTH {
            self.invalidate();
        }
        if self.need_key && !key {
            self.drops += 1;
            return false;
        }
        frame.info.restart = u32::from(std::mem::take(&mut self.need_key));
        self.frames.push_back(frame);
        true
    }
}

/// Receiver state shared across native calls, the signaling thread and the current media worker.
struct Shared {
    /// Synchronizes frame delivery, loss accounting and requested view changes.
    queue: Mutex<Queue>,
    /// Native callback for media arrival, disconnection and server failure.
    wake: Wake,
    /// Opaque native value passed unchanged to the wake callback.
    context: usize,
    /// Socket endpoint that interrupts blocking waits when the receiver closes.
    stop: UnixStream,
    /// Active signaling socket retained so native shutdown can interrupt a handshake.
    handshake: Mutex<Option<TcpStream>>,
}

impl Shared {
    /// Invoke the native wakeup with its registered context.
    fn notify(&self) {
        (self.wake)(self.context);
    }

    /// Poll a descriptor and cancellation with a millisecond timeout, returning none on
    /// cancellation and false on timeout.
    fn wait(&self, fd: &impl AsRawFd, timeout: i32) -> io::Result<Option<bool>> {
        let mut fds = [self.stop.as_raw_fd(), fd.as_raw_fd()].map(|fd| libc::pollfd {
            fd,
            events: libc::POLLIN,
            revents: 0,
        });
        loop {
            // SAFETY: both descriptors outlive this call and fds has two elements.
            if unsafe { libc::poll(fds.as_mut_ptr(), 2, timeout) } >= 0 {
                return Ok((fds[0].revents == 0).then_some(fds[1].revents != 0));
            }
            let err = io::Error::last_os_error();
            if err.kind() != io::ErrorKind::Interrupted {
                return Err(err);
            }
        }
    }

    /// Switches paired feeds on the shared UDP socket, resetting continuity for each new crop and
    /// requesting missing keyframes until shutdown or inactivity.
    fn receive(
        &self,
        feed: Feed,
        socket: &UdpSocket,
        peer: SocketAddr,
        switches: std::sync::mpsc::Receiver<Feed>,
    ) -> Result<(), Error> {
        let mut active = feed.bind();
        let mut buffer = [0; 4096];
        let mut next_pli = Instant::now();
        loop {
            // A fresh encrypted media session unambiguously identifies the
            // first picture of each crop, even for two same-sized selections.
            // Its ICE datagrams wake this owner on the existing UDP socket.
            if let Ok(next) = switches.try_recv() {
                active = next.bind();
                self.queue.lock().unwrap().invalidate();
            }
            let feed = &mut active.feed;
            if !feed.rtc.is_alive() || Instant::now() >= active.expires {
                break;
            }
            let deadline = match feed.rtc.poll_output()? {
                Output::Transmit(t) => {
                    if t.destination.ip() == peer.ip() {
                        lan::send(socket, &t)?;
                    }
                    continue;
                }
                Output::Event(Event::IceConnectionStateChange(
                    IceConnectionState::Disconnected,
                )) => break,
                Output::Event(Event::ChannelOpen(id, name)) if name == "live-crop" => {
                    active.control = Some(id);
                    continue;
                }
                Output::Event(Event::MediaData(media)) => {
                    let now = Instant::now();
                    active.expires = now + Duration::from_secs(3);
                    if let Some(orientation) = media.ext_vals.video_orientation {
                        // CVO's two wire bits count clockwise quarter turns to
                        // display. str0m's enum labels describe the inverse.
                        active.rotation = orientation as u32;
                    }
                    let key = media.is_keyframe();
                    let frame = Frame {
                        data: media.data,
                        received: media.network_time,
                        info: Info {
                            rotation: active.rotation,
                            fps: feed.fps,
                            view: feed.view,
                            ..Info::default()
                        },
                    };
                    let accepted = self
                        .queue
                        .lock()
                        .unwrap()
                        .push(frame, media.contiguous, key);
                    if accepted {
                        self.notify();
                    } else if now >= next_pli {
                        if let Some(mut writer) = feed.rtc.writer(media.mid) {
                            let _ = writer.request_keyframe(media.rid, KeyframeRequestKind::Pli);
                        }
                        next_pli = now + Duration::from_millis(200);
                    }
                    continue;
                }
                Output::Event(_) => continue,
                Output::Timeout(t) => {
                    if let Some(id) = active.control {
                        let requested = self.queue.lock().unwrap().requested;
                        if requested != active.sent
                            && let Some(mut channel) = feed.rtc.channel(id)
                            && channel.write(false, requested.command().as_bytes())?
                        {
                            active.sent = requested;
                            continue;
                        }
                    }
                    t.min(active.expires)
                }
            };
            let wait = deadline.saturating_duration_since(Instant::now());
            let Some(readable) = self.wait(socket, wait.as_nanos().div_ceil(1_000_000) as i32)?
            else {
                break;
            };
            if !readable {
                feed.rtc.handle_input(Input::Timeout(Instant::now()))?;
                continue;
            }
            let (n, source) = socket.recv_from(&mut buffer)?;
            if source.ip() != peer.ip() {
                continue;
            }
            let Ok(contents) = buffer[..n].try_into() else {
                continue;
            };
            let input = Input::Receive(
                Instant::now(),
                Receive {
                    proto: Protocol::Udp,
                    source,
                    destination: feed.destination,
                    contents,
                },
            );
            if feed.rtc.accepts(&input) {
                feed.rtc.handle_input(input)?;
            }
        }
        Ok(())
    }
}

/// Negotiate a receive-only H.264 track with an optional data channel, rejecting incompatible
/// offers.
fn answer(addr: SocketAddr, sdp: &str) -> Result<(Rtc, String), Error> {
    let mut media = sdp.lines().filter(|line| line.starts_with("m="));
    if !media
        .next()
        .is_some_and(|line| line.starts_with("m=video "))
        || media
            .next()
            .is_some_and(|line| !line.starts_with("m=application "))
        || media.next().is_some()
    {
        return Err("Expected a single video track".into());
    }
    let offer = SdpOffer::from_sdp_string(sdp)?;
    let mut config = RtcConfig::new()
        .set_ice_lite(true)
        .set_reordering_size_video(512)
        .clear_codecs();
    // Advertise level 5.2 to allow 1080p60 and higher camera modes.
    for (pt, profile) in [
        (96, 0x42e034),
        (98, 0x420034),
        (100, 0x4d0034),
        (102, 0x640034),
    ] {
        config
            .codec_config()
            .add_h264(pt.into(), Some((pt + 1).into()), true, profile);
    }
    let mut rtc = config.build(Instant::now());
    rtc.add_local_candidate(Candidate::host(addr, "udp")?);
    let sdp = rtc.sdp_api().accept_offer(offer)?.to_sdp_string();
    if !sdp.contains("H264/90000") || !sdp.lines().any(|line| line == "a=recvonly") {
        return Err("No compatible H.264 sender".into());
    }
    Ok((rtc, sdp))
}

/// Opaque native handle owning a running phone listener and its shutdown path.
pub struct Receiver {
    /// State retained by the receiver and both network workers.
    shared: Arc<Shared>,
    /// Drop this endpoint to interrupt listener and media waits.
    cancel: UnixStream,
    /// Join handle for signaling and its dependent media worker.
    thread: JoinHandle<()>,
    /// Uppercase hexadecimal SHA-256 fingerprint of the public authority certificate.
    fingerprint: String,
}

/// Bind the Phone server and return its owned receiver and pairing URL.
fn start(wake: Wake, context: usize) -> Result<(Receiver, String), Error> {
    listen(https::Server::bind()?, wake, context)
}

/// Launch the signaling worker with an initially empty queue requiring a keyframe.
fn listen(server: https::Server, wake: Wake, context: usize) -> Result<(Receiver, String), Error> {
    let pairing = format!("{}/phone#{}", server.origin, server.code);
    let fingerprint = openssl::sha::sha256(&server.certificate)
        .iter()
        .map(|byte| format!("{byte:02X}"))
        .collect();
    let (stop, cancel) = UnixStream::pair()?;
    let shared = Arc::new(Shared {
        queue: Mutex::new(Queue {
            frames: VecDeque::with_capacity(DEPTH),
            need_key: true,
            ..Queue::default()
        }),
        wake,
        context,
        stop,
        handshake: Mutex::new(None),
    });
    let worker = shared.clone();
    let thread = thread::Builder::new()
        .name("phone-https".into())
        .spawn(move || {
            if server.serve(&worker).is_err() {
                worker.queue.lock().unwrap().failed = true;
                worker.notify();
            }
        })?;
    Ok((
        Receiver {
            shared,
            cancel,
            thread,
            fingerprint,
        },
        pairing,
    ))
}

/// Requires a wake target valid through close and writable buffers of 256 text bytes and 65
/// fingerprint bytes, returning null with diagnostic text on failure.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn mmltk_phone_open(
    wake: Wake,
    context: usize,
    text: *mut u8,
    fingerprint: *mut u8,
) -> *mut Receiver {
    let (handle, message) = match start(wake, context) {
        Ok((receiver, pairing)) => {
            unsafe {
                std::ptr::copy_nonoverlapping(receiver.fingerprint.as_ptr(), fingerprint, 64);
                *fingerprint.add(64) = 0;
            }
            (Box::into_raw(Box::new(receiver)), pairing)
        }
        Err(e) => (std::ptr::null_mut(), e.to_string()),
    };
    let n = 255.min(message.len());
    unsafe {
        std::ptr::copy_nonoverlapping(message.as_ptr(), text, n);
        *text.add(n) = 0;
    }
    handle
}

/// Consume a valid receiver handle exactly once, interrupting network waits and joining its worker
/// before return.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn mmltk_phone_close(handle: *mut Receiver) {
    let receiver = unsafe { Box::from_raw(handle) };
    drop(receiver.cancel);
    // Interrupt an in-flight TLS handshake as well as both poll loops.
    if let Some(stream) = receiver.shared.handshake.lock().unwrap().take() {
        let _ = stream.shutdown(Shutdown::Both);
    }
    let _ = receiver.thread.join();
}

/// Copy a requested camera rectangle into the live receiver for asynchronous delivery.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn mmltk_phone_view(handle: &Receiver, view: &View) {
    handle.shared.queue.lock().unwrap().requested = *view;
}

/// Discard queued images and require the next accepted frame to be a keyframe.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn mmltk_phone_resync(handle: &Receiver) {
    handle.shared.queue.lock().unwrap().invalidate();
}

/// Copies one Annex B unit with caller-owned padding, returning its byte count, zero if idle or
/// invalid, minus one on disconnect or minus two on listener failure.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn mmltk_phone_read(
    handle: &Receiver,
    out: *mut u8,
    capacity: usize,
    info: &mut Info,
) -> i32 {
    let mut queue = handle.shared.queue.lock().unwrap();
    if queue.failed {
        return -2;
    }
    if std::mem::take(&mut queue.disconnected) {
        return -1;
    }
    let Some(mut frame) = queue.frames.pop_front() else {
        return 0;
    };
    let n = frame.data.len();
    if n > capacity || n == 0 {
        queue.drops += 1;
        queue.invalidate();
        return 0;
    }
    frame.info.drops = queue.drops;
    drop(queue);
    frame.info.age_ns = frame.received.elapsed().as_nanos() as u64;
    *info = frame.info;
    unsafe { std::ptr::copy_nonoverlapping(frame.data.as_ptr(), out, n) };
    n as i32
}

#[cfg(test)]
mod tests;
