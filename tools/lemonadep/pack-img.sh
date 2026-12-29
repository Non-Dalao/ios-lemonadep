#!/usr/bin/env bash
set -e
OUT_NAME="${1:?usage: pack-img.sh <out.img> [extra_boot_args]}"
EXTRA="${2:-}"
BASE_ARGS="debug=0xc serial=3 cpus=8 keepsyms=1 -enable_kprintf_spam -noprogress rd=ufsroot0 unentitled_ios_sim_launch=1 ignition_level=1 wdt_test=no_user_checkin ufsrw=1 rootrw=1 launchd_unsecure_cache=1 wdt=-1 sweetfb_noconsole=1 sweetkeys=1 sweettouchdelay=15 sweetcpufreq=1 sweetusb=2 sweetusblog=1 gpu=1 gpu_recover=1 gpu_exact=0 glblit=0 glwait=0 adreno_delay=1"
REPO=~/seagate/ios-lemonadep-work/ios-lemonadep
scp -q -P 2222 non-dalao@127.0.0.1:~/ios-lemonadep/dxb/build/xnu.obj/DEVELOPMENT_ARM64_LEMONADEP/kernel.development.lemonadep "$REPO/out/kernel.development.lemonadep"
python3 "$REPO/tools/mkpayload.py" "$REPO/out/kernel.development.lemonadep" "$REPO/out/lem.adt" "$REPO/out/payload.bin" --cmdline "$BASE_ARGS $EXTRA"
~/seagate/ios-lemonadep-work/tools/bin/mkbootimg --header_version 2 \
  --kernel "$REPO/shim/out/Image" \
  --ramdisk "$REPO/out/payload.bin" \
  --dtb "$REPO/dtb/vb/dtb" \
  --base 0 --kernel_offset 0x8000 --ramdisk_offset 0x1000000 \
  --tags_offset 0x100 --dtb_offset 0x1f00000 --pagesize 4096 \
  --os_version 17.0.0 --os_patch_level 2035-06 \
  --cmdline "console=null" \
  -o "$REPO/shim/out/$OUT_NAME"
ls -lh "$REPO/shim/out/$OUT_NAME"
