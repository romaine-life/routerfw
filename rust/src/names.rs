//! The home names file the router's dnsmasq reads (Go's names.go).

use std::collections::BTreeMap;
use std::fmt;
use std::net::Ipv4Addr;

use crate::Error;
use gostrings::strconv::quote;

/// The hosts file of home names the router's dnsmasq reads (addn-hosts, from
/// [`DNSMASQ_ADD`]) and rereads on SIGHUP.
pub const NAMES_FILE: &str = "/jffs/at-home/hosts";
/// Merlin's addition to the dnsmasq.conf the firmware generates.
pub const DNSMASQ_ADD: &str = "/jffs/configs/dnsmasq.conf.add";
/// The only domain the names may be in.
pub const NAMES_DOMAIN: &str = "romaine.life";

/// The line [`DNSMASQ_ADD`] carries for the names.
pub const DNSMASQ_LINE: &str = "addn-hosts=/jffs/at-home/hosts";

/// Answers use-application-dns.net with NXDOMAIN, Mozilla's signal that the network's own
/// DNS must be used: Firefox's default DNS over HTTPS otherwise asks a public resolver,
/// which gives the home names' public addresses.
pub const DNSMASQ_CANARY: &str = "server=/use-application-dns.net/";

/// An IPv4 network as Go's `netip.Prefix` holds one: an address and a prefix length. It is
/// written as it was made (`192.168.50.0/24`); `contains` masks both sides.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Prefix {
    pub addr: Ipv4Addr,
    pub bits: u8,
}

impl Prefix {
    pub fn new(addr: Ipv4Addr, bits: u8) -> Prefix {
        Prefix { addr, bits }
    }

    /// Whether `ip` is in the network. A prefix longer than 32 bits contains nothing, as
    /// Go's invalid prefix doesn't.
    pub fn contains(&self, ip: Ipv4Addr) -> bool {
        if self.bits > 32 {
            return false;
        }
        let mask = if self.bits == 0 {
            0
        } else {
            u32::MAX << (32 - u32::from(self.bits))
        };
        u32::from(self.addr) & mask == u32::from(ip) & mask
    }
}

impl fmt::Display for Prefix {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        if self.bits > 32 {
            return f.write_str("invalid Prefix");
        }
        write!(f, "{}/{}", self.addr, self.bits)
    }
}

/// Refuses a name outside [`NAMES_DOMAIN`], or one that isn't a plain host name.
pub fn check_name(name: &str) -> Result<(), Error> {
    let Some(rest) = name.strip_suffix(".romaine.life") else {
        return Err(Error::new(format!(
            "{} isn't under {NAMES_DOMAIN}",
            quote(name)
        )));
    };
    if !rest.split('.').all(label) {
        return Err(Error::new(format!(
            "{} isn't a plain host name",
            quote(name)
        )));
    }
    Ok(())
}

/// `^[a-z0-9]([a-z0-9-]*[a-z0-9])?$`
fn label(l: &str) -> bool {
    let b = l.as_bytes();
    let end = |c: &u8| c.is_ascii_lowercase() || c.is_ascii_digit();
    match b {
        [] => false,
        [only] => end(only),
        [first, middle @ .., last] => {
            end(first) && end(last) && middle.iter().all(|c| end(c) || *c == b'-')
        }
    }
}

/// The hosts file for `names`, each at its address, sorted by name.
pub fn render_names(names: &BTreeMap<String, String>) -> Vec<u8> {
    let mut b = String::from(
        "# Home names, written by homesvc (romaine-life/at-home-tools); dnsmasq reads it as addn-hosts.\n",
    );
    for (n, addr) in names {
        b.push_str(addr);
        b.push(' ');
        b.push_str(n);
        b.push('\n');
    }
    b.into_bytes()
}

/// Reads a names file, refusing any name [`check_name`] refuses or any address that isn't
/// an IPv4 address in `lan`, so the names can only point home names at home.
pub fn parse_names(text: &str, lan: Prefix) -> Result<BTreeMap<String, String>, Error> {
    let mut names = BTreeMap::new();
    for (n, line) in text.split('\n').enumerate() {
        let n = n + 1;
        let line = line.trim();
        if line.is_empty() || line.starts_with('#') {
            continue;
        }
        let f: Vec<&str> = line.split_whitespace().collect();
        if f.len() != 2 {
            return Err(Error::new(format!(
                "line {n}: {} isn't an address and one name",
                quote(line)
            )));
        }
        if !parse_ipv4(f[0]).is_some_and(|ip| lan.contains(ip)) {
            return Err(Error::new(format!(
                "line {n}: {} isn't an IPv4 address in {lan}",
                quote(f[0])
            )));
        }
        if let Err(e) = check_name(f[1]) {
            return Err(Error::new(format!("line {n}: {e}")));
        }
        match names.get(f[1]) {
            Some(had) if had != f[0] => {
                return Err(Error::new(format!("line {n}: {} is named twice", f[1])));
            }
            _ => {}
        }
        names.insert(f[1].to_string(), f[0].to_string());
    }
    Ok(names)
}

/// An address Go's `netip.ParseAddr` reads as IPv4: four decimal fields, each at most 255
/// and without a leading zero. Anything else it reads is IPv6, which no LAN here holds.
fn parse_ipv4(s: &str) -> Option<Ipv4Addr> {
    let mut fields = [0u8; 4];
    let mut pos = 0;
    let mut val: u32 = 0;
    let mut digits = 0;
    let b = s.as_bytes();
    for (i, &c) in b.iter().enumerate() {
        match c {
            b'0'..=b'9' => {
                if digits == 1 && val == 0 {
                    return None;
                }
                val = val * 10 + u32::from(c - b'0');
                digits += 1;
                if val > 255 {
                    return None;
                }
            }
            b'.' => {
                if i == 0 || i == b.len() - 1 || b[i - 1] == b'.' || pos == 3 {
                    return None;
                }
                fields[pos] = val as u8;
                pos += 1;
                val = 0;
                digits = 0;
            }
            _ => return None,
        }
    }
    if pos < 3 || digits == 0 {
        return None;
    }
    fields[3] = val as u8;
    Some(Ipv4Addr::from(fields))
}
