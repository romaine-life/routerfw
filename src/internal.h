// What the library's files share, and what its tests reach past the header for.
#ifndef ROUTERFW_INTERNAL_H
#define ROUTERFW_INTERNAL_H

#include "routerfw.h"

// A str as printf's "%.*s" takes it.
#define ROUTERFW_S(s) (int)(s).len, (s).ptr

// Go's strconv.Quote (gostrings' quote in the Rust), appended to out.
void routerfw_quote(str s, struct buf *out);

// JSON text as Go's encoder writes its strings: <, >, & and U+2028 and U+2029 escaped (decl's
// writer escapes only what serde_json does). They only stand inside strings, so the whole text is
// gone over. Appended to out.
void routerfw_go_json(str in, struct buf *out);

// Go's strings.Fields over bytes that may not be UTF-8: split at Unicode white space, a byte that
// isn't UTF-8 counting as no space. Up to max fields go in fields; the count of all is answered.
size_t routerfw_fields(str line, str *fields, size_t max);

// strings.Join(strings.Fields(s), " "), appended to out.
void routerfw_join_fields(str s, struct buf *out);

// Go's strings.TrimSpace.
str routerfw_trim_space(str s);

// Whether s is a stamp Go's time.Time.UnmarshalJSON takes, worded as its error when not.
STATUS enum status routerfw_stamp_check(str s, struct error *err);
// time.Now() as Go's time.Time.MarshalJSON writes it (RFC 3339 with nanoseconds, trailing zeros
// cut, at the local offset), appended to out.
void routerfw_stamp_now(struct buf *out);
// Go's zero time as it writes it.
#define ROUTERFW_ZERO_STAMP "0001-01-01T00:00:00Z"
// The stamp of Unix time secs and nanos at offset seconds east, as routerfw_stamp_now writes it.
void routerfw_stamp_format(int64_t secs, uint32_t nanos, int32_t offset, struct buf *out);

// Lowercase hex of data's SHA-256, through mbedTLS's PSA, appended to out.
void routerfw_sha256_hex(str data, struct buf *out);

// Go's archive/zip reader, as much of it as Unpack uses (src/gozip.c): fs.ReadFile(zip.NewReader
// (archive), name). False with why in err; *opened false when the failure was opening the archive
// (err holds its words), or opening the entry (err is empty: Unpack words every such one alike).
struct routerfw_zip_file {
    str name;
    uint16_t flags;
    uint16_t method;
    uint32_t crc32;
    uint64_t compressed;
    uint64_t uncompressed;
    int64_t header_offset;
};
struct routerfw_zip {
    str data;
    struct routerfw_zip_file *files;
    size_t len;
    size_t cap;
};
STATUS enum status routerfw_zip_open(str data, struct routerfw_zip *z, struct error *err);
void routerfw_zip_drop(struct routerfw_zip *z);
// The entry's bytes, appended to out. *found false (err empty) is any failure opening it, which
// Unpack words alike; otherwise err holds the read's words.
STATUS enum status routerfw_zip_read(const struct routerfw_zip *z, str name, struct buf *out, bool *found,
                                     struct error *err);

#endif
