#!/usr/bin/env bash
# Builds, signs and packages ZPKG for the PS4 (see README.md).
#   OO_PS4_TOOLCHAIN  the OpenOrbis PS4Toolchain folder
#   LLD               the lld program
set -euo pipefail
cd "$(dirname "$0")/.."
: "${OO_PS4_TOOLCHAIN:?set it to the OpenOrbis PS4Toolchain folder}"
export OO_PS4_TOOLCHAIN DOTNET_SYSTEM_GLOBALIZATION_INVARIANT=1
LLD="${LLD:-$(command -v lld)}"
bin="$OO_PS4_TOOLCHAIN/bin/linux"
make -j"${JOBS:-$(nproc)}" ps4 OO_SDK="$OO_PS4_TOOLCHAIN" LLD="$LLD" PS4_CXX="${PS4_CXX:-clang++}" PS4_CC="${PS4_CC:-clang}"
rm -rf build/pkg
mkdir -p build/pkg dist
"$bin/create-fself" -in=build/ps4/ZPKG.elf -out=build/ps4/ZPKG.oelf --eboot build/pkg/eboot.bin --paid 0x3800000000000011
python3 tools/validate_imports.py build/ps4/ZPKG.oelf
python3 tools/package.py
python3 tools/check_tls_assets.py build/pkg
# OpenOrbis's PkgTool cannot pack the Update History.
rm -rf build/pkg/sce_sys/changeinfo
sed -i '/changeinfo/d' build/pkg/project.gp4
(cd build/pkg && "$bin/PkgTool.Core" pkg_build project.gp4 ../../dist)
