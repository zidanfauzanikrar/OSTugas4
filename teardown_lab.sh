#!/usr/bin/env bash
# teardown_lab.sh - Menghapus Media B (umount, detach loop, hapus image)
#
# Idempoten: aman dijalankan berulang kali bahkan jika Media B sudah
# dibersihkan sebelumnya.
#
# Penggunaan:
#   sudo ./teardown_lab.sh [IMAGE_PATH] [MOUNT_DIR]
# Default:
#   IMAGE_PATH = ./lab_disk.img
#   MOUNT_DIR  = /mnt/lab

set -euo pipefail

IMAGE_PATH="${1:-${LAB_IMG:-$(pwd)/lab_disk.img}}"
MOUNT_DIR="${2:-${LAB_MNT:-/mnt/lab}}"

if [[ "${EUID}" -ne 0 ]]; then
    echo "Error: teardown_lab.sh memerlukan hak akses root (jalankan dengan sudo)." >&2
    exit 1
fi

IMAGE_DIR="$(dirname "${IMAGE_PATH}")"
if [[ -d "${IMAGE_DIR}" ]]; then
    IMAGE_ABS="$(cd "${IMAGE_DIR}" && pwd)/$(basename "${IMAGE_PATH}")"
else
    IMAGE_ABS="${IMAGE_PATH}"
fi

echo "=== Teardown Media B ==="
echo "Image      : ${IMAGE_ABS}"
echo "Mountpoint : ${MOUNT_DIR}"

# 1. Unmount mountpoint bila sedang terpasang
if mountpoint -q "${MOUNT_DIR}" 2>/dev/null; then
    SRC_DEV="$(findmnt -rn -T "${MOUNT_DIR}" -o SOURCE 2>/dev/null || true)"
    echo "[1/3] Melakukan umount ${MOUNT_DIR} (${SRC_DEV:-unknown})..."
    sync
    umount "${MOUNT_DIR}"
    if [[ "${SRC_DEV}" == /dev/loop* ]]; then
        echo "      Melepas loop device ${SRC_DEV}..."
        losetup -d "${SRC_DEV}" 2>/dev/null || true
    fi
else
    echo "[1/3] ${MOUNT_DIR} tidak sedang ter-mount (dilewati)."
fi

# 2. Lepas semua loop device yang masih terhubung ke image
EXISTING_LOOPS="$(losetup -j "${IMAGE_ABS}" 2>/dev/null | cut -d: -f1 || true)"
if [[ -n "${EXISTING_LOOPS}" ]]; then
    while IFS= read -r ldev; do
        [[ -z "${ldev}" ]] && continue
        MNT_EXISTING="$(findmnt -rn -S "${ldev}" -o TARGET 2>/dev/null || true)"
        if [[ -n "${MNT_EXISTING}" ]]; then
            echo "      Melepas mount ${ldev} di ${MNT_EXISTING}..."
            umount "${MNT_EXISTING}"
        fi
        echo "[2/3] Melepas loop device ${ldev}..."
        losetup -d "${ldev}"
    done <<< "${EXISTING_LOOPS}"
else
    echo "[2/3] Tidak ada loop device aktif untuk ${IMAGE_ABS} (dilewati)."
fi

# 3. Hapus berkas image dan bersihkan direktori mountpoint jika kosong
if [[ -f "${IMAGE_ABS}" ]]; then
    echo "[3/3] Menghapus image ${IMAGE_ABS}..."
    rm -f "${IMAGE_ABS}"
else
    echo "[3/3] Image ${IMAGE_ABS} tidak ditemukan (dilewati)."
fi

if [[ -d "${MOUNT_DIR}" ]]; then
    rmdir "${MOUNT_DIR}" 2>/dev/null || true
fi

echo "Teardown Media B selesai."
