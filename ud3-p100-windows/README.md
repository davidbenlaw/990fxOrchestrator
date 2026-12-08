# ud3-p100-windows: large-BAR GPUs on a 990FX board, without flashing

A load-from-disk UEFI driver that makes GPUs with large 64-bit BARs work on an
AMD 990FX board whose BIOS has no "Above 4G Decoding" option. Nothing is
flashed. The driver is loaded from the EFI partition before the Windows boot
manager and programs the cards, the root ports, the CPU northbridge and the
ACPI tables in memory on every boot.

It is a companion to the main 990fxOrchestrator module in this repository, for
cases the BIOS-module route does not cover yet:

| | 990fxOrchestrator module | this folder |
|---|---|---|
| Delivery | inserted into the BIOS image, flashed | file on the EFI partition, no flash |
| Runs | before PCI enumeration | after PCI enumeration, before the OS |
| Addresses | fixed layout | computed from the machine at boot |
| 32-bit BAR0 and I/O BAR | left to the OS (Linux reassigns them) | placed by the driver (Windows does not) |
| DSDT | static patch in the image | patched in memory |
| Validated OS | Linux | Windows 10 |
| Recovery if it goes wrong | BIOS reflash | pick "Windows Boot Manager" in the boot menu |

## Status

Tested on exactly one machine:

- Gigabyte GA-990FXA-UD3 rev 4.0, BIOS F4a, AMD FX-8370, 16 GB RAM
- 2 x NVIDIA Tesla P100 PCIe 16 GB (10DE:15F8), display on a Quadro K600
- Windows 10 Pro 22H2, UEFI boot, NVIDIA data center driver 582.99

Result: `nvidia-smi` lists both cards with 16384 MiB each.

What is and is not proven:

- Proven on that board: the driver, the shell read test, the boot loader, the
  Windows install script, booting Windows with both cards working.
- Proven only in tests: all other configurations. The planning logic has host
  unit tests on a simulated 990FX machine (run by `build.sh`), and the UEFI
  parts were exercised in QEMU/OVMF.
- Not tested: other 990FX boards, other BIOS versions, other GPUs, Linux,
  legacy (CSM) boot, more than two cards, Windows 11.

The driver refuses to do anything unless it finds an AMD host bridge (vendor
1002) and a Family 15h northbridge (1022:1601), and it never writes to a
device the firmware already placed. Still: this writes chipset registers.
Use it at your own risk and keep a recovery path (see docs/INSTALL.md).

## What it does at boot

1. Checks the chipset. Wrong platform: logs one line, changes nothing.
2. Finds devices with an unplaced 64-bit prefetchable BAR of 4 GB or more.
3. Lays the BARs out above the top of RAM (the higher of the firmware memory
   map and TOM2), each aligned to its own size.
4. Writes the BARs and opens the 64-bit prefetchable window on each root port.
   If a root port refuses a 64-bit window, everything is rolled back.
5. Places each card's unplaced 32-bit memory BAR (BAR0) and I/O BAR in free
   space below 4 GB, opens the root port memory and I/O windows, and enables
   decoding on the card and the bridge.
6. Adds an MMIO window in a free CPU northbridge slot (D18F1 0x80+8n /
   0x84+8n) covering the new range, and sets bits 1:0 of 00:00.0 offset 0x94.
7. Patches the DSDT in memory so the host bridge `_CRS` reports the 64-bit
   range to the OS, and fixes the table checksum.
8. At ExitBootServices, checks its registers again and rewrites any that the
   firmware cleared.

docs/HOW-IT-WORKS.md has the details, register by register, with the values
from the real board.

## Files

| Path | What |
|---|---|
| `src/ud3core.c`, `src/ud3core.h` | hardware-independent logic (planning, register writes, DSDT patch) |
| `src/efi_main.c` | UEFI glue: PCI and MSR access, memory map, events, log |
| `src/ud3check.c` | `Ud3Check.efi`, a UEFI Shell read test to run after the driver |
| `src/ud3boot.c` | `Ud3Boot.efi`, loads the driver then starts Windows |
| `test/test_host.c` | unit tests on a simulated 990FX machine |
| `test/test_events_app.c`, `test/fake_bootmgr.c` | QEMU-only helpers |
| `scripts/usb/` | UEFI Shell scripts for a test stick |
| `scripts/windows/` | `install.bat` / `uninstall.bat` for the permanent setup |
| `bios-patches/990fxa-ud3-f4a.patches` | UEFIPatch patterns matched against BIOS F4a (not flashed, see the file header) |
| `prebuilt/` | the exact binaries that ran on the test board, with SHA-256 sums |
| `build.sh` | builds everything and runs the unit tests |

## Quick start

Read docs/INSTALL.md first. In short:

1. Try it from a USB stick with the UEFI Shell: `load -nc Ud3P100Dxe.efi`,
   then `Ud3Check.efi`, then start Windows. Nothing on the disk changes.
2. In Windows, install the GPU driver (for un-POSTed Tesla cards: by hand
   from the INF, see docs/INSTALL.md).
3. When it works, run `scripts/windows/install.bat` as administrator to add a
   boot entry that does it on every start.

## Building

```
sh build.sh
```

Needs clang, lld, a host C compiler and git. The script fetches the EDK2
MdePkg headers (pinned commit) on first run, runs the unit tests, then builds
the EFI binaries into `build/`. A rebuild matches `prebuilt/` except for the
3-byte PE timestamp.

## Credits

The chipset work this depends on was done by XscannedX in 990fxOrchestrator
(and xCuri0 before that): which northbridge registers route MMIO above 4 GB
on this platform, the gate bits at 00:00.0 offset 0x94, and the root port
64-bit prefetchable behaviour. This folder is a separate implementation of a
different delivery method built on that knowledge.

License: MIT, see LICENSE.
