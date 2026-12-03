//! The router's two firmware slots as bcm_bootstate reports them (Go's bootstate.go).

use std::fmt;
use std::sync::LazyLock;

use regex::Regex;

use crate::Error;

/// What bcm_bootstate reports: the slot running, the slot the next reboot starts, and
/// each slot's commit flag (index 1 and 2; 0 is unused).
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct BootState {
    pub booted: i64,
    pub reboot: i64,
    pub committed: [bool; 3],
}

// Go's `\s` is ASCII white space only, so it is spelled out: the regex crate's is Unicode's.
static PART_LINE: LazyLock<Regex> = LazyLock::new(|| {
    Regex::new(
        r"(?m)^[\t\n\f\r ]*(Booted|Reboot) Partition:[\t\n\f\r ]*(First|Second)[\t\n\f\r ]*$",
    )
    .unwrap()
});
static COMMIT_LINE: LazyLock<Regex> = LazyLock::new(|| {
    Regex::new(
        r"(?m)^[\t\n\f\r ]*(?:B>)?[\t\n\f\r ]*(First|Second)[\t\n\f\r ]+partition commit flag[\t\n\f\r ]*:[\t\n\f\r ]*([01])[\t\n\f\r ]*$",
    )
    .unwrap()
});

fn slot(word: &str) -> i64 {
    if word == "First" { 1 } else { 2 }
}

/// Reads bcm_bootstate's report.
pub fn parse_boot_state(out: &str) -> Result<BootState, Error> {
    let mut s = BootState::default();
    for m in PART_LINE.captures_iter(out) {
        if &m[1] == "Booted" {
            s.booted = slot(&m[2]);
        } else {
            s.reboot = slot(&m[2]);
        }
    }
    let mut commits = 0;
    for m in COMMIT_LINE.captures_iter(out) {
        s.committed[slot(&m[1]) as usize] = &m[2] == "1";
        commits += 1;
    }
    if s.booted == 0 || s.reboot == 0 || commits != 2 {
        return Err(Error::new(format!(
            "bcm_bootstate's report has no booted and reboot slot and two commit flags:\n{}",
            out.trim()
        )));
    }
    Ok(s)
}

/// The slot that isn't `n`.
pub fn other(n: i64) -> i64 {
    3 - n
}

/// The bcm_bootstate argument that makes slot `n` boot from now on (BOOT_SET_PART1_IMAGE,
/// BOOT_SET_PART2_IMAGE).
pub fn permanent(n: i64) -> String {
    (3 + 2 * n).to_string()
}

/// The bcm_bootstate argument that makes slot `n` boot the next time only
/// (BOOT_SET_PART1_IMAGE_ONCE, BOOT_SET_PART2_IMAGE_ONCE).
pub fn once(n: i64) -> String {
    (4 + 2 * n).to_string()
}

impl fmt::Display for BootState {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        write!(
            f,
            "running slot {}, next boot slot {}, committed: slot 1 {}, slot 2 {}",
            self.booted, self.reboot, self.committed[1], self.committed[2]
        )
    }
}
