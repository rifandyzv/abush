#define _XOPEN_SOURCE 700
#include "terminal.h"

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

enum { DEFAULT_COLOR = -1, TRUE_COLOR = 1 << 24 };
enum { BOLD = 1, DIM = 2, ITALIC = 4, UNDERLINE = 8, BLINK = 16,
       INVERSE = 32, HIDDEN = 64, STRIKE = 128 };
enum Parser { TEXT, ESC, CSI, STRING, STRING_ESC, DESIGNATE, ESC_INTERMEDIATE };

typedef struct { int fg, bg; unsigned flags; } Style;
typedef struct { uint32_t text[3]; Style style; int width; } Cell;
typedef struct {
    int row, col;
    Style style;
    bool wrap, graphics[2];
    unsigned charset;
} Cursor;

typedef struct {
    Cell cells[MAX_ROWS][MAX_COLS];
    Cursor cursor, saved;
    int top, bottom;
} Screen;

static const Style default_style = { DEFAULT_COLOR, DEFAULT_COLOR, 0 };
static const int private_modes[] = { 1, 9, 1000, 1002, 1003, 1004, 1005, 1006, 1015, 2004 };
enum { APPLICATION_KEYPAD = 1 << 10 };

struct Terminal {
    Screen primary, alternate, *screen;
    Buffer history[HISTORY_LINES];
    unsigned oldest, count;
    int rows, cols;
    bool dirty[MAX_ROWS], tabs[MAX_COLS];
    bool changed, clear, visible, autowrap, origin, insert;
    unsigned modes, rendered_modes;
    enum Parser parser;
    char sequence[128];
    size_t sequence_len;
    bool overflow, osc;
    unsigned designate, utf_left;
    uint32_t utf, utf_min, previous;
};

bool append(Buffer *buffer, const void *data, size_t len)
{
    if (!len)
        return true;
    if (len > BUFFER_LIMIT - buffer->len)
        return false;
    if (buffer->len + len > buffer->cap) {
        size_t cap = buffer->cap ? buffer->cap : 128;
        while (cap < buffer->len + len)
            cap *= 2;
        char *next = realloc(buffer->data, cap);
        if (!next)
            return false;
        buffer->cap = cap;
        buffer->data = next;
    }
    memcpy(buffer->data + buffer->len, data, len);
    buffer->len += len;
    return true;
}

static bool str(Buffer *out, const char *s)
{
    return append(out, s, strlen(s));
}

static bool fmt(Buffer *out, const char *format, ...)
{
    char bytes[96];
    va_list args;
    va_start(args, format);
    int len = vsnprintf(bytes, sizeof bytes, format, args);
    va_end(args);
    return len >= 0 && (size_t)len < sizeof bytes && append(out, bytes, (size_t)len);
}

static int min(int a, int b)
{
    return a < b ? a : b;
}

static int clamp(int value, int low, int high)
{
    return value < low ? low : min(value, high);
}

static bool write_char(Buffer *out, uint32_t c)
{
    unsigned char bytes[4];
    size_t len = 0;
    if (c >= 0x10000) {
        bytes[len++] = 0xf0 | (c >> 18);
        bytes[len++] = 0x80 | ((c >> 12) & 63);
    } else if (c >= 0x800) {
        bytes[len++] = 0xe0 | (c >> 12);
    }
    if (c >= 0x800)
        bytes[len++] = 0x80 | ((c >> 6) & 63);
    else if (c >= 0x80)
        bytes[len++] = 0xc0 | (c >> 6);
    bytes[len++] = c >= 0x80 ? 0x80 | (c & 63) : c;
    return append(out, bytes, len);
}

static bool write_cell(Buffer *out, const Cell *cell)
{
    if (cell->width < 0)
        return true;
    if (!cell->text[0])
        return str(out, " ");
    for (size_t i = 0; i < sizeof cell->text / sizeof *cell->text && cell->text[i]; i++) {
        if (!write_char(out, cell->text[i]))
            return false;
    }
    return true;
}

static Cell blank(Style style)
{
    return (Cell){ .style = { DEFAULT_COLOR, style.bg, 0 }, .width = 1 };
}

static void erase(Cell *cells, int start, int end, Style style)
{
    for (int col = start; col < end; col++)
        cells[col] = blank(style);
}

static void dirty(Terminal *term, int row)
{
    term->dirty[row] = term->changed = true;
}

static void clear_screen(const Terminal *term, Screen *screen)
{
    for (int row = 0; row < term->rows; row++)
        erase(screen->cells[row], 0, term->cols, default_style);
    screen->saved = screen->cursor = (Cursor){ .style = default_style };
    screen->top = 0;
    screen->bottom = term->rows - 1;
}

static void reset(Terminal *term)
{
    clear_screen(term, &term->primary);
    clear_screen(term, &term->alternate);
    term->screen = &term->primary;
    term->visible = term->autowrap = term->changed = term->clear = true;
    term->origin = term->insert = false;
    term->modes = term->previous = 0;
    for (int i = 0; i < MAX_COLS; i++)
        term->tabs[i] = i > 0 && i % 8 == 0;
}

Terminal *terminal_new(unsigned rows, unsigned cols)
{
    Terminal *term = calloc(1, sizeof *term);
    if (term) {
        term->rows = rows && rows <= MAX_ROWS ? (int)rows : rows ? MAX_ROWS : 24;
        term->cols = cols && cols <= MAX_COLS ? (int)cols : cols ? MAX_COLS : 80;
        reset(term);
    }
    return term;
}

static void clear_history(Terminal *term)
{
    for (size_t i = 0; i < HISTORY_LINES; i++) {
        free(term->history[i].data);
        term->history[i] = (Buffer){0};
    }
    term->count = term->oldest = 0;
}

void terminal_free(Terminal *term)
{
    if (term) {
        clear_history(term);
        free(term);
    }
}

static void repair(Cell *cells, int cols)
{
    for (int col = 0; col < cols; col++) {
        if ((cells[col].width < 0 && (col == 0 || cells[col - 1].width != 2)) ||
            (cells[col].width == 2 && (col == cols - 1 || cells[col + 1].width >= 0)))
            cells[col] = blank(cells[col].style);
    }
}

static void resize_screen(const Terminal *term, Screen *screen, int rows, int cols)
{
    for (int row = 0; row < rows; row++) {
        erase(screen->cells[row], row < term->rows ? min(term->cols, cols) : 0,
              cols, default_style);
        repair(screen->cells[row], cols);
    }
    screen->cursor.row = min(screen->cursor.row, rows - 1);
    screen->cursor.col = min(screen->cursor.col, cols - 1);
    screen->saved.row = min(screen->saved.row, rows - 1);
    screen->saved.col = min(screen->saved.col, cols - 1);
    screen->cursor.wrap = screen->saved.wrap = false;
    screen->top = 0;
    screen->bottom = rows - 1;
}

void terminal_resize(Terminal *term, unsigned rows, unsigned cols)
{
    int height = rows > MAX_ROWS ? MAX_ROWS : rows ? (int)rows : 24;
    int width = cols > MAX_COLS ? MAX_COLS : cols ? (int)cols : 80;
    if (height == term->rows && width == term->cols)
        return;
    resize_screen(term, &term->primary, height, width);
    resize_screen(term, &term->alternate, height, width);
    term->rows = height;
    term->cols = width;
    term->clear = term->changed = true;
}

static void remember(Terminal *term, const Cell *cells)
{
    unsigned index = (term->oldest + term->count) % HISTORY_LINES;
    Buffer *line = &term->history[index];
    line->len = 0;
    int end = term->cols;
    while (end && (cells[end - 1].text[0] == ' ' ||
                   (!cells[end - 1].text[0] && cells[end - 1].width >= 0)))
        end--;
    for (int col = 0; col < end; col++) {
        if (!write_cell(line, &cells[col]))
            break;
    }
    if (term->count == HISTORY_LINES)
        term->oldest = (term->oldest + 1) % HISTORY_LINES;
    else
        term->count++;
}

static void scroll(Terminal *term, int top, int bottom, int count, bool up, bool history)
{
    Screen *screen = term->screen;
    count = min(count, bottom - top + 1);
    if (up && history && screen == &term->primary && top == 0 && bottom == term->rows - 1) {
        for (int row = top; row < top + count; row++)
            remember(term, screen->cells[row]);
    }
    int remaining = bottom - top + 1 - count;
    if (remaining) {
        int source = up ? top + count : top;
        int dest = up ? top : top + count;
        memmove(screen->cells[dest], screen->cells[source], remaining * sizeof screen->cells[0]);
    }
    int first = up ? bottom - count + 1 : top;
    for (int row = first; row < first + count; row++)
        erase(screen->cells[row], 0, term->cols, screen->cursor.style);
    for (int row = top; row <= bottom; row++)
        dirty(term, row);
}

static void line_feed(Terminal *term, bool reverse)
{
    Screen *screen = term->screen;
    Cursor *cursor = &screen->cursor;
    cursor->wrap = false;
    if (cursor->row == (reverse ? screen->top : screen->bottom))
        scroll(term, screen->top, screen->bottom, 1, !reverse, true);
    else
        cursor->row = clamp(cursor->row + (reverse ? -1 : 1), 0, term->rows - 1);
}

static void erase_row(Terminal *term, int row, int from, int to)
{
    Cell *cells = term->screen->cells[row];
    if (from && cells[from].width < 0)
        from--;
    if (to < term->cols && cells[to].width < 0)
        to++;
    erase(cells, from, to, term->screen->cursor.style);
    dirty(term, row);
}

static void shift_cells(Terminal *term, int n, bool insert)
{
    Cursor *cursor = &term->screen->cursor;
    Cell *cells = term->screen->cells[cursor->row];
    int col = cursor->col;
    n = min(n, term->cols - col);
    int src = insert ? col : col + n;
    int dest = insert ? col + n : col;
    memmove(cells + dest, cells + src, (term->cols - col - n) * sizeof *cells);
    int blank_col = insert ? col : term->cols - n;
    erase(cells, blank_col, blank_col + n, cursor->style);
    repair(cells, term->cols);
    dirty(term, cursor->row);
}

static void printable(Terminal *term, uint32_t c)
{
    static const uint32_t graphics[] = {
        0x25c6, 0x2592, 0x2409, 0x240c, 0x240d, 0x240a, 0x00b0, 0x00b1,
        0x2424, 0x240b, 0x2518, 0x2510, 0x250c, 0x2514, 0x253c, 0x23ba,
        0x23bb, 0x2500, 0x23bc, 0x23bd, 0x251c, 0x2524, 0x2534, 0x252c,
        0x2502, 0x2264, 0x2265, 0x03c0, 0x2260, 0x00a3, 0x00b7
    };
    Cursor *cursor = &term->screen->cursor;
    term->previous = c;
    if (cursor->graphics[cursor->charset] && c >= 0x60 && c <= 0x7e)
        c = graphics[c - 0x60];
    int width = wcwidth((wchar_t)c);
    if (width == 0) {
        int col = cursor->col - !cursor->wrap;
        if (col < 0)
            return;
        Cell *cell = &term->screen->cells[cursor->row][col];
        if (col && cell->width < 0)
            cell--;
        for (size_t i = 1; i < sizeof cell->text / sizeof *cell->text; i++) {
            if (cell->text[0] && !cell->text[i]) {
                cell->text[i] = c;
                dirty(term, cursor->row);
                break;
            }
        }
        return;
    }
    if (width < 0 || width > term->cols) {
        c = 0xfffd;
        width = 1;
    }
    if (cursor->wrap || cursor->col + width > term->cols) {
        if (term->autowrap) {
            cursor->col = 0;
            line_feed(term, false);
        } else {
            cursor->col = term->cols - width;
        }
    }
    int col = cursor->col;
    if (term->insert)
        shift_cells(term, width, true);
    erase_row(term, cursor->row, col, col + width);
    Cell *cells = term->screen->cells[cursor->row];
    cells[col] = (Cell){ .text = { c }, .style = cursor->style, .width = width };
    if (width == 2)
        cells[col + 1] = (Cell){ .style = cursor->style, .width = -1 };
    cursor->col = min(col + width, term->cols - 1);
    cursor->wrap = term->autowrap && col + width == term->cols;
}

static void move(Terminal *term, int row, int col)
{
    Screen *screen = term->screen;
    screen->cursor.row = clamp(row, term->origin ? screen->top : 0,
                              term->origin ? screen->bottom : term->rows - 1);
    screen->cursor.col = clamp(col, 0, term->cols - 1);
    screen->cursor.wrap = false;
}

static void tab(Terminal *term, int count, bool backward)
{
    Cursor *cursor = &term->screen->cursor;
    int border = backward ? 0 : term->cols - 1;
    int step = backward ? -1 : 1;
    while (count-- && cursor->col != border) {
        do {
            cursor->col += step;
        } while (cursor->col != border && !term->tabs[cursor->col]);
    }
    cursor->wrap = false;
}

static void erase_display(Terminal *term, int mode)
{
    Cursor *cursor = &term->screen->cursor;
    if (mode == 3 && term->screen == &term->primary) {
        clear_history(term);
    } else if (mode >= 0 && mode <= 2) {
        int start = mode == 0 ? cursor->row : 0;
        int end = mode == 1 ? cursor->row + 1 : term->rows;
        for (int row = start; row < end; row++)
            erase_row(term, row, mode == 0 && row == cursor->row ? cursor->col : 0,
                      mode == 1 && row == cursor->row ? cursor->col + 1 : term->cols);
    }
}

static void rendition(Style *style, const int *args, size_t count)
{
    static const unsigned flags[] = { 0, BOLD, DIM, ITALIC, UNDERLINE, BLINK,
                                     BLINK, INVERSE, HIDDEN, STRIKE };
    for (size_t i = 0; i < count; i++) {
        int p = args[i];
        if (p == 0)
            *style = default_style;
        else if (p < 10)
            style->flags |= flags[p];
        else if (p == 22)
            style->flags &= ~(BOLD | DIM);
        else if (p >= 23 && p <= 29)
            style->flags &= ~flags[p - 20];
        else if (p >= 30 && p <= 37)
            style->fg = p - 30;
        else if (p >= 40 && p <= 47)
            style->bg = p - 40;
        else if (p >= 90 && p <= 97)
            style->fg = p - 90 + 8;
        else if (p >= 100 && p <= 107)
            style->bg = p - 100 + 8;
        else if (p == 39 || p == 49)
            *(p == 39 ? &style->fg : &style->bg) = DEFAULT_COLOR;
        else if ((p == 38 || p == 48 || p == 58) && i + 1 < count) {
            int color = DEFAULT_COLOR;
            int kind = args[++i];
            if (kind == 5 && i + 1 < count)
                color = min(args[++i], 255);
            else if (kind == 2 && i + 3 < count) {
                color = TRUE_COLOR | (min(args[i + 1], 255) << 16) |
                        (min(args[i + 2], 255) << 8) | min(args[i + 3], 255);
                i += 3;
            }
            if (color >= 0 && p != 58)
                *(p == 38 ? &style->fg : &style->bg) = color;
        }
    }
}

static void set_mode(Terminal *term, int mode, bool on, bool private)
{
    if (!private) {
        if (mode == 4)
            term->insert = on;
        return;
    }
    Screen *screen = term->screen;
    switch (mode) {
    case 6: term->origin = on; move(term, on ? screen->top : 0, 0); break;
    case 7: term->autowrap = on; break;
    case 25: term->visible = on; break;
    case 1048:
        if (on)
            screen->saved = screen->cursor;
        else
            screen->cursor = screen->saved;
        break;
    case 47: case 1047: case 1049: {
        Screen *next = on ? &term->alternate : &term->primary;
        if (screen == next)
            break;
        if (mode == 1049) {
            if (on)
                term->primary.saved = term->primary.cursor;
            else
                term->primary.cursor = term->primary.saved;
        }
        if (on && mode != 47)
            clear_screen(term, next);
        term->screen = next;
        term->clear = true;
        break;
    }
    default:
        for (size_t i = 0; i < sizeof private_modes / sizeof *private_modes; i++) {
            if (private_modes[i] == mode) {
                unsigned bit = 1u << i;
                term->modes = on ? term->modes | bit : term->modes & ~bit;
                break;
            }
        }
        break;
    }
}

static bool csi(Terminal *term, unsigned char final, Buffer *replies)
{
    Screen *screen = term->screen;
    Cursor *cursor = &screen->cursor;
    int args[24] = {0};
    size_t count = 1, i = 0;
    char prefix = 0;
    if (term->sequence_len && strchr("?=>", term->sequence[0]))
        prefix = term->sequence[i++];
    for (; i < term->sequence_len; i++) {
        char c = term->sequence[i];
        if (c >= '0' && c <= '9') {
            if (args[count - 1] < 1000)
                args[count - 1] = args[count - 1] * 10 + c - '0';
        } else if (c == ';' && count < sizeof args / sizeof *args) {
            count++;
        } else {
            return true;
        }
    }
    if (prefix && !strchr("hlnc", final))
        return true;
    int n = args[0] ? args[0] : 1;
    int col = cursor->col, row = cursor->row;
    int second = args[1] ? args[1] : 1;
    int top = term->origin ? screen->top : 0;
    term->changed = true;
    switch (final) {
    case 'A': move(term, row - n, col); break;
    case 'B': case 'e': move(term, row + n, col); break;
    case 'C': case 'a': move(term, row, col + n); break;
    case 'D': move(term, row, col - n); break;
    case 'E': move(term, row + n, 0); break;
    case 'F': move(term, row - n, 0); break;
    case 'G': case 0x60: move(term, row, n - 1); break;
    case 'H': case 'f': move(term, top + n - 1, second - 1); break;
    case 'd': move(term, top + n - 1, col); break;
    case 'I': case 'Z': tab(term, n, final == 'Z'); break;
    case 'J': erase_display(term, args[0]); break;
    case 'K':
        if (args[0] <= 2)
            erase_row(term, row, args[0] == 0 ? col : 0, args[0] == 1 ? col + 1 : term->cols);
        break;
    case 'L': case 'M':
        if (row >= screen->top && row <= screen->bottom)
            scroll(term, row, screen->bottom, n, final == 'M', false);
        cursor->wrap = false;
        break;
    case 'S': case 'T': scroll(term, screen->top, screen->bottom, n, final == 'S', true); break;
    case '@': case 'P': shift_cells(term, n, final == '@'); break;
    case 'X': erase_row(term, row, col, min(col + n, term->cols)); break;
    case 'b': {
        uint32_t previous = term->previous;
        for (int repeat = 0; previous && repeat < n; repeat++)
            printable(term, previous);
        break;
    }
    case 'g':
        if (!args[0])
            term->tabs[col] = false;
        else if (args[0] == 3)
            memset(term->tabs, 0, sizeof term->tabs);
        break;
    case 'r': {
        int bottom = args[1] ? min(second, term->rows) : term->rows;
        if (n <= bottom && (n < bottom || term->rows == 1)) {
            screen->top = n - 1;
            screen->bottom = bottom - 1;
            move(term, term->origin ? screen->top : 0, 0);
        }
        break;
    }
    case 'm': rendition(&cursor->style, args, count); break;
    case 's': screen->saved = *cursor; break;
    case 'u': *cursor = screen->saved; break;
    case 'h': case 'l':
        for (i = 0; i < count; i++)
            set_mode(term, args[i], final == 'h', prefix == '?');
        break;
    case 'n':
        if (args[0] == 5 && !prefix)
            return str(replies, "\033[0n");
        if (args[0] == 6)
            return fmt(replies, "\033[%s%d;%dR", prefix == '?' ? "?" : "",
                       row - top + 1, col + 1);
        break;
    case 'c':
        if (prefix == '>')
            return str(replies, "\033[>0;0;0c");
        if (!prefix)
            return str(replies, "\033[?1;2c");
        break;
    case 't':
        if (args[0] == 18)
            return fmt(replies, "\033[8;%d;%dt", term->rows, term->cols);
        break;
    }
    return true;
}

static void control(Terminal *term, unsigned char c)
{
    Cursor *cursor = &term->screen->cursor;
    term->changed = true;
    switch (c) {
    case '\b': move(term, cursor->row, cursor->col - 1); break;
    case '\t': tab(term, 1, false); break;
    case '\n': case '\v': case '\f': line_feed(term, false); break;
    case '\r': cursor->col = 0; cursor->wrap = false; break;
    case 0x0e: cursor->charset = 1; break;
    case 0x0f: cursor->charset = 0; break;
    }
}

static void escape(Terminal *term, unsigned char c)
{
    Screen *screen = term->screen;
    term->parser = TEXT;
    term->changed = true;
    switch (c) {
    case '[': term->parser = CSI; term->sequence_len = 0; term->overflow = false; break;
    case ']': case 'P': case 'X': case '^': case '_':
        term->parser = STRING; term->osc = c == ']'; break;
    case '(': case ')': term->designate = c == ')'; term->parser = DESIGNATE; break;
    case ' ': case '#': case '%': case '*': case '+': case '-': case '.': case '/':
        term->parser = ESC_INTERMEDIATE; break;
    case '7': screen->saved = screen->cursor; break;
    case '8': screen->cursor = screen->saved; break;
    case 'D': line_feed(term, false); break;
    case 'E': screen->cursor.col = 0; line_feed(term, false); break;
    case 'H': term->tabs[screen->cursor.col] = true; break;
    case 'M': line_feed(term, true); break;
    case '=': term->modes |= APPLICATION_KEYPAD; break;
    case '>': term->modes &= ~APPLICATION_KEYPAD; break;
    case 'c': reset(term); break;
    }
}

static bool feed_byte(Terminal *term, unsigned char c, Buffer *replies)
{
    if (term->parser == STRING || term->parser == STRING_ESC) {
        if ((term->parser == STRING_ESC && c == '\\') || (term->osc && c == '\a') ||
            c == 0x18 || c == 0x1a)
            term->parser = TEXT;
        else
            term->parser = c == 0x1b ? STRING_ESC : STRING;
        return true;
    }
    if (term->parser == TEXT && term->utf_left) {
        if ((c & 0xc0) == 0x80) {
            term->utf = (term->utf << 6) | (c & 63);
            if (--term->utf_left == 0) {
                uint32_t u = term->utf;
                bool valid = u >= term->utf_min && u <= 0x10ffff && !(u >= 0xd800 && u <= 0xdfff);
                printable(term, valid ? u : 0xfffd);
            }
            return true;
        }
        term->utf_left = 0;
        printable(term, 0xfffd);
    }
    if (c == 0x1b) {
        term->parser = ESC;
    } else if (c == 0x18 || c == 0x1a) {
        term->parser = TEXT;
    } else if (c < 0x20) {
        control(term, c);
    } else if (c == 0x7f) {
        return true;
    } else if (term->parser == CSI) {
        if (c >= 0x40 && c <= 0x7e) {
            term->parser = TEXT;
            if (!term->overflow)
                return csi(term, c, replies);
        } else if (term->sequence_len < sizeof term->sequence) {
            term->sequence[term->sequence_len++] = (char)c;
        } else {
            term->overflow = true;
        }
    } else if (term->parser == ESC) {
        escape(term, c);
    } else if (term->parser == DESIGNATE || term->parser == ESC_INTERMEDIATE) {
        if (term->parser == DESIGNATE)
            term->screen->cursor.graphics[term->designate] = c == '0';
        term->parser = TEXT;
    } else if (c < 0x80) {
        printable(term, c);
    } else if (c >= 0xc2 && c <= 0xf4) {
        if (c < 0xe0) {
            term->utf = c & 31;
            term->utf_min = 0x80;
            term->utf_left = 1;
        } else if (c < 0xf0) {
            term->utf = c & 15;
            term->utf_min = 0x800;
            term->utf_left = 2;
        } else {
            term->utf = c & 7;
            term->utf_min = 0x10000;
            term->utf_left = 3;
        }
    } else {
        printable(term, 0xfffd);
    }
    return true;
}

bool terminal_feed(Terminal *term, const unsigned char *data, size_t len, Buffer *replies)
{
    for (size_t i = 0; i < len; i++) {
        if (!feed_byte(term, data[i], replies))
            return false;
    }
    return true;
}

static bool same_style(Style a, Style b)
{
    return a.fg == b.fg && a.bg == b.bg && a.flags == b.flags;
}

static bool draw_color(Buffer *out, int color, int base)
{
    if (color < 0)
        return true;
    if (color < 8)
        return fmt(out, ";%d", base + color);
    if (color < 16)
        return fmt(out, ";%d", base + 60 + color - 8);
    if (color < 256)
        return fmt(out, ";%d;5;%d", base + 8, color);
    return fmt(out, ";%d;2;%d;%d;%d", base + 8,
               (color >> 16) & 255, (color >> 8) & 255, color & 255);
}

static bool draw_style(Buffer *out, Style style)
{
    static const char *const attrs[] = { ";1", ";2", ";3", ";4", ";5", ";7", ";8", ";9" };
    if (!str(out, "\033[0"))
        return false;
    for (size_t i = 0; i < sizeof attrs / sizeof *attrs; i++) {
        if ((style.flags & (1u << i)) && !str(out, attrs[i]))
            return false;
    }
    return draw_color(out, style.fg, 30) && draw_color(out, style.bg, 40) && str(out, "m");
}

static bool draw_modes(Terminal *term, Buffer *out, bool full)
{
    unsigned changed = term->modes ^ term->rendered_modes;
    for (size_t i = 0; i < sizeof private_modes / sizeof *private_modes; i++) {
        unsigned bit = 1u << i;
        if ((full || (changed & bit)) &&
            !fmt(out, "\033[?%d%c", private_modes[i], (term->modes & bit) ? 'h' : 'l'))
            return false;
    }
    if ((full || (changed & APPLICATION_KEYPAD)) &&
        !str(out, (term->modes & APPLICATION_KEYPAD) ? "\033=" : "\033>"))
        return false;
    term->rendered_modes = term->modes;
    return true;
}

bool terminal_render(Terminal *term, Buffer *out, bool full)
{
    if (!full && !term->changed)
        return true;
    if (!str(out, "\033[?25l\033[?7l\033[0m"))
        return false;
    if ((full || term->clear) && !str(out, "\033[2J"))
        return false;
    for (int row = 0; row < term->rows; row++) {
        if (!full && !term->clear && !term->dirty[row])
            continue;
        const Cell *cells = term->screen->cells[row];
        int end = term->cols;
        while (end && !cells[end - 1].text[0] && cells[end - 1].width >= 0 &&
               same_style(cells[end - 1].style, default_style))
            end--;
        if (!fmt(out, "\033[%d;1H", row + 1))
            return false;
        Style style = default_style;
        for (int col = 0; col < end; col++) {
            if (!same_style(style, cells[col].style) && !draw_style(out, cells[col].style))
                return false;
            style = cells[col].style;
            if (!write_cell(out, &cells[col]))
                return false;
        }
        if (!same_style(style, default_style) && !draw_style(out, default_style))
            return false;
        if (end < term->cols && !str(out, "\033[K"))
            return false;
    }
    const Cursor *cursor = &term->screen->cursor;
    if (!draw_modes(term, out, full) ||
        !fmt(out, "\033[?7h\033[%d;%dH\033[?25%c", cursor->row + 1, cursor->col + 1,
             term->visible ? 'h' : 'l'))
        return false;
    memset(term->dirty, 0, sizeof term->dirty);
    term->clear = term->changed = false;
    return true;
}

bool terminal_history(const Terminal *term, Buffer *out)
{
    for (unsigned i = 0; i < term->count; i++) {
        const Buffer *line = &term->history[(term->oldest + i) % HISTORY_LINES];
        if (!append(out, line->data, line->len) || !str(out, "\n"))
            return false;
    }
    return true;
}
