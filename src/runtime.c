// runtime.c — linked into every program PY-AOT compiles
#define _POSIX_C_SOURCE 200809L

#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/types.h>
#include <time.h>

int pyaot_main(void);

void rt_fatal(const char *message, int64_t line) {
    fflush(stdout);
    if (line > 0) fprintf(stderr, "pyaot: run-time error at line %lld\n", (long long)line);
    fprintf(stderr, "%s\n", message);
    exit(1);
}

static void append_repr(char *out, size_t cap, const char *s) {
    size_t n = strlen(out);
    const char quote = (strchr(s, '\'') && !strchr(s, '"')) ? '"' : '\'';
#define PUTC(c) do { if (n + 1 < cap) { out[n++] = (c); out[n] = '\0'; } } while (0)
    PUTC(quote);
    for (const unsigned char *p = (const unsigned char *)s; *p; ++p) {
        char esc[8];
        const char *e = NULL;
        if (*p == '\\') e = "\\\\";
        else if (*p == (unsigned char)quote) { esc[0] = '\\'; esc[1] = (char)quote; esc[2] = 0; e = esc; }
        else if (*p == '\n') e = "\\n";
        else if (*p == '\t') e = "\\t";
        else if (*p == '\r') e = "\\r";
        else if (*p < 0x20 || *p == 0x7f) { snprintf(esc, sizeof esc, "\\x%02x", *p); e = esc; }
        if (e) { for (; *e; ++e) PUTC(*e); }
        else PUTC((char)*p);
    }
    PUTC(quote);
#undef PUTC
}

static void value_error(const char *what, const char *s, int64_t line) {
    char msg[512];
    snprintf(msg, sizeof msg, "ValueError: %s", what);
    append_repr(msg, sizeof msg, s);
    rt_fatal(msg, line);
}

const char *rt_input(const char *prompt, int64_t line) {
    if (prompt) fputs(prompt, stdout);
    fflush(stdout);
    char *buf = NULL;
    size_t cap = 0;
    ssize_t len = getline(&buf, &cap, stdin);
    if (len < 0) rt_fatal("EOFError: EOF when reading a line", line);
    if (len > 0 && buf[len - 1] == '\n') buf[--len] = '\0';
    if (len > 0 && buf[len - 1] == '\r') buf[--len] = '\0';
    return buf;  /* lives until the program exits */
}

static const char *copy_digits(const char *p, char **out) {
    if (!isdigit((unsigned char)*p)) return NULL;
    for (;;) {
        *(*out)++ = *p++;
        if (*p == '_' && isdigit((unsigned char)p[1])) ++p;
        else if (!isdigit((unsigned char)*p)) return p;
    }
}

static char *strip_copy(const char *s) {
    while (isspace((unsigned char)*s)) ++s;
    size_t n = strlen(s);
    while (n > 0 && isspace((unsigned char)s[n - 1])) --n;
    char *t = malloc(n + 1);
    if (!t) rt_fatal("MemoryError", 0);
    memcpy(t, s, n);
    t[n] = '\0';
    return t;
}

int64_t rt_str_to_int(const char *s, int64_t line) {
    char *t = strip_copy(s);
    char *clean = malloc(strlen(t) + 2), *out = clean;
    if (!clean) rt_fatal("MemoryError", line);
    const char *p = t;
    if (*p == '+' || *p == '-') *out++ = *p++;
    p = copy_digits(p, &out);
    *out = '\0';
    if (!p || *p != '\0') value_error("invalid literal for int() with base 10: ", s, line);
    errno = 0;
    long long v = strtoll(clean, NULL, 10);
    if (errno == ERANGE) rt_fatal("OverflowError: int() result does not fit in 64 bits", line);
    free(t);
    free(clean);
    return v;
}

double rt_str_to_float(const char *s, int64_t line) {
    char *t = strip_copy(s);
    char *clean = malloc(strlen(t) + 2), *out = clean;
    if (!clean) rt_fatal("MemoryError", line);
    const char *p = t;
    if (*p == '+' || *p == '-') *out++ = *p++;
    if (!strcasecmp(p, "inf") || !strcasecmp(p, "infinity") || !strcasecmp(p, "nan")) {
        strcpy(out, p);
    } else {
        int digits = 0;
        const char *q = copy_digits(p, &out);
        if (q) { p = q; digits = 1; }
        if (*p == '.') {
            *out++ = *p++;
            q = copy_digits(p, &out);
            if (q) { p = q; digits = 1; }
        }
        if (digits && (*p == 'e' || *p == 'E')) {
            *out++ = *p++;
            if (*p == '+' || *p == '-') *out++ = *p++;
            p = copy_digits(p, &out);
        }
        *out = '\0';
        if (!digits || !p || *p != '\0') value_error("could not convert string to float: ", s, line);
    }
    double v = strtod(clean, NULL);  /* overflow gives inf, as in Python */
    free(t);
    free(clean);
    return v;
}

int64_t rt_float_to_int(double x, int64_t line) {
    if (isnan(x)) rt_fatal("ValueError: cannot convert float NaN to integer", line);
    if (isinf(x)) rt_fatal("OverflowError: cannot convert float infinity to integer", line);
    double t = trunc(x);
    if (t < -9223372036854775808.0 || t >= 9223372036854775808.0)
        rt_fatal("OverflowError: int() result does not fit in 64 bits", line);
    return (int64_t)t;
}

void rt_print_int(int64_t v) { printf("%lld", (long long)v); }
void rt_print_bool(int32_t v) { fputs(v ? "True" : "False", stdout); }
void rt_print_str(const char *s) { fputs(s, stdout); }
void rt_print_space(void) { putchar(' '); }
void rt_print_newline(void) { putchar('\n'); }

/* Does digits * 10^scale read back as exactly x? */
static int round_trips(uint64_t digits, int scale, double x) {
    char text[48];
    snprintf(text, sizeof text, "%llue%d", (unsigned long long)digits, scale);
    return strtod(text, NULL) == x;
}

static void shortest_digits(double x, uint64_t *digits_out, int *scale_out) {
    for (int p = 1; p <= 17; ++p) {
        char sci[64];
        snprintf(sci, sizeof sci, "%.*e", p - 1, x);
        uint64_t k = 0;
        const char *s = sci;
        for (; *s && *s != 'e'; ++s)
            if (*s >= '0' && *s <= '9') k = k * 10 + (uint64_t)(*s - '0');
        const int scale = atoi(s + 1) - (p - 1);
        const uint64_t candidates[3] = {k, k - 1, k + 1};
        for (int c = 0; c < 3; ++c) {
            if (candidates[c] == 0) continue;
            if (round_trips(candidates[c], scale, x)) {
                *digits_out = candidates[c];
                *scale_out = scale;
                return;
            }
        }
    }
    *digits_out = 0;  /* unreachable: 17 digits always read back */
    *scale_out = 0;
}


static void format_float(double x, char *out, size_t cap) {
    if (isnan(x)) { snprintf(out, cap, "nan"); return; }
    if (isinf(x)) { snprintf(out, cap, x > 0 ? "inf" : "-inf"); return; }
    if (x == 0.0) { snprintf(out, cap, signbit(x) ? "-0.0" : "0.0"); return; }

    uint64_t k;
    int scale;
    shortest_digits(fabs(x), &k, &scale);
    char digits[32];
    int nd = snprintf(digits, sizeof digits, "%llu", (unsigned long long)k);
    while (nd > 1 && digits[nd - 1] == '0') { digits[--nd] = '\0'; ++scale; }

    const int decpt = nd + scale;
    char *o = out;
    char *end = out + cap - 1;
#define PUT(ch) do { if (o < end) *o++ = (ch); } while (0)
    if (x < 0) PUT('-');
    if (decpt <= -4 || decpt > 16) {
        const int exp10 = decpt - 1;
        PUT(digits[0]);
        if (nd > 1) { PUT('.'); for (int i = 1; i < nd; ++i) PUT(digits[i]); }
        char tail[16];
        snprintf(tail, sizeof tail, "e%c%02d", exp10 < 0 ? '-' : '+', exp10 < 0 ? -exp10 : exp10);
        for (const char *t = tail; *t; ++t) PUT(*t);
    } else if (decpt <= 0) {
        PUT('0'); PUT('.');
        for (int i = 0; i < -decpt; ++i) PUT('0');
        for (int i = 0; i < nd; ++i) PUT(digits[i]);
    } else if (decpt >= nd) {
        for (int i = 0; i < nd; ++i) PUT(digits[i]);
        for (int i = nd; i < decpt; ++i) PUT('0');
        PUT('.'); PUT('0');
    } else {
        for (int i = 0; i < decpt; ++i) PUT(digits[i]);
        PUT('.');
        for (int i = decpt; i < nd; ++i) PUT(digits[i]);
    }
#undef PUT
    *o = '\0';
}

void rt_print_float(double v) {
    char buf[64];
    format_float(v, buf, sizeof buf);
    fputs(buf, stdout);
}

static double monotonic_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1e3 + (double)ts.tv_nsec / 1e6;
}

int main(void) {
    const char *report = getenv("PYAOT_REPORT_TIME");
    const int report_time = report && report[0] && strcmp(report, "0") != 0;

    const double start = monotonic_ms();
    const int rc = pyaot_main();
    const double elapsed = monotonic_ms() - start;

    fflush(stdout);
    if (report_time) fprintf(stderr, "[pyaot] pyaot_main returned %d in %.6f ms\n", rc, elapsed);
    return rc;
}
