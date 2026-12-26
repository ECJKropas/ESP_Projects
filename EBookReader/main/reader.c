/* reader.c - streaming paginator + page renderer.
 * No epd_* call, no panel refresh, no SPI access from the paginating side.
 * See reader.h for the layout and the memory contract.
 *
 * Why streaming: the previous version read the whole book into one buffer that
 * grew 8 KiB -> 16 KiB -> ... -> 256 KiB. On this board that growth failed with
 * ESP_ERR_NO_MEM long before the limit (no large contiguous block), so the
 * device stopped at "READ ERROR". Now the file is streamed once to build a page
 * index (8 bytes per page, allocated in 64-page blocks) and the text of a page
 * is re-read from the card into a fixed 512-byte cache when it is drawn.
 */
#include "reader.h"
#include "epd_il0376f.h"                /* canvas + glyph API, drawing only */

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "esp_heap_caps.h"
#include "esp_log.h"

static const char *TAG = "reader";

/* ---------------------------------------------------------------- helpers */

/* Blanks never take a column. '\r' counts as blank: it is zero width too, and
 * an interior CR can end up at the tail of a line. */
static bool reader_blank(char c)
{
    return c == ' ' || c == '\t' || c == '\r';
}

/* Trim trailing blanks and return the new length. */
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

/* ASCII case-insensitive equality of two file names. FAT hands back the name in
 * whatever case it was created with, so "theoldmanandthesea.txt" on the card
 * must still match the default book. */
static bool reader_name_equals(const char *a, const char *b)
{
    while (*a != '\0' && *b != '\0') {
        char ca = *a;
        char cb = *b;
        if (ca >= 'A' && ca <= 'Z') ca = (char)(ca - 'A' + 'a');
        if (cb >= 'A' && cb <= 'Z') cb = (char)(cb - 'A' + 'a');
        if (ca != cb) return false;
        ++a;
        ++b;
    }
    return *a == '\0' && *b == '\0';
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

/* ---------------------------------------------------- byte source (the file) */

#define READER_IO_CHUNK 128                          /* keeps every read small */

typedef struct {
    FILE *f;
    unsigned char io[READER_IO_CHUNK];
    uint32_t buf_off;                                /* file offset of io[0] */
    size_t buf_len;
    size_t buf_idx;
} reader_src_t;

static void src_init(reader_src_t *s, FILE *f)
{
    s->f = f;
    s->buf_off = 0;
    s->buf_len = 0;
    s->buf_idx = 0;
}

static bool src_seek(reader_src_t *s, uint32_t off)
{
    if (fseek(s->f, (long)off, SEEK_SET) != 0) return false;
    s->buf_off = off;
    s->buf_len = 0;
    s->buf_idx = 0;
    return true;
}

static uint32_t src_pos(const reader_src_t *s)
{
    return s->buf_off + (uint32_t)s->buf_idx;
}

static int src_getc(reader_src_t *s)
{
    if (s->buf_idx >= s->buf_len) {
        size_t got = fread(s->io, 1, sizeof(s->io), s->f);
        if (got == 0) return -1;                     /* EOF or unreadable card */
        s->buf_off += (uint32_t)s->buf_len;
        s->buf_len = got;
        s->buf_idx = 0;
    }
    return (int)s->io[s->buf_idx++];
}

/* Step back over the byte src_getc() just returned; it is still in io[]. */
static void src_ungetc(reader_src_t *s)
{
    if (s->buf_idx > 0) --s->buf_idx;
}

/* ---------------------------------------------------------- logical lines */

/* One wrapped display line: a heading page or a body line of at most
 * READER_COLS columns. */
typedef struct {
    uint8_t kind;                                    /* READER_PAGE_TITLE / BODY */
    uint32_t off;                                    /* file offset of the first byte */
    uint16_t len;
} reader_unit_t;

/* Sliding window over one logical line. Wrapping is decided by column count and
 * end of line only, never by a window boundary, so paginating a page and
 * re-reading it from an arbitrary offset produce the same wrapped lines. */
typedef struct {
    reader_src_t src;
    char *win;
    size_t cap;

    size_t len;                                      /* valid bytes in win[] */
    size_t pos;                                      /* consumed bytes in win[] */
    uint32_t off;                                    /* file offset of win[0] */
    bool eol;                                        /* win[] reaches the line end */
    bool open;                                       /* current line not finished */
    bool skip;                                       /* drop the rest of the line */
    uint8_t kind;                                    /* READER_PAGE_TITLE / BODY */
} reader_iter_t;

static void iter_reset(reader_iter_t *it, FILE *f, char *win, size_t cap)
{
    src_init(&it->src, f);
    it->win = win;
    it->cap = cap;
    it->len = 0;
    it->pos = 0;
    it->off = 0;
    it->eol = false;
    it->open = false;
    it->skip = false;
    it->kind = READER_PAGE_BODY;
}

/* Append bytes to the window, keeping the unconsumed tail, until it is full or
 * the logical line ends. Every byte except the '\n', the CRLF pair and a final
 * CR is kept, so a window index maps straight to a file offset. Returns false
 * when nothing was appended. */
static bool win_fill(reader_iter_t *it)
{
    if (it->eol) return false;

    if (it->pos > 0) {
        const size_t keep = it->len - it->pos;
        memmove(it->win, it->win + it->pos, keep);
        it->off += (uint32_t)it->pos;
        it->len = keep;
        it->pos = 0;
    }
    if (it->len >= it->cap) return false;

    bool got = false;
    while (it->len < it->cap) {
        const int c = src_getc(&it->src);
        if (c == -1) { it->eol = true; break; }      /* EOF closes the line */
        got = true;
        if (c == '\n') { it->eol = true; break; }
        if (c == '\r') {
            const int d = src_getc(&it->src);
            if (d == -1) { it->eol = true; break; }  /* CR at EOF */
            if (d == '\n') { it->eol = true; break; }/* CRLF */
            src_ungetc(&it->src);                    /* interior CR: keep as zero width */
            it->win[it->len++] = (char)c;
            continue;
        }
        it->win[it->len++] = (char)c;
    }
    return got;
}

/* Move to the next logical line that carries text and classify it: a line whose
 * first byte is not blank and is not a separator is a heading. Returns false at
 * EOF. On return pos points at the first drawn byte of the line. */
static bool line_open(reader_iter_t *it)
{
    for (;;) {
        it->len = 0;
        it->pos = 0;
        it->eol = false;
        it->kind = READER_PAGE_BODY;
        it->off = src_pos(&it->src);                 /* previous line is fully consumed */

        if (!win_fill(it)) return false;              /* EOF, nothing left at all */
        if (it->len == 0) continue;                   /* an empty line is just '\n' */

        for (;;) {                                   /* skip the leading blanks */
            while (it->pos < it->len && reader_blank(it->win[it->pos])) ++it->pos;
            if (it->pos < it->len) break;
            if (it->eol) break;
            if (!win_fill(it)) break;
        }

        if (it->pos >= it->len) continue;            /* blank line */
        if (it->eol && reader_separator(it->win + it->pos, it->len - it->pos)) continue;
        if (it->pos == 0) it->kind = READER_PAGE_TITLE;
        return true;
    }
}

/* Emit the next wrapped line of the current body line. Returns false once the
 * body line has nothing left to draw. */
static bool body_emit(reader_iter_t *it, reader_unit_t *u)
{
    for (;;) {
        const size_t start = it->pos;
        size_t end = start;
        int cols = 0;

        while (end < it->len && cols < READER_COLS &&
               (end - start) < READER_SEG_MAX_BYTES) {
            const unsigned char b = (unsigned char)it->win[end];
            if (b < 0x80 && b != '\r') ++cols;
            end += utf8_span(it->win + end, it->len - end);
        }

        const bool full = (cols >= READER_COLS) ||
                          ((end - start) >= READER_SEG_MAX_BYTES);
        const bool at_end = it->eol && (end >= it->len);

        if (!full && !at_end) {
            if (win_fill(it)) continue;              /* window refilled, re-measure */
            if (it->eol) continue;                   /* line ended, re-measure */
            if (end == start) return false;          /* defensive: no progress */
            /* Window cannot grow any further: cut here rather than loop. */
            u->kind = READER_PAGE_BODY;
            u->off = it->off + (uint32_t)start;
            u->len = (uint16_t)(end - start);
            it->pos = end;
            return true;
        }

        size_t len = end - start;
        if (at_end) len = reader_trim_tail(it->win + start, len);

        if (len == 0) {                              /* nothing but blanks left */
            it->pos = end;
            return false;
        }

        u->kind = READER_PAGE_BODY;
        u->off = it->off + (uint32_t)start;
        u->len = (uint16_t)len;
        it->pos = start + len;
        return true;
    }
}

/* Next body line of the current page: stays on the open logical line while it
 * has wrapped lines left, then moves on to the next logical line. Headings are
 * never reached here: a heading always ends the body page in front of it. */
static bool body_next(reader_iter_t *it, reader_unit_t *u)
{
    for (;;) {
        if (it->open) {
            if (body_emit(it, u)) return true;
            it->open = false;
            continue;
        }

        if (!line_open(it)) return false;
        it->kind = READER_PAGE_BODY;          /* resumed body page: never a heading */
        it->open = true;
        if (body_emit(it, u)) return true;
        it->open = false;
    }
}

/* Next unit of the book. Returns false when the whole file has been consumed. */
static bool iter_next(reader_iter_t *it, reader_unit_t *u)
{
    for (;;) {
        if (it->skip) {                              /* drop the rest of a long heading */
            while (!it->eol) {
                it->pos = it->len;
                if (!win_fill(it)) {
                    it->eol = true;
                    break;
                }
            }
            it->skip = false;
            it->open = false;
        }

        if (it->open) {
            if (it->kind == READER_PAGE_TITLE) {
                it->skip = true;
                it->open = false;
                continue;
            }
            if (body_emit(it, u)) return true;
            it->open = false;
            continue;
        }

        if (!line_open(it)) return false;
        it->open = true;

        if (it->kind == READER_PAGE_TITLE) {
            /* Heading: the whole line on its own page, tail trimmed. */
            size_t end;
            for (;;) {
                const size_t avail = it->len - it->pos;
                if (avail >= READER_SEG_MAX_BYTES) {
                    end = it->pos + READER_SEG_MAX_BYTES;
                    break;
                }
                if (it->eol) {
                    end = it->pos + reader_trim_tail(it->win + it->pos, avail);
                    break;
                }
                if (!win_fill(it)) {                 /* cannot grow: take what we have */
                    end = it->pos + avail;
                    break;
                }
            }

            u->kind = READER_PAGE_TITLE;
            u->off = it->off + (uint32_t)it->pos;
            u->len = (uint16_t)(end > it->pos ? end - it->pos : 0);
            it->pos = end;
            it->skip = true;
            return true;
        }

        if (body_emit(it, u)) return true;
        it->open = false;
    }
}

/* ------------------------------------------------------------- page index */

static const reader_page_block_t *block_of(const reader_t *r, int index)
{
    if (r == NULL || index < 0 || index >= r->page_count) return NULL;

    int skip = index / READER_PAGES_PER_BLOCK;
    const reader_page_block_t *b = r->blocks;
    while (skip > 0 && b != NULL) {
        b = b->next;
        --skip;
    }
    return b;
}

static const reader_page_t *page_ref(const reader_t *r, int index)
{
    const reader_page_block_t *b = block_of(r, index);
    if (b == NULL) return NULL;
    return &b->page[index % READER_PAGES_PER_BLOCK];
}

static reader_page_t *page_at(reader_t *r, int index)
{
    if (r == NULL || index < 0 || index >= r->page_count) return NULL;

    int skip = index / READER_PAGES_PER_BLOCK;
    reader_page_block_t *b = r->blocks;
    while (skip > 0 && b != NULL) {
        b = b->next;
        --skip;
    }
    if (b == NULL) return NULL;
    return &b->page[index % READER_PAGES_PER_BLOCK];
}

/* Append one page. Blocks are calloc'd one at a time, so the largest single
 * allocation stays sizeof(reader_page_block_t) and heap fragmentation can no
 * longer fail a pagination. Returns the new page index or -1. */
static int push_page(reader_t *r, reader_page_block_t **tail, uint8_t kind, uint32_t off)
{
    if (*tail == NULL || (r->page_count % READER_PAGES_PER_BLOCK) == 0) {
        reader_page_block_t *b = calloc(1, sizeof(*b));
        if (b == NULL) {
            ESP_LOGE(TAG, "page block allocation failed at %d pages", r->page_count);
            return -1;
        }
        if (*tail != NULL) (*tail)->next = b;
        else r->blocks = b;
        *tail = b;
    }

    reader_page_t *page = &(*tail)->page[r->page_count % READER_PAGES_PER_BLOCK];
    page->off = off;
    page->kind = kind;
    page->lines = 0;
    return r->page_count++;
}

/* ------------------------------------------------------------- pagination */

static esp_err_t paginate(reader_t *r)
{
    FILE *f = fopen(r->path, "rb");
    if (f == NULL) {
        ESP_LOGE(TAG, "fopen(%s) failed (errno=%d)", r->path, errno);
        return ESP_ERR_NOT_FOUND;
    }

    reader_iter_t it;
    iter_reset(&it, f, r->line, sizeof(r->line));

    reader_page_block_t *tail = NULL;
    int open_page = -1;
    bool too_big = false;
    bool too_many_pages = false;
    reader_unit_t u;

    while (iter_next(&it, &u)) {
        /* Stop on the first page that would not fit the capped index. */
        if (r->page_count >= READER_MAX_PAGES) {
            too_many_pages = true;
            break;
        }
        if (u.off + u.len > READER_MAX_FILE_BYTES ||
            src_pos(&it.src) > READER_MAX_FILE_BYTES) {
            too_big = true;
            break;
        }

        if (u.kind == READER_PAGE_TITLE) {
            if (push_page(r, &tail, READER_PAGE_TITLE, u.off) < 0) {
                fclose(f);
                return ESP_ERR_NO_MEM;
            }
            ++r->title_pages;
            open_page = -1;                           /* body restarts after a heading */
            continue;
        }

        reader_page_t *open = (open_page >= 0) ? page_at(r, open_page) : NULL;
        if (open == NULL || open->lines >= READER_LINES_PER_PAGE) {
            open_page = push_page(r, &tail, READER_PAGE_BODY, u.off);
            if (open_page < 0) {
                fclose(f);
                return ESP_ERR_NO_MEM;
            }
            ++r->body_pages;
            open = page_at(r, open_page);
        }
        if (open != NULL) ++open->lines;
    }

    fclose(f);

    if (too_big) {
        ESP_LOGE(TAG, "%s exceeds the %d byte limit", r->path,
                 (int)READER_MAX_FILE_BYTES);
        return ESP_ERR_INVALID_SIZE;
    }
    if (too_many_pages) {
        ESP_LOGE(TAG, "%s needs more than %d pages, index cap reached", r->path,
                 (int)READER_MAX_PAGES);
        return ESP_ERR_INVALID_SIZE;
    }
    return ESP_OK;
}

/* ----------------------------------------------------------- page text load */

/* Read the text of one page from the card into r->text[]. Cached, so the
 * accessors and the renderer can call it freely. */
static esp_err_t load_page(reader_t *r, int page)
{
    const reader_page_t *p = page_ref(r, page);
    if (p == NULL) return ESP_ERR_INVALID_ARG;
    if (r->text_page == page) return ESP_OK;

    r->text_page = -1;

    FILE *f = fopen(r->path, "rb");
    if (f == NULL) {
        ESP_LOGE(TAG, "fopen(%s) failed (errno=%d)", r->path, errno);
        return ESP_ERR_NOT_FOUND;
    }

    reader_iter_t it;
    iter_reset(&it, f, r->line, sizeof(r->line));
    if (!src_seek(&it.src, p->off)) {
        fclose(f);
        ESP_LOGE(TAG, "seek to %u failed for page %d", (unsigned)p->off, page + 1);
        return ESP_FAIL;
    }
    it.off = p->off;

    const bool body = (p->kind == READER_PAGE_BODY);
    if (body) {
        /* Resume inside the line at p->off: p->off is the first byte that is
         * drawn, so the blanks pagination stripped must not be re-counted and a
         * wrapped tail must never be mistaken for a heading. */
        it.kind = READER_PAGE_BODY;
        it.open = true;
    }

    const int want = body ? p->lines : 1;
    size_t used = 0;
    int got = 0;
    reader_unit_t u;

    while (got < want) {
        const bool have = body ? body_next(&it, &u) : iter_next(&it, &u);
        if (!have) break;

        const size_t at = (size_t)(u.off - it.off);
        size_t copy = u.len;
        if (at >= it.len) copy = 0;
        else if (at + copy > it.len) copy = it.len - at;
        if (used + copy > sizeof(r->text)) copy = sizeof(r->text) - used;
        if (copy == 0) break;                         /* page text grew shorter */

        memcpy(r->text + used, it.win + at, copy);

        if (body) {
            r->line_off[got] = (uint16_t)used;
            r->line_len[got] = (uint16_t)copy;
        } else {
            r->title_len = (uint16_t)copy;
        }
        used += copy;
        ++got;
    }

    fclose(f);

    if (got < want) {
        ESP_LOGE(TAG, "page %d/%d short read (%d of %d lines)", page + 1,
                 r->page_count, got, want);
        return ESP_FAIL;
    }

    r->text_page = page;
    return ESP_OK;
}

/* --------------------------------------------------------------- public API */

esp_err_t reader_open_dir(reader_t *r, const char *dir)
{
    if (r == NULL || dir == NULL) return ESP_ERR_INVALID_ARG;
    reader_close(r);

    ESP_LOGI(TAG, "open %s: heap free=%u largest=%u", dir,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));

    DIR *d = opendir(dir);
    if (d == NULL) {
        ESP_LOGW(TAG, "opendir(%s) failed (errno=%d)", dir, errno);
        return ESP_ERR_NOT_FOUND;
    }

    /* Keep the smallest file name seen so far; stat() rejects directories and
     * stale entries before a name is accepted. A name that matches
     * READER_DEFAULT_BOOK wins over that ordering and is kept separately. */
    char *want_path = NULL;
    char *best_path = NULL;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (!reader_txt_suffix(ent->d_name)) continue;
        if (ent->d_type == DT_DIR) continue;

        size_t need = strlen(dir) + 1 + strlen(ent->d_name) + 1;
        char *cand = malloc(need);
        if (cand == NULL) {
            free(want_path);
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

        if (reader_name_equals(ent->d_name, READER_DEFAULT_BOOK)) {
            if (want_path == NULL) want_path = cand;      /* first match wins */
            else free(cand);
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

    if (want_path != NULL) {
        free(best_path);
        best_path = want_path;
        ESP_LOGI(TAG, "default book %s found", READER_DEFAULT_BOOK);
    } else if (best_path != NULL) {
        ESP_LOGW(TAG, "%s not found, using the first .txt instead",
                 READER_DEFAULT_BOOK);
    }

    if (best_path == NULL) {
        ESP_LOGW(TAG, "no .txt file in %s", dir);
        return ESP_ERR_NOT_FOUND;
    }

    r->path = best_path;                            /* owned by r from here on */

    struct stat st;
    r->file_size = -1;
    if (stat(r->path, &st) == 0 && S_ISREG(st.st_mode)) r->file_size = (int)st.st_size;

    /* stat() size lets an oversized book fail before a single byte is read. */
    if (r->file_size > READER_MAX_FILE_BYTES) {
        ESP_LOGE(TAG, "%s is %d bytes, limit is %d", r->path, r->file_size,
                 (int)READER_MAX_FILE_BYTES);
        reader_close(r);
        return ESP_ERR_INVALID_SIZE;
    }

    esp_err_t err = paginate(r);
    if (err != ESP_OK) {
        reader_close(r);
        return err;
    }

    ESP_LOGI(TAG, "path=%s size=%d pages=%d title_pages=%d body_pages=%d",
             r->path, r->file_size, r->page_count, r->title_pages, r->body_pages);
    ESP_LOGI(TAG, "layout cols=%d lines_per_page=%d heap free=%u largest=%u",
             READER_COLS, READER_LINES_PER_PAGE,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));

    return ESP_OK;
}

int reader_page_count(const reader_t *r)
{
    return (r != NULL) ? r->page_count : 0;
}

int reader_page_kind(const reader_t *r, int page)
{
    const reader_page_t *p = page_ref(r, page);
    return (p != NULL) ? p->kind : -1;
}

const char *reader_page_title(reader_t *r, int page, size_t *len)
{
    if (len != NULL) *len = 0;

    const reader_page_t *p = page_ref(r, page);
    if (p == NULL || p->kind != READER_PAGE_TITLE) return NULL;
    if (load_page(r, page) != ESP_OK) return NULL;

    if (len != NULL) *len = r->title_len;
    return r->text;
}

int reader_page_line_count(const reader_t *r, int page)
{
    const reader_page_t *p = page_ref(r, page);
    if (p == NULL || p->kind != READER_PAGE_BODY) return 0;
    return p->lines;
}

const char *reader_page_line(reader_t *r, int page, int line_index, size_t *len)
{
    if (len != NULL) *len = 0;

    const reader_page_t *p = page_ref(r, page);
    if (p == NULL || p->kind != READER_PAGE_BODY) return NULL;
    if (line_index < 0 || line_index >= p->lines) return NULL;
    if (load_page(r, page) != ESP_OK) return NULL;

    if (len != NULL) *len = r->line_len[line_index];
    return r->text + r->line_off[line_index];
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
    const reader_page_t *p = page_ref(r, page);
    if (p == NULL) return ESP_ERR_INVALID_ARG;

    /* Pull the text first: a card that stopped answering must not leave a
     * half drawn page on the canvas. */
    esp_err_t err = load_page(r, page);
    if (err != ESP_OK) return err;

    err = epd_canvas_clear(false);                       /* white background */
    if (err != ESP_OK) return err;

    /* Header "current/total" at y = 0, scale 1. The canvas is 212 px wide, so
     * a snapshot of the page numbers always fits one line. */
    char header[24];
    snprintf(header, sizeof(header), "%d/%d", page + 1, r->page_count);
    err = epd_draw_string(0, 0, header, 1, true);
    if (err != ESP_OK) return err;

    if (p->kind == READER_PAGE_TITLE) {
        const char *title = r->text;
        const size_t len = r->title_len;
        if (len == 0) return ESP_OK;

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
    int lines = p->lines;
    if (lines > READER_LINES_PER_PAGE) lines = READER_LINES_PER_PAGE;

    const int body_cols = canvas_cols(1);
    for (int i = 0; i < lines; ++i) {
        const size_t len = r->line_len[i];
        if (len == 0) continue;

        err = draw_run(0, EPD_TEXT_CHAR_HEIGHT * (i + 1),
                       r->text + r->line_off[i], len, body_cols, 1);
        if (err != ESP_OK) return err;
    }
    return err;
}

void reader_close(reader_t *r)
{
    if (r == NULL) return;

    reader_page_block_t *b = r->blocks;
    while (b != NULL) {
        reader_page_block_t *next = b->next;
        free(b);
        b = next;
    }
    free(r->path);

    r->path = NULL;
    r->file_size = 0;
    r->blocks = NULL;
    r->page_count = 0;
    r->title_pages = 0;
    r->body_pages = 0;
    r->text_page = -1;
    r->title_len = 0;
    memset(r->line_off, 0, sizeof(r->line_off));
    memset(r->line_len, 0, sizeof(r->line_len));
}