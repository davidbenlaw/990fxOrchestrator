/*
 * test_events_app.c : emulator-only helper. Clobbers the root port window the
 * driver programmed, then checks that the driver's ReadyToBoot handler and its
 * ExitBootServices handler each restore it. Results go to the serial port.
 */
#include <Uefi.h>

static EFI_GUID gReadyToBootGuid = { 0x7ce88fb3, 0x4bd7, 0x4679, { 0x87, 0xa8, 0xa8, 0xd8, 0xde, 0xe5, 0x0d, 0x2b } };

static void outl(UINT16 p, UINT32 v) { __asm__ __volatile__("outl %0, %1" : : "a"(v), "d"(p)); }
static UINT32 inl(UINT16 p) { UINT32 v; __asm__ __volatile__("inl %1, %0" : "=a"(v) : "d"(p)); return v; }
static void outb(UINT16 p, UINT8 v) { __asm__ __volatile__("outb %0, %1" : : "a"(v), "d"(p)); }
static void outw(UINT16 p, UINT16 v) { __asm__ __volatile__("outw %0, %1" : : "a"(v), "d"(p)); }

static UINT32 cfg_rd(UINT8 b, UINT8 d, UINT8 off) { outl(0xCF8, 0x80000000u | (b << 16) | (d << 11) | (off & 0xFC)); return inl(0xCFC); }
static void cfg_wr(UINT8 b, UINT8 d, UINT8 off, UINT32 v) { outl(0xCF8, 0x80000000u | (b << 16) | (d << 11) | (off & 0xFC)); outl(0xCFC, v); }

static void ser(const char *s) { while (*s) outb(0x3F8, (UINT8)*s++); }
static void ser_hex(UINT32 v) { int i; for (i = 28; i >= 0; i -= 4) { UINT8 n = (v >> i) & 15; outb(0x3F8, (UINT8)(n < 10 ? '0' + n : 'a' + n - 10)); } }

static void clobber(void) {            /* close the prefetchable window of 00:02.0 */
  cfg_wr(0, 2, 0x24, 0x0001FFF1); cfg_wr(0, 2, 0x28, 0); cfg_wr(0, 2, 0x2C, 0);
}
static void report(const char *tag) {
  ser(tag); ser(" pref="); ser_hex(cfg_rd(0, 2, 0x24)); ser(" upper="); ser_hex(cfg_rd(0, 2, 0x28));
  ser("/"); ser_hex(cfg_rd(0, 2, 0x2C)); ser(" bar="); ser_hex(cfg_rd(1, 0, 0x1C)); ser("\r\n");
}
static VOID EFIAPI Nop(IN EFI_EVENT e, IN VOID *c) { (void)e; (void)c; }

EFI_STATUS EFIAPI EfiMain(IN EFI_HANDLE h, IN EFI_SYSTEM_TABLE *st) {
  EFI_BOOT_SERVICES *bs = st->BootServices;
  EFI_EVENT ev;
  UINTN size = 0, key, dsize; UINT32 dver; VOID *map = NULL; EFI_STATUS s; int tries;

  report("T0 as-left-by-driver");
  clobber(); report("T1 clobbered");
  bs->CreateEventEx(EVT_NOTIFY_SIGNAL, TPL_CALLBACK, Nop, NULL, &gReadyToBootGuid, &ev);
  bs->SignalEvent(ev);
  report("T2 after-ReadyToBoot");
  clobber(); report("T3 clobbered");
  for (tries = 0; tries < 3; tries++) {
    size = 0; bs->GetMemoryMap(&size, NULL, &key, &dsize, &dver);
    size += 16 * dsize;
    if (map) bs->FreePool(map);
    bs->AllocatePool(EfiLoaderData, size, &map);
    s = bs->GetMemoryMap(&size, map, &key, &dsize, &dver);
    if (EFI_ERROR(s)) continue;
    s = bs->ExitBootServices(h, key);
    if (!EFI_ERROR(s)) break;
  }
  ser(EFI_ERROR(s) ? "ExitBootServices FAILED\r\n" : "ExitBootServices ok, attempts=");
  if (!EFI_ERROR(s)) { ser_hex((UINT32)tries + 1); ser("\r\n"); }
  report("T4 after-ExitBootServices");
  ser("==APPDONE==\r\n");
  outw(0x604, 0x2000);                   /* q35 ACPI power off */
  for (;;) { }
}
