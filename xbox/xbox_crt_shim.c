/*
 * xbox_crt_shim.c
 *
 * Team Resurgent's RXDK links an older libcmt that predates the UCRT stdio
 * model, but the modern v143 headers lower printf/fprintf/sprintf to
 * __stdio_common_v*printf and reference stderr via __acrt_iob_func. GNU
 * Lightning pulls those in (init_jit passes stderr; error paths use fprintf),
 * even though the JIT never prints on the success path.
 *
 * Provide minimal stubs so the link resolves. These can later be routed to
 * OutputDebugStringA if JIT diagnostics are ever wanted.
 */

#include <stdio.h>
#include <stdarg.h>
#include <ctype.h>
#include <stddef.h>

int __cdecl __stdio_common_vfprintf(unsigned __int64 options, FILE *stream,
                                    const char *format, _locale_t locale,
                                    va_list arglist)
{
    (void)options; (void)stream; (void)format; (void)locale; (void)arglist;
    return 0;
}

/* Minimal real vsnprintf: the RXDK CRT lacks the UCRT stdio that v143 headers
 * lower (s)printf/(v)snprintf onto. A no-op broke pcsx's path building
 * (psxMemReset's "%s/%s" BIOS path, LoadCdromFile exe names, logging). This
 * handles the specifiers pcsx actually uses: %d/%i %u %x/%X %p %c %s %%, with
 * '-'/'0' flags, numeric/`*` width, optional .precision, and l/ll/z length.
 * Not a conformant printf (no floats), but enough for the emulator's needs. */
struct sb { char *p; size_t cap; size_t n; };

static void sb_putc(struct sb *s, char c)
{
    if (s->n + 1 < s->cap) s->p[s->n] = c;
    s->n++;
}

static void sb_pad(struct sb *s, char c, int n)
{
    while (n-- > 0) sb_putc(s, c);
}

static int u_to_str(unsigned long long v, int base, int upper, char *tmp)
{
    const char *digs = upper ? "0123456789ABCDEF" : "0123456789abcdef";
    int i = 0;
    if (v == 0) tmp[i++] = '0';
    while (v) { tmp[i++] = digs[v % base]; v /= base; }
    return i; /* digits stored reversed in tmp */
}

int __cdecl __stdio_common_vsprintf(unsigned __int64 options, char *buffer,
                                    size_t count, const char *format,
                                    _locale_t locale, va_list arglist)
{
    struct sb s;
    const char *f = format;
    (void)options; (void)locale;

    s.p = buffer; s.cap = (buffer && count) ? count : 0; s.n = 0;

    for (; *f; f++) {
        int left = 0, zero = 0, width = 0, prec = -1, lng = 0;
        char tmp[32];
        if (*f != '%') { sb_putc(&s, *f); continue; }
        f++;
        for (;; f++) {                       /* flags */
            if (*f == '-') left = 1;
            else if (*f == '0') zero = 1;
            else break;
        }
        if (*f == '*') { width = va_arg(arglist, int); f++; }
        else while (*f >= '0' && *f <= '9') width = width * 10 + (*f++ - '0');
        if (*f == '.') {                     /* precision */
            f++; prec = 0;
            if (*f == '*') { prec = va_arg(arglist, int); f++; }
            else while (*f >= '0' && *f <= '9') prec = prec * 10 + (*f++ - '0');
        }
        while (*f == 'l' || *f == 'h' || *f == 'z') { if (*f == 'l') lng++; f++; }

        switch (*f) {
        case '%': sb_putc(&s, '%'); break;
        case 'c': sb_putc(&s, (char)va_arg(arglist, int)); break;
        case 's': {
            const char *str = va_arg(arglist, const char *);
            int len = 0;
            if (!str) str = "(null)";
            while (str[len] && (prec < 0 || len < prec)) len++;
            if (!left) sb_pad(&s, ' ', width - len);
            { int i; for (i = 0; i < len; i++) sb_putc(&s, str[i]); }
            if (left) sb_pad(&s, ' ', width - len);
            break;
        }
        case 'd': case 'i': {
            /* Xbox x86 is ILP32. Consuming a single l as ll also skips
             * the following argument, e.g. the timestamp after a file size. */
            long long v = lng >= 2 ? va_arg(arglist, long long)
                        : lng == 1 ? va_arg(arglist, long) : va_arg(arglist, int);
            int neg = v < 0;
            unsigned long long uv = neg ? 0ULL - (unsigned long long)v : (unsigned long long)v;
            int nd = u_to_str(uv, 10, 0, tmp);
            int total = nd + (neg ? 1 : 0);
            if (!left && !zero) sb_pad(&s, ' ', width - total);
            if (neg) sb_putc(&s, '-');
            if (!left && zero) sb_pad(&s, '0', width - total);
            while (nd) sb_putc(&s, tmp[--nd]);
            if (left) sb_pad(&s, ' ', width - total);
            break;
        }
        case 'u': case 'x': case 'X': case 'p': {
            int base = (*f == 'u') ? 10 : 16;
            int upper = (*f == 'X');
            unsigned long long uv = *f == 'p' ? (size_t)va_arg(arglist, void *)
                : lng >= 2 ? va_arg(arglist, unsigned long long)
                : lng == 1 ? va_arg(arglist, unsigned long) : va_arg(arglist, unsigned int);
            int nd = u_to_str(uv, base, upper, tmp);
            if (!left) sb_pad(&s, zero ? '0' : ' ', width - nd);
            while (nd) sb_putc(&s, tmp[--nd]);
            if (left) sb_pad(&s, ' ', width - nd);
            break;
        }
        default: sb_putc(&s, '%'); sb_putc(&s, *f); break;
        }
    }
    if (s.cap) s.p[s.n < s.cap ? s.n : s.cap - 1] = '\0';
    return (int)s.n;
}

static FILE g_iob_dummy[3];

FILE *__cdecl __acrt_iob_func(unsigned index)
{
    return &g_iob_dummy[index < 3 ? index : 0];
}

/* Lightrec's logger calls isatty() to decide on ANSI colour; the RXDK CRT
   lacks it. Report "not a terminal" so plain output is used. */
int __cdecl isatty(int fd)
{
    (void)fd;
    return 0;
}

/* UCRT scanf family lowering, absent in the RXDK CRT (misc.c uses sscanf to
 * parse SYSTEM.CNF's "BOOT = cdrom:\EXE" line). Minimal but real: literals,
 * whitespace runs, and %s/%d/%i/%u/%x/%c with optional field width. */
int __cdecl __stdio_common_vsscanf(unsigned __int64 options, const char *buffer,
                                   size_t count, const char *format,
                                   _locale_t locale, va_list arglist)
{
    const char *b = buffer;
    const char *f = format;
    int matched = 0;
    (void)options; (void)count; (void)locale;

    while (*f) {
        if (isspace((unsigned char)*f)) {            /* ws in fmt: skip ws in input */
            while (isspace((unsigned char)*b)) b++;
            f++;
            continue;
        }
        if (*f != '%') {                              /* literal must match */
            if (*b != *f) break;
            b++; f++;
            continue;
        }
        f++;                                          /* conversion spec */
        {
            int width = 0, have_width = 0;
            char conv;
            while (*f >= '0' && *f <= '9') { width = width * 10 + (*f - '0'); f++; have_width = 1; }
            conv = *f++;
            if (conv == 's') {
                char *out = va_arg(arglist, char *);
                int n = 0;
                while (isspace((unsigned char)*b)) b++;
                if (!*b) break;
                while (*b && !isspace((unsigned char)*b) && (!have_width || n < width))
                    out[n++] = *b++;
                out[n] = '\0';
                matched++;
            } else if (conv == 'c') {
                char *out = va_arg(arglist, char *);
                if (!*b) break;
                *out = *b++;
                matched++;
            } else if (conv == 'd' || conv == 'i' || conv == 'u') {
                int *out = va_arg(arglist, int *);
                int sign = 1, val = 0, got = 0;
                while (isspace((unsigned char)*b)) b++;
                if (*b == '-') { sign = -1; b++; } else if (*b == '+') b++;
                while (*b >= '0' && *b <= '9') { val = val * 10 + (*b - '0'); b++; got = 1; }
                if (!got) break;
                *out = val * sign;
                matched++;
            } else if (conv == 'x' || conv == 'X') {
                unsigned int *out = va_arg(arglist, unsigned int *);
                unsigned int val = 0; int got = 0;
                while (isspace((unsigned char)*b)) b++;
                if (b[0] == '0' && (b[1] == 'x' || b[1] == 'X')) b += 2;
                while (isxdigit((unsigned char)*b)) {
                    int ch = (unsigned char)*b;
                    int d = (ch <= '9') ? (ch - '0') : (tolower(ch) - 'a' + 10);
                    val = val * 16 + d; b++; got = 1;
                }
                if (!got) break;
                *out = val;
                matched++;
            } else if (conv == '%') {
                if (*b != '%') break;
                b++;
            } else {
                break;                                /* unsupported conversion */
            }
        }
    }
    return matched > 0 ? matched : -1;
}

/* sio.c's LoadMcd compiles in a stat() call (memcard file size check); the RXDK
 * CRT lacks _stat64i32. Memcards are never loaded at boot (Config.Mcd* empty ->
 * LoadMcd returns early), so this is link-only: report "no file". */
int __cdecl _stat64i32(const char *path, void *buf) { (void)path; (void)buf; return -1; }

/* POSIX strnicmp (RXDK provides _strnicmp; PCSX uses the unprefixed name). */
int __cdecl strnicmp(const char *a, const char *b, size_t n)
{
    for (; n; --n, ++a, ++b) {
        int ca = tolower((unsigned char)*a);
        int cb = tolower((unsigned char)*b);
        if (ca != cb) return ca - cb;
        if (!ca) break;
    }
    return 0;
}
