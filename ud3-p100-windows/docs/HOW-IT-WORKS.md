# How it works

All values below are from the test board: GA-990FXA-UD3 rev 4.0, BIOS F4a,
FX-8370, 16 GB RAM, two Tesla P100 16 GB at 01:00.0 and 04:00.0.

## The problem

A Tesla P100 has three memory BARs:

| BAR | Type | Size |
|---|---|---|
| 0x10 | 32-bit, non-prefetchable | 16 MB |
| 0x14 | 64-bit, prefetchable | 16 GB |
| 0x1C | 64-bit, prefetchable | 32 MB |

The F4a BIOS has no Above 4G Decoding option. It cannot fit 16 GB below 4 GB,
so it gives up on the whole card: all BARs are left unplaced, the command
register is 0x0000, and the root port windows stay closed. Because the card is
never initialised, its subsystem ID register reads 0xFFFFFFFF.

Four things are missing, and the OS cannot fix them alone:

1. The BARs have no addresses.
2. The CPU northbridge does not route any MMIO range above 4 GB to the
   chipset, and the chipset gate for that range is closed.
3. ACPI tells the OS that the PCI root bus has no 64-bit memory range, so the
   OS will not assign addresses there either.
4. On Windows, the 32-bit BAR0 is not assigned afterwards (Linux with
   `pci=realloc` does assign it; Windows reports Code 12).

## When the driver runs

`Ud3P100Dxe.efi` is a boot service driver. Loaded from disk after the firmware
has enumerated PCI (PciIo handles exist), it does its work immediately. Built
into a BIOS image instead, it would wait for ReadyToBoot or LegacyBoot. That
second mode exists in the code but has not been tried on hardware.

It also registers an ExitBootServices handler that re-checks the root port
windows, the northbridge window and the gate, and rewrites them if needed.

## Step 1: platform check

Required, otherwise the driver logs one line and changes nothing:

- 00:00.0 vendor 1002 (AMD/ATI host bridge; 1002:5A14 on the test board)
- 00:18.1 is 1022:1601 (Family 15h northbridge, address map function)

No MSR is read before this check passes.

## Step 2: find candidates

A read-only pass over bus 0 bridges and their secondary buses. A device is a
candidate when it has a 64-bit prefetchable BAR of 4 GB or more that is not
placed. Devices whose 64-bit prefetchable BARs are all placed are skipped
without any write, so cards the firmware handled are never touched.

BAR sizing is done on candidates only, with memory and I/O decoding off.

## Step 3: layout above 4 GB

Start address: the higher of the top of the firmware memory map and TOM2
(MSR C001001D). On the test board both are 0x43F000000. Each BAR is aligned
to its own size, ascending. Ceiling: 256 GB.

| Device | BAR | Address |
|---|---|---|
| 01:00.0 | 0x14 (16 GB) | 0x0800000000 |
| 01:00.0 | 0x1C (32 MB) | 0x0C00000000 |
| 04:00.0 | 0x14 (16 GB) | 0x1000000000 |
| 04:00.0 | 0x1C (32 MB) | 0x1400000000 |

Total range: 0x0800000000 .. 0x1401FFFFFF.

## Step 4: BARs and root port prefetchable windows

For each card the driver writes the BARs, then the root port's prefetchable
window (0x24 base, 0x26 limit, 0x28 / 0x2C upper halves) and reads everything
back.

The root ports on the test board are 00:02.0 (1002:5A16) and 00:0B.0
(1002:5A1F). Both report a 64-bit capable prefetchable window. After
programming, the base/limit registers read 0x0001 / 0x01F1 for the first card
(64-bit flag set).

The upstream project found root ports that need bit 0 of the base register
written explicitly before they accept a 64-bit window. The driver handles
that case. If a root port still refuses, every write for that device is
undone and no chipset register is touched.

## Step 5: BAR0 below 4 GB (the Windows part)

Without this step Windows shows the cards with Code 12.

The driver builds a list of everything already in use below 4 GB without
probing any on-board device:

- bridge memory windows and on-board BARs on bus 0, as programmed
- on-board BARs of unknown size are assumed to reach the next known item,
  capped at 256 MB, and space directly after one is never handed out
- MMCONFIG (MSR C0010058; 0xE0000000, 256 MB on the test board)
- the GART aperture (D18F3 0x90 / 0x94; 0xF8000000, 64 MB)
- every firmware memory map entry
- nothing above 0xFDFFFFFF (APIC, HPET, flash)

The search range comes from the DSDT (`MBB_` / `MBL_`, the 32-bit PCI window
the firmware reports), 0xC0000000 .. 0xFDFFFFFF on the test board.

Result on the test board:

| Device | BAR0 (16 MB) |
|---|---|
| 01:00.0 | 0xD3000000 |
| 04:00.0 | 0xD4000000 |

These are the same addresses Linux chose on this machine. The driver then
opens the root port memory window (0x20 / 0x22), sets the bridge command
register and enables memory decoding on the card.

The same code places an I/O BAR and opens the root port I/O window (I/O blocks
from 0x2000 up). The P100 has no I/O BAR, so on the test board the card ends
with command = 0x0002 and this path is covered by unit tests only.

## Step 6: CPU northbridge window and chipset gate

D18F1 holds eight MMIO base/limit pairs at 0x80+8n / 0x84+8n:

- base register: bits 31:8 = address bits 39:16, bit 0 = read enable,
  bit 1 = write enable
- limit register: bits 31:8 = address bits 39:16, low bits = destination
  node and link

Before the driver, only window 0 is in use (base 0x00C00003, limit
0x00FEF000: the 32-bit PCI range). The driver takes a free slot (slot 1 if
free), copies the destination bits from an enabled window, and writes:

- slot 1 base = 0x08000003
- slot 1 limit = 0x1401FF00

Then it sets bits 1:0 of 00:00.0 offset 0x94 (0x00000000 before, 0x00000003
after). This register gates the chipset's decode of the high range. Both
facts are from 990fxOrchestrator.

## Step 7: DSDT

Windows and Linux take the root bus resources from the host bridge `_CRS`. On
F4a the 64-bit descriptor is built from six 32-bit names, all zero as shipped:

| Name | Meaning |
|---|---|
| MABL / MABH | 64-bit range base, low / high |
| MALL / MALH | 64-bit range length, low / high |
| MAML / MAMH | 64-bit range max, low / high |

In AML each is `08 <4-byte name> 0C <dword>` (Name with a DWord constant). The
driver finds the DSDT through the RSDP, XSDT and FADT, requires exactly one
occurrence of each of the six patterns, writes the new values in place, and
recomputes the table checksum. If any name is missing or duplicated the table
is left alone and the log says so.

On the test board: DSDT at 0xBE1D6168, range set to
0x0800000000 .. 0x1401FFFFFF.

Note: the static pattern for this in the upstream patch file
(`08 4D 41 4C 48 00 ...`) does not match F4a, because here the values are
DWord placeholders. `bios-patches/990fxa-ud3-f4a.patches` has the F4a form.

## The log

Everything the driver decides is logged to the console and saved in the UEFI
variable `Ud3P100Log`, GUID 7d0f3c2a-5b1e-4c69-9a41-3e8d2f6b9c15 (in the
shell: `dmpstore -guid 7d0f3c2a-5b1e-4c69-9a41-3e8d2f6b9c15`). The last line
is `result=0x00000000` on success.

## Ud3Check

`Ud3Check.efi` runs in the UEFI Shell after the driver and reads through each
64-bit BAR from inside the firmware. It prints the northbridge window, the
gate, MC4_STATUS (MSR 0x411) before and after each read, and for BAR0 the
GPU's chip ID register.

Healthy output on the test board:

```
nb window1 base=08000003 limit=1401ff00 gate=00000003 mc4 before: mc4=none
01:00.0 id=15f810de subsys=ffffffff cmd=0002
  bar0=d3000000 io=00000000 chipid=130000a1 mc4=none
  0800000000 map=had r=bad0fb00 bad0fb00 mc4=none
  0c00000000 map=had r=bad0fb01 bad0fb02 mc4=none
unclaimed test on 01:00.0 (same address, decode off then on)
  decode off r=ffffffff mc4=none
  decode on  r=bad0fb03 mc4=none
```

`bad0fbXX` is the GPU's own answer for a framebuffer that is not initialised
yet. It proves the read reached the card: with decoding off the same address
returns 0xFFFFFFFF. No machine-check is logged in either case.

## Ud3Boot

`Ud3Boot.efi` is a 4 KB loader for unattended use. Started from a firmware
boot entry on the EFI partition, it loads `\EFI\ud3\Ud3P100Dxe.efi` from the
same partition (without reconnecting controllers), then starts
`\EFI\Microsoft\Boot\bootmgfw.efi`. If the driver is missing or fails, it
shows the error for five seconds and starts Windows anyway. If Windows cannot
be started it returns the error so the firmware tries its next boot entry.
