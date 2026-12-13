// Copyright (c) OpenMOQ contributors.
// This source code is licensed under the Apache 2.0 license found in the
// LICENSE file in the root directory of this source tree.

//! The fq check of `txtime: auto`: kernel release only if every up, non-loopback device that
//! carries a unicast route has root `fq`, or root `mq` whose children are all `fq`, and there is at
//! least one such device. Loopback is ignored: the kernel ignores stamps there, and its traffic is
//! ACKs and control.
//!
//! The check reads the calling thread's network namespace with three rtnetlink dumps (routes of
//! both IP families, then devices, then qdiscs) over a NETLINK_ROUTE socket of its own; none
//! needs a privilege. It runs once per worker start, on the host thread. A dump the kernel marks
//! inconsistent (NLM_F_DUMP_INTR: its table changed while it ran) is never used: the tables are
//! read again, up to `TABLE_READS` times in all, and kernel release stays off if none is clean.
//!
//! It parses the few attributes it reads itself, so a read-only dump adds no netlink dependency.

use std::collections::BTreeSet;
use std::io;
use std::os::fd::AsRawFd;
use std::os::fd::FromRawFd;
use std::os::fd::OwnedFd;

/// A unicast route's egress device, as the route dump gives it.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
enum RouteDev {
    /// The device's interface index (RTA_OIF, or one hop of RTA_MULTIPATH).
    Index(u32),
    /// The id of the nexthop object that holds the device (RTA_NH_ID, no RTA_OIF).
    Nexthop(u32),
}

/// A network device (RTM_NEWLINK).
#[derive(Clone, Debug)]
struct Link {
    index: u32,
    name: String,
    up: bool,
    loopback: bool,
}

/// A qdisc (RTM_NEWQDISC).
#[derive(Clone, Debug)]
struct Qdisc {
    ifindex: u32,
    handle: u32,
    parent: u32,
    kind: String,
}

/// What the three dumps found.
#[derive(Debug, Default)]
struct Tables {
    routes: Vec<RouteDev>,
    links: Vec<Link>,
    qdiscs: Vec<Qdisc>,
}

/// `TC_H_ROOT`: the parent of a device's root qdisc.
const TC_H_ROOT: u32 = 0xFFFF_FFFF;
/// `RTA_NH_ID`: a route's nexthop object (Linux 5.3), which the libc crate does not name.
const RTA_NH_ID: u16 = 30;
/// The attribute type bits, without NLA_F_NESTED and NLA_F_NET_BYTEORDER.
const NLA_TYPE_MASK: u16 = 0x3FFF;
/// `struct nlmsghdr`, `struct rtmsg`, `struct ifinfomsg`, `struct tcmsg` and `struct rtnexthop`.
const NLMSG_HDRLEN: usize = 16;
const RTMSG_LEN: usize = 12;
const IFINFOMSG_LEN: usize = 16;
const TCMSG_LEN: usize = 20;
const RTNH_LEN: usize = 8;
/// Holds any dump message: the kernel sizes a dump's buffers to at most 32 KiB.
const RECV_BUFFER: usize = 64 << 10;
/// Reads of the tables, in all, while their dumps come back marked inconsistent.
const TABLE_READS: usize = 3;

/// Whether `txtime: auto` may turn kernel release on in the calling thread's network namespace:
/// `Err` holds the one line to log at WARN, naming every device that stops it and what it has.
pub fn routed_devices_have_fq() -> Result<(), String> {
    let tables = read_consistent(read_tables).map_err(|error| {
        format!("{OFF}: the routes, devices and qdiscs could not be read over rtnetlink: {error}")
    })?;
    evaluate(&tables)
}

const OFF: &str = "txtime auto: kernel release stays off (userspace pacing instead)";

fn evaluate(tables: &Tables) -> Result<(), String> {
    let (mut routed, mut nexthops) = (BTreeSet::new(), BTreeSet::new());
    for route in &tables.routes {
        match *route {
            RouteDev::Index(index) => routed.insert(index),
            RouteDev::Nexthop(id) => nexthops.insert(id),
        };
    }
    let mut problems: Vec<String> = nexthops
        .into_iter()
        .map(|id| format!("a route uses nexthop object {id}, whose device is not checked"))
        .collect();
    let mut checked = 0;
    for index in routed {
        let Some(link) = tables.links.iter().find(|link| link.index == index) else {
            problems.push(format!("routed device index {index} is not listed"));
            continue;
        };
        if !link.up || link.loopback {
            continue;
        }
        checked += 1;
        if let Err(found) = root_is_fq(tables, index) {
            problems.push(format!("{} has {found}", link.name));
        }
    }
    if problems.is_empty() && checked == 0 {
        problems.push("no up, non-loopback device carries a route".to_string());
    }
    if problems.is_empty() {
        Ok(())
    } else {
        Err(format!(
            "{OFF}: it needs root fq, or mq with fq children, on every up non-loopback device \
             that carries a route, and {}",
            problems.join("; ")
        ))
    }
}

/// Whether device `ifindex`'s root qdisc is fq, or mq with only fq children; else what it has.
fn root_is_fq(tables: &Tables, ifindex: u32) -> Result<(), String> {
    let on_device = || tables.qdiscs.iter().filter(move |q| q.ifindex == ifindex);
    let root = on_device()
        .find(|q| q.parent == TC_H_ROOT)
        .ok_or_else(|| "no root qdisc".to_string())?;
    match root.kind.as_str() {
        "fq" => Ok(()),
        "mq" => {
            // mq's classes, one per transmit queue, are numbered under mq's own major.
            let children: BTreeSet<&str> = on_device()
                .filter(|q| q.parent != TC_H_ROOT && q.parent >> 16 == root.handle >> 16)
                .map(|q| q.kind.as_str())
                .collect();
            if children.is_empty() {
                Err("mq with no children".to_string())
            } else if children.iter().all(|kind| *kind == "fq") {
                Ok(())
            } else {
                Err(format!(
                    "mq with {} children",
                    children.into_iter().collect::<Vec<_>>().join(" and ")
                ))
            }
        }
        other => Err(other.to_string()),
    }
}

/// `read`, repeated while it fails with a dump marked inconsistent, at most `TABLE_READS` times.
fn read_consistent(mut read: impl FnMut() -> io::Result<Tables>) -> io::Result<Tables> {
    let mut reads = 1;
    loop {
        match read() {
            Err(error) if error.kind() == io::ErrorKind::Interrupted && reads < TABLE_READS => {
                reads += 1;
            }
            result => return result,
        }
    }
}

fn read_tables() -> io::Result<Tables> {
    let mut netlink = Netlink::open()?;
    let mut tables = Tables::default();
    for family in [libc::AF_INET, libc::AF_INET6] {
        let mut request = [0; RTMSG_LEN];
        request[0] = family as u8;
        netlink.dump(libc::RTM_GETROUTE, &request, |kind, body| {
            if kind == libc::RTM_NEWROUTE {
                parse_route(body, &mut tables.routes);
            }
        })?;
    }
    netlink.dump(libc::RTM_GETLINK, &[0; IFINFOMSG_LEN], |kind, body| {
        if kind == libc::RTM_NEWLINK {
            tables.links.extend(parse_link(body));
        }
    })?;
    netlink.dump(libc::RTM_GETQDISC, &[0; TCMSG_LEN], |kind, body| {
        if kind == libc::RTM_NEWQDISC {
            tables.qdiscs.extend(parse_qdisc(body));
        }
    })?;
    Ok(tables)
}

/// Adds the egress devices of a route message to `out`: none unless it is an IPv4 or IPv6
/// unicast route (local, broadcast, multicast, unreachable and the like egress nowhere).
fn parse_route(body: &[u8], out: &mut Vec<RouteDev>) {
    // struct rtmsg: family, dst_len, src_len, tos, table, protocol, scope, type, u32 flags.
    let (Some(&family), Some(&kind), Some(attrs)) =
        (body.first(), body.get(7), body.get(RTMSG_LEN..))
    else {
        return;
    };
    let family = i32::from(family);
    if !(family == libc::AF_INET || family == libc::AF_INET6) || kind != libc::RTN_UNICAST {
        return;
    }
    let start = out.len();
    let mut nexthop = None;
    for (kind, payload) in attributes(attrs) {
        match kind {
            libc::RTA_OIF => {
                out.extend(u32_at(payload, 0).filter(|i| *i != 0).map(RouteDev::Index))
            }
            libc::RTA_MULTIPATH => {
                // struct rtnexthop: u16 len, u8 flags, u8 hops, i32 ifindex, then attributes.
                let mut hops = payload;
                while let Some(len) = u16_at(hops, 0)
                    .map(usize::from)
                    .filter(|len| (RTNH_LEN..=hops.len()).contains(len))
                {
                    out.extend(u32_at(hops, 4).filter(|i| *i != 0).map(RouteDev::Index));
                    hops = &hops[align(len).min(hops.len())..];
                }
            }
            RTA_NH_ID => nexthop = u32_at(payload, 0),
            _ => {}
        }
    }
    if out.len() == start {
        out.extend(nexthop.map(RouteDev::Nexthop));
    }
}

/// A link message's device. struct ifinfomsg: u8 family, u8 pad, u16 type, i32 index, u32 flags,
/// u32 change.
fn parse_link(body: &[u8]) -> Option<Link> {
    let index = u32_at(body, 4)?;
    let flags = u32_at(body, 8)?;
    let name = attributes(body.get(IFINFOMSG_LEN..)?)
        .find(|(kind, _)| *kind == libc::IFLA_IFNAME)
        .map_or_else(|| format!("index {index}"), |(_, name)| c_string(name));
    Some(Link {
        index,
        name,
        up: flags & libc::IFF_UP as u32 != 0,
        loopback: flags & libc::IFF_LOOPBACK as u32 != 0,
    })
}

/// A qdisc message's qdisc. struct tcmsg: u8 family, u8 and u16 pads, i32 ifindex, u32 handle,
/// u32 parent, u32 info.
fn parse_qdisc(body: &[u8]) -> Option<Qdisc> {
    let kind = attributes(body.get(TCMSG_LEN..)?)
        .find(|(kind, _)| *kind == libc::TCA_KIND)
        .map(|(_, kind)| c_string(kind))?;
    Some(Qdisc {
        ifindex: u32_at(body, 4)?,
        handle: u32_at(body, 8)?,
        parent: u32_at(body, 12)?,
        kind,
    })
}

/// The (type, payload) attributes in `bytes`, up to the first malformed one.
fn attributes(mut bytes: &[u8]) -> impl Iterator<Item = (u16, &[u8])> {
    std::iter::from_fn(move || {
        let len = usize::from(u16_at(bytes, 0)?);
        let kind = u16_at(bytes, 2)? & NLA_TYPE_MASK;
        let payload = bytes.get(4..len)?;
        bytes = &bytes[align(len).min(bytes.len())..];
        Some((kind, payload))
    })
}

fn align(len: usize) -> usize {
    len.next_multiple_of(4)
}

fn u16_at(bytes: &[u8], at: usize) -> Option<u16> {
    Some(u16::from_ne_bytes(bytes.get(at..at + 2)?.try_into().ok()?))
}

fn u32_at(bytes: &[u8], at: usize) -> Option<u32> {
    Some(u32::from_ne_bytes(bytes.get(at..at + 4)?.try_into().ok()?))
}

/// A NUL-terminated name.
fn c_string(bytes: &[u8]) -> String {
    let end = bytes.iter().position(|b| *b == 0).unwrap_or(bytes.len());
    String::from_utf8_lossy(&bytes[..end]).into_owned()
}

/// A NETLINK_ROUTE socket.
struct Netlink {
    fd: OwnedFd,
    seq: u32,
}

impl Netlink {
    fn open() -> io::Result<Self> {
        // SAFETY: socket(2) takes no pointers.
        let fd = unsafe {
            libc::socket(
                libc::AF_NETLINK,
                libc::SOCK_RAW | libc::SOCK_CLOEXEC,
                libc::NETLINK_ROUTE,
            )
        };
        if fd < 0 {
            return Err(io::Error::last_os_error());
        }
        // SAFETY: `fd` is a descriptor socket(2) just opened, which nothing else owns.
        let fd = unsafe { OwnedFd::from_raw_fd(fd) };
        Ok(Self { fd, seq: 0 })
    }

    /// Asks the kernel for a dump of `kind` with `request` (the request's fixed header) and passes
    /// the type and body of every message of the answer to `each`, until the dump is done.
    fn dump(
        &mut self,
        kind: u16,
        request: &[u8],
        mut each: impl FnMut(u16, &[u8]),
    ) -> io::Result<()> {
        self.seq += 1;
        let len = NLMSG_HDRLEN + request.len();
        let mut message = Vec::with_capacity(len);
        message.extend_from_slice(&(len as u32).to_ne_bytes());
        message.extend_from_slice(&kind.to_ne_bytes());
        message.extend_from_slice(&((libc::NLM_F_REQUEST | libc::NLM_F_DUMP) as u16).to_ne_bytes());
        message.extend_from_slice(&self.seq.to_ne_bytes());
        message.extend_from_slice(&0u32.to_ne_bytes());
        message.extend_from_slice(request);
        // SAFETY: send(2) reads `message.len()` bytes of `message`, which outlives the call; an
        // unconnected netlink socket sends to the kernel.
        let sent = unsafe { libc::send(self.fd.as_raw_fd(), message.as_ptr().cast(), len, 0) };
        if sent < 0 {
            return Err(io::Error::last_os_error());
        }
        let mut answer = Answer::new(self.seq);
        let mut buffer = vec![0u8; RECV_BUFFER];
        loop {
            // SAFETY: recv(2) writes at most `buffer.len()` bytes into `buffer`, which outlives
            // the call.
            let got = unsafe {
                libc::recv(
                    self.fd.as_raw_fd(),
                    buffer.as_mut_ptr().cast(),
                    buffer.len(),
                    0,
                )
            };
            if got < 0 {
                let error = io::Error::last_os_error();
                if error.kind() == io::ErrorKind::Interrupted {
                    continue;
                }
                return Err(error);
            }
            if answer.read(&buffer[..got as usize], &mut each)? {
                return Ok(());
            }
        }
    }
}

/// The answer to one dump request, read one received buffer at a time.
struct Answer {
    seq: u32,
    /// A message of the answer carried NLM_F_DUMP_INTR.
    interrupted: bool,
}

impl Answer {
    fn new(seq: u32) -> Self {
        Self {
            seq,
            interrupted: false,
        }
    }

    /// Passes the type and body of every message of the dump in `bytes` (one received buffer) to
    /// `each`, skipping messages of other requests; `Ok(true)` once the dump is done. A dump marked
    /// inconsistent anywhere fails at its end with `ErrorKind::Interrupted`.
    fn read(&mut self, bytes: &[u8], each: &mut impl FnMut(u16, &[u8])) -> io::Result<bool> {
        let mut rest = bytes;
        while !rest.is_empty() {
            let len = u32_at(rest, 0)
                .map(|len| len as usize)
                .filter(|len| (NLMSG_HDRLEN..=rest.len()).contains(len))
                .ok_or_else(|| invalid("a truncated rtnetlink message"))?;
            let (kind, flags) = (u16_at(rest, 4).unwrap_or(0), u16_at(rest, 6).unwrap_or(0));
            let seq = u32_at(rest, 8).unwrap_or(0);
            let body = &rest[NLMSG_HDRLEN..len];
            rest = &rest[align(len).min(rest.len())..];
            if seq != self.seq {
                continue;
            }
            self.interrupted |= flags & libc::NLM_F_DUMP_INTR as u16 != 0;
            // NLMSG_DONE and NLMSG_ERROR lead with an errno, negated; 0 is none.
            let errno = || match u32_at(body, 0).map(|code| code as i32) {
                Some(0) => Ok(()),
                Some(code) if code < 0 => Err(io::Error::from_raw_os_error(-code)),
                _ => Err(invalid("a malformed rtnetlink status")),
            };
            match i32::from(kind) {
                libc::NLMSG_DONE => {
                    errno()?;
                    if self.interrupted {
                        return Err(io::Error::new(
                            io::ErrorKind::Interrupted,
                            "a dump was marked inconsistent (NLM_F_DUMP_INTR): its table changed \
                             while it ran",
                        ));
                    }
                    return Ok(true);
                }
                libc::NLMSG_ERROR => errno()?,
                libc::NLMSG_NOOP => {}
                _ => each(kind, body),
            }
        }
        Ok(false)
    }
}

fn invalid(what: &str) -> io::Error {
    io::Error::new(io::ErrorKind::InvalidData, what.to_string())
}

#[cfg(test)]
mod tests {
    use super::*;

    const LO: u32 = 1;
    const ETH0: u32 = 2;
    const ETH1: u32 = 3;

    fn link(index: u32, name: &str, up: bool, loopback: bool) -> Link {
        Link {
            index,
            name: name.to_string(),
            up,
            loopback,
        }
    }

    fn qdisc(ifindex: u32, handle: u32, parent: u32, kind: &str) -> Qdisc {
        Qdisc {
            ifindex,
            handle,
            parent,
            kind: kind.to_string(),
        }
    }

    /// lo (up, loopback, root noqueue) and eth0 (up) with routes on both, eth0's root `eth0_root`.
    fn one_device(eth0_root: &str) -> Tables {
        Tables {
            routes: vec![RouteDev::Index(LO), RouteDev::Index(ETH0)],
            links: vec![link(LO, "lo", true, true), link(ETH0, "eth0", true, false)],
            qdiscs: vec![
                qdisc(LO, 0, TC_H_ROOT, "noqueue"),
                qdisc(ETH0, 0x8001_0000, TC_H_ROOT, eth0_root),
            ],
        }
    }

    /// The single line `evaluate` refuses with.
    fn refused(tables: &Tables) -> String {
        let line = evaluate(tables).expect_err("kernel release stays off");
        assert!(!line.contains('\n'), "one line: {line:?}");
        line
    }

    #[test]
    fn root_fq_on_the_only_routed_device_allows_kernel_release() {
        assert_eq!(evaluate(&one_device("fq")), Ok(()));
    }

    #[test]
    fn root_fq_codel_refuses_with_one_line_naming_the_device_and_its_qdisc() {
        let line = refused(&one_device("fq_codel"));
        assert!(line.contains("eth0 has fq_codel"), "{line}");
    }

    #[test]
    fn mq_with_only_fq_children_allows_kernel_release_and_ingress_is_not_a_child() {
        let mut tables = one_device("mq");
        tables.qdiscs.extend([
            qdisc(ETH0, 0x8002_0000, 0x8001_0001, "fq"),
            qdisc(ETH0, 0x8003_0000, 0x8001_0002, "fq"),
            qdisc(ETH0, 0xFFFF_0000, 0xFFFF_FFF1, "clsact"),
        ]);
        assert_eq!(evaluate(&tables), Ok(()));
    }

    #[test]
    fn mq_with_a_child_other_than_fq_or_with_no_children_refuses() {
        let mut tables = one_device("mq");
        tables.qdiscs.extend([
            qdisc(ETH0, 0, 0x8001_0001, "fq"),
            qdisc(ETH0, 0, 0x8001_0002, "pfifo_fast"),
        ]);
        let line = refused(&tables);
        assert!(
            line.contains("eth0 has mq") && line.contains("pfifo_fast"),
            "{line}"
        );
        let line = refused(&one_device("mq"));
        assert!(line.contains("eth0 has mq with no children"), "{line}");
    }

    #[test]
    fn loopback_and_down_devices_are_ignored() {
        let mut tables = one_device("fq");
        tables.routes.push(RouteDev::Index(ETH1));
        tables.links.push(link(ETH1, "eth1", false, false));
        tables.qdiscs.push(qdisc(ETH1, 0, TC_H_ROOT, "fq_codel"));
        assert_eq!(evaluate(&tables), Ok(()));
    }

    #[test]
    fn with_no_up_non_loopback_routed_device_kernel_release_stays_off() {
        let mut tables = one_device("fq");
        tables.routes.retain(|route| *route == RouteDev::Index(LO));
        let line = refused(&tables);
        assert!(
            line.contains("no up, non-loopback device carries a route"),
            "{line}"
        );
    }

    #[test]
    fn every_refused_device_is_named_on_the_one_line() {
        let mut tables = one_device("fq_codel");
        tables.routes.push(RouteDev::Index(ETH1));
        tables.links.push(link(ETH1, "eth1", true, false));
        tables.qdiscs.push(qdisc(ETH1, 0, TC_H_ROOT, "noqueue"));
        let line = refused(&tables);
        assert!(
            line.contains("eth0 has fq_codel") && line.contains("eth1 has noqueue"),
            "{line}"
        );
    }

    #[test]
    fn a_device_the_crate_cannot_check_refuses() {
        let mut tables = one_device("fq");
        tables.routes.extend([
            RouteDev::Nexthop(7),
            RouteDev::Index(LO),
            RouteDev::Nexthop(7),
        ]);
        let line = refused(&tables);
        assert_eq!(line.matches("nexthop object 7").count(), 1, "{line}");

        let mut tables = one_device("fq");
        tables.routes.push(RouteDev::Index(9));
        assert!(refused(&tables).contains("index 9"));

        let mut tables = one_device("fq");
        tables.qdiscs.retain(|q| q.ifindex != ETH0);
        assert!(refused(&tables).contains("eth0 has no root qdisc"));
    }

    /// An rtnetlink attribute: length, type, payload, padded to 4 bytes.
    fn attr(kind: u16, payload: &[u8]) -> Vec<u8> {
        let mut out = Vec::new();
        out.extend_from_slice(&u16::try_from(4 + payload.len()).unwrap().to_ne_bytes());
        out.extend_from_slice(&kind.to_ne_bytes());
        out.extend_from_slice(payload);
        out.resize(out.len().next_multiple_of(4), 0);
        out
    }

    /// A route message body: `struct rtmsg` of `family` and `kind`, then `attrs`.
    fn route(family: i32, kind: u8, attrs: &[&[u8]]) -> Vec<u8> {
        let mut out = vec![
            u8::try_from(family).unwrap(),
            24,
            0,
            0,
            254,
            2,
            0,
            kind,
            0,
            0,
            0,
            0,
        ];
        for a in attrs {
            out.extend_from_slice(a);
        }
        out
    }

    /// One hop of RTA_MULTIPATH: `struct rtnexthop` on `ifindex`, no attributes.
    fn hop(ifindex: u32) -> Vec<u8> {
        let mut out = 8u16.to_ne_bytes().to_vec();
        out.extend_from_slice(&[0, 0]);
        out.extend_from_slice(&ifindex.to_ne_bytes());
        out
    }

    #[test]
    fn a_route_names_its_device_its_multipath_hops_or_its_nexthop_object() {
        let mut routes = Vec::new();
        let oif = attr(libc::RTA_OIF, &ETH0.to_ne_bytes());
        parse_route(
            &route(libc::AF_INET, libc::RTN_UNICAST, &[&oif]),
            &mut routes,
        );
        let multipath = attr(libc::RTA_MULTIPATH, &[hop(ETH0), hop(ETH1)].concat());
        parse_route(
            &route(libc::AF_INET6, libc::RTN_UNICAST, &[&multipath]),
            &mut routes,
        );
        let nexthop = attr(RTA_NH_ID, &7u32.to_ne_bytes());
        parse_route(
            &route(libc::AF_INET, libc::RTN_UNICAST, &[&nexthop]),
            &mut routes,
        );
        assert_eq!(
            routes,
            [
                RouteDev::Index(ETH0),
                RouteDev::Index(ETH0),
                RouteDev::Index(ETH1),
                RouteDev::Nexthop(7)
            ]
        );
        // Local, broadcast and multicast routes, and other families, carry no egress device.
        routes.clear();
        parse_route(&route(libc::AF_INET, libc::RTN_LOCAL, &[&oif]), &mut routes);
        parse_route(
            &route(libc::AF_INET, libc::RTN_BROADCAST, &[&oif]),
            &mut routes,
        );
        parse_route(
            &route(libc::AF_INET6, libc::RTN_MULTICAST, &[&oif]),
            &mut routes,
        );
        parse_route(
            &route(libc::AF_MPLS, libc::RTN_UNICAST, &[&oif]),
            &mut routes,
        );
        assert_eq!(routes, []);
    }

    const SEQ: u32 = 5;

    /// A netlink message: `struct nlmsghdr` of `kind`, `flags` and `seq`, then `body`, padded.
    fn message(kind: u16, flags: i32, seq: u32, body: &[u8]) -> Vec<u8> {
        let mut out = Vec::new();
        out.extend_from_slice(&((NLMSG_HDRLEN + body.len()) as u32).to_ne_bytes());
        out.extend_from_slice(&kind.to_ne_bytes());
        out.extend_from_slice(&(flags as u16).to_ne_bytes());
        out.extend_from_slice(&seq.to_ne_bytes());
        out.extend_from_slice(&0u32.to_ne_bytes());
        out.extend_from_slice(body);
        out.resize(out.len().next_multiple_of(4), 0);
        out
    }

    /// NLMSG_DONE of dump `seq` with `flags` and status 0 (no error).
    fn done(flags: i32, seq: u32) -> Vec<u8> {
        message(libc::NLMSG_DONE as u16, flags, seq, &0i32.to_ne_bytes())
    }

    /// Feeds received buffers to one `Answer` of dump `SEQ` until it is done or fails: what it
    /// returned last, and how many messages it passed on.
    fn answer(buffers: &[Vec<u8>]) -> (io::Result<bool>, usize) {
        let (mut answer, mut passed) = (Answer::new(SEQ), 0);
        let mut result = Ok(false);
        for buffer in buffers {
            result = answer.read(buffer, &mut |_, _| passed += 1);
            if !matches!(result, Ok(false)) {
                break;
            }
        }
        (result, passed)
    }

    fn is_interrupted(result: &io::Result<bool>) -> bool {
        matches!(result, Err(error) if error.kind() == io::ErrorKind::Interrupted)
    }

    /// The kernel marks a dump whose table changed while it ran with NLM_F_DUMP_INTR, on the
    /// message where it saw the change (NLMSG_DONE included), and still ends it with status 0.
    #[test]
    fn a_dump_marked_interrupted_by_a_concurrent_change_is_refused() {
        let (multi, intr) = (libc::NLM_F_MULTI, libc::NLM_F_MULTI | libc::NLM_F_DUMP_INTR);
        let link = message(libc::RTM_NEWLINK, multi, SEQ, &[0; IFINFOMSG_LEN]);

        let (result, passed) = answer(&[[link.clone(), done(multi, SEQ)].concat()]);
        assert_eq!(
            (result.ok(), passed),
            (Some(true), 1),
            "a clean dump is done"
        );

        let (result, _) = answer(&[[link.clone(), done(intr, SEQ)].concat()]);
        assert!(is_interrupted(&result), "marked on DONE: {result:?}");

        let marked = message(libc::RTM_NEWLINK, intr, SEQ, &[0; IFINFOMSG_LEN]);
        let (result, _) = answer(&[marked, done(multi, SEQ)]);
        assert!(
            is_interrupted(&result),
            "marked on a message before DONE: {result:?}"
        );

        // A marked message of an earlier request does not count against this dump.
        let stale = message(libc::RTM_NEWLINK, intr, SEQ - 1, &[0; IFINFOMSG_LEN]);
        let (result, passed) = answer(&[[stale, link, done(multi, SEQ)].concat()]);
        assert_eq!(
            (result.ok(), passed),
            (Some(true), 1),
            "a stale mark is skipped"
        );
    }

    /// A read cut short by a concurrent change is retried with fresh dumps, up to three reads in
    /// all; other errors are not retried.
    #[test]
    fn an_interrupted_read_is_retried_with_fresh_dumps_up_to_three_times() {
        let interrupted = || io::Error::new(io::ErrorKind::Interrupted, "interrupted");
        let mut reads = 0;
        let tables = read_consistent(|| {
            reads += 1;
            if reads < 3 {
                Err(interrupted())
            } else {
                Ok(one_device("fq"))
            }
        });
        assert_eq!(tables.map(|tables| evaluate(&tables)).ok(), Some(Ok(())));
        assert_eq!(reads, 3);

        reads = 0;
        let error = read_consistent(|| {
            reads += 1;
            Err(interrupted())
        })
        .expect_err("gives up");
        assert_eq!((error.kind(), reads), (io::ErrorKind::Interrupted, 3));

        reads = 0;
        let error = read_consistent(|| {
            reads += 1;
            Err(io::Error::from_raw_os_error(libc::EACCES))
        })
        .expect_err("not retried");
        assert_eq!((error.kind(), reads), (io::ErrorKind::PermissionDenied, 1));
    }

    /// The calling thread's namespace, as the kernel dumps it: loopback is listed with its root
    /// qdisc, and every routed index is a listed device.
    #[test]
    fn the_namespace_reads_back_with_loopback_and_its_root_qdisc() {
        let tables = read_tables().expect("the dumps read");
        let lo = tables
            .links
            .iter()
            .find(|link| link.loopback)
            .expect("a loopback device");
        assert_eq!(lo.name, "lo");
        assert!(
            tables
                .qdiscs
                .iter()
                .any(|q| q.ifindex == lo.index && q.parent == TC_H_ROOT && q.kind == "noqueue"),
            "lo's root qdisc is noqueue: {:?}",
            tables.qdiscs
        );
        for route in &tables.routes {
            if let RouteDev::Index(index) = route {
                assert!(
                    tables.links.iter().any(|link| link.index == *index),
                    "routed index {index} is listed: {:?}",
                    tables.links
                );
            }
        }
    }
}
