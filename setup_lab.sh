#!/usr/bin/env bash
# setup_lab.sh - Membuat Media B (disk loopback ext4 64 MB) untuk Tugas 4 OS
#
# Idempoten: aman dijalankan berulang. Jika mountpoint atau loop device untuk
# lab_disk.img sudah aktif, akan dibersihkan terlebih dahulu secara aman.
#
# Penggunaan:
#   sudo ./setup_lab.sh [IMAGE_PATH] [MOUNT_DIR]
# Default:
#   IMAGE_PATH = ./lab_disk.img
#   MOUNT_DIR  = /mnt/lab

set -euo pipefail

IMAGE_PATH="${1:-${LAB_IMG:-$(pwd)/lab_disk.img}}"
MOUNT_DIR="${2:-${LAB_MNT:-/mnt/lab}}"
SIZE_MB="${LAB_SIZE_MB:-64}"
MKFS_OPTS="${LAB_MKFS_OPTS:-}"

if [[ "${EUID}" -ne 0 ]]; then
    echo "Error: setup_lab.sh memerlukan hak akses root (jalankan dengan sudo)." >&2
    exit 1
fi

# Normalisasi path image agar pencocokan losetup -j selalu konsisten
IMAGE_DIR="$(dirname "${IMAGE_PATH}")"
mkdir -p "${IMAGE_DIR}"
IMAGE_ABS="$(cd "${IMAGE_DIR}" && pwd)/$(basename "${IMAGE_PATH}")"

echo "=== Setup Media B (Loopback ext4 ${SIZE_MB} MB) ==="
echo "Image      : ${IMAGE_ABS}"
echo "Mountpoint : ${MOUNT_DIR}"

# 1. Bersihkan mount dan loop device lama jika sudah ada (idempoten)
if mountpoint -q "${MOUNT_DIR}" 2>/dev/null; then
    echo "[Info] Melepas mount lama di ${MOUNT_DIR}..."
    umount "${MOUNT_DIR}"
fi

EXISTING_LOOPS="$(losetup -j "${IMAGE_ABS}" 2>/dev/null | cut -d: -f1 || true)"
if [[ -n "${EXISTING_LOOPS}" ]]; then
    while IFS= read -r ldev; do
        [[ -z "${ldev}" ]] && continue
        # Lepas jika loop device tersebut masih ter-mount di tempat lain
        MNT_EXISTING="$(findmnt -rn -S "${ldev}" -o TARGET 2>/dev/null || true)"
        if [[ -n "${MNT_EXISTING}" ]]; then
            echo "[Info] Melepas mount ${ldev} di ${MNT_EXISTING}..."
            umount "${MNT_EXISTING}"
        fi
        echo "[Info] Melepas loop device lama ${ldev}..."
        losetup -d "${ldev}"
    done <<< "${EXISTING_LOOPS}"
fi

# 2. Buat berkas image disk kosong 64 MB
echo "[1/4] Membuat image disk ${SIZE_MB} MB..."
dd if=/dev/zero of="${IMAGE_ABS}" bs=1M count="${SIZE_MB}" status=none

# 3. Hubungkan ke loop device
echo "[2/4] Menghubungkan image ke loop device..."
LOOP_DEV="$(losetup -f --show "${IMAGE_ABS}")"
echo "      Loop device: ${LOOP_DEV}"

# 4. Format sebagai ext4
echo "[3/4] Memformat ${LOOP_DEV} dengan ext4..."
# shellcheck disable=SC2086
mkfs.ext4 -F -q ${MKFS_OPTS} "${LOOP_DEV}"

# 5. Mount ke MOUNT_DIR
echo "[4/4] Memasang (mount) ${LOOP_DEV} ke ${MOUNT_DIR}..."
mkdir -p "${MOUNT_DIR}"
mount "${LOOP_DEV}" "${MOUNT_DIR}"

# Izinkan user non-root (pemanggil sudo) menulis ke mountpoint
if [[ -n "${SUDO_USER:-}" ]]; then
    chown "${SUDO_USER}:${SUDO_USER}" "${MOUNT_DIR}"
fi

echo ""
echo "Media B siap digunakan!"
echo "  Device     : ${LOOP_DEV}"
echo "  Mountpoint : ${MOUNT_DIR}"
echo "  Image      : ${IMAGE_ABS}"
df -hT "${MOUNT_DIR}"
