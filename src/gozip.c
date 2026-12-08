// house: counter
// Go's archive/zip reader, as much of it as Unpack uses: zip.NewReader over the archive's bytes,
// Reader.Open by name and io.ReadAll of what it opens, ported (through the Rust's gozip.rs) from
// Go 1.26's reader.go, so an archive is accepted, refused and read as Go reads it, the first entry
// of a name winning, with Go's errors. Deflated entries are inflated by zlib (through zlib-world);
// a corrupt deflate stream is the one failure worded otherwise than Go's, as in the Rust.
#include <stdckdint.h>
#include <string.h>

#include "internal.h"
#include "zlib_world.h"

enum : uint32_t {
    FILE_HEADER_SIGNATURE = 0x04034b50,
    DIRECTORY_HEADER_SIGNATURE = 0x02014b50,
    DIRECTORY64_LOC_SIGNATURE = 0x07064b50,
    DIRECTORY64_END_SIGNATURE = 0x06064b50,
    DATA_DESCRIPTOR_SIGNATURE = 0x08074b50,
};
static constexpr size_t FILE_HEADER_LEN = 30;
static constexpr size_t DIRECTORY_HEADER_LEN = 46;
static constexpr size_t DIRECTORY_END_LEN = 22;
static constexpr size_t DATA_DESCRIPTOR_LEN = 16;
static constexpr size_t DIRECTORY64_LOC_LEN = 20;
static constexpr size_t DIRECTORY64_END_LEN = 56;
#define ZIP64_EXTRA_ID 0x0001

// Go's errors, by their text.
static const char err_format[] = "zip: not a valid zip file";
static const char err_checksum[] = "zip: checksum error";
static const char eof[] = "EOF";
static const char unexpected_eof[] = "unexpected EOF";
static const char negative_offset[] = "bytes.Reader.ReadAt: negative offset";

// A failure: its words, or nullptr for none.
typedef const char *why;

// Size arithmetic that can't overflow in a valid call: an overflow is a broken invariant.
static size_t plus(size_t a, size_t b) {
    size_t r;
    if (ckd_add(&r, a, b)) {
        fault("routerfw: a zip size overflows");
    }
    return r;
}
static size_t minus(size_t a, size_t b) {
    size_t r;
    if (ckd_sub(&r, a, b)) {
        fault("routerfw: a zip size goes below zero");
    }
    return r;
}
// The most zlib takes in one call.
static constexpr size_t ZLIB_CHUNK = 1'073'741'824;

static size_t at_most(size_t a, size_t b) {
    return a < b ? a : b;
}

// bytes.Reader.ReadAt: as many of n bytes as there are at off (a view of data), and EOF when fewer.
static why read_at(str data, size_t n, int64_t off, str *got) {
    *got = (str){data.ptr, 0};
    if (off < 0) {
        return negative_offset;
    }
    if ((uint64_t)off >= data.len) {
        return eof;
    }
    size_t start = (size_t)off;
    size_t left;
    if (ckd_sub(&left, data.len, start)) {
        return eof;
    }
    *got = str_slice(data, start, at_most(n, left));
    return got->len < n ? eof : nullptr;
}

// io.ReadFull from a stream: EOF when nothing was there, unexpected EOF part-way.
static why read_full(str *stream, size_t n, str *got) {
    if (stream->len == 0 && n > 0) {
        return eof;
    }
    if (stream->len < n) {
        *stream = (str){stream->ptr, 0};
        return unexpected_eof;
    }
    *got = str_slice(*stream, 0, n);
    size_t left;
    if (ckd_sub(&left, stream->len, n)) {
        return unexpected_eof;
    }
    *stream = str_slice(*stream, n, left);
    return nullptr;
}

// Little-endian fields read in turn from bytes the caller has checked are there.
struct fields {
    str b;
    size_t at;
};

static uint8_t u8(struct fields *f) {
    uint8_t v = (uint8_t)f->b.ptr[f->at];
    f->at = plus(f->at, 1);
    return v;
}
static uint16_t u16(struct fields *f) {
    uint16_t lo = u8(f);
    return (uint16_t)((unsigned)lo | (unsigned)u8(f) << 8U);
}
static uint32_t u32(struct fields *f) {
    uint32_t lo = u16(f);
    return lo | (uint32_t)u16(f) << 16U;
}
static uint64_t u64(struct fields *f) {
    uint64_t lo = u32(f);
    return lo | (uint64_t)u32(f) << 32U;
}
static void skip(struct fields *f, size_t n) {
    f->at = plus(f->at, n);
}
static size_t left_of(const struct fields *f) {
    return minus(f->b.len, f->at);
}

// io.NewSectionReader(r, off, n)'s bytes: those of [off, off+n) that exist.
static str section(str data, int64_t off, int64_t n) {
    if (off < 0 || n <= 0 || (uint64_t)off >= data.len) {
        return (str){data.ptr, 0};
    }
    size_t start = (size_t)off;
    size_t left;
    (void)ckd_sub(&left, data.len, start);
    return str_slice(data, start, (uint64_t)n < left ? (size_t)n : left);
}

static why read_directory_header(str *stream, struct routerfw_zip_file *out) {
    str head;
    why e = read_full(stream, DIRECTORY_HEADER_LEN, &head);
    if (e != nullptr) {
        return e;
    }
    struct fields b = {head, 0};
    if (u32(&b) != DIRECTORY_HEADER_SIGNATURE) {
        return err_format;
    }
    skip(&b, 4); // creator and reader versions
    uint16_t flags = u16(&b);
    uint16_t method = u16(&b);
    skip(&b, 4); // modified time and date
    uint32_t crc = u32(&b);
    uint32_t csize32 = u32(&b);
    uint32_t usize32 = u32(&b);
    size_t name_len = u16(&b);
    size_t extra_len = u16(&b);
    size_t comment_len = u16(&b);
    skip(&b, 4); // start disk number and internal attributes
    skip(&b, 4); // external attributes
    int64_t header_offset = u32(&b);
    size_t rest_len;
    if (ckd_add(&rest_len, name_len, extra_len) || ckd_add(&rest_len, rest_len, comment_len)) {
        return err_format;
    }
    str d;
    e = read_full(stream, rest_len, &d);
    if (e != nullptr) {
        return e;
    }
    *out = (struct routerfw_zip_file){
        .name = str_slice(d, 0, name_len),
        .flags = flags,
        .method = method,
        .crc32 = crc,
        .compressed = csize32,
        .uncompressed = usize32,
        .header_offset = header_offset,
    };
    struct fields extra = {str_slice(d, name_len, extra_len), 0};
    bool need_usize = usize32 == UINT32_MAX;
    bool need_csize = csize32 == UINT32_MAX;
    bool need_offset = header_offset == (int64_t)UINT32_MAX;
    while (left_of(&extra) >= 4) {
        uint16_t tag = u16(&extra);
        size_t size = u16(&extra);
        if (left_of(&extra) < size) {
            break;
        }
        struct fields field = {str_slice(extra.b, extra.at, size), 0};
        skip(&extra, size);
        if (tag != ZIP64_EXTRA_ID) {
            continue;
        }
        if (need_usize) {
            need_usize = false;
            if (left_of(&field) < 8) {
                return err_format;
            }
            out->uncompressed = u64(&field);
        }
        if (need_csize) {
            need_csize = false;
            if (left_of(&field) < 8) {
                return err_format;
            }
            out->compressed = u64(&field);
        }
        if (need_offset) {
            need_offset = false;
            if (left_of(&field) < 8) {
                return err_format;
            }
            out->header_offset = (int64_t)u64(&field);
        }
    }
    if (need_csize || need_offset) {
        return err_format;
    }
    return nullptr;
}

// Where the end of central directory record starts in b, or false.
static bool find_signature_in_block(str b, size_t *at) {
    if (b.len < DIRECTORY_END_LEN) {
        return false;
    }
    size_t last;
    (void)ckd_sub(&last, b.len, DIRECTORY_END_LEN);
    for (size_t k = 0; k <= last; k++) {
        size_t i;
        (void)ckd_sub(&i, last, k);
        str sig = str_slice(b, i, 4);
        if (str_eq(sig, STR("PK"))) {
            size_t count_at = plus(i, minus(DIRECTORY_END_LEN, 2));
            struct fields count = {b, count_at};
            size_t n = u16(&count);
            size_t need;
            if (ckd_add(&need, n, DIRECTORY_END_LEN) || ckd_add(&need, need, i) || need > b.len) {
                return false;
            }
            *at = i;
            return true;
        }
    }
    return false;
}

struct directory_end {
    uint64_t records;
    uint64_t size;
    uint64_t offset;
};

static why find_directory64_end(str data, int64_t end_offset, int64_t *out) {
    int64_t loc = end_offset - (int64_t)DIRECTORY64_LOC_LEN;
    *out = -1;
    if (loc < 0) {
        return nullptr;
    }
    str buf;
    why e = read_at(data, DIRECTORY64_LOC_LEN, loc, &buf);
    if (e != nullptr) {
        return e;
    }
    struct fields b = {buf, 0};
    if (u32(&b) != DIRECTORY64_LOC_SIGNATURE) {
        return nullptr;
    }
    // The number of the disk with the zip64 end record's start.
    if (u32(&b) != 0) {
        return nullptr;
    }
    uint64_t p = u64(&b);
    if (u32(&b) != 1) {
        return nullptr;
    }
    *out = (int64_t)p;
    return nullptr;
}

static why read_directory64_end(str data, int64_t offset, struct directory_end *d) {
    str buf;
    why e = read_at(data, DIRECTORY64_END_LEN, offset, &buf);
    if (e != nullptr) {
        return e;
    }
    struct fields b = {buf, 0};
    if (u32(&b) != DIRECTORY64_END_SIGNATURE) {
        return err_format;
    }
    skip(&b, 12);
    skip(&b, 4 + 4 + 8); // disk numbers and records on this disk
    d->records = u64(&b);
    d->size = u64(&b);
    d->offset = u64(&b);
    return nullptr;
}

static why read_directory_end(str data, struct directory_end *d, int64_t *base_out) {
    int64_t size = (int64_t)data.len;
    str found = {};
    int64_t end_offset = 0;
    bool have = false;
    static const int64_t blens[] = {1024, (int64_t)65 * 1024};
    for (size_t i = 0; i < 2; i++) {
        int64_t blen = blens[i] > size ? size : blens[i];
        str buf;
        (void)read_at(data, (size_t)blen, size - blen, &buf);
        size_t p;
        if (find_signature_in_block(buf, &p)) {
            size_t rest;
            (void)ckd_sub(&rest, buf.len, p);
            found = str_slice(buf, p, rest);
            end_offset = size - blen + (int64_t)p;
            have = true;
            break;
        }
        if (i == 1 || blen == size) {
            return err_format;
        }
    }
    if (!have) {
        return err_format;
    }
    struct fields b = {found, 4};
    skip(&b, 4); // disk numbers
    skip(&b, 2); // records on this disk
    d->records = u16(&b);
    d->size = u32(&b);
    d->offset = u32(&b);
    size_t comment_len = u16(&b);
    if (comment_len > left_of(&b)) {
        return "zip: invalid comment length";
    }
    if (d->records == 0xffff || d->size == 0xffff || d->offset == 0xffffffff) {
        int64_t p;
        why e = find_directory64_end(data, end_offset, &p);
        if (e != nullptr) {
            return e;
        }
        if (p >= 0) {
            end_offset = p;
            e = read_directory64_end(data, p, d);
            if (e != nullptr) {
                return e;
            }
        }
    }
    uint64_t max = INT64_MAX;
    if (d->size > max || d->offset > max) {
        return err_format;
    }
    // Go's int64 arithmetic wraps; so does this, through uint64.
    int64_t base = (int64_t)((uint64_t)end_offset - d->size - d->offset);
    int64_t o = (int64_t)((uint64_t)base + d->offset);
    if (o < 0 || o >= size) {
        return err_format;
    }
    if (base > 0) {
        int64_t off = (int64_t)d->offset;
        str probe = section(data, off, size - off);
        struct routerfw_zip_file ignored;
        if (read_directory_header(&probe, &ignored) == nullptr) {
            base = 0;
        }
    }
    *base_out = base;
    return nullptr;
}

enum status routerfw_zip_open(str data, struct routerfw_zip *z, struct error *err) {
    *z = (struct routerfw_zip){.data = data};
    struct directory_end end;
    int64_t base;
    why e = read_directory_end(data, &end, &base);
    if (e != nullptr) {
        error_set(err, "%s", e);
        return status_failed;
    }
    int64_t start = (int64_t)((uint64_t)base + end.offset);
    size_t left;
    (void)ckd_sub(&left, data.len, (size_t)start);
    str stream = str_slice(data, (size_t)start, left);
    for (;;) {
        struct routerfw_zip_file f;
        e = read_directory_header(&stream, &f);
        if (e == err_format || e == unexpected_eof) {
            break;
        }
        if (e != nullptr) {
            error_set(err, "%s", e);
            routerfw_zip_drop(z);
            return status_failed;
        }
        f.header_offset = (int64_t)((uint64_t)f.header_offset + (uint64_t)base);
        if (z->len == z->cap) {
            size_t cap = 8;
            if (z->cap != 0 && ckd_mul(&cap, z->cap, 2)) {
                fault("routerfw: a zip directory too long to count");
            }
            z->files = z->files == nullptr ? ALLOC(alloc_heap(), struct routerfw_zip_file, cap)
                                           : ALLOC_RESIZE(alloc_heap(), z->files, z->cap, cap);
            z->cap = cap;
        }
        z->files[z->len] = f;
        (void)ckd_add(&z->len, z->len, 1);
    }
    // Go compares only the low 16 bits of the count.
    if ((uint16_t)z->len != (uint16_t)end.records) {
        error_set(err, "%s", e);
        routerfw_zip_drop(z);
        return status_failed;
    }
    return status_ok;
}

void routerfw_zip_drop(struct routerfw_zip *z) {
    if (z->files != nullptr) {
        ALLOC_DROP(alloc_heap(), z->files, z->cap);
    }
    *z = (struct routerfw_zip){};
}

// Go's fs.ValidPath.
static bool valid_path(str name) {
    if (str_eq(name, STR("."))) {
        return true;
    }
    size_t start = 0;
    for (size_t i = 0; i <= name.len; i++) {
        if (i < name.len && name.ptr[i] != '/') {
            continue;
        }
        str e = str_slice(name, start, minus(i, start));
        if (e.len == 0 || str_eq(e, STR(".")) || str_eq(e, STR(".."))) {
            return false;
        }
        start = plus(i, 1);
    }
    return true;
}

// Go's path.Clean of p, into out.
static void clean(str p, struct buf *out) {
    if (p.len == 0) {
        buf_put(out, STR("."));
        return;
    }
    bool rooted = p.ptr[0] == '/';
    // The kept elements, each a slice of p.
    str kept[64];
    str *elems = kept;
    size_t cap = sizeof kept / sizeof kept[0];
    size_t n = 0;
    size_t start = 0;
    for (size_t i = 0; i <= p.len; i++) {
        if (i < p.len && p.ptr[i] != '/') {
            continue;
        }
        str e = str_slice(p, start, minus(i, start));
        start = plus(i, 1);
        if (e.len == 0 || str_eq(e, STR("."))) {
            continue;
        }
        if (str_eq(e, STR(".."))) {
            if (n > 0 && !str_eq(elems[minus(n, 1)], STR(".."))) {
                n = minus(n, 1);
                continue;
            }
            if (rooted) {
                continue;
            }
        }
        if (n == cap) {
            size_t more;
            if (ckd_mul(&more, cap, 2)) {
                fault("routerfw: a zip name too deep to clean");
            }
            str *grown = ALLOC(alloc_heap(), str, more);
            for (size_t k = 0; k < n; k++) {
                grown[k] = elems[k];
            }
            if (elems != kept) {
                ALLOC_DROP(alloc_heap(), elems, cap);
            }
            elems = grown;
            cap = more;
        }
        elems[n++] = e;
    }
    if (rooted) {
        buf_put_byte(out, '/');
    }
    for (size_t i = 0; i < n; i++) {
        if (i > 0) {
            buf_put_byte(out, '/');
        }
        buf_put(out, elems[i]);
    }
    if (!rooted && n == 0) {
        buf_put(out, STR("."));
    }
    if (elems != kept) {
        ALLOC_DROP(alloc_heap(), elems, cap);
    }
}

// Go's zip toValidName: backslashes as slashes, path.Clean, no leading / or ../. Into out.
static void valid_name(str name, struct buf *out, struct buf *scratch) {
    buf_clear(scratch);
    for (size_t i = 0; i < name.len; i++) {
        buf_put_byte(scratch, name.ptr[i] == '\\' ? '/' : name.ptr[i]);
    }
    buf_clear(out);
    clean(buf_str(scratch), out);
    str p = buf_str(out);
    if (p.len > 0 && p.ptr[0] == '/') {
        p = str_slice(p, 1, minus(p.len, 1));
    }
    while (p.len >= 3 && p.ptr[0] == '.' && p.ptr[1] == '.' && p.ptr[2] == '/') {
        p = str_slice(p, 3, minus(p.len, 3));
    }
    buf_clear(scratch);
    buf_put(scratch, p);
    buf_clear(out);
    buf_put(out, buf_str(scratch));
}

// File.Open up to its reader: the body's offset from the local header, and a method Go reads
// (stored or deflated). False is any error, which Unpack words alike.
static bool open_entry(str data, const struct routerfw_zip_file *f, int64_t *body) {
    str buf;
    if (read_at(data, FILE_HEADER_LEN, f->header_offset, &buf) != nullptr) {
        return false;
    }
    struct fields b = {buf, 0};
    if (u32(&b) != FILE_HEADER_SIGNATURE) {
        return false;
    }
    skip(&b, 22);
    int64_t name_len = u16(&b);
    int64_t extra_len = u16(&b);
    if (f->method != 0 && f->method != 8) {
        return false;
    }
    *body = (int64_t)FILE_HEADER_LEN + name_len + extra_len;
    return true;
}

static why read_data_descriptor(str desc, uint32_t crc) {
    str stream = desc;
    str first;
    why e = read_full(&stream, 4, &first);
    if (e != nullptr) {
        return e == eof ? unexpected_eof : e;
    }
    uint8_t buf[12] = {};
    size_t off = 0;
    struct fields fb = {first, 0};
    if (u32(&fb) != DATA_DESCRIPTOR_SIGNATURE) {
        memcpy(buf, first.ptr, 4);
        off = 4;
    }
    size_t want;
    (void)ckd_sub(&want, (size_t)12, off);
    str rest;
    e = read_full(&stream, want, &rest);
    if (e != nullptr) {
        return e == eof ? unexpected_eof : e;
    }
    memcpy(&buf[off], rest.ptr, want);
    struct fields b = {(str){(const char *)buf, sizeof buf}, 0};
    if (u32(&b) != crc) {
        return err_checksum;
    }
    return nullptr;
}

// zlib's CRC-32 of a whole buffer, in pieces uInt can count.
static uint32_t crc_of(str s) {
    uLong sum = crc32(0, Z_NULL, 0);
    size_t at = 0;
    while (at < s.len) {
        size_t left;
        (void)ckd_sub(&left, s.len, at);
        uInt n = (uInt)at_most(left, ZLIB_CHUNK);
        sum = crc32(sum, (const Bytef *)&s.ptr[at], n);
        at = plus(at, n);
    }
    return (uint32_t)sum;
}

// The deflated body inflated onto out, 32 KiB at a time, failing once out passes limit; a stream
// that stops short ends quietly, as flate2's reader does, for the length check after it.
static why inflate_body(str body, uint64_t limit, struct buf *out) {
    z_stream z = {};
    zlib_world_memory(&z, alloc_heap());
    if (inflateInit2(&z, -MAX_WBITS) != Z_OK) {
        fault("routerfw: zlib's inflateInit2 failed");
    }
    z.next_in = (Bytef *)body.ptr; // zlib's API takes a non-const input it never writes
    size_t fed = 0;
    why result = nullptr;
    for (;;) {
        if (z.avail_in == 0 && fed < body.len) {
            size_t left;
            (void)ckd_sub(&left, body.len, fed);
            z.avail_in = (uInt)at_most(left, ZLIB_CHUNK);
            z.next_in = (Bytef *)&body.ptr[fed];
            fed = plus(fed, z.avail_in);
        }
        char chunk[32 * 1024];
        z.next_out = (Bytef *)chunk;
        z.avail_out = sizeof chunk;
        int r = inflate(&z, Z_NO_FLUSH);
        size_t made;
        (void)ckd_sub(&made, sizeof chunk, (size_t)z.avail_out);
        buf_put(out, (str){chunk, made});
        if (out->len > limit) {
            result = err_format;
            break;
        }
        if (r == Z_STREAM_END) {
            break;
        }
        if (r == Z_BUF_ERROR && z.avail_in == 0 && fed == body.len) {
            break;
        }
        if (r != Z_OK && r != Z_BUF_ERROR) {
            result = "flate: corrupt deflate stream";
            break;
        }
    }
    (void)inflateEnd(&z);
    return result;
}

// io.ReadAll of the checksumReader over the body, onto out.
static why read_all(str data, const struct routerfw_zip_file *f, int64_t body, struct buf *out) {
    int64_t start = (int64_t)((uint64_t)f->header_offset + (uint64_t)body);
    int64_t csize = (int64_t)f->compressed;
    str bytes = section(data, start, csize);
    size_t before = out->len;
    if (f->method == 0) {
        if (bytes.len > f->uncompressed) {
            return err_format;
        }
        buf_put(out, bytes);
    } else {
        why e = inflate_body(bytes, f->uncompressed, out);
        if (e != nullptr) {
            return e;
        }
    }
    size_t got;
    (void)ckd_sub(&got, out->len, before);
    if (got != f->uncompressed) {
        return unexpected_eof;
    }
    uint32_t sum = crc_of(str_slice(buf_str(out), before, got));
    if ((f->flags & 0x8U) != 0) {
        str desc = section(data, (int64_t)((uint64_t)start + (uint64_t)csize), (int64_t)DATA_DESCRIPTOR_LEN);
        why e = read_data_descriptor(desc, f->crc32);
        if (e != nullptr) {
            return e;
        }
        if (sum != f->crc32) {
            return err_checksum;
        }
    } else if (f->crc32 != 0 && sum != f->crc32) {
        return err_checksum;
    }
    return nullptr;
}

enum status routerfw_zip_read(const struct routerfw_zip *z, str name, struct buf *out, bool *found,
                              struct error *err) {
    *found = false;
    err->text[0] = 0;
    if (!valid_path(name)) {
        return status_failed;
    }
    if (str_eq(name, STR("."))) {
        *found = true;
        error_set(err, "read ./: is a directory");
        return status_failed;
    }
    // Go's file list: each entry under its name made valid, the first of a name kept, and the
    // folders every name implies. Only the first entry of the name matters, and an implied folder
    // is the same however many entries imply it, so no set of names seen is needed.
    struct buf valid, scratch;
    buf_init(&valid, alloc_heap());
    buf_init(&scratch, alloc_heap());
    const struct routerfw_zip_file *f = nullptr;
    bool implied = false;
    for (size_t i = 0; i < z->len && f == nullptr; i++) {
        valid_name(z->files[i].name, &valid, &scratch);
        str v = buf_str(&valid);
        if (v.len == 0) {
            continue;
        }
        if (str_eq(v, name)) {
            f = &z->files[i];
        } else if (v.len > name.len && v.ptr[name.len] == '/' && str_eq(str_slice(v, 0, name.len), name)) {
            implied = true;
        }
    }
    buf_drop(&valid);
    buf_drop(&scratch);
    if (f == nullptr) {
        if (implied) {
            *found = true;
            error_set(err, "read %.*s: is a directory", ROUTERFW_S(name));
        }
        return status_failed;
    }
    if (str_ends_with(f->name, STR("/"))) {
        *found = true;
        error_set(err, "read %.*s: is a directory", ROUTERFW_S(name));
        return status_failed;
    }
    int64_t body;
    if (!open_entry(z->data, f, &body)) {
        return status_failed;
    }
    *found = true;
    why e = read_all(z->data, f, body, out);
    if (e != nullptr) {
        error_set(err, "%s", e);
        return status_failed;
    }
    return status_ok;
}
