#include "wind_tg.h"
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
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

void wtg_save_offset(void);

static void sh_escape(const char *src, char *dst, size_t dst_sz) {
    size_t j = 0;
    for (size_t i = 0; src && src[i] && j + 5 < dst_sz; i++) {
        if (src[i] == '\'') {
            memcpy(dst + j, "'\\''", 4);
            j += 4;
        } else {
            dst[j++] = src[i];
        }
    }
    dst[j] = '\0';
}

static int exec_curl(const char *url, const char *post_json, char *out, size_t out_sz, int *status) {
    char cmd[16384], ebody[8192];
    *status = 0;
    if (post_json) {
        sh_escape(post_json, ebody, sizeof ebody);
        snprintf(cmd, sizeof cmd,
                 "curl -sS --max-time 35 -X POST -H 'Content-Type: application/json' -d '%s' '%s'",
                 ebody, url);
    } else {
        snprintf(cmd, sizeof cmd, "curl -sS --max-time 35 '%s'", url);
    }
    FILE *fp = popen(cmd, "r");
    if (!fp) return 0;
    size_t n = 0;
    while (n + 1 < out_sz) {
        size_t r = fread(out + n, 1, out_sz - 1 - n, fp);
        if (r == 0) break;
        n += r;
    }
    out[n] = '\0';
    int rc = pclose(fp);
    if (rc >= 0 && WIFEXITED(rc)) *status = WEXITSTATUS(rc);
    else *status = -1;
    return *status == 0;
}

/* Retries 429 throttling and connection failures with a backoff. A
   successful response is returned on the first attempt. */
static int run_curl(const char *url, const char *post_json, char *out, size_t out_sz) {
    for (int attempt = 0;; attempt++) {
        int status = 0;
        out[0] = '\0';
        int ok = exec_curl(url, post_json, out, out_sz, &status);
        int error_code = ok ? (int)json_int(out, "error_code") : 0;
        if (ok && error_code == 0 && !strstr(out, "\"ok\":false")) {
            g_last_err[0] = '\0';
            return 1;
        }

        char desc[480];
        if (json_str(out, "description", desc, sizeof desc) && desc[0])
            snprintf(g_last_err, sizeof g_last_err, "%s", desc);
        else if (!ok)
            snprintf(g_last_err, sizeof g_last_err, "curl exited with %d", status);

        int retry_after = (int)json_int(out, "retry_after");
        int retryable = error_code == 429 ||
                        status == 6 || status == 7 || status == 28 ||
                        status == 52 || status == 56;
        if (!retryable || attempt >= g_retries) return 0;

        int wait = retry_after > 0 ? retry_after : (1 << attempt);
        if (wait > 60) wait = 60;
        sleep((unsigned)wait);
    }
}

static int run_curl_file(const char *url, const char *field, const char *chat_id,
                         const char *path, const char *caption, char *out, size_t out_sz) {
    char cmd[8192], ep[2048], ecap[2048];
    sh_escape(path, ep, sizeof ep);
    if (caption && caption[0]) {
        sh_escape(caption, ecap, sizeof ecap);
        snprintf(cmd, sizeof cmd,
                 "curl -sS --max-time 60 -F 'chat_id=%s' -F '%s=@%s' -F 'caption=%s' '%s'",
                 chat_id, field, ep, ecap, url);
    } else {
        snprintf(cmd, sizeof cmd,
                 "curl -sS --max-time 60 -F 'chat_id=%s' -F '%s=@%s' '%s'",
                 chat_id, field, ep, url);
    }
    FILE *fp = popen(cmd, "r");
    if (!fp) return 0;
    size_t n = 0;
    while (n + 1 < out_sz) {
        size_t r = fread(out + n, 1, out_sz - 1 - n, fp);
        if (r == 0) break;
        n += r;
    }
    out[n] = '\0';
    int rc = pclose(fp);
    int ok = (rc >= 0 && WIFEXITED(rc) && WEXITSTATUS(rc) == 0) ? 1 : 0;
    if (ok && strstr(out, "\"ok\":false")) {
        char desc[512];
        if (json_str(out, "description", desc, sizeof desc))
            snprintf(g_last_err, sizeof g_last_err, "%s", desc);
        return 0;
    }
    if (ok) g_last_err[0] = '\0';
    return ok;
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

static int json_str(const char *json, const char *key, char *out, size_t out_sz) {
    char pat[128];
    snprintf(pat, sizeof pat, "\"%s\":\"", key);
    const char *p = strstr(json, pat);
    if (!p) return 0;
    p += strlen(pat);
    size_t i = 0;
    while (*p && *p != '"' && i + 1 < out_sz) {
        if (*p == '\\' && p[1]) {
            p++;
            if (*p == 'n') out[i++] = '\n';
            else out[i++] = *p;
            p++;
        } else {
            out[i++] = *p++;
        }
    }
    out[i] = '\0';
    return 1;
}

static long long json_int(const char *json, const char *key) {
    char pat[128];
    snprintf(pat, sizeof pat, "\"%s\":", key);
    const char *p = strstr(json, pat);
    if (!p) return 0;
    p += strlen(pat);
    return strtoll(p, NULL, 10);
}

void wtg_init(const char *token) {
    if (token) snprintf(g_token, sizeof g_token, "%s", token);
}

void wtg_set_parse_mode(const char *mode) {
    if (mode) snprintf(g_parse_mode, sizeof g_parse_mode, "%s", mode);
    else g_parse_mode[0] = '\0';
}

int wtg_poll(int timeout_sec) {
    if (!g_token[0]) return 0;
    char url[512];
    snprintf(url, sizeof url,
             "https://api.telegram.org/bot%s/getUpdates?limit=1&timeout=%d&offset=%lld",
             g_token, timeout_sec > 0 ? timeout_sec : 10, g_offset);
    static char resp[65536];
    if (!run_curl(url, NULL, resp, sizeof resp)) return 0;
    long long uid = json_int(resp, "update_id");
    if (uid <= 0) return 0;
    g_offset = uid + 1;
    if (g_state_path[0]) wtg_save_offset();

    const char *cb = strstr(resp, "\"callback_query\":");
    g_is_cb = cb ? 1 : 0;
    if (cb) {
        json_str(cb, "id", g_cb_id, sizeof g_cb_id);
        json_str(cb, "data", g_cb_data, sizeof g_cb_data);
    } else {
        g_cb_id[0] = '\0';
        g_cb_data[0] = '\0';
    }

    const char *chat = strstr(resp, "\"chat\":");
    long long cid = chat ? json_int(chat, "id") : 0;
    snprintf(g_chat_id, sizeof g_chat_id, "%lld", cid);

    const char *from = strstr(resp, "\"from\":");
    long long fid = from ? json_int(from, "id") : 0;
    snprintf(g_user_id, sizeof g_user_id, "%lld", fid);

    long long mid = json_int(resp, "message_id");
    snprintf(g_msg_id, sizeof g_msg_id, "%lld", mid);

    if (!json_str(resp, "text", g_text, sizeof g_text)) g_text[0] = '\0';
    if (!json_str(resp, "username", g_user, sizeof g_user)) g_user[0] = '\0';
    if (!json_str(resp, "first_name", g_first_name, sizeof g_first_name)) g_first_name[0] = '\0';
    if (!chat || !json_str(chat, "type", g_chat_type, sizeof g_chat_type)) g_chat_type[0] = '\0';
    if (!json_str(resp, "file_id", g_file_id, sizeof g_file_id)) g_file_id[0] = '\0';

    const char *iq = strstr(resp, "\"inline_query\":");
    g_is_inline = iq ? 1 : 0;
    if (iq) {
        json_str(iq, "id", g_inline_id, sizeof g_inline_id);
        json_str(iq, "query", g_inline_q, sizeof g_inline_q);
    } else {
        g_inline_id[0] = '\0';
        g_inline_q[0] = '\0';
    }

    const char *pq = strstr(resp, "\"pre_checkout_query\":");
    g_is_pre = pq ? 1 : 0;
    if (pq) json_str(pq, "id", g_pre_id, sizeof g_pre_id);
    else g_pre_id[0] = '\0';

    return (cid != 0 || g_is_inline || g_is_pre) ? 1 : 0;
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
    if (!g_token[0] || !chat_id || !msg_id || !text) return 0;
    char esc[4096], url[512], body[4608], resp[1024];
    json_escape(text, esc, sizeof esc);
    snprintf(url, sizeof url, "https://api.telegram.org/bot%s/sendMessage", g_token);
    snprintf(body, sizeof body, "{\"chat_id\":%s,\"reply_to_message_id\":%s,\"text\":\"%s\"}",
             chat_id, msg_id, esc);
    return run_curl(url, body, resp, sizeof resp);
}

int wtg_edit(const char *chat_id, const char *msg_id, const char *text) {
    if (!g_token[0] || !chat_id || !msg_id || !text) return 0;
    char esc[4096], url[512], body[4608], resp[1024];
    json_escape(text, esc, sizeof esc);
    snprintf(url, sizeof url, "https://api.telegram.org/bot%s/editMessageText", g_token);
    snprintf(body, sizeof body, "{\"chat_id\":%s,\"message_id\":%s,\"text\":\"%s\"}", chat_id, msg_id, esc);
    return run_curl(url, body, resp, sizeof resp);
}

int wtg_edit_caption(const char *chat_id, const char *msg_id, const char *caption) {
    if (!g_token[0] || !chat_id || !msg_id || !caption) return 0;
    char esc[2048], url[512], body[2560], resp[1024];
    json_escape(caption, esc, sizeof esc);
    snprintf(url, sizeof url, "https://api.telegram.org/bot%s/editMessageCaption", g_token);
    snprintf(body, sizeof body, "{\"chat_id\":%s,\"message_id\":%s,\"caption\":\"%s\"}", chat_id, msg_id, esc);
    return run_curl(url, body, resp, sizeof resp);
}

int wtg_edit_kb(const char *chat_id, const char *msg_id) {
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
    if (!g_token[0] || !chat_id || !msg_id) return 0;
    char url[512], body[256], resp[512];
    snprintf(url, sizeof url, "https://api.telegram.org/bot%s/deleteMessage", g_token);
    snprintf(body, sizeof body, "{\"chat_id\":%s,\"message_id\":%s}", chat_id, msg_id);
    return run_curl(url, body, resp, sizeof resp);
}

int wtg_forward(const char *chat_id, const char *from_chat_id, const char *msg_id) {
    if (!g_token[0] || !chat_id || !from_chat_id || !msg_id) return 0;
    char url[512], body[512], resp[512];
    snprintf(url, sizeof url, "https://api.telegram.org/bot%s/forwardMessage", g_token);
    snprintf(body, sizeof body, "{\"chat_id\":%s,\"from_chat_id\":%s,\"message_id\":%s}",
             chat_id, from_chat_id, msg_id);
    return run_curl(url, body, resp, sizeof resp);
}

int wtg_pin(const char *chat_id, const char *msg_id) {
    if (!g_token[0] || !chat_id || !msg_id) return 0;
    char url[512], body[256], resp[512];
    snprintf(url, sizeof url, "https://api.telegram.org/bot%s/pinChatMessage", g_token);
    snprintf(body, sizeof body, "{\"chat_id\":%s,\"message_id\":%s}", chat_id, msg_id);
    return run_curl(url, body, resp, sizeof resp);
}

int wtg_unpin(const char *chat_id, const char *msg_id) {
    if (!g_token[0] || !chat_id || !msg_id) return 0;
    char url[512], body[256], resp[512];
    snprintf(url, sizeof url, "https://api.telegram.org/bot%s/unpinChatMessage", g_token);
    snprintf(body, sizeof body, "{\"chat_id\":%s,\"message_id\":%s}", chat_id, msg_id);
    return run_curl(url, body, resp, sizeof resp);
}

int wtg_action(const char *chat_id, const char *action) {
    if (!g_token[0] || !chat_id || !action) return 0;
    char esc[128], url[512], body[512], resp[512];
    json_escape(action, esc, sizeof esc);
    snprintf(url, sizeof url, "https://api.telegram.org/bot%s/sendChatAction", g_token);
    snprintf(body, sizeof body, "{\"chat_id\":%s,\"action\":\"%s\"}", chat_id, esc);
    return run_curl(url, body, resp, sizeof resp);
}

static int send_media_url(const char *method, const char *field, const char *chat_id,
                          const char *media, const char *caption) {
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
    return send_media_url("sendPhoto", "photo", chat_id, photo, caption);
}
int wtg_send_photo_file(const char *chat_id, const char *path, const char *caption) {
    if (!g_token[0] || !chat_id || !path) return 0;
    char url[512], resp[1024];
    snprintf(url, sizeof url, "https://api.telegram.org/bot%s/sendPhoto", g_token);
    return run_curl_file(url, "photo", chat_id, path, caption, resp, sizeof resp);
}
int wtg_send_document(const char *chat_id, const char *doc, const char *caption) {
    return send_media_url("sendDocument", "document", chat_id, doc, caption);
}
int wtg_send_document_file(const char *chat_id, const char *path, const char *caption) {
    if (!g_token[0] || !chat_id || !path) return 0;
    char url[512], resp[1024];
    snprintf(url, sizeof url, "https://api.telegram.org/bot%s/sendDocument", g_token);
    return run_curl_file(url, "document", chat_id, path, caption, resp, sizeof resp);
}
int wtg_send_audio(const char *chat_id, const char *audio, const char *caption) {
    return send_media_url("sendAudio", "audio", chat_id, audio, caption);
}
int wtg_send_audio_file(const char *chat_id, const char *path, const char *caption) {
    if (!g_token[0] || !chat_id || !path) return 0;
    char url[512], resp[1024];
    snprintf(url, sizeof url, "https://api.telegram.org/bot%s/sendAudio", g_token);
    return run_curl_file(url, "audio", chat_id, path, caption, resp, sizeof resp);
}
int wtg_send_video(const char *chat_id, const char *video, const char *caption) {
    return send_media_url("sendVideo", "video", chat_id, video, caption);
}
int wtg_send_video_file(const char *chat_id, const char *path, const char *caption) {
    if (!g_token[0] || !chat_id || !path) return 0;
    char url[512], resp[1024];
    snprintf(url, sizeof url, "https://api.telegram.org/bot%s/sendVideo", g_token);
    return run_curl_file(url, "video", chat_id, path, caption, resp, sizeof resp);
}
int wtg_send_voice(const char *chat_id, const char *voice, const char *caption) {
    return send_media_url("sendVoice", "voice", chat_id, voice, caption);
}
int wtg_send_voice_file(const char *chat_id, const char *path, const char *caption) {
    if (!g_token[0] || !chat_id || !path) return 0;
    char url[512], resp[1024];
    snprintf(url, sizeof url, "https://api.telegram.org/bot%s/sendVoice", g_token);
    return run_curl_file(url, "voice", chat_id, path, caption, resp, sizeof resp);
}
int wtg_send_sticker(const char *chat_id, const char *sticker) {
    return send_media_url("sendSticker", "sticker", chat_id, sticker, NULL);
}

int wtg_copy_message(const char *chat_id, const char *from_chat_id, const char *msg_id) {
    if (!g_token[0] || !chat_id || !from_chat_id || !msg_id) return 0;
    char url[512], body[512], resp[512];
    snprintf(url, sizeof url, "https://api.telegram.org/bot%s/copyMessage", g_token);
    snprintf(body, sizeof body, "{\"chat_id\":%s,\"from_chat_id\":%s,\"message_id\":%s}",
             chat_id, from_chat_id, msg_id);
    return run_curl(url, body, resp, sizeof resp);
}

int wtg_send_location(const char *chat_id, double lat, double lon) {
    if (!g_token[0] || !chat_id) return 0;
    char url[512], body[256], resp[512];
    snprintf(url, sizeof url, "https://api.telegram.org/bot%s/sendLocation", g_token);
    snprintf(body, sizeof body, "{\"chat_id\":%s,\"latitude\":%f,\"longitude\":%f}", chat_id, lat, lon);
    return run_curl(url, body, resp, sizeof resp);
}

int wtg_send_poll(const char *chat_id, const char *question, const char *opt1, const char *opt2) {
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
    if (!g_token[0] || !chat_id || !user_id) return 0;
    char url[512], body[256], resp[512];
    snprintf(url, sizeof url, "https://api.telegram.org/bot%s/banChatMember", g_token);
    snprintf(body, sizeof body, "{\"chat_id\":%s,\"user_id\":%s}", chat_id, user_id);
    return run_curl(url, body, resp, sizeof resp);
}

int wtg_unban(const char *chat_id, const char *user_id) {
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
    if (!g_token[0] || !chat_id) return 0;
    char ee[32], url[512], body[256], resp[512];
    json_escape(emoji ? emoji : "", ee, sizeof ee);
    snprintf(url, sizeof url, "https://api.telegram.org/bot%s/sendDice", g_token);
    if (ee[0]) snprintf(body, sizeof body, "{\"chat_id\":%s,\"emoji\":\"%s\"}", chat_id, ee);
    else snprintf(body, sizeof body, "{\"chat_id\":%s}", chat_id);
    return run_curl(url, body, resp, sizeof resp);
}

int wtg_send_contact(const char *chat_id, const char *phone, const char *first_name) {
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
    if (!g_token[0] || !chat_id) return 0;
    char url[512], body[128], resp[512];
    snprintf(url, sizeof url, "https://api.telegram.org/bot%s/leaveChat", g_token);
    snprintf(body, sizeof body, "{\"chat_id\":%s}", chat_id);
    return run_curl(url, body, resp, sizeof resp);
}

int wtg_set_chat_title(const char *chat_id, const char *title) {
    if (!g_token[0] || !chat_id || !title) return 0;
    char et[256], url[512], body[512], resp[512];
    json_escape(title, et, sizeof et);
    snprintf(url, sizeof url, "https://api.telegram.org/bot%s/setChatTitle", g_token);
    snprintf(body, sizeof body, "{\"chat_id\":%s,\"title\":\"%s\"}", chat_id, et);
    return run_curl(url, body, resp, sizeof resp);
}

int wtg_set_chat_description(const char *chat_id, const char *desc) {
    if (!g_token[0] || !chat_id || !desc) return 0;
    char ed[512], url[512], body[768], resp[512];
    json_escape(desc, ed, sizeof ed);
    snprintf(url, sizeof url, "https://api.telegram.org/bot%s/setChatDescription", g_token);
    snprintf(body, sizeof body, "{\"chat_id\":%s,\"description\":\"%s\"}", chat_id, ed);
    return run_curl(url, body, resp, sizeof resp);
}

int wtg_get_chat_member_count(const char *chat_id) {
    if (!g_token[0] || !chat_id) return 0;
    char url[512], body[128], resp[512];
    snprintf(url, sizeof url, "https://api.telegram.org/bot%s/getChatMemberCount", g_token);
    snprintf(body, sizeof body, "{\"chat_id\":%s}", chat_id);
    if (!run_curl(url, body, resp, sizeof resp)) return 0;
    return (int)json_int(resp, "result");
}

int wtg_restrict_user(const char *chat_id, const char *user_id, int can_send) {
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
    char url[512], resp[1024], fpath[512], cmd[2048];
    snprintf(url, sizeof url, "https://api.telegram.org/bot%s/getFile?file_id=%s", g_token, file_id);
    if (!run_curl(url, NULL, resp, sizeof resp)) return 0;
    if (!json_str(resp, "file_path", fpath, sizeof fpath)) return 0;
    snprintf(cmd, sizeof cmd, "curl -sS --max-time 60 -o '%s' 'https://api.telegram.org/file/bot%s/%s'",
             save_path, g_token, fpath);
    return system(cmd) == 0 ? 1 : 0;
}

int wtg_react(const char *chat_id, const char *msg_id, const char *emoji) {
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
    if (!g_token[0] || !chat_id || !name) return 0;
    char en[256], url[512], body[512], resp[512];
    json_escape(name, en, sizeof en);
    snprintf(url, sizeof url, "https://api.telegram.org/bot%s/createForumTopic", g_token);
    snprintf(body, sizeof body, "{\"chat_id\":%s,\"name\":\"%s\"}", chat_id, en);
    if (!run_curl(url, body, resp, sizeof resp)) return 0;
    return (int)json_int(resp, "message_thread_id");
}

int wtg_send_topic(const char *chat_id, const char *thread_id, const char *text) {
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
    char et[256], ex[2048], url[512], body[4096], resp[512];
    json_escape(title, et, sizeof et);
    json_escape(text, ex, sizeof ex);
    snprintf(url, sizeof url, "https://api.telegram.org/bot%s/answerInlineQuery", g_token);
    snprintf(body, sizeof body,
             "{\"inline_query_id\":\"%s\",\"results\":[{\"type\":\"article\",\"id\":\"1\",\"title\":\"%s\",\"input_message_content\":{\"message_text\":\"%s\"}}]}",
             g_inline_id, et, ex);
    return run_curl(url, body, resp, sizeof resp);
}

int wtg_send_invoice(const char *chat_id, const char *title, const char *desc,
                     const char *payload, const char *provider_token,
                     const char *currency, int amount_cents) {
    if (!g_token[0] || !chat_id || !title || !desc || !payload || !provider_token || !currency) return 0;
    char et[256], ed[512], ep[256], url[512], body[2048], resp[512];
    json_escape(title, et, sizeof et);
    json_escape(desc, ed, sizeof ed);
    json_escape(payload, ep, sizeof ep);
    snprintf(url, sizeof url, "https://api.telegram.org/bot%s/sendInvoice", g_token);
    snprintf(body, sizeof body,
             "{\"chat_id\":%s,\"title\":\"%s\",\"description\":\"%s\",\"payload\":\"%s\",\"provider_token\":\"%s\",\"currency\":\"%s\",\"prices\":[{\"label\":\"%s\",\"amount\":%d}]}",
             chat_id, et, ed, ep, provider_token, currency, et, amount_cents);
    return run_curl(url, body, resp, sizeof resp);
}

int wtg_answer_pre_checkout(int ok) {
    if (!g_token[0] || !g_pre_id[0]) return 0;
    char url[512], body[256], resp[512];
    snprintf(url, sizeof url, "https://api.telegram.org/bot%s/answerPreCheckoutQuery", g_token);
    snprintf(body, sizeof body, "{\"pre_checkout_query_id\":\"%s\",\"ok\":%s}", g_pre_id, ok ? "true" : "false");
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
    return send_media_url("sendAnimation", "animation", chat_id, anim, caption);
}

int wtg_send_video_note(const char *chat_id, const char *video_note) {
    return send_media_url("sendVideoNote", "video_note", chat_id, video_note, NULL);
}

int wtg_stop_poll(const char *chat_id, const char *msg_id) {
    if (!g_token[0] || !chat_id || !msg_id) return 0;
    char url[512], body[256], resp[1024];
    snprintf(url, sizeof url, "https://api.telegram.org/bot%s/stopPoll", g_token);
    snprintf(body, sizeof body, "{\"chat_id\":%s,\"message_id\":%s}", chat_id, msg_id);
    return run_curl(url, body, resp, sizeof resp);
}

int wtg_delete_reactions(const char *chat_id, const char *msg_id) {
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
    char esc[512], url[512], body[1024], resp[512];
    json_escape(text ? text : "", esc, sizeof esc);
    snprintf(url, sizeof url, "https://api.telegram.org/bot%s/answerCallbackQuery", g_token);
    snprintf(body, sizeof body, "{\"callback_query_id\":\"%s\",\"text\":\"%s\"}", g_cb_id, esc);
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
    char url[512];
    snprintf(url, sizeof url,
             "https://api.telegram.org/bot%s/getUpdates?limit=100&timeout=0&offset=%lld",
             g_token, g_offset);
    static char resp[65536];
    if (!run_curl(url, NULL, resp, sizeof resp)) return 0;
    int count = 0;
    const char *p = resp;
    while ((p = strstr(p, "\"update_id\":")) != NULL) {
        count++;
        p += 12;
    }
    return count;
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
