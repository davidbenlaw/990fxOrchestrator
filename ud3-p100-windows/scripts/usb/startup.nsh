@echo -off
# Runs automatically when the UEFI Shell starts from the stick. It only finds
# the ud3 folder and waits: nothing is changed until you type a command.
for %d in fs0 fs1 fs2 fs3 fs4 fs5 fs6 fs7 fs8 fs9
  if exist %d:\ud3\Ud3P100Dxe.efi then
    %d:
    cd \ud3
    goto found
  endif
endfor
echo ud3 folder not found. Check that the stick is FAT32 and holds \ud3\Ud3P100Dxe.efi.
goto done
:found
echo Ud3P100 ready. Nothing has been changed yet.
echo Type apply and press Enter to program the cards, run the read test and start Windows.
:done
