package routerfw

import (
	"bytes"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"slices"
	"strings"
	"time"
)

// Shell runs one command through the router's shell, with stdin when it isn't nil,
// and returns its standard output; a command that exits non-zero is an error.
type Shell func(command string, stdin io.Reader) (string, error)

const (
	// Dir is where the agent, its state and the home names live on the router: /jffs
	// survives reboots and firmware installs.
	Dir       = "/jffs/at-home"
	StateFile = Dir + "/firmware.json"
	// bcm_flasher reboots itself when its filename contains linux.trx, bypassing
	// our boot-once setup. Give it a different name so Stage owns the reboot.
	imagePath = "/tmp/at-home-firmware.pkgtb"
	// probeHost is the public name the health check resolves and fetches.
	probeHost = "www.asuswrt-merlin.net"
)

// Trial is a firmware written and set to boot once, not yet made permanent.
type Trial struct {
	Version string    `json:"version"`
	From    string    `json:"from"`
	Slot    int       `json:"slot"`
	Started time.Time `json:"started"`
}

// Result is how the last install ended: "installed", "rolled back" or "failed".
type Result struct {
	Outcome string    `json:"outcome"`
	Version string    `json:"version"`
	Detail  string    `json:"detail,omitempty"`
	At      time.Time `json:"at"`
}

// State is the router's firmware record in StateFile. Rejected lists the versions
// rolled back, which are never installed again.
type State struct {
	Trial    *Trial   `json:"trial,omitempty"`
	Last     *Result  `json:"last,omitempty"`
	Rejected []string `json:"rejected,omitempty"`
}

// ReadState reads the record, empty when there is none yet.
func ReadState(sh Shell) (State, error) {
	var s State
	out, err := sh("cat "+StateFile+" 2>/dev/null || true", nil)
	if err != nil || strings.TrimSpace(out) == "" {
		return s, err
	}
	if err := json.Unmarshal([]byte(out), &s); err != nil {
		return s, fmt.Errorf("%s: %w", StateFile, err)
	}
	return s, nil
}

// WriteState replaces the record whole.
func WriteState(sh Shell, s State) error {
	b, _ := json.MarshalIndent(s, "", "  ")
	_, err := sh("mkdir -p "+Dir+" && cat > "+StateFile+".new && mv "+StateFile+".new "+StateFile, bytes.NewReader(b))
	return err
}

// ReadBootState asks bcm_bootstate which slot runs and which boots next.
func ReadBootState(sh Shell) (BootState, error) {
	out, err := sh("bcm_bootstate 2>&1", nil)
	if err != nil {
		return BootState{}, fmt.Errorf("bcm_bootstate: %w", err)
	}
	return ParseBootState(out)
}

func setBoot(sh Shell, arg string) error {
	_, err := sh("bcm_bootstate "+arg+" >/dev/null 2>&1", nil)
	return err
}

// Stage writes image to the slot not running and sets it to boot once, leaving the
// running slot the permanent one, and records the trial. It refuses a router not
// settled on its running slot, and checks the boot state it leaves before returning,
// so a reboot after it either runs the new firmware once or the old one.
func Stage(sh Shell, image []byte, version, from string, say func(string)) (Trial, error) {
	bs, err := ReadBootState(sh)
	if err != nil {
		return Trial{}, err
	}
	old := bs.Booted
	if bs.Reboot != old || !bs.Committed[old] {
		return Trial{}, fmt.Errorf("the router isn't settled on the slot it runs (%s); nothing was written", bs)
	}
	next := Other(old)
	say(fmt.Sprintf("copying %s (%d bytes) to the router", version, len(image)))
	if _, err := sh("cat > "+imagePath, bytes.NewReader(image)); err != nil {
		sh("rm -f "+imagePath, nil)
		return Trial{}, fmt.Errorf("copying the image: %w", err)
	}
	say(fmt.Sprintf("writing it to slot %d", next))
	out, err := sh("/bin/bcm_flasher "+imagePath+" 2>&1; rm -f "+imagePath, nil)
	if err != nil || !strings.Contains(out, "Image flash complete") {
		return Trial{}, fmt.Errorf("bcm_flasher didn't finish: %s; %s", oneLine(out, err), settle(sh, old))
	}
	// bcm_flasher makes the slot it wrote permanent; the running one goes back to being
	// permanent, and the new one boots once.
	if err := setBoot(sh, Permanent(old)); err != nil {
		return Trial{}, fmt.Errorf("making slot %d permanent again: %w; %s", old, err, settle(sh, old))
	}
	if err := setBoot(sh, Once(next)); err != nil {
		return Trial{}, fmt.Errorf("setting slot %d to boot once: %w; %s", next, err, settle(sh, old))
	}
	bs, err = ReadBootState(sh)
	if err != nil {
		return Trial{}, fmt.Errorf("%w; %s", err, settle(sh, old))
	}
	if bs.Reboot != next || !bs.Committed[old] || bs.Committed[next] {
		return Trial{}, fmt.Errorf("after setting slot %d to boot once the router reports %s; %s", next, bs, settle(sh, old))
	}
	t := Trial{Version: version, From: from, Slot: next, Started: time.Now().UTC()}
	s, err := ReadState(sh)
	if err != nil {
		return t, fmt.Errorf("%w; %s", err, settle(sh, old))
	}
	s.Trial = &t
	if err := WriteState(sh, s); err != nil {
		return t, fmt.Errorf("recording the trial: %w; %s", err, settle(sh, old))
	}
	return t, nil
}

// settle makes slot permanent again after a failed stage and says what the next boot
// runs.
func settle(sh Shell, slot int) string {
	setBoot(sh, Permanent(slot))
	bs, err := ReadBootState(sh)
	switch {
	case err != nil:
		return "the boot state can't be read back: don't reboot the router until `router firmware status` shows it"
	case bs.Reboot == slot && bs.Committed[slot]:
		return fmt.Sprintf("the router stays on slot %d, the firmware it runs now", slot)
	default:
		return fmt.Sprintf("the router reports %s: don't reboot it until `router firmware status` shows slot %d next", bs, slot)
	}
}

// Healthy says whether the router reaches the internet: its own DNS resolves a public
// name and an HTTPS fetch of it answers 200.
func Healthy(sh Shell) error {
	out, err := sh("nslookup "+probeHost+" 127.0.0.1 2>&1", nil)
	if err != nil || !strings.Contains(out, "Name:") {
		return fmt.Errorf("its DNS doesn't resolve %s: %s", probeHost, oneLine(out, err))
	}
	out, err = sh("curl -sS -o /dev/null -m 20 -w '%{http_code}' https://"+probeHost+"/ 2>&1", nil)
	if err != nil || strings.TrimSpace(out) != "200" {
		return fmt.Errorf("https://%s/ doesn't answer: %s", probeHost, oneLine(out, err))
	}
	return nil
}

func oneLine(out string, err error) string {
	s := strings.Join(strings.Fields(out), " ")
	if err != nil {
		s = strings.TrimSpace(s + " (" + err.Error() + ")")
	}
	if s == "" {
		return "no answer"
	}
	return s
}

// HealthyWithin checks every interval until the router is healthy or within has passed.
func HealthyWithin(sh Shell, within, interval time.Duration) error {
	deadline := time.Now().Add(within)
	for {
		err := Healthy(sh)
		if err == nil || time.Now().After(deadline) {
			return err
		}
		time.Sleep(interval)
	}
}

// Step is what a boot does about the firmware record.
type Step int

const (
	// Nothing: no trial is pending.
	Nothing Step = iota
	// Check: the trial's firmware is running uncommitted; check it, then commit or revert.
	Check
	// Committed: the trial's firmware runs and is already permanent; record it.
	Committed
	// Died: the router runs the old slot again, so the trial never finished a boot.
	Died
)

// Decide is what to do with the record s on a router in state b.
func Decide(s State, b BootState) Step {
	switch {
	case s.Trial == nil:
		return Nothing
	case b.Booted != s.Trial.Slot:
		return Died
	case b.Committed[s.Trial.Slot] && b.Reboot == s.Trial.Slot:
		return Committed
	default:
		return Check
	}
}

// Commit makes the trial's slot permanent and records the install.
func Commit(sh Shell, s State) error {
	t := *s.Trial
	if err := setBoot(sh, Permanent(t.Slot)); err != nil {
		return fmt.Errorf("making slot %d permanent: %w", t.Slot, err)
	}
	bs, err := ReadBootState(sh)
	if err != nil {
		return err
	}
	if bs.Reboot != t.Slot || !bs.Committed[t.Slot] {
		return fmt.Errorf("after making slot %d permanent the router reports %s", t.Slot, bs)
	}
	return record(sh, s, Result{Outcome: "installed", Version: t.Version, Detail: "from " + t.From})
}

// Revert makes the old slot permanent and records the rollback, rejecting the version;
// the caller reboots.
func Revert(sh Shell, s State, why string) error {
	t := *s.Trial
	old := Other(t.Slot)
	if err := setBoot(sh, Permanent(old)); err != nil {
		return fmt.Errorf("making slot %d permanent: %w", old, err)
	}
	bs, err := ReadBootState(sh)
	if err != nil {
		return err
	}
	if bs.Reboot != old {
		return fmt.Errorf("after making slot %d permanent the router reports %s", old, bs)
	}
	return reject(sh, s, why)
}

// RecordDied records a trial whose firmware never finished a boot: the router came
// back on the old slot by itself.
func RecordDied(sh Shell, s State) error {
	return reject(sh, s, fmt.Sprintf("the router came back running %s: %s never finished booting", s.Trial.From, s.Trial.Version))
}

func reject(sh Shell, s State, why string) error {
	if !slices.Contains(s.Rejected, s.Trial.Version) {
		s.Rejected = append(s.Rejected, s.Trial.Version)
	}
	return record(sh, s, Result{Outcome: "rolled back", Version: s.Trial.Version, Detail: why})
}

func record(sh Shell, s State, r Result) error {
	r.At = time.Now().UTC()
	s.Trial, s.Last = nil, &r
	return WriteState(sh, s)
}

// Failed records an install that stopped before anything was written to a slot.
func Failed(sh Shell, version string, err error) error {
	s, rerr := ReadState(sh)
	if rerr != nil {
		return errors.Join(err, rerr)
	}
	r := Result{Outcome: "failed", Version: version, Detail: err.Error(), At: time.Now().UTC()}
	s.Last = &r
	return WriteState(sh, s)
}
