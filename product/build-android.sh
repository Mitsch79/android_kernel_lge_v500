#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
set -eo pipefail
top=$(pwd -P)
test -f "$top/build/envsetup.sh"
test -f "$top/vendor/lge/v500/prepare-v500-vendor.sh"
python3 "$top/kernel/lge/v500-port/product/prepare-kernel.py" --android-top "$top"
bash "$top/vendor/lge/v500/prepare-v500-vendor.sh" "$top"
source build/envsetup.sh
lunch lineage_v500_product-ap2a-userdebug
if [[ $# == 0 ]]; then set -- bootimage systemimage; fi
m "$@"
