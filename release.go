package routerfw

import (
	"archive/zip"
	"bytes"
	"context"
	"crypto/sha256"
	"encoding/hex"
	"fmt"
	"io"
	"net/http"
	"regexp"
	"strings"
)

// DownloadPage is Asuswrt-Merlin's download page, which carries the SHA-256 of each
// model's current release image.
const DownloadPage = "https://www.asuswrt-merlin.net/download"

// Release is one model's Asuswrt-Merlin release: its version as the firmware names it
// (3006_102.9_0), its image's file name and SHA-256 as the download page gives them.
type Release struct {
	Model, Version, Image, SHA256 string
}

// ZipURL is where SourceForge serves the release.
func (r Release) ZipURL() string {
	return fmt.Sprintf("https://sourceforge.net/projects/asuswrt-merlin/files/%s/Release/%s_%s.zip/download", r.Model, r.Model, r.Version)
}

// LatestRelease is model's current release, read from the download page's "Latest
// release" block (its betas and retired models follow in blocks of their own).
func LatestRelease(page, model string) (Release, error) {
	_, block, ok := strings.Cut(page, "Latest release:")
	if !ok {
		return Release{}, fmt.Errorf("%s has no \"Latest release:\" block", DownloadPage)
	}
	block, _, _ = strings.Cut(block, "Latest beta:")
	block, _, _ = strings.Cut(block, "No longer supported:")
	re := regexp.MustCompile(`([0-9a-f]{64})\s+(` + regexp.QuoteMeta(model) + `_(\d+_[0-9.]+_[0-9A-Za-z]+)_[A-Za-z0-9_]*\.pkgtb)`)
	m := re.FindAllStringSubmatch(block, -1)
	if len(m) != 1 {
		return Release{}, fmt.Errorf("%s lists %d %s images, not one", DownloadPage, len(m), model)
	}
	return Release{Model: model, SHA256: m[0][1], Image: m[0][2], Version: m[0][3]}, nil
}

// RunningVersion is the version the firmware reports in nvram, named as releases are:
// firmver 3.0.0.6, buildno 102.9, extendno 0 is 3006_102.9_0.
func RunningVersion(firmver, buildno, extendno string) string {
	return strings.ReplaceAll(firmver, ".", "") + "_" + buildno + "_" + extendno
}

func get(ctx context.Context, client *http.Client, url string, limit int64) ([]byte, error) {
	req, err := http.NewRequestWithContext(ctx, "GET", url, nil)
	if err != nil {
		return nil, err
	}
	req.Header.Set("User-Agent", "at-home-tools router firmware")
	resp, err := client.Do(req)
	if err != nil {
		return nil, err
	}
	defer resp.Body.Close()
	if resp.StatusCode != http.StatusOK {
		return nil, fmt.Errorf("GET %s: %s", url, resp.Status)
	}
	b, err := io.ReadAll(io.LimitReader(resp.Body, limit+1))
	if err != nil {
		return nil, fmt.Errorf("GET %s: %w", url, err)
	}
	if int64(len(b)) > limit {
		return nil, fmt.Errorf("GET %s: larger than %d bytes", url, limit)
	}
	return b, nil
}

// Latest reads model's current release from the download page.
func Latest(ctx context.Context, client *http.Client, model string) (Release, error) {
	page, err := get(ctx, client, DownloadPage, 4<<20)
	if err != nil {
		return Release{}, err
	}
	return LatestRelease(string(page), model)
}

// Download fetches the release from SourceForge and returns its image, refusing one
// whose SHA-256 differs from the download page's or from the archive's own
// sha256sum.sha256.
func Download(ctx context.Context, client *http.Client, r Release) ([]byte, error) {
	z, err := get(ctx, client, r.ZipURL(), 256<<20)
	if err != nil {
		return nil, err
	}
	return Unpack(z, r)
}

// Unpack is the release's image from its archive, checked against both SHA-256s.
func Unpack(archive []byte, r Release) ([]byte, error) {
	zr, err := zip.NewReader(bytes.NewReader(archive), int64(len(archive)))
	if err != nil {
		return nil, fmt.Errorf("%s: %w", r.ZipURL(), err)
	}
	read := func(name string) ([]byte, error) {
		f, err := zr.Open(name)
		if err != nil {
			return nil, fmt.Errorf("%s has no %s", r.ZipURL(), name)
		}
		defer f.Close()
		return io.ReadAll(f)
	}
	image, err := read(r.Image)
	if err != nil {
		return nil, err
	}
	sums, err := read("sha256sum.sha256")
	if err != nil {
		return nil, err
	}
	sum := sha256.Sum256(image)
	got := hex.EncodeToString(sum[:])
	if got != r.SHA256 {
		return nil, fmt.Errorf("%s's SHA-256 is %s; %s gives %s", r.Image, got, DownloadPage, r.SHA256)
	}
	listed := false
	for _, line := range strings.Split(string(sums), "\n") {
		f := strings.Fields(line)
		if len(f) == 2 && strings.TrimPrefix(f[1], "*") == r.Image {
			listed = f[0] == got
		}
	}
	if !listed {
		return nil, fmt.Errorf("%s's SHA-256 %s isn't the one its archive's sha256sum.sha256 lists", r.Image, got)
	}
	return image, nil
}
