// SPDX-License-Identifier: MIT
#include "SideloadCore.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static bool sl_strncaseeq(const char *a, const char *b, size_t n) {
    for (size_t i = 0; i < n; ++i) {
        unsigned char ca = (unsigned char)a[i];
        unsigned char cb = (unsigned char)b[i];
        if (tolower(ca) != tolower(cb)) return false;
        if (ca == '\0') return true;
    }
    return true;
}

static const uint8_t *sl_find_bytes(const uint8_t *hay, size_t hay_len, const uint8_t *needle, size_t needle_len) {
    if (needle_len == 0) return hay;
    if (hay_len < needle_len) return NULL;
    size_t limit = hay_len - needle_len;
    for (size_t i = 0; i <= limit; ++i) {
        if (hay[i] == needle[0] && memcmp(hay + i, needle, needle_len) == 0) {
            return hay + i;
        }
    }
    return NULL;
}

static const char *sl_find_ci(const char *hay, size_t hay_len, const char *needle) {
    size_t nlen = strlen(needle);
    if (nlen == 0) return hay;
    if (hay_len < nlen) return NULL;
    size_t limit = hay_len - nlen;
    for (size_t i = 0; i <= limit; ++i) {
        if (sl_strncaseeq(hay + i, needle, nlen)) {
            return hay + i;
        }
    }
    return NULL;
}

static const char *sl_skip_ows(const char *p, const char *end) {
    while (p < end && (*p == ' ' || *p == '\t')) ++p;
    return p;
}

static void sl_copy_trimmed(const char *start, const char *end, char *dst, size_t dst_size) {
    while (start < end && (*start == ' ' || *start == '\t' || *start == '\r')) ++start;
    while (end > start && (end[-1] == ' ' || end[-1] == '\t' || end[-1] == '\r')) --end;
    size_t n = (size_t)(end - start);
    if (n >= dst_size) n = dst_size - 1;
    memcpy(dst, start, n);
    dst[n] = '\0';
}

static void sl_extract_boundary(const char *ct, char *out, size_t out_size) {
    out[0] = '\0';
    size_t ct_len = strlen(ct);
    if (!sl_find_ci(ct, ct_len, "multipart/form-data")) return;
    const char *b = sl_find_ci(ct, ct_len, "boundary=");
    if (!b) return;
    b += 9;
    const char *end = ct + ct_len;
    b = sl_skip_ows(b, end);
    if (b >= end) return;
    if (*b == '"') {
        ++b;
        const char *q = memchr(b, '"', (size_t)(end - b));
        if (!q || q == b) return;
        size_t n = (size_t)(q - b);
        if (n >= out_size) return;
        memcpy(out, b, n);
        out[n] = '\0';
    } else {
        const char *q = b;
        while (q < end && *q != ';' && *q != ' ' && *q != '\t' && *q != '\r') ++q;
        if (q == b) return;
        size_t n = (size_t)(q - b);
        if (n >= out_size) return;
        memcpy(out, b, n);
        out[n] = '\0';
    }
}

int sideload_parse_http_header(const char *buf, size_t len, SideloadHttpHeader *out, size_t *body_offset) {
    if (!buf || !out || !body_offset) return -1;
    memset(out, 0, sizeof(*out));
    *body_offset = 0;

    size_t scan_len = len > SIDELOAD_MAX_HEADER_BYTES ? SIDELOAD_MAX_HEADER_BYTES : len;
    const uint8_t *end_hdr = sl_find_bytes((const uint8_t *)buf, scan_len, (const uint8_t *)"\r\n\r\n", 4);
    if (!end_hdr) {
        return (len >= SIDELOAD_MAX_HEADER_BYTES) ? -1 : 0;
    }

    const char *hdr_end = (const char *)end_hdr;
    *body_offset = (size_t)((hdr_end + 4) - buf);

    const char *line_end = memchr(buf, '\n', (size_t)(hdr_end - buf));
    if (!line_end) line_end = hdr_end;
    const char *req_end = (line_end > buf && line_end[-1] == '\r') ? line_end - 1 : line_end;

    const char *sp1 = memchr(buf, ' ', (size_t)(req_end - buf));
    if (!sp1 || sp1 == buf) return -1;
    size_t mlen = (size_t)(sp1 - buf);
    if (mlen >= sizeof(out->method)) return -1;
    memcpy(out->method, buf, mlen);
    out->method[mlen] = '\0';

    const char *uri = sl_skip_ows(sp1 + 1, req_end);
    const char *sp2 = memchr(uri, ' ', (size_t)(req_end - uri));
    if (!sp2 || sp2 == uri) return -1;
    const char *proto = sl_skip_ows(sp2 + 1, req_end);
    if ((size_t)(req_end - proto) < 5 || memcmp(proto, "HTTP/", 5) != 0) return -1;

    const char *qmark = memchr(uri, '?', (size_t)(sp2 - uri));
    size_t plen = qmark ? (size_t)(qmark - uri) : (size_t)(sp2 - uri);
    if (plen == 0 || plen >= sizeof(out->path)) return -1;
    memcpy(out->path, uri, plen);
    out->path[plen] = '\0';

    if (qmark) {
        size_t qlen = (size_t)(sp2 - (qmark + 1));
        if (qlen >= sizeof(out->query)) return -1;
        memcpy(out->query, qmark + 1, qlen);
        out->query[qlen] = '\0';
    }

    const char *cur = (line_end < hdr_end) ? line_end + 1 : hdr_end;
    const bool localOnly = strncmp(out->path, "/api/camera/", 12) == 0 ||
                           strncmp(out->path, "/api/system/", 12) == 0;
    bool localHost = false;
    while (cur < hdr_end) {
        const char *nl = memchr(cur, '\n', (size_t)(hdr_end - cur));
        const char *lend = nl ? nl : hdr_end;
        const char *cr = (lend > cur && lend[-1] == '\r') ? lend - 1 : lend;
        const char *colon = memchr(cur, ':', (size_t)(cr - cur));
        if (colon) {
            size_t klen = (size_t)(colon - cur);
            const char *val = sl_skip_ows(colon + 1, cr);
            if (localOnly && klen == 4 && sl_strncaseeq(cur, "Host", 4)) {
                const char host[] = "127.0.0.1:8787";
                if (localHost || (size_t)(cr - val) != sizeof(host) - 1 ||
                    memcmp(val, host, sizeof(host) - 1)) return -1;
                localHost = true;
            } else if (localOnly && klen == 6 && sl_strncaseeq(cur, "Origin", 6)) {
                const char origin[] = "http://127.0.0.1:8787";
                if ((size_t)(cr - val) != sizeof(origin) - 1 || memcmp(val, origin, sizeof(origin) - 1)) return -1;
            } else if (klen == 14 && sl_strncaseeq(cur, "Content-Length", 14)) {
                char numbuf[32];
                sl_copy_trimmed(val, cr, numbuf, sizeof(numbuf));
                if (numbuf[0] == '\0') return -1;
                for (size_t i = 0; numbuf[i]; ++i) {
                    if (!isdigit((unsigned char)numbuf[i])) return -1;
                }
                errno = 0;
                unsigned long long parsed = strtoull(numbuf, NULL, 10);
                if (errno != 0 || parsed > SIDELOAD_MAX_IPA_BYTES) return -1;
                out->content_length = (uint64_t)parsed;
                out->has_content_length = true;
            } else if (klen == 12 && sl_strncaseeq(cur, "Content-Type", 12)) {
                sl_copy_trimmed(val, cr, out->content_type, sizeof(out->content_type));
                sl_extract_boundary(out->content_type, out->boundary, sizeof(out->boundary));
            } else if (klen == 6 && sl_strncaseeq(cur, "Expect", 6)) {
                char expbuf[64];
                sl_copy_trimmed(val, cr, expbuf, sizeof(expbuf));
                if (sl_strncaseeq(expbuf, "100-continue", 12)) {
                    out->expect_continue = true;
                }
            }
        }
        if (!nl) break;
        cur = nl + 1;
    }

    if (localOnly && !localHost) return -1;
    return 1;
}

static int sl_hexval(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

bool sideload_extract_query_param(const char *query, const char *key, char *out, size_t out_size) {
    if (!query || !key || !out || out_size == 0) return false;
    out[0] = '\0';
    size_t klen = strlen(key);
    const char *p = query;
    while (*p) {
        const char *amp = strchr(p, '&');
        const char *end = amp ? amp : p + strlen(p);
        const char *eq = memchr(p, '=', (size_t)(end - p));
        if (eq && (size_t)(eq - p) == klen && memcmp(p, key, klen) == 0) {
            size_t oi = 0;
            for (const char *v = eq + 1; v < end && oi + 1 < out_size; ++v) {
                if (*v == '%' && v + 2 < end) {
                    int h1 = sl_hexval(v[1]);
                    int h2 = sl_hexval(v[2]);
                    if (h1 >= 0 && h2 >= 0) {
                        out[oi++] = (char)((h1 << 4) | h2);
                        v += 2;
                        continue;
                    }
                } else if (*v == '+') {
                    out[oi++] = ' ';
                    continue;
                }
                out[oi++] = *v;
            }
            out[oi] = '\0';
            return true;
        }
        if (!amp) break;
        p = amp + 1;
    }
    return false;
}

bool sideload_valid_bundle_id(const char *bid) {
    if (!bid || bid[0] == '\0') return false;
    size_t len = strlen(bid);
    if (len == 0 || len > 255) return false;
    if (strstr(bid, "..") != NULL) return false;
    for (size_t i = 0; i < len; ++i) {
        unsigned char c = (unsigned char)bid[i];
        if (!(isalnum(c) || c == '.' || c == '-' || c == '_')) return false;
    }
    return true;
}

typedef struct {
    FILE *fp;
    uint8_t magic[4];
    size_t magic_len;
    uint64_t written;
    bool magic_ok;
} SlWriteState;

static int sl_write_checked(SlWriteState *ws, const uint8_t *data, size_t len, char *err_buf, size_t err_size) {
    if (len == 0) return 0;
    size_t off = 0;
    while (ws->magic_len < 4 && off < len) {
        ws->magic[ws->magic_len++] = data[off++];
    }
    if (ws->magic_len == 4 && !ws->magic_ok) {
        if (ws->magic[0] != 0x50 || ws->magic[1] != 0x4b || ws->magic[2] != 0x03 || ws->magic[3] != 0x04) {
            snprintf(err_buf, err_size, "invalid IPA archive (missing PK zip header)");
            return -1;
        }
        ws->magic_ok = true;
    }
    if (fwrite(data, 1, len, ws->fp) != len) {
        snprintf(err_buf, err_size, "disk write failed: %s", strerror(errno));
        return -1;
    }
    ws->written += (uint64_t)len;
    return 0;
}

typedef struct {
    const uint8_t *initial;
    size_t initial_len;
    size_t initial_off;
    SideloadReadFn read_fn;
    void *ctx;
    uint64_t limit;
    uint64_t consumed;
} SlBodyReader;

static ssize_t sl_body_read(SlBodyReader *br, uint8_t *dst, size_t cap) {
    if (br->consumed >= br->limit) return 0;
    uint64_t rem = br->limit - br->consumed;
    if ((uint64_t)cap > rem) cap = (size_t)rem;
    if (br->initial_off < br->initial_len) {
        size_t avail = br->initial_len - br->initial_off;
        size_t take = avail < cap ? avail : cap;
        memcpy(dst, br->initial + br->initial_off, take);
        br->initial_off += take;
        br->consumed += (uint64_t)take;
        return (ssize_t)take;
    }
    if (!br->read_fn) return 0;
    ssize_t n = br->read_fn(br->ctx, dst, cap);
    if (n > 0) br->consumed += (uint64_t)n;
    return n;
}

static void sl_drain_remaining(SlBodyReader *br) {
    uint8_t discard[8192];
    while (br->consumed < br->limit) {
        ssize_t n = sl_body_read(br, discard, sizeof(discard));
        if (n <= 0) break;
    }
}

int sideload_stream_ipa_to_file(const SideloadHttpHeader *hdr,
                                const uint8_t *initial,
                                size_t initial_len,
                                SideloadReadFn read_fn,
                                void *ctx,
                                const char *dest_path,
                                uint64_t *written_bytes,
                                char *err_buf,
                                size_t err_size) {
    if (written_bytes) *written_bytes = 0;
    if (!hdr || !dest_path || !err_buf || err_size == 0) return -1;
    err_buf[0] = '\0';

    if (!hdr->has_content_length || hdr->content_length == 0 || hdr->content_length > SIDELOAD_MAX_IPA_BYTES) {
        snprintf(err_buf, err_size, "missing or invalid Content-Length");
        return -1;
    }

    FILE *fp = fopen(dest_path, "wb");
    if (!fp) {
        snprintf(err_buf, err_size, "cannot open temp file: %s", strerror(errno));
        return -1;
    }

    SlWriteState ws = {.fp = fp};
    SlBodyReader br = {
        .initial = initial,
        .initial_len = initial_len,
        .initial_off = 0,
        .read_fn = read_fn,
        .ctx = ctx,
        .limit = hdr->content_length,
        .consumed = 0,
    };

    int rc = -1;

    if (hdr->boundary[0] == '\0') {
        uint8_t chunk[32768];
        while (br.consumed < br.limit) {
            ssize_t n = sl_body_read(&br, chunk, sizeof(chunk));
            if (n < 0) {
                snprintf(err_buf, err_size, "socket read failed while receiving IPA");
                goto fail;
            }
            if (n == 0) {
                snprintf(err_buf, err_size, "unexpected EOF while receiving IPA");
                goto fail;
            }
            if (sl_write_checked(&ws, chunk, (size_t)n, err_buf, err_size) != 0) goto fail;
        }
        if (!ws.magic_ok || ws.written < 4) {
            snprintf(err_buf, err_size, "invalid or empty IPA archive");
            goto fail;
        }
        rc = 0;
    } else {
        size_t blen = strlen(hdr->boundary);
        char open_b[200];
        char delim[204];
        snprintf(open_b, sizeof(open_b), "--%s", hdr->boundary);
        snprintf(delim, sizeof(delim), "\r\n--%s", hdr->boundary);
        size_t open_len = strlen(open_b);
        size_t delim_len = strlen(delim);

        size_t buf_cap = 65536;
        uint8_t *buf = malloc(buf_cap);
        if (!buf) {
            snprintf(err_buf, err_size, "out of memory");
            goto fail;
        }
        size_t buf_len = 0;
        bool in_ipa = false;
        bool found_ipa = false;

        for (;;) {
            if (!in_ipa) {
                const uint8_t *bpos = sl_find_bytes(buf, buf_len, (const uint8_t *)open_b, open_len);
                if (!bpos) {
                    if (buf_len > open_len) {
                        size_t keep = open_len;
                        memmove(buf, buf + (buf_len - keep), keep);
                        buf_len = keep;
                    }
                    ssize_t n = sl_body_read(&br, buf + buf_len, buf_cap - buf_len);
                    if (n <= 0) {
                        snprintf(err_buf, err_size, "multipart IPA part not found");
                        free(buf);
                        goto fail;
                    }
                    buf_len += (size_t)n;
                    continue;
                }
                size_t after_b = (size_t)(bpos - buf) + open_len;
                while (buf_len < after_b + 2) {
                    ssize_t n = sl_body_read(&br, buf + buf_len, buf_cap - buf_len);
                    if (n <= 0) break;
                    buf_len += (size_t)n;
                }
                if (after_b + 2 <= buf_len && buf[after_b] == '-' && buf[after_b + 1] == '-') {
                    snprintf(err_buf, err_size, "no IPA file part found in multipart upload");
                    free(buf);
                    goto fail;
                }
                if (after_b + 2 <= buf_len && buf[after_b] == '\r' && buf[after_b + 1] == '\n') {
                    after_b += 2;
                } else if (after_b + 1 <= buf_len && buf[after_b] == '\n') {
                    after_b += 1;
                } else {
                    // False boundary prefix inside body/preamble: skip past open_b and continue searching.
                    memmove(buf, buf + after_b, buf_len - after_b);
                    buf_len -= after_b;
                    continue;
                }
                memmove(buf, buf + after_b, buf_len - after_b);
                buf_len -= after_b;

                const uint8_t *hdr_sep = NULL;
                while (!(hdr_sep = sl_find_bytes(buf, buf_len, (const uint8_t *)"\r\n\r\n", 4))) {
                    if (buf_len >= SIDELOAD_MAX_HEADER_BYTES) {
                        snprintf(err_buf, err_size, "multipart part header too large");
                        free(buf);
                        goto fail;
                    }
                    ssize_t n = sl_body_read(&br, buf + buf_len, buf_cap - buf_len);
                    if (n <= 0) {
                        snprintf(err_buf, err_size, "truncated multipart part header");
                        free(buf);
                        goto fail;
                    }
                    buf_len += (size_t)n;
                }
                size_t phdr_len = (size_t)(hdr_sep - buf);
                bool is_file_part = sl_find_ci((const char *)buf, phdr_len, "filename=") != NULL ||
                                    sl_find_ci((const char *)buf, phdr_len, "name=\"ipa\"") != NULL ||
                                    sl_find_ci((const char *)buf, phdr_len, "name=\"file\"") != NULL;
                size_t body_start = phdr_len + 4;
                memmove(buf, buf + body_start, buf_len - body_start);
                buf_len -= body_start;

                if (is_file_part) {
                    in_ipa = true;
                    found_ipa = true;
                } else {
                    // Skip non-file form field up to next delim.
                    const uint8_t *next_d = NULL;
                    while (!(next_d = sl_find_bytes(buf, buf_len, (const uint8_t *)delim, delim_len))) {
                        if (buf_len > delim_len) {
                            memmove(buf, buf + (buf_len - delim_len), delim_len);
                            buf_len = delim_len;
                        }
                        ssize_t n = sl_body_read(&br, buf + buf_len, buf_cap - buf_len);
                        if (n <= 0) {
                            snprintf(err_buf, err_size, "unexpected EOF while skipping form field");
                            free(buf);
                            goto fail;
                        }
                        buf_len += (size_t)n;
                    }
                    size_t skip = (size_t)(next_d - buf) + 2; // Keep leading "--boundary"
                    memmove(buf, buf + skip, buf_len - skip);
                    buf_len -= skip;
                }
            } else {
                const uint8_t *end_d = sl_find_bytes(buf, buf_len, (const uint8_t *)delim, delim_len);
                if (end_d) {
                    size_t tail_len = (size_t)(end_d - buf);
                    if (sl_write_checked(&ws, buf, tail_len, err_buf, err_size) != 0) {
                        free(buf);
                        goto fail;
                    }
                    break;
                }
                if (buf_len > delim_len) {
                    size_t emit = buf_len - delim_len;
                    if (sl_write_checked(&ws, buf, emit, err_buf, err_size) != 0) {
                        free(buf);
                        goto fail;
                    }
                    memmove(buf, buf + emit, delim_len);
                    buf_len = delim_len;
                }
                ssize_t n = sl_body_read(&br, buf + buf_len, buf_cap - buf_len);
                if (n < 0) {
                    snprintf(err_buf, err_size, "socket read failed during multipart upload");
                    free(buf);
                    goto fail;
                }
                if (n == 0) {
                    snprintf(err_buf, err_size, "unexpected EOF before multipart closing boundary");
                    free(buf);
                    goto fail;
                }
                buf_len += (size_t)n;
            }
        }
        (void)blen;
        free(buf);
        if (!found_ipa || !ws.magic_ok || ws.written < 4) {
            if (err_buf[0] == '\0') snprintf(err_buf, err_size, "invalid or empty multipart IPA");
            goto fail;
        }
        sl_drain_remaining(&br);
        rc = 0;
    }

    if (fflush(fp) != 0 || fclose(fp) != 0) {
        fp = NULL;
        snprintf(err_buf, err_size, "failed to flush IPA file");
        unlink(dest_path);
        return -1;
    }
    if (written_bytes) *written_bytes = ws.written;
    return rc;

fail:
    if (fp) fclose(fp);
    unlink(dest_path);
    return -1;
}

size_t sideload_json_escape(const char *src, char *dst, size_t dst_size) {
    if (!dst || dst_size == 0) return 0;
    if (!src) {
        dst[0] = '\0';
        return 0;
    }
    size_t di = 0;
    for (size_t si = 0; src[si] != '\0'; ++si) {
        unsigned char c = (unsigned char)src[si];
        const char *rep = NULL;
        char ubuf[8];
        if (c == '"') rep = "\\\"";
        else if (c == '\\') rep = "\\\\";
        else if (c == '\b') rep = "\\b";
        else if (c == '\f') rep = "\\f";
        else if (c == '\n') rep = "\\n";
        else if (c == '\r') rep = "\\r";
        else if (c == '\t') rep = "\\t";
        else if (c < 0x20) {
            snprintf(ubuf, sizeof(ubuf), "\\u%04x", (unsigned int)c);
            rep = ubuf;
        }
        if (rep) {
            size_t rlen = strlen(rep);
            if (di + rlen >= dst_size) break;
            memcpy(dst + di, rep, rlen);
            di += rlen;
        } else {
            if (di + 1 >= dst_size) break;
            dst[di++] = (char)c;
        }
    }
    dst[di] = '\0';
    return di;
}

const char *sideload_index_html(void) {
    return
        "<!DOCTYPE html>\n"
        "<html lang=\"zh-CN\">\n"
        "<head>\n"
        "<meta charset=\"utf-8\">\n"
        "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1,maximum-scale=1\">\n"
        "<title>UniXNU 应用侧载 &amp; 系统应用修复</title>\n"
        "<style>\n"
        ":root{--bg:#0f1419;--card:#19212a;--line:#283442;--text:#eef3f8;--muted:#8fa3b8;--accent:#2f81f7;--ok:#2ea043;--warn:#d29922;--err:#f85149;}\n"
        "*{box-sizing:border-box;font-family:-apple-system,BlinkMacSystemFont,'SF Pro Text',sans-serif;}\n"
        "body{margin:0;padding:16px;background:var(--bg);color:var(--text);line-height:1.45;}\n"
        ".wrap{max-width:760px;margin:0 auto;display:flex;flex-direction:column;gap:14px;}\n"
        ".card{background:var(--card);border:1px solid var(--line);border-radius:14px;padding:16px;}\n"
        "h1{margin:0 0 6px;font-size:20px;}h2{margin:0 0 10px;font-size:16px;}\n"
        ".muted{color:var(--muted);font-size:13px;}\n"
        ".row{display:flex;gap:8px;flex-wrap:wrap;align-items:center;}\n"
        "input[type=file],input[type=text]{width:100%;padding:10px;border-radius:10px;border:1px solid var(--line);background:#10161d;color:var(--text);margin:6px 0 10px;}\n"
        "button{border:0;border-radius:10px;padding:10px 14px;font-weight:600;color:#fff;background:var(--accent);cursor:pointer;font-size:14px;}\n"
        "button.secondary{background:#293645;}button.warn{background:#9e6a03;}button.danger{background:#b62324;padding:6px 10px;font-size:12px;}\n"
        "button:disabled{opacity:.5;cursor:not-allowed;}\n"
        "progress{width:100%;height:10px;border-radius:6px;overflow:hidden;margin:8px 0;}\n"
        "pre{background:#0b1015;border:1px solid var(--line);border-radius:10px;padding:10px;font-size:12px;white-space:pre-wrap;word-break:break-word;max-height:220px;overflow:auto;margin:8px 0 0;}\n"
        ".list{display:flex;flex-direction:column;gap:8px;margin-top:10px;}\n"
        ".item{display:flex;justify-content:space-between;align-items:center;gap:10px;padding:10px;border:1px solid var(--line);border-radius:10px;background:#121922;}\n"
        ".badge{font-size:11px;padding:2px 8px;border-radius:999px;background:#253240;color:var(--text);white-space:nowrap;}\n"
        ".badge.ok{background:rgba(46,160,67,.22);color:#7ee787;}.badge.warn{background:rgba(210,153,34,.22);color:#f2cc60;}.badge.err{background:rgba(248,81,73,.22);color:#ffa198;}\n"
        "</style>\n"
        "</head>\n"
        "<body>\n"
        "<div class=\"wrap\">\n"
        "  <div class=\"card\">\n"
        "    <h1>UniXNU 应用侧载中心</h1>\n"
        "    <div class=\"muted\" id=\"statusLine\">正在连接本机侧载服务...</div>\n"
        "    <div class=\"muted\" id=\"cameraLine\" style=\"margin-top:4px\">摄像头探测: 读取中...</div>\n"
        "  </div>\n"
        "  <div class=\"card\">\n"
        "    <div class=\"row\" style=\"justify-content:space-between\">\n"
        "      <h2>相机取景</h2>\n"
        "      <span class=\"badge\" id=\"camBadge\">待机</span>\n"
        "    </div>\n"
        "    <div class=\"muted\" id=\"camLiveLine\" style=\"margin:6px 0\">正在读取 AstonCamera 状态...</div>\n"
        "    <div class=\"row\">\n"
        "      <button onclick=\"camStart('tpg')\">启动 TPG 测试图</button>\n"
        "      <button onclick=\"camStart('imx890')\">1× 主摄 IMX890</button>\n"
        "      <button onclick=\"camStart('imx355')\">0.6× 超广角 IMX355</button>\n"
        "      <button onclick=\"camStart('s5k3p9')\">前摄 S5K3P9</button>\n"
        "      <button class=\"secondary\" onclick=\"camStop()\">停止相机</button>\n"
        "      <button class=\"secondary\" onclick=\"camSnapshot()\">拍照保存</button>\n"
        "    </div>\n"
        "    <div class=\"row\" style=\"margin-top:8px\">\n"
        "      <label class=\"muted\">Bayer: <select id=\"camBayer\" style=\"background:#10161d;color:var(--text);border:1px solid var(--line);border-radius:6px;padding:4px\">\n"
        "        <option value=\"0\">RGGB</option><option value=\"1\">GRBG</option><option value=\"2\">GBRG</option><option value=\"3\">BGGR</option>\n"
        "      </select></label>\n"
        "      <label class=\"muted\">曝光: <input type=\"range\" id=\"camExp\" min=\"100\" max=\"3000\" value=\"1200\" oninput=\"camScheduleAe()\"></label>\n"
        "      <label class=\"muted\">增益: <input type=\"range\" id=\"camGain\" min=\"0\" max=\"900\" value=\"256\" oninput=\"camScheduleAe()\"></label>\n"
        "    </div>\n"
        "    <div class=\"row\" style=\"margin-top:8px\">\n"
        "      <input type=\"file\" id=\"camTableFile\" accept=\".json,application/json\" style=\"flex:1;margin:0\">\n"
        "      <button class=\"secondary\" onclick=\"camUploadTable()\">上传传感器表 JSON</button>\n"
        "    </div>\n"
        "    <img id=\"camPreview\" alt=\"Camera Preview\" style=\"display:none;width:100%;max-height:420px;object-fit:contain;margin-top:10px;border-radius:10px;border:1px solid var(--line);background:#000\">\n"
        "    <pre id=\"camLog\" style=\"display:none\"></pre>\n"
        "  </div>\n"
        "  <div class=\"card\">\n"
        "    <h2>1. 安装 IPA 应用（免签 / AppSync）</h2>\n"
        "    <div class=\"muted\">可直接在本机 Safari 选取“文件”里的 .ipa，或同一 Wi-Fi 下由电脑上传。</div>\n"
        "    <input type=\"file\" id=\"ipaFile\" accept=\".ipa,application/octet-stream\">\n"
        "    <input type=\"text\" id=\"bundleId\" placeholder=\"可选：自定义 Bundle ID 覆盖（一般留空）\">\n"
        "    <div class=\"row\">\n"
        "      <button id=\"installBtn\" onclick=\"uploadIpa()\">上传并安装 IPA</button>\n"
        "    </div>\n"
        "    <progress id=\"prog\" value=\"0\" max=\"100\" style=\"display:none\"></progress>\n"
        "    <pre id=\"installLog\">等待选择 .ipa 文件...</pre>\n"
        "  </div>\n"
        "  <div class=\"card\">\n"
        "    <div class=\"row\" style=\"justify-content:space-between\">\n"
        "      <h2>2. 系统内置应用（天气 / 图书 / 语音备忘录 / 查找 等）</h2>\n"
        "      <div class=\"row\">\n"
        "        <button class=\"secondary\" onclick=\"loadAll()\">刷新</button>\n"
        "        <button class=\"warn\" id=\"repairBtn\" onclick=\"repairSystemApps()\">一键修复占位系统应用</button>\n"
        "      </div>\n"
        "    </div>\n"
        "    <div class=\"muted\" id=\"sysSummary\">加载中...</div>\n"
        "    <pre id=\"repairLog\" style=\"display:none\"></pre>\n"
        "    <div class=\"list\" id=\"sysList\"></div>\n"
        "  </div>\n"
        "  <div class=\"card\">\n"
        "    <div class=\"row\" style=\"justify-content:space-between\">\n"
        "      <h2>3. 已安装用户应用</h2>\n"
        "      <button class=\"secondary\" onclick=\"loadAll()\">刷新列表</button>\n"
        "    </div>\n"
        "    <div class=\"list\" id=\"appList\"></div>\n"
        "  </div>\n"
        "</div>\n"
        "<script>\n"
        "function esc(s){return String(s||'').replace(/[&<>\"']/g,c=>({'&':'&amp;','<':'&lt;','>':'&gt;','\"':'&quot;',\"'\":'&#39;'}[c]));}\n"
        "async function apiJson(url,opt){const r=await fetch(url,opt);return await r.json();}\n"
        "let camStreaming=false,camAeTimer=null,camTimer=null,camBusy=false;\n"
        "function camLogMsg(msg){const el=document.getElementById('camLog');el.style.display='block';el.textContent=msg;}\n"
        "async function camRefreshStatus(){\n"
        "  try{\n"
        "    const cs=await apiJson('/api/camera/status');\n"
        "    const hex=n=>n==null?'-':'0x'+(n>>>0).toString(16);\n"
        "    const s=cs.status||{};\n"
        "    document.getElementById('camBadge').textContent=s.stream_active?(cs.sensor||'TPG').toUpperCase():'待机';\n"
        "    document.getElementById('camLiveLine').textContent='服务='+(cs.service_open?'已连接':'未打开')+' | 表='+(cs.table_present?'已上传':'缺失')+' | 帧数='+(s.frames_captured||0)+' | err='+(s.last_err||0)+' | csid_irq='+hex(s.csid_irq_last)+' | tpg='+((s.tpg_frames||0))+'/'+hex(s.tpg_hash);\n"
        "    if(!s.stream_active&&!camBusy){camStreaming=false;clearTimeout(camTimer);}\n"
        "  }catch(e){document.getElementById('camLiveLine').textContent='相机状态失败: '+e;}\n"
        "}\n"
        "function camPumpFrame(){\n"
        "  if(!camStreaming)return;\n"
        "  const img=document.getElementById('camPreview');\n"
        "  const bayer=document.getElementById('camBayer').value;\n"
        "  img.style.display='block';\n"
        "  img.onload=()=>{if(camStreaming){camRefreshStatus();camTimer=setTimeout(camPumpFrame,60);}};\n"
        "  img.onerror=()=>{if(camStreaming)camTimer=setTimeout(camPumpFrame,400);};\n"
        "  img.src='/api/camera/frame.jpg?bayer='+bayer+'&ts='+Date.now();\n"
        "}\n"
        "async function camStart(mode){\n"
        "  if(camBusy)return;camBusy=true;\n"
        "  if(camStreaming)await camStop();\n"
        "  camLogMsg('正在启动 '+mode+' ...');\n"
        "  const bayer=document.getElementById('camBayer').value;\n"
        "  try{\n"
        "    const j=await apiJson('/api/camera/start?mode='+encodeURIComponent(mode)+'&bayer='+bayer,{method:'POST'});\n"
        "    camLogMsg(JSON.stringify(j,null,2));\n"
        "    if(j.ok){camStreaming=true;if(document.hidden)await camStop();else camPumpFrame();}\n"
        "  }catch(e){camLogMsg('启动失败: '+e);}finally{camBusy=false;}\n"
        "}\n"
        "document.addEventListener('visibilitychange',()=>{if(document.hidden&&camStreaming)camStop();});\n"
        "async function camStop(){\n"
        "  camStreaming=false;clearTimeout(camTimer);clearTimeout(camAeTimer);\n"
        "  const img=document.getElementById('camPreview');img.onload=img.onerror=null;img.removeAttribute('src');img.style.display='none';\n"
        "  try{const j=await apiJson('/api/camera/stop',{method:'POST'});camLogMsg(JSON.stringify(j,null,2));camRefreshStatus();}catch(e){camLogMsg('停止失败: '+e);}\n"
        "}\n"
        "function camSnapshot(){\n"
        "  const bayer=document.getElementById('camBayer').value;\n"
        "  const a=document.createElement('a');a.href='/api/camera/frame.jpg?bayer='+bayer+'&download=1&ts='+Date.now();a.download='aston-photo.jpg';a.click();\n"
        "}\n"
        "function camScheduleAe(){\n"
        "  clearTimeout(camAeTimer);\n"
        "  camAeTimer=setTimeout(async()=>{const exp=document.getElementById('camExp').value,gain=document.getElementById('camGain').value;try{await apiJson('/api/camera/exposure?coarse='+exp+'&gain='+gain,{method:'POST'});}catch(e){}},120);\n"
        "}\n"
        "async function camUploadTable(){\n"
        "  const f=document.getElementById('camTableFile').files[0];\n"
        "  if(!f){camLogMsg('请先选择 imx890-preview.json');return;}\n"
        "  camLogMsg('正在上传传感器表 '+f.name+'...');\n"
        "  try{const text=await f.text();const j=await apiJson('/api/camera/table',{method:'POST',headers:{'Content-Type':'application/json'},body:text});camLogMsg(JSON.stringify(j,null,2));camRefreshStatus();}catch(e){camLogMsg('上传失败: '+e);}\n"
        "}\n"
        "async function loadAll(){\n"
        "  try{\n"
        "    const st=await apiJson('/api/status');\n"
        "    const hex=n=>n==null?'-':'0x'+(n>>>0).toString(16);\n"
        "    const cp=st.camera_probe||{};\n"
        "    document.getElementById('statusLine').textContent='端口 '+st.port+' | IP: '+(st.ips||[]).join(', ')+' | appinst: '+(st.appinst_ok?'就绪':'缺失')+' | 卡住占位: '+st.stuck_placeholders+' | 用户应用: '+st.user_apps+' | jetsam_rc: '+st.jetsam_rc+' | 桌面App: '+(st.self_app_installed?'已装':(st.self_app_log||'未装'));\n"
        "    document.getElementById('cameraLine').textContent=cp.present?('摄像头探测: stage='+cp.ProbeStage+' id='+hex(cp.ChipID)+' ncci='+hex(cp.NativeCciId)+' pll0='+(cp.Pll0Ok||0)+' smmu='+(cp.SmmuOk||0)+' phy='+hex(cp.Csiphy2Ver)+' tpg='+(cp.TpgFrames||0)+'/'+hex(cp.TpgHash)+' svc='+(cp.ServiceState||0)+' clean='+(cp.CleanupComplete?1:0)+' titan='+hex(cp.TitanGDSCR)+'/'+hex(cp.TitanCfgGDSCR)+' ta='+hex(cp.TitanGdscAfter)+' rpmh='+hex(cp.RpmhVotes)+' cci='+hex(cp.CciHwVersion)+' mclk='+hex(cp.Mclk2Branch)):'摄像头探测: 未触发'+(cp.error?' ('+cp.error+')':'');\n"
        "  }catch(e){document.getElementById('statusLine').textContent='状态读取失败: '+e;}\n"
        "  camRefreshStatus();\n"
        "  try{\n"
        "    const sys=await apiJson('/api/system-apps');\n"
        "    const apps=sys.apps||[];\n"
        "    const ph=apps.filter(a=>a.status==='placeholder');\n"
        "    const miss=apps.filter(a=>a.status==='missing');\n"
        "    document.getElementById('sysSummary').textContent='共检测 /Applications 内置应用 '+apps.length+' 个；正常 '+ (apps.length-ph.length-miss.length) +' 个；占位异常 '+ph.length+' 个；未注册 '+miss.length+' 个。';\n"
        "    const ordered=[...ph,...miss,...apps.filter(a=>a.status==='installed')].slice(0,80);\n"
        "    document.getElementById('sysList').innerHTML=ordered.map(a=>{\n"
        "      const cls=a.status==='installed'?'ok':(a.status==='placeholder'?'warn':'err');\n"
        "      const lbl=a.status==='installed'?'已安装':(a.status==='placeholder'?'占位卡死':'未注册');\n"
        "      return '<div class=\"item\"><div><div><strong>'+esc(a.name||a.bundle_id)+'</strong></div><div class=\"muted\">'+esc(a.bundle_id)+'</div></div><span class=\"badge '+cls+'\">'+lbl+'</span></div>';\n"
        "    }).join('')||'<div class=\"muted\">无数据</div>';\n"
        "  }catch(e){document.getElementById('sysSummary').textContent='系统应用读取失败: '+e;}\n"
        "  try{\n"
        "    const res=await apiJson('/api/apps');\n"
        "    const list=res.apps||[];\n"
        "    document.getElementById('appList').innerHTML=list.map(a=>\n"
        "      '<div class=\"item\"><div><div><strong>'+esc(a.name||a.bundle_id)+'</strong> <span class=\"muted\">v'+esc(a.version||'?')+'</span></div><div class=\"muted\">'+esc(a.bundle_id)+'</div></div><button class=\"danger\" onclick=\"uninstallApp(\\''+esc(a.bundle_id)+'\\')\">卸载</button></div>'\n"
        "    ).join('')||'<div class=\"muted\">暂无第三方用户应用</div>';\n"
        "  }catch(e){}\n"
        "}\n"
        "function uploadIpa(){\n"
        "  const f=document.getElementById('ipaFile').files[0];\n"
        "  const log=document.getElementById('installLog');\n"
        "  if(!f){log.textContent='请先选择一个 .ipa 文件';return;}\n"
        "  const bid=document.getElementById('bundleId').value.trim();\n"
        "  const url='/api/install'+(bid?'?bundle_id='+encodeURIComponent(bid):'');\n"
        "  const prog=document.getElementById('prog');\n"
        "  const btn=document.getElementById('installBtn');\n"
        "  btn.disabled=true;prog.style.display='block';prog.value=0;\n"
        "  log.textContent='正在上传 '+f.name+' ('+Math.round(f.size/1048576)+' MB)...';\n"
        "  const xhr=new XMLHttpRequest();\n"
        "  xhr.open('POST',url,true);\n"
        "  xhr.upload.onprogress=e=>{if(e.lengthComputable){const p=Math.round(e.loaded*100/e.total);prog.value=p;log.textContent='上传进度: '+p+'% (安装签名前校验中请勿关闭页面)';}};\n"
        "  xhr.onload=()=>{btn.disabled=false;try{const j=JSON.parse(xhr.responseText);log.textContent=(j.ok?'安装成功！\\n':'安装失败 (code='+j.exit_code+')\\n')+(j.output||j.error||'');}catch(e){log.textContent=xhr.responseText;}loadAll();};\n"
        "  xhr.onerror=()=>{btn.disabled=false;log.textContent='网络上传错误';};\n"
        "  const fd=new FormData();fd.append('ipa',f,f.name);xhr.send(fd);\n"
        "}\n"
        "async function repairSystemApps(){\n"
        "  const btn=document.getElementById('repairBtn');const log=document.getElementById('repairLog');\n"
        "  btn.disabled=true;log.style.display='block';log.textContent='正在清理系统应用卡死占位并触发重注册...';\n"
        "  try{const j=await apiJson('/api/system-apps/repair',{method:'POST'});log.textContent=JSON.stringify(j,null,2);}catch(e){log.textContent='请求失败: '+e;}\n"
        "  btn.disabled=false;setTimeout(loadAll,1500);\n"
        "}\n"
        "async function uninstallApp(bid){\n"
        "  if(!confirm('确定卸载 '+bid+' ?'))return;\n"
        "  await apiJson('/api/uninstall?bundle_id='+encodeURIComponent(bid),{method:'POST'});\n"
        "  loadAll();\n"
        "}\n"
        "loadAll();\n"
        "</script>\n"
        "</body>\n"
        "</html>\n";
}
