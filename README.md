# routerfw

> A library of [ordos](https://forgejo.romaine.life/ix/ix): ordos is its first consumer,
> and what ordos needs decides a change here. Repositories outside ordos use it too, from
> `forgejo.romaine.life/ix/routerfw`; what they need comes second.

Installs and checks Asuswrt-Merlin on the ASUS RT-BE88U, from a home PC (`router firmware
install`) or on the router itself (router-agent), and holds the home names file the router's
dnsmasq reads.

The router has two firmware slots. `bcm_flasher` writes the slot not running and marks it to
boot from then on; an install then marks the running slot permanent again and the new one to
boot once, so a new firmware that never comes up properly is left behind by the next reboot or
power cycle. It is made permanent only after the router, running it, has reached the internet
and resolved a public name.

- Firmware: `LatestRelease` (from Asuswrt-Merlin's download page, with each zip's SHA-256),
  unpacking a release against both its sums, staging it to boot once and deciding a trial,
  `RunningVersion`, `ParseBootState` and `Other` for the slots, and `ReadState` and
  `WriteState` for the router's record of trials, results and rejected versions.
- Home names: `CheckName`, `RenderNames` and `ParseNames` for the hosts file the NAS's homesvc writes,
  and the dnsmasq line that reads it.

It was at-home-tools' `routerfw` package until shared packages got repositories of their own
([AGT-85](https://openproject.home.romaine.life/wp/AGT-85),
[AHT-258](https://openproject.home.romaine.life/wp/AHT-258)); router and router-agent\nimport it (and homesvc did, until it left ix on 2026-12-19) ([AHT-254](https://openproject.home.romaine.life/wp/AHT-254)).

## Using it

**C** (`include/routerfw.h`, a component of the ix world,
[ORD-167](https://openproject.home.romaine.life/wp/ORD-167),
[ORD-237](https://openproject.home.romaine.life/wp/ORD-237)). It replaced the Rust crate
([ATT-89](https://openproject.home.romaine.life/wp/ATT-89)), which is in this repository's history up
to the port; the Go package went with [ORD-50](https://openproject.home.romaine.life/wp/ORD-50), and
v0.1.6 is the last tag with it. A world component builds it in through ix/builder, beside
ix/base, ix/decl, ix/netclient, ix/platform, ix/retry, ix/pcre2-world and ix/zlib-world:

```c
#include "routerfw.h"

static bool run(void *ctx, str command, const str *input, struct buf *out, struct error *err);
struct routerfw_shell sh = {.run = run, .ctx = ssh};

struct routerfw_release r;
struct buf image;
buf_init(&image, alloc_heap());
struct error err;
if (routerfw_latest(nullptr, STR("RT-BE88U"), &r, &err) != status_ok ||
    routerfw_download(nullptr, &r, &image, &err) != status_ok) {
    // err.text: the Go's words
}
struct routerfw_trial t;
if (routerfw_stage(&sh, buf_str(&image), buf_str(&r.version), running, nullptr, nullptr, &t, &err) != status_ok) {
    // ...
}
```

| Rust | C |
| --- | --- |
| `check_name`, `render_names` (a `BTreeMap`), `parse_names` (a `Prefix`) | `routerfw_check_name`, `routerfw_render_names` and `routerfw_parse_names` over a `struct routerfw_names` (kept in name order; `routerfw_names_put`, `_get`, `_drop`), a `struct routerfw_prefix` (`routerfw_prefix_contains`, `_text`) |
| `parse_boot_state`, `other`, `permanent`, `once`, `read_boot_state` | `routerfw_parse_boot_state`, `routerfw_other`, `routerfw_permanent`, `routerfw_once` (the argument as a number), `routerfw_read_boot_state`, `routerfw_boot_state_text` |
| `latest_release`, `running_version`, `latest`, `download`, `unpack` | `routerfw_latest_release`, `routerfw_running_version`, `routerfw_latest`, `routerfw_download` (on a `struct netclient_client *`, nullptr for netclient's shared one), `routerfw_unpack`; a `struct routerfw_release`, given back with `routerfw_release_drop` |
| `Shell`, an `FnMut(&str, Option<&[u8]>) -> (String, Option<ShellError>)` | `struct routerfw_shell`: a function given the command and its input (nullptr for none), appending the output to `out` and answering false with the failure in `err`, and its context |
| `State`, `Trial`, `InstallResult`, `read_state`, `write_state` | `struct routerfw_state`, `routerfw_trial`, `routerfw_result` (decl records, given back with `decl_drop`); stamps are the RFC 3339 text Go writes; `routerfw_read_state`, `routerfw_decode_state`, `routerfw_write_state` |
| `stage`, `healthy`, `healthy_within`, `decide`, `commit`, `revert`, `record_died`, `failed` | `routerfw_stage` (its progress to a `say` function and context, nullptr for none), `routerfw_healthy`, `routerfw_healthy_within` (milliseconds), `routerfw_decide` (an `enum routerfw_step`), `routerfw_commit`, `routerfw_revert`, `routerfw_record_died`, `routerfw_failed` |

The release page is matched with PCRE2 (ix/pcre2-world), with Go's `\s` and `\d` spelled out as the
ASCII classes they are in Go. The archive is read by a port of Go's `archive/zip` reader
(`src/gozip.c`), inflating through zlib (ix/zlib-world, its memory through the world's allocator);
SHA-256 is ix/base's. The record is written as Go's `json.MarshalIndent` writes it, with
`<`, `>` and `&` escaped, and a stamp is read and written by ix/base (`base/dates.h`) and, when it
isn't one, worded as Go's `time.Time.UnmarshalJSON` words it. The health check is tried again through ix/retry.

Where it differs from the Go and the Rust:

- A function that fails returns no partly read value with its error (Go's `ReadState`,
  `ParseBootState` and `Stage` return one beside it, which no caller uses).
- A corrupt deflate stream fails as `flate: corrupt deflate stream`, where Go names the offset
  (`flate: corrupt input before offset 5`).
- The record is read with [decl](https://forgejo.romaine.life/ix/decl): its words for JSON that
  won't read and for a wrongly typed value (where Go says `Time.UnmarshalJSON: input is not a JSON
  string` or `json: cannot unmarshal string into Go struct field ...`), and keys matched exactly
  where Go's match in any case. A stamp written with a JSON escape is read with the escape decoded
  before the check, so `...00\u005a` is taken as `...00Z`, where Go refuses it quoting the escape.
- An error's text is held in base's `struct error`, at most 2,047 bytes, and not the error it
  wraps.
- A stamp a caller leaves empty is written empty (Go's zero time would be written as
  `0001-01-01T00:00:00Z`; a missing one is read as that).
- A slot number past 2 in a boot state is no slot (the Rust's index panicked).
- `healthy_within` tries the probe again through ix/retry's `retry_run`, a steady pause of the
  interval within the time given (the router has no event to wait on), and fails in the last
  probe's own words, which the record keeps as the reason.

## Testing

```sh
bootstrap test ix/routerfw=<this checkout>   # in an ix/ix checkout (ix.md §8.1)
```

`test/routerfw_test.c` carries the Rust's tests, against recorded router output and a fake shell
(no router is touched), and adds checks of the archive reader (a deflated release Python's
`zipfile` wrote, a corrupt stream, Go's path rules and checksum), the names' words, and the stamps
Go takes and refuses, in its words.

## Shipping

The C is built into ix.exe by the world (kb c-world-birth-playbook), not taken by tag.
