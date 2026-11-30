// Package routerfw installs and checks Asuswrt-Merlin on the ASUS RT-BE88U, from a home
// PC (router firmware install) or on the router itself (router-agent), and holds the
// home names file the router's dnsmasq reads.
//
// The router has two firmware slots. bcm_flasher writes the slot not running and marks
// it to boot from then on; an install then marks the running slot permanent again and
// the new one to boot once, so a new firmware that never comes up properly is left
// behind by the next reboot or power cycle. It is made permanent only after the router,
// running it, has reached the internet and resolved a public name.
//
// It is public because router, router-agent and homesvc, which writes the home names,
// are in their own repositories (romaine-life/router, romaine-life/homesvc; AHT-254).
package routerfw

import (
	"fmt"
	"regexp"
	"strconv"
	"strings"
)

// BootState is what bcm_bootstate reports: the slot running, the slot the next reboot
// starts, and each slot's commit flag (index 1 and 2; 0 is unused).
type BootState struct {
	Booted, Reboot int
	Committed      [3]bool
}

var (
	partLine   = regexp.MustCompile(`(?m)^\s*(Booted|Reboot) Partition:\s*(First|Second)\s*$`)
	commitLine = regexp.MustCompile(`(?m)^\s*(?:B>)?\s*(First|Second)\s+partition commit flag\s*:\s*([01])\s*$`)
)

func slot(word string) int {
	if word == "First" {
		return 1
	}
	return 2
}

// ParseBootState reads bcm_bootstate's report.
func ParseBootState(out string) (BootState, error) {
	var s BootState
	for _, m := range partLine.FindAllStringSubmatch(out, -1) {
		if m[1] == "Booted" {
			s.Booted = slot(m[2])
		} else {
			s.Reboot = slot(m[2])
		}
	}
	commits := commitLine.FindAllStringSubmatch(out, -1)
	for _, m := range commits {
		s.Committed[slot(m[1])] = m[2] == "1"
	}
	if s.Booted == 0 || s.Reboot == 0 || len(commits) != 2 {
		return s, fmt.Errorf("bcm_bootstate's report has no booted and reboot slot and two commit flags:\n%s", strings.TrimSpace(out))
	}
	return s, nil
}

// Other is the slot that isn't n.
func Other(n int) int { return 3 - n }

// Permanent is the bcm_bootstate argument that makes slot n boot from now on
// (BOOT_SET_PART1_IMAGE, BOOT_SET_PART2_IMAGE).
func Permanent(n int) string { return strconv.Itoa(3 + 2*n) }

// Once is the bcm_bootstate argument that makes slot n boot the next time only
// (BOOT_SET_PART1_IMAGE_ONCE, BOOT_SET_PART2_IMAGE_ONCE).
func Once(n int) string { return strconv.Itoa(4 + 2*n) }

func (s BootState) String() string {
	return fmt.Sprintf("running slot %d, next boot slot %d, committed: slot 1 %v, slot 2 %v", s.Booted, s.Reboot, s.Committed[1], s.Committed[2])
}
