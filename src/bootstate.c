// The router's two firmware slots as bcm_bootstate reports them (Go's bootstate.go), read with
// PCRE2 through pcre2-world.
#include <inttypes.h>

#include "internal.h"
#include "pcre2_world.h"

// Go's \s is ASCII white space only, so it is spelled out.
#define WS "[\\t\\n\\f\\r ]"
static const char part_line[] = "(?m)^" WS "*(Booted|Reboot) Partition:" WS "*(First|Second)" WS "*$";
static const char commit_line[] =
    "(?m)^" WS "*(?:B>)?" WS "*(First|Second)" WS "+partition commit flag" WS "*:" WS "*([01])" WS "*$";

// The pattern, compiled with LF as the only newline, as Go's (?m) takes it; a pattern of the
// package's own that won't compile is a bug, and faults.
static pcre2_code *compile(const char *pattern, pcre2_general_context *gc) {
    pcre2_compile_context *cc = pcre2_compile_context_create(gc);
    if (cc == nullptr || pcre2_set_newline(cc, PCRE2_NEWLINE_LF) != 0) {
        fault("routerfw: PCRE2 made no compile context");
    }
    int code;
    PCRE2_SIZE at;
    pcre2_code *re = pcre2_compile((PCRE2_SPTR)pattern, PCRE2_ZERO_TERMINATED, 0, &code, &at, cc);
    pcre2_compile_context_free(cc);
    if (re == nullptr) {
        fault("routerfw: pattern %s doesn't compile at %zu (%d)", pattern, (size_t)at, code);
    }
    return re;
}

static str group(str s, const PCRE2_SIZE *ov, size_t n) {
    size_t start = ov[2 * n];
    return str_slice(s, start, ov[2 * n + 1] - start);
}

static int64_t slot(str word) {
    return str_eq(word, STR("First")) ? 1 : 2;
}

enum status routerfw_parse_boot_state(str out, struct routerfw_boot_state *s, struct error *err) {
    *s = (struct routerfw_boot_state){};
    pcre2_general_context *gc = pcre2_world_context(alloc_heap());
    pcre2_code *parts = compile(part_line, gc);
    pcre2_code *commits_re = compile(commit_line, gc);
    pcre2_match_data *md = pcre2_match_data_create(4, gc);
    if (md == nullptr) {
        fault("routerfw: PCRE2 made no match data");
    }
    // Every match in turn, as Go's FindAllStringSubmatch gives them (neither pattern matches empty).
    for (PCRE2_SIZE from = 0; pcre2_match(parts, (PCRE2_SPTR)out.ptr, out.len, from, 0, md, nullptr) > 0;) {
        const PCRE2_SIZE *ov = pcre2_get_ovector_pointer(md);
        if (str_eq(group(out, ov, 1), STR("Booted"))) {
            s->booted = slot(group(out, ov, 2));
        } else {
            s->reboot = slot(group(out, ov, 2));
        }
        from = ov[1];
    }
    int commits = 0;
    for (PCRE2_SIZE from = 0; pcre2_match(commits_re, (PCRE2_SPTR)out.ptr, out.len, from, 0, md, nullptr) > 0;) {
        const PCRE2_SIZE *ov = pcre2_get_ovector_pointer(md);
        s->committed[slot(group(out, ov, 1))] = str_eq(group(out, ov, 2), STR("1"));
        commits++;
        from = ov[1];
    }
    pcre2_match_data_free(md);
    pcre2_code_free(parts);
    pcre2_code_free(commits_re);
    pcre2_general_context_free(gc);
    if (s->booted == 0 || s->reboot == 0 || commits != 2) {
        str trimmed = routerfw_trim_space(out);
        error_set(err, "bcm_bootstate's report has no booted and reboot slot and two commit flags:\n%.*s",
                  ROUTERFW_S(trimmed));
        return status_failed;
    }
    return status_ok;
}

int64_t routerfw_other(int64_t n) {
    return 3 - n;
}

int64_t routerfw_permanent(int64_t n) {
    return 3 + 2 * n;
}

int64_t routerfw_once(int64_t n) {
    return 4 + 2 * n;
}

void routerfw_boot_state_text(const struct routerfw_boot_state *s, struct buf *out) {
    buf_format(out, "running slot %" PRId64 ", next boot slot %" PRId64 ", committed: slot 1 %s, slot 2 %s", s->booted,
               s->reboot, s->committed[1] ? "true" : "false", s->committed[2] ? "true" : "false");
}
