// Go's text helpers the package's words and files rely on: strconv.Quote, encoding/json's string
// escapes, strings.Fields and TrimSpace, and time.Time's stamps as UnmarshalJSON reads and
// MarshalJSON writes them; and the image's SHA-256.
#include <inttypes.h>
#include <psa/crypto.h>

#include "internal.h"
#include "platform/core.h"
#include "platform/system.h"

// ---- UTF-8

// The rune at *at, moving past it; U+FFFD, one byte on, for a byte that doesn't start valid UTF-8.
static uint32_t next_rune(str s, size_t *at) {
    size_t i = *at;
    unsigned char b0 = (unsigned char)s.ptr[i];
    if (b0 < 0x80) {
        *at = i + 1;
        return b0;
    }
    size_t n;
    uint32_t r, least;
    if (b0 >= 0xC2 && b0 <= 0xDF) {
        n = 2;
        r = b0 & 0x1Fu;
        least = 0x80;
    } else if (b0 >= 0xE0 && b0 <= 0xEF) {
        n = 3;
        r = b0 & 0x0Fu;
        least = 0x800;
    } else if (b0 >= 0xF0 && b0 <= 0xF4) {
        n = 4;
        r = b0 & 0x07u;
        least = 0x10000;
    } else {
        *at = i + 1;
        return 0xFFFD;
    }
    if (i + n > s.len) {
        *at = i + 1;
        return 0xFFFD;
    }
    for (size_t k = 1; k < n; k++) {
        unsigned char b = (unsigned char)s.ptr[i + k];
        if ((b & 0xC0) != 0x80) {
            *at = i + 1;
            return 0xFFFD;
        }
        r = (r << 6) | (b & 0x3Fu);
    }
    if (r < least || r > 0x10FFFF || (r >= 0xD800 && r <= 0xDFFF)) {
        *at = i + 1;
        return 0xFFFD;
    }
    *at = i + n;
    return r;
}

static void put_rune(struct buf *out, uint32_t r) {
    if (r < 0x80) {
        buf_put_byte(out, (char)r);
    } else if (r < 0x800) {
        buf_put_byte(out, (char)(0xC0 | (r >> 6)));
        buf_put_byte(out, (char)(0x80 | (r & 0x3F)));
    } else if (r < 0x10000) {
        buf_put_byte(out, (char)(0xE0 | (r >> 12)));
        buf_put_byte(out, (char)(0x80 | ((r >> 6) & 0x3F)));
        buf_put_byte(out, (char)(0x80 | (r & 0x3F)));
    } else {
        buf_put_byte(out, (char)(0xF0 | (r >> 18)));
        buf_put_byte(out, (char)(0x80 | ((r >> 12) & 0x3F)));
        buf_put_byte(out, (char)(0x80 | ((r >> 6) & 0x3F)));
        buf_put_byte(out, (char)(0x80 | (r & 0x3F)));
    }
}

// Go's unicode.IsPrint past ASCII, as far as quoting needs it: the format, separator and private
// characters and the noncharacters are not; a code point Unicode hasn't assigned counts as one.
static bool printable(uint32_t r) {
    if (r <= 0xA0 || r == 0xAD || r == 0x1680 || r == 0x061C || r == 0x06DD || r == 0x070F || r == 0x180E ||
        r == 0xFEFF) {
        return false;
    }
    if ((r >= 0x0600 && r <= 0x0605) || (r >= 0x2000 && r <= 0x200F) || (r >= 0x2028 && r <= 0x202F) ||
        (r >= 0x205F && r <= 0x206F) || r == 0x3000 || (r >= 0xD800 && r <= 0xF8FF) ||
        (r >= 0xFDD0 && r <= 0xFDEF) || (r >= 0xFFF9 && r <= 0xFFFB) || (r & 0xFFFE) == 0xFFFE ||
        r >= 0xF0000 || (r >= 0xE0000 && r <= 0xE007F)) {
        return false;
    }
    return true;
}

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

void routerfw_quote(str s, struct buf *out) {
    buf_put_byte(out, '"');
    size_t at = 0;
    while (at < s.len) {
        size_t from = at;
        uint32_t r = next_rune(s, &at);
        if (r == 0xFFFD && at == from + 1 && (unsigned char)s.ptr[from] >= 0x80) {
            buf_format(out, "\\x%02x", (unsigned char)s.ptr[from]);
            continue;
        }
        if (r == '"' || r == '\\') {
            buf_put_byte(out, '\\');
            buf_put_byte(out, (char)r);
        } else if (r >= 0x20 && r < 0x7F) {
            buf_put_byte(out, (char)r);
        } else if (r >= 0x80 && printable(r)) {
            put_rune(out, r);
        } else if (r == '\a') {
            buf_put(out, STR("\\a"));
        } else if (r == '\b') {
            buf_put(out, STR("\\b"));
        } else if (r == '\f') {
            buf_put(out, STR("\\f"));
        } else if (r == '\n') {
            buf_put(out, STR("\\n"));
        } else if (r == '\r') {
            buf_put(out, STR("\\r"));
        } else if (r == '\t') {
            buf_put(out, STR("\\t"));
        } else if (r == '\v') {
            buf_put(out, STR("\\v"));
        } else if (r < ' ' || r == 0x7F) {
            buf_format(out, "\\x%02x", (unsigned)r);
        } else if (r < 0x10000) {
            buf_format(out, "\\u%04x", (unsigned)r);
        } else {
            buf_format(out, "\\U%08x", (unsigned)r);
        }
    }
    buf_put_byte(out, '"');
}

void routerfw_go_json(str in, struct buf *out) {
    for (size_t i = 0; i < in.len; i++) {
        unsigned char b = (unsigned char)in.ptr[i];
        if (b == '<' || b == '>' || b == '&') {
            buf_format(out, "\\u00%02x", b);
        } else if (b == 0xE2 && i + 2 < in.len && (unsigned char)in.ptr[i + 1] == 0x80 &&
                   ((unsigned char)in.ptr[i + 2] == 0xA8 || (unsigned char)in.ptr[i + 2] == 0xA9)) {
            buf_put(out, (unsigned char)in.ptr[i + 2] == 0xA8 ? STR("\\u2028") : STR("\\u2029"));
            i += 2;
        } else {
            buf_put_byte(out, (char)b);
        }
    }
}

size_t routerfw_fields(str line, str *fields, size_t max) {
    size_t count = 0;
    bool in = false;
    size_t start = 0;
    size_t at = 0;
    while (at < line.len) {
        size_t from = at;
        uint32_t r = next_rune(line, &at);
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
        uint32_t r = next_rune(s, &at);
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
        uint32_t r = next_rune(s, &at);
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
        uint32_t r = next_rune(s, &at);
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

#define RFC3339 "2006-01-02T15:04:05Z07:00"

// A ParseError with no message: value read against layout element as element of the value.
STATUS static enum status cannot_parse(str value, str value_elem, const char *layout_elem, struct error *err) {
    struct buf b;
    buf_init(&b, alloc_heap());
    buf_put(&b, STR("parsing time "));
    time_quote(value, &b);
    buf_put(&b, STR(" as "));
    time_quote(STR(RFC3339), &b);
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

static bool leap(int64_t year) {
    return year % 4 == 0 && (year % 100 != 0 || year % 400 == 0);
}

static int64_t days_in(int64_t month, int64_t year) {
    switch (month) {
    case 2:
        return leap(year) ? 29 : 28;
    case 4:
    case 6:
    case 9:
    case 11:
        return 30;
    default:
        return 31;
    }
}

static int64_t num2(str s, size_t i) {
    return (s.ptr[i] - '0') * 10 + (s.ptr[i + 1] - '0');
}

// Go's parseRFC3339, the strict fast path UnmarshalJSON tries first.
static bool strict(str s) {
    if (s.len < 20 || !digit(s, 0) || !digit(s, 1) || !digit(s, 2) || !digit(s, 3) || s.ptr[4] != '-' ||
        !digit(s, 5) || !digit(s, 6) || s.ptr[7] != '-' || !digit(s, 8) || !digit(s, 9) || s.ptr[10] != 'T' ||
        !digit(s, 11) || !digit(s, 12) || s.ptr[13] != ':' || !digit(s, 14) || !digit(s, 15) || s.ptr[16] != ':' ||
        !digit(s, 17) || !digit(s, 18)) {
        return false;
    }
    int64_t year = num2(s, 0) * 100 + num2(s, 2);
    int64_t month = num2(s, 5);
    int64_t day = num2(s, 8);
    if (month < 1 || month > 12 || day < 1 || day > days_in(month, year) || num2(s, 11) >= 24 ||
        num2(s, 14) >= 60 || num2(s, 17) >= 60) {
        return false;
    }
    size_t i = 19;
    if (i + 1 < s.len && s.ptr[i] == '.' && digit(s, i + 1)) {
        i++;
        while (digit(s, i)) {
            i++;
        }
    }
    str zone = str_slice(s, i, s.len - i);
    if (zone.len == 1 && zone.ptr[0] == 'Z') {
        return true;
    }
    return zone.len == 6 && (zone.ptr[0] == '+' || zone.ptr[0] == '-') && digit(zone, 1) && digit(zone, 2) &&
           zone.ptr[3] == ':' && digit(zone, 4) && digit(zone, 5) && num2(zone, 1) < 24 && num2(zone, 4) < 60;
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
    if (day < 1 || day > days_in(month, year)) {
        return parse_message(s, ": day out of range", (str){}, err);
    }
    return status_ok;
}

enum status routerfw_stamp_check(str s, struct error *err) {
    if (strict(s)) {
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
    return cannot_parse(s, s, RFC3339, err);
}

static int64_t floor_div(int64_t a, int64_t b) {
    int64_t q = a / b;
    return (a % b != 0 && (a < 0) != (b < 0)) ? q - 1 : q;
}

void routerfw_stamp_format(int64_t secs, uint32_t nanos, int32_t offset, struct buf *out) {
    int64_t local = secs + offset;
    int64_t days = floor_div(local, 86'400);
    int64_t of_day = local - days * 86'400;
    // Days since 1970-01-01 to a civil date (Howard Hinnant's civil_from_days).
    int64_t z = days + 719'468;
    int64_t era = floor_div(z, 146'097);
    int64_t doe = z - era * 146'097;
    int64_t yoe = (doe - doe / 1460 + doe / 36'524 - doe / 146'096) / 365;
    int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    int64_t mp = (5 * doy + 2) / 153;
    int64_t day = doy - (153 * mp + 2) / 5 + 1;
    int64_t month = mp < 10 ? mp + 3 : mp - 9;
    int64_t year = yoe + era * 400 + (month <= 2 ? 1 : 0);
    buf_format(out, "%04" PRId64 "-%02" PRId64 "-%02" PRId64 "T%02" PRId64 ":%02" PRId64 ":%02" PRId64, year, month,
               day, of_day / 3600, of_day / 60 % 60, of_day % 60);
    if (nanos != 0) {
        char frac[16];
        int n = snprintf(frac, sizeof frac, "%09u", (unsigned)nanos);
        while (n > 0 && frac[n - 1] == '0') {
            n--;
        }
        buf_put_byte(out, '.');
        buf_put(out, (str){frac, (size_t)n});
    }
    if (offset == 0) {
        buf_put_byte(out, 'Z');
    } else {
        int32_t east = offset < 0 ? -offset : offset;
        buf_format(out, "%c%02d:%02d", offset < 0 ? '-' : '+', (int)(east / 3600), (int)(east / 60 % 60));
    }
}

void routerfw_stamp_now(struct buf *out) {
    int64_t ns = platform_unix_ns();
    int64_t secs = floor_div(ns, 1'000'000'000);
    uint32_t nanos = (uint32_t)(ns - secs * 1'000'000'000);
    routerfw_stamp_format(secs, nanos, platform_utc_offset(secs), out);
}

// ---- SHA-256

void routerfw_sha256_hex(str data, struct buf *out) {
    struct error err;
    if (netclient_crypto_start(&err) != status_ok) {
        fault("routerfw: %s", err.text);
    }
    uint8_t hash[32];
    size_t len = 0;
    psa_status_t done = psa_hash_compute(PSA_ALG_SHA_256, (const uint8_t *)data.ptr, data.len, hash, sizeof hash, &len);
    if (done != PSA_SUCCESS || len != sizeof hash) {
        fault("routerfw: psa_hash_compute: %d", (int)done);
    }
    for (size_t i = 0; i < sizeof hash; i++) {
        buf_format(out, "%02x", hash[i]);
    }
}
