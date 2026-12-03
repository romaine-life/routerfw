// The Rust crate side by side with the Go (ATT-89): TestCompare writes generated cases and
// the Go's answers into CMP_DIR, one file per part, for the Rust crate's compare tests to
// run through the Rust and compare. Skipped unless CMP_DIR is set; README.md says how to
// run them.

package routerfw

import (
	"archive/zip"
	"bytes"
	"crypto/sha256"
	"encoding/hex"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	mrand "math/rand/v2"
	"net/netip"
	"os"
	"path/filepath"
	"regexp"
	"strings"
	"testing"
)

// cmpCase is one input and the Go's answer, written as one line of text.
type cmpCase struct {
	In  map[string]any `json:"in"`
	Out string         `json:"out"`
}

func errText(err error) string {
	if err == nil {
		return ""
	}
	return "error: " + err.Error()
}

func pick[T any](r *mrand.Rand, xs []T) T { return xs[r.IntN(len(xs))] }

func join(r *mrand.Rand, pieces []string, max int) string {
	var b strings.Builder
	for n := r.IntN(max + 1); n > 0; n-- {
		b.WriteString(pick(r, pieces))
	}
	return b.String()
}

// Odd characters: every kind of white space Go's Fields and TrimSpace know, controls,
// quotes, non-ASCII digits and letters, the replacement character.
var odd = []string{" ", "\t", "\n", "\r", "\v", "\f", "\u0085", " ", " ", " ", " ", "　", "​", "\x00", "\x7f", "\"", "\\", "é", "٣", "�", "\U0001F600", ""}

func TestCompare(t *testing.T) {
	dir := os.Getenv("CMP_DIR")
	if dir == "" {
		t.Skip("CMP_DIR is not set")
	}
	r := mrand.New(mrand.NewPCG(89, 52))
	write := func(name string, cases []cmpCase) {
		b, err := json.Marshal(cases)
		if err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(filepath.Join(dir, "go-"+name+".json"), b, 0o644); err != nil {
			t.Fatal(err)
		}
		t.Logf("%s: %d cases", name, len(cases))
	}
	write("names", nameCases(r))
	write("parse-names", parseNameCases(r))
	write("boot-state", bootStateCases(r))
	write("latest-release", releaseCases(r))
	write("unpack", unpackCases(r))
	write("state", stateCases(r))
	write("firmware", firmwareCases(r))
}

var labels = []string{"web", "home", "forgejo", "a", "0", "x-y", "-a", "a-", "A", "a_b", "*", "", "romaine", "life", "éx", "a--b", "9"}

func hostName(r *mrand.Rand) string {
	parts := make([]string, 1+r.IntN(3))
	for i := range parts {
		parts[i] = pick(r, labels)
	}
	name := strings.Join(parts, ".")
	switch r.IntN(6) {
	case 0:
		return name
	case 1:
		return name + "." + pick(r, []string{"romaine.life", "ROMAINE.life", "romaine.life.", "github.com"})
	case 2:
		return name + pick(r, odd) + ".romaine.life"
	}
	return name + ".romaine.life"
}

func nameCases(r *mrand.Rand) []cmpCase {
	var cases []cmpCase
	fixed := []string{"", "romaine.life", ".romaine.life", "a.romaine.life", "a..romaine.life", "x.romaine.lifex", "\"q\".romaine.life", "\x01.romaine.life", "é.romaine.life", "\U0001F600.romaine.life", ""}
	for _, n := range fixed {
		cases = append(cases, cmpCase{In: map[string]any{"name": n}, Out: errText(CheckName(n))})
	}
	for range 3000 {
		n := hostName(r)
		cases = append(cases, cmpCase{In: map[string]any{"name": n}, Out: errText(CheckName(n))})
	}
	return cases
}

var prefixes = []string{"192.168.50.0/24", "192.168.50.7/24", "10.0.0.0/8", "0.0.0.0/0", "192.168.50.41/32", "192.168.50.0/25"}
var addrs = []string{"192.168.50.41", "192.168.50.1", "192.168.50.255", "192.168.50.200", "192.168.51.1", "10.1.2.3", "8.8.8.8", "192.168.050.1", "192.168.50.256", "192.168.50", "192.168.50.1.1", "192.168.50.", ".192.168.50.1", "192..50.1", "::1", "fd00::41", "::ffff:192.168.50.41", "192.168.50.41%eth0", "", "0.0.0.0", "00.0.0.0", "1e1.0.0.0", "+1.2.3.4", "١.2.3.4", "192.168.50.41x"}

func parseNameCases(r *mrand.Rand) []cmpCase {
	var cases []cmpCase
	for range 4000 {
		var lines []string
		for n := r.IntN(5); n > 0; n-- {
			var line string
			switch r.IntN(8) {
			case 0:
				line = pick(r, []string{"", "# comment", "  # x y z", "#", "\t"})
			case 1:
				line = pick(r, addrs)
			case 2:
				line = pick(r, addrs) + " " + hostName(r) + " extra"
			default:
				line = pick(r, addrs) + pick(r, []string{" ", "\t", "  ", " ", "　", " \v "}) + hostName(r)
			}
			if r.IntN(4) == 0 {
				line = pick(r, []string{" ", "\r", "\t", "\u0085"}) + line + pick(r, []string{" ", "\r", "\t", " "})
			}
			lines = append(lines, line)
		}
		// Sometimes the same name twice, at the same or another address.
		if len(lines) > 0 && r.IntN(4) == 0 {
			lines = append(lines, pick(r, []string{"192.168.50.41", "192.168.50.42"})+" web.home.romaine.life", "192.168.50.41 web.home.romaine.life")
		}
		text := strings.Join(lines, pick(r, []string{"\n", "\r\n"}))
		pfx := pick(r, prefixes)
		lan := netip.MustParsePrefix(pfx)
		names, err := ParseNames(text, lan)
		out := errText(err)
		if err == nil {
			out = string(RenderNames(names))
		}
		cases = append(cases, cmpCase{In: map[string]any{"text": text, "lan": pfx}, Out: out})
	}
	return cases
}

var bootLines = []string{
	"  Booted Partition: Second", "  Booted Partition: First", "  Reboot Partition: First", "  Reboot Partition: Second",
	"Booted Partition:First", "\tReboot Partition:\tSecond\t", "  Booted Partition: Third", "  booted Partition: First",
	"  First  partition commit flag    : 0", "B>Second partition commit flag    : 1", "  Second partition commit flag : 0",
	"B> First partition commit flag:1", "  First partition commit flag    : 2", "First partition commit flag: 1 x",
	"FirstSecond partition commit flag: 1", "  First  partition type           : pureUBI/GPT", "rd_metadata: committed 2 valid 1,2 seq 11,12",
	"", " ", "  Booted Partition: Second ", "  Booted Partition: First", "  Reboot Partition: Second\r",
}

func bootStateCases(r *mrand.Rand) []cmpCase {
	var cases []cmpCase
	answer := func(out string) string {
		s, err := ParseBootState(out)
		if err != nil {
			return errText(err)
		}
		return fmt.Sprintf("%d %d %v | %s", s.Booted, s.Reboot, s.Committed, s)
	}
	cases = append(cases, cmpCase{In: map[string]any{"out": report}, Out: answer(report)})
	for range 4000 {
		var lines []string
		for n := r.IntN(7); n > 0; n-- {
			lines = append(lines, pick(r, bootLines))
		}
		out := strings.Join(lines, pick(r, []string{"\n", "\r\n", "\n\n"}))
		cases = append(cases, cmpCase{In: map[string]any{"out": out}, Out: answer(out)})
	}
	return cases
}

func hex64(r *mrand.Rand) string {
	const digits = "0123456789abcdef"
	b := make([]byte, 64)
	for i := range b {
		b[i] = digits[r.IntN(16)]
	}
	return string(b)
}

func releaseCases(r *mrand.Rand) []cmpCase {
	var cases []cmpCase
	models := []string{"RT-BE88U", "RT-BE96U", "GT-AX11000", "RT.BE88U", "RT-BE88U+", "", "RT-BE88U_3006", "rt-be88u", "(x)"}
	images := func(model string) string {
		return model + "_" + pick(r, []string{"3006", "3004", "٣٠", "3006a", ""}) + "_" +
			pick(r, []string{"102.9", "388.13", "102.10", "1..2", "", "1٢"}) + "_" +
			pick(r, []string{"0", "beta1", "rog", "", "é"}) + pick(r, []string{"_nand_squashfs", "_x", "", "_é"}) +
			pick(r, []string{".pkgtb", ".w", ".PKGTB", ".pkgtbx"})
	}
	for range 4000 {
		model := pick(r, models)
		var b strings.Builder
		for n := r.IntN(8); n > 0; n-- {
			switch r.IntN(9) {
			case 0:
				b.WriteString(pick(r, []string{"Latest release:", "Latest beta:", "No longer supported:", "latest release:", "<p>", "</pre>"}))
			case 1:
				b.WriteString(pick(r, odd))
			case 2:
				b.WriteString(strings.ToUpper(hex64(r)) + "  " + images(pick(r, models)) + "\n")
			case 3:
				b.WriteString(hex64(r)[:63] + "  " + images(model) + "\n")
			default:
				b.WriteString(hex64(r) + pick(r, []string{"  ", " ", "\t", "\n", " ", "", "\v", "\r\n "}) + images(pick(r, []string{model, model, pick(r, models)})) + "\n")
			}
		}
		page := b.String()
		rel, err := LatestRelease(page, model)
		out := errText(err)
		if err == nil {
			out = fmt.Sprintf("%q %q %q %q %s", rel.Model, rel.Version, rel.Image, rel.SHA256, rel.ZipURL())
		}
		cases = append(cases, cmpCase{In: map[string]any{"page": page, "model": model}, Out: out})
	}
	for _, v := range [][3]string{{"3.0.0.6", "102.9", "0"}, {"", "", ""}, {"3..0", "x", "é"}} {
		cases = append(cases, cmpCase{In: map[string]any{"running": v[:]}, Out: RunningVersion(v[0], v[1], v[2])})
	}
	return cases
}

type zipEntry struct {
	Name    string `json:"name"`
	Body    []byte `json:"body"`
	Deflate bool   `json:"deflate"`
}

func unpackCases(r *mrand.Rand) []cmpCase {
	var cases []cmpCase
	image := "RT-BE88U_3006_102.9_0_nand_squashfs.pkgtb"
	for range 1500 {
		body := []byte(pick(r, []string{"firmware", "", strings.Repeat("ab", 5000), "other"}))
		sum := sha256.Sum256(body)
		good := hex.EncodeToString(sum[:])
		rel := Release{Model: "RT-BE88U", Version: "3006_102.9_0", Image: image, SHA256: good}
		switch r.IntN(8) {
		case 0:
			rel.SHA256 = strings.Repeat("0", 64)
		case 1:
			rel.Image = pick(r, []string{".", "", "a/b", "/x", "x/", "dir", "./" + image, "a/../" + image, "é.pkgtb"})
		case 2:
			rel.SHA256 = strings.ToUpper(good)
		}
		var entries []zipEntry
		add := func(name string, b []byte) {
			entries = append(entries, zipEntry{Name: name, Body: b, Deflate: r.IntN(2) == 0})
		}
		sumLine := func() string {
			return pick(r, []string{good, strings.Repeat("1", 64), strings.ToUpper(good)}) + pick(r, []string{" *", "  ", " ", "\t*", " **"}) +
				pick(r, []string{image, rel.Image, "other.pkgtb"}) + pick(r, []string{"\n", "\r\n", "", " extra\n"})
		}
		for n := 1 + r.IntN(4); n > 0; n-- {
			switch r.IntN(10) {
			case 0:
				add(pick(r, []string{"dir/", "dir/x", image + "/", image + "/inner", `\` + image, "/" + image, "../" + image, "./" + image, "a/../" + image}), body)
			case 1:
				add(image, []byte("tampered"))
			case 2, 3:
				var s strings.Builder
				for k := 1 + r.IntN(3); k > 0; k-- {
					s.WriteString(sumLine())
				}
				add("sha256sum.sha256", []byte(s.String()))
			case 4:
				add("sha256sum.sha256", []byte(good+" *"+image+"\n\xff\xfe junk\n"))
			default:
				add(image, body)
				add("sha256sum.sha256", []byte(good+" *"+image+"\n"))
			}
		}
		z := buildZip(entries)
		switch r.IntN(10) {
		case 0:
			z = z[:r.IntN(len(z)+1)]
		case 1:
			if len(z) > 40 {
				z = bytes.Clone(z)
				z[30+r.IntN(len(z)-40)] ^= 0x55
			}
		case 2:
			z = append([]byte("prefix data "), z...)
		case 3:
			z = []byte(pick(r, []string{"", "not a zip", "PK\x05\x06"}))
		}
		image, err := Unpack(z, rel)
		out := errText(err)
		if err == nil {
			s := sha256.Sum256(image)
			out = "image " + hex.EncodeToString(s[:])
		}
		cases = append(cases, cmpCase{In: map[string]any{"zip": z, "release": []string{rel.Model, rel.Version, rel.Image, rel.SHA256}}, Out: out})
	}
	return cases
}

func buildZip(entries []zipEntry) []byte {
	var b bytes.Buffer
	w := zip.NewWriter(&b)
	for _, e := range entries {
		m := zip.Store
		if e.Deflate {
			m = zip.Deflate
		}
		f, err := w.CreateHeader(&zip.FileHeader{Name: e.Name, Method: m})
		if err != nil {
			continue
		}
		f.Write(e.Body)
	}
	w.Close()
	return b.Bytes()
}

var stamps = []string{
	`"2006-01-02T15:04:05Z"`, `"2006-01-02T15:04:05.123456789Z"`, `"2006-01-02T15:04:05.1234567891234Z"`, `"2006-01-02T15:04:05,5Z"`,
	`"2006-01-02T15:04:05+01:00"`, `"2006-01-02T15:04:05-07:30"`, `"2006-01-02T15:04:05+00:00"`, `"2006-01-02T5:04:05Z"`,
	`"2006-01-02T15:04:05+24:00"`, `"2006-01-02T15:04:05+25:00"`, `"2006-01-02T15:04:05+01:60"`, `"2006-01-02T15:04:05+01:61"`,
	`"2006-01-02T15:04:05+99:99"`, `"2006-02-30T15:04:05Z"`, `"2008-02-29T15:04:05Z"`, `"2006-13-02T15:04:05Z"`,
	`"2006-01-32T15:04:05Z"`, `"2006-01-02T24:00:00Z"`, `"2006-01-02T15:60:05Z"`, `"2006-01-02T15:04:60Z"`,
	`"2006-01-02t15:04:05z"`, `"2006-01-02T15:04:05"`, `"2006-01-02T15:04:05Zjunk"`, `"2006-01-02 15:04:05Z"`,
	`"06-01-02T15:04:05Z"`, `"2006-1-02T15:04:05Z"`, `"2006-01-2T15:04:05Z"`, `"2006-01-02T15:4:05Z"`,
	`"0000-01-01T00:00:00Z"`, `"9999-12-31T23:59:59.999999999-23:59"`, `"2006-01-02T15:04:05.Z"`, `"2006-01-02T15:04:05x01:00"`,
	`"é"`, `""`, `"2006-01-02T15:04:05+01:0"`, `"2006-01-02T15:04:05+0100"`, `"20a6-01-02T15:04:05Z"`, `"2006-01-02T15:04:05.0Z"`,
	`null`, `5`, `true`, `[]`, `{}`, `"2006-01-02T15:04:05Z"`, `"2001-09-09T01:46:40Z"`, `"1999-12-31T23:59:59.5-08:00"`,
}

var stateParts = []string{
	`"version": "3006_102.9_0"`, `"version": 5`, `"from": "3006_102_39451"`, `"from": null`, `"slot": 1`, `"slot": 2`, `"slot": -1`,
	`"slot": 5`, `"slot": "1"`, `"slot": 1.5`, `"slot": 1e0`, `"outcome": "installed"`, `"outcome": "rolled back"`, `"detail": "from x"`,
	`"detail": ""`, `"detail": "<&> "`, `"Version": "v2"`, `"VERSION": "v3"`, `"unknown": [1, {"a": 2}]`,
}

func stateObject(r *mrand.Rand, stamp string) string {
	var parts []string
	for n := r.IntN(5); n > 0; n-- {
		parts = append(parts, pick(r, stateParts))
	}
	if r.IntN(4) != 0 {
		parts = append(parts, fmt.Sprintf(`"%s": %s`, pick(r, []string{stamp, stamp, strings.ToUpper(stamp), "Started", "aT"}), pick(r, stamps)))
	}
	r.Shuffle(len(parts), func(i, j int) { parts[i], parts[j] = parts[j], parts[i] })
	return "{" + strings.Join(parts, ", ") + "}"
}

func stateText(r *mrand.Rand) string {
	var parts []string
	for n := r.IntN(5); n > 0; n-- {
		switch r.IntN(8) {
		case 0:
			parts = append(parts, `"trial": null`)
		case 1:
			parts = append(parts, pick(r, []string{`"rejected": ["a", "b"]`, `"rejected": []`, `"rejected": null`, `"rejected": [1]`, `"Rejected": ["c"]`}))
		case 2:
			parts = append(parts, pick(r, []string{`"trial": 5`, `"last": "x"`, `"trial": []`}))
		case 3, 4:
			parts = append(parts, `"`+pick(r, []string{"trial", "Trial", "TRIAL"})+`": `+stateObject(r, "started"))
		default:
			parts = append(parts, `"`+pick(r, []string{"last", "Last"})+`": `+stateObject(r, "at"))
		}
	}
	text := "{" + strings.Join(parts, ", ") + "}"
	switch r.IntN(20) {
	case 0:
		return text[:r.IntN(len(text)+1)]
	case 1:
		return pick(r, []string{"[]", "null", "5", `"x"`, " ", "{} {}", "{}\n"})
	}
	return text
}

var stamp = regexp.MustCompile(`"20[2-9][0-9]-[^"]*"`)

// normalize puts NOW for a stamp a run takes from the clock: the cases' own stamps are
// all before 2020.
func normalize(s string) string { return stamp.ReplaceAllString(s, `"NOW"`) }

func stateCases(r *mrand.Rand) []cmpCase {
	var cases []cmpCase
	for range 6000 {
		text := stateText(r)
		var out string
		var s State
		if err := json.Unmarshal([]byte(text), &s); err != nil {
			out = errText(err)
		} else {
			b, err := json.MarshalIndent(s, "", "  ")
			out = string(b) + errText(err)
		}
		cases = append(cases, cmpCase{In: map[string]any{"text": text}, Out: out})
	}
	return cases
}

// A firmware case: the fake router's start, a command made to fail, and the operation.
type fwCase struct {
	Booted     int     `json:"booted"`
	Reboot     int     `json:"reboot"`
	Committed  [3]bool `json:"committed"`
	State      string  `json:"state"`
	Healthy    bool    `json:"healthy"`
	FlashFails bool    `json:"flash_fails"`
	IgnoreOnce bool    `json:"ignore_once"`
	FailAt     int     `json:"fail_at"`
	FailOut    string  `json:"fail_out"`
	Op         string  `json:"op"`
	Image      string  `json:"image"`
}

func runFirmware(c fwCase) string {
	f := newFakeRouter()
	f.booted, f.reboot, f.committed, f.state, f.healthy, f.flashFails, f.ignoreOnce = c.Booted, c.Reboot, c.Committed, c.State, c.Healthy, c.FlashFails, c.IgnoreOnce
	var log []string
	n := 0
	sh := func(command string, stdin io.Reader) (string, error) {
		n++
		var in string
		if stdin != nil {
			b, _ := io.ReadAll(stdin)
			in = string(b)
			stdin = bytes.NewReader(b)
		}
		log = append(log, fmt.Sprintf("%q <%s>", command, normalize(in)))
		if n == c.FailAt {
			return c.FailOut, fmt.Errorf("injected failure %d", n)
		}
		return f.sh(command, stdin)
	}
	var says []string
	say := func(s string) { says = append(says, s) }
	var out string
	switch c.Op {
	case "stage":
		trial, err := Stage(sh, []byte(c.Image), "3006_102.10_0", "3006_102.9_0", say)
		out = errText(err)
		if err == nil {
			out = fmt.Sprintf("trial %s %s %d", trial.Version, trial.From, trial.Slot)
		}
	case "commit", "revert", "died":
		s, err := ReadState(sh)
		if err != nil || s.Trial == nil {
			out = "read: " + errText(err)
			break
		}
		switch c.Op {
		case "commit":
			out = errText(Commit(sh, s))
		case "revert":
			out = errText(Revert(sh, s, "the check failed"))
		default:
			out = errText(RecordDied(sh, s))
		}
	case "failed":
		out = errText(Failed(sh, "3006_102.10_0", errors.New("the download failed")))
	case "healthy":
		out = errText(Healthy(sh))
	case "decide":
		s, err := ReadState(sh)
		bs, berr := ReadBootState(sh)
		// The Rust returns no partly read value with an error; neither is used then.
		if err != nil {
			s = State{}
		}
		if berr != nil {
			bs = BootState{}
		}
		out = fmt.Sprintf("%s | %s | %v", errText(err), errText(berr), Decide(s, bs))
	}
	return fmt.Sprintf("%s\nsays %q\nlog %s\nrouter %d %d %v %q", out, says, strings.Join(log, "\n"), f.booted, f.reboot, f.committed, normalize(f.state))
}

func firmwareCases(r *mrand.Rand) []cmpCase {
	var cases []cmpCase
	trialState := func(slot int) string {
		return fmt.Sprintf(`{"trial": {"version": "3006_102.10_0", "from": "3006_102.9_0", "slot": %d, "started": "2001-02-03T04:05:06Z"}, "rejected": ["x"]}`, slot)
	}
	for range 4000 {
		c := fwCase{Booted: 2, Reboot: 2, Healthy: true, Op: pick(r, []string{"stage", "stage", "stage", "commit", "revert", "died", "failed", "healthy", "decide"})}
		c.Committed[2] = true
		switch r.IntN(6) {
		case 0:
			c.Booted, c.Reboot = 1+r.IntN(2), 1+r.IntN(2)
			c.Committed = [3]bool{false, r.IntN(2) == 0, r.IntN(2) == 0}
		case 1:
			c.Booted, c.Reboot, c.Committed = 1, 1, [3]bool{false, true, false}
		}
		c.Healthy = r.IntN(4) != 0
		c.FlashFails = r.IntN(6) == 0
		c.IgnoreOnce = r.IntN(6) == 0
		if r.IntN(2) == 0 {
			c.FailAt = 1 + r.IntN(12)
			c.FailOut = pick(r, []string{"", "  some\toutput \n", "Image flash complete", "Name: x"})
		}
		c.State = pick(r, []string{"", " \n", trialState(1), trialState(2), trialState(1), `{"last": {"outcome": "failed", "version": "v", "at": "2001-02-03T04:05:06+02:00"}}`, `{"trial": {"slot": 1, "started": 5}}`, "{bad"})
		c.Image = pick(r, []string{"image", "", "linux.trx"})
		out := runFirmware(c)
		var in map[string]any
		b, _ := json.Marshal(c)
		json.Unmarshal(b, &in)
		cases = append(cases, cmpCase{In: in, Out: out})
	}
	return cases
}
