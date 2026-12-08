#!/bin/sh
# Builds everything in this folder and runs the host unit tests.
#
# Needs: clang, lld (lld-link), a host C compiler (cc), git.
# Output: build/Ud3P100Dxe.efi      the driver
#         build/Ud3P100DryRun.efi   same logic, plans and logs, writes nothing
#         build/Ud3Check.efi        UEFI Shell read test, run after the driver
#         build/Ud3Boot.efi         loader for the internal EFI partition
#         build/qemu/*.efi          emulator-only test helpers
#
# EDK2 headers: only MdePkg/Include is needed. Set EDK2_DIR to an existing
# checkout, or let this script fetch the pinned commit into ./edk2.
set -e
cd "$(dirname "$0")"
EDK2_COMMIT=ea23352
EDK2_DIR="${EDK2_DIR:-$PWD/edk2}"

if [ ! -f "$EDK2_DIR/MdePkg/Include/Uefi.h" ]; then
  echo "fetching EDK2 MdePkg headers into $EDK2_DIR"
  rm -rf "$EDK2_DIR"
  git clone --quiet --filter=blob:none --no-checkout https://github.com/tianocore/edk2.git "$EDK2_DIR"
  git -C "$EDK2_DIR" sparse-checkout set MdePkg/Include
  git -C "$EDK2_DIR" checkout --quiet "$EDK2_COMMIT"
fi

mkdir -p build/qemu build/obj
INC="-I $EDK2_DIR/MdePkg/Include -I $EDK2_DIR/MdePkg/Include/X64 -I src"
CF="--target=x86_64-unknown-windows-msvc -ffreestanding -fno-builtin -fshort-wchar -mno-red-zone -fno-stack-protector -mno-stack-arg-probe -mno-sse -mno-mmx -O1 -Wall -Wextra -Wno-unused-parameter"
LD="lld-link /nodefaultlib /entry:EfiMain"

# 1. Host unit tests first: nothing is built if the core logic fails them.
cc -Wall -Wextra -O1 -I src -o build/test_host test/test_host.c src/ud3core.c
( cd build && ./test_host )

# 2. The driver, real and dry-run.
for v in real dry; do
  D=""; N=Ud3P100Dxe
  if [ "$v" = dry ]; then D="-DUD3_DRYRUN"; N=Ud3P100DryRun; fi
  clang $CF $D $INC -c src/ud3core.c -o build/obj/core_$v.obj
  clang $CF $D $INC -c src/efi_main.c -o build/obj/main_$v.obj
  $LD /subsystem:efi_boot_service_driver /out:build/$N.efi build/obj/core_$v.obj build/obj/main_$v.obj
done

# 3. Shell read test and boot loader.
clang $CF $INC -c src/ud3check.c -o build/obj/check.obj
$LD /subsystem:efi_application /out:build/Ud3Check.efi build/obj/check.obj
clang $CF $INC -c src/ud3boot.c -o build/obj/boot.obj
$LD /subsystem:efi_application /out:build/Ud3Boot.efi build/obj/boot.obj

# 4. Emulator-only helpers. The QEMU driver build skips the chipset checks and
#    chipset writes, so NEVER put build/qemu/Ud3P100Qemu.efi on a real machine.
clang $CF -DUD3_QEMU_TEST $INC -c src/ud3core.c -o build/obj/core_q.obj
clang $CF -DUD3_QEMU_TEST $INC -c src/efi_main.c -o build/obj/main_q.obj
$LD /subsystem:efi_boot_service_driver /out:build/qemu/Ud3P100Qemu.efi build/obj/core_q.obj build/obj/main_q.obj
clang $CF $INC -c test/test_events_app.c -o build/obj/evapp.obj
$LD /subsystem:efi_application /out:build/qemu/EventsTest.efi build/obj/evapp.obj
clang $CF $INC -c test/fake_bootmgr.c -o build/obj/fb.obj
$LD /subsystem:efi_application /out:build/qemu/FakeBootmgr.efi build/obj/fb.obj

echo
ls -l build/*.efi build/qemu/*.efi
