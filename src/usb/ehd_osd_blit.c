/* SPDX-License-Identifier: GPL-2.0-only
 * Blits a 720x576x32 ARGB raw frame to the ReelBox eHD OSD framebuffer
 * via aligned 32-bit BAR1 MMIO writes (hdshm_bar_write32).
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include "hdshm_fb.h"

int main(int argc, char **argv)
{
    FILE *in = stdin;
    if (argc > 1 && argv[1][0] && !(argv[1][0] == '-' && argv[1][1] == '\0')) {
        in = fopen(argv[1], "rb");
        if (!in)
            return 2;
    }

    unsigned char *buf = malloc(EHD_FB_BYTES);
    if (!buf) {
        if (in != stdin) fclose(in);
        return 3;
    }

    size_t got = 0;
    while (got < EHD_FB_BYTES) {
        size_t n = fread(buf + got, 1, EHD_FB_BYTES - got, in);
        if (n == 0)
            break;
        got += n;
    }
    if (in != stdin)
        fclose(in);
    if (got != EHD_FB_BYTES) {
        free(buf);
        return 4;
    }

    if (!hdshm_root_valid()) {
        free(buf);
        return 5;
    }
    if (hdshm_bar1_use_lock(1) != 0) {
        free(buf);
        return 6;
    }

    size_t map_len = 0;
    void *fb = hdshm_map_fb(&map_len);
    int rc = 0;
    if (!fb || map_len < EHD_FB_BYTES) {
        rc = 7;
    } else {
        hdshm_bar_write32(fb, buf, EHD_FB_BYTES);
        hdshm_unmap_fb(fb, map_len);
    }
    hdshm_bar1_use_lock(0);
    free(buf);
    return rc;
}
