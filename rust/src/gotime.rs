//! Go's `time.Time` as its JSON reads and writes it, for the firmware record's two stamps:
//! written as `time.RFC3339Nano` (`2026-12-03T17:35:26.1234567Z`, trailing zeros of the
//! fraction dropped, `Z` for a zero offset), read as `time.Parse(time.RFC3339, …)` reads,
//! keeping the offset it was written with, with Go's error text for what it refuses.
//!
//! Only what the record needs; if more of Go's time handling is needed across the house's
//! crates it belongs in a shared crate (ATT-52), which this would move into.

use std::time::{SystemTime, UNIX_EPOCH};

/// An instant and the offset it is shown in, as a Go `time.Time` keeps them. The default
/// is Go's zero time, 0001-01-01T00:00:00Z.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Time {
    /// Seconds since 1970-01-01T00:00:00Z.
    pub unix: i64,
    pub nanos: u32,
    /// Seconds east of UTC.
    pub offset: i32,
}

impl Default for Time {
    fn default() -> Time {
        Time {
            unix: -62_135_596_800,
            nanos: 0,
            offset: 0,
        }
    }
}

const LAYOUT: &str = "2006-01-02T15:04:05Z07:00";

impl Time {
    /// Go's `time.Now().UTC()`.
    pub fn now_utc() -> Time {
        let d = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .unwrap_or_default();
        Time {
            unix: d.as_secs() as i64,
            nanos: d.subsec_nanos(),
            offset: 0,
        }
    }

    /// Go's `t.Format(time.RFC3339Nano)`.
    pub fn rfc3339_nano(&self) -> String {
        let local = self.unix + i64::from(self.offset);
        let days = local.div_euclid(86_400);
        let secs = local.rem_euclid(86_400);
        let (y, m, d) = civil_from_days(days);
        let mut out = format!(
            "{:04}-{:02}-{:02}T{:02}:{:02}:{:02}",
            y,
            m,
            d,
            secs / 3600,
            secs / 60 % 60,
            secs % 60
        );
        if self.nanos != 0 {
            let frac = format!("{:09}", self.nanos);
            out.push('.');
            out.push_str(frac.trim_end_matches('0'));
        }
        if self.offset == 0 {
            out.push('Z');
        } else {
            let zone = self.offset / 60;
            let (sign, zone) = if zone < 0 { ('-', -zone) } else { ('+', zone) };
            out.push_str(&format!("{sign}{:02}:{:02}", zone / 60, zone % 60));
        }
        out
    }

    /// Go's `time.Parse(time.RFC3339, value)`: the same values accepted, as the same instant
    /// and offset, and the same error text for the rest.
    pub fn parse_rfc3339(value: &str) -> Result<Time, String> {
        let v = value.as_bytes();
        let cannot = |value_elem: &[u8], layout_elem: &str| {
            format!(
                "parsing time {} as {}: cannot parse {} as {}",
                quote(v),
                quote(LAYOUT.as_bytes()),
                quote(value_elem),
                quote(layout_elem.as_bytes())
            )
        };
        let out_of_range = |what: &str| format!("parsing time {}: {what} out of range", quote(v));

        let mut rest = v;
        // 2006: four bytes, the first a digit, all digits.
        if rest.len() < 4 || !rest[0].is_ascii_digit() || !rest[..4].iter().all(u8::is_ascii_digit)
        {
            return Err(cannot(rest, "2006"));
        }
        let year = number(&rest[..4]);
        rest = &rest[4..];
        rest = literal(rest, b'-').ok_or_else(|| cannot(rest, "-"))?;
        // 01
        let (month, after) = getnum(rest, true).ok_or_else(|| cannot(rest, "01"))?;
        if !(1..=12).contains(&month) {
            return Err(out_of_range("month"));
        }
        rest = literal(after, b'-').ok_or_else(|| cannot(after, "-"))?;
        // 02: checked against the month once all is read.
        let (day, after) = getnum(rest, true).ok_or_else(|| cannot(rest, "02"))?;
        rest = literal(after, b'T').ok_or_else(|| cannot(after, "T"))?;
        // 15: one digit or two. The range is judged before a failed read is.
        let got = getnum(rest, false);
        let hour = got.map_or(0, |(h, _)| h);
        if hour >= 24 {
            return Err(out_of_range("hour"));
        }
        let (_, after) = got.ok_or_else(|| cannot(rest, "15"))?;
        rest = literal(after, b':').ok_or_else(|| cannot(after, ":"))?;
        // 04
        let got = getnum(rest, true);
        let minute = got.map_or(0, |(m, _)| m);
        if minute >= 60 {
            return Err(out_of_range("minute"));
        }
        let (_, after) = got.ok_or_else(|| cannot(rest, "04"))?;
        rest = literal(after, b':').ok_or_else(|| cannot(after, ":"))?;
        // 05, and a fraction the layout doesn't name, after a period or a comma.
        let (second, after) = getnum(rest, true).ok_or_else(|| cannot(rest, "05"))?;
        if second >= 60 {
            return Err(out_of_range("second"));
        }
        rest = after;
        let mut nanos = 0;
        if rest.len() >= 2 && (rest[0] == b'.' || rest[0] == b',') && rest[1].is_ascii_digit() {
            let n = 1 + rest[1..].iter().take_while(|b| b.is_ascii_digit()).count();
            // Go reads at most nine digits; the rest are dropped.
            let digits = &rest[1..n.min(10)];
            nanos = number(digits);
            for _ in digits.len()..9 {
                nanos *= 10;
            }
            rest = &rest[n..];
        }
        // Z07:00
        let offset = if rest.first() == Some(&b'Z') {
            rest = &rest[1..];
            0
        } else {
            let hold = rest;
            if rest.len() < 6 || rest[3] != b':' {
                return Err(cannot(hold, "Z07:00"));
            }
            let (sign, hh, mm) = (rest[0], &rest[1..3], &rest[4..6]);
            rest = &rest[6..];
            let hours = getnum(hh, true);
            let minutes = hours.and_then(|_| getnum(mm, true));
            let (h, m) = (hours.map_or(0, |x| x.0), minutes.map_or(0, |x| x.0));
            // Go names the minute when both are out, as it checks it last.
            if m > 60 {
                return Err(out_of_range("time zone offset minute"));
            }
            if h > 24 {
                return Err(out_of_range("time zone offset hour"));
            }
            if minutes.is_none() || !(sign == b'+' || sign == b'-') {
                return Err(cannot(hold, "Z07:00"));
            }
            let off = (h * 60 + m) * 60;
            if sign == b'-' { -off } else { off }
        };
        if !rest.is_empty() {
            return Err(format!(
                "parsing time {}: extra text: {}",
                quote(v),
                quote(rest)
            ));
        }
        if day < 1 || day > days_in(month, year) {
            return Err(out_of_range("day"));
        }
        let days = days_from_civil(year, month, day);
        let seconds = days * 86_400 + hour * 3600 + minute * 60 + second - offset;
        Ok(Time {
            unix: seconds,
            nanos: nanos as u32,
            offset: offset as i32,
        })
    }
}

fn literal(rest: &[u8], c: u8) -> Option<&[u8]> {
    match rest.first() {
        Some(&b) if b == c => Some(&rest[1..]),
        _ => None,
    }
}

fn number(digits: &[u8]) -> i64 {
    digits.iter().fold(0, |n, d| n * 10 + i64::from(d - b'0'))
}

/// Go's getnum: one or two leading digits, or exactly two when `fixed`.
fn getnum(s: &[u8], fixed: bool) -> Option<(i64, &[u8])> {
    let digit = |i: usize| s.get(i).is_some_and(u8::is_ascii_digit);
    if !digit(0) {
        return None;
    }
    if !digit(1) {
        if fixed {
            return None;
        }
        return Some((i64::from(s[0] - b'0'), &s[1..]));
    }
    Some((
        i64::from(s[0] - b'0') * 10 + i64::from(s[1] - b'0'),
        &s[2..],
    ))
}

fn days_in(month: i64, year: i64) -> i64 {
    match month {
        2 if year % 4 == 0 && (year % 100 != 0 || year % 400 == 0) => 29,
        2 => 28,
        4 | 6 | 9 | 11 => 30,
        _ => 31,
    }
}

/// Days from 1970-01-01 to the proleptic Gregorian date (Howard Hinnant's algorithm).
fn days_from_civil(year: i64, month: i64, day: i64) -> i64 {
    let y = if month <= 2 { year - 1 } else { year };
    let era = y.div_euclid(400);
    let yoe = y - era * 400;
    let mp = (month + 9) % 12;
    let doy = (153 * mp + 2) / 5 + day - 1;
    let doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    era * 146_097 + doe - 719_468
}

/// The date `days` after 1970-01-01 (the same algorithm, inverted).
fn civil_from_days(days: i64) -> (i64, i64, i64) {
    let z = days + 719_468;
    let era = z.div_euclid(146_097);
    let doe = z - era * 146_097;
    let yoe = (doe - doe / 1460 + doe / 36_524 - doe / 146_096) / 365;
    let doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    let mp = (5 * doy + 2) / 153;
    let d = doy - (153 * mp + 2) / 5 + 1;
    let m = if mp < 10 { mp + 3 } else { mp - 9 };
    let y = yoe + era * 400 + i64::from(m <= 2);
    (y, m, d)
}

/// Go's time-package quote: printable ASCII as it is with `"` and `\` escaped, each byte
/// of anything else as `\xNN`.
fn quote(s: &[u8]) -> String {
    let mut out = String::from("\"");
    for &b in s {
        if (b' '..0x80).contains(&b) {
            if b == b'"' || b == b'\\' {
                out.push('\\');
            }
            out.push(b as char);
        } else {
            out.push_str(&format!("\\x{b:02x}"));
        }
    }
    out.push('"');
    out
}

impl serde::Serialize for Time {
    /// As Go's `Time.MarshalJSON` writes it, refusing an offset of 24 hours or more, which
    /// `time.Parse` accepts but RFC 3339 has no way to write.
    fn serialize<S: serde::Serializer>(&self, s: S) -> Result<S::Ok, S::Error> {
        if self.offset.unsigned_abs() / 3600 >= 24 {
            return Err(serde::ser::Error::custom(
                "json: error calling MarshalJSON for type time.Time: Time.MarshalJSON: timezone hour outside of range [0,23]",
            ));
        }
        s.serialize_str(&self.rfc3339_nano())
    }
}

impl gojson::Decode for Time {
    fn go_type() -> String {
        "time.Time".to_string()
    }
    /// Takes the value when it is one Go's `Time.UnmarshalJSON` takes. What it refuses
    /// stops Go's decoding with its own error, which gojson's decoder can't carry, so the
    /// record's reader looks for it separately (`firmware::time_error`).
    fn decode(&mut self, v: &gojson::Json, _go: &str, _cx: &mut gojson::Cx) {
        if let gojson::Json::String(s) = v
            && let Ok(t) = Time::parse_rfc3339(s)
        {
            *self = t;
        }
    }
}
