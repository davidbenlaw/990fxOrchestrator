@echo -off
# Loads the driver WITHOUT reconnecting devices (-nc: plain load blanks the
# console on this BIOS), runs the read test, then starts Windows. Two pauses so
# each screen can be read or photographed.
load -nc Ud3P100Dxe.efi
echo Driver log above. Press a key for the read test.
pause -q
Ud3Check.efi
echo Read test above. Press a key to start Windows (or power off to undo everything).
pause -q
set -v ud3tried 0
:search
for %d in fs0 fs1 fs2 fs3 fs4 fs5 fs6 fs7 fs8 fs9
  if exist %d:\EFI\Microsoft\Boot\bootmgfw.efi then
    %d:\EFI\Microsoft\Boot\bootmgfw.efi
    goto finish
  endif
endfor
if %ud3tried% == 0 then
  set -v ud3tried 1
  echo Windows not found on the mapped drives, connecting all drives and looking again
  connect -r
  map -r
  goto search
endif
echo No Windows boot manager was found on any EFI partition.
:finish
