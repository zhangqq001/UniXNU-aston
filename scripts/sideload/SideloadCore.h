// SPDX-License-Identifier: MIT
#ifndef UNIXNU_SIDELOAD_CORE_H
#define UNIXNU_SIDELOAD_CORE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SIDELOAD_MAX_HEADER_BYTES 16384U
#define SIDELOAD_MAX_IPA_BYTES (2ULL * 1024ULL * 1024ULL * 1024ULL)

typedef struct {
    char method[16];
    char path[512];
    char query[512];
    char content_type[256];
    char boundary[192];
    uint64_t content_length;
    bool has_content_length;
    bool expect_continue;
} SideloadHttpHeader;

typedef ssize_t (*SideloadReadFn)(void *ctx, void *buf, size_t cap);

// Parses HTTP/1.x request headers up to \r\n\r\n.
// Returns 1 on complete parse, 0 if more bytes are needed, -1 on invalid/oversized headers.
int sideload_parse_http_header(const char *buf, size_t len, SideloadHttpHeader *out, size_t *body_offset);

// Extracts and URL-decodes a query parameter value from `query`. Returns true if found.
bool sideload_extract_query_param(const char *query, const char *key, char *out, size_t out_size);

// Returns true iff `bid` is a safe bundle identifier ([A-Za-z0-9._-]+, no "..", len 1..255).
bool sideload_valid_bundle_id(const char *bid);

// Streams an IPA from raw body or multipart/form-data to `dest_path`.
// Validates ZIP magic (PK\x03\x04) and returns 0 on success, -1 on error (with message in err_buf).
int sideload_stream_ipa_to_file(const SideloadHttpHeader *hdr,
                                const uint8_t *initial,
                                size_t initial_len,
                                SideloadReadFn read_fn,
                                void *ctx,
                                const char *dest_path,
                                uint64_t *written_bytes,
                                char *err_buf,
                                size_t err_size);

// Escapes `src` as a JSON string body (without surrounding quotes). Returns bytes written (excluding NUL).
size_t sideload_json_escape(const char *src, char *dst, size_t dst_size);

// Returns the built-in self-contained Web UI HTML page (UTF-8, static string).
const char *sideload_index_html(void);

#ifdef __cplusplus
}
#endif

#endif
