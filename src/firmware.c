// Staging a firmware to boot once, the checks after it boots, and the router's record of trials,
// results and rejected versions (Go's firmware.go).
#include <inttypes.h>
#include <stdio.h>

#include "internal.h"
#include "platform/core.h"
#include "retry.h"

// bcm_flasher reboots itself when its filename contains linux.trx, bypassing our boot-once setup.
// Give it a different name so stage owns the reboot.
#define IMAGE_PATH "/tmp/at-home-firmware.pkgtb"
// The public name the health check resolves and fetches.
#define PROBE_HOST "www.asuswrt-merlin.net"

// Read as Go's encoding/json reads a struct: any field may be missing, and null leaves one as it was.
DECL_DESCRIBE(routerfw_trial, ROUTERFW_TRIAL, .defaulted = true, .null_empty = true);
DECL_DESCRIBE(routerfw_result, ROUTERFW_RESULT, .defaulted = true, .null_empty = true);
DECL_DESCRIBE(routerfw_state, ROUTERFW_STATE, .defaulted = true, .null_empty = true);

// One command through the shell: its output in *out (made here, the caller's to drop), and false
// with why in err when it failed.
static bool run(const struct routerfw_shell *sh, str command, const str *input, struct buf *out, struct error *err) {
    buf_init(out, alloc_heap());
    err->text[0] = 0;
    return sh->run(sh->ctx, command, input, out, err);
}

// One command whose output isn't wanted.
static bool run_quiet(const struct routerfw_shell *sh, str command, const str *input, struct error *err) {
    struct buf out;
    bool ok = run(sh, command, input, &out, err);
    buf_drop(&out);
    return ok;
}

static void own(struct buf *b, str s) {
    buf_init(b, alloc_heap());
    buf_put(b, s);
}

// A stamp read: the zero time when it was missing, else checked as Go's time.Time checks it.
STATUS static enum status read_stamp(struct buf *stamp, struct error *err) {
    if (stamp->a == nullptr) {
        own(stamp, STR(ROUTERFW_ZERO_STAMP));
        return status_ok;
    }
    return routerfw_stamp_check(buf_str(stamp), err);
}

enum status routerfw_decode_state(str data, struct routerfw_state *s, struct error *err) {
    *s = (struct routerfw_state){};
    if (decl_json_read(&routerfw_state_decl, data, s, alloc_heap(), err) != status_ok) {
        *s = (struct routerfw_state){};
        return status_failed;
    }
    enum status result = status_ok;
    if (s->trial.some) {
        result = read_stamp(&s->trial.value.started, err);
    }
    if (result == status_ok && s->last.some) {
        result = read_stamp(&s->last.value.at, err);
    }
    if (result != status_ok) {
        decl_drop(&routerfw_state_decl, s);
        *s = (struct routerfw_state){};
    }
    return result;
}

enum status routerfw_read_state(const struct routerfw_shell *sh, struct routerfw_state *s, struct error *err) {
    *s = (struct routerfw_state){};
    struct buf out;
    if (!run(sh, STR("cat " ROUTERFW_STATE_FILE " 2>/dev/null || true"), nullptr, &out, err)) {
        buf_drop(&out);
        return status_failed;
    }
    enum status result = status_ok;
    if (routerfw_trim_space(buf_str(&out)).len != 0) {
        struct error why;
        result = routerfw_decode_state(buf_str(&out), s, &why);
        if (result != status_ok) {
            error_set(err, ROUTERFW_STATE_FILE ": %s", why.text);
        }
    }
    buf_drop(&out);
    return result;
}

enum status routerfw_write_state(const struct routerfw_shell *sh, const struct routerfw_state *s,
                                 struct error *err) {
    struct buf text, b;
    buf_init(&text, alloc_heap());
    buf_init(&b, alloc_heap());
    decl_json_write(&routerfw_state_decl, s, decl_json_pretty, &text);
    gotext_json_escape(buf_str(&text), &b);
    str input = buf_str(&b);
    bool ok = run_quiet(sh,
                        STR("mkdir -p " ROUTERFW_DIR " && cat > " ROUTERFW_STATE_FILE ".new && mv " ROUTERFW_STATE_FILE
                            ".new " ROUTERFW_STATE_FILE),
                        &input, err);
    buf_drop(&text);
    buf_drop(&b);
    return ok ? status_ok : status_failed;
}

enum status routerfw_read_boot_state(const struct routerfw_shell *sh, struct routerfw_boot_state *bs,
                                     struct error *err) {
    struct buf out;
    struct error why;
    if (!run(sh, STR("bcm_bootstate 2>&1"), nullptr, &out, &why)) {
        buf_drop(&out);
        error_set(err, "bcm_bootstate: %s", why.text);
        return status_failed;
    }
    enum status s = routerfw_parse_boot_state(buf_str(&out), bs, err);
    buf_drop(&out);
    return s;
}

static bool set_boot(const struct routerfw_shell *sh, int64_t arg, struct error *err) {
    char command[64];
    int n = snprintf(command, sizeof command, "bcm_bootstate %" PRId64 " >/dev/null 2>&1", arg);
    return run_quiet(sh, (str){command, (size_t)n}, nullptr, err);
}

// Whether slot n's commit flag is set; false for a slot that isn't 1 or 2.
static bool committed(const struct routerfw_boot_state *b, int64_t n) {
    return (n == 1 || n == 2) && b->committed[n];
}

// Makes slot permanent again after a failed stage and says what the next boot runs, onto out.
static void settle(const struct routerfw_shell *sh, int64_t slot, struct buf *out) {
    struct error ignored;
    (void)set_boot(sh, routerfw_permanent(slot), &ignored);
    struct routerfw_boot_state bs;
    if (routerfw_read_boot_state(sh, &bs, &ignored) != status_ok) {
        buf_put(out, STR("the boot state can't be read back: don't reboot the router until `router firmware status` "
                         "shows it"));
    } else if (bs.reboot == slot && committed(&bs, slot)) {
        buf_format(out, "the router stays on slot %" PRId64 ", the firmware it runs now", slot);
    } else {
        buf_put(out, STR("the router reports "));
        routerfw_boot_state_text(&bs, out);
        buf_format(out, ": don't reboot it until `router firmware status` shows slot %" PRId64 " next", slot);
    }
}

// err's words, then "; " and settle's, into err.
STATUS static enum status settled(const struct routerfw_shell *sh, int64_t slot, struct buf *words, struct error *err) {
    buf_put(words, STR("; "));
    settle(sh, slot, words);
    error_set(err, "%.*s", ROUTERFW_S(buf_str(words)));
    buf_drop(words);
    return status_failed;
}

// Go's strings.Fields of out joined by spaces, the shell's error after it in parentheses; "no
// answer" when that leaves nothing. Onto line.
static void one_line(str out, const struct error *failed, struct buf *line) {
    size_t start = line->len;
    routerfw_join_fields(out, line);
    if (failed != nullptr) {
        struct buf s;
        buf_init(&s, alloc_heap());
        buf_put(&s, str_slice(buf_str(line), start, line->len - start));
        buf_format(&s, " (%s)", failed->text);
        str trimmed = routerfw_trim_space(buf_str(&s));
        line->len = start;
        buf_put(line, trimmed);
        buf_drop(&s);
    }
    if (line->len == start) {
        buf_put(line, STR("no answer"));
    }
}

static void trial_copy(const struct routerfw_trial *from, struct routerfw_trial *to) {
    own(&to->version, buf_str(&from->version));
    own(&to->from, buf_str(&from->from));
    to->slot = from->slot;
    own(&to->started, buf_str(&from->started));
}

static void say_to(void (*say)(void *, str), void *ctx, struct buf *line) {
    if (say != nullptr) {
        say(ctx, buf_str(line));
    }
    buf_clear(line);
}

enum status routerfw_stage(const struct routerfw_shell *sh, str image, str version, str from,
                           void (*say)(void *say_ctx, str line), void *say_ctx, struct routerfw_trial *t,
                           struct error *err) {
    *t = (struct routerfw_trial){};
    struct routerfw_boot_state bs;
    if (routerfw_read_boot_state(sh, &bs, err) != status_ok) {
        return status_failed;
    }
    int64_t old = bs.booted;
    struct buf words;
    buf_init(&words, alloc_heap());
    if (bs.reboot != old || !committed(&bs, old)) {
        routerfw_boot_state_text(&bs, &words);
        error_set(err, "the router isn't settled on the slot it runs (%.*s); nothing was written",
                  ROUTERFW_S(buf_str(&words)));
        buf_drop(&words);
        return status_failed;
    }
    int64_t next = routerfw_other(old);
    buf_format(&words, "copying %.*s (%zu bytes) to the router", ROUTERFW_S(version), image.len);
    say_to(say, say_ctx, &words);
    struct error why;
    if (!run_quiet(sh, STR("cat > " IMAGE_PATH), &image, &why)) {
        struct error ignored;
        (void)run_quiet(sh, STR("rm -f " IMAGE_PATH), nullptr, &ignored);
        error_set(err, "copying the image: %s", why.text);
        buf_drop(&words);
        return status_failed;
    }
    buf_format(&words, "writing it to slot %" PRId64, next);
    say_to(say, say_ctx, &words);
    struct buf out;
    bool flashed = run(sh, STR("/bin/bcm_flasher " IMAGE_PATH " 2>&1; rm -f " IMAGE_PATH), nullptr, &out, &why);
    str said = buf_str(&out);
    if (!flashed || str_find(said, STR("Image flash complete")) == said.len) {
        buf_put(&words, STR("bcm_flasher didn't finish: "));
        one_line(buf_str(&out), flashed ? nullptr : &why, &words);
        buf_drop(&out);
        return settled(sh, old, &words, err);
    }
    buf_drop(&out);
    // bcm_flasher makes the slot it wrote permanent; the running one goes back to being permanent,
    // and the new one boots once.
    if (!set_boot(sh, routerfw_permanent(old), &why)) {
        buf_format(&words, "making slot %" PRId64 " permanent again: %s", old, why.text);
        return settled(sh, old, &words, err);
    }
    if (!set_boot(sh, routerfw_once(next), &why)) {
        buf_format(&words, "setting slot %" PRId64 " to boot once: %s", next, why.text);
        return settled(sh, old, &words, err);
    }
    if (routerfw_read_boot_state(sh, &bs, &why) != status_ok) {
        buf_put(&words, str_from(why.text));
        return settled(sh, old, &words, err);
    }
    if (bs.reboot != next || !committed(&bs, old) || committed(&bs, next)) {
        buf_format(&words, "after setting slot %" PRId64 " to boot once the router reports ", next);
        routerfw_boot_state_text(&bs, &words);
        return settled(sh, old, &words, err);
    }
    struct routerfw_trial made = {};
    own(&made.version, version);
    own(&made.from, from);
    made.slot = next;
    buf_init(&made.started, alloc_heap());
    routerfw_stamp_now(&made.started);
    struct routerfw_state s;
    if (routerfw_read_state(sh, &s, &why) != status_ok) {
        decl_drop(&routerfw_trial_decl, &made);
        buf_put(&words, str_from(why.text));
        return settled(sh, old, &words, err);
    }
    if (s.trial.some) {
        decl_drop(&routerfw_trial_decl, &s.trial.value);
    }
    s.trial.some = true;
    trial_copy(&made, &s.trial.value);
    enum status wrote = routerfw_write_state(sh, &s, &why);
    decl_drop(&routerfw_state_decl, &s);
    if (wrote != status_ok) {
        decl_drop(&routerfw_trial_decl, &made);
        buf_format(&words, "recording the trial: %s", why.text);
        return settled(sh, old, &words, err);
    }
    buf_drop(&words);
    *t = made;
    return status_ok;
}

enum status routerfw_healthy(const struct routerfw_shell *sh, struct error *err) {
    struct buf out, line;
    struct error why;
    buf_init(&line, alloc_heap());
    bool ok = run(sh, STR("nslookup " PROBE_HOST " 127.0.0.1 2>&1"), nullptr, &out, &why);
    if (!ok || str_find(buf_str(&out), STR("Name:")) == out.len) {
        one_line(buf_str(&out), ok ? nullptr : &why, &line);
        error_set(err, "its DNS doesn't resolve " PROBE_HOST ": %.*s", ROUTERFW_S(buf_str(&line)));
        buf_drop(&out);
        buf_drop(&line);
        return status_failed;
    }
    buf_drop(&out);
    ok = run(sh, STR("curl -sS -o /dev/null -m 20 -w '%{http_code}' https://" PROBE_HOST "/ 2>&1"), nullptr, &out,
             &why);
    if (!ok || !str_eq(routerfw_trim_space(buf_str(&out)), STR("200"))) {
        one_line(buf_str(&out), ok ? nullptr : &why, &line);
        error_set(err, "https://" PROBE_HOST "/ doesn't answer: %.*s", ROUTERFW_S(buf_str(&line)));
        buf_drop(&out);
        buf_drop(&line);
        return status_failed;
    }
    buf_drop(&out);
    buf_drop(&line);
    return status_ok;
}

// One probe of routerfw_healthy for ix/retry, keeping its words: a failed check answers with the
// last probe's own error, as the Go's HealthyWithin did, since the record keeps it as the reason.
struct healthy_try {
    const struct routerfw_shell *sh;
    struct error last;
};

static enum retry_try try_healthy(void *context, uint32_t, struct error *err) {
    struct healthy_try *h = context;
    if (routerfw_healthy(h->sh, &h->last) == status_ok) {
        return retry_done;
    }
    // The router can't say when it is healthy, so the probe is tried again after a pause.
    error_set(err, "%s", h->last.text);
    return retry_again;
}

enum status routerfw_healthy_within(const struct routerfw_shell *sh, uint64_t within_ms, uint64_t interval_ms,
                                    struct error *err) {
    const struct retry_plan plan = {
        .what = STR("the router's health"), .limit_ms = within_ms, .first_pause_ms = interval_ms, .steady = true};
    struct healthy_try h = {.sh = sh};
    struct error why;
    if (retry_run(&plan, nullptr, try_healthy, &h, &why) != status_ok) {
        error_set(err, "%s", h.last.text);
        return status_failed;
    }
    return status_ok;
}

enum routerfw_step routerfw_decide(const struct routerfw_state *s, const struct routerfw_boot_state *b) {
    if (!s->trial.some) {
        return ROUTERFW_STEP_NOTHING;
    }
    const struct routerfw_trial *t = &s->trial.value;
    if (b->booted != t->slot) {
        return ROUTERFW_STEP_DIED;
    }
    if (committed(b, t->slot) && b->reboot == t->slot) {
        return ROUTERFW_STEP_COMMITTED;
    }
    return ROUTERFW_STEP_CHECK;
}

static const struct routerfw_trial *trial(const struct routerfw_state *s) {
    // Go dereferences the trial here; a record with none is a caller's mistake.
    if (!s->trial.some) {
        fault("routerfw: no trial in the record");
    }
    return &s->trial.value;
}

// Writes s's record with no trial, the result given as its last, and reject among its rejected
// versions when it isn't empty.
STATUS static enum status record(const struct routerfw_shell *sh, const struct routerfw_state *s, str reject, str outcome,
                          str version, str detail, struct error *err) {
    struct routerfw_state next = {.last = {.some = true}};
    for (size_t i = 0; i < s->rejected.len; i++) {
        own(DECL_PUSH(next.rejected, alloc_heap()), buf_str(&s->rejected.items[i]));
    }
    if (reject.len > 0) {
        bool had = false;
        for (size_t i = 0; i < next.rejected.len && !had; i++) {
            had = str_eq(buf_str(&next.rejected.items[i]), reject);
        }
        if (!had) {
            own(DECL_PUSH(next.rejected, alloc_heap()), reject);
        }
    }
    struct routerfw_result *r = &next.last.value;
    own(&r->outcome, outcome);
    own(&r->version, version);
    own(&r->detail, detail);
    buf_init(&r->at, alloc_heap());
    routerfw_stamp_now(&r->at);
    enum status wrote = routerfw_write_state(sh, &next, err);
    decl_drop(&routerfw_state_decl, &next);
    return wrote;
}

enum status routerfw_commit(const struct routerfw_shell *sh, const struct routerfw_state *s, struct error *err) {
    const struct routerfw_trial *t = trial(s);
    struct error why;
    if (!set_boot(sh, routerfw_permanent(t->slot), &why)) {
        error_set(err, "making slot %" PRId64 " permanent: %s", t->slot, why.text);
        return status_failed;
    }
    struct routerfw_boot_state bs;
    if (routerfw_read_boot_state(sh, &bs, err) != status_ok) {
        return status_failed;
    }
    if (bs.reboot != t->slot || !committed(&bs, t->slot)) {
        struct buf b;
        buf_init(&b, alloc_heap());
        routerfw_boot_state_text(&bs, &b);
        error_set(err, "after making slot %" PRId64 " permanent the router reports %.*s", t->slot,
                  ROUTERFW_S(buf_str(&b)));
        buf_drop(&b);
        return status_failed;
    }
    struct buf detail;
    buf_init(&detail, alloc_heap());
    buf_format(&detail, "from %.*s", ROUTERFW_S(buf_str(&t->from)));
    enum status r =
        record(sh, s, (str){}, STR("installed"), buf_str(&t->version), buf_str(&detail), err);
    buf_drop(&detail);
    return r;
}

enum status routerfw_revert(const struct routerfw_shell *sh, const struct routerfw_state *s, str why_text,
                            struct error *err) {
    const struct routerfw_trial *t = trial(s);
    int64_t old = routerfw_other(t->slot);
    struct error why;
    if (!set_boot(sh, routerfw_permanent(old), &why)) {
        error_set(err, "making slot %" PRId64 " permanent: %s", old, why.text);
        return status_failed;
    }
    struct routerfw_boot_state bs;
    if (routerfw_read_boot_state(sh, &bs, err) != status_ok) {
        return status_failed;
    }
    if (bs.reboot != old) {
        struct buf b;
        buf_init(&b, alloc_heap());
        routerfw_boot_state_text(&bs, &b);
        error_set(err, "after making slot %" PRId64 " permanent the router reports %.*s", old,
                  ROUTERFW_S(buf_str(&b)));
        buf_drop(&b);
        return status_failed;
    }
    str version = buf_str(&t->version);
    return record(sh, s, version, STR("rolled back"), version, why_text, err);
}

enum status routerfw_record_died(const struct routerfw_shell *sh, const struct routerfw_state *s,
                                 struct error *err) {
    const struct routerfw_trial *t = trial(s);
    struct buf why;
    buf_init(&why, alloc_heap());
    buf_format(&why, "the router came back running %.*s: %.*s never finished booting", ROUTERFW_S(buf_str(&t->from)),
               ROUTERFW_S(buf_str(&t->version)));
    str version = buf_str(&t->version);
    enum status r = record(sh, s, version, STR("rolled back"), version, buf_str(&why), err);
    buf_drop(&why);
    return r;
}

enum status routerfw_failed(const struct routerfw_shell *sh, str version, str failed_with, struct error *err) {
    struct routerfw_state s;
    struct error rerr;
    if (routerfw_read_state(sh, &s, &rerr) != status_ok) {
        // Go's errors.Join: one error per line.
        error_set(err, "%.*s\n%s", ROUTERFW_S(failed_with), rerr.text);
        return status_failed;
    }
    if (s.last.some) {
        decl_drop(&routerfw_result_decl, &s.last.value);
    }
    s.last.some = true;
    struct routerfw_result *r = &s.last.value;
    *r = (struct routerfw_result){};
    own(&r->outcome, STR("failed"));
    own(&r->version, version);
    own(&r->detail, failed_with);
    buf_init(&r->at, alloc_heap());
    routerfw_stamp_now(&r->at);
    enum status wrote = routerfw_write_state(sh, &s, err);
    decl_drop(&routerfw_state_decl, &s);
    return wrote;
}
