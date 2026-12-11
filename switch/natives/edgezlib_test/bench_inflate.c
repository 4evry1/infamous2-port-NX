/* bench_inflate.c -- how fast is the decode itself (host, x86-64): zlib 1.3.1 raw inflate (what the native uses) against libdeflate (not used:
 * it is faster, its accept / reject sets for broken streams are not zlib's, and the lifted code is zlib 1.2.3's), on the game's real PSARC
 * blocks. Reads the blocks in place. Informational: the ceiling a different decoder could add.
 *   bench_inflate <blocks.tsv> <count> */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <time.h>
#include <unistd.h>
#include <fcntl.h>
#include <zlib.h>

struct libdeflate_decompressor;
extern struct libdeflate_decompressor* libdeflate_alloc_decompressor(void);
extern int libdeflate_deflate_decompress(struct libdeflate_decompressor*, const void*, size_t, void*, size_t, size_t*);

static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec * 1e-9; }

int main(int argc, char** argv)
{
    FILE* f = fopen(argv[1], "r"); if (!f) return 2;
    const int want = atoi(argv[2]);
    static char path[1100]; long off; unsigned cs, us, ei;
    static uint8_t* blocks[8192]; static unsigned bcs[8192], bus[8192]; int n = 0;
    char line[1200]; srand(5); long seen = 0;
    while (fgets(line, sizeof line, f) && n < want) {
        if (sscanf(line, "%1099[^\t]\t%ld\t%u\t%u\t%u", path, &off, &cs, &us, &ei) != 5) continue;
        if (rand() % 8) { seen++; continue; }
        int fd = open(path, O_RDONLY); if (fd < 0) continue;
        uint8_t* b = (uint8_t*)malloc(cs);
        if (pread(fd, b, cs, off) != (ssize_t)cs) { close(fd); free(b); continue; }
        close(fd);
        blocks[n] = b; bcs[n] = cs; bus[n] = us; n++;
    }
    uint8_t* out = (uint8_t*)malloc(1 << 17);
    z_stream z; memset(&z, 0, sizeof z); inflateInit2(&z, -15);
    double best_z = 1e9, best_d = 1e9; size_t total_out = 0, total_in = 0;
    struct libdeflate_decompressor* d = libdeflate_alloc_decompressor();
    for (int rep = 0; rep < 5; rep++) {
        double t0 = now(); total_out = total_in = 0;
        for (int i = 0; i < n; i++) {
            inflateReset(&z); z.next_in = blocks[i] + 2; z.avail_in = bcs[i] - 2; z.next_out = out; z.avail_out = bus[i];
            if (inflate(&z, Z_FINISH) != Z_STREAM_END) { fprintf(stderr, "block %d failed\n", i); return 1; }
            total_out += bus[i]; total_in += bcs[i];
        }
        double t = now() - t0; if (t < best_z) best_z = t;
        t0 = now();
        for (int i = 0; i < n; i++) {
            size_t act = 0;
            if (libdeflate_deflate_decompress(d, blocks[i] + 2, bcs[i] - 2, out, bus[i], &act)) { fprintf(stderr, "libdeflate block %d failed\n", i); return 1; }
        }
        t = now() - t0; if (t < best_d) best_d = t;
    }
    printf("%d real blocks, %.1f MB compressed -> %.1f MB\n", n, total_in / 1e6, total_out / 1e6);
    printf("  zlib 1.3.1 inflate (raw, Z_FINISH, stream reused): %.2f ms total, %.1f us/block, %.0f MB/s output\n", best_z * 1e3, best_z * 1e6 / n, total_out / best_z / 1e6);
    printf("  libdeflate (ceiling, not used)                    : %.2f ms total, %.1f us/block, %.0f MB/s output  (%.2fx zlib)\n", best_d * 1e3, best_d * 1e6 / n, total_out / best_d / 1e6, best_z / best_d);
    return 0;
}
