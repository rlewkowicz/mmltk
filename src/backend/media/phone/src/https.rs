use super::{Error, Feed, Shared, View, answer, certificates, lan};
use openssl::ssl::{SslAcceptor, SslStream};
use std::io::{Read, Write};
use std::net::{Ipv4Addr, SocketAddr, TcpListener, TcpStream, UdpSocket};
use std::os::fd::AsRawFd;
use std::os::unix::fs::OpenOptionsExt;
use std::path::{Path, PathBuf};
use std::sync::Arc;
use std::thread;
use std::time::{Duration, Instant};

/// Embedded camera page served by the Phone receiver.
const PAGE: &str = include_str!("phone.html");
/// Two-second socket timeout and request parsing deadline.
const TIMEOUT: Duration = Duration::from_secs(2);

/// Tracks one active phone worker and its feed replacement channel.
struct Peer {
    /// Join handle for the current WebRTC media loop.
    worker: thread::JoinHandle<()>,
    /// Bounded channel admitting one pending replacement camera feed.
    changes: std::sync::mpsc::SyncSender<Feed>,
    /// Remote address required to match the active phone on a feed change.
    ip: std::net::IpAddr,
    /// Optional paired session identifier distinguishing clients at the same address.
    session: Option<u128>,
}

/// Coordinates camera page delivery, pairing and WebRTC signaling on the local network.
pub(super) struct Server {
    /// HTTPS origin advertised to the camera using the preferred local address.
    pub origin: String,
    /// Local IPv4 destinations admitted by the request handler.
    addresses: Vec<Ipv4Addr>,
    /// Eight-digit pairing code generated when binding the receiver.
    pub code: String,
    /// Public authority certificate bytes supplied for installation on the phone.
    pub certificate: Vec<u8>,
    /// Location of the last paired phone’s session digest.
    resume: PathBuf,
    /// TCP listener shared by HTTPS signaling and public certificate downloads.
    listener: TcpListener,
    /// UDP socket on the listener’s port used for camera media.
    media: UdpSocket,
    /// Server TLS configuration issued for the admitted addresses.
    tls: SslAcceptor,
}

/// Send a length-delimited noncacheable reply and attempt to close the TLS stream.
fn respond(
    stream: &mut SslStream<TcpStream>,
    status: &str,
    mime: &str,
    body: &str,
) -> std::io::Result<()> {
    write!(
        stream,
        "HTTP/1.1 {status}\r\nContent-Type: {mime}\r\nContent-Length: {}\r\nConnection: close\r\nCache-Control: no-store\r\nReferrer-Policy: no-referrer\r\nX-Frame-Options: DENY\r\nPermissions-Policy: microphone=(), camera=(self)\r\n\r\n{body}",
        body.len()
    )?;
    stream.flush()?;
    let _ = stream.shutdown();
    Ok(())
}

/// Return a plain-text refusal with the specified HTTP status.
fn reject(stream: &mut SslStream<TcpStream>, status: &str, reason: &str) -> Result<(), Error> {
    Ok(respond(stream, status, "text/plain", reason)?)
}

impl Server {
    /// Requires a configured Phone data directory and eligible local IPv4 address, binding TCP and
    /// UDP port 8443.
    pub fn bind() -> Result<Self, Error> {
        let dir = std::env::var_os("MMLTK_PHONE_DIR")
            .filter(|dir| !dir.is_empty())
            .ok_or("Could not locate the Phone data directory")?;
        Self::bind_at(Path::new(&dir), lan::addresses()?, 8443)
    }

    /// Binds signaling and media to the same port, requesting a larger UDP receive buffer for
    /// keyframe bursts and requiring a usable certificate.
    fn bind_at(dir: &Path, addresses: Vec<Ipv4Addr>, port: u16) -> Result<Self, Error> {
        let primary = addresses
            .first()
            .ok_or("Connect this computer to a local network with a private IPv4 address")?;
        let listener = TcpListener::bind((Ipv4Addr::UNSPECIFIED, port))?;
        let addr = listener.local_addr()?;
        let media = UdpSocket::bind(addr)?;
        // A single IDR can arrive in a burst larger than Linux's default
        // receive buffer. The kernel caps this request at its configured limit.
        let size = 2 * 1024 * 1024i32;
        // SAFETY: media remains open and size is a live socket option value.
        unsafe {
            libc::setsockopt(
                media.as_raw_fd(),
                libc::SOL_SOCKET,
                libc::SO_RCVBUF,
                std::ptr::from_ref(&size).cast(),
                size_of_val(&size) as libc::socklen_t,
            );
        }
        let (tls, certificate) = certificates::for_addresses(dir, &addresses)?;
        let mut random = [0; 8];
        openssl::rand::rand_bytes(&mut random)?;
        Ok(Server {
            origin: format!("https://{primary}:{}", addr.port()),
            addresses,
            code: format!("{:08}", u64::from_ne_bytes(random) % 100_000_000),
            certificate,
            resume: dir.join("last-phone"),
            listener,
            media,
            tls,
        })
    }

    /// Serve the public authority certificate inline, omitting its bytes for HEAD requests.
    fn certificate_response(&self, stream: &mut impl Write, head: bool) -> Result<(), Error> {
        write!(
            stream,
            "HTTP/1.1 200 OK\r\nContent-Type: application/x-x509-ca-cert\r\nContent-Disposition: inline; filename=\"MMLTK-Phone.cer\"\r\nContent-Length: {}\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n",
            self.certificate.len()
        )?;
        if !head {
            stream.write_all(&self.certificate)?;
        }
        Ok(stream.flush()?)
    }

    /// Restricts plaintext to matching-host GET or HEAD requests for the public certificate within
    /// an 8 KiB header buffer. Camera and signaling handlers require the secure connection.
    fn download(
        &self,
        mut stream: TcpStream,
        buffer: &mut [u8],
        authority: &str,
    ) -> Result<(), Error> {
        let deadline = Instant::now() + TIMEOUT;
        let mut used = 0;
        while used < buffer.len() {
            stream.set_read_timeout(Some(deadline.saturating_duration_since(Instant::now())))?;
            let n = stream.read(&mut buffer[used..])?;
            if n == 0 {
                return Ok(());
            }
            used += n;
            let mut headers = [httparse::EMPTY_HEADER; 40];
            let mut req = httparse::Request::new(&mut headers);
            if req.parse(&buffer[..used])?.is_partial() {
                continue;
            }
            let host = req
                .headers
                .iter()
                .find(|h| h.name.eq_ignore_ascii_case("Host"));
            if matches!(req.method, Some("GET" | "HEAD"))
                && req.path == Some("/ca.cer")
                && host.map(|h| h.value) == Some(authority.as_bytes())
            {
                return self.certificate_response(&mut stream, req.method == Some("HEAD"));
            }
            break;
        }
        Ok(stream.write_all(
            b"HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n",
        )?)
    }

    /// Treats request errors as connection-local and joins the active media worker on cancellation
    /// or listener failure.
    pub fn serve(&self, shared: &Arc<Shared>) -> Result<(), Error> {
        let mut peer = None;
        let mut failures = Attempts::load(&self.resume);
        let mut buffer = vec![0; 65536];
        let result = (|| {
            while shared.wait(&self.listener, -1)?.is_some() {
                let (stream, _) = self.listener.accept()?;
                *shared.handshake.lock().unwrap() = Some(stream.try_clone()?);
                if shared.wait(&stream, 0)?.is_none() {
                    break;
                }
                // TLS and request errors are local to this connection.
                let _ = self.handle(stream, shared, &mut peer, &mut failures, &mut buffer);
                shared.handshake.lock().unwrap().take();
            }
            Ok(())
        })();
        if result.is_err() {
            let _ = shared.stop.shutdown(std::net::Shutdown::Both);
        }
        if let Some(worker) = peer {
            let _ = worker.worker.join();
        }
        result
    }

    /// Uses the accepted local address for origin checks and limits active feed changes to the
    /// paired tab and peer address.
    fn handle(
        &self,
        stream: TcpStream,
        shared: &Arc<Shared>,
        peer: &mut Option<Peer>,
        attempts: &mut Attempts,
        buffer: &mut [u8],
    ) -> Result<(), Error> {
        let remote = stream.peer_addr()?;
        // The accepted socket identifies the LAN address the phone used.
        // The wildcard listener and the QR's preferred IP cannot tell us that.
        let local = stream.local_addr()?;
        let SocketAddr::V4(addr) = local else {
            return Ok(());
        };
        if !self.addresses.contains(addr.ip()) {
            return Ok(());
        }
        let authority = local.to_string();
        let origin = format!("https://{authority}");
        stream.set_read_timeout(Some(TIMEOUT))?;
        stream.set_write_timeout(Some(TIMEOUT))?;
        // A TLS handshake record starts with 0x16. Both URLs share one LAN port.
        let mut first = [0];
        if stream.peek(&mut first)? == 0 {
            return Ok(());
        }
        if first[0] != 0x16 {
            return self.download(stream, &mut buffer[..8192], &authority);
        }
        let mut stream = self.tls.accept(stream)?;
        let deadline = Instant::now() + TIMEOUT;
        let mut used = 0;
        let (start, length, fps, paired, session, view) = loop {
            stream
                .get_ref()
                .set_read_timeout(Some(deadline.saturating_duration_since(Instant::now())))?;
            let n = stream.read(&mut buffer[used..])?;
            if n == 0 {
                return Ok(());
            }
            used += n;
            let mut headers = [httparse::EMPTY_HEADER; 40];
            let mut req = httparse::Request::new(&mut headers);
            let httparse::Status::Complete(offset) = req.parse(&buffer[..used])? else {
                continue;
            };
            let header = |name: &str| {
                req.headers
                    .iter()
                    .find(|h| h.name.eq_ignore_ascii_case(name))
                    .and_then(|h| std::str::from_utf8(h.value).ok())
            };
            if header("Host") != Some(authority.as_str()) || header("Transfer-Encoding").is_some() {
                return reject(&mut stream, "400 Bad Request", "Invalid request");
            }
            match (req.method, req.path) {
                (Some("GET" | "HEAD"), Some("/ca.cer")) => {
                    self.certificate_response(&mut stream, req.method == Some("HEAD"))?;
                    let _ = stream.shutdown();
                    return Ok(());
                }
                (Some("GET"), Some("/phone")) => {
                    return Ok(respond(
                        &mut stream,
                        "200 OK",
                        "text/html; charset=utf-8",
                        PAGE,
                    )?);
                }
                (Some("POST"), Some("/phone/offer")) => (),
                _ => return reject(&mut stream, "404 Not Found", "Unknown path"),
            }
            let length = header("Content-Length")
                .ok_or("Missing length")?
                .parse::<usize>()?;
            if length > buffer.len() - offset {
                return reject(&mut stream, "413 Content Too Large", "Offer too large");
            }
            let fps = header("X-Camera-Fps")
                .and_then(|s| s.parse::<u32>().ok())
                .unwrap_or(0)
                .min(60);
            let session = header("X-Phone-Session")
                .filter(|s| s.len() == 32)
                .and_then(|s| u128::from_str_radix(s, 16).ok());
            let paired = header("Origin") == Some(&origin)
                && (attempts.recognizes(session)
                    || attempts.check(header("X-Pairing-Code"), &self.code, Instant::now()));
            let view = match header("X-Camera-View") {
                None => View::default(),
                Some(value) => match View::parse(value) {
                    Some(view) => view,
                    None => {
                        return reject(&mut stream, "400 Bad Request", "Invalid camera rectangle");
                    }
                },
            };
            break (offset, length, fps, paired, session, view);
        };
        // Read the bounded body before replying. Closing with unread TLS
        // records can reset TCP before Safari receives an error response.
        while used < start + length {
            stream
                .get_ref()
                .set_read_timeout(Some(deadline.saturating_duration_since(Instant::now())))?;
            let n = stream.read(&mut buffer[used..start + length])?;
            if n == 0 {
                return Ok(());
            }
            used += n;
        }
        if !paired {
            return reject(
                &mut stream,
                "403 Forbidden",
                "Check the pairing code or try again in a minute.",
            );
        }
        if peer.as_ref().is_some_and(|p| p.worker.is_finished()) {
            let _ = peer.take().unwrap().worker.join();
        }
        // Only this page instance can change the active media connection.
        if peer
            .as_ref()
            .is_some_and(|p| session.is_none() || p.session != session || p.ip != remote.ip())
        {
            return reject(
                &mut stream,
                "409 Conflict",
                "A phone is connected. Stop it first or retry in a few seconds.",
            );
        }
        let offer = std::str::from_utf8(&buffer[start..start + length])?;
        let Ok((rtc, sdp)) = answer(local, offer) else {
            return reject(
                &mut stream,
                "422 Unprocessable Content",
                "Safari could not negotiate H.264 video.",
            );
        };
        let feed = Feed {
            destination: local,
            rtc: Box::new(rtc),
            fps,
            view,
        };
        if let Some(p) = peer {
            if p.changes.try_send(feed).is_err() {
                return reject(
                    &mut stream,
                    "409 Conflict",
                    "Camera change already in progress.",
                );
            }
        } else {
            attempts.remember(&self.resume, session)?;
            let socket = self.media.try_clone()?;
            let target = shared.clone();
            let (changes, updates) = std::sync::mpsc::sync_channel(1);
            let worker = thread::Builder::new()
                .name("phone-rtc".into())
                .spawn(move || {
                    let _ = target.receive(feed, &socket, remote, updates);
                    {
                        let mut queue = target.queue.lock().unwrap();
                        queue.invalidate();
                        queue.disconnected = true;
                        queue.requested = View::default();
                    }
                    target.notify();
                })?;
            *peer = Some(Peer {
                worker,
                changes,
                session,
                ip: remote.ip(),
            });
        }
        Ok(respond(&mut stream, "200 OK", "application/sdp", &sdp)?)
    }
}

/// Tracks remembered pairing and temporarily limits unsuccessful code submissions.
#[derive(Default)]
struct Attempts {
    /// Optional SHA-256 digest of the previously accepted session identifier.
    remembered: Option<[u8; 32]>,
    /// Number of failed code checks since success or cooldown reset.
    failed: u8,
    /// Deadline before another pairing code may be evaluated.
    unlock: Option<Instant>,
}

impl Attempts {
    /// Load an exact 32-byte remembered digest, treating missing or malformed data as unpaired.
    /// Pairing replaces the remembered tab identity. Keep the QR code and bearer out of persistent
    /// storage.
    fn load(path: &Path) -> Self {
        let remembered = std::fs::read(path).ok().and_then(|v| v.try_into().ok());
        Self {
            remembered,
            ..Self::default()
        }
    }
    /// Compare a supplied session’s digest with the remembered value.
    fn recognizes(&self, session: Option<u128>) -> bool {
        self.remembered.zip(session).is_some_and(|(saved, id)| {
            openssl::memcmp::eq(&saved, &openssl::sha::sha256(&id.to_be_bytes()))
        })
    }
    /// Replaces the remembered tab digest on pairing, clearing it for an absent session and
    /// updating memory only after a successful write.
    fn remember(&mut self, path: &Path, session: Option<u128>) -> Result<(), Error> {
        if self.recognizes(session) {
            return Ok(());
        }
        let hash = session.map(|id| openssl::sha::sha256(&id.to_be_bytes()));
        let mut file = std::fs::OpenOptions::new()
            .write(true)
            .create(true)
            .truncate(true)
            .mode(0o600)
            .custom_flags(libc::O_NOFOLLOW)
            .open(path)?;
        file.write_all(hash.as_ref().map_or(&[][..], |h| h.as_slice()))?;
        self.remembered = hash;
        Ok(())
    }
    /// Check the supplied code and suspend code checks for 60 seconds after five failed attempts.
    fn check(&mut self, supplied: Option<&str>, expected: &str, now: Instant) -> bool {
        if let Some(time) = self.unlock {
            if now < time {
                return false;
            }
            self.failed = 0;
            self.unlock = None;
        }
        if supplied.is_some_and(|s| {
            s.len() == expected.len() && openssl::memcmp::eq(s.as_bytes(), expected.as_bytes())
        }) {
            self.failed = 0;
            return true;
        }
        self.failed += 1;
        if self.failed >= 5 {
            self.unlock = Some(now + Duration::from_secs(60));
        }
        false
    }
}

#[test]
fn pairing_attempts_expire_and_preserve_leading_zeroes() {
    let code = "00004444";
    let now = Instant::now();
    let mut guard = Attempts::default();
    assert!(guard.check(Some(code), code, now));
    for _ in 0..5 {
        assert!(!guard.check(Some("4444"), code, now));
    }
    assert!(!guard.check(Some(code), code, now));
    assert!(guard.check(Some(code), code, now + Duration::from_secs(60)));
}

#[test]
fn serves_only_the_paired_video_endpoint_and_stops_with_an_idle_client() -> Result<(), Error> {
    use openssl::ssl::{SslConnector, SslMethod};
    use openssl::x509::X509;
    use std::os::unix::fs::MetadataExt;
    use str0m::media::{Direction, MediaKind};

    let mut random = [0; 8];
    openssl::rand::rand_bytes(&mut random)?;
    let dir = std::env::temp_dir().join(format!("mmltk-phone-{:x}", u64::from_ne_bytes(random)));
    let primary = Ipv4Addr::LOCALHOST;
    let alternate = Ipv4Addr::new(127, 0, 0, 2);
    let mut server = Server::bind_at(&dir, vec![primary, alternate], 0)?;
    let bound = server.listener.local_addr()?;
    assert!(bound.ip().is_unspecified());
    assert_eq!(server.media.local_addr()?, bound);
    let addr = SocketAddr::from((alternate, bound.port()));
    assert_eq!(server.origin, format!("https://{primary}:{}", bound.port()));
    server.code = "12345678".into();
    let certificate = server.certificate.clone();
    assert_eq!(dir.join("authority.pem").metadata()?.mode() & 0o777, 0o600);
    let (_, same) = certificates::for_addresses(&dir, &[Ipv4Addr::new(192, 168, 1, 2)])?;
    assert_eq!(certificate, same);

    let (receiver, _) = super::listen(server, super::tests::noop, 0)?;
    let plain = |request: &str, host: &str| -> Result<Vec<u8>, Error> {
        let mut stream = TcpStream::connect(addr)?;
        stream.set_read_timeout(Some(TIMEOUT))?;
        write!(stream, "{request} HTTP/1.1\r\nHost: {host}\r\n\r\n")?;
        let mut response = Vec::new();
        stream.read_to_end(&mut response)?;
        Ok(response)
    };
    let host = addr.to_string();
    let head = plain("HEAD /ca.cer", &host)?;
    assert!(head.starts_with(b"HTTP/1.1 200 OK\r\nContent-Type: application/x-x509-ca-cert\r\n"));
    assert!(head.ends_with(b"\r\n\r\n"));
    let response = plain("GET /ca.cer", &host)?;
    let downloaded = response.strip_prefix(head.as_slice()).unwrap();
    assert_eq!(downloaded, certificate);
    assert_eq!(
        receiver.fingerprint,
        openssl::sha::sha256(downloaded)
            .iter()
            .map(|b| format!("{b:02X}"))
            .collect::<String>()
    );
    for path in [
        "GET /phone",
        "POST /phone/offer",
        "GET /authority.pem",
        "POST /ca.cer",
    ] {
        assert!(plain(path, &host)?.starts_with(b"HTTP/1.1 404"));
    }
    assert!(plain("GET /ca.cer", "other")?.starts_with(b"HTTP/1.1 404"));

    // Trust exactly what the phone downloaded and verify the server by IP.
    let mut client = SslConnector::builder(SslMethod::tls_client())?;
    client
        .cert_store_mut()
        .add_cert(X509::from_der(downloaded)?)?;
    let client = client.build();
    let request_at = |addr: std::net::SocketAddr,
                      path: &str,
                      origin: &str,
                      code: &str,
                      extra: &str,
                      body: &str|
     -> Result<String, Error> {
        let socket = TcpStream::connect(addr)?;
        socket.set_read_timeout(Some(TIMEOUT))?;
        let mut tls = client.connect(&addr.ip().to_string(), socket)?;
        write!(
            tls,
            "{path} HTTP/1.1\r\nHost: {addr}\r\nOrigin: {origin}\r\nX-Pairing-Code: {code}\r\n{extra}Content-Length: {}\r\n\r\n{body}",
            body.len()
        )?;
        let mut response = String::new();
        tls.read_to_string(&mut response).map_err(|e| {
            format!(
                "{path} ({} bytes): {e} after {} response bytes",
                body.len(),
                response.len()
            )
        })?;
        Ok(response)
    };
    let request = |path: &str, origin: &str, code: &str, body: &str| {
        request_at(addr, path, origin, code, "", body)
    };
    let advertised = SocketAddr::from((primary, bound.port()));
    assert!(request_at(advertised, "GET /phone", "", "", "", "")?.ends_with(PAGE));
    let page = request("GET /phone", "", "", "")?;
    assert!(page.ends_with(PAGE));
    assert!(!page.contains("12345678"));
    assert!(request("GET /authority.pem", "", "", "")?.starts_with("HTTP/1.1 404"));
    assert!(request("HEAD /ca.cer", "", "", "")?.as_bytes() == head);
    assert!(request("GET /ca", "", "", "")?.starts_with("HTTP/1.1 404"));
    let origin = format!("https://{addr}");
    let post = "POST /phone/offer";
    assert!(request(post, "https://other", "12345678", "")?.starts_with("HTTP/1.1 403"));
    assert!(request(post, &origin, "12345677", "invalid code")?.starts_with("HTTP/1.1 403"));
    assert!(request(post, &origin, "12345678", "invalid")?.starts_with("HTTP/1.1 422"));
    let mut rtc = str0m::Rtc::new(Instant::now());
    let mut change = rtc.sdp_api();
    change.add_media(MediaKind::Video, Direction::SendOnly, None, None, None);
    let (offer, _) = change.apply().unwrap();
    let offer = offer.to_sdp_string();
    let tab = "X-Phone-Session: 0123456789abcdef0123456789abcdef\r\n";
    let sdp = request_at(addr, post, &origin, "12345678", tab, &offer)?;
    assert!(sdp.starts_with("HTTP/1.1 200 OK\r\nContent-Type: application/sdp\r\n"));
    assert!(sdp.contains("a=recvonly"));
    assert!(sdp.contains(&format!(" {alternate} {} typ host", bound.port())));
    let crop = format!("{tab}X-Camera-View: 1280,720,200,100,432,432\r\n");
    let replacement = request_at(addr, post, &origin, "12345678", &crop, &offer)?;
    assert!(replacement.starts_with("HTTP/1.1 200 OK\r\nContent-Type: application/sdp\r\n"));
    assert!(replacement.contains("a=recvonly"));
    assert!(request(post, &origin, "12345678", &offer)?.starts_with("HTTP/1.1 409"));
    let _idle = TcpStream::connect(addr)?;
    let now = Instant::now();
    // SAFETY: ownership transfers to the same teardown used by the Live worker.
    unsafe { super::mmltk_phone_close(Box::into_raw(Box::new(receiver))) };
    assert!(now.elapsed() < TIMEOUT);
    assert!(TcpStream::connect(addr).is_err());
    // Reopen with a different code. Only the previously paired tab can resume.
    let mut fresh = Server::bind_at(&dir, vec![primary], 0)?;
    fresh.code = "87654321".into();
    let addr = SocketAddr::from((primary, fresh.listener.local_addr()?.port()));
    let origin = fresh.origin.clone();
    let (receiver, _) = super::listen(fresh, super::tests::noop, 0)?;
    assert!(request_at(addr, post, &origin, "12345678", "", &offer)?.starts_with("HTTP/1.1 403"));
    assert!(request_at(addr, post, &origin, "12345678", tab, &offer)?.contains("a=recvonly"));
    unsafe { super::mmltk_phone_close(Box::into_raw(Box::new(receiver))) };
    std::fs::remove_dir_all(&dir)?;
    Ok(())
}
