/*
 * HUM EDITOR - minimal terminal code editor
 *
 * Build:  gcc -O2 -Wall -o hum hum.c
 * Usage:  ./hum [file]
 *
 * Ctrl+S  save
 * Ctrl+Q  quit
 * Ctrl+A  select all (type / Backspace / Delete replaces it)
 * Ctrl+Left/Right  jump by word, Ctrl+Up/Down  jump 5 lines
 */

#define _DEFAULT_SOURCE
#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>

#define CTRL_KEY(k) ((k) & 0x1f)
#define TAB_STOP 4
#define TITLE "HUM EDITOR"
#define FAST_LINES 5

enum Key {
    BACKSPACE = 127,
    ARROW_LEFT = 1000,
    ARROW_RIGHT,
    ARROW_UP,
    ARROW_DOWN,
    DEL_KEY,
    HOME_KEY,
    END_KEY,
    PAGE_UP,
    PAGE_DOWN,
    CTRL_LEFT,
    CTRL_RIGHT,
    CTRL_UP,
    CTRL_DOWN
};

typedef struct {
    char *s;
    int len;
} Row;

typedef struct {
    char *b;
    int len;
} Buf;

static struct {
    int cx, cy;           /* cursor: byte index in row, row index */
    int rowoff, coloff;   /* scroll offsets (rows, display columns) */
    int rows, cols;       /* terminal size */
    int numrows;
    Row *row;
    char *filename;
    int dirty;
    int sel;              /* 1 = everything selected */
    char status[128];
    struct termios orig;
} E;

/* ---------- terminal ---------- */

static void out(const char *s, size_t n) {
    if (write(STDOUT_FILENO, s, n) < 0) { /* ignore */ }
}

static void disable_raw(void) {
    out("\x1b[?1049l\x1b[?25h", 14);
    tcsetattr(STDIN_FILENO, TCSAFLUSH, &E.orig);
}

static void die(const char *msg) {
    disable_raw();
    perror(msg);
    exit(1);
}

static void enable_raw(void) {
    if (tcgetattr(STDIN_FILENO, &E.orig) == -1) die("tcgetattr");
    atexit(disable_raw);

    struct termios raw = E.orig;
    raw.c_iflag &= ~(BRKINT | ICRNL | INPCK | ISTRIP | IXON); /* IXON: frees Ctrl+S / Ctrl+Q */
    raw.c_oflag &= ~(OPOST);
    raw.c_cflag |= (CS8);
    raw.c_lflag &= ~(ECHO | ICANON | IEXTEN | ISIG);
    raw.c_cc[VMIN] = 0;
    raw.c_cc[VTIME] = 1;
    if (tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw) == -1) die("tcsetattr");

    out("\x1b[?1049h", 8); /* alternate screen */
}

static void update_size(void) {
    struct winsize ws;
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == -1 || ws.ws_col == 0) {
        E.rows = 24;
        E.cols = 80;
    } else {
        E.rows = ws.ws_row;
        E.cols = ws.ws_col;
    }
}

static int read_key(void) {
    int n;
    char c;
    while ((n = read(STDIN_FILENO, &c, 1)) != 1) {
        if (n == -1 && errno != EAGAIN && errno != EINTR) die("read");
    }

    if (c != '\x1b') return (unsigned char)c;

    char seq[3];
    if (read(STDIN_FILENO, &seq[0], 1) != 1) return '\x1b';
    if (read(STDIN_FILENO, &seq[1], 1) != 1) return '\x1b';

    if (seq[0] == '[') {
        if (seq[1] >= '0' && seq[1] <= '9') {
            if (read(STDIN_FILENO, &seq[2], 1) != 1) return '\x1b';
            if (seq[2] == '~') {
                switch (seq[1]) {
                    case '1': case '7': return HOME_KEY;
                    case '3': return DEL_KEY;
                    case '4': case '8': return END_KEY;
                    case '5': return PAGE_UP;
                    case '6': return PAGE_DOWN;
                }
            } else if (seq[2] == ';') {
                /* xterm style: ESC [ 1 ; <mod> <A-D>, mod 5 = Ctrl */
                char mod, fin;
                if (read(STDIN_FILENO, &mod, 1) != 1) return '\x1b';
                if (read(STDIN_FILENO, &fin, 1) != 1) return '\x1b';
                int ctrl = (mod == '5');
                switch (fin) {
                    case 'A': return ctrl ? CTRL_UP : ARROW_UP;
                    case 'B': return ctrl ? CTRL_DOWN : ARROW_DOWN;
                    case 'C': return ctrl ? CTRL_RIGHT : ARROW_RIGHT;
                    case 'D': return ctrl ? CTRL_LEFT : ARROW_LEFT;
                }
            } else if (seq[1] == '5') {
                /* rxvt style: ESC [ 5 <A-D> */
                switch (seq[2]) {
                    case 'A': return CTRL_UP;
                    case 'B': return CTRL_DOWN;
                    case 'C': return CTRL_RIGHT;
                    case 'D': return CTRL_LEFT;
                }
            }
        } else {
            switch (seq[1]) {
                case 'A': return ARROW_UP;
                case 'B': return ARROW_DOWN;
                case 'C': return ARROW_RIGHT;
                case 'D': return ARROW_LEFT;
                case 'H': return HOME_KEY;
                case 'F': return END_KEY;
            }
        }
    } else if (seq[0] == 'O') {
        switch (seq[1]) {
            case 'H': return HOME_KEY;
            case 'F': return END_KEY;
        }
    }
    return '\x1b';
}

/* ---------- text buffer ---------- */

static int is_cont(unsigned char c) { return (c & 0xC0) == 0x80; }

static void row_insert(int at, const char *s, int len) {
    if (at < 0 || at > E.numrows) return;
    E.row = realloc(E.row, sizeof(Row) * (E.numrows + 1));
    if (!E.row) die("realloc");
    memmove(&E.row[at + 1], &E.row[at], sizeof(Row) * (E.numrows - at));
    E.row[at].s = malloc(len + 1);
    if (!E.row[at].s) die("malloc");
    memcpy(E.row[at].s, s, len);
    E.row[at].s[len] = '\0';
    E.row[at].len = len;
    E.numrows++;
}

static void row_free_at(int at) {
    free(E.row[at].s);
    memmove(&E.row[at], &E.row[at + 1], sizeof(Row) * (E.numrows - at - 1));
    E.numrows--;
}

static void insert_bytes(const char *p, int n) {
    Row *r = &E.row[E.cy];
    r->s = realloc(r->s, r->len + n + 1);
    if (!r->s) die("realloc");
    memmove(&r->s[E.cx + n], &r->s[E.cx], r->len - E.cx + 1);
    memcpy(&r->s[E.cx], p, n);
    r->len += n;
    E.cx += n;
    E.dirty = 1;
}

static void insert_char(int c) {
    char ch = (char)c;
    insert_bytes(&ch, 1);
}

static void insert_tab(void) {
    insert_bytes("    ", TAB_STOP);
}

static void insert_newline(void) {
    Row *r = &E.row[E.cy];
    if (E.cx == 0) {
        row_insert(E.cy, "", 0);
    } else {
        row_insert(E.cy + 1, &r->s[E.cx], r->len - E.cx);
        r = &E.row[E.cy];
        r->len = E.cx;
        r->s[r->len] = '\0';
    }
    E.cy++;
    E.cx = 0;
    E.dirty = 1;
}

static void delete_back(void) {
    if (E.cx == 0 && E.cy == 0) return;
    Row *r = &E.row[E.cy];
    if (E.cx > 0) {
        int start = E.cx;
        do { start--; } while (start > 0 && is_cont((unsigned char)r->s[start]));
        memmove(&r->s[start], &r->s[E.cx], r->len - E.cx + 1);
        r->len -= E.cx - start;
        E.cx = start;
    } else {
        Row *prev = &E.row[E.cy - 1];
        int plen = prev->len;
        prev->s = realloc(prev->s, plen + r->len + 1);
        if (!prev->s) die("realloc");
        memcpy(&prev->s[plen], r->s, r->len + 1);
        prev->len = plen + r->len;
        row_free_at(E.cy);
        E.cy--;
        E.cx = plen;
    }
    E.dirty = 1;
}

/* ---------- cursor ---------- */

static void snap_cx(void) {
    Row *r = &E.row[E.cy];
    if (E.cx > r->len) E.cx = r->len;
    while (E.cx > 0 && E.cx < r->len && is_cont((unsigned char)r->s[E.cx])) E.cx--;
}

static void move_cursor(int key) {
    Row *r = &E.row[E.cy];
    switch (key) {
        case ARROW_LEFT:
            if (E.cx > 0) {
                do { E.cx--; } while (E.cx > 0 && is_cont((unsigned char)r->s[E.cx]));
            } else if (E.cy > 0) {
                E.cy--;
                E.cx = E.row[E.cy].len;
            }
            break;
        case ARROW_RIGHT:
            if (E.cx < r->len) {
                do { E.cx++; } while (E.cx < r->len && is_cont((unsigned char)r->s[E.cx]));
            } else if (E.cy < E.numrows - 1) {
                E.cy++;
                E.cx = 0;
            }
            break;
        case ARROW_UP:
            if (E.cy > 0) E.cy--;
            snap_cx();
            break;
        case ARROW_DOWN:
            if (E.cy < E.numrows - 1) E.cy++;
            snap_cx();
            break;
    }
}

static int is_word(Row *r, int i) {
    unsigned char c = (unsigned char)r->s[i];
    return isalnum(c) || c == '_' || c >= 128;
}

static void word_left(void) {
    if (E.cx == 0) {
        if (E.cy > 0) {
            E.cy--;
            E.cx = E.row[E.cy].len;
        }
        return;
    }
    Row *r = &E.row[E.cy];
    while (E.cx > 0 && !is_word(r, E.cx - 1)) E.cx--;
    while (E.cx > 0 && is_word(r, E.cx - 1)) E.cx--;
}

static void word_right(void) {
    Row *r = &E.row[E.cy];
    if (E.cx >= r->len) {
        if (E.cy < E.numrows - 1) {
            E.cy++;
            E.cx = 0;
        }
        return;
    }
    while (E.cx < r->len && is_word(r, E.cx)) E.cx++;
    while (E.cx < r->len && !is_word(r, E.cx)) E.cx++;
}

static void clear_all(void) {
    for (int i = 0; i < E.numrows; i++) free(E.row[i].s);
    free(E.row);
    E.row = NULL;
    E.numrows = 0;
    row_insert(0, "", 0);
    E.cx = E.cy = 0;
    E.rowoff = E.coloff = 0;
    E.sel = 0;
    E.dirty = 1;
}

/* display column of byte index cx in row r (handles tabs and UTF-8) */
static int row_rx(Row *r, int cx) {
    int col = 0;
    for (int i = 0; i < cx && i < r->len;) {
        if (r->s[i] == '\t') {
            col += TAB_STOP - (col % TAB_STOP);
            i++;
        } else {
            i++;
            while (i < r->len && is_cont((unsigned char)r->s[i])) i++;
            col++;
        }
    }
    return col;
}

/* ---------- file ---------- */

static void open_file(const char *name) {
    free(E.filename);
    E.filename = strdup(name);

    FILE *f = fopen(name, "r");
    if (!f) {
        if (errno != ENOENT) die("fopen");
    } else {
        char *line = NULL;
        size_t cap = 0;
        ssize_t n;
        while ((n = getline(&line, &cap, f)) != -1) {
            while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r')) n--;
            row_insert(E.numrows, line, (int)n);
        }
        free(line);
        fclose(f);
    }
    if (E.numrows == 0) row_insert(0, "", 0);
    E.dirty = 0;
}

static void save_file(void) {
    FILE *f = fopen(E.filename, "w");
    if (!f) {
        snprintf(E.status, sizeof E.status, "Cannot save: %s", strerror(errno));
        return;
    }
    size_t total = 0;
    for (int i = 0; i < E.numrows; i++) {
        fwrite(E.row[i].s, 1, E.row[i].len, f);
        fputc('\n', f);
        total += E.row[i].len + 1;
    }
    if (fclose(f) != 0) {
        snprintf(E.status, sizeof E.status, "Cannot save: %s", strerror(errno));
        return;
    }
    E.dirty = 0;
    snprintf(E.status, sizeof E.status, "Saved (%zu bytes)", total);
}

/* ---------- drawing ---------- */

static void buf_add(Buf *b, const char *s, int len) {
    char *n = realloc(b->b, b->len + len);
    if (!n) die("realloc");
    memcpy(&n[b->len], s, len);
    b->b = n;
    b->len += len;
}

static void draw_row(Buf *b, Row *r) {
    int col = 0;
    for (int i = 0; i < r->len;) {
        unsigned char c = (unsigned char)r->s[i];
        if (c == '\t') {
            int n = TAB_STOP - (col % TAB_STOP);
            for (int k = 0; k < n; k++, col++)
                if (col >= E.coloff && col < E.coloff + E.cols) buf_add(b, " ", 1);
            i++;
        } else {
            int n = 1;
            while (i + n < r->len && is_cont((unsigned char)r->s[i + n])) n++;
            if (col >= E.coloff && col < E.coloff + E.cols) {
                if (c < 32) buf_add(b, "?", 1);
                else buf_add(b, &r->s[i], n);
            }
            col++;
            i += n;
        }
    }
}

static void refresh(void) {
    update_size();
    int text_rows = E.rows - 2;
    if (text_rows < 1) text_rows = 1;

    int rx = row_rx(&E.row[E.cy], E.cx);
    if (E.cy < E.rowoff) E.rowoff = E.cy;
    if (E.cy >= E.rowoff + text_rows) E.rowoff = E.cy - text_rows + 1;
    if (rx < E.coloff) E.coloff = rx;
    if (rx >= E.coloff + E.cols) E.coloff = rx - E.cols + 1;

    Buf b = {NULL, 0};
    buf_add(&b, "\x1b[?25l\x1b[H", 9);

    /* header: HUM EDITOR */
    buf_add(&b, "\x1b[7m", 4);
    int tl = (int)strlen(TITLE);
    int pad = (E.cols - tl) / 2;
    if (pad < 0) pad = 0;
    for (int i = 0; i < pad; i++) buf_add(&b, " ", 1);
    buf_add(&b, TITLE, tl);
    for (int i = pad + tl; i < E.cols; i++) buf_add(&b, " ", 1);
    buf_add(&b, "\x1b[m\r\n", 5);

    /* text */
    for (int y = 0; y < text_rows; y++) {
        int fr = y + E.rowoff;
        if (fr < E.numrows) {
            if (E.sel) buf_add(&b, "\x1b[7m", 4);
            draw_row(&b, &E.row[fr]);
            if (E.sel && E.row[fr].len == 0) buf_add(&b, " ", 1);
            if (E.sel) buf_add(&b, "\x1b[m", 3);
        }
        buf_add(&b, "\x1b[K\r\n", 5);
    }

    /* footer: file name + status */
    char foot[512];
    int fl = snprintf(foot, sizeof foot, " %s%s  %s",
                      E.filename, E.dirty ? " [+]" : "", E.status);
    if (fl > E.cols) fl = E.cols;
    buf_add(&b, "\x1b[2m", 4);
    buf_add(&b, foot, fl);
    buf_add(&b, "\x1b[m\x1b[K", 6);

    char pos[32];
    int pl = snprintf(pos, sizeof pos, "\x1b[%d;%dH", E.cy - E.rowoff + 2, rx - E.coloff + 1);
    buf_add(&b, pos, pl);
    buf_add(&b, "\x1b[?25h", 6);

    out(b.b, b.len);
    free(b.b);
}

/* ---------- input ---------- */

static void process_key(void) {
    int c = read_key();
    E.status[0] = '\0';

    /* with everything selected, typing / deleting replaces the selection;
       any movement key just cancels it */
    if (E.sel) {
        switch (c) {
            case CTRL_KEY('q'):
            case CTRL_KEY('s'):
            case CTRL_KEY('a'):
                break;
            case BACKSPACE:
            case CTRL_KEY('h'):
            case DEL_KEY:
                clear_all();
                return;
            case '\r':
            case '\t':
                clear_all();
                break;
            default:
                if (c >= 32 && c != 127 && c < 256) clear_all();
                else E.sel = 0;
                break;
        }
    }

    switch (c) {
        case CTRL_KEY('q'):
            exit(0);
        case CTRL_KEY('s'):
            save_file();
            break;
        case CTRL_KEY('a'):
            E.sel = 1;
            snprintf(E.status, sizeof E.status, "All selected");
            break;
        case '\x1b':
            break;
        case '\r':
            insert_newline();
            break;
        case BACKSPACE:
        case CTRL_KEY('h'):
            delete_back();
            break;
        case DEL_KEY:
            if (E.cx < E.row[E.cy].len || E.cy < E.numrows - 1) {
                move_cursor(ARROW_RIGHT);
                delete_back();
            }
            break;
        case '\t':
            insert_tab();
            break;
        case HOME_KEY:
            E.cx = 0;
            break;
        case END_KEY:
            E.cx = E.row[E.cy].len;
            break;
        case PAGE_UP:
        case PAGE_DOWN: {
            int n = E.rows - 2;
            if (n < 1) n = 1;
            while (n--) move_cursor(c == PAGE_UP ? ARROW_UP : ARROW_DOWN);
            break;
        }
        case ARROW_LEFT:
        case ARROW_RIGHT:
        case ARROW_UP:
        case ARROW_DOWN:
            move_cursor(c);
            break;
        case CTRL_LEFT:
            word_left();
            break;
        case CTRL_RIGHT:
            word_right();
            break;
        case CTRL_UP:
            for (int n = 0; n < FAST_LINES; n++) move_cursor(ARROW_UP);
            break;
        case CTRL_DOWN:
            for (int n = 0; n < FAST_LINES; n++) move_cursor(ARROW_DOWN);
            break;
        default:
            if (c >= 32 && c != 127 && c < 256) insert_char(c);
            break;
    }
}

int main(int argc, char **argv) {
    enable_raw();
    update_size();
    open_file(argc >= 2 ? argv[1] : "untitled.txt");

    for (;;) {
        refresh();
        process_key();
    }
    return 0;
}
