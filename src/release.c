// Asuswrt-Merlin's current release for a model, fetched and checked against both its SHA-256s
// (Go's release.go).
#include <inttypes.h>
#include "routerfw_doors.h"

#include "base/codec.h"
#include "internal.h"
#include "pcre2_world.h"

void routerfw_release_drop(struct routerfw_release *r) {
    buf_drop(&r->model);
    buf_drop(&r->version);
    buf_drop(&r->image);
    buf_drop(&r->sha256);
    *r = (struct routerfw_release){};
}

void routerfw_release_zip_url(const struct routerfw_release *r, struct buf *out) {
    str model = buf_str(&r->model);
    str version = buf_str(&r->version);
    buf_format(out, "https://sourceforge.net/projects/asuswrt-merlin/files/%.*s/Release/%.*s_%.*s.zip/download",
               ROUTERFW_S(model), ROUTERFW_S(model), ROUTERFW_S(version));
}

// What comes before sep in s, or s when sep isn't in it; *after, when given, what follows it.
static str before(str s, str sep, bool *found, str *after) {
    size_t at = str_find(s, sep);
    *found = at < s.len || (sep.len == 0);
    if (!*found) {
        return s;
    }
    if (after != nullptr) {
        *after = str_slice(s, at + sep.len, s.len - at - sep.len);
    }
    return str_slice(s, 0, at);
}

// Go's regexp.QuoteMeta: \.+*?()|[]{}^$ escaped.
static void quote_meta(str s, struct buf *out) {
    for (size_t i = 0; i < s.len; i++) {
        char c = s.ptr[i];
        switch (c) {
        case '\\':
        case '.':
        case '+':
        case '*':
        case '?':
        case '(':
        case ')':
        case '|':
        case '[':
        case ']':
        case '{':
        case '}':
        case '^':
        case '$':
            buf_put_byte(out, '\\');
            break;
        default:
            break;
        }
        buf_put_byte(out, c);
    }
}

static str release_group(str s, const PCRE2_SIZE *ov, size_t n) {
    size_t start = ov[2 * n];
    return str_slice(s, start, ov[2 * n + 1] - start);
}

static void set_buf(struct buf *b, str s) {
    buf_init(b, alloc_heap());
    buf_put(b, s);
}

enum status routerfw_latest_release(str page, str model, struct routerfw_release *r, struct error *err) {
    *r = (struct routerfw_release){};
    bool found;
    str block;
    (void)before(page, STR("Latest release:"), &found, &block);
    if (!found) {
        error_set(err, ROUTERFW_DOWNLOAD_PAGE " has no \"Latest release:\" block");
        return status_failed;
    }
    block = before(block, STR("Latest beta:"), &found, nullptr);
    block = before(block, STR("No longer supported:"), &found, nullptr);
    // Go's \s and \d are ASCII only, so they are spelled out.
    struct buf pattern;
    buf_init(&pattern, alloc_heap());
    buf_put(&pattern, STR("([0-9a-f]{64})[\\t\\n\\f\\r ]+("));
    quote_meta(model, &pattern);
    buf_put(&pattern, STR("_([0-9]+_[0-9.]+_[0-9A-Za-z]+)_[A-Za-z0-9_]*\\.pkgtb)"));
    pcre2_general_context *gc = pcre2_world_context(alloc_heap());
    pcre2_compile_context *cc = pcre2_compile_context_create(gc);
    if (cc == nullptr) {
        fault("routerfw: PCRE2 made no compile context");
    }
    int code;
    PCRE2_SIZE at;
    pcre2_code *re = pcre2_compile((PCRE2_SPTR)pattern.ptr, pattern.len, 0, &code, &at, cc);
    pcre2_compile_context_free(cc);
    if (re == nullptr) {
        fault("routerfw: an escaped model made a pattern that doesn't compile (%d)", code);
    }
    pcre2_match_data *md = pcre2_match_data_create_from_pattern(re, nullptr);
    if (md == nullptr) {
        fault("routerfw: PCRE2 made no match data");
    }
    size_t matches = 0;
    for (PCRE2_SIZE from = 0; pcre2_match(re, (PCRE2_SPTR)block.ptr, block.len, from, 0, md, nullptr) > 0;) {
        const PCRE2_SIZE *ov = pcre2_get_ovector_pointer(md);
        if (matches == 0) {
            set_buf(&r->model, model);
            set_buf(&r->sha256, release_group(block, ov, 1));
            set_buf(&r->image, release_group(block, ov, 2));
            set_buf(&r->version, release_group(block, ov, 3));
        }
        matches++;
        from = ov[1];
    }
    pcre2_match_data_free(md);
    pcre2_code_free(re);
    pcre2_general_context_free(gc);
    buf_drop(&pattern);
    if (matches != 1) {
        routerfw_release_drop(r);
        error_set(err, ROUTERFW_DOWNLOAD_PAGE " lists %zu %.*s images, not one", matches, ROUTERFW_S(model));
        return status_failed;
    }
    return status_ok;
}

void routerfw_running_version(str firmver, str buildno, str extendno, struct buf *out) {
    for (size_t i = 0; i < firmver.len; i++) {
        if (firmver.ptr[i] != '.') {
            buf_put_byte(out, firmver.ptr[i]);
        }
    }
    buf_format(out, "_%.*s_%.*s", ROUTERFW_S(buildno), ROUTERFW_S(extendno));
}

// The body at url, refused past limit bytes, onto out.
STATUS static enum status get(struct netclient_client *client, str url, uint64_t limit, struct buf *out,
                       struct error *err) {
    struct netclient_header agent = {STR("User-Agent"), STR("at-home-tools router firmware")};
    struct netclient_request req = {.url = url, .headers = &agent, .header_count = 1};
    struct netclient_response *resp;
    struct netclient_error nerr;
    // Merlin's page or SourceForge's image, through its door (doors.h), or a test's stand-in on loopback.
    struct netclient_client *c = client != nullptr ? client : netclient_shared();
    struct decl_door_test stand_in;
    str rest;
    enum status sent;
    if (decl_door_stand_in(url, &stand_in)) {
        sent = routerfw_door_merlin(&stand_in, c, &req, &resp, &nerr);
    } else if (decl_door_fits(str_from(routerfw_door_merlin_far), url, &rest)) {
        sent = routerfw_door_merlin(nullptr, c, &req, &resp, &nerr);
    } else if (decl_door_fits(str_from(routerfw_door_sourceforge_far), url, &rest)) {
        sent = routerfw_door_sourceforge(nullptr, c, &req, &resp, &nerr);
    } else {
        error_set(err, "%.*s: routerfw reaches only Merlin's download page and SourceForge (its doors)", ROUTERFW_S(url));
        return status_failed;
    }
    if (sent != status_ok) {
        str why = netclient_error_text(&nerr);
        error_set(err, "%.*s", ROUTERFW_S(why));
        return status_failed;
    }
    if (netclient_response_status(resp) != 200) {
        str line = netclient_response_status_line(resp);
        error_set(err, "GET %.*s: %.*s", ROUTERFW_S(url), ROUTERFW_S(line));
        netclient_response_free(resp);
        return status_failed;
    }
    // At most limit + 1 bytes, as the Rust's take(limit + 1) reads.
    size_t start = out->len;
    enum status s = status_ok;
    for (;;) {
        char chunk[32 * 1024];
        uint64_t room = limit + 1 - (out->len - start);
        size_t got;
        if (room == 0) {
            break;
        }
        if (netclient_response_read(resp, chunk, room < sizeof chunk ? (size_t)room : sizeof chunk, &got, &nerr) !=
            status_ok) {
            str why = netclient_error_text(&nerr);
            error_set(err, "GET %.*s: %.*s", ROUTERFW_S(url), ROUTERFW_S(why));
            s = status_failed;
            break;
        }
        if (got == 0) {
            break;
        }
        buf_put(out, (str){chunk, got});
    }
    netclient_response_free(resp);
    if (s == status_ok && out->len - start > limit) {
        error_set(err, "GET %.*s: larger than %" PRIu64 " bytes", ROUTERFW_S(url), limit);
        s = status_failed;
    }
    return s;
}

enum status routerfw_latest(struct netclient_client *client, str model, struct routerfw_release *r,
                            struct error *err) {
    *r = (struct routerfw_release){};
    struct buf page;
    buf_init(&page, alloc_heap());
    enum status s = get(client, STR(ROUTERFW_DOWNLOAD_PAGE), (uint64_t)4 << 20, &page, err);
    if (s == status_ok) {
        s = routerfw_latest_release(buf_str(&page), model, r, err);
    }
    buf_drop(&page);
    return s;
}

enum status routerfw_download(struct netclient_client *client, const struct routerfw_release *r, struct buf *out,
                              struct error *err) {
    struct buf url, z;
    buf_init(&url, alloc_heap());
    buf_init(&z, alloc_heap());
    routerfw_release_zip_url(r, &url);
    enum status s = get(client, buf_str(&url), (uint64_t)256 << 20, &z, err);
    if (s == status_ok) {
        s = routerfw_unpack(buf_str(&z), r, out, err);
    }
    buf_drop(&url);
    buf_drop(&z);
    return s;
}

// The entry name of the archive onto out, worded as Unpack words a failure.
STATUS static enum status read_entry(const struct routerfw_zip *z, str url, str name, struct buf *out, struct error *err) {
    bool found;
    struct error why;
    if (routerfw_zip_read(z, name, out, &found, &why) == status_ok) {
        return status_ok;
    }
    if (!found) {
        error_set(err, "%.*s has no %.*s", ROUTERFW_S(url), ROUTERFW_S(name));
    } else {
        error_set(err, "%s", why.text);
    }
    return status_failed;
}

enum status routerfw_unpack(str archive, const struct routerfw_release *r, struct buf *out, struct error *err) {
    struct buf url;
    buf_init(&url, alloc_heap());
    routerfw_release_zip_url(r, &url);
    struct routerfw_zip z;
    struct error why;
    if (routerfw_zip_open(archive, &z, &why) != status_ok) {
        error_set(err, "%.*s: %s", ROUTERFW_S(buf_str(&url)), why.text);
        buf_drop(&url);
        return status_failed;
    }
    struct buf image, sums, got;
    buf_init(&image, alloc_heap());
    buf_init(&sums, alloc_heap());
    buf_init(&got, alloc_heap());
    str image_name = buf_str(&r->image);
    enum status s = read_entry(&z, buf_str(&url), image_name, &image, err);
    if (s == status_ok) {
        s = read_entry(&z, buf_str(&url), STR("sha256sum.sha256"), &sums, err);
    }
    if (s == status_ok) {
        struct sha256_digest sum = sha256_str(buf_str(&image));
        hex_encode(&got, (str){(const char *)sum.bytes, sizeof sum.bytes});
        if (!str_eq(buf_str(&got), buf_str(&r->sha256))) {
            error_set(err, "%.*s's SHA-256 is %.*s; " ROUTERFW_DOWNLOAD_PAGE " gives %.*s", ROUTERFW_S(image_name),
                      ROUTERFW_S(buf_str(&got)), ROUTERFW_S(buf_str(&r->sha256)));
            s = status_failed;
        }
    }
    if (s == status_ok) {
        bool listed = false;
        str text = buf_str(&sums);
        size_t start = 0;
        for (size_t i = 0; i <= text.len; i++) {
            if (i < text.len && text.ptr[i] != '\n') {
                continue;
            }
            str f[2];
            if (routerfw_fields(str_slice(text, start, i - start), f, 2) == 2) {
                str name = f[1].len > 0 && f[1].ptr[0] == '*' ? str_slice(f[1], 1, f[1].len - 1) : f[1];
                if (str_eq(name, image_name)) {
                    listed = str_eq(f[0], buf_str(&got));
                }
            }
            start = i + 1;
        }
        if (!listed) {
            error_set(err, "%.*s's SHA-256 %.*s isn't the one its archive's sha256sum.sha256 lists",
                      ROUTERFW_S(image_name), ROUTERFW_S(buf_str(&got)));
            s = status_failed;
        }
    }
    if (s == status_ok) {
        buf_put(out, buf_str(&image));
    }
    buf_drop(&image);
    buf_drop(&sums);
    buf_drop(&got);
    routerfw_zip_drop(&z);
    buf_drop(&url);
    return s;
}
