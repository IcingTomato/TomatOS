// TomatOS Native E-Book Engine: EPUB (ZIP + ROM miniz tinfl), MOBI/PRC (PalmDOC LZ77), TXT/MD
// Zero external libraries required; uses ESP32-S3 ROM tinfl_decompress_mem_to_mem() + 2 MB PSRAM.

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
#define MAX_ZIP_ENTRIES       512
#define MAX_CHAPTER_RAW       (512 * 1024)

// ---------- Endian Helpers ----------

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

// ---------- UTF-8 & HTML -> Clean Plain Text Converter ----------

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

static void decode_html_entity(const char *ent, size_t len, char *out, size_t *out_len, size_t out_cap) {
    uint32_t cp = 0;
    if (len >= 2 && ent[0] == '#') {
        if (ent[1] == 'x' || ent[1] == 'X') cp = (uint32_t)strtoul(ent + 2, NULL, 16);
        else cp = (uint32_t)strtoul(ent + 1, NULL, 10);
    } else if (len == 4 && strncasecmp(ent, "nbsp", 4) == 0) cp = ' ';
    else if (len == 3 && strncasecmp(ent, "amp", 3) == 0)  cp = '&';
    else if (len == 2 && strncasecmp(ent, "lt", 2) == 0)   cp = '<';
    else if (len == 2 && strncasecmp(ent, "gt", 2) == 0)   cp = '>';
    else if (len == 4 && strncasecmp(ent, "quot", 4) == 0) cp = '"';
    else if (len == 4 && strncasecmp(ent, "apos", 4) == 0) cp = '\'';
    else if (len == 5 && strncasecmp(ent, "mdash", 5) == 0) cp = 0x2014;
    else if (len == 5 && strncasecmp(ent, "ndash", 5) == 0) cp = 0x2013;
    else if (len == 6 && strncasecmp(ent, "hellip", 6) == 0) cp = 0x2026;
    else if (len == 5 && strncasecmp(ent, "ldquo", 5) == 0) cp = 0x201C;
    else if (len == 5 && strncasecmp(ent, "rdquo", 5) == 0) cp = 0x201D;
    else if (len == 5 && strncasecmp(ent, "lsquo", 5) == 0) cp = 0x2018;
    else if (len == 5 && strncasecmp(ent, "rsquo", 5) == 0) cp = 0x2019;
    else if (len == 4 && strncasecmp(ent, "copy", 4) == 0)  cp = 'c';
    else return;

    if (cp > 0 && (*out_len + 4) < out_cap) {
        *out_len += (size_t)encode_utf8(cp, out + *out_len);
    }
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

// Strips XHTML/HTML markup into clean readable UTF-8 paragraphs (returns PSRAM buffer)
static char *html_to_plain_text(const char *src, size_t src_len, size_t *out_len) {
    size_t cap = src_len + 64;
    char *dst = psram_malloc(cap);
    if (!dst) return NULL;

    size_t d = 0;
    size_t i = 0;
    bool skip_block = false; // inside <head>, <style>, <script>, <title>
    char skip_tag[12] = "";
    bool last_space = true;
    int  nl_streak = 2;      // avoid leading blank lines

    while (i < src_len && d + 8 < cap) {
        char c = src[i];
        if (c == '<') {
            // Skip HTML comments <!-- ... -->
            if (i + 3 < src_len && src[i + 1] == '!' && src[i + 2] == '-' && src[i + 3] == '-') {
                const char *ce = strstr(src + i + 4, "-->");
                if (ce && (size_t)(ce - src) < src_len) i = (size_t)(ce - src) + 3;
                else break;
                continue;
            }
            size_t t_end = i + 1;
            while (t_end < src_len && src[t_end] != '>') t_end++;
            if (t_end >= src_len) break;

            // Extract tag name
            size_t k = i + 1;
            bool closing = false;
            if (k < t_end && src[k] == '/') { closing = true; k++; }
            while (k < t_end && isspace((unsigned char)src[k])) k++;
            char tname[16];
            size_t tn = 0;
            while (k < t_end && tn + 1 < sizeof(tname) &&
                   (isalnum((unsigned char)src[k]) || src[k] == ':')) {
                tname[tn++] = src[k++];
            }
            tname[tn] = '\0';

            // Strip namespace prefix if any (e.g. "xhtml:p")
            const char *colon = strchr(tname, ':');
            const char *base_tag = colon ? (colon + 1) : tname;

            if (!skip_block && !closing &&
                (strcasecmp(base_tag, "style") == 0 ||
                 strcasecmp(base_tag, "script") == 0 ||
                 strcasecmp(base_tag, "head") == 0 ||
                 strcasecmp(base_tag, "title") == 0)) {
                // Only enter skip mode if not self-closing "/>"
                if (!(t_end > i + 1 && src[t_end - 1] == '/')) {
                    skip_block = true;
                    snprintf(skip_tag, sizeof(skip_tag), "%.11s", base_tag);
                }
            } else if (skip_block && closing && strcasecmp(base_tag, skip_tag) == 0) {
                skip_block = false;
            } else if (!skip_block && tag_is_block(base_tag)) {
                // Insert clean single newline between paragraphs
                while (d > 0 && dst[d - 1] == ' ') d--;
                if (nl_streak == 0 && d > 0) {
                    dst[d++] = '\n';
                    nl_streak = 1;
                    last_space = true;
                }
            }
            i = t_end + 1;
            continue;
        }

        if (skip_block) {
            i++;
            continue;
        }

        if (c == '&') {
            size_t semi = i + 1;
            while (semi < src_len && semi < i + 10 && src[semi] != ';' && src[semi] != '<') semi++;
            if (semi < src_len && src[semi] == ';') {
                size_t before = d;
                decode_html_entity(src + i + 1, semi - (i + 1), dst, &d, cap);
                if (d > before) {
                    last_space = (dst[d - 1] == ' ');
                    if (!last_space) nl_streak = 0;
                }
                i = semi + 1;
                continue;
            }
        }

        if (c == '\r' || c == '\n' || c == '\t' || c == ' ') {
            if (!last_space && nl_streak == 0) {
                dst[d++] = ' ';
                last_space = true;
            }
            i++;
            continue;
        }

        // Skip UTF-8 BOM
        if ((uint8_t)c == 0xEF && i + 2 < src_len &&
            (uint8_t)src[i + 1] == 0xBB && (uint8_t)src[i + 2] == 0xBF) {
            i += 3;
            continue;
        }

        dst[d++] = c;
        last_space = false;
        nl_streak = 0;
        i++;
    }

    while (d > 0 && (dst[d - 1] == ' ' || dst[d - 1] == '\n')) d--;
    dst[d] = '\0';
    if (out_len) *out_len = d;
    return dst;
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

// ---------- Minimal Native ZIP Reader + ESP32-S3 ROM tinfl DEFLATE ----------

typedef struct {
    char     name[128];
    uint16_t method;
    uint32_t comp_sz;
    uint32_t uncomp_sz;
    uint32_t local_hdr_off;
} zip_entry_t;

typedef struct {
    FILE        *fp;
    zip_entry_t *entries;
    int          count;
} epub_impl_t;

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

    uint16_t total_entries = rd_u16le(tail + eocd_pos + 10);
    uint32_t cd_size       = rd_u32le(tail + eocd_pos + 12);
    uint32_t cd_offset     = rd_u32le(tail + eocd_pos + 16);
    free(tail);

    if (cd_size == 0 || cd_size > (2 * 1024 * 1024) || (long)(cd_offset + cd_size) > file_sz) {
        return false;
    }

    uint8_t *cd = psram_malloc(cd_size);
    if (!cd) return false;
    fseek(fp, (long)cd_offset, SEEK_SET);
    if (fread(cd, 1, cd_size, fp) != cd_size) {
        free(cd);
        return false;
    }

    int alloc_n = (total_entries < MAX_ZIP_ENTRIES) ? total_entries : MAX_ZIP_ENTRIES;
    ep->entries = psram_calloc((size_t)alloc_n, sizeof(zip_entry_t));
    if (!ep->entries) {
        free(cd);
        return false;
    }

    size_t pos = 0;
    int cnt = 0;
    while (pos + 46 <= cd_size && cnt < alloc_n) {
        if (rd_u32le(cd + pos) != 0x02014B50u) break;
        uint16_t method   = rd_u16le(cd + pos + 10);
        uint32_t comp_sz  = rd_u32le(cd + pos + 20);
        uint32_t uncmp_sz = rd_u32le(cd + pos + 24);
        uint16_t name_len = rd_u16le(cd + pos + 28);
        uint16_t ext_len  = rd_u16le(cd + pos + 30);
        uint16_t cmt_len  = rd_u16le(cd + pos + 32);
        uint32_t loc_off  = rd_u32le(cd + pos + 42);

        if (pos + 46 + name_len > cd_size) break;
        zip_entry_t *e = &ep->entries[cnt++];
        size_t take = (name_len < sizeof(e->name) - 1) ? name_len : (sizeof(e->name) - 1);
        memcpy(e->name, cd + pos + 46, take);
        e->name[take] = '\0';
        e->method        = method;
        e->comp_sz       = comp_sz;
        e->uncomp_sz     = uncmp_sz;
        e->local_hdr_off = loc_off;

        pos += 46 + name_len + ext_len + cmt_len;
    }

    ep->count = cnt;
    free(cd);
    return cnt > 0;
}

static const zip_entry_t *zip_find_entry(const epub_impl_t *ep, const char *path) {
    if (!ep || !path) return NULL;
    // Strip leading "./" or "/"
    while (path[0] == '/') path++;
    if (path[0] == '.' && path[1] == '/') path += 2;
    for (int i = 0; i < ep->count; i++) {
        if (strcasecmp(ep->entries[i].name, path) == 0) return &ep->entries[i];
    }
    return NULL;
}

// URL-decode simple %20 etc. in EPUB hrefs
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

static char *zip_extract_entry(const epub_impl_t *ep, const zip_entry_t *e, size_t *out_len) {
    if (!ep || !ep->fp || !e) return NULL;
    if (e->uncomp_sz == 0 || e->uncomp_sz > MAX_CHAPTER_RAW) return NULL;

    uint8_t lhdr[30];
    fseek(ep->fp, (long)e->local_hdr_off, SEEK_SET);
    if (fread(lhdr, 1, 30, ep->fp) != 30 || rd_u32le(lhdr) != 0x04034B50u) return NULL;
    uint16_t fn_len = rd_u16le(lhdr + 26);
    uint16_t ex_len = rd_u16le(lhdr + 28);
    long data_off = (long)e->local_hdr_off + 30 + fn_len + ex_len;

    if (e->method == 0) {
        // STORED (uncompressed)
        char *buf = psram_malloc(e->uncomp_sz + 1);
        if (!buf) return NULL;
        fseek(ep->fp, data_off, SEEK_SET);
        if (fread(buf, 1, e->uncomp_sz, ep->fp) != e->uncomp_sz) {
            free(buf);
            return NULL;
        }
        buf[e->uncomp_sz] = '\0';
        if (out_len) *out_len = e->uncomp_sz;
        return buf;
    } else if (e->method == 8) {
        // DEFLATE -> ESP32-S3 ROM tinfl_decompress_mem_to_mem (raw deflate, flags = 0)
        uint8_t *comp = psram_malloc(e->comp_sz);
        char *out = psram_malloc(e->uncomp_sz + 1);
        if (!comp || !out) {
            free(comp);
            free(out);
            return NULL;
        }
        fseek(ep->fp, data_off, SEEK_SET);
        if (fread(comp, 1, e->comp_sz, ep->fp) != e->comp_sz) {
            free(comp);
            free(out);
            return NULL;
        }
        size_t res = tinfl_decompress_mem_to_mem(out, e->uncomp_sz, comp, e->comp_sz, 0);
        free(comp);
        if (res == TINFL_DECOMPRESS_MEM_TO_MEM_FAILED) {
            ESP_LOGW(TAG, "DEFLATE failed for %s", e->name);
            free(out);
            return NULL;
        }
        out[res] = '\0';
        if (out_len) *out_len = res;
        return out;
    }
    return NULL;
}

// ---------- Minimal XML Attribute / Tag Helpers for EPUB container/OPF/NCX ----------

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
    // Strip fragment "#..."
    char clean[128];
    snprintf(clean, sizeof(clean), "%.127s", href);
    char *hash = strchr(clean, '#');
    if (hash) *hash = '\0';
    url_decode_inplace(clean);

    char raw[192];
    if (base_dir && base_dir[0] && clean[0] != '/') {
        snprintf(raw, sizeof(raw), "%s/%s", base_dir, clean);
    } else {
        snprintf(raw, sizeof(raw), "%s", clean[0] == '/' ? clean + 1 : clean);
    }

    // Resolve ".." segments cleanly
    char *parts[16];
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
            if (np < 16) parts[np++] = tok;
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

typedef struct {
    char id[48];
    char href[128];
} opf_manifest_item_t;

static void epub_apply_ncx_titles(book_doc_t *doc, const epub_impl_t *ep, const char *opf_dir, const char *ncx_href) {
    char ncx_path[128];
    join_zip_path(opf_dir, ncx_href, ncx_path, sizeof(ncx_path));
    const zip_entry_t *ze = zip_find_entry(ep, ncx_path);
    if (!ze) return;
    size_t nlen = 0;
    char *ncx = zip_extract_entry(ep, ze, &nlen);
    if (!ncx) return;

    char ncx_dir[96] = "";
    const char *sl = strrchr(ncx_path, '/');
    if (sl) {
        size_t dl = (size_t)(sl - ncx_path);
        if (dl >= sizeof(ncx_dir)) dl = sizeof(ncx_dir) - 1;
        memcpy(ncx_dir, ncx_path, dl);
        ncx_dir[dl] = '\0';
    }

    // Walk <navPoint> -> <text>...</text> and <content src="..."/>
    const char *p = ncx;
    while ((p = strstr(p, "<navPoint")) != NULL) {
        const char *np_end = strstr(p, "</navPoint");
        const char *next_np = strstr(p + 9, "<navPoint");
        const char *lim = (next_np && (!np_end || next_np < np_end)) ? next_np : np_end;
        if (!lim) lim = ncx + nlen;

        const char *ts = strstr(p, "<text>");
        const char *te = (ts && ts < lim) ? strstr(ts + 6, "</text>") : NULL;
        const char *cs = strstr(p, "<content");
        const char *ce = (cs && cs < lim) ? strchr(cs, '>') : NULL;

        if (ts && te && te < lim && cs && ce && ce < lim) {
            char label[64] = "";
            size_t ll = (size_t)(te - (ts + 6));
            if (ll >= sizeof(label)) ll = sizeof(label) - 1;
            memcpy(label, ts + 6, ll);
            label[ll] = '\0';
            // Trim whitespace
            char *s = label;
            while (*s && isspace((unsigned char)*s)) s++;
            size_t slen = strlen(s);
            while (slen > 0 && isspace((unsigned char)s[slen - 1])) s[--slen] = '\0';

            char src_attr[128] = "";
            if (s[0] && xml_get_attr(cs, ce, "src", src_attr, sizeof(src_attr))) {
                char full[128];
                join_zip_path(ncx_dir, src_attr, full, sizeof(full));
                for (int i = 0; i < doc->chapter_count; i++) {
                    if (strcasecmp(doc->chapters[i].zip_path, full) == 0) {
                        snprintf(doc->chapters[i].title, sizeof(doc->chapters[i].title), "%.63s", s);
                        break;
                    }
                }
            }
        }
        p += 9;
    }
    free(ncx);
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
    char opf_path[128] = "";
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
                snprintf(opf_path, sizeof(opf_path), "%.127s", ep->entries[i].name);
                break;
            }
        }
    }

    char opf_dir[96] = "";
    const char *sl = strrchr(opf_path, '/');
    if (sl) {
        size_t dl = (size_t)(sl - opf_path);
        if (dl >= sizeof(opf_dir)) dl = sizeof(opf_dir) - 1;
        memcpy(opf_dir, opf_path, dl);
        opf_dir[dl] = '\0';
    }

    // 2. Parse OPF: <dc:title>, <manifest> items, <spine> reading order
    const zip_entry_t *opf_ent = opf_path[0] ? zip_find_entry(ep, opf_path) : NULL;
    char *opf = opf_ent ? zip_extract_entry(ep, opf_ent, NULL) : NULL;

    doc->chapters = psram_calloc(BOOK_MAX_CHAPTERS, sizeof(book_chapter_t));
    if (!doc->chapters) {
        free(opf);
        free(ep->entries);
        free(ep);
        return false;
    }

    if (opf) {
        // Extract <dc:title>...</dc:title>
        const char *ts = strstr(opf, "title>");
        if (ts) {
            ts += 6;
            const char *te = strchr(ts, '<');
            if (te && te > ts) {
                size_t tl = (size_t)(te - ts);
                if (tl >= sizeof(doc->title)) tl = sizeof(doc->title) - 1;
                memcpy(doc->title, ts, tl);
                doc->title[tl] = '\0';
            }
        }

        // Collect manifest items
        const int MAX_MAN = 256;
        opf_manifest_item_t *man = psram_calloc((size_t)MAX_MAN, sizeof(opf_manifest_item_t));
        int man_n = 0;
        char ncx_href[128] = "";

        const char *p = opf;
        while (man && (p = strstr(p, "<item")) != NULL) {
            if (!isspace((unsigned char)p[5])) { p += 5; continue; }
            const char *pe = strchr(p, '>');
            if (!pe) break;
            char id[48] = "", href[128] = "", mtype[64] = "";
            xml_get_attr(p, pe, "id", id, sizeof(id));
            xml_get_attr(p, pe, "href", href, sizeof(href));
            xml_get_attr(p, pe, "media-type", mtype, sizeof(mtype));
            if (id[0] && href[0] && man_n < MAX_MAN) {
                snprintf(man[man_n].id, sizeof(man[man_n].id), "%.47s", id);
                snprintf(man[man_n].href, sizeof(man[man_n].href), "%.127s", href);
                man_n++;
            }
            if (!ncx_href[0] && (strstr(mtype, "dtbncx") || strstr(href, ".ncx"))) {
                snprintf(ncx_href, sizeof(ncx_href), "%.127s", href);
            }
            p = pe + 1;
        }

        // Collect <itemref idref="..."/> from spine
        p = strstr(opf, "<spine");
        if (!p) p = opf;
        while (man && (p = strstr(p, "<itemref")) != NULL && doc->chapter_count < BOOK_MAX_CHAPTERS) {
            const char *pe = strchr(p, '>');
            if (!pe) break;
            char idref[48] = "";
            if (xml_get_attr(p, pe, "idref", idref, sizeof(idref))) {
                for (int m = 0; m < man_n; m++) {
                    if (strcmp(man[m].id, idref) == 0) {
                        book_chapter_t *ch = &doc->chapters[doc->chapter_count];
                        join_zip_path(opf_dir, man[m].href, ch->zip_path, sizeof(ch->zip_path));
                        if (zip_find_entry(ep, ch->zip_path)) {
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

        if (ncx_href[0]) {
            epub_apply_ncx_titles(doc, ep, opf_dir, ncx_href);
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
                book_chapter_t *ch = &doc->chapters[doc->chapter_count];
                snprintf(ch->zip_path, sizeof(ch->zip_path), "%.127s", nm);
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

// Strip trailing PalmDB MOBI extra data bytes (multibyte overlap etc.) per extra_flags
static size_t mobi_trim_trailing(const uint8_t *buf, size_t len, uint32_t extra_flags) {
    if (extra_flags == 0 || len == 0) return len;
    uint32_t f = extra_flags >> 1;
    while (f) {
        if (f & 1) {
            // Backward-encoded variable-length integer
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

// Classic PalmDOC LZ77 decompression (used by ~90% of unencrypted .mobi/.prc files)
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
            // 0x80..0xBF: 2-byte LZ77 (distance, length)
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

    // Read Record 0 (PalmDOC + MOBI Header)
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

    // Optional MOBI header title + extra_data_flags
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
        // Fallback to PDB 32-byte name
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
    mi->fp           = fp;
    mi->compression  = comp;
    mi->text_rec_cnt = text_recs;
    mi->text_len     = text_len;
    mi->extra_flags  = extra_flags;
    mi->rec_offs     = offs;
    mi->num_recs     = num_recs;
    mi->file_sz      = (uint32_t)fsz;
    mi->recs_per_chunk = 16; // 16 * 4 KB = ~64 KB uncompressed per virtual chapter!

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

    // MOBI body is HTML — strip tags cleanly to plain UTF-8!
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
            // Snap chunk boundary to next newline (up to +512 bytes) so we never split a UTF-8 char or line!
            uint8_t probe[512];
            fseek(fp, (long)end, SEEK_SET);
            size_t rd = fread(probe, 1, sizeof(probe), fp);
            size_t extra = 0;
            for (size_t k = 0; k < rd; k++) {
                if (probe[k] == '\n') { extra = k + 1; break; }
            }
            if (extra == 0) {
                // At least avoid mid-UTF-8 continuation byte (0x80..0xBF)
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
    return strcasecmp(aa->filename, bb->filename);
}

int book_scan_shelf(book_shelf_item_t *out, int max_items) {
    if (!byok_sd_is_mounted() || !out || max_items <= 0) return 0;
    mkdir(BOOKS_DIR, 0775);

    DIR *dir = opendir(BOOKS_DIR);
    if (!dir) return 0;

    int count = 0;
    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL && count < max_items) {
        if (ent->d_name[0] == '.') continue; // skip macOS ._ files & hidden entries
        book_fmt_t fmt;
        if (!detect_format(ent->d_name, &fmt)) continue;

        book_shelf_item_t *it = &out[count];
        memset(it, 0, sizeof(*it));
        snprintf(it->filename, sizeof(it->filename), "%.127s", ent->d_name);
        snprintf(it->path, sizeof(it->path), "%s/%.127s", BOOKS_DIR, ent->d_name);
        it->fmt = fmt;

        // Clean display title without extension
        snprintf(it->display_name, sizeof(it->display_name), "%.95s", ent->d_name);
        char *dot = strrchr(it->display_name, '.');
        if (dot) *dot = '\0';

        struct stat st;
        if (stat(it->path, &st) == 0 && S_ISREG(st.st_mode)) {
            it->size_bytes = (uint32_t)st.st_size;
            count++;
        }
    }
    closedir(dir);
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
        size_t raw_len = 0;
        char *raw = ze ? zip_extract_entry(ep, ze, &raw_len) : NULL;
        if (raw) {
            plain = html_to_plain_text(raw, raw_len, &len);
            free(raw);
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

    // Avoid landing on a UTF-8 continuation byte if offset was restored from older file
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

    snprintf(doc->path, sizeof(doc->path), "%.191s", path);
    snprintf(doc->filename, sizeof(doc->filename), "%.127s", base);
    snprintf(doc->title, sizeof(doc->title), "%.95s", base);
    char *dot = strrchr(doc->title, '.');
    if (dot) *dot = '\0';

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

    // If first EPUB chapter is an empty cover image page, advance cleanly to first text chapter!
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
    if (sz > 0 && sz < 32768) {
        char *buf = malloc((size_t)sz + 1);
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
