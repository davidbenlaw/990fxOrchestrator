# Troubleshooting

Problems met while getting the test board working, in the order they came up.

## UEFI Shell

**Screen goes blank right after `load`, Windows then boot-loops.**
Plain `load` reconnects all controllers. Use `load -nc`. Recover with a full
power cut.

**`Ud3Check` shows `r=ffffffff` for every BAR and `cmd=0000`.**
The driver did not run, or an old `Ud3Check` that does not switch decoding on
is in use. Check the driver log for `result=0x00000000`.

**Driver log: "not an AMD 990FX-class chipset with an FX Family 15h CPU".**
Platform check failed. Nothing was changed. This driver is not for that
machine.

**Driver log: "no device with an unplaced 64-bit prefetchable BAR of 4 GB or
more".**
Either the firmware already placed the cards, or they are not detected at
all. Check seating and power.

**Driver log: "subsystem id unset (0xffffffff), wrote ... NOT ACCEPTED".**
Expected on cards the BIOS never initialised. The driver tries the NVIDIA
alias register at 0x40 and the card refuses it at this stage. It has no effect
on the result: the Windows driver is installed by hand instead (see below).

## Windows Device Manager

**Cards do not appear at all.**
The driver was not applied on this boot. Windows was started directly.

**Code 28 (no driver), and the NVIDIA installer says no compatible hardware.**
The un-initialised card reports `SUBSYS_00000000`, which is in no INF.
Install from `nv_dispwi.inf` with Have Disk (docs/INSTALL.md, step 2).

**Code 12 (not enough resources).**
BAR0 is not placed, or Windows did not accept the 64-bit range. Check the
driver log for the `mem32 at 0x........ cmd=0x0002` line per card and the
`dsdt: 64-bit window set to ...` line. Device Manager > View > Resources by
connection > Memory should show the range above 4 GB under the PCI bus.

**Code 31 on another, older NVIDIA card.**
Driver version conflict, see docs/INSTALL.md. Do not reinstall the old
card's driver: that removes the Tesla driver's core.

**Code 43.**
Not seen on the test board. It would mean the NVIDIA driver could not
initialise the card. Check power cabling first.

## Things that are not problems

- `subsys=ffffffff` in `Ud3Check`: normal for these cards before the OS driver.
- `io=00000000`: the P100 has no I/O BAR.
- `map=had` in `Ud3Check`: the firmware page tables already covered the
  address. `map=added` is also fine.
