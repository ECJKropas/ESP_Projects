/* reader.h - text paginator + page renderer for EBookReader.
 *
 * reader_open_dir() and the reader_page_*() accessors never touch the panel:
 * no epd_* call, no SPI, no refresh. They only turn a directory of .txt books
 * into pages.
 *
 * reader_render_page() is the one panel-aware entry point: it draws a page onto
 * the software canvas through the epd_canvas_* / epd_draw_char() API and does
 * NOT flush. The caller owns the refresh (epd_flush()) and therefore the panel
 * timing (~9 s per full refresh).
 *
 * Layout contract (fixed, matches the product spec):
 *   - the first *.txt in the directory, ordered by file name, is opened;
 *   - the whole file is read, hard limit 256 KiB (no 32 KiB truncation);
 *   - '\r' is dropped, blank lines and separator lines ("---", "===", "***",
 *     only - = * and at least 3 chars) are ignored;
 *   - a line whose first character is neither space nor tab, that is not a
 *     separator, is a heading ("Volume 1", "Cover", ...). Every heading gets
 *     its own page that contains the heading only;
 *   - every other line is body text: leading blanks are stripped, the line is
 *     hard-wrapped at 26 display columns, 5 wrapped lines per page;
 *   - non-ASCII bytes are skipped as whole UTF-8 sequences and take no column
 *     width, so a CJK/UTF-8 byte cannot split a line or crash the parser.
 *
 * Text is handed out as pointer + length pairs into the reader's own buffer,
 * so it is NOT NUL-terminated. Valid until reader_close().
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define READER_COLS            26                       /* display columns per body line */
#define READER_LINES_PER_PAGE  5                        /* body lines per page */
#define READER_MAX_FILE_BYTES  (256 * 1024)             /* hard input limit */

typedef enum {
    READER_PAGE_TITLE = 0,
    READER_PAGE_BODY  = 1,
} reader_page_kind_t;

typedef struct reader_page {
    uint8_t kind;                                        /* reader_page_kind_t */
    const char *title;                                   /* title page only, points into buf */
    size_t title_len;
    uint8_t line_count;                                  /* body page only, 0..5 */
    const char *line_ptr[READER_LINES_PER_PAGE];         /* body lines, point into buf */
    size_t line_len[READER_LINES_PER_PAGE];
} reader_page_t;

typedef struct reader {
    char *path;                                          /* full VFS path of the chosen book, owned */
    char *buf;                                           /* whole file content, owned */
    size_t buf_len;
    reader_page_t *pages;                                /* owned page array */
    int page_count;
    int page_cap;                                        /* internal allocation capacity */
    int title_pages;
    int body_pages;
} reader_t;

/* Open the first .txt (by file name) found in dir and paginate it.
 * dir must be a VFS path such as "/sdcard" or "/sdcard/books".
 * On ESP_ERR_NOT_FOUND no .txt exists (or dir cannot be opened).
 * On any error r is left closed and safe to reader_close() again. */
esp_err_t reader_open_dir(reader_t *r, const char *dir);

int reader_page_count(const reader_t *r);

/* READER_PAGE_TITLE (0) / READER_PAGE_BODY (1), -1 when page is out of range. */
int reader_page_kind(const reader_t *r, int page);

/* Title text of a title page; NULL (and *len = 0) for a body page or bad index. */
const char *reader_page_title(reader_t *r, int page, size_t *len);

/* Number of body lines on a page, 0 for a title page or bad index. */
int reader_page_line_count(const reader_t *r, int page);

/* Body line text; NULL when page/line_index is out of range. */
const char *reader_page_line(reader_t *r, int page, int line_index, size_t *len);

/* Full path of the opened book, NULL when the reader is closed. */
const char *reader_book_path(const reader_t *r);

/* Draw one page onto the e-paper software canvas. Does NOT flush.
 *
 * Layout (canvas is landscape 212 x 104, origin top-left):
 *   - the canvas is cleared to white first;
 *   - header "page/total" at y = 0, scale 1;
 *   - title page: the title only, centred on y = 40, scale 2 when it fits in
 *     13 columns (212 / 16), otherwise scale 1 with a hard wrap at 26 columns
 *     and at most two lines; body text is never drawn on a title page;
 *   - body page: at most READER_LINES_PER_PAGE lines, line i at
 *     y = EPD_TEXT_CHAR_HEIGHT * (i + 1), left aligned, scale 1, clipped at
 *     26 columns.
 * Text is drawn byte by byte from pointer + length (never assumed to be NUL
 * terminated); bytes outside 0x20 .. 0x7E are skipped and take no column.
 *
 * Returns ESP_ERR_INVALID_ARG for a NULL reader or an out-of-range page, and
 * propagates the first canvas error. Nothing is flushed, so a caller that wants
 * the picture on the panel must call epd_flush() itself. */
esp_err_t reader_render_page(reader_t *r, int page);

/* Release every allocation held by r and zero it. Safe on a zeroed struct. */
void reader_close(reader_t *r);

#ifdef __cplusplus
}
#endif
