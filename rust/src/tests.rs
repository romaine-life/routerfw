//! The Go package's tests, carried over one for one (routerfw_test.go), and the Rust's own
//! for what the crate relies on that Go's tests didn't cover.

use std::collections::BTreeMap;
use std::io::Write;
use std::net::Ipv4Addr;
use std::time::Duration;

use sha2::{Digest, Sha256};

use crate::*;

/// bcm_bootstate's report as the RT-BE88U printed it on 2026-11-14, booted and committed on
/// the second slot.
const REPORT: &str = "rd_metadata: committed 2 valid 1,2 seq 11,12
rd_metadata: committed 2 valid 1,2 seq 11,12

  Boot image state: rd_metadata: committed 2 valid 1,2 seq 11,12
BOOT_SET_PART2_IMAGE
  Booted Partition: Second
  Reboot Partition: Second

  First  partition type           : pureUBI/GPT
  First  partition sequence number: 11
  First  partition image tag      : $imageversion:  $
  First  partition commit flag    : 0
B>Second partition type           : pureUBI/GPT
B>Second partition sequence number: 12
B>Second partition image tag      : $imageversion:  $
B>Second partition commit flag    : 1

To set boot state usage: bcm_bootstate [state], where your state options are:
  1 or BOOT_SET_NEW_IMAGE
";

#[test]
fn parses_the_boot_state() {
    let s = parse_boot_state(REPORT).unwrap();
    assert!(
        s.booted == 2 && s.reboot == 2 && !s.committed[1] && s.committed[2],
        "state = {s:?}"
    );
    assert!(
        parse_boot_state("bcm_bootstate: not found").is_err(),
        "parsed a report with no slots"
    );
    assert_eq!(
        (permanent(1), permanent(2), once(1), once(2)),
        ("5".into(), "7".into(), "6".into(), "8".into()),
        "the bcm_bootstate arguments are wrong"
    );
}

/// The router's shell as stage and the checks use it: two slots, bcm_bootstate and
/// bcm_flasher as the firmware has them, and the state file.
pub(crate) struct FakeRouter {
    pub booted: i64,
    pub reboot: i64,
    pub committed: [bool; 3],
    pub image: Option<Vec<u8>>,
    pub flashed: i64, // The slot bcm_flasher last wrote.
    pub state: String,
    pub healthy: bool,
    pub flash_fails: bool,
    pub ignore_once: bool, // bcm_bootstate takes the once setting but the report doesn't change
    pub commands: Vec<String>,
}

impl FakeRouter {
    pub fn new() -> FakeRouter {
        let mut f = FakeRouter {
            booted: 2,
            reboot: 2,
            committed: [false; 3],
            image: None,
            flashed: 0,
            state: String::new(),
            healthy: true,
            flash_fails: false,
            ignore_once: false,
            commands: Vec::new(),
        };
        f.committed[2] = true;
        f
    }

    pub fn report(&self) -> String {
        let word = |n: i64| if n == 1 { "First" } else { "Second" };
        let flag = |n: usize| u8::from(self.committed[n]);
        format!(
            "  Booted Partition: {}\n  Reboot Partition: {}\n  First  partition commit flag    : {}\nB>Second partition commit flag    : {}\n",
            word(self.booted),
            word(self.reboot),
            flag(1),
            flag(2)
        )
    }

    fn permanent(&mut self, n: i64) {
        self.committed[n as usize] = true;
        self.committed[other(n) as usize] = false;
        self.reboot = n;
    }

    /// Restarts the router: the next boot's slot runs, and a once setting is spent.
    pub fn boot(&mut self) {
        self.booted = self.reboot;
        if !self.committed[self.reboot as usize] {
            self.reboot = other(self.reboot);
        }
    }

    pub fn sh(&mut self) -> impl FnMut(&str, Option<&[u8]>) -> (String, Option<ShellError>) + '_ {
        |command: &str, stdin: Option<&[u8]>| self.run(command, stdin)
    }

    pub fn run(&mut self, command: &str, stdin: Option<&[u8]>) -> (String, Option<ShellError>) {
        let fail = |s: &str| -> Option<ShellError> { Some(s.to_string().into()) };
        self.commands.push(command.to_string());
        let image_path = "/tmp/at-home-firmware.pkgtb";
        if command == "bcm_bootstate 2>&1" {
            return (self.report(), None);
        }
        if let Some(rest) = command.strip_prefix("bcm_bootstate ") {
            let n: i64 = rest
                .split(' ')
                .next()
                .and_then(|n| n.parse().ok())
                .unwrap_or(0);
            match n {
                5 | 7 => self.permanent((n - 3) / 2),
                6 | 8 => {
                    if !self.ignore_once {
                        self.reboot = (n - 4) / 2;
                    }
                }
                _ => return (String::new(), fail(&format!("unexpected {command}"))),
            }
            return (String::new(), None);
        }
        if command == format!("cat > {image_path}") {
            self.image = Some(stdin.unwrap_or_default().to_vec());
            return (String::new(), None);
        }
        if command.starts_with("/bin/bcm_flasher ") {
            // The real writer selects an automatic reboot by a substring in the input
            // filename, before the caller can establish a boot-once trial.
            if command.contains("linux.trx") {
                self.flashed = other(self.booted);
                self.permanent(self.flashed);
                self.boot();
                return (
                    String::new(),
                    fail("SSH disconnected: bcm_flasher rebooted"),
                );
            }
            if self.flash_fails {
                return ("ERROR!!! Failed to flash upgrade image \n".into(), None);
            }
            self.flashed = other(self.booted);
            self.permanent(self.flashed);
            return (
                "Image flash complete, you may reboot the board\n".into(),
                None,
            );
        }
        if command.starts_with("rm -f ") {
            return (String::new(), None);
        }
        if command.starts_with(&format!("cat {STATE_FILE}")) {
            return (self.state.clone(), None);
        }
        if command.starts_with(&format!("mkdir -p {DIR}")) {
            self.state = String::from_utf8_lossy(stdin.unwrap_or_default()).into_owned();
            return (String::new(), None);
        }
        if command.starts_with("nslookup ") {
            if !self.healthy {
                return (
                    "nslookup: can't resolve 'www.asuswrt-merlin.net'\n".into(),
                    fail("exit status 1"),
                );
            }
            return (
                "Name:      www.asuswrt-merlin.net\nAddress 1: 104.21.28.144\n".into(),
                None,
            );
        }
        if command.starts_with("curl ") {
            return ("200".into(), None);
        }
        (
            String::new(),
            fail(&format!("unexpected command {command:?}")),
        )
    }
}

fn quiet(_: &str) {}

#[test]
fn stage_sets_the_new_slot_to_boot_once() {
    let mut f = FakeRouter::new();
    let trial = stage(
        &mut f.sh(),
        b"image",
        "3006_102.9_0",
        "3006_102_39451",
        &mut quiet,
    )
    .unwrap();
    assert!(
        f.image.as_deref() == Some(b"image".as_slice()) && f.flashed == 1 && trial.slot == 1,
        "image {:?} flashed to slot {}, trial {trial:?}",
        f.image,
        f.flashed
    );
    assert!(
        f.reboot == 1 && f.committed[2] && !f.committed[1],
        "after staging: {}, want slot 1 once and slot 2 permanent",
        f.report()
    );
    let s = read_state(&mut f.sh()).unwrap();
    let t = s.trial.as_ref().unwrap();
    assert!(
        t.version == "3006_102.9_0" && t.from == "3006_102_39451",
        "state = {s:?}"
    );

    // The new firmware boots and passes its check: it's kept.
    f.boot();
    let bs = read_boot_state(&mut f.sh()).unwrap();
    assert_eq!(decide(&s, &bs), Step::Check, "decide on the trial boot");
    healthy_within(
        &mut f.sh(),
        Duration::from_secs(1),
        Duration::from_millis(1),
    )
    .unwrap();
    commit(&mut f.sh(), &s).unwrap();
    assert!(
        f.reboot == 1 && f.committed[1] && !f.committed[2],
        "after commit: {}",
        f.report()
    );
    let s = read_state(&mut f.sh()).unwrap();
    let last = s.last.as_ref().unwrap();
    assert!(
        s.trial.is_none() && last.outcome == "installed" && last.version == "3006_102.9_0",
        "state = {s:?}"
    );
    f.boot();
    assert_eq!(f.booted, 1, "the kept firmware doesn't boot");
}

#[test]
fn a_failed_check_goes_back() {
    let mut f = FakeRouter::new();
    stage(
        &mut f.sh(),
        b"image",
        "3006_102.10_0",
        "3006_102.9_0",
        &mut quiet,
    )
    .unwrap();
    f.boot();
    f.healthy = false;
    let s = read_state(&mut f.sh()).unwrap();
    let herr = healthy_within(&mut f.sh(), Duration::ZERO, Duration::from_millis(1)).unwrap_err();
    assert!(
        herr.to_string().contains("doesn't resolve"),
        "check = {herr}"
    );
    revert(&mut f.sh(), &s, &herr.to_string()).unwrap();
    f.boot();
    assert!(
        f.booted == 2 && f.committed[2],
        "after revert and reboot: {}",
        f.report()
    );
    let s = read_state(&mut f.sh()).unwrap();
    assert!(
        s.trial.is_none()
            && s.last.as_ref().unwrap().outcome == "rolled back"
            && s.rejected == ["3006_102.10_0"],
        "state = {s:?}"
    );
}

#[test]
fn a_firmware_that_never_boots_is_recorded() {
    let mut f = FakeRouter::new();
    stage(
        &mut f.sh(),
        b"image",
        "3006_102.10_0",
        "3006_102.9_0",
        &mut quiet,
    )
    .unwrap();
    f.boot(); // It hangs, and is power cycled: the once setting is spent.
    f.boot();
    let s = read_state(&mut f.sh()).unwrap();
    let bs = read_boot_state(&mut f.sh()).unwrap();
    assert_eq!(decide(&s, &bs), Step::Died, "decide ({bs})");
    record_died(&mut f.sh(), &s).unwrap();
    let s = read_state(&mut f.sh()).unwrap();
    assert!(
        s.last.as_ref().unwrap().outcome == "rolled back" && s.rejected[0] == "3006_102.10_0",
        "state = {s:?}"
    );
    let bs = read_boot_state(&mut f.sh()).unwrap();
    assert_eq!(decide(&s, &bs), Step::Nothing, "decide after recording");
}

#[test]
fn stage_refuses_and_settles() {
    let mut f = FakeRouter::new();
    f.reboot = 1; // Already set to boot the other slot.
    let err = stage(&mut f.sh(), b"image", "v", "w", &mut quiet).unwrap_err();
    assert!(
        err.to_string().contains("isn't settled"),
        "stage on an unsettled router = {err}"
    );
    assert!(
        f.image.is_none(),
        "an image was copied to an unsettled router"
    );

    let mut f = FakeRouter::new();
    f.flash_fails = true;
    let err = stage(&mut f.sh(), b"image", "v", "w", &mut quiet).unwrap_err();
    assert!(
        err.to_string().contains("stays on slot 2"),
        "stage with a failing flash = {err}"
    );

    // The once setting doesn't take: the old slot is made permanent again, so a reboot
    // can't start a firmware nobody checks.
    let mut f = FakeRouter::new();
    f.ignore_once = true;
    let err = stage(&mut f.sh(), b"image", "v", "w", &mut quiet).unwrap_err();
    assert!(
        err.to_string().contains("stays on slot 2"),
        "stage whose once setting didn't take = {err}"
    );
    assert!(
        f.reboot == 2 && f.committed[2],
        "after a failed stage: {}",
        f.report()
    );
    let s = read_state(&mut f.sh()).unwrap();
    assert!(s.trial.is_none(), "a failed stage recorded a trial: {s:?}");
}

#[test]
fn decide_on_a_committed_trial() {
    let s = State {
        trial: Some(Trial {
            version: "v".into(),
            slot: 1,
            ..Trial::default()
        }),
        ..State::default()
    };
    let b = BootState {
        booted: 1,
        reboot: 1,
        committed: [false, true, false],
    };
    assert_eq!(decide(&s, &b), Step::Committed);
    let b = BootState {
        booted: 1,
        reboot: 1,
        ..BootState::default()
    };
    assert_eq!(
        decide(&State::default(), &b),
        Step::Nothing,
        "decide with no trial"
    );
}

const PAGE: &str = "<p>Latest release:</p><pre><span>1b166f75a3d5e44f90cf0951f040a013381ac26055a59f31ae19515bd4ff41cf  GT-AX11000_3004_388.13_0_rog_ubi.w
e6bab32c5aa485f9142ad0d08dcbc8698ff23f4bf6d0d8e0f3db7456ebc1df8a  RT-BE88U_3006_102.9_0_nand_squashfs.pkgtb
</span></pre>
<p>Latest beta:</p><pre><span>0000000000000000000000000000000000000000000000000000000000000000  RT-BE88U_3006_102.10_beta1_nand_squashfs.pkgtb
</span></pre>";

#[test]
fn finds_the_latest_release() {
    let r = latest_release(PAGE, "RT-BE88U").unwrap();
    let want = Release {
        model: "RT-BE88U".into(),
        version: "3006_102.9_0".into(),
        image: "RT-BE88U_3006_102.9_0_nand_squashfs.pkgtb".into(),
        sha256: "e6bab32c5aa485f9142ad0d08dcbc8698ff23f4bf6d0d8e0f3db7456ebc1df8a".into(),
    };
    assert_eq!(r, want);
    assert_eq!(
        r.zip_url(),
        "https://sourceforge.net/projects/asuswrt-merlin/files/RT-BE88U/Release/RT-BE88U_3006_102.9_0.zip/download"
    );
    assert!(
        latest_release(PAGE, "RT-BE96U").is_err(),
        "found a release for a model the page doesn't list"
    );
    assert_eq!(running_version("3.0.0.6", "102.9", "0"), "3006_102.9_0");
}

pub(crate) fn archive(files: &[(&str, &[u8])]) -> Vec<u8> {
    let mut w = zip::ZipWriter::new(std::io::Cursor::new(Vec::new()));
    for (name, body) in files {
        w.start_file(*name, zip::write::SimpleFileOptions::default())
            .unwrap();
        w.write_all(body).unwrap();
    }
    w.finish().unwrap().into_inner()
}

#[test]
fn unpack_checks_both_sums() {
    let good: String = Sha256::digest(b"firmware")
        .iter()
        .map(|b| format!("{b:02x}"))
        .collect();
    let r = Release {
        model: "RT-BE88U".into(),
        version: "3006_102.9_0".into(),
        image: "RT-BE88U_3006_102.9_0_nand_squashfs.pkgtb".into(),
        sha256: good.clone(),
    };
    let sums = format!("{good} *{}\n", r.image);
    let z = archive(&[
        (&r.image, b"firmware"),
        ("sha256sum.sha256", sums.as_bytes()),
    ]);
    assert_eq!(unpack(&z, &r).unwrap(), b"firmware");
    let bad = Release {
        sha256: "0".repeat(64),
        ..r.clone()
    };
    let err = unpack(&z, &bad).unwrap_err();
    assert!(
        err.to_string()
            .contains("asuswrt-merlin.net/download gives"),
        "unpack against another page sum = {err}"
    );
    let sums = format!("{} *{}\n", "1".repeat(64), r.image);
    let z = archive(&[
        (&r.image, b"firmware"),
        ("sha256sum.sha256", sums.as_bytes()),
    ]);
    let err = unpack(&z, &r).unwrap_err();
    assert!(
        err.to_string().contains("sha256sum.sha256"),
        "unpack against another archive sum = {err}"
    );
}

#[test]
fn names() {
    let lan = Prefix::new(Ipv4Addr::new(192, 168, 50, 0), 24);
    let names: BTreeMap<String, String> = [
        ("web.home.romaine.life", "192.168.50.41"),
        ("forgejo.romaine.life", "192.168.50.41"),
    ]
    .into_iter()
    .map(|(n, a)| (n.to_string(), a.to_string()))
    .collect();
    let text = String::from_utf8(render_names(&names)).unwrap();
    assert!(
        text.ends_with("192.168.50.41 forgejo.romaine.life\n192.168.50.41 web.home.romaine.life\n"),
        "rendered {text:?}"
    );
    let got = parse_names(&text, lan).unwrap();
    assert!(
        got.len() == 2 && got["forgejo.romaine.life"] == "192.168.50.41",
        "parsed {got:?}"
    );
    for bad in [
        "8.8.8.8 forgejo.romaine.life",
        "192.168.50.41 github.com",
        "192.168.50.41 romaine.life",
        "192.168.50.41 *.home.romaine.life",
        "192.168.50.41",
        "fd00::41 web.home.romaine.life",
        "192.168.50.41 web.home.romaine.life\n192.168.50.42 web.home.romaine.life",
    ] {
        assert!(parse_names(bad, lan).is_err(), "accepted {bad:?}");
    }
}

// The Rust's own.

#[test]
fn the_constants_are_the_gos() {
    assert_eq!(NAMES_FILE, format!("{DIR}/hosts"));
    assert_eq!(DNSMASQ_LINE, format!("addn-hosts={NAMES_FILE}"));
    assert_eq!(STATE_FILE, format!("{DIR}/firmware.json"));
}

#[test]
fn the_record_is_written_as_go_writes_it() {
    // What Go's json.MarshalIndent wrote for this record.
    let s = State {
        trial: Some(Trial {
            version: "3006_102.9_0".into(),
            from: "3006_102_39451".into(),
            slot: 1,
            started: gotime::parse(gotime::RFC3339, "2026-11-14T08:01:02.5+01:00").unwrap(),
        }),
        last: Some(InstallResult {
            outcome: "failed".into(),
            version: "<v>".into(),
            detail: String::new(),
            at: gotime::parse(gotime::RFC3339, "2026-11-14T07:00:00Z").unwrap(),
        }),
        rejected: vec![],
    };
    let mut written = Vec::new();
    let mut sh = |cmd: &str, stdin: Option<&[u8]>| {
        assert!(cmd.starts_with("mkdir -p /jffs/at-home && cat > "));
        written = stdin.unwrap().to_vec();
        (String::new(), None)
    };
    write_state(&mut sh, &s).unwrap();
    assert_eq!(
        String::from_utf8(written).unwrap(),
        "{\n  \"trial\": {\n    \"version\": \"3006_102.9_0\",\n    \"from\": \"3006_102_39451\",\n    \"slot\": 1,\n    \"started\": \"2026-11-14T08:01:02.5+01:00\"\n  },\n  \"last\": {\n    \"outcome\": \"failed\",\n    \"version\": \"\\u003cv\\u003e\",\n    \"at\": \"2026-11-14T07:00:00Z\"\n  }\n}"
    );
}

#[test]
fn a_stamp_go_refuses_stops_the_read() {
    for (text, want) in [
        (
            r#"{"slot": "x", "trial": {"started": 5}}"#,
            "Time.UnmarshalJSON: input is not a JSON string",
        ),
        (
            r#"{"last": {"AT": "2026-13-01T00:00:00Z"}}"#,
            r#"parsing time "2026-13-01T00:00:00Z": month out of range"#,
        ),
        (
            r#"{"trial": {"slot": "x"}}"#,
            "json: cannot unmarshal string into Go struct field Trial.trial.slot of type int",
        ),
    ] {
        assert_eq!(decode_state(text.as_bytes()).unwrap_err(), want, "{text}");
    }
    // A stamp written with a JSON escape: Go's time.Time reads the escape as written and
    // refuses it, quoting it (what Go 1.26 printed for the same record).
    let b = char::from(92);
    let text = format!(r#"{{"last": {{"at": "2026-11-14T07:00:00{b}u005a"}}}}"#);
    assert_eq!(
        decode_state(text.as_bytes()).unwrap_err(),
        format!(
            r#"parsing time "2026-11-14T07:00:00{b}{b}u005a" as "2006-01-02T15:04:05Z07:00": cannot parse "{b}{b}u005a" as "Z07:00""#
        )
    );
}
