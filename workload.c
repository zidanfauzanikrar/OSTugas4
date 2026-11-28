/*
 * workload.c - Generator beban I/O Modul Inti (Tugas 4 - Filesystem dan I/O)
 *
 * Menjalankan pola beban I/O (seqwrite, randwrite, seqread, randread)
 * pada Media A atau Media B, membaca metrik /proc/meminfo dan
 * /sys/block/<dev>/stat sebelum & sesudah beban, serta mencatat latensi
 * tiap operasi ke CSV melalui iolib.
 */
#define _GNU_SOURCE

#include "banner.h"
#include "iolib.h"

#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/types.h>
#include <unistd.h>

typedef enum {
    MODE_SEQWRITE = 0,
    MODE_RANDWRITE,
    MODE_SEQREAD,
    MODE_RANDREAD
} io_mode_t;

static const char *mode_to_str(io_mode_t m)
{
    switch (m) {
    case MODE_SEQWRITE:  return "seqwrite";
    case MODE_RANDWRITE: return "randwrite";
    case MODE_SEQREAD:   return "seqread";
    case MODE_RANDREAD:  return "randread";
    default:             return "unknown";
    }
}

static int parse_mode(const char *s, io_mode_t *out)
{
    if (!s || !out)
        return -1;
    if (strcmp(s, "seqwrite") == 0)  { *out = MODE_SEQWRITE;  return 0; }
    if (strcmp(s, "randwrite") == 0) { *out = MODE_RANDWRITE; return 0; }
    if (strcmp(s, "seqread") == 0)   { *out = MODE_SEQREAD;   return 0; }
    if (strcmp(s, "randread") == 0)  { *out = MODE_RANDREAD;  return 0; }
    return -1;
}

static bool is_write_mode(io_mode_t m)
{
    return m == MODE_SEQWRITE || m == MODE_RANDWRITE;
}

static bool is_random_mode(io_mode_t m)
{
    return m == MODE_RANDWRITE || m == MODE_RANDREAD;
}

/* PRNG cepat xorshift64* untuk offset acak yang deterministik per run_id. */
static uint64_t xorshift64(uint64_t *state)
{
    uint64_t x = *state;

    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    *state = x;
    return x * 0x2545F4914F6CDD1DULL;
}

/* Deteksi otomatis nama perangkat blok (mis. sda2 / loop0) dari direktori. */
static int detect_block_dev(const char *dir, char *out, size_t len)
{
    struct stat st;
    char link_path[IO_PATH_MAX];
    char target[IO_PATH_MAX];
    ssize_t n;

    if (!dir || !out || len == 0)
        return -1;
    if (stat(dir, &st) != 0)
        return -1;

    snprintf(link_path, sizeof link_path, "/sys/dev/block/%u:%u",
             major(st.st_dev), minor(st.st_dev));
    n = readlink(link_path, target, sizeof target - 1);
    if (n > 0) {
        const char *base;

        target[n] = '\0';
        base = strrchr(target, '/');
        base = base ? base + 1 : target;
        snprintf(out, len, "%.63s", base);
        return 0;
    }

    /* Fallback via /proc/self/mountinfo */
    FILE *f = fopen("/proc/self/mountinfo", "r");
    if (!f)
        return -1;

    char line[1024];
    int rc = -1;
    unsigned mj = major(st.st_dev);
    unsigned mn = minor(st.st_dev);

    while (fgets(line, sizeof line, f)) {
        unsigned lmj, lmn;
        char mp[256], fstype[64], src[256];
        char *sep;

        if (sscanf(line, "%*d %*d %u:%u %*s %255s", &lmj, &lmn, mp) != 3)
            continue;
        if (lmj != mj || lmn != mn)
            continue;
        sep = strstr(line, " - ");
        if (!sep)
            continue;
        if (sscanf(sep + 3, "%63s %255s", fstype, src) == 2 &&
            strncmp(src, "/dev/", 5) == 0) {
            snprintf(out, len, "%.63s", src + 5);
            rc = 0;
            break;
        }
    }
    fclose(f);
    return rc;
}

static int pwrite_full(int fd, const void *buf, size_t len, off_t offset)
{
    const uint8_t *p = (const uint8_t *)buf;
    size_t done = 0;

    while (done < len) {
        ssize_t n = pwrite(fd, p + done, len - done, offset + (off_t)done);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        if (n == 0) {
            errno = EIO;
            return -1;
        }
        done += (size_t)n;
    }
    return 0;
}

static int pread_full(int fd, void *buf, size_t len, off_t offset)
{
    uint8_t *p = (uint8_t *)buf;
    size_t done = 0;

    while (done < len) {
        ssize_t n = pread(fd, p + done, len - done, offset + (off_t)done);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        if (n == 0) {
            errno = EIO;
            return -1;
        }
        done += (size_t)n;
    }
    return 0;
}

/* Pastikan berkas uji ada dan minimal berukuran total_bytes untuk mode baca. */
static int ensure_read_file(const char *path, uint64_t total_bytes,
                            const uint8_t *buf, size_t block_bytes)
{
    struct stat st;

    if (stat(path, &st) == 0 && (uint64_t)st.st_size >= total_bytes)
        return 0;

    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0)
        return -1;

    uint64_t written = 0;
    while (written < total_bytes) {
        size_t chunk = block_bytes;
        if (total_bytes - written < chunk)
            chunk = (size_t)(total_bytes - written);
        if (pwrite_full(fd, buf, chunk, (off_t)written) != 0) {
            int saved = errno;
            close(fd);
            errno = saved;
            return -1;
        }
        written += chunk;
    }

    if (fsync(fd) != 0) {
        int saved = errno;
        close(fd);
        errno = saved;
        return -1;
    }
    return close(fd);
}

static void print_blkstat_line(const char *label, const io_blkstat_t *st,
                               bool write_mode, bool is_delta)
{
    char ios[32], merges[32], sectors[32];
    const char *pfx = is_delta ? "+" : "";
    const char *dir = write_mode ? "write" : "read";

    if (write_mode) {
        io_fmt_num(st->write_ios, ios, sizeof ios);
        io_fmt_num(st->write_merges, merges, sizeof merges);
        io_fmt_num(st->write_sectors, sectors, sizeof sectors);
    } else {
        io_fmt_num(st->read_ios, ios, sizeof ios);
        io_fmt_num(st->read_merges, merges, sizeof merges);
        io_fmt_num(st->read_sectors, sectors, sizeof sectors);
    }

    printf("%-15s : %s ios %s%s | %s merges %s%s | %s sectors %s%s\n",
           label, dir, pfx, ios, dir, pfx, merges, dir, pfx, sectors);
}

static void print_help(const char *prog)
{
    static const char *const opts[] = {
        "--dir DIR         Lokasi berkas uji: Media A atau Media B (default: .)",
        "--size MB         Ukuran total beban dalam MB (default: 64)",
        "--bs KB           Ukuran blok tiap operasi dalam KB (default: 4)",
        "--mode MODE       seqwrite | randwrite | seqread | randread (default: seqwrite)",
        "--sync, --fsync   Panggil fsync() sekali di akhir penulisan",
        "--dev DEV         Nama perangkat blok di /sys/block (mis. loop0, sda2)",
        "--run-id N        ID pengulangan run pada CSV (default: 1)",
        "--drop-caches     Bersihkan page cache sebelum beban dimulai (butuh root)",
        "--help            Tampilkan bantuan ini",
        NULL
    };
    banner_print_usage(stdout, prog, "[opsi]", opts);
}

int main(int argc, char **argv)
{
    const char *dir = ".";
    const char *dev_arg = NULL;
    uint64_t size_mb = 64;
    uint64_t bs_kb = 4;
    io_mode_t mode = MODE_SEQWRITE;
    bool do_sync = false;
    bool drop_caches = false;
    int run_id = 1;

    static const struct option long_opts[] = {
        { "dir",         required_argument, NULL, 'd' },
        { "size",        required_argument, NULL, 's' },
        { "bs",          required_argument, NULL, 'b' },
        { "mode",        required_argument, NULL, 'm' },
        { "sync",        no_argument,       NULL, 'S' },
        { "fsync",       no_argument,       NULL, 'S' },
        { "dev",         required_argument, NULL, 'D' },
        { "run-id",      required_argument, NULL, 'r' },
        { "drop-caches", no_argument,       NULL, 'C' },
        { "help",        no_argument,       NULL, 'h' },
        { NULL,          0,                 NULL, 0   }
    };

    banner_print_header(stdout);

    int opt;
    while ((opt = getopt_long(argc, argv, "d:s:b:m:SD:r:Ch", long_opts, NULL)) != -1) {
        char *end = NULL;
        switch (opt) {
        case 'd':
            dir = optarg;
            break;
        case 's': {
            unsigned long long v = strtoull(optarg, &end, 10);
            if (!end || *end != '\0' || v == 0) {
                fprintf(stderr, "Nilai --size tidak valid: %s\n", optarg);
                return EXIT_FAILURE;
            }
            size_mb = (uint64_t)v;
            break;
        }
        case 'b': {
            unsigned long long v = strtoull(optarg, &end, 10);
            if (!end || *end != '\0' || v == 0) {
                fprintf(stderr, "Nilai --bs tidak valid: %s\n", optarg);
                return EXIT_FAILURE;
            }
            bs_kb = (uint64_t)v;
            break;
        }
        case 'm':
            if (parse_mode(optarg, &mode) != 0) {
                fprintf(stderr, "Mode tidak valid: %s\n", optarg);
                print_help(argv[0]);
                return EXIT_FAILURE;
            }
            break;
        case 'S':
            do_sync = true;
            break;
        case 'D':
            dev_arg = optarg;
            break;
        case 'r': {
            long v = strtol(optarg, &end, 10);
            if (!end || *end != '\0' || v <= 0) {
                fprintf(stderr, "Nilai --run-id tidak valid: %s\n", optarg);
                return EXIT_FAILURE;
            }
            run_id = (int)v;
            break;
        }
        case 'C':
            drop_caches = true;
            break;
        case 'h':
            print_help(argv[0]);
            return EXIT_SUCCESS;
        default:
            print_help(argv[0]);
            return EXIT_FAILURE;
        }
    }

    struct stat dir_st;
    if (stat(dir, &dir_st) != 0 || !S_ISDIR(dir_st.st_mode)) {
        fprintf(stderr, "Direktori '%s' tidak ditemukan atau bukan direktori.\n", dir);
        return EXIT_FAILURE;
    }

    uint64_t total_bytes = size_mb * 1048576ULL;
    size_t block_bytes = (size_t)(bs_kb * 1024ULL);
    if (block_bytes == 0 || total_bytes < block_bytes) {
        fprintf(stderr, "Ukuran total (%llu MB) harus >= ukuran blok (%llu KB).\n",
                (unsigned long long)size_mb, (unsigned long long)bs_kb);
        return EXIT_FAILURE;
    }
    size_t num_ops = (size_t)(total_bytes / block_bytes);

    /* Simpan spesifikasi lingkungan OS pada awal sesi. */
    char env_path[IO_PATH_MAX];
    if (io_save_env(dir, env_path, sizeof env_path) != 0) {
        fprintf(stderr, "Peringatan: gagal menyimpan env log (%s)\n", strerror(errno));
    }

    /* Tentukan nama perangkat blok untuk /sys/block/<dev>/stat. */
    char dev_name[64] = {0};
    if (dev_arg) {
        const char *d = (strncmp(dev_arg, "/dev/", 5) == 0) ? dev_arg + 5 : dev_arg;
        snprintf(dev_name, sizeof dev_name, "%s", d);
    } else {
        (void)detect_block_dev(dir, dev_name, sizeof dev_name);
    }

    uint8_t *io_buf = malloc(block_bytes);
    uint64_t *samples = malloc(num_ops * sizeof *samples);
    if (!io_buf || !samples) {
        perror("malloc");
        free(io_buf);
        free(samples);
        return EXIT_FAILURE;
    }
    for (size_t i = 0; i < block_bytes; i++)
        io_buf[i] = (uint8_t)((i * 31U + 0xA5U) & 0xFFU);

    char filepath[IO_PATH_MAX];
    snprintf(filepath, sizeof filepath, "%s/workload_data.bin", dir);

    bool write_op = is_write_mode(mode);
    bool rand_op = is_random_mode(mode);
    const char *mode_str = mode_to_str(mode);

    if (!write_op) {
        if (ensure_read_file(filepath, total_bytes, io_buf, block_bytes) != 0) {
            fprintf(stderr, "Gagal menyiapkan berkas uji baca '%s': %s\n",
                    filepath, strerror(errno));
            free(io_buf);
            free(samples);
            return EXIT_FAILURE;
        }
    }

    if (drop_caches) {
        if (io_drop_caches() != 0) {
            fprintf(stderr, "Peringatan: gagal drop_caches (%s)\n", strerror(errno));
        }
    }

    int fd = -1;
    if (write_op) {
        fd = open(filepath, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd >= 0 && rand_op) {
            if (ftruncate(fd, (off_t)total_bytes) != 0) {
                fprintf(stderr, "Gagal mengatur ukuran berkas '%s': %s\n",
                        filepath, strerror(errno));
                close(fd);
                free(io_buf);
                free(samples);
                return EXIT_FAILURE;
            }
        }
    } else {
        fd = open(filepath, O_RDONLY);
    }

    if (fd < 0) {
        fprintf(stderr, "Gagal membuka berkas uji '%s': %s\n",
                filepath, strerror(errno));
        free(io_buf);
        free(samples);
        return EXIT_FAILURE;
    }

    char csv_path[IO_PATH_MAX];
    FILE *csv_fp = io_csv_open("workload", mode_str, NULL, csv_path, sizeof csv_path);
    if (!csv_fp) {
        fprintf(stderr, "Gagal membuka berkas CSV: %s\n", strerror(errno));
        close(fd);
        free(io_buf);
        free(samples);
        return EXIT_FAILURE;
    }

    io_meminfo_t mem_before = {0}, mem_after = {0};
    io_blkstat_t blk_before = {0}, blk_after = {0}, blk_delta = {0};
    bool has_blk = false;

    (void)io_read_meminfo(&mem_before);
    if (dev_name[0] != '\0' && io_read_blkstat(dev_name, &blk_before) == 0)
        has_blk = true;

    printf("[Sebelum]\n");
    printf("Dirty           : %lu kB\n", mem_before.dirty_kb);
    printf("Writeback       : %lu kB\n", mem_before.writeback_kb);
    if (has_blk) {
        char lbl[80];
        snprintf(lbl, sizeof lbl, "%s stat", dev_name);
        print_blkstat_line(lbl, &blk_before, write_op, false);
    }
    putchar('\n');

    uint64_t rng = 0x9E3779B97F4A7C15ULL ^ ((uint64_t)run_id * 0xBF58476D1CE4E5B9ULL);
    uint64_t t_start = io_now_ns();
    int rc = 0;

    for (size_t i = 0; i < num_ops; i++) {
        size_t blk_idx = rand_op ? (size_t)(xorshift64(&rng) % num_ops) : i;
        off_t offset = (off_t)((uint64_t)blk_idx * (uint64_t)block_bytes);

        uint64_t op_t0 = io_now_ns();
        int op_rc = write_op
                        ? pwrite_full(fd, io_buf, block_bytes, offset)
                        : pread_full(fd, io_buf, block_bytes, offset);
        uint64_t op_t1 = io_now_ns();

        if (op_rc != 0) {
            fprintf(stderr, "Error I/O (%s) pada operasi %zu: %s\n",
                    mode_str, i, strerror(errno));
            rc = -1;
            break;
        }

        uint64_t lat_ns = (op_t1 >= op_t0) ? (op_t1 - op_t0) : 0;
        samples[i] = lat_ns;

        if (io_csv_write_row(csv_fp, run_id, mode_str, i, lat_ns, block_bytes) != 0) {
            fprintf(stderr, "Error menulis CSV pada operasi %zu\n", i);
            rc = -1;
            break;
        }
    }

    if (rc == 0 && write_op && do_sync) {
        if (fsync(fd) != 0) {
            fprintf(stderr, "Error fsync(): %s\n", strerror(errno));
            rc = -1;
        }
    }

    uint64_t t_end = io_now_ns();
    uint64_t elapsed_ns = (t_end >= t_start) ? (t_end - t_start) : 0;

    (void)io_read_meminfo(&mem_after);
    if (has_blk && io_read_blkstat(dev_name, &blk_after) == 0)
        io_blkstat_delta(&blk_before, &blk_after, &blk_delta);
    else
        has_blk = false;

    io_csv_close(csv_fp);
    close(fd);

    if (rc != 0) {
        free(io_buf);
        free(samples);
        return EXIT_FAILURE;
    }

    io_stats_t stats;
    if (io_compute_stats(samples, num_ops, &stats) != 0) {
        perror("io_compute_stats");
        free(io_buf);
        free(samples);
        return EXIT_FAILURE;
    }

    printf("[Sesudah]\n");
    printf("Dirty           : %lu kB\n", mem_after.dirty_kb);
    printf("Writeback       : %lu kB\n", mem_after.writeback_kb);
    if (has_blk) {
        char lbl_stat[80], lbl_diff[80];
        snprintf(lbl_stat, sizeof lbl_stat, "%s stat", dev_name);
        snprintf(lbl_diff, sizeof lbl_diff, "Selisih %s", dev_name);
        print_blkstat_line(lbl_stat, &blk_after, write_op, false);
        print_blkstat_line(lbl_diff, &blk_delta, write_op, true);
    }
    putchar('\n');

    double elapsed_s = (double)elapsed_ns / (double)IO_NS_PER_SEC;
    double throughput = io_throughput_mbps((uint64_t)num_ops * block_bytes, elapsed_ns);

    printf("Waktu eksekusi  : %.3f s\n", elapsed_s);
    printf("Throughput      : %.1f MB/s\n", throughput);
    io_print_stats(stdout, &stats);
    printf("Log             : %s\n", csv_path);

    free(io_buf);
    free(samples);
    return EXIT_SUCCESS;
}
