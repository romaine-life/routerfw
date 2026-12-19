// Installs and checks Asuswrt-Merlin on the ASUS RT-BE88U, from a home PC (`router firmware
// install`) or on the router itself (router-agent), and holds the home names file the router's
// dnsmasq reads, as the Go package did (ATT-89).
//
// The router has two firmware slots. bcm_flasher writes the slot not running and marks it to boot
// from then on; an install then marks the running slot permanent again and the new one to boot
// once, so a new firmware that never comes up properly is left behind by the next reboot or power
// cycle. It is made permanent only after the router, running it, has reached the internet and
// resolved a public name.
//
// - Firmware: routerfw_latest_release (from Asuswrt-Merlin's download page, with each zip's
//   SHA-256), routerfw_unpack against both its sums, routerfw_stage to boot once and
//   routerfw_decide on a trial, routerfw_running_version, routerfw_parse_boot_state and
//   routerfw_other for the slots, and routerfw_read_state and routerfw_write_state for the
//   router's record of trials, results and rejected versions, read and written as Go's
//   encoding/json does.
// - Home names: routerfw_check_name, routerfw_render_names and routerfw_parse_names for the hosts
//   file the NAS's homesvc writes, and the dnsmasq line that reads it.
//
// A call that can fail returns a status and fills a struct error, worded as the Go's, word for
// word. What a call fills is the caller's: a record is given back with decl_drop, a struct buf
// with buf_drop, and the rest with the drop named beside it.
#ifndef ROUTERFW_H
#define ROUTERFW_H

#include "base.h"
#include "decl.h"
#include "netclient.h"

// ---- Home names

// The hosts file of home names the router's dnsmasq reads (addn-hosts, from ROUTERFW_DNSMASQ_ADD)
// and rereads on SIGHUP.
#define ROUTERFW_NAMES_FILE "/jffs/at-home/hosts"
// Merlin's addition to the dnsmasq.conf the firmware generates.
#define ROUTERFW_DNSMASQ_ADD "/jffs/configs/dnsmasq.conf.add"
// The only domain the names may be in.
#define ROUTERFW_NAMES_DOMAIN "romaine.life"
// The line ROUTERFW_DNSMASQ_ADD carries for the names.
#define ROUTERFW_DNSMASQ_LINE "addn-hosts=/jffs/at-home/hosts"
// Answers use-application-dns.net with NXDOMAIN, Mozilla's signal that the network's own DNS must
// be used: Firefox's default DNS over HTTPS otherwise asks a public resolver, which gives the home
// names' public addresses.
#define ROUTERFW_DNSMASQ_CANARY "server=/use-application-dns.net/"

// An IPv4 network as Go's netip.Prefix holds one: an address and a prefix length. It is written as
// it was made (192.168.50.0/24); routerfw_prefix_contains masks both sides.
struct routerfw_prefix {
    uint8_t addr[4];
    uint8_t bits;
};

// Whether ip is in the network. A prefix longer than 32 bits contains nothing, as Go's invalid
// prefix doesn't.
bool routerfw_prefix_contains(struct routerfw_prefix p, const uint8_t ip[4]);
// "192.168.50.0/24", or "invalid Prefix" past 32 bits, appended to out.
void routerfw_prefix_text(struct routerfw_prefix p, struct buf *out);

// Refuses a name outside ROUTERFW_NAMES_DOMAIN, or one that isn't a plain host name.
STATUS enum status routerfw_check_name(str name, struct error *err);

// Home names and their addresses, in name order (the Rust's BTreeMap). Zeroed is empty; given back
// with routerfw_names_drop.
struct routerfw_name {
    struct buf name;
    struct buf addr;
};
struct routerfw_names {
    struct routerfw_name *items;
    size_t len;
    size_t cap;
};
// Sets name's address, replacing any it had.
void routerfw_names_put(struct routerfw_names *names, str name, str addr);
// name's address, or false when it has none.
bool routerfw_names_get(const struct routerfw_names *names, str name, str *addr);
void routerfw_names_drop(struct routerfw_names *names);

// The hosts file for names, each at its address, sorted by name, appended to out.
void routerfw_render_names(const struct routerfw_names *names, struct buf *out);

// Reads a names file into *out (which owns nothing yet), refusing any name routerfw_check_name
// refuses or any address that isn't an IPv4 address in lan, so the names can only point home names
// at home. On failure *out owns nothing.
STATUS enum status routerfw_parse_names(str text, struct routerfw_prefix lan, struct routerfw_names *out,
                                        struct error *err);

// ---- The slots

// What bcm_bootstate reports: the slot running, the slot the next reboot starts, and each slot's
// commit flag (index 1 and 2; 0 is unused).
struct routerfw_boot_state {
    int64_t booted;
    int64_t reboot;
    bool committed[3];
};

// Reads bcm_bootstate's report.
STATUS enum status routerfw_parse_boot_state(str out, struct routerfw_boot_state *s, struct error *err);
// "running slot 2, next boot slot 2, committed: slot 1 false, slot 2 true", appended to out.
void routerfw_boot_state_text(const struct routerfw_boot_state *s, struct buf *out);
// The slot that isn't n.
int64_t routerfw_other(int64_t n);
// The bcm_bootstate argument that makes slot n boot from now on (BOOT_SET_PART1_IMAGE,
// BOOT_SET_PART2_IMAGE): 5 or 7.
int64_t routerfw_permanent(int64_t n);
// The bcm_bootstate argument that makes slot n boot the next time only
// (BOOT_SET_PART1_IMAGE_ONCE, BOOT_SET_PART2_IMAGE_ONCE): 6 or 8.
int64_t routerfw_once(int64_t n);

// ---- The release

// Asuswrt-Merlin's download page, which carries the SHA-256 of each model's current release image.
#define ROUTERFW_DOWNLOAD_PAGE "https://www.asuswrt-merlin.net/download"

// One model's Asuswrt-Merlin release: its version as the firmware names it (3006_102.9_0), its
// image's file name and SHA-256 as the download page gives them. Given back with
// routerfw_release_drop.
struct routerfw_release {
    struct buf model;
    struct buf version;
    struct buf image;
    struct buf sha256;
};
void routerfw_release_drop(struct routerfw_release *r);

// Where SourceForge serves the release, appended to out.
void routerfw_release_zip_url(const struct routerfw_release *r, struct buf *out);

// model's current release, read from the download page's "Latest release" block (its betas and
// retired models follow in blocks of their own), into *r, which owns nothing yet.
STATUS enum status routerfw_latest_release(str page, str model, struct routerfw_release *r, struct error *err);

// The version the firmware reports in nvram, named as releases are: firmver 3.0.0.6, buildno 102.9,
// extendno 0 is 3006_102.9_0. Appended to out.
void routerfw_running_version(str firmver, str buildno, str extendno, struct buf *out);

// Reads model's current release from the download page, through client (nullptr for netclient's
// shared one).
STATUS enum status routerfw_latest(struct netclient_client *client, str model, struct routerfw_release *r,
                                   struct error *err);

// Fetches the release from SourceForge and appends its image to out, refusing one whose SHA-256
// differs from the download page's or from the archive's own sha256sum.sha256.
STATUS enum status routerfw_download(struct netclient_client *client, const struct routerfw_release *r,
                                     struct buf *out, struct error *err);

// The release's image from its archive, checked against both SHA-256s, appended to out. The
// archive is read as Go's archive/zip reads it.
STATUS enum status routerfw_unpack(str archive, const struct routerfw_release *r, struct buf *out,
                                   struct error *err);

// ---- The firmware record and the install

// Where the agent, its state and the home names live on the router: /jffs survives reboots and
// firmware installs.
#define ROUTERFW_DIR "/jffs/at-home"
#define ROUTERFW_STATE_FILE "/jffs/at-home/firmware.json"

// Runs one command through the router's shell, with stdin when input isn't nullptr, and appends
// its standard output to out; false, with why in err, when the command failed (exited non-zero),
// with whatever it printed in out all the same, as Go's Shell returns both.
struct routerfw_shell {
    bool (*run)(void *ctx, str command, const str *input, struct buf *out, struct error *err);
    void *ctx;
};

// Stamps are the text Go's time.Time writes (RFC 3339 with nanoseconds, the local offset), checked
// on reading as Go's time.Time.UnmarshalJSON checks them; a missing one is Go's zero time.

// A firmware written and set to boot once, not yet made permanent.
#define ROUTERFW_TRIAL(X)                                                                                              \
    X(string, version, "version")                                                                                      \
    X(string, from, "from")                                                                                            \
    X(i64, slot, "slot")                                                                                               \
    X(string, started, "started")
DECL_RECORD(routerfw_trial, ROUTERFW_TRIAL);

// How the last install ended: "installed", "rolled back" or "failed" (Go's Result).
#define ROUTERFW_RESULT(X)                                                                                             \
    X(string, outcome, "outcome")                                                                                      \
    X(string, version, "version")                                                                                      \
    X(string, detail, "detail", .flags = DECL_OMIT_EMPTY)                                                              \
    X(string, at, "at")
DECL_RECORD(routerfw_result, ROUTERFW_RESULT);

// The router's firmware record in ROUTERFW_STATE_FILE. rejected lists the versions rolled back,
// which are never installed again.
#define ROUTERFW_STATE(X)                                                                                              \
    X(opt(record(routerfw_trial)), trial, "trial", .flags = DECL_OMIT_EMPTY)                                           \
    X(opt(record(routerfw_result)), last, "last", .flags = DECL_OMIT_EMPTY)                                            \
    X(list(string), rejected, "rejected", .flags = DECL_OMIT_EMPTY)
DECL_RECORD(routerfw_state, ROUTERFW_STATE);

// Reads the record into *s (which owns nothing yet), empty when there is none yet.
STATUS enum status routerfw_read_state(const struct routerfw_shell *sh, struct routerfw_state *s, struct error *err);

// The record as Go's json.Unmarshal reads it into a State: a stamp time.Time refuses is an error.
// On failure *s owns nothing.
STATUS enum status routerfw_decode_state(str data, struct routerfw_state *s, struct error *err);

// Replaces the record whole, written as Go's json.MarshalIndent(s, "", "  ") writes it.
STATUS enum status routerfw_write_state(const struct routerfw_shell *sh, const struct routerfw_state *s,
                                        struct error *err);

// Asks bcm_bootstate which slot runs and which boots next.
STATUS enum status routerfw_read_boot_state(const struct routerfw_shell *sh, struct routerfw_boot_state *bs,
                                            struct error *err);

// Writes image to the slot not running and sets it to boot once, leaving the running slot the
// permanent one, and records the trial (into *t, which owns nothing yet). It refuses a router not
// settled on its running slot, and checks the boot state it leaves before returning, so a reboot
// after it either runs the new firmware once or the old one. say (nullptr for none) is told each
// step, with say_ctx.
STATUS enum status routerfw_stage(const struct routerfw_shell *sh, str image, str version, str from,
                                  void (*say)(void *say_ctx, str line), void *say_ctx, struct routerfw_trial *t,
                                  struct error *err);

// Whether the router reaches the internet: its own DNS resolves a public name and an HTTPS fetch
// of it answers 200.
STATUS enum status routerfw_healthy(const struct routerfw_shell *sh, struct error *err);

// Checks every interval_ms until the router is healthy or within_ms has passed.
STATUS enum status routerfw_healthy_within(const struct routerfw_shell *sh, uint64_t within_ms, uint64_t interval_ms,
                                           struct error *err);

// What a boot does about the firmware record.
enum routerfw_step : uint8_t {
    ROUTERFW_STEP_NOTHING,   // no trial is pending
    ROUTERFW_STEP_CHECK,     // the trial's firmware runs uncommitted: check it, then commit or revert
    ROUTERFW_STEP_COMMITTED, // the trial's firmware runs and is already permanent: record it
    ROUTERFW_STEP_DIED,      // the router runs the old slot again: the trial never finished a boot
};

// What to do with the record s on a router in state b.
enum routerfw_step routerfw_decide(const struct routerfw_state *s, const struct routerfw_boot_state *b);

// The calls below take a record with a trial; one without is a caller's mistake, and faults, as
// the Go dereferences it.

// Makes the trial's slot permanent and records the install.
STATUS enum status routerfw_commit(const struct routerfw_shell *sh, const struct routerfw_state *s,
                                   struct error *err);
// Makes the old slot permanent and records the rollback, rejecting the version; the caller reboots.
STATUS enum status routerfw_revert(const struct routerfw_shell *sh, const struct routerfw_state *s, str why,
                                   struct error *err);
// Records a trial whose firmware never finished a boot: the router came back on the old slot by
// itself.
STATUS enum status routerfw_record_died(const struct routerfw_shell *sh, const struct routerfw_state *s,
                                        struct error *err);
// Records an install that stopped before anything was written to a slot, failed_with its words.
STATUS enum status routerfw_failed(const struct routerfw_shell *sh, str version, str failed_with, struct error *err);

#endif
