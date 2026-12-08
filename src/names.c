// The home names file the router's dnsmasq reads (Go's names.go).
#include <string.h>

#include "internal.h"

bool routerfw_prefix_contains(struct routerfw_prefix p, const uint8_t ip[4]) {
    if (p.bits > 32) {
        return false;
    }
    uint32_t mask = p.bits == 0 ? 0 : UINT32_MAX << (32 - p.bits);
    uint32_t a = (uint32_t)p.addr[0] << 24 | (uint32_t)p.addr[1] << 16 | (uint32_t)p.addr[2] << 8 | p.addr[3];
    uint32_t b = (uint32_t)ip[0] << 24 | (uint32_t)ip[1] << 16 | (uint32_t)ip[2] << 8 | ip[3];
    return (a & mask) == (b & mask);
}

void routerfw_prefix_text(struct routerfw_prefix p, struct buf *out) {
    if (p.bits > 32) {
        buf_put(out, STR("invalid Prefix"));
        return;
    }
    buf_format(out, "%u.%u.%u.%u/%u", p.addr[0], p.addr[1], p.addr[2], p.addr[3], p.bits);
}

// ^[a-z0-9]([a-z0-9-]*[a-z0-9])?$
static bool label(str l) {
    if (l.len == 0) {
        return false;
    }
    for (size_t i = 0; i < l.len; i++) {
        char c = l.ptr[i];
        bool end = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
        if (!end && (c != '-' || i == 0 || i == l.len - 1)) {
            return false;
        }
    }
    return true;
}

enum status routerfw_check_name(str name, struct error *err) {
    str suffix = STR(".romaine.life");
    if (name.len < suffix.len || !str_eq(str_slice(name, name.len - suffix.len, suffix.len), suffix)) {
        struct buf q;
        buf_init(&q, alloc_heap());
        routerfw_quote(name, &q);
        error_set(err, "%.*s isn't under " ROUTERFW_NAMES_DOMAIN, ROUTERFW_S(buf_str(&q)));
        buf_drop(&q);
        return status_failed;
    }
    str rest = str_slice(name, 0, name.len - suffix.len);
    size_t start = 0;
    bool plain = true;
    for (size_t i = 0; i <= rest.len && plain; i++) {
        if (i == rest.len || rest.ptr[i] == '.') {
            plain = label(str_slice(rest, start, i - start));
            start = i + 1;
        }
    }
    if (!plain) {
        struct buf q;
        buf_init(&q, alloc_heap());
        routerfw_quote(name, &q);
        error_set(err, "%.*s isn't a plain host name", ROUTERFW_S(buf_str(&q)));
        buf_drop(&q);
        return status_failed;
    }
    return status_ok;
}

// Where name is in names, or where it would go; *found says which.
static size_t name_at(const struct routerfw_names *names, str name, bool *found) {
    size_t lo = 0, hi = names->len;
    *found = false;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        int c = str_compare(buf_str(&names->items[mid].name), name);
        if (c == 0) {
            *found = true;
            return mid;
        }
        if (c < 0) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    return lo;
}

void routerfw_names_put(struct routerfw_names *names, str name, str addr) {
    bool found;
    size_t at = name_at(names, name, &found);
    if (found) {
        buf_clear(&names->items[at].addr);
        buf_put(&names->items[at].addr, addr);
        return;
    }
    if (names->len == names->cap) {
        size_t cap = names->cap == 0 ? 8 : names->cap * 2;
        names->items = names->items == nullptr ? ALLOC(alloc_heap(), struct routerfw_name, cap)
                                               : ALLOC_RESIZE(alloc_heap(), names->items, names->cap, cap);
        names->cap = cap;
    }
    memmove(&names->items[at + 1], &names->items[at], (names->len - at) * sizeof names->items[0]);
    names->len++;
    struct routerfw_name *n = &names->items[at];
    buf_init(&n->name, alloc_heap());
    buf_init(&n->addr, alloc_heap());
    buf_put(&n->name, name);
    buf_put(&n->addr, addr);
}

bool routerfw_names_get(const struct routerfw_names *names, str name, str *addr) {
    bool found;
    size_t at = name_at(names, name, &found);
    if (found) {
        *addr = buf_str(&names->items[at].addr);
    }
    return found;
}

void routerfw_names_drop(struct routerfw_names *names) {
    for (size_t i = 0; i < names->len; i++) {
        buf_drop(&names->items[i].name);
        buf_drop(&names->items[i].addr);
    }
    if (names->items != nullptr) {
        ALLOC_DROP(alloc_heap(), names->items, names->cap);
    }
    *names = (struct routerfw_names){};
}

void routerfw_render_names(const struct routerfw_names *names, struct buf *out) {
    buf_put(out,
            STR("# Home names, written by homesvc (romaine-life/at-home-tools); dnsmasq reads it as addn-hosts.\n"));
    for (size_t i = 0; i < names->len; i++) {
        buf_put(out, buf_str(&names->items[i].addr));
        buf_put_byte(out, ' ');
        buf_put(out, buf_str(&names->items[i].name));
        buf_put_byte(out, '\n');
    }
}

// An address Go's netip.ParseAddr reads as IPv4: four decimal fields, each at most 255 and without
// a leading zero. Anything else it reads is IPv6, which no LAN here holds.
static bool parse_ipv4(str s, uint8_t out[4]) {
    size_t pos = 0;
    uint32_t val = 0;
    int digits = 0;
    for (size_t i = 0; i < s.len; i++) {
        char c = s.ptr[i];
        if (c >= '0' && c <= '9') {
            if (digits == 1 && val == 0) {
                return false;
            }
            val = val * 10 + (uint32_t)(c - '0');
            digits++;
            if (val > 255) {
                return false;
            }
        } else if (c == '.') {
            if (i == 0 || i == s.len - 1 || s.ptr[i - 1] == '.' || pos == 3) {
                return false;
            }
            out[pos++] = (uint8_t)val;
            val = 0;
            digits = 0;
        } else {
            return false;
        }
    }
    if (pos < 3 || digits == 0) {
        return false;
    }
    out[3] = (uint8_t)val;
    return true;
}

enum status routerfw_parse_names(str text, struct routerfw_prefix lan, struct routerfw_names *out,
                                 struct error *err) {
    *out = (struct routerfw_names){};
    struct buf q;
    buf_init(&q, alloc_heap());
    enum status result = status_ok;
    size_t start = 0;
    size_t n = 0;
    for (size_t i = 0; i <= text.len && result == status_ok; i++) {
        if (i < text.len && text.ptr[i] != '\n') {
            continue;
        }
        n++;
        str line = routerfw_trim_space(str_slice(text, start, i - start));
        start = i + 1;
        if (line.len == 0 || line.ptr[0] == '#') {
            continue;
        }
        str f[2];
        buf_clear(&q);
        if (routerfw_fields(line, f, 2) != 2) {
            routerfw_quote(line, &q);
            error_set(err, "line %zu: %.*s isn't an address and one name", n, ROUTERFW_S(buf_str(&q)));
            result = status_failed;
            continue;
        }
        uint8_t ip[4];
        if (!parse_ipv4(f[0], ip) || !routerfw_prefix_contains(lan, ip)) {
            struct buf net;
            buf_init(&net, alloc_heap());
            routerfw_prefix_text(lan, &net);
            routerfw_quote(f[0], &q);
            error_set(err, "line %zu: %.*s isn't an IPv4 address in %.*s", n, ROUTERFW_S(buf_str(&q)),
                      ROUTERFW_S(buf_str(&net)));
            buf_drop(&net);
            result = status_failed;
            continue;
        }
        struct error why;
        if (routerfw_check_name(f[1], &why) != status_ok) {
            error_set(err, "line %zu: %s", n, why.text);
            result = status_failed;
            continue;
        }
        str had;
        if (routerfw_names_get(out, f[1], &had) && !str_eq(had, f[0])) {
            error_set(err, "line %zu: %.*s is named twice", n, ROUTERFW_S(f[1]));
            result = status_failed;
            continue;
        }
        routerfw_names_put(out, f[1], f[0]);
    }
    buf_drop(&q);
    if (result != status_ok) {
        routerfw_names_drop(out);
    }
    return result;
}
