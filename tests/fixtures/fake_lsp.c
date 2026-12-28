/*
 * author: Walter Linhares
 * created: 2026-11-27
 * modified: 2026-12-28
 */
/*
 * A scripted language server for the client tests. It speaks Content-Length framed JSON-RPC on
 * stdio and rebuilds the document from what it receives, so a test can compare that copy with
 * the editor's buffer.
 *
 * Options: --enc=utf-8|utf-16|none  --sync=full|incremental|none  --sync-number
 *   --log=PATH      every received body, one per line
 *   --doc=PATH      the reconstructed document, rewritten after every change
 *   --ctl=PATH      a script of commands, executed and deleted when it appears:
 *                     diag SL SC EL EC SEV MESSAGE   queue a diagnostic
 *                     publish VERSION|none|cur       send the queued diagnostics
 *                     request METHOD [PARAMS-JSON]   send a request with the id "s1"
 *                     crash | delay MS | split | coalesce | exit-now
 *   --init-delay=MS delays the initialize answer
 *   --ignore-shutdown never answers shutdown
 *   --caps=LIST     features to advertise: all, or a comma list of hover definition declaration
 *                   typedef impl references completion signature format rangeformat rename
 *                   codeaction (default: hover only)
 *   --trigger=CHARS  completion trigger characters, one per character
 *   --sigtrigger=CHARS  signature help trigger characters
 *   --resp=DIR      scripted answers: a request for METHOD is answered with the content of
 *                   DIR/METHOD (slashes become underscores), re-read every time, or null
 *                   without that file. Leading lines of the file may be "#delay MS" and
 *                   "#error MESSAGE"; the rest is the result JSON, in which @URI@ stands for
 *                   the document's URI.
 */
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <yyjson.h>

typedef struct {
    char* data;
    size_t len;
    size_t cap;
} Bytes;

typedef struct {
    int32_t line;
    int32_t col;
} Pos;

static Bytes g_in;
static Bytes g_doc;
static Bytes g_queued;
static Bytes g_hold;
static char g_uri[4096];
static uint32_t g_version;
static bool g_utf16 = true;
static bool g_sync_none;
static bool g_incremental = true;
static bool g_sync_number;
static bool g_ignore_shutdown;
static bool g_split_next;
static bool g_coalesce_next;
static const char* g_enc = "utf-16";
static const char* g_log;
static const char* g_docpath;
static const char* g_ctl;
static uint32_t g_init_delay_ms;
static uint32_t g_diag_count;
static const char* g_caps;
static const char* g_trigger;
static const char* g_sigtrigger;
static const char* g_resp;

typedef struct {
    uint64_t due_ns;
    Bytes body;
    bool used;
} Delayed;

static Delayed g_delayed[16];

static void bytes_add(Bytes* b, const void* src, size_t len) {
    if (b->len + len + 1U > b->cap) {
        b->cap = (b->len + len + 1U) * 2U;
        b->data = realloc(b->data, b->cap);
        if (b->data == nullptr) {
            exit(70);
        }
    }
    memcpy(b->data + b->len, src, len);
    b->len += len;
    b->data[b->len] = 0;
}

static void write_all(const char* data, size_t len) {
    while (len > 0) {
        ssize_t n = write(STDOUT_FILENO, data, len);
        if (n <= 0) {
            exit(0);
        }
        data += n;
        len -= (size_t)n;
    }
}

static void sleep_ms(uint32_t ms) {
    struct timespec ts = {
        .tv_sec = (time_t)(ms / 1000U),
        .tv_nsec = (long)(ms % 1000U) * 1000000L,
    };
    nanosleep(&ts, nullptr);
}

static void send_body(const char* body, size_t len) {
    char head[64];
    int hn = snprintf(head, sizeof(head), "Content-Length: %zu\r\n\r\n", len);
    Bytes frame = { 0 };
    bytes_add(&frame, head, (size_t)hn);
    bytes_add(&frame, body, len);
    if (g_split_next) {
        g_split_next = false;
        size_t cut = (size_t)hn + len / 2U;
        write_all(frame.data, cut);
        sleep_ms(60);
        write_all(frame.data + cut, frame.len - cut);
    } else if (g_coalesce_next) {
        bytes_add(&g_hold, frame.data, frame.len);
        if (g_coalesce_next && g_hold.len > frame.len) {
            write_all(g_hold.data, g_hold.len);
            g_hold.len = 0;
            g_coalesce_next = false;
        }
    } else {
        write_all(frame.data, frame.len);
    }
    free(frame.data);
}

static void send_json(yyjson_mut_doc* d) {
    size_t len = 0;
    char* body = yyjson_mut_write(d, 0, &len);
    send_body(body, len);
    free(body);
    yyjson_mut_doc_free(d);
}

static void log_line(const char* body, size_t len) {
    if (g_log == nullptr) {
        return;
    }
    FILE* f = fopen(g_log, "ab");
    if (f != nullptr) {
        fwrite(body, 1, len, f);
        fputc('\n', f);
        fclose(f);
    }
}

static void write_doc(void) {
    if (g_docpath == nullptr) {
        return;
    }
    char tmp[4200];
    snprintf(tmp, sizeof(tmp), "%s.tmp", g_docpath);
    FILE* f = fopen(tmp, "wb");
    if (f == nullptr) {
        return;
    }
    fwrite(g_doc.data, 1, g_doc.len, f);
    fclose(f);
    rename(tmp, g_docpath);
}

static size_t line_start(int32_t line) {
    size_t at = 0;
    for (int32_t l = 0; l < line; l += 1) {
        const char* nl = memchr(g_doc.data + at, '\n', g_doc.len - at);
        if (nl == nullptr) {
            return g_doc.len;
        }
        at = (size_t)(nl - g_doc.data) + 1U;
    }
    return at;
}

static size_t pos_to_byte(Pos p) {
    size_t start = line_start(p.line);
    size_t end = start;
    while (end < g_doc.len && g_doc.data[end] != '\n') {
        end += 1U;
    }
    if (end > start && g_doc.data[end - 1U] == '\r' && end < g_doc.len) {
        end -= 1U;
    }
    size_t at = start;
    int32_t units = 0;
    while (at < end && units < p.col) {
        uint8_t b = (uint8_t)g_doc.data[at];
        size_t n = b < 0x80U ? 1U : (b < 0xE0U ? 2U : (b < 0xF0U ? 3U : 4U));
        int32_t u = g_utf16 ? (n == 4U ? 2 : 1) : (int32_t)n;
        units += u;
        at += n;
    }
    return at < end ? at : end;
}

static void apply_change(yyjson_val* change) {
    yyjson_val* text = yyjson_obj_get(change, "text");
    const char* s = yyjson_get_str(text);
    size_t slen = yyjson_get_len(text);
    yyjson_val* range = yyjson_obj_get(change, "range");
    if (range == nullptr) {
        g_doc.len = 0;
        bytes_add(&g_doc, s, slen);
        return;
    }
    yyjson_val* a = yyjson_obj_get(range, "start");
    yyjson_val* b = yyjson_obj_get(range, "end");
    Pos ps = { (int32_t)yyjson_get_sint(yyjson_obj_get(a, "line")),
               (int32_t)yyjson_get_sint(yyjson_obj_get(a, "character")) };
    Pos pe = { (int32_t)yyjson_get_sint(yyjson_obj_get(b, "line")),
               (int32_t)yyjson_get_sint(yyjson_obj_get(b, "character")) };
    size_t from = pos_to_byte(ps);
    size_t to = pos_to_byte(pe);
    Bytes next = { 0 };
    bytes_add(&next, g_doc.data, from);
    bytes_add(&next, s, slen);
    bytes_add(&next, g_doc.data + to, g_doc.len - to);
    free(g_doc.data);
    g_doc = next;
}

static void reply_result(yyjson_val* id, yyjson_mut_val* (*fill)(yyjson_mut_doc*)) {
    yyjson_mut_doc* d = yyjson_mut_doc_new(nullptr);
    yyjson_mut_val* root = yyjson_mut_obj(d);
    yyjson_mut_doc_set_root(d, root);
    yyjson_mut_obj_add_str(d, root, "jsonrpc", "2.0");
    yyjson_mut_obj_add_val(d, root, "id", yyjson_val_mut_copy(d, id));
    yyjson_mut_obj_add_val(d, root, "result", fill != nullptr ? fill(d) : yyjson_mut_null(d));
    send_json(d);
}

static bool has_cap(const char* name) {
    if (g_caps == nullptr) {
        return strcmp(name, "hover") == 0;
    }
    if (strcmp(g_caps, "all") == 0) {
        return true;
    }
    size_t n = strlen(name);
    for (const char* at = g_caps; *at != 0;) {
        const char* end = strchr(at, ',');
        size_t len = end != nullptr ? (size_t)(end - at) : strlen(at);
        if (len == n && strncmp(at, name, n) == 0) {
            return true;
        }
        at = end != nullptr ? end + 1 : at + len;
    }
    return false;
}

static yyjson_mut_val* chars_array(yyjson_mut_doc* d, const char* chars) {
    yyjson_mut_val* arr = yyjson_mut_arr(d);
    for (const char* c = chars; *c != 0; c += 1) {
        char one[2] = { *c, 0 };
        yyjson_mut_arr_add_strcpy(d, arr, one);
    }
    return arr;
}

static void add_feature_caps(yyjson_mut_doc* d, yyjson_mut_val* caps) {
    static const struct {
        const char* name;
        const char* key;
    } PLAIN[] = {
        { "hover", "hoverProvider" },
        { "definition", "definitionProvider" },
        { "declaration", "declarationProvider" },
        { "typedef", "typeDefinitionProvider" },
        { "impl", "implementationProvider" },
        { "references", "referencesProvider" },
        { "format", "documentFormattingProvider" },
        { "rangeformat", "documentRangeFormattingProvider" },
        { "rename", "renameProvider" },
        { "codeaction", "codeActionProvider" },
        { "inlay", "inlayHintProvider" },
        { "symbol", "documentSymbolProvider" },
    };
    for (size_t i = 0; i < sizeof(PLAIN) / sizeof(PLAIN[0]); i += 1U) {
        if (has_cap(PLAIN[i].name)) {
            yyjson_mut_obj_add_bool(d, caps, PLAIN[i].key, true);
        }
    }
    if (has_cap("completion")) {
        yyjson_mut_val* c = yyjson_mut_obj_add_obj(d, caps, "completionProvider");
        if (g_trigger != nullptr) {
            yyjson_mut_obj_add_val(d, c, "triggerCharacters", chars_array(d, g_trigger));
        }
    }
    if (has_cap("signature")) {
        yyjson_mut_val* c = yyjson_mut_obj_add_obj(d, caps, "signatureHelpProvider");
        if (g_sigtrigger != nullptr) {
            yyjson_mut_obj_add_val(d, c, "triggerCharacters", chars_array(d, g_sigtrigger));
        }
    }
    if (has_cap("semantictokens")) {
        yyjson_mut_val* sem = yyjson_mut_obj_add_obj(d, caps, "semanticTokensProvider");
        yyjson_mut_val* legend = yyjson_mut_obj_add_obj(d, sem, "legend");
        yyjson_mut_val* types = yyjson_mut_arr(d);
        yyjson_mut_obj_add_val(d, legend, "tokenTypes", types);
        static const char* const SEM_TYPES[] = {
            "keyword", "function", "variable", "string", "number", "comment", "type", "unknownType",
        };
        for (size_t i = 0; i < sizeof(SEM_TYPES) / sizeof(SEM_TYPES[0]); i += 1U) {
            yyjson_mut_arr_add_str(d, types, SEM_TYPES[i]);
        }
        yyjson_mut_obj_add_arr(d, legend, "tokenModifiers");
        yyjson_mut_obj_add_bool(d, sem, "full", true);
    }
}

static yyjson_mut_val* init_result(yyjson_mut_doc* d) {
    yyjson_mut_val* res = yyjson_mut_obj(d);
    yyjson_mut_val* caps = yyjson_mut_obj_add_obj(d, res, "capabilities");
    if (strcmp(g_enc, "none") != 0) {
        yyjson_mut_obj_add_str(d, caps, "positionEncoding", g_enc);
    }
    int64_t kind = g_sync_none ? 0 : (g_incremental ? 2 : 1);
    if (g_sync_number) {
        yyjson_mut_obj_add_sint(d, caps, "textDocumentSync", kind);
    } else {
        yyjson_mut_val* sync = yyjson_mut_obj_add_obj(d, caps, "textDocumentSync");
        yyjson_mut_obj_add_bool(d, sync, "openClose", true);
        yyjson_mut_obj_add_sint(d, sync, "change", kind);
        yyjson_mut_val* save = yyjson_mut_obj_add_obj(d, sync, "save");
        yyjson_mut_obj_add_bool(d, save, "includeText", false);
    }
    add_feature_caps(d, caps);
    yyjson_mut_val* info = yyjson_mut_obj_add_obj(d, res, "serverInfo");
    yyjson_mut_obj_add_str(d, info, "name", "fake-lsp");
    return res;
}

static uint64_t now_ns(void) {
    struct timespec ts = { 0 };
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static void replace_uri(Bytes* out, const char* text) {
    for (const char* at = text; *at != 0;) {
        if (strncmp(at, "@URI@", 5) == 0) {
            bytes_add(out, g_uri, strlen(g_uri));
            at += 5;
        } else {
            bytes_add(out, at, 1U);
            at += 1;
        }
    }
}

static void queue_delayed(uint32_t ms, const char* body, size_t len) {
    for (size_t i = 0; i < sizeof(g_delayed) / sizeof(g_delayed[0]); i += 1U) {
        if (!g_delayed[i].used) {
            g_delayed[i].used = true;
            g_delayed[i].due_ns = now_ns() + (uint64_t)ms * 1000000ULL;
            g_delayed[i].body.len = 0;
            bytes_add(&g_delayed[i].body, body, len);
            return;
        }
    }
}

static void flush_delayed(void) {
    uint64_t now = now_ns();
    for (size_t i = 0; i < sizeof(g_delayed) / sizeof(g_delayed[0]); i += 1U) {
        if (g_delayed[i].used && g_delayed[i].due_ns <= now) {
            g_delayed[i].used = false;
            send_body(g_delayed[i].body.data, g_delayed[i].body.len);
        }
    }
}

static void reply_scripted(const char* method, yyjson_val* id) {
    Bytes result = { 0 };
    uint32_t delay_ms = 0;
    char* error = nullptr;
    if (g_resp != nullptr) {
        char path[4200];
        int n = snprintf(path, sizeof(path), "%s/", g_resp);
        for (const char* c = method; *c != 0 && (size_t)n < sizeof(path) - 2U; c += 1) {
            path[n++] = *c == '/' ? '_' : *c;
        }
        path[n] = 0;
        FILE* f = fopen(path, "rb");
        if (f != nullptr) {
            Bytes raw = { 0 };
            char chunk[4096];
            size_t got = 0;
            while ((got = fread(chunk, 1, sizeof(chunk), f)) > 0) {
                bytes_add(&raw, chunk, got);
            }
            fclose(f);
            if (raw.data != nullptr) {
                char* at = raw.data;
                while (*at == '#') {
                    char* nl = strchr(at, '\n');
                    if (nl != nullptr) {
                        *nl = 0;
                    }
                    if (strncmp(at, "#delay ", 7) == 0) {
                        delay_ms = (uint32_t)strtoul(at + 7, nullptr, 10);
                    } else if (strncmp(at, "#error ", 7) == 0) {
                        error = strdup(at + 7);
                    }
                    at = nl != nullptr ? nl + 1 : at + strlen(at);
                }
                replace_uri(&result, at);
            } else {
                replace_uri(&result, "");
            }
            free(raw.data);
        }
    }
    Bytes body = { 0 };
    char head[128];
    char* idtext = yyjson_val_write(id, 0, nullptr);
    int hn = snprintf(head, sizeof(head), "{\"jsonrpc\":\"2.0\",\"id\":");
    bytes_add(&body, head, (size_t)hn);
    bytes_add(&body, idtext, strlen(idtext));
    free(idtext);
    if (error != nullptr) {
        {
            const char* lead = ",\"error\":{\"code\":-32803,\"message\":\"";
            bytes_add(&body, lead, strlen(lead));
        }
        bytes_add(&body, error, strlen(error));
        bytes_add(&body, "\"}}", 3U);
        free(error);
    } else {
        bytes_add(&body, ",\"result\":", 10U);
        if (result.len == 0) {
            bytes_add(&body, "null", 4U);
        } else {
            bytes_add(&body, result.data, result.len);
        }
        bytes_add(&body, "}", 1U);
    }
    if (delay_ms > 0) {
        queue_delayed(delay_ms, body.data, body.len);
    } else {
        send_body(body.data, body.len);
    }
    free(body.data);
    free(result.data);
}

static void handle(const char* body, size_t len) {
    log_line(body, len);
    yyjson_doc* doc = yyjson_read(body, len, 0);
    if (doc == nullptr) {
        return;
    }
    yyjson_val* root = yyjson_doc_get_root(doc);
    const char* method = yyjson_get_str(yyjson_obj_get(root, "method"));
    yyjson_val* id = yyjson_obj_get(root, "id");
    yyjson_val* params = yyjson_obj_get(root, "params");
    if (method == nullptr) {
        yyjson_doc_free(doc);
        return;
    }
    if (strcmp(method, "initialize") == 0) {
        sleep_ms(g_init_delay_ms);
        reply_result(id, init_result);
    } else if (strcmp(method, "shutdown") == 0) {
        if (!g_ignore_shutdown) {
            reply_result(id, nullptr);
        }
    } else if (strcmp(method, "exit") == 0) {
        exit(0);
    } else if (strcmp(method, "textDocument/didOpen") == 0) {
        yyjson_val* td = yyjson_obj_get(params, "textDocument");
        const char* uri = yyjson_get_str(yyjson_obj_get(td, "uri"));
        snprintf(g_uri, sizeof(g_uri), "%s", uri != nullptr ? uri : "");
        g_version = (uint32_t)yyjson_get_uint(yyjson_obj_get(td, "version"));
        yyjson_val* text = yyjson_obj_get(td, "text");
        g_doc.len = 0;
        bytes_add(&g_doc, yyjson_get_str(text), yyjson_get_len(text));
        write_doc();
    } else if (strcmp(method, "textDocument/didChange") == 0) {
        yyjson_val* td = yyjson_obj_get(params, "textDocument");
        g_version = (uint32_t)yyjson_get_uint(yyjson_obj_get(td, "version"));
        yyjson_val* changes = yyjson_obj_get(params, "contentChanges");
        size_t i = 0;
        size_t max = 0;
        yyjson_val* item = nullptr;
        yyjson_arr_foreach(changes, i, max, item) {
            apply_change(item);
        }
        write_doc();
    } else if (strcmp(method, "textDocument/didClose") == 0) {
        g_uri[0] = 0;
    } else if (id != nullptr) {
        reply_scripted(method, id);
    }
    yyjson_doc_free(doc);
}

static void drain_input(void) {
    for (;;) {
        char* sep = strstr(g_in.data != nullptr ? g_in.data : "", "\r\n\r\n");
        if (sep == nullptr) {
            return;
        }
        const char* cl = strstr(g_in.data, "Content-Length:");
        if (cl == nullptr) {
            exit(71);
        }
        size_t want = (size_t)strtoull(cl + 15, nullptr, 10);
        size_t head = (size_t)(sep - g_in.data) + 4U;
        if (g_in.len < head + want) {
            return;
        }
        handle(g_in.data + head, want);
        memmove(g_in.data, g_in.data + head + want, g_in.len - head - want);
        g_in.len -= head + want;
        g_in.data[g_in.len] = 0;
    }
}

static void send_diagnostics(const char* version) {
    yyjson_mut_doc* d = yyjson_mut_doc_new(nullptr);
    yyjson_mut_val* root = yyjson_mut_obj(d);
    yyjson_mut_doc_set_root(d, root);
    yyjson_mut_obj_add_str(d, root, "jsonrpc", "2.0");
    yyjson_mut_obj_add_str(d, root, "method", "textDocument/publishDiagnostics");
    yyjson_mut_val* p = yyjson_mut_obj_add_obj(d, root, "params");
    yyjson_mut_obj_add_str(d, p, "uri", g_uri);
    if (strcmp(version, "cur") == 0) {
        yyjson_mut_obj_add_uint(d, p, "version", g_version);
    } else if (strcmp(version, "none") != 0) {
        yyjson_mut_obj_add_uint(d, p, "version", strtoull(version, nullptr, 10));
    }
    yyjson_doc* list = yyjson_read(
        g_queued.data != nullptr ? g_queued.data : "[]", g_queued.len > 0 ? g_queued.len : 2U, 0
    );
    yyjson_mut_obj_add_val(d, p, "diagnostics", yyjson_val_mut_copy(d, yyjson_doc_get_root(list)));
    yyjson_doc_free(list);
    g_queued.len = 0;
    g_diag_count = 0;
    send_json(d);
}

static void queue_diag(char* rest) {
    int32_t sl = 0;
    int32_t sc = 0;
    int32_t el = 0;
    int32_t ec = 0;
    int32_t sev = 1;
    int used = 0;
    if (sscanf(rest, "%d %d %d %d %d %n", &sl, &sc, &el, &ec, &sev, &used) < 5) {
        return;
    }
    char item[2048];
    int n = snprintf(
        item, sizeof(item),
        "{\"range\":{\"start\":{\"line\":%d,\"character\":%d},\"end\":{\"line\":%d,"
        "\"character\":%d}},\"severity\":%d,\"message\":\"%s\"}",
        sl, sc, el, ec, sev, rest + used
    );
    if (g_diag_count == 0) {
        bytes_add(&g_queued, "[", 1);
    } else {
        bytes_add(&g_queued, ",", 1);
    }
    bytes_add(&g_queued, item, (size_t)n);
    g_diag_count += 1U;
}

static void run_command(char* line) {
    char* rest = strchr(line, ' ');
    if (rest != nullptr) {
        *rest = 0;
        rest += 1;
    } else {
        rest = line + strlen(line);
    }
    if (strcmp(line, "diag") == 0) {
        queue_diag(rest);
    } else if (strcmp(line, "publish") == 0) {
        if (g_diag_count == 0) {
            bytes_add(&g_queued, "[", 1);
        }
        bytes_add(&g_queued, "]", 1);
        g_diag_count = 0;
        send_diagnostics(rest);
    } else if (strcmp(line, "request") == 0) {
        char* params = strchr(rest, ' ');
        if (params != nullptr) {
            *params = 0;
            params += 1;
        }
        char body[4096];
        int n = snprintf(
            body, sizeof(body),
            "{\"jsonrpc\":\"2.0\",\"id\":\"s1\",\"method\":\"%s\",\"params\":%s}", rest,
            params != nullptr ? params : "null"
        );
        send_body(body, (size_t)n);
    } else if (strcmp(line, "crash") == 0) {
        _exit(3);
    } else if (strcmp(line, "exit-now") == 0) {
        exit(0);
    } else if (strcmp(line, "delay") == 0) {
        sleep_ms((uint32_t)strtoul(rest, nullptr, 10));
    } else if (strcmp(line, "split") == 0) {
        g_split_next = true;
    } else if (strcmp(line, "coalesce") == 0) {
        g_coalesce_next = true;
    }
}

static void run_control(void) {
    if (g_ctl == nullptr) {
        return;
    }
    FILE* f = fopen(g_ctl, "rb");
    if (f == nullptr) {
        return;
    }
    char line[4096];
    Bytes lines = { 0 };
    while (fgets(line, sizeof(line), f) != nullptr) {
        bytes_add(&lines, line, strlen(line));
    }
    fclose(f);
    unlink(g_ctl);
    char* at = lines.data;
    while (at != nullptr && *at != 0) {
        char* nl = strchr(at, '\n');
        if (nl != nullptr) {
            *nl = 0;
        }
        run_command(at);
        at = nl != nullptr ? nl + 1 : nullptr;
    }
    free(lines.data);
}

static bool option(const char* arg, const char* name, const char** value) {
    size_t n = strlen(name);
    if (strncmp(arg, name, n) == 0 && arg[n] == '=') {
        *value = arg + n + 1;
        return true;
    }
    return false;
}

int main(int argc, char** argv) {
    for (int i = 1; i < argc; i += 1) {
        const char* v = nullptr;
        if (option(argv[i], "--enc", &v)) {
            g_enc = v;
            g_utf16 = strcmp(v, "utf-8") != 0;
        } else if (option(argv[i], "--sync", &v)) {
            g_sync_none = strcmp(v, "none") == 0;
            g_incremental = strcmp(v, "incremental") == 0;
        } else if (option(argv[i], "--log", &v)) {
            g_log = v;
        } else if (option(argv[i], "--doc", &v)) {
            g_docpath = v;
        } else if (option(argv[i], "--ctl", &v)) {
            g_ctl = v;
        } else if (option(argv[i], "--init-delay", &v)) {
            g_init_delay_ms = (uint32_t)strtoul(v, nullptr, 10);
        } else if (option(argv[i], "--caps", &v)) {
            g_caps = v;
        } else if (option(argv[i], "--trigger", &v)) {
            g_trigger = v;
        } else if (option(argv[i], "--sigtrigger", &v)) {
            g_sigtrigger = v;
        } else if (option(argv[i], "--resp", &v)) {
            g_resp = v;
        } else if (strcmp(argv[i], "--sync-number") == 0) {
            g_sync_number = true;
        } else if (strcmp(argv[i], "--ignore-shutdown") == 0) {
            g_ignore_shutdown = true;
        }
    }
    for (;;) {
        struct pollfd pfd = { .fd = STDIN_FILENO, .events = POLLIN, .revents = 0 };
        int ready = poll(&pfd, 1, 10);
        if (ready > 0) {
            char buf[65536];
            ssize_t n = read(STDIN_FILENO, buf, sizeof(buf));
            if (n <= 0) {
                return 0;
            }
            bytes_add(&g_in, buf, (size_t)n);
            drain_input();
        }
        run_control();
        flush_delayed();
    }
}
