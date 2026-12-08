/* Emulator-only stand-in for the Windows boot manager: announces itself on the serial port and powers off. */
#include <Uefi.h>
static void outb(UINT16 p, UINT8 v) { __asm__ __volatile__("outb %0, %1" : : "a"(v), "d"(p)); }
static void outw(UINT16 p, UINT16 v) { __asm__ __volatile__("outw %0, %1" : : "a"(v), "d"(p)); }
EFI_STATUS EFIAPI EfiMain(IN EFI_HANDLE h, IN EFI_SYSTEM_TABLE *st) {
  const char *s = "\r\nFAKE WINDOWS BOOTMGR STARTED\r\n";
  (void)h; (void)st;
  while (*s) outb(0x3F8, (UINT8)*s++);
  outw(0x604, 0x2000);
  for (;;) { }
}
