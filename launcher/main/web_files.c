// TomatOS Wireless SD Card Server:
//   - http://<IP>/      : Built-in Web File Manager + Online Text/JSON Editor + File Upload/Download/Delete/Rename
//   - http://<IP>/dav/  : Full Read-Write WebDAV server (mount natively in macOS Finder Cmd+K or Windows Explorer!)

#include "web_files.h"
#include "byok_bsp.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "cJSON.h"
#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "esp_log.h"

static const char *TAG = "web_files";

static httpd_handle_t s_srv = NULL;
static uint32_t       s_reqs = 0;
static char           s_last_op[64] = "Ready";

static void note_op(const char *method, const char *rel) {
    s_reqs++;
    snprintf(s_last_op, sizeof(s_last_op), "%s %.48s", method, rel && rel[0] ? rel : "/");
}

static int hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static void url_decode(const char *src, char *dst, size_t dst_sz, bool plus_is_space) {
    size_t j = 0;
    for (size_t i = 0; src[i] && j + 1 < dst_sz; i++) {
        if (src[i] == '%' && src[i + 1] && src[i + 2]) {
            int h1 = hex_val(src[i + 1]);
            int h2 = hex_val(src[i + 2]);
            if (h1 >= 0 && h2 >= 0) {
                dst[j++] = (char)((h1 << 4) | h2);
                i += 2;
                continue;
            }
        }
        if (plus_is_space && src[i] == '+') dst[j++] = ' ';
        else dst[j++] = src[i];
    }
    dst[j] = 0;
}

// Convert relative path ("/", "/config/wifi.json") -> "/sdcard" or "/sdcard/config/wifi.json"
// Rejects any ".." traversal component.
static bool rel_to_sd_path(const char *rel_in, char *out, size_t out_sz) {
    if (!rel_in) rel_in = "/";
    char clean[256];
    size_t len = 0;
    while (*rel_in == '/') rel_in++;
    while (*rel_in && len + 1 < sizeof(clean)) {
        // Collapse repeated slashes
        if (*rel_in == '/' && (len == 0 || clean[len - 1] == '/')) {
            rel_in++;
            continue;
        }
        clean[len++] = *rel_in++;
    }
    while (len > 0 && clean[len - 1] == '/') len--;
    clean[len] = 0;

    // Reject path traversal
    const char *p = clean;
    while (*p) {
        const char *slash = strchr(p, '/');
        size_t seg_len = slash ? (size_t)(slash - p) : strlen(p);
        if (seg_len == 2 && p[0] == '.' && p[1] == '.') return false;
        if (!slash) break;
        p = slash + 1;
    }

    if (len == 0) {
        snprintf(out, out_sz, "%s", BYOK_SD_MOUNT);
    } else {
        if (strlen(BYOK_SD_MOUNT) + 1 + len >= out_sz) return false;
        snprintf(out, out_sz, "%s/%s", BYOK_SD_MOUNT, clean);
    }
    return true;
}

static bool rm_rf(const char *path) {
    struct stat st;
    if (stat(path, &st) != 0) return false;
    if (!S_ISDIR(st.st_mode)) {
        return unlink(path) == 0;
    }
    DIR *d = opendir(path);
    if (!d) return false;
    struct dirent *de;
    char child[320];
    while ((de = readdir(d)) != NULL) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
        snprintf(child, sizeof(child), "%.200s/%.110s", path, de->d_name);
        rm_rf(child);
    }
    closedir(d);
    return rmdir(path) == 0;
}

static void drain_req_body(httpd_req_t *req) {
    int rem = req->content_len;
    char tmp[128];
    while (rem > 0) {
        int r = httpd_req_recv(req, tmp, rem > (int)sizeof(tmp) ? (int)sizeof(tmp) : rem);
        if (r <= 0) break;
        rem -= r;
    }
}

static uint8_t *alloc_io_buf(size_t sz) {
    uint8_t *b = heap_caps_malloc(sz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return b ? b : malloc(sz);
}

static esp_err_t stream_file_to_resp(httpd_req_t *req, const char *sd_path, bool head_only, bool as_download) {
    struct stat st;
    if (stat(sd_path, &st) != 0 || S_ISDIR(st.st_mode)) {
        httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "Not found");
        return ESP_OK;
    }
    char clen[24];
    snprintf(clen, sizeof(clen), "%ld", (long)st.st_size);
    httpd_resp_set_hdr(req, "Content-Length", clen);
    if (as_download) {
        const char *bn = strrchr(sd_path, '/');
        bn = bn ? bn + 1 : sd_path;
        char disp[160];
        snprintf(disp, sizeof(disp), "attachment; filename=\"%.120s\"", bn);
        httpd_resp_set_hdr(req, "Content-Disposition", disp);
        httpd_resp_set_type(req, "application/octet-stream");
    } else {
        httpd_resp_set_type(req, "application/octet-stream");
    }
    if (head_only) {
        httpd_resp_send(req, "", 0);
        return ESP_OK;
    }

    FILE *f = fopen(sd_path, "rb");
    if (!f) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Open failed");
        return ESP_OK;
    }
    uint8_t *buf = alloc_io_buf(4096);
    if (!buf) {
        fclose(f);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "OOM");
        return ESP_OK;
    }
    size_t rd;
    esp_err_t err = ESP_OK;
    while ((rd = fread(buf, 1, 4096, f)) > 0) {
        err = httpd_resp_send_chunk(req, (const char *)buf, (ssize_t)rd);
        if (err != ESP_OK) break;
    }
    if (err == ESP_OK) {
        httpd_resp_send_chunk(req, NULL, 0);
    }
    free(buf);
    fclose(f);
    return err;
}

static esp_err_t stream_req_to_file(httpd_req_t *req, const char *sd_path) {
    FILE *f = fopen(sd_path, "wb");
    if (!f) {
        drain_req_body(req);
        return ESP_FAIL;
    }
    uint8_t *buf = alloc_io_buf(4096);
    if (!buf) {
        fclose(f);
        drain_req_body(req);
        return ESP_ERR_NO_MEM;
    }
    int rem = req->content_len;
    bool ok = true;
    while (rem > 0) {
        int want = rem > 4096 ? 4096 : rem;
        int r = httpd_req_recv(req, (char *)buf, want);
        if (r <= 0) {
            if (r == HTTPD_SOCK_ERR_TIMEOUT) continue;
            ok = false;
            break;
        }
        if (fwrite(buf, 1, (size_t)r, f) != (size_t)r) {
            ok = false;
            break;
        }
        rem -= r;
    }
    free(buf);
    fclose(f);
    return ok ? ESP_OK : ESP_FAIL;
}

static bool get_query_param_decoded(httpd_req_t *req, const char *key, char *out, size_t out_sz) {
    out[0] = 0;
    size_t qlen = httpd_req_get_url_query_len(req);
    if (qlen == 0 || qlen > 480) return false;
    char *q = malloc(qlen + 1);
    if (!q) return false;
    bool found = false;
    if (httpd_req_get_url_query_str(req, q, qlen + 1) == ESP_OK) {
        char raw[256];
        if (httpd_query_key_value(q, key, raw, sizeof(raw)) == ESP_OK) {
            url_decode(raw, out, out_sz, true);
            found = true;
        }
    }
    free(q);
    return found;
}

// ============================================================================
// 1. Built-in Responsive Web File Manager + Online Code Editor (GET /)
// ============================================================================
static const char INDEX_HTML[] =
"<!DOCTYPE html><html><head><meta charset=utf-8><meta name=viewport content='width=device-width,initial-scale=1'>"
"<title>TomatOS Files</title><style>"
"*{box-sizing:border-box}body{margin:0;background:#161310;color:#f5d5a4;font:14px/1.5 ui-monospace,SFMono-Regular,Menlo,monospace}"
"header{padding:12px 16px;background:#211c17;border-bottom:1px solid #3c3125;display:flex;flex-wrap:wrap;gap:8px;align-items:center;justify-content:space-between}"
"h1{margin:0;font-size:16px;color:#ffb454}.dav{font-size:12px;color:#a99276}"
"main{max-width:960px;margin:0 auto;padding:14px}"
".bar{display:flex;flex-wrap:wrap;gap:8px;margin-bottom:12px;align-items:center}"
"button,.btn{background:#2c241c;color:#f5d5a4;border:1px solid #574533;border-radius:6px;padding:6px 11px;font:inherit;cursor:pointer}"
"button:hover,.btn:hover{background:#3c3024;border-color:#ffb454}button.pri{background:#c26d18;color:#140f0a;border-color:#ffb454;font-weight:700}"
"button.del{color:#ff7b72;border-color:#5b2b2b}"
".path{font-weight:700;color:#ffd089;flex:1;min-width:140px}"
"table{width:100%;border-collapse:collapse;background:#1d1813;border:1px solid #352b20;border-radius:8px;overflow:hidden}"
"th,td{padding:8px 10px;border-bottom:1px solid #2b2219;text-align:left}th{color:#a99276;font-size:12px}"
"tr:hover td{background:#261f18}.nm{cursor:pointer;color:#ffd089}.dir{color:#79c0ff;font-weight:700}.sz{color:#9a856c;text-align:right;white-space:nowrap}.act{text-align:right;white-space:nowrap}"
".act button{padding:3px 7px;font-size:12px;margin-left:4px}"
"#edBox{display:none;margin-top:14px;background:#1d1813;border:1px solid #4d3c2b;border-radius:8px;padding:12px}"
"#edHead{display:flex;justify-content:space-between;align-items:center;margin-bottom:8px;gap:8px}"
"textarea{width:100%;height:340px;background:#120f0c;color:#f7e2be;border:1px solid #3c3125;border-radius:6px;padding:10px;font:13px/1.45 ui-monospace,Menlo,monospace;resize:vertical}"
"#drop{border:1px dashed #574533;border-radius:8px;padding:10px;text-align:center;color:#a99276;margin-bottom:12px;font-size:12px}"
"#drop.hi{border-color:#ffb454;background:#261e15;color:#ffd089}#msg{font-size:12px;color:#7ee787;min-height:18px;margin-bottom:6px}"
"</style></head><body>"
"<header><h1>TomatOS SD File Manager</h1><div class=dav id=davInfo></div></header>"
"<main><div id=msg></div>"
"<div class=bar><div class=path id=path>/</div>"
"<button onclick='up()'>.. Up</button>"
"<button onclick='newFile()'>+ File</button>"
"<button onclick='newDir()'>+ Folder</button>"
"<label class=btn>Upload<input type=file id=upIn multiple style='display:none' onchange='uploadFiles(this.files)'></label>"
"<button onclick='load(cur)'>Refresh</button></div>"
"<div id=drop>Drop files here to upload to current folder (supports .bin / .json / configs)</div>"
"<table><thead><tr><th>Name</th><th class=sz>Size</th><th class=act>Actions</th></tr></thead><tbody id=tb></tbody></table>"
"<div id=edBox><div id=edHead><strong id=edTitle></strong><div>"
"<button class=pri onclick='saveEd()'>Save (Ctrl+S)</button> "
"<button onclick='closeEd()'>Close</button></div></div>"
"<textarea id=edTxt spellcheck=false></textarea></div></main>"
"<script>"
"let cur='/',edPath='';"
"document.getElementById('davInfo').textContent='WebDAV (Finder Cmd+K): '+location.origin+'/dav/';"
"const msg=t=>{document.getElementById('msg').textContent=t;};"
"const fmt=n=>n>=1048576?(n/1048576).toFixed(2)+' MB':n>=1024?(n/1024).toFixed(1)+' KB':n+' B';"
"const join=(d,n)=>d==='/'?'/'+n:d+'/'+n;"
"async function load(p){cur=p||'/';document.getElementById('path').textContent=cur;"
"const r=await fetch('/api/list?path='+encodeURIComponent(cur));const arr=await r.json();"
"arr.sort((a,b)=>(b.dir-a.dir)||a.name.localeCompare(b.name));"
"const tb=document.getElementById('tb');tb.innerHTML='';"
"for(const it of arr){const fp=join(cur,it.name);const tr=document.createElement('tr');"
"tr.innerHTML=`<td class='nm ${it.dir?'dir':''}'>${it.name}${it.dir?'/':''}</td><td class=sz>${it.dir?'DIR':fmt(it.size)}</td><td class=act>"
"${it.dir?'':`<button onclick=\"dl('${fp.replace(/'/g,\"\\\\'\")}')\">DL</button>`}"
"<button onclick=\"ren('${fp.replace(/'/g,\"\\\\'\")}','${it.name.replace(/'/g,\"\\\\'\")}')\">Ren</button>"
"<button class=del onclick=\"del('${fp.replace(/'/g,\"\\\\'\")}')\">Del</button></td>`;"
"tr.querySelector('.nm').onclick=()=>it.dir?load(fp):openEd(fp,it.size);tb.appendChild(tr);}}"
"function up(){if(cur==='/')return;const i=cur.lastIndexOf('/');load(i<=0?'/':cur.slice(0,i));}"
"async function openEd(fp,sz){if(sz>65536&&!confirm('File is '+fmt(sz)+'. Open in text editor anyway?'))return;"
"const r=await fetch('/api/read?path='+encodeURIComponent(fp));edPath=fp;"
"document.getElementById('edTitle').textContent=fp;document.getElementById('edTxt').value=await r.text();"
"document.getElementById('edBox').style.display='block';msg('Editing '+fp);}"
"async function saveEd(){if(!edPath)return;msg('Saving '+edPath+'...');"
"const r=await fetch('/api/write?path='+encodeURIComponent(edPath),{method:'POST',body:document.getElementById('edTxt').value});"
"msg(r.ok?'Saved '+edPath:'Save failed');load(cur);}"
"function closeEd(){document.getElementById('edBox').style.display='none';edPath='';}"
"function dl(fp){location.href='/api/read?dl=1&path='+encodeURIComponent(fp);}"
"async function del(fp){if(!confirm('Delete '+fp+'?'))return;"
"const r=await fetch('/api/delete?path='+encodeURIComponent(fp),{method:'POST'});msg(r.ok?'Deleted '+fp:'Delete failed');load(cur);}"
"async function ren(fp,old){const n=prompt('New name for '+old,old);if(!n||n===old)return;"
"const to=join(cur,n);const r=await fetch('/api/rename?from='+encodeURIComponent(fp)+'&to='+encodeURIComponent(to),{method:'POST'});"
"msg(r.ok?'Renamed to '+n:'Rename failed');load(cur);}"
"async function newDir(){const n=prompt('New folder name:');if(!n)return;"
"const r=await fetch('/api/mkdir?path='+encodeURIComponent(join(cur,n)),{method:'POST'});msg(r.ok?'Created '+n:'Failed');load(cur);}"
"async function newFile(){const n=prompt('New file name (e.g. note.txt):');if(!n)return;const fp=join(cur,n);"
"await fetch('/api/write?path='+encodeURIComponent(fp),{method:'POST',body:''});await load(cur);openEd(fp,0);}"
"async function uploadFiles(files){for(const f of files){const fp=join(cur,f.name);msg('Uploading '+f.name+' ('+fmt(f.size)+')...');"
"const r=await fetch('/api/write?path='+encodeURIComponent(fp),{method:'POST',body:f});"
"if(!r.ok){msg('Upload failed: '+f.name);return;}}msg('Upload complete!');load(cur);}"
"const dr=document.getElementById('drop');dr.ondragover=e=>{e.preventDefault();dr.classList.add('hi');};"
"dr.ondragleave=()=>dr.classList.remove('hi');dr.ondrop=e=>{e.preventDefault();dr.classList.remove('hi');uploadFiles(e.dataTransfer.files);};"
"document.addEventListener('keydown',e=>{if((e.ctrlKey||e.metaKey)&&e.key.toLowerCase()==='s'&&edPath){e.preventDefault();saveEd();}});"
"load('/');"
"</script></body></html>";

static esp_err_t h_index(httpd_req_t *req) {
    note_op("GET", "/");
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    return httpd_resp_send(req, INDEX_HTML, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t h_api_list(httpd_req_t *req) {
    char rel[200] = "/";
    get_query_param_decoded(req, "path", rel, sizeof(rel));
    if (!rel[0]) strcpy(rel, "/");
    note_op("LIST", rel);

    char sd[256];
    if (!rel_to_sd_path(rel, sd, sizeof(sd))) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Bad path");
    }
    DIR *d = opendir(sd);
    if (!d) {
        return httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "Dir not found");
    }

    cJSON *arr = cJSON_CreateArray();
    struct dirent *de;
    char child[320];
    while ((de = readdir(d)) != NULL) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
        snprintf(child, sizeof(child), "%.200s/%.110s", sd, de->d_name);
        struct stat st = {0};
        stat(child, &st);
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "name", de->d_name);
        cJSON_AddBoolToObject(o, "dir", S_ISDIR(st.st_mode));
        cJSON_AddNumberToObject(o, "size", S_ISDIR(st.st_mode) ? 0 : (double)st.st_size);
        cJSON_AddItemToArray(arr, o);
    }
    closedir(d);

    char *txt = cJSON_PrintUnformatted(arr);
    cJSON_Delete(arr);
    if (!txt) return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "OOM");
    httpd_resp_set_type(req, "application/json");
    esp_err_t e = httpd_resp_send(req, txt, HTTPD_RESP_USE_STRLEN);
    free(txt);
    return e;
}

static esp_err_t h_api_read(httpd_req_t *req) {
    char rel[200] = "", dl[8] = "";
    if (!get_query_param_decoded(req, "path", rel, sizeof(rel))) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Missing path");
    }
    get_query_param_decoded(req, "dl", dl, sizeof(dl));
    note_op("READ", rel);
    char sd[256];
    if (!rel_to_sd_path(rel, sd, sizeof(sd))) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Bad path");
    }
    return stream_file_to_resp(req, sd, false, dl[0] == '1');
}

static esp_err_t h_api_write(httpd_req_t *req) {
    char rel[200] = "";
    if (!get_query_param_decoded(req, "path", rel, sizeof(rel))) {
        drain_req_body(req);
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Missing path");
    }
    note_op("SAVE", rel);
    char sd[256];
    if (!rel_to_sd_path(rel, sd, sizeof(sd))) {
        drain_req_body(req);
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Bad path");
    }
    if (stream_req_to_file(req, sd) != ESP_OK) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Write failed");
    }
    return httpd_resp_sendstr(req, "OK");
}

static esp_err_t h_api_mkdir(httpd_req_t *req) {
    char rel[200] = "";
    drain_req_body(req);
    if (!get_query_param_decoded(req, "path", rel, sizeof(rel))) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Missing path");
    }
    note_op("MKDIR", rel);
    char sd[256];
    if (!rel_to_sd_path(rel, sd, sizeof(sd))) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Bad path");
    }
    if (mkdir(sd, 0775) != 0 && errno != EEXIST) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "mkdir failed");
    }
    return httpd_resp_sendstr(req, "OK");
}

static esp_err_t h_api_delete(httpd_req_t *req) {
    char rel[200] = "";
    drain_req_body(req);
    if (!get_query_param_decoded(req, "path", rel, sizeof(rel))) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Missing path");
    }
    note_op("DEL", rel);
    char sd[256];
    if (!rel_to_sd_path(rel, sd, sizeof(sd)) || strcmp(sd, BYOK_SD_MOUNT) == 0) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Bad path");
    }
    if (!rm_rf(sd)) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Delete failed");
    }
    return httpd_resp_sendstr(req, "OK");
}

static esp_err_t h_api_rename(httpd_req_t *req) {
    char from_rel[200] = "", to_rel[200] = "";
    drain_req_body(req);
    if (!get_query_param_decoded(req, "from", from_rel, sizeof(from_rel)) ||
        !get_query_param_decoded(req, "to", to_rel, sizeof(to_rel))) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Missing params");
    }
    note_op("REN", to_rel);
    char sd_from[256], sd_to[256];
    if (!rel_to_sd_path(from_rel, sd_from, sizeof(sd_from)) ||
        !rel_to_sd_path(to_rel, sd_to, sizeof(sd_to))) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Bad path");
    }
    if (rename(sd_from, sd_to) != 0) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Rename failed");
    }
    return httpd_resp_sendstr(req, "OK");
}

// ============================================================================
// 2. Full Read-Write WebDAV Server (/dav and /dav/*) — Finder & Windows ready
// ============================================================================
static void encode_dav_href(const char *rel, bool is_dir, char *out, size_t out_sz) {
    static const char HEX[] = "0123456789ABCDEF";
    size_t j = 0;
    const char *pfx = "/dav";
    while (*pfx && j + 1 < out_sz) out[j++] = *pfx++;
    if (!rel || !rel[0] || strcmp(rel, "/") == 0) {
        if (j + 1 < out_sz) out[j++] = '/';
        out[j] = 0;
        return;
    }
    if (rel[0] != '/' && j + 1 < out_sz) out[j++] = '/';
    for (size_t i = 0; rel[i] && j + 4 < out_sz; i++) {
        unsigned char c = (unsigned char)rel[i];
        if (isalnum(c) || c == '/' || c == '-' || c == '_' || c == '.' || c == '~') {
            out[j++] = (char)c;
        } else {
            out[j++] = '%';
            out[j++] = HEX[(c >> 4) & 0xF];
            out[j++] = HEX[c & 0xF];
        }
    }
    if (is_dir && j > 0 && out[j - 1] != '/' && j + 1 < out_sz) out[j++] = '/';
    out[j] = 0;
}

static void xml_escape_copy(const char *src, char *dst, size_t dst_sz) {
    size_t j = 0;
    for (size_t i = 0; src[i] && j + 6 < dst_sz; i++) {
        if (src[i] == '&') { memcpy(dst + j, "&amp;", 5); j += 5; }
        else if (src[i] == '<') { memcpy(dst + j, "&lt;", 4); j += 4; }
        else if (src[i] == '>') { memcpy(dst + j, "&gt;", 4); j += 4; }
        else dst[j++] = src[i];
    }
    dst[j] = 0;
}

static void send_dav_prop_entry(httpd_req_t *req, const char *rel, const char *name, const struct stat *st) {
    bool is_dir = S_ISDIR(st->st_mode);
    char href[360], esc_name[180], date_s[48];
    encode_dav_href(rel, is_dir, href, sizeof(href));
    xml_escape_copy(name, esc_name, sizeof(esc_name));

    time_t mt = st->st_mtime;
    struct tm gtm = {0};
    gmtime_r(&mt, &gtm);
    strftime(date_s, sizeof(date_s), "%a, %d %b %Y %H:%M:%S GMT", &gtm);

    char chunk[1024];
    if (is_dir) {
        snprintf(chunk, sizeof(chunk),
                 "<D:response><D:href>%s</D:href><D:propstat><D:prop>"
                 "<D:displayname>%s</D:displayname>"
                 "<D:resourcetype><D:collection/></D:resourcetype>"
                 "<D:getlastmodified>%s</D:getlastmodified>"
                 "</D:prop><D:status>HTTP/1.1 200 OK</D:status></D:propstat></D:response>",
                 href, esc_name, date_s);
    } else {
        snprintf(chunk, sizeof(chunk),
                 "<D:response><D:href>%s</D:href><D:propstat><D:prop>"
                 "<D:displayname>%s</D:displayname>"
                 "<D:resourcetype/>"
                 "<D:getcontentlength>%ld</D:getcontentlength>"
                 "<D:getlastmodified>%s</D:getlastmodified>"
                 "</D:prop><D:status>HTTP/1.1 200 OK</D:status></D:propstat></D:response>",
                 href, esc_name, (long)st->st_size, date_s);
    }
    httpd_resp_sendstr_chunk(req, chunk);
}

static bool extract_dav_rel(const char *uri, char *rel_out, size_t out_sz) {
    // Strip query string if any
    char raw[320];
    size_t n = 0;
    while (uri[n] && uri[n] != '?' && n + 1 < sizeof(raw)) {
        raw[n] = uri[n];
        n++;
    }
    raw[n] = 0;
    const char *p = raw;
    if (strncmp(p, "/dav", 4) == 0) p += 4;
    if (!*p) {
        snprintf(rel_out, out_sz, "/");
        return true;
    }
    url_decode(p, rel_out, out_sz, false);
    if (rel_out[0] != '/') {
        char tmp[256];
        snprintf(tmp, sizeof(tmp), "/%.240s", rel_out);
        snprintf(rel_out, out_sz, "%s", tmp);
    }
    return true;
}

static bool parse_destination_sd(httpd_req_t *req, char *sd_out, size_t out_sz) {
    char dest[360] = "";
    if (httpd_req_get_hdr_value_str(req, "Destination", dest, sizeof(dest)) != ESP_OK) return false;
    const char *p = strstr(dest, "://");
    if (p) {
        p = strchr(p + 3, '/');
        if (!p) return false;
    } else {
        p = dest;
    }
    char rel[256];
    extract_dav_rel(p, rel, sizeof(rel));
    return rel_to_sd_path(rel, sd_out, out_sz);
}

static esp_err_t h_dav_any(httpd_req_t *req) {
    char rel[256], sd[280];
    extract_dav_rel(req->uri, rel, sizeof(rel));
    if (!rel_to_sd_path(rel, sd, sizeof(sd))) {
        drain_req_body(req);
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Bad path");
    }

    switch (req->method) {
        case HTTP_OPTIONS:
            note_op("DAV OPT", rel);
            drain_req_body(req);
            httpd_resp_set_hdr(req, "DAV", "1, 2");
            httpd_resp_set_hdr(req, "Allow", "OPTIONS, GET, HEAD, PUT, DELETE, PROPFIND, PROPPATCH, MKCOL, MOVE, COPY, LOCK, UNLOCK");
            httpd_resp_set_hdr(req, "MS-Author-Via", "DAV");
            return httpd_resp_send(req, "", 0);

        case HTTP_PROPFIND: {
            note_op("PROPFIND", rel);
            drain_req_body(req);
            struct stat st;
            if (stat(sd, &st) != 0) {
                return httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "Not found");
            }
            char depth_h[16] = "1";
            httpd_req_get_hdr_value_str(req, "Depth", depth_h, sizeof(depth_h));
            int depth = (depth_h[0] == '0') ? 0 : 1;

            httpd_resp_set_status(req, "207 Multi-Status");
            httpd_resp_set_type(req, "application/xml; charset=\"utf-8\"");
            httpd_resp_sendstr_chunk(req, "<?xml version=\"1.0\" encoding=\"utf-8\"?><D:multistatus xmlns:D=\"DAV:\">");

            const char *base_name = strrchr(rel, '/');
            base_name = (base_name && base_name[1]) ? (base_name + 1) : "TomatOS";
            send_dav_prop_entry(req, rel, base_name, &st);

            if (depth > 0 && S_ISDIR(st.st_mode)) {
                DIR *d = opendir(sd);
                if (d) {
                    struct dirent *de;
                    char child_sd[360], child_rel[320];
                    bool is_root = (strcmp(rel, "/") == 0);
                    while ((de = readdir(d)) != NULL) {
                        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
                        snprintf(child_sd, sizeof(child_sd), "%.200s/%.110s", sd, de->d_name);
                        struct stat cst = {0};
                        if (stat(child_sd, &cst) != 0) continue;
                        if (is_root) snprintf(child_rel, sizeof(child_rel), "/%.110s", de->d_name);
                        else         snprintf(child_rel, sizeof(child_rel), "%.190s/%.110s", rel, de->d_name);
                        send_dav_prop_entry(req, child_rel, de->d_name, &cst);
                    }
                    closedir(d);
                }
            }
            httpd_resp_sendstr_chunk(req, "</D:multistatus>");
            return httpd_resp_send_chunk(req, NULL, 0);
        }

        case HTTP_GET:
        case HTTP_HEAD: {
            note_op(req->method == HTTP_HEAD ? "HEAD" : "DAV GET", rel);
            struct stat st;
            if (stat(sd, &st) != 0) {
                return httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "Not found");
            }
            if (S_ISDIR(st.st_mode)) {
                httpd_resp_set_type(req, "text/plain");
                return httpd_resp_send(req, "", 0);
            }
            return stream_file_to_resp(req, sd, req->method == HTTP_HEAD, false);
        }

        case HTTP_PUT: {
            note_op("DAV PUT", rel);
            struct stat st;
            bool existed = (stat(sd, &st) == 0);
            if (stream_req_to_file(req, sd) != ESP_OK) {
                return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Write failed");
            }
            httpd_resp_set_status(req, existed ? "204 No Content" : "201 Created");
            return httpd_resp_send(req, "", 0);
        }

        case HTTP_DELETE:
            note_op("DAV DEL", rel);
            drain_req_body(req);
            if (strcmp(sd, BYOK_SD_MOUNT) == 0 || !rm_rf(sd)) {
                return httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "Delete failed");
            }
            httpd_resp_set_status(req, "204 No Content");
            return httpd_resp_send(req, "", 0);

        case HTTP_MKCOL:
            note_op("MKCOL", rel);
            drain_req_body(req);
            if (mkdir(sd, 0775) != 0) {
                return httpd_resp_send_err(req, errno == EEXIST ? HTTPD_405_METHOD_NOT_ALLOWED : HTTPD_500_INTERNAL_SERVER_ERROR, "mkdir failed");
            }
            httpd_resp_set_status(req, "201 Created");
            return httpd_resp_send(req, "", 0);

        case HTTP_MOVE: {
            note_op("MOVE", rel);
            drain_req_body(req);
            char dst_sd[280];
            if (!parse_destination_sd(req, dst_sd, sizeof(dst_sd))) {
                return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Bad Destination");
            }
            // Overwrite destination if exists
            struct stat dst_st;
            if (stat(dst_sd, &dst_st) == 0) rm_rf(dst_sd);
            if (rename(sd, dst_sd) != 0) {
                return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Move failed");
            }
            httpd_resp_set_status(req, "201 Created");
            return httpd_resp_send(req, "", 0);
        }

        case HTTP_COPY: {
            note_op("COPY", rel);
            drain_req_body(req);
            char dst_sd[280];
            if (!parse_destination_sd(req, dst_sd, sizeof(dst_sd))) {
                return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Bad Destination");
            }
            FILE *fi = fopen(sd, "rb");
            FILE *fo = fi ? fopen(dst_sd, "wb") : NULL;
            if (!fi || !fo) {
                if (fi) fclose(fi);
                if (fo) fclose(fo);
                return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Copy failed");
            }
            uint8_t *buf = alloc_io_buf(4096);
            size_t rd;
            while (buf && (rd = fread(buf, 1, 4096, fi)) > 0) fwrite(buf, 1, rd, fo);
            free(buf);
            fclose(fi);
            fclose(fo);
            httpd_resp_set_status(req, "201 Created");
            return httpd_resp_send(req, "", 0);
        }

        case HTTP_LOCK: {
            note_op("LOCK", rel);
            drain_req_body(req);
            httpd_resp_set_type(req, "application/xml; charset=\"utf-8\"");
            httpd_resp_set_hdr(req, "Lock-Token", "<opaquelocktoken:tomatos-1>");
            static const char LOCK_XML[] =
                "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
                "<D:prop xmlns:D=\"DAV:\"><D:lockdiscovery><D:activelock>"
                "<D:locktype><D:write/></D:locktype><D:lockscope><D:exclusive/></D:lockscope>"
                "<D:depth>0</D:depth><D:timeout>Second-600</D:timeout>"
                "<D:locktoken><D:href>opaquelocktoken:tomatos-1</D:href></D:locktoken>"
                "</D:activelock></D:lockdiscovery></D:prop>";
            return httpd_resp_send(req, LOCK_XML, HTTPD_RESP_USE_STRLEN);
        }

        case HTTP_UNLOCK:
            note_op("UNLOCK", rel);
            drain_req_body(req);
            httpd_resp_set_status(req, "204 No Content");
            return httpd_resp_send(req, "", 0);

        case HTTP_PROPPATCH: {
            note_op("PROPPATCH", rel);
            drain_req_body(req);
            char href[360];
            encode_dav_href(rel, false, href, sizeof(href));
            char xml[768];
            snprintf(xml, sizeof(xml),
                     "<?xml version=\"1.0\" encoding=\"utf-8\"?><D:multistatus xmlns:D=\"DAV:\">"
                     "<D:response><D:href>%s</D:href><D:propstat><D:prop/>"
                     "<D:status>HTTP/1.1 200 OK</D:status></D:propstat></D:response></D:multistatus>",
                     href);
            httpd_resp_set_status(req, "207 Multi-Status");
            httpd_resp_set_type(req, "application/xml; charset=\"utf-8\"");
            return httpd_resp_send(req, xml, HTTPD_RESP_USE_STRLEN);
        }

        default:
            drain_req_body(req);
            return httpd_resp_send_err(req, HTTPD_405_METHOD_NOT_ALLOWED, "Unsupported");
    }
}

esp_err_t web_files_start(void) {
    if (s_srv) return ESP_OK;
    if (!byok_sd_is_mounted() && byok_sd_mount() != ESP_OK) {
        return ESP_ERR_INVALID_STATE;
    }

    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.uri_match_fn = httpd_uri_match_wildcard;
    cfg.max_uri_handlers = 14;
    cfg.stack_size = 8192;
    cfg.core_id = 1; // Keep HTTP/WebDAV file I/O on CPU1 so CPU0 stays dedicated to Wi-Fi + BLE!
    cfg.recv_wait_timeout = 15;
    cfg.send_wait_timeout = 15;
    cfg.lru_purge_enable = true;

    esp_err_t e = httpd_start(&s_srv, &cfg);
    if (e != ESP_OK) {
        ESP_LOGE(TAG, "httpd_start failed: %d", e);
        return e;
    }

    static const httpd_uri_t uris[] = {
        { .uri = "/",           .method = HTTP_GET,  .handler = h_index      },
        { .uri = "/api/list",   .method = HTTP_GET,  .handler = h_api_list   },
        { .uri = "/api/read",   .method = HTTP_GET,  .handler = h_api_read   },
        { .uri = "/api/write",  .method = HTTP_POST, .handler = h_api_write  },
        { .uri = "/api/mkdir",  .method = HTTP_POST, .handler = h_api_mkdir  },
        { .uri = "/api/delete", .method = HTTP_POST, .handler = h_api_delete },
        { .uri = "/api/rename", .method = HTTP_POST, .handler = h_api_rename },
        { .uri = "/dav",        .method = HTTP_ANY,  .handler = h_dav_any    },
        { .uri = "/dav/*",      .method = HTTP_ANY,  .handler = h_dav_any    },
    };
    for (size_t i = 0; i < sizeof(uris) / sizeof(uris[0]); i++) {
        httpd_register_uri_handler(s_srv, &uris[i]);
    }

    s_reqs = 0;
    snprintf(s_last_op, sizeof(s_last_op), "Listening on :80");
    ESP_LOGI(TAG, "Web File Manager + WebDAV started on port 80");
    return ESP_OK;
}

void web_files_stop(void) {
    if (!s_srv) return;
    httpd_stop(s_srv);
    s_srv = NULL;
    snprintf(s_last_op, sizeof(s_last_op), "Stopped");
    ESP_LOGI(TAG, "Web File Manager stopped");
}

bool web_files_is_running(void) {
    return s_srv != NULL;
}

void web_files_get_status(char *last_op, size_t len, uint32_t *req_count) {
    if (last_op && len) snprintf(last_op, len, "%s", s_last_op);
    if (req_count) *req_count = s_reqs;
}
