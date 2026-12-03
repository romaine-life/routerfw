//! Staging a firmware to boot once, the checks after it boots, and the router's record of
//! trials, results and rejected versions (Go's firmware.go).

use std::thread::sleep;
use std::time::{Duration, Instant};

use gojson::Json;

use crate::bootstate::{BootState, other, parse_boot_state, permanent};
use crate::gotime::Time;
use crate::{Error, ShellError};

/// Where the agent, its state and the home names live on the router: /jffs survives
/// reboots and firmware installs.
pub const DIR: &str = "/jffs/at-home";
pub const STATE_FILE: &str = "/jffs/at-home/firmware.json";
// bcm_flasher reboots itself when its filename contains linux.trx, bypassing our boot-once
// setup. Give it a different name so stage owns the reboot.
const IMAGE_PATH: &str = "/tmp/at-home-firmware.pkgtb";
// The public name the health check resolves and fetches.
pub(crate) const PROBE_HOST: &str = "www.asuswrt-merlin.net";

/// Runs one command through the router's shell, with stdin when there is one, and returns
/// its standard output, and the error when the command failed (exited non-zero) — with
/// whatever it printed, as Go's `Shell` returns both.
pub trait Shell {
    fn run(&mut self, command: &str, stdin: Option<&[u8]>) -> (String, Option<ShellError>);
}

impl<F: FnMut(&str, Option<&[u8]>) -> (String, Option<ShellError>)> Shell for F {
    fn run(&mut self, command: &str, stdin: Option<&[u8]>) -> (String, Option<ShellError>) {
        self(command, stdin)
    }
}

gojson::go_struct! {
    /// A firmware written and set to boot once, not yet made permanent.
    pub struct Trial as "routerfw.Trial" {
        pub version: String = "version" as "string",
        pub from: String = "from" as "string",
        pub slot: i64 = "slot" as "int",
        pub started: Time = "started" as "time.Time",
    }
}

gojson::go_struct! {
    /// How the last install ended: "installed", "rolled back" or "failed" (Go's `Result`).
    pub struct InstallResult as "routerfw.Result" {
        pub outcome: String = "outcome" as "string",
        pub version: String = "version" as "string",
        #[serde(skip_serializing_if = "String::is_empty")]
        pub detail: String = "detail" as "string",
        pub at: Time = "at" as "time.Time",
    }
}

gojson::go_struct! {
    /// The router's firmware record in [`STATE_FILE`]. `rejected` lists the versions rolled
    /// back, which are never installed again.
    pub struct State as "routerfw.State" {
        #[serde(skip_serializing_if = "Option::is_none")]
        pub trial: Option<Trial> = "trial" as "*routerfw.Trial",
        #[serde(skip_serializing_if = "Option::is_none")]
        pub last: Option<InstallResult> = "last" as "*routerfw.Result",
        #[serde(skip_serializing_if = "Vec::is_empty")]
        pub rejected: Vec<String> = "rejected" as "[]string",
    }
}

fn ran(r: (String, Option<ShellError>)) -> Result<String, ShellError> {
    match r {
        (_, Some(e)) => Err(e),
        (out, None) => Ok(out),
    }
}

/// Reads the record, empty when there is none yet.
pub fn read_state(sh: &mut dyn Shell) -> Result<State, Error> {
    let out = ran(sh.run(&format!("cat {STATE_FILE} 2>/dev/null || true"), None))
        .map_err(Error::shell)?;
    if out.trim().is_empty() {
        return Ok(State::default());
    }
    decode_state(out.as_bytes()).map_err(|e| Error::new(format!("{STATE_FILE}: {e}")))
}

/// The record as Go's `json.Unmarshal` reads it into a `State`: a malformed text first, then
/// a stamp `time.Time` refuses (which stops Go's decoding wherever it comes), then the first
/// value of the wrong type.
pub fn decode_state(data: &[u8]) -> Result<State, String> {
    let v = Json::parse(data).map_err(|e| e.to_string())?;
    if let Some(e) = time_error(&v) {
        return Err(e);
    }
    gojson::unmarshal::<State>(data).map_err(|e| e.to_string())
}

/// The first stamp, in the order Go's decoder meets them, that `Time.UnmarshalJSON` refuses.
fn time_error(v: &Json) -> Option<String> {
    let Json::Object(top) = v else { return None };
    for (k, val) in top {
        let stamp = match field(k, &["trial", "last", "rejected"]) {
            Some("trial") => "started",
            Some("last") => "at",
            _ => continue,
        };
        let fields: &[&str] = if stamp == "started" {
            &["version", "from", "slot", "started"]
        } else {
            &["outcome", "version", "detail", "at"]
        };
        let Json::Object(inner) = val else { continue };
        for (k, t) in inner {
            if field(k, fields) != Some(stamp) {
                continue;
            }
            match t {
                Json::Null => {}
                Json::String(s) => {
                    if let Err(e) = Time::parse_rfc3339(s) {
                        return Some(e);
                    }
                }
                _ => return Some("Time.UnmarshalJSON: input is not a JSON string".to_string()),
            }
        }
    }
    None
}

/// The field a key fills, as Go's decoder (and gojson's) match it: by its name exactly,
/// else in any case.
fn field<'a>(key: &str, fields: &[&'a str]) -> Option<&'a str> {
    let fold = |c: char| match c {
        '\u{212A}' => 'k',
        '\u{017F}' => 's',
        c => c.to_ascii_lowercase(),
    };
    fields.iter().find(|f| **f == key).copied().or_else(|| {
        fields
            .iter()
            .find(|f| f.chars().map(fold).eq(key.chars().map(fold)))
            .copied()
    })
}

/// Replaces the record whole.
pub fn write_state(sh: &mut dyn Shell, s: &State) -> Result<(), Error> {
    let b = gojson::marshal_indent(s, "", "  ").unwrap_or_default();
    let cmd =
        format!("mkdir -p {DIR} && cat > {STATE_FILE}.new && mv {STATE_FILE}.new {STATE_FILE}");
    ran(sh.run(&cmd, Some(&b))).map(drop).map_err(Error::shell)
}

/// Asks bcm_bootstate which slot runs and which boots next.
pub fn read_boot_state(sh: &mut dyn Shell) -> Result<BootState, Error> {
    let out = ran(sh.run("bcm_bootstate 2>&1", None))
        .map_err(|e| Error::wrap(format!("bcm_bootstate: {e}"), e))?;
    parse_boot_state(&out)
}

fn set_boot(sh: &mut dyn Shell, arg: &str) -> Result<(), ShellError> {
    ran(sh.run(&format!("bcm_bootstate {arg} >/dev/null 2>&1"), None)).map(drop)
}

/// Writes `image` to the slot not running and sets it to boot once, leaving the running
/// slot the permanent one, and records the trial. It refuses a router not settled on its
/// running slot, and checks the boot state it leaves before returning, so a reboot after it
/// either runs the new firmware once or the old one.
pub fn stage(
    sh: &mut dyn Shell,
    image: &[u8],
    version: &str,
    from: &str,
    say: &mut dyn FnMut(&str),
) -> Result<Trial, Error> {
    let bs = read_boot_state(sh)?;
    let old = bs.booted;
    if bs.reboot != old || !bs.committed[old as usize] {
        return Err(Error::new(format!(
            "the router isn't settled on the slot it runs ({bs}); nothing was written"
        )));
    }
    let next = other(old);
    say(&format!(
        "copying {version} ({} bytes) to the router",
        image.len()
    ));
    if let Err(e) = ran(sh.run(&format!("cat > {IMAGE_PATH}"), Some(image))) {
        sh.run(&format!("rm -f {IMAGE_PATH}"), None);
        return Err(Error::wrap(format!("copying the image: {e}"), e));
    }
    say(&format!("writing it to slot {next}"));
    let (out, err) = sh.run(
        &format!("/bin/bcm_flasher {IMAGE_PATH} 2>&1; rm -f {IMAGE_PATH}"),
        None,
    );
    if err.is_some() || !out.contains("Image flash complete") {
        let line = one_line(&out, err.as_ref());
        return Err(Error::new(format!(
            "bcm_flasher didn't finish: {line}; {}",
            settle(sh, old)
        )));
    }
    // bcm_flasher makes the slot it wrote permanent; the running one goes back to being
    // permanent, and the new one boots once.
    if let Err(e) = set_boot(sh, &permanent(old)) {
        let why = format!(
            "making slot {old} permanent again: {e}; {}",
            settle(sh, old)
        );
        return Err(Error::wrap(why, e));
    }
    if let Err(e) = set_boot(sh, &crate::bootstate::once(next)) {
        let why = format!("setting slot {next} to boot once: {e}; {}", settle(sh, old));
        return Err(Error::wrap(why, e));
    }
    let bs = match read_boot_state(sh) {
        Ok(bs) => bs,
        Err(e) => return Err(e.and(settle(sh, old))),
    };
    if bs.reboot != next || !bs.committed[old as usize] || bs.committed[next as usize] {
        return Err(Error::new(format!(
            "after setting slot {next} to boot once the router reports {bs}; {}",
            settle(sh, old)
        )));
    }
    let t = Trial {
        version: version.to_string(),
        from: from.to_string(),
        slot: next,
        started: Time::now_utc(),
    };
    let mut s = match read_state(sh) {
        Ok(s) => s,
        Err(e) => return Err(e.and(settle(sh, old))),
    };
    s.trial = Some(t.clone());
    if let Err(e) = write_state(sh, &s) {
        let why = format!("recording the trial: {e}; {}", settle(sh, old));
        return Err(Error::rewrap(why, e));
    }
    Ok(t)
}

/// Makes `slot` permanent again after a failed stage and says what the next boot runs.
fn settle(sh: &mut dyn Shell, slot: i64) -> String {
    let _ = set_boot(sh, &permanent(slot));
    match read_boot_state(sh) {
        Err(_) => "the boot state can't be read back: don't reboot the router until `router firmware status` shows it".to_string(),
        Ok(bs) if bs.reboot == slot && bs.committed[slot as usize] => {
            format!("the router stays on slot {slot}, the firmware it runs now")
        }
        Ok(bs) => format!(
            "the router reports {bs}: don't reboot it until `router firmware status` shows slot {slot} next"
        ),
    }
}

/// Whether the router reaches the internet: its own DNS resolves a public name and an
/// HTTPS fetch of it answers 200.
pub fn healthy(sh: &mut dyn Shell) -> Result<(), Error> {
    let (out, err) = sh.run(&format!("nslookup {PROBE_HOST} 127.0.0.1 2>&1"), None);
    if err.is_some() || !out.contains("Name:") {
        return Err(Error::new(format!(
            "its DNS doesn't resolve {PROBE_HOST}: {}",
            one_line(&out, err.as_ref())
        )));
    }
    let (out, err) = sh.run(
        &format!("curl -sS -o /dev/null -m 20 -w '%{{http_code}}' https://{PROBE_HOST}/ 2>&1"),
        None,
    );
    if err.is_some() || out.trim() != "200" {
        return Err(Error::new(format!(
            "https://{PROBE_HOST}/ doesn't answer: {}",
            one_line(&out, err.as_ref())
        )));
    }
    Ok(())
}

fn one_line(out: &str, err: Option<&ShellError>) -> String {
    let mut s = out.split_whitespace().collect::<Vec<_>>().join(" ");
    if let Some(e) = err {
        s = format!("{s} ({e})").trim().to_string();
    }
    if s.is_empty() {
        return "no answer".to_string();
    }
    s
}

/// Checks every `interval` until the router is healthy or `within` has passed.
pub fn healthy_within(
    sh: &mut dyn Shell,
    within: Duration,
    interval: Duration,
) -> Result<(), Error> {
    let deadline = Instant::now() + within;
    loop {
        let r = healthy(sh);
        if r.is_ok() || Instant::now() > deadline {
            return r;
        }
        sleep(interval);
    }
}

/// What a boot does about the firmware record.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Step {
    /// No trial is pending.
    Nothing,
    /// The trial's firmware is running uncommitted; check it, then commit or revert.
    Check,
    /// The trial's firmware runs and is already permanent; record it.
    Committed,
    /// The router runs the old slot again, so the trial never finished a boot.
    Died,
}

/// What to do with the record `s` on a router in state `b`.
pub fn decide(s: &State, b: &BootState) -> Step {
    match &s.trial {
        None => Step::Nothing,
        Some(t) if b.booted != t.slot => Step::Died,
        Some(t) if b.committed[t.slot as usize] && b.reboot == t.slot => Step::Committed,
        Some(_) => Step::Check,
    }
}

fn trial(s: &State) -> Trial {
    // Go dereferences the trial here; a record with none is a caller's mistake.
    s.trial.clone().expect("routerfw: no trial in the record")
}

/// Makes the trial's slot permanent and records the install.
pub fn commit(sh: &mut dyn Shell, s: &State) -> Result<(), Error> {
    let t = trial(s);
    if let Err(e) = set_boot(sh, &permanent(t.slot)) {
        return Err(Error::wrap(
            format!("making slot {} permanent: {e}", t.slot),
            e,
        ));
    }
    let bs = read_boot_state(sh)?;
    if bs.reboot != t.slot || !bs.committed[t.slot as usize] {
        return Err(Error::new(format!(
            "after making slot {} permanent the router reports {bs}",
            t.slot
        )));
    }
    record(
        sh,
        s.clone(),
        InstallResult {
            outcome: "installed".to_string(),
            version: t.version.clone(),
            detail: format!("from {}", t.from),
            at: Time::default(),
        },
    )
}

/// Makes the old slot permanent and records the rollback, rejecting the version; the
/// caller reboots.
pub fn revert(sh: &mut dyn Shell, s: &State, why: &str) -> Result<(), Error> {
    let t = trial(s);
    let old = other(t.slot);
    if let Err(e) = set_boot(sh, &permanent(old)) {
        return Err(Error::wrap(format!("making slot {old} permanent: {e}"), e));
    }
    let bs = read_boot_state(sh)?;
    if bs.reboot != old {
        return Err(Error::new(format!(
            "after making slot {old} permanent the router reports {bs}"
        )));
    }
    reject(sh, s.clone(), why)
}

/// Records a trial whose firmware never finished a boot: the router came back on the old
/// slot by itself.
pub fn record_died(sh: &mut dyn Shell, s: &State) -> Result<(), Error> {
    let t = trial(s);
    reject(
        sh,
        s.clone(),
        &format!(
            "the router came back running {}: {} never finished booting",
            t.from, t.version
        ),
    )
}

fn reject(sh: &mut dyn Shell, mut s: State, why: &str) -> Result<(), Error> {
    let version = trial(&s).version;
    if !s.rejected.contains(&version) {
        s.rejected.push(version.clone());
    }
    record(
        sh,
        s,
        InstallResult {
            outcome: "rolled back".to_string(),
            version,
            detail: why.to_string(),
            at: Time::default(),
        },
    )
}

fn record(sh: &mut dyn Shell, mut s: State, mut r: InstallResult) -> Result<(), Error> {
    r.at = Time::now_utc();
    s.trial = None;
    s.last = Some(r);
    write_state(sh, &s)
}

/// Records an install that stopped before anything was written to a slot.
pub fn failed(sh: &mut dyn Shell, version: &str, err: &dyn std::fmt::Display) -> Result<(), Error> {
    let mut s = match read_state(sh) {
        Ok(s) => s,
        // Go's errors.Join: one error per line.
        Err(rerr) => return Err(Error::new(format!("{err}\n{rerr}"))),
    };
    s.last = Some(InstallResult {
        outcome: "failed".to_string(),
        version: version.to_string(),
        detail: err.to_string(),
        at: Time::now_utc(),
    });
    write_state(sh, &s)
}
