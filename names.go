package routerfw

import (
	"fmt"
	"net/netip"
	"regexp"
	"sort"
	"strings"
)

const (
	// NamesFile is the hosts file of home names the router's dnsmasq reads
	// (addn-hosts, from DnsmasqAdd) and rereads on SIGHUP.
	NamesFile = Dir + "/hosts"
	// DnsmasqAdd is Merlin's addition to the dnsmasq.conf the firmware generates.
	DnsmasqAdd = "/jffs/configs/dnsmasq.conf.add"
	// NamesDomain is the only domain the names may be in.
	NamesDomain = "romaine.life"
)

// DnsmasqLine is the line DnsmasqAdd carries for the names.
const DnsmasqLine = "addn-hosts=" + NamesFile

// DnsmasqCanary answers use-application-dns.net with NXDOMAIN, Mozilla's signal that the
// network's own DNS must be used: Firefox's default DNS over HTTPS otherwise asks a public
// resolver, which gives the home names' public addresses.
const DnsmasqCanary = "server=/use-application-dns.net/"

var label = regexp.MustCompile(`^[a-z0-9]([a-z0-9-]*[a-z0-9])?$`)

// CheckName refuses a name outside NamesDomain, or one that isn't a plain host name.
func CheckName(name string) error {
	rest, ok := strings.CutSuffix(name, "."+NamesDomain)
	if !ok {
		return fmt.Errorf("%q isn't under %s", name, NamesDomain)
	}
	for _, l := range strings.Split(rest, ".") {
		if !label.MatchString(l) {
			return fmt.Errorf("%q isn't a plain host name", name)
		}
	}
	return nil
}

// RenderNames is the hosts file for names, each at its address, sorted by name.
func RenderNames(names map[string]string) []byte {
	keys := make([]string, 0, len(names))
	for n := range names {
		keys = append(keys, n)
	}
	sort.Strings(keys)
	var b strings.Builder
	b.WriteString("# Home names, written by homesvc (romaine-life/at-home-tools); dnsmasq reads it as addn-hosts.\n")
	for _, n := range keys {
		fmt.Fprintf(&b, "%s %s\n", names[n], n)
	}
	return []byte(b.String())
}

// ParseNames reads a names file, refusing any name CheckName refuses or any address
// that isn't an IPv4 address in lan, so the names can only point home names at home.
func ParseNames(text string, lan netip.Prefix) (map[string]string, error) {
	names := map[string]string{}
	for n, line := range strings.Split(text, "\n") {
		line = strings.TrimSpace(line)
		if line == "" || strings.HasPrefix(line, "#") {
			continue
		}
		f := strings.Fields(line)
		if len(f) != 2 {
			return nil, fmt.Errorf("line %d: %q isn't an address and one name", n+1, line)
		}
		ip, err := netip.ParseAddr(f[0])
		if err != nil || !ip.Is4() || !lan.Contains(ip) {
			return nil, fmt.Errorf("line %d: %q isn't an IPv4 address in %s", n+1, f[0], lan)
		}
		if err := CheckName(f[1]); err != nil {
			return nil, fmt.Errorf("line %d: %w", n+1, err)
		}
		if names[f[1]] != "" && names[f[1]] != f[0] {
			return nil, fmt.Errorf("line %d: %s is named twice", n+1, f[1])
		}
		names[f[1]] = f[0]
	}
	return names, nil
}
