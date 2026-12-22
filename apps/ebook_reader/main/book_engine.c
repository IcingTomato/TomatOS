// TomatOS Native E-Book Engine: EPUB (streaming ZIP + ROM miniz tinfl), MOBI/PRC (PalmDOC LZ77), TXT/MD
// Streams arbitrarily large EPUBs (8000+ ZIP entries, 7+ MB XHTML chapters, Simplified & Traditional Chinese)
// directly into 2 MB PSRAM using only ~50 KB decompression scratch RAM.

#include "book_engine.h"
#include "byok_bsp.h"

#include <ctype.h>
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "cJSON.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "miniz.h"

static const char *TAG = "book_engine";

#define CHUNK_BYTES_VIRTUAL   (64 * 1024)
#define MAX_ZIP_TEXT_ENTRIES  2048
#define MAX_META_EXTRACT      (960 * 1024)
#define MAX_PLAIN_CHAPTER     (1150 * 1024)
#define MAX_MANIFEST_ITEMS    2048

// ---------- Endian & PSRAM Helpers ----------

static inline uint16_t rd_u16le(const uint8_t *p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}
static inline uint32_t rd_u32le(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static inline uint16_t rd_u16be(const uint8_t *p) {
    return ((uint16_t)p[0] << 8) | (uint16_t)p[1];
}
static inline uint32_t rd_u32be(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static void *psram_malloc(size_t sz) {
    void *p = heap_caps_malloc(sz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return p ? p : malloc(sz);
}

static void *psram_calloc(size_t n, size_t sz) {
    void *p = heap_caps_calloc(n, sz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return p ? p : calloc(n, sz);
}

static void *psram_realloc(void *ptr, size_t sz) {
    void *p = heap_caps_realloc(ptr, sz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return p ? p : realloc(ptr, sz);
}

// Safe UTF-8 copy that never truncates inside a multi-byte UTF-8 sequence
static void utf8_strlcpy(char *dst, size_t dst_sz, const char *src) {
    if (!dst || dst_sz == 0) return;
    if (!src) { dst[0] = '\0'; return; }
    size_t slen = strlen(src);
    if (slen < dst_sz) {
        memcpy(dst, src, slen + 1);
        return;
    }
    size_t n = dst_sz - 1;
    // Back up past any UTF-8 continuation bytes (10xxxxxx)
    while (n > 0 && ((uint8_t)src[n] & 0xC0) == 0x80) n--;
    memcpy(dst, src, n);
    dst[n] = '\0';
}

// ---------- UTF-8, HTML Entity Decoder & Streaming HTML -> Plain Text Parser ----------

static int encode_utf8(uint32_t cp, char *out) {
    if (cp < 0x80) {
        out[0] = (char)cp;
        return 1;
    } else if (cp < 0x800) {
        out[0] = (char)(0xC0 | (cp >> 6));
        out[1] = (char)(0x80 | (cp & 0x3F));
        return 2;
    } else if (cp < 0x10000) {
        out[0] = (char)(0xE0 | (cp >> 12));
        out[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[2] = (char)(0x80 | (cp & 0x3F));
        return 3;
    } else if (cp <= 0x10FFFF) {
        out[0] = (char)(0xF0 | (cp >> 18));
        out[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
        out[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[3] = (char)(0x80 | (cp & 0x3F));
        return 4;
    }
    return 0;
}

static uint32_t lookup_html_entity(const char *ent, size_t len) {
    if (len >= 2 && ent[0] == '#') {
        if (ent[1] == 'x' || ent[1] == 'X') return (uint32_t)strtoul(ent + 2, NULL, 16);
        return (uint32_t)strtoul(ent + 1, NULL, 10);
    }
    // Case-sensitive Greek uppercase/lowercase first
    if (len == 5 && memcmp(ent, "Sigma", 5) == 0) return 0x03A3;
    if (len == 5 && memcmp(ent, "Omega", 5) == 0) return 0x03A9;
    if (len == 5 && memcmp(ent, "Delta", 5) == 0) return 0x0394;
    if (len == 6 && memcmp(ent, "Lambda", 6) == 0) return 0x039B;

    static const struct { const char *name; uint32_t cp; } TABLE[] = {
        {"nbsp",   ' '},    {"ensp",   ' '},    {"emsp",   0x3000}, {"thinsp", ' '},
        {"amp",    '&'},    {"lt",     '<'},    {"gt",     '>'},    {"quot",   '"'},
        {"apos",   '\''},   {"mdash",  0x2014}, {"ndash",  0x2013}, {"hellip", 0x2026},
        {"ldquo",  0x201C}, {"rdquo",  0x201D}, {"lsquo",  0x2018}, {"rsquo",  0x2019},
        {"middot", 0x00B7}, {"bull",   0x2022}, {"times",  0x00D7}, {"divide", 0x00F7},
        {"minus",  0x2212}, {"plusmn", 0x00B1}, {"deg",    0x00B0}, {"copy",   0x00A9},
        {"reg",    0x00AE}, {"sect",   0x00A7}, {"para",   0x00B6},
        {"le",     0x2264}, {"ge",     0x2265}, {"ne",     0x2260}, {"asymp",  0x2248},
        {"infin",  0x221E}, {"larr",   0x2190}, {"rarr",   0x2192}, {"uarr",   0x2191},
        {"darr",   0x2193}, {"sum",    0x2211}, {"prod",   0x220F}, {"radic",  0x221A},
        {"isin",   0x2208}, {"equiv",  0x2261}, {"and",    0x2227}, {"or",     0x2228},
        {"cap",    0x2229}, {"cup",    0x222A}, {"oplus",  0x2295},
        {"alpha",  0x03B1}, {"beta",   0x03B2}, {"gamma",  0x03B3}, {"delta",  0x03B4},
        {"epsiv",  0x03B5}, {"epsilon",0x03B5}, {"theta",  0x03B8}, {"lambda", 0x03BB},
        {"mu",     0x03BC}, {"nu",     0x03BD}, {"pi",     0x03C0}, {"rho",    0x03C1},
        {"sigma",  0x03C3}, {"tau",    0x03C4}, {"phi",    0x03C6}, {"omega",  0x03C9},
    };
    for (size_t i = 0; i < sizeof(TABLE) / sizeof(TABLE[0]); i++) {
        if (strlen(TABLE[i].name) == len && strncasecmp(ent, TABLE[i].name, len) == 0) {
            return TABLE[i].cp;
        }
    }
    return 0;
}

static bool tag_is_block(const char *t) {
    static const char *const BLKS[] = {
        "p", "div", "br", "h1", "h2", "h3", "h4", "h5", "h6",
        "li", "tr", "blockquote", "section", "article", "hr", "dt", "dd", "pre",
    };
    for (size_t i = 0; i < sizeof(BLKS) / sizeof(BLKS[0]); i++) {
        if (strcasecmp(t, BLKS[i]) == 0) return true;
    }
    return false;
}

static bool tag_is_skip(const char *t) {
    return strcasecmp(t, "style") == 0 ||
           strcasecmp(t, "script") == 0 ||
           strcasecmp(t, "head") == 0 ||
           strcasecmp(t, "title") == 0 ||
           strcasecmp(t, "svg") == 0;
}

// Decode XML entities + strip inline tags + trim whitespace for titles / TOC labels
static void xml_clean_title(const char *src, size_t src_len, char *out, size_t out_sz) {
    if (!out || out_sz == 0) return;
    size_t d = 0, i = 0;
    bool in_tag = false;
    bool last_sp = true;
    while (i < src_len && d + 5 < out_sz) {
        char c = src[i++];
        if (in_tag) {
            if (c == '>') in_tag = false;
            continue;
        }
        if (c == '<') { in_tag = true; continue; }
        if (c == '&') {
            size_t semi = i;
            while (semi < src_len && semi < i + 12 && src[semi] != ';' && src[semi] != '<') semi++;
            if (semi < src_len && src[semi] == ';') {
                uint32_t cp = lookup_html_entity(src + i, semi - i);
                if (cp > 0) {
                    if (cp == ' ' || cp == '\t' || cp == '\n' || cp == '\r') {
                        if (!last_sp) { out[d++] = ' '; last_sp = true; }
                    } else {
                        d += (size_t)encode_utf8(cp, out + d);
                        last_sp = false;
                    }
                    i = semi + 1;
                    continue;
                }
            }
        }
        if (c == '\r' || c == '\n' || c == '\t' || c == ' ') {
            if (!last_sp) { out[d++] = ' '; last_sp = true; }
            continue;
        }
        out[d++] = c;
        last_sp = false;
    }
    while (d > 0 && out[d - 1] == ' ') d--;
    // Never cut inside a UTF-8 continuation sequence
    while (d > 0 && ((uint8_t)out[d - 1] & 0xC0) == 0x80) {
        size_t s = d - 1;
        while (s > 0 && ((uint8_t)out[s] & 0xC0) == 0x80) s--;
        uint8_t lead = (uint8_t)out[s];
        size_t expect = ((lead & 0xE0) == 0xC0) ? 2 : ((lead & 0xF0) == 0xE0) ? 3 : ((lead & 0xF8) == 0xF0) ? 4 : 1;
        if (d - s < expect) d = s;
        else break;
    }
    out[d] = '\0';
}

// Incremental chunk-safe HTML -> Plain UTF-8 Text parser
typedef enum {
    HS_TEXT = 0,
    HS_TAG_START,
    HS_TAG_NAME,
    HS_TAG_ATTR,
    HS_COMMENT,
    HS_ENTITY,
} html_state_t;

typedef struct {
    char        *buf;
    size_t       len;
    size_t       cap;
    size_t       max_cap;
    bool         truncated;

    html_state_t st;
    bool         skip_block;
    char         skip_tag[12];
    bool         tag_closing;
    bool         tag_self_close;
    char         tag_quote;
    char         tname[16];
    size_t       tlen;
    char         bang_buf[4];
    size_t       bang_len;
    int          dash_cnt;
    char         ent[14];
    size_t       elen;

    bool         last_space;
    int          nl_streak;
    uint8_t      bom_stage; // 0=start, 1=saw EF, 2=saw EF BB, 3=done
} html_stream_t;

static void hs_init(html_stream_t *hs, size_t init_cap, size_t max_cap) {
    memset(hs, 0, sizeof(*hs));
    if (init_cap < 16384) init_cap = 16384;
    if (init_cap > max_cap) init_cap = max_cap;
    hs->buf = psram_malloc(init_cap);
    hs->cap = hs->buf ? init_cap : 0;
    hs->max_cap = max_cap;
    hs->last_space = true;
    hs->nl_streak = 2; // prevent leading blank lines
}

static bool hs_ensure(html_stream_t *hs, size_t extra) {
    if (hs->truncated || !hs->buf) return false;
    if (hs->len + extra + 8 <= hs->cap) return true;
    if (hs->cap >= hs->max_cap) {
        hs->truncated = true;
        return false;
    }
    size_t new_cap = hs->cap + 65536;
    if (new_cap < hs->len + extra + 64) new_cap = hs->len + extra + 64;
    if (new_cap > hs->max_cap) new_cap = hs->max_cap;
    char *nb = psram_realloc(hs->buf, new_cap);
    if (!nb) {
        hs->truncated = true;
        return false;
    }
    hs->buf = nb;
    hs->cap = new_cap;
    return true;
}

static void hs_emit_char(html_stream_t *hs, char c) {
    if (!hs_ensure(hs, 1)) return;
    if (c == '\r' || c == '\n' || c == '\t' || c == ' ') {
        if (!hs->last_space && hs->nl_streak == 0) {
            hs->buf[hs->len++] = ' ';
            hs->last_space = true;
        }
        return;
    }
    hs->buf[hs->len++] = c;
    hs->last_space = false;
    hs->nl_streak = 0;
}

static void hs_emit_cp(html_stream_t *hs, uint32_t cp) {
    if (cp == 0) return;
    if (cp == ' ' || cp == '\t' || cp == '\r' || cp == '\n') {
        hs_emit_char(hs, ' ');
        return;
    }
    if (!hs_ensure(hs, 4)) return;
    int n = encode_utf8(cp, hs->buf + hs->len);
    if (n > 0) {
        hs->len += (size_t)n;
        hs->last_space = false;
        hs->nl_streak = 0;
    }
}

static void hs_handle_tag_close(html_stream_t *hs) {
    hs->tname[hs->tlen] = '\0';
    const char *colon = strchr(hs->tname, ':');
    const char *base_tag = colon ? (colon + 1) : hs->tname;

    if (!hs->skip_block && !hs->tag_closing && tag_is_skip(base_tag)) {
        if (!hs->tag_self_close) {
            hs->skip_block = true;
            snprintf(hs->skip_tag, sizeof(hs->skip_tag), "%.11s", base_tag);
        }
    } else if (hs->skip_block && hs->tag_closing && strcasecmp(base_tag, hs->skip_tag) == 0) {
        hs->skip_block = false;
    } else if (!hs->skip_block && tag_is_block(base_tag)) {
        while (hs->len > 0 && hs->buf[hs->len - 1] == ' ') hs->len--;
        if (hs->nl_streak == 0 && hs->len > 0 && hs_ensure(hs, 1)) {
            hs->buf[hs->len++] = '\n';
            hs->nl_streak = 1;
            hs->last_space = true;
        }
    }
}

static void hs_feed(html_stream_t *hs, const char *data, size_t n) {
    if (!hs || !hs->buf || hs->truncated) return;
    for (size_t i = 0; i < n && !hs->truncated; i++) {
        uint8_t u = (uint8_t)data[i];
        char c = (char)u;

        // Strip leading UTF-8 BOM
        if (hs->bom_stage < 3) {
            if (hs->bom_stage == 0 && u == 0xEF) { hs->bom_stage = 1; continue; }
            if (hs->bom_stage == 1 && u == 0xBB) { hs->bom_stage = 2; continue; }
            if (hs->bom_stage == 2 && u == 0xBF) { hs->bom_stage = 3; continue; }
            hs->bom_stage = 3;
        }

        switch (hs->st) {
            case HS_TEXT:
                if (c == '<') {
                    hs->st = HS_TAG_START;
                    hs->tag_closing = false;
                    hs->tag_self_close = false;
                    hs->tag_quote = 0;
                    hs->tlen = 0;
                    hs->bang_len = 0;
                } else if (hs->skip_block) {
                    // ignore
                } else if (c == '&') {
                    hs->st = HS_ENTITY;
                    hs->elen = 0;
                } else {
                    hs_emit_char(hs, c);
                }
                break;

            case HS_TAG_START:
                if (c == '!') {
                    hs->bang_buf[0] = '!';
                    hs->bang_len = 1;
                } else if (hs->bang_len > 0) {
                    if (hs->bang_len < 3 && c == '-') {
                        hs->bang_buf[hs->bang_len++] = '-';
                        if (hs->bang_len == 3) {
                            hs->st = HS_COMMENT;
                            hs->dash_cnt = 0;
                        }
                    } else if (c == '>') {
                        hs->st = HS_TEXT;
                    } else {
                        hs->st = HS_TAG_ATTR;
                    }
                } else if (c == '/') {
                    hs->tag_closing = true;
                    hs->st = HS_TAG_NAME;
                } else if (c == '?') {
                    hs->st = HS_TAG_ATTR;
                } else if (isspace(u)) {
                    // skip space after '<'
                } else if (c == '>') {
                    hs->st = HS_TEXT;
                } else {
                    if (hs->tlen + 1 < sizeof(hs->tname)) hs->tname[hs->tlen++] = c;
                    hs->st = HS_TAG_NAME;
                }
                break;

            case HS_TAG_NAME:
                if (isalnum(u) || c == ':') {
                    if (hs->tlen + 1 < sizeof(hs->tname)) hs->tname[hs->tlen++] = c;
                } else if (c == '>') {
                    hs_handle_tag_close(hs);
                    hs->st = HS_TEXT;
                } else if (c == '/') {
                    hs->tag_self_close = true;
                    hs->st = HS_TAG_ATTR;
                } else {
                    hs->st = HS_TAG_ATTR;
                }
                break;

            case HS_TAG_ATTR:
                if (hs->tag_quote) {
                    if (c == hs->tag_quote) hs->tag_quote = 0;
                } else if (c == '"' || c == '\'') {
                    hs->tag_quote = c;
                    hs->tag_self_close = false;
                } else if (c == '>') {
                    hs_handle_tag_close(hs);
                    hs->st = HS_TEXT;
                } else if (c == '/') {
                    hs->tag_self_close = true;
                } else if (!isspace(u)) {
                    hs->tag_self_close = false;
                }
                break;

            case HS_COMMENT:
                if (c == '-') {
                    if (hs->dash_cnt < 2) hs->dash_cnt++;
                } else if (c == '>' && hs->dash_cnt >= 2) {
                    hs->st = HS_TEXT;
                    hs->dash_cnt = 0;
                } else {
                    hs->dash_cnt = 0;
                }
                break;

            case HS_ENTITY:
                if (c == ';') {
                    hs->ent[hs->elen] = '\0';
                    uint32_t cp = lookup_html_entity(hs->ent, hs->elen);
                    if (cp > 0) hs_emit_cp(hs, cp);
                    hs->st = HS_TEXT;
                } else if (hs->elen + 1 >= sizeof(hs->ent) || isspace(u) || c == '<') {
                    // Not a valid entity; flush raw bytes
                    hs_emit_char(hs, '&');
                    for (size_t k = 0; k < hs->elen; k++) hs_emit_char(hs, hs->ent[k]);
                    hs->st = HS_TEXT;
                    if (c == '<') {
                        i--; // reprocess '<' in HS_TEXT
                    } else {
                        hs_emit_char(hs, c);
                    }
                } else {
                    hs->ent[hs->elen++] = c;
                }
                break;
        }
    }
}

static char *hs_finish(html_stream_t *hs, size_t *out_len) {
    if (!hs || !hs->buf) {
        if (out_len) *out_len = 0;
        return NULL;
    }
    while (hs->len > 0 && (hs->buf[hs->len - 1] == ' ' || hs->buf[hs->len - 1] == '\n')) {
        hs->len--;
    }
    // Trim incomplete trailing UTF-8 sequence if truncated near cap
    while (hs->len > 0 && ((uint8_t)hs->buf[hs->len - 1] & 0xC0) == 0x80) {
        size_t s = hs->len - 1;
        while (s > 0 && ((uint8_t)hs->buf[s] & 0xC0) == 0x80) s--;
        uint8_t lead = (uint8_t)hs->buf[s];
        size_t expect = ((lead & 0xE0) == 0xC0) ? 2 : ((lead & 0xF0) == 0xE0) ? 3 : ((lead & 0xF8) == 0xF0) ? 4 : 1;
        if (hs->len - s < expect) hs->len = s;
        else break;
    }
    hs->buf[hs->len] = '\0';

    // Shrink PSRAM allocation down to exact text size so zero PSRAM is wasted!
    char *shrunk = psram_realloc(hs->buf, hs->len + 1);
    if (shrunk) hs->buf = shrunk;
    if (out_len) *out_len = hs->len;
    return hs->buf;
}

static char *html_to_plain_text(const char *src, size_t src_len, size_t *out_len) {
    html_stream_t hs;
    hs_init(&hs, src_len < 65536 ? src_len + 64 : 65536, MAX_PLAIN_CHAPTER);
    hs_feed(&hs, src, src_len);
    return hs_finish(&hs, out_len);
}

// Normalize plain TXT/MD bytes (strip BOM / \r, preserve clean paragraphs)
static char *normalize_plain_text(const char *src, size_t src_len, size_t *out_len) {
    char *dst = psram_malloc(src_len + 8);
    if (!dst) return NULL;
    size_t i = 0, d = 0;
    if (src_len >= 3 && (uint8_t)src[0] == 0xEF && (uint8_t)src[1] == 0xBB && (uint8_t)src[2] == 0xBF) {
        i = 3;
    }
    int nl_cnt = 0;
    while (i < src_len) {
        char c = src[i++];
        if (c == '\r') continue;
        if (c == '\t') c = ' ';
        if (c == '\n') {
            nl_cnt++;
            if (nl_cnt <= 2) dst[d++] = '\n';
        } else {
            nl_cnt = 0;
            dst[d++] = c;
        }
    }
    dst[d] = '\0';
    if (out_len) *out_len = d;
    return dst;
}

// ---------- Streaming ZIP Reader + ESP32-S3 ROM tinfl DEFLATE ----------

typedef struct {
    char     name[160];
    uint16_t method;
    uint32_t comp_sz;
    uint32_t uncomp_sz;
    uint32_t local_hdr_off;
} zip_entry_t;

typedef struct {
    FILE        *fp;
    zip_entry_t *entries;
    int          count;
    int          cap;
} epub_impl_t;

// Buffered sequential reader for streaming multi-hundred-KB ZIP Central Directories in 4 KB RAM
typedef struct {
    FILE    *fp;
    uint8_t  buf[4096];
    size_t   pos;
    size_t   avail;
    uint32_t rem;
} cd_stream_t;

static void cd_stream_init(cd_stream_t *cs, FILE *fp, uint32_t offset, uint32_t size) {
    cs->fp    = fp;
    cs->pos   = 0;
    cs->avail = 0;
    cs->rem   = size;
    fseek(fp, (long)offset, SEEK_SET);
}

static bool cd_stream_read(cd_stream_t *cs, uint8_t *dst, size_t n) {
    while (n > 0) {
        if (cs->avail == 0) {
            if (cs->rem == 0) return false;
            size_t to_rd = (cs->rem < sizeof(cs->buf)) ? cs->rem : sizeof(cs->buf);
            size_t rd = fread(cs->buf, 1, to_rd, cs->fp);
            if (rd == 0) return false;
            cs->pos   = 0;
            cs->avail = rd;
            cs->rem  -= (uint32_t)rd;
        }
        size_t take = (n < cs->avail) ? n : cs->avail;
        if (dst) {
            memcpy(dst, cs->buf + cs->pos, take);
            dst += take;
        }
        cs->pos   += take;
        cs->avail -= take;
        n         -= take;
    }
    return true;
}

static bool is_epub_text_entry(const char *name) {
    size_t nl = strlen(name);
    if (nl == 0 || name[nl - 1] == '/') return false;
    if (strncasecmp(name, "__MACOSX/", 9) == 0) return false;
    if (strcasecmp(name, "META-INF/container.xml") == 0) return true;
    const char *dot = strrchr(name, '.');
    if (!dot) return false;
    return strcasecmp(dot, ".xhtml") == 0 ||
           strcasecmp(dot, ".html") == 0 ||
           strcasecmp(dot, ".htm") == 0 ||
           strcasecmp(dot, ".opf") == 0 ||
           strcasecmp(dot, ".ncx") == 0 ||
           strcasecmp(dot, ".xml") == 0 ||
           strcasecmp(dot, ".txt") == 0;
}

static bool zip_parse_central_dir(FILE *fp, epub_impl_t *ep) {
    fseek(fp, 0, SEEK_END);
    long file_sz = ftell(fp);
    if (file_sz < 22) return false;

    long tail_len = (file_sz < 65558) ? file_sz : 65558;
    uint8_t *tail = psram_malloc((size_t)tail_len);
    if (!tail) return false;
    fseek(fp, file_sz - tail_len, SEEK_SET);
    if ((long)fread(tail, 1, (size_t)tail_len, fp) != tail_len) {
        free(tail);
        return false;
    }

    // Locate EOCD signature 0x06054b50 scanning backwards
    long eocd_pos = -1;
    for (long p = tail_len - 22; p >= 0; p--) {
        if (tail[p] == 0x50 && tail[p + 1] == 0x4B && tail[p + 2] == 0x05 && tail[p + 3] == 0x06) {
            eocd_pos = p;
            break;
        }
    }
    if (eocd_pos < 0) {
        free(tail);
        return false;
    }

    uint32_t cd_size   = rd_u32le(tail + eocd_pos + 12);
    uint32_t cd_offset = rd_u32le(tail + eocd_pos + 16);
    free(tail);

    if (cd_size == 0 || (uint64_t)cd_offset + (uint64_t)cd_size > (uint64_t)file_sz) {
        return false;
    }

    // Stream-parse Central Directory in 4 KB RAM, keeping ONLY text/metadata entries
    // (handles EPUBs with 8,200+ embedded formula/image files effortlessly!)
    cd_stream_t cs;
    cd_stream_init(&cs, fp, cd_offset, cd_size);

    uint8_t hdr[46];
    char name_buf[256];
    while (cd_stream_read(&cs, hdr, 46)) {
        if (rd_u32le(hdr) != 0x02014B50u) break;
        uint16_t method   = rd_u16le(hdr + 10);
        uint32_t comp_sz  = rd_u32le(hdr + 20);
        uint32_t uncmp_sz = rd_u32le(hdr + 24);
        uint16_t name_len = rd_u16le(hdr + 28);
        uint16_t ext_len  = rd_u16le(hdr + 30);
        uint16_t cmt_len  = rd_u16le(hdr + 32);
        uint32_t loc_off  = rd_u32le(hdr + 42);

        size_t take = (name_len < sizeof(name_buf) - 1) ? name_len : (sizeof(name_buf) - 1);
        if (!cd_stream_read(&cs, (uint8_t *)name_buf, take)) break;
        name_buf[take] = '\0';
        if (name_len > take && !cd_stream_read(&cs, NULL, name_len - take)) break;
        if (ext_len + cmt_len > 0 && !cd_stream_read(&cs, NULL, (size_t)ext_len + (size_t)cmt_len)) break;

        if (!is_epub_text_entry(name_buf)) continue;
        if (ep->count >= MAX_ZIP_TEXT_ENTRIES) continue;

        if (ep->count >= ep->cap) {
            int ncap = (ep->cap == 0) ? 64 : (ep->cap * 2);
            if (ncap > MAX_ZIP_TEXT_ENTRIES) ncap = MAX_ZIP_TEXT_ENTRIES;
            zip_entry_t *ne = psram_realloc(ep->entries, (size_t)ncap * sizeof(zip_entry_t));
            if (!ne) break;
            ep->entries = ne;
            ep->cap = ncap;
        }

        zip_entry_t *e = &ep->entries[ep->count++];
        utf8_strlcpy(e->name, sizeof(e->name), name_buf);
        e->method        = method;
        e->comp_sz       = comp_sz;
        e->uncomp_sz     = uncmp_sz;
        e->local_hdr_off = loc_off;
    }

    return ep->count > 0;
}

static const zip_entry_t *zip_find_entry(const epub_impl_t *ep, const char *path) {
    if (!ep || !path) return NULL;
    while (path[0] == '/') path++;
    if (path[0] == '.' && path[1] == '/') path += 2;
    for (int i = 0; i < ep->count; i++) {
        if (strcasecmp(ep->entries[i].name, path) == 0) return &ep->entries[i];
    }
    return NULL;
}

static void url_decode_inplace(char *s) {
    char *r = s, *w = s;
    while (*r) {
        if (r[0] == '%' && isxdigit((unsigned char)r[1]) && isxdigit((unsigned char)r[2])) {
            char hx[3] = {r[1], r[2], 0};
            *w++ = (char)strtol(hx, NULL, 16);
            r += 3;
        } else {
            *w++ = *r++;
        }
    }
    *w = '\0';
}

typedef void (*zip_chunk_cb_t)(void *ctx, const char *chunk, size_t len);

// Stream-decompress any ZIP entry (STORED or DEFLATE) using ~51 KB scratch RAM regardless of size!
static bool zip_stream_entry(const epub_impl_t *ep, const zip_entry_t *e, zip_chunk_cb_t cb, void *ctx) {
    if (!ep || !ep->fp || !e || !cb) return false;
    if (e->comp_sz == 0 && e->uncomp_sz == 0) return true;

    uint8_t lhdr[30];
    fseek(ep->fp, (long)e->local_hdr_off, SEEK_SET);
    if (fread(lhdr, 1, 30, ep->fp) != 30 || rd_u32le(lhdr) != 0x04034B50u) return false;
    uint16_t fn_len = rd_u16le(lhdr + 26);
    uint16_t ex_len = rd_u16le(lhdr + 28);
    long data_off = (long)e->local_hdr_off + 30 + fn_len + ex_len;
    fseek(ep->fp, data_off, SEEK_SET);

    if (e->method == 0) {
        // STORED: stream in 8 KB chunks
        uint8_t *buf = psram_malloc(8192);
        if (!buf) return false;
        size_t rem = e->uncomp_sz;
        while (rem > 0) {
            size_t to_rd = (rem < 8192) ? rem : 8192;
            size_t rd = fread(buf, 1, to_rd, ep->fp);
            if (rd == 0) break;
            cb(ctx, (const char *)buf, rd);
            rem -= rd;
        }
        free(buf);
        return rem == 0;
    } else if (e->method == 8) {
        // DEFLATE: ESP32-S3 ROM streaming tinfl_decompress() with 32 KB dictionary ring buffer
        uint8_t *in_buf   = psram_malloc(8192);
        uint8_t *dict_buf = psram_malloc(TINFL_LZ_DICT_SIZE);
        tinfl_decompressor *decomp = psram_malloc(sizeof(tinfl_decompressor));
        if (!in_buf || !dict_buf || !decomp) {
            free(in_buf);
            free(dict_buf);
            free(decomp);
            return false;
        }
        tinfl_init(decomp);

        size_t comp_rem = e->comp_sz;
        size_t in_pos = 0, in_avail = 0;
        size_t dict_ofs = 0;
        tinfl_status st = TINFL_STATUS_DONE;

        for (;;) {
            if (in_avail == 0 && comp_rem > 0) {
                size_t to_rd = (comp_rem < 8192) ? comp_rem : 8192;
                size_t rd = fread(in_buf, 1, to_rd, ep->fp);
                if (rd == 0) { st = TINFL_STATUS_FAILED; break; }
                in_pos = 0;
                in_avail = rd;
                comp_rem -= rd;
            }

            size_t in_bytes  = in_avail;
            size_t out_bytes = TINFL_LZ_DICT_SIZE - dict_ofs;
            mz_uint32 flags  = (comp_rem > 0) ? TINFL_FLAG_HAS_MORE_INPUT : 0;

            st = tinfl_decompress(
                decomp,
                in_buf + in_pos, &in_bytes,
                dict_buf, dict_buf + dict_ofs, &out_bytes,
                flags
            );
            in_pos   += in_bytes;
            in_avail -= in_bytes;

            if (out_bytes > 0) {
                cb(ctx, (const char *)(dict_buf + dict_ofs), out_bytes);
                dict_ofs = (dict_ofs + out_bytes) & (TINFL_LZ_DICT_SIZE - 1);
            }
            if (st <= TINFL_STATUS_DONE) break;
            if (st == TINFL_STATUS_NEEDS_MORE_INPUT && in_avail == 0 && comp_rem == 0) break;
        }

        free(decomp);
        free(dict_buf);
        free(in_buf);
        if (st < 0) {
            ESP_LOGW(TAG, "Stream DEFLATE err %d on %s", (int)st, e->name);
            return false;
        }
        return true;
    }
    return false;
}

typedef struct {
    char  *buf;
    size_t len;
    size_t cap;
} mem_sink_t;

static void mem_sink_cb(void *ctx, const char *chunk, size_t len) {
    mem_sink_t *ms = (mem_sink_t *)ctx;
    if (!ms->buf || ms->len >= ms->cap) return;
    size_t take = (ms->len + len <= ms->cap) ? len : (ms->cap - ms->len);
    memcpy(ms->buf + ms->len, chunk, take);
    ms->len += take;
}

// Extract small/medium XML metadata entry (container.xml / OPF / NCX / nav.xhtml) up to MAX_META_EXTRACT
static char *zip_extract_entry(const epub_impl_t *ep, const zip_entry_t *e, size_t *out_len) {
    if (!ep || !e || e->uncomp_sz == 0 || e->uncomp_sz > MAX_META_EXTRACT) return NULL;
    mem_sink_t ms = {
        .buf = psram_malloc(e->uncomp_sz + 1),
        .len = 0,
        .cap = e->uncomp_sz,
    };
    if (!ms.buf) return NULL;
    if (!zip_stream_entry(ep, e, mem_sink_cb, &ms)) {
        free(ms.buf);
        return NULL;
    }
    ms.buf[ms.len] = '\0';
    if (out_len) *out_len = ms.len;
    return ms.buf;
}

static void html_sink_cb(void *ctx, const char *chunk, size_t len) {
    hs_feed((html_stream_t *)ctx, chunk, len);
}

// Stream-decompress an EPUB XHTML chapter directly into stripped UTF-8 plain text (zero full-HTML RAM copy!)
static char *zip_extract_html_plain(const epub_impl_t *ep, const zip_entry_t *e, size_t *out_len) {
    if (!ep || !e) return NULL;
    html_stream_t hs;
    size_t est = (e->uncomp_sz / 2) + 4096;
    if (est < 32768) est = 32768;
    if (est > 131072) est = 131072;
    hs_init(&hs, est, MAX_PLAIN_CHAPTER);
    if (!hs.buf) return NULL;
    if (!zip_stream_entry(ep, e, html_sink_cb, &hs)) {
        free(hs.buf);
        return NULL;
    }
    return hs_finish(&hs, out_len);
}

// ---------- Minimal XML Attribute / Tag Helpers for EPUB container/OPF/NCX/NAV ----------

static bool xml_get_attr(const char *tag, const char *tag_end, const char *attr, char *out, size_t out_sz) {
    size_t alen = strlen(attr);
    const char *p = tag;
    while (p < tag_end) {
        while (p < tag_end && isspace((unsigned char)*p)) p++;
        if (p + alen + 2 >= tag_end) break;
        if (strncasecmp(p, attr, alen) == 0 && (p == tag || isspace((unsigned char)p[-1]))) {
            const char *q = p + alen;
            while (q < tag_end && isspace((unsigned char)*q)) q++;
            if (q < tag_end && *q == '=') {
                q++;
                while (q < tag_end && isspace((unsigned char)*q)) q++;
                if (q < tag_end && (*q == '"' || *q == '\'')) {
                    char quote = *q++;
                    const char *vs = q;
                    while (q < tag_end && *q != quote) q++;
                    size_t n = (size_t)(q - vs);
                    if (n >= out_sz) n = out_sz - 1;
                    memcpy(out, vs, n);
                    out[n] = '\0';
                    return true;
                }
            }
        }
        p++;
    }
    return false;
}

static void join_zip_path(const char *base_dir, const char *href, char *out, size_t out_sz) {
    char clean[160];
    utf8_strlcpy(clean, sizeof(clean), href);
    char *hash = strchr(clean, '#');
    if (hash) *hash = '\0';
    url_decode_inplace(clean);

    char raw[256];
    if (base_dir && base_dir[0] && clean[0] != '/') {
        snprintf(raw, sizeof(raw), "%s/%s", base_dir, clean);
    } else {
        snprintf(raw, sizeof(raw), "%s", clean[0] == '/' ? clean + 1 : clean);
    }

    char *parts[20];
    int np = 0;
    char *tok = raw;
    while (*tok) {
        while (*tok == '/') tok++;
        if (!*tok) break;
        char *sl = strchr(tok, '/');
        if (sl) *sl = '\0';
        if (strcmp(tok, "..") == 0) {
            if (np > 0) np--;
        } else if (strcmp(tok, ".") != 0 && tok[0] != '\0') {
            if (np < 20) parts[np++] = tok;
        }
        if (!sl) break;
        tok = sl + 1;
    }

    out[0] = '\0';
    for (int i = 0; i < np; i++) {
        if (i > 0) strncat(out, "/", out_sz - strlen(out) - 1);
        strncat(out, parts[i], out_sz - strlen(out) - 1);
    }
}

static bool is_media_mime(const char *mtype, const char *href) {
    if (mtype && mtype[0]) {
        if (strncasecmp(mtype, "image/", 6) == 0 ||
            strncasecmp(mtype, "font/", 5) == 0 ||
            strncasecmp(mtype, "audio/", 6) == 0 ||
            strncasecmp(mtype, "video/", 6) == 0 ||
            strcasecmp(mtype, "text/css") == 0 ||
            strstr(mtype, "font") != NULL ||
            strstr(mtype, "opentype") != NULL ||
            strstr(mtype, "truetype") != NULL) {
            return true;
        }
    }
    if (href && href[0]) {
        const char *dot = strrchr(href, '.');
        if (dot && (strcasecmp(dot, ".png") == 0 || strcasecmp(dot, ".jpg") == 0 ||
                    strcasecmp(dot, ".jpeg") == 0 || strcasecmp(dot, ".gif") == 0 ||
                    strcasecmp(dot, ".svg") == 0 || strcasecmp(dot, ".css") == 0 ||
                    strcasecmp(dot, ".ttf") == 0 || strcasecmp(dot, ".otf") == 0 ||
                    strcasecmp(dot, ".woff") == 0 || strcasecmp(dot, ".woff2") == 0)) {
            return true;
        }
    }
    return false;
}

typedef struct {
    char id[64];
    char href[160];
} opf_manifest_item_t;

static void epub_apply_ncx_titles(book_doc_t *doc, const epub_impl_t *ep, const char *opf_dir, const char *ncx_href) {
    char ncx_path[160];
    join_zip_path(opf_dir, ncx_href, ncx_path, sizeof(ncx_path));
    const zip_entry_t *ze = zip_find_entry(ep, ncx_path);
    if (!ze) return;
    size_t nlen = 0;
    char *ncx = zip_extract_entry(ep, ze, &nlen);
    if (!ncx) return;

    char ncx_dir[128] = "";
    const char *sl = strrchr(ncx_path, '/');
    if (sl) {
        size_t dl = (size_t)(sl - ncx_path);
        if (dl >= sizeof(ncx_dir)) dl = sizeof(ncx_dir) - 1;
        memcpy(ncx_dir, ncx_path, dl);
        ncx_dir[dl] = '\0';
    }

    const char *p = ncx;
    while ((p = strstr(p, "<navPoint")) != NULL) {
        const char *np_end  = strstr(p, "</navPoint");
        const char *next_np = strstr(p + 9, "<navPoint");
        const char *lim = (next_np && (!np_end || next_np < np_end)) ? next_np : np_end;
        if (!lim) lim = ncx + nlen;

        const char *ts = strstr(p, "<text");
        const char *ts_end = (ts && ts < lim) ? strchr(ts, '>') : NULL;
        const char *te = (ts_end && ts_end < lim) ? strstr(ts_end + 1, "</text>") : NULL;
        const char *cs = strstr(p, "<content");
        const char *ce = (cs && cs < lim) ? strchr(cs, '>') : NULL;

        if (ts_end && te && te < lim && cs && ce && ce < lim) {
            char label[96] = "";
            xml_clean_title(ts_end + 1, (size_t)(te - (ts_end + 1)), label, sizeof(label));

            char src_attr[160] = "";
            if (label[0] && xml_get_attr(cs, ce, "src", src_attr, sizeof(src_attr))) {
                char full[160];
                join_zip_path(ncx_dir, src_attr, full, sizeof(full));
                for (int i = 0; i < doc->chapter_count; i++) {
                    if (strcasecmp(doc->chapters[i].zip_path, full) == 0) {
                        // Keep the FIRST (chapter-level) TOC title for each spine file
                        if (strncmp(doc->chapters[i].title, "Ch ", 3) == 0) {
                            utf8_strlcpy(doc->chapters[i].title, sizeof(doc->chapters[i].title), label);
                        }
                        break;
                    }
                }
            }
        }
        p += 9;
    }
    free(ncx);
}

static void epub_apply_nav_titles(book_doc_t *doc, const epub_impl_t *ep, const char *opf_dir, const char *nav_href) {
    char nav_path[160];
    join_zip_path(opf_dir, nav_href, nav_path, sizeof(nav_path));
    const zip_entry_t *ze = zip_find_entry(ep, nav_path);
    if (!ze) return;
    size_t nlen = 0;
    char *nav = zip_extract_entry(ep, ze, &nlen);
    if (!nav) return;

    char nav_dir[128] = "";
    const char *sl = strrchr(nav_path, '/');
    if (sl) {
        size_t dl = (size_t)(sl - nav_path);
        if (dl >= sizeof(nav_dir)) dl = sizeof(nav_dir) - 1;
        memcpy(nav_dir, nav_path, dl);
        nav_dir[dl] = '\0';
    }

    const char *p = nav;
    while ((p = strstr(p, "<a")) != NULL) {
        if (!isspace((unsigned char)p[2])) { p += 2; continue; }
        const char *gt = strchr(p, '>');
        if (!gt) break;
        const char *ae = strstr(gt + 1, "</a>");
        if (!ae) break;

        char href[160] = "";
        if (xml_get_attr(p, gt, "href", href, sizeof(href))) {
            char label[96] = "";
            xml_clean_title(gt + 1, (size_t)(ae - (gt + 1)), label, sizeof(label));
            if (label[0]) {
                char full[160];
                join_zip_path(nav_dir, href, full, sizeof(full));
                for (int i = 0; i < doc->chapter_count; i++) {
                    if (strcasecmp(doc->chapters[i].zip_path, full) == 0 &&
                        strncmp(doc->chapters[i].title, "Ch ", 3) == 0) {
                        utf8_strlcpy(doc->chapters[i].title, sizeof(doc->chapters[i].title), label);
                        break;
                    }
                }
            }
        }
        p = ae + 4;
    }
    free(nav);
}

static bool epub_open_impl(book_doc_t *doc, FILE *fp) {
    epub_impl_t *ep = calloc(1, sizeof(epub_impl_t));
    if (!ep) return false;
    ep->fp = fp;

    if (!zip_parse_central_dir(fp, ep)) {
        snprintf(doc->err_msg, sizeof(doc->err_msg), "Invalid EPUB ZIP archive");
        free(ep->entries);
        free(ep);
        return false;
    }

    // 1. Find OPF path from META-INF/container.xml (or fallback to first *.opf in ZIP)
    char opf_path[160] = "";
    const zip_entry_t *c_ent = zip_find_entry(ep, "META-INF/container.xml");
    if (c_ent) {
        size_t clen = 0;
        char *cxml = zip_extract_entry(ep, c_ent, &clen);
        if (cxml) {
            const char *rf = strstr(cxml, "rootfile");
            const char *re = rf ? strchr(rf, '>') : NULL;
            if (rf && re) xml_get_attr(rf, re, "full-path", opf_path, sizeof(opf_path));
            free(cxml);
        }
    }
    if (!opf_path[0]) {
        for (int i = 0; i < ep->count; i++) {
            size_t nl = strlen(ep->entries[i].name);
            if (nl > 4 && strcasecmp(ep->entries[i].name + nl - 4, ".opf") == 0) {
                utf8_strlcpy(opf_path, sizeof(opf_path), ep->entries[i].name);
                break;
            }
        }
    }

    char opf_dir[128] = "";
    const char *sl = strrchr(opf_path, '/');
    if (sl) {
        size_t dl = (size_t)(sl - opf_path);
        if (dl >= sizeof(opf_dir)) dl = sizeof(opf_dir) - 1;
        memcpy(opf_dir, opf_path, dl);
        opf_dir[dl] = '\0';
    }

    // 2. Parse OPF: <dc:title>, non-media <manifest> items, <spine> reading order
    const zip_entry_t *opf_ent = opf_path[0] ? zip_find_entry(ep, opf_path) : NULL;
    char *opf = opf_ent ? zip_extract_entry(ep, opf_ent, NULL) : NULL;

    int ch_cap = 0;
    doc->chapters = NULL;
    doc->chapter_count = 0;

    if (opf) {
        const char *ts = strstr(opf, "title");
        while (ts) {
            if (ts > opf && (ts[-1] == ':' || ts[-1] == '<')) {
                const char *gt = strchr(ts, '>');
                const char *te = gt ? strchr(gt + 1, '<') : NULL;
                if (gt && te && te > gt + 1) {
                    char clean_t[160] = "";
                    xml_clean_title(gt + 1, (size_t)(te - (gt + 1)), clean_t, sizeof(clean_t));
                    if (clean_t[0]) {
                        utf8_strlcpy(doc->title, sizeof(doc->title), clean_t);
                        break;
                    }
                }
            }
            ts = strstr(ts + 5, "title");
        }

        // Collect ONLY non-media manifest items dynamically (skips thousands of formula PNGs!)
        opf_manifest_item_t *man = NULL;
        int man_n = 0, man_cap = 0;
        char ncx_href[160] = "";
        char nav_href[160] = "";

        const char *p = opf;
        while ((p = strstr(p, "<item")) != NULL) {
            if (!isspace((unsigned char)p[5])) { p += 5; continue; }
            const char *pe = strchr(p, '>');
            if (!pe) break;
            char id[64] = "", href[160] = "", mtype[64] = "", props[64] = "";
            xml_get_attr(p, pe, "id", id, sizeof(id));
            xml_get_attr(p, pe, "href", href, sizeof(href));
            xml_get_attr(p, pe, "media-type", mtype, sizeof(mtype));
            xml_get_attr(p, pe, "properties", props, sizeof(props));

            if (!ncx_href[0] && (strstr(mtype, "dtbncx") || strstr(href, ".ncx"))) {
                utf8_strlcpy(ncx_href, sizeof(ncx_href), href);
            }
            if (!nav_href[0] && props[0] && strstr(props, "nav")) {
                utf8_strlcpy(nav_href, sizeof(nav_href), href);
            }

            if (id[0] && href[0] && !is_media_mime(mtype, href) && man_n < MAX_MANIFEST_ITEMS) {
                if (man_n >= man_cap) {
                    int ncap = (man_cap == 0) ? 128 : (man_cap * 2);
                    if (ncap > MAX_MANIFEST_ITEMS) ncap = MAX_MANIFEST_ITEMS;
                    opf_manifest_item_t *nm = psram_realloc(man, (size_t)ncap * sizeof(opf_manifest_item_t));
                    if (!nm) break;
                    man = nm;
                    man_cap = ncap;
                }
                utf8_strlcpy(man[man_n].id, sizeof(man[man_n].id), id);
                utf8_strlcpy(man[man_n].href, sizeof(man[man_n].href), href);
                man_n++;
            }
            p = pe + 1;
        }

        // Collect <itemref idref="..."/> from spine dynamically
        p = strstr(opf, "<spine");
        if (!p) p = opf;
        while (man && (p = strstr(p, "<itemref")) != NULL && doc->chapter_count < BOOK_MAX_CHAPTERS) {
            const char *pe = strchr(p, '>');
            if (!pe) break;
            char idref[64] = "";
            if (xml_get_attr(p, pe, "idref", idref, sizeof(idref))) {
                for (int m = 0; m < man_n; m++) {
                    if (strcmp(man[m].id, idref) == 0) {
                        char full_zp[160];
                        join_zip_path(opf_dir, man[m].href, full_zp, sizeof(full_zp));
                        if (zip_find_entry(ep, full_zp)) {
                            if (doc->chapter_count >= ch_cap) {
                                int ncap = (ch_cap == 0) ? 64 : (ch_cap * 2);
                                if (ncap > BOOK_MAX_CHAPTERS) ncap = BOOK_MAX_CHAPTERS;
                                book_chapter_t *nc = psram_realloc(doc->chapters, (size_t)ncap * sizeof(book_chapter_t));
                                if (!nc) break;
                                doc->chapters = nc;
                                ch_cap = ncap;
                            }
                            book_chapter_t *ch = &doc->chapters[doc->chapter_count];
                            memset(ch, 0, sizeof(*ch));
                            utf8_strlcpy(ch->zip_path, sizeof(ch->zip_path), full_zp);
                            snprintf(ch->title, sizeof(ch->title), "Ch %d", doc->chapter_count + 1);
                            doc->chapter_count++;
                        }
                        break;
                    }
                }
            }
            p = pe + 1;
        }

        free(man);
        free(opf);

        if (doc->chapter_count > 0) {
            if (ncx_href[0]) epub_apply_ncx_titles(doc, ep, opf_dir, ncx_href);
            if (nav_href[0]) epub_apply_nav_titles(doc, ep, opf_dir, nav_href);
        }
    }

    // Fallback: if OPF missing/weird, include all .xhtml/.html/.htm entries in ZIP order
    if (doc->chapter_count == 0) {
        for (int i = 0; i < ep->count && doc->chapter_count < BOOK_MAX_CHAPTERS; i++) {
            const char *nm = ep->entries[i].name;
            size_t nl = strlen(nm);
            if ((nl > 6 && strcasecmp(nm + nl - 6, ".xhtml") == 0) ||
                (nl > 5 && strcasecmp(nm + nl - 5, ".html") == 0) ||
                (nl > 4 && strcasecmp(nm + nl - 4, ".htm") == 0)) {
                if (doc->chapter_count >= ch_cap) {
                    int ncap = (ch_cap == 0) ? 64 : (ch_cap * 2);
                    if (ncap > BOOK_MAX_CHAPTERS) ncap = BOOK_MAX_CHAPTERS;
                    book_chapter_t *nc = psram_realloc(doc->chapters, (size_t)ncap * sizeof(book_chapter_t));
                    if (!nc) break;
                    doc->chapters = nc;
                    ch_cap = ncap;
                }
                book_chapter_t *ch = &doc->chapters[doc->chapter_count];
                memset(ch, 0, sizeof(*ch));
                utf8_strlcpy(ch->zip_path, sizeof(ch->zip_path), nm);
                snprintf(ch->title, sizeof(ch->title), "Ch %d", doc->chapter_count + 1);
                doc->chapter_count++;
            }
        }
    }

    if (doc->chapter_count == 0) {
        snprintf(doc->err_msg, sizeof(doc->err_msg), "No readable chapters in EPUB");
        free(doc->chapters);
        doc->chapters = NULL;
        free(ep->entries);
        free(ep);
        return false;
    }

    // Shrink chapter array to exact chapter_count
    book_chapter_t *shrunk = psram_realloc(doc->chapters, (size_t)doc->chapter_count * sizeof(book_chapter_t));
    if (shrunk) doc->chapters = shrunk;

    doc->impl = ep;
    return true;
}

// ---------- Native MOBI / PRC (PalmDB + PalmDOC LZ77) Engine ----------

typedef struct {
    FILE     *fp;
    uint16_t  compression;    // 1 = None, 2 = PalmDOC LZ77
    uint16_t  text_rec_cnt;
    uint32_t  text_len;
    uint32_t  extra_flags;
    uint32_t *rec_offs;
    uint16_t  num_recs;
    uint32_t  file_sz;
    uint32_t  recs_per_chunk;
} mobi_impl_t;

static size_t mobi_trim_trailing(const uint8_t *buf, size_t len, uint32_t extra_flags) {
    if (extra_flags == 0 || len == 0) return len;
    uint32_t f = extra_flags >> 1;
    while (f) {
        if (f & 1) {
            uint32_t sz = 0;
            uint32_t shift = 0;
            for (int k = 0; k < 4 && len > 0; k++) {
                uint8_t b = buf[len - 1];
                sz |= (uint32_t)(b & 0x7F) << shift;
                shift += 7;
                if (b & 0x80) break;
                len--;
            }
            if (sz > 0 && sz <= len) len -= sz;
            else return len;
        }
        f >>= 1;
    }
    if (extra_flags & 1) {
        if (len > 0) {
            uint8_t mb = (buf[len - 1] & 0x03) + 1;
            if (mb <= len) len -= mb;
        }
    }
    return len;
}

static size_t palmdoc_decompress(const uint8_t *src, size_t slen, uint8_t *dst, size_t dcap) {
    size_t i = 0, o = 0;
    while (i < slen && o < dcap) {
        uint8_t b = src[i++];
        if (b == 0x00 || (b >= 0x09 && b <= 0x7F)) {
            dst[o++] = b;
        } else if (b >= 0x01 && b <= 0x08) {
            for (int k = 0; k < b && i < slen && o < dcap; k++) {
                dst[o++] = src[i++];
            }
        } else if (b >= 0xC0) {
            dst[o++] = ' ';
            if (o < dcap) dst[o++] = b ^ 0x80;
        } else {
            if (i >= slen) break;
            uint16_t pair = ((uint16_t)b << 8) | (uint16_t)src[i++];
            uint16_t dist = (pair >> 3) & 0x07FF;
            uint16_t len  = (pair & 0x07) + 3;
            if (dist == 0 || dist > o) continue;
            for (uint16_t k = 0; k < len && o < dcap; k++) {
                dst[o] = dst[o - dist];
                o++;
            }
        }
    }
    return o;
}

static bool mobi_open_impl(book_doc_t *doc, FILE *fp) {
    fseek(fp, 0, SEEK_END);
    long fsz = ftell(fp);
    if (fsz < 100) {
        snprintf(doc->err_msg, sizeof(doc->err_msg), "MOBI file too small");
        return false;
    }

    uint8_t pdb[78];
    fseek(fp, 0, SEEK_SET);
    if (fread(pdb, 1, 78, fp) != 78) return false;

    uint16_t num_recs = rd_u16be(pdb + 76);
    if (num_recs < 2 || num_recs > 8192) {
        snprintf(doc->err_msg, sizeof(doc->err_msg), "Invalid PalmDB header");
        return false;
    }

    uint32_t *offs = psram_calloc(num_recs, sizeof(uint32_t));
    if (!offs) return false;
    for (uint16_t i = 0; i < num_recs; i++) {
        uint8_t rec[8];
        if (fread(rec, 1, 8, fp) != 8) { free(offs); return false; }
        offs[i] = rd_u32be(rec);
    }

    uint32_t r0_start = offs[0];
    uint32_t r0_end   = offs[1];
    if (r0_end <= r0_start || r0_end > (uint32_t)fsz || (r0_end - r0_start) < 16) {
        free(offs);
        snprintf(doc->err_msg, sizeof(doc->err_msg), "Corrupt MOBI record 0");
        return false;
    }
    size_t r0_len = r0_end - r0_start;
    if (r0_len > 32768) r0_len = 32768;
    uint8_t *r0 = psram_malloc(r0_len);
    if (!r0) { free(offs); return false; }
    fseek(fp, (long)r0_start, SEEK_SET);
    if (fread(r0, 1, r0_len, fp) != r0_len) { free(r0); free(offs); return false; }

    uint16_t comp = rd_u16be(r0 + 0);
    uint32_t text_len = rd_u32be(r0 + 4);
    uint16_t text_recs = rd_u16be(r0 + 8);
    uint16_t enc_type = rd_u16be(r0 + 12);

    if (enc_type != 0) {
        free(r0); free(offs);
        snprintf(doc->err_msg, sizeof(doc->err_msg), "DRM-encrypted MOBI unsupported");
        return false;
    }
    if (comp != 1 && comp != 2) {
        free(r0); free(offs);
        snprintf(doc->err_msg, sizeof(doc->err_msg), "HUFF/CDIC MOBI: convert to EPUB");
        return false;
    }

    uint32_t extra_flags = 0;
    if (r0_len >= 132 && memcmp(r0 + 16, "MOBI", 4) == 0) {
        uint32_t m_hdr_len = rd_u32be(r0 + 20);
        uint32_t fn_off    = rd_u32be(r0 + 84);
        uint32_t fn_len    = rd_u32be(r0 + 88);
        if (fn_off > 0 && fn_len > 0 && fn_off + fn_len <= r0_len) {
            size_t tl = (fn_len < sizeof(doc->title) - 1) ? fn_len : (sizeof(doc->title) - 1);
            memcpy(doc->title, r0 + fn_off, tl);
            doc->title[tl] = '\0';
        }
        if (m_hdr_len >= 228 && r0_len >= 244) {
            extra_flags = rd_u32be(r0 + 240);
        }
    }
    if (!doc->title[0]) {
        memcpy(doc->title, pdb, 31);
        doc->title[31] = '\0';
    }
    free(r0);

    if (text_recs >= num_recs) text_recs = num_recs - 1;
    if (text_recs == 0) {
        free(offs);
        snprintf(doc->err_msg, sizeof(doc->err_msg), "MOBI has no text records");
        return false;
    }

    mobi_impl_t *mi = calloc(1, sizeof(mobi_impl_t));
    if (!mi) { free(offs); return false; }
    mi->fp             = fp;
    mi->compression    = comp;
    mi->text_rec_cnt   = text_recs;
    mi->text_len       = text_len;
    mi->extra_flags    = extra_flags;
    mi->rec_offs       = offs;
    mi->num_recs       = num_recs;
    mi->file_sz        = (uint32_t)fsz;
    mi->recs_per_chunk = 16;

    int nch = (text_recs + mi->recs_per_chunk - 1) / mi->recs_per_chunk;
    if (nch > BOOK_MAX_CHAPTERS) {
        mi->recs_per_chunk = (text_recs + BOOK_MAX_CHAPTERS - 1) / BOOK_MAX_CHAPTERS;
        nch = (text_recs + mi->recs_per_chunk - 1) / mi->recs_per_chunk;
    }

    doc->chapters = psram_calloc((size_t)nch, sizeof(book_chapter_t));
    if (!doc->chapters) { free(offs); free(mi); return false; }
    for (int c = 0; c < nch; c++) {
        uint32_t r_start = 1 + (uint32_t)c * mi->recs_per_chunk;
        uint32_t r_cnt   = mi->recs_per_chunk;
        if (r_start + r_cnt > (uint32_t)text_recs + 1) r_cnt = (uint32_t)text_recs + 1 - r_start;
        doc->chapters[c].byte_start = r_start;
        doc->chapters[c].byte_len   = r_cnt;
        snprintf(doc->chapters[c].title, sizeof(doc->chapters[c].title), "Part %d / %d", c + 1, nch);
    }
    doc->chapter_count = nch;
    doc->impl = mi;
    return true;
}

static char *mobi_load_chunk(const mobi_impl_t *mi, uint32_t first_rec, uint32_t rec_cnt, size_t *out_len) {
    size_t raw_cap = (size_t)rec_cnt * 4200 + 256;
    uint8_t *raw = psram_malloc(raw_cap);
    if (!raw) return NULL;

    size_t raw_len = 0;
    uint8_t *tmp = psram_malloc(16384);
    if (!tmp) { free(raw); return NULL; }

    for (uint32_t k = 0; k < rec_cnt; k++) {
        uint32_t ri = first_rec + k;
        if (ri >= mi->num_recs) break;
        uint32_t r_start = mi->rec_offs[ri];
        uint32_t r_end   = (ri + 1 < mi->num_recs) ? mi->rec_offs[ri + 1] : mi->file_sz;
        if (r_end <= r_start) continue;
        size_t r_sz = r_end - r_start;
        if (r_sz > 16384) r_sz = 16384;
        fseek(mi->fp, (long)r_start, SEEK_SET);
        if (fread(tmp, 1, r_sz, mi->fp) != r_sz) break;

        r_sz = mobi_trim_trailing(tmp, r_sz, mi->extra_flags);
        if (mi->compression == 1) {
            size_t take = (raw_len + r_sz < raw_cap) ? r_sz : (raw_cap - raw_len - 1);
            memcpy(raw + raw_len, tmp, take);
            raw_len += take;
        } else {
            size_t dec = palmdoc_decompress(tmp, r_sz, raw + raw_len, raw_cap - raw_len - 1);
            raw_len += dec;
        }
    }
    free(tmp);
    raw[raw_len] = '\0';

    char *plain = html_to_plain_text((const char *)raw, raw_len, out_len);
    free(raw);
    return plain;
}

// ---------- TXT / MD Streaming Chunk Engine ----------

typedef struct {
    FILE    *fp;
    uint32_t file_sz;
} txt_impl_t;

static bool txt_open_impl(book_doc_t *doc, FILE *fp) {
    fseek(fp, 0, SEEK_END);
    long fsz = ftell(fp);
    if (fsz <= 0) {
        snprintf(doc->err_msg, sizeof(doc->err_msg), "Empty text file");
        return false;
    }

    txt_impl_t *ti = calloc(1, sizeof(txt_impl_t));
    if (!ti) return false;
    ti->fp = fp;
    ti->file_sz = (uint32_t)fsz;

    uint32_t chunk = CHUNK_BYTES_VIRTUAL;
    int nch = (int)((ti->file_sz + chunk - 1) / chunk);
    if (nch > BOOK_MAX_CHAPTERS) {
        chunk = (ti->file_sz + BOOK_MAX_CHAPTERS - 1) / BOOK_MAX_CHAPTERS;
        nch = (int)((ti->file_sz + chunk - 1) / chunk);
    }

    doc->chapters = psram_calloc((size_t)nch, sizeof(book_chapter_t));
    if (!doc->chapters) { free(ti); return false; }

    uint32_t pos = 0;
    int actual = 0;
    while (pos < ti->file_sz && actual < nch) {
        uint32_t end = pos + chunk;
        if (end >= ti->file_sz) {
            end = ti->file_sz;
        } else {
            uint8_t probe[512];
            fseek(fp, (long)end, SEEK_SET);
            size_t rd = fread(probe, 1, sizeof(probe), fp);
            size_t extra = 0;
            for (size_t k = 0; k < rd; k++) {
                if (probe[k] == '\n') { extra = k + 1; break; }
            }
            if (extra == 0) {
                while (extra < rd && (probe[extra] & 0xC0) == 0x80) extra++;
            }
            end += (uint32_t)extra;
            if (end > ti->file_sz) end = ti->file_sz;
        }
        doc->chapters[actual].byte_start = pos;
        doc->chapters[actual].byte_len   = end - pos;
        snprintf(doc->chapters[actual].title, sizeof(doc->chapters[actual].title),
                 "Part %d (%lu%%)", actual + 1,
                 (unsigned long)((uint64_t)pos * 100 / ti->file_sz));
        actual++;
        pos = end;
    }

    doc->chapter_count = actual;
    doc->impl = ti;
    return true;
}

// ---------- Public Shelf Scanner & Document API ----------

static bool detect_format(const char *name, book_fmt_t *out_fmt) {
    const char *dot = strrchr(name, '.');
    if (!dot) return false;
    if (strcasecmp(dot, ".epub") == 0) { *out_fmt = BOOK_FMT_EPUB; return true; }
    if (strcasecmp(dot, ".mobi") == 0 || strcasecmp(dot, ".prc") == 0) { *out_fmt = BOOK_FMT_MOBI; return true; }
    if (strcasecmp(dot, ".txt") == 0 || strcasecmp(dot, ".md") == 0) { *out_fmt = BOOK_FMT_TXT; return true; }
    return false;
}

static void make_display_name(const char *base_fn, char *out, size_t out_sz) {
    char tmp[256];
    utf8_strlcpy(tmp, sizeof(tmp), base_fn);
    size_t tl = strlen(tmp);
    if (tl > 11 && strcasecmp(tmp + tl - 11, ".kepub.epub") == 0) {
        tmp[tl - 11] = '\0';
    } else {
        char *dot = strrchr(tmp, '.');
        if (dot) *dot = '\0';
    }
    tl = strlen(tmp);
    while (tl > 0 && tmp[tl - 1] == ' ') tmp[--tl] = '\0';
    utf8_strlcpy(out, out_sz, tmp);
}

const char *book_fmt_tag(book_fmt_t fmt) {
    switch (fmt) {
        case BOOK_FMT_EPUB: return "EPUB";
        case BOOK_FMT_MOBI: return "MOBI";
        default:            return "TXT";
    }
}

static int cmp_shelf(const void *a, const void *b) {
    const book_shelf_item_t *aa = (const book_shelf_item_t *)a;
    const book_shelf_item_t *bb = (const book_shelf_item_t *)b;
    return strcasecmp(aa->display_name, bb->display_name);
}

static void scan_dir_rec(const char *dir_path, const char *rel_prefix, int depth,
                         book_shelf_item_t *out, int max_items, int *count) {
    if (depth > 2 || *count >= max_items) return;
    DIR *dir = opendir(dir_path);
    if (!dir) return;

    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL && *count < max_items) {
        if (ent->d_name[0] == '.') continue; // skip macOS ._ files & hidden folders

        char full[320];
        int n = snprintf(full, sizeof(full), "%s/%s", dir_path, ent->d_name);
        if (n < 0 || (size_t)n >= sizeof(full)) continue;

        struct stat st;
        if (stat(full, &st) != 0) continue;

        char rel[256];
        if (rel_prefix && rel_prefix[0]) {
            int rn = snprintf(rel, sizeof(rel), "%s/%s", rel_prefix, ent->d_name);
            if (rn < 0 || (size_t)rn >= sizeof(rel)) continue;
        } else {
            utf8_strlcpy(rel, sizeof(rel), ent->d_name);
        }

        if (S_ISDIR(st.st_mode)) {
            scan_dir_rec(full, rel, depth + 1, out, max_items, count);
            continue;
        }
        if (!S_ISREG(st.st_mode)) continue;

        book_fmt_t fmt;
        if (!detect_format(ent->d_name, &fmt)) continue;

        book_shelf_item_t *it = &out[*count];
        memset(it, 0, sizeof(*it));
        utf8_strlcpy(it->filename, sizeof(it->filename), rel);
        utf8_strlcpy(it->path, sizeof(it->path), full);
        make_display_name(ent->d_name, it->display_name, sizeof(it->display_name));
        it->fmt = fmt;
        it->size_bytes = (uint32_t)st.st_size;
        (*count)++;
    }
    closedir(dir);
}

int book_scan_shelf(book_shelf_item_t *out, int max_items) {
    if (!byok_sd_is_mounted() || !out || max_items <= 0) return 0;
    mkdir(BOOKS_DIR, 0775);

    int count = 0;
    scan_dir_rec(BOOKS_DIR, "", 0, out, max_items, &count);
    if (count > 1) qsort(out, (size_t)count, sizeof(book_shelf_item_t), cmp_shelf);
    return count;
}

bool book_load_chapter(book_doc_t *doc, int chapter_idx, size_t init_offset) {
    if (!doc || !doc->open || chapter_idx < 0 || chapter_idx >= doc->chapter_count) return false;

    free(doc->text_buf);
    doc->text_buf = NULL;
    doc->text_len = 0;

    const book_chapter_t *ch = &doc->chapters[chapter_idx];
    size_t len = 0;
    char *plain = NULL;

    if (doc->fmt == BOOK_FMT_EPUB) {
        const epub_impl_t *ep = (const epub_impl_t *)doc->impl;
        const zip_entry_t *ze = zip_find_entry(ep, ch->zip_path);
        if (ze) {
            plain = zip_extract_html_plain(ep, ze, &len);
        }
    } else if (doc->fmt == BOOK_FMT_MOBI) {
        const mobi_impl_t *mi = (const mobi_impl_t *)doc->impl;
        plain = mobi_load_chunk(mi, ch->byte_start, ch->byte_len, &len);
    } else {
        const txt_impl_t *ti = (const txt_impl_t *)doc->impl;
        char *raw = psram_malloc(ch->byte_len + 1);
        if (raw) {
            fseek(ti->fp, (long)ch->byte_start, SEEK_SET);
            size_t rd = fread(raw, 1, ch->byte_len, ti->fp);
            raw[rd] = '\0';
            plain = normalize_plain_text(raw, rd, &len);
            free(raw);
        }
    }

    if (!plain) {
        plain = psram_malloc(32);
        if (plain) {
            snprintf(plain, 32, "[Empty chapter]");
            len = strlen(plain);
        }
    }

    doc->text_buf    = plain;
    doc->text_len    = len;
    doc->cur_chapter = chapter_idx;
    doc->cur_offset  = (init_offset < len) ? init_offset : 0;

    while (doc->cur_offset > 0 && doc->cur_offset < doc->text_len &&
           ((uint8_t)doc->text_buf[doc->cur_offset] & 0xC0) == 0x80) {
        doc->cur_offset--;
    }

    ESP_LOGI(TAG, "Loaded %s ch %d/%d (%u B)", doc->filename, chapter_idx + 1,
             doc->chapter_count, (unsigned)doc->text_len);
    return true;
}

bool book_open(book_doc_t *doc, const char *path, int init_chapter, size_t init_offset) {
    book_close(doc);
    memset(doc, 0, sizeof(*doc));
    if (!path || !path[0]) return false;

    const char *base = strrchr(path, '/');
    base = base ? (base + 1) : path;
    if (!detect_format(base, &doc->fmt)) {
        snprintf(doc->err_msg, sizeof(doc->err_msg), "Unsupported format");
        return false;
    }

    utf8_strlcpy(doc->path, sizeof(doc->path), path);
    // Use relative key from BOOKS_DIR as bookmark key (keeps subfolders unique)
    size_t bdir_len = strlen(BOOKS_DIR);
    if (strncmp(path, BOOKS_DIR, bdir_len) == 0 && path[bdir_len] == '/') {
        utf8_strlcpy(doc->filename, sizeof(doc->filename), path + bdir_len + 1);
    } else {
        utf8_strlcpy(doc->filename, sizeof(doc->filename), base);
    }
    make_display_name(base, doc->title, sizeof(doc->title));

    FILE *fp = fopen(path, "rb");
    if (!fp) {
        snprintf(doc->err_msg, sizeof(doc->err_msg), "Cannot open file");
        return false;
    }

    bool ok = false;
    if (doc->fmt == BOOK_FMT_EPUB) ok = epub_open_impl(doc, fp);
    else if (doc->fmt == BOOK_FMT_MOBI) ok = mobi_open_impl(doc, fp);
    else ok = txt_open_impl(doc, fp);

    if (!ok) {
        fclose(fp);
        return false;
    }

    doc->open = true;
    if (init_chapter < 0 || init_chapter >= doc->chapter_count) {
        init_chapter = 0;
        init_offset = 0;
    }
    book_load_chapter(doc, init_chapter, init_offset);

    // If first EPUB chapter is an empty cover image page, advance cleanly to first text chapter
    if (doc->fmt == BOOK_FMT_EPUB && init_chapter == 0 && init_offset == 0) {
        int tries = 0;
        while (doc->text_len < 16 && doc->cur_chapter + 1 < doc->chapter_count && tries < 6) {
            book_load_chapter(doc, doc->cur_chapter + 1, 0);
            tries++;
        }
    }
    return true;
}

void book_close(book_doc_t *doc) {
    if (!doc) return;
    if (doc->impl) {
        if (doc->fmt == BOOK_FMT_EPUB) {
            epub_impl_t *ep = (epub_impl_t *)doc->impl;
            if (ep->fp) fclose(ep->fp);
            free(ep->entries);
            free(ep);
        } else if (doc->fmt == BOOK_FMT_MOBI) {
            mobi_impl_t *mi = (mobi_impl_t *)doc->impl;
            if (mi->fp) fclose(mi->fp);
            free(mi->rec_offs);
            free(mi);
        } else {
            txt_impl_t *ti = (txt_impl_t *)doc->impl;
            if (ti->fp) fclose(ti->fp);
            free(ti);
        }
        doc->impl = NULL;
    }
    free(doc->chapters);
    free(doc->text_buf);
    memset(doc, 0, sizeof(*doc));
}

int book_progress_permille(const book_doc_t *doc) {
    if (!doc || !doc->open || doc->chapter_count <= 0) return 0;
    double ch_frac = (doc->text_len > 0) ? ((double)doc->cur_offset / (double)doc->text_len) : 0.0;
    if (ch_frac > 1.0) ch_frac = 1.0;
    double tot = ((double)doc->cur_chapter + ch_frac) / (double)doc->chapter_count;
    int pm = (int)(tot * 1000.0 + 0.5);
    if (pm < 0) pm = 0;
    if (pm > 1000) pm = 1000;
    return pm;
}

// ---------- Per-Book Bookmark Persistence (/sdcard/config/reader_state.json) ----------

static cJSON *load_state_root(void) {
    FILE *f = fopen(READER_STATE_PATH, "rb");
    if (!f) return cJSON_CreateObject();
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    cJSON *root = NULL;
    if (sz > 0 && sz < 131072) {
        char *buf = psram_malloc((size_t)sz + 1);
        if (buf) {
            size_t rd = fread(buf, 1, (size_t)sz, f);
            buf[rd] = '\0';
            root = cJSON_Parse(buf);
            free(buf);
        }
    }
    fclose(f);
    return root ? root : cJSON_CreateObject();
}

bool book_state_load(const char *filename, int *out_chapter, size_t *out_offset) {
    if (!byok_sd_is_mounted() || !filename || !filename[0]) return false;
    cJSON *root = load_state_root();
    if (!root) return false;
    bool ok = false;
    cJSON *ent = cJSON_GetObjectItem(root, filename);
    if (cJSON_IsObject(ent)) {
        cJSON *jc = cJSON_GetObjectItem(ent, "ch");
        cJSON *jo = cJSON_GetObjectItem(ent, "off");
        if (cJSON_IsNumber(jc) && cJSON_IsNumber(jo)) {
            if (out_chapter) *out_chapter = jc->valueint;
            if (out_offset) *out_offset = (size_t)jo->valuedouble;
            ok = true;
        }
    }
    cJSON_Delete(root);
    return ok;
}

void book_state_save(const char *filename, int chapter, size_t offset) {
    if (!byok_sd_is_mounted() || !filename || !filename[0]) return;
    byok_sd_ensure_dirs();
    cJSON *root = load_state_root();
    if (!root) return;

    cJSON *ent = cJSON_CreateObject();
    cJSON_AddNumberToObject(ent, "ch", chapter);
    cJSON_AddNumberToObject(ent, "off", (double)offset);
    if (cJSON_HasObjectItem(root, filename)) {
        cJSON_ReplaceItemInObject(root, filename, ent);
    } else {
        cJSON_AddItemToObject(root, filename, ent);
    }

    char *out = cJSON_Print(root);
    if (out) {
        FILE *f = fopen(READER_STATE_PATH, "wb");
        if (f) {
            fwrite(out, 1, strlen(out), f);
            fclose(f);
        }
        free(out);
    }
    cJSON_Delete(root);
}
