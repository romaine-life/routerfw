//! Asuswrt-Merlin's current release for a model, fetched and checked against both its
//! SHA-256s (Go's release.go).

use std::io::Read;

use regex::Regex;
use sha2::{Digest, Sha256};

use crate::{Error, gozip};

/// Asuswrt-Merlin's download page, which carries the SHA-256 of each model's current
/// release image.
pub const DOWNLOAD_PAGE: &str = "https://www.asuswrt-merlin.net/download";

/// One model's Asuswrt-Merlin release: its version as the firmware names it
/// (3006_102.9_0), its image's file name and SHA-256 as the download page gives them.
#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct Release {
    pub model: String,
    pub version: String,
    pub image: String,
    pub sha256: String,
}

impl Release {
    /// Where SourceForge serves the release.
    pub fn zip_url(&self) -> String {
        format!(
            "https://sourceforge.net/projects/asuswrt-merlin/files/{}/Release/{}_{}.zip/download",
            self.model, self.model, self.version
        )
    }
}

/// `model`'s current release, read from the download page's "Latest release" block (its
/// betas and retired models follow in blocks of their own).
pub fn latest_release(page: &str, model: &str) -> Result<Release, Error> {
    let Some((_, block)) = page.split_once("Latest release:") else {
        return Err(Error::new(format!(
            "{DOWNLOAD_PAGE} has no \"Latest release:\" block"
        )));
    };
    let block = block.split_once("Latest beta:").map_or(block, |(b, _)| b);
    let block = block
        .split_once("No longer supported:")
        .map_or(block, |(b, _)| b);
    // Go's `\s` and `\d` are ASCII only, so they are spelled out: the regex crate's are
    // Unicode's.
    let re = Regex::new(&format!(
        r"([0-9a-f]{{64}})[\t\n\f\r ]+({}_([0-9]+_[0-9.]+_[0-9A-Za-z]+)_[A-Za-z0-9_]*\.pkgtb)",
        regex::escape(model)
    ))
    .expect("an escaped model makes a valid pattern");
    let m: Vec<_> = re.captures_iter(block).collect();
    if m.len() != 1 {
        return Err(Error::new(format!(
            "{DOWNLOAD_PAGE} lists {} {model} images, not one",
            m.len()
        )));
    }
    Ok(Release {
        model: model.to_string(),
        sha256: m[0][1].to_string(),
        image: m[0][2].to_string(),
        version: m[0][3].to_string(),
    })
}

/// The version the firmware reports in nvram, named as releases are: firmver 3.0.0.6,
/// buildno 102.9, extendno 0 is 3006_102.9_0.
pub fn running_version(firmver: &str, buildno: &str, extendno: &str) -> String {
    format!("{}_{buildno}_{extendno}", firmver.replace('.', ""))
}

fn get(client: &netclient::Client, url: &str, limit: u64) -> Result<Vec<u8>, Error> {
    let req = netclient::Request::get(url).header("User-Agent", "at-home-tools router firmware");
    let mut resp = client.send(req).map_err(|e| Error::new(e.to_string()))?;
    if resp.status() != 200 {
        return Err(Error::new(format!("GET {url}: {}", resp.status_line())));
    }
    let mut b = Vec::new();
    resp.body()
        .take(limit + 1)
        .read_to_end(&mut b)
        .map_err(|e| Error::new(format!("GET {url}: {e}")))?;
    if b.len() as u64 > limit {
        return Err(Error::new(format!("GET {url}: larger than {limit} bytes")));
    }
    Ok(b)
}

/// Reads `model`'s current release from the download page.
pub fn latest(client: &netclient::Client, model: &str) -> Result<Release, Error> {
    let page = get(client, DOWNLOAD_PAGE, 4 << 20)?;
    latest_release(&String::from_utf8_lossy(&page), model)
}

/// Fetches the release from SourceForge and returns its image, refusing one whose SHA-256
/// differs from the download page's or from the archive's own sha256sum.sha256.
pub fn download(client: &netclient::Client, r: &Release) -> Result<Vec<u8>, Error> {
    let z = get(client, &r.zip_url(), 256 << 20)?;
    unpack(&z, r)
}

/// The release's image from its archive, checked against both SHA-256s.
pub fn unpack(archive: &[u8], r: &Release) -> Result<Vec<u8>, Error> {
    let url = r.zip_url();
    let zr = gozip::Reader::new(archive).map_err(|e| Error::new(format!("{url}: {e}")))?;
    let read = |name: &str| {
        zr.read_file(name).map_err(|e| match e {
            None => Error::new(format!("{url} has no {name}")),
            Some(e) => Error::new(e),
        })
    };
    let image = read(&r.image)?;
    let sums = read("sha256sum.sha256")?;
    let got: String = Sha256::digest(&image)
        .iter()
        .map(|b| format!("{b:02x}"))
        .collect();
    if got != r.sha256 {
        return Err(Error::new(format!(
            "{}'s SHA-256 is {got}; {DOWNLOAD_PAGE} gives {}",
            r.image, r.sha256
        )));
    }
    let mut listed = false;
    for line in sums.split(|b| *b == b'\n') {
        let f = fields(line);
        if f.len() == 2 && f[1].strip_prefix(b"*").unwrap_or(f[1]) == r.image.as_bytes() {
            listed = f[0] == got.as_bytes();
        }
    }
    if !listed {
        return Err(Error::new(format!(
            "{}'s SHA-256 {got} isn't the one its archive's sha256sum.sha256 lists",
            r.image
        )));
    }
    Ok(image)
}

/// Go's `strings.Fields` over bytes that may not be UTF-8: split at Unicode white space,
/// a byte that isn't UTF-8 counting as no space.
fn fields(line: &[u8]) -> Vec<&[u8]> {
    let mut out = Vec::new();
    let mut start = None;
    let mut i = 0;
    for chunk in line.utf8_chunks() {
        for (j, c) in chunk.valid().char_indices() {
            let at = i + j;
            if c.is_whitespace() {
                if let Some(s) = start.take() {
                    out.push(&line[s..at]);
                }
            } else if start.is_none() {
                start = Some(at);
            }
        }
        i += chunk.valid().len();
        if !chunk.invalid().is_empty() && start.is_none() {
            start = Some(i);
        }
        i += chunk.invalid().len();
    }
    if let Some(s) = start {
        out.push(&line[s..]);
    }
    out
}
