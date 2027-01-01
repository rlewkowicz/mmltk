use super::Error;
use std::ffi::CStr;
use std::net::{Ipv4Addr, SocketAddr, UdpSocket};
use std::os::fd::AsRawFd;
use std::path::Path;

/// Selects the lowest-metric default IPv4 interface from local Linux routes without contacting an
/// external service.
fn preferred_interface(routes: &str) -> Option<&str> {
    routes
        .lines()
        .filter_map(|line| {
            let mut fields = line.split_ascii_whitespace();
            let name = fields.next()?;
            if fields.next()? != "00000000" {
                return None;
            }
            let metric = fields.nth(4)?.parse::<u32>().ok()?;
            Some((metric, name))
        })
        .min()
        .map(|(_, name)| name)
}

/// Favors a forwarding host's address ending in one, then a physical device and the default route.
/// Only local addresses are ranked and each remains usable.
fn priority(ip: Ipv4Addr, forwarding: bool, physical: bool, default: bool) -> (bool, bool, bool) {
    (forwarding && ip.octets()[3] == 1, physical, default)
}

/// Lists eligible private IPv4 addresses once each, preferring running links and excluding
/// loopback, point-to-point and recognized container links.
pub(super) fn addresses() -> Result<Vec<Ipv4Addr>, Error> {
    let routes = std::fs::read_to_string("/proc/net/route").unwrap_or_default();
    let preferred = preferred_interface(&routes);
    let forwarding =
        std::fs::read_to_string("/proc/sys/net/ipv4/ip_forward").is_ok_and(|s| s.trim() == "1");
    let mut head = std::ptr::null_mut();
    // SAFETY: getifaddrs owns a null-terminated list. Only AF_INET records
    // are read as sockaddr_in, and no borrowed pointer escapes this block.
    let mut candidates = Vec::new();
    unsafe {
        if libc::getifaddrs(&mut head) != 0 {
            return Err(std::io::Error::last_os_error().into());
        }
        let mut cursor = head;
        while !cursor.is_null() {
            let interface = &*cursor;
            cursor = interface.ifa_next;
            let flags = interface.ifa_flags as i32;
            let addr = interface.ifa_addr;
            if addr.is_null()
                || (*addr).sa_family as i32 != libc::AF_INET
                || flags & (libc::IFF_LOOPBACK | libc::IFF_POINTOPOINT) != 0
                || flags & libc::IFF_UP == 0
            {
                continue;
            }
            let ip = Ipv4Addr::from(
                (*addr.cast::<libc::sockaddr_in>())
                    .sin_addr
                    .s_addr
                    .to_ne_bytes(),
            );
            if !ip.is_private() {
                continue;
            }
            let name = CStr::from_ptr(interface.ifa_name).to_string_lossy();
            if ["docker", "veth", "virbr"]
                .iter()
                .any(|s| name.starts_with(s))
                || name
                    .strip_prefix("br-")
                    .is_some_and(|id| id.len() == 12 && id.bytes().all(|c| c.is_ascii_hexdigit()))
            {
                continue;
            }
            let physical = Path::new("/sys/class/net")
                .join(name.as_ref())
                .join("device")
                .exists();
            let active = flags & libc::IFF_RUNNING != 0;
            let rank = priority(ip, forwarding, physical, preferred == Some(name.as_ref()));
            candidates.push((std::cmp::Reverse((active, rank)), ip));
        }
        libc::freeifaddrs(head);
    }
    candidates.sort_unstable();
    let mut addresses = Vec::new();
    for (_, ip) in candidates {
        if !addresses.contains(&ip) {
            addresses.push(ip);
        }
    }
    Ok(addresses)
}

/// Sends a WebRTC datagram from the advertised local IPv4 address even on an alias, failing for
/// other address families.
pub(super) fn send(socket: &UdpSocket, packet: &str0m::net::Transmit) -> Result<(), Error> {
    let (SocketAddr::V4(src), SocketAddr::V4(dst)) = (packet.source, packet.destination) else {
        return Err("Phone requires IPv4".into());
    };
    let address = |ip: &Ipv4Addr| libc::in_addr {
        s_addr: u32::from_ne_bytes(ip.octets()),
    };
    let mut target = libc::sockaddr_in {
        sin_family: libc::AF_INET as _,
        sin_port: dst.port().to_be(),
        sin_addr: address(dst.ip()),
        sin_zero: [0; 8],
    };
    let mut data = libc::iovec {
        iov_base: packet.contents.as_ptr().cast_mut().cast(),
        iov_len: packet.contents.len(),
    };
    /// In-memory ancillary message selecting the source address of one datagram.
    #[repr(C)]
    struct Control {
        /// Socket control header identifying an IPv4 packet-information request.
        header: libc::cmsghdr,
        /// Per-packet source address supplied to the kernel.
        info: libc::in_pktinfo,
    }
    // SAFETY: Control is aligned for a single Linux IP_PKTINFO message.
    // All buffers outlive sendmsg, which only reads them.
    unsafe {
        let mut control: Control = std::mem::zeroed();
        control.header.cmsg_level = libc::IPPROTO_IP;
        control.header.cmsg_type = libc::IP_PKTINFO;
        control.header.cmsg_len = libc::CMSG_LEN(size_of::<libc::in_pktinfo>() as _) as _;
        control.info.ipi_spec_dst = address(src.ip());
        let mut msg: libc::msghdr = std::mem::zeroed();
        msg.msg_name = std::ptr::from_mut(&mut target).cast();
        msg.msg_namelen = size_of_val(&target) as _;
        msg.msg_iov = &mut data;
        msg.msg_iovlen = 1;
        msg.msg_control = std::ptr::from_mut(&mut control).cast();
        msg.msg_controllen = size_of_val(&control);
        if libc::sendmsg(socket.as_raw_fd(), &msg, 0) < 0 {
            return Err(std::io::Error::last_os_error().into());
        }
    }
    Ok(())
}

#[test]
fn gateway_qr_prefers_its_lan_over_its_private_uplink() {
    let lan = Ipv4Addr::new(192, 168, 44, 1);
    let uplink = Ipv4Addr::new(10, 0, 0, 12);
    assert!(priority(lan, true, false, false) > priority(uplink, true, true, true));
    assert!(priority(lan, false, false, false) < priority(uplink, false, true, true));
}

#[test]
fn prefers_the_lowest_metric_default_route() {
    let routes = "Iface Destination Gateway Flags RefCnt Use Metric Mask\n\
        eth0 00000000 00000000 0003 0 0 600 00000000\n\
        wlan0 00000000 00000000 0003 0 0 100 00000000\n\
        docker0 000011AC 00000000 0001 0 0 0 0000FFFF";
    assert_eq!(preferred_interface(routes), Some("wlan0"));
    assert_eq!(preferred_interface(""), None);
}
