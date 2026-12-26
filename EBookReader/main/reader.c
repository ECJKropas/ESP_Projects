/* reader.c - pure paginator. No epd_* call, no panel refresh, no SPI access.
 * See reader.h for the layout contract.
 */
#include "reader.h"
#include "epd_il0376f.h"                /* canvas + glyph API, drawing only */

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "esp_log.h"

static const char *TAG = "reader";

#define READER_READ_CHUNK   (8 * 1024)   /* initial read buffer */

/* ---------------------------------------------------------------- helpers */

static bool reader_blank(char c)
{
    return c == ' ' || c == '\t';
}

/* Trim trailing spaces/tabs and return the new length. */
static size_t reader_trim_tail(const char *s, size_t n)
{
    while (n > 0 && reader_blank(s[n - 1])) --n;
    return n;
}

/* A separator line holds nothing but '-' '=' '*' and is at least 3 chars long.
 * Surrounding blanks are tolerated so an indented rule is ignored as well. */
static bool reader_separator(const char *s, size_t n)
{
    size_t i = 0;
    size_t j = n;

    while (i < j && reader_blank(s[i])) ++i;
    while (j > i && reader_blank(s[j - 1])) --j;
    if (j - i < 3) return false;
    for (size_t k = i; k < j; ++k) {
        if (s[k] != '-' && s[k] != '=' && s[k] != '*') return false;
    }
    return true;
}

static bool reader_txt_suffix(const char *name)
{
    size_t n = strlen(name);
    if (n < 4) return false;

    const char *ext = name + n - 4;
    return ext[0] == '.' &&
           (ext[1] == 't' || ext[1] == 'T') &&
           (ext[2] == 'x' || ext[2] == 'X') &&
           (ext[3] == 't' || ext[3] == 'T');
}

/* Byte length of one UTF-8 sequence. Always returns >= 1 so the scanner makes
 * progress even on malformed input (a stray continuation byte is skipped). */
static size_t utf8_span(const char *p, size_t avail)
{
    unsigned char c = (unsigned char)p[0];
    size_t extra;

    if (c < 0x80) return 1;
    if ((c & 0xE0) == 0xC0) extra = 1;
    else if ((c & 0xF0) == 0xE0) extra = 2;
    else if ((c & 0xF8) == 0xF0) extra = 3;
    else return 1;

    if (extra >= avail) return 1;                    /* truncated tail */
    for (size_t i = 1; i <= extra; ++i) {
        if (((unsigned char)p[i] & 0xC0) != 0x80) return 1;
    }
    return extra + 1;
}

/* ------------------------------------------------------------ page storage */

static int push_page(reader_t *r, uint8_t kind)
{
    if (r->page_count == r->page_cap) {
        int next = (r->page_cap > 0) ? r->page_cap + r->page_cap / 2 + 8 : 16;
        reader_page_t *grown = realloc(r->pages, (size_t)next * sizeof(reader_page_t));
        if (grown == NULL) {
            ESP_LOGE(TAG, "page array allocation failed at %d pages", r->page_count);
            return -1;
        }
        r->pages = grown;
        r->page_cap = next;
    }

    reader_page_t *page = &r->pages[r->page_count];
    memset(page, 0, sizeof(*page));
    page->kind = kind;
    return r->page_count++;
}

/* Strip leading blanks, wrap at READER_COLS columns, append to the open body
 * page, opening a new one whenever the current page already holds 5 lines. */
static esp_err_t add_body_line(reader_t *r, int *open_page, const char *s, size_t n)
{
    size_t begin = 0;

    while (begin < n && reader_blank(s[begin])) ++begin;
    const char *text = s + begin;
    size_t total = reader_trim_tail(text, n - begin);
    if (total == 0) return ESP_OK;                  /* blank after stripping */

    size_t pos = 0;
    while (pos < total) {
        int cols = 0;
        size_t end = pos;

        while (end < total && cols < READER_COLS) {
            size_t span = utf8_span(text + end, total - end);
            if ((unsigned char)text[end] < 0x80) ++cols;   /* non-ASCII: no width */
            end += span;
        }
        if (end == pos) ++end;                      /* defensive, cannot happen */

        if (*open_page < 0 || r->pages[*open_page].line_count >= READER_LINES_PER_PAGE) {
            int idx = push_page(r, READER_PAGE_BODY);
            if (idx < 0) return ESP_ERR_NO_MEM;
            *open_page = idx;
            ++r->body_pages;
        }

        reader_page_t *page = &r->pages[*open_page];
        int slot = page->line_count;
        page->line_ptr[slot] = text + pos;
        page->line_len[slot] = end - pos;
        page->line_count = (uint8_t)(slot + 1);
        pos = end;
    }
    return ESP_OK;
}

/* ------------------------------------------------------------- pagination */

static esp_err_t paginate(reader_t *r)
{
    const char *buf = r->buf;
    size_t n = r->buf_len;
    int open_page = -1;                            /* open body page, -1 = none */
    size_t pos = 0;

    for (;;) {
        size_t eol = pos;
        while (eol < n && buf[eol] != '\n') ++eol;

        const char *line = buf + pos;
        size_t len = eol - pos;

        bool blank = true;
        for (size_t i = 0; i < len; ++i) {
            if (!reader_blank(line[i])) {
                blank = false;
                break;
            }
        }

        if (!blank && !reader_separator(line, len)) {
            if (!reader_blank(line[0])) {
                /* heading: its own page, heading text only */
                size_t title_len = reader_trim_tail(line, len);
                int idx = push_page(r, READER_PAGE_TITLE);
                if (idx < 0) return ESP_ERR_NO_MEM;
                r->pages[idx].title = line;
                r->pages[idx].title_len = title_len;
                ++r->title_pages;
                open_page = -1;                /* body restarts after a heading */
            } else {
                esp_err_t err = add_body_line(r, &open_page, line, len);
                if (err != ESP_OK) return err;
            }
        }

        if (eol >= n) break;
        pos = eol + 1;
    }

    return ESP_OK;
}

/* -------------------------------------------------------------- file input */

/* Grow-as-you-read so the size never depends on stat()/fseek() support. */
static esp_err_t read_all(const char *path, char **out_buf, size_t *out_len)
{
    FILE *f = fopen(path, "rb");
    if (f == NULL) {
        ESP_LOGE(TAG, "fopen(%s) failed (errno=%d)", path, errno);
        return ESP_ERR_NOT_FOUND;
    }

    size_t cap = READER_READ_CHUNK;
    size_t len = 0;
    char *buf = malloc(cap + 1);                    /* +1 keeps a NUL sentinel */
    if (buf == NULL) {
        fclose(f);
        return ESP_ERR_NO_MEM;
    }

    for (;;) {
        if (len == cap) {
            if (cap >= READER_MAX_FILE_BYTES) {
                char probe;
                if (fread(&probe, 1, 1, f) > 0) {
                    ESP_LOGE(TAG, "%s exceeds the %d byte limit",
                             path, (int)READER_MAX_FILE_BYTES);
                    free(buf);
                    fclose(f);
                    return ESP_ERR_INVALID_SIZE;
                }
                break;                              /* exactly at the limit */
            }
            size_t next = cap * 2;
            if (next > READER_MAX_FILE_BYTES) next = READER_MAX_FILE_BYTES;
            char *grown = realloc(buf, next + 1);
            if (grown == NULL) {
                free(buf);
                fclose(f);
                return ESP_ERR_NO_MEM;
            }
            buf = grown;
            cap = next;
        }

        size_t want = cap - len;
        size_t got = fread(buf + len, 1, want, f);
        len += got;
        if (got < want) {
            if (ferror(f)) {
                ESP_LOGE(TAG, "fread(%s) failed", path);
                free(buf);
                fclose(f);
                return ESP_FAIL;
            }
            break;                                  /* EOF */
        }
    }
    fclose(f);

    buf[len] = '\0';
    *out_buf = buf;
    *out_len = len;
    return ESP_OK;
}

/* Drop '\r' in place; CRLF files behave exactly like LF files. */
static size_t strip_cr(char *buf, size_t len)
{
    size_t w = 0;
    for (size_t i = 0; i < len; ++i) {
        if (buf[i] != '\r') buf[w++] = buf[i];
    }
    return w;
}

/* --------------------------------------------------------------- public API */

esp_err_t reader_open_dir(reader_t *r, const char *dir)
{
    if (r == NULL || dir == NULL) return ESP_ERR_INVALID_ARG;
    reader_close(r);

    DIR *d = opendir(dir);
    if (d == NULL) {
        ESP_LOGW(TAG, "opendir(%s) failed (errno=%d)", dir, errno);
        return ESP_ERR_NOT_FOUND;
    }

    /* Keep the smallest file name seen so far; compare after building the
     * full path so stat() can reject directories and stale entries. */
    char *best_path = NULL;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (!reader_txt_suffix(ent->d_name)) continue;
        if (ent->d_type == DT_DIR) continue;

        size_t need = strlen(dir) + 1 + strlen(ent->d_name) + 1;
        char *cand = malloc(need);
        if (cand == NULL) {
            free(best_path);
            closedir(d);
            return ESP_ERR_NO_MEM;
        }
        snprintf(cand, need, "%s/%s", dir, ent->d_name);

        struct stat st;
        if (stat(cand, &st) != 0 || !S_ISREG(st.st_mode)) {
            free(cand);
            continue;
        }

        if (best_path == NULL) {
            best_path = cand;
        } else {
            const char *a = strrchr(cand, '/');
            const char *b = strrchr(best_path, '/');
            a = (a != NULL) ? a + 1 : cand;
            b = (b != NULL) ? b + 1 : best_path;
            if (strcmp(a, b) < 0) {
                free(best_path);
                best_path = cand;
            } else {
                free(cand);
            }
        }
    }
    closedir(d);

    if (best_path == NULL) {
        ESP_LOGW(TAG, "no .txt file in %s", dir);
        return ESP_ERR_NOT_FOUND;
    }

    r->path = best_path;                            /* owned by r from here on */

    char *buf = NULL;
    size_t len = 0;
    esp_err_t err = read_all(r->path, &buf, &len);
    if (err != ESP_OK) {
        reader_close(r);
        return err;
    }

    r->buf = buf;
    r->buf_len = strip_cr(buf, len);
    buf[r->buf_len] = '\0';

    err = paginate(r);
    if (err != ESP_OK) {
        reader_close(r);
        return err;
    }

    ESP_LOGI(TAG, "path=%s pages=%d title_pages=%d body_pages=%d",
             r->path, r->page_count, r->title_pages, r->body_pages);
    ESP_LOGI(TAG, "layout cols=%d lines_per_page=%d bytes=%d",
             READER_COLS, READER_LINES_PER_PAGE, (int)r->buf_len);

    return ESP_OK;
}

int reader_page_count(const reader_t *r)
{
    return (r != NULL) ? r->page_count : 0;
}

int reader_page_kind(const reader_t *r, int page)
{
    if (r == NULL || page < 0 || page >= r->page_count) return -1;
    return r->pages[page].kind;
}

const char *reader_page_title(reader_t *r, int page, size_t *len)
{
    if (len != NULL) *len = 0;
    if (r == NULL || page < 0 || page >= r->page_count) return NULL;
    if (r->pages[page].kind != READER_PAGE_TITLE) return NULL;

    if (len != NULL) *len = r->pages[page].title_len;
    return r->pages[page].title;
}

int reader_page_line_count(const reader_t *r, int page)
{
    if (r == NULL || page < 0 || page >= r->page_count) return 0;
    if (r->pages[page].kind != READER_PAGE_BODY) return 0;
    return r->pages[page].line_count;
}

const char *reader_page_line(reader_t *r, int page, int line_index, size_t *len)
{
    if (len != NULL) *len = 0;
    if (r == NULL || page < 0 || page >= r->page_count) return NULL;
    if (r->pages[page].kind != READER_PAGE_BODY) return NULL;
    if (line_index < 0 || line_index >= r->pages[page].line_count) return NULL;

    if (len != NULL) *len = r->pages[page].line_len[line_index];
    return r->pages[page].line_ptr[line_index];
}

const char *reader_book_path(const reader_t *r)
{
    return (r != NULL) ? r->path : NULL;
}

/* ----------------------------------------------------------- page renderer */

/* Display columns that fit on the canvas at the given scale. */
static int canvas_cols(uint8_t scale)
{
    return EPD_CANVAS_WIDTH / (EPD_TEXT_CHAR_WIDTH * (int)scale);
}

/* Number of visible columns in s, capped at max_cols. Only 0x20..0x7E counts;
 * a non-ASCII UTF-8 sequence is skipped as a whole and takes no column. */
static int count_cols(const char *s, size_t len, int max_cols)
{
    size_t i = 0;
    int cols = 0;

    while (i < len && cols < max_cols) {
        unsigned char c = (unsigned char)s[i];
        if (c < 0x80) {
            if (c >= 0x20 && c <= 0x7E) ++cols;
            i += 1;
        } else {
            i += utf8_span(s + i, len - i);
        }
    }
    return cols;
}

/* Byte offset just past max_cols visible columns (the wrap point for a title). */
static size_t skip_cols(const char *s, size_t len, int max_cols)
{
    size_t i = 0;
    int cols = 0;

    while (i < len && cols < max_cols) {
        unsigned char c = (unsigned char)s[i];
        if (c < 0x80) {
            if (c >= 0x20 && c <= 0x7E) ++cols;
            i += 1;
        } else {
            i += utf8_span(s + i, len - i);
        }
    }
    return i;
}

/* Draw at most max_cols columns of s starting at canvas (x, y). One
 * epd_draw_char() per accepted byte, so the input needs no NUL terminator. */
static esp_err_t draw_run(int x, int y, const char *s, size_t len,
                          int max_cols, uint8_t scale)
{
    size_t i = 0;
    int cols = 0;
    esp_err_t err = ESP_OK;

    while (i < len && cols < max_cols) {
        unsigned char c = (unsigned char)s[i];
        if (c < 0x80) {
            if (c >= 0x20 && c <= 0x7E) {
                err = epd_draw_char(x + cols * EPD_TEXT_CHAR_WIDTH * (int)scale,
                                    y, (char)c, scale, true);
                if (err != ESP_OK) return err;
                ++cols;
            }
            i += 1;
        } else {
            i += utf8_span(s + i, len - i);
        }
    }
    return err;
}

/* Horizontally centred draw_run(). */
static esp_err_t draw_run_centered(int y, const char *s, size_t len, uint8_t scale)
{
    const int max_cols = canvas_cols(scale);
    const int cols = count_cols(s, len, max_cols);
    int x = (EPD_CANVAS_WIDTH - cols * EPD_TEXT_CHAR_WIDTH * (int)scale) / 2;
    if (x < 0) x = 0;

    return draw_run(x, y, s, len, max_cols, scale);
}

esp_err_t reader_render_page(reader_t *r, int page)
{
    if (r == NULL || page < 0 || page >= r->page_count) return ESP_ERR_INVALID_ARG;

    esp_err_t err = epd_canvas_clear(false);            /* white background */
    if (err != ESP_OK) return err;

    /* Header "current/total" at y = 0, scale 1. The canvas is 212 px wide, so
     * a snapshot of the page numbers always fits one line. */
    char header[24];
    snprintf(header, sizeof(header), "%d/%d", page + 1, r->page_count);
    err = epd_draw_string(0, 0, header, 1, true);
    if (err != ESP_OK) return err;

    if (r->pages[page].kind == READER_PAGE_TITLE) {
        const char *title = r->pages[page].title;
        const size_t len = r->pages[page].title_len;
        if (title == NULL || len == 0) return ESP_OK;

        const int wide_cols = canvas_cols(2);           /* 13 at EPD 8x17 */
        if (count_cols(title, len, wide_cols + 1) <= wide_cols) {
            /* Short heading: double size, one line, centred on y = 40. */
            return draw_run_centered(40, title, len, 2);
        }

        /* Too wide for double size: scale 1, hard wrap at 26 columns, at most
         * two lines. The tail beyond two lines is dropped. */
        const int narrow_cols = canvas_cols(1);         /* 26 */
        const size_t cut = skip_cols(title, len, narrow_cols);
        err = draw_run_centered(40, title, cut, 1);
        if (err != ESP_OK) return err;
        if (cut < len) {
            err = draw_run_centered(40 + EPD_TEXT_CHAR_HEIGHT, title + cut,
                                    len - cut, 1);
        }
        return err;
    }

    /* Body page: line i at y = 17 * (i + 1), at most 5 lines, 26 columns. */
    int lines = reader_page_line_count(r, page);
    if (lines > READER_LINES_PER_PAGE) lines = READER_LINES_PER_PAGE;

    const int body_cols = canvas_cols(1);
    for (int i = 0; i < lines; ++i) {
        size_t len = 0;
        const char *text = reader_page_line(r, page, i, &len);
        if (text == NULL) continue;

        err = draw_run(0, EPD_TEXT_CHAR_HEIGHT * (i + 1), text, len, body_cols, 1);
        if (err != ESP_OK) return err;
    }
    return err;
}

void reader_close(reader_t *r)
{
    if (r == NULL) return;

    free(r->pages);
    free(r->buf);
    free(r->path);
    memset(r, 0, sizeof(*r));
}
