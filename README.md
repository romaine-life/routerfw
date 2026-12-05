# routerfw

> A library of [ordos](https://forgejo.romaine.life/ordos/ordos): ordos is its first consumer,
> and what ordos needs decides a change here. Repositories outside ordos use it too, from
> `forgejo.romaine.life/ordos/routerfw`; what they need comes second.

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
- Home names: `CheckName`, `RenderNames` and `ParseNames` for the hosts file homesvc writes,
  and the dnsmasq line that reads it.

It was at-home-tools' `routerfw` package until shared packages got repositories of their own
([AGT-85](https://openproject.home.romaine.life/wp/AGT-85),
[AHT-258](https://openproject.home.romaine.life/wp/AHT-258)); router, router-agent and homesvc
import it ([AHT-254](https://openproject.home.romaine.life/wp/AHT-254)).

## Using it

```text
require forgejo.romaine.life/ordos/routerfw v0.1.0
```

## The Rust crate

`rust/` holds the same package in Rust
([ATT-89](https://openproject.home.romaine.life/wp/ATT-89), under
[ATT-52](https://openproject.home.romaine.life/wp/ATT-52)): every function, constant and error
as the Go has them, for the Rust router and homesvc. The Go stays until its last Go user has
converted.

```toml
routerfw = { git = "https://forgejo.romaine.life/ordos/routerfw", tag = "<the latest release tag>" }
```

| Go | Rust |
| --- | --- |
| `CheckName`, `RenderNames`, `ParseNames` | `check_name`, `render_names` (a `BTreeMap`), `parse_names` (a `Prefix`) |
| `ParseBootState`, `Other`, `Permanent`, `Once`, `ReadBootState` | `parse_boot_state`, `other`, `permanent`, `once`, `read_boot_state` |
| `LatestRelease`, `RunningVersion`, `Latest`, `Download`, `Unpack` | `latest_release`, `running_version`, `latest`, `download` (on a `netclient::Client`), `unpack` |
| `Shell` | `Shell`, any `FnMut(&str, Option<&[u8]>) -> (String, Option<ShellError>)`: the output and the failure, as Go's returns both |
| `State`, `Trial`, `Result`, `ReadState`, `WriteState` | `State`, `Trial`, `InstallResult`, `read_state`, `write_state` (read and written as Go's `encoding/json` does, through gojson) |
| `Stage`, `Healthy`, `HealthyWithin`, `Decide`, `Commit`, `Revert`, `RecordDied`, `Failed` | `stage`, `healthy`, `healthy_within`, `decide`, `commit`, `revert`, `record_died`, `failed` |

Where it differs from the Go:

- A function that fails returns no partly read value with its error (Go's `ReadState`,
  `ParseBootState` and `Stage` return one beside it, which no caller uses).
- The release archive is read by a port of Go's `archive/zip` reader; a corrupt deflate
  stream fails as `flate: corrupt deflate stream`, where Go names the offset
  (`flate: corrupt input before offset 5`).
- Text is UTF-8 (`&str`); Go's strings may carry bytes that aren't.

### Comparing with the Go

`compare_test.go` and `rust/src/compare.rs` run the same generated cases through both and
compare every answer: names, names files, boot-state reports, download pages, archives
(whole, truncated, corrupted, with duplicate and odd entry names), firmware records and the
firmware steps against a fake router, failing each shell command in turn. They run only when
`CMP_DIR` names an empty folder:

```text
CMP_DIR=<folder> go test -run TestCompare .
CMP_DIR=<folder> cargo test compare -- --nocapture --test-threads 1
```

On 2026-12-03 (Go 1.26.4): 26,515 cases, every answer the same but three corrupt deflate
streams' wording (above).

## Testing

`go test ./...` and `cargo test`, against recorded router output and a fake shell; no
router is touched.

## Shipping

A library: the `release-module` topic in
[pipeline-templates](https://forgejo.romaine.life/romaine-life/pipeline-templates)' `fleet.json`
tags each merge that changes the code, and every fleet repository whose `go.mod` requires it
gets a take-up. Forgejo pushes it to its public GitHub copy, which `proxy.golang.org` serves to
builds outside CI.
