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
 *   - READER_DEFAULT_BOOK is opened when the directory holds it (file name
 *     compared case-insensitively); otherwise the first *.txt in the directory,
 *     ordered by file name, is the fallback;
 *   - hard input limit 1 MiB, and at most READER_MAX_PAGES pages (no 32 KiB
 *     truncation);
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
 * Memory contract: the book is NEVER held in RAM. reader_open_dir() streams the
 * file once to build a page index (8 bytes per page, allocated in 64-page
 * blocks so no single allocation grows large), and the text of a page is read
 * back from the card on demand into a fixed 512-byte cache. A 1 MiB book
 * therefore needs at most a 64 KiB page index instead of 1 MiB of contiguous
 * heap, independent of heap fragmentation.
 *
 * Text is handed out as pointer + length pairs into the reader's own page
 * cache, so it is NOT NUL-terminated. The pointer stays valid until the next
 * page is requested from the same reader (or reader_close()). Callers that need
 * the text after touching another page must copy it.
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
/* Book the reader looks for first. Only 0x20..0x7E is rendered, so the default
 * book is deliberately ASCII: a CJK text would show up as empty lines. A card
 * without this file still boots on the first *.txt next to it. */
#define READER_DEFAULT_BOOK    "TheOldManAndTheSea.txt"
/* Input cap. The book is streamed, so this costs disk time, not RAM. */
#define READER_MAX_FILE_BYTES  (1024 * 1024)            /* hard input limit */
/* Index cap: 8 bytes per page, so 8192 pages is a 64 KiB page index. A book
 * that needs more pages than this is rejected instead of eating the heap. */
#define READER_MAX_PAGES       8192

/* Byte cap for one wrapped display line: 26 ASCII columns plus the UTF-8
 * sequences that take no column width. */
#define READER_SEG_MAX_BYTES   96
/* One page of text, 5 wrapped lines, plus slack for a split UTF-8 sequence. */
#define READER_TEXT_MAX        512
/* Sliding window over one logical line. A line longer than the window is
 * consumed in place, so no buffer as long as the line itself is ever needed.
 * It must stay comfortably above READER_SEG_MAX_BYTES. */
#define READER_WIN_BYTES       256
/* Page index granularity: allocations never exceed one of these blocks. */
#define READER_PAGES_PER_BLOCK 64

typedef enum {
    READER_PAGE_TITLE = 0,
    READER_PAGE_BODY  = 1,
} reader_page_kind_t;

/* One page of the book, kept as a file offset plus a line count. The text is
 * re-read from the card when the page is drawn. */
typedef struct reader_page {
    uint32_t off;                                        /* file offset of the first drawn byte */
    uint8_t kind;                                        /* reader_page_kind_t */
    uint8_t lines;                                       /* body lines, 1..READER_LINES_PER_PAGE */
} reader_page_t;

typedef struct reader_page_block {
    struct reader_page_block *next;
    reader_page_t page[READER_PAGES_PER_BLOCK];
} reader_page_block_t;

typedef struct reader {
    char *path;                                          /* full VFS path of the chosen book, owned */
    int file_size;                                       /* bytes, -1 when stat() is unavailable */

    reader_page_block_t *blocks;                         /* page index, owned */
    int page_count;
    int title_pages;
    int body_pages;

    int text_page;                                       /* page sitting in text[], -1 when empty */
    uint16_t line_off[READER_LINES_PER_PAGE];            /* body line offset inside text[] */
    uint16_t line_len[READER_LINES_PER_PAGE];
    uint16_t title_len;
    char text[READER_TEXT_MAX];

    char line[READER_WIN_BYTES];                         /* line window, keeps the stack free */
} reader_t;

/* Open the first .txt (by file name) found in dir and paginate it.
 * dir must be a VFS path such as "/sdcard" or "/sdcard/books".
 * On ESP_ERR_NOT_FOUND no .txt exists (or dir cannot be opened).
 * On ESP_ERR_INVALID_SIZE the book is larger than READER_MAX_FILE_BYTES or
 * needs more than READER_MAX_PAGES pages.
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