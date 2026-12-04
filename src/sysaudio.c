/* Device name matching shared by the system audio backends. */
#include "sysaudio.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>

static char g_err[200];

const char *sa_last_error(void) { return g_err[0] ? g_err : NULL; }

void sa_set_error(const char *fmt, ...)
{
    va_list ap;
    if (!fmt) {
        g_err[0] = 0;
        return;
    }
    va_start(ap, fmt);
    vsnprintf(g_err, sizeof(g_err), fmt, ap);
    va_end(ap);
}

static int contains_nocase(const char *hay, const char *needle)
{
    if (!hay || !needle || !*needle)
        return 0;
    for (; *hay; hay++) {
        const char *h = hay, *n = needle;
        while (*h && *n) {
            char a = *h, b = *n;
            if (a >= 'a' && a <= 'z') a = (char)(a - 'a' + 'A');
            if (b >= 'a' && b <= 'z') b = (char)(b - 'a' + 'A');
            if (a != b)
                break;
            h++, n++;
        }
        if (!*n)
            return 1;
    }
    return 0;
}

static volatile int g_line_in;

void sa_set_line_in(int on) { __atomic_store_n(&g_line_in, on ? 1 : 0, __ATOMIC_RELAXED); }
int sa_line_in(void) { return __atomic_load_n(&g_line_in, __ATOMIC_RELAXED); }

int sa_box_name(const char *name)
{
    return contains_nocase(name, "DAZZLE") || contains_nocase(name, "ROXIO");
}

int sa_line_name_matches(const char *name)
{
    if (contains_nocase(name, "DAZZLE") || contains_nocase(name, "ROXIO"))
        return 0;
    return contains_nocase(name, "LINE");
}

int sa_name_matches(const char *name, const char *product)
{
    const char *env = getenv("DVC100_AUDIO_DEVICE");
    if (env && *env)
        return contains_nocase(name, env);
    return contains_nocase(name, product) || contains_nocase(name, "DAZZLE") ||
           contains_nocase(name, "ROXIO");
}
