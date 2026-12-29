#include "../src/fieldhold.h"
#include <assert.h>
#include <stdio.h>

int main(void)
{
    enum { W = 4, H = 4 };
    uint8_t f[W * H * 2], want[W * H * 2];
    int i;
    for (i = 0; i < W * H * 2; i++)
        f[i] = (uint8_t)i;
    field_hold_422(f, W, H);
    /* Y: each even line is now the odd line below it */
    for (i = 0; i < W * H; i++)
        want[i] = (uint8_t)(i / W % 2 ? i : i + W);
    /* U and V, half as wide */
    for (i = W * H; i < W * H * 2; i++)
        want[i] = (uint8_t)((i - W * H) / (W / 2) % 2 ? i : i + W / 2);
    assert(!memcmp(f, want, sizeof(f)));
    puts("fieldhold: ok");
    return 0;
}
