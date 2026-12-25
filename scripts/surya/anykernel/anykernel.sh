### AnyKernel3 Ramdisk Mod Script
## osm0sis @ xda-developers

### AnyKernel setup
# global properties
properties() { '
kernel.string=msm-5.4 port for POCO X3 NFC (surya/karna) @TITLE@
do.devicecheck=1
do.modules=0
do.systemless=0
do.cleanup=1
do.cleanuponabort=1
device.name1=surya
device.name2=karna
device.name3=
device.name4=
device.name5=
supported.versions=
supported.patchlevels=
supported.vendorpatchlevels=
'; } # end properties


### AnyKernel install
# boot shell variables
BYNAME=/dev/block/bootdevice/by-name;
BLOCK=$BYNAME/boot;
IS_SLOT_DEVICE=0;
RAMDISK_COMPRESSION=auto;
PATCH_VBMETA_FLAG=auto;

# import functions/variables and setup patching - see for reference (DO NOT REMOVE)
. tools/ak3-core.sh;

# Only boot and dtbo are written.  /data, /metadata, recovery, vbmeta and super
# are left alone, and the ramdisk is kept as is.

TRIAL=@TRIAL@;
FIXED_FPS=@FIXED_FPS@;
DTBO=$BYNAME/dtbo;
BACKUPS="/external_sd/surya-kernel-backup /sdcard1/surya-kernel-backup /sdcard/surya-kernel-backup /cache/surya-kernel-backup";

# same_as <file> <block>: true if the partition starts with the file
same_as() {
  [ -s "$1" ] && head -c "$(wc -c < "$1")" "$2" | cmp -s - "$1";
}

# save_to <dir>: copy boot and dtbo there and read them back
save_to() {
  local part;
  case $(stat -f -c %T "$(dirname "$1")" 2>/dev/null) in
    ""|tmpfs|ramfs|rootfs) return 1;; # would be gone after a reboot
  esac;
  mkdir -p "$1" 2>/dev/null || return 1;
  rm -f "$1/boot.img" "$1/dtbo.img";
  for part in boot dtbo; do
    if ! cat $BYNAME/$part > "$1/$part.img" 2>/dev/null \
        || ! cmp -s $BYNAME/$part "$1/$part.img"; then
      rm -f "$1/boot.img" "$1/dtbo.img";
      return 1;
    fi;
  done;
  sync;
}

for i in boot dtbo; do
  [ -e $BYNAME/$i ] || abort "$i partition not found. Nothing was changed.";
done;
for i in Image.gz dtb dtbo.img; do
  [ -s $AKHOME/$i ] || abort "$i is missing from the zip. Nothing was changed.";
done;

split_boot;

# The dtb must replace the one inside the boot image, a kernel booted with the
# 4.14 dtb cannot work.
[ -s $SPLITIMG/dtb ] || abort "This boot image has no dtb section (header v2)." "Nothing was changed.";

# Never overwrite the backup of the original kernel with an older build of this
# port, split_boot has unpacked the kernel that is installed now.
saved=;
if grep -aq "Linux version 5\.4\." $SPLITIMG/kernel; then
  for i in $BACKUPS; do
    [ -s $i/boot.img ] && [ -s $i/dtbo.img ] && saved=$i;
  done;
fi;

if [ "$saved" ]; then
  ui_print "This port is already installed, keeping $saved";
else
  ui_print "Backing up boot and dtbo...";
  for i in $BACKUPS; do
    if save_to $i; then
      saved=$i;
      break;
    fi;
  done;
  [ "$saved" ] || abort "No place to back up boot and dtbo. Nothing was changed.";
  ui_print "Backup: $saved";
fi;

if [ "$TRIAL" == 1 ]; then
  patch_cmdline "f2fs.discard_writes" "f2fs.discard_writes=1";
  ui_print " " "TRIAL: changes to /data are dropped at every reboot.";
else
  patch_cmdline "f2fs.discard_writes" "";
fi;

# An option of older diagnostic zips
patch_cmdline "msm_kgsl.nopreempt" "";

if [ "$FIXED_FPS" == 1 ]; then
  patch_cmdline "msm_drm.no_dfps" "msm_drm.no_dfps=1";
  ui_print " " "The display stays at 120 Hz.";
else
  patch_cmdline "msm_drm.no_dfps" "";
fi;

flash_boot;
flash_generic dtbo;

# kernel_size in the boot header, a broken repack would leave the old value
size=$(od -An -tu4 -j8 -N4 $BLOCK | tr -d ' ');
if ! same_as $AKHOME/boot-new.img $BLOCK || ! same_as $AKHOME/dtbo.img $DTBO \
    || [ "${size:-0}" -lt 8388608 ]; then
  abort "Verification failed, do not reboot to system." "Restore boot and dtbo from the backup first.";
fi;
ui_print " " "boot and dtbo verified.";
## end boot install
