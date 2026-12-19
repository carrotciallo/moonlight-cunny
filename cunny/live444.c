// Streaming version of split444.py. Stack the two tracks vertically in
// planar 4:2:0 so each pair has one timestamp at the FFmpeg boundary.
#define _POSIX_C_SOURCE 200809L
#include <fcntl.h>
#include <sys/file.h>
#include <time.h>
#include <unistd.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int dimension(const char *arg) {
    char *end;
    long value = strtol(arg, &end, 10);
    if (*end || value < 2 || value > 8192 || value % 2) {
        fprintf(stderr, "Expected even dimensions in [2,8192]\n");
        exit(2);
    }
    return (int)value;
}

int main(int argc, char **argv) {
    if (argc != 4 || (strcmp(argv[1], "pack") && strcmp(argv[1], "unpack"))) {
        fprintf(stderr, "Usage: live444 pack|unpack WIDTH HEIGHT\n");
        return 2;
    }
    const int pack = !strcmp(argv[1], "pack");
    const int w = dimension(argv[2]), h = dimension(argv[3]);
    const size_t n = (size_t)w * h, bytes = 3 * n * sizeof(uint16_t);
    uint16_t *input = malloc(bytes), *output = malloc(bytes);
    if (!input || !output) return 1;
    uint16_t *full = pack ? input : output, *stack = pack ? output : input;
    // The launcher creates a private file. Plain pipe mode remains usable
    // for offline validation and hosts without a Moonlight renderer.
    const char *path = pack ? NULL : getenv("MOONLIGHT_LIVE444_FILE");
    int fd = -1;
    if (path && *path) {
        fd = open(path, O_WRONLY | O_NOFOLLOW);
        if (fd < 0) {
            perror("Live444: open");
            return 1;
        }
    }
    unsigned frames = 0;
    uint64_t first_ms = 0;
    int result = 0;
    for (;;) {
        size_t got = fread(input, 1, bytes, stdin);
        if (!got && feof(stdin)) break;
        if (got != bytes) {
            fprintf(stderr, "Incomplete raw frame: %zu/%zu bytes\n", got, bytes);
            result = 1;
            break;
        }
        memcpy(output, input, n * sizeof(uint16_t));
        for (int p = 0; p < 2; p++) {
            uint16_t *plane = full + (1+p)*n;
            uint16_t *left = stack + 2*n + p*n/2, *right = left + n/4;
            uint16_t *bottom = stack + n + p*n/2;
            for (int row = 0; row < h/2; row++) {
                uint16_t *top = plane + 2*row*w;
                if (pack) {
                    for (int x = 0; x < w/2; x++) {
                        left[x] = top[2*x];
                        right[x] = top[2*x+1];
                    }
                    memcpy(bottom, top+w, w*sizeof(uint16_t));
                } else {
                    for (int x = 0; x < w/2; x++) {
                        top[2*x] = left[x];
                        top[2*x+1] = right[x];
                    }
                    memcpy(top+w, bottom, w*sizeof(uint16_t));
                }
                left += w/2;
                right += w/2;
                bottom += w;
            }
        }
        if (fd >= 0) {
            struct timespec now;
            if (flock(fd, LOCK_EX) || clock_gettime(CLOCK_MONOTONIC, &now)) {
                result = 1;
                break;
            }
            uint64_t stamp = (uint64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
            const uint64_t empty = 0;
            if (pwrite(fd, &empty, sizeof(empty), 0) != sizeof(empty) ||
                pwrite(fd, output, bytes, sizeof(stamp)) != (ssize_t)bytes ||
                pwrite(fd, &stamp, sizeof(stamp), 0) != sizeof(stamp) ||
                flock(fd, LOCK_UN)) {
                fprintf(stderr, "Live444: frame publication failed\n");
                result = 1;
                break;
            }
            if (++frames == 1) {
                first_ms = stamp;
                fprintf(stderr, "Live444: first frame\n");
            } else if (frames % 120 == 0 && stamp > first_ms) {
                fprintf(stderr, "Live444: %u frames, %.1f fps\n", frames,
                        (frames - 1) * 1000.0 / (stamp - first_ms));
            }
        } else if (fwrite(output, 1, bytes, stdout) != bytes || fflush(stdout)) {
            result = 1;
            break;
        }
    }
    if (fd >= 0) close(fd);
    free(input);
    free(output);
    return result;
}
