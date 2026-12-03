//! Go's `%q` (`strconv.Quote`), which routerfw's errors quote a name or a line with.

use std::fmt::Write as _;

use unicode_general_category::{GeneralCategory, get_general_category};

/// Go's `strconv.Quote`: a printable character as it is, `"` and `\` escaped, Go's short
/// escapes, other control characters as `\xNN`, and anything else not printable as
/// `\uNNNN` or `\UNNNNNNNN`.
pub(crate) fn quote(s: &str) -> String {
    let mut out = String::from('"');
    for c in s.chars() {
        match c {
            '"' => out.push_str("\\\""),
            '\\' => out.push_str("\\\\"),
            c if printable(c) => out.push(c),
            '\x07' => out.push_str("\\a"),
            '\x08' => out.push_str("\\b"),
            '\x0c' => out.push_str("\\f"),
            '\n' => out.push_str("\\n"),
            '\r' => out.push_str("\\r"),
            '\t' => out.push_str("\\t"),
            '\x0b' => out.push_str("\\v"),
            c if (c as u32) < 0x20 || c as u32 == 0x7f => {
                let _ = write!(out, "\\x{:02x}", c as u32);
            }
            c if (c as u32) < 0x10000 => {
                let _ = write!(out, "\\u{:04x}", c as u32);
            }
            c => {
                let _ = write!(out, "\\U{:08x}", c as u32);
            }
        }
    }
    out.push('"');
    out
}

/// Go's `strconv.IsPrint`: letters, marks, numbers, punctuation, symbols and the ASCII space.
fn printable(c: char) -> bool {
    use GeneralCategory::*;
    c == ' '
        || matches!(
            get_general_category(c),
            UppercaseLetter
                | LowercaseLetter
                | TitlecaseLetter
                | ModifierLetter
                | OtherLetter
                | NonspacingMark
                | SpacingMark
                | EnclosingMark
                | DecimalNumber
                | LetterNumber
                | OtherNumber
                | ConnectorPunctuation
                | DashPunctuation
                | OpenPunctuation
                | ClosePunctuation
                | InitialPunctuation
                | FinalPunctuation
                | OtherPunctuation
                | MathSymbol
                | CurrencySymbol
                | ModifierSymbol
                | OtherSymbol
        )
}

#[cfg(test)]
mod tests {
    use super::*;

    // What Go's %q printed for the same text.
    #[test]
    fn quote_is_gos_percent_q() {
        let b = char::from(0x5c); // a backslash: Go's escapes, spelled so none is read here
        assert_eq!(quote("https://example.com/"), r#""https://example.com/""#);
        assert_eq!(
            quote("https://x/\x01é\u{a0}\u{200b}\"\\"),
            format!(r#""https://x/{b}x01é{b}u00a0{b}u200b{b}"{b}{b}""#)
        );
        assert_eq!(quote("\t\n\r\x07\x7f"), r#""\t\n\r\a\x7f""#);
        assert_eq!(
            quote("\u{e000}\u{f0000}"),
            format!(r#""{b}ue000{b}U000f0000""#)
        );
    }
}
