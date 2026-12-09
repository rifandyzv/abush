#ifndef ABUSH_TERMINAL_H
#define ABUSH_TERMINAL_H

#include <stdbool.h>
#include <stddef.h>

enum { MAX_ROWS = 150, MAX_COLS = 320, HISTORY_LINES = 1000, BUFFER_LIMIT = 8 * 1024 * 1024 };

typedef struct {
    char *data;
    size_t len, cap;
} Buffer;

typedef struct Terminal Terminal;

bool append(Buffer *buffer, const void *data, size_t len);
Terminal *terminal_new(unsigned rows, unsigned cols);
void terminal_free(Terminal *term);
void terminal_resize(Terminal *term, unsigned rows, unsigned cols);
bool terminal_feed(Terminal *term, const unsigned char *data, size_t len, Buffer *replies);
bool terminal_render(Terminal *term, Buffer *out, bool full);
bool terminal_history(const Terminal *term, Buffer *out);

#endif
