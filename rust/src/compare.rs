//! The crate side by side with the Go package (ATT-89). Go's `TestCompare` writes generated
//! cases and the Go's answers into `CMP_DIR`, one file per part; each test here runs the
//! same cases through the Rust, prints how many it compared and every difference, and
//! writes its own answers beside the Go's. With no `CMP_DIR` they return at once, so
//! `cargo test` passes over them. README.md says how to run them.

use std::net::Ipv4Addr;

use base64::Engine;
use serde_json::Value;

use crate::quote::quote;
use crate::tests::FakeRouter;
use crate::*;

fn dir() -> Option<String> {
    std::env::var("CMP_DIR").ok().filter(|d| !d.is_empty())
}

fn err_text<T>(r: &Result<T, Error>) -> String {
    match r {
        Ok(_) => String::new(),
        Err(e) => format!("error: {e}"),
    }
}

/// Runs one part's cases: `run` answers a case's input as the Go wrote its answer.
fn compare(part: &str, run: impl Fn(&Value) -> String) {
    let Some(dir) = dir() else { return };
    let text = std::fs::read(format!("{dir}/go-{part}.json")).unwrap();
    let cases: Vec<Value> = serde_json::from_slice(&text).unwrap();
    let mut diffs = 0;
    let mut known = 0;
    let mut answers = Vec::new();
    for c in &cases {
        let got = run(&c["in"]);
        let want = c["out"].as_str().unwrap();
        // The one difference known and kept: a corrupt deflate stream, where Go names the
        // offset its inflater stopped at and flate2 can't say (gozip.rs).
        if want.starts_with("error: flate: corrupt input before offset ")
            && got == "error: flate: corrupt deflate stream"
        {
            known += 1;
        } else if got != want {
            diffs += 1;
            if diffs <= 20 {
                println!(
                    "{part} differs on {}\n  go:   {want:?}\n  rust: {got:?}",
                    c["in"]
                );
            }
        }
        answers.push(Value::String(got));
    }
    std::fs::write(
        format!("{dir}/rust-{part}.json"),
        serde_json::to_vec(&answers).unwrap(),
    )
    .unwrap();
    println!(
        "{part}: {} cases, {diffs} differences, {known} corrupt deflate streams worded otherwise",
        cases.len()
    );
    assert_eq!(diffs, 0, "{part}: {diffs} of {} cases differ", cases.len());
}

fn s(v: &Value) -> &str {
    v.as_str().unwrap()
}

/// Go's `%v` of a `[3]bool`.
fn bools(b: &[bool; 3]) -> String {
    format!("[{} {} {}]", b[0], b[1], b[2])
}

#[test]
fn names_as_go() {
    compare("names", |i| err_text(&check_name(s(&i["name"]))));
}

#[test]
fn parse_names_as_go() {
    compare("parse-names", |i| {
        let (addr, bits) = s(&i["lan"]).split_once('/').unwrap();
        let lan = Prefix::new(addr.parse::<Ipv4Addr>().unwrap(), bits.parse().unwrap());
        match parse_names(s(&i["text"]), lan) {
            Ok(names) => String::from_utf8(render_names(&names)).unwrap(),
            Err(e) => format!("error: {e}"),
        }
    });
}

#[test]
fn boot_state_as_go() {
    compare("boot-state", |i| match parse_boot_state(s(&i["out"])) {
        Ok(b) => format!("{} {} {} | {b}", b.booted, b.reboot, bools(&b.committed)),
        Err(e) => format!("error: {e}"),
    });
}

#[test]
fn latest_release_as_go() {
    compare("latest-release", |i| {
        if let Some(v) = i.get("running") {
            return running_version(s(&v[0]), s(&v[1]), s(&v[2]));
        }
        match latest_release(s(&i["page"]), s(&i["model"])) {
            Ok(r) => format!(
                "{} {} {} {} {}",
                quote(&r.model),
                quote(&r.version),
                quote(&r.image),
                quote(&r.sha256),
                r.zip_url()
            ),
            Err(e) => format!("error: {e}"),
        }
    });
}

#[test]
fn unpack_as_go() {
    use sha2::{Digest, Sha256};
    compare("unpack", |i| {
        let z = base64::engine::general_purpose::STANDARD
            .decode(s(&i["zip"]))
            .unwrap();
        let r = &i["release"];
        let rel = Release {
            model: s(&r[0]).into(),
            version: s(&r[1]).into(),
            image: s(&r[2]).into(),
            sha256: s(&r[3]).into(),
        };
        match unpack(&z, &rel) {
            Ok(image) => {
                let sum: String = Sha256::digest(&image)
                    .iter()
                    .map(|b| format!("{b:02x}"))
                    .collect();
                format!("image {sum}")
            }
            Err(e) => format!("error: {e}"),
        }
    });
}

#[test]
fn state_as_go() {
    compare("state", |i| match decode_state(s(&i["text"]).as_bytes()) {
        Ok(st) => match gojson::marshal_indent(&st, "", "  ") {
            Ok(b) => String::from_utf8(b).unwrap(),
            Err(e) => format!("error: {e}"),
        },
        Err(e) => format!("error: {e}"),
    });
}

/// The Go side's `normalize`: a stamp from the clock (any from 2020 on) is NOW.
fn normalize(s: &str) -> String {
    let re = regex::Regex::new(r#""20[2-9][0-9]-[^"]*""#).unwrap();
    re.replace_all(s, "\"NOW\"").into_owned()
}

/// Go's `%q` of a `[]string`.
fn quotes(xs: &[String]) -> String {
    let q: Vec<String> = xs.iter().map(|x| quote(x)).collect();
    format!("[{}]", q.join(" "))
}

#[test]
fn firmware_as_go() {
    compare("firmware", |c| {
        let mut f = FakeRouter::new();
        f.booted = c["booted"].as_i64().unwrap();
        f.reboot = c["reboot"].as_i64().unwrap();
        for k in 0..3 {
            f.committed[k] = c["committed"][k].as_bool().unwrap();
        }
        f.state = s(&c["state"]).to_string();
        f.healthy = c["healthy"].as_bool().unwrap();
        f.flash_fails = c["flash_fails"].as_bool().unwrap();
        f.ignore_once = c["ignore_once"].as_bool().unwrap();
        let fail_at = c["fail_at"].as_i64().unwrap();
        let fail_out = s(&c["fail_out"]).to_string();
        let mut log = Vec::new();
        let mut n = 0;
        let mut says = Vec::new();
        let out;
        {
            let mut sh = |command: &str, stdin: Option<&[u8]>| -> (String, Option<ShellError>) {
                n += 1;
                let input = stdin.map(String::from_utf8_lossy).unwrap_or_default();
                log.push(format!("{} <{}>", quote(command), normalize(&input)));
                if n == fail_at {
                    return (
                        fail_out.clone(),
                        Some(format!("injected failure {n}").into()),
                    );
                }
                f.run(command, stdin)
            };
            let mut say = |l: &str| says.push(l.to_string());
            out = match s(&c["op"]) {
                "stage" => match stage(
                    &mut sh,
                    s(&c["image"]).as_bytes(),
                    "3006_102.10_0",
                    "3006_102.9_0",
                    &mut say,
                ) {
                    Ok(t) => format!("trial {} {} {}", t.version, t.from, t.slot),
                    Err(e) => format!("error: {e}"),
                },
                op @ ("commit" | "revert" | "died") => match read_state(&mut sh) {
                    Ok(st) if st.trial.is_some() => match op {
                        "commit" => err_text(&commit(&mut sh, &st)),
                        "revert" => err_text(&revert(&mut sh, &st, "the check failed")),
                        _ => err_text(&record_died(&mut sh, &st)),
                    },
                    r => format!("read: {}", err_text(&r)),
                },
                "failed" => err_text(&failed(&mut sh, "3006_102.10_0", &"the download failed")),
                "healthy" => err_text(&healthy(&mut sh)),
                "decide" => {
                    let st = read_state(&mut sh);
                    let bs = read_boot_state(&mut sh);
                    let step = decide(
                        st.as_ref().unwrap_or(&State::default()),
                        bs.as_ref().unwrap_or(&BootState::default()),
                    );
                    format!("{} | {} | {}", err_text(&st), err_text(&bs), step as u8)
                }
                op => panic!("unknown op {op}"),
            };
        }
        format!(
            "{out}\nsays {}\nlog {}\nrouter {} {} {} {}",
            quotes(&says),
            log.join("\n"),
            f.booted,
            f.reboot,
            bools(&f.committed),
            quote(&normalize(&f.state))
        )
    });
}
