#!/usr/bin/env bash
set -e

IMG=~/lab_disk.img
MNT=/mnt/lab
BIN=./bin/ext4_inode

pause() { echo; read -rp ">>> Screenshot dulu, lalu tekan Enter untuk lanjut..."; clear 2>/dev/null || true; }

make -s
[ -x "$BIN" ] || { echo "bin/ext4_inode belum ada"; exit 1; }
sudo -v   # minta password sekali di awal

echo "===== [0] Siapkan Media B: image 64 MB, mkfs.ext4, loop device, mount ====="
dd if=/dev/zero of=$IMG bs=1M count=64 status=none
mkfs.ext4 -q -F $IMG
LOOP=$(sudo losetup -f --show $IMG)
sudo mkdir -p $MNT
sudo mount $LOOP $MNT
sudo chown "$USER" $MNT
echo "Image : $IMG"
echo "Loop  : $LOOP"
lsblk $LOOP
pause

echo "===== [1] Dua berkas 4096 byte, isi awal sama ====="
# 15 berkas kosong di antaranya supaya kedua inode ada di BLOK inode table
# yang berbeda (16 inode per blok 4 KB). Jurnal mencatat per blok, jadi
# dengan blok berbeda kita bisa melihat inode mana yang masuk jurnal.
dd if=/dev/zero of=$MNT/a_fsync     bs=4096 count=1 conv=fsync status=none
for i in $(seq 1 15); do : > $MNT/pad$i; done
dd if=/dev/zero of=$MNT/b_fdatasync bs=4096 count=1 conv=fsync status=none
sync; sleep 6            # tunggu commit jurnal (default 5 s)
IA=$(stat -c %i $MNT/a_fsync); IB=$(stat -c %i $MNT/b_fdatasync)
BA=$(debugfs -R "imap <$IA>" $IMG 2>/dev/null | awk '/located at block/{print $4+0}')
BB=$(debugfs -R "imap <$IB>" $IMG 2>/dev/null | awk '/located at block/{print $4+0}')
echo "\$ ls -i $MNT/a_fsync $MNT/b_fdatasync"; ls -i $MNT/a_fsync $MNT/b_fdatasync
echo "Inode $IA (a_fsync) ada di blok $BA; inode $IB (b_fdatasync) ada di blok $BB"
echo; echo "\$ stat"; stat $MNT/a_fsync $MNT/b_fdatasync
pause

echo "===== [2] Timpa isi (ukuran tetap): a -> fsync, b -> fdatasync; langsung baca inode RAW ====="
sleep 2                  # supaya mtime baru pasti berbeda dari mtime lama
dd if=/dev/urandom of=$MNT/a_fsync     bs=4096 count=1 conv=notrunc,fsync     status=none
dd if=/dev/urandom of=$MNT/b_fdatasync bs=4096 count=1 conv=notrunc,fdatasync status=none
$BIN $IMG "$IA" a-fsync-mounted     > /tmp/a_mounted.txt
$BIN $IMG "$IB" b-fdatasync-mounted > /tmp/b_mounted.txt
# rekam isi jurnal SEKARANG (sebelum commit otomatis 5 s berikutnya)
debugfs -R "logdump -b $BA" $IMG 2>/dev/null | grep "FS block $BA logged" > /tmp/j_a_now.txt
debugfs -R "logdump -b $BB" $IMG 2>/dev/null | grep "FS block $BB logged" > /tmp/j_b_now.txt
echo "--- a_fsync (masih mounted) ---";     sed -n '/\[3\]/,$p' /tmp/a_mounted.txt
echo "--- b_fdatasync (masih mounted) ---"; sed -n '/\[3\]/,$p' /tmp/b_mounted.txt
pause

echo "===== [3] Isi jurnal: blok inode mana yang dicatat? (debugfs logdump -b) ====="
echo "Nilai di memori (stat):"
stat -c '  %n  mtime=%y' $MNT/a_fsync $MNT/b_fdatasync
echo
echo "--- Tepat setelah overwrite ---"
echo "Blok $BA (inode a_fsync):";     sed 's/^ */  /' /tmp/j_a_now.txt
echo "Blok $BB (inode b_fdatasync):"; sed 's/^ */  /' /tmp/j_b_now.txt
sleep 7                  # biarkan commit jurnal otomatis (5 s) berjalan
echo
echo "--- 7 detik kemudian (setelah commit otomatis) ---"
echo "Blok $BA (inode a_fsync):";     debugfs -R "logdump -b $BA" $IMG 2>/dev/null | grep "FS block $BA logged" | sed 's/^ */  /'
echo "Blok $BB (inode b_fdatasync):"; debugfs -R "logdump -b $BB" $IMG 2>/dev/null | grep "FS block $BB logged" | sed 's/^ */  /'
pause

echo "===== [4] umount, lalu baca inode lagi ====="
sudo umount $MNT
$BIN $IMG "$IA" a-fsync-umount     > /tmp/a_umount.txt
$BIN $IMG "$IB" b-fdatasync-umount > /tmp/b_umount.txt
echo "--- a_fsync (setelah umount) ---";     sed -n '/\[3\]/,$p' /tmp/a_umount.txt
echo "--- b_fdatasync (setelah umount) ---"; sed -n '/\[3\]/,$p' /tmp/b_umount.txt
sudo losetup -d $LOOP
pause

echo "===== Ringkasan i_mtime / i_ctime ====="
for f in a_mounted b_mounted a_umount b_umount; do
    printf '%-10s ' "$f"; grep -E 'i_mtime' /tmp/$f.txt | sed 's/  i_mtime *: /mtime=/'
done
echo
echo "CSV tersimpan di logs/:"; ls logs | grep ext4_inode | tail -4