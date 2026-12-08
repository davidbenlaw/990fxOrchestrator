# Install

Do the USB test first. It changes nothing on the disk, and a power cycle
undoes everything.

## Before you start

- The machine must boot Windows in UEFI mode (msinfo32: "BIOS Mode: UEFI").
- Know your recovery path: at power-on, F12 opens the boot menu on Gigabyte
  boards. "Windows Boot Manager" there always starts Windows without this
  driver.
- Tesla cards have no fans. Arrange airflow before any real load.
- Turn Windows Fast Startup off: `powercfg /h off` in an admin prompt.
- In Windows, turn off automatic restart on system failure, so a crash stays
  on screen instead of looping.

## 1. Test from a USB stick

Format a stick as FAT32 and lay it out like this:

```
EFI\BOOT\BOOTX64.EFI      UEFI Shell 2.2 (TianoCore ShellBinPkg, Shell.efi renamed)
startup.nsh               from scripts/usb/
ud3\Ud3P100Dxe.efi        from prebuilt/ or build/
ud3\Ud3Check.efi
ud3\apply.nsh             from scripts/usb/ud3/
```

The shell binary is not included here. It is in the edk2 release
`edk2-stable202002` as `ShellBinPkg.zip` (`ShellBinPkg/UefiShell/X64/Shell.efi`).

Boot the stick (F12, pick the UEFI entry for the stick). At the prompt type
`apply`. The script:

1. runs `load -nc Ud3P100Dxe.efi` and pauses so you can read the log
2. runs `Ud3Check.efi` and pauses again
3. starts the Windows boot manager from the internal disk

Use `load -nc`, not plain `load`. Plain `load` reconnects every controller,
which blanks the console on this BIOS and led to a boot loop in testing.

What to look for:

- driver log ends with `result=0x00000000`
- `Ud3Check` shows `mc4=none` everywhere and `r=bad0fb..` for the big BARs
  (see docs/HOW-IT-WORKS.md for a full healthy output)

If you want to see the plan without any write first, build
`Ud3P100DryRun.efi` and load that instead.

## 2. Install the GPU driver in Windows

With the driver applied, Device Manager shows the cards. For Tesla cards that
the BIOS never initialised, the hardware ID is
`PCI\VEN_10DE&DEV_15F8&SUBSYS_00000000&REV_A1`. The NVIDIA installer does not
recognise that and stops with "could not find compatible graphics hardware".
Install by hand:

1. Extract the NVIDIA driver package with 7-Zip (the .exe is an archive).
2. Device Manager > the card > Update driver > Browse my computer > Let me
   pick > Have Disk.
3. Point it at `Display.Driver\nv_dispwi.inf` in the extracted folder and
   choose "NVIDIA Tesla P100-PCIE-16GB".
4. Repeat for the second card.

Check with nvidia-smi. With a hand-installed driver it is not on the PATH:

```
for /d %i in (C:\Windows\System32\DriverStore\FileRepository\nv_dispwi.inf_amd64_*) do "%i\nvidia-smi.exe"
```

Tested with data center driver 582.99.

Side effect seen in testing: an older NVIDIA display card in the same machine
(Quadro K600) lost its driver (Code 31), because only one NVIDIA driver
version can be loaded and this one does not support that card. The display
keeps working on the Microsoft basic display driver.

## 3. Make it permanent

Copy `Ud3Boot.efi` and `Ud3P100Dxe.efi` next to `scripts/windows/install.bat`
and run `install.bat` as administrator. It:

1. mounts the EFI partition and checks that it holds the Windows boot manager
2. copies both files to `\EFI\ud3\` and verifies the copies
3. creates a firmware boot entry "P100 setup then Windows" pointing at
   `\EFI\ud3\Ud3Boot.efi` and puts it first in the boot order
4. records the entry's GUID in `\EFI\ud3\entry.txt` for the uninstaller

The existing "Windows Boot Manager" entry is not changed. Running
`install.bat` again replaces the files and the entry. `uninstall.bat` removes
both.

After a restart the driver log scrolls past over the BIOS logo and Windows
starts by itself.

## Recovery

| Situation | What to do |
|---|---|
| Cards show Code 12 after a restart | The firmware started Windows directly. Pick "P100 setup then Windows" in the F12 menu, or run `install.bat` again (Windows feature updates can reorder the entries). |
| The new boot entry is missing from the F12 menu | The firmware dropped it. Not seen on the test board. Use the USB stick meanwhile. |
| Windows does not start through the new entry | Pick "Windows Boot Manager" in the F12 menu, then run `uninstall.bat`. |
| Black screen or boot loop after applying | Switch the power supply off for 30 seconds. All settings are volatile and gone after a power cycle. |
