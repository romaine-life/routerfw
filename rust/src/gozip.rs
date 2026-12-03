//! Go's `archive/zip` reader, as much of it as `Unpack` uses: `zip.NewReader` over the
//! archive's bytes, `Reader.Open` by name and `io.ReadAll` of what it opens, ported from Go
//! 1.26's reader.go so an archive is accepted, refused and read as Go reads it, the first
//! entry of a name winning, with Go's errors. Deflated entries are inflated by flate2; a
//! corrupt deflate stream is the one failure worded otherwise than Go's.

use std::collections::HashSet;
use std::io::Read;

const FILE_HEADER_SIGNATURE: u32 = 0x0403_4b50;
const DIRECTORY_HEADER_SIGNATURE: u32 = 0x0201_4b50;
const DIRECTORY64_LOC_SIGNATURE: u32 = 0x0706_4b50;
const DIRECTORY64_END_SIGNATURE: u32 = 0x0606_4b50;
const DATA_DESCRIPTOR_SIGNATURE: u32 = 0x0807_4b50;
const FILE_HEADER_LEN: usize = 30;
const DIRECTORY_HEADER_LEN: usize = 46;
const DIRECTORY_END_LEN: usize = 22;
const DATA_DESCRIPTOR_LEN: usize = 16;
const DIRECTORY64_LOC_LEN: usize = 20;
const DIRECTORY64_END_LEN: usize = 56;
const ZIP64_EXTRA_ID: u16 = 0x0001;

/// Go's errors, by their text.
pub(crate) const ERR_FORMAT: &str = "zip: not a valid zip file";
const ERR_CHECKSUM: &str = "zip: checksum error";
const EOF: &str = "EOF";
const UNEXPECTED_EOF: &str = "unexpected EOF";
const NEGATIVE_OFFSET: &str = "bytes.Reader.ReadAt: negative offset";

type Res<T> = Result<T, String>;

struct File {
    name: Vec<u8>,
    flags: u16,
    method: u16,
    crc32: u32,
    compressed: u64,
    uncompressed: u64,
    header_offset: i64,
}

pub(crate) struct Reader<'a> {
    data: &'a [u8],
    files: Vec<File>,
}

/// `bytes.Reader.ReadAt`: as many of `n` bytes as there are at `off`, and EOF when fewer.
fn read_at(data: &[u8], n: usize, off: i64) -> (Vec<u8>, Option<&'static str>) {
    if off < 0 {
        return (Vec::new(), Some(NEGATIVE_OFFSET));
    }
    let off = off as u64;
    if off >= data.len() as u64 {
        return (Vec::new(), Some(EOF));
    }
    let start = off as usize;
    let end = start.saturating_add(n).min(data.len());
    let got = data[start..end].to_vec();
    let err = (got.len() < n).then_some(EOF);
    (got, err)
}

/// `io.ReadFull` from a stream: EOF when nothing was there, unexpected EOF part-way.
fn read_full(stream: &mut &[u8], n: usize) -> Res<Vec<u8>> {
    if stream.is_empty() && n > 0 {
        return Err(EOF.into());
    }
    if stream.len() < n {
        *stream = &[];
        return Err(UNEXPECTED_EOF.into());
    }
    let (got, rest) = stream.split_at(n);
    *stream = rest;
    Ok(got.to_vec())
}

struct Buf<'a>(&'a [u8]);

impl Buf<'_> {
    fn u8(&mut self) -> u8 {
        let v = self.0[0];
        self.0 = &self.0[1..];
        v
    }
    fn u16(&mut self) -> u16 {
        u16::from(self.u8()) | u16::from(self.u8()) << 8
    }
    fn u32(&mut self) -> u32 {
        u32::from(self.u16()) | u32::from(self.u16()) << 16
    }
    fn u64(&mut self) -> u64 {
        u64::from(self.u32()) | u64::from(self.u32()) << 32
    }
    fn skip(&mut self, n: usize) {
        self.0 = &self.0[n..];
    }
}

struct DirectoryEnd {
    records: u64,
    size: u64,
    offset: u64,
}

impl<'a> Reader<'a> {
    /// `zip.NewReader(bytes.NewReader(data), len(data))`.
    pub(crate) fn new(data: &'a [u8]) -> Res<Reader<'a>> {
        let size = data.len() as i64;
        let (end, base) = read_directory_end(data, size)?;
        let start = (base + end.offset as i64) as usize;
        let mut stream = &data[start..];
        let mut files = Vec::new();
        let err = loop {
            match read_directory_header(&mut stream) {
                Ok(f) => files.push(File {
                    header_offset: f.header_offset.wrapping_add(base),
                    ..f
                }),
                Err(e) if e == ERR_FORMAT || e == UNEXPECTED_EOF => break e,
                Err(e) => return Err(e),
            }
        };
        // Go compares only the low 16 bits of the count.
        if files.len() as u16 != end.records as u16 {
            return Err(err);
        }
        Ok(Reader { data, files })
    }

    /// `fs.ReadFile(r, name)` as `Unpack` reads it: `Open`, then `io.ReadAll`. An error from
    /// `Open` is `Err(None)` (Unpack words every one alike); one from reading is its text.
    pub(crate) fn read_file(&self, name: &str) -> Result<Vec<u8>, Option<String>> {
        if !valid_path(name) {
            return Err(None);
        }
        let is_dir = |n: &str| Some(format!("read {n}: is a directory"));
        if name == "." {
            return Err(is_dir("./"));
        }
        // Go's file list: each entry under its name made valid, the first of a name kept,
        // and the folders every name implies.
        let mut seen = HashSet::new();
        let mut implied = false;
        let under = format!("{name}/");
        let mut found = None;
        for f in &self.files {
            let valid = valid_name(&f.name);
            if valid.is_empty() || !seen.insert(valid.clone()) {
                continue;
            }
            if valid == name.as_bytes() {
                found = Some(f);
                break;
            }
            if valid.starts_with(under.as_bytes()) {
                implied = true;
            }
        }
        let Some(f) = found else {
            return Err(if implied { is_dir(name) } else { None });
        };
        if f.name.ends_with(b"/") {
            return Err(is_dir(name));
        }
        let body = self.open(f).ok_or(None)?;
        self.read_all(f, body).map_err(Some)
    }

    /// `File.Open` up to its reader: the body's offset from the local header, and a method
    /// Go reads (stored or deflated). None is any error, which Unpack words alike.
    fn open(&self, f: &File) -> Option<i64> {
        let (buf, err) = read_at(self.data, FILE_HEADER_LEN, f.header_offset);
        if err.is_some() {
            return None;
        }
        let mut b = Buf(&buf);
        if b.u32() != FILE_HEADER_SIGNATURE {
            return None;
        }
        b.skip(22);
        let name_len = i64::from(b.u16());
        let extra_len = i64::from(b.u16());
        if f.method != 0 && f.method != 8 {
            return None;
        }
        Some(FILE_HEADER_LEN as i64 + name_len + extra_len)
    }

    /// `io.ReadAll` of the checksumReader over the body.
    fn read_all(&self, f: &File, body: i64) -> Res<Vec<u8>> {
        let start = f.header_offset.wrapping_add(body);
        let csize = f.compressed as i64;
        let body_bytes = section(self.data, start, csize);
        let mut out = Vec::new();
        let limit = f.uncompressed;
        let mut failed = None;
        {
            let mut read_into = |r: &mut dyn Read| {
                let mut chunk = [0u8; 32 * 1024];
                loop {
                    match r.read(&mut chunk) {
                        Ok(0) => return,
                        Ok(n) => {
                            out.extend_from_slice(&chunk[..n]);
                            if out.len() as u64 > limit {
                                failed = Some(ERR_FORMAT.to_string());
                                return;
                            }
                        }
                        Err(e) => {
                            failed = Some(inflate_error(&e));
                            return;
                        }
                    }
                }
            };
            if f.method == 0 {
                read_into(&mut &body_bytes[..]);
            } else {
                read_into(&mut flate2::read::DeflateDecoder::new(&body_bytes[..]));
            }
        }
        if let Some(e) = failed {
            return Err(e);
        }
        if out.len() as u64 != f.uncompressed {
            return Err(UNEXPECTED_EOF.into());
        }
        let sum = crc32fast::hash(&out);
        if f.flags & 0x8 != 0 {
            let desc = section(
                self.data,
                start.wrapping_add(csize),
                DATA_DESCRIPTOR_LEN as i64,
            );
            read_data_descriptor(&desc, f.crc32)?;
            if sum != f.crc32 {
                return Err(ERR_CHECKSUM.into());
            }
        } else if f.crc32 != 0 && sum != f.crc32 {
            return Err(ERR_CHECKSUM.into());
        }
        Ok(out)
    }
}

/// `io.NewSectionReader(r, off, n)`'s bytes: those of `[off, off+n)` that exist.
fn section(data: &[u8], off: i64, n: i64) -> Vec<u8> {
    if off < 0 || n <= 0 || off as u64 >= data.len() as u64 {
        return Vec::new();
    }
    let start = off as usize;
    let end = (off.saturating_add(n) as u64).min(data.len() as u64) as usize;
    data[start..end].to_vec()
}

fn inflate_error(e: &std::io::Error) -> String {
    if e.kind() == std::io::ErrorKind::UnexpectedEof {
        return UNEXPECTED_EOF.into();
    }
    format!("flate: {e}")
}

fn read_data_descriptor(desc: &[u8], crc: u32) -> Res<()> {
    let mut stream = desc;
    let eof = |e: String| {
        if e == EOF {
            UNEXPECTED_EOF.to_string()
        } else {
            e
        }
    };
    let first = read_full(&mut stream, 4).map_err(eof)?;
    let mut buf = [0u8; 12];
    let off = if Buf(&first).u32() != DATA_DESCRIPTOR_SIGNATURE {
        buf[..4].copy_from_slice(&first);
        4
    } else {
        0
    };
    let rest = read_full(&mut stream, 12 - off).map_err(eof)?;
    buf[off..12].copy_from_slice(&rest);
    if Buf(&buf).u32() != crc {
        return Err(ERR_CHECKSUM.into());
    }
    Ok(())
}

fn read_directory_header(stream: &mut &[u8]) -> Res<File> {
    let buf = read_full(stream, DIRECTORY_HEADER_LEN)?;
    let mut b = Buf(&buf);
    if b.u32() != DIRECTORY_HEADER_SIGNATURE {
        return Err(ERR_FORMAT.into());
    }
    b.skip(4); // creator and reader versions
    let flags = b.u16();
    let method = b.u16();
    b.skip(4); // modified time and date
    let crc32 = b.u32();
    let csize32 = b.u32();
    let usize32 = b.u32();
    let name_len = usize::from(b.u16());
    let extra_len = usize::from(b.u16());
    let comment_len = usize::from(b.u16());
    b.skip(4); // start disk number and internal attributes
    b.skip(4); // external attributes
    let mut header_offset = i64::from(b.u32());
    let d = read_full(stream, name_len + extra_len + comment_len)?;
    let name = d[..name_len].to_vec();
    let mut extra = Buf(&d[name_len..name_len + extra_len]);

    let mut f = File {
        name,
        flags,
        method,
        crc32,
        compressed: u64::from(csize32),
        uncompressed: u64::from(usize32),
        header_offset,
    };
    let mut need_usize = usize32 == u32::MAX;
    let mut need_csize = csize32 == u32::MAX;
    let mut need_offset = header_offset == i64::from(u32::MAX);
    while extra.0.len() >= 4 {
        let tag = extra.u16();
        let size = usize::from(extra.u16());
        if extra.0.len() < size {
            break;
        }
        let mut field = Buf(&extra.0[..size]);
        extra.skip(size);
        if tag == ZIP64_EXTRA_ID {
            if need_usize {
                need_usize = false;
                if field.0.len() < 8 {
                    return Err(ERR_FORMAT.into());
                }
                f.uncompressed = field.u64();
            }
            if need_csize {
                need_csize = false;
                if field.0.len() < 8 {
                    return Err(ERR_FORMAT.into());
                }
                f.compressed = field.u64();
            }
            if need_offset {
                need_offset = false;
                if field.0.len() < 8 {
                    return Err(ERR_FORMAT.into());
                }
                header_offset = field.u64() as i64;
                f.header_offset = header_offset;
            }
        }
    }
    let _ = need_usize;
    if need_csize || need_offset {
        return Err(ERR_FORMAT.into());
    }
    Ok(f)
}

fn find_signature_in_block(b: &[u8]) -> Option<usize> {
    if b.len() < DIRECTORY_END_LEN {
        return None;
    }
    for i in (0..=b.len() - DIRECTORY_END_LEN).rev() {
        if b[i] == b'P' && b[i + 1] == b'K' && b[i + 2] == 0x05 && b[i + 3] == 0x06 {
            let n = usize::from(b[i + DIRECTORY_END_LEN - 2])
                | usize::from(b[i + DIRECTORY_END_LEN - 1]) << 8;
            if n + DIRECTORY_END_LEN + i > b.len() {
                return None;
            }
            return Some(i);
        }
    }
    None
}

fn read_directory_end(data: &[u8], size: i64) -> Res<(DirectoryEnd, i64)> {
    let mut found = None;
    for (i, mut blen) in [1024i64, 65 * 1024].into_iter().enumerate() {
        if blen > size {
            blen = size;
        }
        let (buf, _) = read_at(data, blen as usize, size - blen);
        if let Some(p) = find_signature_in_block(&buf) {
            found = Some((buf[p..].to_vec(), size - blen + p as i64));
            break;
        }
        if i == 1 || blen == size {
            return Err(ERR_FORMAT.into());
        }
    }
    let (buf, mut end_offset) = found.ok_or(ERR_FORMAT)?;
    let mut b = Buf(&buf[4..]);
    b.skip(4); // disk numbers
    b.skip(2); // records on this disk
    let mut d = DirectoryEnd {
        records: u64::from(b.u16()),
        size: u64::from(b.u32()),
        offset: u64::from(b.u32()),
    };
    let comment_len = usize::from(b.u16());
    if comment_len > b.0.len() {
        return Err("zip: invalid comment length".into());
    }
    if d.records == 0xffff || d.size == 0xffff || d.offset == 0xffff_ffff {
        let p = find_directory64_end(data, end_offset)?;
        if p >= 0 {
            end_offset = p;
            read_directory64_end(data, p, &mut d)?;
        }
    }
    let max = (1u64 << 63) - 1;
    if d.size > max || d.offset > max {
        return Err(ERR_FORMAT.into());
    }
    let mut base = end_offset
        .wrapping_sub(d.size as i64)
        .wrapping_sub(d.offset as i64);
    let o = base.wrapping_add(d.offset as i64);
    if o < 0 || o >= size {
        return Err(ERR_FORMAT.into());
    }
    if base > 0 {
        let off = d.offset as i64;
        let mut probe: &[u8] = &section(data, off, size - off);
        if read_directory_header(&mut probe).is_ok() {
            base = 0;
        }
    }
    Ok((d, base))
}

fn find_directory64_end(data: &[u8], end_offset: i64) -> Res<i64> {
    let loc = end_offset - DIRECTORY64_LOC_LEN as i64;
    if loc < 0 {
        return Ok(-1);
    }
    let (buf, err) = read_at(data, DIRECTORY64_LOC_LEN, loc);
    if let Some(e) = err {
        return Err(e.into());
    }
    let mut b = Buf(&buf);
    if b.u32() != DIRECTORY64_LOC_SIGNATURE || b.u32() != 0 {
        return Ok(-1);
    }
    let p = b.u64();
    if b.u32() != 1 {
        return Ok(-1);
    }
    Ok(p as i64)
}

fn read_directory64_end(data: &[u8], offset: i64, d: &mut DirectoryEnd) -> Res<()> {
    let (buf, err) = read_at(data, DIRECTORY64_END_LEN, offset);
    if let Some(e) = err {
        return Err(e.into());
    }
    let mut b = Buf(&buf);
    if b.u32() != DIRECTORY64_END_SIGNATURE {
        return Err(ERR_FORMAT.into());
    }
    b.skip(12);
    b.skip(4 + 4 + 8); // disk numbers and records on this disk
    d.records = b.u64();
    d.size = b.u64();
    d.offset = b.u64();
    Ok(())
}

/// Go's `fs.ValidPath`.
fn valid_path(name: &str) -> bool {
    if name == "." {
        return true;
    }
    name.split('/')
        .all(|e| !e.is_empty() && e != "." && e != "..")
}

/// Go's zip `toValidName`: backslashes as slashes, `path.Clean`, no leading `/` or `../`.
fn valid_name(name: &[u8]) -> Vec<u8> {
    let slashed: Vec<u8> = name
        .iter()
        .map(|&b| if b == b'\\' { b'/' } else { b })
        .collect();
    let p = clean(&slashed);
    let mut p: &[u8] = p.strip_prefix(b"/").unwrap_or(&p);
    while let Some(rest) = p.strip_prefix(b"../") {
        p = rest;
    }
    p.to_vec()
}

/// Go's `path.Clean`.
fn clean(path: &[u8]) -> Vec<u8> {
    if path.is_empty() {
        return b".".to_vec();
    }
    let rooted = path[0] == b'/';
    let mut out: Vec<&[u8]> = Vec::new();
    for e in path.split(|b| *b == b'/') {
        match e {
            b"" | b"." => {}
            b".." => {
                if out.last().is_some_and(|l| *l != b"..") {
                    out.pop();
                } else if !rooted {
                    out.push(b"..");
                }
            }
            e => out.push(e),
        }
    }
    let joined = out.join(&b'/');
    match (rooted, joined.is_empty()) {
        (true, _) => [b"/".as_slice(), &joined].concat(),
        (false, true) => b".".to_vec(),
        (false, false) => joined,
    }
}
