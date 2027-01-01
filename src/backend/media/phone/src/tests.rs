use super::*;
use str0m::change::SdpAnswer;
use str0m::media::{Direction, MediaKind, MediaTime};

#[test]
fn overload_and_packet_loss_require_a_new_keyframe() {
    let mut q = Queue::default();
    let frame = || Frame {
        data: Arc::from([1]),
        received: Instant::now(),
        info: Info::default(),
    };
    for _ in 0..DEPTH {
        assert!(q.push(frame(), true, false));
    }
    assert!(!q.push(frame(), true, false));
    assert!(q.frames.is_empty());
    assert_eq!(q.drops, DEPTH as u64 + 1);
    assert!(!q.push(frame(), true, false));
    assert!(q.push(frame(), true, true));
    assert_eq!(q.frames.front().unwrap().info.restart, 1);
    assert!(!q.push(frame(), false, false));
    assert!(q.push(frame(), false, true));
    assert!(q.push(frame(), true, false));
    assert_eq!(q.frames.back().unwrap().info.restart, 0);
}

#[test]
fn accepts_only_one_sending_video_track() {
    for kind in [MediaKind::Audio, MediaKind::Video] {
        let mut sender = Rtc::new(Instant::now());
        let mut change = sender.sdp_api();
        change.add_media(kind, Direction::SendOnly, None, None, None);
        change.add_media(MediaKind::Video, Direction::SendOnly, None, None, None);
        let (offer, _) = change.apply().unwrap();
        assert!(answer("127.0.0.1:8443".parse().unwrap(), &offer.to_sdp_string()).is_err());
    }
}

pub(super) extern "C" fn noop(_: usize) {}

#[test]
fn lan_ice_lite_receives_h264_and_switches_to_the_requested_crop() -> Result<(), Error> {
    let rx = UdpSocket::bind("0.0.0.0:0")?;
    let destination = SocketAddr::from(([127, 0, 0, 2], rx.local_addr()?.port()));
    let (stop, cancel) = UnixStream::pair()?;
    let crop = View([720, 1280, 11, 12, 400, 500]);
    let shared = Arc::new(Shared {
        queue: Mutex::new(Queue {
            need_key: true,
            requested: crop,
            ..Queue::default()
        }),
        wake: noop,
        context: 0,
        stop,
        handshake: Mutex::new(None),
    });
    let target = shared.clone();
    let (changes, updates) = std::sync::mpsc::sync_channel(1);
    let worker = thread::spawn(move || {
        let initial = updates.recv()?;
        let peer = SocketAddr::from(([127, 0, 0, 1], 0));
        target.receive(initial, &rx, peer, updates)
    });
    // New ICE credentials and sender port, same receiver socket. The canvas
    // sends upright pixels, so no camera rotation may leak across the switch.
    let full = View([720, 1280, 0, 0, 0, 0]);
    let pan = View([720, 1280, 211, 112, 400, 500]);
    send_picture(&shared, destination, &changes, full, 60, 1, crop)?;
    shared.queue.lock().unwrap().requested = pan;
    send_picture(&shared, destination, &changes, crop, 30, 0, pan)?;
    shared.queue.lock().unwrap().requested = View::default();
    send_picture(&shared, destination, &changes, pan, 24, 0, View::default())?;
    assert_eq!(shared.queue.lock().unwrap().drops, 2);
    drop(cancel);
    worker.join().unwrap()
}

fn send_picture(
    shared: &Shared,
    destination: SocketAddr,
    changes: &std::sync::mpsc::SyncSender<Feed>,
    view: View,
    fps: u32,
    rotation: u8,
    requested: View,
) -> Result<(), Error> {
    let tx = UdpSocket::bind("127.0.0.1:0")?;
    let local = tx.local_addr()?;
    let mut sender = RtcConfig::new()
        .clear_codecs()
        .enable_h264(true)
        .build(Instant::now());
    let mut change = sender.sdp_api();
    let mid = change.add_media(MediaKind::Video, Direction::SendOnly, None, None, None);
    change.add_channel("live-crop".into());
    let (offer, pending) = change.apply().unwrap();
    let (receiver, sdp) = answer(destination, &offer.to_sdp_string())?;
    assert!(sdp.contains("a=ice-lite"));
    sender.add_local_candidate(Candidate::host(local, "udp")?);
    sender
        .sdp_api()
        .accept_answer(pending, SdpAnswer::from_sdp_string(&sdp)?)?;

    changes
        .send(Feed {
            destination,
            rtc: Box::new(receiver),
            fps,
            view,
        })
        .map_err(|_| "receiver stopped")?;
    let limit = Instant::now() + Duration::from_secs(4);
    let mut buffer = [0; 4096];
    let mut sent = false;
    let mut message = None;
    let mut idr = vec![0, 0, 0, 1, 0x65];
    idr.resize(5000, 0x55); // fragmented across several RTP datagrams
    while Instant::now() < limit
        && (message.is_none() || shared.queue.lock().unwrap().frames.is_empty())
    {
        match sender.poll_output()? {
            Output::Transmit(t) => {
                tx.send_to(&t.contents, t.destination)?;
            }
            Output::Event(Event::Connected) => {
                let mut writer = sender.writer(mid).unwrap();
                if rotation != 0 {
                    writer = writer.video_orientation(str0m::rtp::VideoOrientation::from(rotation));
                }
                let pt = writer.payload_params().next().unwrap().pt();
                writer.write(
                    pt,
                    Instant::now(),
                    MediaTime::from_90khz(90000),
                    idr.clone(),
                )?;
                sent = true;
            }
            Output::Event(Event::ChannelData(data)) => message = Some(data.data),
            Output::Event(_) => (),
            Output::Timeout(t) => {
                let ms = t
                    .saturating_duration_since(Instant::now())
                    .as_millis()
                    .min(20) as i32;
                if shared.wait(&tx, ms)? == Some(true) {
                    let (n, source) = tx.recv_from(&mut buffer)?;
                    assert_eq!(source, destination);
                    sender.handle_input(Input::Receive(
                        Instant::now(),
                        Receive {
                            proto: Protocol::Udp,
                            source,
                            destination: local,
                            contents: buffer[..n].try_into()?,
                        },
                    ))?;
                } else {
                    sender.handle_input(Input::Timeout(Instant::now()))?;
                }
            }
        }
    }
    assert!(sent, "ICE/DTLS failed");
    assert_eq!(message.as_deref(), Some(requested.command().as_bytes()));
    // Leave this picture unread. The next feed must discard it before
    // publishing, including when only the origin of a crop changes.
    let queue = shared.queue.lock().unwrap();
    assert_eq!(queue.frames.len(), 1);
    let frame = queue.frames.front().unwrap();
    assert_eq!(frame.info.fps, fps);
    assert_eq!(frame.info.view, view);
    assert_eq!(frame.info.rotation, u32::from(rotation));
    assert_eq!(frame.info.restart, 1);
    assert_eq!(&*frame.data, idr);
    Ok(())
}

#[test]
fn wire_rectangles_must_fit_the_original_camera() {
    assert_eq!(
        View::parse("720,1280,0,0,0,0").unwrap().selection(),
        View::default()
    );
    assert_eq!(
        View::parse("720,1280,1,2,719,1278"),
        Some(View([720, 1280, 1, 2, 719, 1278]))
    );
    for invalid in [
        "0,0,0,0,0,0",
        "1280,720,4,0,1280,720",
        "4096,720,0,0,0,0",
        "720,1280,4294967295,0,1,1",
        "640,480,0,0,20,0",
        "640,480,1",
    ] {
        assert!(View::parse(invalid).is_none(), "{invalid}");
    }
}
