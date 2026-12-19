// Go's text helpers the package's words and files rely on: strings.Fields and TrimSpace, and
// time.Time's stamps as UnmarshalJSON reads them, worded as its errors. Reading and writing the
// stamps is ix/base's (base/dates.h); strconv.Quote and encoding/json's escapes are ix/gotext's.
#include "base/dates.h"
#include "internal.h"
#include "platform/core.h"
#include "platform/system.h"

// ---- UTF-8

// Go's unicode.IsSpace (the White_Space property).
static bool is_space(uint32_t r) {
    switch (r) {
    case '\t':
    case '\n':
    case '\v':
    case '\f':
    case '\r':
    case ' ':
    case 0x85:
    case 0xA0:
    case 0x1680:
    case 0x2028:
    case 0x2029:
    case 0x202F:
    case 0x205F:
    case 0x3000:
        return true;
    default:
        return r >= 0x2000 && r <= 0x200A;
    }
}

size_t routerfw_fields(str line, str *fields, size_t max) {
    size_t count = 0;
    bool in = false;
    size_t start = 0;
    size_t at = 0;
    while (at < line.len) {
        size_t from = at;
        uint32_t r = gotext_next_rune(line, &at);
        bool space = !(r == 0xFFFD && at == from + 1 && (unsigned char)line.ptr[from] >= 0x80) && is_space(r);
        if (space && in) {
            if (count < max) {
                fields[count] = str_slice(line, start, from - start);
            }
            count++;
            in = false;
        } else if (!space && !in) {
            start = from;
            in = true;
        }
    }
    if (in) {
        if (count < max) {
            fields[count] = str_slice(line, start, line.len - start);
        }
        count++;
    }
    return count;
}

void routerfw_join_fields(str s, struct buf *out) {
    bool in = false;
    bool any = false;
    size_t at = 0;
    while (at < s.len) {
        size_t from = at;
        uint32_t r = gotext_next_rune(s, &at);
        bool space = !(r == 0xFFFD && at == from + 1 && (unsigned char)s.ptr[from] >= 0x80) && is_space(r);
        if (space) {
            in = false;
            continue;
        }
        if (!in && any) {
            buf_put_byte(out, ' ');
        }
        in = true;
        any = true;
        buf_put(out, str_slice(s, from, at - from));
    }
}

str routerfw_trim_space(str s) {
    size_t start = 0;
    size_t end = s.len;
    while (start < end) {
        size_t at = start;
        uint32_t r = gotext_next_rune(s, &at);
        if (!is_space(r) || (r == 0xFFFD && at == start + 1)) {
            break;
        }
        start = at;
    }
    // From the end: back over continuation bytes to a rune's start.
    while (end > start) {
        size_t begin = end - 1;
        while (begin > start && ((unsigned char)s.ptr[begin] & 0xC0) == 0x80 && end - begin < 4) {
            begin--;
        }
        size_t at = begin;
        uint32_t r = gotext_next_rune(s, &at);
        if (at != end || !is_space(r)) {
            break;
        }
        end = begin;
    }
    return str_slice(s, start, end - start);
}

// ---- Stamps

// time's own quote, which its parse errors use: a byte past ASCII or below space as \x, and " and
// \ escaped.
static void time_quote(str s, struct buf *out) {
    buf_put_byte(out, '"');
    for (size_t i = 0; i < s.len; i++) {
        unsigned char c = (unsigned char)s.ptr[i];
        if (c >= 0x80 || c < ' ') {
            buf_format(out, "\\x%02x", c);
            continue;
        }
        if (c == '"' || c == '\\') {
            buf_put_byte(out, '\\');
        }
        buf_put_byte(out, (char)c);
    }
    buf_put_byte(out, '"');
}

// A ParseError with no message: value read against layout element as element of the value.
STATUS static enum status cannot_parse(str value, str value_elem, const char *layout_elem, struct error *err) {
    struct buf b;
    buf_init(&b, alloc_heap());
    buf_put(&b, STR("parsing time "));
    time_quote(value, &b);
    buf_put(&b, STR(" as "));
    time_quote(STR(DATE_RFC3339), &b);
    buf_put(&b, STR(": cannot parse "));
    time_quote(value_elem, &b);
    buf_put(&b, STR(" as "));
    time_quote(str_from(layout_elem), &b);
    error_set(err, "%.*s", ROUTERFW_S(buf_str(&b)));
    buf_drop(&b);
    return status_failed;
}

// A ParseError with a message: what follows the quoted value.
STATUS static enum status parse_message(str value, const char *message, str extra, struct error *err) {
    struct buf b;
    buf_init(&b, alloc_heap());
    buf_put(&b, STR("parsing time "));
    time_quote(value, &b);
    buf_put(&b, str_from(message));
    if (extra.ptr != nullptr) {
        time_quote(extra, &b);
    }
    error_set(err, "%.*s", ROUTERFW_S(buf_str(&b)));
    buf_drop(&b);
    return status_failed;
}

static bool digit(str s, size_t i) {
    return i < s.len && s.ptr[i] >= '0' && s.ptr[i] <= '9';
}

static int64_t num2(str s, size_t i) {
    return (s.ptr[i] - '0') * 10 + (s.ptr[i + 1] - '0');
}

// Go's getnum: two digits when fixed, else one or two.
static bool number(str *s, bool fixed, int64_t *n) {
    if (!digit(*s, 0)) {
        return false;
    }
    if (!digit(*s, 1)) {
        if (fixed) {
            return false;
        }
        *n = s->ptr[0] - '0';
        *s = str_slice(*s, 1, s->len - 1);
        return true;
    }
    *n = num2(*s, 0);
    *s = str_slice(*s, 2, s->len - 2);
    return true;
}

static bool literal(str *s, char c) {
    if (s->len == 0 || s->ptr[0] != c) {
        return false;
    }
    *s = str_slice(*s, 1, s->len - 1);
    return true;
}

// Go's time.Parse(RFC3339, s), for its errors: each element of the layout in turn, and a range
// check once all are read.
STATUS static enum status general(str s, struct error *err) {
    str v = s;
    if (v.len < 4 || !digit(v, 0) || !digit(v, 1) || !digit(v, 2) || !digit(v, 3)) {
        return cannot_parse(s, v, "2006", err);
    }
    int64_t year = num2(v, 0) * 100 + num2(v, 2);
    v = str_slice(v, 4, v.len - 4);
    int64_t month, day, hour, min, sec;
    struct {
        const char *elem;
        int64_t *into;
        char prefix;
        bool fixed;
    } steps[] = {
        {"01", &month, '-', true}, {"02", &day, '-', true}, {"15", &hour, 'T', false},
        {"04", &min, ':', true},   {"05", &sec, ':', true},
    };
    for (size_t i = 0; i < sizeof steps / sizeof steps[0]; i++) {
        char prefix[2] = {steps[i].prefix, 0};
        if (!literal(&v, steps[i].prefix)) {
            return cannot_parse(s, v, prefix, err);
        }
        if (!number(&v, steps[i].fixed, steps[i].into)) {
            return cannot_parse(s, v, steps[i].elem, err);
        }
        if (steps[i].into == &month && (month < 1 || month > 12)) {
            return parse_message(s, ": month out of range", (str){}, err);
        }
        if (steps[i].into == &hour && hour >= 24) {
            return parse_message(s, ": hour out of range", (str){}, err);
        }
        if (steps[i].into == &min && min >= 60) {
            return parse_message(s, ": minute out of range", (str){}, err);
        }
        if (steps[i].into == &sec && sec >= 60) {
            return parse_message(s, ": second out of range", (str){}, err);
        }
    }
    // A fraction after the seconds, as Go's parser takes one.
    if (v.len >= 2 && (v.ptr[0] == '.' || v.ptr[0] == ',') && digit(v, 1)) {
        size_t n = 1;
        while (digit(v, n)) {
            n++;
        }
        v = str_slice(v, n, v.len - n);
    }
    if (v.len >= 1 && v.ptr[0] == 'Z') {
        v = str_slice(v, 1, v.len - 1);
    } else if (v.len >= 6 && (v.ptr[0] == '+' || v.ptr[0] == '-') && v.ptr[3] == ':' && digit(v, 1) && digit(v, 2) &&
               digit(v, 4) && digit(v, 5)) {
        if (num2(v, 1) > 24) {
            return parse_message(s, ": time zone offset hour out of range", (str){}, err);
        }
        if (num2(v, 4) > 60) {
            return parse_message(s, ": time zone offset minute out of range", (str){}, err);
        }
        v = str_slice(v, 6, v.len - 6);
    } else {
        return cannot_parse(s, v, "Z07:00", err);
    }
    if (v.len > 0) {
        return parse_message(s, ": extra text: ", v, err);
    }
    if (day < 1 || day > date_month_days(year, (int)month)) {
        return parse_message(s, ": day out of range", (str){}, err);
    }
    return status_ok;
}

enum status routerfw_stamp_check(str s, struct error *err) {
    struct date_moment m;
    if (date_rfc3339_parse(s, &m)) {
        return status_ok;
    }
    if (general(s, err) != status_ok) {
        return status_failed;
    }
    // What the layout can't check (go.dev/issue/54580), as parseStrictRFC3339 words it.
    if (s.ptr[12] == ':') {
        return cannot_parse(s, str_slice(s, 11, 1), "15", err);
    }
    if (s.ptr[19] == ',') {
        return cannot_parse(s, STR(","), ".", err);
    }
    if (s.ptr[s.len - 1] != 'Z') {
        return cannot_parse(s, str_slice(s, s.len - 6, 6), "Z07:00", err);
    }
    return cannot_parse(s, s, DATE_RFC3339, err);
}

void routerfw_stamp_now(struct buf *out) {
    struct date_moment now = date_of_ns(platform_unix_ns());
    now.offset = platform_utc_offset(now.unix);
    date_format(out, now, DATE_RFC3339_NANO);
}
