package routerfw

import (
	"archive/zip"
	"bytes"
	"crypto/sha256"
	"encoding/hex"
	"fmt"
	"io"
	"net/netip"
	"strings"
	"testing"
	"time"
)

// report is bcm_bootstate's report as the RT-BE88U printed it on 2026-11-14, booted and
// committed on the second slot.
const report = `rd_metadata: committed 2 valid 1,2 seq 11,12
rd_metadata: committed 2 valid 1,2 seq 11,12

  Boot image state: rd_metadata: committed 2 valid 1,2 seq 11,12
BOOT_SET_PART2_IMAGE
  Booted Partition: Second
  Reboot Partition: Second

  First  partition type           : pureUBI/GPT
  First  partition sequence number: 11
  First  partition image tag      : $imageversion:  $
  First  partition commit flag    : 0
B>Second partition type           : pureUBI/GPT
B>Second partition sequence number: 12
B>Second partition image tag      : $imageversion:  $
B>Second partition commit flag    : 1

To set boot state usage: bcm_bootstate [state], where your state options are:
  1 or BOOT_SET_NEW_IMAGE
`

func TestParseBootState(t *testing.T) {
	s, err := ParseBootState(report)
	if err != nil {
		t.Fatal(err)
	}
	if s.Booted != 2 || s.Reboot != 2 || s.Committed[1] || !s.Committed[2] {
		t.Errorf("state = %+v", s)
	}
	if _, err := ParseBootState("bcm_bootstate: not found"); err == nil {
		t.Error("parsed a report with no slots")
	}
	if Permanent(1) != "5" || Permanent(2) != "7" || Once(1) != "6" || Once(2) != "8" {
		t.Error("the bcm_bootstate arguments are wrong")
	}
}

// fakeRouter is the router's shell as Stage and the checks use it: two slots,
// bcm_bootstate and bcm_flasher as the firmware has them, and the state file.
type fakeRouter struct {
	booted, reboot int
	committed      [3]bool
	image          []byte
	flashed        int // The slot bcm_flasher last wrote.
	state          string
	healthy        bool
	flashFails     bool
	ignoreOnce     bool // bcm_bootstate takes the once setting but the report doesn't change
	commands       []string
}

func newFakeRouter() *fakeRouter {
	f := &fakeRouter{booted: 2, reboot: 2, healthy: true}
	f.committed[2] = true
	return f
}

func (f *fakeRouter) report() string {
	word := func(n int) string { return map[int]string{1: "First", 2: "Second"}[n] }
	flag := func(n int) int {
		if f.committed[n] {
			return 1
		}
		return 0
	}
	return fmt.Sprintf("  Booted Partition: %s\n  Reboot Partition: %s\n  First  partition commit flag    : %d\nB>Second partition commit flag    : %d\n",
		word(f.booted), word(f.reboot), flag(1), flag(2))
}

func (f *fakeRouter) permanent(n int) {
	f.committed[n], f.committed[Other(n)], f.reboot = true, false, n
}

// boot restarts the router: the next boot's slot runs, and a once setting is spent.
func (f *fakeRouter) boot() {
	f.booted = f.reboot
	if !f.committed[f.reboot] {
		f.reboot = Other(f.reboot)
	}
}

func (f *fakeRouter) sh(command string, stdin io.Reader) (string, error) {
	f.commands = append(f.commands, command)
	switch {
	case command == "bcm_bootstate 2>&1":
		return f.report(), nil
	case strings.HasPrefix(command, "bcm_bootstate "):
		var n int
		fmt.Sscanf(command, "bcm_bootstate %d", &n)
		switch n {
		case 5, 7:
			f.permanent((n - 3) / 2)
		case 6, 8:
			if !f.ignoreOnce {
				f.reboot = (n - 4) / 2
			}
		default:
			return "", fmt.Errorf("unexpected %s", command)
		}
		return "", nil
	case command == "cat > "+imagePath:
		f.image, _ = io.ReadAll(stdin)
		return "", nil
	case strings.HasPrefix(command, "/bin/bcm_flasher "):
		// The real writer selects an automatic reboot by a substring in the
		// input filename, before the caller can establish a boot-once trial.
		if strings.Contains(command, "linux.trx") {
			f.flashed = Other(f.booted)
			f.permanent(f.flashed)
			f.boot()
			return "", fmt.Errorf("SSH disconnected: bcm_flasher rebooted")
		}
		if f.flashFails {
			return "ERROR!!! Failed to flash upgrade image \n", nil
		}
		f.flashed = Other(f.booted)
		f.permanent(f.flashed)
		return "Image flash complete, you may reboot the board\n", nil
	case strings.HasPrefix(command, "rm -f "):
		return "", nil
	case strings.HasPrefix(command, "cat "+StateFile):
		return f.state, nil
	case strings.HasPrefix(command, "mkdir -p "+Dir):
		b, _ := io.ReadAll(stdin)
		f.state = string(b)
		return "", nil
	case strings.HasPrefix(command, "nslookup "):
		if !f.healthy {
			return "nslookup: can't resolve '" + probeHost + "'\n", fmt.Errorf("exit status 1")
		}
		return "Name:      " + probeHost + "\nAddress 1: 104.21.28.144\n", nil
	case strings.HasPrefix(command, "curl "):
		return "200", nil
	}
	return "", fmt.Errorf("unexpected command %q", command)
}

func quiet(string) {}

func TestStageSetsTheNewSlotToBootOnce(t *testing.T) {
	f := newFakeRouter()
	trial, err := Stage(f.sh, []byte("image"), "3006_102.9_0", "3006_102_39451", quiet)
	if err != nil {
		t.Fatal(err)
	}
	if string(f.image) != "image" || f.flashed != 1 || trial.Slot != 1 {
		t.Errorf("image %q flashed to slot %d, trial %+v", f.image, f.flashed, trial)
	}
	if f.reboot != 1 || !f.committed[2] || f.committed[1] {
		t.Errorf("after staging: %s, want slot 1 once and slot 2 permanent", f.report())
	}
	s, err := ReadState(f.sh)
	if err != nil || s.Trial == nil || s.Trial.Version != "3006_102.9_0" || s.Trial.From != "3006_102_39451" {
		t.Errorf("state = %+v, %v", s, err)
	}

	// The new firmware boots and passes its check: it's kept.
	f.boot()
	bs, _ := ReadBootState(f.sh)
	if Decide(s, bs) != Check {
		t.Fatalf("decide on the trial boot = %v, want Check", Decide(s, bs))
	}
	if err := HealthyWithin(f.sh, time.Second, time.Millisecond); err != nil {
		t.Fatal(err)
	}
	if err := Commit(f.sh, s); err != nil {
		t.Fatal(err)
	}
	if f.reboot != 1 || !f.committed[1] || f.committed[2] {
		t.Errorf("after commit: %s", f.report())
	}
	s, _ = ReadState(f.sh)
	if s.Trial != nil || s.Last == nil || s.Last.Outcome != "installed" || s.Last.Version != "3006_102.9_0" {
		t.Errorf("state = %+v", s)
	}
	f.boot()
	if f.booted != 1 {
		t.Error("the kept firmware doesn't boot")
	}
}

func TestAFailedCheckGoesBack(t *testing.T) {
	f := newFakeRouter()
	if _, err := Stage(f.sh, []byte("image"), "3006_102.10_0", "3006_102.9_0", quiet); err != nil {
		t.Fatal(err)
	}
	f.boot()
	f.healthy = false
	s, _ := ReadState(f.sh)
	herr := HealthyWithin(f.sh, 0, time.Millisecond)
	if herr == nil || !strings.Contains(herr.Error(), "doesn't resolve") {
		t.Fatalf("check = %v", herr)
	}
	if err := Revert(f.sh, s, herr.Error()); err != nil {
		t.Fatal(err)
	}
	f.boot()
	if f.booted != 2 || !f.committed[2] {
		t.Errorf("after revert and reboot: %s", f.report())
	}
	s, _ = ReadState(f.sh)
	if s.Trial != nil || s.Last.Outcome != "rolled back" || len(s.Rejected) != 1 || s.Rejected[0] != "3006_102.10_0" {
		t.Errorf("state = %+v", s)
	}
}

func TestAFirmwareThatNeverBootsIsRecorded(t *testing.T) {
	f := newFakeRouter()
	if _, err := Stage(f.sh, []byte("image"), "3006_102.10_0", "3006_102.9_0", quiet); err != nil {
		t.Fatal(err)
	}
	f.boot() // It hangs, and is power cycled: the once setting is spent.
	f.boot()
	s, _ := ReadState(f.sh)
	bs, _ := ReadBootState(f.sh)
	if Decide(s, bs) != Died {
		t.Fatalf("decide = %v, want Died (%s)", Decide(s, bs), bs)
	}
	if err := RecordDied(f.sh, s); err != nil {
		t.Fatal(err)
	}
	s, _ = ReadState(f.sh)
	if s.Last.Outcome != "rolled back" || s.Rejected[0] != "3006_102.10_0" {
		t.Errorf("state = %+v", s)
	}
	bs, _ = ReadBootState(f.sh)
	if Decide(s, bs) != Nothing {
		t.Errorf("decide after recording = %v", Decide(s, bs))
	}
}

func TestStageRefusesAndSettles(t *testing.T) {
	f := newFakeRouter()
	f.reboot = 1 // Already set to boot the other slot.
	if _, err := Stage(f.sh, []byte("image"), "v", "w", quiet); err == nil || !strings.Contains(err.Error(), "isn't settled") {
		t.Errorf("stage on an unsettled router = %v", err)
	}
	if f.image != nil {
		t.Error("an image was copied to an unsettled router")
	}

	f = newFakeRouter()
	f.flashFails = true
	if _, err := Stage(f.sh, []byte("image"), "v", "w", quiet); err == nil || !strings.Contains(err.Error(), "stays on slot 2") {
		t.Errorf("stage with a failing flash = %v", err)
	}

	// The once setting doesn't take: the old slot is made permanent again, so a reboot
	// can't start a firmware nobody checks.
	f = newFakeRouter()
	f.ignoreOnce = true
	if _, err := Stage(f.sh, []byte("image"), "v", "w", quiet); err == nil || !strings.Contains(err.Error(), "stays on slot 2") {
		t.Errorf("stage whose once setting didn't take = %v", err)
	}
	if f.reboot != 2 || !f.committed[2] {
		t.Errorf("after a failed stage: %s", f.report())
	}
	if s, _ := ReadState(f.sh); s.Trial != nil {
		t.Errorf("a failed stage recorded a trial: %+v", s)
	}
}

func TestDecideOnACommittedTrial(t *testing.T) {
	s := State{Trial: &Trial{Version: "v", Slot: 1}}
	if d := Decide(s, BootState{Booted: 1, Reboot: 1, Committed: [3]bool{false, true, false}}); d != Committed {
		t.Errorf("decide = %v, want Committed", d)
	}
	if d := Decide(State{}, BootState{Booted: 1, Reboot: 1}); d != Nothing {
		t.Errorf("decide with no trial = %v", d)
	}
}

const page = `<p>Latest release:</p><pre><span>1b166f75a3d5e44f90cf0951f040a013381ac26055a59f31ae19515bd4ff41cf  GT-AX11000_3004_388.13_0_rog_ubi.w
e6bab32c5aa485f9142ad0d08dcbc8698ff23f4bf6d0d8e0f3db7456ebc1df8a  RT-BE88U_3006_102.9_0_nand_squashfs.pkgtb
</span></pre>
<p>Latest beta:</p><pre><span>0000000000000000000000000000000000000000000000000000000000000000  RT-BE88U_3006_102.10_beta1_nand_squashfs.pkgtb
</span></pre>`

func TestLatestRelease(t *testing.T) {
	r, err := LatestRelease(page, "RT-BE88U")
	if err != nil {
		t.Fatal(err)
	}
	want := Release{Model: "RT-BE88U", Version: "3006_102.9_0", Image: "RT-BE88U_3006_102.9_0_nand_squashfs.pkgtb",
		SHA256: "e6bab32c5aa485f9142ad0d08dcbc8698ff23f4bf6d0d8e0f3db7456ebc1df8a"}
	if r != want {
		t.Errorf("release = %+v", r)
	}
	if r.ZipURL() != "https://sourceforge.net/projects/asuswrt-merlin/files/RT-BE88U/Release/RT-BE88U_3006_102.9_0.zip/download" {
		t.Errorf("zip = %s", r.ZipURL())
	}
	if _, err := LatestRelease(page, "RT-BE96U"); err == nil {
		t.Error("found a release for a model the page doesn't list")
	}
	if RunningVersion("3.0.0.6", "102.9", "0") != "3006_102.9_0" {
		t.Error("running version")
	}
}

func archive(t *testing.T, files map[string]string) []byte {
	var b bytes.Buffer
	w := zip.NewWriter(&b)
	for name, body := range files {
		f, err := w.Create(name)
		if err != nil {
			t.Fatal(err)
		}
		f.Write([]byte(body))
	}
	w.Close()
	return b.Bytes()
}

func TestUnpackChecksBothSums(t *testing.T) {
	sum := sha256.Sum256([]byte("firmware"))
	good := hex.EncodeToString(sum[:])
	r := Release{Model: "RT-BE88U", Version: "3006_102.9_0", Image: "RT-BE88U_3006_102.9_0_nand_squashfs.pkgtb", SHA256: good}
	z := archive(t, map[string]string{r.Image: "firmware", "sha256sum.sha256": good + " *" + r.Image + "\n"})
	if image, err := Unpack(z, r); err != nil || string(image) != "firmware" {
		t.Errorf("unpack = %q, %v", image, err)
	}
	bad := r
	bad.SHA256 = strings.Repeat("0", 64)
	if _, err := Unpack(z, bad); err == nil || !strings.Contains(err.Error(), "asuswrt-merlin.net/download gives") {
		t.Errorf("unpack against another page sum = %v", err)
	}
	z = archive(t, map[string]string{r.Image: "firmware", "sha256sum.sha256": strings.Repeat("1", 64) + " *" + r.Image + "\n"})
	if _, err := Unpack(z, r); err == nil || !strings.Contains(err.Error(), "sha256sum.sha256") {
		t.Errorf("unpack against another archive sum = %v", err)
	}
}

func TestNames(t *testing.T) {
	lan := netip.MustParsePrefix("192.168.50.0/24")
	names := map[string]string{"web.home.romaine.life": "192.168.50.41", "forgejo.romaine.life": "192.168.50.41"}
	text := string(RenderNames(names))
	if !strings.HasSuffix(text, "192.168.50.41 forgejo.romaine.life\n192.168.50.41 web.home.romaine.life\n") {
		t.Errorf("rendered %q", text)
	}
	got, err := ParseNames(text, lan)
	if err != nil || len(got) != 2 || got["forgejo.romaine.life"] != "192.168.50.41" {
		t.Errorf("parsed %v, %v", got, err)
	}
	for _, bad := range []string{
		"8.8.8.8 forgejo.romaine.life",
		"192.168.50.41 github.com",
		"192.168.50.41 romaine.life",
		"192.168.50.41 *.home.romaine.life",
		"192.168.50.41",
		"fd00::41 web.home.romaine.life",
		"192.168.50.41 web.home.romaine.life\n192.168.50.42 web.home.romaine.life",
	} {
		if _, err := ParseNames(bad, lan); err == nil {
			t.Errorf("accepted %q", bad)
		}
	}
}
