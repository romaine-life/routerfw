//! Installs and checks Asuswrt-Merlin on the ASUS RT-BE88U, from a home PC (`router firmware
//! install`) or on the router itself (router-agent), and holds the home names file the
//! router's dnsmasq reads, as the Go package does (ATT-89).
//!
//! The router has two firmware slots. bcm_flasher writes the slot not running and marks it
//! to boot from then on; an install then marks the running slot permanent again and the new
//! one to boot once, so a new firmware that never comes up properly is left behind by the
//! next reboot or power cycle. It is made permanent only after the router, running it, has
//! reached the internet and resolved a public name.
//!
//! - Firmware: [`latest_release`] (from Asuswrt-Merlin's download page, with each zip's
//!   SHA-256), [`unpack`] against both its sums, [`stage`] to boot once and [`decide`] on a
//!   trial, [`running_version`], [`parse_boot_state`] and [`other`] for the slots, and
//!   [`read_state`] and [`write_state`] for the router's record of trials, results and
//!   rejected versions, read and written as Go's `encoding/json` does (gojson).
//! - Home names: [`check_name`], [`render_names`] and [`parse_names`] for the hosts file
//!   homesvc writes, and the dnsmasq line that reads it.
//!
//! Errors read as the Go's, word for word.

use std::fmt;

mod bootstate;
mod firmware;
mod gotime;
mod gozip;
mod names;
mod quote;
mod release;

#[cfg(test)]
mod tests;

#[cfg(test)]
mod compare;

pub use bootstate::{BootState, once, other, parse_boot_state, permanent};
pub use firmware::{
    DIR, InstallResult, STATE_FILE, Shell, State, Step, Trial, commit, decide, decode_state,
    failed, healthy, healthy_within, read_boot_state, read_state, record_died, revert, stage,
    write_state,
};
pub use gotime::Time;
pub use names::{
    DNSMASQ_ADD, DNSMASQ_CANARY, DNSMASQ_LINE, NAMES_DOMAIN, NAMES_FILE, Prefix, check_name,
    parse_names, render_names,
};
pub use release::{
    DOWNLOAD_PAGE, Release, download, latest, latest_release, running_version, unpack,
};

/// What a [`Shell`] returns when a command fails.
pub type ShellError = Box<dyn std::error::Error + Send + Sync>;

/// A failure, worded as the Go package words it. When it carries a shell's failure (Go's
/// `%w`), that is its source.
#[derive(Debug)]
pub struct Error {
    msg: String,
    source: Option<ShellError>,
}

impl Error {
    pub(crate) fn new(msg: String) -> Error {
        Error { msg, source: None }
    }
    /// The shell's error itself, as Go returns it unwrapped.
    pub(crate) fn shell(e: ShellError) -> Error {
        Error {
            msg: e.to_string(),
            source: Some(e),
        }
    }
    pub(crate) fn wrap(msg: String, e: ShellError) -> Error {
        Error {
            msg,
            source: Some(e),
        }
    }
    /// The same error with more after it (Go's `"%w; %s"`).
    pub(crate) fn and(self, more: String) -> Error {
        Error {
            msg: format!("{}; {more}", self.msg),
            source: self.source,
        }
    }
    /// New words around an error, keeping what it wraps.
    pub(crate) fn rewrap(msg: String, e: Error) -> Error {
        Error {
            msg,
            source: e.source,
        }
    }
}

impl fmt::Display for Error {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.write_str(&self.msg)
    }
}

impl std::error::Error for Error {
    fn source(&self) -> Option<&(dyn std::error::Error + 'static)> {
        self.source
            .as_deref()
            .map(|e| e as &(dyn std::error::Error + 'static))
    }
}
