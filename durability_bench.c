/*
 * durability_bench.c - Eksperimen A Varian 2: Benchmark Durabilitas I/O
 *
 * Mengukur latensi dan IOPS untuk 4 mekanisme sinkronisasi:
 *   1. nosync          (buffered write tanpa sinkronisasi)
 *   2. sync_file_range (writeback rentang byte ke block layer)
 *   3. fdatasync       (flush data + metadata esensial saja)
 *   4. fsync           (flush data + seluruh metadata inode)
 * pada 2 kondisi berkas di Media A:
 *   - append    (ukuran berkas bertambah 128 byte tiap operasi)
 *   - overwrite (menimpa berkas berukuran tetap 10.000 x 128 byte)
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
#include <sys/types.h>
#include <unistd.h>

#define DEFAULT_LINE_COUNT 10000
#define LOG_LINE_BYTES     128

typedef enum {
    SYNC_NONE = 0,
    SYNC_FILE_RANGE,
    SYNC_FDATASYNC,
    SYNC_FSYNC,
    SYNC_MODE_COUNT
} sync_mode_t;

typedef enum {
    COND_APPEND = 0,
    COND_OVERWRITE,
    COND_MODE_COUNT
} file_cond_t;

static const char *sync_mode_name(sync_mode_t m)
{
    switch (m) {
    case SYNC_NONE:       return "nosync";
    case SYNC_FILE_RANGE: return "sync_file_range";
    case SYNC_FDATASYNC:  return "fdatasync";
    case SYNC_FSYNC:      return "fsync";
    default:              return "unknown";
    }
}

static const char *file_cond_name(file_cond_t c)
{
    switch (c) {
    case COND_APPEND:    return "append";
    case COND_OVERWRITE: return "overwrite";
    default:             return "unknown";
    }
}

static int parse_sync_mode(const char *s, sync_mode_t *out, bool *run_all)
{
    if (!s)
        return -1;
    if (strcmp(s, "all") == 0) {
        *run_all = true;
        return 0;
    }
    *run_all = false;
    for (int i = 0; i < SYNC_MODE_COUNT; i++) {
        if (strcmp(s, sync_mode_name((sync_mode_t)i)) == 0) {
            *out = (sync_mode_t)i;
            return 0;
        }
    }
    return -1;
}

static int parse_file_cond(const char *s, file_cond_t *out, bool *run_all)
{
    if (!s)
        return -1;
    if (strcmp(s, "all") == 0) {
        *run_all = true;
        return 0;
    }
    *run_all = false;
    for (int i = 0; i < COND_MODE_COUNT; i++) {
        if (strcmp(s, file_cond_name((file_cond_t)i)) == 0) {
            *out = (file_cond_t)i;
            return 0;
        }
    }
    return -1;
}

/* Pastikan seluruh len byte tertulis meskipun terjadi partial write. */
static int write_full(int fd, const void *buf, size_t len)
{
    const uint8_t *ptr = (const uint8_t *)buf;
    size_t written = 0;

    while (written < len) {
        ssize_t n = write(fd, ptr + written, len - written);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        if (n == 0) {
            errno = EIO;
            return -1;
        }
        written += (size_t)n;
    }
    return 0;
}

/* Jalankan sinkronisasi sesuai skenario yang dipilih. */
static int apply_sync(int fd, sync_mode_t mode, off_t offset, off_t len)
{
    switch (mode) {
    case SYNC_NONE:
        return 0;
    case SYNC_FILE_RANGE:
        return sync_file_range(fd, offset, len,
                               SYNC_FILE_RANGE_WAIT_BEFORE |
                               SYNC_FILE_RANGE_WRITE |
                               SYNC_FILE_RANGE_WAIT_AFTER);
    case SYNC_FDATASYNC:
        return fdatasync(fd);
    case SYNC_FSYNC:
        return fsync(fd);
    default:
        errno = EINVAL;
        return -1;
    }
}

/* Bentuk satu baris log berukuran tepat 128 byte diakhiri newline. */
static void format_log_line(char buf[LOG_LINE_BYTES], size_t index,
                            const char *sync_str, const char *cond_str)
{
    memset(buf, ' ', LOG_LINE_BYTES);
    int n = snprintf(buf, LOG_LINE_BYTES,
                     "[LOG %05zu] mode=%-15s cond=%-9s payload=durability_benchmark_entry",
                     index, sync_str, cond_str);
    if (n >= 0 && n < LOG_LINE_BYTES)
        buf[n] = ' ';
    buf[LOG_LINE_BYTES - 1] = '\n';
}

static int run_single_benchmark(const char *dir, sync_mode_t smode,
                                file_cond_t cond, size_t count,
                                int run_id, bool drop_caches)
{
    char filepath[IO_PATH_MAX];
    char csv_path[IO_PATH_MAX];
    char scen_label[64];
    char line_buf[LOG_LINE_BYTES];
    io_meminfo_t mem_before, mem_after;
    io_stats_t stats;
    uint64_t *samples = NULL;
    FILE *csv_fp = NULL;
    int fd = -1;
    int rc = 0;

    snprintf(scen_label, sizeof(scen_label), "%s-%s",
             sync_mode_name(smode), file_cond_name(cond));
    snprintf(filepath, sizeof(filepath), "%s/.durability_%s_r%d.log",
             dir, scen_label, run_id);

    if (drop_caches) {
        if (io_drop_caches() != 0) {
            fprintf(stderr, "Peringatan: gagal drop_caches (%s) - jalankan dengan sudo jika perlu\n",
                    strerror(errno));
        }
    }

    samples = malloc(count * sizeof(*samples));
    if (!samples) {
        perror("malloc");
        return -1;
    }

    fd = open(filepath, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        fprintf(stderr, "Gagal membuka berkas uji '%s': %s\n",
                filepath, strerror(errno));
        free(samples);
        return -1;
    }

    /*
     * Untuk kondisi overwrite: siapkan berkas berukuran tetap (count * 128 B)
     * dan commit ke disk sebelum pengukuran dimulai agar ukuran berkas (i_size)
     * dan alokasi blok tidak berubah selama loop penimpaan.
     */
    if (cond == COND_OVERWRITE) {
        char init_line[LOG_LINE_BYTES];
        memset(init_line, '0', sizeof(init_line));
        init_line[LOG_LINE_BYTES - 1] = '\n';

        for (size_t i = 0; i < count; i++) {
            if (write_full(fd, init_line, LOG_LINE_BYTES) != 0) {
                fprintf(stderr, "Gagal inisialisasi berkas overwrite: %s\n",
                        strerror(errno));
                rc = -1;
                goto cleanup;
            }
        }
        if (fsync(fd) != 0) {
            perror("fsync init overwrite");
            rc = -1;
            goto cleanup;
        }
        if (lseek(fd, 0, SEEK_SET) < 0) {
            perror("lseek");
            rc = -1;
            goto cleanup;
        }
    }

    csv_fp = io_csv_open("durability_bench", scen_label, NULL,
                         csv_path, sizeof(csv_path));
    if (!csv_fp) {
        fprintf(stderr, "Gagal membuat berkas CSV: %s\n", strerror(errno));
        rc = -1;
        goto cleanup;
    }

    memset(&mem_before, 0, sizeof(mem_before));
    memset(&mem_after, 0, sizeof(mem_after));
    (void)io_read_meminfo(&mem_before);

    uint64_t total_io_ns = 0;

    for (size_t i = 0; i < count; i++) {
        off_t offset = (off_t)(i * LOG_LINE_BYTES);
        format_log_line(line_buf, i, sync_mode_name(smode), file_cond_name(cond));

        uint64_t t0 = io_now_ns();
        if (write_full(fd, line_buf, LOG_LINE_BYTES) != 0) {
            fprintf(stderr, "Error write pada iterasi %zu: %s\n",
                    i, strerror(errno));
            rc = -1;
            goto cleanup;
        }
        if (apply_sync(fd, smode, offset, (off_t)LOG_LINE_BYTES) != 0) {
            fprintf(stderr, "Error %s pada iterasi %zu: %s\n",
                    sync_mode_name(smode), i, strerror(errno));
            rc = -1;
            goto cleanup;
        }
        uint64_t t1 = io_now_ns();

        uint64_t lat_ns = (t1 >= t0) ? (t1 - t0) : 0;
        samples[i] = lat_ns;
        total_io_ns += lat_ns;

        if (io_csv_write_row(csv_fp, run_id, scen_label, i,
                             lat_ns, LOG_LINE_BYTES) != 0) {
            fprintf(stderr, "Error menulis baris CSV pada iterasi %zu\n", i);
            rc = -1;
            goto cleanup;
        }
    }

    (void)io_read_meminfo(&mem_after);

    if (io_compute_stats(samples, count, &stats) != 0) {
        perror("io_compute_stats");
        rc = -1;
        goto cleanup;
    }

    double total_sec = (double)total_io_ns / (double)IO_NS_PER_SEC;
    double iops = (total_sec > 0.0) ? ((double)count / total_sec) : 0.0;
    uint64_t total_bytes = (uint64_t)count * (uint64_t)LOG_LINE_BYTES;
    double mbps = io_throughput_mbps(total_bytes, total_io_ns);

    printf("------------------------------------------------------------------\n");
    printf("Skenario        : %s (run_id=%d, %zu x %d B = %.2f MB)\n",
           scen_label, run_id, count, LOG_LINE_BYTES,
           (double)total_bytes / 1048576.0);
    printf("Meminfo Sebelum : Dirty %lu kB | Writeback %lu kB\n",
           mem_before.dirty_kb, mem_before.writeback_kb);
    printf("Meminfo Sesudah : Dirty %lu kB | Writeback %lu kB\n",
           mem_after.dirty_kb, mem_after.writeback_kb);
    printf("Total Waktu I/O : %.6f s (%" PRIu64 " ns)\n", total_sec, total_io_ns);
    printf("IOPS            : %.2f ops/s\n", iops);
    printf("Throughput      : %.3f MB/s\n", mbps);
    io_print_stats(stdout, &stats);
    printf("Log CSV         : %s\n", csv_path);

cleanup:
    if (csv_fp)
        io_csv_close(csv_fp);
    if (fd >= 0)
        close(fd);
    unlink(filepath);
    free(samples);
    return rc;
}

static void print_help(const char *prog)
{
    static const char *const opts[] = {
        "--dir DIR         Direktori Media A untuk berkas uji (default: .)",
        "--sync MODE       nosync | sync_file_range | fdatasync | fsync | all (default: all)",
        "--cond COND       append | overwrite | all (default: all)",
        "--count N         Jumlah baris log 128-byte (default: 10000)",
        "--run-id N        ID pengulangan run pada CSV (default: 1)",
        "--drop-caches     Bersihkan page cache sebelum tiap skenario (butuh sudo)",
        "--help            Tampilkan bantuan ini",
        NULL
    };
    banner_print_usage(stdout, prog, "[opsi]", opts);
}

int main(int argc, char **argv)
{
    const char *dir = ".";
    sync_mode_t single_sync = SYNC_NONE;
    file_cond_t single_cond = COND_APPEND;
    bool all_sync = true;
    bool all_cond = true;
    size_t count = DEFAULT_LINE_COUNT;
    int run_id = 1;
    bool drop_caches = false;

    static const struct option long_opts[] = {
        { "dir",         required_argument, NULL, 'd' },
        { "sync",        required_argument, NULL, 's' },
        { "cond",        required_argument, NULL, 'c' },
        { "count",       required_argument, NULL, 'n' },
        { "run-id",      required_argument, NULL, 'r' },
        { "drop-caches", no_argument,       NULL, 'D' },
        { "help",        no_argument,       NULL, 'h' },
        { NULL,          0,                 NULL, 0   }
    };

    banner_print_header(stdout);

    int opt;
    while ((opt = getopt_long(argc, argv, "d:s:c:n:r:Dh", long_opts, NULL)) != -1) {
        switch (opt) {
        case 'd':
            dir = optarg;
            break;
        case 's':
            if (parse_sync_mode(optarg, &single_sync, &all_sync) != 0) {
                fprintf(stderr, "Mode sinkronisasi tidak valid: %s\n", optarg);
                print_help(argv[0]);
                return EXIT_FAILURE;
            }
            break;
        case 'c':
            if (parse_file_cond(optarg, &single_cond, &all_cond) != 0) {
                fprintf(stderr, "Kondisi berkas tidak valid: %s\n", optarg);
                print_help(argv[0]);
                return EXIT_FAILURE;
            }
            break;
        case 'n': {
            char *end = NULL;
            unsigned long long v = strtoull(optarg, &end, 10);
            if (!end || *end != '\0' || v == 0) {
                fprintf(stderr, "Nilai --count tidak valid: %s\n", optarg);
                return EXIT_FAILURE;
            }
            count = (size_t)v;
            break;
        }
        case 'r': {
            char *end = NULL;
            long v = strtol(optarg, &end, 10);
            if (!end || *end != '\0' || v <= 0) {
                fprintf(stderr, "Nilai --run-id tidak valid: %s\n", optarg);
                return EXIT_FAILURE;
            }
            run_id = (int)v;
            break;
        }
        case 'D':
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

    struct stat st;
    if (stat(dir, &st) != 0 || !S_ISDIR(st.st_mode)) {
        fprintf(stderr, "Direktori Media A '%s' tidak ditemukan atau bukan direktori.\n", dir);
        return EXIT_FAILURE;
    }

    char env_path[IO_PATH_MAX];
    if (io_save_env(dir, env_path, sizeof(env_path)) == 0) {
        printf("Spesifikasi OS  : %s\n", env_path);
    } else {
        fprintf(stderr, "Peringatan: gagal menyimpan env log (%s)\n", strerror(errno));
    }

    int c_start = all_cond ? 0 : (int)single_cond;
    int c_end   = all_cond ? COND_MODE_COUNT : (int)single_cond + 1;
    int s_start = all_sync ? 0 : (int)single_sync;
    int s_end   = all_sync ? SYNC_MODE_COUNT : (int)single_sync + 1;

    for (int c = c_start; c < c_end; c++) {
        for (int s = s_start; s < s_end; s++) {
            if (run_single_benchmark(dir, (sync_mode_t)s, (file_cond_t)c,
                                     count, run_id, drop_caches) != 0) {
                return EXIT_FAILURE;
            }
        }
    }

    printf("------------------------------------------------------------------\n");
    printf("Selesai menjalankan seluruh skenario benchmark.\n");
    return EXIT_SUCCESS;
}