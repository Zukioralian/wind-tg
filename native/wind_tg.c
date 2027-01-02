#define _GNU_SOURCE
#include "wind_tg.h"
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <poll.h>
#include <curl/curl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>


static char g_token[256] = {0};
static char g_parse_mode[32] = {0};
static long long g_offset = 0;
static int       g_retries = 2;
static char      g_state_path[1024] = {0};

static char g_chat_id[64] = {0};
static char g_user_id[64] = {0};
static char g_msg_id[64] = {0};
static char g_text[4096] = {0};
static char g_user[128] = {0};
static char g_first_name[128] = {0};
static char g_chat_type[32] = {0};
static char g_last_err[512] = {0};
static int  g_is_cb = 0;
static char g_cb_id[128] = {0};
static char g_cb_data[256] = {0};
static char g_cb_action[256] = {0};
static char g_cb_payload[512] = {0};
static char g_file_id[256] = {0};
static int  g_is_inline = 0;
static char g_inline_id[128] = {0};
static char g_inline_q[512] = {0};
static int  g_is_pre = 0;
static char g_update_type[64] = {0};
static char *g_update_raw = NULL;
static long long g_update_id = 0;
static long long g_last_delivered = 0;
static int g_auto_ack = 0;
static int g_poll_limit = 100;
static char g_allowed_json[1024] = {0};
static char **g_queue = NULL;
static size_t g_queue_head = 0, g_queue_len = 0, g_queue_cap = 0;
static char g_pre_id[128] = {0};

/* Keyboard builders. A button or row is appended whole or not at all:
   when it does not fit, the overflow flag is set and sending fails
   instead of emitting truncated JSON. */
#define WTG_KB_CAP 4096
typedef struct {
    char   json[WTG_KB_CAP];
    size_t len;
    int    has_btn;
    int    has_row;
    int    overflow;
} KbBuilder;
static KbBuilder g_kb;
static KbBuilder g_rkb;

static int kb_append(KbBuilder *b, const char *frag) {
    size_t n = strlen(frag);
    if (b->overflow || b->len + n + 1 > sizeof b->json) {
        b->overflow = 1;
        return 0;
    }
    memcpy(b->json + b->len, frag, n + 1);
    b->len += n;
    return 1;
}

static int kb_append_btn(KbBuilder *b, const char *btn) {
    /* Reserve room for the closing "]]" the send path adds, so a builder
       that accepted every button always fits the request body. */
    size_t need = (b->has_row ? 0 : 1) + (b->has_btn ? 1 : 0) + strlen(btn) + 2;
    if (b->overflow || b->len + need + 1 > sizeof b->json) {
        b->overflow = 1;
        return 0;
    }
    if (!b->has_row) { kb_append(b, "["); b->has_row = 1; }
    if (b->has_btn) kb_append(b, ",");
    kb_append(b, btn);
    b->has_btn = 1;
    return 1;
}

static int json_str(const char *json, const char *key, char *out, size_t out_sz);
static long long json_int(const char *json, const char *key);
static int json_ok(const char *json);
static int json_result_str(const char *json, const char *key, char *out, size_t out_sz);
static long long json_result_int(const char *json, const char *key);
static long long json_retry_after(const char *json);

void wtg_save_offset(void);
static void queue_clear(void);

/* ---- libcurl transport ---------------------------------------------------
   One easy handle lives for the whole process. curl_easy_reset() keeps
   the connection cache, so requests to api.telegram.org reuse the TLS
   connection (keep-alive) instead of paying a handshake per call.
   Nothing goes through a shell or a child process: the token in the URL
   and the message text stay inside this process. */

typedef struct {
    const char *name;   /* form field name */
    const char *value;  /* text value, or file path when is_file */
    int         is_file;
} FormPart;

typedef struct {
    const char *url;
    const char *body;         /* JSON body, or NULL for GET */
    const FormPart *parts;    /* multipart parts, or NULL */
    size_t      nparts;
    const char *output_path;  /* download target, or NULL */
    int         max_time;
} CurlReq;

/* WIND_TG_API_BASE replaces https://api.telegram.org, for a local Bot API
   server or tests. Returns a malloc'd URL, or NULL on a bad base. */
static char *rewrite_url(const char *url) {
    static const char prefix[] = "https://api.telegram.org";
    const char *base = getenv("WIND_TG_API_BASE");
    if (!base || !base[0] || strncmp(url, prefix, sizeof prefix - 1) != 0)
        return strdup(url);
    if (strncmp(base, "http://", 7) != 0 && strncmp(base, "https://", 8) != 0)
        return NULL;
    for (const char *p = base; *p; p++)
        if ((unsigned char)*p <= ' ' || *p == '"' || *p == '\\') return NULL;
    size_t blen = strlen(base);
    while (blen > 0 && base[blen - 1] == '/') blen--;
    const char *rest = url + sizeof prefix - 1;
    char *out = malloc(blen + strlen(rest) + 1);
    if (!out) return NULL;
    memcpy(out, base, blen);
    strcpy(out + blen, rest);
    return out;
}

static CURL *g_curl = NULL;

static CURL *curl_handle(void) {
    if (!g_curl) {
        if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK) return NULL;
        g_curl = curl_easy_init();
    }
    if (g_curl) curl_easy_reset(g_curl); /* keeps live connections */
    return g_curl;
}

typedef struct {
    char  *out;
    size_t out_sz;
    size_t len;
    int    truncated;
    FILE  *file;
} Sink;

static size_t sink_write(char *data, size_t size, size_t nmemb, void *ctx_) {
    Sink *sink = ctx_;
    size_t n = size * nmemb;
    if (sink->file) return fwrite(data, 1, n, sink->file);
    size_t room = sink->len + 1 < sink->out_sz ? sink->out_sz - 1 - sink->len : 0;
    size_t take = n < room ? n : room;
    memcpy(sink->out + sink->len, data, take);
    sink->len += take;
    if (take < n) sink->truncated = 1;
    return n; /* keep draining so the connection stays reusable */
}

/* status receives the CURLcode, or -2 when the response did not fit. */
static int exec_curl_req(const CurlReq *req, char *out, size_t out_sz, int *status) {
    *status = -1;
    if (out_sz) out[0] = '\0';
    char *url = rewrite_url(req->url);
    if (!url) return 0;
    CURL *curl = curl_handle();
    if (!curl) { free(url); return 0; }

    Sink sink = {out, out_sz, 0, 0, NULL};
    if (req->output_path) {
        sink.file = fopen(req->output_path, "wb");
        if (!sink.file) { free(url); return 0; }
    }

    struct curl_slist *headers = NULL;
    curl_mime *mime = NULL;
    curl_easy_setopt(curl, CURLOPT_URL, url);
#if LIBCURL_VERSION_NUM >= 0x075500
    curl_easy_setopt(curl, CURLOPT_PROTOCOLS_STR, "http,https");
#else
    curl_easy_setopt(curl, CURLOPT_PROTOCOLS, (long)(CURLPROTO_HTTP | CURLPROTO_HTTPS));
#endif
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, (long)(req->max_time > 0 ? req->max_time : 35));
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 15L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_TCP_KEEPALIVE, 1L);
    curl_easy_setopt(curl, CURLOPT_FORBID_REUSE, 0L);
    curl_easy_setopt(curl, CURLOPT_HTTP_VERSION, (long)CURL_HTTP_VERSION_2TLS);
    curl_easy_setopt(curl, CURLOPT_ACCEPT_ENCODING, "");
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, sink_write);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &sink);

    if (req->parts) {
        mime = curl_mime_init(curl);
        if (!mime) goto fail;
        for (size_t i = 0; i < req->nparts; i++) {
            curl_mimepart *part = curl_mime_addpart(mime);
            if (!part) goto fail;
            curl_mime_name(part, req->parts[i].name);
            if (req->parts[i].is_file)
                curl_mime_filedata(part, req->parts[i].value);
            else
                curl_mime_data(part, req->parts[i].value, CURL_ZERO_TERMINATED);
        }
        curl_easy_setopt(curl, CURLOPT_MIMEPOST, mime);
    } else if (req->body) {
        headers = curl_slist_append(headers, "Content-Type: application/json");
        curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
        curl_easy_setopt(curl, CURLOPT_POSTFIELDS, req->body);
        curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE_LARGE,
                         (curl_off_t)strlen(req->body));
    }

    {
        CURLcode rc = curl_easy_perform(curl);
        *status = (int)rc;
        if (sink.file && fclose(sink.file) != 0 && rc == CURLE_OK)
            *status = (int)CURLE_WRITE_ERROR;
        sink.file = NULL;
        if (out_sz) out[sink.len] = '\0';
        if (sink.truncated && *status == 0) *status = -2;
    }
    curl_slist_free_all(headers);
    curl_mime_free(mime);
    free(url);
    return *status == 0;
fail:
    if (sink.file) fclose(sink.file);
    curl_slist_free_all(headers);
    curl_mime_free(mime);
    free(url);
    return 0;
}

static int exec_curl(const char *url, const char *post_json, char *out,
                     size_t out_sz, int *status, int max_time) {
    CurlReq req = {0};
    req.url = url;
    req.body = post_json;
    req.max_time = max_time;
    return exec_curl_req(&req, out, out_sz, status);
}

/* Retries 429 throttling and connection failures with a backoff. A
   successful response is returned on the first attempt. */
static int run_curl_timeout(const char *url, const char *post_json,
                            char *out, size_t out_sz, int max_time) {
    for (int attempt = 0;; attempt++) {
        int status = 0;
        out[0] = '\0';
        int ok = exec_curl(url, post_json, out, out_sz, &status, max_time);
        int error_code = ok ? (int)json_int(out, "error_code") : 0;
        if (ok && json_ok(out)) {
            g_last_err[0] = '\0';
            return 1;
        }

        char desc[480];
        if (json_str(out, "description", desc, sizeof desc) && desc[0])
            snprintf(g_last_err, sizeof g_last_err, "%s", desc);
        else if (status == -2)
            snprintf(g_last_err, sizeof g_last_err, "response does not fit the buffer");
        else if (!ok)
            snprintf(g_last_err, sizeof g_last_err, "curl error %d", status);
        else if (!g_last_err[0])
            snprintf(g_last_err, sizeof g_last_err, "invalid JSON in response");

        int retry_after = (int)json_retry_after(out);
        int retryable = error_code == 429 ||
                        status == CURLE_COULDNT_RESOLVE_HOST ||
                        status == CURLE_COULDNT_CONNECT ||
                        status == CURLE_OPERATION_TIMEDOUT ||
                        status == CURLE_GOT_NOTHING ||
                        status == CURLE_RECV_ERROR;
        if (!retryable || attempt >= g_retries) return 0;

        int wait = retry_after > 0 ? retry_after : (1 << attempt);
        if (wait > 60) wait = 60;
        sleep((unsigned)wait);
    }
}

static int run_curl(const char *url, const char *post_json, char *out, size_t out_sz) {
    return run_curl_timeout(url, post_json, out, out_sz, 35);
}

static int run_curl_parts(const char *url, const FormPart *parts, size_t nparts,
                          char *out, size_t out_sz) {
    CurlReq req = {0};
    req.url = url;
    req.parts = parts;
    req.nparts = nparts;
    req.max_time = 120;
    int status = 0;
    int ok = exec_curl_req(&req, out, out_sz, &status);
    if (ok && !json_ok(out)) {
        char desc[512];
        if (json_str(out, "description", desc, sizeof desc))
            snprintf(g_last_err, sizeof g_last_err, "%s", desc);
        return 0;
    }
    if (ok) g_last_err[0] = '\0';
    else if (status == -2)
        snprintf(g_last_err, sizeof g_last_err, "response does not fit the buffer");
    else
        snprintf(g_last_err, sizeof g_last_err, "curl error %d", status);
    return ok;
}

static int run_curl_file(const char *url, const char *field, const char *chat_id,
                         const char *path, const char *caption, char *out, size_t out_sz) {
    FormPart parts[3] = {
        {"chat_id", chat_id, 0},
        {field, path, 1},
        {"caption", caption, 0},
    };
    size_t n = (caption && caption[0]) ? 3 : 2;
    return run_curl_parts(url, parts, n, out, out_sz);
}

static int json_escape(const char *src, char *dst, size_t dst_sz) {
    size_t j = 0, i = 0;
    for (; src && src[i] && j + 7 < dst_sz; i++) {
        unsigned char c = (unsigned char)src[i];
        if (c == '"' || c == '\\') { dst[j++] = '\\'; dst[j++] = (char)c; }
        else if (c == '\n') { dst[j++] = '\\'; dst[j++] = 'n'; }
        else if (c == '\r') { dst[j++] = '\\'; dst[j++] = 'r'; }
        else if (c == '\t') { dst[j++] = '\\'; dst[j++] = 't'; }
        else if (c == '\b') { dst[j++] = '\\'; dst[j++] = 'b'; }
        else if (c == '\f') { dst[j++] = '\\'; dst[j++] = 'f'; }
        else if (c < 0x20) j += (size_t)snprintf(dst + j, dst_sz - j, "\\u%04x", c);
        else dst[j++] = (char)c;
    }
    dst[j] = '\0';
    return src && src[i] != '\0';
}

/* ---- JSON parser ---------------------------------------------------------
   A small validating parser over value spans. Lookups only see the keys of
   the object they are given, so a "text" inside reply_to_message or a
   "username" inside a nested chat can never shadow the real field. */

typedef struct { const char *s; size_t len; } JVal;

static const char *j_skip_ws(const char *p, const char *end) {
    while (p < end && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) p++;
    return p;
}

static int j_hex4(const char *p, const char *end, unsigned *out) {
    if (end - p < 4) return 0;
    unsigned v = 0;
    for (int i = 0; i < 4; i++) {
        char c = p[i];
        v <<= 4;
        if (c >= '0' && c <= '9') v |= (unsigned)(c - '0');
        else if (c >= 'a' && c <= 'f') v |= (unsigned)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') v |= (unsigned)(c - 'A' + 10);
        else return 0;
    }
    *out = v;
    return 1;
}

/* p at the opening quote. On success *next is past the closing quote. */
static int j_scan_string(const char *p, const char *end, const char **next) {
    if (p >= end || *p != '"') return 0;
    p++;
    while (p < end) {
        unsigned char c = (unsigned char)*p;
        if (c == '"') { *next = p + 1; return 1; }
        if (c < 0x20) return 0;
        if (c == '\\') {
            p++;
            if (p >= end) return 0;
            if (*p == 'u') {
                unsigned v;
                if (!j_hex4(p + 1, end, &v)) return 0;
                p += 5;
                continue;
            }
            if (!strchr("\"\\/bfnrt", *p)) return 0;
        }
        p++;
    }
    return 0;
}

static int j_scan_value(const char *p, const char *end, int depth,
                        JVal *out, const char **next);

static int j_scan_compound(const char *p, const char *end, int depth,
                           char open, char close, JVal *out, const char **next) {
    const char *start = p;
    p++; /* open */
    p = j_skip_ws(p, end);
    if (p < end && *p == close) {
        out->s = start;
        out->len = (size_t)(p + 1 - start);
        *next = p + 1;
        return 1;
    }
    for (;;) {
        p = j_skip_ws(p, end);
        if (open == '{') {
            const char *after_key;
            if (!j_scan_string(p, end, &after_key)) return 0;
            p = j_skip_ws(after_key, end);
            if (p >= end || *p != ':') return 0;
            p++;
        }
        JVal member;
        const char *after;
        if (!j_scan_value(p, end, depth + 1, &member, &after)) return 0;
        p = j_skip_ws(after, end);
        if (p < end && *p == ',') { p++; continue; }
        if (p < end && *p == close) {
            out->s = start;
            out->len = (size_t)(p + 1 - start);
            *next = p + 1;
            return 1;
        }
        return 0;
    }
}

static int j_scan_value(const char *p, const char *end, int depth,
                        JVal *out, const char **next) {
    if (depth > 64) return 0;
    p = j_skip_ws(p, end);
    if (p >= end) return 0;
    const char *start = p;
    if (*p == '{') return j_scan_compound(p, end, depth, '{', '}', out, next);
    if (*p == '[') return j_scan_compound(p, end, depth, '[', ']', out, next);
    if (*p == '"') {
        const char *after;
        if (!j_scan_string(p, end, &after)) return 0;
        out->s = start;
        out->len = (size_t)(after - start);
        *next = after;
        return 1;
    }
    if (end - p >= 4 && strncmp(p, "true", 4) == 0) {
        out->s = p; out->len = 4; *next = p + 4; return 1;
    }
    if (end - p >= 5 && strncmp(p, "false", 5) == 0) {
        out->s = p; out->len = 5; *next = p + 5; return 1;
    }
    if (end - p >= 4 && strncmp(p, "null", 4) == 0) {
        out->s = p; out->len = 4; *next = p + 4; return 1;
    }
    /* number */
    const char *q = p;
    if (q < end && *q == '-') q++;
    if (q >= end || *q < '0' || *q > '9') return 0;
    if (*q == '0') q++;
    else while (q < end && *q >= '0' && *q <= '9') q++;
    if (q < end && *q == '.') {
        q++;
        if (q >= end || *q < '0' || *q > '9') return 0;
        while (q < end && *q >= '0' && *q <= '9') q++;
    }
    if (q < end && (*q == 'e' || *q == 'E')) {
        q++;
        if (q < end && (*q == '+' || *q == '-')) q++;
        if (q >= end || *q < '0' || *q > '9') return 0;
        while (q < end && *q >= '0' && *q <= '9') q++;
    }
    out->s = start;
    out->len = (size_t)(q - start);
    *next = q;
    return 1;
}

static int j_parse(const char *text, JVal *out) {
    if (!text) return 0;
    const char *end = text + strlen(text);
    const char *next;
    if (!j_scan_value(text, end, 0, out, &next)) return 0;
    return j_skip_ws(next, end) == end;
}

static int j_is(JVal v, char c) { return v.len > 0 && v.s[0] == c; }

static size_t j_put_utf8(char *out, size_t out_sz, size_t i, unsigned cp) {
    char enc[4];
    int n;
    if (cp < 0x80) { enc[0] = (char)cp; n = 1; }
    else if (cp < 0x800) {
        enc[0] = (char)(0xC0 | (cp >> 6));
        enc[1] = (char)(0x80 | (cp & 0x3F));
        n = 2;
    } else if (cp < 0x10000) {
        enc[0] = (char)(0xE0 | (cp >> 12));
        enc[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        enc[2] = (char)(0x80 | (cp & 0x3F));
        n = 3;
    } else {
        enc[0] = (char)(0xF0 | (cp >> 18));
        enc[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
        enc[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
        enc[3] = (char)(0x80 | (cp & 0x3F));
        n = 4;
    }
    if (i + (size_t)n + 1 > out_sz) return i;
    memcpy(out + i, enc, (size_t)n);
    return i + (size_t)n;
}

/* Decode a JSON string value into out (truncated on a codepoint edge). */
static int j_as_str(JVal v, char *out, size_t out_sz) {
    if (!j_is(v, '"') || out_sz == 0) return 0;
    const char *p = v.s + 1;
    const char *end = v.s + v.len - 1;
    size_t i = 0;
    while (p < end) {
        unsigned char c = (unsigned char)*p;
        if (c != '\\') {
            if (i + 2 > out_sz) break;
            out[i++] = (char)c;
            p++;
            continue;
        }
        p++;
        if (p >= end) break;
        char e = *p++;
        unsigned cp;
        switch (e) {
            case 'n': cp = '\n'; break;
            case 'r': cp = '\r'; break;
            case 't': cp = '\t'; break;
            case 'b': cp = '\b'; break;
            case 'f': cp = '\f'; break;
            case 'u': {
                if (!j_hex4(p, end, &cp)) { cp = 0xFFFD; break; }
                p += 4;
                if (cp >= 0xD800 && cp <= 0xDBFF &&
                    end - p >= 6 && p[0] == '\\' && p[1] == 'u') {
                    unsigned lo;
                    if (j_hex4(p + 2, end, &lo) && lo >= 0xDC00 && lo <= 0xDFFF) {
                        cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                        p += 6;
                    } else cp = 0xFFFD;
                } else if (cp >= 0xD800 && cp <= 0xDFFF) cp = 0xFFFD;
                break;
            }
            default: cp = (unsigned char)e; break; /* \" \\ \/ */
        }
        size_t before = i;
        i = j_put_utf8(out, out_sz, i, cp);
        if (i == before && cp >= 0x80) break;
    }
    out[i] = '\0';
    return 1;
}

static long long j_as_int(JVal v) {
    if (!v.len || !(v.s[0] == '-' || (v.s[0] >= '0' && v.s[0] <= '9'))) return 0;
    return strtoll(v.s, NULL, 10);
}

typedef int (*JMemberFn)(const char *key, JVal value, void *ctx);

/* Iterate the members of an object value. The callback returns 1 to stop. */
static int j_obj_each(JVal obj, JMemberFn fn, void *ctx) {
    if (!j_is(obj, '{')) return 0;
    const char *p = obj.s + 1;
    const char *end = obj.s + obj.len;
    p = j_skip_ws(p, end);
    if (p < end && *p == '}') return 1;
    for (;;) {
        const char *after_key;
        p = j_skip_ws(p, end);
        if (!j_scan_string(p, end, &after_key)) return 0;
        JVal keyv = {p, (size_t)(after_key - p)};
        char key[128];
        int key_ok = j_as_str(keyv, key, sizeof key) &&
                     keyv.len <= sizeof key + 2;
        p = j_skip_ws(after_key, end);
        if (p >= end || *p != ':') return 0;
        JVal value;
        const char *after;
        if (!j_scan_value(p + 1, end, 0, &value, &after)) return 0;
        if (key_ok && fn(key, value, ctx)) return 1;
        p = j_skip_ws(after, end);
        if (p < end && *p == ',') { p++; continue; }
        return p < end && *p == '}';
    }
}

struct JGetCtx { const char *key; JVal *out; int found; };
static int j_get_cb(const char *key, JVal value, void *ctx_) {
    struct JGetCtx *ctx = ctx_;
    if (strcmp(key, ctx->key) == 0) {
        *ctx->out = value;
        ctx->found = 1;
        return 1;
    }
    return 0;
}

static int j_obj_get(JVal obj, const char *key, JVal *out) {
    struct JGetCtx ctx = {key, out, 0};
    j_obj_each(obj, j_get_cb, &ctx);
    return ctx.found;
}

static int j_arr_each(JVal arr, JMemberFn fn, void *ctx) {
    if (!j_is(arr, '[')) return 0;
    const char *p = arr.s + 1;
    const char *end = arr.s + arr.len;
    p = j_skip_ws(p, end);
    if (p < end && *p == ']') return 1;
    for (;;) {
        JVal value;
        const char *after;
        if (!j_scan_value(p, end, 0, &value, &after)) return 0;
        if (fn(NULL, value, ctx)) return 1;
        p = j_skip_ws(after, end);
        if (p < end && *p == ',') { p++; continue; }
        return p < end && *p == ']';
    }
}

struct JArrCtx { size_t want, idx; JVal *out; int found; };
static int j_arr_cb(const char *key, JVal value, void *ctx_) {
    (void)key;
    struct JArrCtx *ctx = ctx_;
    if (ctx->idx == ctx->want) {
        *ctx->out = value;
        ctx->found = 1;
        return 1;
    }
    ctx->idx++;
    return 0;
}

static int j_arr_get(JVal arr, size_t idx, JVal *out) {
    struct JArrCtx ctx = {idx, 0, out, 0};
    j_arr_each(arr, j_arr_cb, &ctx);
    return ctx.found;
}

static int j_count_cb(const char *key, JVal value, void *ctx) {
    (void)key; (void)value;
    (*(size_t *)ctx)++;
    return 0;
}

static size_t j_arr_len(JVal arr) {
    size_t n = 0;
    j_arr_each(arr, j_count_cb, &n);
    return n;
}

/* Top-level field of a JSON document. */
static int json_str(const char *json, const char *key, char *out, size_t out_sz) {
    JVal doc, v;
    if (!j_parse(json, &doc) || !j_obj_get(doc, key, &v)) return 0;
    return j_as_str(v, out, out_sz);
}

static long long json_int(const char *json, const char *key) {
    JVal doc, v;
    if (!j_parse(json, &doc) || !j_obj_get(doc, key, &v)) return 0;
    return j_as_int(v);
}

static int json_ok(const char *json) {
    JVal doc, v;
    if (!j_parse(json, &doc) || !j_obj_get(doc, "ok", &v)) return 0;
    return v.len == 4 && strncmp(v.s, "true", 4) == 0;
}

static long long json_retry_after(const char *json) {
    JVal doc, params, v;
    if (!j_parse(json, &doc) || !j_obj_get(doc, "parameters", &params) ||
        !j_obj_get(params, "retry_after", &v))
        return 0;
    return j_as_int(v);
}

static int json_result_str(const char *json, const char *key, char *out, size_t out_sz) {
    JVal doc, result, v;
    if (!j_parse(json, &doc) || !j_obj_get(doc, "result", &result) ||
        !j_obj_get(result, key, &v))
        return 0;
    return j_as_str(v, out, out_sz);
}

static long long json_result_int(const char *json, const char *key) {
    JVal doc, result, v;
    if (!j_parse(json, &doc) || !j_obj_get(doc, "result", &result) ||
        !j_obj_get(result, key, &v))
        return 0;
    return j_as_int(v);
}

/* chat_id and friends are interpolated as JSON numbers, so they must
   actually be numbers. Anything else is rejected before a request. */
static int id_ok(const char *id) {
    if (!id || !id[0]) return 0;
    const char *p = id;
    if (*p == '-') p++;
    if (!*p) return 0;
    size_t n = 0;
    for (; *p; p++, n++)
        if (*p < '0' || *p > '9') return 0;
    return n <= 19;
}

void wtg_init(const char *token) {
    g_token[0] = '\0';
    if (token && token[0] && strlen(token) < sizeof g_token) {
        int ok = 1;
        for (const char *p = token; *p; p++) {
            char c = *p;
            if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                  (c >= '0' && c <= '9') || c == ':' || c == '_' || c == '-'))
                ok = 0;
        }
        if (ok) snprintf(g_token, sizeof g_token, "%s", token);
        else snprintf(g_last_err, sizeof g_last_err, "token has unexpected characters");
    }
    queue_clear();
    g_last_delivered = 0;
}

void wtg_set_parse_mode(const char *mode) {
    if (mode && (strcmp(mode, "HTML") == 0 || strcmp(mode, "Markdown") == 0 ||
                 strcmp(mode, "MarkdownV2") == 0))
        snprintf(g_parse_mode, sizeof g_parse_mode, "%s", mode);
    else
        g_parse_mode[0] = '\0';
}

/* ---- update extraction ------------------------------------------------- */

struct TypeCtx { char *type; size_t type_sz; JVal *value; int found; };
static int j_type_cb(const char *key, JVal value, void *ctx_) {
    struct TypeCtx *ctx = ctx_;
    if (strcmp(key, "update_id") == 0) return 0;
    snprintf(ctx->type, ctx->type_sz, "%s", key);
    *ctx->value = value;
    ctx->found = 1;
    return 1;
}

static void field_str(JVal obj, const char *key, char *out, size_t out_sz) {
    JVal v;
    out[0] = '\0';
    if (j_is(obj, '{') && j_obj_get(obj, key, &v)) j_as_str(v, out, out_sz);
}

static void field_id(JVal obj, const char *key, char *out, size_t out_sz) {
    JVal v;
    out[0] = '\0';
    if (j_is(obj, '{') && j_obj_get(obj, key, &v)) {
        long long id = j_as_int(v);
        if (id != 0) snprintf(out, out_sz, "%lld", id);
    }
}

static int is_message_type(const char *type) {
    static const char *types[] = {
        "message", "edited_message", "channel_post", "edited_channel_post",
        "business_message", "edited_business_message", NULL
    };
    for (int i = 0; types[i]; i++)
        if (strcmp(type, types[i]) == 0) return 1;
    return 0;
}

static void extract_file_id(JVal msg) {
    static const char *keys[] = {
        "document", "audio", "video", "voice", "video_note",
        "animation", "sticker", NULL
    };
    g_file_id[0] = '\0';
    if (!j_is(msg, '{')) return;
    for (int i = 0; keys[i]; i++) {
        JVal media;
        if (j_obj_get(msg, keys[i], &media) && j_is(media, '{')) {
            field_str(media, "file_id", g_file_id, sizeof g_file_id);
            if (g_file_id[0]) return;
        }
    }
    JVal photo;
    if (j_obj_get(msg, "photo", &photo) && j_is(photo, '[')) {
        size_t n = j_arr_len(photo);
        JVal last;
        if (n > 0 && j_arr_get(photo, n - 1, &last))
            field_str(last, "file_id", g_file_id, sizeof g_file_id);
    }
}

/* Fill the current-update globals from one update object. Every update
   type is delivered: unknown ones keep their name in wtg_update_type()
   and the whole object in wtg_update_raw(). */
static void parse_update(JVal upd) {
    g_chat_id[0] = g_user_id[0] = g_msg_id[0] = g_text[0] = '\0';
    g_user[0] = g_first_name[0] = g_chat_type[0] = g_file_id[0] = '\0';
    g_cb_id[0] = g_cb_data[0] = g_inline_id[0] = g_inline_q[0] = '\0';
    g_pre_id[0] = '\0';
    g_is_cb = g_is_inline = g_is_pre = 0;
    snprintf(g_update_type, sizeof g_update_type, "unknown");
    free(g_update_raw);
    g_update_raw = strndup(upd.s, upd.len);
    JVal idv;
    g_update_id = j_obj_get(upd, "update_id", &idv) ? j_as_int(idv) : 0;

    JVal payload = {NULL, 0};
    struct TypeCtx ctx = {g_update_type, sizeof g_update_type, &payload, 0};
    j_obj_each(upd, j_type_cb, &ctx);
    if (!ctx.found || !j_is(payload, '{')) return;

    g_is_cb = strcmp(g_update_type, "callback_query") == 0;
    g_is_inline = strcmp(g_update_type, "inline_query") == 0;
    g_is_pre = strcmp(g_update_type, "pre_checkout_query") == 0;
    if (g_is_cb) {
        field_str(payload, "id", g_cb_id, sizeof g_cb_id);
        field_str(payload, "data", g_cb_data, sizeof g_cb_data);
    }
    if (g_is_inline) {
        field_str(payload, "id", g_inline_id, sizeof g_inline_id);
        field_str(payload, "query", g_inline_q, sizeof g_inline_q);
    }
    if (g_is_pre) field_str(payload, "id", g_pre_id, sizeof g_pre_id);

    JVal msg = {NULL, 0};
    if (is_message_type(g_update_type)) msg = payload;
    else j_obj_get(payload, "message", &msg);

    JVal from = {NULL, 0}, chat = {NULL, 0};
    if (!j_obj_get(payload, "from", &from) && j_is(msg, '{'))
        j_obj_get(msg, "from", &from);
    if (j_is(msg, '{')) j_obj_get(msg, "chat", &chat);
    if (!j_is(chat, '{')) j_obj_get(payload, "chat", &chat);

    field_id(chat, "id", g_chat_id, sizeof g_chat_id);
    field_str(chat, "type", g_chat_type, sizeof g_chat_type);
    field_id(from, "id", g_user_id, sizeof g_user_id);
    field_str(from, "username", g_user, sizeof g_user);
    field_str(from, "first_name", g_first_name, sizeof g_first_name);
    if (j_is(msg, '{')) {
        field_id(msg, "message_id", g_msg_id, sizeof g_msg_id);
        field_str(msg, "text", g_text, sizeof g_text);
        if (!g_text[0]) field_str(msg, "caption", g_text, sizeof g_text);
        extract_file_id(msg);
    }
}

static void queue_clear(void) {
    for (size_t i = g_queue_head; i < g_queue_len; i++) free(g_queue[i]);
    g_queue_head = g_queue_len = 0;
}

static int queue_push(JVal upd) {
    if (g_queue_len == g_queue_cap) {
        size_t cap = g_queue_cap ? g_queue_cap * 2 : 16;
        char **q = realloc(g_queue, cap * sizeof *q);
        if (!q) return 0;
        g_queue = q;
        g_queue_cap = cap;
    }
    g_queue[g_queue_len] = strndup(upd.s, upd.len);
    if (!g_queue[g_queue_len]) return 0;
    g_queue_len++;
    return 1;
}

int wtg_pending(void) {
    return (int)(g_queue_len - g_queue_head);
}

/* Confirm the updates delivered so far. Until this is called the saved
   offset does not move, so a restart redelivers them. */
void wtg_ack(void) {
    if (g_last_delivered >= g_offset && g_last_delivered > 0) {
        g_offset = g_last_delivered + 1;
        if (g_state_path[0]) wtg_save_offset();
    }
}

void wtg_set_auto_ack(int on) { g_auto_ack = on ? 1 : 0; }

void wtg_set_poll_limit(int n) {
    g_poll_limit = n < 1 ? 1 : (n > 100 ? 100 : n);
}

/* Comma-separated update types, e.g. "message,callback_query".
   NULL or empty clears the filter. Returns 0 on a bad type name. */
int wtg_set_allowed_updates(const char *csv) {
    g_allowed_json[0] = '\0';
    if (!csv || !csv[0]) return 1;
    size_t len = 0;
    int first = 1;
    const char *p = csv;
    while (*p) {
        while (*p == ' ' || *p == ',') p++;
        if (!*p) break;
        const char *start = p;
        while ((*p >= 'a' && *p <= 'z') || *p == '_') p++;
        if (p == start || (*p && *p != ',' && *p != ' ')) {
            g_allowed_json[0] = '\0';
            return 0;
        }
        size_t n = (size_t)(p - start);
        size_t need = len + n + 4;
        if (need + 2 > sizeof g_allowed_json) {
            g_allowed_json[0] = '\0';
            return 0;
        }
        len += (size_t)snprintf(g_allowed_json + len, sizeof g_allowed_json - len,
                                "%s\"%.*s\"", first ? "[" : ",", (int)n, start);
        first = 0;
    }
    if (first) return 1;
    snprintf(g_allowed_json + len, sizeof g_allowed_json - len, "]");
    return 1;
}

/* Offset for the next getUpdates request: unacked updates already
   delivered in this process are not fetched again, but the saved
   offset only moves on wtg_ack(). */
static long long fetch_offset(void) {
    long long next = g_last_delivered + 1;
    return next > g_offset ? next : g_offset;
}

/* run_curl with a response buffer that grows up to 16 MiB. */
static int run_curl_dyn(const char *url, const char *body, int max_time,
                        char **out) {
    size_t cap = 262144;
    for (;;) {
        char *buf = malloc(cap);
        if (!buf) return 0;
        if (run_curl_timeout(url, body, buf, cap, max_time)) {
            *out = buf;
            return 1;
        }
        free(buf);
        if (strcmp(g_last_err, "response does not fit the buffer") != 0 ||
            cap >= 16u * 1024 * 1024)
            return 0;
        cap *= 2;
    }
}

/* Pop one queued update into the current-update globals. */
static int deliver_next(void) {
    char *raw = g_queue[g_queue_head++];
    JVal upd;
    if (!j_parse(raw, &upd)) {
        free(raw);
        return 0;
    }
    parse_update(upd);
    free(raw);
    if (g_update_id > g_last_delivered) g_last_delivered = g_update_id;
    if (g_auto_ack) wtg_ack();
    return 1;
}

int wtg_poll(int timeout_sec) {
    if (!g_token[0]) return 0;
    if (g_queue_head >= g_queue_len) {
        queue_clear();
        int timeout = timeout_sec > 0 ? timeout_sec : 10;
        if (timeout > 50) timeout = 50;
        char url[512], body[1400];
        snprintf(url, sizeof url, "https://api.telegram.org/bot%s/getUpdates", g_token);
        if (g_allowed_json[0])
            snprintf(body, sizeof body,
                     "{\"offset\":%lld,\"limit\":%d,\"timeout\":%d,"
                     "\"allowed_updates\":%s}",
                     fetch_offset(), g_poll_limit, timeout, g_allowed_json);
        else
            snprintf(body, sizeof body,
                     "{\"offset\":%lld,\"limit\":%d,\"timeout\":%d}",
                     fetch_offset(), g_poll_limit, timeout);
        char *resp = NULL;
        if (!run_curl_dyn(url, body, timeout + 15, &resp)) return 0;
        JVal doc, result;
        int ok = j_parse(resp, &doc) && j_obj_get(doc, "result", &result) &&
                 j_is(result, '[');
        if (ok) {
            size_t n = j_arr_len(result);
            for (size_t i = 0; i < n; i++) {
                JVal upd;
                if (j_arr_get(result, i, &upd)) queue_push(upd);
            }
        }
        free(resp);
        if (!ok) {
            snprintf(g_last_err, sizeof g_last_err, "invalid JSON in response");
            return 0;
        }
        if (g_queue_head >= g_queue_len) return 0;
    }
    return deliver_next();
}

const char *wtg_update_type(void) { return g_update_type; }
const char *wtg_update_raw(void)  { return g_update_raw ? g_update_raw : ""; }
long long   wtg_update_id(void)   { return g_update_id; }
int         wtg_update_id_int(void) {
    return g_update_id > INT_MAX ? -1 : (int)g_update_id;
}

const char *wtg_chat_id(void)       { return g_chat_id; }
const char *wtg_user_id(void)       { return g_user_id; }
const char *wtg_text(void)          { return g_text; }
const char *wtg_username(void)      { return g_user; }
const char *wtg_first_name(void)    { return g_first_name; }
const char *wtg_chat_type(void)     { return g_chat_type; }
const char *wtg_msg_id(void)        { return g_msg_id; }
const char *wtg_file_id(void)       { return g_file_id; }
const char *wtg_last_error(void)    { return g_last_err; }
int         wtg_is_callback(void)   { return g_is_cb; }
const char *wtg_callback_data(void) { return g_cb_data; }
int         wtg_is_inline(void)     { return g_is_inline; }
const char *wtg_inline_query(void)  { return g_inline_q; }
int         wtg_is_pre_checkout(void) { return g_is_pre; }

int wtg_send(const char *chat_id, const char *text) {
    if (!id_ok(chat_id)) {
        snprintf(g_last_err, sizeof g_last_err, "id is not a number");
        return 0;
    }
    if (!g_token[0] || !chat_id || !text) return 0;
    char esc[4096], url[512], body[4608], resp[1024];
    json_escape(text, esc, sizeof esc);
    snprintf(url, sizeof url, "https://api.telegram.org/bot%s/sendMessage", g_token);
    if (g_parse_mode[0])
        snprintf(body, sizeof body, "{\"chat_id\":%s,\"text\":\"%s\",\"parse_mode\":\"%s\"}", chat_id, esc, g_parse_mode);
    else
        snprintf(body, sizeof body, "{\"chat_id\":%s,\"text\":\"%s\"}", chat_id, esc);
    return run_curl(url, body, resp, sizeof resp);
}

int wtg_reply(const char *text) {
    return wtg_send(g_chat_id, text);
}

int wtg_reply_to(const char *chat_id, const char *msg_id, const char *text) {
    if (!id_ok(chat_id) || !id_ok(msg_id)) {
        snprintf(g_last_err, sizeof g_last_err, "id is not a number");
        return 0;
    }
    if (!g_token[0] || !chat_id || !msg_id || !text) return 0;
    char esc[4096], url[512], body[4608], resp[1024];
    json_escape(text, esc, sizeof esc);
    snprintf(url, sizeof url, "https://api.telegram.org/bot%s/sendMessage", g_token);
    snprintf(body, sizeof body, "{\"chat_id\":%s,\"reply_to_message_id\":%s,\"text\":\"%s\"}",
             chat_id, msg_id, esc);
    return run_curl(url, body, resp, sizeof resp);
}

int wtg_edit(const char *chat_id, const char *msg_id, const char *text) {
    if (!id_ok(chat_id) || !id_ok(msg_id)) {
        snprintf(g_last_err, sizeof g_last_err, "id is not a number");
        return 0;
    }
    if (!g_token[0] || !chat_id || !msg_id || !text) return 0;
    char esc[4096], url[512], body[4608], resp[1024];
    json_escape(text, esc, sizeof esc);
    snprintf(url, sizeof url, "https://api.telegram.org/bot%s/editMessageText", g_token);
    snprintf(body, sizeof body, "{\"chat_id\":%s,\"message_id\":%s,\"text\":\"%s\"}", chat_id, msg_id, esc);
    return run_curl(url, body, resp, sizeof resp);
}

int wtg_edit_caption(const char *chat_id, const char *msg_id, const char *caption) {
    if (!id_ok(chat_id) || !id_ok(msg_id)) {
        snprintf(g_last_err, sizeof g_last_err, "id is not a number");
        return 0;
    }
    if (!g_token[0] || !chat_id || !msg_id || !caption) return 0;
    char esc[2048], url[512], body[2560], resp[1024];
    json_escape(caption, esc, sizeof esc);
    snprintf(url, sizeof url, "https://api.telegram.org/bot%s/editMessageCaption", g_token);
    snprintf(body, sizeof body, "{\"chat_id\":%s,\"message_id\":%s,\"caption\":\"%s\"}", chat_id, msg_id, esc);
    return run_curl(url, body, resp, sizeof resp);
}

int wtg_edit_kb(const char *chat_id, const char *msg_id) {
    if (!id_ok(chat_id) || !id_ok(msg_id)) {
        snprintf(g_last_err, sizeof g_last_err, "id is not a number");
        return 0;
    }
    if (!g_token[0] || !chat_id || !msg_id) return 0;
    if (g_kb.overflow) {
        snprintf(g_last_err, sizeof g_last_err, "inline keyboard does not fit the builder");
        return 0;
    }
    char url[512], body[8192], resp[1024];
    snprintf(url, sizeof url, "https://api.telegram.org/bot%s/editMessageReplyMarkup", g_token);
    snprintf(body, sizeof body,
             "{\"chat_id\":%s,\"message_id\":%s,\"reply_markup\":{\"inline_keyboard\":[%s%s]}}",
             chat_id, msg_id, g_kb.json, g_kb.has_row ? "]" : "");
    return run_curl(url, body, resp, sizeof resp);
}

int wtg_delete(const char *chat_id, const char *msg_id) {
    if (!id_ok(chat_id) || !id_ok(msg_id)) {
        snprintf(g_last_err, sizeof g_last_err, "id is not a number");
        return 0;
    }
    if (!g_token[0] || !chat_id || !msg_id) return 0;
    char url[512], body[256], resp[512];
    snprintf(url, sizeof url, "https://api.telegram.org/bot%s/deleteMessage", g_token);
    snprintf(body, sizeof body, "{\"chat_id\":%s,\"message_id\":%s}", chat_id, msg_id);
    return run_curl(url, body, resp, sizeof resp);
}

int wtg_forward(const char *chat_id, const char *from_chat_id, const char *msg_id) {
    if (!id_ok(chat_id) || !id_ok(from_chat_id) || !id_ok(msg_id)) {
        snprintf(g_last_err, sizeof g_last_err, "id is not a number");
        return 0;
    }
    if (!g_token[0] || !chat_id || !from_chat_id || !msg_id) return 0;
    char url[512], body[512], resp[512];
    snprintf(url, sizeof url, "https://api.telegram.org/bot%s/forwardMessage", g_token);
    snprintf(body, sizeof body, "{\"chat_id\":%s,\"from_chat_id\":%s,\"message_id\":%s}",
             chat_id, from_chat_id, msg_id);
    return run_curl(url, body, resp, sizeof resp);
}

int wtg_pin(const char *chat_id, const char *msg_id) {
    if (!id_ok(chat_id) || !id_ok(msg_id)) {
        snprintf(g_last_err, sizeof g_last_err, "id is not a number");
        return 0;
    }
    if (!g_token[0] || !chat_id || !msg_id) return 0;
    char url[512], body[256], resp[512];
    snprintf(url, sizeof url, "https://api.telegram.org/bot%s/pinChatMessage", g_token);
    snprintf(body, sizeof body, "{\"chat_id\":%s,\"message_id\":%s}", chat_id, msg_id);
    return run_curl(url, body, resp, sizeof resp);
}

int wtg_unpin(const char *chat_id, const char *msg_id) {
    if (!id_ok(chat_id) || !id_ok(msg_id)) {
        snprintf(g_last_err, sizeof g_last_err, "id is not a number");
        return 0;
    }
    if (!g_token[0] || !chat_id || !msg_id) return 0;
    char url[512], body[256], resp[512];
    snprintf(url, sizeof url, "https://api.telegram.org/bot%s/unpinChatMessage", g_token);
    snprintf(body, sizeof body, "{\"chat_id\":%s,\"message_id\":%s}", chat_id, msg_id);
    return run_curl(url, body, resp, sizeof resp);
}

int wtg_action(const char *chat_id, const char *action) {
    if (!id_ok(chat_id)) {
        snprintf(g_last_err, sizeof g_last_err, "id is not a number");
        return 0;
    }
    if (!g_token[0] || !chat_id || !action) return 0;
    char esc[128], url[512], body[512], resp[512];
    json_escape(action, esc, sizeof esc);
    snprintf(url, sizeof url, "https://api.telegram.org/bot%s/sendChatAction", g_token);
    snprintf(body, sizeof body, "{\"chat_id\":%s,\"action\":\"%s\"}", chat_id, esc);
    return run_curl(url, body, resp, sizeof resp);
}

static int send_media_url(const char *method, const char *field, const char *chat_id,
                          const char *media, const char *caption) {
    if (!id_ok(chat_id)) {
        snprintf(g_last_err, sizeof g_last_err, "id is not a number");
        return 0;
    }
    if (!g_token[0] || !chat_id || !media) return 0;
    char esc_m[1024], esc_c[2048], url[512], body[4096], resp[1024];
    json_escape(media, esc_m, sizeof esc_m);
    json_escape(caption ? caption : "", esc_c, sizeof esc_c);
    snprintf(url, sizeof url, "https://api.telegram.org/bot%s/%s", g_token, method);
    if (caption)
        snprintf(body, sizeof body, "{\"chat_id\":%s,\"%s\":\"%s\",\"caption\":\"%s\"}",
                 chat_id, field, esc_m, esc_c);
    else
        snprintf(body, sizeof body, "{\"chat_id\":%s,\"%s\":\"%s\"}",
                 chat_id, field, esc_m);
    return run_curl(url, body, resp, sizeof resp);
}

int wtg_send_photo(const char *chat_id, const char *photo, const char *caption) {
    if (!id_ok(chat_id)) {
        snprintf(g_last_err, sizeof g_last_err, "id is not a number");
        return 0;
    }
    return send_media_url("sendPhoto", "photo", chat_id, photo, caption);
}
int wtg_send_photo_file(const char *chat_id, const char *path, const char *caption) {
    if (!id_ok(chat_id)) {
        snprintf(g_last_err, sizeof g_last_err, "id is not a number");
        return 0;
    }
    if (!g_token[0] || !chat_id || !path) return 0;
    char url[512], resp[1024];
    snprintf(url, sizeof url, "https://api.telegram.org/bot%s/sendPhoto", g_token);
    return run_curl_file(url, "photo", chat_id, path, caption, resp, sizeof resp);
}
int wtg_send_document(const char *chat_id, const char *doc, const char *caption) {
    if (!id_ok(chat_id)) {
        snprintf(g_last_err, sizeof g_last_err, "id is not a number");
        return 0;
    }
    return send_media_url("sendDocument", "document", chat_id, doc, caption);
}
int wtg_send_document_file(const char *chat_id, const char *path, const char *caption) {
    if (!id_ok(chat_id)) {
        snprintf(g_last_err, sizeof g_last_err, "id is not a number");
        return 0;
    }
    if (!g_token[0] || !chat_id || !path) return 0;
    char url[512], resp[1024];
    snprintf(url, sizeof url, "https://api.telegram.org/bot%s/sendDocument", g_token);
    return run_curl_file(url, "document", chat_id, path, caption, resp, sizeof resp);
}
int wtg_send_audio(const char *chat_id, const char *audio, const char *caption) {
    if (!id_ok(chat_id)) {
        snprintf(g_last_err, sizeof g_last_err, "id is not a number");
        return 0;
    }
    return send_media_url("sendAudio", "audio", chat_id, audio, caption);
}
int wtg_send_audio_file(const char *chat_id, const char *path, const char *caption) {
    if (!id_ok(chat_id)) {
        snprintf(g_last_err, sizeof g_last_err, "id is not a number");
        return 0;
    }
    if (!g_token[0] || !chat_id || !path) return 0;
    char url[512], resp[1024];
    snprintf(url, sizeof url, "https://api.telegram.org/bot%s/sendAudio", g_token);
    return run_curl_file(url, "audio", chat_id, path, caption, resp, sizeof resp);
}
int wtg_send_video(const char *chat_id, const char *video, const char *caption) {
    if (!id_ok(chat_id)) {
        snprintf(g_last_err, sizeof g_last_err, "id is not a number");
        return 0;
    }
    return send_media_url("sendVideo", "video", chat_id, video, caption);
}
int wtg_send_video_file(const char *chat_id, const char *path, const char *caption) {
    if (!id_ok(chat_id)) {
        snprintf(g_last_err, sizeof g_last_err, "id is not a number");
        return 0;
    }
    if (!g_token[0] || !chat_id || !path) return 0;
    char url[512], resp[1024];
    snprintf(url, sizeof url, "https://api.telegram.org/bot%s/sendVideo", g_token);
    return run_curl_file(url, "video", chat_id, path, caption, resp, sizeof resp);
}
int wtg_send_voice(const char *chat_id, const char *voice, const char *caption) {
    if (!id_ok(chat_id)) {
        snprintf(g_last_err, sizeof g_last_err, "id is not a number");
        return 0;
    }
    return send_media_url("sendVoice", "voice", chat_id, voice, caption);
}
int wtg_send_voice_file(const char *chat_id, const char *path, const char *caption) {
    if (!id_ok(chat_id)) {
        snprintf(g_last_err, sizeof g_last_err, "id is not a number");
        return 0;
    }
    if (!g_token[0] || !chat_id || !path) return 0;
    char url[512], resp[1024];
    snprintf(url, sizeof url, "https://api.telegram.org/bot%s/sendVoice", g_token);
    return run_curl_file(url, "voice", chat_id, path, caption, resp, sizeof resp);
}
int wtg_send_sticker(const char *chat_id, const char *sticker) {
    if (!id_ok(chat_id)) {
        snprintf(g_last_err, sizeof g_last_err, "id is not a number");
        return 0;
    }
    return send_media_url("sendSticker", "sticker", chat_id, sticker, NULL);
}

int wtg_copy_message(const char *chat_id, const char *from_chat_id, const char *msg_id) {
    if (!id_ok(chat_id) || !id_ok(from_chat_id) || !id_ok(msg_id)) {
        snprintf(g_last_err, sizeof g_last_err, "id is not a number");
        return 0;
    }
    if (!g_token[0] || !chat_id || !from_chat_id || !msg_id) return 0;
    char url[512], body[512], resp[512];
    snprintf(url, sizeof url, "https://api.telegram.org/bot%s/copyMessage", g_token);
    snprintf(body, sizeof body, "{\"chat_id\":%s,\"from_chat_id\":%s,\"message_id\":%s}",
             chat_id, from_chat_id, msg_id);
    return run_curl(url, body, resp, sizeof resp);
}

int wtg_send_location(const char *chat_id, double lat, double lon) {
    if (!isfinite(lat) || !isfinite(lon)) return 0;
    if (!id_ok(chat_id)) {
        snprintf(g_last_err, sizeof g_last_err, "id is not a number");
        return 0;
    }
    if (!g_token[0] || !chat_id) return 0;
    char url[512], body[256], resp[512];
    snprintf(url, sizeof url, "https://api.telegram.org/bot%s/sendLocation", g_token);
    snprintf(body, sizeof body, "{\"chat_id\":%s,\"latitude\":%f,\"longitude\":%f}", chat_id, lat, lon);
    return run_curl(url, body, resp, sizeof resp);
}

int wtg_send_poll(const char *chat_id, const char *question, const char *opt1, const char *opt2) {
    if (!id_ok(chat_id)) {
        snprintf(g_last_err, sizeof g_last_err, "id is not a number");
        return 0;
    }
    if (!g_token[0] || !chat_id || !question || !opt1 || !opt2) return 0;
    char eq[512], e1[256], e2[256], url[512], body[1536], resp[512];
    json_escape(question, eq, sizeof eq);
    json_escape(opt1, e1, sizeof e1);
    json_escape(opt2, e2, sizeof e2);
    snprintf(url, sizeof url, "https://api.telegram.org/bot%s/sendPoll", g_token);
    snprintf(body, sizeof body, "{\"chat_id\":%s,\"question\":\"%s\",\"options\":[\"%s\",\"%s\"]}",
             chat_id, eq, e1, e2);
    return run_curl(url, body, resp, sizeof resp);
}

int wtg_ban(const char *chat_id, const char *user_id) {
    if (!id_ok(chat_id) || !id_ok(user_id)) {
        snprintf(g_last_err, sizeof g_last_err, "id is not a number");
        return 0;
    }
    if (!g_token[0] || !chat_id || !user_id) return 0;
    char url[512], body[256], resp[512];
    snprintf(url, sizeof url, "https://api.telegram.org/bot%s/banChatMember", g_token);
    snprintf(body, sizeof body, "{\"chat_id\":%s,\"user_id\":%s}", chat_id, user_id);
    return run_curl(url, body, resp, sizeof resp);
}

int wtg_unban(const char *chat_id, const char *user_id) {
    if (!id_ok(chat_id) || !id_ok(user_id)) {
        snprintf(g_last_err, sizeof g_last_err, "id is not a number");
        return 0;
    }
    if (!g_token[0] || !chat_id || !user_id) return 0;
    char url[512], body[256], resp[512];
    snprintf(url, sizeof url, "https://api.telegram.org/bot%s/unbanChatMember", g_token);
    snprintf(body, sizeof body, "{\"chat_id\":%s,\"user_id\":%s}", chat_id, user_id);
    return run_curl(url, body, resp, sizeof resp);
}

int wtg_set_command(const char *cmd, const char *desc) {
    if (!g_token[0] || !cmd || !desc) return 0;
    char ec[128], ed[256], url[512], body[512], resp[512];
    json_escape(cmd, ec, sizeof ec);
    json_escape(desc, ed, sizeof ed);
    snprintf(url, sizeof url, "https://api.telegram.org/bot%s/setMyCommands", g_token);
    snprintf(body, sizeof body, "{\"commands\":[{\"command\":\"%s\",\"description\":\"%s\"}]}", ec, ed);
    return run_curl(url, body, resp, sizeof resp);
}

int wtg_clear_commands(void) {
    if (!g_token[0]) return 0;
    char url[512], resp[512];
    snprintf(url, sizeof url, "https://api.telegram.org/bot%s/deleteMyCommands", g_token);
    return run_curl(url, "{}", resp, sizeof resp);
}

const char *wtg_get_me(void) {
    static char me_buf[1024];
    me_buf[0] = '\0';
    if (!g_token[0]) return me_buf;
    char url[512];
    snprintf(url, sizeof url, "https://api.telegram.org/bot%s/getMe", g_token);
    run_curl(url, NULL, me_buf, sizeof me_buf);
    return me_buf;
}

int wtg_send_dice(const char *chat_id, const char *emoji) {
    if (!id_ok(chat_id)) {
        snprintf(g_last_err, sizeof g_last_err, "id is not a number");
        return 0;
    }
    if (!g_token[0] || !chat_id) return 0;
    char ee[32], url[512], body[256], resp[512];
    json_escape(emoji ? emoji : "", ee, sizeof ee);
    snprintf(url, sizeof url, "https://api.telegram.org/bot%s/sendDice", g_token);
    if (ee[0]) snprintf(body, sizeof body, "{\"chat_id\":%s,\"emoji\":\"%s\"}", chat_id, ee);
    else snprintf(body, sizeof body, "{\"chat_id\":%s}", chat_id);
    return run_curl(url, body, resp, sizeof resp);
}

int wtg_send_contact(const char *chat_id, const char *phone, const char *first_name) {
    if (!id_ok(chat_id)) {
        snprintf(g_last_err, sizeof g_last_err, "id is not a number");
        return 0;
    }
    if (!g_token[0] || !chat_id || !phone || !first_name) return 0;
    char ep[64], ef[128], url[512], body[512], resp[512];
    json_escape(phone, ep, sizeof ep);
    json_escape(first_name, ef, sizeof ef);
    snprintf(url, sizeof url, "https://api.telegram.org/bot%s/sendContact", g_token);
    snprintf(body, sizeof body, "{\"chat_id\":%s,\"phone_number\":\"%s\",\"first_name\":\"%s\"}",
             chat_id, ep, ef);
    return run_curl(url, body, resp, sizeof resp);
}

int wtg_send_venue(const char *chat_id, double lat, double lon, const char *title, const char *address) {
    if (!isfinite(lat) || !isfinite(lon)) return 0;
    if (!id_ok(chat_id)) {
        snprintf(g_last_err, sizeof g_last_err, "id is not a number");
        return 0;
    }
    if (!g_token[0] || !chat_id || !title || !address) return 0;
    char et[256], ea[256], url[512], body[1024], resp[512];
    json_escape(title, et, sizeof et);
    json_escape(address, ea, sizeof ea);
    snprintf(url, sizeof url, "https://api.telegram.org/bot%s/sendVenue", g_token);
    snprintf(body, sizeof body,
             "{\"chat_id\":%s,\"latitude\":%f,\"longitude\":%f,\"title\":\"%s\",\"address\":\"%s\"}",
             chat_id, lat, lon, et, ea);
    return run_curl(url, body, resp, sizeof resp);
}

int wtg_leave_chat(const char *chat_id) {
    if (!id_ok(chat_id)) {
        snprintf(g_last_err, sizeof g_last_err, "id is not a number");
        return 0;
    }
    if (!g_token[0] || !chat_id) return 0;
    char url[512], body[128], resp[512];
    snprintf(url, sizeof url, "https://api.telegram.org/bot%s/leaveChat", g_token);
    snprintf(body, sizeof body, "{\"chat_id\":%s}", chat_id);
    return run_curl(url, body, resp, sizeof resp);
}

int wtg_set_chat_title(const char *chat_id, const char *title) {
    if (!id_ok(chat_id)) {
        snprintf(g_last_err, sizeof g_last_err, "id is not a number");
        return 0;
    }
    if (!g_token[0] || !chat_id || !title) return 0;
    char et[256], url[512], body[512], resp[512];
    json_escape(title, et, sizeof et);
    snprintf(url, sizeof url, "https://api.telegram.org/bot%s/setChatTitle", g_token);
    snprintf(body, sizeof body, "{\"chat_id\":%s,\"title\":\"%s\"}", chat_id, et);
    return run_curl(url, body, resp, sizeof resp);
}

int wtg_set_chat_description(const char *chat_id, const char *desc) {
    if (!id_ok(chat_id)) {
        snprintf(g_last_err, sizeof g_last_err, "id is not a number");
        return 0;
    }
    if (!g_token[0] || !chat_id || !desc) return 0;
    char ed[512], url[512], body[768], resp[512];
    json_escape(desc, ed, sizeof ed);
    snprintf(url, sizeof url, "https://api.telegram.org/bot%s/setChatDescription", g_token);
    snprintf(body, sizeof body, "{\"chat_id\":%s,\"description\":\"%s\"}", chat_id, ed);
    return run_curl(url, body, resp, sizeof resp);
}

int wtg_get_chat_member_count(const char *chat_id) {
    if (!id_ok(chat_id)) {
        snprintf(g_last_err, sizeof g_last_err, "id is not a number");
        return 0;
    }
    if (!g_token[0] || !chat_id) return 0;
    char url[512], body[128], resp[512];
    snprintf(url, sizeof url, "https://api.telegram.org/bot%s/getChatMemberCount", g_token);
    snprintf(body, sizeof body, "{\"chat_id\":%s}", chat_id);
    if (!run_curl(url, body, resp, sizeof resp)) return 0;
    return (int)json_int(resp, "result");
}

int wtg_restrict_user(const char *chat_id, const char *user_id, int can_send) {
    if (!id_ok(chat_id) || !id_ok(user_id)) {
        snprintf(g_last_err, sizeof g_last_err, "id is not a number");
        return 0;
    }
    if (!g_token[0] || !chat_id || !user_id) return 0;
    char url[512], body[512], resp[512];
    const char *b = can_send ? "true" : "false";
    snprintf(url, sizeof url, "https://api.telegram.org/bot%s/restrictChatMember", g_token);
    snprintf(body, sizeof body,
             "{\"chat_id\":%s,\"user_id\":%s,\"permissions\":{\"can_send_messages\":%s}}",
             chat_id, user_id, b);
    return run_curl(url, body, resp, sizeof resp);
}

int wtg_reply_kb_remove(const char *chat_id, const char *text) {
    if (!id_ok(chat_id)) {
        snprintf(g_last_err, sizeof g_last_err, "id is not a number");
        return 0;
    }
    if (!g_token[0] || !chat_id || !text) return 0;
    char esc[2048], url[512], body[2560], resp[512];
    json_escape(text, esc, sizeof esc);
    snprintf(url, sizeof url, "https://api.telegram.org/bot%s/sendMessage", g_token);
    snprintf(body, sizeof body,
             "{\"chat_id\":%s,\"text\":\"%s\",\"reply_markup\":{\"remove_keyboard\":true}}",
             chat_id, esc);
    return run_curl(url, body, resp, sizeof resp);
}

int wtg_download_file(const char *file_id, const char *save_path) {
    if (!g_token[0] || !file_id || !save_path) return 0;
    char url[512], resp[1024], fpath[512], efid[512], body[640];
    json_escape(file_id, efid, sizeof efid);
    snprintf(body, sizeof body, "{\"file_id\":\"%s\"}", efid);
    snprintf(url, sizeof url, "https://api.telegram.org/bot%s/getFile", g_token);
    if (!run_curl(url, body, resp, sizeof resp)) return 0;
    if (!json_result_str(resp, "file_path", fpath, sizeof fpath)) return 0;
    /* The path comes from the server; keep it inside the file area. */
    if (fpath[0] == '/' || strstr(fpath, "..")) return 0;
    for (const char *q = fpath; *q; q++) {
        char c = *q;
        int ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                 (c >= '0' && c <= '9') || c == '.' || c == '_' ||
                 c == '-' || c == '/';
        if (!ok) return 0;
    }
    char dl_url[1024];
    snprintf(dl_url, sizeof dl_url, "https://api.telegram.org/file/bot%s/%s",
             g_token, fpath);
    CurlReq req = {0};
    req.url = dl_url;
    req.output_path = save_path;
    req.max_time = 60;
    char sink[64];
    int status = 0;
    int ok = exec_curl_req(&req, sink, sizeof sink, &status);
    if (!ok)
        snprintf(g_last_err, sizeof g_last_err, "curl exited with %d", status);
    return ok;
}

int wtg_react(const char *chat_id, const char *msg_id, const char *emoji) {
    if (!id_ok(chat_id) || !id_ok(msg_id)) {
        snprintf(g_last_err, sizeof g_last_err, "id is not a number");
        return 0;
    }
    if (!g_token[0] || !chat_id || !msg_id || !emoji) return 0;
    char ee[32], url[512], body[512], resp[512];
    json_escape(emoji, ee, sizeof ee);
    snprintf(url, sizeof url, "https://api.telegram.org/bot%s/setMessageReaction", g_token);
    snprintf(body, sizeof body,
             "{\"chat_id\":%s,\"message_id\":%s,\"reaction\":[{\"type\":\"emoji\",\"emoji\":\"%s\"}]}",
             chat_id, msg_id, ee);
    return run_curl(url, body, resp, sizeof resp);
}

int wtg_create_topic(const char *chat_id, const char *name) {
    if (!id_ok(chat_id)) {
        snprintf(g_last_err, sizeof g_last_err, "id is not a number");
        return 0;
    }
    if (!g_token[0] || !chat_id || !name) return 0;
    char en[256], url[512], body[512], resp[512];
    json_escape(name, en, sizeof en);
    snprintf(url, sizeof url, "https://api.telegram.org/bot%s/createForumTopic", g_token);
    snprintf(body, sizeof body, "{\"chat_id\":%s,\"name\":\"%s\"}", chat_id, en);
    if (!run_curl(url, body, resp, sizeof resp)) return 0;
    return (int)json_result_int(resp, "message_thread_id");
}

int wtg_send_topic(const char *chat_id, const char *thread_id, const char *text) {
    if (!id_ok(chat_id) || !id_ok(thread_id)) {
        snprintf(g_last_err, sizeof g_last_err, "id is not a number");
        return 0;
    }
    if (!g_token[0] || !chat_id || !thread_id || !text) return 0;
    char esc[4096], url[512], body[4608], resp[1024];
    json_escape(text, esc, sizeof esc);
    snprintf(url, sizeof url, "https://api.telegram.org/bot%s/sendMessage", g_token);
    snprintf(body, sizeof body, "{\"chat_id\":%s,\"message_thread_id\":%s,\"text\":\"%s\"}",
             chat_id, thread_id, esc);
    return run_curl(url, body, resp, sizeof resp);
}

int wtg_answer_inline(const char *title, const char *text) {
    if (!g_token[0] || !g_inline_id[0] || !title || !text) return 0;
    char et[256], ex[2048], eid[512], url[512], body[4096], resp[512];
    json_escape(g_inline_id, eid, sizeof eid);
    json_escape(title, et, sizeof et);
    json_escape(text, ex, sizeof ex);
    snprintf(url, sizeof url, "https://api.telegram.org/bot%s/answerInlineQuery", g_token);
    snprintf(body, sizeof body,
             "{\"inline_query_id\":\"%s\",\"results\":[{\"type\":\"article\",\"id\":\"1\",\"title\":\"%s\",\"input_message_content\":{\"message_text\":\"%s\"}}]}",
             eid, et, ex);
    return run_curl(url, body, resp, sizeof resp);
}

int wtg_send_invoice(const char *chat_id, const char *title, const char *desc,
                     const char *payload, const char *provider_token,
                     const char *currency, int amount_cents) {
    if (!id_ok(chat_id)) {
        snprintf(g_last_err, sizeof g_last_err, "id is not a number");
        return 0;
    }
    if (!g_token[0] || !chat_id || !title || !desc || !payload || !provider_token || !currency) return 0;
    char et[256], ed[512], ep[256], ept[512], ecu[64], url[512], body[2560], resp[512];
    json_escape(title, et, sizeof et);
    json_escape(desc, ed, sizeof ed);
    json_escape(payload, ep, sizeof ep);
    json_escape(provider_token, ept, sizeof ept);
    json_escape(currency, ecu, sizeof ecu);
    snprintf(url, sizeof url, "https://api.telegram.org/bot%s/sendInvoice", g_token);
    snprintf(body, sizeof body,
             "{\"chat_id\":%s,\"title\":\"%s\",\"description\":\"%s\",\"payload\":\"%s\",\"provider_token\":\"%s\",\"currency\":\"%s\",\"prices\":[{\"label\":\"%s\",\"amount\":%d}]}",
             chat_id, et, ed, ep, ept, ecu, et, amount_cents);
    return run_curl(url, body, resp, sizeof resp);
}

int wtg_answer_pre_checkout(int ok) {
    if (!g_token[0] || !g_pre_id[0]) return 0;
    char eid[512], url[512], body[768], resp[512];
    json_escape(g_pre_id, eid, sizeof eid);
    snprintf(url, sizeof url, "https://api.telegram.org/bot%s/answerPreCheckoutQuery", g_token);
    snprintf(body, sizeof body, "{\"pre_checkout_query_id\":\"%s\",\"ok\":%s}", eid, ok ? "true" : "false");
    return run_curl(url, body, resp, sizeof resp);
}

int wtg_set_webhook(const char *wh_url) {
    if (!g_token[0] || !wh_url) return 0;
    char eu[512], url[512], body[768], resp[512];
    json_escape(wh_url, eu, sizeof eu);
    snprintf(url, sizeof url, "https://api.telegram.org/bot%s/setWebhook", g_token);
    snprintf(body, sizeof body, "{\"url\":\"%s\"}", eu);
    return run_curl(url, body, resp, sizeof resp);
}

int wtg_delete_webhook(void) {
    if (!g_token[0]) return 0;
    char url[512], resp[512];
    snprintf(url, sizeof url, "https://api.telegram.org/bot%s/deleteWebhook", g_token);
    return run_curl(url, "{}", resp, sizeof resp);
}

const char *wtg_get_webhook_info(void) {
    static char wh_buf[2048];
    wh_buf[0] = '\0';
    if (!g_token[0]) return wh_buf;
    char url[512];
    snprintf(url, sizeof url, "https://api.telegram.org/bot%s/getWebhookInfo", g_token);
    run_curl(url, NULL, wh_buf, sizeof wh_buf);
    return wh_buf;
}

const char *wtg_get_chat(const char *chat_id) {
    if (!id_ok(chat_id)) {
        snprintf(g_last_err, sizeof g_last_err, "id is not a number");
        return "";
    }
    static char chat_buf[4096];
    chat_buf[0] = '\0';
    if (!g_token[0] || !chat_id) return chat_buf;
    char url[512], body[128];
    snprintf(url, sizeof url, "https://api.telegram.org/bot%s/getChat", g_token);
    snprintf(body, sizeof body, "{\"chat_id\":%s}", chat_id);
    run_curl(url, body, chat_buf, sizeof chat_buf);
    return chat_buf;
}

const char *wtg_get_chat_admins(const char *chat_id) {
    if (!id_ok(chat_id)) {
        snprintf(g_last_err, sizeof g_last_err, "id is not a number");
        return "";
    }
    static char adm_buf[4096];
    adm_buf[0] = '\0';
    if (!g_token[0] || !chat_id) return adm_buf;
    char url[512], body[128];
    snprintf(url, sizeof url, "https://api.telegram.org/bot%s/getChatAdministrators", g_token);
    snprintf(body, sizeof body, "{\"chat_id\":%s}", chat_id);
    run_curl(url, body, adm_buf, sizeof adm_buf);
    return adm_buf;
}

const char *wtg_get_chat_member(const char *chat_id, const char *user_id) {
    if (!id_ok(chat_id) || !id_ok(user_id)) {
        snprintf(g_last_err, sizeof g_last_err, "id is not a number");
        return "";
    }
    static char mem_buf[2048];
    mem_buf[0] = '\0';
    if (!g_token[0] || !chat_id || !user_id) return mem_buf;
    char url[512], body[256];
    snprintf(url, sizeof url, "https://api.telegram.org/bot%s/getChatMember", g_token);
    snprintf(body, sizeof body, "{\"chat_id\":%s,\"user_id\":%s}", chat_id, user_id);
    run_curl(url, body, mem_buf, sizeof mem_buf);
    return mem_buf;
}

const char *wtg_get_user_photos(const char *user_id) {
    if (!id_ok(user_id)) {
        snprintf(g_last_err, sizeof g_last_err, "id is not a number");
        return "";
    }
    static char ph_buf[4096];
    ph_buf[0] = '\0';
    if (!g_token[0] || !user_id) return ph_buf;
    char url[512], body[128];
    snprintf(url, sizeof url, "https://api.telegram.org/bot%s/getUserProfilePhotos", g_token);
    snprintf(body, sizeof body, "{\"user_id\":%s}", user_id);
    run_curl(url, body, ph_buf, sizeof ph_buf);
    return ph_buf;
}

int wtg_send_animation(const char *chat_id, const char *anim, const char *caption) {
    if (!id_ok(chat_id)) {
        snprintf(g_last_err, sizeof g_last_err, "id is not a number");
        return 0;
    }
    return send_media_url("sendAnimation", "animation", chat_id, anim, caption);
}

int wtg_send_video_note(const char *chat_id, const char *video_note) {
    if (!id_ok(chat_id)) {
        snprintf(g_last_err, sizeof g_last_err, "id is not a number");
        return 0;
    }
    return send_media_url("sendVideoNote", "video_note", chat_id, video_note, NULL);
}

int wtg_stop_poll(const char *chat_id, const char *msg_id) {
    if (!id_ok(chat_id) || !id_ok(msg_id)) {
        snprintf(g_last_err, sizeof g_last_err, "id is not a number");
        return 0;
    }
    if (!g_token[0] || !chat_id || !msg_id) return 0;
    char url[512], body[256], resp[1024];
    snprintf(url, sizeof url, "https://api.telegram.org/bot%s/stopPoll", g_token);
    snprintf(body, sizeof body, "{\"chat_id\":%s,\"message_id\":%s}", chat_id, msg_id);
    return run_curl(url, body, resp, sizeof resp);
}

int wtg_delete_reactions(const char *chat_id, const char *msg_id) {
    if (!id_ok(chat_id) || !id_ok(msg_id)) {
        snprintf(g_last_err, sizeof g_last_err, "id is not a number");
        return 0;
    }
    if (!g_token[0] || !chat_id || !msg_id) return 0;
    char url[512], body[256], resp[512];
    snprintf(url, sizeof url, "https://api.telegram.org/bot%s/setMessageReaction", g_token);
    snprintf(body, sizeof body, "{\"chat_id\":%s,\"message_id\":%s,\"reaction\":[]}", chat_id, msg_id);
    return run_curl(url, body, resp, sizeof resp);
}

void wtg_kb_clear(void) {
    memset(&g_kb, 0, sizeof g_kb);
}

int wtg_kb_overflow(void) {
    return g_kb.overflow || g_rkb.overflow;
}

void wtg_kb_add(const char *text, const char *cb_data) {
    if (!text || !cb_data) { g_kb.overflow = 1; return; }
    char et[256], ec[256], btn[600];
    if (json_escape(text, et, sizeof et) || json_escape(cb_data, ec, sizeof ec)) {
        g_kb.overflow = 1;
        return;
    }
    snprintf(btn, sizeof btn, "{\"text\":\"%s\",\"callback_data\":\"%s\"}", et, ec);
    kb_append_btn(&g_kb, btn);
}

void wtg_kb_add_url(const char *text, const char *url_str) {
    if (!text || !url_str) { g_kb.overflow = 1; return; }
    char et[256], eu[512], btn[800];
    if (json_escape(text, et, sizeof et) || json_escape(url_str, eu, sizeof eu)) {
        g_kb.overflow = 1;
        return;
    }
    snprintf(btn, sizeof btn, "{\"text\":\"%s\",\"url\":\"%s\"}", et, eu);
    kb_append_btn(&g_kb, btn);
}

void wtg_kb_row(void) {
    if (g_kb.has_row && kb_append(&g_kb, "],[")) g_kb.has_btn = 0;
}

int wtg_send_kb(const char *chat_id, const char *text) {
    if (!id_ok(chat_id)) {
        snprintf(g_last_err, sizeof g_last_err, "id is not a number");
        return 0;
    }
    if (!g_token[0] || !chat_id || !text) return 0;
    if (g_kb.overflow) {
        snprintf(g_last_err, sizeof g_last_err, "inline keyboard does not fit the builder");
        return 0;
    }
    char esc[2048], url[512], body[8192], resp[1024];
    json_escape(text, esc, sizeof esc);
    snprintf(url, sizeof url, "https://api.telegram.org/bot%s/sendMessage", g_token);
    if (g_parse_mode[0]) {
        snprintf(body, sizeof body,
                 "{\"chat_id\":%s,\"text\":\"%s\",\"parse_mode\":\"%s\",\"reply_markup\":{\"inline_keyboard\":[%s%s]}}",
                 chat_id, esc, g_parse_mode, g_kb.json, g_kb.has_row ? "]" : "");
    } else {
        snprintf(body, sizeof body,
                 "{\"chat_id\":%s,\"text\":\"%s\",\"reply_markup\":{\"inline_keyboard\":[%s%s]}}",
                 chat_id, esc, g_kb.json, g_kb.has_row ? "]" : "");
    }
    return run_curl(url, body, resp, sizeof resp);
}

int wtg_reply_kb(const char *text) {
    return wtg_send_kb(g_chat_id, text);
}

int wtg_answer_callback(const char *text) {
    if (!g_token[0] || !g_cb_id[0]) return 0;
    char esc[512], eid[512], url[512], body[1536], resp[512];
    json_escape(text ? text : "", esc, sizeof esc);
    json_escape(g_cb_id, eid, sizeof eid);
    snprintf(url, sizeof url, "https://api.telegram.org/bot%s/answerCallbackQuery", g_token);
    snprintf(body, sizeof body, "{\"callback_query_id\":\"%s\",\"text\":\"%s\"}", eid, esc);
    return run_curl(url, body, resp, sizeof resp);
}

void wtg_rkb_clear(void) {
    memset(&g_rkb, 0, sizeof g_rkb);
}

void wtg_rkb_add(const char *text) {
    if (!text) { g_rkb.overflow = 1; return; }
    char et[256], btn[300];
    if (json_escape(text, et, sizeof et)) {
        g_rkb.overflow = 1;
        return;
    }
    snprintf(btn, sizeof btn, "{\"text\":\"%s\"}", et);
    kb_append_btn(&g_rkb, btn);
}

void wtg_rkb_row(void) {
    if (g_rkb.has_row && kb_append(&g_rkb, "],[")) g_rkb.has_btn = 0;
}

int wtg_send_rkb(const char *chat_id, const char *text) {
    if (!id_ok(chat_id)) {
        snprintf(g_last_err, sizeof g_last_err, "id is not a number");
        return 0;
    }
    if (!g_token[0] || !chat_id || !text) return 0;
    if (g_rkb.overflow) {
        snprintf(g_last_err, sizeof g_last_err, "reply keyboard does not fit the builder");
        return 0;
    }
    char esc[2048], url[512], body[8192], resp[1024];
    json_escape(text, esc, sizeof esc);
    snprintf(url, sizeof url, "https://api.telegram.org/bot%s/sendMessage", g_token);
    snprintf(body, sizeof body,
             "{\"chat_id\":%s,\"text\":\"%s\",\"reply_markup\":{\"keyboard\":[%s%s],\"resize_keyboard\":true}}",
             chat_id, esc, g_rkb.json, g_rkb.has_row ? "]" : "");
    return run_curl(url, body, resp, sizeof resp);
}

const char *wtg_export_invite_link(const char *chat_id) {
    if (!id_ok(chat_id)) {
        snprintf(g_last_err, sizeof g_last_err, "id is not a number");
        return "";
    }
    static char link_buf[512];
    link_buf[0] = '\0';
    if (!g_token[0] || !chat_id) return link_buf;
    char url[512], body[256], resp[1024];
    snprintf(url, sizeof url, "https://api.telegram.org/bot%s/exportChatInviteLink", g_token);
    snprintf(body, sizeof body, "{\"chat_id\":%s}", chat_id);
    if (run_curl(url, body, resp, sizeof resp)) {
        json_str(resp, "result", link_buf, sizeof link_buf);
    }
    return link_buf;
}

int wtg_promote_user(const char *chat_id, const char *user_id, int can_manage) {
    if (!id_ok(chat_id) || !id_ok(user_id)) {
        snprintf(g_last_err, sizeof g_last_err, "id is not a number");
        return 0;
    }
    if (!g_token[0] || !chat_id || !user_id) return 0;
    char url[512], body[512], resp[512];
    snprintf(url, sizeof url, "https://api.telegram.org/bot%s/promoteChatMember", g_token);
    const char *flag = can_manage ? "true" : "false";
    snprintf(body, sizeof body,
             "{\"chat_id\":%s,\"user_id\":%s,\"can_manage_chat\":%s,\"can_delete_messages\":%s,\"can_invite_users\":%s,\"can_pin_messages\":%s}",
             chat_id, user_id, flag, flag, flag, flag);
    return run_curl(url, body, resp, sizeof resp);
}

int wtg_get_updates_count(void) {
    if (!g_token[0]) return 0;
    char url[512], body[128];
    snprintf(url, sizeof url, "https://api.telegram.org/bot%s/getUpdates", g_token);
    snprintf(body, sizeof body,
             "{\"offset\":%lld,\"limit\":100,\"timeout\":0}", fetch_offset());
    char *resp = NULL;
    if (!run_curl_dyn(url, body, 35, &resp)) return 0;
    JVal doc, result;
    int n = 0;
    if (j_parse(resp, &doc) && j_obj_get(doc, "result", &result))
        n = (int)j_arr_len(result);
    free(resp);
    return n + wtg_pending();
}

void wtg_set_retries(int n) {
    g_retries = n < 0 ? 0 : n;
}

int wtg_get_retries(void) {
    return g_retries;
}

static void mkdir_parents(const char *path) {
    char tmp[1024];
    snprintf(tmp, sizeof tmp, "%s", path);
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            mkdir(tmp, 0755);
            *p = '/';
        }
    }
}

static void default_state_path(char *buf, size_t sz) {
    const char *xdg = getenv("XDG_STATE_HOME");
    const char *home = getenv("HOME");
    if (xdg && xdg[0]) snprintf(buf, sz, "%s/wind-tg/offset", xdg);
    else if (home && home[0]) snprintf(buf, sz, "%s/.local/state/wind-tg/offset", home);
    else snprintf(buf, sz, ".wind-tg-offset");
}

/* Enables offset persistence. With a NULL or empty path the default
   location under XDG_STATE_HOME (~/.local/state/wind-tg/offset) is used.
   Loads the saved offset right away. */
void wtg_state_file(const char *path) {
    if (path && path[0]) snprintf(g_state_path, sizeof g_state_path, "%s", path);
    else default_state_path(g_state_path, sizeof g_state_path);
    FILE *f = fopen(g_state_path, "r");
    if (!f) return;
    long long v = 0;
    if (fscanf(f, "%lld", &v) == 1 && v > 0) g_offset = v;
    fclose(f);
    queue_clear();
    g_last_delivered = 0;
}

void wtg_save_offset(void) {
    if (!g_state_path[0]) return;
    char tmp[1100];
    snprintf(tmp, sizeof tmp, "%s.tmp", g_state_path);
    mkdir_parents(g_state_path);
    FILE *f = fopen(tmp, "w");
    if (!f) return;
    fprintf(f, "%lld\n", g_offset);
    fclose(f);
    rename(tmp, g_state_path);
}

long long wtg_offset(void) {
    return g_offset;
}

/* Wind 4 FFI accepts C int, not long long. Use offset_str on overflow. */
int wtg_offset_int(void) {
    return g_offset > INT_MAX ? -1 : (int)g_offset;
}

void wtg_set_offset_int(int offset) {
    wtg_set_offset(offset);
}

const char *wtg_offset_str(void) {
    static char buf[32];
    snprintf(buf, sizeof buf, "%lld", g_offset);
    return buf;
}

void wtg_set_offset(long long offset) {
    g_offset = offset > 0 ? offset : 0;
    g_last_delivered = 0;
    queue_clear();
}

static void split_callback(void) {
    g_cb_action[0] = '\0';
    g_cb_payload[0] = '\0';
    const char *colon = strchr(g_cb_data, ':');
    if (!colon) {
        snprintf(g_cb_action, sizeof g_cb_action, "%s", g_cb_data);
        return;
    }
    size_t n = (size_t)(colon - g_cb_data);
    if (n >= sizeof g_cb_action) n = sizeof g_cb_action - 1;
    memcpy(g_cb_action, g_cb_data, n);
    g_cb_action[n] = '\0';
    snprintf(g_cb_payload, sizeof g_cb_payload, "%s", colon + 1);
}

const char *wtg_cb_action(void) {
    split_callback();
    return g_cb_action;
}

const char *wtg_cb_payload(void) {
    split_callback();
    return g_cb_payload;
}

/* Builds "action:payload" for wtg_kb_add. An action cannot contain ':'. */
const char *wtg_cb_make(const char *action, const char *payload) {
    static char buf[256];
    if (!action || !payload) return "";
    if (strchr(action, ':')) return "";
    snprintf(buf, sizeof buf, "%s:%s", action, payload);
    return buf;
}

int wtg_delete_webhook_pending(int drop_pending) {
    if (!g_token[0]) return 0;
    char url[512], resp[512], body[64];
    snprintf(url, sizeof url, "https://api.telegram.org/bot%s/deleteWebhook", g_token);
    snprintf(body, sizeof body, "{\"drop_pending_updates\":%s}", drop_pending ? "true" : "false");
    return run_curl(url, body, resp, sizeof resp);
}

/* ---- media groups, media editing, quotes --------------------------------
   An album is built item by item, then sent with one sendMediaGroup
   call. Local files ride as attach:// parts of the same multipart
   request. Bot API takes 2 to 10 items per album. */

typedef struct { char *s; size_t len, cap; int oom; } StrBuf;

static void sb_put(StrBuf *b, const char *frag, size_t n) {
    if (b->oom) return;
    if (b->len + n + 1 > b->cap) {
        size_t cap = b->cap ? b->cap : 512;
        while (cap < b->len + n + 1) cap *= 2;
        char *q = realloc(b->s, cap);
        if (!q) { b->oom = 1; return; }
        b->s = q;
        b->cap = cap;
    }
    memcpy(b->s + b->len, frag, n);
    b->len += n;
    b->s[b->len] = '\0';
}

static void sb_str(StrBuf *b, const char *frag) { sb_put(b, frag, strlen(frag)); }

/* Append s as a quoted JSON string. */
static void sb_json_str(StrBuf *b, const char *s) {
    sb_str(b, "\"");
    for (const unsigned char *p = (const unsigned char *)(s ? s : ""); *p; p++) {
        char tmp[8];
        switch (*p) {
            case '"':  sb_str(b, "\\\""); break;
            case '\\': sb_str(b, "\\\\"); break;
            case '\n': sb_str(b, "\\n"); break;
            case '\r': sb_str(b, "\\r"); break;
            case '\t': sb_str(b, "\\t"); break;
            default:
                if (*p < 0x20) {
                    snprintf(tmp, sizeof tmp, "\\u%04x", *p);
                    sb_str(b, tmp);
                } else {
                    sb_put(b, (const char *)p, 1);
                }
        }
    }
    sb_str(b, "\"");
}

static int media_type_ok(const char *type) {
    static const char *types[] = {
        "photo", "video", "document", "audio", "animation", NULL
    };
    if (!type) return 0;
    for (int i = 0; types[i]; i++)
        if (strcmp(type, types[i]) == 0) return 1;
    return 0;
}

#define WTG_ALBUM_MAX 10
typedef struct {
    char type[16];
    char *media;    /* file_id, URL, or local path when is_file */
    char *caption;
    int   is_file;
} AlbumItem;
static AlbumItem g_album[WTG_ALBUM_MAX];
static int g_album_len = 0;

void wtg_album_clear(void) {
    for (int i = 0; i < g_album_len; i++) {
        free(g_album[i].media);
        free(g_album[i].caption);
        g_album[i].media = g_album[i].caption = NULL;
    }
    g_album_len = 0;
}

int wtg_album_count(void) { return g_album_len; }

static int album_add(const char *type, const char *media,
                     const char *caption, int is_file) {
    if (!media_type_ok(type) || !media || !media[0]) {
        snprintf(g_last_err, sizeof g_last_err, "bad media type or empty media");
        return 0;
    }
    if (g_album_len >= WTG_ALBUM_MAX) {
        snprintf(g_last_err, sizeof g_last_err, "album holds at most 10 items");
        return 0;
    }
    AlbumItem *it = &g_album[g_album_len];
    snprintf(it->type, sizeof it->type, "%s", type);
    it->media = strdup(media);
    it->caption = caption && caption[0] ? strdup(caption) : NULL;
    it->is_file = is_file;
    if (!it->media || (caption && caption[0] && !it->caption)) {
        free(it->media);
        free(it->caption);
        it->media = it->caption = NULL;
        return 0;
    }
    g_album_len++;
    return 1;
}

int wtg_album_add(const char *type, const char *media, const char *caption) {
    return album_add(type, media, caption, 0);
}

int wtg_album_add_file(const char *type, const char *path, const char *caption) {
    return album_add(type, path, caption, 1);
}

/* {"type":..,"media":..[,"caption":..][,"parse_mode":..]} for one item.
   File items reference their multipart part as attach://fileN. */
static void sb_media_obj(StrBuf *b, const AlbumItem *it, int index) {
    sb_str(b, "{\"type\":");
    sb_json_str(b, it->type);
    sb_str(b, ",\"media\":");
    if (it->is_file) {
        char ref[32];
        snprintf(ref, sizeof ref, "\"attach://file%d\"", index);
        sb_str(b, ref);
    } else {
        sb_json_str(b, it->media);
    }
    if (it->caption) {
        sb_str(b, ",\"caption\":");
        sb_json_str(b, it->caption);
        if (g_parse_mode[0]) {
            sb_str(b, ",\"parse_mode\":");
            sb_json_str(b, g_parse_mode);
        }
    }
    sb_str(b, "}");
}

int wtg_album_send(const char *chat_id) {
    if (!id_ok(chat_id)) {
        snprintf(g_last_err, sizeof g_last_err, "id is not a number");
        return 0;
    }
    if (!g_token[0] || !chat_id) return 0;
    if (g_album_len < 2) {
        snprintf(g_last_err, sizeof g_last_err, "album needs 2 to 10 items");
        return 0;
    }
    StrBuf media = {0};
    sb_str(&media, "[");
    for (int i = 0; i < g_album_len; i++) {
        if (i) sb_str(&media, ",");
        sb_media_obj(&media, &g_album[i], i);
    }
    sb_str(&media, "]");
    if (media.oom) { free(media.s); return 0; }

    char url[512], resp[2048];
    snprintf(url, sizeof url, "https://api.telegram.org/bot%s/sendMediaGroup", g_token);
    int ok;
    int any_file = 0;
    for (int i = 0; i < g_album_len; i++) any_file |= g_album[i].is_file;
    if (!any_file) {
        StrBuf body = {0};
        sb_str(&body, "{\"chat_id\":");
        sb_str(&body, chat_id);
        sb_str(&body, ",\"media\":");
        sb_str(&body, media.s);
        sb_str(&body, "}");
        ok = !body.oom && run_curl(url, body.s, resp, sizeof resp);
        free(body.s);
    } else {
        FormPart parts[2 + WTG_ALBUM_MAX];
        char names[WTG_ALBUM_MAX][16];
        size_t n = 0;
        parts[n++] = (FormPart){"chat_id", chat_id, 0};
        parts[n++] = (FormPart){"media", media.s, 0};
        for (int i = 0; i < g_album_len; i++) {
            if (!g_album[i].is_file) continue;
            snprintf(names[i], sizeof names[i], "file%d", i);
            parts[n++] = (FormPart){names[i], g_album[i].media, 1};
        }
        ok = run_curl_parts(url, parts, n, resp, sizeof resp);
    }
    free(media.s);
    return ok;
}

static int edit_media(const char *chat_id, const char *msg_id,
                      const char *type, const char *media,
                      const char *caption, int is_file) {
    if (!id_ok(chat_id) || !id_ok(msg_id)) {
        snprintf(g_last_err, sizeof g_last_err, "id is not a number");
        return 0;
    }
    if (!g_token[0] || !chat_id || !msg_id || !media_type_ok(type) || !media)
        return 0;
    AlbumItem it = {0};
    snprintf(it.type, sizeof it.type, "%s", type);
    it.media = (char *)media;
    it.caption = (char *)(caption && caption[0] ? caption : NULL);
    it.is_file = is_file;
    StrBuf obj = {0};
    sb_media_obj(&obj, &it, 0);
    if (obj.oom) { free(obj.s); return 0; }

    char url[512], resp[1024];
    snprintf(url, sizeof url, "https://api.telegram.org/bot%s/editMessageMedia", g_token);
    int ok;
    if (!is_file) {
        StrBuf body = {0};
        sb_str(&body, "{\"chat_id\":");
        sb_str(&body, chat_id);
        sb_str(&body, ",\"message_id\":");
        sb_str(&body, msg_id);
        sb_str(&body, ",\"media\":");
        sb_str(&body, obj.s);
        sb_str(&body, "}");
        ok = !body.oom && run_curl(url, body.s, resp, sizeof resp);
        free(body.s);
    } else {
        FormPart parts[4] = {
            {"chat_id", chat_id, 0},
            {"message_id", msg_id, 0},
            {"media", obj.s, 0},
            {"file0", media, 1},
        };
        ok = run_curl_parts(url, parts, 4, resp, sizeof resp);
    }
    free(obj.s);
    return ok;
}

int wtg_edit_media(const char *chat_id, const char *msg_id,
                   const char *type, const char *media, const char *caption) {
    return edit_media(chat_id, msg_id, type, media, caption, 0);
}

int wtg_edit_media_file(const char *chat_id, const char *msg_id,
                        const char *type, const char *path, const char *caption) {
    return edit_media(chat_id, msg_id, type, path, caption, 1);
}

/* Reply quoting a part of the original message (reply_parameters.quote). */
int wtg_reply_quote(const char *chat_id, const char *msg_id,
                    const char *text, const char *quote) {
    if (!id_ok(chat_id) || !id_ok(msg_id)) {
        snprintf(g_last_err, sizeof g_last_err, "id is not a number");
        return 0;
    }
    if (!g_token[0] || !chat_id || !msg_id || !text || !quote) return 0;
    StrBuf body = {0};
    sb_str(&body, "{\"chat_id\":");
    sb_str(&body, chat_id);
    sb_str(&body, ",\"text\":");
    sb_json_str(&body, text);
    if (g_parse_mode[0]) {
        sb_str(&body, ",\"parse_mode\":");
        sb_json_str(&body, g_parse_mode);
    }
    sb_str(&body, ",\"reply_parameters\":{\"message_id\":");
    sb_str(&body, msg_id);
    sb_str(&body, ",\"quote\":");
    sb_json_str(&body, quote);
    sb_str(&body, "}}");
    char url[512], resp[1024];
    snprintf(url, sizeof url, "https://api.telegram.org/bot%s/sendMessage", g_token);
    int ok = !body.oom && run_curl(url, body.s, resp, sizeof resp);
    free(body.s);
    return ok;
}

/* forwardMessage has no quote parameter in Bot API. The quoted form is
   copyMessage with reply_parameters pointing at the source message, so
   the copy arrives attached to a quote of the original. */
int wtg_copy_quote(const char *chat_id, const char *from_chat_id,
                   const char *msg_id, const char *quote) {
    if (!id_ok(chat_id) || !id_ok(from_chat_id) || !id_ok(msg_id)) {
        snprintf(g_last_err, sizeof g_last_err, "id is not a number");
        return 0;
    }
    if (!g_token[0] || !chat_id || !from_chat_id || !msg_id || !quote) return 0;
    StrBuf body = {0};
    sb_str(&body, "{\"chat_id\":");
    sb_str(&body, chat_id);
    sb_str(&body, ",\"from_chat_id\":");
    sb_str(&body, from_chat_id);
    sb_str(&body, ",\"message_id\":");
    sb_str(&body, msg_id);
    sb_str(&body, ",\"reply_parameters\":{\"message_id\":");
    sb_str(&body, msg_id);
    sb_str(&body, ",\"chat_id\":");
    sb_str(&body, from_chat_id);
    sb_str(&body, ",\"quote\":");
    sb_json_str(&body, quote);
    sb_str(&body, "}}");
    char url[512], resp[1024];
    snprintf(url, sizeof url, "https://api.telegram.org/bot%s/copyMessage", g_token);
    int ok = !body.oom && run_curl(url, body.s, resp, sizeof resp);
    free(body.s);
    return ok;
}

/* Forward several messages at once (an album stays an album).
   msg_ids is a comma-separated list, for example "10,11,12". */
int wtg_forward_messages(const char *chat_id, const char *from_chat_id,
                         const char *msg_ids) {
    if (!id_ok(chat_id) || !id_ok(from_chat_id)) {
        snprintf(g_last_err, sizeof g_last_err, "id is not a number");
        return 0;
    }
    if (!g_token[0] || !chat_id || !from_chat_id || !msg_ids) return 0;
    StrBuf body = {0};
    sb_str(&body, "{\"chat_id\":");
    sb_str(&body, chat_id);
    sb_str(&body, ",\"from_chat_id\":");
    sb_str(&body, from_chat_id);
    sb_str(&body, ",\"message_ids\":[");
    int count = 0;
    const char *p = msg_ids;
    while (*p) {
        while (*p == ' ' || *p == ',') p++;
        if (!*p) break;
        const char *start = p;
        if (*p == '-') p++;
        while (*p >= '0' && *p <= '9') p++;
        if (p == start || (*p && *p != ',' && *p != ' ') ||
            (size_t)(p - start) > 19) {
            free(body.s);
            snprintf(g_last_err, sizeof g_last_err, "id is not a number");
            return 0;
        }
        if (count) sb_str(&body, ",");
        sb_put(&body, start, (size_t)(p - start));
        count++;
    }
    if (!count) {
        free(body.s);
        snprintf(g_last_err, sizeof g_last_err, "no message ids");
        return 0;
    }
    sb_str(&body, "]}");
    char url[512], resp[1024];
    snprintf(url, sizeof url, "https://api.telegram.org/bot%s/forwardMessages", g_token);
    int ok = !body.oom && run_curl(url, body.s, resp, sizeof resp);
    free(body.s);
    return ok;
}

/* ---- WebApp initData -----------------------------------------------------
   Telegram signs the WebApp initData query string with the bot token:
   secret = HMAC_SHA256(key="WebAppData", message=token), then
   hash = HMAC_SHA256(key=secret, message=data_check_string), where the
   check string is every field except hash, sorted by key, joined with
   newlines as key=value. Values are URL-decoded first. */

#include <openssl/core_names.h>
#include <openssl/evp.h>
#include <openssl/params.h>
#include <time.h>

static int hmac_sha256(const unsigned char *key, size_t key_len,
                       const char *msg, unsigned char out[32]) {
    EVP_MAC *mac = EVP_MAC_fetch(NULL, "HMAC", NULL);
    if (!mac) return 0;
    EVP_MAC_CTX *ctx = EVP_MAC_CTX_new(mac);
    char digest[] = "SHA256";
    OSSL_PARAM params[2];
    params[0] = OSSL_PARAM_construct_utf8_string(OSSL_MAC_PARAM_DIGEST, digest, 0);
    params[1] = OSSL_PARAM_construct_end();
    size_t out_len = 0;
    int ok = ctx &&
             EVP_MAC_init(ctx, key, key_len, params) == 1 &&
             EVP_MAC_update(ctx, (const unsigned char *)msg, strlen(msg)) == 1 &&
             EVP_MAC_final(ctx, out, &out_len, 32) == 1 && out_len == 32;
    EVP_MAC_CTX_free(ctx);
    EVP_MAC_free(mac);
    return ok;
}

static int hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* URL-decode src[0..n) into a malloc'd string, NULL on a bad escape. */
static char *url_decode(const char *src, size_t n) {
    char *out = malloc(n + 1);
    if (!out) return NULL;
    size_t j = 0;
    for (size_t i = 0; i < n; i++) {
        if (src[i] == '%') {
            if (i + 2 >= n) { free(out); return NULL; }
            int hi = hex_val(src[i + 1]), lo = hex_val(src[i + 2]);
            if (hi < 0 || lo < 0) { free(out); return NULL; }
            out[j++] = (char)(hi * 16 + lo);
            i += 2;
        } else if (src[i] == '+') {
            out[j++] = ' ';
        } else {
            out[j++] = src[i];
        }
    }
    out[j] = '\0';
    return out;
}

#define WTG_WEBAPP_MAX_FIELDS 32
typedef struct { char *key; char *value; } WebAppField;

static void webapp_fields_free(WebAppField *fields, int n) {
    for (int i = 0; i < n; i++) {
        free(fields[i].key);
        free(fields[i].value);
    }
}

static int webapp_parse(const char *init_data, WebAppField *fields) {
    int n = 0;
    const char *p = init_data;
    while (*p) {
        const char *amp = strchr(p, '&');
        size_t len = amp ? (size_t)(amp - p) : strlen(p);
        const char *eq = memchr(p, '=', len);
        if (!eq || eq == p || n >= WTG_WEBAPP_MAX_FIELDS) {
            webapp_fields_free(fields, n);
            return -1;
        }
        fields[n].key = url_decode(p, (size_t)(eq - p));
        fields[n].value = url_decode(eq + 1, len - (size_t)(eq - p) - 1);
        if (!fields[n].key || !fields[n].value) {
            free(fields[n].key);
            free(fields[n].value);
            webapp_fields_free(fields, n);
            return -1;
        }
        n++;
        p = amp ? amp + 1 : p + len;
    }
    return n;
}

static const char *webapp_get(WebAppField *fields, int n, const char *key) {
    for (int i = 0; i < n; i++)
        if (strcmp(fields[i].key, key) == 0) return fields[i].value;
    return NULL;
}

static int field_cmp(const void *a, const void *b) {
    return strcmp(((const WebAppField *)a)->key, ((const WebAppField *)b)->key);
}

/* 1 when the signature matches and, for max_age_sec > 0, auth_date is
   not older than that many seconds. The token from wtg_init is used. */
int wtg_webapp_validate(const char *init_data, int max_age_sec) {
    if (!g_token[0] || !init_data || !init_data[0]) return 0;
    WebAppField fields[WTG_WEBAPP_MAX_FIELDS];
    int n = webapp_parse(init_data, fields);
    if (n <= 0) return 0;
    const char *hash = webapp_get(fields, n, "hash");
    int ok = 0;
    if (hash && strlen(hash) == 64) {
        qsort(fields, (size_t)n, sizeof fields[0], field_cmp);
        StrBuf check = {0};
        int first = 1;
        for (int i = 0; i < n; i++) {
            if (strcmp(fields[i].key, "hash") == 0) continue;
            if (!first) sb_str(&check, "\n");
            sb_str(&check, fields[i].key);
            sb_str(&check, "=");
            sb_str(&check, fields[i].value);
            first = 0;
        }
        unsigned char secret[32], mac[32];
        if (!check.oom && check.s &&
            hmac_sha256((const unsigned char *)"WebAppData", 10, g_token, secret) &&
            hmac_sha256(secret, 32, check.s, mac)) {
            static const char hexd[] = "0123456789abcdef";
            unsigned diff = 0;
            for (int i = 0; i < 32; i++) {
                diff |= (unsigned)(hexd[mac[i] >> 4] ^ hash[i * 2]);
                diff |= (unsigned)(hexd[mac[i] & 15] ^ hash[i * 2 + 1]);
            }
            ok = diff == 0;
        }
        free(check.s);
    }
    if (ok && max_age_sec > 0) {
        const char *auth = webapp_get(fields, n, "auth_date");
        long long auth_date = auth ? strtoll(auth, NULL, 10) : 0;
        long long age = (long long)time(NULL) - auth_date;
        if (auth_date <= 0 || age < -300 || age > max_age_sec) ok = 0;
    }
    webapp_fields_free(fields, n);
    if (!ok)
        snprintf(g_last_err, sizeof g_last_err, "webapp initData check failed");
    return ok;
}

/* One decoded field of initData, "" when absent. Does not validate:
   call wtg_webapp_validate first. */
const char *wtg_webapp_field(const char *init_data, const char *key) {
    static char *buf = NULL;
    free(buf);
    buf = NULL;
    if (!init_data || !key) return "";
    WebAppField fields[WTG_WEBAPP_MAX_FIELDS];
    int n = webapp_parse(init_data, fields);
    if (n <= 0) return "";
    const char *value = webapp_get(fields, n, key);
    buf = value ? strdup(value) : NULL;
    webapp_fields_free(fields, n);
    return buf ? buf : "";
}

/* The user id from the initData user object, "" when absent. */
const char *wtg_webapp_user_id(const char *init_data) {
    static char id[64];
    id[0] = '\0';
    const char *user = wtg_webapp_field(init_data, "user");
    if (!user[0]) return id;
    char *copy = strdup(user);
    if (!copy) return id;
    JVal doc, idv;
    if (j_parse(copy, &doc) && j_obj_get(doc, "id", &idv)) {
        long long v = j_as_int(idv);
        if (v != 0) snprintf(id, sizeof id, "%lld", v);
    }
    free(copy);
    return id;
}

/* ---- webhook receiver ----------------------------------------------------
   Wind http.serve routes cannot read a request body or headers, so the
   receiver lives here. It listens on 127.0.0.1: Telegram needs public
   HTTPS, which a reverse proxy terminates before forwarding to this
   port. The secret token header is checked when a secret is given.
   One call waits for one update and fills the same getters as
   wtg_poll, so handler code does not care how the update arrived. */

#include <arpa/inet.h>
#include <netinet/in.h>
#include <strings.h>
#include <sys/socket.h>

static int g_webhook_fd = -1;
static int g_webhook_port = 0;
static char g_webhook_path[256] = {0};

void wtg_webhook_set_path(const char *path) {
    if (path && path[0] == '/' && strlen(path) < sizeof g_webhook_path)
        snprintf(g_webhook_path, sizeof g_webhook_path, "%s", path);
    else
        g_webhook_path[0] = '\0';
}

void wtg_webhook_close(void) {
    if (g_webhook_fd >= 0) close(g_webhook_fd);
    g_webhook_fd = -1;
    g_webhook_port = 0;
}

static int webhook_listen(int port) {
    if (g_webhook_fd >= 0 && g_webhook_port == port) return 1;
    wtg_webhook_close();
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return 0;
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_port = htons((unsigned short)port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(fd, (struct sockaddr *)&addr, sizeof addr) != 0 ||
        listen(fd, 16) != 0) {
        close(fd);
        snprintf(g_last_err, sizeof g_last_err, "webhook listen failed: %s",
                 strerror(errno));
        return 0;
    }
    g_webhook_fd = fd;
    g_webhook_port = port;
    return 1;
}

static int send_all_fd(int fd, const char *data, size_t len) {
    size_t sent = 0;
    while (sent < len) {
        ssize_t w = send(fd, data + sent, len - sent, MSG_NOSIGNAL);
        if (w > 0) { sent += (size_t)w; continue; }
        if (w < 0 && errno == EINTR) continue;
        return 0;
    }
    return 1;
}

static void webhook_reply(int fd, int code, const char *text) {
    char resp[160];
    int n = snprintf(resp, sizeof resp,
                     "HTTP/1.1 %d %s\r\nContent-Type: application/json\r\n"
                     "Content-Length: 2\r\nConnection: close\r\n\r\n{}",
                     code, text);
    if (n > 0) send_all_fd(fd, resp, (size_t)n);
}

/* Header value in a malloc'd string, NULL when absent. Headers end at
   the blank line; the search stays inside that block. */
static char *header_value(const char *headers, const char *name) {
    size_t name_len = strlen(name);
    const char *p = strstr(headers, "\r\n");
    if (!p) return NULL;
    p += 2;
    while (*p && strncmp(p, "\r\n", 2) != 0) {
        const char *eol = strstr(p, "\r\n");
        if (!eol) return NULL;
        if ((size_t)(eol - p) > name_len && p[name_len] == ':' &&
            strncasecmp(p, name, name_len) == 0) {
            const char *v = p + name_len + 1;
            while (v < eol && (*v == ' ' || *v == '\t')) v++;
            return strndup(v, (size_t)(eol - v));
        }
        p = eol + 2;
    }
    return NULL;
}

/* Wait up to timeout_sec for one webhook update on port.
   Returns 1 with an update ready, 0 on timeout, -1 on error.
   A request with a wrong secret or path gets 403 and the wait goes on
   until the deadline. */
int wtg_webhook_wait(int port, const char *secret, int timeout_sec) {
    if (port <= 0 || port > 65535) return -1;
    if (g_queue_head < g_queue_len) return deliver_next();
    if (!webhook_listen(port)) return -1;
    long long deadline = (long long)time(NULL) +
                         (timeout_sec > 0 ? timeout_sec : 30);
    for (;;) {
        long long left = deadline - (long long)time(NULL);
        if (left <= 0) return 0;
        struct pollfd pfd = {g_webhook_fd, POLLIN, 0};
        int r;
        do { r = poll(&pfd, 1, (int)(left * 1000)); }
        while (r < 0 && errno == EINTR);
        if (r == 0) return 0;
        if (r < 0) return -1;
        int fd = accept(g_webhook_fd, NULL, NULL);
        if (fd < 0) continue;
        struct timeval tv = {10, 0};
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);

        char *buf = NULL;
        size_t len = 0, cap = 0;
        size_t header_end = 0;
        long content_length = -1;
        int bad = 0;
        while (!bad) {
            if (len + 8192 + 1 > cap) {
                size_t ncap = cap ? cap * 2 : 16384;
                if (ncap > 1024 * 1024 + 16384) { bad = 1; break; }
                char *q = realloc(buf, ncap);
                if (!q) { bad = 1; break; }
                buf = q;
                cap = ncap;
            }
            ssize_t rd = recv(fd, buf + len, cap - len - 1, 0);
            if (rd <= 0) { bad = 1; break; }
            len += (size_t)rd;
            buf[len] = '\0';
            if (!header_end) {
                char *end = strstr(buf, "\r\n\r\n");
                if (!end) {
                    if (len > 16384) bad = 1;
                    continue;
                }
                header_end = (size_t)(end - buf) + 4;
                char *cl = header_value(buf, "Content-Length");
                content_length = cl ? strtol(cl, NULL, 10) : -1;
                free(cl);
                if (content_length < 0 || content_length > 1024 * 1024)
                    bad = 1;
            }
            if (header_end && len >= header_end + (size_t)content_length)
                break;
        }
        if (bad || !header_end) {
            webhook_reply(fd, 400, "Bad Request");
            close(fd);
            free(buf);
            continue;
        }
        char method[16] = {0}, path[512] = {0};
        sscanf(buf, "%15s %511s", method, path);
        char *given = header_value(buf, "X-Telegram-Bot-Api-Secret-Token");
        int secret_ok = !secret || !secret[0] ||
                        (given && strcmp(given, secret) == 0);
        free(given);
        int path_ok = !g_webhook_path[0] ||
                      strcmp(path, g_webhook_path) == 0;
        if (strcmp(method, "POST") != 0 || !secret_ok || !path_ok) {
            webhook_reply(fd, 403, "Forbidden");
            close(fd);
            free(buf);
            continue;
        }
        JVal upd;
        const char *body = buf + header_end;
        char *copy = strndup(body, (size_t)content_length);
        int parsed = copy && j_parse(copy, &upd) && j_is(upd, '{');
        if (!parsed || !queue_push(upd)) {
            webhook_reply(fd, 400, "Bad Request");
            close(fd);
            free(copy);
            free(buf);
            continue;
        }
        free(copy);
        free(buf);
        webhook_reply(fd, 200, "OK");
        close(fd);
        return deliver_next();
    }
}

int wtg_set_webhook_secret(const char *url, const char *secret) {
    if (!g_token[0] || !url) return 0;
    StrBuf body = {0};
    sb_str(&body, "{\"url\":");
    sb_json_str(&body, url);
    if (secret && secret[0]) {
        sb_str(&body, ",\"secret_token\":");
        sb_json_str(&body, secret);
    }
    sb_str(&body, "}");
    char req_url[512], resp[512];
    snprintf(req_url, sizeof req_url,
             "https://api.telegram.org/bot%s/setWebhook", g_token);
    int ok = !body.oom && run_curl(req_url, body.s, resp, sizeof resp);
    free(body.s);
    return ok;
}
