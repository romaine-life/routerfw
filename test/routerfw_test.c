// The Rust's tests (the Go package's, routerfw_test.go, carried over one for one, and the Rust's
// own), and checks of what the C adds: the zip reader's refusals and the stamps' words.
#include <test_harness.h>

#include <string.h>
#include <zlib.h>

#include "../src/internal.h"

static str text_of(const struct buf *b) {
    return buf_str(b);
}

// bcm_bootstate's report as the RT-BE88U printed it on 2026-11-14, booted and committed on the
// second slot.
static const char report[] = "rd_metadata: committed 2 valid 1,2 seq 11,12\n"
                             "rd_metadata: committed 2 valid 1,2 seq 11,12\n"
                             "\n"
                             "  Boot image state: rd_metadata: committed 2 valid 1,2 seq 11,12\n"
                             "BOOT_SET_PART2_IMAGE\n"
                             "  Booted Partition: Second\n"
                             "  Reboot Partition: Second\n"
                             "\n"
                             "  First  partition type           : pureUBI/GPT\n"
                             "  First  partition sequence number: 11\n"
                             "  First  partition image tag      : $imageversion:  $\n"
                             "  First  partition commit flag    : 0\n"
                             "B>Second partition type           : pureUBI/GPT\n"
                             "B>Second partition sequence number: 12\n"
                             "B>Second partition image tag      : $imageversion:  $\n"
                             "B>Second partition commit flag    : 1\n"
                             "\n"
                             "To set boot state usage: bcm_bootstate [state], where your state options are:\n"
                             "  1 or BOOT_SET_NEW_IMAGE\n";

TEST(parses_the_boot_state) {
    struct routerfw_boot_state s;
    struct error err;
    CHECK(routerfw_parse_boot_state(str_from(report), &s, &err) == status_ok);
    EXPECT(s.booted == 2 && s.reboot == 2 && !s.committed[1] && s.committed[2]);
    EXPECT(routerfw_parse_boot_state(STR("bcm_bootstate: not found"), &s, &err) != status_ok);
    EXPECT_STR_EQ(error_text(&err), STR("bcm_bootstate's report has no booted and reboot slot and two commit "
                                        "flags:\nbcm_bootstate: not found"));
    EXPECT_EQ(routerfw_permanent(1), 5);
    EXPECT_EQ(routerfw_permanent(2), 7);
    EXPECT_EQ(routerfw_once(1), 6);
    EXPECT_EQ(routerfw_once(2), 8);
}

// The router's shell as stage and the checks use it: two slots, bcm_bootstate and bcm_flasher as
// the firmware has them, and the state file.
struct fake_router {
    int64_t booted;
    int64_t reboot;
    bool committed[3];
    struct buf image;
    bool has_image;
    int64_t flashed; // the slot bcm_flasher last wrote
    struct buf state;
    bool healthy;
    bool flash_fails;
    bool ignore_once; // bcm_bootstate takes the once setting but the report doesn't change
    size_t commands;
};

static struct fake_router fake_new(void) {
    struct fake_router f = {.booted = 2, .reboot = 2, .healthy = true};
    f.committed[2] = true;
    buf_init(&f.image, alloc_heap());
    buf_init(&f.state, alloc_heap());
    return f;
}

static void fake_drop(struct fake_router *f) {
    buf_drop(&f->image);
    buf_drop(&f->state);
}

static void fake_report(const struct fake_router *f, struct buf *out) {
    buf_format(out,
               "  Booted Partition: %s\n  Reboot Partition: %s\n  First  partition commit flag    : %d\nB>Second "
               "partition commit flag    : %d\n",
               f->booted == 1 ? "First" : "Second", f->reboot == 1 ? "First" : "Second", f->committed[1] ? 1 : 0,
               f->committed[2] ? 1 : 0);
}

static void fake_permanent(struct fake_router *f, int64_t n) {
    f->committed[n] = true;
    f->committed[routerfw_other(n)] = false;
    f->reboot = n;
}

// Restarts the router: the next boot's slot runs, and a once setting is spent.
static void fake_boot(struct fake_router *f) {
    f->booted = f->reboot;
    if (!f->committed[f->reboot]) {
        f->reboot = routerfw_other(f->reboot);
    }
}

static bool starts(str s, const char *prefix) {
    str p = str_from(prefix);
    return s.len >= p.len && str_eq(str_slice(s, 0, p.len), p);
}

static bool fake_run(void *ctx, str command, const str *input, struct buf *out, struct error *err) {
    struct fake_router *f = ctx;
    f->commands++;
    if (str_eq(command, STR("bcm_bootstate 2>&1"))) {
        fake_report(f, out);
        return true;
    }
    if (starts(command, "bcm_bootstate ")) {
        int64_t n = 0;
        for (size_t i = strlen("bcm_bootstate "); i < command.len && command.ptr[i] >= '0' && command.ptr[i] <= '9';
             i++) {
            n = n * 10 + (command.ptr[i] - '0');
        }
        if (n == 5 || n == 7) {
            fake_permanent(f, (n - 3) / 2);
        } else if (n == 6 || n == 8) {
            if (!f->ignore_once) {
                f->reboot = (n - 4) / 2;
            }
        } else {
            error_set(err, "unexpected %.*s", ROUTERFW_S(command));
            return false;
        }
        return true;
    }
    if (str_eq(command, STR("cat > /tmp/at-home-firmware.pkgtb"))) {
        buf_clear(&f->image);
        buf_put(&f->image, input != nullptr ? *input : STR(""));
        f->has_image = true;
        return true;
    }
    if (starts(command, "/bin/bcm_flasher ")) {
        // The real writer selects an automatic reboot by a substring in the input filename,
        // before the caller can establish a boot-once trial.
        if (str_find(command, STR("linux.trx")) < command.len) {
            f->flashed = routerfw_other(f->booted);
            fake_permanent(f, f->flashed);
            fake_boot(f);
            error_set(err, "SSH disconnected: bcm_flasher rebooted");
            return false;
        }
        if (f->flash_fails) {
            buf_put(out, STR("ERROR!!! Failed to flash upgrade image \n"));
            return true;
        }
        f->flashed = routerfw_other(f->booted);
        fake_permanent(f, f->flashed);
        buf_put(out, STR("Image flash complete, you may reboot the board\n"));
        return true;
    }
    if (starts(command, "rm -f ")) {
        return true;
    }
    if (starts(command, "cat " ROUTERFW_STATE_FILE)) {
        buf_put(out, text_of(&f->state));
        return true;
    }
    if (starts(command, "mkdir -p " ROUTERFW_DIR)) {
        buf_clear(&f->state);
        buf_put(&f->state, input != nullptr ? *input : STR(""));
        return true;
    }
    if (starts(command, "nslookup ")) {
        if (!f->healthy) {
            buf_put(out, STR("nslookup: can't resolve 'www.asuswrt-merlin.net'\n"));
            error_set(err, "exit status 1");
            return false;
        }
        buf_put(out, STR("Name:      www.asuswrt-merlin.net\nAddress 1: 104.21.28.144\n"));
        return true;
    }
    if (starts(command, "curl ")) {
        buf_put(out, STR("200"));
        return true;
    }
    error_set(err, "unexpected command %.*s", ROUTERFW_S(command));
    return false;
}

static struct routerfw_shell sh_of(struct fake_router *f) {
    return (struct routerfw_shell){.run = fake_run, .ctx = f};
}

static bool contains(const struct error *err, const char *part) {
    str text = error_text(err);
    return str_find(text, str_from(part)) < text.len;
}

TEST(stage_sets_the_new_slot_to_boot_once) {
    struct fake_router f = fake_new();
    struct routerfw_shell sh = sh_of(&f);
    struct routerfw_trial trial;
    struct error err;
    CHECK(routerfw_stage(&sh, STR("image"), STR("3006_102.9_0"), STR("3006_102_39451"), nullptr, nullptr, &trial,
                         &err) == status_ok);
    EXPECT(f.has_image && str_eq(text_of(&f.image), STR("image")) && f.flashed == 1 && trial.slot == 1);
    EXPECT(f.reboot == 1 && f.committed[2] && !f.committed[1]);
    decl_drop(&routerfw_trial_decl, &trial);
    struct routerfw_state s;
    CHECK(routerfw_read_state(&sh, &s, &err) == status_ok);
    CHECK(s.trial.some);
    EXPECT_STR_EQ(text_of(&s.trial.value.version), STR("3006_102.9_0"));
    EXPECT_STR_EQ(text_of(&s.trial.value.from), STR("3006_102_39451"));

    // The new firmware boots and passes its check: it's kept.
    fake_boot(&f);
    struct routerfw_boot_state bs;
    CHECK(routerfw_read_boot_state(&sh, &bs, &err) == status_ok);
    EXPECT_EQ(routerfw_decide(&s, &bs), ROUTERFW_STEP_CHECK);
    CHECK(routerfw_healthy_within(&sh, 1000, 1, &err) == status_ok);
    CHECK(routerfw_commit(&sh, &s, &err) == status_ok);
    EXPECT(f.reboot == 1 && f.committed[1] && !f.committed[2]);
    decl_drop(&routerfw_state_decl, &s);
    CHECK(routerfw_read_state(&sh, &s, &err) == status_ok);
    CHECK(s.last.some);
    EXPECT(!s.trial.some);
    EXPECT_STR_EQ(text_of(&s.last.value.outcome), STR("installed"));
    EXPECT_STR_EQ(text_of(&s.last.value.version), STR("3006_102.9_0"));
    EXPECT_STR_EQ(text_of(&s.last.value.detail), STR("from 3006_102_39451"));
    decl_drop(&routerfw_state_decl, &s);
    fake_boot(&f);
    EXPECT_EQ(f.booted, 1); // the kept firmware boots
    fake_drop(&f);
}

TEST(a_failed_check_goes_back) {
    struct fake_router f = fake_new();
    struct routerfw_shell sh = sh_of(&f);
    struct routerfw_trial trial;
    struct error err;
    CHECK(routerfw_stage(&sh, STR("image"), STR("3006_102.10_0"), STR("3006_102.9_0"), nullptr, nullptr, &trial,
                         &err) == status_ok);
    decl_drop(&routerfw_trial_decl, &trial);
    fake_boot(&f);
    f.healthy = false;
    struct routerfw_state s;
    CHECK(routerfw_read_state(&sh, &s, &err) == status_ok);
    struct error herr;
    CHECK(routerfw_healthy_within(&sh, 0, 1, &herr) != status_ok);
    EXPECT(contains(&herr, "doesn't resolve"));
    CHECK(routerfw_revert(&sh, &s, error_text(&herr), &err) == status_ok);
    decl_drop(&routerfw_state_decl, &s);
    fake_boot(&f);
    EXPECT(f.booted == 2 && f.committed[2]);
    CHECK(routerfw_read_state(&sh, &s, &err) == status_ok);
    EXPECT(!s.trial.some && s.last.some);
    EXPECT_STR_EQ(text_of(&s.last.value.outcome), STR("rolled back"));
    CHECK_EQ(s.rejected.len, 1);
    EXPECT_STR_EQ(text_of(&s.rejected.items[0]), STR("3006_102.10_0"));
    decl_drop(&routerfw_state_decl, &s);
    fake_drop(&f);
}

TEST(a_firmware_that_never_boots_is_recorded) {
    struct fake_router f = fake_new();
    struct routerfw_shell sh = sh_of(&f);
    struct routerfw_trial trial;
    struct error err;
    CHECK(routerfw_stage(&sh, STR("image"), STR("3006_102.10_0"), STR("3006_102.9_0"), nullptr, nullptr, &trial,
                         &err) == status_ok);
    decl_drop(&routerfw_trial_decl, &trial);
    fake_boot(&f); // it hangs, and is power cycled: the once setting is spent
    fake_boot(&f);
    struct routerfw_state s;
    struct routerfw_boot_state bs;
    CHECK(routerfw_read_state(&sh, &s, &err) == status_ok);
    CHECK(routerfw_read_boot_state(&sh, &bs, &err) == status_ok);
    EXPECT_EQ(routerfw_decide(&s, &bs), ROUTERFW_STEP_DIED);
    CHECK(routerfw_record_died(&sh, &s, &err) == status_ok);
    decl_drop(&routerfw_state_decl, &s);
    CHECK(routerfw_read_state(&sh, &s, &err) == status_ok);
    CHECK(s.last.some && s.rejected.len == 1);
    EXPECT_STR_EQ(text_of(&s.last.value.outcome), STR("rolled back"));
    EXPECT_STR_EQ(text_of(&s.rejected.items[0]), STR("3006_102.10_0"));
    CHECK(routerfw_read_boot_state(&sh, &bs, &err) == status_ok);
    EXPECT_EQ(routerfw_decide(&s, &bs), ROUTERFW_STEP_NOTHING);
    decl_drop(&routerfw_state_decl, &s);
    fake_drop(&f);
}

TEST(stage_refuses_and_settles) {
    struct routerfw_trial trial;
    struct error err;
    struct fake_router f = fake_new();
    struct routerfw_shell sh = sh_of(&f);
    f.reboot = 1; // already set to boot the other slot
    CHECK(routerfw_stage(&sh, STR("image"), STR("v"), STR("w"), nullptr, nullptr, &trial, &err) != status_ok);
    EXPECT(contains(&err, "isn't settled"));
    EXPECT(!f.has_image);
    fake_drop(&f);

    f = fake_new();
    sh = sh_of(&f);
    f.flash_fails = true;
    CHECK(routerfw_stage(&sh, STR("image"), STR("v"), STR("w"), nullptr, nullptr, &trial, &err) != status_ok);
    EXPECT(contains(&err, "stays on slot 2"));
    fake_drop(&f);

    // The once setting doesn't take: the old slot is made permanent again, so a reboot can't start
    // a firmware nobody checks.
    f = fake_new();
    sh = sh_of(&f);
    f.ignore_once = true;
    CHECK(routerfw_stage(&sh, STR("image"), STR("v"), STR("w"), nullptr, nullptr, &trial, &err) != status_ok);
    EXPECT(contains(&err, "stays on slot 2"));
    EXPECT(f.reboot == 2 && f.committed[2]);
    struct routerfw_state s;
    CHECK(routerfw_read_state(&sh, &s, &err) == status_ok);
    EXPECT(!s.trial.some);
    decl_drop(&routerfw_state_decl, &s);
    fake_drop(&f);
}

TEST(decide_on_a_committed_trial) {
    struct routerfw_state s = {.trial = {.some = true, .value = {.slot = 1}}};
    struct routerfw_boot_state b = {.booted = 1, .reboot = 1, .committed = {false, true, false}};
    EXPECT_EQ(routerfw_decide(&s, &b), ROUTERFW_STEP_COMMITTED);
    b = (struct routerfw_boot_state){.booted = 1, .reboot = 1};
    EXPECT_EQ(routerfw_decide(&(struct routerfw_state){}, &b), ROUTERFW_STEP_NOTHING);
}

static const char page[] =
    "<p>Latest release:</p><pre><span>1b166f75a3d5e44f90cf0951f040a013381ac26055a59f31ae19515bd4ff41cf  "
    "GT-AX11000_3004_388.13_0_rog_ubi.w\n"
    "e6bab32c5aa485f9142ad0d08dcbc8698ff23f4bf6d0d8e0f3db7456ebc1df8a  RT-BE88U_3006_102.9_0_nand_squashfs.pkgtb\n"
    "</span></pre>\n"
    "<p>Latest beta:</p><pre><span>0000000000000000000000000000000000000000000000000000000000000000  "
    "RT-BE88U_3006_102.10_beta1_nand_squashfs.pkgtb\n"
    "</span></pre>";

TEST(finds_the_latest_release) {
    struct routerfw_release r;
    struct error err;
    CHECK(routerfw_latest_release(str_from(page), STR("RT-BE88U"), &r, &err) == status_ok);
    EXPECT_STR_EQ(text_of(&r.model), STR("RT-BE88U"));
    EXPECT_STR_EQ(text_of(&r.version), STR("3006_102.9_0"));
    EXPECT_STR_EQ(text_of(&r.image), STR("RT-BE88U_3006_102.9_0_nand_squashfs.pkgtb"));
    EXPECT_STR_EQ(text_of(&r.sha256), STR("e6bab32c5aa485f9142ad0d08dcbc8698ff23f4bf6d0d8e0f3db7456ebc1df8a"));
    struct buf url;
    buf_init(&url, alloc_heap());
    routerfw_release_zip_url(&r, &url);
    EXPECT_STR_EQ(text_of(&url), STR("https://sourceforge.net/projects/asuswrt-merlin/files/RT-BE88U/Release/"
                                     "RT-BE88U_3006_102.9_0.zip/download"));
    buf_clear(&url);
    routerfw_release_drop(&r);
    CHECK(routerfw_latest_release(str_from(page), STR("RT-BE96U"), &r, &err) != status_ok);
    EXPECT_STR_EQ(error_text(&err), STR("https://www.asuswrt-merlin.net/download lists 0 RT-BE96U images, not one"));
    CHECK(routerfw_latest_release(STR("<p>nothing</p>"), STR("RT-BE88U"), &r, &err) != status_ok);
    EXPECT_STR_EQ(error_text(&err), STR("https://www.asuswrt-merlin.net/download has no \"Latest release:\" block"));
    routerfw_running_version(STR("3.0.0.6"), STR("102.9"), STR("0"), &url);
    EXPECT_STR_EQ(text_of(&url), STR("3006_102.9_0"));
    buf_drop(&url);
}

// ---- Archives

static void put16(struct buf *b, uint32_t v) {
    buf_put_byte(b, (char)(v & 0xFF));
    buf_put_byte(b, (char)((v >> 8) & 0xFF));
}

static void put32(struct buf *b, uint32_t v) {
    put16(b, v & 0xFFFF);
    put16(b, v >> 16);
}

struct entry {
    const char *name;
    str body;
};

// A zip archive of the entries, stored (the world's zlib has no deflate), as Go's writer lays one
// out: each local header and body, then the central directory and its end.
static void archive(const struct entry *files, size_t count, struct buf *out) {
    struct buf dir;
    buf_init(&dir, alloc_heap());
    for (size_t i = 0; i < count; i++) {
        uint32_t offset = (uint32_t)out->len;
        uint32_t crc = (uint32_t)crc32(0, (const Bytef *)files[i].body.ptr, (uInt)files[i].body.len);
        uint32_t size = (uint32_t)files[i].body.len;
        uint32_t name_len = (uint32_t)strlen(files[i].name);
        put32(out, 0x04034b50);
        put16(out, 20);
        put16(out, 0); // flags
        put16(out, 0); // stored
        put32(out, 0); // time and date
        put32(out, crc);
        put32(out, size);
        put32(out, size);
        put16(out, name_len);
        put16(out, 0);
        buf_put(out, str_from(files[i].name));
        buf_put(out, files[i].body);
        put32(&dir, 0x02014b50);
        put16(&dir, 20);
        put16(&dir, 20);
        put16(&dir, 0);
        put16(&dir, 0);
        put32(&dir, 0);
        put32(&dir, crc);
        put32(&dir, size);
        put32(&dir, size);
        put16(&dir, name_len);
        put16(&dir, 0);
        put16(&dir, 0);
        put32(&dir, 0);
        put32(&dir, 0);
        put32(&dir, offset);
        buf_put(&dir, str_from(files[i].name));
    }
    uint32_t dir_at = (uint32_t)out->len;
    buf_put(out, buf_str(&dir));
    put32(out, 0x06054b50);
    put32(out, 0);
    put16(out, (uint32_t)count);
    put16(out, (uint32_t)count);
    put32(out, (uint32_t)dir.len);
    put32(out, dir_at);
    put16(out, 0);
    buf_drop(&dir);
}

static struct routerfw_release release_of(str sha256) {
    struct routerfw_release r = {};
    buf_init(&r.model, alloc_heap());
    buf_init(&r.version, alloc_heap());
    buf_init(&r.image, alloc_heap());
    buf_init(&r.sha256, alloc_heap());
    buf_put(&r.model, STR("RT-BE88U"));
    buf_put(&r.version, STR("3006_102.9_0"));
    buf_put(&r.image, STR("RT-BE88U_3006_102.9_0_nand_squashfs.pkgtb"));
    buf_put(&r.sha256, sha256);
    return r;
}

TEST(unpack_checks_both_sums) {
    struct buf good, sums, z, out;
    buf_init(&good, alloc_heap());
    buf_init(&sums, alloc_heap());
    buf_init(&z, alloc_heap());
    buf_init(&out, alloc_heap());
    routerfw_sha256_hex(STR("firmware"), &good);
    struct routerfw_release r = release_of(buf_str(&good));
    buf_format(&sums, "%.*s *%.*s\n", ROUTERFW_S(buf_str(&good)), ROUTERFW_S(buf_str(&r.image)));
    struct entry files[] = {{"RT-BE88U_3006_102.9_0_nand_squashfs.pkgtb", STR("firmware")},
                            {"sha256sum.sha256", buf_str(&sums)}};
    archive(files, 2, &z);
    struct error err;
    CHECK(routerfw_unpack(buf_str(&z), &r, &out, &err) == status_ok);
    EXPECT_STR_EQ(text_of(&out), STR("firmware"));

    struct routerfw_release bad = release_of(STR("0000000000000000000000000000000000000000000000000000000000000000"));
    EXPECT(routerfw_unpack(buf_str(&z), &bad, &out, &err) != status_ok);
    EXPECT(contains(&err, "asuswrt-merlin.net/download gives"));
    routerfw_release_drop(&bad);

    buf_clear(&sums);
    buf_clear(&z);
    buf_format(&sums, "1111111111111111111111111111111111111111111111111111111111111111 *%.*s\n",
               ROUTERFW_S(buf_str(&r.image)));
    files[1].body = buf_str(&sums);
    archive(files, 2, &z);
    EXPECT(routerfw_unpack(buf_str(&z), &r, &out, &err) != status_ok);
    EXPECT_STR_EQ(error_text(&err), STR("RT-BE88U_3006_102.9_0_nand_squashfs.pkgtb's SHA-256 "
                                        "c3bf47ea1f4a4a605470313cacb3a44f4a461f68c6faeab07e737610cb5ac835 isn't the "
                                        "one its archive's sha256sum.sha256 lists"));
    routerfw_release_drop(&r);
    buf_drop(&good);
    buf_drop(&sums);
    buf_drop(&z);
    buf_drop(&out);
}

// A release archive Python's zipfile wrote with deflate: the image ("firmware" 40 times) and its
// sums, so the inflating path is read as Go reads it.
static const unsigned char deflated[] = {
    0x50, 0x4b, 0x03, 0x04, 0x14, 0x00, 0x00, 0x00, 0x08, 0x00, 0x00, 0x40, 0x6e, 0x5d, 0x73, 0xb2, 0xc9, 0x91,
    0x0e, 0x00, 0x00, 0x00, 0x40, 0x01, 0x00, 0x00, 0x29, 0x00, 0x00, 0x00, 0x52, 0x54, 0x2d, 0x42, 0x45, 0x38,
    0x38, 0x55, 0x5f, 0x33, 0x30, 0x30, 0x36, 0x5f, 0x31, 0x30, 0x32, 0x2e, 0x39, 0x5f, 0x30, 0x5f, 0x6e, 0x61,
    0x6e, 0x64, 0x5f, 0x73, 0x71, 0x75, 0x61, 0x73, 0x68, 0x66, 0x73, 0x2e, 0x70, 0x6b, 0x67, 0x74, 0x62, 0x4b,
    0xcb, 0x2c, 0xca, 0x2d, 0x4f, 0x2c, 0x4a, 0x4d, 0x1b, 0xa5, 0xc9, 0xa2, 0x01, 0x50, 0x4b, 0x03, 0x04, 0x14,
    0x00, 0x00, 0x00, 0x08, 0x00, 0x00, 0x40, 0x6e, 0x5d, 0x39, 0xb9, 0x3b, 0x89, 0x63, 0x00, 0x00, 0x00, 0x6c,
    0x00, 0x00, 0x00, 0x10, 0x00, 0x00, 0x00, 0x73, 0x68, 0x61, 0x32, 0x35, 0x36, 0x73, 0x75, 0x6d, 0x2e, 0x73,
    0x68, 0x61, 0x32, 0x35, 0x36, 0x05, 0xc1, 0x41, 0x0a, 0xc2, 0x40, 0x0c, 0x00, 0xc0, 0xbb, 0xaf, 0xf0, 0x2c,
    0xb4, 0x6c, 0x13, 0xe3, 0x66, 0xaf, 0x05, 0x3f, 0x20, 0xf6, 0x1c, 0x92, 0x4d, 0xa2, 0x20, 0x14, 0x65, 0xf5,
    0xff, 0xce, 0xa0, 0x21, 0x9e, 0x6b, 0xa2, 0x22, 0x11, 0xbb, 0x2d, 0xd1, 0x13, 0x3c, 0x5a, 0x46, 0x68, 0x36,
    0xc8, 0xde, 0xdd, 0x22, 0xbd, 0x6b, 0xed, 0x91, 0x64, 0x2d, 0x09, 0xb8, 0x1a, 0x37, 0xe4, 0xca, 0xca, 0x10,
    0x74, 0x3c, 0xdd, 0xee, 0xd3, 0x7a, 0x65, 0xde, 0x04, 0x4b, 0xb9, 0xc8, 0x52, 0x60, 0x6e, 0x52, 0x64, 0xd7,
    0xdd, 0x65, 0x7c, 0x7e, 0x3a, 0x9e, 0x39, 0xe6, 0xf7, 0xeb, 0xf1, 0xb5, 0xc3, 0x1f, 0x50, 0x4b, 0x01, 0x02,
    0x14, 0x00, 0x14, 0x00, 0x00, 0x00, 0x08, 0x00, 0x00, 0x40, 0x6e, 0x5d, 0x73, 0xb2, 0xc9, 0x91, 0x0e, 0x00,
    0x00, 0x00, 0x40, 0x01, 0x00, 0x00, 0x29, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x80, 0x01, 0x00, 0x00, 0x00, 0x00, 0x52, 0x54, 0x2d, 0x42, 0x45, 0x38, 0x38, 0x55, 0x5f, 0x33, 0x30, 0x30,
    0x36, 0x5f, 0x31, 0x30, 0x32, 0x2e, 0x39, 0x5f, 0x30, 0x5f, 0x6e, 0x61, 0x6e, 0x64, 0x5f, 0x73, 0x71, 0x75,
    0x61, 0x73, 0x68, 0x66, 0x73, 0x2e, 0x70, 0x6b, 0x67, 0x74, 0x62, 0x50, 0x4b, 0x01, 0x02, 0x14, 0x00, 0x14,
    0x00, 0x00, 0x00, 0x08, 0x00, 0x00, 0x40, 0x6e, 0x5d, 0x39, 0xb9, 0x3b, 0x89, 0x63, 0x00, 0x00, 0x00, 0x6c,
    0x00, 0x00, 0x00, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x80, 0x01, 0x55,
    0x00, 0x00, 0x00, 0x73, 0x68, 0x61, 0x32, 0x35, 0x36, 0x73, 0x75, 0x6d, 0x2e, 0x73, 0x68, 0x61, 0x32, 0x35,
    0x36, 0x50, 0x4b, 0x05, 0x06, 0x00, 0x00, 0x00, 0x00, 0x02, 0x00, 0x02, 0x00, 0x95, 0x00, 0x00, 0x00, 0xe6,
    0x00, 0x00, 0x00, 0x00, 0x00,
};
// Where the image's deflate stream starts in it.
enum { DEFLATED_BODY = 71 };

TEST(a_deflated_release_unpacks_and_a_corrupt_one_says_so) {
    struct routerfw_release r =
        release_of(STR("3b3347f3a3558db1ecf2de9feeaf92fccdbefdca7cef5b9f5287b893878a82e5"));
    struct buf out;
    buf_init(&out, alloc_heap());
    struct error err;
    CHECK(routerfw_unpack((str){(const char *)deflated, sizeof deflated}, &r, &out, &err) == status_ok);
    EXPECT_EQ(out.len, 320);
    EXPECT_STR_EQ(str_slice(text_of(&out), 0, 16), STR("firmwarefirmware"));
    unsigned char bad[sizeof deflated];
    memcpy(bad, deflated, sizeof bad);
    bad[DEFLATED_BODY] = 0xff; // a block of the reserved type
    EXPECT(routerfw_unpack((str){(const char *)bad, sizeof bad}, &r, &out, &err) != status_ok);
    EXPECT_STR_EQ(error_text(&err), STR("flate: corrupt deflate stream"));
    routerfw_release_drop(&r);
    buf_drop(&out);
}

TEST(the_zip_reader_refuses_as_go_does) {
    struct buf z, out;
    buf_init(&z, alloc_heap());
    buf_init(&out, alloc_heap());
    struct entry files[] = {{"dir/inner", STR("x")}, {"a\\..\\..\\top", STR("y")}, {"dup", STR("first")},
                            {"dup", STR("second")}};
    archive(files, 4, &z);
    struct routerfw_zip zip;
    struct error err;
    CHECK(routerfw_zip_open(buf_str(&z), &zip, &err) == status_ok);
    bool found;
    EXPECT(routerfw_zip_read(&zip, STR("dir"), &out, &found, &err) != status_ok);
    EXPECT(found);
    EXPECT_STR_EQ(error_text(&err), STR("read dir: is a directory"));
    EXPECT(routerfw_zip_read(&zip, STR("missing"), &out, &found, &err) != status_ok);
    EXPECT(!found);
    EXPECT(routerfw_zip_read(&zip, STR("../top"), &out, &found, &err) != status_ok);
    EXPECT(!found); // not a valid path
    CHECK(routerfw_zip_read(&zip, STR("top"), &out, &found, &err) == status_ok);
    EXPECT_STR_EQ(text_of(&out), STR("y"));
    buf_clear(&out);
    CHECK(routerfw_zip_read(&zip, STR("dup"), &out, &found, &err) == status_ok);
    EXPECT_STR_EQ(text_of(&out), STR("first"));
    routerfw_zip_drop(&zip);

    // A body whose sum isn't its header's.
    buf_clear(&out);
    size_t body = 30 + strlen("dir/inner");
    z.ptr[body] = 'z';
    CHECK(routerfw_zip_open(buf_str(&z), &zip, &err) == status_ok);
    EXPECT(routerfw_zip_read(&zip, STR("dir/inner"), &out, &found, &err) != status_ok);
    EXPECT_STR_EQ(error_text(&err), STR("zip: checksum error"));
    routerfw_zip_drop(&zip);

    EXPECT(routerfw_zip_open(STR("not a zip at all, not even close to one"), &zip, &err) != status_ok);
    EXPECT_STR_EQ(error_text(&err), STR("zip: not a valid zip file"));
    struct routerfw_release r = release_of(STR("00"));
    EXPECT(routerfw_unpack(STR("PK"), &r, &out, &err) != status_ok);
    EXPECT_STR_EQ(error_text(&err), STR("https://sourceforge.net/projects/asuswrt-merlin/files/RT-BE88U/Release/"
                                        "RT-BE88U_3006_102.9_0.zip/download: zip: not a valid zip file"));
    struct entry only[] = {{"sha256sum.sha256", STR("")}};
    buf_clear(&z);
    archive(only, 1, &z);
    EXPECT(routerfw_unpack(buf_str(&z), &r, &out, &err) != status_ok);
    EXPECT_STR_EQ(error_text(&err), STR("https://sourceforge.net/projects/asuswrt-merlin/files/RT-BE88U/Release/"
                                        "RT-BE88U_3006_102.9_0.zip/download has no "
                                        "RT-BE88U_3006_102.9_0_nand_squashfs.pkgtb"));
    routerfw_release_drop(&r);
    buf_drop(&z);
    buf_drop(&out);
}

// ---- Names

TEST(names) {
    struct routerfw_prefix lan = {{192, 168, 50, 0}, 24};
    struct routerfw_names names = {};
    routerfw_names_put(&names, STR("web.home.romaine.life"), STR("192.168.50.41"));
    routerfw_names_put(&names, STR("forgejo.romaine.life"), STR("192.168.50.41"));
    struct buf text;
    buf_init(&text, alloc_heap());
    routerfw_render_names(&names, &text);
    routerfw_names_drop(&names);
    str want = STR("192.168.50.41 forgejo.romaine.life\n192.168.50.41 web.home.romaine.life\n");
    CHECK(text.len > want.len);
    EXPECT_STR_EQ(str_slice(text_of(&text), text.len - want.len, want.len), want);
    struct error err;
    CHECK(routerfw_parse_names(text_of(&text), lan, &names, &err) == status_ok);
    str addr;
    EXPECT(names.len == 2 && routerfw_names_get(&names, STR("forgejo.romaine.life"), &addr) &&
           str_eq(addr, STR("192.168.50.41")));
    routerfw_names_drop(&names);
    buf_drop(&text);
    static const char *const bad[] = {
        "8.8.8.8 forgejo.romaine.life",
        "192.168.50.41 github.com",
        "192.168.50.41 romaine.life",
        "192.168.50.41 *.home.romaine.life",
        "192.168.50.41",
        "fd00::41 web.home.romaine.life",
        "192.168.50.41 web.home.romaine.life\n192.168.50.42 web.home.romaine.life",
    };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        EXPECT(routerfw_parse_names(str_from(bad[i]), lan, &names, &err) != status_ok);
    }
    // The words, as the Go's.
    CHECK(routerfw_parse_names(STR("# a comment\n\n8.8.8.8 forgejo.romaine.life"), lan, &names, &err) != status_ok);
    EXPECT_STR_EQ(error_text(&err), STR("line 3: \"8.8.8.8\" isn't an IPv4 address in 192.168.50.0/24"));
    CHECK(routerfw_parse_names(STR("192.168.50.41 *.home.romaine.life"), lan, &names, &err) != status_ok);
    EXPECT_STR_EQ(error_text(&err), STR("line 1: \"*.home.romaine.life\" isn't a plain host name"));
    CHECK(routerfw_parse_names(STR("192.168.50.41 github.com"), lan, &names, &err) != status_ok);
    EXPECT_STR_EQ(error_text(&err), STR("line 1: \"github.com\" isn't under romaine.life"));
    CHECK(routerfw_parse_names(STR("192.168.50.41"), lan, &names, &err) != status_ok);
    EXPECT_STR_EQ(error_text(&err), STR("line 1: \"192.168.50.41\" isn't an address and one name"));
    CHECK(routerfw_parse_names(STR("192.168.50.41 a.romaine.life\n192.168.50.42 a.romaine.life"), lan, &names,
                               &err) != status_ok);
    EXPECT_STR_EQ(error_text(&err), STR("line 2: a.romaine.life is named twice"));
    // The same name at the same address twice is no conflict.
    CHECK(routerfw_parse_names(STR("192.168.50.41 a.romaine.life\n192.168.50.41 a.romaine.life"), lan, &names,
                               &err) == status_ok);
    EXPECT_EQ(names.len, 1);
    routerfw_names_drop(&names);
    struct routerfw_prefix wide = {{10, 0, 0, 0}, 0};
    uint8_t any[4] = {8, 8, 8, 8};
    EXPECT(routerfw_prefix_contains(wide, any));
    struct buf p;
    buf_init(&p, alloc_heap());
    routerfw_prefix_text((struct routerfw_prefix){{1, 2, 3, 4}, 33}, &p);
    EXPECT_STR_EQ(text_of(&p), STR("invalid Prefix"));
    buf_drop(&p);
}

// ---- The Rust's own

TEST(the_constants_are_the_gos) {
    EXPECT_STR_EQ(STR(ROUTERFW_NAMES_FILE), STR(ROUTERFW_DIR "/hosts"));
    EXPECT_STR_EQ(STR(ROUTERFW_DNSMASQ_LINE), STR("addn-hosts=" ROUTERFW_NAMES_FILE));
    EXPECT_STR_EQ(STR(ROUTERFW_STATE_FILE), STR(ROUTERFW_DIR "/firmware.json"));
}

static void own(struct buf *b, const char *s) {
    buf_init(b, alloc_heap());
    buf_put(b, str_from(s));
}

// A shell that keeps what it was given to write.
static bool keep_written(void *ctx, str command, const str *input, struct buf *out, struct error *err) {
    (void)out;
    (void)err;
    struct buf *written = ctx;
    EXPECT(starts(command, "mkdir -p /jffs/at-home && cat > "));
    buf_clear(written);
    buf_put(written, *input);
    return true;
}

TEST(the_record_is_written_as_go_writes_it) {
    // What Go's json.MarshalIndent wrote for this record.
    struct routerfw_state s = {.trial = {.some = true}, .last = {.some = true}};
    own(&s.trial.value.version, "3006_102.9_0");
    own(&s.trial.value.from, "3006_102_39451");
    s.trial.value.slot = 1;
    own(&s.trial.value.started, "2026-11-14T08:01:02.5+01:00");
    own(&s.last.value.outcome, "failed");
    own(&s.last.value.version, "<v>");
    own(&s.last.value.at, "2026-11-14T07:00:00Z");
    struct buf written;
    buf_init(&written, alloc_heap());
    struct routerfw_shell sh = {.run = keep_written, .ctx = &written};
    struct error err;
    CHECK(routerfw_write_state(&sh, &s, &err) == status_ok);
    EXPECT_STR_EQ(text_of(&written),
                  STR("{\n  \"trial\": {\n    \"version\": \"3006_102.9_0\",\n    \"from\": \"3006_102_39451\",\n    "
                      "\"slot\": 1,\n    \"started\": \"2026-11-14T08:01:02.5+01:00\"\n  },\n  \"last\": {\n    "
                      "\"outcome\": \"failed\",\n    \"version\": \"\\u003cv\\u003e\",\n    \"at\": "
                      "\"2026-11-14T07:00:00Z\"\n  }\n}"));
    decl_drop(&routerfw_state_decl, &s);
    // Read back, the same record.
    CHECK(routerfw_decode_state(text_of(&written), &s, &err) == status_ok);
    EXPECT_STR_EQ(text_of(&s.last.value.version), STR("<v>"));
    EXPECT_STR_EQ(text_of(&s.trial.value.started), STR("2026-11-14T08:01:02.5+01:00"));
    decl_drop(&routerfw_state_decl, &s);
    // An empty record is {}, and a missing stamp reads as Go's zero time.
    CHECK(routerfw_decode_state(STR("{\"trial\": {\"version\": \"v\"}}"), &s, &err) == status_ok);
    EXPECT_STR_EQ(text_of(&s.trial.value.started), STR(ROUTERFW_ZERO_STAMP));
    decl_drop(&routerfw_state_decl, &s);
    struct routerfw_state empty = {};
    CHECK(routerfw_write_state(&sh, &empty, &err) == status_ok);
    EXPECT_STR_EQ(text_of(&written), STR("{}"));
    buf_drop(&written);
}

TEST(a_stamp_go_refuses_stops_the_read) {
    struct routerfw_state s;
    struct error err;
    // The Rust's three records. A stamp that isn't a string, and a slot that isn't a number, fail
    // in decl's words, not Go's (a difference the README lists).
    EXPECT(routerfw_decode_state(STR("{\"slot\": \"x\", \"trial\": {\"started\": 5}}"), &s, &err) != status_ok);
    EXPECT(routerfw_decode_state(STR("{\"trial\": {\"slot\": \"x\"}}"), &s, &err) != status_ok);
    // The stamp's own words are Go's. decl matches keys exactly, so "AT" is no field here and
    // the Rust's record (Go matches keys in any case) is read with the key as Go's writer spells it.
    CHECK(routerfw_decode_state(STR("{\"last\": {\"at\": \"2026-13-01T00:00:00Z\"}}"), &s, &err) != status_ok);
    EXPECT_STR_EQ(error_text(&err), STR("parsing time \"2026-13-01T00:00:00Z\": month out of range"));
    CHECK(routerfw_decode_state(STR("{\"last\": {\"AT\": \"2026-13-01T00:00:00Z\"}}"), &s, &err) == status_ok);
    EXPECT(!s.last.some || !str_eq(text_of(&s.last.value.at), STR("2026-13-01T00:00:00Z")));
    decl_drop(&routerfw_state_decl, &s);
    // A stamp written with a JSON escape: decl reads the escape before the stamp is checked, so
    // it's taken (Go refuses it, quoting the escape; a difference the README lists).
    CHECK(routerfw_decode_state(STR("{\"last\": {\"at\": \"2026-11-14T07:00:00\u005a\"}}"), &s, &err) ==
          status_ok);
    EXPECT_STR_EQ(text_of(&s.last.value.at), STR("2026-11-14T07:00:00Z"));
    decl_drop(&routerfw_state_decl, &s);
    // What Go 1.26's time.Time.UnmarshalJSON said for each.
    static const struct {
        const char *stamp;
        const char *words;
    } cases[] = {
        {"2026-11-14T07:00:00Z", nullptr},
        {"2026-11-14T07:00:00.123456789+05:30", nullptr},
        {"2026-02-29T00:00:00Z", "parsing time \"2026-02-29T00:00:00Z\": day out of range"},
        {"2026-11-14T24:00:00Z", "parsing time \"2026-11-14T24:00:00Z\": hour out of range"},
        {"2026-11-14", "parsing time \"2026-11-14\" as \"2006-01-02T15:04:05Z07:00\": cannot parse \"\" as \"T\""},
        {"2026-11-14T7:00:00Z", "parsing time \"2026-11-14T7:00:00Z\" as \"2006-01-02T15:04:05Z07:00\": cannot "
                                "parse \"7\" as \"15\""},
        {"2026-11-14T07:00:00,5Z", "parsing time \"2026-11-14T07:00:00,5Z\" as \"2006-01-02T15:04:05Z07:00\": "
                                   "cannot parse \",\" as \".\""},
        {"2026-11-14T07:00:00+24:00", "parsing time \"2026-11-14T07:00:00+24:00\" as "
                                      "\"2006-01-02T15:04:05Z07:00\": cannot parse \"+24:00\" as \"Z07:00\""},
        {"2026-11-14T07:00:00Zjunk", "parsing time \"2026-11-14T07:00:00Zjunk\": extra text: \"junk\""},
        {"x2026-11-14T07:00:00Z", "parsing time \"x2026-11-14T07:00:00Z\" as \"2006-01-02T15:04:05Z07:00\": cannot "
                                  "parse \"x2026-11-14T07:00:00Z\" as \"2006\""},
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        enum status got = routerfw_stamp_check(str_from(cases[i].stamp), &err);
        if (cases[i].words == nullptr) {
            EXPECT_EQ(got, status_ok);
        } else {
            EXPECT_EQ(got, status_failed);
            EXPECT_STR_EQ(error_text(&err), str_from(cases[i].words));
        }
    }
}

TEST(stamps_are_written_as_go_writes_them) {
    struct buf b;
    buf_init(&b, alloc_heap());
    routerfw_stamp_format(1'794'639'662, 500'000'000, 3600, &b);
    EXPECT_STR_EQ(text_of(&b), STR("2026-11-14T08:01:02.5+01:00"));
    buf_clear(&b);
    routerfw_stamp_format(1'794'639'600, 0, 0, &b);
    EXPECT_STR_EQ(text_of(&b), STR("2026-11-14T07:00:00Z"));
    buf_clear(&b);
    routerfw_stamp_format(0, 1, -(7 * 3600 + 30 * 60), &b);
    EXPECT_STR_EQ(text_of(&b), STR("1969-12-31T16:30:00.000000001-07:30"));
    buf_clear(&b);
    routerfw_stamp_now(&b);
    struct error err;
    EXPECT_EQ(routerfw_stamp_check(text_of(&b), &err), status_ok);
    buf_drop(&b);
}
