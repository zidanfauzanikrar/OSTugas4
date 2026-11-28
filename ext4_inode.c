#define _GNU_SOURCE

#include "banner.h"
#include "iolib.h"

#include <fcntl.h>
#include <libgen.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/* ext4 menyimpan angka dalam little-endian: baca 2 / 4 byte dari buffer */
static uint16_t le16(const uint8_t *p) { return p[0] | (p[1] << 8); }
static uint32_t le32(const uint8_t *p)
{
    return p[0] | (p[1] << 8) | (p[2] << 16) | ((uint32_t)p[3] << 24);
}

static FILE *csv;          /* log CSV: inode,section,field,value */
static unsigned long ino;  /* nomor inode yang dibaca */

/* Cetak satu field ke layar dan tulis ke CSV */
static void out(const char *section, const char *field, const char *value)
{
    printf("  %-18s: %s\n", field, value);
    if (csv)
        fprintf(csv, "%lu,%s,%s,%s\n", ino, section, field, value);
}

static void out_u(const char *section, const char *field, unsigned long long v)
{
    char buf[32];
    snprintf(buf, sizeof(buf), "%llu", v);
    out(section, field, buf);
}

/* Baca tepat len byte pada offset tertentu; keluar bila gagal */
static void read_at(int fd, void *buf, size_t len, off_t off)
{
    if (pread(fd, buf, len, off) != (ssize_t)len) {
        fprintf(stderr, "Gagal membaca %zu byte pada offset %lld\n",
                len, (long long)off);
        exit(1);
    }
}

typedef struct {
    uint32_t block_size;
    uint32_t first_data_block;
    uint32_t inodes_count;
    uint32_t inodes_per_group;
    uint16_t inode_size;
    uint16_t desc_size;
} sb_info_t;

/* LANGKAH 1: Superblock selalu berada di byte 1024 */
static void read_superblock(int fd, sb_info_t *sb)
{
    uint8_t b[1024];
    read_at(fd, b, sizeof(b), 1024);

    if (le16(b + 0x38) != 0xEF53) {
        fprintf(stderr, "Bukan filesystem ext2/3/4 (magic salah)\n");
        exit(1);
    }
    sb->inodes_count     = le32(b + 0x00);
    sb->first_data_block = le32(b + 0x14);
    sb->block_size       = 1024u << le32(b + 0x18);
    sb->inodes_per_group = le32(b + 0x28);
    /* revisi 0 selalu memakai inode 128 byte */
    sb->inode_size = le32(b + 0x4C) == 0 ? 128 : le16(b + 0x58);
    /* fitur 64BIT (incompat 0x80) -> descriptor 64 byte, selain itu 32 */
    sb->desc_size = (le32(b + 0x60) & 0x80) ? le16(b + 0xFE) : 32;

    printf("[1] Superblock (offset 1024)\n");
    out_u("superblock", "block_size", sb->block_size);
    out_u("superblock", "inodes_per_group", sb->inodes_per_group);
    out_u("superblock", "inode_size", sb->inode_size);
    out_u("superblock", "desc_size", sb->desc_size);
}

/* LANGKAH 2: Group Descriptor Table ada di blok setelah superblock */
static uint64_t read_group_desc(int fd, const sb_info_t *sb)
{
    uint32_t group = (ino - 1) / sb->inodes_per_group;
    off_t off = (off_t)(sb->first_data_block + 1) * sb->block_size
              + (off_t)group * sb->desc_size;

    uint8_t d[64];
    read_at(fd, d, sb->desc_size, off);

    uint64_t table = le32(d + 0x08);                 /* bg_inode_table_lo */
    if (sb->desc_size >= 64)
        table |= (uint64_t)le32(d + 0x28) << 32;     /* bg_inode_table_hi */

    printf("[2] Group Descriptor (grup %u)\n", group);
    out_u("gdt", "group", group);
    out_u("gdt", "inode_table_block", table);
    return table;
}

/* Cetak timestamp: detik + nanodetik (bila tersedia) dan bentuk tanggal */
static void out_time(const char *field, uint32_t sec, int has_extra, uint32_t extra)
{
    char date[32], buf[80];
    time_t t = sec;
    struct tm tm;
    localtime_r(&t, &tm);
    strftime(date, sizeof(date), "%Y-%m-%d %H:%M:%S", &tm);

    if (has_extra)   /* 2 bit bawah = epoch, 30 bit atas = nanodetik */
        snprintf(buf, sizeof(buf), "%u.%09u (%s)", sec, extra >> 2, date);
    else
        snprintf(buf, sizeof(buf), "%u (%s)", sec, date);
    out("inode", field, buf);
}

/* LANGKAH 3: Inode = inode_table * block_size + indeks * inode_size */
static void read_inode(int fd, const sb_info_t *sb, uint64_t table, uint8_t *in)
{
    uint32_t index = (ino - 1) % sb->inodes_per_group;
    off_t off = (off_t)table * sb->block_size + (off_t)index * sb->inode_size;
    read_at(fd, in, sb->inode_size, off);

    uint64_t size = le32(in + 0x04) | ((uint64_t)le32(in + 0x6C) << 32);
    char mode[16];
    snprintf(mode, sizeof(mode), "0%o", le16(in + 0x00));

    /* field *_extra hanya sah bila 128 + i_extra_isize mencakup offsetnya */
    uint32_t extra_end = sb->inode_size > 128 ? 128 + le16(in + 0x80) : 128;

    printf("[3] Inode %lu (indeks %u, offset %lld)\n", ino, index, (long long)off);
    out("inode", "i_mode", mode);
    out_u("inode", "i_size", size);
    out_u("inode", "i_links_count", le16(in + 0x1A));
    out_time("i_mtime", le32(in + 0x10), extra_end >= 0x8C, le32(in + 0x88));
    out_time("i_ctime", le32(in + 0x0C), extra_end >= 0x88, le32(in + 0x84));
}

/* LANGKAH 4: i_block (60 byte di offset 0x28): extent tree atau direct pointer */
static void print_data_pointers(const uint8_t *in)
{
    const uint8_t *ib = in + 0x28;
    char field[32], buf[64];

    printf("[4] Pointer data\n");
    if (le16(ib) == 0xF30A) {            /* eh_magic -> extent tree */
        uint16_t entries = le16(ib + 2);
        uint16_t depth   = le16(ib + 6);
        out("pointer", "tipe", "extent tree (eh_magic = 0xF30A)");
        out_u("pointer", "eh_entries", entries);
        out_u("pointer", "eh_depth", depth);
        if (depth > 0) {
            out("pointer", "catatan", "depth > 0: entri berikut adalah index node");
            return;
        }
        for (int i = 0; i < entries && i < 4; i++) {
            const uint8_t *e = ib + 12 + i * 12;      /* ext4_extent, 12 byte */
            uint64_t start = le32(e + 8) | ((uint64_t)le16(e + 6) << 32);
            snprintf(field, sizeof(field), "extent[%d]", i);
            snprintf(buf, sizeof(buf), "logical %u, %u blok, mulai blok %llu",
                     le32(e), le16(e + 4), (unsigned long long)start);
            out("pointer", field, buf);
        }
    } else {                             /* format lama: 12 direct + 3 indirect */
        static const char *const ind[] = { "single_indirect", "double_indirect",
                                           "triple_indirect" };
        out("pointer", "tipe", "direct/indirect pointer (bukan extent)");
        for (int i = 0; i < 15; i++) {
            uint32_t blk = le32(ib + i * 4);
            if (blk == 0)
                continue;
            if (i < 12)
                snprintf(field, sizeof(field), "direct[%d]", i);
            else
                snprintf(field, sizeof(field), "%s", ind[i - 12]);
            out_u("pointer", field, blk);
        }
    }
}

int main(int argc, char *argv[])
{
    static const char *const opts[] = {
        "<image>        image ext4 atau loop device (mis. lab_disk.img)",
        "<nomor_inode>  nomor inode berkas (lihat: ls -i)",
        "[label]        nama skenario untuk berkas CSV (default: inoN)",
        NULL
    };

    banner_print_header(stdout);
    if (argc < 3 || argc > 4) {
        banner_print_usage(stdout, "ext4_inode", "<image> <nomor_inode> [label]", opts);
        return 1;
    }

    char *end;
    ino = strtoul(argv[2], &end, 10);
    if (*end != '\0' || ino == 0) {
        fprintf(stderr, "Nomor inode tidak valid: %s\n", argv[2]);
        return 1;
    }

    int fd = open(argv[1], O_RDONLY);
    if (fd < 0) {
        perror(argv[1]);
        return 1;
    }

    /* spesifikasi OS + CSV di logs/ (sesuai aturan tugas) */
    char dir[IO_PATH_MAX], label[64], csv_path[IO_PATH_MAX];
    snprintf(dir, sizeof(dir), "%s", argv[1]);
    io_save_env(dirname(dir), NULL, 0);
    if (argc == 4)
        snprintf(label, sizeof(label), "%s", argv[3]);
    else
        snprintf(label, sizeof(label), "ino%lu", ino);
    csv = io_csv_open("ext4_inode", label, "inode,section,field,value",
                      csv_path, sizeof(csv_path));

    sb_info_t sb;
    read_superblock(fd, &sb);
    if (ino > sb.inodes_count) {
        fprintf(stderr, "Inode %lu di luar jangkauan (maks %u)\n", ino, sb.inodes_count);
        return 1;
    }

    uint64_t table = read_group_desc(fd, &sb);

    uint8_t inode[1024];
    if (sb.inode_size > sizeof(inode)) {
        fprintf(stderr, "Ukuran inode %u tidak didukung\n", sb.inode_size);
        return 1;
    }
    read_inode(fd, &sb, table, inode);
    print_data_pointers(inode);

    close(fd);
    if (csv) {
        io_csv_close(csv);
        printf("\nCSV : %s\n", csv_path);
    }
    return 0;
}