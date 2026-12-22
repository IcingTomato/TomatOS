#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define BOOKS_DIR           "/sdcard/books"
#define READER_STATE_PATH   "/sdcard/config/reader_state.json"
#define BOOK_MAX_CHAPTERS   1024
#define BOOK_MAX_LIST       256

typedef enum {
    BOOK_FMT_TXT  = 0,
    BOOK_FMT_EPUB = 1,
    BOOK_FMT_MOBI = 2,
} book_fmt_t;

typedef struct {
    char       filename[256];      // Relative key from /sdcard/books/ (bookmark key, UTF-8)
    char       path[320];          // Full SD path (UTF-8)
    char       display_name[192];  // Cleaned title without .kepub.epub / .epub / .mobi / .txt
    book_fmt_t fmt;
    uint32_t   size_bytes;
} book_shelf_item_t;

typedef struct {
    char     title[96];
    char     zip_path[160];  // EPUB internal entry path
    uint32_t byte_start;     // TXT / MOBI uncompressed offset
    uint32_t byte_len;       // TXT / MOBI uncompressed chunk length
} book_chapter_t;

typedef struct {
    bool            open;
    book_fmt_t      fmt;
    char            path[320];
    char            filename[256];
    char            title[160];
    char            err_msg[64];

    // Chapter table (EPUB spine/TOC, MOBI virtual 64KB chunks, TXT virtual 64KB chunks)
    book_chapter_t *chapters;
    int             chapter_count;
    int             cur_chapter;

    // Active chapter plain UTF-8 text buffer (allocated in 2 MB PSRAM)
    char           *text_buf;
    size_t          text_len;
    size_t          cur_offset; // Current byte offset inside text_buf

    // Internal format state (kept opaque in book_engine.c)
    void           *impl;
} book_doc_t;

// Recursively scan /sdcard/books (up to 2 folder levels) for .epub, .mobi, .prc, .txt, .md files
int  book_scan_shelf(book_shelf_item_t *out, int max_items);
const char *book_fmt_tag(book_fmt_t fmt);

// Open a book, parse metadata + chapters, and load chapter 0 (or saved bookmark chapter)
bool book_open(book_doc_t *doc, const char *path, int init_chapter, size_t init_offset);
bool book_load_chapter(book_doc_t *doc, int chapter_idx, size_t init_offset);
void book_close(book_doc_t *doc);

// Overall progress across the entire book (0..1000 = 0.0%..100.0%)
int  book_progress_permille(const book_doc_t *doc);

// Persist / restore per-book reading position in /sdcard/config/reader_state.json
bool book_state_load(const char *filename, int *out_chapter, size_t *out_offset);
void book_state_save(const char *filename, int chapter, size_t offset);
